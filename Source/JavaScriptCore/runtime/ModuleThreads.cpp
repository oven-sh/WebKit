/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ModuleThreads.h"

#if ENABLE(AOT)
#include "AOTAsyncResumption.h"
#include "AOTModuleRecord.h"
#endif
#include "CyclicModuleRecord.h"
#include "ErrorInstance.h"
#include "JSAsyncFunctionGenerator.h"
#include "JSCInlines.h"
#include "JSCellButterfly.h"
#include "JSModuleLoader.h"
#include "JSModuleRecord.h"
#include "JSNativeStdFunction.h"
#include "JSPromise.h"
#include "JSThread.h"
#include "MicrotaskQueueInlines.h"
#include "ModuleLoaderPayload.h"
#include "ModuleRegistryEntry.h"
#include "ScriptFetcher.h"
#include "StrongInlines.h"
#include "SyntheticModuleRecord.h"
#include "ThreadCarrier.h"
#include "ThreadScheduler.h"
#include "TopExceptionScope.h"
#include "VMEntryRecord.h"
#include "VMInlines.h"
#include <wtf/Deque.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/Scope.h>

namespace JSC {

namespace ModuleThreadsInternal {

using Record = ModuleClaim::Record;
using Status = CyclicModuleRecord::Status;

// An import is given up first, because that does not show anybody a module that is half evaluated.
static constexpr Seconds periodOfDeadlockCheckForImports = 50_ms;
static constexpr Seconds periodOfDeadlockCheckForClaims = 250_ms;

// A thread that is blocked, for a claim or in join().
static const void* ownerFor(VM& vm)
{
    if (!vm.isThreadVM())
        return &vm;
    RELEASE_ASSERT(vm.groupMember()->thread);
    return vm.groupMember()->thread;
}

struct Wait {
    const void* owner;
    Record* claim;
    RefPtr<ThreadWaiter> waiter;
};

struct PostponedEnd {
    VMGroup* group;
    CyclicModuleRecord* module;
    // Pending: it is the module's wait for its imports that has ended.
    JSPromise::Status status;
    JSValue result;
};

// By [[AsyncEvaluationOrder]], and each module once. Those that have been evaluated come first.
class ModuleQueue {
public:
    bool isEmpty() const { return m_heap.isEmpty(); }
    bool hasOneBefore(CyclicModuleRecord* module) const { return !isEmpty() && m_heap.first().first < orderOf(module); }

    bool add(CyclicModuleRecord* module)
    {
        if (!m_seen.add(module).isNewEntry)
            return false;
        m_heap.append({ orderOf(module), module });
        std::ranges::push_heap(m_heap, std::greater { });
        return true;
    }

    CyclicModuleRecord* takeFirst()
    {
        std::ranges::pop_heap(m_heap, std::greater { });
        return m_heap.takeLast().second;
    }

private:
    static int64_t orderOf(CyclicModuleRecord* module) { return module->asyncEvaluationOrder().hasOrder() ? module->asyncEvaluationOrder().order() : 0; }

    Vector<std::pair<int64_t, CyclicModuleRecord*>, 8> m_heap;
    HashSet<CyclicModuleRecord*> m_seen;
};

// The modules that one call of executeReadyModules() leaves to a job of the main thread, in the order in which it came to them.
// ModuleLocker guards it. While it has any, it is listed in Claims, and they and the realm are protected.
class Handover final : public ThreadSafeRefCounted<Handover> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Handover);
public:
    static Ref<Handover> create(JSGlobalObject* realm) { return adoptRef(*new Handover(realm)); }
    static Vector<Ref<Handover>> allOf(JSGlobalObject*);
    // For the main thread, unless it cannot wait: the last that still has earlier importers of one of the module's imports.
    static RefPtr<Handover> inFrontOf(VM&, CyclicModuleRecord*);
    static void didExecute(VM&, CyclicModuleRecord*);

    uint64_t id() const { return m_id; }
    VMGroup* group() const { return m_group; }
    const Deque<CyclicModuleRecord*>& modules() const { return m_modules; }
    void append(CyclicModuleRecord*);

private:
    explicit Handover(JSGlobalObject* realm)
        : m_group(realm->vm().group())
        , m_realm(realm)
    {
    }

    void removeFirst();
    void schedule();
    void run();

    static inline std::atomic<uint64_t> s_nextID { 1 };
    const uint64_t m_id { s_nextID.fetch_add(1, std::memory_order_relaxed) };
    VMGroup* const m_group;
    JSGlobalObject* const m_realm;
    Deque<CyclicModuleRecord*> m_modules;
};

// Everything in it stands for a frame on some thread's stack, so it is empty when no module is being loaded.
struct Claims {
    static Claims& singleton()
    {
        static LazyNeverDestroyed<Claims> claims;
        static std::once_flag once;
        std::call_once(once, [] {
            claims.construct();
        });
        return claims.get();
    }

    Record* innermostOwnedBy(VM&);
    bool waitsFor(const void* first, VM& last);
    void wake(Record*);
    Vector<Record*, 4> unfinishedOf(VM&, const void* key);
    bool canWaitFor(VM&, Record*);
    bool waitFor(VM&, const void* key, Locker<Lock>&, bool& isCyclic, bool mayHoldLoaderStep = true);
    Record* add(VM&, const void* key, UniquedStringImpl* name);
    Record* keep(VM&, Record*);

    Lock lock;
    // Those that have not ended, in the order in which they were made.
    Vector<Ref<Record>> records;
    // Those that have ended before the rest of their cycle.
    HashMap<const void*, Vector<Ref<Record>, 1>> endedByKey;
    Vector<Wait> waits;
    // By owner. Unlike a wait, which ends when it is woken, this lasts until the thread goes on.
    HashMap<const void*, Ref<Record>> awaitedBySleepers;
    Vector<PostponedEnd> postponedEnds;
    HashMap<uint64_t, Ref<Handover>> handovers;
    // Those that wait until another thread has executed their first module.
    Vector<Ref<Handover>> stalledHandovers;
    Vector<Ref<Record>> kept;
};

static Record* claimThatStartedThread(VM& vm)
{
    JSThread* thread = vm.groupMember()->thread;
    return thread ? thread->moduleClaim() : nullptr;
}

static bool wasStartedInAsyncEvaluation(VM& vm, int64_t order)
{
    for (Record* each = claimThatStartedThread(vm); each; each = each->outer.get()) {
        if (each->asyncOrders.contains(order))
            return true;
    }
    return false;
}

static bool wasStartedIn(VM& vm, const Record* claim)
{
    for (Record* each = claimThatStartedThread(vm); each; each = each->outer.get()) {
        if (each == claim)
            return true;
    }
    return !claim->asyncOrders.isEmpty() && wasStartedInAsyncEvaluation(vm, claim->asyncOrders.first());
}

static void noteAsyncOrder(Record& claim, AbstractModuleRecord* module)
{
    if (module && module->asyncEvaluationOrder().hasOrder())
        claim.asyncOrders.appendIfNotContains(module->asyncEvaluationOrder().order());
}

// The first to wait for a module is the one that InnerModuleEvaluation came from.
static void noteAsyncOrdersUpFrom(Record& claim, AbstractModuleRecord* module)
{
    for (; module; module = module->asyncParentModules().isEmpty() ? nullptr : module->asyncParentModules().first().get())
        noteAsyncOrder(claim, module);
}

// Otherwise every member of a large cycle would list most of the others. Read the list with appendUnfinishedOfEndedClaim().
static void leaveOuterClaimsToInnermost(Record& ended, const void* owner)
{
    if (ended.unfinished.size() < 2)
        return;
    HashSet<Record*> claims;
    claims.addAll(ended.unfinished);
    Record* innermost = ended.outer.get();
    while (innermost && !claims.contains(innermost))
        innermost = innermost->outer.get();
    if (!innermost || innermost->owner != owner)
        return;
    for (Record* claim : innermost->unfinished)
        claims.remove(claim);
    ended.unfinished.removeAllMatching([&](Record* claim) {
        if (claim == innermost || claim->owner != owner)
            return false;
        if (claims.contains(claim))
            innermost->unfinished.append(claim);
        return true;
    });
    ended.unfinished.shrinkToFit();
}

// A thread does not wait for its own claims, so it need not look behind them.
static void appendUnfinishedOfEndedClaim(VM& vm, const Record& ended, Vector<Record*, 4>& unfinished)
{
    size_t first = unfinished.size();
    unfinished.appendVector(ended.unfinished);
    HashSet<Record*> seen;
    for (size_t index = first; index < unfinished.size(); ++index) {
        Record* claim = unfinished[index];
        if (claim->owner == ownerFor(vm))
            continue;
        for (Record* outer : claim->unfinished) {
            if (outer->owner == claim->owner && seen.add(outer).isNewEntry)
                unfinished.append(outer);
        }
    }
    // Outer ones first, to be woken less often.
    std::ranges::reverse(unfinished.mutableSpan().subspan(first));
}

Record* Claims::innermostOwnedBy(VM& vm)
{
    for (auto& record : records | std::views::reverse) {
        if (record->owner == ownerFor(vm))
            return record.ptr();
    }
    return nullptr;
}

bool Claims::waitsFor(const void* first, VM& last)
{
    HashSet<const void*> seen;
    VM& root = last.rootVM();
    for (const void* each = first; each && seen.add(each).isNewEntry;) {
        if (auto wait = std::ranges::find(waits, each, &Wait::owner); wait != waits.end())
            each = wait->claim->owner;
        else
            each = each == &root ? ThreadCarrier::of(root).modules.joinedByRoot.get() : static_cast<const JSThread*>(each)->joined();
        if (each == ownerFor(last))
            return true;
    }
    return false;
}

// Null wakes the waiters of every claim.
void Claims::wake(Record* claim)
{
    waits.removeAllMatching([&](Wait& wait) {
        if (claim && wait.claim != claim)
            return false;
        wait.waiter->wake();
        return true;
    });
}

Vector<Record*, 4> Claims::unfinishedOf(VM& vm, const void* key)
{
    Vector<Record*, 4> unfinished;
    for (auto& record : records) {
        if (record->key == key && record->group == vm.group())
            unfinished.append(record.ptr());
    }
    if (auto ended = endedByKey.find(key); ended != endedByKey.end()) {
        for (auto& record : ended->value) {
            if (record->group == vm.group())
                appendUnfinishedOfEndedClaim(vm, record, unfinished);
        }
    }
    return unfinished;
}

bool Claims::canWaitFor(VM& vm, Record* claim)
{
    return claim->owner != ownerFor(vm) && !wasStartedIn(vm, claim) && !waitsFor(claim->owner, vm) && !claim->threadsThatGaveUp.contains(JSThread::currentID(vm));
}

