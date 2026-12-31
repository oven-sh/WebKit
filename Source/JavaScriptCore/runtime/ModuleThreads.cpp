/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ModuleThreads.h"

#if ENABLE(AOT)
#include "AOTAsyncResumption.h"
#include "AOTModuleRecord.h"
#include "AOTModules.h"
#endif
#include "AsyncContextSwapScope.h"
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
#include "ThreadReactions.h"
#include "ThreadScheduler.h"
#include "TopExceptionScope.h"
#include "VMEntryRecord.h"
#include "VMInlines.h"
#include <wtf/NeverDestroyed.h>
#include <wtf/Scope.h>
#include <wtf/text/MakeString.h>

namespace JSC {

namespace ModuleThreadsInternal {

using Record = ModuleClaim::Record;
using Status = CyclicModuleRecord::Status;

// An import is given up first, because that does not show anybody a module that is half evaluated.
static constexpr Seconds periodOfDeadlockCheckForImports = 50_ms;
static constexpr Seconds periodOfDeadlockCheckForClaims = 250_ms;
// The owner of a claim can itself be waiting for a Thread of the waiter's carrier.
static constexpr Seconds longestWaitWithoutSwitch = 50_ms;

// A thread that is blocked, for a claim or in join().
static const void* ownerFor(VM& vm)
{
    if (!vm.isThreadVM())
        return &vm;
    RELEASE_ASSERT(vm.groupMember()->thread);
    return vm.groupMember()->thread;
}

static std::atomic<bool> mayHaveHiddenCycles;

// Of the waits that form a cycle, one with the highest of these ends.
enum class GivesWay : uint8_t {
    // A link that would meet records that are half linked.
    AsLastResort,
    // It goes on with an unfinished module.
    AsCyclicImport,
    // Its link runs inside the awaited one, as it would on one thread.
    AsLink,
    // See DeferredUseScope.
    AsDeferredUse,
};

static GivesWay howLinkGivesWay(CyclicModuleRecord*);

struct Wait {
    const void* owner;
    Record* claim;
    RefPtr<ThreadWaiter> waiter;
    GivesWay givesWay;
};

struct PostponedEnd {
    VMGroup* group;
    CyclicModuleRecord* module;
    // Pending: it is the module's wait for its imports that has ended.
    JSPromise::Status status;
    JSValue result;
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
    void didEndClaimOfRecord(VM&, Record&);
    bool givesWay(VM&);
    GivesWay howWaitGivesWay(VM& vm, GivesWay usual) { return givesWay(vm) ? GivesWay::AsDeferredUse : usual; }
    void wakeThreadThatGivesWayTo(VM&, GivesWay own);
    bool waitsFor(const void* first, VM& last, GivesWay ofLast);
    void wake(Record*);
    Vector<Record*, 4> unfinishedOf(VM&, const void* key);
    bool canWaitFor(VM&, Record*, GivesWay = GivesWay::AsCyclicImport);
    bool waitFor(VM&, const void* key, Locker<Lock>&, bool& isCyclic, bool mayHoldLoaderStep = true, CyclicModuleRecord* toLink = nullptr);
    Record* add(VM&, const void* key, UniquedStringImpl* name);
    Record* keep(VM&, Record*);

