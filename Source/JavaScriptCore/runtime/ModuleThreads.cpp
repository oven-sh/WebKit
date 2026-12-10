/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ModuleThreads.h"

#include "CyclicModuleRecord.h"
#include "ErrorInstance.h"
#include "JSCInlines.h"
#include "JSModuleLoader.h"
#include "JSNativeStdFunction.h"
#include "JSPromise.h"
#include "JSThread.h"
#include "MicrotaskQueueInlines.h"
#include "ModuleLoaderPayload.h"
#include "ModuleRegistryEntry.h"
#include "ScriptFetcher.h"
#include "StrongInlines.h"
#include "SyntheticModuleRecord.h"
#include "ThreadScheduler.h"
#include <wtf/NeverDestroyed.h>

namespace JSC {

namespace ModuleThreadsInternal {

using Record = ModuleClaim::Record;
using Status = CyclicModuleRecord::Status;

// A thread that is blocked, for a claim or in join().
struct Wait {
    VM* vm;
    JSThread* thread;
    Record* claim;
    RefPtr<ThreadWaiter> waiter;
    JSThread* joined;
};

struct PostponedEnd {
    VMGroup* group;
    CyclicModuleRecord* module;
    uint8_t status;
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
    bool waitsFor(VM* first, VM& last);
    void wake(Record*);
    bool waitFor(VM&, const void* key, Locker<Lock>&, bool& isCyclic);
    Record* add(VM&, const void* key, UniquedStringImpl* name);

    Lock lock;
    // In the order in which they were made.
    Vector<Ref<Record>> records;
    Vector<Wait> waits;
    Vector<PostponedEnd> postponedEnds;
};

static Record* claimThatStartedThread(VM& vm)
{
    JSThread* thread = vm.groupMember()->thread;
    return thread ? thread->moduleClaim() : nullptr;
}

static bool wasStartedIn(VM& vm, const Record* claim)
{
    for (Record* each = claimThatStartedThread(vm); each; each = each->outer.get()) {
        if (each == claim)
            return true;
    }
    return false;
}

Record* Claims::innermostOwnedBy(VM& vm)
{
    for (auto& record : records | std::views::reverse) {
        if (record->owner == &vm)
            return record.ptr();
    }
    return nullptr;
}

bool Claims::waitsFor(VM* first, VM& last)
{
    auto waitOf = [&](VM* vm) {
        return std::ranges::find(waits, vm, &Wait::vm);
    };
    auto wait = waitOf(first);
    // Threads can join each other in a circle.
    for (size_t steps = waits.size(); steps-- && wait != waits.end();) {
        if (wait->claim ? wait->claim->owner == &last : wait->joined == last.groupMember()->thread)
            return true;
        wait = wait->claim ? waitOf(wait->claim->owner) : std::ranges::find(waits, wait->joined, &Wait::thread);
    }
    return false;
}

// Null wakes the waiters of every claim.
void Claims::wake(Record* claim)
{
    waits.removeAllMatching([&](Wait& wait) {
        if (!wait.claim || (claim && wait.claim != claim))
            return false;
        wait.waiter->wake();
        return true;
    });
}

bool Claims::waitFor(VM& vm, const void* key, Locker<Lock>& locker, bool& isCyclic)
{
    for (bool didWait = false; ; didWait = true) {
        isCyclic = false;
        Vector<Record*, 4> unfinished;
        for (auto& record : records) {
            if (record->key != key || record->group != vm.group())
                continue;
            if (record->owner) {
                isCyclic = true;
                unfinished.append(record.ptr());
            } else
                unfinished.appendVector(record->unfinished);
        }

        auto awaited = std::ranges::find_if(unfinished, [&](Record* claim) {
            return claim->owner != &vm && !wasStartedIn(vm, claim) && !waitsFor(claim->owner, vm);
        });
        if (awaited == unfinished.end()) {
            if (Record* own = unfinished.isEmpty() ? nullptr : innermostOwnedBy(vm)) {
                for (Record* claim : unfinished)
                    own->unfinished.appendIfNotContains(claim);
            }
            return didWait;
        }

        Ref waiter = ThreadWaiter::createSync(vm);
        waits.append({ &vm, vm.groupMember()->thread, *awaited, waiter.ptr(), nullptr });
        ThreadWaiter::Result result;
        {
            DropLockForScope dropLock(locker);
            result = waiter->sleep();
        }
        if (result == ThreadWaiter::Result::Terminated) {
            waits.removeFirstMatching([&](auto& wait) {
                return wait.vm == &vm;
            });
            isCyclic = true;
            return true;
        }
    }
}

Record* Claims::add(VM& vm, const void* key, UniquedStringImpl* name)
{
    Ref record = adoptRef(*new Record);
    record->group = vm.group();
    record->key = key;
    record->name = name;
    record->owner = &vm;
    record->outer = innermostOwnedBy(vm);
    if (!record->outer)
        record->outer = claimThatStartedThread(vm);
    records.append(WTF::move(record));
    return records.last().ptr();
}

// Visits the module and, of each one for which the function returns true, the cyclic records that it imports.
static void walkImports(AbstractModuleRecord* start, NOESCAPE const Invocable<bool(CyclicModuleRecord*)> auto& function)
{
    HashSet<AbstractModuleRecord*> seen;
    Vector<AbstractModuleRecord*, 16> work { start };
    while (!work.isEmpty()) {
        auto* module = dynamicDowncast<CyclicModuleRecord>(work.takeLast());
        if (!module || !seen.add(module).isNewEntry || !function(module))
            continue;
        for (auto& request : module->requestedModules()) {
            auto iterator = module->loadedModules().find(ModuleMapKey { request.m_specifier.impl(), request.type() });
            if (iterator != module->loadedModules().end() && (request.m_phase != AbstractModuleRecord::ModulePhase::Defer || module->status() == Status::Evaluating))
                work.append(iterator->value.m_module.get());
        }
    }
}

static Vector<const void*, 16> keysClaimedByOtherThreads(VM& vm)
{
    Claims& claims = Claims::singleton();
    Locker locker { claims.lock };
    Vector<const void*, 16> keys;
    for (auto& record : claims.records) {
        if (record->owner && record->owner != &vm && record->group == vm.group() && !wasStartedIn(vm, record.ptr()))
            keys.append(record->key);
    }
    return keys;
}

// The function is called with the promise settled. It may point to the cells.
static void whenSettled(JSGlobalObject* globalObject, JSPromise* promise, Function<void(JSGlobalObject*)>&& function, auto*... cells)
{
    VM& vm = globalObject->vm();
    auto* handler = JSNativeStdFunction::create(vm, globalObject, 0, emptyString(), [function = WTF::move(function)](JSGlobalObject* globalObject, CallFrame*) {
        function(globalObject);
        return encodedJSUndefined();
    }, promise, cells...);
    promise->performPromiseThen(vm, globalObject, handler, handler, JSPromise::create(vm, globalObject->promiseStructure()));
}

// Fetches a module and all that it imports, depth first. Where the host answers with a pending promise, run() returns, and
// a later call goes on from there. What a call has found is in the records by then.
class DirectLoad final : public ThreadSafeRefCounted<DirectLoad> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(DirectLoad);
public:
    DirectLoad(JSModuleLoader* loader, const Identifier& key, const String& referrer, RefPtr<ScriptFetchParameters>&& parameters, RefPtr<ScriptFetcher>&& fetcher)
        : m_loader(loader)
        , m_request { key, WTF::move(parameters) }
        , m_referrer(referrer)
        , m_fetcher(WTF::move(fetcher))
    {
    }

