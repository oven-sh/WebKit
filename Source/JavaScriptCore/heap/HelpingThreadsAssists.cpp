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

void HelpingThreads::Assists::didBeginCollection(CollectionScope scope)
{
    m_bytesAllocatedAtBeginning = m_collector.m_group->bytesAllocatedThisCycle();
    m_expectedWork = m_collector.m_group->bytesExpectedToBeMarked(scope);
    bool lastMarkedMostlyWhileIdle = m_idleTimeOfThreads > m_timeOfThreads;
    m_goal = m_collector.m_group->goalOfMarking(m_expectedWork, lastMarkedMostlyWhileIdle);
    m_pace.store(0_s);
    m_leastShare.store(1);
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
    m_lengthOfStalledRound = 0_s;
    m_timeOfThreads = 0_s;
    m_idleTimeOfThreads = 0_s;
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
    dataLogIf(m_collector.m_group->servesEvents(), "idle=", m_idleTimeOfThreads.milliseconds(), "ms ");
}

bool HelpingThreads::Assists::leavesFewCores(size_t numberOfAllocatingThreads)
{
    return 3 * numberOfAllocatingThreads > 2 * static_cast<size_t>(WTF::numberOfProcessorCores());
}

// Returns how many are left for threads of the collector.
size_t HelpingThreads::Assists::divideCores()
{
    size_t cores = WTF::numberOfProcessorCores();
    auto [running, blocked] = m_collector.m_group->countThreadsThatAllocate();
    size_t allocating = std::min(running + blocked, cores);
    // The next event will wake those that are blocked.
    m_numberOfThreadsToAnswer.store(m_collector.m_group->servesEvents() ? allocating : std::min(running, cores), std::memory_order_relaxed);
    m_coresAreTaken.store(leavesFewCores(allocating), std::memory_order_relaxed);
    // Threads that take jobs from an event loop do not mark while they wait for the next.
    return cores - (m_collector.m_group->servesEvents() ? std::min(running, cores) : allocating);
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

static constexpr Seconds mostTimePerMegabyte = 30_ms;

// The markers may be counting meanwhile. Not forEachSlotVisitor(), because a heap may be joining.
SUPPRESS_TSAN size_t HelpingThreads::Assists::bytesMarked()
{
    size_t result = m_collector.m_collectorSlotVisitor->bytesMarked();
    for (auto& visitor : m_collector.m_parallelSlotVisitors)
        result += visitor->bytesMarked();
    for (auto& visitor : m_collector.m_slotVisitorsOfHelpingThreads)
        result += visitor->bytesMarked();
    return result;
}

// The threads owe nothing while as much of the work is done as of the room is used. Otherwise they spread the rest of one over the rest of the other.
void HelpingThreads::Assists::updatePace()
{
    VMGroup& group = *m_collector.m_group;
    if (!group.servesEvents())
        return;
    double done = bytesMarked();
    double used = group.bytesAllocatedThisCycle() - m_bytesAllocatedAtBeginning;
    double room = std::max<double>(static_cast<double>(m_goal) - m_bytesAllocatedAtBeginning, used + 1);
    // What is allocated meanwhile and survives has to be marked too.
    double work = std::max(m_expectedWork + room * std::min(group.survivalRate(), 1.0), done * 1.125);

    Locker locker { m_collector.m_markingMutex };
    Seconds pace = m_timeOfSample / m_bytesOfSample * MB * (work - done) / (room - used);
    m_pace.store(done * room >= work * used ? 0_s : std::min(pace, mostTimePerMegabyte), std::memory_order_relaxed);
}

Seconds HelpingThreads::Assists::timeOwed(size_t bytesAllocated, Seconds sinceLastAssist, bool answers) const
{
    constexpr Seconds longestAssist = 1_ms;
    VMGroup& group = *m_collector.m_group;
    double megabytes = static_cast<double>(bytesAllocated) / MB;
    Seconds most = std::min(mostTimePerMegabyte * megabytes, longestAssist);
    if (group.bytesAllocatedThisCycle() > m_goal)
        return answers ? longestAssist : most;

    bool coresAreTaken = m_coresAreTaken.load(std::memory_order_relaxed);
    if (group.servesEvents()) {
        unsigned share = m_leastShare.load(std::memory_order_relaxed);
        Seconds least = share > 1 || coresAreTaken ? sinceLastAssist * share / 8 : 0_s;
        return std::min(most, std::max(m_pace.load(std::memory_order_relaxed) * megabytes, least));
    }

    // Stores are slower while the collector marks, so threads that only compute lose least if that is over soon.
    if (!coresAreTaken)
        return 0_s;
    return answers ? longestAssist : std::min(most, sinceLastAssist * 3);
}

bool HelpingThreads::Assists::assist(VM& vm, size_t bytesAllocated, IsIdle isIdle)
{
    constexpr Seconds shortestAssist = 400_us;
    constexpr Seconds timeBetweenLooksForEvents = 100_us;

    // Compiled code leaves out the barriers of a new cell until its own thread comes to where it could stop for a pause,
    // and those of a cell with an owner's tag unless the collector is marking.
    RELEASE_ASSERT(&vm == VMGroup::currentVM() && vm.group()->isRunning(vm) && vm.group()->mayBeCollectedHere(vm));
    RELEASE_ASSERT(m_isOpen && vm.heap.mutatorShouldBeFenced());
    ASSERT(!AssertNoGC::isInEffectOnCurrentThread());

    auto& last = vm.groupMember()->lastAssist;
    MonotonicTime start = MonotonicTime::now();
    unsigned round = m_round.load(std::memory_order_relaxed);
    bool answers = round != last.round;

    Seconds owed = timeOwed(bytesAllocated - last.bytesAllocated, start - last.end, answers);
    if (isIdle == IsIdle::Yes && (owed || m_coresAreTaken.load(std::memory_order_relaxed)))
        owed = std::max(owed, timeBetweenLooksForEvents);
    else if (owed < shortestAssist)
        owed = 0_s;
    if (!answers && !(owed && mayHaveSharedWork()))
        return false;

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
    size_t markedBefore = visitor->bytesMarked();
    if (owed) {
        ActAsCollectorScope scope(m_collector, GCThreadType::Helper);
        mark(*visitor, start + owed, &vm);
    }
    stopBeingMarker(*visitor, owed ? MonotonicTime::now() - start : 0_s, visitor->bytesMarked() - markedBefore, isIdle);
    ASSERT(m_isOpen && vm.heap.mutatorShouldBeFenced());
    last = { MonotonicTime::now(), bytesAllocated, round };
    return true;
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

void HelpingThreads::Assists::stopBeingMarker(SlotVisitor& visitor, Seconds spent, size_t bytesMarked, IsIdle isIdle)
{
    visitor.donateAll();
    Locker locker { m_collector.m_markingMutex };
    m_availableVisitors.append(&visitor);
    (isIdle == IsIdle::Yes ? m_idleTimeOfThreads : m_timeOfThreads) += spent;
    constexpr double decay = 0.999;
    m_timeOfSample = m_timeOfSample * decay + spent;
    m_bytesOfSample = m_bytesOfSample * decay + bytesMarked + 1;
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
            bool hasStalled = length > m_lengthOfLastRound * 0.75;
            if (hasStalled && m_collector.m_group->servesEvents()) {
                // New cells get fewer if the threads mark more. What is visited again takes the same time whatever they do.
                constexpr unsigned largestShare = 32;
                unsigned share = m_leastShare.load();
                hasStalled = bytesMarked() - m_bytesMarkedBeforeRound < 4 * MB || share == largestShare;
                if (hasStalled)
                    m_lengthOfStalledRound = length;
                else
                    m_leastShare.store(2 * share);
            }
            isLast |= length < shortRound || hasStalled;
            m_lengthOfLastRound = length;
        }
        if (!isLast) {
            m_startOfRound = now;
            m_bytesMarkedBeforeRound = bytesMarked();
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
    if (mayHaveSharedWork() || !isReadyForPause())
        return false;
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
        updatePace();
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
