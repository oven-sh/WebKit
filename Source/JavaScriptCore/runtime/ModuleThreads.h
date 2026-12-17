/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/DeferredWorkTimer.h>
#include <JavaScriptCore/JSCJSValue.h>
#include <JavaScriptCore/ScriptFetchParameters.h>
#include <JavaScriptCore/ThreadLocks.h>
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
class JSScope;
class JSThread;
class ScriptFetcher;
class SyntheticSourceProvider;
class ThreadWaiter;
class VMGroup;
namespace AOT {
class Modules;
}
enum class InternalMicrotask : uint8_t;
enum class ModulePhase : uint8_t;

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
        // What the deferred imports of the module evaluate. Good while its status is Evaluating.
        Vector<AbstractModuleRecord*> gathered;
        // The modules of its cycle that have had their turn inside it.
        Vector<CyclicModuleRecord*> earlierMembers;
        // What it and they have gathered, until the claim ends. A mock can take away all other references of a compiled program to those.
        Vector<AbstractModuleRecord*> protectedModules;
        // The claim of InnerModuleEvaluation, and not one for a later step of the module.
        bool beganModule { false };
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
    // Under the ModuleLocker. It is the same claim whatever the module.
    void acquireForLink(VM&, CyclicModuleRecord*);

    // The path to claim for a key, under which each loader has a module of its own. JSModuleLoader::moduleScope() stands for
    // the loader, because a realm makes its own on demand.
    JS_EXPORT_PRIVATE static Identifier pathIn(VM&, JSScope* moduleScope, const Identifier& key);

    // For a record whose status already says that its evaluation is this thread's. Does not wait.
    ALWAYS_INLINE void take(VM& vm, CyclicModuleRecord* module)
    {
        if (threadsEnabled()) [[unlikely]]
            takeSlow(vm, module);
    }

    // Under the ModuleLocker.
    void didGather(AbstractModuleRecord*);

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
    // Unlike isUnfinishedOnOtherThread(), this counts the claims that this thread was started in.
    static bool isOwnedByOtherThread(VM&, const void* key);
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

// Follows the reactions of a promise to the top-level awaits that wait for it, until the function returns true for one.
bool anyModuleAwaits(JSPromise*, const ScopedLambda<bool(AbstractModuleRecord*)>&);

// The rest is for threadsEnabled() only, under a ModuleLocker.

SyntheticSourceProvider* syntheticProviderOf(JSValue moduleData);

// Between two modules of a long load, which would otherwise hold up collections and the other threads' loads.
void letOtherThreadsUseModules(VM&);

// ReadyForSyncExecution also looks at modules that are only deferred.
enum class WaitBefore : bool { Evaluation, CheckOfReadiness };
// Returns when no other thread that can be waited for is evaluating the module or anything that it imports. May throw termination.
JS_EXPORT_PRIVATE void waitForEvaluationByOtherThreads(JSGlobalObject*, AbstractModuleRecord*, WaitBefore = WaitBefore::Evaluation);
// After that: whether the module's evaluation has begun on another thread, and may not end before this thread goes on.
bool isCyclicAcrossThreads(VM&, CyclicModuleRecord*);

// A record, or the index of a compiled module, which may have none.
struct AnyModule {
    AbstractModuleRecord* record { nullptr };
    AOT::Modules* compiled { nullptr };
    uint32_t index { 0 };
};

// Until this is called, in any VM, waitForThreadInCycle() does nothing.
void expectHiddenCycles();
// Modules::keyOfCycle() does not know a cycle that code from disk closes either.
void didLinkToCompiledModule(AbstractModuleRecord*);
// `import defer` evaluates the modules with a top-level await behind it, so it can close a cycle. Before a module is evaluated,
// this waits for a thread that has entered such a cycle of it. Returns whether it waited. May throw termination.
bool waitForThreadInCycle(VM&, AnyModule);

// Around the waits for the first use of a deferred namespace. If its module leads back to this thread and the waits come to form a
// cycle, this is the thread that stops waiting. It then throws, where another would go on with an import that has not run.
class DeferredUseScope {
    WTF_MAKE_NONCOPYABLE(DeferredUseScope);
public:
    DeferredUseScope(VM&, AnyModule);
    ~DeferredUseScope();

private:
    const void* m_owner { nullptr };
};


// A top-level await can end on one thread while another is still in Evaluate() for the module or an importer.
bool tryPostponeEndOfAsyncEvaluation(VM&, CyclicModuleRecord*, uint8_t status, JSValue result);
void resumePostponedEndsOfAsyncEvaluation(JSGlobalObject*);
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
void importModuleDirectly(JSGlobalObject*, JSModuleLoader*, JSPromise* result, const Identifier& key, const String& referrer, RefPtr<ScriptFetchParameters>&&, RefPtr<ScriptFetcher>&&, ModulePhase, int64_t referrerAsyncOrder, AbstractModuleRecord* root = nullptr);
void provideFetchDirectly(JSGlobalObject*, JSModuleLoader*, const Identifier& key, ScriptFetchParameters::Type, JSValue moduleData);
// A promise of the record, with all that it imports loaded and nothing linked. The fetch of another loader can answer with it.
JS_EXPORT_PRIVATE JSPromise* loadRecordDirectly(JSGlobalObject*, JSModuleLoader*, const Identifier& key, const String& referrer, RefPtr<ScriptFetchParameters>&&);
// Loads, links and evaluates. Null without an exception if that cannot be done synchronously.
JS_EXPORT_PRIVATE AbstractModuleRecord* requireModuleDirectly(JSGlobalObject*, JSModuleLoader*, const Identifier& key, AbstractModuleRecord* root = nullptr);

} // namespace JSC
