/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "JSObject.h"

#include "AOTOwnership.h"
#include "JSCInlines.h"
#include "PropertyNameArray.h"
#include "StableSlots.h"
#include "VMGroup.h"

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

namespace {

// An object's indexing byte, type and flags at one instant. "Elements" in docs/Threads.md says why comparing two is enough.
class ElementsHeader {
public:
    ALWAYS_INLINE explicit ElementsHeader(const JSObject* object)
        : m_object(object)
        , m_bits(load())
    {
    }

    IndexingType shape() const { return m_bits & IndexingShapeMask; }

    // Null if it takes the lock to use it.
    ALWAYS_INLINE const Butterfly* tryLoadButterfly() const
    {
        if ((m_bits & (ThreadLocks::heldBit | elementsMayMoveBit)) || shape() == NoIndexingShape || shape() > ContiguousShape)
            return nullptr;
        const Butterfly* butterfly = const_cast<JSObject*>(m_object)->butterflyWithoutLock();
        return isCurrent() ? butterfly : nullptr;
    }

    ALWAYS_INLINE bool isCurrent() const
    {
        WTF::loadLoadFence();
        return load() == m_bits;
    }

private:
    static_assert(JSCell::typeInfoFlagsOffset() == JSCell::indexingTypeAndMiscOffset() + 2 && JSCell::cellStateOffset() == JSCell::indexingTypeAndMiscOffset() + 3);
    static constexpr uint32_t elementsMayMoveBit = TypeInfoPerCellBit << 16;
    static constexpr uint32_t ignoredBits = 0xffu << 24 | ThreadLocks::sharedBit;

    ALWAYS_INLINE uint32_t load() const
    {
        return WTF::atomicLoad<MemoryOrder::Acquire>(std::bit_cast<uint32_t*>(&ThreadLocks::wordOf(m_object))) & ~ignoredBits;
    }

    const JSObject* m_object;
    uint32_t m_bits;
};

ALWAYS_INLINE unsigned loadPublicLength(const Butterfly* butterfly)
{
    return WTF::atomicLoad<MemoryOrder::Relaxed>(std::bit_cast<uint32_t*>(std::bit_cast<uintptr_t>(butterfly) + Butterfly::offsetOfPublicLength()));
}

ALWAYS_INLINE std::optional<JSValue> tryLoadElement(const JSObject* object, unsigned index)
{
    ElementsHeader header(object);
    if (header.shape() <= UndecidedShape)
        return JSValue();
    const Butterfly* butterfly = header.tryLoadButterfly();
    if (!butterfly || index >= loadPublicLength(butterfly))
        return std::nullopt;
    WTF::loadLoadFence();
    EncodedJSValue bits = WTF::atomicLoad<MemoryOrder::Relaxed>(std::bit_cast<EncodedJSValue*>(butterfly) + index);
    if (!header.isCurrent() || index >= loadPublicLength(butterfly))
        return std::nullopt;

    // A hole can be from the middle of another thread's operation.
    if (header.shape() == DoubleShape) {
        double number = std::bit_cast<double>(bits);
        if (number != number)
            return std::nullopt;
        return JSValue(JSValue::EncodeAsDouble, number);
    }
    JSValue value = JSValue::decode(bits);
    if (header.shape() == Int32Shape ? !value.isInt32() : !value)
        return std::nullopt;
    return value;
}

} // anonymous namespace

void JSObject::willMoveElements()
{
    if (threadsEnabled()) [[unlikely]]
        setPerCellBit(true);
}

// Threads read named properties without the lock, at offsets that they have cached, so only those of an uncacheable dictionary can move.
bool JSObject::tryPrepareToMoveHeaderWithThreads(VM& vm)
{
    Structure* structure = this->structure();
    if (!structure->outOfLineCapacity())
        return true;

    constexpr unsigned lengthAtWhichLookupsCostLessThanMovingElements = 1024;
    bool needsConversion = !structure->isUncacheableDictionary();
    if (needsConversion && (butterfly()->publicLength() < lengthAtWhichLookupsCostLessThanMovingElements || structure->isCompiledStructure()))
        return false;

    // Compiled code does not look at the holder again after it has loaded an inherited value or that of a private name.
    if (structure->mayBePrototype())
        return false;
    bool hasPrivateName = false;
    structure->forEachProperty(vm, [&](const PropertyTableEntry& entry) {
        hasPrivateName = PropertyName(entry.key()).isPrivateName();
        return !hasPrivateName;
    });
    if (hasPrivateName)
        return false;

    if (needsConversion)
        convertToUncacheableDictionary(vm);
    // Optimized code never looks again, but keeps no structure beyond a poll.
    return !threadsUseJIT() || !Options::useDFGJIT() || !vm.group()->hasThreads() || vm.groupMember()->retiredSlots->haveAllThreadsSeen(vm, this->structure());
}

unsigned JSObject::getArrayLengthWithThreads() const
{
    ElementsHeader header(this);
    if (header.shape() == NoIndexingShape)
        return 0;
    if (const Butterfly* butterfly = header.tryLoadButterfly()) [[likely]]
        return loadPublicLength(butterfly);
    AOT::Ownership::OneElementLocker locker { this };
    return butterfly()->publicLength();
}