    Lock lock;
    // Those that have not ended, in the order in which they were made.
    Vector<Ref<Record>> records;
    // Those that have ended before the rest of their cycle.
    HashMap<const void*, Vector<Ref<Record>, 1>> endedByKey;
    // The same for the claims of records, with mayHaveHiddenCycles. Each module is in the earlierMembers of a claim that has not ended.
    HashMap<CyclicModuleRecord*, Ref<Record>> endedBeforeCycle;
    Vector<Wait> waits;
    // The owner and the innermost claim of each DeferredUseScope whose module leads back to its thread.
    Vector<std::pair<const void*, Record*>> deferredUses;
    // By owner. Unlike a wait, which ends when it is woken, this lasts until the thread goes on.
    HashMap<const void*, Ref<Record>> awaitedBySleepers;
    Vector<PostponedEnd> postponedEnds;
    Vector<Ref<Record>> kept;
    // Those of them that stand for other claims, by a hash of the outer claim and the first order. They never change.
    HashMap<const void*, Vector<Ref<Record>, 1>> keptCopies;
};

static Record* claimThatStartedThread(VM& vm)
{
    JSThread* thread = vm.groupMember()->thread;
    return thread ? thread->moduleClaim() : nullptr;
}

static bool isInAsyncEvaluation(Record* claim, int64_t order)
{
    for (Record* each = claim; each; each = each->outer.get()) {
        if (each->asyncOrders.contains(order))
            return true;
    }
    return false;
}

static bool wasStartedInAsyncEvaluation(VM& vm, int64_t order)
{
    return isInAsyncEvaluation(claimThatStartedThread(vm), order);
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

void Claims::didEndClaimOfRecord(VM& vm, Record& ended)
{
    auto members = std::exchange(ended.earlierMembers, { });
    Record* importer = ended.outer.get();
    while (importer && importer->owner == ownerFor(vm) && !importer->beganModule)
        importer = importer->outer.get();
    if (ended.module->status() != Status::Evaluating || vm.exceptionForInspection() || !importer || importer->owner != ownerFor(vm)) {
        for (CyclicModuleRecord* member : members)
            endedBeforeCycle.remove(member);
        return;
    }
    endedBeforeCycle.set(ended.module, Ref { ended });
    importer->earlierMembers.appendVector(members);
    importer->earlierMembers.append(ended.module);
    importer->protectedModules.appendVector(std::exchange(ended.protectedModules, { }));
}

static const void* threadJoinedBy(const void* owner, VM& root)
{
    return owner == &root ? ThreadCarrier::of(root).modules.joinedByRoot.get() : static_cast<const JSThread*>(owner)->joined();
}

// If this thread's wait has closed a cycle, that thread finds it when it looks again.
void Claims::wakeThreadThatGivesWayTo(VM& vm, GivesWay own)
{
    HashSet<const void*> seen;
    size_t found = notFound;
    const void* each = ownerFor(vm);
    while (each && seen.add(each).isNewEntry) {
        size_t index = waits.findIf([&](auto& wait) { return wait.owner == each; });
        if (index != notFound && waits[index].givesWay > own) {
            // Of cyclic imports the first, which is in the link that this thread waits for.
            if (found == notFound || waits[index].givesWay > waits[found].givesWay || waits[index].givesWay == GivesWay::AsDeferredUse)
                found = index;
        }
        each = index == notFound ? threadJoinedBy(each, vm.rootVM()) : waits[index].claim->owner;
    }
    if (each != ownerFor(vm) || found == notFound)
        return;
    waits[found].waiter->wake();
    waits.removeAt(found);
}

bool Claims::givesWay(VM& vm)
{
    return !deferredUses.isEmpty() && deferredUses.contains(std::pair { ownerFor(vm), innermostOwnedBy(vm) });
}

bool Claims::waitsFor(const void* first, VM& last, GivesWay ofLast)
{
    HashSet<const void*> seen;
    VM& root = last.rootVM();
    for (const void* each = first; each && seen.add(each).isNewEntry;) {
        if (auto wait = std::ranges::find(waits, each, &Wait::owner); wait != waits.end())
            each = wait->givesWay > ofLast ? nullptr : wait->claim->owner;
        else
            each = threadJoinedBy(each, root);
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

bool Claims::canWaitFor(VM& vm, Record* claim, GivesWay usual)
{
    return claim->owner != ownerFor(vm) && !wasStartedIn(vm, claim) && !waitsFor(claim->owner, vm, howWaitGivesWay(vm, usual)) && !claim->threadsThatGaveUp.contains(JSThread::currentID(vm));
}

// The next Thread would run, and allocate, with collections deferred too.
static bool shouldKeepCarrier(VM& vm, const Record& awaited)
{
    ThreadCarrier& carrier = ThreadCarrier::of(vm);
    return vm.isThreadVM() && awaited.vmOfOwner != &vm && carrier.currentThreadDefersCollections() && !carrier.areCollectionsDeferredByOthers();
}

bool Claims::waitFor(VM& vm, const void* key, Locker<Lock>& locker, bool& isCyclic, bool mayHoldLoaderStep, CyclicModuleRecord* toLink)
{
    // One for all rounds, since any join() ends a round.
    MonotonicTime timeToSwitch;
    for (bool didWait = false; ; didWait = true) {
        GivesWay usual = GivesWay::AsCyclicImport;
        if (toLink && unfinishedOf(vm, key).containsIf([&](Record* claim) { return claim->owner != ownerFor(vm); })) {
            // The caller's ModuleLocker keeps the other links where they are.
            DropLockForScope dropLock(locker);
            usual = howLinkGivesWay(toLink);
        }
        auto unfinished = unfinishedOf(vm, key);
        isCyclic = unfinished.containsIf([&](Record* claim) {
            return claim->key == key;
        });
        auto awaited = std::ranges::find_if(unfinished, [&](Record* claim) {
            return canWaitFor(vm, claim, usual);
        });
        if (awaited == unfinished.end()) {
            // It throws without having seen the module, so its own does not join that one's cycle.
            if (givesWay(vm))
                return didWait;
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
        waits.append({ ownerFor(vm), *awaited, waiter.ptr(), howWaitGivesWay(vm, usual) });
        wakeThreadThatGivesWayTo(vm, waits.last().givesWay);
        if (mayHoldLoaderStep)
            awaitedBySleepers.set(ownerFor(vm), Ref { **awaited });
        ++ThreadCarrier::numberOfWaitsForModules;
        auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
        bool keepsCarrier = shouldKeepCarrier(vm, **awaited);
        if (keepsCarrier && !timeToSwitch)
            timeToSwitch = MonotonicTime::now() + longestWaitWithoutSwitch;
        bool isDeadlock;
        {
            DropLockForScope dropLock(locker);
            if (keepsCarrier) [[unlikely]]
                waiter->waitWithoutSwitch(timeToSwitch);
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
// The orders also stand for a claim that has some and has not ended: a module makes a new one after each await.
Record* Claims::keep(VM& vm, Record* record)
{
    if (!record || record->isKept)
        return record;
    Ref result = *record;
    if (!record->owner || !record->asyncOrders.isEmpty()) {
        Record* outer = keep(vm, record->outer.get());
        // The module has continued on a thread that it started.
        if (std::ranges::all_of(record->asyncOrders, [&](int64_t order) { return isInAsyncEvaluation(outer, order); }))
            return outer;
        auto* key = std::bit_cast<const void*>(std::bit_cast<uintptr_t>(outer) + 2 * static_cast<uintptr_t>(record->asyncOrders.first() + 1));
        auto& similar = keptCopies.add(key, Vector<Ref<Record>, 1> { }).iterator->value;
        for (auto& each : similar) {
            if (each->group == vm.group() && each->outer == outer && each->asyncOrders == record->asyncOrders)
                return each.ptr();
        }
        result = adoptRef(*new Record());
        result->asyncOrders = record->asyncOrders;
        result->outer = outer;
        similar.append(result);
    }
    result->group = vm.group();
    result->isKept = true;
    kept.append(WTF::move(result));
    return kept.last().ptr();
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
    record->vmOfOwner = &vm;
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
static NEVER_INLINE CyclicModuleRecord* findUnfinished(VM& vm, CyclicModuleRecord* start, const ScopedLambda<bool(CyclicModuleRecord*)>& function)
{
    HashSet<CyclicModuleRecord*> seen;
    Vector<CyclicModuleRecord*, 16> work { start };
    while (!work.isEmpty()) {
        CyclicModuleRecord* module = work.takeLast();
        if (module->status() < Status::Linked || module->status() == Status::Evaluated || !seen.add(module).isNewEntry)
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
        for (auto& request : module->requestedModulesToLink() | std::views::reverse) {
            auto iterator = module->loadedModules().find(ModuleMapKey { request.m_specifier.impl(), request.type() });
            if (iterator != module->loadedModules().end())
                follow(iterator->value.m_module.get(), request.m_phase == ModulePhase::Defer);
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

// The claim of a module whose status is Evaluating. It has ended if the module only waits for the rest of its cycle.
static RefPtr<Record> claimOfEvaluation(CyclicModuleRecord* module)
{
    if (!module || module->status() != Status::Evaluating)
        return nullptr;
    Claims& claims = Claims::singleton();
    Locker locker { claims.lock };
    for (auto& record : claims.records) {
        if (record->module == module && record->beganModule)
            return record.ptr();
    }
    return claims.endedBeforeCycle.get(module);
}

// The module if it is claimed, or else the nearest one of its cycle that is.
static CyclicModuleRecord* claimedMemberOfCycle(CyclicModuleRecord* module)
{
    RefPtr claim = claimOfEvaluation(module);
    Locker locker { Claims::singleton().lock };
    for (Record* each = claim.get(); each; each = each->outer.get()) {
        if (each->module)
            return each->module;
    }
    return nullptr;
}

class GraphNode {
public:
    GraphNode(AnyModule module)
        : m_module(module)
    {
#if ENABLE(AOT)
        if (m_module.compiled && data().isUncompiledCode())
            m_module = { m_module.compiled->boundUncompiledRecord(id()) };
        if (auto* compiled = dynamicDowncast<AOT::ModuleRecord>(m_module.record))
            m_module = compiled->asAnyModule();
        if (m_module.compiled && !data().isESModuleOfProgram())
            m_module = { };
        if (m_module.compiled)
            m_module.record = m_module.compiled->recordIfExists(id());
#endif
    }

    CyclicModuleRecord* record() const { return dynamicDowncast<CyclicModuleRecord>(m_module.record); }

    const void* key() const
    {
#if ENABLE(AOT)
        if (m_module.compiled)
            return &data();
#endif
        return m_module.record;
    }

    // Linked until it begins, and Evaluated once its cycle has ended.
    Status status() const
    {
        Status status = record() ? record()->status() : Status::Evaluated;
#if ENABLE(AOT)
        if (m_module.compiled)
            status = static_cast<Status>(std::min(m_module.compiled->status(id()), AOT::ModuleStatus::Evaluated));
#endif
        if (status >= Status::EvaluatingAsync && record() && record()->cycleRoot())
            return record()->isSCCEvaluated() ? Status::Evaluated : Status::EvaluatingAsync;
        return std::max(status, Status::Linked);
    }

    bool hasTopLevelAwait() const
    {
#if ENABLE(AOT)
        if (m_module.compiled)
            return data().hasTopLevelAwait();
#endif
        return record()->hasTLA();
    }

    bool isCycleToThisThread(VM& vm) const
    {
        if (status() == Status::EvaluatingAsync)
            return record() && isClaimed(record()) && !ModuleClaim::wouldWaitFor(vm, record());
        if (CyclicModuleRecord* claimed = claimedMemberOfCycle(record()))
            return !ModuleClaim::wouldWaitFor(vm, claimed);
#if ENABLE(AOT)
        if (m_module.compiled && status() == Status::Evaluating)
            return !m_module.compiled->wouldWaitForOtherThreads(id());
#endif
        return false;
    }

    // For the claim that evaluation would wait for, so that a deadlock has to be found only once.
    bool waitForClaim(VM& vm) const
    {
        const void* key = record();
#if ENABLE(AOT)
        Identifier name = m_module.compiled ? m_module.compiled->nameOfClaim(id()) : Identifier();
        if (m_module.compiled)
            key = name.impl();
#endif
        return ModuleClaim::wouldWaitFor(vm, record()) && ModuleClaim::wouldWaitFor(vm, key) && ModuleClaim::waitFor(vm, key);
    }

    void forEachImport(const ScopedLambda<void(GraphNode, bool isDeferred)>& visit) const
    {
#if ENABLE(AOT)
        if (m_module.compiled) {
            if (status() == Status::Linked && m_module.compiled->isMocked(id()))
                return;
            for (auto& request : m_module.compiled->table().imports(id()))
                visit(AnyModule { nullptr, m_module.compiled, request.targetModule().index() }, request.isDeferred);
            return;
        }
#endif
        for (auto& request : record()->requestedModulesToLink()) {
            if (AbstractModuleRecord* prelinked = record()->isPrelinked() ? record()->prelinkedRequestedModule(request) : nullptr)
                visit(AnyModule { prelinked }, request.m_phase == ModulePhase::Defer);
            else if (auto iterator = record()->loadedModules().find(ModuleMapKey { request.m_specifier.impl(), request.type() }); iterator != record()->loadedModules().end())
                visit(AnyModule { iterator->value.m_module.get() }, request.m_phase == ModulePhase::Defer);
        }
    }

private:
#if ENABLE(AOT)
    AOT::ModuleID id() const { return AOT::ModuleID(m_module.index); }
    const AOT::ModuleData& data() const { return m_module.compiled->data(id()); }
#endif

    AnyModule m_module;
};

enum class Walk : uint8_t { WhatWouldBegin, RestOfEvaluation, EveryImport };

// Whether the function returns true for one of the unfinished modules that the walk comes to, which include those that it starts at.
static bool leadsTo(const Vector<GraphNode, 16>& starts, Walk walk, const ScopedLambda<bool(GraphNode)>& function)
{
    // The flag is for the modules that GatherAsynchronousTransitiveDependencies only passes.
    Vector<std::pair<GraphNode, bool>, 16> work;
    std::array<HashSet<const void*>, 2> seen;
    auto add = [&](GraphNode module, bool isPassed) {
        Status status = module.status();
        if (status == Status::Evaluated || (isPassed && status == Status::Evaluating))
            return;
        isPassed = isPassed && !module.hasTopLevelAwait();
        if (seen[isPassed].add(module.key()).isNewEntry)
            work.append({ module, isPassed });
    };
    for (GraphNode start : starts)
        add(start, false);
    while (!work.isEmpty()) {
        auto [module, isPassed] = work.takeLast();
        if (!isPassed && function(module))
            return true;
        bool hasBegun = !isPassed && module.status() != Status::Linked;
        if (hasBegun && (walk == Walk::WhatWouldBegin || (walk == Walk::RestOfEvaluation && module.status() != Status::Evaluating)))
            continue;
        module.forEachImport([&](GraphNode imported, bool isDeferred) {
            if (walk == Walk::EveryImport)
                add(imported, false);
            else if (!hasBegun || !isDeferred)
                add(imported, isPassed || isDeferred);
        });
        if (RefPtr claim = claimOfEvaluation(module.record())) {
            for (AbstractModuleRecord* gathered : claim->gathered)
                add(AnyModule { gathered }, false);
        }
    }
    return false;
}

static GivesWay howLinkGivesWay(CyclicModuleRecord* root)
{
    bool meetsHalfLinked = leadsTo({ GraphNode(AnyModule { root }) }, Walk::EveryImport, [](GraphNode module) {
        return module.record() && module.record()->status() == Status::Linking;
    });
    return meetsHalfLinked ? GivesWay::AsLastResort : GivesWay::AsLink;
}

static bool evaluationComesTo(std::span<CyclicModuleRecord* const> modules, GraphNode target)
{
    Vector<GraphNode, 16> starts;
    for (CyclicModuleRecord* module : modules)
        starts.append(AnyModule { module });
    return leadsTo(starts, Walk::RestOfEvaluation, [&](GraphNode each) {
        return each.key() == target.key();
    });
}

// findUnfinished() follows the deferred imports of a member of a cycle that has run, and those of compiled modules to code from disk.
static bool isOnlyDeferred(CyclicModuleRecord* start, CyclicModuleRecord* module)
{
    if (!mayHaveHiddenCycles.load() || module->status() != Status::Evaluating || GraphNode(AnyModule { start }).status() == Status::Evaluated)
        return false;
    return !evaluationComesTo(singleElementSpan(start), AnyModule { module });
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
        if (importer->status() == Status::Evaluating)
            postponeEnd(vm, importer, JSPromise::Status::Pending, jsUndefined());
    }
}

static void executeReadyModule(JSGlobalObject* globalObject, CyclicModuleRecord* module)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    module->setIsReadyToExecute(false);
    auto didExecute = makeScopeExit([&] {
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

// Executes the module if it is ready, and then the importers as they become ready. A thread that needs one of them sooner
// executes that one only, so that this thread keeps the rest of its graph.
static void executeReadyModulesFrom(JSGlobalObject* globalObject, CyclicModuleRecord* first)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    EnsureStillAliveScope keepImportersAlive(first);

    HashSet<CyclicModuleRecord*> seen;
    Vector<std::pair<int64_t, CyclicModuleRecord*>, 8> heap { { 0, first } };
    while (!heap.isEmpty()) {
        std::ranges::pop_heap(heap, std::greater { });
        CyclicModuleRecord* module = heap.takeLast().second;
        if (module->isReadyToExecute())
            executeReadyModule(globalObject, module);
        else if (module->status() == Status::EvaluatingAsync && !module->hasTLA())
            ModuleClaim::waitFor(vm, module);
        RETURN_IF_EXCEPTION(scope, void());
        if (!module->hasTLA() && isClaimed(module))
            postponeEnd(vm, module, JSPromise::Status::Pending, jsUndefined());
        if (module->status() != Status::Evaluated || module->evaluationError())
            continue;

        for (auto& parent : module->asyncParentModules()) {
            auto* importer = uncheckedDowncast<CyclicModuleRecord>(parent.get());
            if (*importer->pendingAsyncDependencies() || importer->status() == Status::Evaluating || !seen.add(importer).isNewEntry)
                continue;
            auto order = importer->asyncEvaluationOrder();
            heap.append({ order.hasOrder() ? order.order() : 0, importer });
            std::ranges::push_heap(heap, std::greater { });
        }
    }
#if ENABLE(AOT)
    if (vm.hasCompiledCode())
        RELEASE_AND_RETURN(scope, AOT::ModuleRecord::didEvaluateModulesInJob(globalObject));
#endif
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
    ThreadReactions::WhoeverSettlesScope anywhere { vm };
    promise->performPromiseThen(vm, globalObject, handler, handler, JSPromise::create(vm, globalObject->promiseStructure()));
}

// The same for a function that sees to it that the follower is settled. anyModuleAwaits() finds that in the context.
static void whenSettledForFollower(JSGlobalObject* globalObject, JSPromise* promise, Function<void(JSGlobalObject*)>&& function, JSPromise* follower)
{
    VM& vm = globalObject->vm();
    JSFunction* handler = createHandler(globalObject, WTF::move(function), promise, follower);
    JSCellButterfly* box = JSCellButterfly::create(vm, CopyOnWriteArrayWithContiguous, 1);
    box->setIndex(vm, 0, follower);
    ThreadReactions::WhoeverSettlesScope anywhere { vm };
    promise->performPromiseThenWithContext(vm, globalObject, handler, handler, JSPromise::create(vm, globalObject->promiseStructure()), box);
}

// Fetches a module and all that it imports, depth first. Where the host answers with a pending promise, run() returns, and
// a later call goes on from there. What a call has found is in the records by then.
class DirectLoad final : public ThreadSafeRefCounted<DirectLoad> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(DirectLoad);
public:
    DirectLoad(JSModuleLoader* loader, const Identifier& key, const String& referrer, RefPtr<ScriptFetchParameters>&& parameters, RefPtr<ScriptFetcher>&& fetcher, ModulePhase phase, AbstractModuleRecord* root)
        : m_loader(loader)
        , m_request { key, WTF::move(parameters), phase }
        , m_referrer(referrer)
        , m_fetcher(WTF::move(fetcher))
        , m_root(root)
    {
    }

    // Null if it has thrown, or if it waits for pending(). The caller keeps loader(), root(), pending() and what it gets in
    // `unboundRecords` alive until the next call.
    AbstractModuleRecord* run(JSGlobalObject*, MarkedArgumentBuffer& unboundRecords, JSValue asyncContextOfRootFetch = { });

    // A registry hit never reaches the host. As in loadModule(), this is called during the request, whose maker may be trusted.
    void checkAccessToRegisteredRoot(JSGlobalObject*);

    JSModuleLoader* loader() const { return m_loader; }
    ModulePhase phase() const { return m_request.m_phase; }
    AbstractModuleRecord* root() const { return m_root; }
    JSPromise* pending() const { return m_pending; }

private:
    using Request = AbstractModuleRecord::ModuleRequest;

    AbstractModuleRecord* obtainRecord(JSGlobalObject*, const Identifier& key, const Request&, const String& referrer, CyclicModuleRecord* compiledImporter = nullptr, JSValue asyncContextOfFetch = { });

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

    void checkAccessToRoot(JSGlobalObject*, AbstractModuleRecord*);
    bool m_didCheckAccessToRoot { false };
#endif

    JSPromise* m_pending { nullptr };
    Identifier m_pendingKey;
    // Points into a record that the root imports, into a step or to m_request. Only compared.
    const Request* m_pendingRequest { nullptr };
};

// As in hostLoadImportedModule(), a failure of source phase imports says nothing to this request.
static ModuleRegistryEntry* entryForRequest(JSModuleLoader* loader, const Identifier& key, ScriptFetchParameters::Type type, ModulePhase phase)
{
    ModuleRegistryEntry* entry = loader->getRegisteredMayBeNull(key, type);
    if (!entry || !entry->isRequestedAtSourcePhaseOnly())
        return entry;
    if (entry->fetchError() && !entry->recordOfAnyThread()) {
        loader->removeFailedFetchEntry(entry);
        return nullptr;
    }
    entry->setIsRequestedAtSourcePhaseOnly(phase == ModulePhase::Source);
    return entry;
}

static AbstractModuleRecord* findRecord(JSGlobalObject* globalObject, JSModuleLoader* loader, const Identifier& key, ScriptFetchParameters::Type type, ModulePhase phase)
{
    auto scope = DECLARE_THROW_SCOPE(globalObject->vm());
    ModuleRegistryEntry* entry = entryForRequest(loader, key, type, phase);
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
static void registerOutcome(JSGlobalObject* globalObject, JSModuleLoader* loader, const Identifier& key, ScriptFetchParameters::Type type, ModulePhase phase, JSPromise* made)
{
    VM& vm = globalObject->vm();
    ModuleRegistryEntry* entry = entryForRequest(loader, key, type, phase);
    auto status = made->status();
    if (status == JSPromise::Status::Rejected && !entry)
        loader->ensureRegistered(globalObject, key, type)->provideFailure(globalObject, made->result());
    if (status != JSPromise::Status::Fulfilled)
        return;
    auto* record = uncheckedDowncast<AbstractModuleRecord>(made->result());
    if (!entry) {
        entry = loader->ensureRegistered(globalObject, key, type);
        entry->setIsRequestedAtSourcePhaseOnly(phase == ModulePhase::Source);
        entry->provideModule(vm, record);
    } else if (!entry->recordOfAnyThread())
        entry->setRecordOfOtherThread(vm, record);
}

// The main thread only loads directly for a require() that its loader has refused. In a cycle, the refusal stands.
static bool isCycleOfMainThread(VM& vm, JSModuleLoader* loader, const Identifier& key)
{
    if (vm.isThreadVM())
        return false;
    Identifier path = ModuleClaim::pathIn(vm, loader->moduleScope(), key);
    Claims& claims = Claims::singleton();
    Locker locker { claims.lock };
    auto unfinished = claims.unfinishedOf(vm, path.impl());
    return !unfinished.isEmpty() && !unfinished.containsIf([&](Record* claim) {
        return claims.canWaitFor(vm, claim);
    });
}

#if ENABLE(AOT)
void DirectLoad::checkAccessToRoot(JSGlobalObject* globalObject, AbstractModuleRecord* root)
{
    if (root && root->inherits<AOT::ModuleRecord>() && m_loader == globalObject->moduleLoader() && !std::exchange(m_didCheckAccessToRoot, true))
        AOT::ModuleRecord::checkAccessOnRegistryHit(globalObject, m_request.m_specifier, m_referrer);
}
#endif

void DirectLoad::checkAccessToRegisteredRoot([[maybe_unused]] JSGlobalObject* globalObject)
{
#if ENABLE(AOT)
    if (m_root || !globalObject->vm().hasCompiledCode())
        return;
    if (ModuleRegistryEntry* entry = m_loader->getRegisteredMayBeNull(m_request.m_specifier, m_request.type()))
        checkAccessToRoot(globalObject, entry->recordOfAnyThread());
#endif
}

AbstractModuleRecord* DirectLoad::obtainRecord(JSGlobalObject* globalObject, const Identifier& key, const Request& request, const String& referrer, [[maybe_unused]] CyclicModuleRecord* compiledImporter, JSValue asyncContextOfFetch)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    auto type = request.type();
    JSPromise* promise = std::exchange(m_pendingRequest, nullptr) == &request ? m_pending : nullptr;
    m_pending = nullptr;

    AbstractModuleRecord* record = findRecord(globalObject, m_loader, key, type, request.m_phase);
    RETURN_IF_EXCEPTION(scope, nullptr);
    if (record)
        return record;

    // Making the record of a CommonJS module evaluates it.
    ModuleClaim claim { vm, ModuleClaim::pathIn(vm, m_loader->moduleScope(), key) };
    RETURN_IF_EXCEPTION(scope, nullptr);
    record = findRecord(globalObject, m_loader, key, type, request.m_phase);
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
        std::optional<AsyncContextSwapScope> asyncContext;
        if (asyncContextOfFetch)
            asyncContext.emplace(vm, globalObject, asyncContextOfFetch);
        promise = m_loader->fetch(globalObject, identifierToJSValue(vm, key), referrer, request.m_attributes, m_fetcher);
        RETURN_IF_EXCEPTION(scope, nullptr);
    }
    if (!isFulfilled(promise))
        return nullptr;

#if ENABLE(AOT)
    // The host has checked what it fetched.
    m_didCheckAccessToRoot |= &request == &m_request && promise->result().inherits<AOT::ModuleRecord>();
#endif
    if (request.m_phase == ModulePhase::Source) {
        // This entry is not registered, so the failure is only this import's.
        auto* entry = ModuleRegistryEntry::create(vm, m_loader, key, type, m_fetcher);
        entry->setIsRequestedAtSourcePhaseOnly(true);
        JSPromise* failure = JSPromise::create(vm, globalObject->promiseStructure());
        failure->markAsHandled();
        bool hasFailed = m_loader->failLoadWithoutModuleSource(globalObject, entry, promise->result(), failure);
        RETURN_IF_EXCEPTION(scope, nullptr);
        if (hasFailed) {
            throwException(globalObject, scope, failure->result());
            return nullptr;
        }
    }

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
    registerOutcome(globalObject, m_loader, key, type, request.m_phase, promise);
    if (!isFulfilled(promise))
        return nullptr;
    record = m_loader->getRegisteredMayBeNull(key, type)->recordOfAnyThread();
    claim.finish(vm);
    RETURN_IF_EXCEPTION(scope, nullptr);
    return record;
}

AbstractModuleRecord* DirectLoad::run(JSGlobalObject* globalObject, [[maybe_unused]] MarkedArgumentBuffer& unboundRecords, JSValue asyncContextOfRootFetch)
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
        root = obtainRecord(globalObject, m_request.m_specifier, m_request, m_referrer, nullptr, asyncContextOfRootFetch);
        RETURN_IF_EXCEPTION(scope, nullptr);
        if (!root)
            return nullptr;
#if ENABLE(AOT)
        // Another thread may have registered it since the request.
        checkAccessToRoot(globalObject, root);
        RETURN_IF_EXCEPTION(scope, nullptr);
#endif
        m_root = root;
    }
    if (phase() == ModulePhase::Source)
        return root;
    EnsureStillAliveScope keepRootAlive(root);

    HashSet<CyclicModuleRecord*> visited;
    Vector<std::pair<CyclicModuleRecord*, unsigned>, 16> stack;
    Vector<AbstractModuleRecord*, 16> reachedInCompiledProgram;
    auto enter = [&](AbstractModuleRecord* record) {
        if (vm.hasCompiledCode())
            reachedInCompiledProgram.append(record);
        auto* module = dynamicDowncast<CyclicModuleRecord>(record);
        // The main thread also looks for a cycle in what is loaded already.
        if (module && module->status() <= (vm.isThreadVM() ? Status::New : Status::Linked) && visited.add(module).isNewEntry)
            stack.append({ module, 0 });
    };

    enter(root);
    while (!stack.isEmpty()) {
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
            // A load inside one of the steps can have finished this one.
            if (index == steps.size() || (vm.isThreadVM() && compiled->status() > Status::Linked)) {
                stack.removeLast();
                continue;
            }
            Step& step = steps[index];
            if (!step.request)
                step.request = compiled->takeStepOfDirectLoad(step.module);
            RETURN_IF_EXCEPTION(scope, nullptr);
            if (!step.request)
                continue;
            if (isCycleOfMainThread(vm, m_loader, step.request->m_specifier))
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
        auto findImported = [&]() -> AbstractModuleRecord* {
            if (auto found = module->loadedModules().find(ModuleMapKey { request.m_specifier.impl(), request.type() }); found != module->loadedModules().end())
                return found->value.m_module.get();
            return module->isPrelinked() ? module->prelinkedRequestedModule(request) : nullptr;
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
            if (key != m_request.m_specifier && isCycleOfMainThread(vm, m_loader, key))
                return nullptr;
            AbstractModuleRecord* imported = obtainRecord(globalObject, key, request, module->moduleKey().isSymbol() ? emptyString() : String(module->moduleKey().string()));
#if ENABLE(AOT)
            // A file that threw has loaded its own importer, so no later load comes to the error.
            if (auto* compiled = dynamicDowncast<AOT::ModuleRecord>(root); compiled && scope.exception() && !vm.hasPendingTerminationException() && findImported()) {
                ModuleRegistryEntry* entry = m_loader->getRegisteredMayBeNull(key, request.type());
                Step& step = m_stepsOfCompiledModules.find(compiled)->value[stack.first().second - 1];
                if (entry && !entry->recordOfAnyThread() && !compiled->boundUncompiledRecord(step.module))
                    compiled->keepErrorOfDirectLoad(step.module, step.record, scope.exception()->value());
            }
#endif
            RETURN_IF_EXCEPTION(scope, nullptr);
            if (!imported)
                return nullptr;
            if (!findImported())
                module->setImportedModule(globalObject, request, imported);
        }
        if (request.m_phase == ModulePhase::Source)
            continue;
        if (findImported() != root && isCycleOfMainThread(vm, m_loader, findImported()->moduleKey()))
            return nullptr;
        enter(findImported());
    }

    for (CyclicModuleRecord* module : visited) {
        if (module->status() == Status::New)
            module->setStatus(Status::Unlinked);
    }
#if ENABLE(AOT)
    // The loader needs no steps for these.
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
    whenSettled(globalObject, trigger, [load = WTF::move(load), payload](JSGlobalObject* globalObject) {
        VM& vm = globalObject->vm();
        auto scope = DECLARE_THROW_SCOPE(vm);
        ModuleLocker locker;
        MarkedArgumentBuffer unboundRecords;
        // As on the main thread, only the fetch of the root is in the async context of the import() call. A module would keep it.
        JSValue asyncContextOfCall = AsyncContextSwapScope::current(vm, globalObject);
        AsyncContextSwapScope withoutAsyncContext { vm, globalObject, jsUndefined() };
        AbstractModuleRecord* record = load->run(globalObject, unboundRecords, asyncContextOfCall);
        withoutAsyncContext.restoreEarly();
        if (scope.exception()) {
            payload->promise()->rejectWithCaughtException(vm, scope);
            return;
        }
        scope.release();
        if (record && load->phase() == ModulePhase::Source)
            payload->promise()->fulfill(vm, record);
        else if (record)
            load->loader()->continueDynamicImport(globalObject, payload, load->phase(), record, nullptr);
        else
            continueDirectImportAfter(globalObject, settleOnCurrentThread(globalObject, load->pending()), load.copyRef(), payload, unboundRecords);
    }, payload, loader, root, pending, kept);
}

} // namespace ModuleThreadsInternal

Identifier ModuleClaim::pathIn(VM& vm, JSScope* moduleScope, const Identifier& key)
{
    // Every require() asks, and most programs have one loader. It is only compared.
    static constinit Atomic<JSScope*> scopeWithPlainPaths { };
    JSScope* plain = scopeWithPlainPaths.load();
    if (!plain)
        plain = scopeWithPlainPaths.compareExchangeStrong(nullptr, moduleScope);
    if (!plain || plain == moduleScope || key.isSymbol())
        return key;
    String path = tryMakeString(std::bit_cast<uintptr_t>(moduleScope), ':', key.string());
    return path.isNull() ? key : Identifier::fromString(vm, path);
}

void ModuleClaim::acquire(VM& vm, const Identifier& path)
{
    acquire(vm, path.impl(), path.impl());
}

void ModuleClaim::acquireForLink(VM& vm, CyclicModuleRecord* module)
{
    ASSERT(!m_record);
    auto& claims = ModuleThreadsInternal::Claims::singleton();
    Locker locker { claims.lock };
    constexpr bool mayHoldLoaderStep = true;
    claims.waitFor(vm, vm.group(), locker, m_isCyclic, mayHoldLoaderStep, module);
    m_record = claims.add(vm, vm.group(), nullptr);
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
    auto& claims = ModuleThreadsInternal::Claims::singleton();
    Locker locker { claims.lock };
    m_record = claims.add(vm, module, nullptr);
    m_record->module = module;
    m_record->beganModule = module->status() == CyclicModuleRecord::Status::Evaluating && !module->asyncEvaluationOrder().hasOrder();
    ModuleThreadsInternal::noteAsyncOrder(*m_record, module);
}

void ModuleClaim::didGather(AbstractModuleRecord* module)
{
    VMGroup::currentVM()->heap.protect(module);
    m_record->protectedModules.append(module);
    m_record->gathered.append(module);
}

void ModuleClaim::releaseSlow()
{
    auto& own = ThreadCarrier::of(*VMGroup::currentVM()).modules;
    --own.numberOfClaims;
    own.isCached = false;
    Ref ended = *std::exchange(m_record, nullptr);
    // Not under the lock of the claims: lock rule 6 of docs/Threads.md.
    auto unprotectModules = makeScopeExit([&] {
        for (AbstractModuleRecord* module : std::exchange(ended->protectedModules, { }))
            VMGroup::currentVM()->heap.unprotect(module);
    });
    auto& claims = ModuleThreadsInternal::Claims::singleton();
    Locker locker { claims.lock };
    const void* owner = std::exchange(ended->owner, nullptr);
    if (ModuleThreadsInternal::mayHaveHiddenCycles.load() && ended->beganModule) [[unlikely]]
        claims.didEndClaimOfRecord(*VMGroup::currentVM(), ended);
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

bool ModuleClaim::isOwnedByOtherThread(VM& vm, const void* key)
{
    using namespace ModuleThreadsInternal;
    Claims& claims = Claims::singleton();
    Locker locker { claims.lock };
    return claims.unfinishedOf(vm, key).containsIf([&](Record* claim) {
        return claim->owner != ownerFor(vm);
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
    auto isOfGroup = [&](auto& record) {
        return record->group == &group;
    };
    claims.kept.removeAllMatching(isOfGroup);
    claims.keptCopies.removeIf([&](auto& entry) {
        entry.value.removeAllMatching(isOfGroup);
        return entry.value.isEmpty();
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

// Every module of a cycle reaches every other, so two threads are never inside one cycle of static imports.
void waitForEvaluationByOtherThreads(JSGlobalObject* globalObject, AbstractModuleRecord* record, WaitBefore before)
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
            return claimed.contains(module) && (before == WaitBefore::CheckOfReadiness || !isOnlyDeferred(start, module)) && ModuleClaim::waitFor(vm, module);
        });
        didWait = didWait || (before == WaitBefore::Evaluation && waitForThreadInCycle(vm, { start }));
        RETURN_IF_EXCEPTION(scope, void());
        if (didWait)
            continue;
        if (start->status() != Status::EvaluatingAsync)
            return;

        // The thread that would come to it can be in join(), in the body of an earlier module.
        CyclicModuleRecord* ready = findUnfinished(vm, start, [&](CyclicModuleRecord* module) {
            return module->isReadyToExecute() && !wasStartedInAsyncEvaluation(vm, module);
        });
        if (!ready)
            return;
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
#if ENABLE(AOT)
    // Only the asynchronous ones of the compiled modules are claimed by their records.
    if (auto* compiled = dynamicDowncast<AOT::ModuleRecord>(start); compiled && compiled->isEvaluatingOnOtherThread())
        return true;
#endif
    // Other claims may have been made since this thread last waited.
    return isHeldUpByOtherThread(vm, start, ModuleThreadsInternal::WhichClaims::CannotBeWaitedFor);
}

void expectHiddenCycles()
{
    ModuleThreadsInternal::mayHaveHiddenCycles.store(true);
}

#if ENABLE(AOT)
void didLinkToCompiledModule(AbstractModuleRecord* record)
{
    AnyModule module = uncheckedDowncast<AOT::ModuleRecord>(record)->asAnyModule();
    auto& data = module.compiled->data(AOT::ModuleID(module.index));
    if (data.isESModuleOfProgram() && data.reachesUncompiledCode())
        expectHiddenCycles();
}
#endif

// Every member of such a cycle is asynchronous, so a compiled one is claimed by its record too.
bool waitForThreadInCycle(VM& vm, AnyModule module)
{
    using namespace ModuleThreadsInternal;
    if (!mayHaveHiddenCycles.load() || !vm.group()->hasThreads())
        return false;
    GraphNode start(module);
    if (start.status() > Status::Evaluating)
        return false;
    auto claimed = modulesClaimedByOtherThreads(vm, WhichClaims::NotStartedIn);
    bool hasBegun = start.status() == Status::Evaluating;
    if (claimed.isEmpty())
        return false;
    // Either half of the way round can rule a cycle out, and usually one of them is short.
    unsigned stepsLeft = 64;
    bool mayComeToOtherThread = leadsTo({ start }, Walk::WhatWouldBegin, [&](GraphNode each) {
        return !--stepsLeft || (each.status() == Status::Evaluating && claimed.contains(claimedMemberOfCycle(each.record())));
    });
    if (!mayComeToOtherThread || (!hasBegun && !evaluationComesTo(claimed.span(), start)))
        return false;
    return leadsTo({ start }, Walk::WhatWouldBegin, [&](GraphNode each) {
        CyclicModuleRecord* member = each.status() == Status::Evaluating ? claimedMemberOfCycle(each.record()) : nullptr;
        return member && claimed.removeAll(member) && (hasBegun || evaluationComesTo(singleElementSpan(member), start)) && GraphNode(AnyModule { member }).waitForClaim(vm);
    });
}

DeferredUseScope::DeferredUseScope(VM& vm, AnyModule anyModule)
{
    using namespace ModuleThreadsInternal;
    if (!vm.group()->hasThreads())
        return;
    if (!leadsTo({ GraphNode(anyModule) }, Walk::EveryImport, [&](GraphNode each) { return each.status() != Status::Linked && each.isCycleToThisThread(vm); }))
        return;
    Claims& claims = Claims::singleton();
    Locker locker { claims.lock };
    m_owner = ownerFor(vm);
    claims.deferredUses.append({ m_owner, claims.innermostOwnedBy(vm) });
}

DeferredUseScope::~DeferredUseScope()
{
    if (!m_owner)
        return;
    auto& claims = ModuleThreadsInternal::Claims::singleton();
    Locker locker { claims.lock };
    claims.deferredUses.removeLastMatching([&](auto& use) {
        return use.first == m_owner;
    });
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
                AsyncContextSwapScope withoutAsyncContext { globalObject->vm(), globalObject, jsUndefined() };
                executeReadyModulesFrom(globalObject, module);
            }, end.module);
        } else
            realm->queueMicrotask(vm, InternalMicrotask::AsyncModuleExecutionDone, std::to_underlying(end.status), jsUndefined(), end.result, end.module);
        vm.heap.unprotect(end.module);
        vm.heap.unprotect(end.result);
    }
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
    return vm.groupMember()->thread->mailbox()->tryWakeAtNextDelivery(waiter) && waiter->sleepAndFindDeadlock(ModuleThreadsInternal::periodOfDeadlockCheckForImports);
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
    JSCellButterfly* box = JSCellButterfly::create(vm, CopyOnWriteArrayWithContiguous, 2);
    box->setIndex(vm, 0, context);
    return box;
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

void importModuleDirectly(JSGlobalObject* globalObject, JSModuleLoader* loader, JSPromise* result, const Identifier& key, const String& referrer, RefPtr<ScriptFetchParameters>&& parameters, RefPtr<ScriptFetcher>&& fetcher, ModulePhase phase, int64_t referrerAsyncOrder, AbstractModuleRecord* root)
{
    using namespace ModuleThreadsInternal;
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    Ref load = adoptRef(*new DirectLoad(loader, key, referrer, WTF::move(parameters), WTF::move(fetcher), phase, root));
    load->checkAccessToRegisteredRoot(globalObject);
    RETURN_IF_EXCEPTION(scope, void());
    scope.release();
    JSPromise* loaded = JSPromise::create(vm, globalObject->promiseStructure());
    loaded->performPromiseThenWithInternalMicrotask(vm, phase == ModulePhase::Source ? InternalMicrotask::ImportModuleSource : InternalMicrotask::ImportModuleNamespace, result, jsUndefined());
    continueDirectImportAfter(globalObject, fulfilledPromise(globalObject), WTF::move(load), ModuleLoaderPayload::create(vm, loaded, phase == ModulePhase::Defer, referrerAsyncOrder));
}

void provideFetchDirectly(JSGlobalObject* globalObject, JSModuleLoader* loader, const Identifier& key, ScriptFetchParameters::Type type, JSValue moduleData)
{
    using namespace ModuleThreadsInternal;
    auto scope = DECLARE_THROW_SCOPE(globalObject->vm());
    AbstractModuleRecord* record = findRecord(globalObject, loader, key, type, ModulePhase::Evaluation);
    RETURN_IF_EXCEPTION(scope, void());
    if (record)
        return;
    JSPromise* made = loader->makeModule(globalObject, key, moduleData);
    RETURN_IF_EXCEPTION(scope, void());
    registerOutcome(globalObject, loader, key, type, ModulePhase::Evaluation, made);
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

    Ref load = adoptRef(*new DirectLoad(loader, key, String(), nullptr, nullptr, ModulePhase::Evaluation, root));
    load->checkAccessToRegisteredRoot(globalObject);
    RETURN_IF_EXCEPTION(scope, nullptr);
    MarkedArgumentBuffer unboundRecords;
    AbstractModuleRecord* record = load->run(globalObject, unboundRecords);
    RETURN_IF_EXCEPTION(scope, nullptr);
    if (!record)
        return nullptr;
    record->link(globalObject, nullptr);
    RETURN_IF_EXCEPTION(scope, nullptr);
    if (!vm.isThreadVM() && mayHaveHiddenCycles.load()) {
        waitForEvaluationByOtherThreads(globalObject, record, WaitBefore::CheckOfReadiness);
        RETURN_IF_EXCEPTION(scope, nullptr);
    }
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

const void* keyOfCurrentThread(VM& vm)
{
    if (vm.isThreadVM() && vm.groupMember()->thread)
        return vm.groupMember()->thread;
    return &vm;
}

#if USE(BUN_JSC_ADDITIONS)
AbstractModuleRecord::LinkPreparation* JSModuleLoader::innermostLinkPreparationOfThread() const
{
    ModuleLocker moduleLocker;
    const void* thread = keyOfCurrentThread(vm());
    for (auto& [owner, preparation] : m_innermostLinkPreparationsOfThreads) {
        if (owner == thread)
            return preparation;
    }
    return nullptr;
}

void JSModuleLoader::setInnermostLinkPreparationOfThread(AbstractModuleRecord::LinkPreparation* preparation)
{
    ModuleLocker moduleLocker;
    const void* thread = keyOfCurrentThread(vm());
    m_innermostLinkPreparationsOfThreads.removeFirstMatching([&](auto& entry) { return entry.first == thread; });
    if (preparation)
        m_innermostLinkPreparationsOfThreads.append({ thread, preparation });
}
#endif

} // namespace JSC
