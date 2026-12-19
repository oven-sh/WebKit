/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/WriteBarrier.h>
#include <array>
#include <wtf/Noncopyable.h>

namespace JSC {

class JSThreadLocal;

// Where the current thread of a VM keeps the values of ThreadLocals that it has used. "`ThreadLocal` in compiled code" in docs/Threads.md says when that is forgotten.
class RecentThreadLocals {
    WTF_MAKE_NONCOPYABLE(RecentThreadLocals);
public:
    RecentThreadLocals() = default;

    struct Entry {
        // Compiled code compares the key with the address of a cell.
        static constexpr uintptr_t unused = 1;

        uintptr_t key { unused };
        WriteBarrier<Unknown>* value { nullptr };
    };
    static constexpr unsigned numberOfEntries = 32;
    static constexpr unsigned shiftOfAddress = 1;
    static constexpr unsigned maskOfOffset = (numberOfEntries - 1) * sizeof(Entry);

    WriteBarrier<Unknown>* find(const JSThreadLocal* local) const
    {
        const Entry& entry = m_entries[indexOf(local)];
        return entry.key == std::bit_cast<uintptr_t>(local) ? entry.value : nullptr;
    }

    // Null on the main thread.
    JSCell* map() const { return m_map; }
    void add(const JSThreadLocal* local, JSCell* map, WriteBarrier<Unknown>& value)
    {
        ASSERT(!m_isUsed || m_map == map);
        m_isUsed = true;
        m_map = map;
        m_entries[indexOf(local)] = { std::bit_cast<uintptr_t>(local), &value };
    }

    void clear()
    {
        if (!m_isUsed) [[likely]]
            return;
        m_isUsed = false;
        m_map = nullptr;
        m_entries.fill({ });
    }

    static constexpr ptrdiff_t offsetOfEntries() { return OBJECT_OFFSETOF(RecentThreadLocals, m_entries); }
    static constexpr ptrdiff_t offsetOfMap() { return OBJECT_OFFSETOF(RecentThreadLocals, m_map); }

private:
    static unsigned indexOf(const JSThreadLocal* local) { return (std::bit_cast<uintptr_t>(local) >> shiftOfAddress & maskOfOffset) / sizeof(Entry); }

    std::array<Entry, numberOfEntries> m_entries;
    JSCell* m_map { nullptr };
    bool m_isUsed { false };
};

} // namespace JSC
