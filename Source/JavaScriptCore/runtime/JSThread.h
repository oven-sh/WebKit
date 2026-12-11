/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/JSDestructibleObject.h>
#include <JavaScriptCore/ModuleThreads.h>
#include <JavaScriptCore/ThreadScheduler.h>

namespace JSC {

class Exception;
class JSCellButterfly;
class JSWeakMap;

class JSThread final : public JSDestructibleObject {
public:
    using Base = JSDestructibleObject;

    template<typename CellType, SubspaceAccess>
    static CompleteSubspace* subspaceFor(VM& vm) { return &vm.destructibleObjectSpace(); }

    DECLARE_EXPORT_INFO;
    DECLARE_VISIT_CHILDREN;
    static void destroy(JSCell*);

    // The first value is the function.
    static JSThread* create(VM&, Structure*, const ArgList& functionAndArguments);
    // Thread.current in a realm that has not started the calling thread. On the main thread that is every realm.
    static JSThread* createStandIn(JSGlobalObject*);
    JS_EXPORT_PRIVATE static uint64_t currentID(VM&);

    uint64_t id() const { return m_id; }
    uint64_t starterID() const { return m_starterID; }
    // That of the module whose evaluation started the thread.
    ModuleClaim::Record* moduleClaim() const { return m_moduleClaim.get(); }

    JSValue join(JSGlobalObject*);
    JSPromise* asyncJoin(JSGlobalObject*);

    // On its own thread.
    JSWeakMap* locals(VM&);
    JSWeakMap* localsIfAny() const { return m_locals.get(); }
    RefPtr<AwaitedImports>& awaitedImports() { return m_awaitedImports; }
    void callFunction(VM&);
    enum class Ending : uint8_t { Completed, Terminated, NeverStarted };
    // Needs no access to the heap.
    void didFinish(Ending);

    // For a thread that has failed. False if somebody has joined it, or handles the rejection.
    bool tryMakeFailureUncaught();
    void addJoiner(Ref<ThreadWaiter>&&);
    Exception* uncaughtException(VM&);

private:
    JSThread(VM&, Structure*, uint64_t id);

    void keepPromiseForJoiner(VM&, JSPromise*);
    void didReject(VM&, JSValue reason);
    void didFail(VM&, Exception*);
    JSObject* errorOfJoining(JSGlobalObject*);
    // Empty if the function has returned.
    JSValue thrownValue(JSGlobalObject*);

    const uint64_t m_id;
    const uint64_t m_starterID;
    RefPtr<ModuleClaim::Record> m_moduleClaim;
    RefPtr<AwaitedImports> m_awaitedImports;
    WriteBarrier<JSCellButterfly> m_functionAndArguments;
    WriteBarrier<Unknown> m_asyncContext;
    WriteBarrier<Unknown> m_result;
    WriteBarrier<Exception> m_exception;
    WriteBarrier<JSWeakMap> m_locals;
    bool m_isStandIn { false };
    bool m_didThrow { false };
    Ending m_ending { Ending::Completed };
    std::atomic<bool> m_hasJoiner { false };
    std::atomic<bool> m_hasAsyncJoiner { false };
    std::atomic<bool> m_isFinished { false };
    Lock m_lock;
    ThreadWaiterQueue m_joiners WTF_GUARDED_BY_LOCK(m_lock);
};

// Throws if the embedder does not let this thread block.
bool checkThreadMayBlock(JSGlobalObject*, ASCIILiteral functionName);

// Resolves the promise so that it settles on this thread, even if the value is a promise that another thread settles.
// didSettle is called first, as soon as the value has settled and on whichever thread that happens. The cell lives until then.
void resolveOnCurrentThread(JSGlobalObject*, JSPromise*, JSValue, JSCell*, Function<void()>&& didSettle = nullptr);

} // namespace JSC
