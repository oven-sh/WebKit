/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadScheduler.h"

#include "AOTImage.h"
#include "AOTInstanceViews.h"
#include "AOTModuleHost.h"
#include "AOTProgramTables.h"
#include "AddressSpaceBudget.h"
#include "FunctionPrototype.h"
#include "GlobalObjectMethodTable.h"
#include "JSCInlines.h"
#include "JSPromise.h"
#include "JSThread.h"
#include "MarkedBlockCage.h"
#include "ThreadMemory.h"
#include "ThreadParker.h"
#include "TopExceptionScope.h"
#include "VMEntryScope.h"
#include <wtf/NumberOfCores.h>
#include <wtf/OSAllocator.h>
#include <wtf/RunLoop.h>
#include <wtf/SetForScope.h>
#include <wtf/StackPointer.h>
#include <wtf/TZoneMallocInlines.h>

namespace JSC {

WTF_MAKE_TZONE_ALLOCATED_IMPL(ThreadScheduler);
WTF_MAKE_TZONE_ALLOCATED_IMPL(ThreadWaiter);

Ref<ThreadWaiter> ThreadWaiter::createAsync(VM& vm, JSPromise* promise, Vector<JSCell*>&& cells, Continuation&& continuation)
{
    Ref waiter = adoptRef(*new ThreadWaiter(vm));
    waiter->m_ticket = vm.deferredWorkTimer->addPendingWork(DeferredWorkTimer::WorkType::ImminentlyScheduled, vm, promise, WTF::move(cells));
    waiter->m_continuation = WTF::move(continuation);
    return waiter;
}

bool ThreadWaiter::wake()
{
    VMGroupMember& member = *m_vm.groupMember();
    if (member.isTerminated.load())
        return false;
    if (m_continuation) {
        return m_vm.deferredWorkTimer->scheduleWorkSoonIfActive(m_ticket, [continuation = WTF::move(m_continuation)](DeferredWorkTimer::Ticket& ticket) {
            auto* promise = uncheckedDowncast<JSPromise>(ticket.target());
            continuation(promise->realm(), promise);
        });
    }
    Locker locker { member.parkingLock };
    m_isWoken.store(true);
    member.parkingCondition.notifyOne();
    return true;
}

// True if the thread has slept for so long that it should tidyUpWhileIdle() before it sleeps on.
static bool sleepUntilWokenOrIdle(VMGroupMember& member, Condition& condition, Lock& lock, MonotonicTime deadline, NOESCAPE const Invocable<bool()> auto& shouldWake) WTF_REQUIRES_LOCK(lock)
{
    if (!member.hasGarbage()) {
        MonotonicTime timeToRelease = member.memory ? member.memory->willSleep() : MonotonicTime::infinity();
        bool wasWoken = condition.waitUntil(lock, std::min(deadline, timeToRelease), [&] {
            return shouldWake() || member.hasGarbage();
        });
        if (!wasWoken)
            return timeToRelease < deadline;
    }
    if (shouldWake())
        return false;
    MonotonicTime timeToSweep = MonotonicTime::now() + VMGroupMember::sleepBeforeSweeping;
    return !condition.waitUntil(lock, std::min(deadline, timeToSweep), shouldWake) && timeToSweep < deadline;
}

static void tidyUpWhileIdle(VM& vm, const ScopedLambda<bool()>& hasOtherWork)
{
    VMGroupMember& member = *vm.groupMember();
    if (member.hasGarbage())
        member.group().sweepWhileIdle(vm, hasOtherWork);
    else if (member.memory && !hasOtherWork())
        member.memory->release();
}

auto ThreadWaiter::sleep(MonotonicTime deadline) -> Result
{
    auto scope = DECLARE_THROW_SCOPE(m_vm);
    VMGroupMember& member = *m_vm.groupMember();
    bool mayTerminate = !m_vm.traps().isDeferringTermination();
    auto isInterrupted = [&] {
        return m_vm.traps().needHandling(VMTraps::NeedWatchdogCheck) || (mayTerminate && m_vm.hasPendingTermination());
    };
    auto shouldWake = [&] {
        return m_isWoken.load() || isInterrupted() || member.isTerminated.load();
    };
    for (;;) {
        bool isIdle = false;
        BlockingScope::run(WhileBlocked::ChangeAnything, [&] {
            Locker locker { member.parkingLock };
            SetForScope isBlocked { member.waiterForOtherThreads, deadline.isInfinity() || m_looksForDeadlock ? this : nullptr };
            isIdle = sleepUntilWokenOrIdle(member, member.parkingCondition, member.parkingLock, deadline, shouldWake);
        });
        if (isIdle) {
            tidyUpWhileIdle(m_vm, [&] {
                return shouldWake() || MonotonicTime::now() >= deadline;
            });
        }
        if (m_isWoken.load())
            return Result::Woken;
        RETURN_IF_EXCEPTION(scope, Result::Terminated);
        if (mayTerminate) {
            m_vm.throwTerminationExceptionIfNeeded();
            RETURN_IF_EXCEPTION(scope, Result::Terminated);
        } else if (member.isTerminated.load()) {
            // Nobody is going to wake it, and the termination exception has to wait.
            JSGlobalObject* globalObject = m_vm.entryScope->globalObject();
            throwException(globalObject, scope, createError(globalObject, "Thread was terminated"_s));
            return Result::Terminated;
        }
        if (MonotonicTime::now() >= deadline)
            return Result::TimedOut;
    }
}

bool ThreadWaiter::sleepAndFindDeadlock(Seconds duration)
{
    m_looksForDeadlock = true;
    return sleep(MonotonicTime::now() + duration) == Result::TimedOut && m_vm.group()->scheduler().areOtherThreadsBlocked(m_vm) && !m_isWoken.load();
}

ThreadParker& ThreadParker::current(VM&)
{
    static thread_local constinit ThreadParker parker;
    return parker;
}

bool ThreadParker::shouldSpin(VM&)
{
    return WTF::numberOfProcessorCores() > 1;
}

auto ThreadParker::park(VM& vm, MonotonicTime deadline) -> Result
{
    for (unsigned spins = shouldSpin(vm) ? 200 : 0; spins && !m_state.load(); --spins)
        spinLoopPause(1);
    if (uintptr_t state = m_state.load(); !state) {
        Ref waiter = ThreadWaiter::createSync(vm);
        waiter->ref();
        if (!m_state.compare_exchange_strong(state, std::bit_cast<uintptr_t>(waiter.ptr())))
            waiter->deref();
        else if (Result result = waiter->sleep(deadline); result != Result::Woken) {
            state = std::bit_cast<uintptr_t>(waiter.ptr());
            if (m_state.compare_exchange_strong(state, 0))
                waiter->deref();
            return result;
        }
    }
    m_state.store(0, std::memory_order_relaxed);
    return Result::Woken;
}

void ThreadParker::unpark(VM*)
{
    if (uintptr_t waiter = m_state.exchange(1))
        adoptRef(*std::bit_cast<ThreadWaiter*>(waiter))->wake();
}

void ThreadParker::consumeUnpark(VM&)
{
    while (!m_state.exchange(0))
        Thread::yield();
}

bool ThreadWaiterQueue::remove(ThreadWaiter& waiter)
{
    return m_waiters.removeFirstMatching([&](auto& each) {
        return each.ptr() == &waiter;
    });
}

unsigned ThreadWaiterQueue::wake(unsigned count)
{
    unsigned woken = 0;
    while (woken < count && !m_waiters.isEmpty())
        woken += m_waiters.takeFirst()->wake();
    return woken;
}

void ThreadScheduler::Client::runThread(VM& vm, JSGlobalObject*, const ScopedLambda<void()>& callFunction)
{
    callFunction();
    if (!vm.hasPendingTermination())
        vm.drainMicrotasks();
    while (!vm.hasPendingTermination() && !vm.executionForbidden() && vm.deferredWorkTimer->hasAnyPendingWork()) {
        JSLock::DropAllLocks dropAllLocks(vm);
        vm.deferredWorkTimer->runRunLoop();
    }

    // Its watchdog has fired, which stands for that of the whole VM.
    if ((vm.hasPendingTermination() || vm.executionForbidden()) && !vm.groupMember()->isTerminated.load()) {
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

void ThreadScheduler::Client::scheduleCheckOfFailedThread(VM& vm)
{
    vm.runLoop().dispatch([apiLock = Ref { vm.apiLock() }] {
        Locker locker { apiLock.get() };
        if (RefPtr vm = apiLock->vm())
            vm->group()->scheduler().checkFailedThread(*vm);
    });
}

void ThreadScheduler::Client::reportUncaughtException(JSGlobalObject* globalObject, Exception* exception)
{
    globalObject->globalObjectMethodTable()->reportUncaughtExceptionAtEventLoop(globalObject, exception);
}

struct ThreadScheduler::Runner {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Runner);

    RefPtr<Thread> nativeThread;
    VM* vm { nullptr };
    JSThread* job { nullptr };
    Condition hasWork;
    std::atomic<unsigned> requestsToResume { 0 };
};

ThreadScheduler::ThreadScheduler(VMGroup& group)
    : m_group(group)
    , m_client(makeUnique<Client>())
{
}

ThreadScheduler::~ThreadScheduler() = default;

namespace {

// A thread is refused while the process can still allocate, and start the collector's threads.
static bool tryWhileLeavingRoom(NOESCAPE const Invocable<bool()> auto& map)
{
    constexpr size_t size = 128 * MB;
    void* room = OSAllocator::tryReserveAndCommit(size);
    if (!room)
        return false;
    bool didMap = map();
    OSAllocator::releaseDecommitted(room, size, 0);
    return didMap;
}

// A VM cannot fail to be made. So what it needs for compiled code is mapped first, by the thread that can throw.
class RoomForVMOfThread {
public:
#if ENABLE(AOT)
    explicit RoomForVMOfThread(JSGlobalObject* realm)
        : m_instance(realm->aotTableInstance())
    {
    }

    bool tryReserve(VM& vm, unsigned numberOfVMs)
    {
        if (!vm.hasCompiledCode())
            return tryWhileLeavingRoom([] { return true; });
        constexpr bool leavesRoomForEachStartingThread = true;
        m_pages = AOT::tryReservePagesForNewThread(leavesRoomForEachStartingThread);
        auto map = [&] {
            return m_mappings.tryMap(vm, m_instance, !m_pages.pages) && AOT::tryReserveStructureRows(numberOfVMs);
        };
        if (!m_pages.isRefused && (m_pages.pages ? map() : tryWhileLeavingRoom(map)))
            return true;
        release();
        return false;
    }

    void release() const
    {
        AOT::releasePagesForNewThread(m_pages.pages);
        m_mappings.release();
    }

    void adopt() const
    {
        AOT::adoptPagesForNewThread(m_pages.pages);
        m_mappings.adopt();
    }

    static void didCreateVM(VM& vm, JSGlobalObject* realm)
    {
        if (!vm.hasCompiledCode() || !hasAddressSpaceLimit())
            return;
        // Asking for it maps this thread's view.
        RELEASE_ASSERT(realm->aotInstance() || !realm->aotHomeInstance());
        AOT::didStartThread(nullptr);
    }

private:
    AOT::Instance* m_instance;
    AOT::PagesForNewThread m_pages;
    AOT::MappingsForNewThread m_mappings;
#else
    explicit RoomForVMOfThread(JSGlobalObject*) { }
    bool tryReserve(VM&, unsigned) { return tryWhileLeavingRoom([] { return true; }); }
    void release() const { }
    void adopt() const { }
    static void didCreateVM(VM&, JSGlobalObject*) { }
#endif
};

} // anonymous namespace

// A new heap takes a block for each kind of cell before its thread can be given an error.
static bool cageHasRoomForThread(VM& vm)
{
    if (!MarkedBlockCage::isRequired())
        return true;
    MarkedBlockCage& cage = vm.heap.cage();
    if (static_cast<uint64_t>(cage.usedIndices().count) << MarkedBlockCage::shift < g_jscConfig.markedBlockCageSize / 2)
        return true;
    auto hasRoom = [&] {
        std::array<void*, 128> blocks;
        size_t count = 0;
        while (count < blocks.size() && (blocks[count] = cage.tryAllocateAligned(MarkedBlock::blockSize, MarkedBlock::blockSize)))
            ++count;
        for (void* block : std::span { blocks }.first(count))
            cage.free(block);
        return count == blocks.size();
    };
    return hasRoom() || (vm.heap.tryCollectForExhaustedCage(nullptr, nullptr) && hasRoom());
}

// A native thread allocates its VM some time after tryStart() has found room for it. That room is enough for only so many.
void ThreadScheduler::waitUntilFewRunnersAreStarting()
{
    auto areFew = [&] {
        constexpr unsigned maxStartingRunners = 12;
        return m_numberOfStartingRunners.load() < maxStartingRunners;
    };
    if (areFew())
        return;
    BlockingScope::run(WhileBlocked::Collect, [&] {
        Locker locker { m_lock };
        // They could be held by a thread that needs this one to stop at a poll.
        m_runnerDidChangeState.waitFor(m_lock, 1_s, areFew);
    });
}

bool ThreadScheduler::tryStart(VM& vm, JSThread* thread)
{
    waitUntilFewRunnersAreStarting();
    if (!cageHasRoomForThread(vm))
        return false;
    if (!m_group.hasThreads()) {
        vm.ensureTerminationException();
        if (!m_group.tryPrepareForFirstThread())
            return false;
    }
    m_client->willStartThread(vm, thread->realm());

    RoomForVMOfThread room { thread->realm() };
    auto handOver = [&] {
        Locker locker { m_lock };
        if (isTerminating())
            return false;
        if (m_idleRunners.isEmpty()) {
            if (m_runners.size() - m_numberOfRetiredRunners >= Options::maxJSThreads())
                return false;
            // With the root and the new one. So far only the runners that failed to run are ready for destruction.
            unsigned numberOfVMs = m_runners.size() - m_numberOfRunnersReadyForDestruction + 2;
            if (!room.tryReserve(vm, numberOfVMs))
                return false;
            auto runner = makeUnique<Runner>();
            auto entry = [this, room, runner = runner.get()] {
                ThreadMemory::didStartNativeThread();
#if OS(WINDOWS)
                // Or preCommitStackMemory() would make all of the stack resident.
                Thread::currentSingleton().setLowestPreCommittedStackAddress(reinterpret_cast<NT_TIB*>(NtCurrentTeb())->StackLimit);
#endif
                bool didRun = false;
                m_client->runNativeThread([&] {
                    didRun = true;
                    room.adopt();
                    // Not the frame address of run(), which on Windows is below its variables.
                    VMGroup::setOriginOfCurrentStack(currentStackPointer());
                    run(*runner);
                    VMGroup::setOriginOfCurrentStack(nullptr);
                });
                if (!didRun) {
                    room.release();
                    didFailToRun(*runner);
                }
            };
            size_t stackSize = roundUpToMultipleOf<64 * KB>(Options::maxPerThreadStackUsage() + 1 * MB);
            runner->nativeThread = Thread::tryCreate("JS Thread"_s, WTF::move(entry), ThreadType::JavaScript, Thread::defaultQOS, Thread::defaultSchedulingPolicy, StackAllocationSpecification::RequestCommittedSize(stackSize));
            if (!runner->nativeThread) {
                room.release();
                return false;
            }
            ++m_numberOfStartingRunners;
            m_idleRunners.append(runner.get());
            m_runners.append(WTF::move(runner));
        }
        Runner* runner = m_idleRunners.takeLast();
        runner->job = thread;
        ++m_numberOfRunningThreads;
        runner->hasWork.notifyOne();
        return true;
    };
    if (handOver())
        return true;
    m_client->didFinishThread(vm);
    return false;
}

NEVER_INLINE void ThreadScheduler::run(Runner& runner)
{
    AtomStringTable* ownAtomStringTable = Thread::currentSingleton().setCurrentAtomStringTable(m_group.rootVM().atomStringTable());
    RefPtr<VM> protectedVM = VM::createForThread(m_group);
    VM& vm = *protectedVM;
    {
        JSLockHolder apiLocker(vm);
        vm.ensureTerminationException();
        Locker locker { m_lock };
        JSGlobalObject* globalObject = runner.job->realm();
        {
            DropLockForScope dropLock(locker);
            vm.groupMember()->realmState = makeUnique<ThreadRealmState>(globalObject);
            m_client->didCreateVM(vm, globalObject);
            RoomForVMOfThread::didCreateVM(vm, globalObject);
            vm.groupMember()->memory = makeUnique<ThreadMemory>(vm);
        }
        runner.vm = &vm;
        --m_numberOfStartingRunners;
        m_runnerDidChangeState.notifyAll();
    }

    auto hasWork = [&] {
        assertIsHeld(m_lock);
        return runner.job || runner.requestsToResume || m_teardown != Teardown::None;
    };
    for (;;) {
        m_group.forgetStack(vm);
        bool hasJob;
        {
            Locker locker { m_lock };
            sleepUntilWokenOrIdle(*vm.groupMember(), runner.hasWork, m_lock, MonotonicTime::infinity(), hasWork);
            if (m_teardown != Teardown::None)
                break;
            hasJob = runner.job;
        }
        JSLockHolder apiLocker(vm);
        if (hasJob)
            runJob(runner, vm, runner.job);
        else if (runner.requestsToResume)
            resume(runner, vm);
        else {
            tidyUpWhileIdle(vm, [&] {
                Locker locker { m_lock };
                return hasWork();
            });
        }
    }

    {
        JSLockHolder apiLocker(vm);
        vm.groupMember()->memory = nullptr;
        m_client->willDestroyVM(vm);
    }
    {
        Locker locker { m_lock };
        runner.vm = nullptr;
        ++m_numberOfRunnersReadyForDestruction;
        m_runnerDidChangeState.notifyAll();
        while (m_teardown != Teardown::VMs)
            runner.hasWork.wait(m_lock);
    }
    {
        JSLockHolder apiLocker(vm);
        protectedVM = nullptr;
    }
    Thread::currentSingleton().setCurrentAtomStringTable(ownAtomStringTable);
}

void ThreadScheduler::resumeThread(VM& vm)
{
    Locker locker { m_lock };
    for (auto& runner : m_runners) {
        if (runner->vm == &vm) {
            ++runner->requestsToResume;
            runner->hasWork.notifyOne();
            return;
        }
    }
}

NEVER_INLINE void ThreadScheduler::resume(Runner& runner, VM& vm)
{
    --runner.requestsToResume;
    JSGlobalObject* globalObject = m_client->realmToResumeIn(vm);
    MarkedArgumentBuffer function;
    function.append(globalObject->functionPrototype());
    ASSERT(!function.hasOverflowed());
    JSThread* thread = JSThread::create(vm, globalObject->threadClassStructure(ThreadClass::Thread), function);
    {
        Locker locker { m_lock };
        if (!isTerminating() && m_idleRunners.removeLast(&runner)) {
            runner.job = thread;
            ++m_numberOfRunningThreads;
            return;
        }
    }
    m_client->didFinishThread(vm);
}

NEVER_INLINE void ThreadScheduler::runJob(Runner& runner, VM& vm, JSThread* thread)
{
    VMGroupMember& member = *vm.groupMember();
    member.thread = thread;
    vm.synchronizationState().setThreadID(thread->id());
#if ENABLE(AOT)
    AOT::ensureViewForCurrentThread(thread->realm());
#endif
    if (!isTerminating()) {
        m_client->runThread(vm, thread->realm(), [&] {
            thread->callFunction(vm);
        });
    }
    if (vm.hasPendingTermination() || vm.executionForbidden())
        terminateThreads();
    member.realmState->reset(thread->realm());
    vm.finalizeSynchronousJSExecution();

    // Before the joiners hear of it, so that they can start another thread, and get this runner for it.
    bool wasTerminated;
    unsigned numberOfChecksLeft = 0;
    {
        Locker locker { m_lock };
        wasTerminated = isTerminating();
        if (wasTerminated) {
            member.isTerminated.store(true);
            vm.setExecutionForbidden();
            retire(runner);
        } else {
            runner.job = nullptr;
            m_idleRunners.append(&runner);
        }
        for (auto& failure : m_failures) {
            if (failure.checker != &vm)
                continue;
            failure.checker = &m_group.rootVM();
            m_waitersForAllThreads.wake();
            ++numberOfChecksLeft;
        }
    }
    thread->didFinish(wasTerminated ? JSThread::Ending::Terminated : JSThread::Ending::Completed);
    member.thread = nullptr;
    while (numberOfChecksLeft--)
        m_client->scheduleCheckOfFailedThread(m_group.rootVM());
    didFinishJob(vm);
}

VM& ThreadScheduler::addFailure(JSThread* thread, bool isUncaught)
{
    auto starter = isUncaught || !thread->starterID() ? m_runners.end() : std::ranges::find_if(m_runners, [&](auto& runner) {
        return runner->job && runner->job->id() == thread->starterID();
    });
    VM& checker = starter == m_runners.end() ? m_group.rootVM() : *(*starter)->vm;
    m_failures.append({ thread, &checker, isUncaught });
    m_waitersForAllThreads.wake();
    return checker;
}

void ThreadScheduler::threadDidFail(JSThread* thread)
{
    Locker locker { m_lock };
    if (isTerminating())
        return;
    VM& checker = addFailure(thread, false);
    locker.unlockEarly();
    m_client->scheduleCheckOfFailedThread(checker);
}

bool ThreadScheduler::checkFailedThread(VM& vm)
{
    Failure failure;
    {
        Locker locker { m_lock };
        auto found = m_failures.findIf([&](auto& each) {
            return each.checker == &vm;
        });
        if (found == m_failures.end())
            return false;
        failure = *found;
        m_failures.remove(found);
    }
    if (vm.hasPendingTermination() || vm.executionForbidden())
        return true;
    if (!failure.isUncaught && !failure.thread->tryMakeFailureUncaught())
        return true;
    if (!vm.isThreadVM()) {
        EnsureStillAliveScope keepsThread { failure.thread };
        SetForScope reportedThread { m_reportedThread, failure.thread };
        m_client->reportUncaughtException(failure.thread->realm(), failure.thread->uncaughtException(vm));
        return true;
    }
    {
        Locker locker { m_lock };
        addFailure(failure.thread, true);
    }
    m_client->scheduleCheckOfFailedThread(m_group.rootVM());
    return true;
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

void ThreadScheduler::didFailToRun(Runner& runner)
{
    VM* checker;
    {
        Locker locker { m_lock };
        // First, because nothing but being the job keeps it alive.
        --m_numberOfStartingRunners;
        m_runnerDidChangeState.notifyAll();
        runner.job->didFinish(JSThread::Ending::NeverStarted);
        checker = &addFailure(runner.job, false);
        retire(runner);
        ++m_numberOfRunnersReadyForDestruction;
    }
    m_client->scheduleCheckOfFailedThread(*checker);
    didFinishJob(m_group.rootVM());
}

void ThreadScheduler::retire(Runner& runner)
{
    runner.job = nullptr;
    ++m_numberOfRetiredRunners;
    if (!m_isShuttingDown && !hasRunnerWithJob())
        m_isTerminating.store(false);
}

void ThreadScheduler::didFinishJob(VM& vm)
{
    m_client->didFinishThread(vm);
    Locker locker { m_lock };
    if (!--m_numberOfRunningThreads) {
        m_waitersForAllThreads.wake();
        m_runnerDidChangeState.notifyAll();
    }
}

bool ThreadScheduler::hasRunnerWithJob() const
{
    return m_runners.size() > m_idleRunners.size() + m_numberOfRetiredRunners;
}

void ThreadScheduler::terminateThreads()
{
    Locker locker { m_lock };
    if (isTerminating())
        return;
    m_isTerminating.store(m_isShuttingDown || hasRunnerWithJob());
    for (auto& runner : m_runners) {
        if (runner->vm && runner->job) {
            runner->vm->groupMember()->isTerminated.store(true);
            runner->vm->notifyNeedTermination();
            m_client->didRequestTermination(*runner->vm);
        }
    }
}

bool ThreadScheduler::waitUntilNoThreadRuns()
{
    VM& vm = m_group.rootVM();
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
    while (!scope.exception() && !vm.hasPendingTermination() && !vm.executionForbidden()) {
        if (checkFailedThread(vm))
            continue;
        Ref waiter = ThreadWaiter::createSync(vm);
        {
            Locker locker { m_lock };
            if (m_failures.containsIf([&](auto& each) { return each.checker == &vm; }))
                continue;
            if (!m_numberOfRunningThreads)
                return true;
            m_waitersForAllThreads.append(waiter.copyRef());
        }
        waiter->sleep();
    }
    return false;
}

bool ThreadScheduler::areOtherThreadsBlocked(VM& vm)
{
    Locker locker { m_lock };
    Vector<VM*> others { &m_group.rootVM() };
    for (auto& runner : m_runners) {
        if (runner->requestsToResume && !runner->job)
            return false;
        if (runner->job && runner->vm)
            others.append(runner->vm);
    }
    // One is starting or ending.
    if (others.size() != m_numberOfRunningThreads + 1)
        return false;
    others.removeFirst(&vm);

    auto waiterOf = [](VM* other) -> RefPtr<ThreadWaiter> {
        Locker locker { other->groupMember()->parkingLock };
        RefPtr waiter = other->groupMember()->waiterForOtherThreads;
        return waiter && !waiter->m_isWoken.load() ? waiter : nullptr;
    };
    // If the second look finds the same, all of them were asleep between the two.
    auto waiters = others.map(waiterOf);
    return !waiters.contains(nullptr) && waiters == others.map(waiterOf);
}

void ThreadScheduler::didLeaveGarbage()
{
    Locker locker { m_lock };
    for (auto& runner : m_runners) {
        if (!runner->job && runner->vm && runner->vm->groupMember()->hasGarbage())
            runner->hasWork.notifyOne();
    }
}

void ThreadScheduler::shutDownThreads()
{
    {
        Locker locker { m_lock };
        m_isShuttingDown = true;
    }
    terminateThreads();
    BlockingScope blocking;
    Locker locker { m_lock };
    while (m_numberOfRunningThreads)
        m_runnerDidChangeState.wait(m_lock);
    m_teardown = Teardown::Clients;
    for (auto& runner : m_runners)
        runner->hasWork.notifyOne();
    while (m_numberOfRunnersReadyForDestruction < m_runners.size())
        m_runnerDidChangeState.wait(m_lock);
}

void ThreadScheduler::destroyThreads()
{
    shutDownThreads();
    m_group.willDestroyAllVMs();
    for (auto& waiters : m_propertyWaiters) {
        Locker locker { waiters.lock };
        waiters.queues.clear();
    }
    Locker locker { m_lock };
    m_teardown = Teardown::VMs;
    for (auto& runner : m_runners)
        runner->hasWork.notifyOne();
}

void ThreadScheduler::waitForDestroyedThreads()
{
    for (auto& runner : m_runners)
        runner->nativeThread->waitForCompletion();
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
    unsigned woken = iterator->value.wake(count);
    if (iterator->value.isEmpty())
        waiters.queues.remove(iterator);
    waiters.isEmpty.store(waiters.queues.isEmpty());
    return woken;
}

template<typename Visitor>
void ThreadScheduler::visitAggregateImpl(Visitor& visitor)
{
    Locker locker { m_lock };
    for (auto& runner : m_runners)
        visitor.appendUnbarriered(runner->job);
    for (auto& failure : m_failures)
        visitor.appendUnbarriered(failure.thread);
}

DEFINE_VISIT_AGGREGATE(ThreadScheduler);

} // namespace JSC
