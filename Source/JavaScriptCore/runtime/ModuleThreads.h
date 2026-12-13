/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/DeferredWorkTimer.h>
#include <JavaScriptCore/JSCJSValue.h>
#include <JavaScriptCore/ScriptFetchParameters.h>
#include <JavaScriptCore/ThreadLocks.h>
#include <wtf/HashSet.h>
#include <wtf/ScopedLambda.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/text/UniquedStringImpl.h>

// One module graph for all threads. See "Modules" in docs/Threads.md.

namespace JSC {

class AbstractModuleRecord;
class CyclicModuleRecord;
class Identifier;
class JSModuleLoader;
class JSPromise;
class JSThread;
class ScriptFetcher;
class ThreadWaiter;
class VMGroup;
enum class InternalMicrotask : uint8_t;

class ModuleLocker : public EngineLocker {
public:
    ALWAYS_INLINE ModuleLocker()
        : EngineLocker(EngineLock::Modules)
    {
    }
};

// Says that this thread is evaluating a module. Unlike a lock, it is kept while JavaScript runs.
class ModuleClaim {
    WTF_MAKE_NONCOPYABLE(ModuleClaim);
public:
    struct Record : ThreadSafeRefCounted<Record> {
        WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Record);

        VMGroup* group;
        const void* key;
        RefPtr<UniquedStringImpl> name;
        // Then every thread is started in it, for as long as it lasts.
        bool precedesFirstThread { false };
        // These two are null once the claim has ended.
        const void* owner;
        CyclicModuleRecord* module { nullptr };
        // An asynchronous evaluation outlasts its claims. These are the [[AsyncEvaluationOrder]] of the module and, once a
        // thread has been started in the claim, those of the importers that led to it.
        Vector<int64_t, 1> asyncOrders;
        // The claim that this one was made in, or else the one that its thread was started in.
        RefPtr<Record> outer;
        // The claims of the modules that this one saw half evaluated. To other threads it is not finished before they are.
        Vector<Record*> unfinished;
        // The claims that have ended and have this one in that list.
        Vector<Record*> endedInCycle;
        // The IDs of the threads whose wait for it was a deadlock.
        Vector<uint64_t> threadsThatGaveUp;
        std::atomic<bool> wasSeenByOtherThread { false };
        // It lives as long as its group, so the threads that were started in it count no references.
        bool isKept { false };
    };

    ModuleClaim() = default;
    // These do waitFor() first.
    ALWAYS_INLINE ModuleClaim(VM& vm, const void* key)
    {
        if (threadsEnabled()) [[unlikely]]
            acquire(vm, key, nullptr);
    }
    ALWAYS_INLINE ModuleClaim(VM& vm, const Identifier& path)
    {
        if (threadsEnabled()) [[unlikely]]
            acquire(vm, path);
    }
    JS_EXPORT_PRIVATE void acquire(VM&, const Identifier& path);

    // For a record whose status already says that its evaluation is this thread's. Does not wait.
    ALWAYS_INLINE void take(VM& vm, CyclicModuleRecord* module)
    {
        if (threadsEnabled()) [[unlikely]]
            takeSlow(vm, module);
    }

    ALWAYS_INLINE ~ModuleClaim() { release(); }
    ALWAYS_INLINE void release()
    {
        if (m_record) [[unlikely]]
            releaseSlow();
    }

    // Releases, and waits for the rest of a cycle that other threads are evaluating. May throw termination.
    ALWAYS_INLINE void finish(VM& vm)
    {
        if (m_record) [[unlikely]]
            finishSlow(vm);
    }

    // The module is being evaluated, and this thread goes on with it as a cyclic import does.
    bool isCyclic() const { return m_isCyclic; }
    // Another thread has done that with this evaluation.
    bool wasSeenByOtherThread() const { return m_record->wasSeenByOtherThread.load(); }
    bool isInCycleWithOtherThread(VM&) const;

    // Waits for the claims of other threads, but not for one that this thread was started in, nor for one whose thread is
    // waiting for this thread, by claims and joins, nor once all threads are blocked. Returns whether it waited, in which case
    // the locks have been let go and termination may have been thrown.
    JS_EXPORT_PRIVATE static bool waitFor(VM&, const void* key, bool mayHoldLoaderStep = true);
    static bool wouldWaitFor(VM&, const void* key);
    // Whether a thread waits for the module or for one that it is loading, or waits for another one while it evaluates this one.
    // Only counts a wait with mayHoldLoaderStep.
    static bool involvesWaitingThread(VM&, const void* key);
    // Whether the module or the rest of its cycle is being evaluated, other than in a claim that this thread and all others were started in.
    static bool isUnfinished(VM&, const void* key);
    static bool isUnfinishedOnOtherThread(VM&, const void* key);
    static bool isSeenByOtherThread(VM&, const void* key);

