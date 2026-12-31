/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include <atomic>
#include <cstdint>

namespace JSC {

class ArgList;
class JSCell;
class VM;

namespace AOT {

// What compiled code reports under --aot-testing=CheckSharingAtRunTime, with up to two values. docs/Threads.md has the rules.
struct SharingEvent {
    enum class Kind : uint8_t {
        Run,
        Use, // Of what never changes, such as the captures of a closure.
        Hold, // The object refers to the value from now on.
        Read,
        Write,
        Reshape,
        Iterate,
        Await,
        CallMethod, // The value is the last argument.
    };

    enum class Name : uint8_t {
        None,
        Any,
        Identifier,
        Computed, // The value is the key.
        Symbol,
        Private,
        Field,
        Variable, // There is no object.
        PromotedVariable, // Likewise, but it is published with an environment that is never made.
    };

    enum class Expectation : uint8_t { RunsAnywhere, RunsOnMainThread, NeverRuns };

    Kind kind;
    Name name;
    bool isShared;
    Expectation expectation;
};

// The first event starts it, so an executable without the checks has none of its code.
class SharingCheck {
public:
    static SharingCheck* ifRunning() { return s_running.load(std::memory_order_acquire); }

    virtual void willStartThread(VM&, const ArgList& functionAndArguments) = 0;
    virtual void didMark(VM&) = 0;

    // Only with assertions.
    virtual void didLock(JSCell*) = 0;
    virtual void didLockShared(JSCell*) = 0;
    virtual void willUnlock(const void* maybeCell) = 0;

protected:
    ~SharingCheck() = default;

    static std::atomic<SharingCheck*> s_running;
};

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
