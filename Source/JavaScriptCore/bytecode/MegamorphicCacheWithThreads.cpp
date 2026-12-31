/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "MegamorphicCacheWithThreads.h"

#include "JSCInlines.h"
#include "ThreadMemory.h"
#include "VMGroup.h"
#include <wtf/TZoneMallocInlines.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

WTF_MAKE_TZONE_ALLOCATED_IMPL(MegamorphicCacheWithThreads);

MegamorphicCacheWithThreads& MegamorphicCacheWithThreads::of(VM& vm)
{
    auto& cache = vm.groupMember()->megamorphicCache;
    if (!cache) [[unlikely]]
        cache = makeUnique<MegamorphicCacheWithThreads>();
    return *cache;
}

void MegamorphicCacheWithThreads::forEachPlaces(NOESCAPE const Invocable<void(Places&)> auto& function)
{
    for (Table* table : { &m_loads, &m_stores }) {
        for (Places& places : *table)
            function(places);
    }
}

void MegamorphicCacheWithThreads::add(Table& table, Entry&& entry, std::span<const Prototype> prototypes)
{
    if (!prototypes.empty()) {
        if (m_prototypes.size() + prototypes.size() >= m_prototypes.capacity()) {
            forEachPlaces([](Places& places) {
                for (Entry& old : places) {
                    if (old.prototypes)
                        old = { };
                }
            });
            m_prototypes.shrink(0);
            m_prototypes.reserveCapacity(std::clamp<size_t>(m_prototypes.capacity() * 4, 1024, 16384));
        }
        entry.prototypes = m_prototypes.end();
        m_prototypes.append(prototypes);
        m_prototypes.append({ });
    }

    // Both structures and names lie at regular distances, so many keys would have the same sum.
    Places& places = table[((entry.structureID.bits() ^ (static_cast<uint32_t>(std::bit_cast<uintptr_t>(entry.uid.get())) * hashMultiplier)) * hashMultiplier >> (32 - hashBits)) ^ (entry.kind == Kind::PassesStore)];
    if (places[0].structureID && (places[0].structureID != entry.structureID || places[0].uid.get() != entry.uid.get()))
        places[1] = WTF::move(places[0]);
    places[0] = WTF::move(entry);
    if (m_recentPlaces.size() < m_recentPlaces.capacity())
        m_recentPlaces.append(&places);
}

void MegamorphicCacheWithThreads::releaseMemory()
{
    forEachPlaces([](Places& places) {
        for (Entry& entry : places) {
            if (entry.uid)
                entry = { };
        }
    });
    m_prototypes.clear();
    for (Table* table : { &m_loads, &m_stores })
        ThreadMemory::zeroAndReleasePages({ std::bit_cast<uint8_t*>(table), sizeof(Table) });
}

void MegamorphicCacheWithThreads::reconcileWeakReferencesAtGCEnd(VM& vm)
{
    auto isLive = [&](StructureID structureID) {
        return !structureID || vm.heap.isMarked(structureID.decode());
    };
    bool isEden = vm.heap.collectionScope() == CollectionScope::Eden;
    // Each structure keeps the next prototype alive.
    auto removeDeadEntries = [&](Places& places) {
        for (Entry& entry : places) {
            bool isEntryLive = isLive(entry.structureID) && isLive(entry.newStructureID) && (isEden || !entry.uid || entry.uid->isAtom() || entry.uid->isSymbol());
            for (auto* prototype = entry.prototypes; prototype && prototype->object; ++prototype)
                isEntryLive &= isLive(prototype->structureID);
            if (!isEntryLive)
                entry = { };
        }
    };
    if (isEden && m_recentPlaces.size() < m_recentPlaces.capacity()) {
        for (Places* places : m_recentPlaces)
            removeDeadEntries(*places);
    } else
        forEachPlaces(removeDeadEntries);
    m_recentPlaces.shrink(0);
    // The keys are made of addresses, which can be used again now.
    m_recentMisses = { };
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
