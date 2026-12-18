/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <algorithm>
#include <charconv>
#include <limits>
#include <optional>
#include <string_view>
#include <wtf/PageBlock.h>
#include <wtf/StdLibExtras.h>

#if OS(LINUX)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

#if defined(__GLIBC__)
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#endif

namespace JSC {

// Returns SIZE_MAX when there is no limit, and on every system but Linux. Allocates nothing.
inline size_t addressSpaceLeft()
{
#if OS(LINUX)
    struct rlimit limit;
    if (getrlimit(RLIMIT_AS, &limit) || limit.rlim_cur == RLIM_INFINITY)
        return std::numeric_limits<size_t>::max();
    size_t mappedPages = 0;
    int file = open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
    if (file >= 0) {
        char text[32];
        ssize_t length = read(file, text, sizeof(text));
        for (ssize_t i = 0; i < length && text[i] >= '0' && text[i] <= '9'; ++i)
            mappedPages = mappedPages * 10 + (text[i] - '0');
        close(file);
    }
    size_t mapped = mappedPages * pageSize();
    return limit.rlim_cur > mapped ? limit.rlim_cur - mapped : 0;
#else
    return std::numeric_limits<size_t>::max();
#endif
}

// What was left when it was first asked.
inline size_t availableAddressSpace()
{
    static const size_t result = addressSpaceLeft();
    return result;
}

inline bool hasAddressSpaceLimit()
{
    return availableAddressSpace() != std::numeric_limits<size_t>::max();
}

// RLIMIT_DATA counts what is private and writable, used or not.
inline std::optional<size_t> limitOnWritableMemory()
{
#if OS(LINUX)
    struct rlimit limit;
    if (getrlimit(RLIMIT_DATA, &limit))
        return std::nullopt;
    // Linux goes by the hard limit where the soft one is 0.
    rlim_t size = limit.rlim_cur ? limit.rlim_cur : limit.rlim_max;
    if (size != RLIM_INFINITY)
        return size;
#endif
    return std::nullopt;
}

// Returns SIZE_MAX when there is no limit or no way to know. Allocates nothing.
inline size_t writableMemoryLeft()
{
#if OS(LINUX)
    std::optional<size_t> limit = limitOnWritableMemory();
    int file = limit ? open("/proc/self/statm", O_RDONLY | O_CLOEXEC) : -1;
    if (file >= 0) {
        char text[128];
        ssize_t length = read(file, text, sizeof(text));
        close(file);
        constexpr unsigned fieldsBeforeData = 5;
        unsigned field = 0;
        size_t writablePages = 0;
        for (ssize_t i = 0; i < length && field <= fieldsBeforeData; ++i) {
            if (text[i] == ' ')
                ++field;
            else if (field == fieldsBeforeData)
                writablePages = writablePages * 10 + (text[i] - '0');
        }
        if (field > fieldsBeforeData)
            return *limit - std::min(*limit, writablePages * pageSize());
    }
#endif
    return std::numeric_limits<size_t>::max();
}

// Whether the system has the addresses for this much memory and does not let the process write there. Allocates nothing.
inline bool isWriteAccessRefused(size_t size)
{
#if OS(LINUX)
    void* pages = mmap(nullptr, size, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED)
        return false;
    bool result = mprotect(pages, size, PROT_READ | PROT_WRITE);
    munmap(pages, size);
    return result;
#else
    UNUSED_PARAM(size);
    return false;
#endif
}

// malloc, stacks and mapped files get 1/N of the address space still free under RLIMIT_AS.
static constexpr unsigned unreservedAddressSpaceDivisor = 2;

inline size_t addressSpaceToReserve()
{
    size_t available = availableAddressSpace();
    if (!hasAddressSpaceLimit())
        return available;
    return available - available / unreservedAddressSpaceDivisor;
}

// glibc reserves 64 MB for the malloc of each thread that has a heap of its own.
inline void shareCLibraryHeapBetweenThreads()
{
#if defined(__GLIBC__)
    const char* tunables = getenv("GLIBC_TUNABLES");
    if (getenv("MALLOC_ARENA_MAX") || (tunables && strstr(tunables, "glibc.malloc.arena_max")))
        return;
    mallopt(M_ARENA_MAX, 1);
#endif
}

// The structure heap gets 1/N of addressSpaceToReserve().
static constexpr unsigned addressSpaceDivisorForStructures = 4;

// All cages of the process together get the rest.
inline size_t addressSpaceForMarkedBlockCages()
{
    size_t whole = addressSpaceToReserve();
    return whole - whole / addressSpaceDivisorForStructures;
}

static constexpr unsigned initialCageSegmentDivisor = 8;
static constexpr size_t maxInitialCageSegmentSize = GB;

inline size_t initialCageSegmentSize(size_t minSize)
{
    size_t share = availableAddressSpace() / initialCageSegmentDivisor;
    size_t size = maxInitialCageSegmentSize;
    while (size > share && size > minSize)
        size /= 2;
    return std::max(size, minSize);
}

// No share is so small that the structure heap gets less than this.
static constexpr size_t smallestStructureHeapSize = MB;
// mimalloc refuses a range that holds none of its 32 MB chunks, and the first block of the structure heap isn't handed to it.
static constexpr size_t smallestStructureHeapSizeForMimalloc = 64 * MB;

// Only processes with Options::runsCompiledImage() keep to the budget: they also reserve the cages.
inline size_t structureHeapSizeWithinBudget(size_t preferredSize)
{
    size_t budget = addressSpaceToReserve() / addressSpaceDivisorForStructures;
    size_t size = preferredSize;
    while (size > budget && size > smallestStructureHeapSize)
        size /= 2;
    return size;
}

#if OS(LINUX)
// Allocates nothing.
inline std::optional<size_t> numberInFile(const char* path, std::string_view label = { })
{
    int file = open(path, O_RDONLY | O_CLOEXEC);
    if (file < 0)
        return std::nullopt;
    char buffer[4096];
    ssize_t length = read(file, buffer, sizeof(buffer));
    close(file);
    std::string_view text { buffer, static_cast<size_t>(std::max<ssize_t>(length, 0)) };
    size_t start = text.find_first_not_of(' ', std::min(text.find(label), text.size()) + label.size());
    size_t number = 0;
    if (start == std::string_view::npos || std::from_chars(text.data() + start, text.data() + text.size(), number).ec != std::errc())
        return std::nullopt;
    return number;
}
#endif

// Where Linux never overcommits it keeps 1/32 of what a process has mapped from it, writable or not, up to a reserve.
inline size_t structureHeapSizeWithinCommitLimit(size_t preferredSize, size_t sizeToBeMappedBeside)
{
    size_t size = preferredSize;
#if OS(LINUX)
    auto limitInKB = numberInFile("/proc/meminfo", "CommitLimit:");
    auto committedInKB = numberInFile("/proc/meminfo", "Committed_AS:");
    auto reserveInKB = numberInFile("/proc/sys/vm/user_reserve_kbytes");
    auto mappedPages = numberInFile("/proc/self/statm");
    if (!limitInKB || !committedInKB || !reserveInKB || !mappedPages)
        return size;
    auto keptWith = [&](size_t size) {
        return std::min((*mappedPages * pageSize() + sizeToBeMappedBeside + size) / 32, *reserveInKB * KB);
    };
    size_t taken = *committedInKB * KB + keptWith(0);
    size_t left = *limitInKB * KB - std::min(*limitInKB * KB, taken);
    while (size > smallestStructureHeapSizeForMimalloc && keptWith(size) - keptWith(0) > left / 8)
        size /= 2;
#else
    UNUSED_PARAM(sizeToBeMappedBeside);
#endif
    return size;
}

// What a compiled image maps from its first instruction to the first statement of its program.
static constexpr size_t smallestCellRangeSize = 64 * MB;
#if ENABLE(AOT_GUARDED_PAGES)
static constexpr size_t sizeOfTablesOfFirstThread = 64 * MB;
#else
static constexpr size_t sizeOfTablesOfFirstThread = 12 * MB;
#endif
// The stack of the first thread as it grows, and what the host maps for itself.
static constexpr size_t sizeOfStackAndMapsOfHost = 16 * MB;
// malloc takes this much whatever the program is, and this many times the size of the program.
#if BUSE(HARDENED_MALLOC)
// Each class and size has memory of its own, and the allocator leaves some of what a limit allows to others.
static constexpr size_t sizeOfAllocationsAtStart = 128 * MB;
#else
static constexpr size_t sizeOfAllocationsAtStart = 32 * MB;
#endif
static constexpr unsigned allocationsAtStartPerByteOfProgram = 2;

inline size_t sizeOfRowsOfStructureHeap(size_t size) { return size / 16; }

// What a compiled image maps writable after it has reserved its heaps, beside the rows.
static constexpr size_t writableMemoryToStart = sizeOfTablesOfFirstThread + sizeOfStackAndMapsOfHost;

// The structure heap takes its share of whatever is free.
inline size_t withShareOfStructureHeap(size_t size)
{
    constexpr unsigned divisor = unreservedAddressSpaceDivisor * addressSpaceDivisorForStructures;
    return size + size / (divisor - 1) + smallestStructureHeapSize;
}

inline size_t addressSpaceToStartBesideAllocations()
{
    return withShareOfStructureHeap(smallestCellRangeSize + sizeOfTablesOfFirstThread + sizeOfStackAndMapsOfHost);
}

inline size_t addressSpaceToStart(size_t sizeOfProgram)
{
    return withShareOfStructureHeap(smallestCellRangeSize + sizeOfTablesOfFirstThread + sizeOfStackAndMapsOfHost + sizeOfAllocationsAtStart + allocationsAtStartPerByteOfProgram * sizeOfProgram);
}

} // namespace JSC
