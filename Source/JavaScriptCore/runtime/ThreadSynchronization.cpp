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
#include "TopExceptionScope.h"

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

ALWAYS_INLINE bool JSThreadLock::tryAcquire(Holder holder)
{
    Holder nobody = 0;
    return m_holder.compare_exchange_strong(nobody, holder);
}

void JSThreadLock::acquire(JSGlobalObject* globalObject, Holder holder)
{
    VM& vm = globalObject->vm();
    for (;;) {
        for (unsigned round = 0; round < 24; ++round) {
            if (!m_holder.load(std::memory_order_relaxed) && tryAcquire(holder))
                return;
            spinLoopPause(std::min(4u << round, 64u));
        }

        Ref waiter = ThreadWaiter::createSync(vm);
        {
            Locker locker { m_queueLock };
            m_mayHaveWaiters.store(true);
            if (tryAcquire(holder))
                return;
            m_sleepers.append(waiter.copyRef());
        }
        if (waiter->sleep() == ThreadWaiter::Result::Terminated) {
            Locker locker { m_queueLock };
            if (!m_sleepers.remove(waiter))
                wakeWaiters();
            return;
        }
    }
}

// False if somebody else has the lock, or nobody: Condition.prototype.asyncWait can have ended the hold.
bool JSThreadLock::release(Holder holder)
{
    if (!m_holder.compare_exchange_strong(holder, 0))
        return false;
    if (m_mayHaveWaiters.load()) {
        Locker locker { m_queueLock };
        wakeWaiters();
    }
    return true;
}

void JSThreadLock::wakeWaiters()
{
    m_sleepers.wake(1);
    for (auto& queue : m_asyncQueues) {
        if (RefPtr waiter = std::exchange(queue.waiter, nullptr))
            waiter->wake();
    }
    m_mayHaveWaiters.store(!m_sleepers.isEmpty());
}

JSValue JSThreadLock::hold(JSGlobalObject* globalObject, JSValue function, const CallData& callData)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    Holder holder = holderFor(vm);
    if (!tryAcquire(holder)) {
        if (m_holder.load() == holder || m_vmInAsyncHold.load() == &vm) {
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
    JSValue result = call(globalObject, function, callData, jsUndefined(), ArgList { });
    release(holder);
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

size_t JSThreadLock::indexOfQueue(VM& vm)
{
    return m_asyncQueues.findIf([&](auto& queue) {
        return queue.vm == &vm;
    });
}

void JSThreadLock::enqueue(VM& vm, const AsyncRequest& request)
{
    bool isFirst;
    {
        Locker locker { m_queueLock };
        isFirst = indexOfQueue(vm) == notFound;
        if (isFirst)
            m_asyncQueues.append({ &vm, { }, nullptr });
        m_asyncQueues[indexOfQueue(vm)].requests.append(request);
    }
    vm.writeBarrier(this);
    if (isFirst)
        awaitTurn(vm, request.promise);
}

void JSThreadLock::awaitTurn(VM& vm, JSPromise* promise)
{
    Ref waiter = ThreadWaiter::createAsync(vm, promise, { this }, [this](JSGlobalObject* globalObject, JSPromise*) {
        takeTurn(globalObject);
    });
    Locker locker { m_queueLock };
    m_mayHaveWaiters.store(true);
    if (isLocked())
        m_asyncQueues[indexOfQueue(vm)].waiter = WTF::move(waiter);
    else
        waiter->wake();
}

void JSThreadLock::takeTurn(JSGlobalObject* globalObject)
{
    VM& vm = globalObject->vm();
    std::optional<AsyncRequest> granted;
    JSPromise* next = nullptr;
    {
        Locker locker { m_queueLock };
        size_t index = indexOfQueue(vm);
        auto& requests = m_asyncQueues[index].requests;
        if (tryAcquire(requests.first().holder))
            granted = requests.takeFirst();
        if (requests.isEmpty())
            m_asyncQueues.removeAt(index);
        else
            next = requests.first().promise;
    }
    if (next)
        awaitTurn(vm, next);
    if (granted)
        didAcquireAsync(globalObject, *granted);
}

void JSThreadLock::didAcquireAsync(JSGlobalObject* globalObject, const AsyncRequest& request)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
    Holder holder = request.holder;

    if (request.function.isUndefined()) {
        auto* releaseFunction = JSNativeStdFunction::create(vm, globalObject, 0, "release"_s, [this, holder](JSGlobalObject* globalObject, CallFrame*) {
            auto scope = DECLARE_THROW_SCOPE(globalObject->vm());
            if (!release(holder))
                return throwVMError(globalObject, scope, "Lock has already been released"_s);
            return encodedJSUndefined();
        }, this);
        request.promise->resolve(globalObject, vm, releaseFunction);
        return;
    }

#if USE(BUN_JSC_ADDITIONS)
    AsyncContextSwapScope asyncContextScope(vm, globalObject, request.asyncContext);
#endif
    m_vmInAsyncHold.store(&vm);
    JSValue result = call(globalObject, request.function, JSC::getCallData(request.function), jsUndefined(), ArgList { });
    VM* self = &vm;
    m_vmInAsyncHold.compare_exchange_strong(self, nullptr);

    if (Exception* exception = scope.exception()) {
        release(holder);
        if (scope.clearExceptionExceptTermination())
            request.promise->reject(vm, exception);
        return;
    }
    if (auto* pending = dynamicDowncast<JSPromise>(result)) {
        auto* didSettle = JSNativeStdFunction::create(vm, globalObject, 0, emptyString(), [this, holder](JSGlobalObject*, CallFrame*) {
            release(holder);
            return encodedJSUndefined();
        }, this);
        pending->performPromiseThen(vm, globalObject, didSettle, didSettle, JSPromise::create(vm, globalObject->promiseStructure()));
    } else
        release(holder);
    request.promise->resolve(globalObject, vm, result);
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
    if (holder != JSThreadLock::holderFor(vm) && !JSThreadLock::isAsync(holder)) {
        throwTypeError(globalObject, scope, "Condition.prototype.wait requires the lock to be held"_s);
        return;
    }
    checkThreadMayBlock(globalObject, "Condition.prototype.wait"_s);
    RETURN_IF_EXCEPTION(scope, void());

    Ref waiter = ThreadWaiter::createSync(vm);
    {
        Locker locker { m_lock };
        m_waiters.append(waiter.copyRef());
    }
    lock->release(holder);
    if (waiter->sleep() == ThreadWaiter::Result::Terminated) {
        Locker locker { m_lock };
        if (!m_waiters.remove(waiter))
            m_waiters.wake(1);
        return;
    }
    lock->acquire(globalObject, holder);
}

JSPromise* JSThreadCondition::asyncWait(JSGlobalObject* globalObject, JSThreadLock* lock)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    auto holder = lock->m_holder.load();
    if (holder != JSThreadLock::holderFor(vm) && !JSThreadLock::isAsync(holder)) {
        throwTypeError(globalObject, scope, "Condition.prototype.asyncWait requires the lock to be held"_s);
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
        m_waiters.append(WTF::move(waiter));
    }
    lock->m_vmInAsyncHold.store(nullptr);
    lock->release(holder);
    return promise;
}

unsigned JSThreadCondition::notify(unsigned count)
{
    Locker locker { m_lock };
    return m_waiters.wake(count);
}

JSThreadLocal* JSThreadLocal::create(VM& vm, Structure* structure)
{
    auto* object = new (NotNull, allocateCell<JSThreadLocal>(vm)) JSThreadLocal(vm, structure);
    object->finishCreation(vm);
    return object;
}

} // namespace JSC
