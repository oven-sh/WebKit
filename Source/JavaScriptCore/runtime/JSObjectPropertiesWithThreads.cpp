/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "JSObject.h"

#include "JSCInlines.h"

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

namespace {

// "Named properties" in docs/Threads.md says why this is enough.
struct UnlockedLookup {
    // False if it takes the lock to tell.
    ALWAYS_INLINE bool run(VM& vm, const JSObject* object, PropertyName name)
    {
        // Who holds the lock may have marked a lazy property as made, and not stored it yet.
        structure = WTF::opaque(structureIfUnlocked(object));
        if (!structure || structure->isDictionary() || structure->isCompiledStructure())
            return false;
        WTF::loadLoadFence();
        offset = structure->getForLockedObject(vm, name, attributes);
        if (!isValidOffset(offset))
            return true;
        if (isInlineOffset(offset))
            value = object->inlineStorageUnsafe()[offsetInInlineStorage(offset)].get();
        else
            value = const_cast<JSObject*>(object)->butterflyWithoutLock()->propertyStorage()[offsetInOutOfLineStorage(offset)].get();
        ensureStillAliveHere(structure);
        return structureIfUnlocked(object) == structure;
    }

    // The lock first: a writer that has come and gone by then has left its structure.
    static ALWAYS_INLINE Structure* structureIfUnlocked(const JSObject* object)
    {
        WTF::loadLoadFence();
        if (ThreadLocks::wordOf(object).load(std::memory_order_acquire) & ThreadLocks::heldBit)
            return nullptr;
        return object->structure();
    }

    Structure* structure { nullptr };
    PropertyOffset offset { invalidOffset };
    unsigned attributes { 0 };
    JSValue value;
};

} // anonymous namespace

bool JSObject::getOwnNonIndexPropertySlotWithThreads(VM& vm, PropertyName name, PropertySlot& slot)
{
    if (UnlockedLookup lookup; lookup.run(vm, this, name)) {
        if (!lookup.value) {
            if (!TypeInfo::hasStaticPropertyTable(inlineTypeFlags()))
                return false;
        } else if (!(lookup.attributes & PropertyAttribute::AccessorOrCustomAccessorOrValue)) {
            slot.setValue(this, lookup.attributes, lookup.value, lookup.offset);
            return true;
        }
    }
    SharedCellLocker locker { this };
    return getOwnNonIndexPropertySlotImpl<false>(vm, structure(), name, slot, nullptr);
}

JSValue JSObject::getDirectWithThreads(VM& vm, PropertyName name, unsigned* attributesOrNull) const
{
    UnlockedLookup lookup;
    if (!lookup.run(vm, this, name)) {
        SharedCellLocker locker { this };
#if ENABLE(AOT)
        if (structure()->isCompiledStructure())
            return getDirectFromCompiledObject(vm, name, attributesOrNull);
#endif
        PropertyOffset offset = structure()->getForLockedObject(vm, name, lookup.attributes);
        lookup.value = isValidOffset(offset) ? getDirect(offset) : JSValue();
    }
    if (lookup.value && attributesOrNull)
        *attributesOrNull = lookup.attributes;
    return lookup.value;
}

JSValue JSCell::fastGetOwnPropertyWithThreads(VM& vm, PropertyName name)
{
    if (!isObject())
        return { };
    // The property may have become an accessor since the caller looked at the structure.
    unsigned attributes = 0;
    JSValue value = asObject(this)->getDirect(vm, name, attributes);
    return attributes & PropertyAttribute::AccessorOrCustomAccessorOrValue ? JSValue() : value;
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
