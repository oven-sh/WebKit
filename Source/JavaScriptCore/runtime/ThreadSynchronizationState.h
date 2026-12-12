/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <atomic>
#include <wtf/MonotonicTime.h>

namespace JSC {

class JSThreadLock;

// A Lock.prototype.hold() of compiled code, in its frame. A termination runs no finally block, so the unwinder ends these.
struct CompiledHold {
    CompiledHold* previous;
    JSThreadLock* lock; // Null until it has been taken.
};

struct ThreadSynchronizationState {
    static constexpr uint64_t lockHolderFor(uint64_t threadID) { return threadID * 2 + 2; }
    void setThreadID(uint64_t id) { lockHolder = lockHolderFor(id); }

    // These two belong to the Thread that is running.
    uint64_t lockHolder { 2 };
    CompiledHold* innermostHold { nullptr };

    // For a thread that has lost a race for a word. Returns how long it has waited.
    Seconds backOff();
    MonotonicTime endOfLastBackOff;
    Seconds lastBackOff;

    // These are only used in the root VM.
    CompiledHold* innermostNativeHold { nullptr };
    std::atomic<int> numberOfAsyncHolds { 0 };
    // The id of a Thread that waits for the root for good, or zero. A wait for it, its Lock or its module ends as it would there.
    std::atomic<uint64_t> standsInFor { 0 };
};

} // namespace JSC
