/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "JSThread.h"

#include "AsyncContextSwapScope.h"
#include "FunctionPrototype.h"
#include "GlobalObjectMethodTable.h"
#include "JSCInlines.h"
#include "JSCellButterfly.h"
#include "JSNativeStdFunction.h"
#include "JSPromise.h"
#include "JSWeakMapInlines.h"
#include "ThreadAPI.h"
#include "TopExceptionScope.h"
#include "TypedArrayController.h"

namespace JSC {

const ClassInfo JSThread::s_info = { "Thread"_s, &Base::s_info, nullptr, nullptr, CREATE_METHOD_TABLE(JSThread) };

bool checkThreadMayBlock(JSGlobalObject* globalObject, ASCIILiteral functionName)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    if (vm.isThreadVM() || vm.m_typedArrayController->isAtomicsWaitAllowedOnCurrentThread())
        return true;
    throwTypeError(globalObject, scope, makeString(functionName, " cannot block the current thread"_s));
    return false;
}

void resolveOnCurrentThread(JSGlobalObject* globalObject, JSPromise* promise, JSValue value, JSCell* cell, Function<void()>&& didSettle)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    JSPromise* source = JSPromise::create(vm, globalObject->promiseStructure());
    source->markAsHandled();
    source->resolve(globalObject, vm, value);

    auto settle = [source](JSGlobalObject* globalObject, JSPromise* promise) {
        VM& vm = globalObject->vm();
        if (source->status() == JSPromise::Status::Fulfilled)
            promise->fulfill(vm, source->result());
        else
            promise->reject(vm, source->result());
    };
    if (scope.exception() || source->status() != JSPromise::Status::Pending) {
        if (didSettle)
            didSettle();
        RETURN_IF_EXCEPTION(scope, void());
        RELEASE_AND_RETURN(scope, settle(globalObject, promise));
    }

    Ref waiter = ThreadWaiter::createAsync(vm, promise, { source }, WTF::move(settle));
    auto* reaction = JSNativeStdFunction::create(vm, globalObject, 0, emptyString(), [waiter = WTF::move(waiter), didSettle = WTF::move(didSettle)](JSGlobalObject*, CallFrame*) {
        if (didSettle)
            didSettle();
        waiter->wake();
        return encodedJSUndefined();
    }, cell);
    RELEASE_AND_RETURN(scope, source->performPromiseThen(vm, globalObject, reaction, reaction, JSPromise::create(vm, globalObject->promiseStructure())));
}

JSThread::JSThread(VM& vm, Structure* structure, uint64_t id)
    : Base(vm, structure)
    , m_id(id)
    , m_starterID(currentID(vm))
{
}

void JSThread::destroy(JSCell* cell)
{
    static_cast<JSThread*>(cell)->~JSThread();
}

JSThread* JSThread::create(VM& vm, Structure* structure, const ArgList& functionAndArguments)
{
    auto* values = JSCellButterfly::create(vm, CopyOnWriteArrayWithContiguous, functionAndArguments.size());
    for (unsigned i = 0; i < functionAndArguments.size(); ++i)
        values->setIndex(vm, i, functionAndArguments.at(i));

    auto* thread = new (NotNull, allocateCell<JSThread>(vm)) JSThread(vm, structure, vm.group()->scheduler().takeThreadID());
    thread->finishCreation(vm);
    thread->m_functionAndArguments.set(vm, thread, values);
    thread->m_moduleClaim = ModuleClaim::claimForNewThread(vm);
#if USE(BUN_JSC_ADDITIONS)
    thread->m_asyncContext.set(vm, thread, structure->realm()->asyncContextData()->getInternalField(0));
#endif
    return thread;
}

JSThread* JSThread::createStandIn(JSGlobalObject* globalObject)
{
    VM& vm = globalObject->vm();
    auto* thread = new (NotNull, allocateCell<JSThread>(vm)) JSThread(vm, globalObject->threadClassStructure(ThreadClass::Thread), currentID(vm));
    thread->m_isStandIn = true;
    thread->finishCreation(vm);
    return thread;
}

uint64_t JSThread::currentID(VM& vm)
{
    JSThread* thread = vm.groupMember()->thread;
    return thread ? thread->id() : 0;
}

