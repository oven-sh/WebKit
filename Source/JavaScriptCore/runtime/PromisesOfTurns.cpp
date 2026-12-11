/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "PromisesOfTurns.h"

#include "BlockDirectoryInlines.h"
#include "JSCInlines.h"
#include "JSPromise.h"

namespace JSC {

void PromisesOfTurns::attach(VM& vm)
{
    vm.heap.promiseSpace.useOnlyBlocks();
    LocalAllocator* allocator = vm.promiseSpace().allocatorFor(sizeof(JSPromise), AllocatorForMode::EnsureAllocator).localAllocator();
    m_cursor = std::bit_cast<uintptr_t*>(std::bit_cast<uintptr_t>(allocator) + LocalAllocator::offsetOfFreeList() + FreeList::offsetOfIntervalStart());
    m_directory = &allocator->directory();
    m_space = &vm.heap.objectSpace();
    vm.heap.addObserver(this);
}

void PromisesOfTurns::detach(VM& vm)
{
    vm.heap.removeObserver(this);
}

void PromisesOfTurns::chargeSlow(JSThread* thread)
{
    if (std::exchange(m_version, m_space->newlyAllocatedVersion()) != m_space->newlyAllocatedVersion()) {
        m_lastCursor = 0;
        m_numberOfFullBlocks = 0;
    }
    uintptr_t to = *m_cursor;
    uintptr_t from = std::exchange(m_lastCursor, to);
    auto add = [&](uintptr_t begin, uintptr_t end) {
        if (!thread || begin >= end)
            return;
        auto& ranges = m_ranges.add(thread, Ranges { }).iterator->value;
        m_hasNewRanges = true;
        if (!ranges.isEmpty() && ranges.last().end() == begin && begin % MarkedBlock::blockSize)
            ranges.last() |= { begin, end };
        else
            ranges.append({ begin, end });
    };
    auto blockBefore = [](uintptr_t cursor) {
        return (cursor - 1) & MarkedBlock::blockMask;
    };
    if (from && blockBefore(from) == blockBefore(to))
        return add(from, to);

    m_directory->assertMayAccessBitsUnlocked();
    size_t full = m_directory->allocatedBitsView().bitCount();
    size_t filled = full - std::min(full, std::exchange(m_numberOfFullBlocks, full));
    if (filled > !!from) {
        if (thread)
            m_ranges.remove(thread);
        return add(1, UINTPTR_MAX);
    }
    if (filled)
        add(from, blockBefore(from) + MarkedBlock::blockSize);
    if (to)
        add(blockBefore(to), to);
}

// That starts the allocator over, without a new version.
void PromisesOfTurns::didCollectLocally(CollectionScope scope)
{
    m_lastCursor = 0;
    m_numberOfFullBlocks = 0;
    didGarbageCollect(scope);
}

// Other Threads get the addresses of the dead ones next.
void PromisesOfTurns::didGarbageCollect(CollectionScope scope)
{
    if (!std::exchange(m_hasNewRanges, false) && scope == CollectionScope::Eden)
        return;
    m_ranges.removeIf([&](auto& entry) {
        Ranges survivors;
        auto keep = [&](MarkedBlock* block, uintptr_t begin, uintptr_t end) {
            begin = std::max(begin, std::bit_cast<uintptr_t>(block->handle().start()));
            for (uintptr_t cell = begin; cell < end; cell += MarkedBlock::atomSize) {
                if (!block->isMarked(m_space->markingVersion(), std::bit_cast<void*>(cell)))
                    continue;
                WTF::Range<uintptr_t> range { cell, cell + m_directory->cellSize() };
                if (!survivors.isEmpty() && survivors.last().end() == cell && cell % MarkedBlock::blockSize)
                    survivors.last() |= range;
                else
                    survivors.append(range);
            }
        };
        if (entry.value[0].end() == UINTPTR_MAX) {
            m_directory->forEachBlock([&](MarkedBlock::Handle* handle) {
                auto begin = std::bit_cast<uintptr_t>(&handle->block());
                keep(&handle->block(), begin, begin + MarkedBlock::blockSize);
            });
        } else {
            for (auto range : entry.value) {
                if (auto* block = MarkedBlock::blockFor(std::bit_cast<void*>(range.begin())); m_space->blocks().set().contains(block))
                    keep(block, range.begin(), range.end());
            }
        }
        entry.value = WTF::move(survivors);
        return entry.value.isEmpty();
    });
}

JSThread* PromisesOfTurns::findOtherThatMayHaveMade(JSPromise* promise, JSThread* current) const
{
    for (auto& [thread, ranges] : m_ranges) {
        if (thread != current && ranges.containsIf([&](auto range) { return range.contains(std::bit_cast<uintptr_t>(promise)); }))
            return thread;
    }
    return nullptr;
}

} // namespace JSC
