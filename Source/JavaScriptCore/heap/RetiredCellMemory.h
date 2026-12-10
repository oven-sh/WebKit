/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <bmalloc/BPlatform.h>
#include <wtf/Platform.h>

#if BUSE(MIMALLOC_DOMAINS)

#include <wtf/Noncopyable.h>
#include <wtf/StdLibExtras.h>
#include <wtf/Vector.h>

namespace JSC {

// An address of the cage that has held cells of one kind holds no cells of another kind while the heap lives. So what a directory or a subspace has no use
// for goes into one of these lists and not back to the cage. But for a little the pages go back to the system. All of this is for the thread with access to
// the heap.

// The memory of MarkedBlocks.
class RetiredBlocks {
    WTF_MAKE_NONCOPYABLE(RetiredBlocks);
public:
    RetiredBlocks() = default;

    void* tryTake()
    {
        if (!m_residentBlocks.isEmpty())
            return m_residentBlocks.takeLast();
        return m_blocks.isEmpty() ? nullptr : m_blocks.takeLast();
    }
    void add(void* block);

    template<typename Functor> void removeAll(const Functor& functor)
    {
        for (void* block : std::exchange(m_residentBlocks, { }))
            functor(block);
        for (void* block : std::exchange(m_blocks, { }))
            functor(block);
    }

private:
    static constexpr size_t maxResidentBlocks = 64;

    Vector<void*> m_residentBlocks;
    Vector<void*> m_blocks;
};

// The memory of cells that are larger than a block.
class RetiredLargeCells {
    WTF_MAKE_NONCOPYABLE(RetiredLargeCells);
public:
    RetiredLargeCells() = default;

    // Large cells have every length. Their memory comes in steps, so that it fits more than one of them.
    static size_t roundUp(size_t);

    void* tryTake(size_t);
    // The size is what roundUp() has returned for this memory.
    void add(void*, size_t);

    template<typename Functor> void removeAll(const Functor& functor)
    {
        for (auto& ofOneSize : std::exchange(m_bySize, { })) {
            for (auto& entry : ofOneSize.entries)
                functor(entry.memory);
        }
        m_numberOfResidentBytes = 0;
    }

private:
    static constexpr size_t maxResidentBytes = 16 * MB;

    struct Entry {
        void* memory;
        bool isResident;
    };
    struct OfOneSize {
        size_t size;
        Vector<Entry> entries;
    };

    Vector<OfOneSize> m_bySize;
    size_t m_numberOfResidentBytes { 0 };
};

} // namespace JSC

#endif // BUSE(MIMALLOC_DOMAINS)