template<typename Visitor>
void JSThread::visitChildrenImpl(JSCell* cell, Visitor& visitor)
{
    auto* thread = uncheckedDowncast<JSThread>(cell);
    ASSERT_GC_OBJECT_INHERITS(thread, info());
    Base::visitChildren(thread, visitor);
    visitor.append(thread->m_functionAndArguments);
    visitor.append(thread->m_asyncContext);
    visitor.append(thread->m_result);
    visitor.append(thread->m_exception);
    visitor.append(thread->m_locals);
}

DEFINE_VISIT_CHILDREN(JSThread);

JSWeakMap* JSThread::locals(VM& vm)
{
    if (!m_locals)
        m_locals.set(vm, this, JSWeakMap::create(vm, realm()->weakMapStructure()));
    return m_locals.get();
}

// Nobody can handle the rejection of a thread's promise before join() has returned it, so until then it is a failure of the thread.
void JSThread::keepPromiseForJoiner(VM& vm, JSPromise* promise)
{
    auto* onRejected = JSNativeStdFunction::create(vm, realm(), 1, emptyString(), [this](JSGlobalObject* globalObject, CallFrame* callFrame) {
        didReject(globalObject->vm(), callFrame->argument(0));
        return encodedJSUndefined();
    }, this);
    CellLocker locker { promise };
    if (promise->isHandled() || promise->status() == JSPromise::Status::Fulfilled)
        return;
    promise->setFlags(promise->flags() | JSPromise::isKeptForJoinerFlag);
    if (promise->status() == JSPromise::Status::Rejected) {
        locker.unlockEarly();
        return didReject(vm, promise->result());
    }
    // With two handlers it is not an inline reaction, which an unhandled promise cannot have.
    promise->performPromiseThen(vm, realm(), realm()->functionPrototype(), onRejected, JSPromise::create(vm, realm()->promiseStructure()));
    promise->setFlags(promise->flags() & ~JSPromise::isHandledFlag);
}

void JSThread::didReject(VM& vm, JSValue reason)
{
    Exception* exception = Exception::create(vm, reason, Exception::StackCaptureAction::DoNotCaptureStack);
#if USE(BUN_JSC_ADDITIONS)
    exception->setAsyncContext(vm, AsyncContextSwapScope::current(vm, realm()));
#endif
    didFail(vm, exception);
}

void JSThread::didFail(VM& vm, Exception* exception)
{
    if (m_hasJoiner.load())
        return;
    if (isThreadWithoutHooks(vm) && exception->value().isObject()) {
        Exception* copy = Exception::create(vm, copyOfFailure(realm(), exception->value()), Exception::StackCaptureAction::DoNotCaptureStack);
#if USE(BUN_JSC_ADDITIONS)
        copy->setAsyncContext(vm, exception->asyncContext());
#endif
        exception = copy;
    }
    m_exception.set(vm, this, exception);
    vm.group()->scheduler().threadDidFail(this);
}

static void givePromiseToJoiner(JSPromise* promise)
{
    CellLocker locker { promise };
    if (!(promise->flags() & JSPromise::isKeptForJoinerFlag))
        return;
    promise->setFlags(promise->flags() & ~JSPromise::isKeptForJoinerFlag);
    if (promise->status() == JSPromise::Status::Rejected && !promise->isHandled()) {
        JSGlobalObject* realm = promise->realm();
        realm->globalObjectMethodTable()->promiseRejectionTracker(realm, promise, JSPromiseRejectionOperation::Reject);
    }
}

void JSThread::callFunction(VM& vm)
{
    JSGlobalObject* globalObject = realm();
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);

    vm.didSynchronizeWithOtherThreads();
    vm.didReachSynchronizationPoint();
    JSValue function = m_functionAndArguments->get(0);
    MarkedArgumentBuffer arguments;
    for (unsigned i = 1; i < m_functionAndArguments->length(); ++i)
        arguments.append(m_functionAndArguments->get(i));
    RELEASE_ASSERT(!arguments.hasOverflowed());
    m_functionAndArguments.clear();

#if USE(BUN_JSC_ADDITIONS)
    AsyncContextSwapScope asyncContextScope(vm, globalObject, m_asyncContext.get());
    m_asyncContext.clear();
#endif
    JSValue result = call(globalObject, function, JSC::getCallData(function), jsUndefined(), arguments);
    if (Exception* exception = scope.exception()) {
        if (!scope.clearExceptionExceptTermination())
            return;
        m_didThrow = true;
        m_result.set(vm, this, exception->value());
        return didFail(vm, exception);
    }
    m_result.set(vm, this, result);
    if (auto* promise = dynamicDowncast<JSPromise>(result))
        keepPromiseForJoiner(vm, promise);
}

