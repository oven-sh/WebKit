/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadSynchronization.h"

#include "AsyncContextSwapScope.h"
#include "JSCInlines.h"
#include "JSNativeStdFunction.h"
#include "JSPromise.h"
#include "JSThread.h"
#include "JSWeakMapInlines.h"
#include "TopExceptionScope.h"
#include "WeakMapImplInlines.h"

namespace JSC {

const ClassInfo JSThreadLock::s_info = { "Lock"_s, &Base::s_info, nullptr, nullptr, CREATE_METHOD_TABLE(JSThreadLock) };
const ClassInfo JSThreadCondition::s_info = { "Condition"_s, &Base::s_info, nullptr, nullptr, CREATE_METHOD_TABLE(JSThreadCondition) };
const ClassInfo JSThreadLocal::s_info = { "ThreadLocal"_s, &Base::s_info, nullptr, nullptr, CREATE_METHOD_TABLE(JSThreadLocal) };

JSThreadLock* JSThreadLock::create(VM& vm, Structure* structure)
{
    auto* object = new (NotNull, allocateCell<JSThreadLock>(vm)) JSThreadLock(vm, structure);
    object->finishCreation(vm);
    return object;
}

void JSThreadLock::destroy(JSCell* cell)
{
    static_cast<JSThreadLock*>(cell)->~JSThreadLock();
}

template<typename Visitor>
void JSThreadLock::visitChildrenImpl(JSCell* cell, Visitor& visitor)
{
    auto* lock = uncheckedDowncast<JSThreadLock>(cell);
    ASSERT_GC_OBJECT_INHERITS(lock, info());
    Base::visitChildren(lock, visitor);
    Locker locker { lock->m_queueLock };
    for (auto& queue : lock->m_asyncQueues) {
        for (auto& request : queue.requests) {
            visitor.appendUnbarriered(request.promise);
            visitor.appendUnbarriered(request.function);
            visitor.appendUnbarriered(request.asyncContext);
        }
    }
}

DEFINE_VISIT_CHILDREN(JSThreadLock);

static constexpr Seconds timeUntilThreadLockIsFair = 1_ms;

ALWAYS_INLINE bool JSThreadLock::tryAcquire(Holder holder)
{
    Holder expected = nobody;
    return m_holder.compare_exchange_strong(expected, holder);
}

bool JSThreadLock::tryAcquireEvenIfReserved(VM& vm, Holder holder)
{
    if (m_holder.load() != reserved)
        return tryAcquire(holder);
    if (m_reservedFor != JSThread::currentID(vm) && MonotonicTime::now() < m_endOfHandOver)
        return false;
    m_holder.store(holder);
    return true;
}

// Has the lock unless it throws.
void JSThreadLock::acquire(JSGlobalObject* globalObject, Holder holder, MonotonicTime since)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    for (;;) {
        for (unsigned round = 0; round < 16; ++round) {
            if (m_holder.load(std::memory_order_relaxed) == nobody && tryAcquire(holder))
                return;
            if (!ThreadParker::shouldSpin(vm))
                break;
            spinLoopPause(std::min(4u << round, 64u));
        }

        if (!since)
            since = MonotonicTime::now();
        Ref waiter = ThreadWaiter::createSync(vm);
        MonotonicTime deadline = MonotonicTime::infinity();
        {
            Locker locker { m_queueLock };
            m_mayHaveWaiters.store(true);
            if (tryAcquireEvenIfReserved(vm, holder))
                return;
            if (m_holder.load() == reserved)
                deadline = m_endOfHandOver;
            addSleeper(waiter, holder, since);
        }

        auto result = waiter->sleep(deadline);
        EXCEPTION_ASSERT_UNUSED(result, !!scope.exception() == (result == ThreadWaiter::Result::Terminated));
        if (didSleep(waiter, holder, !!scope.exception(), since))
            return;
    }
}

void JSThreadLock::addSleeper(ThreadWaiter& waiter, Holder holder, MonotonicTime since)
{
    size_t index = std::ranges::upper_bound(m_sleepers, since, { }, &Sleeper::since) - m_sleepers.begin();
    m_sleepers.insert(index, Sleeper { waiter, holder, since });
}

