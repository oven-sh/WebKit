/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/VM.h>
#include <JavaScriptCore/VMGroup.h>
#include <wtf/MonotonicTime.h>

namespace JSC {

// What a Thread blocks on. Its frames may be copied away meanwhile, so nothing that others use can be on its stack.
class ThreadParker {
    WTF_MAKE_NONCOPYABLE(ThreadParker);
public:
    static ThreadParker& current(VM& vm) { return *vm.groupMember()->parker; }

    enum class Result : uint8_t { Woken, TimedOut, Terminated };
    // Like a call to JavaScript. With Terminated, and only then, an exception has been thrown.
    JS_EXPORT_PRIVATE Result park(VM&, MonotonicTime deadline = MonotonicTime::infinity());
    // Once for each Woken, before or after park(). The parker may be gone when this returns. The VM is the caller's, if it has one.
    JS_EXPORT_PRIVATE void unpark(VM* waker);
    // For a wait that has been given up, when somebody has called unpark() or is about to.
    JS_EXPORT_PRIVATE void consumeUnpark(VM&);
    // False if this core has something else to run, which may be what the caller is waiting for.
    JS_EXPORT_PRIVATE static bool shouldSpin(VM&);

    // For the queue that it waits in.
    ThreadParker* next { nullptr };
    ThreadParker* previous { nullptr };
    uintptr_t words[3] { };

protected:
    ThreadParker() = default;
};

// Around one call of JavaScript, by native code that has put nothing in the VM and no address of its frames anywhere,
// except in innermostHold, which is set aside with the Thread.
class MovableCallScope {
    WTF_MAKE_NONCOPYABLE(MovableCallScope);
    WTF_FORBID_HEAP_ALLOCATION;
public:
    MovableCallScope(VM&, JSValue function, size_t numberOfArguments);
    ~MovableCallScope() { m_count -= m_isMovable; }

private:
    unsigned& m_count;
    bool m_isMovable;
};

} // namespace JSC
