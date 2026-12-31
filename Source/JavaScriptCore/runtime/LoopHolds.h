/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "ThreadLocks.h"
#include <wtf/OptionSet.h>

namespace JSC {

class VM;

// The arrays whose locks a loop of compiled code shares over many turns (docs/Threads.md, "Bursts"). It takes no other lock meanwhile.
// Machine code stores an array in a slot, and holds it if it then finds sharedBit without heldBit, or the tag of its own thread.
class alignas(128) LoopHolds {
public:
    static constexpr unsigned numberOfSlots = 12;
    static constexpr uint32_t shortestListNeverRefused = 32;
    // As a signed number, a lock's byte is below this if it has sharedBit and not heldBit.
    static constexpr int8_t limitOfSharedWords = static_cast<int8_t>(ThreadLocks::sharedBit | ThreadLocks::heldBit);

    enum class Request : uint32_t {
        Row = 1 << 0, // One of many, which the loop needs all of.
        StableLength = 1 << 1, // Fails if other threads may append, and keeps them from that the next time.
    };
    enum class Pause : uint32_t { DoesNotStop, MayStop, LendLists, TakeListsBack };

    // They are never freed.
    static LoopHolds& take();
    void giveBack();

    static constexpr ptrdiff_t offsetOfSlot(unsigned slot) { return OBJECT_OFFSETOF(LoopHolds, m_slots) + slot * sizeof(Slot); }
    static constexpr ptrdiff_t offsetOfRefusals() { return OBJECT_OFFSETOF(LoopHolds, m_refusals); }
    static constexpr ptrdiff_t offsetOfRefusalsOfShortLists() { return OBJECT_OFFSETOF(LoopHolds, m_refusalsOfShortLists); }
    static constexpr ptrdiff_t offsetOfFencesLeft() { return OBJECT_OFFSETOF(LoopHolds, m_fencesLeft); }
    static constexpr ptrdiff_t offsetOfLimitWithoutFence() { return OBJECT_OFFSETOF(LoopHolds, m_limitWithoutFence); }
    static constexpr ptrdiff_t offsetOfIsInBurst() { return OBJECT_OFFSETOF(LoopHolds, m_isInBurst); }

    // Only a compiler with assertions marks its bursts. The checks go wherever the thread may stop, in front of asking whether it has to.
#if ASSERT_ENABLED
    bool& isInBurst() { return m_isInBurst; }
    static LoopHolds* ofCurrentBurst();
    static void checkMayStop();
    static void checkMayStopForCollection();
    static void willThrow();
#else
    static void checkMayStop() { }
    static void checkMayStopForCollection() { }
    static void willThrow() { }
#endif

    // For when machine code could not. Leaves the slot empty if it fails.
    bool tryHold(JSCell*, unsigned slot, OptionSet<Request>);
    void releaseAll();
    bool holdsAny() const;
    bool isAnyWanted() const;
    // The loop has to end if so.
    bool mayAnyHaveGrown();
    // For a thread that has set heldBit and taken the tag off which told of that.
    static void tellHoldersThatListMayHaveGrown(JSCell*);

    // For a strip of the FTL, which finds out at its next store that it has lost a HeldVector. So these let go of any others as they need.
    static bool tryHoldVector(VM&, JSCell*, unsigned slot);
    static void releaseVectors(VM&);

    // In between, this thread may lock, and other threads can take the lists away. False if one has.
    void lend();
    bool takeBack();

    // Other threads can take the locks away meanwhile. False if one has, or if one has stopped the others to make any change.
    bool stopAtSafepoint(VM&);
    // The same for a preemption, during which other Threads of the VM use the slots.
    bool letOtherThreadsRun(VM&);
    bool hasPreemptedLoop() const { return m_numberOfPreemptedLoops; }
    static void didStopOtherThreads();

    // For whoever takes the tag of this thread off a cell, once the thread is sure to see that and before anybody can lock the cell.
    void keepHoldWithoutTag(JSCell*);

    // For a thread that has set heldBit and found sharedBit. It goes on asking until it gets null.
    static LoopHolds* firstHolderOf(JSCell*);
    LoopHolds* thisOrNextHolderOf(JSCell*);

private:
    using Slot = std::atomic<JSCell*>;
    static constexpr int32_t fences = INT32_MIN;
    static constexpr int32_t isToldToFence = INT32_MIN + 1;
    static constexpr int32_t fencesWorthFencingAllCores = 8192;

    std::array<Slot, numberOfSlots> m_slots { };
    // For so many more lists that are not shared yet, machine code gives up without calling tryHold().
    uint32_t m_refusals { 0 };
    uint32_t m_refusalsOfShortLists { 0 };
    int32_t m_fencesLeft { fencesWorthFencingAllCores };
    uint8_t m_jitter { 0 };
    uint8_t m_numberOfListsLent { 0 };
    bool m_isInBurst { false };
    unsigned m_numberOfPreemptedLoops { 0 };

    alignas(64) std::atomic<int32_t> m_limitWithoutFence { fences };
    std::atomic<bool> m_isInUse { true };
    std::atomic<bool> m_someListWasWrittenByAll { false };
    LoopHolds* m_next { nullptr };
};

} // namespace JSC
