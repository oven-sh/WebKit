/*
 * Copyright (C) 2017-2026 Apple Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "FastMallocAlignedMemoryAllocator.h"

#include "AOTRuntimeHooks.h"
#include "MarkedBlock.h"
#include "Options.h"
#include "VM.h"
#include <mutex>
#include <wtf/FastMalloc.h>
#include <wtf/TZoneMallocInlines.h>

#include <wtf/AutomaticThread.h>
#include <wtf/Box.h>
#include <wtf/Lock.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/PageBlock.h>
#include <wtf/StdLibExtras.h>
#include <wtf/Vector.h>

#if USE(LIBPAS)
WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN
#include <bmalloc/marked_block_heap.h>
#include <bmalloc/pas_prefault_supply.h>
WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
#endif

namespace JSC {

#if !ENABLE(MALLOC_HEAP_BREAKDOWN)

// Where the blocks come from. With libpas they come from its marked_block_heap, which has a supply of prefaulted blocks
// (328149@main). That heap and its supply serve one size of block, which upstream asserts to be MarkedBlock's. Bun's
// blocks are 64KB on Linux ARM64, for the kernels whose pages are that large (CeilingOnPageSize in PageBlock.h), and
// upstream has such blocks only with USE(64KB_PAGE_BLOCK), where it builds no libpas. So a build with libpas and such
// blocks takes them as a build without libpas does: from fastMalloc, with the supply below (WarmUpBlockProvider).
#if USE(LIBPAS)
static constexpr bool usesMarkedBlockHeap = MarkedBlock::blockSize == MARKED_BLOCK_SIZE;
#endif

static bool warmUpMarkedBlocksIsEnabled()
{
    // Mini mode trades throughput for footprint, which is the opposite bargain.
    return Options::useWarmUpMarkedBlocks() && Options::warmUpMarkedBlockCount() && !VM::isInMiniMode();
}

// Bringing up a VM takes a few dozen blocks, and a short program never asks for many more; for
// it the helper thread is only a thread to create, fault a supply on and tear down again at exit.
// So the supply stays dormant until the process has requested this many blocks. A heap that
// is ramping passes the threshold within its first milliseconds of allocation, and the helper
// then fills the supply to its full depth as it would have from the first request.
static std::atomic<bool> s_isPastWarmUpStartThreshold { false };

static bool isPastWarmUpStartThreshold()
{
    static std::atomic<unsigned> requests { 0 };
    if (s_isPastWarmUpStartThreshold.load(std::memory_order_relaxed)) [[likely]]
        return true;
    if (requests.fetch_add(1, std::memory_order_relaxed) + 1 < Options::warmUpMarkedBlockStartAfterBlocks())
        return false;
    s_isPastWarmUpStartThreshold.store(true, std::memory_order_relaxed);
    return true;
}

void configurePrefaultSupply()
{
#if USE(LIBPAS)
    static std::once_flag onceFlag;
    std::call_once(onceFlag, [] {
        pas_prefault_supply_idle_timeout_in_milliseconds = Options::warmUpMarkedBlockIdleTimeout() * 1000;
        pas_prefault_supply_target = usesMarkedBlockHeap && warmUpMarkedBlocksIsEnabled() ? Options::warmUpMarkedBlockCount() : 0;
        pas_prefault_supply_fault_in_is_enabled = Options::useBackgroundPrefaultForLargeBuffers() && !VM::isInMiniMode();
    });
#endif
}

// pas_prefault_supply is part of libpas. A build whose fastMalloc is mimalloc or the system
// allocator has no libpas, so it keeps the supply JSC had before 320895@main moved it there.
// So does a build with libpas whose blocks are not of the size that libpas' supply serves.
namespace {

// Lets a test drive the exhaustion path without running the machine out of memory.
std::atomic<bool> s_allocationFailsForTesting { false };

void* tryAllocateBlock([[maybe_unused]] MallocContent content)
{
    if (s_allocationFailsForTesting.load(std::memory_order_relaxed)) [[unlikely]]
        return nullptr;
#if USE(MALLOC_CONTENT)
    return WTF::tryFastAlignedMalloc(content, MarkedBlock::blockSize, MarkedBlock::blockSize);
#else
    return tryFastCompactAlignedMalloc(MarkedBlock::blockSize, MarkedBlock::blockSize);
#endif
}

// The first store into a freshly allocated MarkedBlock takes a write fault, and a heap that is
// ramping up pays that fault thousands of times on the mutator thread. WarmUpBlockProvider keeps a
// supply of blocks whose pages a helper thread has already made resident, so the fault lands on the
// helper instead.
//
// The supply has to be deep from the very first request, because ramp demand runs at tens of blocks
// per millisecond and a depth that grows in proportion to observed demand arrives too late to help.
// Warming a page is not free even when it is handed back promptly, so the supply is given up once an
// interval passes with no demand at all.
class WarmUpBlockProvider {
public:
    enum class Phase : uint8_t { Stopped, Armed, StandingDown };

    explicit WarmUpBlockProvider(MallocContent content)
        : m_content(content)
        , m_lock(Box<Lock>::create())
        , m_condition(AutomaticThreadCondition::create())
        , m_thread(adoptRef(*new WarmUpThread(Locker { *m_lock }, *this)))
    {
    }

    template<MallocContent content = MallocContent::GCCells>
    static WarmUpBlockProvider& singleton()
    {
        static LazyNeverDestroyed<WarmUpBlockProvider> provider;
        static std::once_flag flag;
        std::call_once(flag, [] {
            provider.construct(content);
        });
        return provider;
    }

    void* tryTake()
    {
        Locker locker { *m_lock };
        void* result = m_blocks.isEmpty() ? nullptr : m_blocks.takeLast();
        m_demandSinceRefill = true;
        m_demandSinceIdleCheck = true;
        // A miss means the mutator is about to take the very fault this exists to avoid, and it is
        // also the only thing that brings the helper back once it has shut itself down. While it is
        // standing down, a notify would only postpone the timeout that lifts the stand-down.
        if ((!result || isRunningLow()) && m_phase != Phase::StandingDown)
            m_condition->notifyOne(locker);
        return result;
    }

    unsigned blockCountForTesting()
    {
        Locker locker { *m_lock };
        return static_cast<unsigned>(m_blocks.size());
    }

private:
    // AutomaticThread has no voluntary temporary stop: PollResult::Stop is permanent, and start()
    // release-asserts that the thread is still running. So giving up after an allocation failure has
    // to be a wait that suppresses notifies, which is what leaves the idle timeout free to lift it.
    class WarmUpThread final : public AutomaticThread {
        WTF_MAKE_TZONE_ALLOCATED_INLINE(WarmUpThread);
        WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(WarmUpThread);
    public:
        WarmUpThread(const AbstractLocker& locker, WarmUpBlockProvider& provider)
            : AutomaticThread(locker, provider.m_lock, provider.m_condition.copyRef(), Seconds(Options::warmUpMarkedBlockIdleTimeout()))
            , m_provider(provider)
        {
        }

        ASCIILiteral name() const final { return "JSCWarmUp"_s; }
#if ENABLE(AOT)
        // Whoever finds no block here makes one itself.
        bool isOptional() const final { return true; }
#endif

    protected:
        void threadDidStart() final
        {
            Locker locker { *m_provider.m_lock };
            m_provider.m_phase = Phase::Armed;
        }

        PollResult poll(const AbstractLocker&) final
        {
            assertIsHeld(*m_provider.m_lock);
            if (m_provider.m_phase != Phase::Armed)
                return PollResult::Wait;
            // Topping the supply back up while demand is still arriving keeps it near its full depth
            // on a ramp, rather than letting it drain to the watermark first.
            if (m_provider.m_demandSinceRefill || m_provider.isRunningLow())
                return PollResult::Work;
            return PollResult::Wait;
        }

        WorkResult work() final
        {
            m_provider.refill();
            return WorkResult::Continue;
        }

        bool shouldSleep(const AbstractLocker&) final
        {
            assertIsHeld(*m_provider.m_lock);
            if (!std::exchange(m_provider.m_demandSinceIdleCheck, false))
                return true;
            m_provider.m_phase = Phase::Armed;
            return false;
        }

        void threadIsStopping(const AbstractLocker&) final
        {
            assertIsHeld(*m_provider.m_lock);
            // fastFree does not reach back into this lock, so it is safe to call with it held.
            m_provider.m_phase = Phase::Stopped;
            for (void* block : std::exchange(m_provider.m_blocks, { }))
                fastFree(block);
        }

    private:
        WarmUpBlockProvider& m_provider;
    };

    size_t targetDepth() WTF_REQUIRES_LOCK(*m_lock) { return m_phase == Phase::Armed ? Options::warmUpMarkedBlockCount() / (m_content == MallocContent::GCCells ? 1 : 2) : 0; }

    bool isRunningLow() WTF_REQUIRES_LOCK(*m_lock) { return m_blocks.size() * 4 < targetDepth(); }

    static void makeResident(void* block)
    {
        // One store per page is what takes the fault. Striding by the real page size rather than by
        // the smallest a supported system could have avoids repeating the store within a page.
        size_t pageSize = WTF::pageSize();
        ASSERT(!(MarkedBlock::blockSize % pageSize));
        auto bytes = unsafeMakeSpan(static_cast<volatile char*>(block), MarkedBlock::blockSize);
        for (size_t offset = 0; offset < bytes.size(); offset += pageSize)
            bytes[offset] = 0;
    }

    void refill()
    {
        size_t want;
        {
            Locker locker { *m_lock };
            m_demandSinceRefill = false;
            size_t target = targetDepth();
            want = target > m_blocks.size() ? target - m_blocks.size() : 0;
        }

        Vector<void*, 32> staging;
        bool exhausted = false;
        for (size_t i = 0; i < want; ++i) {
            void* block = tryAllocateBlock(m_content);
            if (!block) {
                exhausted = true;
                break;
            }
            makeResident(block);
            staging.append(block);
        }

        Locker locker { *m_lock };
        m_blocks.appendVector(WTF::move(staging));
        if (exhausted)
            m_phase = Phase::StandingDown;
    }

    const MallocContent m_content;
    const Box<Lock> m_lock;
    const Ref<AutomaticThreadCondition> m_condition;
    const Ref<WarmUpThread> m_thread;
    Vector<void*, 32> m_blocks WTF_GUARDED_BY_LOCK(*m_lock);
    Phase m_phase WTF_GUARDED_BY_LOCK(*m_lock) { Phase::Stopped };
    bool m_demandSinceRefill WTF_GUARDED_BY_LOCK(*m_lock) { false };
    bool m_demandSinceIdleCheck WTF_GUARDED_BY_LOCK(*m_lock) { false };
};

} // anonymous namespace

bool warmUpMarkedBlocksAreEnabledForTesting()
{
#if USE(LIBPAS)
    if (usesMarkedBlockHeap) {
        configurePrefaultSupply();
        return !!pas_prefault_supply_target;
    }
#endif
    return warmUpMarkedBlocksIsEnabled();
}

void didPassWarmUpStartThresholdInAnotherAllocator()
{
    s_isPastWarmUpStartThreshold.store(true, std::memory_order_relaxed);
}

unsigned warmUpMarkedBlockCountForTesting()
{
#if USE(LIBPAS)
    if (usesMarkedBlockHeap) {
        configurePrefaultSupply();
        return pas_prefault_supply_block_count();
    }
#endif
    return WarmUpBlockProvider::singleton().blockCountForTesting();
}

void setWarmUpMarkedBlockAllocationShouldFailForTesting(bool shouldFail)
{
#if USE(LIBPAS)
    if (usesMarkedBlockHeap) {
        // Read by the libpas filling thread, written here by whichever thread runs the test.
        __atomic_store_n(&pas_prefault_supply_allocation_should_fail_for_testing, shouldFail, __ATOMIC_RELAXED);
        return;
    }
#endif
    s_allocationFailsForTesting.store(shouldFail, std::memory_order_relaxed);
}

#else // ENABLE(MALLOC_HEAP_BREAKDOWN)

void configurePrefaultSupply() { }
void didPassWarmUpStartThresholdInAnotherAllocator() { }
bool warmUpMarkedBlocksAreEnabledForTesting() { return false; }
unsigned warmUpMarkedBlockCountForTesting() { return 0; }
void setWarmUpMarkedBlockAllocationShouldFailForTesting(bool) { }

#endif

FastMallocAlignedMemoryAllocator::FastMallocAlignedMemoryAllocator([[maybe_unused]] MallocContent content)
#if ENABLE(MALLOC_HEAP_BREAKDOWN)
    : m_heap("WebKit FastMallocAlignedMemoryAllocator")
#elif USE(MALLOC_CONTENT)
    : m_content(content)
#endif
{
}

FastMallocAlignedMemoryAllocator::~FastMallocAlignedMemoryAllocator() = default;

void* FastMallocAlignedMemoryAllocator::tryAllocateAlignedMemory(size_t alignment, size_t size)
{
#if ENABLE(MALLOC_HEAP_BREAKDOWN)
    return m_heap.memalign(alignment, size, true);
#else
    bool mayStartThread = true;
#if ENABLE(AOT)
    mayStartThread = !AOT::RuntimeHooks::isInNoHelperThreadsScope();
#endif

#if USE(LIBPAS)
    if (usesMarkedBlockHeap) {
        // freeAlignedMemory has only the pointer to go on, so it cannot tell which heap a block came
        // from. Serving some other shape from somewhere else would make the free path ambiguous.
        RELEASE_ASSERT(alignment == MarkedBlock::blockSize && size == MarkedBlock::blockSize);
        if (mayStartThread && warmUpMarkedBlocksIsEnabled() && isPastWarmUpStartThreshold()) {
            // The supply's target has to be in place before the first block is taken.
            configurePrefaultSupply();
            return marked_block_heap_try_allocate();
        }
        // The supply counts every request as demand and starts its thread for it, so a request that may
        // not start one, or that comes before the threshold, takes its block from the same heap directly.
        return marked_block_heap_try_allocate_without_supply();
    }
#endif

    // MarkedBlock::tryCreate is the only caller today and always asks for a block-shaped region.
    // The guard keeps a future caller of some other size from being handed a block.
    if (alignment == MarkedBlock::blockSize && size == MarkedBlock::blockSize && mayStartThread && warmUpMarkedBlocksIsEnabled() && isPastWarmUpStartThreshold()) {
#if USE(MALLOC_CONTENT)
        auto& provider = m_content == MallocContent::GCCells ? WarmUpBlockProvider::singleton() : WarmUpBlockProvider::singleton<MallocContent::GCAuxiliary>();
#else
        auto& provider = WarmUpBlockProvider::singleton();
#endif
        if (void* block = provider.tryTake())
            return block;
    }

#if USE(MALLOC_CONTENT)
    return WTF::tryFastAlignedMalloc(m_content, alignment, size);
#else
    return tryFastCompactAlignedMalloc(alignment, size);
#endif
#endif
}

void FastMallocAlignedMemoryAllocator::freeAlignedMemory(void* basePtr)
{
#if ENABLE(MALLOC_HEAP_BREAKDOWN)
    return m_heap.free(basePtr);
#elif USE(MALLOC_CONTENT)
    WTF::fastFree(m_content, basePtr);
#else
#if USE(LIBPAS)
    if (usesMarkedBlockHeap) {
        marked_block_heap_deallocate(basePtr);
        return;
    }
#endif
    fastFree(basePtr);
#endif
}

void FastMallocAlignedMemoryAllocator::dump(PrintStream& out) const
{
    out.print("FastMalloc");
}

void* FastMallocAlignedMemoryAllocator::tryAllocateMemory(size_t size)
{
#if ENABLE(MALLOC_HEAP_BREAKDOWN)
    return m_heap.malloc(size);
#elif USE(MALLOC_CONTENT)
    return WTF::tryFastMalloc(m_content, size);
#else
    return FastCompactMalloc::tryMalloc(size);
#endif
}

void FastMallocAlignedMemoryAllocator::freeMemory(void* pointer)
{
#if ENABLE(MALLOC_HEAP_BREAKDOWN)
    return m_heap.free(pointer);
#elif USE(MALLOC_CONTENT)
    WTF::fastFree(m_content, pointer);
#else
    FastCompactMalloc::free(pointer);
#endif
}

void* FastMallocAlignedMemoryAllocator::tryReallocateMemory(void* pointer, size_t size)
{
#if ENABLE(MALLOC_HEAP_BREAKDOWN)
    return m_heap.realloc(pointer, size);
#elif USE(MALLOC_CONTENT)
    return WTF::tryFastRealloc(m_content, pointer, size);
#else
    return FastCompactMalloc::tryRealloc(pointer, size);
#endif
}

} // namespace JSC
