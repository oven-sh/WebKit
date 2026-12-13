/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "HelpingThreads.h"

#include "AOTHeapHooks.h"
#include "Collector.h"
#include "HeapUtil.h"
#include "HelpingThreadsAssists.h"
#include "JSCInlines.h"
#include "MarkingConstraintSet.h"
#include "ThreadScheduler.h"
#include "VMGroup.h"
#include "VisitCounter.h"
#include <wtf/NumberOfCores.h>
#include <wtf/TZoneMallocInlines.h>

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
    , m_assists(makeUnique<Assists>(*this))
{
}

HelpingThreads::~HelpingThreads() = default;

void HelpingThreads::didStopThreads(bool beginsCollection)
{
    m_threads.shrink(0);
    m_otherHeaps.shrink(0);
    m_indices.clearAll();
    m_marksAlone = false;
    m_pauseIsOnlyForRoots = false;
    m_pauseLeavesRoots = false;
    m_pauseFollowsAssists = m_assists->isOpen();
    m_assists->close();

    auto offersHelp = [](Heap* heap) {
        return heap->vm().groupMember()->offersHelpInPause.load(std::memory_order_relaxed);
    };
    auto& visitors = m_collector.m_slotVisitorsOfHelpingThreads;
    size_t cores = WTF::numberOfProcessorCores();
    bool anyOffersHelp = std::ranges::any_of(m_collector.m_heaps, offersHelp);
    // Event loops have native threads beyond one for each core, and a thread that finds no visitor allocates without marking.
    size_t numberOfVisitors = std::min(m_collector.m_group->servesEvents() ? 3 * cores : cores, m_collector.m_heaps.size());
    while (beginsCollection && (anyOffersHelp || m_collector.m_group->hasThreads()) && visitors.size() < numberOfVisitors) {
        visitors.append(makeUnique<SlotVisitor>(m_collector, "T"_s));
        visitors.last()->setMutatorsAreStopped(true);
    }
    size_t limit = anyOffersHelp ? std::min(visitors.size(), cores) : 0;

    for (Heap* heap : m_collector.m_heaps) {
        if (size() == limit || !(heap == m_heapOfConductor || offersHelp(heap))) {
            m_otherHeaps.append(heap);
            continue;
        }
        VMGroupMember* member = heap->vm().groupMember();
        m_indices.set(member->index());
        m_threads.append({ this, member, heap, visitors[size()].get() });
    }

    if (!m_pauseFollowsAssists)
        return;
    m_collector.m_constraintSet->executeRootsNext();
    size_t spareCores = cores - std::min(size() + !m_heapOfConductor, cores);
    m_marksAlone = size() && m_collector.m_pauseTriesToFinish;
    // Starting one helper wakes them all.
    if (!m_marksAlone || !m_holdsHelpersBack || spareCores > 1)
        limitMarkers(m_marksAlone ? spareCores : noLimit);
}

void HelpingThreads::markAlone()
{
    m_marksAlone = true;
    limitMarkers(0);
    m_collector.m_earliestEndOfPause = std::max(m_collector.m_earliestEndOfPause, latestEndOfPause());
}

bool HelpingThreads::canAssist() const
{
    return m_collector.m_group->hasThreads() && !m_collector.m_group->isBusyServer() && Options::useConcurrentGC() && Options::numberOfGCMarkers() > 1
        && !m_collector.m_slotVisitorsOfHelpingThreads.isEmpty() && !m_collector.m_collectorSlotVisitor->isAnalyzingHeap();
}

void HelpingThreads::leaveMarkingForLater()
{
    m_pauseIsOnlyForRoots = true;
    limitMarkers(0);
}

void HelpingThreads::findFirstRoots(SlotVisitor& visitor)
{
    // Nearly all young cells are reached from what the threads that made them will hand over.
    m_pauseLeavesRoots = visitor.collectionScope() == CollectionScope::Eden && !m_collector.m_currentRequest.scope;
    if (m_pauseLeavesRoots) {
        for (Heap* heap : m_otherHeaps)
            HeapUtil::mutatorMarkStack(*heap).transferTo(visitor.mutatorMarkStack());
        return;
    }
    executeConvergence(visitor);
    // The roots of compiled code are only visited once their realm is marked.
    if (visitor.collectionScope() == CollectionScope::Full)
        executeConvergence(visitor);
}

void HelpingThreads::willMarkConcurrently()
{
    m_marksAlone = false;
    if (!canAssist())
        return limitMarkers(noLimit);
    // The collector thread starts them, once the threads have their cores back.
    if (!m_collector.hasStartedHelpers())
        limitMarkers(0);
    m_assists->open();
}

// About what one more pause would take.
Seconds HelpingThreads::leastTimeToFinish() const
{
    return m_pauseFollowsAssists ? Seconds::fromMilliseconds(6 * Options::minimumGCPauseMS()) + m_assists->lengthOfStalledRound() * 2 : 0_s;
}

void HelpingThreads::limitMarkers(size_t limit)
{
    Locker locker { m_collector.m_markingMutex };
    if (limit > std::exchange(m_limitOfMarkers, limit))
        m_markerMayBeAllowed.notifyAll();
    if (!limit)
        m_holdsHelpersBack |= !m_collector.m_hasStartedHelpers.exchange(true);
    else if (std::exchange(m_holdsHelpersBack, false)) {
        m_collector.m_hasStartedHelpers.store(false);
        m_collector.startHelpers();
        m_collector.m_hasStartedHelpers.store(true);
    }
}

