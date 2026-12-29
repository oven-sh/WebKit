/*
 * Copyright (C) 2024 Apple Inc. All rights reserved.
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
#include "JSOrderedHashTable.h"

#include "ButterflyInlinesLight.h"
#include "JSCInlines.h"

namespace JSC {

template<typename Traits>
template<typename Visitor>
void JSOrderedHashTable<Traits>::visitChildrenImpl(JSCell* cell, Visitor& visitor)
{
    JSOrderedHashTable<Traits>* thisObject = uncheckedDowncast<JSOrderedHashTable<Traits>>(cell);
    ASSERT_GC_OBJECT_INHERITS(thisObject, info());
    Base::visitChildren(thisObject, visitor);

    visitFields(thisObject, visitor);
}

DEFINE_VISIT_CHILDREN_WITH_MODIFIER(template<typename Traits>, JSOrderedHashTable<Traits>);

// tryGetIndexQuickly(), with the common shapes inline.
static ALWAYS_INLINE JSValue tryGetElementForHashTable(JSObject* object, unsigned index)
{
    IndexingType type = object->indexingType();
    if (hasContiguous(type) || hasInt32(type)) [[likely]] {
        Butterfly* butterfly = object->butterfly();
        return index < butterfly->publicLength() ? butterfly->contiguous().at(object, index).get() : JSValue();
    }
    if (hasDouble(type)) {
        Butterfly* butterfly = object->butterfly();
        if (index >= butterfly->publicLength())
            return { };
        double number = butterfly->contiguousDouble().at(object, index);
        bool isHole = number != number;
        return isHole ? JSValue() : JSValue(JSValue::EncodeAsDouble, number);
    }
    return object->tryGetIndexQuickly(index);
}

namespace {

struct HashedTableEntry {
    JSValue normalizedKey;
    JSValue value;
    uint32_t hash { 0 };
};

} // anonymous namespace

// The key is empty past the end of the array, and for an element that might take JavaScript to read.
template<typename Traits>
static ALWAYS_INLINE HashedTableEntry tryReadHashedTableEntry(JSGlobalObject* globalObject, VM& vm, JSArray* array, unsigned index)
{
    JSValue key = tryGetElementForHashTable(array, index);
    if (!key)
        return { };

    JSValue value;
    if constexpr (Traits::hasValueData) {
        if (!key.isObject())
            return { };
        JSObject* pair = asObject(key);
        key = tryGetElementForHashTable(pair, 0);
        if (!key)
            return { };
        value = tryGetElementForHashTable(pair, 1);
        if (!value)
            return { };
    }

    key = normalizeMapKey(key);
    return { key, value, jsMapHash(globalObject, vm, key) };
}

template<typename Traits>
static ALWAYS_INLINE void appendHashedTableEntry(VM& vm, JSCellButterfly& storage, const HashedTableEntry& entry)
{
    using Helper = JSOrderedHashTableHelper<Traits>;
    auto capacity = Helper::capacity(storage);
    ASSERT(!Helper::deletedEntryCount(storage) && Helper::aliveEntryCount(storage) < Helper::dataCapacity(capacity));

    auto keyIndex = Helper::entryDataStartIndex(Helper::dataTableStartIndex(capacity), Helper::aliveEntryCount(storage));
    Helper::incrementAliveEntryCount(storage);
    Helper::addToChain(storage, Helper::bucketIndex(capacity, entry.hash), keyIndex);
    Helper::setKeyOrValueData(vm, storage, keyIndex, entry.normalizedKey);
    if constexpr (Traits::hasValueData)
        Helper::setKeyOrValueData(vm, storage, keyIndex + 1, entry.value);
}

template<typename Traits>
unsigned JSOrderedHashTable<Traits>::addLeadingElements(JSGlobalObject* globalObject, JSArray* array)
{
    VM& vm = getVM(globalObject);
    auto scope = DECLARE_THROW_SCOPE(vm);
    ASSERT(!m_storage);

    // With compiled code, tables have compact storage instead.
    if (vm.hasCompiledCode()) [[unlikely]]
        return 0;

    // Keys with different hashes are different keys. Reading the first ones ahead shows if they would overflow the initial table.
    std::array<HashedTableEntry, Helper::dataCapacity(Helper::InitialCapacity) + 1> distinct;
    unsigned index = 0;
    for (; index < distinct.size(); ++index) {
        auto entry = tryReadHashedTableEntry<Traits>(globalObject, vm, array, index);
        RETURN_IF_EXCEPTION(scope, 0);
        if (!entry.normalizedKey || std::ranges::any_of(std::span { distinct }.first(index), [&](auto& other) { return other.hash == entry.hash; }))
            break;
        distinct[index] = entry;
    }
    if (!index)
        return 0;

    Storage* storage = index < distinct.size() ? Helper::tryCreate(globalObject) : Helper::tryCreate(globalObject, 0, 0, Helper::InitialCapacity * Helper::SmallExpansionFactor);
    RETURN_IF_EXCEPTION(scope, 0);
    m_storage.set(vm, this, storage);
    for (auto& entry : std::span { distinct }.first(index))
        appendHashedTableEntry<Traits>(vm, *storage, entry);

    for (;; ++index) {
        auto entry = tryReadHashedTableEntry<Traits>(globalObject, vm, array, index);
        RETURN_IF_EXCEPTION(scope, 0);
        if (!entry.normalizedKey)
            return index;

        TableIndex keyIndex = Helper::find(globalObject, *storage, entry.normalizedKey, entry.hash).entryKeyIndex;
        RETURN_IF_EXCEPTION(scope, 0);
        if (Helper::isValidTableIndex(keyIndex)) {
            if constexpr (Traits::hasValueData)
                Helper::setKeyOrValueData(vm, *storage, keyIndex + 1, entry.value);
            continue;
        }

        // No iterator exists yet, so the outgrown table needs no link to the new one.
        Storage* expanded = Helper::expandIfNeeded(globalObject, *storage);
        RETURN_IF_EXCEPTION(scope, 0);
        if (expanded) [[unlikely]] {
            storage = expanded;
            m_storage.set(vm, this, storage);
        }
        appendHashedTableEntry<Traits>(vm, *storage, entry);
    }
}

template class JSOrderedHashTable<MapTraits>;
template class JSOrderedHashTable<SetTraits>;

} // namespace JSC
