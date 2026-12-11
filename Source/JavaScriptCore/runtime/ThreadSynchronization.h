/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/JSDestructibleObject.h>
#include <JavaScriptCore/ThreadScheduler.h>

namespace JSC {

// A waiter is woken and competes for the lock, which is faster than handing it over. One that has been losing for a while is
// given the lock. If it is asynchronous its thread may be busy or blocked, so the lock is only reserved for it, briefly.
class JSThreadLock final : public JSDestructibleObject {
public:
    using Base = JSDestructibleObject;

    template<typename CellType, SubspaceAccess>
    static CompleteSubspace* subspaceFor(VM& vm) { return &vm.destructibleObjectSpace(); }

    DECLARE_EXPORT_INFO;
    DECLARE_VISIT_CHILDREN;
    static void destroy(JSCell*);
    static JSThreadLock* create(VM&, Structure*);

    JSValue hold(JSGlobalObject*, JSValue function, const CallData&);
    // The function may be undefined.
    JSPromise* asyncHold(JSGlobalObject*, JSValue function);

private:
    friend class JSThreadCondition;

    // Even for hold(), where it names the thread. Odd for asyncHold(), where it names the call.
    using Holder = uint64_t;
    static Holder holderFor(VM& vm) { return (vm.groupMember()->threadID + 1) * 2; }
    static constexpr Holder nobody = 0;
    static constexpr Holder reserved = 1;
    static bool isAsync(Holder holder) { return (holder & 1) && holder != reserved; }
    Holder newAsyncHolder() { return m_lastAsyncHolder += 2; }

    struct AsyncRequest {
        Holder holder;
        JSPromise* promise;
        JSValue function;
        JSValue asyncContext;
    };
    // The requests of one thread, in order. The waiter is null from when it is woken until its task has run.
    struct AsyncQueue {
        uint64_t threadID;
        Deque<AsyncRequest> requests;
        RefPtr<ThreadWaiter> waiter;
        MonotonicTime since;
    };
    struct AsyncGrant {
        Holder holder { nobody };
        uint64_t threadID { 0 };
    };
    struct Sleeper {
        Ref<ThreadWaiter> waiter;
        Holder holder;
        MonotonicTime since;
    };

    JSThreadLock(VM& vm, Structure* structure)
        : Base(vm, structure)
    {
    }

    bool isHeldByCurrentThread(VM&);
    bool tryAcquire(Holder);
    bool tryAcquireEvenIfReserved(VM&, Holder) WTF_REQUIRES_LOCK(m_queueLock);
    void acquire(JSGlobalObject*, Holder, MonotonicTime since = { });
    bool release(Holder);
    bool releaseToWaiters(Holder) WTF_REQUIRES_LOCK(m_queueLock);
    bool wakeWaiters(Holder toRelease = nobody);
    void addSleeper(ThreadWaiter&, Holder, MonotonicTime since) WTF_REQUIRES_LOCK(m_queueLock);
    bool didSleep(ThreadWaiter&, Holder, bool givesUp, MonotonicTime& since);
    size_t indexOfQueue(uint64_t threadID) WTF_REQUIRES_LOCK(m_queueLock);
    void enqueue(VM&, const AsyncRequest&);
    void awaitTurn(VM&, uint64_t threadID, JSPromise*);
    void takeTurn(JSGlobalObject*, uint64_t threadID);
    void didAcquireAsync(JSGlobalObject*, const AsyncRequest&);

    std::atomic<Holder> m_holder { nobody };
    std::atomic<Holder> m_lastAsyncHolder { reserved };
    std::atomic<bool> m_mayHaveWaiters { false };
    Lock m_queueLock;
    AsyncGrant m_lastAsyncGrant WTF_GUARDED_BY_LOCK(m_queueLock);
    uint64_t m_reservedFor WTF_GUARDED_BY_LOCK(m_queueLock) { 0 };
    // Until then the lock is not handed over again, and a reservation stands.
    MonotonicTime m_endOfHandOver WTF_GUARDED_BY_LOCK(m_queueLock);
    // The one that has waited longest is first.
    Vector<Sleeper> m_sleepers WTF_GUARDED_BY_LOCK(m_queueLock);
    // Until this one runs, no other sleeper is woken, and they do not count for m_mayHaveWaiters.
    std::optional<Sleeper> m_wakingSleeper WTF_GUARDED_BY_LOCK(m_queueLock);
    Vector<AsyncQueue> m_asyncQueues WTF_GUARDED_BY_LOCK(m_queueLock);
};

class JSThreadCondition final : public JSDestructibleObject {
public:
    using Base = JSDestructibleObject;

    template<typename CellType, SubspaceAccess>
    static CompleteSubspace* subspaceFor(VM& vm) { return &vm.destructibleObjectSpace(); }

    DECLARE_EXPORT_INFO;
    static void destroy(JSCell*);
    static JSThreadCondition* create(VM&, Structure*);

    void wait(JSGlobalObject*, JSThreadLock*);
    JSPromise* asyncWait(JSGlobalObject*, JSThreadLock*);
    unsigned notify(unsigned count);

private:
    JSThreadCondition(VM& vm, Structure* structure)
        : Base(vm, structure)
    {
    }

    struct Waiter {
        Ref<ThreadWaiter> waiter;
        JSThreadLock* lock { nullptr }; // Only for wait() inside of hold(). The sleeper's stack keeps it alive.
        JSThreadLock::Holder holder { JSThreadLock::nobody };
    };

    Lock m_lock;
    Deque<Waiter> m_waiters WTF_GUARDED_BY_LOCK(m_lock);
};

// The key of a value in each JSThread::locals(). It has the main thread's value itself.
class JSThreadLocal final : public JSNonFinalObject {
public:
    using Base = JSNonFinalObject;

    template<typename CellType, SubspaceAccess>
    static CompleteSubspace* subspaceFor(VM& vm) { return &vm.cellSpace(); }

    DECLARE_EXPORT_INFO;
    DECLARE_VISIT_CHILDREN;
    static JSThreadLocal* create(VM&, Structure*);

    JSValue value(VM&);
    void setValue(VM&, JSValue);

private:
    JSThreadLocal(VM& vm, Structure* structure)
        : Base(vm, structure)
    {
    }

    WriteBarrier<Unknown> m_valueOfMainThread { UndefinedWriteBarrierTag };
};

} // namespace JSC