    // Null if it has thrown, or if it waits for pending(). The caller keeps loader(), root() and pending() alive until the next call.
    AbstractModuleRecord* run(JSGlobalObject*);

    JSModuleLoader* loader() const { return m_loader; }
    AbstractModuleRecord* root() const { return m_root; }
    JSPromise* pending() const { return m_pending; }

private:
    using Request = AbstractModuleRecord::ModuleRequest;

    AbstractModuleRecord* findRecord(JSGlobalObject*, const Identifier& key, ScriptFetchParameters::Type);
    AbstractModuleRecord* obtainRecord(JSGlobalObject*, const Identifier& key, const Request&, const String& referrer);

    JSModuleLoader* m_loader;
    Request m_request;
    String m_referrer;
    RefPtr<ScriptFetcher> m_fetcher;
    AbstractModuleRecord* m_root { nullptr };

    JSPromise* m_pending { nullptr };
    Identifier m_pendingKey;
    // Points into a record that the root imports.
    const Request* m_pendingRequest { nullptr };
};

AbstractModuleRecord* DirectLoad::findRecord(JSGlobalObject* globalObject, const Identifier& key, ScriptFetchParameters::Type type)
{
    auto scope = DECLARE_THROW_SCOPE(globalObject->vm());
    ModuleRegistryEntry* entry = m_loader->getRegisteredMayBeNull(key, type);
    if (!entry)
        return nullptr;
    if (AbstractModuleRecord* record = entry->recordOfAnyThread())
        return record;
    if (entry->fetchError()) {
        m_loader->removeFailedFetchEntry(entry);
        return nullptr;
    }
    JSValue error = entry->error(globalObject);
    RETURN_IF_EXCEPTION(scope, nullptr);
    if (error)
        throwException(globalObject, scope, error);
    return nullptr;
}

AbstractModuleRecord* DirectLoad::obtainRecord(JSGlobalObject* globalObject, const Identifier& key, const Request& request, const String& referrer)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    auto type = request.type();
    JSPromise* promise = std::exchange(m_pendingRequest, nullptr) == &request ? m_pending : nullptr;
    m_pending = nullptr;

