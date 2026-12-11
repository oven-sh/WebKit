/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "FastMarkAppender.h"

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

// Marking a heap that is much larger than the caches is waiting for memory, and the atomic instruction that sets a mark lets no
// miss overlap with the next. This appender only notes a reference and prefetches its mark. flush() marks them, a step at a time
// for all of them, and has to come before anybody asks whether the visitor is empty.
class BatchMarkAppender : private FastMarkAppender {
public:
    using FastMarkAppender::FastMarkAppender;
    ~BatchMarkAppender() { ASSERT(!m_size); }

    using FastMarkAppender::appendStructure;
    using FastMarkAppender::collectionScope;
    using FastMarkAppender::cursor;
    using FastMarkAppender::didRace;
    using FastMarkAppender::isAnalyzingHeap;
    using FastMarkAppender::markingVersion;
    using FastMarkAppender::mutatorsAreStopped;
    using FastMarkAppender::reportExtraMemoryVisited;
    using FastMarkAppender::setCurrentCell;

    template<typename T, typename Traits>
    ALWAYS_INLINE void append(const WriteBarrierBase<T, Traits>& slot) { appendUnbarriered(slot.get()); }

    ALWAYS_INLINE void appendValues(const WriteBarrierBase<Unknown>* barriers, size_t count)
    {
        for (size_t i = 0; i < count; ++i)
            append(barriers[i]);
    }

    ALWAYS_INLINE void appendValuesHidden(const WriteBarrierBase<Unknown>* barriers, size_t count) { appendValues(barriers, count); }

    ALWAYS_INLINE void appendUnbarriered(JSValue value)
    {
        if (value.isCell())
            appendUnbarriered(value.asCell());
    }

    ALWAYS_INLINE void appendUnbarriered(JSCell* cell)
    {
        if (!cell)
            return;
        if (cell->isPreciseAllocation()) [[unlikely]]
            FastMarkAppender::appendUnbarriered(cell);
        else
            add(std::bit_cast<Reference>(cell));
    }

    ALWAYS_INLINE void markAuxiliary(const void* base)
    {
        if (static_cast<const HeapCell*>(base)->isPreciseAllocation()) [[unlikely]]
            FastMarkAppender::markAuxiliary(base);
        else
            add(std::bit_cast<Reference>(base) | isAuxiliary);
    }

    void flush();

    static constexpr size_t cacheLineSize = 64;

private:
    using Reference = uintptr_t;
    static constexpr Reference isAuxiliary = 1;

    static HeapCell* cellOf(Reference reference) { return std::bit_cast<HeapCell*>(reference & ~isAuxiliary); }
    static MarkedBlock& blockOf(Reference reference) { return *MarkedBlock::blockFor(std::bit_cast<void*>(reference)); }
    static uint64_t markBitOf(Reference reference) { return static_cast<uint64_t>(1) << (reference / MarkedBlock::atomSize % 64); }
    static Atomic<uint64_t>* markWordOf(Reference reference)
    {
        return std::bit_cast<Atomic<uint64_t>*>(blockOf(reference).marks().storage().data() + reference / MarkedBlock::atomSize % MarkedBlock::atomsPerBlock / 64);
    }

    ALWAYS_INLINE void add(Reference reference)
    {
        __builtin_prefetch(std::bit_cast<const char*>(&blockOf(reference)) + MarkedBlock::offsetOfHeader);
        __builtin_prefetch(markWordOf(reference));
        m_references[m_size++] = reference;
        if (m_size == capacity) [[unlikely]]
            flush();
    }

    static constexpr unsigned capacity = 256;
    unsigned m_size { 0 };
    Reference m_references[capacity];
};

inline NEVER_INLINE void BatchMarkAppender::flush()
{
    Reference* end = m_references + std::exchange(m_size, 0);
    auto keepIf = [&](auto predicate) ALWAYS_INLINE_LAMBDA {
        Reference* kept = m_references;
        for (Reference reference : std::span { m_references, end }) {
            *kept = reference;
            kept += predicate(reference);
        }
        end = kept;
    };

    keepIf([&](Reference reference) ALWAYS_INLINE_LAMBDA {
        Dependency dependency = blockOf(reference).aboutToMark(m_markingVersion, cellOf(reference));
        return !(dependency.consume(markWordOf(reference))->loadRelaxed() & markBitOf(reference));
    });

    // The headers of all blocks fall into the same few sets of the cache, so this step does all that is left to do with them.
    keepIf([&](Reference reference) ALWAYS_INLINE_LAMBDA {
        uint64_t bit = markBitOf(reference);
        // The load of the same word above orders this after the check of the block's version.
        if (markWordOf(reference)->exchangeOr<MemoryOrder::Relaxed>(bit) & bit)
            return false;
        MarkedBlock& block = blockOf(reference);
        block.noteMarked();
        size_t size = block.cellSizeInHeader();
        count(block.vm().heap, size, reference & isAuxiliary ? size : 0);
        if (reference & isAuxiliary)
            return false;
        for (uintptr_t line = reference & -cacheLineSize; line < reference + std::min(size, 4 * cacheLineSize); line += cacheLineSize)
            __builtin_prefetch(std::bit_cast<const void*>(line));
        return true;
    });

    m_cursor.store();
    for (Reference reference : std::span { m_references, end }) {
        auto* cell = std::bit_cast<JSCell*>(reference);
        ASSERT(!cell->isZapped());
        cell->setCellState(CellState::PossiblyGrey);
        m_visitor.collectorMarkStack().append(cell);
    }
    m_cursor.load();
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
