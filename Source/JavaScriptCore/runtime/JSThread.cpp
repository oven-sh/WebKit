/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "JSThread.h"

#include "AOTRemovableFeature.h"
#include "AsyncContextSwapScope.h"
#include "Exposure.h"
#include "FunctionPrototype.h"
#include "GlobalObjectMethodTable.h"
#include "JSBoundFunction.h"
#include "JSCInlines.h"
#include "JSCellButterfly.h"
#include "JSFinalizationRegistry.h"
#include "JSNativeStdFunction.h"
#include "JSPromise.h"
#include "JSWeakMapInlines.h"
#include "ThreadCarrierInlines.h"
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
    throwTypeError(globalObject, scope, makeString(functionName, " cannot block the current thread"_s).impl());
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
    didGetTask(locker, VMGroup::currentVM());
    return true;
}

void ThreadMailbox::didGetTask(Locker<Lock>& locker, VM* waker) WTF_IGNORES_THREAD_SAFETY_ANALYSIS
{
    ThreadParker* sleeper = std::exchange(m_sleeper, nullptr);
    VM* vmInEventLoop = m_vmInEventLoop;
    m_wasRung |= !sleeper;
    endDormancy();
    locker.unlockEarly();
    if (sleeper)
        sleeper->unpark(waker);
    if (!vmInEventLoop)
        return;
    vmInEventLoop->group()->scheduler().client().postTask(*vmInEventLoop, [](VM& vm) {
        JSThread* thread = vm.groupMember()->thread;
        while (thread && thread->ensureMailbox().runTask(vm)) { }
        ThreadCarrier::of(vm).takeDeliveriesOfGuests();
    });
}

bool ThreadMailbox::runTask(VM& vm)
{
    // The trap may be used up, and then nothing would end the task.
    if (vm.hasPendingTerminationException() || vm.executionForbidden() || vm.groupMember()->isTerminated.load()) [[unlikely]]
        return false;
    Locker locker { m_lock };
    // They take turns with the other tasks, since each turn can bring more of them.
    PassedOver passedOver = std::exchange(m_passedOver, PassedOver::Nothing);
    bool isTurnOfTask = passedOver == PassedOver::Task && !m_tasks.isEmpty();
    bool isTurnOfWaiter = passedOver == PassedOver::Waiter && !m_wokenWaiters.isEmpty();
    if (m_deliveries.areDue() && !m_ownerOfEventLoop && !isTurnOfTask && !isTurnOfWaiter) {
        m_passedOver = !m_wokenWaiters.isEmpty() ? PassedOver::Waiter : m_tasks.isEmpty() ? PassedOver::Nothing : PassedOver::Task;
        locker.unlockEarly();
        m_deliveries.run(vm, !vm.groupMember()->thread->usesEventLoop());
        return true;
    }
    if (m_wokenWaiters.isEmpty() || isTurnOfTask) {
        if (m_tasks.isEmpty())
            return false;
        JSCell* task = m_tasks.takeFirst();
        if (m_tasks.isEmpty())
            m_deliveries.takePartsOfTasks();
        locker.unlockEarly();
        if (auto* failed = dynamicDowncast<JSThread>(task))
            callRemovable<RemovableFeature::Threads, RemovedFeatureStub::Abort, ThreadScheduler::checkFailure>(vm, failed);
        else if (auto* promise = dynamicDowncast<JSPromise>(task))
            promise->realm()->globalObjectMethodTable()->promiseRejectionTracker(promise->realm(), promise, JSPromiseRejectionOperation::Reject);
        else
            uncheckedDowncast<JSFinalizationRegistry>(task)->runCleanupAsTaskOfThread(vm);
        return true;
    }
    // The continuation can get here again, so it leaves the list first.
    Ref waiter = adoptRef(*m_wokenWaiters.removeHead());
    locker.unlockEarly();
    MarkedArgumentBuffer keepsAlive;
    keepsAlive.appendWithCrashOnOverflow(waiter->m_promise);
    for (JSCell* cell : waiter->m_cells)
        keepsAlive.appendWithCrashOnOverflow(cell);
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
    JSGlobalObject* realm = waiter->m_promise->realm();
    vm.didSynchronizeWithOtherThreads();
    std::exchange(waiter->m_continuation, nullptr)(realm, waiter->m_promise);
    if (Exception* exception = scope.exception(); exception && scope.clearExceptionExceptTermination())
        realm->globalObjectMethodTable()->reportUncaughtExceptionAtEventLoop(realm, exception);
    return true;
}

