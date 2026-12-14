/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "AlignedMemoryAllocator.h"
#include "MarkedBlockCage.h"
#include "RetiredCellMemory.h"
#include <memory>

namespace JSC {

class BlockChunks;

class CagedAlignedMemoryAllocator final : public AlignedMemoryAllocator {
public:
    explicit CagedAlignedMemoryAllocator(MarkedBlockCage* cageOfRootVM = nullptr);
    ~CagedAlignedMemoryAllocator() final;

    void* tryAllocateAlignedMemory(size_t alignment, size_t) final;
    void freeAlignedMemory(void*) final;
    void* tryAllocateBlockToFill() final;

    void dump(PrintStream&) const final;

    void* tryAllocateMemory(size_t) final;
    void freeMemory(void*) final;
    void* tryReallocateMemory(void*, size_t) final;

    void decommitFreeBlocks();

    MarkedBlockCage& cage() LIFETIME_BOUND { return m_cage; }

#if BUSE(HARDENED_MALLOC)
    RetiredMemory& retiredBlocksOfIsoSubspaces() LIFETIME_BOUND { return m_retiredBlocksOfIsoSubspaces; }
    void releaseRetiredMemory(MarkedSpace&);
#endif

private:
    class ResidentBlocks;

    MarkedBlockCage m_cage;
#if BUSE(HARDENED_MALLOC)
    RetiredMemory m_retiredBlocksOfIsoSubspaces { MarkedBlock::blockSize };
#endif
    std::unique_ptr<ResidentBlocks> m_residentBlocks;
    const std::unique_ptr<BlockChunks> m_chunksOfThread;
    unsigned m_numberOfBlocksToFillRequested { 0 };
};

} // namespace JSC