bool Claims::waitFor(VM& vm, const void* key, Locker<Lock>& locker, bool& isCyclic, bool mayHoldLoaderStep)
{
    for (bool didWait = false; ; didWait = true) {
        auto unfinished = unfinishedOf(vm, key);
        isCyclic = unfinished.containsIf([&](Record* claim) {
            return claim->key == key;
        });
        auto awaited = std::ranges::find_if(unfinished, [&](Record* claim) {
            return canWaitFor(vm, claim);
        });
        if (awaited == unfinished.end()) {
            for (Record* claim : unfinished) {
                if (claim->owner != ownerFor(vm))
                    claim->wasSeenByOtherThread.store(true);
            }
            // The group is the key of every link, and one link inside another is no cycle.
            if (Record* own = unfinished.isEmpty() || key == vm.group() ? nullptr : innermostOwnedBy(vm)) {
                for (Record* claim : unfinished)
                    own->unfinished.appendIfNotContains(claim);
            }
            return didWait;
        }

        Ref waiter = ThreadWaiter::createSync(vm);
        waits.append({ ownerFor(vm), *awaited, waiter.ptr() });
        if (mayHoldLoaderStep)
            awaitedBySleepers.set(ownerFor(vm), Ref { **awaited });
        ++ThreadCarrier::numberOfWaitsForModules;
        auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
        bool isDeadlock;
        {
            DropLockForScope dropLock(locker);
            isDeadlock = waiter->sleepAndFindDeadlock(periodOfDeadlockCheckForClaims);
        }
        --ThreadCarrier::numberOfWaitsForModules;
        awaitedBySleepers.remove(ownerFor(vm));
        bool wasStillWaiting = waits.removeFirstMatching([&](auto& wait) {
            return wait.owner == ownerFor(vm);
        });
        if (wasStillWaiting && isDeadlock)
            (*awaited)->threadsThatGaveUp.append(JSThread::currentID(vm));
        if (scope.exception()) {
            isCyclic = true;
            return true;
        }
    }
}

// A claim that has ended is only asked for its orders, so one is kept for all that are alike.
Record* Claims::keep(VM& vm, Record* record)
{
    if (!record || record->isKept)
        return record;
    if (!record->owner) {
        Record* outer = keep(vm, record->outer.get());
        for (auto& each : kept | std::views::reverse) {
            if (!each->owner && each->group == vm.group() && each->outer == outer && each->asyncOrders == record->asyncOrders)
                return each.ptr();
        }
        record->outer = outer;
    }
    record->group = vm.group();
    record->isKept = true;
    kept.append(*record);
    return record;
}

Record* Claims::add(VM& vm, const void* key, UniquedStringImpl* name)
{
    ++ThreadCarrier::of(vm).modules.numberOfClaims;
    ThreadCarrier::of(vm).modules.isCached = false;
    Ref record = adoptRef(*new Record);
    record->group = vm.group();
    record->key = key;
    record->name = name;
    record->precedesFirstThread = !vm.group()->hasThreads();
    record->owner = ownerFor(vm);
    record->outer = innermostOwnedBy(vm);
    if (!record->outer)
        record->outer = claimThatStartedThread(vm);
    records.append(WTF::move(record));
    return records.last().ptr();
}

static bool wasStartedInAsyncEvaluation(VM& vm, CyclicModuleRecord* module)
{
    if (!claimThatStartedThread(vm) || !module->asyncEvaluationOrder().hasOrder())
        return false;
    Locker locker { Claims::singleton().lock };
    return wasStartedInAsyncEvaluation(vm, module->asyncEvaluationOrder().order());
}

static bool isClaimed(CyclicModuleRecord* module)
{
    Claims& claims = Claims::singleton();
    Locker locker { claims.lock };
    return claims.records.containsIf([&](auto& record) {
        return record->module == module;
    });
}

static CyclicModuleRecord* rootOfCycle(AbstractModuleRecord* record)
{
    auto* module = dynamicDowncast<CyclicModuleRecord>(record);
    return module && module->cycleRoot() ? module->cycleRoot() : module;
}

// The first one for which the function returns true, of the module and all that has to finish before the module can.
enum class WhichModules : bool { All, ThisThreadMayExecute };
template<WhichModules which = WhichModules::All>
static CyclicModuleRecord* findUnfinished(VM& vm, CyclicModuleRecord* start, NOESCAPE const Invocable<bool(CyclicModuleRecord*)> auto& function)
{
    HashSet<CyclicModuleRecord*> seen;
    Vector<CyclicModuleRecord*, 16> work { start };
    while (!work.isEmpty()) {
        CyclicModuleRecord* module = work.takeLast();
        if (module->status() < Status::Linked || module->status() == Status::Evaluated || !seen.add(module).isNewEntry)
            continue;
        if (which == WhichModules::ThisThreadMayExecute && (wasStartedInAsyncEvaluation(vm, module) || (vm.isThreadVM() && module->withThreads().isEntryPoint)))
            continue;
        if (function(module))
            return module;
        // This thread either waits for such a module or takes it as it is.
        if (module->status() == Status::Evaluating ? isClaimed(module) : wasStartedInAsyncEvaluation(vm, module))
            continue;

        auto follow = [&](AbstractModuleRecord* record, bool isDeferred) {
            auto* imported = dynamicDowncast<CyclicModuleRecord>(record);
            if (!imported)
                return;
            if (imported->cycleRoot() != module->cycleRoot())
                imported = rootOfCycle(imported);
            bool isAwaited;
            if (module->status() == Status::EvaluatingAsync) {
                isAwaited = imported->status() == Status::EvaluatingAsync && imported->asyncParentModules().containsIf([&](auto& parent) {
                    return parent.get() == module;
                });
            } else if (module->status() == Status::Evaluating) {
                // From a member of a cycle that has run to those that have not.
                isAwaited = imported->status() == Status::Evaluating;
            } else
                isAwaited = !isDeferred;
            if (isAwaited)
                work.append(imported);
        };
        for (auto& request : module->requestedModules() | std::views::reverse) {
            auto iterator = module->loadedModules().find(ModuleMapKey { request.m_specifier.impl(), request.type() });
            if (iterator != module->loadedModules().end())
                follow(iterator->value.m_module.get(), request.m_phase == AbstractModuleRecord::ModulePhase::Defer);
        }
#if ENABLE(AOT)
        if (auto* compiled = dynamicDowncast<AOT::ModuleRecord>(module)) {
            for (auto imports = compiled->recordsOfImports(); !imports.isEmpty();)
                follow(imports.takeLast(), false);
        }
#endif
    }
    return nullptr;
}

enum class WhichClaims : uint8_t { All, NotStartedIn, CannotBeWaitedFor };
static Vector<CyclicModuleRecord*, 16> modulesClaimedByOtherThreads(VM& vm, WhichClaims which)
{
    Claims& claims = Claims::singleton();
    Locker locker { claims.lock };
    Vector<CyclicModuleRecord*, 16> modules;
    for (auto& record : claims.records) {
        if (!record->module || record->owner == ownerFor(vm) || record->group != vm.group())
            continue;
        if (which == WhichClaims::All || (which == WhichClaims::NotStartedIn ? !wasStartedIn(vm, record.ptr()) : !claims.canWaitFor(vm, record.ptr())))
            modules.append(record->module);
    }
    return modules;
}

static void postponeEnd(VM& vm, CyclicModuleRecord* module, JSPromise::Status status, JSValue result)
{
    vm.heap.protect(module);
    vm.heap.protect(result);
    Claims& claims = Claims::singleton();
    Locker locker { claims.lock };
    claims.postponedEnds.append({ vm.group(), module, status, result });
}

// Unlike GatherAvailableAncestors, this does not count a module as finished before it has run. So other threads can become its
// importers until then, and any thread can execute a module that is ready.
static void tellImportersOfFinishedModule(VM& vm, CyclicModuleRecord* module)
{
    for (auto& parent : module->asyncParentModules().span().first(module->withThreads().importersAtHandover))
        --uncheckedDowncast<CyclicModuleRecord>(parent.get())->withThreads().importsHandedOver;
    for (auto& parent : module->asyncParentModules()) {
        auto* importer = uncheckedDowncast<CyclicModuleRecord>(parent.get());
        if (importer->evaluationError() || rootOfCycle(importer)->evaluationError())
            continue;
        int pending = *importer->pendingAsyncDependencies() - 1;
        ASSERT(pending >= 0);
        importer->setPendingAsyncDependencies(pending);
        // Without an order, InnerModuleEvaluation has yet to look at the count.
        if (pending || !importer->asyncEvaluationOrder().hasOrder())
            continue;
        importer->setIsReadyToExecute(true);
        // Handover::run() goes on to it.
        if (module->withThreads().wasHandedOver && !module->hasTLA() && !importer->withThreads().isQueued)
            importer->withThreads().wasHandedOver = true;
        if (importer->status() == Status::Evaluating)
            postponeEnd(vm, importer, JSPromise::Status::Pending, jsUndefined());
    }
}

static void executeReadyModule(JSGlobalObject* globalObject, CyclicModuleRecord* module)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    module->setIsReadyToExecute(false);
    module->withThreads().isBeingExecuted = true;
    auto didExecute = makeScopeExit([&] {
        module->withThreads().isBeingExecuted = false;
        Handover::didExecute(vm, module);
        resumePostponedEndsOfAsyncEvaluation(globalObject);
    });
    ModuleClaim claim;
    claim.take(vm, module);
    if (module->hasTLA())
        module->executeAsync(globalObject);
    else
        module->execute(globalObject);
    if (Exception* exception = scope.exception()) {
        TRY_CLEAR_EXCEPTION(scope, void());
        RELEASE_AND_RETURN(scope, module->asyncExecutionRejected(globalObject, exception->value()));
    }
    if (module->hasTLA())
        return;

    module->setAsyncEvaluationOrder(AbstractModuleRecord::AsyncEvaluationOrder::done());
    module->setStatus(Status::Evaluated);
#if ENABLE(AOT)
    if (auto* compiled = vm.hasCompiledCode() ? dynamicDowncast<AOT::ModuleRecord>(module) : nullptr)
        compiled->didChangeStatus();
#endif
    if (auto* capability = module->topLevelCapability())
        capability->fulfill(vm, jsUndefined());
    tellImportersOfFinishedModule(vm, module);
}

static JSPromise* fulfilledPromise(JSGlobalObject* globalObject)
{
    VM& vm = globalObject->vm();
    JSPromise* promise = JSPromise::create(vm, globalObject->promiseStructure());
    promise->fulfill(vm, jsUndefined());
    return promise;
}

static JSFunction* createHandler(JSGlobalObject* globalObject, Function<void(JSGlobalObject*)>&& function, auto*... cells)
{
    return JSNativeStdFunction::create(globalObject->vm(), globalObject, 0, emptyString(), [function = WTF::move(function)](JSGlobalObject* globalObject, CallFrame*) {
        function(globalObject);
        return encodedJSUndefined();
    }, cells...);
}

// The function is called with the promise settled. It may point to the cells.
static void whenSettled(JSGlobalObject* globalObject, JSPromise* promise, Function<void(JSGlobalObject*)>&& function, auto*... cells)
{
    VM& vm = globalObject->vm();
    JSFunction* handler = createHandler(globalObject, WTF::move(function), promise, cells...);
    promise->performPromiseThen(vm, globalObject, handler, handler, JSPromise::create(vm, globalObject->promiseStructure()));
}