size_t JSObject::tryCopyContiguousElementsWithoutLock(size_t start, std::span<EncodedJSValue> copy) const
{
    ElementsHeader header(this);
    const Butterfly* butterfly = header.shape() == ContiguousShape ? header.tryLoadButterfly() : nullptr;
    size_t length = butterfly ? loadPublicLength(butterfly) : 0;
    if (start >= length)
        return 0;
    WTF::loadLoadFence();
    size_t count = std::min(copy.size(), length - start);
    for (size_t i = 0; i < count; ++i)
        copy[i] = WTF::atomicLoad<MemoryOrder::Relaxed>(std::bit_cast<EncodedJSValue*>(butterfly) + start + i);
    return header.isCurrent() && start + count <= loadPublicLength(butterfly) ? count : 0;
}

std::optional<JSValue> JSObject::tryGetElementWithoutLock(unsigned index) const
{
    return tryLoadElement(this, index);
}

JSValue JSObject::tryGetIndexQuicklyWithThreads(unsigned index, ArrayProfile* arrayProfile) const
{
    if (isTypedArrayType(type()))
        return canGetIndexQuicklyForTypedArray(index) ? getIndexQuicklyForTypedArray(index, arrayProfile) : JSValue();
    if (auto element = tryLoadElement(this, index)) [[likely]]
        return *element;
    AOT::Ownership::OneElementLocker locker { this };
    return tryGetIndexQuicklyImpl(index, arrayProfile);
}

bool JSObject::tryOverwriteElement(VM& vm, unsigned index, JSValue value)
{
    AOT::Ownership::OneElementLocker locker { this };
    IndexingType mode = indexingMode();
    if (!hasIndexedProperties(mode) || isCopyOnWrite(mode) || ThreadLocks::isBorrowedForReading(ThreadLocks::wordOf(this)))
        return false;
    // The lender may have copied the elements already.
    if (cellLock().isLocked() && ThreadLocks::isBorrowedForReading(ThreadLocks::wordOf(this))) [[unlikely]]
        return false;
    Butterfly* butterfly = this->butterfly();
    if (index >= butterfly->publicLength())
        return false;

    EncodedJSValue bits = JSValue::encode(value);
    EncodedJSValue* elements = butterfly->indexingPayload<EncodedJSValue>();
    switch (mode & IndexingShapeMask) {
    case UndecidedShape:
        return false;
    case Int32Shape:
        if (!value.isInt32())
            return false;
        break;
    case DoubleShape:
        if (!value.isNumber() || std::isnan(value.asNumber()))
            return false;
        bits = std::bit_cast<EncodedJSValue>(value.asNumber());
        break;
    case ContiguousShape:
        break;
    default:
        // An ArrayStorage counts its values.
        elements = std::bit_cast<EncodedJSValue*>(&butterfly->arrayStorage()->m_vector[0]);
        if (index >= butterfly->vectorLength() || !WTF::atomicLoad<MemoryOrder::Relaxed>(elements + index))
            return false;
        break;
    }
    WTF::atomicStore<MemoryOrder::Release>(elements + index, bits);
    locker.unlockEarly();
    vm.writeBarrier(this, value);
    return true;
}

bool JSObject::trySetIndexQuicklyWithThreads(VM& vm, unsigned index, JSValue value, ArrayProfile* arrayProfile)
{
    ElementsHeader header(this);
    if (header.shape() == NoIndexingShape)
        return trySetIndexQuicklyForTypedArray(index, value, arrayProfile);

    const Butterfly* butterfly = header.tryLoadButterfly();
    bool appends = butterfly && index >= loadPublicLength(butterfly);
    if (!appends && tryOverwriteElement(vm, index, value))
        return true;
    CellLocker locker { this };
    // The interpreter cannot lock an array that has an owner, and then has not noted this.
    if (arrayProfile && !butterfly && index >= getVectorLength())
        arrayProfile->setOutOfBounds();
    return trySetIndexQuicklyImpl(vm, index, value, arrayProfile);
}

bool JSObject::putDirectIndexWithThreads(JSGlobalObject* globalObject, unsigned index, JSValue value, unsigned attributes, PutDirectIndexMode mode)
{
#if ENABLE(AOT)
    if (auto* words = attributes ? nullptr : AOT::Ownership::tryBeginSectionAsOwner(this)) {
        Butterfly* butterfly = indexingMode() == ArrayWithContiguous ? butterflyWithoutLock() : nullptr;
        const bool fits = butterfly && index < butterfly->vectorLength();
        if (fits) [[likely]] {
            WTF::atomicStore<MemoryOrder::Release>(butterfly->indexingPayload<EncodedJSValue>() + index, JSValue::encode(value));
            if (index >= butterfly->publicLength()) {
                WTF::storeStoreFence();
                butterfly->setPublicLength(index + 1);
            }
        }
        AOT::Ownership::endSection(*words);
        if (fits) [[likely]]
            return true;
    }
#endif
    CellLocker locker { this };
    return putDirectIndexImpl(globalObject, index, value, attributes, mode);
}

// Under the caller's SharedCellLocker other threads fill holes, but make none. So if a second pass finds no more elements than the
// first, there was an instant at which the object had exactly those.
void JSObject::getDenseIndicesWithThreads(JSGlobalObject* globalObject, PropertyNameArrayBuilder& names, DontEnumPropertiesMode mode)
{
    unsigned length = butterfly()->publicLength();
    Vector<unsigned, 32> indices;
    for (unsigned i = 0; i < length; ++i) {
        if (tryGetIndexQuicklyImpl(i, nullptr))
            indices.append(i);
    }
    WTF::loadLoadFence();
    if (indices.size() != length && indices.size() != countElements()) [[unlikely]] {
        CellLocker locker { this };
        getOwnIndexedPropertyNames(globalObject, names, mode);
        return;
    }
    for (unsigned index : indices)
        names.add(index);
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