auto ThreadMailbox::prepareToWait(ThreadParker& parker, ThreadCarrierPool* pool) -> Wait
{
    Locker locker { m_lock };
    if (!m_wokenWaiters.isEmpty() || !m_tasks.isEmpty() || m_deliveries.areDue())
        return Wait::HasTask;
    if (m_waiters.isEmpty()) {
        if ((m_refusesDeliveries = !pool))
            return Wait::NothingLeft;
        becomeDormant(*pool);
    }
    m_sleeper = &parker;
    return Wait::WillUnpark;
}

bool ThreadMailbox::cancelWait()
{
    Locker locker { m_lock };
    endDormancy();
    return std::exchange(m_sleeper, nullptr);
}

// Taking a ticket locks the realm, so it is not done under m_lock.
void ThreadMailbox::takeTickets()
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
}

void ThreadMailbox::setVMToPostTo(VM* vm)
{
    Locker locker { m_lock };
    m_vmInEventLoop = vm;
    if (!m_tasks.isEmpty() || m_deliveries.areDue())
        didGetTask(locker, VMGroup::currentVM());
}

void ThreadMailbox::addTask(JSCell* task)
{
    Locker locker { m_lock };
    m_tasks.append(task);
    didGetTask(locker, nullptr);
}

void ThreadMailbox::ring()
{
    Locker locker { m_lock };
    endDormancy();
    if (ThreadParker* sleeper = std::exchange(m_sleeper, nullptr))
        sleeper->unpark(nullptr);
    else
        m_wasRung = true;
}

bool ThreadMailbox::prepareToWaitForRing(ThreadParker& parker, ThreadCarrierPool* pool)
{
    Locker locker { m_lock };
    if (std::exchange(m_wasRung, false) || (pool && !m_mayBecomeDormant))
        return false;
    if (pool)
        becomeDormant(*pool);
    m_sleeper = &parker;
    return true;
}

JSCell* JSThread::createListOfArguments(VM& vm, const ArgList& functionAndArguments)
{
    auto* list = JSCellButterfly::create(vm, CopyOnWriteArrayWithContiguous, functionAndArguments.size() - 1);
    for (unsigned i = 0; i < list->length(); ++i)
        list->setIndex(vm, i, functionAndArguments.at(i + 1));
    return list;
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
    for (JSCell* task : mailbox->m_tasks)
        visitor.appendUnbarriered(task);
    for (JSCell* delivery : mailbox->m_deliveries.cells())
        visitor.appendUnbarriered(delivery);
}

DEFINE_VISIT_CHILDREN(JSThread);

JSWeakMap* JSThread::locals(VM& vm)
{
    if (!mapOfLocals())
        mapOfLocals().set(vm, this, JSWeakMap::create(vm, realm()->weakMapStructure()));
    return localsIfAny();
}

JSWeakMap* JSThread::localsIfAny()
{
    return mapOfLocals() ? uncheckedDowncast<JSWeakMap>(mapOfLocals().get()) : nullptr;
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
    keepOnVM();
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
    auto* deliveries = ThreadDeliveries::ofCurrentThread(*VMGroup::currentVM());
    ThreadTurn* turn = deliveries && deliveries->turns.hasParts() ? &deliveries->turns.ensureOwn(vm.group()->scheduler().deferredErrors()) : nullptr;
    Locker locker { starter->m_lock };
    RefPtr mailbox = starter->mailboxUnlessFinished();
    if (!mailbox)
        return false;
    Locker mailboxLocker { mailbox->m_lock };
    mailbox->m_tasks.append(this);
    if (turn)
        mailbox->deliveries().addPartForTask(*turn);
    locker.unlockEarly();
    mailbox->didGetTask(mailboxLocker, VMGroup::currentVM());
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
    if (promise->status() == JSPromise::Status::Fulfilled)
        return;
    bool keeps = !promise->isHandled();
    if (keeps)
        promise->setFlags(promise->flags() | JSPromise::isKeptForJoinerFlag);
    if (promise->status() == JSPromise::Status::Rejected) {
        locker.unlockEarly();
        if (keeps)
            didReject(vm, promise->result());
        return;
    }
    // This reaction also wakes the Thread if it is dormant.
    uint16_t flagToClear = ~promise->flags() & JSPromise::isHandledFlag;
    // With two handlers it is not an inline reaction, which an unhandled promise cannot have.
    JSValue doNothing = realm()->functionPrototype();
    promise->performPromiseThen(vm, realm(), doNothing, keeps ? JSValue(onRejected) : doNothing, JSPromise::create(vm, realm()->promiseStructure()));
    promise->setFlags(promise->flags() & ~flagToClear);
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
    this->exception().set(vm, this, exception);
    if (!isFinished())
        vm.group()->scheduler().watchUnfinishedFailure(this);
    if (tryLeaveFailureToJoiner())
        return;
    callRemovable<RemovableFeature::Threads, RemovedFeatureStub::Abort, DeferredErrors::willLeaveToOtherThread>(vm, this);
    vm.group()->scheduler().threadDidFail(this);
}

