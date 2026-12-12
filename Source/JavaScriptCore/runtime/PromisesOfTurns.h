/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "HeapObserver.h"
#include "MarkedSpace.h"
#include <wtf/HashMap.h>
#include <wtf/Range.h>

namespace JSC {

class JSPromise;
class JSThread;

// The maker of a promise has until the end of its turn to add a handler, and a promise has no room to name its maker.
// This has the addresses that the allocator has gone through for each Thread of a VM that is in the middle of a turn.
class PromisesOfTurns final : HeapObserver {
public:
    void attach(VM&);
    void detach(VM&);

    // What has been allocated since the last call is that Thread's. With null it is nobody's.
    ALWAYS_INLINE void charge(JSThread* thread)
    {
        if (*m_cursor != m_lastCursor || m_space->newlyAllocatedVersion() != m_version) [[unlikely]]
            chargeSlow(thread);
    }
    // In front of a collection, which can begin while the allocator is between two blocks.
    void chargeSlow(JSThread*);

    ALWAYS_INLINE void didEndTurn(JSThread* thread)
    {
        charge(nullptr);
        if (!m_ranges.isEmpty()) [[unlikely]]
            m_ranges.remove(thread);
    }

    bool hasAnyOf(JSThread* thread) const { return !m_ranges.isEmpty() && m_ranges.contains(thread); }

    // Older promises lie in between, so this can be one that has not.
    JSThread* findOtherThatMayHaveMade(JSPromise*, JSThread* current) const;

private:
    using Ranges = Vector<WTF::Range<uintptr_t>, 1>;

    void willGarbageCollect() final { }
    void didGarbageCollect(CollectionScope) final;

    const uintptr_t* m_cursor { nullptr };
    uintptr_t m_lastCursor { 0 };
    MarkedSpace* m_space { nullptr };
    HeapVersion m_version { 0 };
    HashMap<JSThread*, Ranges> m_ranges;
    BlockDirectory* m_directory { nullptr };
    size_t m_numberOfFullBlocks { 0 };
    bool m_hasNewRanges { false };
};

} // namespace JSC
