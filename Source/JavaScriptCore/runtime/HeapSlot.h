/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/CompressedHeap.h>
#include <JavaScriptCore/JSCJSValue.h>
#include <JavaScriptCore/WriteBarrier.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

// For what aot/ assumes of the heap. It is compiled with ENABLE(COMPRESSED_HEAP), but CompressedHeap::initialize() does not let it run.
#if ENABLE(COMPRESSED_HEAP)
#define STATIC_ASSERT_UNCOMPRESSED_LAYOUT(...) static_assert(true)
#else
#define STATIC_ASSERT_UNCOMPRESSED_LAYOUT(...) static_assert(__VA_ARGS__)
#endif

namespace JSC {

#if ENABLE(COMPRESSED_HEAP)

static constexpr bool isHeapCompressed = true;
using HeapSlotBits = uint32_t;

// A property, a closure variable, or an element that is not of Int32Shape or DoubleShape.
//
// Machine code overwrites the box of a property or a closure variable in place. The bits of such a slot may be moved, but
// a copy has to go through get() and set(), or be followed by unshareBoxes(). Elements never do that, and may share boxes.
class HeapSlot {
public:
    static ALWAYS_INLINE JSValue decompress(uint32_t bits)
    {
        if (!CompressedHeap::isNumber(bits))
            return JSValue::decode(bits);
        if (CompressedHeap::isSmi(bits)) [[likely]]
            return JSValue::decode(JSValue::NumberTag | (bits - CompressedHeap::smiBias));
        return JSValue::decode(NumberBoxSpace::contentsOf(bits));
    }

    // Nothing for a number that needs a box.
    static ALWAYS_INLINE std::optional<uint32_t> tryCompress(JSValue value)
    {
        uint32_t bits = static_cast<uint32_t>(JSValue::encode(value));
        if (!value.isNumber()) {
            ASSERT(JSValue::encode(value) < CompressedHeap::startOfBoxes);
            return bits;
        }
        bits += CompressedHeap::smiBias;
        if (value.isInt32() && CompressedHeap::isSmi(bits)) [[likely]]
            return bits;
        return std::nullopt;
    }

    ALWAYS_INLINE JSValue get() const { return decompress(m_bits); }
    inline void set(VM&, const JSCell* owner, JSValue); // Defined in WriteBarrierInlines.h
    ALWAYS_INLINE void setWithoutWriteBarrier(JSValue value)
    {
        auto bits = tryCompress(value);
        m_bits = bits ? *bits : NumberBoxSpace::allocateWithoutOwner(JSValue::encode(value));
    }
    void setStartingValue(JSValue value) { setWithoutWriteBarrier(value); }
    void clear() { m_bits = JSValue::ValueEmpty; }
    void setUndefined() { m_bits = JSValue::ValueUndefined; }

    bool isNumber() const { return CompressedHeap::isNumber(m_bits); }
    bool isInt32() const { return get().isInt32(); }
    bool isBox() const { return CompressedHeap::isBox(m_bits); }
    explicit operator bool() const { return m_bits; }

    template<typename Functor>
    static ALWAYS_INLINE void visit(const HeapSlot* slots, size_t count, const Functor& visitCell)
    {
        for (size_t i = 0; i < count; ++i) {
            uint32_t bits = *static_cast<const volatile uint32_t*>(&slots[i].m_bits);
            if (static_cast<int32_t>(bits) > JSValue::ValueUndefined)
                visitCell(std::bit_cast<JSCell*>(static_cast<uintptr_t>(bits)));
            else if (CompressedHeap::isBox(bits))
                NumberBoxSpace::mark(bits);
        }
    }

private:
    uint32_t m_bits;
};
using HeapSlotBase = HeapSlot;

// An element of Int32Shape.
class Int32Slot {
public:
    ALWAYS_INLINE JSValue get() const
    {
        uint32_t bits = m_bits;
        return JSValue::decode(bits ? JSValue::NumberTag | (bits ^ CompressedHeap::int32Hole) : 0);
    }
    ALWAYS_INLINE void setWithoutWriteBarrier(JSValue value)
    {
        if (!value)
            return clear();
        m_bits = value.asInt32() ^ CompressedHeap::int32Hole;
        RELEASE_ASSERT(m_bits);
    }
    void set(VM&, const JSCell*, JSValue value) { setWithoutWriteBarrier(value); }
    void setStartingValue(JSValue value) { setWithoutWriteBarrier(value); }
    void clear() { m_bits = 0; }
    explicit operator bool() const { return m_bits; }

private:
    uint32_t m_bits;
};

ALWAYS_INLINE bool fitsInt32Shape(JSValue value) { return value.isInt32() && value.asInt32() != CompressedHeap::int32Hole; }

// A pointer to a cell or a butterfly.
template<typename T>
class CompressedPtr {
public:
    CompressedPtr() = default;
    CompressedPtr(T* pointer)
        : m_bits(static_cast<uint32_t>(std::bit_cast<uintptr_t>(pointer)))
    {
        ASSERT(m_bits == std::bit_cast<uintptr_t>(pointer));
    }
    operator T*() const { return std::bit_cast<T*>(static_cast<uintptr_t>(m_bits)); }
    T* operator->() const { return *this; }

private:
    uint32_t m_bits;
};

template<typename T>
struct HeapPtrTraits {
    using StorageType = CompressedPtr<T>;
    static ALWAYS_INLINE T* exchange(StorageType& storage, T* pointer) { return std::exchange(storage, StorageType(pointer)); }
    static ALWAYS_INLINE T* unwrap(StorageType storage) { return storage; }
};
template<typename T> using HeapPtr = CompressedPtr<T>;

#else

static constexpr bool isHeapCompressed = false;
using HeapSlotBits = EncodedJSValue;
using HeapSlot = WriteBarrier<Unknown>;
using HeapSlotBase = WriteBarrierBase<Unknown>;
using Int32Slot = WriteBarrier<Unknown>;
template<typename T> using HeapPtrTraits = RawPtrTraits<T>;
template<typename T> using HeapPtr = T*;

ALWAYS_INLINE bool fitsInt32Shape(JSValue value) { return value.isInt32(); }

#endif // ENABLE(COMPRESSED_HEAP)

static constexpr unsigned logOfHeapSlotSize = isHeapCompressed ? 2 : 3;
static constexpr unsigned heapSlotsPerWord = sizeof(uint64_t) / sizeof(HeapSlot);
static_assert(sizeof(HeapSlot) == 1 << logOfHeapSlotSize && sizeof(Int32Slot) == sizeof(HeapSlot));

ALWAYS_INLINE Int32Slot* asInt32Slots(HeapSlot* slots) { return std::bit_cast<Int32Slot*>(slots); }
ALWAYS_INLINE const Int32Slot* asInt32Slots(const HeapSlot* slots) { return std::bit_cast<const Int32Slot*>(slots); }

inline void unshareBoxes(VM&, const JSCell* owner, HeapSlotBase*, size_t count); // Defined in WriteBarrierInlines.h

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
