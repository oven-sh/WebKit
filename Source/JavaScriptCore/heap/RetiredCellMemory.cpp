/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "RetiredCellMemory.h"

#if BUSE(MIMALLOC_DOMAINS)

#include "MarkedBlock.h"
#include <bit>
#include <sys/mman.h>
#include <wtf/PageBlock.h>

namespace JSC {

// The memory reads as zero from here on.
static void releasePages(void* memory, size_t size)
{
    uintptr_t start = roundUpToMultipleOf(WTF::pageSize(), std::bit_cast<uintptr_t>(memory));
    uintptr_t end = (std::bit_cast<uintptr_t>(memory) + size) & ~(WTF::pageSize() - 1);
    if (start >= end)
        return;
    while (madvise(std::bit_cast<void*>(start), end - start, MADV_DONTNEED) == -1 && errno == EAGAIN) { }
}

void RetiredBlocks::add(void* block)
{
    if (m_residentBlocks.size() < maxResidentBlocks && m_residentBlocks.tryAppend(block))
        return;
    releasePages(block, MarkedBlock::blockSize);
    // Memory that the list has no room for is lost until the process ends. It never holds cells of another kind.
    m_blocks.tryAppend(block);
}

size_t RetiredLargeCells::roundUp(size_t size)
{
    size_t step = std::max<size_t>(4 * KB, std::bit_floor(size) / 8);
    return roundUpToMultipleOf(step, size);
}

void* RetiredLargeCells::tryTake(size_t size)
{
    for (auto& ofOneSize : m_bySize) {
        if (ofOneSize.size != size || ofOneSize.entries.isEmpty())
            continue;
        Entry entry = ofOneSize.entries.takeLast();
        if (entry.isResident)
            m_numberOfResidentBytes -= size;
        return entry.memory;
    }
    return nullptr;
}

void RetiredLargeCells::add(void* memory, size_t size)
{
    ASSERT(size == roundUp(size));
    size_t index = m_bySize.findIf([&](auto& ofOneSize) {
        return ofOneSize.size == size;
    });
    if (index == notFound) {
        index = m_bySize.size();
        if (!m_bySize.tryAppend(OfOneSize { size, { } })) {
            releasePages(memory, size);
            return;
        }
    }
    bool staysResident = m_numberOfResidentBytes + size <= maxResidentBytes;
    if (!staysResident)
        releasePages(memory, size);
    if (m_bySize[index].entries.tryAppend(Entry { memory, staysResident })) {
        if (staysResident)
            m_numberOfResidentBytes += size;
    } else if (staysResident)
        releasePages(memory, size);
}

} // namespace JSC

#endif // BUSE(MIMALLOC_DOMAINS)
