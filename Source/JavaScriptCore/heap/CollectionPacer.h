/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "CollectionScope.h"
#include "MarkedBlock.h"
#include <array>
#include <wtf/BitSet.h>
#include <wtf/MonotonicTime.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/Vector.h>

namespace JSC {

// Heap lets eden grow to a multiple of the old generation, however little it costs to collect. This asks for collections
// sooner for as long as they are cheap, and backs off to the limits of Heap where they are not.
// The mutator uses it while it runs, and the conductor while the world is stopped.
class CollectionPacer {
    WTF_MAKE_NONCOPYABLE(CollectionPacer);
    WTF_MAKE_TZONE_ALLOCATED(CollectionPacer);
public:
    explicit CollectionPacer(size_t minEdenSize);

    // Not while marking. The block is looked at again in didCollect(): nothing frees a filled block before that.
    void didFillBlock(MarkedBlock::Handle&, size_t bytes);

    bool shouldCollect(size_t bytesAllocated) const { return m_heapSize && bytesAllocated > m_edenSize + m_expectedSurvivors; }

    // Heap asks for a full collection one of its own edens ahead. Collecting sooner should not make those more frequent.
    bool postponesFullCollection(size_t bytesAllocated) const { return m_hasRoomBeforeFull && shouldCollect(bytesAllocated); }
    bool fullCollectionIsWorthwhile() const;

    struct Cycle {
        CollectionScope scope;
        size_t bytesAllocated;
        size_t cellBytes;
        size_t heapSize;
        size_t maxHeapSize;
        bool fullCollectionIsDue;
    };
    void willCollect(size_t bytesAllocated);
    void didCollect(const Cycle&);

private:
    // The kind of a block is a hash of its cell size and the Structure of its first cell. It stands in for the allocation site.
    static constexpr size_t numberOfKinds = 256;

    struct BytesOfKind {
        size_t sampled;
        size_t sinceSample;
    };

    struct Sample {
        MarkedBlock::Handle* block;
        size_t position;
        size_t weight;
        unsigned bytes;
        uint16_t markCount;
        uint16_t kind;
    };

    struct SurvivingBytes {
        double all { 0 };
        double ofFirstHalf { 0 };
    };

    SurvivingBytes takeSamples();
    Seconds takeElapsedTime();
    Seconds timeToMark(double cellBytes) const;
    double nextEdenSize(const Cycle&, SurvivingBytes, Seconds collecting);

    const size_t m_minEdenSize;
    size_t m_edenSize;

    // Collecting these early would free nothing, so they do not count towards the size of eden.
    WTF::BitSet<numberOfKinds> m_kindsThatSurvive;
    size_t m_expectedSurvivors { 0 };
    size_t m_maxExpectedSurvivors { 0 };

    MonotonicTime m_wallTime;
    Seconds m_cpuTime;

    // Up to the start of the collection.
    Seconds m_running;
    size_t m_bytesAllocated { 0 };

    // As of the last collection.
    size_t m_cellBytes { 0 };
    size_t m_heapSize { 0 };
    double m_edenSizeForAvoidableCost { 0 };

    size_t m_cellBytesAfterFull { 0 };
    size_t m_heapSizeAfterFull { 0 };
    double m_garbagePromotedSinceFull { 0 };
    size_t m_heapSizeForNextFull { 0 };
    Seconds m_lengthOfFull;
    Seconds m_runningSinceFull;
    bool m_promotedCellsDie { false };
    bool m_hasRoomBeforeFull { false };

    Vector<Sample> m_samples;
    size_t m_bytesInFilledBlocks { 0 };
    std::array<BytesOfKind, numberOfKinds> m_bytesOfKinds { };
};

} // namespace JSC
