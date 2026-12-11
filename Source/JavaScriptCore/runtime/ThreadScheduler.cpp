/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadScheduler.h"

#include "AOTInstanceViews.h"
#include "AOTModuleHost.h"
#include "AddressSpaceBudget.h"
#include "FunctionPrototype.h"
#include "JSCInlines.h"
#include "JSPromise.h"
#include "JSThread.h"
#include "MarkedBlockCage.h"
#include "TopExceptionScope.h"
#include "VMEntryScope.h"
#include <wtf/RunLoop.h>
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
        bool shouldSweep = false;
        BlockingScope::run(WhileBlocked::ChangeAnything, [&] {
            Locker locker { member.parkingLock };
            member.parkingCondition.waitUntil(member.parkingLock, deadline, [&] {
                return shouldWake() || member.hasGarbage();
            });
            MonotonicTime timeToSweep = MonotonicTime::now() + VMGroupMember::sleepBeforeSweeping;
            shouldSweep = !member.parkingCondition.waitUntil(member.parkingLock, std::min(deadline, timeToSweep), shouldWake) && timeToSweep < deadline;
        });
        if (shouldSweep) {
            member.group().sweepWhileIdle(m_vm, [&] {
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

// A VM cannot fail to be made. So under a limit on address space a compiled program asks for the room first.
class RoomForVMOfThread {
public:
#if ENABLE(AOT)
    bool tryReserve(VM& vm)
    {
        constexpr bool leavesRoomForEachStartingThread = true;
        if (vm.hasCompiledCode())
            m_pages = AOT::tryReservePagesForNewThread(leavesRoomForEachStartingThread);
        return !m_pages.isRefused;
    }

    void release() const { AOT::releasePagesForNewThread(m_pages.pages); }
    void adopt() const { AOT::adoptPagesForNewThread(m_pages.pages); }

    static void didCreateVM(VM& vm, JSGlobalObject* realm)
    {
        if (!vm.hasCompiledCode() || !hasAddressSpaceLimit())
            return;
        // Asking for it maps this thread's view.
        RELEASE_ASSERT(realm->aotInstance() || !realm->aotHomeInstance());
        AOT::didStartThread(nullptr);
    }

private:
    AOT::PagesForNewThread m_pages;
#else
    bool tryReserve(VM&) { return true; }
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

bool ThreadScheduler::tryStart(VM& vm, JSThread* thread)
{
    if (!cageHasRoomForThread(vm))
        return false;
    if (!m_group.hasThreads()) {
        vm.ensureTerminationException();
        m_group.willStartFirstThread();
    }
    m_client->willStartThread(vm, thread->realm());

    auto handOver = [&] {
        Locker locker { m_lock };
        if (isTerminating())
            return false;
        if (m_idleRunners.isEmpty()) {
            if (m_runners.size() - m_numberOfRetiredRunners >= Options::maxJSThreads())
                return false;
            RoomForVMOfThread room;
            if (!room.tryReserve(vm))
                return false;
            auto runner = makeUnique<Runner>();
            auto entry = [this, room, runner = runner.get()] {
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
            runner->nativeThread = Thread::tryCreate("JS Thread"_s, WTF::move(entry), ThreadType::JavaScript, Thread::defaultQOS, Thread::defaultSchedulingPolicy, StackAllocationSpecification::RequestSize(stackSize));
            if (!runner->nativeThread) {
                room.release();
                return false;
            }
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
        }
        runner.vm = &vm;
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
            while (!hasWork() && !vm.groupMember()->hasGarbage())
                runner.hasWork.wait(m_lock);
            runner.hasWork.waitFor(m_lock, VMGroupMember::sleepBeforeSweeping, hasWork);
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
            m_group.sweepWhileIdle(vm, [&] {
                Locker locker { m_lock };
                return hasWork();
            });
        }
    }

    {
        JSLockHolder apiLocker(vm);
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
    }
    thread->didFinish(wasTerminated ? JSThread::Ending::Terminated : JSThread::Ending::Completed);
    member.thread = nullptr;
    didFinishJob(vm);
}

void ThreadScheduler::didFailToRun(Runner& runner)
{
    {
        Locker locker { m_lock };
        // First, because nothing but being the job keeps it alive.
        runner.job->didFinish(JSThread::Ending::NeverStarted);
        retire(runner);
        ++m_numberOfRunnersReadyForDestruction;
    }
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
    if (vm.hasPendingTermination() || vm.executionForbidden())
        return false;
    Ref waiter = ThreadWaiter::createSync(vm);
    {
        Locker locker { m_lock };
        if (!m_numberOfRunningThreads)
            return true;
        m_waitersForAllThreads.append(waiter.copyRef());
    }
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
    waiter->sleep();
    return !scope.exception();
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
}

DEFINE_VISIT_AGGREGATE(ThreadScheduler);

} // namespace JSC