    AbstractModuleRecord* record = findRecord(globalObject, key, type);
    RETURN_IF_EXCEPTION(scope, nullptr);
    if (record)
        return record;

    // Making the record of a CommonJS module evaluates it.
    ModuleClaim claim { vm, key };
    RETURN_IF_EXCEPTION(scope, nullptr);
    record = findRecord(globalObject, key, type);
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
        promise = m_loader->fetch(globalObject, identifierToJSValue(vm, key), referrer, request.m_attributes, m_fetcher);
        RETURN_IF_EXCEPTION(scope, nullptr);
    }
    if (!isFulfilled(promise))
        return nullptr;

    promise = m_loader->makeModule(globalObject, key, promise->result());
    RETURN_IF_EXCEPTION(scope, nullptr);
    ModuleRegistryEntry* entry = m_loader->getRegisteredMayBeNull(key, type);
    if (!entry && promise->status() == JSPromise::Status::Rejected)
        m_loader->ensureRegistered(globalObject, key, type)->provideFailure(globalObject, promise->result());
    if (!isFulfilled(promise))
        return nullptr;
    record = uncheckedDowncast<AbstractModuleRecord>(promise->result());

    if (entry && entry->recordOfAnyThread())
        return entry->recordOfAnyThread();
    // These are the exports that the module has so far. Who imports it later gets them all.
    if (claim.isCyclic() && record->inherits<SyntheticModuleRecord>() && !(&request == &m_request && vm.synchronousModuleQueue()))
        return record;
    if (entry)
        entry->setRecordOfOtherThread(vm, record);
    else
        m_loader->ensureRegistered(globalObject, key, type)->provideModule(vm, record);
    return record;
}

AbstractModuleRecord* DirectLoad::run(JSGlobalObject* globalObject)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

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
    Vector<std::pair<CyclicModuleRecord*, unsigned>, 16> stack;
    auto enter = [&](AbstractModuleRecord* record) {
        auto* module = dynamicDowncast<CyclicModuleRecord>(record);
        if (module && module->status() == Status::New && visited.add(module).isNewEntry)
            stack.append({ module, 0 });
    };

    enter(root);
    while (!stack.isEmpty()) {
        CyclicModuleRecord* module = stack.last().first;
        unsigned index = stack.last().second++;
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
            AbstractModuleRecord* imported = obtainRecord(globalObject, key, request, module->moduleKey().isSymbol() ? emptyString() : String(module->moduleKey().string()));
            RETURN_IF_EXCEPTION(scope, nullptr);
            if (!imported)
                return nullptr;
            if (!findImported())
                module->setImportedModule(globalObject, request, imported);
        }
        enter(findImported());
    }

    for (CyclicModuleRecord* module : visited) {
        if (module->status() == Status::New)
            module->setStatus(Status::Unlinked);
    }
    return root;
}

static void continueDirectImportAfter(JSGlobalObject* globalObject, JSPromise* trigger, Ref<DirectLoad>&& load, ModuleLoaderPayload* payload)
{
    JSCell* loader = load->loader();
    JSCell* root = load->root() ? static_cast<JSCell*>(load->root()) : loader;
    JSCell* pending = load->pending() ? static_cast<JSCell*>(load->pending()) : loader;
    whenSettled(globalObject, trigger, [load = WTF::move(load), payload](JSGlobalObject* globalObject) {
        VM& vm = globalObject->vm();
        auto scope = DECLARE_THROW_SCOPE(vm);
        ModuleLocker locker;
        AbstractModuleRecord* record = load->run(globalObject);
        if (scope.exception()) {
            payload->promise()->rejectWithCaughtException(vm, scope);
            return;
        }
        scope.release();
        if (record)
            load->loader()->continueDynamicImport(globalObject, payload, record, nullptr);
        else
            continueDirectImportAfter(globalObject, settleOnCurrentThread(globalObject, load->pending()), load.copyRef(), payload);
    }, payload, loader, root, pending);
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
    if (!m_isCyclic)
        m_record = claims.add(vm, key, name);
}

