/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <algorithm>
#include <time.h>
#include <utility>

namespace JSC::StampClock {

ALWAYS_INLINE uint64_t read()
{
#if OS(LINUX) && CPU(X86_64)
    timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return time.tv_sec * 1000000000ull + time.tv_nsec;
#else
    return 0;
#endif
}

// The clock is the same on all cores. It orders any two writes of which one can know of the other, if it ticks faster than it can be read.
NEVER_INLINE inline bool isFineAndQuick()
{
    uint64_t shortest = UINT64_MAX;
    for (uint64_t last = read(), count = 0; count < 256; ++count) {
        uint64_t now = read();
        shortest = std::min(shortest, now - std::exchange(last, now));
    }
    return shortest >= 4 && shortest < 100;
}

} // namespace JSC::StampClock
