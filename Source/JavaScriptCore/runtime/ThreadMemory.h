/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/JSExportMacros.h>
#include <span>
#include <wtf/MonotonicTime.h>
#include <wtf/RunLoop.h>
#include <wtf/TZoneMalloc.h>

namespace JSC {

class VM;

// Gives the system what the thread of a VM can do without, once it has been idle for a while. Only that thread uses it.
class ThreadMemory {
    WTF_MAKE_NONCOPYABLE(ThreadMemory);
    WTF_MAKE_TZONE_ALLOCATED(ThreadMemory);
public:
    static void didStartNativeThread();

    explicit ThreadMemory(VM&);
    ~ThreadMemory();

    void scheduleRelease();
    void postponeRelease();
    // When a sleep that begins now should be interrupted for release().
    MonotonicTime willSleep();
    // To the caller this is like a call to JavaScript.
    void release();
    static void releaseInBlockingScope(VM&);

    // Clearing a cache that has been released would bring its pages back.
    static bool jsonCacheIsReleased(VM&);
    static bool stringCachesAreReleased(VM&);

    // The whole pages among the bytes keep their contents or become zeros. No other thread may be storing anything else there.
    JS_EXPORT_PRIVATE static void releasePages(std::span<uint8_t>);
    JS_EXPORT_PRIVATE static void releasePagesOfZeros(std::span<uint8_t>);
    static void zeroAndReleasePages(std::span<uint8_t>);

private:
    MonotonicTime timeToRelease(MonotonicTime now);
    void timerFired();

    VM& m_vm;
    // For a thread that sleeps in its event loop.
    RunLoop::Timer m_timer;
    MonotonicTime m_timeToRelease;
    bool m_isScheduled { false };
    bool m_isPostponed { false };
    uint8_t m_timedSleepsLeft { 0 };
};

} // namespace JSC