void ModuleClaim::takeSlow(VM& vm, AbstractModuleRecord* module)
{
    ASSERT(!m_record);
    auto& claims = ModuleThreadsInternal::Claims::singleton();
    Locker locker { claims.lock };
    m_record = claims.add(vm, module, module->moduleKey().impl());
}

void ModuleClaim::releaseSlow()
{
    Ref ended = *std::exchange(m_record, nullptr);
    auto& claims = ModuleThreadsInternal::Claims::singleton();
    Locker locker { claims.lock };
    VM* owner = std::exchange(ended->owner, nullptr);
    ended->unfinished.removeFirst(ended.ptr());
    for (auto& record : claims.records) {
        if (record->unfinished.removeFirst(ended.ptr()) || (record.ptr() == ended->outer && record->owner == owner)) {
            for (Record* claim : ended->unfinished)
                record->unfinished.appendIfNotContains(claim);
        }
    }
    claims.wake(ended.ptr());
    claims.records.removeAllMatching([](auto& record) {
        return !record->owner && record->unfinished.isEmpty();
    });
}

bool ModuleClaim::waitFor(VM& vm, const void* key)
{
    auto& claims = ModuleThreadsInternal::Claims::singleton();
    Locker locker { claims.lock };
    bool isCyclic;
    return claims.waitFor(vm, key, locker, isCyclic);
}

auto ModuleClaim::innermost(VM& vm) -> RefPtr<Record>
{
    auto& claims = ModuleThreadsInternal::Claims::singleton();
    Locker locker { claims.lock };
    if (Record* own = claims.innermostOwnedBy(vm))
        return own;
    return ModuleThreadsInternal::claimThatStartedThread(vm);
}

ModuleClaim::JoinScope::JoinScope(VM& vm, JSThread& joined)
    : m_vm(vm)
{
    auto& claims = ModuleThreadsInternal::Claims::singleton();
    Locker locker { claims.lock };
    claims.waits.append({ &vm, vm.groupMember()->thread, nullptr, nullptr, &joined });
    // This can have closed a cycle.
    claims.wake(nullptr);
}

ModuleClaim::JoinScope::~JoinScope()
{
    auto& claims = ModuleThreadsInternal::Claims::singleton();
    Locker locker { claims.lock };
    claims.waits.removeFirstMatching([&](auto& wait) {
        return wait.vm == &m_vm;
    });
}

void letOtherThreadsUseModules(VM& vm)
{
    SuspendLocksScope suspendLocks;
    vm.heap.stopIfNecessary();
}

// Every module of a cycle reaches every other, so two threads are never inside one cycle of static imports.
void waitForEvaluationByOtherThreads(VM& vm, AbstractModuleRecord* start)
{
    using namespace ModuleThreadsInternal;
    auto scope = DECLARE_THROW_SCOPE(vm);
    for (bool didWait = true; didWait;) {
        auto claimed = keysClaimedByOtherThreads(vm);
        if (claimed.isEmpty())
            return;
        didWait = false;
        walkImports(start, [&](CyclicModuleRecord* module) {
            Status status = module->status();
            // What has a top-level await is waited for without blocking, once Evaluate() has left it.
            bool blocks = status == Status::Evaluating || (status == Status::EvaluatingAsync && !module->hasTLA());
            if (!didWait && blocks && claimed.contains(module))
                didWait = ModuleClaim::waitFor(vm, module);
            // An importer waits for the root of the cycle.
            if (CyclicModuleRecord* root = module->cycleRoot(); !didWait && root && root->status() == Status::EvaluatingAsync && !root->hasTLA() && claimed.contains(root))
                didWait = ModuleClaim::waitFor(vm, root);
            return !didWait && (status == Status::Linked || status == Status::Evaluating);
        });
        RETURN_IF_EXCEPTION(scope, void());
    }
}

bool isCyclicAcrossThreads(VM& vm, CyclicModuleRecord* start)
{
    using namespace ModuleThreadsInternal;
    Status status = start->status();
    if (status != Status::Evaluating && status != Status::EvaluatingAsync)
        return false;

    auto claimed = keysClaimedByOtherThreads(vm);
    bool result = !start->hasTLA() && claimed.contains(start);
    walkImports(start, [&](CyclicModuleRecord* module) {
        if (module->status() != status)
            return false;
        result |= status == Status::Evaluating && claimed.contains(module);
        // The claim of a module with a top-level await ends at the await.
        for (Record* claim = claimThatStartedThread(vm); claim; claim = claim->outer.get())
            result |= claim->key == module && claim->name == module->moduleKey().impl();
        return !result;
    });
    return result;
}

