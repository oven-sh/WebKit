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
#include <wtf/text/UniquedStringImpl.h>

// With threadsUseJIT(), code may use a slot by a structure that its object has lost. See "The heap" in docs/ThreadsJIT.md.
namespace JSC {

class JSObject;
class Structure;

// The slots that one VM has retired, while they still have their last values.
class RetiredSlots {
    WTF_MAKE_TZONE_ALLOCATED(RetiredSlots);
public:
    // Under the object's lock, once its structure no longer has the slot.
    static void add(VM&, JSObject*, PropertyOffset);

    // Under the lock of its object. Whether no code can still go by a structure that the object had before this uncacheable dictionary.
    // If not, it asks the other threads to poll, and is true once they have.
    bool haveAllThreadsSeen(VM&, Structure* dictionary);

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
    // Zero once all threads have polled.
    HashMap<Structure*, uint64_t> m_epochsOfDictionaries;
    std::atomic<uint64_t> m_epochOfLastPoll { 0 };
};

// Which properties optimized code overwrites in the cell with no lock and no section.
class PlainStores {
    WTF_MAKE_TZONE_ALLOCATED(PlainStores);
public:
    // Null if the store has to be a write. Otherwise the code has to watch the set.
    static WatchpointSet* tryAllow(VM&, Structure*, UniquedStringImpl*, PropertyOffset);

    // True if there are none, and never will be.
    static bool tryRuleOut(VM&, Structure*, UniquedStringImpl*, PropertyOffset);

    // Under the object's lock, for one name or else for all. True if there were any, in which case it may have let go of the lock.
    static bool ruleOut(VM& vm, JSObject* object, UniquedStringImpl* name = nullptr)
    {
        if (threadsUseJIT()) [[unlikely]]
            return ruleOutSlow(vm, object, name);
        return false;
    }

    // In a pause of the collector, when no object is locked.
    void dropPassingClaimsIfMany();
    // Destroying a set of watchpoints takes a current VM.
    void willDestroyAllVMs();

private:
    static constexpr unsigned numberOfKeys = 1 << 18;
    enum Claim : uint8_t {
        Unclaimed,
        Plain,
        GuardedWhileLocked, // Names that come from data would otherwise fill the table.
        Guarded,
    };
    struct Users {
        RefPtr<WatchpointSet> set;
        VM* onlyVM { nullptr };
        bool isClosed { false };
    };

    static unsigned keyOf(Structure*, UniquedStringImpl*, PropertyOffset);
    static bool ruleOutSlow(VM&, JSObject*, UniquedStringImpl*);
    // Gives what the key is afterwards.
    Claim claim(unsigned key, Claim);
    void revoke(VM&, std::span<const unsigned> keys);

    std::array<std::atomic<uint8_t>, numberOfKeys / 4> m_bits { };
    std::atomic<unsigned> m_numberOfPassingClaims { 0 };
    Lock m_lock;
    HashMap<unsigned, Users, IntHash<unsigned>, WTF::UnsignedWithZeroKeyHashTraits<unsigned>> m_users WTF_GUARDED_BY_LOCK(m_lock);
};

} // namespace JSC
