/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "PropertyOffset.h"
#include <wtf/ForbidHeapAllocation.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/Vector.h>

// With threadsUseJIT(), code may use a slot by a structure that its object has lost. See "The heap" in docs/ThreadsJIT.md.
namespace JSC {

class JSObject;
class VM;

// The slots that one VM has retired, while they still have their last values.
class RetiredSlots {
    WTF_MAKE_TZONE_ALLOCATED(RetiredSlots);
public:
    // Under the object's lock, once its structure no longer has the slot.
    static void add(VM&, JSObject*, PropertyOffset);

    void didPoll() { m_epochOfLastPoll = s_epoch.load(); }

    // In a pause of the collector.
    void releaseValues(VM&);
    void removeDeadObjects(VM&);

private:
    friend class PropertyMoveScope;

    struct Entry {
        JSObject* object;
        PropertyOffset offset;
        uint64_t epoch;
    };

    static std::atomic<uint64_t> s_epoch;
    Vector<Entry> m_entries;
    uint64_t m_epochOfLastPoll { 0 };
    unsigned m_numberOfMoveScopes { 0 }; // No Thread may be switched out in one. Unlike a saved flag, a count stays right if one is.
};

// A structure only gives a new offset to a property that changes its kind. Whoever has this scope grows the storage, stores the value there and retires the old slot.
class PropertyMoveScope {
    WTF_MAKE_NONCOPYABLE(PropertyMoveScope);
    WTF_FORBID_HEAP_ALLOCATION;
public:
    explicit PropertyMoveScope(VM&);
    ~PropertyMoveScope()
    {
        if (m_slots)
            --m_slots->m_numberOfMoveScopes;
    }

    static bool isActive(VM&);
    static void releaseAssertIsActive(VM&);

private:
    RetiredSlots* m_slots { nullptr };
};

} // namespace JSC