bool tryPostponeEndOfAsyncEvaluation(VM& vm, CyclicModuleRecord* module, uint8_t status, JSValue result)
{
    using namespace ModuleThreadsInternal;
    if (!vm.group()->hasThreads())
        return false;
    HashSet<AbstractModuleRecord*> seen;
    Vector<AbstractModuleRecord*, 16> work { module };
    while (!work.isEmpty()) {
        auto* each = uncheckedDowncast<CyclicModuleRecord>(work.takeLast());
        if (each->status() == Status::Evaluating) {
            vm.heap.protect(module);
            vm.heap.protect(result);
            Claims& claims = Claims::singleton();
            Locker locker { claims.lock };
            claims.postponedEnds.append({ vm.group(), module, status, result });
            return true;
        }
        for (auto& parent : each->asyncParentModules()) {
            if (seen.add(parent.get()).isNewEntry)
                work.append(parent.get());
        }
    }
    return false;
}

void resumePostponedEndsOfAsyncEvaluation(VM& vm)
{
    using namespace ModuleThreadsInternal;
    Vector<PostponedEnd> ends;
    {
        Claims& claims = Claims::singleton();
        Locker locker { claims.lock };
        claims.postponedEnds.removeAllMatching([&](auto& end) {
            if (end.group == vm.group())
                ends.append(end);
            return end.group == vm.group();
        });
    }
    for (auto& end : ends) {
        end.module->realm()->queueMicrotask(vm, InternalMicrotask::AsyncModuleExecutionDone, end.status, jsUndefined(), end.result, end.module);
        vm.heap.unprotect(end.module);
        vm.heap.unprotect(end.result);
    }
}

JSPromise* settleOnCurrentThread(JSGlobalObject* globalObject, JSPromise* promise)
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
    // A top-level await that never ends does not keep the process alive. Running threads do.
    auto type = vm.isThreadVM() ? DeferredWorkTimer::WorkType::ImminentlyScheduled : DeferredWorkTimer::WorkType::AtSomePoint;
    auto ticket = vm.deferredWorkTimer->addPendingWork(type, vm, result, { promise });
    ModuleThreadsInternal::whenSettled(globalObject, promise, [home = &vm, ticket = WTF::move(ticket), settle](JSGlobalObject* globalObject) {
        bool isHome = &globalObject->vm() == home;
        if (isHome)
            settle(*home);
        home->deferredWorkTimer->scheduleWorkSoonIfActive(ticket, [home, isHome, settle](DeferredWorkTimer::Ticket&) {
            if (!isHome)
                settle(*home);
        });
    }, result);
    return result;
}

bool loadsModulesDirectly(VM& vm)
{
    return vm.isThreadVM() && !vm.hasCompiledCode();
}

void importModuleDirectly(JSGlobalObject* globalObject, JSModuleLoader* loader, JSPromise* result, const Identifier& key, const String& referrer, RefPtr<ScriptFetchParameters>&& parameters, RefPtr<ScriptFetcher>&& fetcher, bool deferred, int64_t referrerAsyncOrder)
{
    using namespace ModuleThreadsInternal;
    VM& vm = globalObject->vm();
    JSPromise* namespacePromise = JSPromise::create(vm, globalObject->promiseStructure());
    namespacePromise->performPromiseThenWithInternalMicrotask(vm, InternalMicrotask::ImportModuleNamespace, result, jsUndefined());
    JSPromise* now = JSPromise::create(vm, globalObject->promiseStructure());
    now->fulfill(vm, jsUndefined());
    continueDirectImportAfter(globalObject, now, adoptRef(*new DirectLoad(loader, key, referrer, WTF::move(parameters), WTF::move(fetcher))), ModuleLoaderPayload::create(vm, namespacePromise, deferred, referrerAsyncOrder));
}

AbstractModuleRecord* requireModuleDirectly(JSGlobalObject* globalObject, JSModuleLoader* loader, const Identifier& key)
{
    using namespace ModuleThreadsInternal;
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    VM::SynchronousModuleQueueScope queue(vm);

    AbstractModuleRecord* record = adoptRef(*new DirectLoad(loader, key, String(), nullptr, nullptr))->run(globalObject);
    RETURN_IF_EXCEPTION(scope, nullptr);
    if (!record)
        return nullptr;
    record->link(globalObject, nullptr);
    RETURN_IF_EXCEPTION(scope, nullptr);
    waitForEvaluationByOtherThreads(vm, record);
    RETURN_IF_EXCEPTION(scope, nullptr);
    if (auto* module = dynamicDowncast<CyclicModuleRecord>(record); module && module->status() == Status::Evaluating)
        return module->hasTLA() ? nullptr : module;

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
