/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "CollectionScope.h"
#include "JSRunLoopTimer.h"
#include <wtf/MonotonicTime.h>
#include <wtf/Vector.h>

namespace JSC {

class CompressedBlocks;
class Heap;
class MarkedBlock;

// Decides how much memory the heap of a compiled program may hold beyond what is live, and gives the rest back.
//
// Collecting every S bytes, at a cost of C seconds each and a rate of R bytes a second, takes C * R / S of the time and adds
// S / M to a footprint of M. With one part of the footprint worth `price` parts of the time, the sum is least at
// S = sqrt(C * R * M / price). Eden and the growth of the old generation each get their own S.
class FootprintController final : public JSRunLoopTimer {
public:
    static Ref<FootprintController> create(Heap& heap) { return adoptRef(*new FootprintController(heap)); }

    // With the world stopped.
    void didStopWorld();
    void willResumeWorld();
    struct Limits {
        size_t bytesUntilNextCollection;
        bool nextCollectionIsFull;
    };
    Limits didCollect(CollectionScope, size_t heapSize, size_t proportionalGrowth);
    size_t headroomOfFullCollection() const { return m_headroomOfFullCollection; }

    // On the thread of the VM.
    void didUseUpEden();
    void didRunEpilogue();
    void willFreeBlock(MarkedBlock&);
    // Does not restore a compressed block.
    size_t markCount(MarkedBlock&);
    // While most of the heap is compressed a full collection, which restores every live block, takes more memory than it can free.
    bool shouldPutOffFullCollection();

private:
    explicit FootprintController(Heap&);

    void doWork(VM&) final;
    void watchForQuiet();
    bool hasBeenQuiet() const;
    void listBlocksToCompress();
    void compressBlocksUntil(MonotonicTime);

    Heap& m_heap;
    const double m_price;
    const bool m_mayHibernate;
    const bool m_unmapsExecutable;

    const MonotonicTime m_creationTime { MonotonicTime::now() };
    MonotonicTime m_lastCollectionTime { m_creationTime };
    MonotonicTime m_lastFullCollectionTime { m_creationTime };
    std::optional<MonotonicTime> m_stopTime;
    Seconds m_pauseOfThisCollection;
    Seconds m_pauseOfLastFullCollection;
    Seconds m_edenCost;
    double m_allocationRate { 0 };
    double m_bytesPromotedEarlier { 0 };
    Seconds m_timeOfEarlierPromotion;
    size_t m_sizeAfterLastFullCollection { 0 };
    size_t m_headroomOfFullCollection { 0 };

    size_t m_sizeBeforeLastTrim { 0 };
    MonotonicTime m_nextTrimTime;
    MonotonicTime m_nextUnmapTime;

    CompressedBlocks* m_compressedBlocks { nullptr };
    Vector<MarkedBlock*> m_blocksToCompress;
    MonotonicTime m_watchStartTime;
    Seconds m_cpuTimeAtWatchStart;
    uint64_t m_bytesAllocatedAtWatchStart { 0 };
    Seconds m_costOfLastHibernation;
    std::optional<size_t> m_sizeAtRest;
    bool m_isWatching { false };
};

} // namespace JSC
