/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "MarkedBlock.h"
#include <wtf/BitSet.h>
#include <wtf/HashMap.h>
#include <wtf/ListHashSet.h>
#include <wtf/Lock.h>

namespace JSC {

class MarkedBlockCage;

// Keeps the blocks of one thread together. Threads that take them from the cage one by one get neighboring ones, and then both their
// allocation and their page faults are slower.
class BlockChunks {
    WTF_MAKE_NONCOPYABLE(BlockChunks);
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(BlockChunks);
public:
    explicit BlockChunks(MarkedBlockCage&);
    ~BlockChunks();

    // Null if the block has to come from the cage.
    void* tryAllocate();
    // False if it did.
    bool tryFree(void*);
    void decommitFreeBlocks();

private:
    static constexpr size_t chunkSize = 2 * MB;
    static constexpr size_t blocksPerChunk = chunkSize / MarkedBlock::blockSize;

    struct Chunk {
        WTF::BitSet<blocksPerChunk> isUsed;
        WTF::BitSet<blocksPerChunk> isFreeAndResident;
    };

    bool tryAddChunk() WTF_REQUIRES_LOCK(m_lock);
    void decommit(uintptr_t start, Chunk&) WTF_REQUIRES_LOCK(m_lock);
    void decommitAll() WTF_REQUIRES_LOCK(m_lock);

    MarkedBlockCage& m_cage;
    Lock m_lock;
    HashMap<uintptr_t, Chunk> m_chunks WTF_GUARDED_BY_LOCK(m_lock);
    // The last has been freed in most recently, so those with resident blocks come last.
    ListHashSet<uintptr_t> m_chunksWithRoom WTF_GUARDED_BY_LOCK(m_lock);
    size_t m_numberFreeAndResident WTF_GUARDED_BY_LOCK(m_lock) { 0 };
};

} // namespace JSC