bool JSThread::tryMakeFailureUncaught()
{
    if (m_hasJoiner.load())
        return false;
    if (m_didThrow || !m_result)
        return true;
    auto* promise = uncheckedDowncast<JSPromise>(m_result.get());
    CellLocker locker { promise };
    if ((promise->flags() & (JSPromise::isHandledFlag | JSPromise::isKeptForJoinerFlag)) != JSPromise::isKeptForJoinerFlag)
        return false;
    promise->markAsHandled();
    return true;
}

Exception* JSThread::uncaughtException(VM& vm)
{
    vm.didSynchronizeWithOtherThreads();
    vm.didReachSynchronizationPoint();
    return m_exception ? m_exception.get() : Exception::create(vm, thrownValue(realm()), Exception::StackCaptureAction::DoNotCaptureStack);
}

void JSThread::didFinish(Ending ending)
{
    m_ending = ending == Ending::Completed && !m_result ? Ending::Terminated : ending;
    m_locals.clear();
    Locker locker { m_lock };
    m_isFinished.store(true);
    m_joiners.wake();
}

JSValue JSThread::thrownValue(JSGlobalObject* globalObject)
{
    globalObject->vm().didSynchronizeWithOtherThreads();
    globalObject->vm().didReachSynchronizationPoint();
    switch (m_ending) {
    case Ending::Completed:
        return m_didThrow ? m_result.get() : JSValue();
    case Ending::Terminated:
        return createError(globalObject, "Thread was terminated"_s);
    case Ending::NeverStarted:
        return createRangeError(globalObject, "Thread could not be started"_s);
    }
    RELEASE_ASSERT_NOT_REACHED();
}

// A join that could never end is an error.
JSObject* JSThread::errorOfJoining(JSGlobalObject* globalObject)
{
    if (m_id == currentID(globalObject->vm()))
        return createError(globalObject, "A thread cannot join itself"_s);
    if (m_isStandIn)
        return createError(globalObject, m_id ? "A thread cannot be joined through the Thread.current of another realm"_s : "The main thread cannot be joined"_s);
    return nullptr;
}

JSValue JSThread::join(JSGlobalObject* globalObject)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    if (JSObject* error = errorOfJoining(globalObject)) {
        throwException(globalObject, scope, error);
        return { };
    }

    if (!m_isFinished.load()) {
        checkThreadMayBlock(globalObject, "Thread.prototype.join"_s);
        RETURN_IF_EXCEPTION(scope, { });
    }
    m_hasJoiner.store(true);
    if (!m_isFinished.load()) {
        ModuleClaim::JoinScope joinScope { vm, *this };
        Ref waiter = ThreadWaiter::createSync(vm);
        addJoiner(waiter.copyRef());
        waiter->sleep();
        RETURN_IF_EXCEPTION(scope, { });
    }
    if (JSValue thrown = thrownValue(globalObject)) {
        throwException(globalObject, scope, thrown);
        return { };
    }
    scope.release();
    if (auto* promise = dynamicDowncast<JSPromise>(m_result.get()); promise && !m_hasAsyncJoiner.load())
        givePromiseToJoiner(promise);
    return m_result.get();
}

void JSThread::addJoiner(Ref<ThreadWaiter>&& waiter)
{
    Locker locker { m_lock };
    if (m_isFinished.load())
        waiter->wake();
    else
        m_joiners.append(WTF::move(waiter));
}

JSPromise* JSThread::asyncJoin(JSGlobalObject* globalObject)
{
    VM& vm = globalObject->vm();
    JSPromise* promise = JSPromise::create(vm, globalObject->promiseStructure());
    if (JSObject* error = errorOfJoining(globalObject)) {
        promise->reject(vm, error);
        return promise;
    }

    auto settle = [this](JSGlobalObject* globalObject, JSPromise* promise) {
        if (JSValue thrown = thrownValue(globalObject))
            promise->reject(globalObject->vm(), thrown);
        else
            resolveOnCurrentThread(globalObject, promise, m_result.get(), this);
    };
    m_hasJoiner.store(true);
    m_hasAsyncJoiner.store(true);
    if (m_isFinished.load())
        settle(globalObject, promise);
    else
        addJoiner(ThreadWaiter::createAsync(vm, promise, { this }, WTF::move(settle)));
    return promise;
}

} // namespace JSC