// False if it has yet to take the lock.
bool JSThreadLock::didSleep(ThreadWaiter& waiter, Holder holder, bool givesUp, MonotonicTime& since)
{
    {
        Locker locker { m_queueLock };
        if (m_wakingSleeper && m_wakingSleeper->waiter.ptr() == &waiter) {
            since = std::exchange(m_wakingSleeper, std::nullopt)->since;
            if (!m_sleepers.isEmpty())
                m_mayHaveWaiters.store(true);
        } else {
            m_sleepers.removeFirstMatching([&](auto& sleeper) {
                return sleeper.waiter.ptr() == &waiter;
            });
        }
    }
    // Passes on the lock or the wake-up, if it was given either.
    if (givesUp && !wakeWaiters(holder))
        wakeWaiters();
    return givesUp || m_holder.load() == holder;
}

// False if somebody else has the lock, or nobody: Condition.prototype.asyncWait can have ended the hold.
bool JSThreadLock::release(Holder holder)
{
    if (m_mayHaveWaiters.load(std::memory_order_relaxed))
        return wakeWaiters(holder);
    if (!m_holder.compare_exchange_strong(holder, nobody))
        return false;
    if (m_mayHaveWaiters.load())
        wakeWaiters();
    return true;
}

bool JSThreadLock::releaseToWaiters(Holder holder)
{
    Holder next = nobody;
    uint64_t reservedFor = 0;
    MonotonicTime now = MonotonicTime::now();
    if (now >= m_endOfHandOver) {
        MonotonicTime oldest = now - timeUntilThreadLockIsFair;
        if (m_wakingSleeper)
            oldest = std::min(oldest, m_wakingSleeper->since);
        else if (!m_sleepers.isEmpty() && m_sleepers.first().since < oldest) {
            oldest = m_sleepers.first().since;
            next = m_sleepers.first().holder;
        }
        for (auto& queue : m_asyncQueues) {
            if (queue.waiter && queue.since < oldest) {
                oldest = queue.since;
                next = reserved;
                reservedFor = queue.threadID;
            }
        }
    }

    if (!m_holder.compare_exchange_strong(holder, next))
        return false;
    if (next != nobody) {
        m_reservedFor = reservedFor;
        m_endOfHandOver = now + timeUntilThreadLockIsFair;
    }
    return true;
}

// False if that holder does not have the lock.
bool JSThreadLock::wakeWaiters(Holder toRelease)
{
    RefPtr<ThreadWaiter> sleeper;
    {
        Locker locker { m_queueLock };
        if (toRelease != nobody && !releaseToWaiters(toRelease))
            return false;
        if (!m_wakingSleeper && !m_sleepers.isEmpty()) {
            m_wakingSleeper = WTF::move(m_sleepers.first());
            sleeper = m_wakingSleeper->waiter.ptr();
            m_sleepers.removeAt(0);
        }
        for (auto& queue : m_asyncQueues) {
            if (RefPtr waiter = std::exchange(queue.waiter, nullptr))
                waiter->wake();
        }
        m_mayHaveWaiters.store(false);
    }
    // This takes longer than others spin, and the next holder may need m_queueLock to let go.
    if (sleeper)
        sleeper->wake();
    return true;
}

// An asynchronous hold counts, because what ends it is waiting for this thread's event loop.
bool JSThreadLock::isHeldByCurrentThread(VM& vm)
{
    if (Holder holder = m_holder.load(); !isAsync(holder))
        return holder == holderFor(vm);
    Locker locker { m_queueLock };
    return m_holder.load() == m_lastAsyncGrant.holder && m_lastAsyncGrant.threadID == JSThread::currentID(vm);
}

JSValue JSThreadLock::hold(JSGlobalObject* globalObject, JSValue function, const CallData& callData)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    Holder holder = holderFor(vm);
    if (!tryAcquire(holder)) {
        if (isHeldByCurrentThread(vm)) {
            throwException(globalObject, scope, createError(globalObject, "Lock is not recursive"_s));
            return { };
        }
        checkThreadMayBlock(globalObject, "Lock.prototype.hold"_s);
        RETURN_IF_EXCEPTION(scope, { });
        acquire(globalObject, holder);
        if (scope.exception()) [[unlikely]]
            return { };
    }
    scope.release();
    vm.didSynchronizeWithOtherThreads();
    vm.didReachSynchronizationPoint();
    MovableCallScope movable { vm };
    JSValue result = call(globalObject, function, callData, jsUndefined(), ArgList { });
    release(holder);
    vm.didReachSynchronizationPoint();
    return result;
}

JSPromise* JSThreadLock::asyncHold(JSGlobalObject* globalObject, JSValue function)
{
    VM& vm = globalObject->vm();
    JSPromise* promise = JSPromise::create(vm, globalObject->promiseStructure());
    JSValue asyncContext = jsUndefined();
#if USE(BUN_JSC_ADDITIONS)
    asyncContext = globalObject->asyncContextData()->getInternalField(0);
#endif
    enqueue(vm, { newAsyncHolder(), promise, function, asyncContext });
    return promise;
}

