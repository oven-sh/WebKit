/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "ThreadLocks.h"

namespace JSC {

class VM;

// A loop of compiled code that shares the locks of its arrays over many turns (docs/Threads.md, "Bursts"). It uses the slots
// of SharedCellLocker, which are free while JavaScript runs, and takes no other lock meanwhile, but those of
// local cells that it publishes in front of a store.
class LoopHolds {
public:
    static constexpr unsigned numberOfSlots = 6;
    static constexpr ptrdiff_t offsetFromSlotOfMachineCode(unsigned slot) { return -static_cast<ptrdiff_t>((numberOfSlots - slot) * sizeof(ThreadLocks::Slot)); }

    // A uint32_t. For so many more locks that are not shared, machine code gives up without calling tryHold().
    static constexpr ptrdiff_t offsetOfRefusalsFromSlotOfMachineCode = sizeof(ThreadLocks::Slot);

    // For when machine code has found the lock held, or not shared yet. Leaves the slot empty if it fails.
    static bool tryHold(const JSCell*, unsigned slot);
    static bool holdsAny();
    static bool isAnyWanted();

    // Other threads can take the locks away meanwhile. False if one has, or if one has stopped the others to make any change.
    static bool stopAtSafepoint(VM&);
    static void didStopOtherThreads();
};

} // namespace JSC
