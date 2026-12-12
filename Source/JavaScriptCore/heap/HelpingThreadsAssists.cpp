/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "HelpingThreadsAssists.h"

#include "Collector.h"
#include "ConservativeRoots.h"
#include "HeapUtil.h"
#include "JSCInlines.h"
#include "MarkedBlockInlines.h"
#include "MutatorScheduler.h"
#include "StoredCellLog.h"
#include "VMGroup.h"
#include <wtf/NumberOfCores.h>
#include <wtf/TZoneMallocInlines.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

#if COMPILER(CLANG)
#pragma clang attribute push(__attribute__((minsize)), apply_to = function)
#endif

namespace JSC {

WTF_MAKE_TZONE_ALLOCATED_IMPL(HelpingThreads::Assists);

HelpingThreads::Assists::Assists(HelpingThreads& helpingThreads)
    : m_helpingThreads(helpingThreads)
    , m_collector(helpingThreads.m_collector)
{
}

void HelpingThreads::Assists::open()
{
    m_isOpen = true;
    for (auto& visitor : m_collector.m_slotVisitorsOfHelpingThreads) {
        visitor->setMutatorsAreStopped(false);
        m_availableVisitors.append(visitor.get());
    }
    m_round.store(m_helpingThreads.m_pauseLeavesRoots);
    m_numberOfAnswers.store(0);
    m_startOfRound = MonotonicTime::now();
    m_lengthOfLastRound = Seconds::infinity();
    m_timeOfThreads = 0_s;
    m_collectorThreadWaitsForRoots = false;
    m_endOfLastRound = std::nullopt;
    m_isReadyForPause.store(false);
    divideCores();
    m_collector.m_collectorSlotVisitor->donateAll();
}

void HelpingThreads::Assists::close()
{
    if (!std::exchange(m_isOpen, false))
        return;
    RELEASE_ASSERT(m_availableVisitors.size() == m_collector.m_slotVisitorsOfHelpingThreads.size());
    for (SlotVisitor* visitor : m_availableVisitors)
        visitor->setMutatorsAreStopped(true);
    m_availableVisitors.shrink(0);
}

void HelpingThreads::Assists::log() const
{
    dataLog("rounds=", m_round.load(), " assists=", m_timeOfThreads.milliseconds(), "ms ");
}

bool HelpingThreads::Assists::leavesFewCores(size_t numberOfAllocatingThreads)
{
    return 3 * numberOfAllocatingThreads > 2 * static_cast<size_t>(WTF::numberOfProcessorCores());
}

// Returns how many are left for threads of the collector.
size_t HelpingThreads::Assists::divideCores()
{
    size_t cores = WTF::numberOfProcessorCores();
    VMGroup& group = *m_collector.m_group;
    auto [running, blocked] = group.countThreadsThatAllocate();
    size_t allocating = std::min(running + blocked, cores);
    m_numberOfThreadsToAnswer.store(std::min(running, cores), std::memory_order_relaxed);
    size_t allowed = group.bytesAllowedPerCycle();
    bool markersAreBehind = group.bytesAllocatedThisCycle() > allowed + std::max<size_t>(allowed / 8, 16 * MB);
    m_threadsMark.store(leavesFewCores(allocating) || markersAreBehind, std::memory_order_relaxed);
    return cores - allocating;
}

// Only finds cells of this thread's heap, in blocks that it is not allocating from: which others are alive is only known in a pause.
static NEVER_INLINE SUPPRESS_ASAN SUPPRESS_TSAN void markOwnCellsIn(MarkedSpace& space, SlotVisitor& visitor, void* begin, void* end)
{
    TinyBloomFilter<uintptr_t> filter = space.blocks().filter();
    for (JSCell** word = static_cast<JSCell**>(begin); word < end; ++word) {
        if (isPoisonedForConservativeScan(word))
            continue;
        JSCell* cell = *word;
        MarkedBlock* block = MarkedBlock::blockFor(cell);
        if (!MarkedBlock::isAtomAligned(cell) || filter.ruleOut(std::bit_cast<uintptr_t>(block)) || !space.blocks().set().contains(block))
            continue;
        if (!block->isAtom(cell) || block->isMarked(space.markingVersion(), cell))
            continue;
        MarkedBlock::Handle& handle = block->handle();
        if (isJSCellKind(handle.cellKind()) && !handle.isFreeListed() && handle.isLive(cell))
            visitor.appendUnbarriered(cell);
    }
}

bool HelpingThreads::Assists::assist(VM& vm, size_t bytesAllocated)
{
    // Stores are slower while the collector marks, so the threads lose least if that is over soon.
    constexpr Seconds timePerMegabyte = 30_ms;
    constexpr double mostTimePerRunningTime = 3;
    constexpr Seconds shortestAssist = 400_us;
    constexpr Seconds longestAssist = 1_ms;

    // Compiled code leaves out the barriers of a new cell until its own thread comes to where it could stop for a pause,
    // and those of a cell with an owner's tag unless the collector is marking.
    RELEASE_ASSERT(&vm == VMGroup::currentVM() && vm.group()->isRunning(vm) && vm.group()->mayBeCollectedHere(vm));
    RELEASE_ASSERT(m_isOpen && vm.heap.mutatorShouldBeFenced());
    ASSERT(!AssertNoGC::isInEffectOnCurrentThread());

    auto& last = vm.groupMember()->lastAssist;
    MonotonicTime start = MonotonicTime::now();
    unsigned round = m_round.load(std::memory_order_relaxed);
    bool answers = round != last.round;

    Seconds owed;
    if (m_threadsMark.load(std::memory_order_relaxed))
        owed = answers ? longestAssist : std::min({ timePerMegabyte * (bytesAllocated - last.bytesAllocated) / MB, (start - last.end) * mostTimePerRunningTime, longestAssist });

    if (answers || (owed >= shortestAssist && mayHaveSharedWork())) {
        SlotVisitor* visitor = tryBecomeMarker();
        if (!visitor)
            return false;
        if (answers) {
            HeapUtil::mutatorMarkStack(vm.heap).transferTo(visitor->mutatorMarkStack());
            if (vm.hasCompiledCode())
                vm.heap.storedCellLog().visitAndResetOwn(*visitor);
            VMGroup::forEachStackOfCurrentThread([&](void* begin, void* end) {
                markOwnCellsIn(vm.heap.objectSpace(), *visitor, begin, end);
            });
            ++m_numberOfAnswers;
        }
        if (owed) {
            ActAsCollectorScope scope(m_collector, GCThreadType::Helper);
            mark(*visitor, start + owed, &vm);
        }
        stopBeingMarker(*visitor, owed ? MonotonicTime::now() - start : 0_s);
        ASSERT(m_isOpen && vm.heap.mutatorShouldBeFenced());
        last = { MonotonicTime::now(), bytesAllocated, round };
    }
    return !mayHaveSharedWork() && isReadyForPause() && tryBecomeConductor();
}

SUPPRESS_TSAN bool HelpingThreads::Assists::mayHaveSharedWork() const
{
    return m_collector.m_sharedCollectorMarkStack->size() || m_collector.m_sharedMutatorMarkStack->size() || m_collector.m_deferredRootRegions.size();
}

SlotVisitor* HelpingThreads::Assists::tryBecomeMarker()
{
    Locker locker { m_collector.m_markingMutex };
    if (m_availableVisitors.isEmpty())
        return nullptr;
    ++m_collector.m_numberOfActiveParallelMarkers;
    return m_availableVisitors.takeLast();
}

void HelpingThreads::Assists::stopBeingMarker(SlotVisitor& visitor, Seconds spent)
{
    visitor.donateAll();
    Locker locker { m_collector.m_markingMutex };
    m_availableVisitors.append(&visitor);
    m_timeOfThreads += spent;
    if (mayHaveSharedWork() && std::exchange(m_collectorThreadWaitsForRoots, false))
        wakeCollectorThread();
    if (!--m_collector.m_numberOfActiveParallelMarkers)
        m_collector.m_markingConditionVariable.notifyAll();
}

bool HelpingThreads::Assists::tryTakeWork(SlotVisitor& visitor)
{
    std::optional<DeferredRootRegion> region;
    {
        Locker locker { m_collector.m_markingMutex };
        visitor.collectorMarkStack().stealSomeCellsFrom(*m_collector.m_sharedCollectorMarkStack, 2);
        visitor.mutatorMarkStack().stealSomeCellsFrom(*m_collector.m_sharedMutatorMarkStack, 2);
        if (!visitor.isEmpty())
            return true;
        if (m_collector.m_deferredRootRegions.isEmpty())
            return false;
        region = m_collector.m_deferredRootRegions.takeLast();
    }
    region->visit(visitor, region->owner, region->beginOffset, region->endOffset);
    return true;
}

void HelpingThreads::Assists::mark(SlotVisitor& visitor, MonotonicTime deadline, const VM* vm)
{
    // Either would leave out the fence between making a cell black and reading it.
    RELEASE_ASSERT(!visitor.mutatorsAreStopped() && !m_collector.marksAlone(visitor));
    ParallelModeEnabler enabler(visitor);
    for (MonotonicTime now; (now = MonotonicTime::now()) < deadline && !(vm && VMGroup::isAskedToStop(*vm));) {
        if (visitor.isEmpty() && !tryTakeWork(visitor))
            return;
        visitor.drain(now + 50_us);
    }
}

// Whenever the markers run out of work, a round begins in which the threads hand over their roots, until
// that brings little or no less than the time before.
bool HelpingThreads::Assists::isReadyForPause()
{
    constexpr Seconds patience = 500_us;
    constexpr Seconds shortRound = 1_ms;
    constexpr Seconds longestWaitForBetterMoment = 2_ms;

    if (m_isReadyForPause.load())
        return true;
    Locker locker { m_collector.m_markingMutex };
    if (m_collector.m_numberOfActiveParallelMarkers || mayHaveSharedWork())
        return false;

    MonotonicTime now = MonotonicTime::now();
    unsigned allocating = m_numberOfThreadsToAnswer.load(std::memory_order_relaxed);
    if (!m_endOfLastRound) {
        bool isLast = !allocating;
        if (m_round.load()) {
            Seconds length = now - m_startOfRound;
            if (m_numberOfAnswers.load() < allocating && length < patience)
                return false;
            isLast |= length < shortRound || length > m_lengthOfLastRound * 0.75;
            m_lengthOfLastRound = length;
        }
        if (!isLast) {
            m_startOfRound = now;
            m_numberOfAnswers.store(0);
            ++m_round;
            return false;
        }
        m_endOfLastRound = now;
    }
    if (now < *m_endOfLastRound + longestWaitForBetterMoment && m_collector.m_group->someThreadMayBeSlowToStop())
        return false;
    m_isReadyForPause.store(true);
    return true;
}

bool HelpingThreads::Assists::tryBecomeConductor()
{
    Locker locker { *m_collector.m_threadLock };
    if (m_collector.m_stoppedThreadConducts || (m_collector.m_threadIsWorking && !m_collectorThreadStandsAside))
        return false;
    m_collector.m_stoppedThreadConducts = true;
    return true;
}

void HelpingThreads::Assists::wakeCollectorThread()
{
    MutexLocker locker(m_wakeMutex);
    m_shouldWake = true;
    m_wakeCondition.signal();
}

void HelpingThreads::Assists::pauseIsOverdue()
{
    if (!m_isOpen)
        return;
    wakeCollectorThread();
    Locker locker { m_collector.m_markingMutex };
    m_collector.m_markingConditionVariable.notifyAll();
}

// Lets a thread become the conductor. The timeout is only for threads that stop allocating, and may take a whole tick of the clock.
void HelpingThreads::Assists::standAside()
{
    {
        Locker locker { *m_collector.m_threadLock };
        m_collectorThreadStandsAside = true;
    }
    {
        MutexLocker locker(m_wakeMutex);
        if (!m_shouldWake)
            m_wakeCondition.timedWait(m_wakeMutex, WallTime::now() + 2_ms);
        m_shouldWake = false;
    }
    Locker locker { *m_collector.m_threadLock };
    m_collectorThreadStandsAside = false;
}

bool HelpingThreads::Assists::conduct(SlotVisitor& visitor)
{
    while (!m_isReadyForPause.load() && !m_collector.m_scheduler->shouldStop()) {
        size_t spare = divideCores();
        m_helpingThreads.limitMarkers(spare ? spare - 1 : 0);
        if (spare) {
            {
                Locker locker { m_collector.m_markingMutex };
                ++m_collector.m_numberOfActiveParallelMarkers;
            }
            mark(visitor, MonotonicTime::now() + 1_ms);
            visitor.donateAll();
            Locker locker { m_collector.m_markingMutex };
            --m_collector.m_numberOfActiveParallelMarkers;
            if (mayHaveSharedWork() || m_collector.m_scheduler->shouldStop())
                continue;
            if (m_collector.m_numberOfActiveParallelMarkers) {
                // Until one of them shares work, the last is done, or pauseIsOverdue().
                m_collector.m_markingConditionVariable.wait(m_collector.m_markingMutex);
                continue;
            }
            m_collectorThreadWaitsForRoots = true;
        }
        // Without a core of its own, this thread gives the others the first chance to conduct the pause.
        if (isReadyForPause() && spare)
            break;
        standAside();
        return false;
    }
    m_collector.m_pauseTriesToFinish = m_isReadyForPause.load();
    return true;
}

} // namespace JSC

#if COMPILER(CLANG)
#pragma clang attribute pop
#endif

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
