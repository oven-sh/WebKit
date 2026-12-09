/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include <cstdint>

namespace JSC {

class VM;

namespace AOT {

// A layout profile is part of an order file:
//
//     L <layout> <objects kept> <their bytes>
//     K <RecordedValues> <kept that have it> <kept where it is not undefined> <t for text, s for a symbol><name>
//
// An object is kept if it has survived a collection, and counts once for each look at the heap. RecordedValues are of every object.
enum class RecordedValue : uint8_t {
    Boolean = 1 << 0,
    Int32 = 1 << 1,
    Cell = 1 << 2,
    Other = 1 << 3,
    // The property was seen outside of the fields.
    IsExtra = 1 << 4,
    // An accessor, or with attributes, or under a name that a field cannot have.
    IsUnusual = 1 << 5,
};

constexpr bool isCharacterOfRecordedName(char16_t character) { return character > ' ' && character <= '~'; }

// Adds the objects in the heap to the profile and writes it to Options::aotLayoutProfilePath(). Where a collection may start.
void recordLayouts(VM&);

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
