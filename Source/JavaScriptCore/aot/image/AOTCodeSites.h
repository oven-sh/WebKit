/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTTarget.h"
#include <cstddef>
#include <cstdint>
#include <wtf/Assertions.h>

namespace JSC::AOT {

struct OptionalIndex {
    uint32_t bits { UINT32_MAX };

    constexpr explicit operator bool() const { return bits != UINT32_MAX; }
    constexpr uint32_t operator*() const
    {
        RELEASE_ASSERT_UNDER_CONSTEXPR_CONTEXT(bits != UINT32_MAX);
        return bits;
    }

    friend constexpr bool operator==(OptionalIndex, OptionalIndex) = default;
};

struct PrologueCheck {
    uint32_t function { 0 };
    uint32_t callOffset { 0 };
    uint32_t resumeOffset { 0 };

    friend constexpr bool operator==(const PrologueCheck&, const PrologueCheck&) = default;
};

#if (CPU(X86_64) || (CPU(ARM64) && !defined(BUN_HARDENED))) && (OS(LINUX) || OS(DARWIN) || OS(WINDOWS))
#define AOT_LOOP_POLLS_FAULT 1
#else
#define AOT_LOOP_POLLS_FAULT 0
#endif

static constexpr PerCPU<size_t> sizeOfFaultingLoopPoll { 7, 4 };
static constexpr size_t sizeOfLoopPollOfThisRuntime = AOT_LOOP_POLLS_FAULT ? sizeOfFaultingLoopPoll.onThisCPU() : 0;

inline bool targetHasFaultingLoopPolls() { return targetRuntime().sizeOfLoopPoll; }

static constexpr PerCPU<size_t> sizeOfWordLoadedByLoopPoll { sizeof(uint32_t), sizeof(uint64_t) };
static constexpr PerCPU<ptrdiff_t> offsetOfLeafPollInLoopPollPage { sizeOfWordLoadedByLoopPoll };
static constexpr PerCPU<ptrdiff_t> offsetOfPollLeavingOwedErrorInLoopPollPage { 2 * sizeOfWordLoadedByLoopPoll };

struct PollSite {
    uint32_t offset { 0 };
    bool callerIsFrameless { false };
    OptionalIndex callSite { };

    uint32_t returnOffset() const { return offset + static_cast<uint32_t>(targetRuntime().sizeOfLoopPoll); }
    constexpr PerCPU<ptrdiff_t> offsetInLoopPollPage() const { return callerIsFrameless ? offsetOfLeafPollInLoopPollPage : PerCPU<ptrdiff_t> { 0 }; }
};

static_assert(std::is_trivially_copyable_v<PrologueCheck> && sizeof(PrologueCheck) == 12);
static_assert(std::is_trivially_copyable_v<PollSite> && sizeof(PollSite) == 12);
static_assert(!(offsetOfLeafPollInLoopPollPage % sizeOfWordLoadedByLoopPoll) && !(offsetOfPollLeavingOwedErrorInLoopPollPage % sizeOfWordLoadedByLoopPoll));
static_assert(!PollSite { 16, false }.offsetInLoopPollPage());
static_assert(PollSite { 16, true }.offsetInLoopPollPage() == offsetOfLeafPollInLoopPollPage);

} // namespace JSC::AOT

#endif // ENABLE(AOT)
