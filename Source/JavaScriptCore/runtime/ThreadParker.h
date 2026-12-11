/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "ThreadScheduler.h"

namespace JSC {

// What a Thread blocks on.
class ThreadParker {
    WTF_MAKE_NONCOPYABLE(ThreadParker);
public:
    static ThreadParker& current(VM&);

    using Result = ThreadWaiter::Result;
    // Like a call to JavaScript. With Terminated, and only then, an exception has been thrown.
    Result park(VM&, MonotonicTime deadline = MonotonicTime::infinity());
    // Once for each Woken, before or after park(). The parker may be gone when this returns.
    void unpark(VM* waker);
    // For a wait that has been given up, when somebody has called unpark() or is about to.
    void consumeUnpark(VM&);
    // False if this core has something else to run, which may be what the caller is waiting for.
    static bool shouldSpin(VM&);

    // For the queue that it waits in.
    ThreadParker* next { nullptr };
    ThreadParker* previous { nullptr };
    uintptr_t words[3] { };

protected:
    ThreadParker() = default;

private:
    // Zero, one if it has been unparked, or a reference to the ThreadWaiter that sleeps.
    std::atomic<uintptr_t> m_state { 0 };
};

} // namespace JSC
