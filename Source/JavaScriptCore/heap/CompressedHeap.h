/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(COMPRESSED_HEAP)

#include <JavaScriptCore/JSExportMacros.h>
#include <wtf/Noncopyable.h>
#include <wtf/Vector.h>

namespace JSC {

class Heap;
class JSCell;

// See CompressedHeap.md.
//
//                            as an address               as the 32 bits of a HeapSlot
//   0x00000000..0x6fffffff   cells, small butterflies    the JSValue with the same bits
//   0x70000000..0x7fffffff   Structures                  the JSValue with the same bits
//   0x80000000..0x9fffffff   number boxes, their marks   the JSValue in the box at this address
//   0xa0000000..0xffffffff   large butterflies           the integer (bits - smiBias)
namespace CompressedHeap {

static constexpr uint32_t startOfStructures = 0x70000000;
static constexpr uint32_t startOfBoxes = 0x80000000;
static constexpr uint32_t startOfSmis = 0xa0000000;
static constexpr uint32_t smiBias = 0xc0000000;

// An element of an Int32Shape array is (value ^ int32Hole), so that holes are zero. This one integer cannot be such an element.
#if defined(COMPRESSED_HEAP_INT32_HOLE_FOR_TESTING)
static constexpr int32_t int32Hole = COMPRESSED_HEAP_INT32_HOLE_FOR_TESTING;
#else
static constexpr int32_t int32Hole = 0x6ead5b38;
#endif

constexpr bool isNumber(uint32_t bits) { return bits >= startOfBoxes; }
constexpr bool isSmi(uint32_t bits) { return bits >= startOfSmis; }
constexpr bool isBox(uint32_t bits) { return static_cast<int32_t>(bits) < static_cast<int32_t>(startOfSmis); }

void initialize();
void* tryAllocate(size_t alignment, size_t);
void* tryAllocateLargeButterfly(size_t);
void* tryReallocateLargeButterfly(void*, size_t);
void free(void*);

} // namespace CompressedHeap

// A box is an EncodedJSValue and nothing else. Allocating one never collects, so any store may do it.
class NumberBoxSpace {
    WTF_MAKE_NONCOPYABLE(NumberBoxSpace);
public:
    explicit NumberBoxSpace(Heap&);
    ~NumberBoxSpace();

    static int64_t& contentsOf(uint32_t box) { return *std::bit_cast<int64_t*>(static_cast<uintptr_t>(box)); }
    static void mark(uint32_t box) { markOf(box) = Mark::Live; }

    // Runs the write barrier of the owner. Null stands for an owner that was allocated since the last point at which a collection could start.
    JS_EXPORT_PRIVATE uint32_t allocate(int64_t encodedNumber, const JSCell* owner);
    // For a slot whose owner is unknown or not made yet. The box outlives the next full collection whether or not it is reachable.
    JS_EXPORT_PRIVATE static uint32_t allocateWithoutOwner(int64_t encodedNumber);

    static NumberBoxSpace* setCurrent(NumberBoxSpace*);
    uint32_t* addressOfFreeList() { return &m_freeList; }

    void beginMarking(bool isFull);
    // Returns the bytes that this collection found live: all of them if it is full, else those not counted before.
    size_t endMarking(bool isFull);
    void collectIfOverdue();

private:
    enum class Mark : uint8_t { Free, Live, LiveBeforeThisCollection, Pinned, PinnedBeforeThisCollection };
    static Mark& markOf(uint32_t box) { return *std::bit_cast<Mark*>(static_cast<uintptr_t>(CompressedHeap::startOfBoxes + (box - CompressedHeap::startOfBoxes) / sizeof(int64_t))); }

    struct Chunk {
        std::span<Mark> marks() const;

        uint32_t start;
        uint32_t liveCount { 0 };
        bool wasAllocatedFrom { false };
    };

    void refill();
    bool isOverdue() const;

    // jscAllocateNumberBoxThunk reads the first two.
    uint32_t m_freeList { 0 };
    bool m_isMarking { false };
    Heap& m_heap;
    Vector<Chunk> m_chunks;
    size_t m_nextChunk { 0 };
    size_t m_bytesAllocatedThisCycle { 0 };
    size_t m_bytesPromotedSinceFullCollection { 0 };
};

// NumberBoxSpace::allocate() for machine code: push the number, push the owner, call, pop the box. Preserves all registers.
extern "C" void jscAllocateNumberBoxThunk();

} // namespace JSC

#endif // ENABLE(COMPRESSED_HEAP)