// The same for a function that sees to it that the follower is settled. anyModuleAwaits() finds that in the context.
static void whenSettledForFollower(JSGlobalObject* globalObject, JSPromise* promise, Function<void(JSGlobalObject*)>&& function, JSPromise* follower)
{
    VM& vm = globalObject->vm();
    JSFunction* handler = createHandler(globalObject, WTF::move(function), promise, follower);
    JSCellButterfly* box = JSCellButterfly::create(vm, CopyOnWriteArrayWithContiguous, 1);
    box->setIndex(vm, 0, follower);
    promise->performPromiseThenWithContext(vm, globalObject, handler, handler, JSPromise::create(vm, globalObject->promiseStructure()), box);
}

// Whether the function returns true for a module or for any that waits for it, up to the entry point.
class ImporterSearch {
public:
    explicit ImporterSearch(Function<bool(CyclicModuleRecord*)>&& function)
        : m_function(WTF::move(function))
    {
    }

    bool succeedsFrom(CyclicModuleRecord* start)
    {
        Vector<std::pair<CyclicModuleRecord*, size_t>, 16> path { { start, 0 } };
        while (!path.isEmpty() && !m_function(path.last().first) && !m_successes.contains(path.last().first)) {
            auto& importers = path.last().first->asyncParentModules();
            size_t index = path.last().second++;
            if (index == importers.size() || path.last().first->withThreads().isEntryPoint)
                m_failures.add(path.takeLast().first);
            else if (auto* importer = uncheckedDowncast<CyclicModuleRecord>(importers[index].get()); !m_failures.contains(importer))
                path.append({ importer, 0 });
        }
        for (auto& step : path)
            m_successes.add(step.first);
        return !path.isEmpty();
    }

    void willLetGoOfLock() { m_failures.clear(); }

private:
    Function<bool(CyclicModuleRecord*)> m_function;
    HashSet<CyclicModuleRecord*> m_successes;
    HashSet<CyclicModuleRecord*> m_failures;
};

static bool hasSucceeded(CyclicModuleRecord* module)
{
    return module->status() == Status::Evaluated && !module->evaluationError();
}

// The others are still in InnerModuleEvaluation. tellImportersOfFinishedModule() sees to those.
static void forEachWaitingImporter(CyclicModuleRecord* module, NOESCAPE const Invocable<void(CyclicModuleRecord*)> auto& function)
{
    for (auto& parent : module->asyncParentModules()) {
        if (auto* importer = uncheckedDowncast<CyclicModuleRecord>(parent.get()); importer->status() != Status::Evaluating)
            function(importer);
    }
}

Vector<Ref<Handover>> Handover::allOf(JSGlobalObject* realm)
{
    Vector<Ref<Handover>> handovers;
    Claims& claims = Claims::singleton();
    Locker locker { claims.lock };
    for (auto& handover : claims.handovers.values()) {
        if (handover->m_realm == realm)
            handovers.append(handover);
    }
    return handovers;
}

static bool canWaitForHandovers(VM& vm)
{
    return !vm.isThreadVM() && vm.group()->hasThreads() && !vm.synchronousModuleQueue();
}

RefPtr<Handover> Handover::inFrontOf(VM& vm, CyclicModuleRecord* module)
{
    if (!canWaitForHandovers(vm))
        return nullptr;
    RefPtr<Handover> latest;
    auto consider = [&](AbstractModuleRecord* record) {
        CyclicModuleRecord* imported = rootOfCycle(record);
        if (!imported || imported->withThreads().handoverOfImporters <= (latest ? latest->m_id : 0))
            return;
        Claims& claims = Claims::singleton();
        Locker locker { claims.lock };
        if (Handover* handover = claims.handovers.get(imported->withThreads().handoverOfImporters))
            latest = handover;
    };
    for (auto& loaded : module->loadedModules().values())
        consider(loaded.m_module.get());
#if ENABLE(AOT)
    if (auto* compiled = dynamicDowncast<AOT::ModuleRecord>(module))
        std::ranges::for_each(compiled->recordsOfImports(), consider);
#endif
    return latest;
}

void Handover::append(CyclicModuleRecord* module)
{
    VM& vm = m_realm->vm();
    vm.heap.protect(module);
    module->withThreads().isQueued = true;
    module->withThreads().wasHandedOver = true;
    m_modules.append(module);
    if (m_modules.size() > 1)
        return;
    vm.heap.protect(m_realm);
    schedule();
    Claims& claims = Claims::singleton();
    Locker locker { claims.lock };
    claims.handovers.add(m_id, *this);
}

void Handover::removeFirst()
{
    VM& vm = m_realm->vm();
    m_modules.first()->withThreads().isQueued = false;
    vm.heap.unprotect(m_modules.takeFirst());
    if (!m_modules.isEmpty())
        return;
    vm.heap.unprotect(m_realm);
    Claims& claims = Claims::singleton();
    Locker locker { claims.lock };
    claims.handovers.remove(m_id);
}

// One that has modules is scheduled, or running, or stalled.
void Handover::schedule()
{
    VM& root = m_realm->vm().rootVM();
    auto ticket = root.deferredWorkTimer->addPendingWork(DeferredWorkTimer::WorkType::AtSomePoint, root, m_realm, { });
    root.deferredWorkTimer->scheduleWorkSoonIfActive(ticket, [handover = Ref { *this }](DeferredWorkTimer::Ticket&) {
        whenSettled(handover->m_realm, fulfilledPromise(handover->m_realm), [handover](JSGlobalObject*) {
            ModuleLocker locker;
            handover->run();
        });
    });
}

void Handover::didExecute(VM& vm, CyclicModuleRecord* module)
{
    Vector<Ref<Handover>> resumed;
    {
        Claims& claims = Claims::singleton();
        Locker locker { claims.lock };
        claims.stalledHandovers.removeAllMatching([&](auto& handover) {
            bool isDue = handover->m_group == vm.group() && handover->m_modules.first() == module;
            if (isDue)
                resumed.append(handover);
            return isDue;
        });
    }
    for (auto& handover : resumed)
        handover->schedule();
}

// It does not sleep for a module that a thread has taken meanwhile, because that may need the main thread's event loop.
void Handover::run()
{
    VM& vm = m_realm->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    // The importers that had more to wait for when the thread looked, or that came later.
    ModuleQueue others;
    MarkedArgumentBuffer keepOthersAlive;
    // Once it has been empty or stalled, the rest is for another job.
    bool goesOn = true;
    while (goesOn || !others.isEmpty()) {
        bool isListed = goesOn && !others.hasOneBefore(m_modules.first());
        CyclicModuleRecord* module = isListed ? m_modules.first() : others.takeFirst();
        if (module->withThreads().isBeingExecuted) {
            if (isListed) {
                Claims& claims = Claims::singleton();
                Locker locker { claims.lock };
                claims.stalledHandovers.append(*this);
                goesOn = false;
            } else
                create(m_realm)->append(module);
            continue;
        }
        if (module->isReadyToExecute())
            executeReadyModule(m_realm, module);
        else if (module->status() == Status::Evaluating)
            postponeEnd(vm, module, JSPromise::Status::Pending, jsUndefined());
        RETURN_IF_EXCEPTION(scope, void());
        if (hasSucceeded(module)) {
            forEachWaitingImporter(module, [&](CyclicModuleRecord* importer) {
                if (!*importer->pendingAsyncDependencies() && !importer->withThreads().isQueued && others.add(importer))
                    keepOthersAlive.appendWithCrashOnOverflow(importer);
            });
        }
        if (isListed) {
            removeFirst();
            goesOn = !m_modules.isEmpty();
        }
    }
#if ENABLE(AOT)
    if (vm.hasCompiledCode())
        RELEASE_AND_RETURN(scope, AOT::ModuleRecord::didEvaluateModulesInJob(m_realm));
#endif
}

// Executes the modules that are ready, and then the importers as they become ready. A thread that needs one of them sooner
// executes that one only, so that this thread keeps the rest of its graph. The caller keeps the modules alive.
//
// One that no Thread needs may have been compiled for the main thread alone. A Thread hands it over, and goes on as if it had run.
static void executeReadyModules(JSGlobalObject* globalObject, ModuleQueue&& queue)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    // Only the tickets of a host can be added from another thread.
    RefPtr<Handover> handover;
    if (vm.isThreadVM() && vm.rootVM().deferredWorkTimer->onAddPendingWork)
        handover = Handover::create(globalObject);

    ImporterSearch searchForThread { [](CyclicModuleRecord* module) { return module->withThreads().isNeededByThread; } };
    auto isForMainThread = [&](CyclicModuleRecord* module) {
        return handover && module->status() != Status::Evaluated && !searchForThread.succeedsFrom(module);
    };
    while (!queue.isEmpty()) {
        CyclicModuleRecord* module = queue.takeFirst();
        if (handover && !module->withThreads().handoverOfImporters && (!module->hasTLA() || module->status() == Status::Evaluated))
            module->withThreads().handoverOfImporters = handover->id();
        if (RefPtr earlier = module->isReadyToExecute() ? Handover::inFrontOf(vm, module) : nullptr; earlier && !searchForThread.succeedsFrom(module)) {
            earlier->append(module);
            continue;
        }
        if (isForMainThread(module)) {
            handover->append(module);
            if (module->hasTLA())
                continue;
            auto& importers = module->asyncParentModules();
            for (unsigned& index = module->withThreads().importersAtHandover; index < importers.size(); ++index)
                ++uncheckedDowncast<CyclicModuleRecord>(importers[index].get())->withThreads().importsHandedOver;
        } else {
            searchForThread.willLetGoOfLock();
            module->withThreads().isQueued = false;
            if (module->isReadyToExecute())
                executeReadyModule(globalObject, module);
            else if (module->status() == Status::EvaluatingAsync && !module->hasTLA())
                ModuleClaim::waitFor(vm, module);
            RETURN_IF_EXCEPTION(scope, void());
            if (!module->hasTLA() && isClaimed(module))
                postponeEnd(vm, module, JSPromise::Status::Pending, jsUndefined());
            if (!hasSucceeded(module))
                continue;
        }

        forEachWaitingImporter(module, [&](CyclicModuleRecord* importer) {
            int pending = *importer->pendingAsyncDependencies() - (handover ? importer->withThreads().importsHandedOver : 0);
            if (pending || (importer->withThreads().isQueued && isForMainThread(importer)))
                return;
            if (queue.add(importer))
                importer->withThreads().isQueued = true;
        });
    }
#if ENABLE(AOT)
    if (vm.hasCompiledCode())
        RELEASE_AND_RETURN(scope, AOT::ModuleRecord::didEvaluateModulesInJob(globalObject));
#endif
}

