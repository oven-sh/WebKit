/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "HeapPacer.h"

#include "BlockDirectoryInlines.h"
#include "JSCInlines.h"
#include <wtf/CPUTime.h>
#include <wtf/TZoneMallocInlines.h>

namespace JSC {

WTF_MAKE_TZONE_ALLOCATED_IMPL(HeapPacer);

// Code, tables and stacks: what the process takes with an empty heap.
static constexpr size_t footprintBesideHeap = 16 * MB;
static constexpr size_t minRoomOfGeneration = 256 * KB;

HeapPacer::HeapPacer(double timeWeight)
    : m_timeWeight(timeWeight)
    , m_lastWallTime(MonotonicTime::now())
{
}

void HeapPacer::Rate::add(size_t moreBytes, Seconds moreTime)
{
    bytes = bytes / 2 + moreBytes;
    time = time / 2 + moreTime;
}

double HeapPacer::Rate::bytesPerSecond() const
{
    return bytes / std::max(time, 1_us).seconds();
}

size_t HeapPacer::roomFor(Seconds cost, double bytesPerSecond) const
{
    return clampTo<size_t>(std::sqrt(m_timeWeight * (m_sizeAfterFullCollection + footprintBesideHeap) * cost.seconds() * bytesPerSecond), minRoomOfGeneration);
}

Seconds HeapPacer::busyTime()
{
#if OS(WINDOWS)
    constexpr Seconds precisionOfCPUTime = 16_ms;
#else
    constexpr Seconds precisionOfCPUTime = 1_ms;
#endif
    MonotonicTime now = MonotonicTime::now();
    Seconds elapsed = now - std::exchange(m_lastWallTime, now);
    if (std::optional<CPUTime> usage = CPUTime::get()) {
        Seconds cpuTime = std::max(usage->userTime + usage->systemTime, m_lastCPUTime);
        elapsed = std::min(elapsed, cpuTime - std::exchange(m_lastCPUTime, cpuTime) + precisionOfCPUTime);
    }
    return m_busyTime += elapsed;
}

void HeapPacer::didCollect(const Collection& collection)
{
    Seconds now = busyTime();
    Seconds cost = now - m_startOfCollection;
    // A timer's collection of an eden that is almost empty says nothing about the next burst of work.
    bool edenWasFilled = collection.bytesAllocated >= m_edenSize / 2;
    // Concurrent collections can follow each other with no time between.
    Seconds timeOfMutator = std::max(m_startOfCollection - m_endOfLastCollection, cost / 4);
    if (edenWasFilled)
        m_allocation.add(collection.bytesAllocated, timeOfMutator);
    m_endOfLastCollection = now;

    if (collection.scope == CollectionScope::Full) {
        if (m_growth) {
            double dead = static_cast<double>(m_sizeAfterFullCollection + m_growth) - collection.sizeAfter;
            m_deadShareOfGrowth = (m_deadShareOfGrowth + std::clamp(dead / m_growth, 0.1, 1.0)) / 2;
        }
        m_fullMarking.add(collection.sizeAfter, cost);
        m_sizeAfterFullCollection = collection.sizeAfter;
        m_endOfLastFullCollection = now;
        m_growth = 0;
        m_wantsFullCollection = false;
    } else {
        if (edenWasFilled)
            m_edenCost = m_edenCost ? m_edenCost * 0.75 + cost * 0.25 : cost;
        m_growth = collection.sizeAfter - std::min(collection.sizeAfter, m_sizeAfterFullCollection);
        Seconds fullCost = m_fullMarking.bytes ? Seconds(m_sizeAfterFullCollection / m_fullMarking.bytesPerSecond()) : cost;
        // Only the dead share of the growth is memory that collecting sooner would save.
        size_t room = roomFor(fullCost / m_deadShareOfGrowth, m_growth / std::max(now - m_endOfLastFullCollection, 1_us).seconds());
        m_wantsFullCollection = m_growth > std::min(std::max(room, m_sizeAfterFullCollection / 32), collection.maxRoom / 2);
    }

    size_t roomLeft = std::max(collection.maxRoom - std::min(collection.maxRoom, m_growth), minRoomOfGeneration);
    m_edenSize = std::min(roomFor(m_edenCost ? m_edenCost : cost, m_allocation.bytesPerSecond()), roomLeft);
}

void HeapPacer::releaseUnneededMemory(MarkedSpace& space)
{
    if (space.isMarking())
        return;

    size_t blocksToKeep = m_edenSize / MarkedBlock::blockSize;
    for (BlockDirectory* directory = space.firstDirectory(); directory; directory = directory->nextDirectory()) {
        if (directory->destruction() != DoesNotNeedDestruction)
            directory->sweepAll();
    }
    // Only now: a destructor may read a dead Structure.
    for (BlockDirectory* directory = space.firstDirectory(); directory; directory = directory->nextDirectory())
        blocksToKeep -= directory->shrink(blocksToKeep);

    MonotonicTime start = MonotonicTime::now();
    if (start < m_nextPurge)
        return;
    WTF::releaseFastMallocFreeMemoryForIdleThread();
    // At a weight of 1, a fiftieth of the time.
    m_nextPurge = start + (MonotonicTime::now() - start) * 50 * m_timeWeight;
}

} // namespace JSC
