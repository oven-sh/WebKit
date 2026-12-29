/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "PropertyOffset.h"
#include "StructureID.h"
#include <array>
#include <wtf/FastMalloc.h>

namespace JSC {

class WatchpointSet;

// The properties that a VM has used Atomics on since the last collection. See "Built-in objects" in docs/ThreadsJIT.md.
struct AtomicSlots {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(AtomicSlots);

    struct Entry {
        const void* name { nullptr };
        // From PlainStores::tryAllow(). Null if a store needs the lock.
        WatchpointSet* plainStores { nullptr };
        StructureID structureID;
        PropertyOffset offset { 0 };
        bool hasAskedToStore { false };
    };
    static constexpr unsigned size = 64;
    static constexpr unsigned maskOfOffset = (size - 1) * sizeof(Entry);
    static_assert(hasOneBitSet(sizeof(Entry)));

    // That entry, or else an empty one.
    Entry& find(StructureID structureID, const void* name) LIFETIME_BOUND
    {
        for (uintptr_t offset = structureID.bits() ^ std::bit_cast<uintptr_t>(name);; offset += sizeof(Entry)) {
            Entry& entry = entries[offset / sizeof(Entry) % size];
            if (!entry.name || (entry.name == name && entry.structureID == structureID))
                return entry;
        }
    }

    std::array<Entry, size> entries;
    unsigned count { 0 };
};

} // namespace JSC
