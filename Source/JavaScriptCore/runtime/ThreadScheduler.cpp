/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadScheduler.h"

#include "AOTImage.h"
#include "AOTProgramTables.h"
#include "AOTRemovableFeature.h"
#include "ErrorInstance.h"
#include "ExceptionHelpers.h"
#include "GlobalObjectMethodTable.h"
#include "JSCInlines.h"
#include "JSPromise.h"
#include "JSThread.h"
#include "ThreadCarrier.h"
#include "ThreadHelpers.h"
#include "TopExceptionScope.h"
#include <wtf/DataLog.h>
#include <wtf/ParkingLot.h>
#include <wtf/RunLoop.h>
#include <wtf/Scope.h>
#include <wtf/SetForScope.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/text/MakeString.h>

namespace JSC {

WTF_MAKE_TZONE_ALLOCATED_IMPL(ThreadScheduler);
WTF_MAKE_TZONE_ALLOCATED_IMPL(ThreadWaiter);

ThreadWaiter::ThreadWaiter(VM& vm)
    : m_vm(vm)
{
}

ThreadWaiter::~ThreadWaiter() = default;

Ref<ThreadWaiter> ThreadWaiter::createAsync(VM& vm, JSPromise* promise, Vector<JSCell*>&& cells, Continuation&& continuation)
{
    Ref waiter = adoptRef(*new ThreadWaiter(vm));
    waiter->m_promise = promise;
    waiter->m_cells = WTF::move(cells);
    waiter->m_continuation = WTF::move(continuation);
    if (JSThread* thread = vm.groupMember()->thread; thread && !thread->usesEventLoop()) {
        thread->ensureMailbox().add(waiter);
        vm.writeBarrier(thread);
    } else
        waiter->takeTicket();
    return waiter;
}

void ThreadWaiter::takeTicket()
{
    m_ticket = m_vm.deferredWorkTimer->addPendingWork(DeferredWorkTimer::WorkType::ImminentlyScheduled, m_vm, m_promise, Vector<JSCell*>(m_cells));
}

bool ThreadWaiter::scheduleContinuation()
{
    return m_vm.deferredWorkTimer->scheduleWorkSoonIfActive(m_ticket, [continuation = WTF::move(m_continuation)](DeferredWorkTimer::Ticket& ticket) {
        auto* promise = uncheckedDowncast<JSPromise>(ticket.target());
        continuation(promise->realm(), promise);
    });
}

void ThreadWaiter::Sleepers::unpark()
{
    for (ThreadParker* sleeper : *this)
        sleeper->unpark(VMGroup::currentVM());
    shrink(0);
}

bool ThreadWaiter::wake(Sleepers* sleepers)
{
    if (m_vm.groupMember()->isTerminated.load())
        return false;
    if (sleepers) {
        // One that timed out would spin too.
        if (State state = m_state.load(); state == State::Sleeping && !m_hasDeadline && sleepers->tryAppend(m_parker)) {
            if (m_state.compare_exchange_strong(state, State::Woken))
                return true;
            sleepers->removeLast();
        }
        // They go on in the order of the queue.
        if (m_promise || m_mailbox || m_state.load() == State::Sleeping)
            sleepers->unpark();
    }
    if (m_mailbox)
        return m_mailbox->wake(*this);
    State state = m_state.exchange(State::Woken);
    if (m_promise)
        return state == State::Woken || scheduleContinuation();
    if (state == State::Sleeping)
        m_parker->unpark(VMGroup::currentVM());
    else if (state == State::KeepingCarrier) [[unlikely]]
        ParkingLot::unparkAll(&m_state);
    return true;
}

void ThreadWaiter::waitWithoutSwitch(MonotonicTime deadline)
{
    if (State state = State::Awake; MonotonicTime::now() >= deadline || !m_state.compare_exchange_strong(state, State::KeepingCarrier))
        return;
    ThreadCarrier& carrier = ThreadCarrier::of(m_vm);
    auto isWaiting = [&] { return m_state.load() == State::KeepingCarrier; };
    ThreadPlatform::KeepLastErrorScope keepLastError;
    carrier.waitsWithoutSwitch = true;
    BlockingScope::run(WhileBlocked::ChangeAnything, [&] {
        while (isWaiting() && MonotonicTime::now() < deadline)
            ParkingLot::parkConditionally(&m_state, isWaiting, [] { }, deadline);
    });
    carrier.waitsWithoutSwitch = false;
    State state = State::KeepingCarrier;
    m_state.compare_exchange_strong(state, State::Awake);
}

bool ThreadWaiter::tryFallAsleep()
{
    m_parker = &ThreadParker::current(m_vm);
    State state = State::Awake;
    return m_state.compare_exchange_strong(state, State::Sleeping);
}

bool ThreadWaiter::tryStopSleeping(VM& vm)
{
    if (State state = State::Sleeping; m_state.compare_exchange_strong(state, State::Awake))
        return true;
    m_parker->consumeUnpark(vm);
    return false;
}

auto ThreadWaiter::sleep(MonotonicTime deadline) -> Result
{
    m_hasDeadline = !deadline.isInfinity();
    if (!tryFallAsleep())
        return Result::Woken;
    Result result = m_parker->park(m_vm, deadline);
    if (result == Result::Woken || tryStopSleeping(m_vm))
        return result;
    return result == Result::TimedOut ? Result::Woken : result;
}

bool ThreadWaiter::sleepAndFindDeadlock(Seconds duration)
{
    ThreadCarrier& carrier = ThreadCarrier::of(m_vm);
    ThreadCarrier::PinScope pin { m_vm };
    ThreadCarrierPool& pool = m_vm.group()->scheduler().pool();
    SetForScope staysInTurn { static_cast<ThreadFiber&>(ThreadParker::current(m_vm)).staysInTurn, true };
    ++pool.numberOfDeadlockFinders;
    --carrier.numberOfOpenWaits;
    // Two that woke up together would each see the other running.
    Result result = sleep(MonotonicTime::now() + duration * (1 + m_vm.random().get() / 8));
    ++carrier.numberOfOpenWaits;
    --pool.numberOfDeadlockFinders;
    return result == Result::TimedOut && pool.areOtherThreadsBlocked(carrier) && m_state.load() != State::Woken;
}

constinit std::atomic<unsigned> AwaitedAnswer::s_numberInUse { 0 };

AwaitedAnswer::AwaitedAnswer(VM& vmOfAnswerer, FindThread&& findAnswerer, GiveUp&& giveUp)
    : m_vmOfAnswerer(vmOfAnswerer)
    , m_findAnswerer(WTF::move(findAnswerer))
    , m_giveUp(WTF::move(giveUp))
{
}

Ref<AwaitedAnswer> AwaitedAnswer::add(VM& vm, VM& vmOfAnswerer, FindThread&& findAnswerer, GiveUp&& giveUp)
{
    Ref answer = adoptRef(*new AwaitedAnswer(vmOfAnswerer, WTF::move(findAnswerer), WTF::move(giveUp)));
    JSThread* asker = vm.groupMember()->thread;
    if (!asker)
        return answer;
    ThreadMailbox& mailbox = asker->ensureMailbox();
    answer->m_mailbox = &mailbox;
    ++s_numberInUse;
    {
        Locker locker { mailbox.m_lock };
        mailbox.m_awaitedAnswers.add(answer);
    }
    WTF::storeLoadFence();
    answer->giveUpIfAnswererJoins(asker);
    return answer;
}

AwaitedAnswer::~AwaitedAnswer() = default;

bool AwaitedAnswer::tryEnd()
{
    if (m_isOver.exchange(true))
        return false;
    if (RefPtr mailbox = std::exchange(m_mailbox, nullptr)) {
        Locker locker { mailbox->m_lock };
        mailbox->m_awaitedAnswers.remove(this);
        --s_numberInUse;
    }
    return true;
}

Vector<Ref<AwaitedAnswer>> AwaitedAnswer::allOf(ThreadMailbox& mailbox)
{
    Locker locker { mailbox.m_lock };
    return copyToVector(mailbox.m_awaitedAnswers);
}

// Joins can form a cycle of their own, or a long chain that each further join would walk again.
static void followJoins(JSThread* thread, NOESCAPE const auto& visit)
{
    constexpr unsigned mostJoins = 256;
    for (unsigned i = 0; thread && i < mostJoins; ++i, thread = thread->joined())
        visit(thread);
}

NEVER_INLINE void AwaitedAnswer::giveUpThoseThatCannotCome(JSThread* joined)
{
    WTF::storeLoadFence();
    followJoins(joined, [](JSThread* asker) {
        if (!asker->mailbox())
            return;
        RefPtr<ThreadMailbox> mailbox;
        {
            Locker locker { asker->m_lock };
            mailbox = asker->mailbox();
        }
        if (!mailbox)
            return;
        for (auto& answer : allOf(*mailbox))
            answer->giveUpIfAnswererJoins(asker);
    });
}

// The asker cannot end, so only a termination ends a join that leads to it.
void AwaitedAnswer::giveUpIfAnswererJoins(JSThread* asker)
{
    JSThread* joined = nullptr;
    if (!m_vmOfAnswerer.isThreadVM())
        joined = ThreadCarrier::of(m_vmOfAnswerer).modules.joinedByRoot.get();
    else if (JSThread* answerer = m_findAnswerer())
        joined = answerer->joined();
    followJoins(joined, [&](JSThread* each) {
        if (each == asker && tryEnd())
            m_giveUp();
    });
}

bool ThreadWaiterQueue::remove(ThreadWaiter& waiter)
{
    return m_waiters.removeFirstMatching([&](auto& each) {
        return each.ptr() == &waiter;
    });
}

unsigned ThreadWaiterQueue::wake(unsigned count, ThreadWaiter::Sleepers* sleepers)
{
    unsigned woken = 0;
    while (woken < count && !m_waiters.isEmpty())
        woken += m_waiters.takeFirst()->wake(sleepers);
    return woken;
}

auto ThreadScheduler::Client::state(VM& vm) -> State
{
    return { vm.deferredWorkTimer->numberOfPendingTickets(), false };
}

bool ThreadScheduler::Client::tryWatch(intptr_t descriptor, ThreadMailbox& mailbox)
{
    return ThreadHelpers::tryWatch(descriptor, mailbox);
}

void ThreadScheduler::Client::stopWatching(intptr_t descriptor)
{
    ThreadHelpers::stopWatching(descriptor);
}

void ThreadScheduler::Client::performCheckpoint(VM& vm)
{
    if (!vm.hasPendingTermination())
        vm.drainMicrotasks();
    callRemovable<RemovableFeature::Threads, RemovedFeatureStub::Abort, DeferredErrors::endTurn>(vm);
}

void ThreadScheduler::Client::runEventLoop(VM& vm)
{
    while (!vm.hasPendingTermination() && !vm.executionForbidden() && vm.deferredWorkTimer->hasAnyPendingWork()) {
        JSLock::DropAllLocks dropAllLocks(vm);
        vm.deferredWorkTimer->runRunLoop();
    }
}

void ThreadScheduler::Client::didTerminateThread(VM& vm)
{
    // Its watchdog has fired, which stands for that of the whole VM.
    if (!vm.groupMember()->isTerminated.load()) {
        vm.rootVM().notifyNeedTermination();
        didRequestTermination(vm.rootVM());
    }
}

void ThreadScheduler::Client::didRequestTermination(VM& vm)
{
    vm.runLoop().dispatch([] {
        RunLoop::currentSingleton().stop();
    });
}

void ThreadScheduler::Client::postTask(VM& vm, void (*function)(VM&))
{
    vm.runLoop().dispatch([apiLock = Ref { vm.apiLock() }, function] {
        Locker locker { apiLock.get() };
        RefPtr vm = apiLock->vm();
        if (!vm)
            return;
        function(*vm);
        // Letting go of the lock does not do that inside runEventLoop().
        vm->group()->scheduler().client().performCheckpoint(*vm);
    });
}

void ThreadScheduler::Client::reportUncaughtException(JSGlobalObject* globalObject, Exception* exception)
{
    globalObject->globalObjectMethodTable()->reportUncaughtExceptionAtEventLoop(globalObject, exception);
}

static constinit std::atomic<unsigned> s_numberOfThreadSchedulers { 0 };

ThreadScheduler::ThreadScheduler(VMGroup& group)
    : m_group(group)
    , m_client(makeUnique<Client>())
    , m_pool(new ThreadCarrierPool(group, *this))
{
    ++s_numberOfThreadSchedulers;
}

ThreadScheduler::~ThreadScheduler()
{
    --s_numberOfThreadSchedulers;
}

void ThreadScheduler::resumeThread(VM& vm)
{
    ThreadCarrier::of(vm).requestResume();
}

void ThreadScheduler::requestThread(VM& vm)
{
    ThreadCarrier::of(vm).requestThread();
}

void ThreadScheduler::callWhenReadable(int descriptor, Function<void()>&& function)
{
    ThreadHelpers::tryWatch(descriptor, WTF::move(function));
}

void ThreadScheduler::willUseEventLoop(VM& vm)
{
    ThreadCarrier::of(vm).willUseEventLoop();
}

void ThreadScheduler::listAsOwner(VM& vm)
{
    ThreadCarrier::of(vm).listAsOwner();
}

bool ThreadScheduler::tryGiveEventLoopTo(VM& vm, uint64_t threadID)
{
    return ThreadCarrier::of(vm).tryGiveEventLoopTo(threadID);
}

bool ThreadScheduler::tryLeaveRejectionToMaker(VM& vm, JSPromise* promise)
{
    return ThreadCarrier::of(vm).tryLeaveRejectionToMaker(promise);
}

bool ThreadScheduler::waitForEvents(VM& vm, intptr_t descriptor, Seconds timeout)
{
    return ThreadCarrier::of(vm).waitForEvents(descriptor, timeout);
}

bool ThreadScheduler::isStillAwaiting(VM& vm)
{
    JSThread* thread = vm.groupMember()->thread;
    return thread && thread->isStillAwaiting();
}

void ThreadScheduler::waitWhileDormant(VM& vm, UnrefedWork unrefedWork, const ScopedLambda<void()>& wait)
{
    ThreadMailbox& mailbox = vm.groupMember()->thread->ensureMailbox();
    mailbox.unrefedWork.store(unrefedWork);
    mailbox.setMayBecomeDormant(true);
    wait();
    mailbox.setMayBecomeDormant(false);
}

bool ThreadScheduler::areAllThreadsDormant() const
{
    return m_pool->areAllDormant();
}

void ThreadScheduler::willWake(ThreadMailbox& mailbox)
{
    mailbox.willBeWoken();
}

void ThreadScheduler::ring(ThreadMailbox& mailbox)
{
    mailbox.ring();
}

bool ThreadScheduler::hasOtherThreads(VM& vm)
{
    return ThreadCarrier::of(vm).hasOtherThreads();
}

bool ThreadScheduler::currentThreadDefersCollections(VM& vm)
{
    return ThreadCarrier::of(vm).currentThreadDefersCollections();
}

void ThreadScheduler::prepareForHeapSnapshot(JSGlobalObject* globalObject)
{
    VM& vm = globalObject->vm();
    if (!vm.isThreadVM())
        return;
    auto scope = DECLARE_THROW_SCOPE(vm);
    // Also has the count of the caller's JSLockHolder set aside.
    ThreadCarrier::PinScope pin { vm };
    // One of them may be waiting for the caller.
    MonotonicTime deadline = MonotonicTime::now() + 3_s;
    while (ThreadCarrier::of(vm).areCollectionsDeferredByOthers()) {
        if (MonotonicTime::now() >= deadline) {
            throwException(globalObject, scope, createError(globalObject, "Cannot take a heap snapshot while another thread keeps garbage from being collected"_s));
            return;
        }
        sleep(vm, 1_ms);
        RETURN_IF_EXCEPTION(scope, void());
    }
}

bool ThreadScheduler::trySetTimerOfVM(VM& vm, Seconds timeout)
{
    if (vm.entryScope || !hasOtherThreads(vm))
        return false;
    ThreadCarrier::of(vm).setTimerOfVM(MonotonicTime::now() + timeout);
    return true;
}

void ThreadScheduler::stayAsideUntil(VM& vm, MonotonicTime time, const ScopedLambda<void()>& function)
{
    ThreadCarrier::of(vm).stayAsideUntil(time, function);
}

static uint64_t currentOwnerOfVM(VM& vm)
{
    if (!vm.isThreadVM())
        return vm.synchronizationState().lockHolder;
    uint64_t id = vm.group()->scheduler().client().inheritedOwner(vm) ?: JSThread::currentID(vm);
    return id ? ThreadSynchronizationState::lockHolderFor(id) : vm.groupMember()->index() * 2 + 1;
}

uint64_t ThreadScheduler::becomeOwner(VM& vm)
{
    keepCurrentThreadOnVM(vm);
    return currentOwnerOfVM(vm);
}

bool ThreadScheduler::actsForOwner(VM& vm, uint64_t owner)
{
    JSThread* thread = vm.groupMember()->thread;
    bool mayRunCallbacksOfOthers = thread && thread->usesEventLoop() && !thread->mailbox()->eventLoop;
    return mayRunCallbacksOfOthers || owner == currentOwnerOfVM(vm);
}

uint64_t ThreadScheduler::becomeOwnerThatTakesTasks(VM& vm)
{
    if (vm.isThreadVM())
        vm.group()->scheduler().client().willTakeTasks(vm);
    return becomeOwner(vm);
}

bool ThreadScheduler::tryPostToOwner(VM& vm, uint64_t owner, Function<void()>&& task)
{
    uint64_t id = vm.isThreadVM() ? ThreadSynchronizationState::threadIDOf(owner) : 0;
    if (vm.isThreadVM() && !id)
        return false;
    return vm.group()->scheduler().client().tryPostToOwner(vm, id, WTF::move(task));
}

bool ThreadScheduler::mayLetOtherThreadsRunHere(VM& vm)
{
    return hasOtherThreads(vm) && ThreadCarrier::of(vm).mayBeInterruptedHere();
}

bool ThreadScheduler::Lane::tryRun(Function<void()>&& function, MonotonicTime& busySince, size_t& length)
{
    Locker locker { m_lock };
    if (m_start) {
        busySince = m_start;
        length = m_functions.size();
        m_functions.append(WTF::move(function));
        return true;
    }
    bool didStart = ThreadHelpers::tryRun([this, next = WTF::move(function)]() mutable {
        while (next) {
            std::exchange(next, nullptr)();
            Locker locker { m_lock };
            if (!m_functions.isEmpty())
                next = m_functions.takeFirst();
            m_start = next ? MonotonicTime::now() : MonotonicTime();
        }
    });
    if (didStart)
        m_start = busySince;
    return didStart;
}

void ThreadScheduler::unparkFromHelper(ThreadParker& parker)
{
    ++m_numberOfWakingHelpers;
    parker.unpark(nullptr);
    --m_numberOfWakingHelpers;
}

bool ThreadScheduler::tryRunElsewhere(VM& vm, const ScopedLambda<void()>& function, Seconds patience, Lane* lane)
{
    ThreadCarrier& carrier = ThreadCarrier::of(vm);
    ThreadCarrier::PinScope pin { vm };
    enum class Caller : uint8_t { Spins, Sleeps, Parks, MayReturn };
    Atomic<Caller> caller { patience ? Caller::Spins : Caller::Parks };
    MonotonicTime start = MonotonicTime::now();
    // In a burst of brief calls, waking the helper and then the caller would take most of the time.
    bool spins = patience && start < carrier.endOfLastBriefCall + ThreadHelpers::longestSpin && start >= carrier.timeToSpinForHelperAgain;
    Function<void()> call = [&function, caller = &caller, spins, lane, &member = *vm.groupMember(), &parker = ThreadParker::current(vm), &scheduler = vm.group()->scheduler()] {
        if (!lane || !member.isTerminated.load())
            function();
        Caller was = caller->exchange(Caller::MayReturn);
        if (was == Caller::Parks)
            scheduler.unparkFromHelper(parker);
        else if (was == Caller::Sleeps)
            ParkingLot::unparkAll(caller);
        else if (spins)
            ThreadHelpers::expectNextFunctionSoon();
    };
    MonotonicTime busySince = start;
    size_t lengthOfLane = 0;
    if (!(lane ? lane->tryRun(WTF::move(call), busySince, lengthOfLane) : ThreadHelpers::tryRun(WTF::move(call))))
        return false;
    if (patience) {
        auto sleeps = [&] { return caller.load() == Caller::Sleeps; };
        auto sleepUntil = [&](MonotonicTime deadline) {
            while (sleeps() && MonotonicTime::now() < deadline)
                ParkingLot::parkConditionally(&caller, sleeps, [] { }, deadline);
        };
        BlockingScope::run(WhileBlocked::ChangeAnything, [&] {
            while (spins && caller.load() == Caller::Spins && MonotonicTime::now() < start + ThreadHelpers::longestSpin)
                spinLoopPause(1);
            if (caller.compareExchangeStrong(Caller::Spins, Caller::Sleeps) != Caller::Spins)
                return;
            // The helper may have no core.
            if (spins)
                carrier.timeToSpinForHelperAgain = start + ThreadHelpers::longestSpin * 20;
            sleepUntil(busySince + patience);
        });
        // Each Thread in a lane keeps a stack. Behind a full one, a carrier does not park just to start yet another Thread.
        constexpr size_t lengthOfFullLane = 4096;
        auto keepsCarrier = [&] { return carrier.holdsForeignLock() || (lengthOfLane >= lengthOfFullLane && ThreadParker::shouldSpin(vm)); };
        while (sleeps() && MonotonicTime::now() < start + ThreadCarrier::patienceWithForeignLock && keepsCarrier())
            BlockingScope::run(WhileBlocked::ChangeAnything, [&] { sleepUntil(MonotonicTime::now() + patience); });
        if (caller.compareExchangeStrong(Caller::Sleeps, Caller::Parks) == Caller::MayReturn) {
            carrier.endOfLastBriefCall = MonotonicTime::now();
            BlockingScope::didCall(vm);
            return true;
        }
    }
    ++carrier.numberOfOpenWaits;
    carrier.waitForUnpark();
    --carrier.numberOfOpenWaits;
    BlockingScope::didCall(vm);
    return true;
}

void ThreadScheduler::waitWithLocksSetAside(VM& vm, const ScopedLambda<void()>& wait)
{
    auto didCall = makeScopeExit([&] { BlockingScope::didCall(vm); });
    SetForScope staysInTurn { static_cast<ThreadFiber&>(ThreadParker::current(vm)).staysInTurn, true };
    // The wait can run another task of the Thread. If each could wait here again, they would fill the stack, so a wait inside of that one runs none.
    uint16_t& numberOfWaits = static_cast<ThreadFiber&>(ThreadParker::current(vm)).numberOfWaitsInsideTasks;
    SetForScope isWaiting { numberOfWaits, static_cast<uint16_t>(numberOfWaits + 1) };
    unsigned token = ThreadLocks::suspend();
    // A pin keeps the Threads that share this stack from running.
    if (!token)
        return wait();
    {
        ThreadCarrier::PinScope pin { vm };
        wait();
    }
    ThreadLocks::resume(token);
}

void ThreadScheduler::sleep(VM& vm, Seconds duration)
{
    auto& fiber = static_cast<ThreadFiber&>(ThreadParker::current(vm));
    SetForScope staysInTurn { fiber.staysInTurn, duration < DeferredErrors::longestWait(vm.group()->scheduler().client().runsTests()) };
    fiber.park(vm, MonotonicTime::now() + duration);
}

static constexpr Seconds periodOfLooksAtFailures = 250_ms;

// Returns whether any is left.
COLD NEVER_INLINE bool ThreadScheduler::forgetHandledFailures()
{
    bool isAnyLeft = false;
    for (auto& failure : m_watchedFailures) {
        if (failure.thread && !failure.isUncaught && !failure.thread->isFailureUnhandled())
            failure = { };
        isAnyLeft |= !!failure.thread;
    }
    return isAnyLeft;
}

// Returns whether any is left.
COLD NEVER_INLINE bool ThreadScheduler::forgetFinishedFailures(JSThread* reported)
{
    bool isAnyLeft = false;
    for (auto& failure : m_unfinishedFailures) {
        if (failure.thread && (failure.thread == reported || failure.thread->isFinished()))
            failure = { };
        isAnyLeft |= !!failure.thread;
    }
    return isAnyLeft;
}

COLD void ThreadScheduler::watchUnfinishedFailure(JSThread* thread)
{
    if (m_pool->isTerminating())
        return;
    MonotonicTime now = MonotonicTime::now();
    {
        Locker locker { m_lock };
        forgetFinishedFailures();
        if (auto free = std::ranges::find(m_unfinishedFailures, nullptr, &UnfinishedFailure::thread); free != m_unfinishedFailures.end())
            *free = { thread, now + 5_s };
        if (m_timeToLookAtFailures.load())
            return;
        m_timeToLookAtFailures.store(now + periodOfLooksAtFailures);
    }
    m_pool->wakeMonitorIfAsleep();
}

void ThreadScheduler::watchJoinOfRoot(bool onlyIfAllAreDormant)
{
    m_warnsOfJoinOnlyIfAllAreDormant = onlyIfAllAreDormant;
    m_numberOfLooksAtJoinOfDormantThread = 0;
    {
        Locker locker { m_lock };
        m_watchesJoinOfRoot.store(true);
        if (m_timeToLookAtFailures.load())
            return;
        m_timeToLookAtFailures.store(MonotonicTime::now() + periodOfLooksAtFailures);
    }
    m_pool->wakeMonitorIfAsleep();
}

// A null thread stands for a free place.
COLD NEVER_INLINE void ThreadScheduler::replaceWatchedFailure(JSThread* thread, const WatchedFailure& replacement)
{
    if (auto found = std::ranges::find(m_watchedFailures, thread, &Failure::thread); found != m_watchedFailures.end())
        *found = replacement;
}

MonotonicTime ThreadScheduler::askRootToLookAtFailures(MonotonicTime now, bool threadsKeepRootAlive)
{
    MonotonicTime time = m_timeToLookAtFailures.load();
    if (!time || now < time)
        return time ? time : MonotonicTime::infinity();
    {
        Locker locker { m_lock };
        if (!forgetFinishedFailures() && std::ranges::none_of(m_watchedFailures, &Failure::thread) && !m_watchesJoinOfRoot.load()) {
            m_timeToLookAtFailures.store({ });
            return MonotonicTime::infinity();
        }
        m_timeToLookAtFailures.store(now + periodOfLooksAtFailures);
    }
    m_isAskedToLookAtFailures.store(true);
    ThreadCarrier::of(m_group.rootVM()).request(ThreadCarrier::Interrupt);
    // A task would revive an event loop that has run out of work. Without threads, each failure has its own task there.
    if (threadsKeepRootAlive && !m_hasTaskToLookAtFailures.exchange(true)) {
        m_client->postTask(m_group.rootVM(), [](VM& vm) {
            vm.group()->scheduler().m_hasTaskToLookAtFailures.store(false);
            vm.group()->scheduler().lookAtFailuresIfAsked(vm, false);
        });
    }
    return now + periodOfLooksAtFailures;
}

COLD String ThreadScheduler::describeError(JSGlobalObject* realm, JSValue value, const Vector<StackFrame>& otherFrames, bool hasFrames)
{
    VM& vm = realm->vm();
    DeferTerminationForAWhile deferTermination(vm);
    DeferGCForAWhile deferGC(vm);
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
    auto* error = dynamicDowncast<ErrorInstance>(value);
    CellLocker locker { error };
    JSValue stack = error ? error->getDirect(vm, Identifiers::stackAtom()) : JSValue();
    bool hasStack = stack && stack.isString();
    // Thousands can be kept, and the monitor must not fill a pipe with them.
    constexpr unsigned longest = 2000;
    // sanitizedToString() crashes if they are too long together.
    auto nameAndMessage = [&] {
        String name = String { error->sanitizedNameString(realm) }.left(longest);
        scope.clearException();
        String message = String { error->sanitizedMessageString(realm) }.left(longest);
        return makeString(name, name.isEmpty() || message.isEmpty() ? ""_s : ": "_s, message);
    };
    String text = hasStack ? stack.toWTFString(realm) : error ? nameAndMessage() : errorDescriptionForValue(realm, value);
    scope.clearException();
    String frames;
#if USE(BUN_JSC_ADDITIONS)
    if (hasFrames && !hasStack && vm.onComputeErrorInfo()) {
        Vector<StackFrame> copy = error && error->stackTrace() ? *error->stackTrace() : otherFrames;
        LineColumn position;
        String sourceURL;
        frames = vm.onComputeErrorInfo()(vm, copy, position.line, position.column, sourceURL);
    }
#endif
    return makeString(StringView(text).left(longest), StringView(frames).left(longest - std::min(longest, text.length())));
}

// Compiled code allows for the root to read a failure while threads run.
COLD String ThreadScheduler::describeFailure(VM& vm, JSThread* thread)
{
    Exception* exception = thread->uncaughtException(vm);
    EnsureStillAliveScope keepsFrames { exception };
    return describeError(thread->realm(), exception->value(), exception->stack());
}

static COLD void warnOfFailedThread(VM& vm, JSThread* thread, ASCIILiteral obstacle)
{
    dataLogLn("warn: Thread ", thread->id(), " has failed, ", obstacle, ":\n", ThreadScheduler::describeFailure(vm, thread));
}

COLD void ThreadScheduler::lookAtFailuresIfAsked(VM& vm, bool rootWaitsWithoutEnd)
{
    if (!m_isAskedToLookAtFailures.load() || ThreadLocks::holdsAny() || vm.hasPendingTermination() || vm.executionForbidden())
        return;
    m_isAskedToLookAtFailures.store(false);
    callRemovable<RemovableFeature::Threads, RemovedFeatureStub::Abort, DeferredErrors::describeFailures>(vm);
    // While any Thread can go on, the program may yet join the failed one.
    bool isQuiet = m_pool->areOtherThreadsBlocked(ThreadCarrier::of(vm), s_numberOfThreadSchedulers.load() > 1);
    uint32_t switches = m_pool->numberOfSwitchesOfThreads();
    m_numberOfQuietLooks = std::exchange(m_switchesAtLastLook, switches) == switches && isQuiet ? m_numberOfQuietLooks + 1 : 0;
    // It may await the failed one, and any timer or server keeps that from being found as a deadlock.
    m_numberOfLooksAtJoinOfDormantThread = m_pool->findDormantThreadWithBlockedJoiner() ? m_numberOfLooksAtJoinOfDormantThread + 1 : 0;
    bool isJoinOverdue = m_numberOfLooksAtJoinOfDormantThread * periodOfLooksAtFailures >= 5_s;
    if (isJoinOverdue && (!m_warnsOfJoinOnlyIfAllAreDormant || m_pool->areAllDormant()) && m_watchesJoinOfRoot.exchange(false))
        dataLogLn("warn: join() is waiting for a Thread that only awaits, and holds up its own thread's callbacks and unhandled errors. Use asyncJoin() instead of join()");
    // A root that can go on may be what they wait for.
    bool isOverdue = isJoinOverdue || m_numberOfQuietLooks * periodOfLooksAtFailures >= (rootWaitsWithoutEnd ? 500_ms : 5_s);
    bool mayJoinsEnd = !rootWaitsWithoutEnd && !isJoinOverdue;

    JSThread* thread = nullptr;
    ASCIILiteral obstacle = "and the thread that would report it is blocked"_s;
    {
        Locker locker { m_lock };
        bool isAnyUnfinished = forgetFinishedFailures();
        if (!forgetHandledFailures() && !isAnyUnfinished) {
            m_numberOfQuietLooks = 0;
            if (!m_watchesJoinOfRoot.load()) {
                m_timeToLookAtFailures.store({ });
                m_numberOfLooksAtJoinOfDormantThread = 0;
            }
        }
        for (auto& failure : m_watchedFailures) {
            if (!isOverdue || thread || failure.hasWarned || (mayJoinsEnd && failure.starter && failure.starter->joined()))
                continue;
            thread = failure.thread;
            // It stays for reportAllFailures().
            if (thread && m_client->runsTests())
                failure.hasWarned = true;
            else
                failure = { };
        }
        for (auto& failure : m_unfinishedFailures) {
            if (thread || !failure.thread || failure.timeToWarn > MonotonicTime::now())
                continue;
            // Otherwise the program has handled the rejection, and nothing waits. One that has been made uncaught looks handled.
            JSThread* failed = std::exchange(failure, { }).thread;
            if (failed->hasJoiner() || failed->isFailureUnhandled() || std::ranges::contains(m_watchedFailures, failed, &Failure::thread)) {
                thread = failed;
                obstacle = "but a join waits for its timers, servers and other work"_s;
                replaceWatchedFailure(thread, { });
            }
        }
        forgetFinishedFailures(thread);
    }
    if (thread)
        warnOfFailedThread(vm, thread, obstacle);
}

COLD void ThreadScheduler::warnOfFailuresBehindDeadlock(VM& vm)
{
    for (;;) {
        JSThread* thread;
        {
            Locker locker { m_lock };
            if (!forgetHandledFailures())
                return;
            thread = std::exchange(*std::ranges::find_if(m_watchedFailures, &Failure::thread), { }).thread;
        }
        warnOfFailedThread(vm, thread, "and the thread that would report it is blocked"_s);
    }
}

COLD bool ThreadScheduler::hasUnreportedFailure()
{
    Locker locker { m_lock };
    return forgetHandledFailures();
}

COLD void ThreadScheduler::reportAllFailures(VM& vm)
{
    ThreadScheduler& self = vm.group()->scheduler();
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
    auto isAnyWithStarter = [&] {
        Locker locker { self.m_lock };
        return self.forgetHandledFailures() && std::ranges::any_of(self.m_watchedFailures, [](auto& failure) { return failure.starter && !failure.hasWarned; });
    };
    for (MonotonicTime end = MonotonicTime::now() + DeferredErrors::longestWait(true); isAnyWithStarter() && MonotonicTime::now() < end;) {
        ThreadWaiter::createSync(vm)->sleep(MonotonicTime::now() + 1_ms);
        if (scope.exception())
            return;
    }
    // More can keep coming.
    for (unsigned count = 0; count < 16; ++count) {
        if (self.checkFailedThread(vm, false))
            continue;
        Locker locker { self.m_lock };
        if (!self.forgetHandledFailures())
            return;
        WatchedFailure& failure = *std::ranges::find_if(self.m_watchedFailures, &Failure::thread);
        // It has just been queued.
        if (!failure.starter && !self.m_failures.isEmpty())
            continue;
        JSThread* thread = std::exchange(failure, { }).thread;
        locker.unlockEarly();
        self.judgeFailureOnRoot(vm, { thread, false });
        thread->m_hasJoiner.store(true);
    }
}

void ThreadScheduler::threadDidFail(JSThread* thread)
{
    if (m_pool->isTerminating())
        return;
    {
        Locker locker { m_lock };
        forgetHandledFailures();
        replaceWatchedFailure(nullptr, { { thread, false }, thread->starter() });
        if (!m_timeToLookAtFailures.load())
            m_timeToLookAtFailures.store(MonotonicTime::now() + periodOfLooksAtFailures);
    }
    m_pool->wakeMonitorIfAsleep();
    if (thread->tryLeaveFailureToStarter(thread->vm()))
        return;
    if (JSThread* starter = thread->starter())
        m_deferredErrors.inheritTurns(thread, starter);
    leaveFailureToRoot(thread, false);
}

void ThreadScheduler::leaveFailureToRoot(JSThread* thread, bool isUncaught)
{
    {
        Locker locker { m_lock };
        m_failures.append({ thread, isUncaught });
        m_numberOfUncaughtFailures += isUncaught;
        m_numberOfUncaughtFailuresAdded += isUncaught;
        replaceWatchedFailure(thread, { { thread, isUncaught }, nullptr });
    }
    m_pool->wakeWaitersForAllThreads();
    m_client->postTask(m_group.rootVM(), [](VM& vm) {
        vm.group()->scheduler().checkFailedThread(vm);
    });
}

static bool shouldDeferFailure(VM& vm, JSThread* thread)
{
    return !vm.hasPendingTermination() && !vm.executionForbidden() && thread->isFailureUnhandled() && DeferredErrors::shouldDefer(vm, thread);
}

void ThreadScheduler::checkFailure(VM& vm, JSThread* thread)
{
    auto judge = [&self = vm.group()->scheduler(), &vm, thread] {
        if (!vm.hasPendingTermination() && !vm.executionForbidden() && thread->tryMakeFailureUncaught())
            return self.leaveFailureToRoot(thread, true);
        Locker locker { self.m_lock };
        self.replaceWatchedFailure(thread, { });
    };
    if (shouldDeferFailure(vm, thread))
        return DeferredErrors::defer(thread->realm(), { thread }, WTF::move(judge));
    judge();
}

bool ThreadScheduler::checkFailedThread(VM& vm, bool mayDefer)
{
    Failure failure;
    {
        Locker locker { m_lock };
        if (m_failures.isEmpty())
            return false;
        failure = m_failures.takeFirst();
        replaceWatchedFailure(failure.thread, { });
    }
    if (mayDefer && !failure.isUncaught && shouldDeferFailure(vm, failure.thread))
        DeferredErrors::defer(failure.thread->realm(), { failure.thread }, [this, &vm, failure] { judgeFailureOnRoot(vm, failure); });
    else
        judgeFailureOnRoot(vm, failure);
    return true;
}

COLD bool ThreadScheduler::checkUncaughtFailure(VM& vm)
{
    Locker locker { m_lock };
    auto found = m_failures.findIf([](auto& failure) { return failure.isUncaught; });
    if (found == m_failures.end())
        return false;
    Failure failure = *found;
    m_failures.remove(found);
    replaceWatchedFailure(failure.thread, { });
    locker.unlockEarly();
    judgeFailureOnRoot(vm, failure);
    return true;
}

void ThreadScheduler::judgeFailureOnRoot(VM& vm, Failure failure)
{
    m_numberOfUncaughtFailuresTaken += failure.isUncaught;
    auto uncount = makeScopeExit([&] { m_numberOfUncaughtFailures -= failure.isUncaught; });
    if (vm.hasPendingTermination() || vm.executionForbidden())
        return;
    if (!failure.isUncaught && !failure.thread->tryMakeFailureUncaught())
        return;
    EnsureStillAliveScope keepsThread { failure.thread };
    {
        Locker locker { m_lock };
        forgetFinishedFailures(failure.thread);
    }
    SetForScope reportedThread { m_reportedThread, failure.thread };
    m_client->reportUncaughtException(failure.thread->realm(), failure.thread->uncaughtException(vm));
}

// An error of the library can lead to any object that the thread has handed to it. Under TellLibraryApart those are written without a lock.
void ThreadScheduler::willPrintFatalError([[maybe_unused]] VM& vm)
{
#if ENABLE(AOT)
    auto* image = AOT::Image::current();
    if (vm.isThreadVM() || !m_reportedThread || !image || !(image->programTables().flags & AOT::ProgramTables::endsThreadsBeforeFatalError))
        return;
    auto scope = DECLARE_THROW_SCOPE(vm);
    auto outlasts = [&](Seconds time) {
        Ref waiter = ThreadWaiter::createSync(vm);
        m_reportedThread->addJoiner(waiter.copyRef());
        return waiter->sleep(MonotonicTime::now() + time) == ThreadWaiter::Result::TimedOut;
    };
    bool goesOn = outlasts(100_ms);
    RETURN_IF_EXCEPTION(scope, void());
    if (!goesOn)
        return;
    terminateThreads();
    scope.release();
    // A thread that is stuck in a system call must not hide the error.
    outlasts(5_s);
#endif
}

bool ThreadScheduler::isTerminatingThreads() const
{
    return m_pool->isTerminating();
}

void ThreadScheduler::terminateThreads()
{
    m_pool->terminateThreads();
}

void ThreadScheduler::terminateThreadsAndWait()
{
    m_pool->setRefusesThreads(true);
    terminateThreads();
    waitUntilNoThreadRuns(false);
    m_pool->setRefusesThreads(false);
}

bool ThreadScheduler::waitUntilNoThreadRuns(bool runsReactions)
{
    VM& vm = m_group.rootVM();
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
    m_isRootWaitingForAllThreads.store(true);
    auto reset = makeScopeExit([&] { m_isRootWaitingForAllThreads.store(false); });
    while (!scope.exception() && !vm.hasPendingTermination() && !vm.executionForbidden()) {
        Ref waiter = ThreadWaiter::createSync(vm);
        bool threadsRun = m_pool->addWaiterForAllThreads(waiter);
        if (checkFailedThread(vm, runsReactions))
            continue;
        if (runsReactions && (m_deliveries.areDue() || vm.deferredWorkTimer->hasAnyPendingWork())) {
            m_deliveries.run(vm);
            m_client->runEventLoop(vm);
            continue;
        }
        if (!threadsRun)
            return true;
        waiter->sleep();
    }
    return false;
}

void ThreadScheduler::didLeaveGarbage()
{
    m_pool->ensureMonitorLooksAgain();
}

void ThreadScheduler::shutDownThreads()
{
    m_pool->shutDown();
}

void ThreadScheduler::destroyThreads()
{
    shutDownThreads();
    // Their Threads have ended, so none of them is in a native function any more.
    while (m_numberOfWakingHelpers.load())
        Thread::yield();
    m_deferredErrors.willDestroyVMs();
    m_group.willDestroyAllVMs();
    for (auto& waiters : m_propertyWaiters) {
        Locker locker { waiters.lock };
        waiters.queues.clear();
    }
    ModuleClaim::releaseKeptClaims(m_group);
    m_pool->destroyVMs();
}

void ThreadScheduler::waitForDestroyedThreads()
{
    m_pool->waitForDestroyedVMs();
}

void ThreadScheduler::addPropertyWaiter(const PropertyKey& key, Ref<ThreadWaiter>&& waiter)
{
    auto& waiters = waitersFor(key);
    Locker locker { waiters.lock };
    waiters.queues.add(key, ThreadWaiterQueue { }).iterator->value.append(WTF::move(waiter));
    waiters.isEmpty.store(false);
}

bool ThreadScheduler::removePropertyWaiter(const PropertyKey& key, ThreadWaiter& waiter)
{
    auto& waiters = waitersFor(key);
    Locker locker { waiters.lock };
    auto iterator = waiters.queues.find(key);
    if (iterator == waiters.queues.end() || !iterator->value.remove(waiter))
        return false;
    if (iterator->value.isEmpty())
        waiters.queues.remove(iterator);
    waiters.isEmpty.store(waiters.queues.isEmpty());
    return true;
}

unsigned ThreadScheduler::wakePropertyWaiters(const PropertyKey& key, unsigned count)
{
    auto& waiters = waitersFor(key);
    if (waiters.isEmpty.load())
        return 0;
    Locker locker { waiters.lock };
    auto iterator = waiters.queues.find(key);
    if (iterator == waiters.queues.end())
        return 0;
    ThreadWaiter::Sleepers sleepers;
    // Two threads that take turns are faster if the wake comes first.
    unsigned woken = iterator->value.wake(count, iterator->value.size() > 1 ? &sleepers : nullptr);
    if (iterator->value.isEmpty())
        waiters.queues.remove(iterator);
    waiters.isEmpty.store(waiters.queues.isEmpty());
    // A woken thread may take this one's core, and its next wait needs the lock while it holds that of the object.
    locker.unlockEarly();
    sleepers.unpark();
    return woken;
}

template<typename Visitor>
void ThreadScheduler::visitAggregateImpl(Visitor& visitor)
{
    m_pool->forEachRealm([&](JSGlobalObject* realm) {
        visitor.appendUnbarriered(realm);
    });
    {
        Locker locker { m_deliveriesLock };
        for (JSCell* delivery : m_deliveries.cells())
            visitor.appendUnbarriered(delivery);
    }
    m_deferredErrors.forEachCell([&](JSCell* cell) {
        visitor.appendUnbarriered(cell);
    });
    Locker locker { m_lock };
    for (auto& failure : m_failures)
        visitor.appendUnbarriered(failure.thread);
#pragma clang loop unroll(disable)
    for (auto& failure : m_watchedFailures) {
        visitor.appendUnbarriered(failure.thread);
        visitor.appendUnbarriered(failure.starter);
    }
#pragma clang loop unroll(disable)
    for (auto& failure : m_unfinishedFailures)
        visitor.appendUnbarriered(failure.thread);
}

DEFINE_VISIT_AGGREGATE(ThreadScheduler);

} // namespace JSC
