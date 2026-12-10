/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadScheduler.h"

#include "JSCInlines.h"
#include "JSPromise.h"
#include "JSThread.h"
#include <wtf/RunLoop.h>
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

void ThreadWaiter::wake()
{
    if (m_continuation) {
        m_vm.deferredWorkTimer->scheduleWorkSoonIfActive(m_ticket, [continuation = WTF::move(m_continuation)](DeferredWorkTimer::Ticket& ticket) {
            auto* promise = uncheckedDowncast<JSPromise>(ticket.target());
            continuation(promise->realm(), promise);
        });
        return;
    }
    VMGroupMember& member = *m_vm.groupMember();
    Locker locker { member.parkingLock };
    m_isWoken.store(true);
    member.parkingCondition.notifyOne();
}

auto ThreadWaiter::sleep(MonotonicTime deadline) -> Result
{
    VMGroupMember& member = *m_vm.groupMember();
    auto isInterrupted = [&] {
        return m_vm.traps().needHandling(VMTraps::NeedWatchdogCheck) || (m_vm.traps().needHandling(VMTraps::NeedTermination) && !m_vm.traps().isDeferringTermination());
    };
    for (;;) {
        {
            BlockingScope blocking;
            Locker locker { member.parkingLock };
            member.parkingCondition.waitUntil(member.parkingLock, deadline, [&] {
                return m_isWoken.load() || isInterrupted();
            });
        }
        if (m_isWoken.load())
            return Result::Woken;
        if (m_vm.hasExceptionsAfterHandlingTraps())
            return Result::Terminated;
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
    for (; woken < count && !m_waiters.isEmpty(); ++woken)
        m_waiters.takeFirst()->wake();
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
    bool shouldSweep { false };
    Condition hasWork;
};

ThreadScheduler::ThreadScheduler(VMGroup& group)
    : m_group(group)
    , m_client(makeUnique<Client>())
{
}

ThreadScheduler::~ThreadScheduler() = default;

bool ThreadScheduler::tryStart(VM& vm, JSThread* thread)
{
    if (!m_group.hasThreads())
        m_group.willStartFirstThread();
    m_client->willStartThread(vm, thread->realm());

    auto handOver = [&] {
        Locker locker { m_lock };
        if (isTerminating())
            return false;
        if (m_idleRunners.isEmpty()) {
            if (m_runners.size() >= Options::maxJSThreads())
                return false;
            auto runner = makeUnique<Runner>();
            auto entry = [this, runner = runner.get()] {
                m_client->runNativeThread([&] {
                    run(*runner);
                });
            };
            size_t stackSize = roundUpToMultipleOf<64 * KB>(Options::maxPerThreadStackUsage() + 1 * MB);
            runner->nativeThread = Thread::tryCreate("JS Thread"_s, WTF::move(entry), ThreadType::JavaScript, Thread::defaultQOS, Thread::defaultSchedulingPolicy, StackAllocationSpecification::RequestSize(stackSize));
            if (!runner->nativeThread)
                return false;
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

void ThreadScheduler::run(Runner& runner)
{
    AtomStringTable* ownAtomStringTable = Thread::currentSingleton().setCurrentAtomStringTable(m_group.rootVM().atomStringTable());
    RefPtr<VM> protectedVM = VM::createForThread(m_group);
    VM& vm = *protectedVM;
    {
        JSLockHolder apiLocker(vm);
        vm.ensureTerminationException();
        vm.forbidExecutionOnTermination();
        Locker locker { m_lock };
        JSGlobalObject* globalObject = runner.job->realm();
        {
            DropLockForScope dropLock(locker);
            vm.groupMember()->realmState = makeUnique<ThreadRealmState>(globalObject);
            m_client->didCreateVM(vm, globalObject);
        }
        runner.vm = &vm;
    }

    for (;;) {
        m_group.forgetStack(vm);
        bool hasJob;
        {
            Locker locker { m_lock };
            while (!runner.job && !runner.shouldSweep && m_teardown == Teardown::None)
                runner.hasWork.wait(m_lock);
            if (m_teardown != Teardown::None)
                break;
            runner.shouldSweep = false;
            hasJob = runner.job;
        }
        JSLockHolder apiLocker(vm);
        if (hasJob)
            runJob(runner, vm, runner.job);
        else if (!vm.heap.objectSpace().isMarking()) {
            DeferGCForAWhile deferGC(vm);
            vm.heap.sweepSynchronously();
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

NEVER_INLINE void ThreadScheduler::runJob(Runner& runner, VM& vm, JSThread* thread)
{
    VMGroupMember& member = *vm.groupMember();
    member.thread = thread;
    if (!isTerminating()) {
        m_client->runThread(vm, thread->realm(), [&] {
            thread->callFunction(vm);
        });
    }
    bool wasTerminated = isTerminating() || vm.hasPendingTermination() || vm.executionForbidden();
    if (wasTerminated) {
        vm.setExecutionForbidden();
        terminateThreads();
    }
    member.realmState->reset(thread->realm());
    vm.finalizeSynchronousJSExecution();

    // Idle before the joiners hear of it, so that a loop which starts and joins a thread uses one native thread.
    {
        Locker locker { m_lock };
        runner.job = nullptr;
        m_idleRunners.append(&runner);
    }
    thread->didFinish(wasTerminated);
    member.thread = nullptr;
    m_client->didFinishThread(vm);

    Locker locker { m_lock };
    if (!--m_numberOfRunningThreads) {
        m_waitersForAllThreads.wake();
        m_runnerDidChangeState.notifyAll();
    }
}

void ThreadScheduler::terminateThreads()
{
    Locker locker { m_lock };
    if (m_isTerminating.exchange(true))
        return;
    for (auto& runner : m_runners) {
        if (runner->vm && runner->job) {
            runner->vm->notifyNeedTermination();
            m_client->didRequestTermination(*runner->vm);
        }
    }
}

bool ThreadScheduler::waitUntilNoThreadRuns()
{
    Ref waiter = ThreadWaiter::createSync(m_group.rootVM());
    {
        Locker locker { m_lock };
        if (!m_numberOfRunningThreads)
            return true;
        m_waitersForAllThreads.append(waiter.copyRef());
    }
    return waiter->sleep() == ThreadWaiter::Result::Woken;
}

void ThreadScheduler::didFinishFullCollection()
{
    Locker locker { m_lock };
    for (Runner* runner : m_idleRunners) {
        runner->shouldSweep = true;
        runner->hasWork.notifyOne();
    }
}

void ThreadScheduler::shutDownThreads()
{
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
    {
        Locker locker { m_propertyWaitersLock };
        m_propertyWaiters.clear();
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
    Locker locker { m_propertyWaitersLock };
    m_propertyWaiters.add(key, ThreadWaiterQueue { }).iterator->value.append(WTF::move(waiter));
}

bool ThreadScheduler::removePropertyWaiter(const PropertyKey& key, ThreadWaiter& waiter)
{
    Locker locker { m_propertyWaitersLock };
    auto iterator = m_propertyWaiters.find(key);
    if (iterator == m_propertyWaiters.end() || !iterator->value.remove(waiter))
        return false;
    if (iterator->value.isEmpty())
        m_propertyWaiters.remove(iterator);
    return true;
}

unsigned ThreadScheduler::wakePropertyWaiters(const PropertyKey& key, unsigned count)
{
    Locker locker { m_propertyWaitersLock };
    auto iterator = m_propertyWaiters.find(key);
    if (iterator == m_propertyWaiters.end())
        return 0;
    unsigned woken = iterator->value.wake(count);
    if (iterator->value.isEmpty())
        m_propertyWaiters.remove(iterator);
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
