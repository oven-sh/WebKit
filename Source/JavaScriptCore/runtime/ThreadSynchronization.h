/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/JSDestructibleObject.h>
#include <JavaScriptCore/ThreadScheduler.h>

namespace JSC {

class ThreadParker;
struct ThreadWait;

// The threads that sleep in a Lock or a Condition. Its own lock is held for a few instructions.
class ThreadParkerQueue {
public:
    void lock();
    void unlock() { m_isLocked.store(false, std::memory_order_release); }

    ThreadParker* first() const { return m_first.load(std::memory_order_relaxed); }
    void append(ThreadParker&);
    void prepend(ThreadParker&);
    void remove(ThreadParker&);

    static constexpr ptrdiff_t offsetOfFirst() { return OBJECT_OFFSETOF(ThreadParkerQueue, m_first); }

private:
    std::atomic<ThreadParker*> m_first { nullptr };
    std::atomic<bool> m_isLocked { false };
};

// A waiter is woken and competes for the lock, which is faster than handing it over. One that has been losing for a while is
// given the lock. If it is asynchronous its thread may be busy or blocked, so the lock is only reserved for it, briefly.
//
// Compiled code lets go with a plain store and then tests for waiters, and x86 can make those two in the other order. So a sleeper
// that has set mayHaveWaiters keeps looking at the lock until it has made the other threads fence. An asynchronous waiter sets needsFence.
class JSThreadLock final : public JSNonFinalObject {
public:
    using Base = JSNonFinalObject;

    template<typename CellType, SubspaceAccess>
    static CompleteSubspace* subspaceFor(VM& vm) { return &vm.cellSpace(); }

    DECLARE_EXPORT_INFO;
    DECLARE_VISIT_CHILDREN;
    static JSThreadLock* create(VM&, Structure*);
    static Structure* createStructureOfWaiters(VM&, JSGlobalObject*);

    JSValue hold(JSGlobalObject*, JSValue function, const CallData&);
    // The function may be undefined.
    JSPromise* asyncHold(JSGlobalObject*, JSValue function);

    // For an embedder that is about to call script at a time of its own choosing, which may take a lock too.
    JS_EXPORT_PRIVATE static bool isAnyHeldByCurrentThread(VM&);

    // For compiled code. The first has the lock unless it throws.
    // If it leaves the waiting to a ThreadWait, that ends with the lock in the innermost CompiledHold.
    void acquireAfterFailedAttempt(JSGlobalObject*, ThreadWait* = nullptr);
    void didReleaseWithoutFence(VM&);
    static void endCompiledHoldsBelow(VM&, const void* frame);

    // For ThreadOperations.js. Optimized code may have let go of the lock already when it calls the second.
    void beginBuiltinHold(JSGlobalObject*);
    static void endBuiltinHold(VM&);
    static void endBuiltinHoldsOfTopEntry(VM&);
    static constexpr ptrdiff_t offsetOfHolder() { return OBJECT_OFFSETOF(JSThreadLock, m_holder); }
    static constexpr ptrdiff_t offsetOfFlags() { return OBJECT_OFFSETOF(JSThreadLock, m_waitersAndFlags); }
    static constexpr uintptr_t mayHaveWaiters = 1;
    static constexpr uintptr_t needsFence = 2;
    static constexpr uintptr_t allFlags = mayHaveWaiters | needsFence;

private:
    friend class JSThreadCondition;
    class Waiters;

    // Even for hold(), where it names the thread. Odd for asyncHold(), where it names the call.
    using Holder = uint64_t;
    static Holder holderFor(VM& vm) { return vm.synchronizationState().lockHolder; }
    static constexpr Holder nobody = 0;
    static constexpr Holder reserved = 1;
    static bool isAsync(Holder holder) { return (holder & 1) && holder != reserved; }
    Holder newAsyncHolder(VM&);

    struct AsyncRequest {
        Holder holder;
        JSPromise* promise;
        JSValue function;
        JSValue asyncContext;
        JSCell* notifiedBy { nullptr }; // A JSThreadCondition.
    };

