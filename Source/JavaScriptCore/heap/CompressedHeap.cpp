/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "CompressedHeap.h"

#if ENABLE(COMPRESSED_HEAP)

#include "HeapInlines.h"
#include "JSCInlines.h"
#include <bmalloc/mimalloc.h>
#include <sys/mman.h>
#include <wtf/NeverDestroyed.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

namespace CompressedHeap {

static constexpr uintptr_t granule = 32 * MB;
static constexpr uintptr_t endOfHeap = 4 * GB - granule;

// The executable and the brk area, which the kernel puts at a random distance behind it, cut the range for cells in pieces.
static std::array<mi_heap_t*, 4> s_cellHeaps;
static mi_heap_t* s_largeButterflyHeap;

static bool tryReserve(uintptr_t start, uintptr_t end)
{
    void* result = mmap(std::bit_cast<void*>(start), end - start, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (result == std::bit_cast<void*>(start))
        return true;
    if (result != MAP_FAILED)
        munmap(result, end - start);
    return false;
}

static mi_heap_t* createHeap(uintptr_t start, uintptr_t end)
{
    mi_arena_id_t arena { };
    RELEASE_ASSERT(mi_manage_os_memory_ex(std::bit_cast<void*>(start), end - start, /* isCommitted */ true, /* isPinned */ false, /* isZero */ true, -1, /* isExclusive */ true, &arena));
    return mi_heap_new_in_arena(arena);
}

void initialize()
{
    RELEASE_ASSERT_WITH_MESSAGE(!Options::runsCompiledImage(), "Code that is compiled ahead of time assumes slots of 8 bytes");
    RELEASE_ASSERT(tryReserve(startOfStructures, endOfHeap));
    s_largeButterflyHeap = createHeap(startOfSmis, endOfHeap);

    // Every run of free granules below the Structures becomes a heap.
    size_t count = 0;
    for (uintptr_t end = startOfStructures; end > granule && count < s_cellHeaps.size();) {
        uintptr_t start = end;
        while (start > granule && tryReserve(start - granule, start))
            start -= granule;
        if (end - start > granule)
            s_cellHeaps[count++] = createHeap(start, end);
        end = start - granule;
    }
    RELEASE_ASSERT(count);
}

void* tryAllocate(size_t alignment, size_t size)
{
    for (mi_heap_t* heap : s_cellHeaps) {
        if (!heap)
            break;
        if (void* result = mi_heap_malloc_aligned(heap, size, alignment)) {
            RELEASE_ASSERT(std::bit_cast<uintptr_t>(result) + size <= startOfStructures);
            return result;
        }
    }
    return nullptr;
}

void* tryAllocateLargeButterfly(size_t size)
{
    void* result = mi_heap_malloc(s_largeButterflyHeap, size);
    RELEASE_ASSERT(std::bit_cast<uintptr_t>(result) < endOfHeap);
    return result;
}

void* tryReallocateLargeButterfly(void* pointer, size_t size)
{
    void* result = mi_heap_realloc(s_largeButterflyHeap, pointer, size);
    RELEASE_ASSERT(std::bit_cast<uintptr_t>(result) < endOfHeap);
    return result;
}

void free(void* pointer)
{
    mi_free(pointer);
}

} // namespace CompressedHeap

static constexpr uint32_t boxesPerChunk = 4096;
static constexpr uint32_t boxChunkSize = boxesPerChunk * sizeof(int64_t);

namespace {

class BoxChunkPool {
public:
    static BoxChunkPool& singleton()
    {
        static NeverDestroyed<BoxChunkPool> pool;
        return pool;
    }

    uint32_t take()
    {
        Locker locker { m_lock };
        if (!m_returned.isEmpty())
            return m_returned.takeLast();
        RELEASE_ASSERT_RESOURCE_AVAILABLE(m_next < CompressedHeap::startOfSmis, MemoryExhaustion, "Crash intentionally because memory is exhausted.");
        return std::exchange(m_next, m_next + boxChunkSize);
    }

