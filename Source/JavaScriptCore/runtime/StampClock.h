/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "CPU.h"
#include <algorithm>
#include <chrono>
#include <utility>

// The monotonic clock is the same on all cores. Its stamps order any two writes of which one can know of the other.
namespace JSC::StampClock {

ALWAYS_INLINE uint64_t read()
{
    return std::chrono::nanoseconds(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Windows allows two cores to differ by one.
#if OS(WINDOWS)
constexpr unsigned ticksToWait = 2;
#else
constexpr unsigned ticksToWait = 1;
#endif

enum class Quality : uint8_t {
    Slow,
    Coarse, // To wait for it costs less than a miss of the cache.
    Fine, // It ticks faster than it can be read.
};

NEVER_INLINE inline Quality measure()
{
    uint64_t shortest = UINT64_MAX;
    uint64_t shortestTick = UINT32_MAX;
    for (uint64_t last = read(), count = 0; count < 256; ++count) {
        uint64_t now = read();
        uint64_t step = now - std::exchange(last, now);
        shortest = std::min(shortest, step);
        if (step)
            shortestTick = std::min(shortestTick, step);
    }
    if (shortest >= 4 && shortest < 100)
        return Quality::Fine;
    return shortestTick * ticksToWait < 60 ? Quality::Coarse : Quality::Slow;
}

// For a write that follows. Any clock will do, since that write waits until the clock has left its stamp behind.
ALWAYS_INLINE uint64_t take(Quality quality)
{
#if CPU(ARM64)
    // The counter is no memory, so no dmb keeps its read behind earlier loads.
    __asm__ volatile("dsb ishld\n isb" ::: "memory");
#endif
    const uint64_t stamp = read();
    if (isX86() && ticksToWait == 1 && quality == Quality::Fine) [[likely]]
        return stamp;
    for (uint64_t last = stamp, ticks = 0; ticks < ticksToWait;) {
        uint64_t now = read();
        ticks += now != std::exchange(last, now);
    }
    return stamp;
}

} // namespace JSC::StampClock
