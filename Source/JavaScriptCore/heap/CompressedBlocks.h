/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "MarkedBlock.h"
#include <wtf/Noncopyable.h>

namespace JSC {

// MarkedBlocks whose pages are given back while their contents are kept compressed. Nothing moves and no code has a read
// barrier: the first access to such a block waits in the kernel until a thread of this class has restored it.
//
// That thread takes no lock and does not allocate, since whoever waits for it may hold any lock. The public functions are for
// the thread of the one VM that owns the blocks. An instance is never destroyed.
class CompressedBlocks {
    WTF_MAKE_NONCOPYABLE(CompressedBlocks);
public:
    static CompressedBlocks* tryCreate();

    // Before a run of calls of tryCompress().
    void updateLimit();
    // The block is not free-listed, and no other thread may write to it during the call.
    void tryCompress(MarkedBlock::Handle&);
    bool contains(const MarkedBlock*);
    void ensureRestored(const MarkedBlock*);
    void releaseRestoredBlocks();
    std::optional<size_t> markCount(const MarkedBlock*, HeapVersion markingVersion);
    size_t uncompressedSize() const { return m_numberOfBlocks * MarkedBlock::blockSize; }

    void dump(PrintStream&) const;

private:
    struct Entry;

    CompressedBlocks(int descriptor, std::span<Entry>);

    Entry* find(uintptr_t address, uintptr_t wanted);
    [[noreturn]] void serveFaults();
    bool tryFill(uintptr_t address);
    void restore(uintptr_t address);

    const int m_descriptor;
    const std::span<Entry> m_entries;
    std::atomic<bool> m_hasRestoredBlocks { false };
    std::atomic<uintptr_t> m_blockBeingDiscarded { 0 };
    size_t m_maxNumberOfBlocks { 0 };
    size_t m_numberOfBlocks { 0 };
    size_t m_compressedSize { 0 };
};

} // namespace JSC
