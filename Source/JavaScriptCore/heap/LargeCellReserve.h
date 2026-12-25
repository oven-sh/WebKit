/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <wtf/Noncopyable.h>
#include <wtf/SetForScope.h>

namespace JSC {

class AlignedMemoryAllocator;
class Heap;

// Addresses that are set aside for one large cell, which any heap of the group may have to make where it cannot fail.
// They have no pages, and the collector does not count them. This must not outlive the heap that it is made with.
class LargeCellReserve {
    WTF_MAKE_NONCOPYABLE(LargeCellReserve);
public:
    explicit LargeCellReserve(Heap&);
    ~LargeCellReserve() { release(); }

    // With the heap of the current thread. It keeps what it has if that fails.
    bool tryGrow(Heap&, size_t cellSize);

    // The function allocates the cell, which gets the reserve if there is no other room. Either way the reserve is gone afterwards.
    void* allocate(NOESCAPE const auto& function)
    {
        SetForScope offer(s_offered, this);
        void* cell = function();
        release();
        return cell;
    }

private:
    friend class PreciseAllocation;

    static void* tryTakeOffered(size_t);
    void release();

    static constinit inline thread_local LargeCellReserve* s_offered { nullptr };

    AlignedMemoryAllocator& m_allocator;
    void* m_memory { nullptr };
    size_t m_size { 0 };
};

} // namespace JSC