    JSThreadLock(VM& vm, Structure* structure)
        : Base(vm, structure)
    {
    }

    Waiters* waiters() const { return std::bit_cast<Waiters*>(m_waitersAndFlags.load(std::memory_order_acquire) & ~allFlags); }
    Waiters& ensureWaiters(VM&);

    // These need the lock of the waiters.
    void setMayHaveWaiters(bool);
    bool tryAcquireEvenIfReserved(Holder thread, Holder);
    bool passOn(Holder);
    void didFinishWaking();
    void didGrant(VM&, Holder, Ref<AsyncHolds>&&);

    bool isHeldByCurrentThread(VM&);
    bool tryAcquire(Holder);
    bool tryAcquireBySpinning(VM&, Holder);
    void acquire(VM&, Holder, bool isWaking, ThreadWait* = nullptr);
    static uintptr_t goOnAcquiring(VM&, ThreadWait&);
    bool watchForMissedRelease(VM&);
    void giveUp(VM&, Holder);
    bool release(VM&, Holder);
    bool releaseAsync(VM&, Holder);
    bool wakeWaiters(VM&, Holder toRelease = nobody);
    void enqueue(VM&, const AsyncRequest&);
    void awaitTurn(VM&, Holder thread, JSPromise*);
    void takeTurn(JSGlobalObject*, Holder thread);
    void didAcquireAsync(JSGlobalObject*, const AsyncRequest&);

    std::atomic<Holder> m_holder { nobody };
    std::atomic<uintptr_t> m_waitersAndFlags { 0 };
};

class JSThreadCondition final : public JSDestructibleObject {
public:
    using Base = JSDestructibleObject;

    template<typename CellType, SubspaceAccess>
    static CompleteSubspace* subspaceFor(VM& vm) { return &vm.destructibleObjectSpace(); }

    DECLARE_EXPORT_INFO;
    static void destroy(JSCell*);
    static JSThreadCondition* create(VM&, Structure*);

    // The continuation has to call endWait().
    void beginWait(JSGlobalObject*, VM&, JSThreadLock*, ThreadWait&, uintptr_t (*continuation)(VM&, ThreadWait&));
    // Returns the exception.
    static uintptr_t endWait(VM&, ThreadWait&);
    JSPromise* asyncWait(JSGlobalObject*, JSThreadLock*);
    unsigned notify(VM&, unsigned count);

    static constexpr ptrdiff_t offsetOfFirstWaiter() { return OBJECT_OFFSETOF(JSThreadCondition, m_waiters) + ThreadParkerQueue::offsetOfFirst(); }

private:
    JSThreadCondition(VM& vm, Structure* structure)
        : Base(vm, structure)
    {
    }

    void giveUp(VM&, JSThreadLock*, JSThreadLock::Holder);

    ThreadParkerQueue m_waiters;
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
    JSC_THREADS_CALL JSValue valueSlow(VM&);
    JSC_THREADS_CALL void setValueSlow(VM&, JSValue);

    JSThreadLocal(VM& vm, Structure* structure)
        : Base(vm, structure)
    {
    }

    WriteBarrier<Unknown> m_valueOfMainThread { UndefinedWriteBarrierTag };
};

// The DFG knows these.
JSC_DECLARE_HOST_FUNCTION(threadLockPrivateFuncBeginHold);
JSC_DECLARE_HOST_FUNCTION(threadLockPrivateFuncEndHold);
JSC_DECLARE_HOST_FUNCTION(threadLocalProtoGetterValue);
JSC_DECLARE_HOST_FUNCTION(threadLocalProtoSetterValue);

// For short steps of the embedder's JavaScript. It is recursive, and many objects have the same one. So do all other values.
// Its holder is neither preempted nor terminated, which would skip the `finally` that unlocks.
namespace LibraryLock {
JS_EXPORT_PRIVATE void lock(VM&, JSValue);
JS_EXPORT_PRIVATE void unlock(VM&, JSValue);
}

} // namespace JSC
