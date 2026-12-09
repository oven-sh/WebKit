/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "CollectionScope.h"
#include <wtf/MonotonicTime.h>
#include <wtf/Noncopyable.h>
#include <wtf/TZoneMalloc.h>

namespace JSC {

class MarkedSpace;

// Gives each generation the room that pays for itself, in place of a fixed multiple of the live size.
//
// A generation that fills at `rate` bytes a second and takes `cost` seconds to collect adds room / footprint to the memory of
// the process and cost * rate / room to its time. With a weight on the second, their sum is least at
//
//     room = sqrt(weight * footprint * cost * rate)
class HeapPacer {
    WTF_MAKE_NONCOPYABLE(HeapPacer);
    WTF_MAKE_TZONE_ALLOCATED(HeapPacer);
public:
    explicit HeapPacer(double timeWeight);

    struct Collection {
        CollectionScope scope;
        size_t bytesAllocated;
        size_t sizeAfter;
        // What the growth factors allow on top of the last full collection, for both generations together.
        size_t maxRoom;
    };
    void willCollect() { m_startOfCollection = busyTime(); }
    void didCollect(const Collection&);

    size_t edenSize() const { return m_edenSize; }
    bool wantsFullCollection() const { return m_wantsFullCollection; }

    // In the epilogue. IncrementalSweeper does this on a timer, which does not fire while a program computes.
    void releaseUnneededMemory(MarkedSpace&);

private:
    // Sums in which older samples fade.
    struct Rate {
        void add(size_t, Seconds);
        double bytesPerSecond() const;

        double bytes { 0 };
        Seconds time;
    };

    // A clock that stands still while the process sleeps.
    Seconds busyTime();
    size_t roomFor(Seconds cost, double bytesPerSecond) const;

    const double m_timeWeight;
    MonotonicTime m_lastWallTime;
    Seconds m_lastCPUTime;
    Seconds m_busyTime;
    Seconds m_startOfCollection;
    Seconds m_endOfLastCollection;
    Seconds m_endOfLastFullCollection;
    MonotonicTime m_nextPurge;
    Rate m_allocation;
    Rate m_fullMarking;
    Seconds m_edenCost;
    size_t m_sizeAfterFullCollection { 0 };
    // Of the old generation, since the last full collection.
    size_t m_growth { 0 };
    size_t m_edenSize { 0 };
    double m_deadShareOfGrowth { 1 };
    bool m_wantsFullCollection { false };
};

} // namespace JSC