    // For JSThread.
    static Record* claimForNewThread(VM&);
    static void releaseKeptClaims(VMGroup&);
    class JoinScope;

private:
    void takeForResumedCompiledModule(VM&);
    // That of the async function that is running.
    static JSPromise* promiseForNewThread(VM&);
    static JSCell* resumedModuleBody(VM&, bool& isInAsyncFunction);
    static RefPtr<Record> innermostClaim(VM&);
    static Record* addAwaitingModules(VM&, Record*);
    JS_EXPORT_PRIVATE void acquire(VM&, const void* key, UniquedStringImpl* name);
    JS_EXPORT_PRIVATE void takeSlow(VM&, CyclicModuleRecord*);
    JS_EXPORT_PRIVATE void releaseSlow();
    JS_EXPORT_PRIVATE void finishSlow(VM&);

    Record* m_record { nullptr };
    bool m_isCyclic { false };
};

class ModuleClaim::JoinScope {
    WTF_MAKE_NONCOPYABLE(JoinScope);
public:
    JoinScope(VM&, JSThread&);
    ~JoinScope();

private:
    VM& m_vm;
    ModuleClaim m_claimOfCompiledBody;
};

// The loads and top-level awaits that a JSThread stays alive for. They may need the event loop of a thread that is joining it.
class AwaitedImports final : public ThreadSafeRefCounted<AwaitedImports> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(AwaitedImports);
public:
    ~AwaitedImports();

    // For the event loop of the calling thread. Each import has one ticket, and if the loop has nothing else, it sleeps here for
    // a short time. If that finds a deadlock and the loop still has nothing else, it gives up one. Sleeping may throw termination.
    JS_EXPORT_PRIVATE static unsigned count(VM&);
    JS_EXPORT_PRIVATE static bool sleepAndFindDeadlock(VM&, unsigned count);
    JS_EXPORT_PRIVATE static void giveUpLatest(VM&);

    // The ticket keeps the cells alive.
    struct Import {
        JSPromise* result;
        CyclicModuleRecord* evaluated;
        DeferredWorkTimer::WeakTicket ticket;
    };
    static Ref<AwaitedImports> add(VM&, Import&&);
    // From any thread. False if it has been given up.
    bool remove(JSPromise* result);

private:
    AwaitedImports();

    Lock m_lock;
    Vector<Import> m_imports WTF_GUARDED_BY_LOCK(m_lock);
    RefPtr<ThreadWaiter> m_waiter WTF_GUARDED_BY_LOCK(m_lock);
};

// The module that the host starts a realm with. Its body starts on the main thread, so until that has begun to evaluate it, no other
// thread loads anything that imports it. ModuleLocker guards this.
class ModuleEntryPoint {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(ModuleEntryPoint);
public:
    // For the host: before any preload, and with the promise of the whole load. Null stands for one that has failed.
    JS_EXPORT_PRIVATE static void willLoad(JSGlobalObject*, const Identifier& specifier);
    JS_EXPORT_PRIVATE static void didStartLoad(JSGlobalObject*, JSPromise*);
    // The host may name it by something that resolves to another key.
    static void didResolve(VM&, JSModuleLoader*, const Identifier& specifier, const Identifier& key);
    // In the claim of any module.
    JS_EXPORT_PRIVATE static void willEvaluate(JSModuleLoader*, const Identifier& key);
    static bool is(AbstractModuleRecord*);

    // False on the main thread, and once the entry point has begun. These two need no lock.
    JS_EXPORT_PRIVATE static bool isWithheld(VM&, JSModuleLoader*);
    JS_EXPORT_PRIVATE static bool withholds(VM&, JSModuleLoader*, const Identifier& key);
    // Also for its importers, as far as they are loaded.
    static bool withholds(VM&, AbstractModuleRecord*);
    static bool withholds(VM&, AbstractModuleRecord*, HashSet<AbstractModuleRecord*>& seen);
    // For the last step of the main thread's load, which a thread that shares the loader can come to.
    static bool tryMoveEvaluationToMainThread(JSGlobalObject*, JSPromise* result, AbstractModuleRecord*, JSValue context);
    // Settled on this thread. It is rejected for a deadlock, and if the load fails first.
    static JSPromise* whenBegun(JSGlobalObject*, JSModuleLoader*);

private:
    enum class State : uint8_t { Loading, Begun, Failed };
    void stopLoading(State);