size_t JSThreadLock::indexOfQueue(uint64_t threadID)
{
    return m_asyncQueues.findIf([&](auto& queue) {
        return queue.threadID == threadID;
    });
}

void JSThreadLock::enqueue(VM& vm, const AsyncRequest& request)
{
    uint64_t threadID = JSThread::currentID(vm);
    bool isFirst;
    {
        Locker locker { m_queueLock };
        isFirst = indexOfQueue(threadID) == notFound;
        if (isFirst)
            m_asyncQueues.append({ threadID, { }, nullptr, MonotonicTime::now() });
        m_asyncQueues[indexOfQueue(threadID)].requests.append(request);
    }
    vm.writeBarrier(this);
    if (isFirst)
        awaitTurn(vm, threadID, request.promise);
}

void JSThreadLock::awaitTurn(VM& vm, uint64_t threadID, JSPromise* promise)
{
    Ref waiter = ThreadWaiter::createAsync(vm, promise, { this }, [this, threadID](JSGlobalObject* globalObject, JSPromise*) {
        takeTurn(globalObject, threadID);
    });
    Locker locker { m_queueLock };
    m_mayHaveWaiters.store(true);
    // Nothing announces the end of a reservation.
    if (Holder holder = m_holder.load(); holder != nobody && holder != reserved)
        m_asyncQueues[indexOfQueue(threadID)].waiter = WTF::move(waiter);
    else
        waiter->wake();
}

void JSThreadLock::takeTurn(JSGlobalObject* globalObject, uint64_t threadID)
{
    VM& vm = globalObject->vm();
    std::optional<AsyncRequest> granted;
    JSPromise* next = nullptr;
    {
        Locker locker { m_queueLock };
        size_t index = indexOfQueue(threadID);
        auto& requests = m_asyncQueues[index].requests;
        if (tryAcquireEvenIfReserved(vm, requests.first().holder)) {
            granted = requests.takeFirst();
            m_lastAsyncGrant = { granted->holder, JSThread::currentID(vm) };
            m_asyncQueues[index].since = MonotonicTime::now();
        }
        if (requests.isEmpty())
            m_asyncQueues.removeAt(index);
        else
            next = requests.first().promise;
    }
    if (next)
        awaitTurn(vm, threadID, next);
    if (granted)
        didAcquireAsync(globalObject, *granted);
}

void JSThreadLock::didAcquireAsync(JSGlobalObject* globalObject, const AsyncRequest& request)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
    vm.didSynchronizeWithOtherThreads();
    vm.didReachSynchronizationPoint();
    Holder holder = request.holder;

    if (request.function.isUndefined()) {
        auto* releaseFunction = JSNativeStdFunction::create(vm, globalObject, 0, "release"_s, [this, holder](JSGlobalObject* globalObject, CallFrame*) {
            auto scope = DECLARE_THROW_SCOPE(globalObject->vm());
            if (!release(holder))
                return throwVMError(globalObject, scope, "Lock has already been released"_s);
            globalObject->vm().didReachSynchronizationPoint();
            return encodedJSUndefined();
        }, this);
        request.promise->fulfill(vm, releaseFunction);
        return;
    }

#if USE(BUN_JSC_ADDITIONS)
    AsyncContextSwapScope asyncContextScope(vm, globalObject, request.asyncContext);
#endif
    JSValue result = call(globalObject, request.function, JSC::getCallData(request.function), jsUndefined(), ArgList { });
    if (Exception* exception = scope.exception()) {
        release(holder);
        if (scope.clearExceptionExceptTermination())
            request.promise->reject(vm, exception);
        return;
    }
    resolveOnCurrentThread(globalObject, request.promise, result, this, [this, holder] {
        release(holder);
    });
    scope.assertNoExceptionExceptTermination();
}

JSThreadCondition* JSThreadCondition::create(VM& vm, Structure* structure)
{
    auto* object = new (NotNull, allocateCell<JSThreadCondition>(vm)) JSThreadCondition(vm, structure);
    object->finishCreation(vm);
    return object;
}

void JSThreadCondition::destroy(JSCell* cell)
{
    static_cast<JSThreadCondition*>(cell)->~JSThreadCondition();
}

