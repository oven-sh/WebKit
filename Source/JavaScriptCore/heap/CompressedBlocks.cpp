/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "CompressedBlocks.h"

#include "CellCodec.h"
#include "JSCInlines.h"
#include "MarkedBlockInlines.h"
#include "ResidentPages.h"
#include <wtf/OSAllocator.h>
#include <wtf/Scope.h>
#include <wtf/Threading.h>

#if HAVE(USERFAULTFD)
#include <linux/userfaultfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace JSC {

#if HAVE(USERFAULTFD)

static constexpr size_t numberOfEntries = 64 * 1024;

using WordsOfBlock = std::array<uint64_t, MarkedBlock::blockSize / sizeof(uint64_t)>;

static void fillMissingPages(int descriptor, uintptr_t address, const WordsOfBlock& words)
{
    size_t step = sizeof(words);
    for (size_t done = 0; done < sizeof(words); step = pageSize()) {
        uffdio_copy copy { address + done, std::bit_cast<uintptr_t>(&words) + done, step, UFFDIO_COPY_MODE_DONTWAKE, 0 };
        if (!ioctl(descriptor, UFFDIO_COPY, &copy) || errno == EAGAIN)
            done += std::max<int64_t>(copy.copy, 0);
        else if (errno == EEXIST)
            done += pageSize();
        else // The block lies in more than one mapping.
            RELEASE_ASSERT(errno == ENOENT && step > pageSize(), errno);
    }
}

struct CompressedBlocks::Entry {
    static constexpr uintptr_t unused = 0;
    static constexpr uintptr_t restored = 1;

    std::atomic<uintptr_t> address;
    uint8_t* data;
    uint16_t size;
    uint16_t markCount;
    HeapVersion markingVersion;
    CellCodec::Layout layout;
};

CompressedBlocks::CompressedBlocks(int descriptor, std::span<Entry> entries)
    : m_descriptor(descriptor)
    , m_entries(entries)
{
}

CompressedBlocks* CompressedBlocks::tryCreate()
{
    if (pageSize() > MarkedBlock::blockSize)
        return nullptr;
    int descriptor = ResidentPages::openUserFaultDescriptor(0);
    if (descriptor < 0)
        return nullptr;
    if (void* entries = OSAllocator::tryReserveAndCommit(numberOfEntries * sizeof(Entry))) {
        auto* blocks = new CompressedBlocks(descriptor, unsafeMakeSpan(static_cast<Entry*>(entries), numberOfEntries));
        if (RefPtr thread = Thread::tryCreate("JSCBlockRestorer"_s, [blocks] { blocks->serveFaults(); })) {
            thread->detach();
            return blocks;
        }
        delete blocks;
        OSAllocator::decommitAndRelease(entries, numberOfEntries * sizeof(Entry));
    }
    close(descriptor);
    return nullptr;
}

// Neighboring blocks get neighboring entries, so that few pages of the table are touched.
auto CompressedBlocks::find(uintptr_t address, uintptr_t wanted) -> Entry*
{
    constexpr size_t numberOfWays = 4;
    for (size_t way = 0; way < numberOfWays; ++way) {
        Entry& entry = m_entries[(address / MarkedBlock::blockSize + way * (numberOfEntries / numberOfWays)) % numberOfEntries];
        if (entry.address.load() == wanted)
            return &entry;
    }
    return nullptr;
}

bool CompressedBlocks::contains(const MarkedBlock* block)
{
    auto address = std::bit_cast<uintptr_t>(block);
    return find(address, address);
}

std::optional<size_t> CompressedBlocks::markCount(const MarkedBlock* block, HeapVersion markingVersion)
{
    auto address = std::bit_cast<uintptr_t>(block);
    Entry* entry = find(address, address);
    if (!entry)
        return std::nullopt;
    return entry->markingVersion == markingVersion ? entry->markCount : 0;
}

void CompressedBlocks::updateLimit()
{
    // A block adds up to two mappings. A quarter stays for the program.
    m_maxNumberOfBlocks = ResidentPages::numberOfMappingsLeft() * 3 / 8;
}