static void executeReadyModulesFrom(JSGlobalObject* globalObject, CyclicModuleRecord* first)
{
    EnsureStillAliveScope keepImportersAlive(first);
    ModuleQueue queue;
    queue.add(first);
    executeReadyModules(globalObject, WTF::move(queue));
}

// For what waitForEvaluationByOtherThreads() has not found: it was handed over during the walk, or lies behind a deferred import.
static void takeBackImportsOf(JSGlobalObject* globalObject, CyclicModuleRecord* root)
{
    ModuleQueue queue;
    MarkedArgumentBuffer keepAlive;
    ImporterSearch search { [root](CyclicModuleRecord* module) { return module == root; } };
    for (auto& handover : Handover::allOf(globalObject)) {
        for (CyclicModuleRecord* module : handover->modules()) {
            if (search.succeedsFrom(module) && queue.add(module))
                keepAlive.appendWithCrashOnOverflow(module);
        }
    }
    executeReadyModules(globalObject, WTF::move(queue));
}

// Fetches a module and all that it imports, depth first. Where the host answers with a pending promise, run() returns, and
// a later call goes on from there. What a call has found is in the records by then.
class DirectLoad final : public ThreadSafeRefCounted<DirectLoad> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(DirectLoad);
public:
    DirectLoad(JSModuleLoader* loader, const Identifier& key, const String& referrer, RefPtr<ScriptFetchParameters>&& parameters, RefPtr<ScriptFetcher>&& fetcher, AbstractModuleRecord* root)
        : m_loader(loader)
        , m_request { key, WTF::move(parameters) }
        , m_referrer(referrer)
        , m_fetcher(WTF::move(fetcher))
        , m_root(root)
    {
    }

    // Null if it has thrown, or if it waits for pending(). The caller keeps loader(), root(), pending() and what it gets in
    // `unboundRecords` alive until the next call.
    AbstractModuleRecord* run(JSGlobalObject*, MarkedArgumentBuffer& unboundRecords);

    JSModuleLoader* loader() const { return m_loader; }
    AbstractModuleRecord* root() const { return m_root; }
    JSPromise* pending() const { return m_pending; }
    // In place of pending().
    bool waitsForEntryPoint() const { return m_waitsForEntryPoint; }

private:
    using Request = AbstractModuleRecord::ModuleRequest;

    AbstractModuleRecord* obtainRecord(JSGlobalObject*, const Identifier& key, const Request&, const String& referrer, CyclicModuleRecord* compiledImporter = nullptr);

    JSModuleLoader* m_loader;
    Request m_request;
    String m_referrer;
    RefPtr<ScriptFetcher> m_fetcher;
    AbstractModuleRecord* m_root;
#if ENABLE(AOT)
    struct Step {
        AOT::ModuleID module;
        std::optional<Request> request { };
        // Any thread may link a record that is bound to the compiled code, so that waits until all has loaded.
        AbstractModuleRecord* record { nullptr };
    };
    HashMap<AOT::ModuleRecord*, Vector<Step>> m_stepsOfCompiledModules;
#endif

    bool m_waitsForEntryPoint { false };
    JSPromise* m_pending { nullptr };
    Identifier m_pendingKey;
    // Points into a record that the root imports.
    const Request* m_pendingRequest { nullptr };
};

static AbstractModuleRecord* findRecord(JSGlobalObject* globalObject, JSModuleLoader* loader, const Identifier& key, ScriptFetchParameters::Type type)
{
    auto scope = DECLARE_THROW_SCOPE(globalObject->vm());
    ModuleRegistryEntry* entry = loader->getRegisteredMayBeNull(key, type);
    if (!entry)
        return nullptr;
    if (AbstractModuleRecord* record = entry->recordOfAnyThread())
        return record;
    if (entry->fetchError()) {
        loader->removeFailedFetchEntry(entry);
        return nullptr;
    }
    JSValue error = entry->error(globalObject);
    RETURN_IF_EXCEPTION(scope, nullptr);
    if (error)
        throwException(globalObject, scope, error);
    return nullptr;
}

// Takes what makeModule() returned. The first record that any thread makes is the module's.
static void registerOutcome(JSGlobalObject* globalObject, JSModuleLoader* loader, const Identifier& key, ScriptFetchParameters::Type type, JSPromise* made)
{
    VM& vm = globalObject->vm();
    ModuleRegistryEntry* entry = loader->getRegisteredMayBeNull(key, type);
    auto status = made->status();
    if (status == JSPromise::Status::Rejected && !entry)
        loader->ensureRegistered(globalObject, key, type)->provideFailure(globalObject, made->result());
    if (status != JSPromise::Status::Fulfilled)
        return;
    auto* record = uncheckedDowncast<AbstractModuleRecord>(made->result());
    if (!entry)
        loader->ensureRegistered(globalObject, key, type)->provideModule(vm, record);
    else if (!entry->recordOfAnyThread())
        entry->setRecordOfOtherThread(vm, record);
}

// The main thread only loads directly for a require() that its loader has refused. In a cycle, the refusal stands.
static bool isCycleOfMainThread(VM& vm, const Identifier& key)
{
    if (vm.isThreadVM())
        return false;
    Claims& claims = Claims::singleton();
    Locker locker { claims.lock };
    auto unfinished = claims.unfinishedOf(vm, key.impl());
    return !unfinished.isEmpty() && !unfinished.containsIf([&](Record* claim) {
        return claims.canWaitFor(vm, claim);
    });
}

AbstractModuleRecord* DirectLoad::obtainRecord(JSGlobalObject* globalObject, const Identifier& key, const Request& request, const String& referrer, [[maybe_unused]] CyclicModuleRecord* compiledImporter)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    auto type = request.type();
    JSPromise* promise = std::exchange(m_pendingRequest, nullptr) == &request ? m_pending : nullptr;
    m_pending = nullptr;
    m_waitsForEntryPoint = type == ScriptFetchParameters::Type::JavaScript && ModuleEntryPoint::withholds(vm, m_loader, key);
    if (m_waitsForEntryPoint)
        return nullptr;

    AbstractModuleRecord* record = findRecord(globalObject, m_loader, key, type);
    RETURN_IF_EXCEPTION(scope, nullptr);
    if (record)
        return record;

    // Making the record of a CommonJS module evaluates it.
    ModuleClaim claim { vm, key };
    RETURN_IF_EXCEPTION(scope, nullptr);
    record = findRecord(globalObject, m_loader, key, type);
    RETURN_IF_EXCEPTION(scope, nullptr);
    if (record)
        return record;

    auto isFulfilled = [&](JSPromise* promise) {
        promise->markAsHandled();
        auto status = promise->status();
        if (status == JSPromise::Status::Rejected)
            throwException(globalObject, scope, promise->result());
        else if (status == JSPromise::Status::Pending) {
            m_pending = promise;
            m_pendingKey = key;
            m_pendingRequest = &request;
        }
        return status == JSPromise::Status::Fulfilled;
    };

    if (!promise) {
        if (!JSModuleLoader::isAllowedType(globalObject, type)) {
            throwTypeError(globalObject, scope, "Module type not supported by environment"_s);
            return nullptr;
        }
#if ENABLE(AOT)
        // The host trusts a request of compiled code. That must end before makeModule() runs the file.
        auto* compiled = static_cast<AOT::ModuleRecord*>(compiledImporter);
        uint8_t flagsBefore = compiled ? compiled->willLoadImportedModule(key) : 0;
        auto endRequest = makeScopeExit([&] {
            if (compiled)
                compiled->didLoadImportedModule(flagsBefore);
        });
        RETURN_IF_EXCEPTION(scope, nullptr);
#endif
        promise = m_loader->fetch(globalObject, identifierToJSValue(vm, key), referrer, request.m_attributes, m_fetcher);
        RETURN_IF_EXCEPTION(scope, nullptr);
    }
    if (!isFulfilled(promise))
        return nullptr;

    promise = m_loader->makeModule(globalObject, key, promise->result());
    RETURN_IF_EXCEPTION(scope, nullptr);
    // In a cycle, these are the exports that a CommonJS module has so far. Who imports it later gets them all.
    bool isRequired = &request == &m_request && vm.synchronousModuleQueue();
    if (claim.isCyclic() && !isRequired && promise->status() == JSPromise::Status::Fulfilled && promise->result().inherits<SyntheticModuleRecord>())
        return uncheckedDowncast<AbstractModuleRecord>(promise->result());

    // Who finds the record does not wait.
    if (promise->status() == JSPromise::Status::Fulfilled && claim.isInCycleWithOtherThread(vm)) {
        claim.finish(vm);
        RETURN_IF_EXCEPTION(scope, nullptr);
    }
    registerOutcome(globalObject, m_loader, key, type, promise);
    if (!isFulfilled(promise))
        return nullptr;
    record = m_loader->getRegisteredMayBeNull(key, type)->recordOfAnyThread();
    claim.finish(vm);
    RETURN_IF_EXCEPTION(scope, nullptr);
    return record;
}

AbstractModuleRecord* DirectLoad::run(JSGlobalObject* globalObject, [[maybe_unused]] MarkedArgumentBuffer& unboundRecords)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

#if ENABLE(AOT)
    bool mayImportCompiledModule = vm.hasCompiledCode() && m_loader == globalObject->moduleLoader();
    uint8_t flagsBefore = mayImportCompiledModule ? AOT::ModuleRecord::willLoadForUncompiledReferrer(globalObject) : 0;
    auto restoreFlags = makeScopeExit([&] {
        if (mayImportCompiledModule)
            AOT::ModuleRecord::didLoadForUncompiledReferrer(globalObject, flagsBefore);
    });
    for (auto& steps : m_stepsOfCompiledModules.values()) {
        for (Step& step : steps) {
            if (step.record)
                unboundRecords.appendWithCrashOnOverflow(step.record);
        }
    }
