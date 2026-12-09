/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include <cstdint>
#include <wtf/ASCIICType.h>
#include <wtf/text/StringView.h>

namespace JSC { namespace AOT {

// A layout profile is an order file (image/AOTOrderFile.cpp) with these lines:
//
//     H <fingerprintOfLayouts()>
//     L <LayoutID> <the most objects that had survived a collection at one time>
//     N <ObservedValue bits> <thousandths of the objects that have the name> <thousandths with a value other than undefined> <name>
//
// H starts a profile. For tests, `H random <seed>` stands for one that is made up.
enum class ObservedValue : uint8_t {
    UndefinedOrNull = 1 << 0,
    Boolean = 1 << 1,
    Int32 = 1 << 2,
    Reference = 1 << 3,
    Other = 1 << 4,
    // The name has a field, and the value was among the extra properties.
    OutsideItsSlot = 1 << 5,
    // An accessor, or other attributes than a store gives.
    NotPlain = 1 << 6,
};

inline constexpr uint32_t wholeObservedShare = 1000;

inline bool hasLayoutProfile(std::span<const uint8_t> orderFiles)
{
    return StringView(byteCast<Latin1Character>(orderFiles)).contains("\nH "_s);
}

inline bool isNameThatLayoutProfileHolds(StringView name)
{
    return !name.isEmpty() && name.containsOnly<WTF::isASCIIGraphic<char16_t>>();
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
