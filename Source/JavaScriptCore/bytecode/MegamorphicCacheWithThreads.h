/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "PolyProtoAccessChain.h"
#include <wtf/TZoneMalloc.h>

namespace JSC {

// MegamorphicCache has an epoch that every change of a prototype moves, and threads would all have to share that. An entry of this
// cache names the structures of the prototypes instead, and they are compared at each use. Only the thread of its VM uses it.
class MegamorphicCacheWithThreads {
    WTF_MAKE_TZONE_ALLOCATED(MegamorphicCacheWithThreads);
    WTF_MAKE_NONCOPYABLE(MegamorphicCacheWithThreads);
public:
    using Prototype = PolyProtoAccessChain::Prototype;

    enum class Kind : uint8_t {
        Plain,
        Accessor,
        // It is from a direct store, which did not look at the prototypes.
        Direct,
        // The entry of a poly proto object's prototype says the rest. For a load, that prototype is the value at the offset.
        PolyProto,
        // Not for a store to the object: neither it nor its prototypes keep an heir from getting the property.
        // It is in the neighboring Places, so that it is not taken for the entry of such a store and does not replace it.
        PassesStore,
    };

    struct Entry {
        // Until the next full collection, this can also be what a string has in place of its atom of the other width.
        RefPtr<StringImpl> uid;
        StructureID structureID;
        // indexRelativeToBase(), or zero if the property is absent.
        int32_t encodedOffset { 0 };
        // Null, or a list that ends with a null object. The one before that is the holder of a load.
        const Prototype* prototypes { nullptr };
        // For a store that adds the property.
        StructureID newStructureID;
        // The outOfLineCapacity() of that, if it is the next larger one.
        uint8_t newCapacity { 0 };
        Kind kind { Kind::Plain };
    };

    // Larger storage is allocated by C++.
    static constexpr unsigned maxNewCapacity = 64;

    // Each key has two places, side by side.
    static constexpr unsigned hashBits = 10;
    static constexpr uint32_t hashMultiplier = 0x9e3779b1;
    using Places = std::array<Entry, 2>;
    using Table = std::array<Places, 1 << hashBits>;

    MegamorphicCacheWithThreads() = default;
    static MegamorphicCacheWithThreads& of(VM&);

    Table& loads() LIFETIME_BOUND { return m_loads; }
    Table& stores() LIFETIME_BOUND { return m_stores; }
    static constexpr ptrdiff_t offsetOfLoads() { return OBJECT_OFFSETOF(MegamorphicCacheWithThreads, m_loads); }

    void add(Table&, Entry&&, std::span<const Prototype>);
    struct Miss {
        uint16_t hashOfKey;
        uint8_t hashOfFirstSite;
        bool isRepeated;
    };
    // Notes a miss. If it is the second of that key among the last few hundred, returns the note. No later one counts until that is cleared.
    Miss* noteIfSecondMiss(uint64_t key, uint8_t hashOfSite)
    {
        unsigned hash = WTF::intHash(key);
        Miss& note = m_recentMisses[hash % m_recentMisses.size()];
        if (note.hashOfKey == hash >> 16)
            return std::exchange(note.isRepeated, true) ? nullptr : &note;
        note = { static_cast<uint16_t>(hash >> 16), hashOfSite, false };
        return nullptr;
    }
    struct Site {
        bool shouldHaveLearned;
        // The attempts that it gets for that. They grow while most of what it passes over comes again.
        uint8_t grant;
    };
    Site& site(uint8_t hash) { return m_sites[hash]; }
    // Code has the addresses of the tables, so they stay.
    void releaseMemory();
    void reconcileWeakReferencesAtGCEnd(VM&);

private:
    void forEachPlaces(NOESCAPE const Invocable<void(Places&)> auto&);

    Table m_loads;
    Table m_stores;
    // Entries point into it, so they are all dropped when it is full.
    Vector<Prototype> m_prototypes;
    // Where entries were added since the last collection. Full if that is not known.
    Vector<Places*, 256> m_recentPlaces;
    std::array<Miss, 256> m_recentMisses { };
    std::array<Site, 256> m_sites { };
};

} // namespace JSC