#endif
    AbstractModuleRecord* root = m_root;
    if (!root) {
        root = obtainRecord(globalObject, m_request.m_specifier, m_request, m_referrer);
        RETURN_IF_EXCEPTION(scope, nullptr);
        if (!root)
            return nullptr;
        m_root = root;
    }
    EnsureStillAliveScope keepRootAlive(root);

    HashSet<CyclicModuleRecord*> visited;
    HashSet<AbstractModuleRecord*> searchedForEntryPoint;
    Vector<std::pair<CyclicModuleRecord*, unsigned>, 16> stack;
    Vector<AbstractModuleRecord*, 16> reachedInCompiledProgram;
    auto enter = [&](AbstractModuleRecord* record) {
        if (vm.hasCompiledCode())
            reachedInCompiledProgram.append(record);
        auto* module = dynamicDowncast<CyclicModuleRecord>(record);
        m_waitsForEntryPoint = ModuleEntryPoint::withholds(vm, record, searchedForEntryPoint);
        // The main thread also looks for a cycle in what is loaded already.
        if (module && module->status() <= (vm.isThreadVM() ? Status::New : Status::Linked) && visited.add(module).isNewEntry)
            stack.append({ module, 0 });
    };

    enter(root);
    while (!stack.isEmpty() && !m_waitsForEntryPoint) {
        CyclicModuleRecord* module = stack.last().first;
        unsigned index = stack.last().second++;
#if ENABLE(AOT)
        if (auto* compiled = dynamicDowncast<AOT::ModuleRecord>(module)) {
            auto& steps = m_stepsOfCompiledModules.ensure(compiled, [&] {
                return WTF::map(compiled->stepsOfDirectLoad(), [](AOT::ModuleID module) {
                    return Step { module };
                });
            }).iterator->value;
            RETURN_IF_EXCEPTION(scope, nullptr);
            if (index == steps.size()) {
                stack.removeLast();
                continue;
            }
            Step& step = steps[index];
            if (!step.request)
                step.request = compiled->takeStepOfDirectLoad(step.module);
            RETURN_IF_EXCEPTION(scope, nullptr);
            if (!step.request)
                continue;
            if (isCycleOfMainThread(vm, step.request->m_specifier))
                return nullptr;
            if (!step.record) {
                step.record = compiled->boundUncompiledRecord(step.module);
                if (!step.record)
                    step.record = obtainRecord(globalObject, step.request->m_specifier, *step.request, module->moduleKey().string(), compiled);
                RETURN_IF_EXCEPTION(scope, nullptr);
                if (!step.record)
                    return nullptr;
                unboundRecords.appendWithCrashOnOverflow(step.record);
            }
            enter(step.record);
            continue;
        }
#endif
        if (index == module->requestedModules().size()) {
            stack.removeLast();
            continue;
        }
        const Request& request = module->requestedModules()[index];
        auto findImported = [&] {
            return module->hostResolveImportedModule(globalObject, request.m_specifier, request.type());
        };
        if (!findImported()) {
            letOtherThreadsUseModules(vm);
            Identifier key = m_pendingRequest == &request ? m_pendingKey : m_loader->resolve(globalObject, request.m_specifier, module->moduleKey(), m_fetcher, true);
            RETURN_IF_EXCEPTION(scope, nullptr);
#if ENABLE(AOT)
            if (mayImportCompiledModule) {
                AOT::ModuleRecord::checkAccessFromUncompiledReferrer(globalObject, key, module->moduleKey());
                RETURN_IF_EXCEPTION(scope, nullptr);
            }
#endif
            if (key != m_request.m_specifier && isCycleOfMainThread(vm, key))
                return nullptr;
            AbstractModuleRecord* imported = obtainRecord(globalObject, key, request, module->moduleKey().isSymbol() ? emptyString() : String(module->moduleKey().string()));
            RETURN_IF_EXCEPTION(scope, nullptr);
            if (!imported)
                return nullptr;
            if (!findImported())
                module->setImportedModule(globalObject, request, imported);
        }
        if (findImported() != root && isCycleOfMainThread(vm, findImported()->moduleKey()))
            return nullptr;
        enter(findImported());
    }
    if (m_waitsForEntryPoint)
        return nullptr;

    for (CyclicModuleRecord* module : visited) {
        if (module->status() == Status::New)
            module->setStatus(Status::Unlinked);
    }
#if ENABLE(AOT)
    // Threads still use the loader for some compiled modules. It needs no steps for these.
    for (AbstractModuleRecord* record : reachedInCompiledProgram) {
        ModuleRegistryEntry* entry = record->inherits<AOT::ModuleRecord>() ? nullptr : m_loader->registryEntry(record->moduleKey());
        if (entry && entry->record() == record && !entry->loadPromise())
            entry->markLoaded();
    }
    for (auto& [compiled, steps] : m_stepsOfCompiledModules) {
        for (Step& step : steps) {
            if (step.record && visited.contains(compiled))
                compiled->bindUncompiledRecord(step.module, step.record);
        }
    }
#endif
    return root;
}

static void continueDirectImportAfter(JSGlobalObject* globalObject, JSPromise* trigger, Ref<DirectLoad>&& load, ModuleLoaderPayload* payload, ArgList keptRecords = { })
{
    JSCell* loader = load->loader();
    JSCell* kept = keptRecords.isEmpty() ? loader : JSCellButterfly::tryCreateFromArgList(globalObject->vm(), keptRecords);
    RELEASE_ASSERT(kept);
    JSCell* root = load->root() ? static_cast<JSCell*>(load->root()) : loader;
    JSCell* pending = load->pending() ? static_cast<JSCell*>(load->pending()) : loader;
    whenSettled(globalObject, trigger, [load = WTF::move(load), payload, trigger](JSGlobalObject* globalObject) {
        VM& vm = globalObject->vm();
        if (load->waitsForEntryPoint() && trigger->status() == JSPromise::Status::Rejected)
            return payload->promise()->reject(vm, trigger->result());
        auto scope = DECLARE_THROW_SCOPE(vm);
        ModuleLocker locker;
        MarkedArgumentBuffer unboundRecords;
        AbstractModuleRecord* record = load->run(globalObject, unboundRecords);
        if (scope.exception()) {
            payload->promise()->rejectWithCaughtException(vm, scope);
            return;
        }
        scope.release();
        if (record)
            load->loader()->continueDynamicImport(globalObject, payload, record, nullptr);
        else if (load->waitsForEntryPoint())
            continueDirectImportAfter(globalObject, ModuleEntryPoint::whenBegun(globalObject, load->loader()), load.copyRef(), payload, unboundRecords);
        else
            continueDirectImportAfter(globalObject, settleOnCurrentThread(globalObject, load->pending()), load.copyRef(), payload, unboundRecords);
    }, payload, loader, root, pending, kept);
}

} // namespace ModuleThreadsInternal

void ModuleClaim::acquire(VM& vm, const Identifier& path)
{
    acquire(vm, path.impl(), path.impl());
}

void ModuleClaim::acquire(VM& vm, const void* key, UniquedStringImpl* name)
{
    ASSERT(!m_record);
    auto& claims = ModuleThreadsInternal::Claims::singleton();
    Locker locker { claims.lock };
    claims.waitFor(vm, key, locker, m_isCyclic);
    // In a cycle too, because two threads that were started in the same claim have to wait for each other.
    m_record = claims.add(vm, key, name);
}

void ModuleClaim::takeSlow(VM& vm, CyclicModuleRecord* module)
{
    ASSERT(!m_record);
    if (vm.isThreadVM())
        module->withThreads().isNeededByThread = true;
    if (module->status() == CyclicModuleRecord::Status::Evaluating && ModuleEntryPoint::is(module)) {
        module->withThreads().isEntryPoint |= !vm.isThreadVM();
        ModuleEntryPoint::willEvaluate(module->moduleLoader(), module->moduleKey());
    }
    auto& claims = ModuleThreadsInternal::Claims::singleton();
    Locker locker { claims.lock };
    m_record = claims.add(vm, module, nullptr);
    m_record->module = module;
    ModuleThreadsInternal::noteAsyncOrder(*m_record, module);
}

void ModuleClaim::releaseSlow()
{
    auto& own = ThreadCarrier::of(*VMGroup::currentVM()).modules;
    --own.numberOfClaims;
    own.isCached = false;
    Ref ended = *std::exchange(m_record, nullptr);
    auto& claims = ModuleThreadsInternal::Claims::singleton();
    Locker locker { claims.lock };
    const void* owner = std::exchange(ended->owner, nullptr);
    ModuleThreadsInternal::noteAsyncOrder(ended, std::exchange(ended->module, nullptr));
    ended->unfinished.removeFirst(ended.ptr());
    ModuleThreadsInternal::leaveOuterClaimsToInnermost(ended, owner);
    for (auto& record : claims.records) {
        if (record->unfinished.removeFirst(ended.ptr()) || (record.ptr() == ended->outer && record->owner == owner)) {
            for (Record* claim : ended->unfinished)
                record->unfinished.appendIfNotContains(claim);
        }
    }
    for (Record* earlier : std::exchange(ended->endedInCycle, { })) {
        earlier->unfinished.removeFirst(ended.ptr());
        for (Record* claim : ended->unfinished) {
            if (earlier->unfinished.appendIfNotContains(claim))
                claim->endedInCycle.append(earlier);
        }
        if (!earlier->unfinished.isEmpty())
            continue;
        auto ofKey = claims.endedByKey.find(earlier->key);
        ofKey->value.removeFirstMatching([&](auto& record) {
            return record.ptr() == earlier;
        });
        if (ofKey->value.isEmpty())
            claims.endedByKey.remove(ofKey);
    }
    // The status of a record says all that others need.
    if (!ended->name)
        ended->unfinished.clear();
    for (Record* claim : ended->unfinished)
        claim->endedInCycle.append(ended.ptr());
    if (!ended->unfinished.isEmpty())
        claims.endedByKey.add(ended->key, Vector<Ref<Record>, 1> { }).iterator->value.append(ended);
    claims.wake(ended.ptr());
    claims.records.removeLastMatching([&](auto& record) {
        return record.ptr() == ended.ptr();
    });
}

void ModuleClaim::finishSlow(VM& vm)
{
    Ref record = *m_record;
    releaseSlow();
    waitFor(vm, record->key);
}

bool ModuleClaim::waitFor(VM& vm, const void* key, bool mayHoldLoaderStep)
{
    auto& claims = ModuleThreadsInternal::Claims::singleton();
    Locker locker { claims.lock };
    bool isCyclic;
    return claims.waitFor(vm, key, locker, isCyclic, mayHoldLoaderStep);
}

bool ModuleClaim::isInCycleWithOtherThread(VM& vm) const
{
    Locker locker { ModuleThreadsInternal::Claims::singleton().lock };
    return m_record->unfinished.containsIf([&](Record* claim) {
        return claim->owner != m_record->owner && !ModuleThreadsInternal::wasStartedIn(vm, claim);
    });
}

bool ModuleClaim::involvesWaitingThread(VM& vm, const void* key)
{
    auto& claims = ModuleThreadsInternal::Claims::singleton();
    Locker locker { claims.lock };
    auto unfinished = claims.unfinishedOf(vm, key);
    for (auto& [owner, awaited] : claims.awaitedBySleepers) {
        if (awaited->key == key && awaited->group == vm.group())
            return true;
        for (Record* claim : unfinished) {
            Record* each = awaited.ptr();
            while (each && each != claim && (!each->owner || each->owner == claim->owner))
                each = each->outer.get();
            if (each == claim || owner == claim->owner)
                return true;
        }
    }
    return false;
}

bool ModuleClaim::wouldWaitFor(VM& vm, const void* key)
{
    auto& claims = ModuleThreadsInternal::Claims::singleton();
    Locker locker { claims.lock };
    return claims.unfinishedOf(vm, key).containsIf([&](Record* claim) {
        return claims.canWaitFor(vm, claim);
    });
}

bool ModuleClaim::isUnfinishedOnOtherThread(VM& vm, const void* key)
{
    using namespace ModuleThreadsInternal;
    Claims& claims = Claims::singleton();
    Locker locker { claims.lock };
    return claims.unfinishedOf(vm, key).containsIf([&](Record* claim) {
        return claim->owner != ownerFor(vm) && !wasStartedIn(vm, claim);
    });
}

