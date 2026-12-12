/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "BlockChunks.h"

#include "AddressSpaceBudget.h"
#include "MarkedBlockCage.h"
#include <wtf/OSAllocator.h>
#include <wtf/PageBlock.h>

namespace JSC {

static constinit std::atomic<size_t> s_bytesInChunks;

BlockChunks::BlockChunks(MarkedBlockCage& cage)
    : m_cage(cage)
{
}

BlockChunks::~BlockChunks()
{
    ASSERT(m_chunks.isEmpty());
}

bool BlockChunks::tryAddChunk()
{
#if BUSE(HARDENED_MALLOC)
    // A retired block goes to any heap of the group, which would not know its chunk when it frees it.
    return false;
#elif OS(LINUX)
    if (!m_cage.alignsBeyondBlockSize())
        return false;
    // Nothing else can use the room in a chunk, so they are only for a cage with plenty of it.
    if (m_cage.size() < 4 * GB || s_bytesInChunks.load() >= m_cage.size() / 4 || hasAddressSpaceLimit() || pageSize() > MarkedBlock::blockSize)
        return false;
    auto start = std::bit_cast<uintptr_t>(m_cage.tryAllocateAligned(chunkSize, chunkSize));
    if (!start)
        return false;
    s_bytesInChunks += chunkSize;
    // The cage may have used these pages before.
    m_chunks.add(start, Chunk { }).iterator->value.isFreeAndResident.setAll();
    m_numberFreeAndResident += blocksPerChunk;
    m_chunksWithRoom.add(start);
    return true;
#else
    // Decommitted pages would have to be committed again.
    return false;
#endif
}

void* BlockChunks::tryAllocate()
{
    Locker locker { m_lock };
    if (m_chunksWithRoom.isEmpty() && !tryAddChunk())
        return nullptr;
    uintptr_t start = m_chunksWithRoom.last();
    Chunk& chunk = m_chunks.find(start)->value;
    size_t index = chunk.isFreeAndResident.isEmpty() ? chunk.isUsed.findBit(0, false) : chunk.isFreeAndResident.findBit(0, true);
    m_numberFreeAndResident -= chunk.isFreeAndResident.testAndClear(index);
    chunk.isUsed.set(index);
    if (chunk.isUsed.isFull())
        m_chunksWithRoom.removeLast();
    return std::bit_cast<void*>(start + index * MarkedBlock::blockSize);
}

bool BlockChunks::tryFree(void* block)
{
    Locker locker { m_lock };
    uintptr_t start = roundDownToMultipleOf<chunkSize>(std::bit_cast<uintptr_t>(block));
    auto found = start ? m_chunks.find(start) : m_chunks.end();
    if (found == m_chunks.end())
        return false;
    Chunk& chunk = found->value;
    size_t index = (std::bit_cast<uintptr_t>(block) - start) / MarkedBlock::blockSize;
    RELEASE_ASSERT(chunk.isUsed.testAndClear(index));
    if (chunk.isUsed.isEmpty()) {
        m_numberFreeAndResident -= chunk.isFreeAndResident.count();
        m_chunks.remove(found);
        m_chunksWithRoom.remove(start);
        m_cage.free(std::bit_cast<void*>(start));
        s_bytesInChunks -= chunkSize;
        return true;
    }
    chunk.isFreeAndResident.set(index);
    m_chunksWithRoom.appendOrMoveToLast(start);
    if (++m_numberFreeAndResident > 2 * blocksPerChunk)
        decommitAll();
    return true;
}

void BlockChunks::decommit(uintptr_t start, Chunk& chunk)
{
    for (size_t begin = 0; (begin = chunk.isFreeAndResident.findBit(begin, true)) < blocksPerChunk;) {
        size_t end = chunk.isUsed.findBit(begin, true);
        OSAllocator::decommit(std::bit_cast<void*>(start + begin * MarkedBlock::blockSize), (end - begin) * MarkedBlock::blockSize);
        begin = end;
    }
    m_numberFreeAndResident -= chunk.isFreeAndResident.count();
    chunk.isFreeAndResident.clearAll();
}

void BlockChunks::decommitAll()
{
    for (auto start = m_chunksWithRoom.rbegin(); m_numberFreeAndResident; ++start)
        decommit(*start, m_chunks.find(*start)->value);
}

void BlockChunks::decommitFreeBlocks()
{
    Locker locker { m_lock };
    decommitAll();
}

} // namespace JSC