// The root can give up its join meanwhile.
bool JSThread::tryLeaveFailureToJoiner()
{
    if (!m_hasJoiner.load())
        return false;
    m_joinerBits.fetch_or(hasLeftFailureToJoinerBit);
    return m_hasJoiner.load() || !tryTakeFailureBack();
}

static void givePromiseToJoiner(VM& vm, JSPromise* promise)
{
    CellLocker locker { promise };
    if (!(promise->flags() & JSPromise::isKeptForJoinerFlag))
        return;
    promise->setFlags(promise->flags() & ~JSPromise::isKeptForJoinerFlag);
    if (promise->status() == JSPromise::Status::Rejected && !promise->isHandled()) {
        JSGlobalObject* realm = promise->realm();
        realm->globalObjectMethodTable()->promiseRejectionTracker(realm, promise, JSPromiseRejectionOperation::Reject);
        locker.unlockEarly();
        vm.group()->scheduler().client().didJoinRejectedPromise(vm, promise);
    }
}

MovableCallScope::MovableCallScope(VM& vm, JSValue function, size_t numberOfArguments)
    : m_count(vm.groupMember()->numberOfMovableCalls)
{
    // The heap has the address of a long list in the frame of Interpreter::executeBoundCall().
    auto* bound = dynamicDowncast<JSBoundFunction>(function);
    m_isMovable = !bound || bound->boundArgsLength() + numberOfArguments <= MarkedArgumentBuffer::inlineCapacity;
    m_count += m_isMovable;
}

void JSThread::callFunction(VM& vm)
{
    JSGlobalObject* globalObject = realm();
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);

    vm.didSynchronizeWithOtherThreads();
    vm.didReachSynchronizationPoint();
    Values values = takeValues();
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
        MovableCallScope movable { vm, function, arguments.size() };
        value = call(globalObject, function, JSC::getCallData(function), jsUndefined(), arguments);
    }
    if (scope.exception())
        return didThrow(vm);
    if (Options::verifyExposure()) [[unlikely]] {
        static std::atomic<unsigned> count;
        if (hasOneBitSet(++count))
            vm.group()->runWithOtherThreadsStopped(vm, [&] { Exposure::verifyFrom(vm, globalObject); });
    }
    didReturn(vm, value);
}

void JSThread::didThrow(VM& vm)
{
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
    Exception* exception = scope.exception();
    if (!scope.clearExceptionExceptTermination())
        return;
    m_didThrow = true;
    result().set(vm, this, exception->value());
    didFail(vm, exception);
}

static bool isOnlyKeptForJoiner(JSPromise* promise)
{
    return (promise->flags() & (JSPromise::isHandledFlag | JSPromise::isKeptForJoinerFlag)) == JSPromise::isKeptForJoinerFlag;
}

bool JSThread::tryMakeFailureUncaught()
{
    if (tryLeaveFailureToJoiner())
        return false;
    if (m_didThrow || !result())
        return true;
    auto* promise = uncheckedDowncast<JSPromise>(result().get());
    CellLocker locker { promise };
    if (!isOnlyKeptForJoiner(promise))
        return false;
    promise->markAsHandled();
    return true;
}

bool JSThread::isFailureUnhandled()
{
    return !m_hasJoiner.load() && (m_didThrow || !result() || isOnlyKeptForJoiner(uncheckedDowncast<JSPromise>(result().get())));
}