bool ModuleClaim::isSeenByOtherThread(VM& vm, const void* key)
{
    auto& claims = ModuleThreadsInternal::Claims::singleton();
    Locker locker { claims.lock };
    return claims.unfinishedOf(vm, key).containsIf([&](Record* claim) {
        return claim->key == key && claim->wasSeenByOtherThread.load();
    });
}

bool ModuleClaim::isUnfinished(VM& vm, const void* key)
{
    auto& claims = ModuleThreadsInternal::Claims::singleton();
    Locker locker { claims.lock };
    return claims.unfinishedOf(vm, key).containsIf([&](Record* claim) {
        return !claim->precedesFirstThread || !ModuleThreadsInternal::wasStartedIn(vm, claim);
    });
}

#if ENABLE(AOT)
static CyclicModuleRecord* findResumedCompiledModule(VM& vm)
{
    CyclicModuleRecord* module = nullptr;
    for (EntryFrame* frame = vm.topEntryFrame; frame && !module; frame = vmEntryRecord(frame)->prevTopEntryFrame()) {
        JSCell* body = vmEntryRecord(frame)->m_context;
        JSPromise* promise = body && AOT::isSuspendedModuleBody(vm, body) ? AOT::asyncFunctionPromise(body) : nullptr;
        if (!promise)
            continue;
        promise->forEachPendingReaction([&](InternalMicrotask task, JSValue, JSValue context) {
            if (task == InternalMicrotask::AsyncModuleExecutionDone)
                module = uncheckedDowncast<CyclicModuleRecord>(context);
            return !module;
        });
    }
    return module;
}
#endif

// A compiled body goes on after an await without making a claim.
void ModuleClaim::takeForResumedCompiledModule([[maybe_unused]] VM& vm)
{
#if ENABLE(AOT)
    if (CyclicModuleRecord* module = findResumedCompiledModule(vm)) {
        ModuleLocker moduleLocker;
        take(vm, module);
    }
#endif
}

ALWAYS_INLINE JSCell* ModuleClaim::resumedModuleBody(VM& vm, bool& isInAsyncFunction)
{
    for (EntryFrame* frame = vm.topEntryFrame; frame; frame = vmEntryRecord(frame)->prevTopEntryFrame()) {
        JSCell* context = vmEntryRecord(frame)->m_context;
        if (!context) [[likely]]
            continue;
#if ENABLE(AOT)
        if (AOT::isSuspendedModuleBody(vm, context))
            return context;
#endif
        isInAsyncFunction = true;
    }
    return nullptr;
}

auto ModuleClaim::claimForNewThread(VM& vm) -> Record*
{
    using namespace ModuleThreadsInternal;
    auto& own = ThreadCarrier::of(vm).modules;
    bool isInAsyncFunction = false;
    JSCell* body = resumedModuleBody(vm, isInAsyncFunction);
    Record* claim = claimThatStartedThread(vm);
    if (body || own.numberOfClaims) {
        if (!own.isCached || own.threadID != JSThread::currentID(vm) || own.resumedModule != body || own.job != vm.currentWeakRefVersion()) [[unlikely]] {
            RefPtr innermost = innermostClaim(vm);
            Locker locker { Claims::singleton().lock };
            own.claimForNewThread = Claims::singleton().keep(vm, innermost.get());
            own.isCached = true;
            own.threadID = JSThread::currentID(vm);
            own.resumedModule = body;
            own.job = vm.currentWeakRefVersion();
        }
        claim = own.claimForNewThread;
    }
    return isInAsyncFunction ? addAwaitingModules(vm, claim) : claim;
}

void ModuleClaim::releaseKeptClaims(VMGroup& group)
{
    auto& claims = ModuleThreadsInternal::Claims::singleton();
    Locker locker { claims.lock };
    claims.kept.removeAllMatching([&](auto& record) {
        return record->group == &group;
    });
    claims.handovers.removeIf([&](auto& entry) {
        return entry.value->group() == &group;
    });
    claims.stalledHandovers.removeAllMatching([&](auto& handover) {
        return handover->group() == &group;
    });
}

NEVER_INLINE auto ModuleClaim::innermostClaim(VM& vm) -> RefPtr<Record>
{
    using namespace ModuleThreadsInternal;
    ModuleClaim claimOfCompiledBody;
    claimOfCompiledBody.takeForResumedCompiledModule(vm);
    auto& claims = Claims::singleton();
    RefPtr<Record> innermost;
    Vector<Record*, 1> asyncClaims;
    {
        Locker locker { claims.lock };
        innermost = claims.innermostOwnedBy(vm);
        for (Record* each = innermost.get(); each && each->owner == ownerFor(vm); each = each->outer.get()) {
            if (each->asyncOrders.size() == 1)
                asyncClaims.append(each);
        }
    }
    for (Record* claim : asyncClaims) {
        ModuleLocker moduleLocker;
        Locker locker { claims.lock };
        noteAsyncOrdersUpFrom(*claim, claim->module);
    }
    if (!innermost)
        innermost = claimThatStartedThread(vm);
    return innermost;
}

NEVER_INLINE auto ModuleClaim::addAwaitingModules(VM& vm, Record* innermost) -> Record*
{
    using namespace ModuleThreadsInternal;

    // An async function that a module awaits is a part of its evaluation, though it runs outside of its claims.
    MarkedArgumentBuffer awaiting;
    if (JSPromise* promise = promiseForNewThread(vm)) {
        anyModuleAwaits(promise, [&](AbstractModuleRecord* module) {
            awaiting.appendWithCrashOnOverflow(module);
            return false;
        });
    }
    if (awaiting.isEmpty())
        return innermost;
    Ref ended = adoptRef(*new Record());
    ended->outer = innermost;
    ModuleLocker moduleLocker;
    for (size_t i = 0; i < awaiting.size(); ++i)
        noteAsyncOrdersUpFrom(ended, uncheckedDowncast<AbstractModuleRecord>(awaiting.at(i)));
    Locker locker { Claims::singleton().lock };
    return Claims::singleton().keep(vm, ended.ptr());
}

JSPromise* ModuleClaim::promiseForNewThread(VM& vm)
{
    for (EntryFrame* frame = vm.topEntryFrame; frame; frame = vmEntryRecord(frame)->prevTopEntryFrame()) {
        JSCell* context = vmEntryRecord(frame)->m_context;
        if (auto* generator = context ? dynamicDowncast<JSAsyncFunctionGenerator>(context) : nullptr)
            return generator->context() ? dynamicDowncast<JSPromise>(generator->context()) : nullptr;
#if ENABLE(AOT)
        if (context && AOT::isSuspendedAsyncFunction(context)) {
            auto promises = AOT::promisesSettledBy(context);
            return promises.isEmpty() ? nullptr : promises.first();
        }
#endif
    }
    return nullptr;
}

static ALWAYS_INLINE void setJoinedThread(VM& vm, JSThread* joined)
{
    if (JSThread* thread = vm.groupMember()->thread)
        thread->setJoined(joined);
    else
        ThreadCarrier::of(vm).modules.joinedByRoot = joined;
}

ModuleClaim::JoinScope::JoinScope(VM& vm, JSThread& joined)
    : m_vm(vm)
{
    if (bool isInAsyncFunction; resumedModuleBody(vm, isInAsyncFunction)) [[unlikely]]
        m_claimOfCompiledBody.takeForResumedCompiledModule(vm);
    setJoinedThread(vm, &joined);
    // One that begins to wait just now finds the cycle when it next looks for a deadlock.
    if (!ThreadCarrier::numberOfWaitsForModules.load()) [[likely]]
        return;
    auto& claims = ModuleThreadsInternal::Claims::singleton();
    Locker locker { claims.lock };
    claims.wake(nullptr);
}

ModuleClaim::JoinScope::~JoinScope()
{
    setJoinedThread(m_vm, nullptr);
}

void letOtherThreadsUseModules(VM& vm)
{
    SuspendLocksScope suspendLocks;
    vm.heap.stopIfNecessary();
}

void executeHandedOverImports(JSGlobalObject* globalObject, CyclicModuleRecord* start)
{
    using namespace ModuleThreadsInternal;
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    if (start->status() != Status::EvaluatingAsync)
        return;
    ModuleQueue queue;
    MarkedArgumentBuffer keepAlive;
    findUnfinished<WhichModules::ThisThreadMayExecute>(vm, start, [&](CyclicModuleRecord* module) {
        if (queue.add(module))
            keepAlive.appendWithCrashOnOverflow(module);
        return false;
    });
    while (!queue.isEmpty()) {
        CyclicModuleRecord* module = queue.takeFirst();
        if (!module->withThreads().wasHandedOver)
            continue;
        if (module->isReadyToExecute())
            executeReadyModule(globalObject, module);
        else if (module->withThreads().isBeingExecuted)
            ModuleClaim::waitFor(vm, module);
        RETURN_IF_EXCEPTION(scope, void());
    }
}

bool tryQueueBehindHandedOverModules(VM& vm, CyclicModuleRecord* module, std::span<AbstractModuleRecord* const> stack)
{
    using namespace ModuleThreadsInternal;
    RefPtr handover = *module->pendingAsyncDependencies() ? nullptr : Handover::inFrontOf(vm, module);
    if (!handover)
        return false;
    // Otherwise the walk may have to be synchronous.
    ImporterSearch searchForWalk { [&](CyclicModuleRecord* each) { return each->status() == Status::Evaluating && *each->pendingAsyncDependencies() && std::ranges::contains(stack, each); } };
    if (!handover->modules().containsIf([&](CyclicModuleRecord* each) { return searchForWalk.succeedsFrom(each); }))
        return false;
    module->setAsyncEvaluationOrder(vm.incrementModuleAsyncEvaluationCount());
    module->setIsReadyToExecute(true);
    handover->append(module);
    return true;
}

// Every module of a cycle reaches every other, so two threads are never inside one cycle of static imports.
void waitForEvaluationByOtherThreads(JSGlobalObject* globalObject, AbstractModuleRecord* record)
{
    using namespace ModuleThreadsInternal;
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    while (vm.group()->hasThreads()) {
        CyclicModuleRecord* start = rootOfCycle(record);
        if (!start || start->status() == Status::Evaluated)
            return;

#if ENABLE(AOT)
        // Only the asynchronous ones of the compiled modules are claimed by their records.
        if (auto* compiled = dynamicDowncast<AOT::ModuleRecord>(start)) {
            bool didWait = compiled->waitForOtherThreads();
            RETURN_IF_EXCEPTION(scope, void());
            if (didWait)
                continue;
        }
#endif
        auto claimed = modulesClaimedByOtherThreads(vm, WhichClaims::NotStartedIn);
        bool didWait = !claimed.isEmpty() && findUnfinished(vm, start, [&](CyclicModuleRecord* module) {
            return claimed.contains(module) && ModuleClaim::waitFor(vm, module);
        });
        RETURN_IF_EXCEPTION(scope, void());
        if (didWait)
            continue;
        if (start->status() != Status::EvaluatingAsync)
            return;

        // The thread that would come to it can be in join(), in the body of an earlier module.
        CyclicModuleRecord* ready = findUnfinished<WhichModules::ThisThreadMayExecute>(vm, start, [&](CyclicModuleRecord* module) {
            if (!module->isReadyToExecute())
                return false;
            return !canWaitForHandovers(vm) || !(module->withThreads().wasHandedOver || Handover::inFrontOf(vm, module));
        });
        if (!ready)
            return;
        if (ready->withThreads().wasHandedOver)
            executeHandedOverImports(globalObject, start);
        else
            executeReadyModule(globalObject, ready);
        RETURN_IF_EXCEPTION(scope, void());
    }
}

