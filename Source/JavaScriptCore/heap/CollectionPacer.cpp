/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "CollectionPacer.h"

#include "JSCellInlines.h"
#include "MarkedBlockInlines.h"
#include <wtf/CPUTime.h>
#include <wtf/HashFunctions.h>
#include <wtf/TZoneMallocInlines.h>

namespace JSC {

WTF_MAKE_TZONE_ALLOCATED_IMPL(CollectionPacer);

static constexpr double shareOfTimeForEden = 0.02;
// Marking what lives long is work done early, but it is lost if a full collection or the end of the program would have come first.
static constexpr double shareOfTimeForLongLivedCells = 0.05;
static constexpr double shareOfTimeForEarlyFull = 0.01;
static constexpr double survivalRateNotWorthCollecting = 0.75;

CollectionPacer::CollectionPacer(size_t minEdenSize)
    : m_minEdenSize(minEdenSize)
    , m_edenSize(minEdenSize)
{
}

void CollectionPacer::didFillBlock(MarkedBlock::Handle& block, size_t bytes)
{
    if (!bytes)
        return;

    uint32_t identity = block.cellSize();
    if (isJSCellKind(block.cellKind()))
        identity = identity << 16 ^ static_cast<JSCell*>(block.start())->structureID().bits();
    uint16_t kind = WTF::intHash(identity) % numberOfKinds;
    if (m_kindsThatSurvive.get(kind) && m_expectedSurvivors < m_maxExpectedSurvivors)
        m_expectedSurvivors += bytes;

    // Each kind is sampled by itself, at growing intervals: the survivors are often of a rare one.
    m_bytesInFilledBlocks += bytes;
    auto& [sampled, sinceSample] = m_bytesOfKinds[kind];
    sinceSample += bytes;
    if (sinceSample <= sampled / 8)
        return;
    if (m_samples.tryAppend(Sample { &block, m_bytesInFilledBlocks, sinceSample, static_cast<unsigned>(bytes), static_cast<uint16_t>(block.markCount()), kind }))
        sampled += std::exchange(sinceSample, 0);
}

auto CollectionPacer::takeSamples() -> SurvivingBytes
{
    SurvivingBytes survivors;
    if (m_samples.isEmpty())
        return survivors;

    std::array<float, numberOfKinds> votes { };
    size_t sampled = 0;
    for (const Sample& sample : m_samples) {
        double newlyMarked = static_cast<double>(sample.block->markCount()) - sample.markCount;
        double rate = std::clamp(newlyMarked * sample.block->cellSize() / sample.bytes, 0., 1.);
        sampled += sample.weight;
        survivors.all += rate * sample.weight;
        if (sample.position <= m_bytesInFilledBlocks / 2)
            survivors.ofFirstHalf += rate * sample.weight;
        votes[sample.kind] += (rate - survivalRateNotWorthCollecting) * sample.weight;
        m_kindsThatSurvive.set(sample.kind, votes[sample.kind] > 0);
    }
    // While nearly everything survives this keeps ahead of the limit of Heap. One burst of survivors does not get that far.
    m_maxExpectedSurvivors = survivors.all * 3 + m_maxExpectedSurvivors * (survivors.all / sampled);

    m_samples.shrink(0);
    m_bytesInFilledBlocks = 0;
    m_bytesOfKinds.fill({ });
    return survivors;
}

// Without the time in which the process was idle or preempted.
Seconds CollectionPacer::takeElapsedTime()
{
    MonotonicTime now = MonotonicTime::now();
    Seconds elapsed = now - std::exchange(m_wallTime, now);
#if OS(LINUX) || OS(DARWIN)
    // Elsewhere this clock may advance in ticks that are longer than a collection.
    if (std::optional<CPUTime> time = CPUTime::get()) {
        Seconds used = time->userTime + time->systemTime;
        if (Seconds difference = used - std::exchange(m_cpuTime, used); difference > 0_s)
            elapsed = std::min(elapsed, difference);
    }
#endif
    return std::max(elapsed, 1_us);
}

Seconds CollectionPacer::timeToMark(double cellBytes) const
{
    constexpr size_t fixedCostInBytes = MB;
    return m_lengthOfFull * (cellBytes / (m_cellBytesAfterFull + fixedCostInBytes));
}

double CollectionPacer::nextEdenSize(const Cycle& cycle, SurvivingBytes survivors, Seconds collecting)
{
    auto sizeFor = [&](Seconds cost) {
        return m_bytesAllocated * (cost / m_running) / shareOfTimeForEden;
    };
    double size = m_edenSize;
    double promoted = static_cast<double>(cycle.heapSize) - m_heapSize;
    double promotedCells = cycle.cellBytes - m_cellBytes;

    // What a larger eden would save. Cells that live long are marked once whatever its size, and come from all of the cycle.
    // Cells that were merely in use at the time come from its end, and it takes a full collection to get rid of them.
    constexpr double slownessOfScatteredSurvivors = 4;
    Seconds avoidable = collecting;
    if (m_promotedCellsDie || survivors.ofFirstHalf < promotedCells / 5) {
        avoidable += m_lengthOfFull * (promoted / m_heapSizeAfterFull);
        m_garbagePromotedSinceFull += promoted;
    } else
        avoidable -= std::min(timeToMark(promotedCells) * slownessOfScatteredSurvivors, m_running * shareOfTimeForLongLivedCells);

    // An avoidable cost that is seen twice in a row doubles eden. Any other lets it grow by a part of what the heap grows.
    double needed = std::min(sizeFor(avoidable), std::exchange(m_edenSizeForAvoidableCost, sizeFor(avoidable)));
    double gradual = std::clamp(sizeFor(std::max(collecting, avoidable)), size - m_bytesAllocated / 8, size + promotedCells / 8);
    double doubled = size + std::min<double>(size, m_bytesAllocated);

    // Every collection adds to the old garbage, so an eden that is smaller than that costs more memory than it saves.
    return std::max({ gradual, std::min(needed, doubled), m_garbagePromotedSinceFull });
}

bool CollectionPacer::fullCollectionIsWorthwhile() const
{
    if (m_heapSize <= m_heapSizeAfterFull + m_heapSizeAfterFull / 8)
        return false;
    Seconds cost = m_lengthOfFull + timeToMark(m_promotedCellsDie ? 0 : m_cellBytes - m_cellBytesAfterFull);
    return cost < m_runningSinceFull * shareOfTimeForEarlyFull;
}

void CollectionPacer::willCollect(size_t bytesAllocated)
{
    m_running = takeElapsedTime();
    m_runningSinceFull += m_running;
    m_bytesAllocated = bytesAllocated;
}

void CollectionPacer::didCollect(const Cycle& cycle)
{
    Seconds collecting = takeElapsedTime();
    // Less the time that the mutator put to use, going by what it allocated meanwhile.
    if (m_bytesAllocated)
        collecting -= std::min(m_running * (cycle.bytesAllocated - m_bytesAllocated) / m_bytesAllocated, collecting / 2);

    // If what was expected to survive has not, the memory for an eden of this size has been taken already.
    SurvivingBytes survivors = takeSamples();
    if (survivors.all < std::exchange(m_expectedSurvivors, 0) * survivalRateNotWorthCollecting)
        m_edenSize = std::max(m_edenSize, m_bytesAllocated);

    double edenSize = m_edenSize;
    bool markedWholeHeap = cycle.scope == CollectionScope::Full || !m_heapSize;
    if (markedWholeHeap) {
        if (m_cellBytes > m_cellBytesAfterFull)
            m_promotedCellsDie = cycle.cellBytes - survivors.all < (m_cellBytes + m_cellBytesAfterFull) / 2;
        m_cellBytesAfterFull = cycle.cellBytes;
        m_heapSizeAfterFull = cycle.heapSize;
        m_garbagePromotedSinceFull = 0;
        m_heapSizeForNextFull = 0;
        m_lengthOfFull = collecting;
        m_runningSinceFull = 0_s;
    } else
        edenSize = nextEdenSize(cycle, survivors, collecting);
    m_edenSize = std::min<double>(std::max<double>(edenSize, m_minEdenSize), cycle.maxHeapSize - cycle.heapSize);
    m_cellBytes = cycle.cellBytes;
    m_heapSize = cycle.heapSize;

    if (cycle.fullCollectionIsDue && !m_heapSizeForNextFull)
        m_heapSizeForNextFull = cycle.maxHeapSize;
    m_hasRoomBeforeFull = m_heapSize + m_edenSize + m_maxExpectedSurvivors < m_heapSizeForNextFull && !fullCollectionIsWorthwhile();
}

} // namespace JSC