Exception* JSThread::uncaughtException(VM& vm)
{
    vm.didSynchronizeWithOtherThreads();
    vm.didReachSynchronizationPoint();
    return exception() ? uncheckedDowncast<Exception>(exception().get()) : Exception::create(vm, thrownValue(realm(), vm), Exception::StackCaptureAction::DoNotCaptureStack);
}

NEVER_INLINE void JSThread::closeMailbox(VM& vm)
{
    if (ThreadMailbox* own = this->mailbox())
        ThreadCarrier::of(vm).delist(*own);
    Locker locker { m_lock };
    Ref mailbox = adoptRef(*m_mailbox.exchange(nullptr));
    locker.unlockEarly();
    mailbox->nativeCalls = nullptr;
    for (JSCell* task : mailbox->m_tasks) {
        if (auto* failed = dynamicDowncast<JSThread>(task)) {
            vm.group()->scheduler().deferredErrors().inheritTurns(failed, this);
            vm.group()->scheduler().leaveFailureToRoot(failed, false);
        }
    }
    // Only now, so that whoever waits for its turns finds those failures.
    mailbox->deliveries().willWait();
    for (auto& joiner : std::exchange(mailbox->m_joiners, { }))
        joiner->wake();
    // They are left by a termination.
    for (auto& answer : AwaitedAnswer::allOf(mailbox))
        answer->tryEnd();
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
    if (m_isStandIn && m_id && result())
        return createTypeError(globalObject, "Cannot join this thread, because the build did not see this use of Thread.current. Pass Thread to this code from code that is compiled"_s);
    if (m_isStandIn)
        return createError(globalObject, m_id ? "A thread cannot be joined through the Thread.current of another realm"_s : "The main thread cannot be joined"_s);
    return nullptr;
}

JSValue JSThread::joinSlow(JSGlobalObject* globalObject)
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
    bool hadJoiner = m_hasJoiner.exchange(true);
    if (!isFinished()) {
        ModuleClaim::JoinScope joinScope { vm, *this };
        TriState holdsUpError = vm.isThreadVM() ? TriState::False : vm.group()->scheduler().client().mayJoinHoldUpError(globalObject);
        if (holdsUpError != TriState::False)
            vm.group()->scheduler().watchJoinOfRoot(holdsUpError == TriState::Indeterminate);
        ThreadCarrier::of(vm).join(this);
        if (holdsUpError != TriState::False)
            vm.group()->scheduler().stopWatchingJoinOfRoot();
        if (scope.exception() && !hadJoiner && !vm.isThreadVM() && !vm.hasPendingTerminationException()) [[unlikely]] {
            // The root has been told of a deadlock, so nobody is going to see a failure.
            Locker locker { m_lock };
            ThreadMailbox* mailbox = mailboxUnlessFinished();
            bool hasOtherJoiner = mailbox && !mailbox->m_joiners.isEmpty();
            m_hasJoiner.store(hasOtherJoiner);
            locker.unlockEarly();
            if (!hasOtherJoiner && tryTakeFailureBack())
                vm.group()->scheduler().threadDidFail(this);
        }
        RETURN_IF_EXCEPTION(scope, { });
    }
    if (JSValue thrown = thrownValue(globalObject, vm)) {
        throwException(globalObject, scope, thrown);
        return { };
    }
    scope.release();
    if (auto* promise = dynamicDowncast<JSPromise>(result().get()); promise && !(m_joinerBits.load() & hasAsyncJoinerBit))
        givePromiseToJoiner(vm, promise);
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
        VM& vm = globalObject->vm();
        JSValue thrown = thrownValue(globalObject, vm);
        if (!promise->isHandled() && !vm.isThreadVM()) {
            auto* returned = thrown ? nullptr : dynamicDowncast<JSPromise>(result().get());
            if (thrown || (returned && returned->status() != JSPromise::Status::Fulfilled)) [[unlikely]]
                vm.group()->scheduler().client().didJoinRejectedPromise(vm, promise);
        }
        if (thrown)
            promise->reject(vm, thrown);
        else
            resolveOnCurrentThread(globalObject, promise, result().get(), this);
    };
    m_hasJoiner.store(true);
    m_joinerBits.fetch_or(hasAsyncJoinerBit);
    // It must not overtake what the Thread has settled.
    if (isFinished() && !ThreadScheduler::hasDueDeliveries(vm))
        settle(globalObject, promise);
    else
        addJoiner(ThreadWaiter::createAsync(vm, promise, { this }, WTF::move(settle)));
    return promise;
}

} // namespace JSC