static bool isHeldUpByOtherThread(VM& vm, CyclicModuleRecord* start, ModuleThreadsInternal::WhichClaims which)
{
    using namespace ModuleThreadsInternal;
    if (!vm.group()->hasThreads() || (start->status() != Status::Evaluating && start->status() != Status::EvaluatingAsync))
        return false;
    auto claimed = modulesClaimedByOtherThreads(vm, which);
    return findUnfinished(vm, start, [&](CyclicModuleRecord* module) {
        return claimed.contains(module) || wasStartedInAsyncEvaluation(vm, module);
    });
}

bool isCyclicAcrossThreads(VM& vm, CyclicModuleRecord* start)
{
    // Other claims may have been made since this thread last waited.
    return isHeldUpByOtherThread(vm, start, ModuleThreadsInternal::WhichClaims::CannotBeWaitedFor);
}

bool tryPostponeEndOfAsyncEvaluation(VM& vm, CyclicModuleRecord* module, uint8_t status, JSValue result)
{
    if (module->status() != CyclicModuleRecord::Status::Evaluating)
        return false;
    ModuleThreadsInternal::postponeEnd(vm, module, static_cast<JSPromise::Status>(status), result);
    return true;
}

void resumePostponedEndsOfAsyncEvaluation(JSGlobalObject* globalObject)
{
    using namespace ModuleThreadsInternal;
    VM& vm = globalObject->vm();
    Vector<PostponedEnd> ends;
    {
        Claims& claims = Claims::singleton();
        Locker locker { claims.lock };
        claims.postponedEnds.removeAllMatching([&](auto& end) {
            bool isDue = end.group == vm.group() && end.module->status() != Status::Evaluating;
            if (isDue)
                ends.append(end);
            return isDue;
        });
    }
    for (auto& end : ends) {
        JSGlobalObject* realm = end.module->inherits<JSModuleRecord>() ? end.module->realm() : globalObject;
        if (end.status == JSPromise::Status::Pending) {
            whenSettled(realm, fulfilledPromise(realm), [module = end.module](JSGlobalObject* globalObject) {
                ModuleLocker locker;
                executeReadyModulesFrom(globalObject, module);
            }, end.module);
        } else
            realm->queueMicrotask(vm, InternalMicrotask::AsyncModuleExecutionDone, std::to_underlying(end.status), jsUndefined(), end.result, end.module);
        vm.heap.unprotect(end.module);
        vm.heap.unprotect(end.result);
    }
}

void didEvaluateWithThreads(JSGlobalObject* globalObject, CyclicModuleRecord* evaluated)
{
    using namespace ModuleThreadsInternal;
    VM& vm = globalObject->vm();
    if (CyclicModuleRecord* root = rootOfCycle(evaluated); vm.isThreadVM() && root->status() == Status::EvaluatingAsync && !root->withThreads().isEntryPoint) {
        root->withThreads().isNeededByThread = true;
        if (!Handover::allOf(globalObject).isEmpty()) {
            whenSettled(globalObject, fulfilledPromise(globalObject), [root](JSGlobalObject* globalObject) {
                ModuleLocker locker;
                takeBackImportsOf(globalObject, root);
            }, root);
        }
    }
    resumePostponedEndsOfAsyncEvaluation(globalObject);
}

void executeImportersWithThreads(JSGlobalObject* globalObject, CyclicModuleRecord* module)
{
    ModuleThreadsInternal::tellImportersOfFinishedModule(globalObject->vm(), module);
    ModuleThreadsInternal::executeReadyModulesFrom(globalObject, module);
}

AwaitedImports::AwaitedImports() = default;
AwaitedImports::~AwaitedImports() = default;

Ref<AwaitedImports> AwaitedImports::add(VM& vm, Import&& import)
{
    RefPtr<AwaitedImports>& own = vm.groupMember()->thread->awaitedImports();
    if (!own)
        own = adoptRef(*new AwaitedImports);
    Locker locker { own->m_lock };
    own->m_imports.append(WTF::move(import));
    return *own;
}

bool AwaitedImports::remove(JSPromise* result)
{
    Locker locker { m_lock };
    if (RefPtr waiter = std::exchange(m_waiter, nullptr))
        waiter->wake();
    return m_imports.removeFirstMatching([&](auto& import) {
        return import.result == result;
    });
}

unsigned AwaitedImports::count(VM& vm)
{
    JSThread* thread = vm.groupMember()->thread;
    AwaitedImports* own = thread ? thread->awaitedImports().get() : nullptr;
    if (!own)
        return 0;
    Locker locker { own->m_lock };
    own->m_imports.removeAllMatching([](auto& import) {
        RefPtr ticket = import.ticket.get();
        return !ticket || ticket->isCancelled();
    });
    return own->m_imports.size();
}

bool AwaitedImports::sleepAndFindDeadlock(VM& vm, unsigned count)
{
    AwaitedImports& own = *vm.groupMember()->thread->awaitedImports();
    Ref waiter = ThreadWaiter::createSync(vm);
    {
        Locker locker { own.m_lock };
        if (own.m_imports.size() != count)
            return false;
        own.m_waiter = waiter.ptr();
    }
    return waiter->sleepAndFindDeadlock(ModuleThreadsInternal::periodOfDeadlockCheckForImports);
}

void AwaitedImports::giveUpLatest(VM& vm)
{
    AwaitedImports& own = *vm.groupMember()->thread->awaitedImports();
    Locker locker { own.m_lock };
    if (own.m_imports.isEmpty())
        return;
    Import import = own.m_imports.takeLast();
    locker.unlockEarly();
    vm.deferredWorkTimer->scheduleWorkSoonIfActive(import.ticket, [&vm, result = import.result, evaluated = import.evaluated](DeferredWorkTimer::Ticket&) {
        ModuleLocker moduleLocker;
        if (evaluated && isHeldUpByOtherThread(vm, ModuleThreadsInternal::rootOfCycle(evaluated), ModuleThreadsInternal::WhichClaims::All))
            result->fulfill(vm, jsUndefined());
        else
            result->reject(vm, createError(result->realm(), "Deadlock: the imported module cannot finish while every other thread is blocked. Use asyncJoin() instead of join()"_s));
    });
}

static JSCellButterfly* boxContextOfImportJob(VM& vm, JSValue context)
{
    JSCellButterfly* box = JSCellButterfly::create(vm, CopyOnWriteArrayWithContiguous, 2);
    box->setIndex(vm, 0, context);
    return box;
}

void ModuleEntryPoint::willLoad(JSGlobalObject* globalObject, const Identifier& specifier)
{
    ModuleLocker locker;
    auto& entryPoint = globalObject->moduleLoader()->m_entryPoint;
    // A reload has the same one.
    if (!entryPoint) {
        entryPoint = makeUnique<ModuleEntryPoint>();
        entryPoint->m_specifier = specifier.impl();
        entryPoint->m_key = specifier.impl();
    }
    entryPoint->m_state = State::Loading;
}

void ModuleEntryPoint::didStartLoad(JSGlobalObject* globalObject, JSPromise* load)
{
    // A load can succeed without it, if the program has replaced the way in which it is started.
    auto didSettle = [load](JSGlobalObject* globalObject) {
        ModuleLocker locker;
        globalObject->moduleLoader()->m_entryPoint->stopLoading(load && load->status() == JSPromise::Status::Fulfilled ? State::Begun : State::Failed);
    };
    if (load && load->status() == JSPromise::Status::Pending)
        ModuleThreadsInternal::whenSettled(globalObject, load, WTF::move(didSettle));
    else
        didSettle(globalObject);
}

void ModuleEntryPoint::didResolve(VM& vm, JSModuleLoader* loader, const Identifier& specifier, const Identifier& key)
{
    ModuleEntryPoint* entryPoint = loader->m_entryPoint.get();
    if (entryPoint && entryPoint->m_specifier == specifier.impl() && entryPoint->m_state == State::Loading && !vm.isThreadVM())
        entryPoint->m_key = key.impl();
}

// On any thread, because the program can start it there on purpose, with Module.runMain().
void ModuleEntryPoint::willEvaluate(JSModuleLoader* loader, const Identifier& key)
{
    ModuleEntryPoint* entryPoint = loader->m_entryPoint.get();
    if (!entryPoint || entryPoint->m_state == State::Begun)
        return;
    ModuleLocker locker;
    if (entryPoint->m_key == key.impl())
        entryPoint->stopLoading(State::Begun);
}

bool ModuleEntryPoint::is(AbstractModuleRecord* record)
{
    JSModuleLoader* loader = record->moduleLoader();
    if (!loader || !loader->m_entryPoint || loader->m_entryPoint->m_key != record->moduleKey().impl())
        return false;
#if ENABLE(AOT)
    if (record->inherits<AOT::ModuleRecord>())
        return true;
#endif
    // The file can be imported as text too.
    ModuleRegistryEntry* entry = loader->getRegisteredMayBeNull(record->moduleKey(), ScriptFetchParameters::Type::JavaScript);
    return entry && entry->recordOfAnyThread() == record;
}

void ModuleEntryPoint::stopLoading(State state)
{
    if (m_state != State::Begun)
        m_state = state;
    for (auto& waiter : std::exchange(m_waiters, { }))
        waiter();
}

bool ModuleEntryPoint::isWithheld(VM& vm, JSModuleLoader* loader)
{
    return vm.isThreadVM() && loader && loader->m_entryPoint && loader->m_entryPoint->m_state.load(std::memory_order_acquire) != State::Begun;
}

bool ModuleEntryPoint::withholds(VM& vm, JSModuleLoader* loader, const Identifier& key)
{
    ModuleLocker locker;
    return isWithheld(vm, loader) && loader->m_entryPoint->m_key == key.impl();
}

bool ModuleEntryPoint::withholds(VM& vm, AbstractModuleRecord* record)
{
    HashSet<AbstractModuleRecord*> seen;
    return withholds(vm, record, seen);
}

