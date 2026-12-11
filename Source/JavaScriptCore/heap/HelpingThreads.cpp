/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "HelpingThreads.h"

#include "AddressSpaceBudget.h"
#include "Collector.h"
#include "HeapHelperPool.h"
#include "JSCInlines.h"
#include "MarkingConstraintSet.h"
#include "ThreadScheduler.h"
#include "VMGroup.h"
#include "VisitCounter.h"
#include <wtf/NumberOfCores.h>
#include <wtf/TZoneMallocInlines.h>

#if ENABLE(AOT)
#include "AOTHeapHooks.h"
#include "AOTRuntimeHooks.h"
#endif

namespace JSC {

WTF_MAKE_TZONE_ALLOCATED_IMPL(HelpingThreads);

static constinit thread_local const Collector* s_collectorActedAs;

ActAsCollectorScope::ActAsCollectorScope(Collector& collector, GCThreadType type)
    : m_previousCollector(std::exchange(s_collectorActedAs, &collector))
    , m_previousVM(VMGroup::exchangeCurrentVM(nullptr))
    , m_previousType(Thread::currentSingleton().gcThreadType())
    , m_isOnThreadOfVM(!m_previousCollector && m_previousVM && m_previousType == GCThreadType::None)
{
    Thread::registerGCThread(type);
    if (m_isOnThreadOfVM)
        m_previousVM->group()->scheduler().client().willActAsCollector();
}

ActAsCollectorScope::~ActAsCollectorScope()
{
    if (m_isOnThreadOfVM)
        m_previousVM->group()->scheduler().client().didActAsCollector();
    Thread::registerGCThread(m_previousType);
    VMGroup::exchangeCurrentVM(m_previousVM);
    s_collectorActedAs = m_previousCollector;
}

bool ActAsCollectorScope::isActiveFor(const Collector& collector)
{
    return s_collectorActedAs == &collector;
}

bool ActAsCollectorScope::isActive()
{
    return s_collectorActedAs;
}

bool HelpingThread::runTaskIfAny(VMGroupMember& member)
{
    if (!member.taskInPause.load(std::memory_order_relaxed))
        return false;
    const HelpingThread* thread = member.taskInPause.exchange(nullptr);
    if (!thread)
        return false;
    HelpingThreads& all = *thread->all;
    ActAsCollectorScope scope(all.m_collector, GCThreadType::Helper);
    (*all.m_task)(*thread->heap, *thread->visitor);
    --all.m_numberOfUnfinishedTasks;
    return true;
}

HelpingThreads::HelpingThreads(Collector& collector)
    : m_collector(collector)
{
}

void HelpingThreads::didStopThreads(bool beginsCollection)
{
    m_threads.shrink(0);
    m_otherHeaps.shrink(0);
    m_indices.clearAll();

    auto offersHelp = [](Heap* heap) {
        return heap->vm().groupMember()->offersHelpInPause.load(std::memory_order_relaxed);
    };
    auto& visitors = m_collector.m_slotVisitorsOfHelpingThreads;
    size_t limit = 0;
    if (std::ranges::any_of(m_collector.m_heaps, offersHelp))
        limit = beginsCollection ? WTF::numberOfProcessorCores() : visitors.size();

    for (Heap* heap : m_collector.m_heaps) {
        if (size() == limit || !(heap == m_heapOfConductor || offersHelp(heap))) {
            m_otherHeaps.append(heap);
            continue;
        }
        if (size() == visitors.size()) {
            visitors.append(makeUnique<SlotVisitor>(m_collector, "T"_s));
            visitors.last()->setMutatorsAreStopped(true);
        }
        VMGroupMember* member = heap->vm().groupMember();
        m_indices.set(member->index());
        m_threads.append({ this, member, heap, visitors[size()].get() });
    }
}

void HelpingThreads::run(const Task& task, const ScopedLambda<void()>& meanwhile)
{
    m_task = &task;
    m_numberOfUnfinishedTasks.store(size(), std::memory_order_relaxed);
    for (const HelpingThread& thread : m_threads)
        thread.member->taskInPause.store(&thread, std::memory_order_release);

    meanwhile();
    if (m_heapOfConductor)
        HelpingThread::runTaskIfAny(*m_heapOfConductor->vm().groupMember());

    constexpr unsigned spinsBeforeTakingBack = 48;
    constexpr unsigned spinsBeforeSleeping = 8192;
    for (unsigned spins = 0; m_numberOfUnfinishedTasks.load(); ++spins) {
        if (spins == spinsBeforeTakingBack) {
            for (const HelpingThread& thread : m_threads)
                HelpingThread::runTaskIfAny(*thread.member);
        } else if (spins < spinsBeforeSleeping)
            spinLoopPause(4);
        else
            Thread::yield();
    }
}

// In a long pause the threads go to sleep. Waking the markers only pays if the heaps are large.
bool HelpingThreads::needsMarkersForHeaps() const
{
    size_t bytes = m_collector.heap().sizeAfterLastCollection();
    if (!Collector::startsHelpersLazily() || bytes / 4 < Options::minBytesToMarkInBatches() || !Options::useParallelMarkingConstraintSolver())
        return false;
    // As in Collector::startHelpers().
#if ENABLE(AOT)
    if (AOT::RuntimeHooks::isInNoHelperThreadsScope())
        return false;
#endif
    if (hasAddressSpaceLimit() || m_collector.m_collectionsWithoutHelpers.load(std::memory_order_relaxed))
        return false;
    size_t awake = std::ranges::count_if(m_threads, [&](const HelpingThread& thread) {
        return thread.heap == m_heapOfConductor || thread.member->offersHelpInPause.load(std::memory_order_relaxed);
    });
    return m_collector.m_heaps.size() >= awake + 3;
}

// And on this thread. A marker that has not started when that returns is not waited for.
void HelpingThreads::runOnIdleMarkers(const ScopedLambda<void()>& function)
{
    auto runAsCollector = [&] {
        ActAsCollectorScope scope(m_collector, GCThreadType::Helper);
#if ENABLE(AOT)
        AOT::HeapHooks::willWorkOnThisThread(m_collector.heap().vm());
#endif
        function();
    };
    if (m_collector.hasStartedHelpers() && !m_collector.m_parallelMarkersShouldExit)
        m_collector.runFunctionInParallel([&](SlotVisitor&) { runAsCollector(); });
    else
        ParallelHelperClient { &heapHelperPool() }.runFunctionInParallel(runAsCollector);
}

void HelpingThreads::forEachHeapInParallel(const ScopedLambda<void(Heap&)>& step)
{
    if (needsMarkersForHeaps()) {
        std::atomic<size_t> next { 0 };
        auto takeHeaps = [&] {
            for (size_t index; (index = next++) < size() + m_otherHeaps.size();)
                step(index < size() ? *m_threads[index].heap : *m_otherHeaps[index - size()]);
        };
        run([&](Heap&, SlotVisitor&) {
            takeHeaps();
        }, [&] {
            runOnIdleMarkers(takeHeaps);
        });
        return;
    }

    run([&](Heap& heap, SlotVisitor&) {
        step(heap);
    }, [&] {
        for (Heap* heap : m_otherHeaps)
            step(*heap);
    });
}

bool HelpingThreads::executeConvergence(SlotVisitor& mainVisitor)
{
    // A chain of entries takes a round for each link, and the constraints can wait for its end.
    if (m_largeWeakMapsAreAdvancing && visitLargeWeakMaps(mainVisitor))
        return false;
    bool converged = executeConstraints(mainVisitor);
    m_largeWeakMapsAreAdvancing = visitLargeWeakMaps(mainVisitor);
    return converged && !m_largeWeakMapsAreAdvancing;
}

// Returns whether that has marked anything.
bool HelpingThreads::visitLargeWeakMaps(SlotVisitor& mainVisitor)
{
    if (!m_largeWeakMaps.prepareToVisit())
        return false;

    std::atomic<bool> didVisitSomething { false };
    auto visit = [&](SlotVisitor& visitor) {
        VisitCounter counter(visitor);
        m_largeWeakMaps.visit(visitor);
        if (counter.visitCount())
            didVisitSomething.store(true, std::memory_order_relaxed);
    };
    if (size()) {
        run([&](Heap&, SlotVisitor& visitor) {
            visit(visitor);
            ParallelModeEnabler enabler(visitor);
            visitor.drainWithoutDonating(MonotonicTime::now() + Seconds::fromMilliseconds(Options::minimumGCPauseMS()));
            visitor.donateAll();
        }, [&] {
            visit(mainVisitor);
        });
    } else if (Options::useParallelMarkingConstraintSolver())
        m_collector.runFunctionInParallel(visit);
    else
        visit(mainVisitor);
    return didVisitSomething.load();
}

bool HelpingThreads::executeConstraints(SlotVisitor& mainVisitor)
{
    m_collector.assertIsMarkerWithWorldStopped();
    m_collector.heap().objectSpace().prepareForConservativeScan();

    MarkingConstraintSet& constraints = *m_collector.m_constraintSet;
    if (!size())
        return constraints.executeConvergence(mainVisitor);

    // The more threads allocate, the less concurrent marking can keep up, so the pause goes on while most of them are marking.
    Seconds minimumPause = Seconds::fromMilliseconds(Options::minimumGCPauseMS());
    MonotonicTime endForFew = MonotonicTime::now() + minimumPause;
    MonotonicTime endForMost = m_collector.m_stopTime + minimumPause * std::min<size_t>(size(), 8);

    unsigned iteration = constraints.iteration();
    std::atomic<bool> didVisitSomething { false };
    bool converged = false;
    run([&](Heap& heap, SlotVisitor& visitor) {
        VisitCounter counter(visitor);
        constraints.executeConstraintsOfThread(heap, iteration, visitor);
        if (!counter.visitCount() && visitor.isEmpty())
            return;
        didVisitSomething.store(true, std::memory_order_relaxed);

        ParallelModeEnabler enabler(visitor);
        visitor.drainWithoutDonating(endForFew);
        while (!visitor.isEmpty() && 2 * m_numberOfUnfinishedTasks.load(std::memory_order_relaxed) > size() && MonotonicTime::now() < endForMost)
            visitor.drainWithoutDonating(MonotonicTime::now() + minimumPause);
        visitor.donateAll();
    }, [&] {
        converged = constraints.executeConvergenceExceptForThreads(mainVisitor, m_indices);
    });
    return converged && !didVisitSomething.load();
}

void HelpingThreads::drainInParallel(SlotVisitor& mainVisitor, MonotonicTime timeout)
{
    if (size()) {
        // A short stack is only shared once the helpers have been started, and can lead to any number of cells.
        mainVisitor.drainWithoutDonating(std::min(timeout, MonotonicTime::now() + 100_us));
        if (!mainVisitor.isEmpty()) {
            m_collector.startHelpers();
            // If none may be started, the stopped threads stand for them.
            m_collector.m_hasStartedHelpers.store(true);
        }
    }
    if (!size() || mainVisitor.didReachTermination()) {
        mainVisitor.drainInParallel(timeout);
        return;
    }

    std::atomic<bool> isDone { false };
    run([&](Heap&, SlotVisitor& visitor) {
        constexpr Seconds longestWaitForWork = 200_us;
        ParallelModeEnabler enabler(visitor);
        MonotonicTime lastWork = MonotonicTime::now();
        while (!isDone.load(std::memory_order_relaxed) && MonotonicTime::now() < std::min(timeout, lastWork + longestWaitForWork)) {
            if (visitor.tryDrainSomeFromShared(timeout))
                lastWork = MonotonicTime::now();
            else
                spinLoopPause(64);
        }
    }, [&] {
        mainVisitor.drainInParallel(timeout);
        isDone.store(true, std::memory_order_relaxed);
    });
}

} // namespace JSC
