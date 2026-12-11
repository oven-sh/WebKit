/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "JSThread.h"

#include "AOTCompiledCall.h"
#include "AsyncContextSwapScope.h"
#include "FunctionPrototype.h"
#include "GlobalObjectMethodTable.h"
#include "JSCInlines.h"
#include "JSCellButterfly.h"
#include "JSNativeStdFunction.h"
#include "JSPromise.h"
#include "JSWeakMapInlines.h"
#include "ThreadCarrier.h"
#include "TopExceptionScope.h"
#include "TypedArrayController.h"
#include "VMEntryScopeInlines.h"
#include <wtf/text/MakeString.h>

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

void ThreadMailbox::add(ThreadWaiter& waiter)
{
    waiter.ref();
    waiter.m_mailbox = this;
    waiter.m_isInMailbox = true;
    Locker locker { m_lock };
    m_waiters.append(&waiter);
}

bool ThreadMailbox::wake(ThreadWaiter& waiter)
{
    Locker locker { m_lock };
    if (waiter.m_state.exchange(ThreadWaiter::State::Woken) == ThreadWaiter::State::Woken)
        return true;
    if (!waiter.m_isInMailbox) {
        locker.unlockEarly();
        return waiter.scheduleContinuation();
    }
    m_waiters.remove(&waiter);
    m_wokenWaiters.append(&waiter);
    didGetTask(locker);
    return true;
}

void ThreadMailbox::didGetTask(Locker<Lock>& locker) WTF_IGNORES_THREAD_SAFETY_ANALYSIS
{
    ThreadParker* sleeper = std::exchange(m_sleeper, nullptr);
    VM* vmInEventLoop = m_vmInEventLoop;
    locker.unlockEarly();
    if (sleeper)
        sleeper->unpark(VMGroup::currentVM());
    if (!vmInEventLoop)
        return;
    vmInEventLoop->group()->scheduler().client().postTask(*vmInEventLoop, [](VM& vm) {
        JSThread* thread = vm.groupMember()->thread;
        while (thread && thread->ensureMailbox().runTask(vm)) { }
    });
}

bool ThreadMailbox::runTask(VM& vm)
{
    Locker locker { m_lock };
    if (m_wokenWaiters.isEmpty()) {
        if (m_failedThreads.isEmpty())
            return false;
        JSThread* failed = m_failedThreads.takeFirst();
        locker.unlockEarly();
        vm.group()->scheduler().checkFailure(vm, failed);
        return true;
    }
    // It stays in the list, which keeps its cells alive.
    Ref waiter = adoptRef(*m_wokenWaiters.head());
    {
        DropLockForScope dropLock { locker };
        auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
        JSGlobalObject* realm = waiter->m_promise->realm();
        vm.didSynchronizeWithOtherThreads();
        std::exchange(waiter->m_continuation, nullptr)(realm, waiter->m_promise);
        if (Exception* exception = scope.exception(); exception && scope.clearExceptionExceptTermination())
            realm->globalObjectMethodTable()->reportUncaughtExceptionAtEventLoop(realm, exception);
    }
    m_wokenWaiters.remove(waiter.ptr());
    return true;
}

auto ThreadMailbox::prepareToWait(ThreadParker& parker) -> Wait
{
    Locker locker { m_lock };
    if (!m_wokenWaiters.isEmpty() || !m_failedThreads.isEmpty())
        return Wait::HasTask;
    if (m_waiters.isEmpty())
        return Wait::NothingLeft;
    m_sleeper = &parker;
    return Wait::WillUnpark;
}

bool ThreadMailbox::cancelWait()
{
    Locker locker { m_lock };
    return std::exchange(m_sleeper, nullptr);
}

// Taking a ticket locks the realm, so it is not done under m_lock.
void ThreadMailbox::enterEventLoop(VM& vm)
{
    Locker locker { m_lock };
    while (ThreadWaiter* first = m_wokenWaiters.head() ?: m_waiters.head()) {
        Ref waiter = adoptRef(*first);
        {
            DropLockForScope dropLock { locker };
            waiter->takeTicket();
        }
        bool isWoken = waiter->m_state.load() == ThreadWaiter::State::Woken;
        (isWoken ? m_wokenWaiters : m_waiters).remove(first);
        waiter->m_isInMailbox = false;
        DropLockForScope dropLock { locker };
        if (isWoken)
            waiter->scheduleContinuation();
    }
    m_vmInEventLoop = &vm;
    if (!m_failedThreads.isEmpty())
        didGetTask(locker);
}

