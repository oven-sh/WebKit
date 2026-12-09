/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ResidentPages.h"

#if HAVE(USERFAULTFD)
#include <fcntl.h>
#include <link.h>
#include <linux/userfaultfd.h>
#include <sys/auxv.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <wtf/ASCIICType.h>
#include <wtf/PageBlock.h>
#include <wtf/StdLibExtras.h>
#include <wtf/linux/CurrentProcessMemoryStatus.h>
#endif

namespace JSC::ResidentPages {

#if HAVE(USERFAULTFD)

// Newer than the kernel headers of the oldest toolchain.
static constexpr int userModeOnly = 1; // UFFD_USER_MODE_ONLY, Linux 5.11
static constexpr uint64_t asynchronousWriteProtection = 1 << 15; // UFFD_FEATURE_WP_ASYNC, Linux 6.7

int openUserFaultDescriptor(uint64_t features)
{
    // A filter may answer by killing the process.
    if (prctl(PR_GET_SECCOMP, 0, 0, 0, 0) > 0)
        return -1;
    int descriptor = syscall(SYS_userfaultfd, O_CLOEXEC | userModeOnly);
    if (descriptor < 0)
        return -1;
    uffdio_api api { UFFD_API, features, 0 };
    if (ioctl(descriptor, UFFDIO_API, &api)) {
        close(descriptor);
        return -1;
    }
    return descriptor;
}

static bool forEachCharacterOfFile(const char* path, const auto& functor)
{
    int descriptor = open(path, O_RDONLY | O_CLOEXEC);
    if (descriptor < 0)
        return false;
    std::array<char, 4096> buffer;
    ssize_t length;
    while ((length = read(descriptor, buffer.data(), buffer.size())) > 0)
        std::ranges::for_each(std::span { buffer }.first(length), functor);
    close(descriptor);
    return !length;
}

size_t numberOfMappingsLeft()
{
    size_t limit = 0;
    size_t used = 0;
    bool isKnown = forEachCharacterOfFile("/proc/sys/vm/max_map_count", [&](char c) { limit = isASCIIDigit(c) ? limit * 10 + (c - '0') : limit; })
        && forEachCharacterOfFile("/proc/self/maps", [&](char c) { used += c == '\n'; });
    return isKnown && limit > used ? limit - used : 0;
}

size_t anonymousSize()
{
    ProcessMemoryStatus status { };
    currentProcessMemoryStatus(status);
    return status.resident - status.shared;
}

// A page that was written to, by a relocation or for a breakpoint, is no longer the file's and has to stay.
static void unmapCleanFilePages(int pageMap, uintptr_t address, size_t size)
{
    constexpr uint64_t isPresentOrSwapped = 3ull << 62;
    constexpr uint64_t belongsToFile = 1ull << 61;

    uintptr_t begin = roundUpToMultipleOf(pageSize(), address);
    uintptr_t end = (address + size) / pageSize() * pageSize();
    if (begin >= end)
        return;

    // The kernel does not fault around in a range that is registered for write protection. Nothing is ever protected.
    static const int userFaults = openUserFaultDescriptor(asynchronousWriteProtection);
    if (userFaults >= 0) {
        uffdio_register request { { begin, end - begin }, UFFDIO_REGISTER_MODE_WP, 0 };
        ioctl(userFaults, UFFDIO_REGISTER, &request);
    }

    uintptr_t firstClean = begin;
    auto unmapUpTo = [&](uintptr_t page) {
        if (page > firstClean)
            madvise(std::bit_cast<void*>(firstClean), page - firstClean, MADV_DONTNEED);
        firstClean = page + pageSize();
    };
    std::array<uint64_t, 512> entries;
    for (uintptr_t page = begin; page < end;) {
        auto chunk = std::span { entries }.first(std::min(entries.size(), (end - page) / pageSize()));
        if (pread(pageMap, chunk.data(), chunk.size_bytes(), page / pageSize() * sizeof(uint64_t)) != static_cast<ssize_t>(chunk.size_bytes()))
            return;
        for (uint64_t entry : chunk) {
            if ((entry & isPresentOrSwapped) && !(entry & belongsToFile))
                unmapUpTo(page);
            page += pageSize();
        }
    }
    unmapUpTo(end);
}

static std::span<const uint8_t> codeOfProgram;

void setCodeOfProgram(std::span<const uint8_t> code)
{
    codeOfProgram = code;
}

void unmapCleanFilePages()
{
    int pageMap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (pageMap < 0)
        return;
    dl_iterate_phdr([](dl_phdr_info* object, size_t, void* pageMap) {
        for (auto& segment : unsafeMakeSpan(object->dlpi_phdr, object->dlpi_phnum)) {
            uintptr_t address = object->dlpi_addr + segment.p_vaddr;
            if (segment.p_type == PT_LOAD && !(segment.p_flags & PF_W) && address != getauxval(AT_SYSINFO_EHDR))
                unmapCleanFilePages(*static_cast<int*>(pageMap), address, segment.p_filesz);
        }
        return 0;
    }, &pageMap);
    unmapCleanFilePages(pageMap, std::bit_cast<uintptr_t>(codeOfProgram.data()), codeOfProgram.size());
    close(pageMap);
}

#else

size_t anonymousSize() { return 0; }
void unmapCleanFilePages() { }
void setCodeOfProgram(std::span<const uint8_t>) { }

#endif

} // namespace JSC::ResidentPages
