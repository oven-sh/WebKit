/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadMemory.h"

#include "CagedAlignedMemoryAllocator.h"
#include "AOTInstanceViews.h"
#include "BlockDirectoryInlines.h"
#include "HasOwnPropertyCache.h"
#include "HeapIterationScope.h"
#include "JSCInlines.h"
#include "JSONCache.h"
#include "LLIntThreads.h"
#include "MarkedBlockInlines.h"
#include "MarkedSpaceInlines.h"
#include "MegamorphicCacheWithThreads.h"
#include "StringSplitCache.h"
#include "ThreadPlatform.h"
#include "ThreadScheduler.h"
#include <wtf/OSAllocator.h>
#include <wtf/PageBlock.h>
#include <wtf/TZoneMallocInlines.h>

#if OS(LINUX)
#include <sys/mman.h>
#endif

#if USE(EXTERNAL_MIMALLOC)
extern "C" void mi_thread_share_slabs(void) noexcept;
#endif

namespace JSC {

WTF_MAKE_TZONE_ALLOCATED_IMPL(ThreadMemory);

static constexpr Seconds idleTimeBeforeRelease = 500_ms;

SUPPRESS_ASAN static bool bytesAreAllZero(std::span<const uint8_t> bytes)
{
#if ASAN_ENABLED
    // The unused inline capacity of a Vector is poisoned, and memcmp() is checked whoever calls it.
    for (const uint8_t& byte : bytes) {
        if (byte)
            return false;
    }
    return true;
#else
    return bytes.empty() || (!bytes[0] && equalSpans(bytes.first(bytes.size() - 1), bytes.subspan(1)));
#endif
}

static std::span<uint8_t> wholePagesAmong(std::span<uint8_t> bytes)
{
    skip(bytes, std::min<size_t>(-std::bit_cast<uintptr_t>(bytes.data()) % pageSize(), bytes.size()));
    return bytes.first(bytes.size() - bytes.size() % pageSize());
}

void ThreadMemory::releasePages(std::span<uint8_t> bytes)
{
    auto pages = wholePagesAmong(bytes);
    if (pages.empty())
        return;
#if OS(LINUX)
    OSAllocator::decommit(pages.data(), pages.size());
#else
    OSAllocator::hintMemoryNotNeededSoon(pages.data(), pages.size());
#endif
}

// Elsewhere than on Linux, reading a page of zeros brings it back.
void ThreadMemory::releasePagesOfZeros([[maybe_unused]] std::span<uint8_t> bytes)
{
#if OS(LINUX)
    std::array<unsigned char, 256> isMapped;
    for (auto rest = wholePagesAmong(bytes); !rest.empty();) {
        auto pages = consumeSpan(rest, std::min(rest.size(), isMapped.size() * pageSize()));
        if (ThreadPlatform::hasSystemCallFilter() || mincore(pages.data(), pages.size(), isMapped.data()))
            isMapped.fill(1);
        size_t begin = 0;
        for (size_t end = 0; end <= pages.size(); end += pageSize()) {
            if (end < pages.size() && (isMapped[end / pageSize()] & 1) && bytesAreAllZero(pages.subspan(end, pageSize())))
                continue;
            releasePages(pages.subspan(begin, end - begin));
            begin = end + pageSize();
        }
    }
#endif
}

void ThreadMemory::zeroAndReleasePages(std::span<uint8_t> bytes)
{
    for (auto rest = bytes; !rest.empty();) {
        auto piece = consumeSpan(rest, std::min(rest.size(), pageSize()));
        if (!bytesAreAllZero(piece))
            zeroSpan(piece);
    }
    releasePages(bytes);
}

static std::span<uint8_t> bytesOfCache(auto& cache)
{
    return asMutableByteSpan(cache);
}

static std::span<uint8_t> bytesOfCache(HasOwnPropertyCache& cache)
{
    return unsafeMakeSpan(std::bit_cast<uint8_t*>(&cache), sizeof(HasOwnPropertyCache::Entry) * (HasOwnPropertyCache::mask + 1));
}

// A collection clears these, and zeros are as good as what that leaves.
static void forEachStringCache(VM& vm, NOESCAPE const auto& function)
{
    function(vm.keyAtomStringCache);
    function(vm.nonLatin1SingleCharacterStringCache);
    function(vm.stringReplaceCache);
    if (auto* cache = vm.stringSplitCache())
        function(*cache);
    if (auto* cache = vm.hasOwnPropertyCache())
        function(*cache);
}

bool ThreadMemory::jsonCacheIsReleased(VM& vm)
{
    return bytesAreAllZero(bytesOfCache(*vm.m_jsonCache));
}

bool ThreadMemory::stringCachesAreReleased(VM& vm)
{
    bool result = true;
    forEachStringCache(vm, [&](auto& cache) {
        result = result && bytesAreAllZero(bytesOfCache(cache));
    });
    return result;
}

static void releaseCachesOfIdleThread(VM& vm)
{
    if (JSONCache* cache = vm.jsonCacheIfUsed(); cache && !cache->isParsing()) {
        if (!ThreadMemory::jsonCacheIsReleased(vm))
            cache->clearStrings();
        ThreadMemory::zeroAndReleasePages(bytesOfCache(*cache));
    }
    forEachStringCache(vm, [](auto& cache) {
        if (!bytesAreAllZero(bytesOfCache(cache)))
            cache.clear();
        ThreadMemory::zeroAndReleasePages(bytesOfCache(cache));
    });
    vm.numericStrings.clear();
    if (auto& cache = vm.groupMember()->propertyCacheOfInterpreter)
        *cache = { };
    if (auto& cache = vm.groupMember()->megamorphicCache)
        cache->releaseMemory();

    // These members share pages, and there are only caches in between.
    constexpr size_t begin = OBJECT_OFFSETOF(VM, numericStrings);
    constexpr size_t end = OBJECT_OFFSETOF(VM, stringReplaceCache) + sizeof(vm.stringReplaceCache);
    static_assert(end - begin < sizeof(vm.numericStrings) + sizeof(vm.keyAtomStringCache) + sizeof(vm.nonLatin1SingleCharacterStringCache) + sizeof(vm.stringReplaceCache) + 64);
    ThreadMemory::releasePagesOfZeros(asMutableByteSpan(vm).subspan(begin, end - begin));
}

// A sweep does this only after a full collection. That is enough for a large heap, but each size of cell has a block of its own.
static void releaseUnusedPagesOfSmallHeap(JSC::Heap& heap)
{
    if (heap.objectSpace().capacity() > 4 * MB)
        return;
    HeapIterationScope stopAllocating { heap };
    heap.objectSpace().forEachBlock([](MarkedBlock::Handle* block) {
        BlockDirectory* directory = block->directory();
        directory->assertMayAccessBitsUnlocked();
        if (!directory->isUnswept(block) && !directory->isAllocated(block))
            block->decommitUnusedPages(true);
    });
}

static NEVER_INLINE void releaseUnusedPagesOfStack(VM& vm)
{
    // Or the next call would write to all that has been used since the last.
    sanitizeStackForVM(vm);
    constexpr size_t roomForSystemCall = ASAN_ENABLED || TSAN_ENABLED ? 8 * KB : 2 * KB;
    auto begin = std::bit_cast<uintptr_t>(vm.stackLimit());
    auto end = std::bit_cast<uintptr_t>(currentStackPointer()) - roomForSystemCall;
    if (begin < end)
        ThreadMemory::releasePages(unsafeMakeSpan(std::bit_cast<uint8_t*>(begin), end - begin));
}

void ThreadMemory::didStartNativeThread()
{
#if OS(LINUX)
    // MAP_STACK says this since Linux 6.7, but musl does not pass it.
    const StackBounds& bounds = Thread::currentSingleton().stack();
    auto stack = wholePagesAmong(unsafeMakeSpan(static_cast<uint8_t*>(bounds.end()), bounds.size()));
    madvise(stack.data(), stack.size(), MADV_NOHUGEPAGE);
#endif
#if USE(EXTERNAL_MIMALLOC)
    mi_thread_share_slabs();
#endif
}

ThreadMemory::ThreadMemory(VM& vm)
    : m_vm(vm)
    , m_timer(vm.runLoop(), "ThreadMemory::Timer"_s, [this] { timerFired(); })
{
    releasePagesOfZeros(bytesOfCache(vm.numericStrings));
    releasePagesOfZeros(bytesOfCache(*vm.m_jsonCache));
    scheduleRelease();
}

ThreadMemory::~ThreadMemory() = default;

void ThreadMemory::scheduleRelease()
{
    // A sleep with a deadline costs more, so threads that only hand a lock to each other soon do without.
    m_timedSleepsLeft = 64;
    if (std::exchange(m_isScheduled, true))
        return;
    m_isPostponed = false;
    m_timeToRelease = MonotonicTime::now() + idleTimeBeforeRelease;
    m_timer.startOneShot(idleTimeBeforeRelease);
}

void ThreadMemory::postponeRelease()
{
    scheduleRelease();
    m_isPostponed = true;
}

MonotonicTime ThreadMemory::timeToRelease(MonotonicTime now)
{
    if (std::exchange(m_isPostponed, false))
        m_timeToRelease = now + idleTimeBeforeRelease;
    return m_timeToRelease;
}

MonotonicTime ThreadMemory::willSleep()
{
    if (!m_timedSleepsLeft)
        return MonotonicTime::infinity();
    --m_timedSleepsLeft;
    MonotonicTime now = MonotonicTime::now();
    return std::max(timeToRelease(now), now + VMGroupMember::sleepBeforeSweeping);
}

void ThreadMemory::timerFired()
{
    JSLockHolder locker { m_vm };
    if (!m_isScheduled)
        return;
    MonotonicTime now = MonotonicTime::now();
    if (MonotonicTime time = timeToRelease(now); time > now)
        return m_timer.startOneShot(time - now);
    m_vm.group()->sweepWhileIdle(m_vm, [&] {
        return MonotonicTime::now() > now + 5_ms;
    });
    if (m_vm.groupMember()->hasGarbage())
        return m_timer.startOneShot(idleTimeBeforeRelease);
    release();
}

void ThreadMemory::release()
{
    SuspendLocksScope suspendLocks;
    m_isScheduled = false;
    m_timedSleepsLeft = 0;
    if (!m_vm.group()->mayBeCollectedHere(m_vm))
        return;
    if (m_vm.heap.collectionScope())
        return scheduleRelease();

    releaseCachesOfIdleThread(m_vm);
    releaseUnusedPagesOfSmallHeap(m_vm.heap);
    if (m_vm.heap.cagedAllocator)
        m_vm.heap.cagedAllocator->decommitFreeBlocks();
#if ENABLE(AOT)
    if (m_vm.hasCompiledCode())
        AOT::releaseMemoryOfIdleViews(m_vm);
#endif
    m_vm.group()->scheduler().client().releaseMemoryOfIdleThread(m_vm);

    // This goes through what all threads have left to the allocator, and uses no cell.
    BlockingScope::run(WhileBlocked::Collect, [] {
        WTF::releaseFastMallocFreeMemoryForIdleThread();
    });
    releaseUnusedPagesOfStack(m_vm);
}

void ThreadMemory::releaseInBlockingScope(VM& vm)
{
    ThreadMemory* memory = vm.groupMember()->memory.get();
    if (!memory || !memory->m_isScheduled)
        return;
    BlockingScope::interrupt([&] {
        memory->release();
    });
}

} // namespace JSC