    RefPtr<UniquedStringImpl> m_specifier;
    RefPtr<UniquedStringImpl> m_key;
    std::atomic<State> m_state { State::Loading };
    Vector<Function<void()>> m_waiters;
};

// Follows the reactions of a promise to the top-level awaits that wait for it, until the function returns true for one.
bool anyModuleAwaits(JSPromise*, const ScopedLambda<bool(AbstractModuleRecord*)>&);

// The rest is for threadsEnabled() only, under a ModuleLocker.

// Between two modules of a long load, which would otherwise hold up collections and the other threads' loads.
void letOtherThreadsUseModules(VM&);

// Returns when no other thread that can be waited for is evaluating the module or anything that it imports. May throw termination.
JS_EXPORT_PRIVATE void waitForEvaluationByOtherThreads(JSGlobalObject*, AbstractModuleRecord*);
// After that: whether the module's evaluation has begun on another thread, and may not end before this thread goes on.
bool isCyclicAcrossThreads(VM&, CyclicModuleRecord*);

// When a top-level await ends on a Thread, that hands the importers which no Thread needs to a job of the main thread. This is for
// a caller that needs the module before then. May throw termination.
void executeHandedOverImports(JSGlobalObject*, CyclicModuleRecord*);
// For InnerModuleEvaluation, in place of executing a module. If the walk has passed importers of the same await that were
// handed over, this one becomes asynchronous too, as it would be if that await had not ended yet.
bool tryQueueBehindHandedOverModules(VM&, CyclicModuleRecord*, std::span<AbstractModuleRecord* const> stack);

// A top-level await can end on one thread while another is still in Evaluate() for the module or an importer.
bool tryPostponeEndOfAsyncEvaluation(VM&, CyclicModuleRecord*, uint8_t status, JSValue result);
void resumePostponedEndsOfAsyncEvaluation(JSGlobalObject*);
// The end of Evaluate().
void didEvaluateWithThreads(JSGlobalObject*, CyclicModuleRecord*);
// Steps 8 to 12 of AsyncModuleExecutionFulfilled.
void executeImportersWithThreads(JSGlobalObject*, CyclicModuleRecord*);

// A promise that follows the given one, but is settled by this thread, which stays alive for it.
JS_EXPORT_PRIVATE JSPromise* settleOnCurrentThread(JSGlobalObject*, JSPromise*, CyclicModuleRecord* evaluated = nullptr);
// The same for an import() of the main thread, without a job more than it takes without threads. The job that settles it gets its
// context from the first function, and begins with the second, which puts the original back.
JS_EXPORT_PRIVATE JSValue contextOfImportJob(VM&, JSPromise* awaited, JSValue context);
bool tryMoveImportJobToMainThread(JSGlobalObject*, InternalMicrotask, uint8_t payload, JSValue importPromise, JSValue resolution, JSValue& context);

// The loader's chains of promises advance with the event loop of the root VM, which may be blocked in join(). Other threads
// load without them, and share only the records.
JS_EXPORT_PRIVATE bool loadsModulesDirectly(JSGlobalObject*, const Identifier& key);
// Not for the key of a compiled module, which can only be given as `root`.
JS_EXPORT_PRIVATE bool canLoadModuleDirectly(JSGlobalObject*, const Identifier& key);
void importModuleDirectly(JSGlobalObject*, JSModuleLoader*, JSPromise* result, const Identifier& key, const String& referrer, RefPtr<ScriptFetchParameters>&&, RefPtr<ScriptFetcher>&&, bool deferred, int64_t referrerAsyncOrder, AbstractModuleRecord* root = nullptr);
void provideFetchDirectly(JSGlobalObject*, JSModuleLoader*, const Identifier& key, ScriptFetchParameters::Type, JSValue moduleData);
// Loads, links and evaluates. Null without an exception if that cannot be done synchronously.
JS_EXPORT_PRIVATE AbstractModuleRecord* requireModuleDirectly(JSGlobalObject*, JSModuleLoader*, const Identifier& key, AbstractModuleRecord* root = nullptr);

} // namespace JSC
