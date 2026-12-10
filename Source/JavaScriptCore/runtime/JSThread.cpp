/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "JSThread.h"

#include "AsyncContextSwapScope.h"
#include "FunctionPrototype.h"
#include "JSCInlines.h"
#include "JSCellButterfly.h"
#include "JSPromise.h"
#include "JSWeakMapInlines.h"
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

JSThread::JSThread(VM& vm, Structure* structure, uint64_t id)
    : Base(vm, structure)
    , m_id(id)
    , m_moduleClaim(id ? ModuleClaim::innermost(vm) : nullptr)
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
#if USE(BUN_JSC_ADDITIONS)
    thread->m_asyncContext.set(vm, thread, structure->realm()->asyncContextData()->getInternalField(0));
#endif
    return thread;
}

JSThread* JSThread::current(JSGlobalObject* globalObject)
{
    VM& vm = globalObject->vm();
    JSThread*& thread = vm.groupMember()->thread;
    if (!thread) {
        auto* mainThread = new (NotNull, allocateCell<JSThread>(vm)) JSThread(vm, globalObject->threadClassStructure(ThreadClass::Thread), 0);
        mainThread->finishCreation(vm);
        thread = mainThread;
    }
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
    visitor.append(thread->m_locals);
}

DEFINE_VISIT_CHILDREN(JSThread);

JSWeakMap* JSThread::locals(JSGlobalObject* globalObject)
{
    if (!m_locals) {
        VM& vm = globalObject->vm();
        m_locals.set(vm, this, JSWeakMap::create(vm, globalObject->weakMapStructure()));
    }
    return m_locals.get();
}

void JSThread::callFunction(VM& vm)
{
    JSGlobalObject* globalObject = realm();
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);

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
        result = exception->value();
    } else if (auto* promise = dynamicDowncast<JSPromise>(result)) {
        // Like an exception, a rejection is for whoever joins, who cannot get at it before this thread has ended.
        promise->performPromiseThen(vm, globalObject, jsUndefined(), globalObject->functionPrototype(), JSPromise::create(vm, globalObject->promiseStructure()));
    }
    m_result.set(vm, this, result);
}

void JSThread::didFinish(bool wasTerminated)
{
    m_wasTerminated = wasTerminated;
    m_locals.clear();
    Locker locker { m_lock };
    m_isFinished = true;
    m_joiners.wake();
}

JSValue JSThread::outcome(JSGlobalObject* globalObject)
{
    auto scope = DECLARE_THROW_SCOPE(globalObject->vm());
    if (!m_wasTerminated && !m_didThrow)
        return m_result.get();
    throwException(globalObject, scope, m_wasTerminated ? createError(globalObject, "Thread was terminated"_s) : m_result.get());
    return { };
}

JSValue JSThread::join(JSGlobalObject* globalObject)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    if (this == vm.groupMember()->thread || !m_id) {
        throwException(globalObject, scope, createError(globalObject, this == vm.groupMember()->thread ? "A thread cannot join itself"_s : "The main thread cannot be joined"_s));
        return { };
    }

    RefPtr<ThreadWaiter> waiter;
    {
        Locker locker { m_lock };
        if (!m_isFinished) {
            waiter = ThreadWaiter::createSync(vm);
            m_joiners.append(*waiter);
        }
    }
    if (waiter) {
        checkThreadMayBlock(globalObject, "Thread.prototype.join"_s);
        RETURN_IF_EXCEPTION(scope, { });
        ModuleClaim::JoinScope joinScope { vm, *this };
        waiter->sleep();
        RETURN_IF_EXCEPTION(scope, { });
    }
    RELEASE_AND_RETURN(scope, outcome(globalObject));
}

JSPromise* JSThread::asyncJoin(JSGlobalObject* globalObject)
{
    VM& vm = globalObject->vm();
    JSPromise* promise = JSPromise::create(vm, globalObject->promiseStructure());
    if (this == vm.groupMember()->thread || !m_id) {
        promise->reject(vm, createError(globalObject, this == vm.groupMember()->thread ? "A thread cannot join itself"_s : "The main thread cannot be joined"_s));
        return promise;
    }

    Ref waiter = ThreadWaiter::createAsync(vm, promise, { this }, [this](JSGlobalObject* globalObject, JSPromise* promise) {
        VM& vm = globalObject->vm();
        if (m_wasTerminated)
            promise->reject(vm, createError(globalObject, "Thread was terminated"_s));
        else if (m_didThrow)
            promise->reject(vm, m_result.get());
        else
            promise->resolve(globalObject, vm, m_result.get());
    });
    Locker locker { m_lock };
    if (m_isFinished)
        waiter->wake();
    else
        m_joiners.append(WTF::move(waiter));
    return promise;
}

} // namespace JSC
