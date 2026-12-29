/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "PropertyOffset.h"
#include "Watchpoint.h"
#include <wtf/HashMap.h>
#include <wtf/Lock.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/Vector.h>
#include <wtf/text/UniquedStringImpl.h>

// With threadsUseJIT(), code may use a slot by a structure that its object has lost. See "The heap" in docs/ThreadsJIT.md.
namespace JSC {

class JSObject;
class Structure;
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
    struct Entry {
        JSObject* object;
        PropertyOffset offset;
        uint64_t epoch;
    };

    static std::atomic<uint64_t> s_epoch;
    Vector<Entry> m_entries;
    uint64_t m_epochOfLastPoll { 0 };
};

// The data properties that optimized code takes to stay in their slots, whatever structures their objects get.
class KeptSlots {
    WTF_MAKE_TZONE_ALLOCATED(KeptSlots);
public:
    // For a compiler. Null if such a slot may be retired.
    static WatchpointSet* tryKeep(VM&, Structure*, UniquedStringImpl*, PropertyOffset);

    // Under the object's lock, before the slot of that name is retired, or of any name for null.
    // True if the other threads were stopped, which is like a call to JavaScript.
    static bool release(VM&, JSObject*, UniquedStringImpl*);

    // Destroying a set of watchpoints takes a current VM.
    void willDestroyAllVMs();

private:
    // A bucket keeps one key at most, and none once a slot with any of its keys has been retired.
    enum State : uint8_t { Unused, Kept, Released = 3 };
    static constexpr unsigned numberOfBuckets = 1 << 18;
    State leaveUnused(unsigned key, State);
    bool release(VM&, unsigned key);

    std::array<std::atomic<uint8_t>, numberOfBuckets / 4> m_states { };
    Lock m_lock;
    HashMap<unsigned, Ref<WatchpointSet>> m_sets WTF_GUARDED_BY_LOCK(m_lock);
};

} // namespace JSC
