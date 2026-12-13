#pragma once

#include "Py.h"

// Looking things up as far as that neither fails nor runs code.

namespace JSC::Py {

constexpr ssize undecided = -5;

ALWAYS_INLINE ssize hashQuickly(JSValue key) // Or -1.
{
    if (!key.isCell())
        return isSmallInt(key) ? smallIntValue(key) : -1;
    if (key.isString())
        return hashStr(as<JSString>(key));
    if (isExactTuple(key))
        return asTuple(key)->cachedHash() ?: -1;
    return TRY_KEEPING_OR(return -1, typeIfKnown(key))->tp_hash == identityHash ? hashPointer(identityOf(key).asCell()) : -1;
}

ALWAYS_INLINE auto withIndices(DictTable* table, const auto& function)
{
    return table->log2Size < 8 ? function(table->indices<int8_t>()) : table->log2Size < 16 ? function(table->indices<int16_t>()) : function(table->indices<int32_t>());
}

struct Probe {
    Probe(DictTable* table, ssize hash) : mask((1ULL << table->log2Size) - 1), perturb(hash), slot(hash & mask) { }
    void next() { slot = (slot * 5 + (perturb >>= 5) + 1) & mask; }
    size_t mask;
    size_t perturb;
    size_t slot;
};

ssize indexOfCollidingKey(PyDict*, JSValue key, ssize hash);
ALWAYS_INLINE ssize indexOfQuickly(PyDict* dict, JSValue key, ssize hash)
{
    ssize index = withIndices(dict->table, [&](auto* indices) -> ssize { return indices[Probe(dict->table, hash).slot]; });
    return index == PyDict::notFound || (index >= 0 && dict->table->entries()[index].key == key) ? index : indexOfCollidingKey(dict, key, hash);
}
ALWAYS_INLINE ssize indexOfQuickly(PyDict* dict, JSValue key)
{
    ssize hash = hashQuickly(key);
    return hash == -1 || dict->absentCells ? undecided : indexOfQuickly(dict, key, hash);
}

// In a table with nothing but strings for keys.
DictEntry* entryOfNameSlow(DictTable*, JSString* name, ssize hash);
ALWAYS_INLINE DictEntry* entryOfName(DictTable* table, JSString* name, ssize hash)
{
    if (table->log2Size < 8) [[likely]] {
        for (Probe probe(table, hash);; probe.next()) {
            ssize index = table->indices<int8_t>()[probe.slot];
            DictEntry* entry = table->entries() + index;
            if (index == PyDict::notFound || (index >= 0 && entry->key == name))
                return index < 0 ? nullptr : entry;
            if (index >= 0 && entry->hash == hash)
                break;
        }
    }
    return entryOfNameSlow(table, name, hash);
}
ALWAYS_INLINE DictEntry* entryOfName(DictTable* table, StringImpl* name)
{
    ssize hash = name->length() ? mixHash(name->hash()) : 0;
    return withIndices(table, [&](auto* indices) ALWAYS_INLINE_LAMBDA -> DictEntry* {
        for (Probe probe(table, hash); indices[probe.slot] != PyDict::notFound; probe.next()) {
            if (DictEntry* entry = table->entries() + indices[probe.slot]; indices[probe.slot] >= 0 && entry->hash == hash && (implOf(as<JSString>(entry->key)) == name || WTF::equal(implOf(as<JSString>(entry->key)), name)))
                return entry;
        }
        return nullptr;
    });
}
ALWAYS_INLINE PyDict* dictAtHand(JSCell* object)
{
    Structure* structure = object->structure();
    JSValue last = structure->transitionPropertyName() == rt().dictKey ? asObject(object)->getDirect(structure->transitionOffset()) : None;
    return isNativeDict(last) ? as<PyDict>(last) : nullptr;
}
ALWAYS_INLINE JSValue& slotAt(JSCell* base, int32_t offset) { return *reinterpret_cast<JSValue*>((offset > 0 ? reinterpret_cast<uint8_t*>(base) : reinterpret_cast<uint8_t*>(asObject(base)->butterfly())) + offset); }
ALWAYS_INLINE Runtime::SharedCacheEntry& sharedEntry(StructureID structureID, uintptr_t key) { return rt().sharedAttributeCache[((structureID.bits() >> 4) ^ (key >> 3) ^ key) % std::size(rt().sharedAttributeCache)]; }
ALWAYS_INLINE const PyAttributeCache::Entry* sharedEntryFor(JSCell* base, JSValue name, unsigned flavor)
{
    uintptr_t key = JSValue::encode(name) | flavor;
    auto& shared = sharedEntry(base->structureID(), key);
    return shared.key == key && shared.entry.structureID == base->structureID() ? &shared.entry : nullptr;
}

SetEntry* entryOfCollidingKey(PySet*, JSValue key, ssize hash);
// The entry of the key, or else the one to put it in.
ALWAYS_INLINE SetEntry* entryQuickly(PySet* set, JSValue key, ssize hash)
{
    SetEntry* entry = set->table + (hash & set->mask);
    return (entry->key == key && entry->hash == hash) || (!entry->key && !entry->hash) ? entry : entryOfCollidingKey(set, key, hash);
}
ALWAYS_INLINE void PySet::occupy(SetEntry& entry, JSValue key, ssize hash)
{
    fill += !entry.hash, ++used;
    entry = { key, hash };
    if (key.isCell())
        hasOnlyAtoms &= key.isString(), didReplace(this, { }, key), Py::vm().writeBarrier(this, key);
}

} // namespace JSC::Py