void HelpingThreads::waitUntilMarkerIsAllowed(const AbstractLocker&)
{
    assertIsHeld(m_collector.m_markingMutex);
    --m_numberOfMarkers;
    while (m_numberOfMarkers >= m_limitOfMarkers)
        m_markerMayBeAllowed.wait(m_collector.m_markingMutex);
    ++m_numberOfMarkers;
}

void HelpingThreads::didEndMarking(const AbstractLocker&)
{
    RELEASE_ASSERT(!m_assists->isOpen());
    m_holdsHelpersBack = false;
    m_limitOfMarkers = noLimit;
    m_markerMayBeAllowed.notifyAll();
}

MonotonicTime HelpingThreads::latestEndOfPause() const
{
    Seconds minimum = Seconds::fromMilliseconds(Options::minimumGCPauseMS());
    Seconds length = minimum * std::min<size_t>(size(), 8);
    // Markers would wait for cores while the threads allocate another eden, and the last pause would be about this long anyway.
    constexpr Seconds longestPauseWhenCoresAreTaken = 4_ms;
    if (m_marksAlone && 2 * size() > static_cast<size_t>(WTF::numberOfProcessorCores()))
        length = std::max(length, std::min(minimum * 16, longestPauseWhenCoresAreTaken));
    return m_collector.m_stopTime + length;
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

void HelpingThreads::forEachHeapInParallel(const ScopedLambda<void(Heap&)>& step)
{
    run([&](Heap& heap, SlotVisitor&) {
        step(heap);
    }, [&] {
        for (Heap* heap : m_otherHeaps)
            step(*heap);
    });
}

void HelpingThreads::pruneCachesOfOtherHeaps()
{
#if ENABLE(AOT)
    if (m_otherHeaps.size() < 2 || !m_pauseFollowsAssists || m_holdsHelpersBack || !Options::runsCompiledImage())
        return;
    std::atomic<size_t> next { 0 };
    m_collector.runFunctionInParallel([&](SlotVisitor& visitor) {
        for (size_t index; (index = next++) < m_otherHeaps.size();) {
            if (VM& vm = m_otherHeaps[index]->vm(); vm.hasCompiledCode())
                AOT::HeapHooks::zeroCachesBeforeFinalize(vm, visitor.collectionScope());
        }
    });
#endif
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
    Seconds slice = m_marksAlone ? 50_us : Seconds::fromMilliseconds(Options::minimumGCPauseMS());
    MonotonicTime endForFew = MonotonicTime::now() + slice;
    MonotonicTime endForMost = latestEndOfPause();

    unsigned iteration = constraints.iteration();
    std::atomic<bool> didVisitSomething { false };
    bool converged = false;
    auto executeTheRest = [&] {
        converged = constraints.executeConvergenceExceptForThreads(mainVisitor, m_indices);
    };
    bool rootHelps = m_indices.get(0);
    run([&](Heap& heap, SlotVisitor& visitor) {
        if (!heap.vm().isThreadVM())
            return executeTheRest();
        VisitCounter counter(visitor);
        constraints.executeConstraintsOfThread(heap, iteration, visitor);
        if (!counter.visitCount() && visitor.isEmpty())
            return;
        didVisitSomething.store(true, std::memory_order_relaxed);

        if (m_pauseIsOnlyForRoots)
            return visitor.donateAll();
        ParallelModeEnabler enabler(visitor);
        visitor.drainWithoutDonating(endForFew);
        while (!visitor.isEmpty() && 2 * m_numberOfUnfinishedTasks.load(std::memory_order_relaxed) > size() && MonotonicTime::now() < endForMost)
            visitor.drainWithoutDonating(MonotonicTime::now() + slice);
        visitor.donateAll();
    }, [&] {
        if (!rootHelps)
            executeTheRest();
    });
    return converged && !didVisitSomething.load();
}

void HelpingThreads::drainInParallel(SlotVisitor& mainVisitor, MonotonicTime timeout)
{
    if (size()) {
        // A short stack is only shared once the helpers have been started, and can lead to any number of cells.
        mainVisitor.drainWithoutDonating(std::min(timeout, MonotonicTime::now() + (m_marksAlone ? 10_us : 100_us)));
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

    auto othersMayBeMarking = [&] {
        if (!m_collector.m_markingMutex.tryLock())
            return true;
        Locker locker { AdoptLock, m_collector.m_markingMutex };
        return !!m_collector.m_numberOfActiveParallelMarkers;
    };
    std::atomic<bool> isDone { false };
    run([&](Heap&, SlotVisitor& visitor) {
        Seconds longestWaitForWork = m_marksAlone ? 1_ms : 200_us;
        ParallelModeEnabler enabler(visitor);
        MonotonicTime lastWork = MonotonicTime::now();
        while (!isDone.load(std::memory_order_relaxed) && MonotonicTime::now() < std::min(timeout, lastWork + longestWaitForWork)) {
            if (visitor.tryDrainSomeFromShared(timeout))
                lastWork = MonotonicTime::now();
            else
                spinLoopPause(64);
        }
    }, [&] {
        if (m_marksAlone) {
            mainVisitor.donateAndDrain(timeout);
            while (mainVisitor.isEmpty() && MonotonicTime::now() < timeout) {
                if (mainVisitor.tryDrainSomeFromShared(timeout))
                    continue;
                if (!othersMayBeMarking())
                    break;
                spinLoopPause(64);
            }
        }
        mainVisitor.drainInParallel(timeout);
        isDone.store(true, std::memory_order_relaxed);
    });
}

} // namespace JSC
