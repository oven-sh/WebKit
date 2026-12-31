/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <wtf/Bag.h>
#include <wtf/MonotonicTime.h>

namespace JSC {

struct EntryFrame;
class JSThreadLock;

// A Lock.prototype.hold() of compiled code, in its frame. A termination runs no finally block, so the unwinder ends these.
struct CompiledHold {
    CompiledHold* previous;
    JSThreadLock* lock; // Null until it has been taken.
};

// The same for the hold() of ThreadOperations.js, which may have no frame.
struct BuiltinHold : CompiledHold {
    EntryFrame* entryFrame;
};

struct ThreadSynchronizationState {
    static constexpr uint64_t lockHolderFor(uint64_t threadID) { return threadID * 2 + 2; }
    // 0 if it is no Thread's.
    static constexpr uint64_t threadIDOf(uint64_t lockHolder) { return lockHolder % 2 ? 0 : lockHolder / 2 - 1; }
    void setThreadID(uint64_t id)
    {
        lockHolder = lockHolderFor(id);
        registrant = 0;
    }

    // These three belong to the Thread that is running.
    uint64_t lockHolder { 2 };
    // See ThreadReactions. 0 until that has looked it up.
    uint64_t registrant { 0 };
    CompiledHold* innermostHold { nullptr };

    // The VMGroup's, for compiled code.
    static constexpr std::atomic<uint64_t> none { 0 };
    const std::atomic<uint64_t>* untakenDeliveries { &none };

    CompiledHold* unusedBuiltinHolds { nullptr };
    Bag<BuiltinHold> builtinHolds;

    // For a thread that has lost a race for a word. Returns how long it has waited.
    Seconds backOff();
    MonotonicTime endOfLastBackOff;
    Seconds lastBackOff;
};

} // namespace JSC
