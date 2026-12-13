/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "JSObject.h"

#include "AOTObject.h"
#include "JSCInlines.h"
#include "VMEntryScopeInlines.h"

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

// After a miss, `prototype` is the one that was stored in the object at that moment, or a later one if the lookup ran JavaScript.
ALWAYS_INLINE bool findOwnPropertyOrPrototype(VM& vm, JSObject* object, JSValue& prototype, const auto& findOwnProperty)
{
    // The lookup may collect after another thread has replaced the structure. The collector does not see a StructureID.
    Structure* structure = WTF::opaque(object->structure());
    // A compiled or poly proto object can have had another prototype between two loads of the same structure.
    if (!structure->isCompiledStructure()) [[likely]] {
        VMEntryObserver observer(vm);
        WTF::loadLoadFence();
        if (findOwnProperty())
            return true;
        WTF::loadLoadFence();
        if (object->structure() == structure && structure->hasMonoProto()) [[likely]] {
            prototype = structure->storedPrototype();
            return false;
        }
        // The program would see a second lookup.
        if (observer.didEnter() || object->type() == ProxyObjectType || vm.exceptionForInspection()) {
            prototype = object->getPrototypeDirect();
            return false;
        }
    }
#if ENABLE(AOT)
    SharedCellLocker locker { AOT::cellToLock(object) };
#else
    SharedCellLocker locker { object };
#endif
    if (findOwnProperty())
        return true;
    prototype = object->getPrototypeDirect();
    return false;
}

template<typename Key>
ALWAYS_INLINE bool findPropertyThroughMethodTables(JSGlobalObject* globalObject, JSObject* base, Key key, PropertySlot& slot)
{
    assumeThreadsEnabledIs<true>();
    constexpr bool isIndex = std::is_same_v<Key, unsigned>;
    VM& vm = getVM(globalObject);
    auto scope = DECLARE_THROW_SCOPE(vm);
    for (JSObject* object = base;;) {
        JSValue prototype;
        bool usedMethodTable = false;
        bool isDone = findOwnPropertyOrPrototype(vm, object, prototype, [&] ALWAYS_INLINE_LAMBDA {
            bool hasSlot;
            if constexpr (isIndex)
                hasSlot = object->methodTable()->getOwnPropertySlotByIndex(object, globalObject, key, slot);
            else if (TypeInfo::overridesGetOwnPropertySlot(object->inlineTypeFlags()))
                hasSlot = object->methodTable()->getOwnPropertySlot(object, globalObject, key, slot);
            else
                return object->getOwnNonIndexPropertySlot(vm, object->structure(), key, slot);
            usedMethodTable = true;
            return hasSlot || scope.exception();
        });
        if (usedMethodTable)
            RETURN_IF_EXCEPTION(scope, false);
        if (isDone)
            return true;
        if (slot.isVMInquiry() && slot.isTaintedByOpaqueObject()) [[unlikely]]
            return false;
        if (object->type() == ProxyObjectType && slot.internalMethodType() == PropertySlot::InternalMethodType::HasProperty)
            return false;
        if (isTypedArrayType(object->type())) {
            if constexpr (isIndex) {
                if (key >= uncheckedDowncast<JSArrayBufferView>(object)->length())
                    return false;
            } else if (isCanonicalNumericIndexString(key.uid()))
                return false;
        }
        bool asksObject = TypeInfo::overridesGetPrototype(object->inlineTypeFlags()) && !slot.isVMInquiry();
#if ENABLE(AOT)
        if (!isIndex && asksObject && vm.hasCompiledCode())
            asksObject = !AOT::PropertyWalk::isOrdinaryPrototypeChain(base, object);
#endif
        if (asksObject) [[unlikely]] {
            prototype = object->getPrototype(globalObject);
            RETURN_IF_EXCEPTION(scope, false);
        }
        if (!prototype.isObject())
            return false;
        object = asObject(prototype);
    }
}

} // anonymous namespace

bool JSObject::getPropertySlotWithThreads(JSGlobalObject* globalObject, unsigned index, PropertySlot& slot)
{
    return findPropertyThroughMethodTables(globalObject, this, index, slot);
}

bool JSObject::getNonIndexPropertySlotWithThreads(JSGlobalObject* globalObject, PropertyName name, PropertySlot& slot)
{
    return findPropertyThroughMethodTables(globalObject, this, name, slot);
}

bool JSObject::getPropertySlotWithThreads(JSGlobalObject* globalObject, PropertyName name, PropertySlot& slot)
{
    assumeThreadsEnabledIs<true>();
    VM& vm = getVM(globalObject);
    JSObject* object = this;
    // Thread.restrict() can make it exotic at any time.
    auto isOrdinary = [&] { return !TypeInfo::overridesGetOwnPropertySlot(object->inlineTypeFlags()); };
    while (object && isOrdinary()) {
        JSValue prototype;
        if (findOwnPropertyOrPrototype(vm, object, prototype, [&] { return isOrdinary() && object->getOwnNonIndexPropertySlotWithThreads(vm, name, slot); }))
            return true;
        if (isOrdinary()) [[likely]]
            object = prototype.getObject();
    }
    if (std::optional<uint32_t> index = parseIndex(name))
        return getPropertySlotWithThreads(globalObject, *index, slot);
    return object && object->getNonIndexPropertySlotWithThreads(globalObject, name, slot);
}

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