void JSThreadCondition::wait(JSGlobalObject* globalObject, JSThreadLock* lock)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    auto holder = lock->m_holder.load();
    if (!lock->isHeldByCurrentThread(vm)) {
        throwTypeError(globalObject, scope, "Condition.prototype.wait requires the lock to be held by this thread"_s);
        return;
    }
    checkThreadMayBlock(globalObject, "Condition.prototype.wait"_s);
    RETURN_IF_EXCEPTION(scope, void());

    Ref waiter = ThreadWaiter::createSync(vm);
    {
        Locker locker { m_lock };
        m_waiters.append({ waiter.copyRef(), JSThreadLock::isAsync(holder) ? nullptr : lock, holder });
    }
    lock->release(holder);
    waiter->sleep();
    bool wasNotified = true;
    if (scope.exception()) [[unlikely]] {
        Locker locker { m_lock };
        wasNotified = !m_waiters.removeFirstMatching([&](auto& each) {
            return each.waiter.ptr() == waiter.ptr();
        });
    }
    MonotonicTime since;
    if (JSThreadLock::isAsync(holder) ? !scope.exception() : !lock->didSleep(waiter, holder, !!scope.exception(), since))
        lock->acquire(globalObject, holder, since);
    if (scope.exception()) [[unlikely]] {
        if (wasNotified)
            notify(1);
        return;
    }
    vm.didSynchronizeWithOtherThreads();
    vm.didReachSynchronizationPoint();
    if (JSThreadLock::isAsync(holder)) {
        Locker locker { lock->m_queueLock };
        lock->m_lastAsyncGrant = { holder, JSThread::currentID(vm) };
    }
}

JSPromise* JSThreadCondition::asyncWait(JSGlobalObject* globalObject, JSThreadLock* lock)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    auto holder = lock->m_holder.load();
    if (!lock->isHeldByCurrentThread(vm)) {
        throwTypeError(globalObject, scope, "Condition.prototype.asyncWait requires the lock to be held by this thread"_s);
        return nullptr;
    }

    // An asynchronous hold goes on afterwards, so whatever was going to end it still does.
    auto nextHolder = JSThreadLock::isAsync(holder) ? holder : lock->newAsyncHolder();
    JSPromise* promise = JSPromise::create(vm, globalObject->promiseStructure());
    Ref waiter = ThreadWaiter::createAsync(vm, promise, { this, lock }, [lock, nextHolder](JSGlobalObject* globalObject, JSPromise* promise) {
        lock->enqueue(globalObject->vm(), { nextHolder, promise, jsUndefined(), jsUndefined() });
    });
    {
        Locker locker { m_lock };
        m_waiters.append({ WTF::move(waiter) });
    }
    lock->release(holder);
    vm.didReachSynchronizationPoint();
    return promise;
}

unsigned JSThreadCondition::notify(unsigned count)
{
    vm().didReachSynchronizationPoint();
    auto notifier = JSThreadLock::holderFor(vm());
    unsigned notified = 0;
    Locker locker { m_lock };
    while (notified < count && !m_waiters.isEmpty()) {
        Waiter next = m_waiters.takeFirst();
        JSThreadLock* lock = next.lock;
        if (!lock || lock->m_holder.load() != notifier || next.waiter->vm().groupMember()->isTerminated.load()) {
            notified += next.waiter->wake();
            continue;
        }
        // It would only wake up to wait for this thread.
        Locker queueLocker { lock->m_queueLock };
        lock->m_mayHaveWaiters.store(true);
        lock->addSleeper(next.waiter, next.holder, MonotonicTime::now());
        ++notified;
    }
    return notified;
}

JSThreadLocal* JSThreadLocal::create(VM& vm, Structure* structure)
{
    auto* object = new (NotNull, allocateCell<JSThreadLocal>(vm)) JSThreadLocal(vm, structure);
    object->finishCreation(vm);
    return object;
}

template<typename Visitor>
void JSThreadLocal::visitChildrenImpl(JSCell* cell, Visitor& visitor)
{
    auto* local = uncheckedDowncast<JSThreadLocal>(cell);
    ASSERT_GC_OBJECT_INHERITS(local, info());
    Base::visitChildren(local, visitor);
    visitor.append(local->m_valueOfMainThread);
}

DEFINE_VISIT_CHILDREN(JSThreadLocal);

JSValue JSThreadLocal::value(VM& vm)
{
    if (JSThread* thread = vm.groupMember()->thread)
        return thread->locals(vm)->get(this);
    return m_valueOfMainThread.get();
}

void JSThreadLocal::setValue(VM& vm, JSValue value)
{
    if (JSThread* thread = vm.groupMember()->thread)
        thread->locals(vm)->set(vm, this, value);
    else
        m_valueOfMainThread.set(vm, this, value);
}

} // namespace JSC