bool ModuleEntryPoint::withholds(VM& vm, AbstractModuleRecord* start, HashSet<AbstractModuleRecord*>& seen)
{
    if (!isWithheld(vm, start->moduleLoader()))
        return false;
    Vector<AbstractModuleRecord*, 16> work { start };
    while (!work.isEmpty()) {
        auto* module = dynamicDowncast<CyclicModuleRecord>(work.takeLast());
        if (!module || module->status() > CyclicModuleRecord::Status::Linked || !seen.add(module).isNewEntry)
            continue;
        if (is(module))
            return true;
#if ENABLE(AOT)
        if (auto* compiled = dynamicDowncast<AOT::ModuleRecord>(module); compiled && compiled->importsWithheldEntryPoint(seen))
            return true;
#endif
        for (auto& loaded : module->loadedModules().values())
            work.append(loaded.m_module.get());
    }
    return false;
}

bool ModuleEntryPoint::tryMoveEvaluationToMainThread(JSGlobalObject* globalObject, JSPromise* result, AbstractModuleRecord* record, JSValue context)
{
    VM& vm = globalObject->vm();
    if (!withholds(vm, record))
        return false;
    context = boxContextOfImportJob(vm, context);
    return tryMoveImportJobToMainThread(globalObject, InternalMicrotask::ModuleLoadLinkEvaluateSettled, std::to_underlying(JSPromise::Status::Fulfilled), result, record, context);
}

// Not through a promise of the main thread, whose reactions would wait for the body, and so for a join() in it.
JSPromise* ModuleEntryPoint::whenBegun(JSGlobalObject* globalObject, JSModuleLoader* loader)
{
    VM& vm = globalObject->vm();
    ModuleEntryPoint& entryPoint = *loader->m_entryPoint;
    JSPromise* result = JSPromise::create(vm, globalObject->promiseStructure());
    result->markAsHandled();
    if (entryPoint.m_state == State::Failed)
        result->reject(vm, createError(globalObject, "Cannot import the entry point: it failed to load on the main thread"_s));
    else if (entryPoint.m_state == State::Begun)
        result->fulfill(vm, jsUndefined());
    else {
        auto ticket = vm.deferredWorkTimer->addPendingWork(DeferredWorkTimer::WorkType::ImminentlyScheduled, vm, result, { });
        // If the load has failed, the caller comes here again.
        entryPoint.m_waiters.append([&vm, ticket, result, imports = AwaitedImports::add(vm, { result, nullptr, ticket })] {
            if (!imports->remove(result))
                return;
            vm.deferredWorkTimer->scheduleWorkSoonIfActive(ticket, [&vm, result](DeferredWorkTimer::Ticket&) {
                result->fulfill(vm, jsUndefined());
            });
        });
    }
    return result;
}

JSPromise* settleOnCurrentThread(JSGlobalObject* globalObject, JSPromise* promise, CyclicModuleRecord* evaluated)
{
    VM& vm = globalObject->vm();
    if (promise->status() != JSPromise::Status::Pending)
        return promise;

    JSPromise* result = JSPromise::create(vm, globalObject->promiseStructure());
    auto settle = [promise, result](VM& vm) {
        if (promise->status() == JSPromise::Status::Fulfilled)
            result->fulfill(vm, promise->result());
        else
            result->reject(vm, promise->result());
    };
    // A ticket keeps the module alive and tells the host that work is left, so the main thread only gets one when there is some.
    // Only the tickets of a host can be added from another thread.
    if (!vm.isThreadVM() && vm.deferredWorkTimer->onAddPendingWork) {
        ModuleThreadsInternal::whenSettledForFollower(globalObject, promise, [home = &vm, promise, result, settle](JSGlobalObject* globalObject) {
            if (&globalObject->vm() == home)
                return settle(*home);
            auto ticket = home->deferredWorkTimer->addPendingWork(DeferredWorkTimer::WorkType::AtSomePoint, *home, result, { promise });
            home->deferredWorkTimer->scheduleWorkSoonIfActive(ticket, [home, settle](DeferredWorkTimer::Ticket&) {
                settle(*home);
            });
        }, result);
        return result;
    }
    // A top-level await that never ends does not keep the process alive. Running threads do.
    auto type = vm.isThreadVM() ? DeferredWorkTimer::WorkType::ImminentlyScheduled : DeferredWorkTimer::WorkType::AtSomePoint;
    Vector<JSCell*> cells { promise };
    if (evaluated)
        cells.append(evaluated);
    auto ticket = vm.deferredWorkTimer->addPendingWork(type, vm, result, WTF::move(cells));
    RefPtr<AwaitedImports> imports;
    if (vm.groupMember()->thread)
        imports = AwaitedImports::add(vm, { result, evaluated, ticket });
    ModuleThreadsInternal::whenSettledForFollower(globalObject, promise, [home = &vm, threadID = JSThread::currentID(vm), ticket = WTF::move(ticket), imports = WTF::move(imports), result, settle](JSGlobalObject* globalObject) {
        if (imports && !imports->remove(result))
            return;
        bool isHome = &globalObject->vm() == home && JSThread::currentID(*home) == threadID;
        if (isHome)
            settle(*home);
        home->deferredWorkTimer->scheduleWorkSoonIfActive(ticket, [home, isHome, settle](DeferredWorkTimer::Ticket&) {
            if (!isHome)
                settle(*home);
        });
    }, result);
    return result;
}

JSValue contextOfImportJob(VM& vm, JSPromise* awaited, JSValue context)
{
    if (awaited->status() != JSPromise::Status::Pending || vm.isThreadVM() || !vm.deferredWorkTimer->onAddPendingWork)
        return context;
    return boxContextOfImportJob(vm, context);
}

bool tryMoveImportJobToMainThread(JSGlobalObject* globalObject, InternalMicrotask task, uint8_t payload, JSValue importPromise, JSValue resolution, JSValue& context)
{
    auto* box = dynamicDowncast<JSCellButterfly>(context);
    if (!box)
        return false;
    context = box->get(0);
    VM& vm = globalObject->vm();
    if (!vm.isThreadVM())
        return false;
    box->setIndex(vm, 1, resolution);
    VM& root = vm.rootVM();
    auto ticket = root.deferredWorkTimer->addPendingWork(DeferredWorkTimer::WorkType::AtSomePoint, root, asObject(importPromise), { box });
    root.deferredWorkTimer->scheduleWorkSoonIfActive(ticket, [&root, task, payload, importPromise, box](DeferredWorkTimer::Ticket&) {
        asObject(importPromise)->realm()->queueMicrotask(root, task, payload, importPromise, box->get(1), box->get(0));
    });
    return true;
}

bool canLoadModuleDirectly([[maybe_unused]] JSGlobalObject* globalObject, [[maybe_unused]] const Identifier& key)
{
#if ENABLE(AOT)
    if (globalObject->vm().hasCompiledCode())
        return AOT::ModuleRecord::canLoadDirectly(globalObject, key);
#endif
    return true;
}

bool loadsModulesDirectly(JSGlobalObject* globalObject, const Identifier& key)
{
    return globalObject->vm().isThreadVM() && canLoadModuleDirectly(globalObject, key);
}

void importModuleDirectly(JSGlobalObject* globalObject, JSModuleLoader* loader, JSPromise* result, const Identifier& key, const String& referrer, RefPtr<ScriptFetchParameters>&& parameters, RefPtr<ScriptFetcher>&& fetcher, bool deferred, int64_t referrerAsyncOrder, AbstractModuleRecord* root)
{
    using namespace ModuleThreadsInternal;
    VM& vm = globalObject->vm();
    JSPromise* namespacePromise = JSPromise::create(vm, globalObject->promiseStructure());
    namespacePromise->performPromiseThenWithInternalMicrotask(vm, InternalMicrotask::ImportModuleNamespace, result, jsUndefined());
    continueDirectImportAfter(globalObject, fulfilledPromise(globalObject), adoptRef(*new DirectLoad(loader, key, referrer, WTF::move(parameters), WTF::move(fetcher), root)), ModuleLoaderPayload::create(vm, namespacePromise, deferred, referrerAsyncOrder));
}

void provideFetchDirectly(JSGlobalObject* globalObject, JSModuleLoader* loader, const Identifier& key, ScriptFetchParameters::Type type, JSValue moduleData)
{
    using namespace ModuleThreadsInternal;
    auto scope = DECLARE_THROW_SCOPE(globalObject->vm());
    AbstractModuleRecord* record = findRecord(globalObject, loader, key, type);
    RETURN_IF_EXCEPTION(scope, void());
    if (record)
        return;
    JSPromise* made = loader->makeModule(globalObject, key, moduleData);
    RETURN_IF_EXCEPTION(scope, void());
    registerOutcome(globalObject, loader, key, type, made);
}

AbstractModuleRecord* requireModuleDirectly(JSGlobalObject* globalObject, JSModuleLoader* loader, const Identifier& key, AbstractModuleRecord* root)
{
    using namespace ModuleThreadsInternal;
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    VM::SynchronousModuleQueueScope queue(vm);
    // They belong to other loads.
    auto requeueStepsNotDrained = makeScopeExit([&] {
        auto& steps = vm.synchronousModuleQueue()->tasks;
        for (auto& step : steps)
            globalObject->queueMicrotask(vm, step.task, step.payload, step.arg0, step.arg1, step.arg2, step.arg3);
        steps.shrink(0);
    });

    MarkedArgumentBuffer unboundRecords;
    AbstractModuleRecord* record = adoptRef(*new DirectLoad(loader, key, String(), nullptr, nullptr, root))->run(globalObject, unboundRecords);
    RETURN_IF_EXCEPTION(scope, nullptr);
    // Other threads may have loaded more of its imports since this one looked.
    if (!record || ModuleEntryPoint::withholds(vm, record))
        return nullptr;
    record->link(globalObject, nullptr);
    RETURN_IF_EXCEPTION(scope, nullptr);
    waitForEvaluationByOtherThreads(globalObject, record);
    RETURN_IF_EXCEPTION(scope, nullptr);
    if (auto* module = dynamicDowncast<CyclicModuleRecord>(record); module && module->status() == Status::Evaluating)
        return module->hasTLA() ? nullptr : module;
    // The main thread has a load of its own under way, which evaluates the graph in its turn.
    if (!vm.isThreadVM()) {
#if ENABLE(AOT)
        if (auto* compiled = dynamicDowncast<AOT::ModuleRecord>(record))
            compiled->waitForImportsOnOtherThreads();
        RETURN_IF_EXCEPTION(scope, nullptr);
#endif
        bool isReady = record->readyForSyncExecution();
        RETURN_IF_EXCEPTION(scope, nullptr);
        if (!isReady)
            return nullptr;
    }

    JSPromise* promise = record->evaluate(globalObject);
    RETURN_IF_EXCEPTION(scope, nullptr);
    promise->markAsHandled();
    JSModuleLoader::drainSynchronousModuleQueue(globalObject);
    RETURN_IF_EXCEPTION(scope, nullptr);
    if (promise->status() == JSPromise::Status::Rejected)
        throwException(globalObject, scope, promise->result());
    return promise->status() == JSPromise::Status::Fulfilled ? record : nullptr;
}

} // namespace JSC
