/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTSchemaEnums.h"
#include "AOTTarget.h"
#include "AOTWire.h"

namespace JSC { namespace AOT {

using LimitID = Wire::LimitID;
using Stage = Wire::Stage;
using StatisticID = Wire::StatisticID;

static_assert(LimitID { } == LimitID::None);

constexpr uint64_t defaultLimitValue(LimitID limit, Architecture architecture)
{
    switch (architecture) {
    case Architecture::ARM64:
        return Wire::valueOnARM64Of(limit);
    case Architecture::X86_64:
        return Wire::valueOnX86_64Of(limit);
    }
    RELEASE_ASSERT_NOT_REACHED_UNDER_CONSTEXPR_CONTEXT();
}

constexpr PerCPU<uint64_t> defaultLimit(LimitID limit) { return { Wire::valueOnX86_64Of(limit), Wire::valueOnARM64Of(limit) }; }

namespace Limits {

inline constexpr uint64_t maxWorkers = defaultLimit(LimitID::MaxWorkers);
inline constexpr uint64_t regExpParenthesesDepth = 256;

inline constexpr unsigned bitsOfCodeUnit = 16;
inline constexpr unsigned maxPackedCodeUnits = 64 / bitsOfCodeUnit;

inline constexpr int64_t maxLengthOfStringMadeFlat = 1024;

} // namespace Limits

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