void CompressedBlocks::tryCompress(MarkedBlock::Handle& handle)
{
    MarkedBlock* block = &handle.block();
    ASSERT(!contains(block));
    auto address = std::bit_cast<uintptr_t>(block);
    Entry* entry = find(address, Entry::unused);
    if (!entry || m_numberOfBlocks >= m_maxNumberOfBlocks)
        return;

    auto indexOf = [&](const void* cell) {
        return static_cast<uint16_t>((std::bit_cast<uintptr_t>(cell) - address) / sizeof(uint64_t));
    };
    CellCodec::Layout layout { indexOf(handle.start()), static_cast<uint16_t>(handle.cellSize() / sizeof(uint64_t)) };
    WordsOfBlock words;
    memcpySpan(asMutableByteSpan(words), unsafeMakeSpan(std::bit_cast<const uint8_t*>(block), MarkedBlock::blockSize));

    // As with decommitUnusedPages(), the dead cells of a block that has been swept may read as zero.
    bool isSwept;
    {
        Locker locker { handle.directory()->bitvectorLock().mutate() };
        isSwept = !handle.directory()->isUnswept(&handle);
    }
    if (isSwept) {
        handle.forEachDeadCell([&](HeapCell* cell, HeapCell::Kind) {
            zeroSpan(std::span { words }.subspan(indexOf(cell), layout.wordsPerCell));
            return IterationStatus::Continue;
        });
    }

    std::array<uint8_t, MarkedBlock::blockSize * 3 / 4> buffer;
    auto compressed = CellCodec::encode(words, address, layout, buffer);
    uint8_t* data;
    if (compressed.empty() || !tryFastMalloc(compressed.size()).getValue(data))
        return;
    memcpySpan(unsafeMakeSpan(data, compressed.size()), compressed);

    entry->data = data;
    entry->size = compressed.size();
    entry->layout = layout;
    entry->markCount = block->markCount();
    entry->markingVersion = handle.space()->markingVersion();

    m_blockBeingDiscarded.store(address);
    auto finish = makeScopeExit([&] { m_blockBeingDiscarded.store(0); });
    entry->address.store(address);

    uffdio_register request { { address, MarkedBlock::blockSize }, UFFDIO_REGISTER_MODE_MISSING, 0 };
    if (!ioctl(m_descriptor, UFFDIO_REGISTER, &request)) {
        if (!madvise(block, MarkedBlock::blockSize, MADV_DONTNEED)) {
            ++m_numberOfBlocks;
            m_compressedSize += compressed.size();
            return;
        }
        // It fails at a locked page, and has discarded the pages before that one.
        fillMissingPages(m_descriptor, address, words);
        RELEASE_ASSERT(!ioctl(m_descriptor, UFFDIO_UNREGISTER, &request.range), errno);
    }
    entry->address.store(Entry::unused);
    fastFree(data);
}

bool CompressedBlocks::tryFill(uintptr_t address)
{
    Entry* entry = find(address, address);
    if (!entry)
        return false;
    while (m_blockBeingDiscarded.load() == address)
        Thread::yield();
    if (entry->address.load() != address)
        return false;

    WordsOfBlock words;
    CellCodec::decode(unsafeMakeSpan(entry->data, entry->size), address, entry->layout, words);
    fillMissingPages(m_descriptor, address, words);
    return true;
}

void CompressedBlocks::restore(uintptr_t address)
{
    if (!tryFill(address))
        return;

    // Left registered, the range would fail system calls once malloc has given it to something else.
    uffdio_range range { address, MarkedBlock::blockSize };
    while (ioctl(m_descriptor, UFFDIO_UNREGISTER, &range)) {
        // The process has run out of mappings. A whole run of blocks needs no new one.
        RELEASE_ASSERT(errno == ENOMEM, errno);
        size_t lengthBefore = range.len;
        for (; tryFill(range.start - MarkedBlock::blockSize); range.len += MarkedBlock::blockSize)
            range.start -= MarkedBlock::blockSize;
        while (tryFill(range.start + range.len))
            range.len += MarkedBlock::blockSize;
        RELEASE_ASSERT(range.len > lengthBefore);
    }

    for (uintptr_t block = range.start; block < range.start + range.len; block += MarkedBlock::blockSize)
        find(block, block)->address.store(Entry::restored);
    m_hasRestoredBlocks.store(true);
}

void CompressedBlocks::serveFaults()
{
    // A signal handler that touched a compressed block here would wait for itself.
    sigset_t signals;
    sigfillset(&signals);
    pthread_sigmask(SIG_BLOCK, &signals, nullptr);

    for (;;) {
        uffd_msg message;
        if (read(m_descriptor, &message, sizeof(message)) != sizeof(message)) {
            RELEASE_ASSERT(errno == EINTR, errno);
            continue;
        }
        uintptr_t address = message.arg.pagefault.address & MarkedBlock::blockMask;
        restore(address);
        uffdio_range range { address, MarkedBlock::blockSize };
        ioctl(m_descriptor, UFFDIO_WAKE, &range);
    }
}

void CompressedBlocks::ensureRestored(const MarkedBlock* block)
{
    if (!contains(block))
        return;
    *std::bit_cast<const volatile uint8_t*>(block);
    while (contains(block))
        Thread::yield();
}

void CompressedBlocks::releaseRestoredBlocks()
{
    if (!m_hasRestoredBlocks.exchange(false))
        return;
    for (Entry& entry : m_entries) {
        if (entry.address.load() != Entry::restored)
            continue;
        fastFree(entry.data);
        --m_numberOfBlocks;
        m_compressedSize -= entry.size;
        entry.address.store(Entry::unused);
    }
}

#else

CompressedBlocks* CompressedBlocks::tryCreate() { return nullptr; }
void CompressedBlocks::updateLimit() { }
void CompressedBlocks::tryCompress(MarkedBlock::Handle&) { }
std::optional<size_t> CompressedBlocks::markCount(const MarkedBlock*, HeapVersion) { return std::nullopt; }
bool CompressedBlocks::contains(const MarkedBlock*) { return false; }
void CompressedBlocks::ensureRestored(const MarkedBlock*) { }
void CompressedBlocks::releaseRestoredBlocks() { }

#endif

void CompressedBlocks::dump(PrintStream& out) const
{
    out.print(uncompressedSize() / KB, "kb compressed to ", m_compressedSize / KB, "kb");
}

} // namespace JSC
