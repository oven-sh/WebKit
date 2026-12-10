/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "CollectionScope.h"
#include "JSCJSValue.h"
#include "PropertyName.h"
#include "PropertyOffset.h"
#include "StructureID.h"
#include <wtf/TZoneMalloc.h>
#include <wtf/Vector.h>

namespace JSC {

class CodeBlock;
class PropertySlot;
class StructureChain;
union GetByIdModeMetadata;

namespace LLInt {

// What the interpreter's sites of one thread have seen, so that a site which sees several structures takes no lock and writes
// nothing that threads share. An entry names every structure that it depends on and is checked against them when it is used.
// So it needs no watchpoint, and no thread ever has to clear another's.
//
// The cache at a get_by_id site is the same in small. It stays in its default mode, in which padding1 is zero for an own
// property and the prototype's structure ID for one of the prototype.
class PropertyCacheOfThread {
    WTF_MAKE_TZONE_ALLOCATED(PropertyCacheOfThread);
public:
    static PropertyCacheOfThread& of(VM&);

    // The value or the GetterSetter. Empty if the cache does not know.
    JSValue tryGet(JSCell* object, UniquedStringImpl*, GetByIdModeMetadata* site);

    // The name is no index.
    JSValue get(JSGlobalObject*, JSValue base, JSValue receiver, PropertyName, GetByIdModeMetadata* site = nullptr);
    bool has(JSGlobalObject*, JSObject*, PropertyName);

    // What a store to the property calls. Null if the cache does not know.
    JSObject* tryGetSetter(JSCell* object, UniquedStringImpl*);
    void didCallSetter(JSGlobalObject*, JSObject*, PropertyName);

    // A copy of the metadata of a put_by_id site.
    struct PutEntry {
        const void* key { nullptr };
        CodeBlock* codeBlock { nullptr };
        StructureChain* chain { nullptr };
        StructureID structureID;
        StructureID newStructureID;
        PropertyOffset offset { 0 };
    };
    const PutEntry* findPut(StructureID structureID, const void* site) { return m_puts.find(structureID, site); }
    void addPut(PutEntry&&);

    void reconcileWeakReferencesAtGCEnd(VM&);

private:
    struct GetEntry {
        static constexpr unsigned maxDepth = 11;

        RefPtr<UniquedStringImpl> key;
        StructureID structureID;
        // Invalid if the property is absent.
        PropertyOffset offset { 0 };
        uint8_t depth { 0 };
        bool fitsAtSite { false };
        bool storeCallsSetter { false };
        std::array<StructureID, maxDepth> prototypes;
    };

    // Each key has two places. It grows while entries keep pushing each other out.
    template<typename Entry>
    class Table {
    public:
        Entry* find(StructureID structureID, const void* key)
        {
            for (Entry& entry : placesOf(structureID, key)) {
                if (entry.structureID == structureID && WTF::getPtr(entry.key) == key)
                    return &entry;
            }
            return nullptr;
        }

        void add(Entry&&);
        void removeDeadEntries(CollectionScope, NOESCAPE const Invocable<bool(Entry&)> auto& isLive);

    private:
        std::span<Entry, 2> placesOf(StructureID structureID, const void* key)
        {
            uint32_t hash = (structureID.bits() + static_cast<uint32_t>(std::bit_cast<uintptr_t>(key)) * 9) * 0x9e3779b1 >> 20;
            WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN
            return std::span<Entry, 2> { m_entries.begin() + (hash & (m_entries.size() - 2)), 2 };
            WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
        }

        static constexpr size_t maxSize = 1 << (32 - 20);
        Vector<Entry> m_entries = Vector<Entry>(16);
        unsigned m_evictions { 0 };
        bool m_hasNewEntries { false };
    };

    // Moves the object up its prototype chain, to the holder.
    GetEntry* findGet(JSCell*& object, StructureID&, UniquedStringImpl*);
    bool getPropertySlotAndRemember(JSGlobalObject*, JSCell* base, PropertyName, PropertySlot&);

    Table<GetEntry> m_gets;
    Table<PutEntry> m_puts;
};

#if ENABLE(AOT) && !CPU(ARM64E) && !ENABLE(C_LOOP)
extern "C" void llint_threads_array_push_thunk();
extern "C" void llint_threads_bound_function_call_thunk();
extern "C" void llint_threads_typed_array_length_thunk();
#endif

} } // namespace JSC::LLInt