    void giveBack(uint32_t start)
    {
        madvise(&NumberBoxSpace::contentsOf(start), boxChunkSize, MADV_DONTNEED);
        Locker locker { m_lock };
        m_returned.append(start);
    }

private:
    Lock m_lock;
    Vector<uint32_t> m_returned;
    // The marks come first.
    uint32_t m_next { CompressedHeap::startOfBoxes + (CompressedHeap::startOfSmis - CompressedHeap::startOfBoxes) / sizeof(int64_t) };
};

} // anonymous namespace

extern "C" {
REFERENCED_FROM_ASM constinit thread_local NumberBoxSpace* jscCurrentNumberBoxSpace = nullptr;
REFERENCED_FROM_ASM uint64_t jscAllocateNumberBoxSlow(int64_t encodedNumber, const JSCell* owner);
}

uint64_t jscAllocateNumberBoxSlow(int64_t encodedNumber, const JSCell* owner)
{
    return jscCurrentNumberBoxSpace->allocate(encodedNumber, owner);
}

static_assert(JSCell::cellStateOffset() == 7 && !static_cast<int>(CellState::PossiblyBlack));
__asm__(
    ".pushsection .text\n"
    ".balign 32\n"
    ".globl jscAllocateNumberBoxThunk\n"
    ".hidden jscAllocateNumberBoxThunk\n"
    ".type jscAllocateNumberBoxThunk, @function\n"
    "jscAllocateNumberBoxThunk:\n"
    "    pushq %rax\n"
    "    pushq %rcx\n"
    "    pushq %rdx\n"
    "    movq jscCurrentNumberBoxSpace@gottpoff(%rip), %rcx\n"
    "    movq %fs:(%rcx), %rcx\n"
    "    movq 32(%rsp), %rax\n"
    "    testq %rax, %rax\n"
    "    jz 1f\n"
    "    cmpb $0, 7(%rax)\n"
    "    je 3f\n"
    "    cmpb $0, 4(%rcx)\n"
    "    jne 3f\n"
    "1:  movl (%rcx), %eax\n"
    "    testl %eax, %eax\n"
    "    jz 3f\n"
    "    movl (%rax), %edx\n"
    "    movl %edx, (%rcx)\n"
    "    movq 40(%rsp), %rdx\n"
    "    movq %rdx, (%rax)\n"
    "2:  movq %rax, 40(%rsp)\n"
    "    popq %rdx\n"
    "    popq %rcx\n"
    "    popq %rax\n"
    "    ret $8\n"
    "3:  .irp r, rsi, rdi, r8, r9, r10, r11, rbx\n"
    "    pushq %\\r\n"
    "    .endr\n"
    "    movq 96(%rsp), %rdi\n"
    "    movq 88(%rsp), %rsi\n"
    "    movq %rsp, %rbx\n"
    "    andq $-16, %rsp\n"
    "    subq $256, %rsp\n"
    "    .irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15\n"
    "    movaps %xmm\\n, 16 * \\n(%rsp)\n"
    "    .endr\n"
    "    call jscAllocateNumberBoxSlow\n"
    "    .irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15\n"
    "    movaps 16 * \\n(%rsp), %xmm\\n\n"
    "    .endr\n"
    "    movq %rbx, %rsp\n"
    "    .irp r, rbx, r11, r10, r9, r8, rdi, rsi\n"
    "    popq %\\r\n"
    "    .endr\n"
    "    jmp 2b\n"
    ".size jscAllocateNumberBoxThunk, . - jscAllocateNumberBoxThunk\n"
    ".popsection\n"
);

NumberBoxSpace::NumberBoxSpace(Heap& heap)
    : m_heap(heap)
{
    static_assert(!OBJECT_OFFSETOF(NumberBoxSpace, m_freeList) && OBJECT_OFFSETOF(NumberBoxSpace, m_isMarking) == 4);
}

NumberBoxSpace::~NumberBoxSpace()
{
    for (auto& chunk : m_chunks) {
        std::ranges::fill(chunk.marks(), Mark::Free);
        BoxChunkPool::singleton().giveBack(chunk.start);
    }
}

auto NumberBoxSpace::Chunk::marks() const -> std::span<Mark>
{
    return { &markOf(start), boxesPerChunk };
}

NumberBoxSpace* NumberBoxSpace::setCurrent(NumberBoxSpace* space)
{
    return std::exchange(jscCurrentNumberBoxSpace, space);
}

uint32_t NumberBoxSpace::allocate(int64_t encodedNumber, const JSCell* owner)
{
    ASSERT(JSValue::decode(encodedNumber).isNumber());
    ASSERT(!owner || owner->heap() == &m_heap);
    if (!m_freeList) [[unlikely]]
        refill();
    uint32_t box = m_freeList;
    m_freeList = static_cast<uint32_t>(std::exchange(contentsOf(box), encodedNumber));
    if (owner) {
        // The box is not in its slot yet, so a marker that answered a barrier now would miss it.
        if (m_isMarking)
            mark(box);
        else
            m_heap.writeBarrier(owner);
    }
    WTF::storeStoreFence();
    return box;
}

uint32_t NumberBoxSpace::allocateWithoutOwner(int64_t encodedNumber)
{
    uint32_t box = jscCurrentNumberBoxSpace->allocate(encodedNumber, nullptr);
    markOf(box) = Mark::Pinned;
    return box;
}

NEVER_INLINE void NumberBoxSpace::refill()
{
    // Boxes that were allocated since the last collection have no mark, so no chunk is taken twice in a cycle.
    while (m_nextChunk < m_chunks.size() && m_chunks[m_nextChunk].liveCount > boxesPerChunk * 3 / 4)
        ++m_nextChunk;
    if (m_nextChunk == m_chunks.size())
        m_chunks.append(Chunk { BoxChunkPool::singleton().take() });
    Chunk& chunk = m_chunks[m_nextChunk++];
    chunk.wasAllocatedFrom = true;

    uint32_t start = chunk.start;
    int64_t* boxes = &contentsOf(start);
    uint32_t head = 0;
    if (!chunk.liveCount) {
        for (size_t i = 0; i < boxesPerChunk; ++i)
            boxes[i] = start + (i + 1) * sizeof(int64_t);
        boxes[boxesPerChunk - 1] = 0;
        head = start;
    } else {
        const Mark* marks = chunk.marks().data();
        for (uint32_t i = boxesPerChunk; i--;) {
            if (marks[i] == Mark::Free)
                boxes[i] = std::exchange(head, start + i * sizeof(int64_t));
        }
    }
    RELEASE_ASSERT(head);
    m_freeList = head;

    size_t bytes = (boxesPerChunk - chunk.liveCount) * sizeof(int64_t);
    m_bytesAllocatedThisCycle += bytes;
    m_heap.m_hasAllocatedSinceLastCollection = true;
    m_heap.m_nonOversizedBytesAllocatedThisCycle += bytes;

    // A loop that allocates nothing but boxes never comes to a place that collects.
    if (isOverdue()) [[unlikely]]
        m_heap.vm().traps().fireTrap(VMTraps::NeedNumberBoxCollection);
}

bool NumberBoxSpace::isOverdue() const
{
    return m_bytesAllocatedThisCycle > std::clamp<size_t>(2 * m_heap.m_maxEdenSize, 32 * MB, 96 * MB);
}

void NumberBoxSpace::collectIfOverdue()
{
    if (isOverdue() && !m_heap.isDeferred())
        m_heap.collectSync();
}

void NumberBoxSpace::beginMarking(bool isFull)
{
    m_isMarking = true;
    if (!isFull)
        return;
    for (auto& chunk : m_chunks) {
        for (auto& mark : chunk.marks())
            mark = mark == Mark::Live ? Mark::LiveBeforeThisCollection : mark == Mark::Pinned ? Mark::PinnedBeforeThisCollection : Mark::Free;
    }
}

size_t NumberBoxSpace::endMarking(bool isFull)
{
    size_t count = 0;
    size_t unreachedCount = 0;
    m_chunks.removeAllMatching([&](Chunk& chunk) {
        bool wasAllocatedFrom = std::exchange(chunk.wasAllocatedFrom, false);
        if (isFull) {
            chunk.liveCount = 0;
            for (auto& mark : chunk.marks()) {
                unreachedCount += mark == Mark::PinnedBeforeThisCollection;
                mark = mark == Mark::LiveBeforeThisCollection ? Mark::Free : mark == Mark::PinnedBeforeThisCollection ? Mark::Live : mark;
            }
        }
        if (isFull || wasAllocatedFrom) {
            uint16_t liveCount = 0;
            for (auto mark : chunk.marks())
                liveCount += mark != Mark::Free;
            count += liveCount - std::exchange(chunk.liveCount, liveCount);
        }
        if (!isFull || chunk.liveCount || wasAllocatedFrom)
            return false;
        BoxChunkPool::singleton().giveBack(chunk.start);
        return true;
    });
    m_isMarking = false;
    m_freeList = 0;
    m_nextChunk = 0;
    m_bytesAllocatedThisCycle = 0;

    // What only its pin kept is mostly garbage. Counted as live, it would let the heap grow, and so pin more the next time.
    size_t bytes = (count - unreachedCount) * sizeof(int64_t);
    // The heap may be allowed to grow by more than the whole range for boxes before it asks for a full collection itself.
    m_bytesPromotedSinceFullCollection = isFull ? 0 : m_bytesPromotedSinceFullCollection + bytes;
    if (m_bytesPromotedSinceFullCollection > 96 * MB)
        m_heap.m_shouldDoFullCollection = true;
    return bytes;
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

#endif // ENABLE(COMPRESSED_HEAP)
