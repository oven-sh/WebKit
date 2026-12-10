/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/JSCJSValue.h>
#include <JavaScriptCore/ThreadLocks.h>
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
class ScriptFetchParameters;
class ScriptFetcher;
class VMGroup;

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
        // Null once the claim has ended.
        VM* owner;
        // The claim that this one was made in, or else the one that its thread was started in.
        RefPtr<Record> outer;
        // The claims of the modules that this one saw half evaluated. To other threads it is not finished before they are.
        Vector<Record*> unfinished;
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
    ALWAYS_INLINE void take(VM& vm, AbstractModuleRecord* module)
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

    // The module is being evaluated, and this thread goes on with it as a cyclic import does.
    bool isCyclic() const { return m_isCyclic; }

    // Waits for the claims of other threads, but not for one that this thread was started in, nor for one whose thread is
    // waiting for this thread, by claims and joins. Returns whether it waited, in which case the locks have been let go and
    // termination may have been thrown.
    JS_EXPORT_PRIVATE static bool waitFor(VM&, const void* key);

    // For JSThread.
    static RefPtr<Record> innermost(VM&);
    class JoinScope {
        WTF_MAKE_NONCOPYABLE(JoinScope);
    public:
        JoinScope(VM&, JSThread&);
        ~JoinScope();

    private:
        VM& m_vm;
    };

private:
    JS_EXPORT_PRIVATE void acquire(VM&, const void* key, UniquedStringImpl* name);
    JS_EXPORT_PRIVATE void takeSlow(VM&, AbstractModuleRecord*);
    JS_EXPORT_PRIVATE void releaseSlow();

    Record* m_record { nullptr };
    bool m_isCyclic { false };
};

// The rest is for threadsEnabled() only, under a ModuleLocker.

// Between two modules of a long load, which would otherwise hold up collections and the other threads' loads.
void letOtherThreadsUseModules(VM&);

// Returns when no other thread that can be waited for is evaluating the module or anything that it imports. May throw termination.
JS_EXPORT_PRIVATE void waitForEvaluationByOtherThreads(VM&, AbstractModuleRecord*);
// After that: whether the module's evaluation has begun on another thread, and may not end before this thread goes on.
bool isCyclicAcrossThreads(VM&, CyclicModuleRecord*);

// A top-level await can end on one thread while another is still in Evaluate() for an importer.
bool tryPostponeEndOfAsyncEvaluation(VM&, CyclicModuleRecord*, uint8_t status, JSValue result);
void resumePostponedEndsOfAsyncEvaluation(VM&);

// A promise that follows the given one, but is settled by this thread, which stays alive for it.
JS_EXPORT_PRIVATE JSPromise* settleOnCurrentThread(JSGlobalObject*, JSPromise*);

// The loader's chains of promises advance with the event loop of the root VM, which may be blocked in join(). Other threads
// load without them, and share only the records.
JS_EXPORT_PRIVATE bool loadsModulesDirectly(VM&);
void importModuleDirectly(JSGlobalObject*, JSModuleLoader*, JSPromise* result, const Identifier& key, const String& referrer, RefPtr<ScriptFetchParameters>&&, RefPtr<ScriptFetcher>&&, bool deferred, int64_t referrerAsyncOrder);
// Loads, links and evaluates. Null without an exception if that cannot be done synchronously.
JS_EXPORT_PRIVATE AbstractModuleRecord* requireModuleDirectly(JSGlobalObject*, JSModuleLoader*, const Identifier& key);

} // namespace JSC
