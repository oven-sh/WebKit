/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "FootprintController.h"

#include "BlockDirectoryInlines.h"
#include "CompressedBlocks.h"
#include "DeferGCInlines.h"
#include "JSCInlines.h"
#include "MarkedBlockInlines.h"
#include "MarkedSpaceInlines.h"
#include "ResidentPages.h"
#include "SubspaceInlines.h"
#include <wtf/CPUTime.h>
#include <wtf/MainThread.h>

#if USE(MIMALLOC)
#include <bmalloc/bmalloc.h>
#endif

namespace JSC {

static constexpr Seconds timeSlice = 5_ms;

static void purgeMalloc()
{
#if USE(MIMALLOC)
    bmalloc::api::scavengeThisThreadOnIdle();
#endif
    WTF::releaseFastMallocFreeMemory();
}

FootprintController::FootprintController(Heap& heap)
    : JSRunLoopTimer(heap.vm())
    , m_heap(heap)
    , m_price(std::max(0.001, heap.m_heapType == HeapType::Small ? Options::footprintPriceOfSmallHeap() : Options::footprintPrice()))
    , m_mayHibernate(heap.m_heapType == HeapType::Small && Options::heapHibernationDelay() > 0 && isMainThread())
    , m_unmapsExecutable(heap.m_heapType == HeapType::Small && Options::unmapUnusedExecutablePages() && isMainThread())
{
    if (m_unmapsExecutable)
        ResidentPages::unmapCleanFilePages();
}

void FootprintController::didStopWorld()
{
    m_stopTime = MonotonicTime::now();
}

void FootprintController::willResumeWorld()
{
    if (auto stopTime = std::exchange(m_stopTime, std::nullopt))
        m_pauseOfThisCollection += MonotonicTime::now() - *stopTime;
}

auto FootprintController::didCollect(CollectionScope scope, size_t heapSize, size_t proportionalGrowth) -> Limits
{
    // Marking is mostly concurrent, so a short pause does not tell what it costs.
    constexpr Seconds markingCostPerByte = 0.7_ns;
    // After the pause, the program fills the caches that the collection cleared.
    constexpr double edenCostPerPause = 1.5;
    constexpr double footprintBesideHeap = 12 * MB;
    constexpr double minEdenSize = 512 * KB;
    constexpr double minGrowth = 256 * KB;

    willResumeWorld();
    Seconds pause = std::exchange(m_pauseOfThisCollection, 0_s);
    MonotonicTime now = MonotonicTime::now();
    Seconds mutatorTime = std::max(now - std::exchange(m_lastCollectionTime, now) - pause, 10_us);
    m_allocationRate += (m_heap.totalBytesAllocatedThisCycle() / mutatorTime.seconds() - m_allocationRate) / 4;

    if (scope == CollectionScope::Full) {
        m_bytesPromotedEarlier = (m_bytesPromotedEarlier + std::max(heapSize, m_heap.m_sizeAfterLastCollect) - m_sizeAfterLastFullCollection) / 2;
        m_timeOfEarlierPromotion = (m_timeOfEarlierPromotion + std::min(now - std::exchange(m_lastFullCollectionTime, now), 10_s)) / 2;
        m_sizeAfterLastFullCollection = heapSize;
        m_pauseOfLastFullCollection = pause;
        m_sizeAtRest = std::nullopt;
    }

    double footprint = footprintBesideHeap + m_sizeAfterLastFullCollection;
    auto bestSize = [&](Seconds cost, double rate, double minimum) {
        return std::max(minimum, std::min<double>(proportionalGrowth, std::sqrt(cost.seconds() * rate * footprint / m_price)));
    };

    double promoted = std::max(heapSize, m_sizeAfterLastFullCollection) - m_sizeAfterLastFullCollection;
    double promotionRate = (m_bytesPromotedEarlier + promoted) / std::max(m_timeOfEarlierPromotion + (now - m_lastFullCollectionTime), 10_us).seconds();
    Seconds fullCost = std::max(m_pauseOfLastFullCollection / 2, 1_ms + markingCostPerByte * std::min(m_heap.m_oldGenerationCellBytes, m_sizeAfterLastFullCollection));
    double growth = bestSize(fullCost, promotionRate, minGrowth + m_sizeAfterLastFullCollection / 16);

    // Where most of eden survives, the pause is for marking it, which a larger eden would not save.
    double deathRate = std::clamp(1 - (static_cast<double>(heapSize) - m_heap.m_sizeAfterLastCollect) / (m_heap.totalBytesAllocatedThisCycle() + 1), 0.2, 1.0);
    if (scope == CollectionScope::Eden && !m_heap.m_didSkipMarkingInLastCollection)
        m_edenCost += (pause * edenCostPerPause * deathRate - m_edenCost) / 4;
    double edenSize = bestSize(m_edenCost, m_allocationRate, minEdenSize + m_sizeAfterLastFullCollection / 32);

    dataLogIf(Options::logGC(), "eden=", static_cast<size_t>(edenSize / KB), "kb growth=", static_cast<size_t>(promoted / KB), "/", static_cast<size_t>(growth / KB), "kb ");

    // The program stops once it has used up its headroom. That is a way to save memory only while marking is short.
    Seconds timeToRunWhileMarking = std::max(m_heap.lastFullGCLength() - 2 * timeSlice, 0_s);
    m_headroomOfFullCollection = std::min(m_allocationRate * timeToRunWhileMarking.seconds(), proportionalGrowth / std::max(2.0, 10 * m_price));

    // Eden borrows half of the room that the old generation has not grown into yet.
    double room = std::max(growth - promoted, 0.0);
    return { static_cast<size_t>(std::max(edenSize, std::min<double>(edenSize + room / 2, proportionalGrowth))), room < growth / 10 };
}

// A block that is still unswept was not needed in a whole cycle. IncrementalSweeper only gets to it if the program returns to the run loop.
void FootprintController::didUseUpEden()
{
    constexpr Seconds faultCostPerByte = 0.5_ns;
    constexpr double shareOfTimePerPrice = 0.01;

    // Pages that are given back below the last peak are likely to be faulted in again, so that is rationed.
    MonotonicTime before = MonotonicTime::now();
    size_t sizeBefore = ResidentPages::anonymousSize();
    bool trims = before >= m_nextTrimTime || sizeBefore > m_sizeBeforeLastTrim + m_sizeBeforeLastTrim / 16;

    DeferGCForAWhile deferGC(m_heap.vm());
    MarkedSpace& space = m_heap.objectSpace();
    bool isOutOfTime = false;
    for (BlockDirectory* directory = space.firstDirectory(); directory && !isOutOfTime; directory = directory->nextDirectory()) {
        // A block with destructors cannot wait: it keeps what its dead cells own, and no other size of cell can have it.
        if (!trims && directory->destruction() == DoesNotNeedDestruction)
            continue;
        for (unsigned cursor = 0; !isOutOfTime; ++cursor) {
            MarkedBlock::Handle* block = directory->findBlockToSweep(cursor);
            if (!block)
                break;
            block->sweep(nullptr);
            if (block->isEmpty() && (trims || directory->destruction() == NeedsDestruction))
                space.freeBlock(block);
            else
                directory->didFinishUsingBlock(block);
            isOutOfTime = MonotonicTime::now() - before > timeSlice;
        }
    }
    if (!trims)
        return;

    if (!isOutOfTime)
        space.shrink();
    purgeMalloc();
    size_t released = sizeBefore - std::min(sizeBefore, ResidentPages::anonymousSize());
    MonotonicTime after = MonotonicTime::now();
    m_sizeBeforeLastTrim = sizeBefore;
    m_nextTrimTime = after + (after - before + faultCostPerByte * released) / (shareOfTimePerPrice * m_price);
}

void FootprintController::didRunEpilogue()
{
    if (m_heap.isShuttingDown())
        return;
    if (m_compressedBlocks)
        m_compressedBlocks->releaseRestoredBlocks();
    if (m_mayHibernate && !m_isWatching)
        watchForQuiet();

    // A program changes the code it runs less often the older it gets.
    if (MonotonicTime now = MonotonicTime::now(); m_unmapsExecutable && now >= m_nextUnmapTime) {
        ResidentPages::unmapCleanFilePages();
        m_nextUnmapTime = now + 50_ms + (now - m_creationTime) / 2;
    }

    if (Options::compressHeapAfterEveryCollection() && isMainThread() && !m_heap.collectionScope()) [[unlikely]] {
        m_heap.sweepSynchronously();
        listBlocksToCompress();
        compressBlocksUntil(MonotonicTime::infinity());
    }
}

void FootprintController::willFreeBlock(MarkedBlock& block)
{
    if (m_compressedBlocks)
        m_compressedBlocks->ensureRestored(&block);
}

size_t FootprintController::markCount(MarkedBlock& block)
{
    auto count = m_compressedBlocks ? m_compressedBlocks->markCount(&block, m_heap.objectSpace().markingVersion()) : std::nullopt;
    return count ? *count : block.markCount();
}

bool FootprintController::shouldPutOffFullCollection()
{
    // Not for ever: finalizers of old objects wait for it.
    if (!m_compressedBlocks || MonotonicTime::now() - m_lastFullCollectionTime > 5_min)
        return false;
    m_compressedBlocks->releaseRestoredBlocks();
    return m_compressedBlocks->uncompressedSize() > m_heap.capacity() / 2;
}

void FootprintController::watchForQuiet()
{
    m_isWatching = true;
    m_watchStartTime = MonotonicTime::now();
    m_cpuTimeAtWatchStart = CPUTime::forCurrentThread();
    m_bytesAllocatedAtWatchStart = m_heap.totalBytesAllocated();
    setTimeUntilFire(std::max(Seconds(Options::heapHibernationDelay()), m_costOfLastHibernation * 10));
}

// No more than the timers of a program that waits for its user do.
bool FootprintController::hasBeenQuiet() const
{
    constexpr double bytesPerSecond = 256 * KB;
    constexpr double shareOfTime = 0.1;

    Seconds elapsed = std::max(MonotonicTime::now() - m_watchStartTime, 1_s);
    return m_heap.totalBytesAllocated() - m_bytesAllocatedAtWatchStart <= bytesPerSecond * elapsed.seconds()
        && CPUTime::forCurrentThread() - m_cpuTimeAtWatchStart <= elapsed * shareOfTime;
}

void FootprintController::doWork(VM&)
{
    if (!hasBeenQuiet() || m_heap.isDeferred()) {
        m_blocksToCompress.clear();
        watchForQuiet();
        return;
    }

    Seconds cpuTimeBefore = CPUTime::forCurrentThread();
    if (m_blocksToCompress.isEmpty()) {
        if (m_sizeAtRest && ResidentPages::anonymousSize() <= *m_sizeAtRest + *m_sizeAtRest / 8 + 2 * MB) {
            m_isWatching = false;
            return;
        }
        m_sizeAtRest = std::nullopt;
        m_costOfLastHibernation = 0_s;
        m_heap.collectNow(Sync, shouldPutOffFullCollection() ? CollectionScope::Eden : CollectionScope::Full);
        bool everyCollectionIsFull = !Options::useGenerationalGC() || VM::isInMiniMode() || m_heap.overCriticalMemoryThreshold();
        if (!everyCollectionIsFull)
            listBlocksToCompress();
    }

    m_heap.waitForAllCollections();
    compressBlocksUntil(MonotonicTime::now() + timeSlice);
    Seconds cost = CPUTime::forCurrentThread() - cpuTimeBefore;
    m_costOfLastHibernation += cost;
    m_cpuTimeAtWatchStart += cost;
    if (!m_blocksToCompress.isEmpty()) {
        setTimeUntilFire(1_ms);
        return;
    }

    m_blocksToCompress.shrinkToFit();
    purgeMalloc();
    if (m_unmapsExecutable)
        ResidentPages::unmapCleanFilePages();
    m_sizeAtRest = ResidentPages::anonymousSize();
    m_isWatching = false;
    dataLogLnIf(Options::logGC(), "[GC<", RawPointer(&m_heap), ">: hibernating, ", pointerDump(m_compressedBlocks), ", ", m_costOfLastHibernation.milliseconds(), "ms]");
}

void FootprintController::listBlocksToCompress()
{
    // Compiler threads take the locks in cells.
    if (!m_compressedBlocks && Options::useHeapCompression() && !Options::useJIT())
        m_compressedBlocks = CompressedBlocks::tryCreate();
    if (!m_compressedBlocks)
        return;
    m_compressedBlocks->updateLimit();
    m_blocksToCompress = copyToVector(m_heap.objectSpace().blocks().set());
    std::ranges::sort(m_blocksToCompress);
}

// Only spaces whose cells are never handed to a system call, which would fail with EFAULT on a compressed block.
static bool mayCompressBlocksOf(Heap& heap, Subspace* space)
{
    Subspace* spaces[] = {
        &heap.cellSpace,
        &heap.auxiliarySpace,
        &heap.immutableButterflyAuxiliarySpace,
        &heap.arraySpace,
        &heap.stringSpace,
        &heap.ropeStringSpace,
        heap.mapSpace<SubspaceAccess::Concurrently>(),
        heap.setSpace<SubspaceAccess::Concurrently>(),
#if ENABLE(AOT)
        heap.aotClosureSpace<SubspaceAccess::Concurrently>(),
        heap.cagedAuxiliarySpace<SubspaceAccess::Concurrently>(),
#endif
    };
    return std::ranges::find(spaces, space) != std::end(spaces);
}

void FootprintController::compressBlocksUntil(MonotonicTime deadline)
{
    // Markers write to blocks. No collection starts below, because this thread does not stop for one.
    if (m_heap.collectionScope())
        return;
    while (!m_blocksToCompress.isEmpty() && MonotonicTime::now() < deadline) {
        MarkedBlock* block = m_blocksToCompress.takeLast();
        if (!m_heap.objectSpace().blocks().set().contains(block) || m_compressedBlocks->contains(block))
            continue;
        MarkedBlock::Handle& handle = block->handle();
        if (!handle.isFreeListed() && mayCompressBlocksOf(m_heap, handle.subspace()))
            m_compressedBlocks->tryCompress(handle);
    }
}

} // namespace JSC