void ThreadMailbox::leaveEventLoop()
{
    Locker locker { m_lock };
    m_vmInEventLoop = nullptr;
}

ALWAYS_INLINE JSThread::JSThread(VM& vm, Structure* structure, uint64_t id)
    : Base(vm, structure)
    , m_id(id)
{
}

JSThread* JSThread::create(VM& vm, Structure* structure, const ArgList& functionAndArguments)
{
    size_t numberOfArguments = functionAndArguments.size() - 1;
    JSCellButterfly* list = nullptr;
    if (numberOfArguments > numberOfInlineArguments) [[unlikely]] {
        list = JSCellButterfly::create(vm, CopyOnWriteArrayWithContiguous, numberOfArguments);
        for (unsigned i = 0; i < numberOfArguments; ++i)
            list->setIndex(vm, i, functionAndArguments.at(i + 1));
    }
    ModuleClaim::Record* claim = ModuleClaim::claimForNewThread(vm);

    VMGroupMember& member = *vm.groupMember();
    auto* thread = new (NotNull, allocateCell<JSThread>(vm)) JSThread(vm, structure, member.carrier->takeThreadID());
    thread->m_values[0].setWithoutWriteBarrier(functionAndArguments.at(0));
    thread->m_values[1].setWithoutWriteBarrier(vm.isAsyncContextTrackingEnabled() ? structure->realm()->asyncContextData()->getInternalField(0) : jsUndefined());
    if (list)
        thread->m_values[2].setWithoutWriteBarrier(list);
    else {
        for (unsigned i = 0; i < numberOfArguments; ++i)
            thread->m_values[2 + i].setWithoutWriteBarrier(functionAndArguments.at(i + 1));
    }
    thread->m_numberOfArguments = std::min<size_t>(numberOfArguments, numberOfInlineArguments + 1);
    thread->m_starter.setWithoutWriteBarrier(member.thread);
    thread->m_moduleClaim = claim;
    thread->finishCreation(vm);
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

template<typename Visitor>
void JSThread::visitChildrenImpl(JSCell* cell, Visitor& visitor)
{
    auto* thread = uncheckedDowncast<JSThread>(cell);
    ASSERT_GC_OBJECT_INHERITS(thread, info());
    Base::visitChildren(thread, visitor);
    visitor.appendValues(thread->m_values.data(), thread->m_values.size());
    visitor.append(thread->m_starter);
    if (!thread->mailbox())
        return;
    Locker locker { thread->m_lock };
    ThreadMailbox* mailbox = thread->mailbox();
    if (!mailbox)
        return;
    Locker mailboxLocker { mailbox->m_lock };
    for (ThreadWaiter* waiter : { mailbox->m_waiters.head(), mailbox->m_wokenWaiters.head() }) {
        for (; waiter; waiter = waiter->next()) {
            visitor.appendUnbarriered(waiter->m_promise);
            for (JSCell* each : waiter->m_cells)
                visitor.appendUnbarriered(each);
        }
    }
    for (JSThread* failed : mailbox->m_failedThreads)
        visitor.appendUnbarriered(failed);
}

DEFINE_VISIT_CHILDREN(JSThread);

JSWeakMap* JSThread::locals(VM& vm)
{
    if (!mapOfLocals())
        mapOfLocals().set(vm, this, JSWeakMap::create(vm, realm()->weakMapStructure()));
    return uncheckedDowncast<JSWeakMap>(mapOfLocals().get());
}

ThreadMailbox* JSThread::mailboxUnlessFinished()
{
    if (m_state.fetch_or(hasMailboxBit) & isFinishedBit)
        return nullptr;
    if (!mailbox())
        m_mailbox.store(&adoptRef(*new ThreadMailbox).leakRef(), std::memory_order_release);
    return mailbox();
}

ThreadMailbox& JSThread::ensureMailbox()
{
    if (ThreadMailbox* existing = mailbox())
        return *existing;
    Locker locker { m_lock };
    return *mailboxUnlessFinished();
}

bool JSThread::tryLeaveFailureToStarter(VM& vm)
{
    JSThread* starter = m_starter.get();
    if (!starter)
        return false;
    Locker locker { starter->m_lock };
    RefPtr mailbox = starter->mailboxUnlessFinished();
    if (!mailbox)
        return false;
    Locker mailboxLocker { mailbox->m_lock };
    mailbox->m_failedThreads.append(this);
    locker.unlockEarly();
    mailbox->didGetTask(mailboxLocker);
    vm.writeBarrier(starter);
    return true;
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
    this->exception().set(vm, this, exception);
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
    std::array<EncodedJSValue, 2 + numberOfInlineArguments> values;
    for (size_t i = 0; i < values.size(); ++i) {
        values[i] = JSValue::encode(m_values[i].get());
        m_values[i].clear();
    }
    JSObject* function = asObject(JSValue::decode(values[0]));
    ArgList arguments { &values[2], m_numberOfArguments };
    if (m_numberOfArguments > numberOfInlineArguments) [[unlikely]] {
        auto* list = uncheckedDowncast<JSCellButterfly>(JSValue::decode(values[2]));
        arguments = ArgList { std::bit_cast<EncodedJSValue*>(list->toButterfly()->contiguous().data()), list->length() };
    }

    AsyncContextSwapScope asyncContextScope(vm, globalObject, JSValue::decode(values[1]));
    JSValue value;
    {
        VMEntryScope entryScope { vm, globalObject };
        MovableCallScope movable { vm };
#if ENABLE(AOT)
        if (auto callData = AOT::compiledCallDataOf(function); callData.type == CallData::Type::Compiled)
            value = AOT::callCompiledCode(vm, function, callData, jsUndefined(), nullptr, arguments);
        else
#endif
            value = call(globalObject, function, JSC::getCallData(function), jsUndefined(), arguments);
    }
    if (Exception* exception = scope.exception()) {
        if (!scope.clearExceptionExceptTermination())
            return;
        m_didThrow = true;
        result().set(vm, this, exception->value());
        return didFail(vm, exception);
    }
    result().set(vm, this, value);
    if (auto* promise = dynamicDowncast<JSPromise>(value))
        keepPromiseForJoiner(vm, promise);
}

bool JSThread::tryMakeFailureUncaught()
{
    if (m_hasJoiner.load())
        return false;
    if (m_didThrow || !result())
        return true;
    auto* promise = uncheckedDowncast<JSPromise>(result().get());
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
    return exception() ? uncheckedDowncast<Exception>(exception().get()) : Exception::create(vm, thrownValue(realm(), vm), Exception::StackCaptureAction::DoNotCaptureStack);
}

void JSThread::didFinish(VM& vm, Ending ending)
{
    m_ending = ending == Ending::Completed && !result() ? Ending::Terminated : ending;
    mapOfLocals().clear();
    // Or a chain of threads that each start the next would stay alive. A promise can still be rejected.
    if (auto* promise = result() ? dynamicDowncast<JSPromise>(result().get()) : nullptr; !promise || promise->status() != JSPromise::Status::Pending)
        m_starter.clear();
    ThreadCarrier::of(vm).countFinishedThread();
    uintptr_t state = m_state.exchange(isFinishedBit);
    if (state & hasMailboxBit) [[unlikely]]
        closeMailbox(vm);
    if (auto* joiner = std::bit_cast<ThreadParker*>(state & ~hasMailboxBit))
        joiner->unpark(&vm);
}

NEVER_INLINE void JSThread::closeMailbox(VM& vm)
{
    Locker locker { m_lock };
    Ref mailbox = adoptRef(*m_mailbox.exchange(nullptr));
    locker.unlockEarly();
    for (JSThread* failed : mailbox->m_failedThreads)
        vm.group()->scheduler().leaveFailureToRoot(failed, false);
    for (auto& joiner : std::exchange(mailbox->m_joiners, { }))
        joiner->wake();
    // They are left by a termination.
    Locker mailboxLocker { mailbox->m_lock };
    while (ThreadWaiter* waiter = mailbox->m_waiters.removeHead() ?: mailbox->m_wokenWaiters.removeHead()) {
        waiter->m_isInMailbox = false;
        waiter->deref();
    }
}

ALWAYS_INLINE JSValue JSThread::thrownValue(JSGlobalObject* globalObject, VM& vm)
{
    vm.didSynchronizeWithOtherThreads();
    vm.didReachSynchronizationPoint();
    switch (m_ending) {
    case Ending::Completed:
        return m_didThrow ? result().get() : JSValue();
    case Ending::Terminated:
        return createError(globalObject, "Thread was terminated"_s);
    case Ending::NeverStarted:
        return createRangeError(globalObject, "Thread could not be started"_s);
    }
    RELEASE_ASSERT_NOT_REACHED();
}

// A join that could never end is an error.
ALWAYS_INLINE JSObject* JSThread::errorOfJoining(JSGlobalObject* globalObject, VM& vm)
{
    if (m_id == currentID(vm))
        return createError(globalObject, "A thread cannot join itself"_s);
    if (m_isStandIn)
        return createError(globalObject, m_id ? "A thread cannot be joined through the Thread.current of another realm"_s : "The main thread cannot be joined"_s);
    return nullptr;
}

ALWAYS_INLINE void JSThread::waitUntilFinished(VM& vm)
{
    ThreadParker& parker = ThreadParker::current(vm);
    uintptr_t state = m_state.load() & hasMailboxBit;
    if (!m_state.compare_exchange_strong(state, state | std::bit_cast<uintptr_t>(&parker))) [[unlikely]] {
        Ref waiter = ThreadWaiter::createSync(vm);
        addJoiner(waiter.copyRef());
        waiter->sleep();
        return;
    }
    if (parker.park(vm) != ThreadParker::Result::Woken && (m_state.fetch_and(isFinishedBit | hasMailboxBit) & isFinishedBit))
        parker.consumeUnpark(vm);
}

JSValue JSThread::join(JSGlobalObject* globalObject)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    if (JSObject* error = errorOfJoining(globalObject, vm)) {
        throwException(globalObject, scope, error);
        return { };
    }

    if (!vm.isThreadVM() && !isFinished()) {
        checkThreadMayBlock(globalObject, "Thread.prototype.join"_s);
        RETURN_IF_EXCEPTION(scope, { });
    }
    m_hasJoiner.store(true, std::memory_order_release);
    if (!isFinished()) {
        ModuleClaim::JoinScope joinScope { vm, *this };
        vm.didReachSynchronizationPoint();
        ThreadCarrier::of(vm).helpWith(this);
        if (!isFinished())
            waitUntilFinished(vm);
        ThreadCarrier::of(vm).didJoin();
        RETURN_IF_EXCEPTION(scope, { });
    }
    if (JSValue thrown = thrownValue(globalObject, vm)) {
        throwException(globalObject, scope, thrown);
        return { };
    }
    scope.release();
    if (auto* promise = dynamicDowncast<JSPromise>(result().get()); promise && !m_hasAsyncJoiner.load())
        givePromiseToJoiner(promise);
    return result().get();
}

void JSThread::addJoiner(Ref<ThreadWaiter>&& waiter)
{
    Locker locker { m_lock };
    if (ThreadMailbox* mailbox = mailboxUnlessFinished())
        return mailbox->m_joiners.append(WTF::move(waiter));
    locker.unlockEarly();
    waiter->wake();
}

JSPromise* JSThread::asyncJoin(JSGlobalObject* globalObject)
{
    VM& vm = globalObject->vm();
    JSPromise* promise = JSPromise::create(vm, globalObject->promiseStructure());
    if (JSObject* error = errorOfJoining(globalObject, vm)) {
        promise->reject(vm, error);
        return promise;
    }

    auto settle = [this](JSGlobalObject* globalObject, JSPromise* promise) {
        if (JSValue thrown = thrownValue(globalObject, globalObject->vm()))
            promise->reject(globalObject->vm(), thrown);
        else
            resolveOnCurrentThread(globalObject, promise, result().get(), this);
    };
    m_hasJoiner.store(true);
    m_hasAsyncJoiner.store(true);
    if (isFinished())
        settle(globalObject, promise);
    else
        addJoiner(ThreadWaiter::createAsync(vm, promise, { this }, WTF::move(settle)));
    return promise;
}

} // namespace JSC
