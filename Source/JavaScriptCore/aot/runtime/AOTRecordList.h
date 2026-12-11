/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "JSCJSValue.h"

namespace JSC { namespace AOT { namespace RecordList {

// A record list is a contiguous JSArray that only the operations of its family ever see. README.md has the design.

inline constexpr unsigned minFields = 2;
inline constexpr unsigned maxFields = 4;

// Undefined or null in place of a record is that value in every word. So a field that holds one of them has this bit set.
inline constexpr int64_t nullishFieldBit = 0x10;
static_assert(!((JSValue::ValueUndefined | JSValue::ValueNull | JSValue::ValueTrue) & nullishFieldBit));

// The last word of the storage, which the size never reaches, names the thread that made the list.
inline constexpr unsigned wordsOfOwner = 1;

// Too short for a record, so every fast path fails. The one word is an ordinary array with an array for each record.
inline constexpr unsigned sizeWhenSpilled = 1;
static_assert(sizeWhenSpilled < minFields);

// What lies under a key that is no index is not an element.
enum class Removal : uint8_t { Last, AllElements, Everything };

} } } // namespace JSC::AOT::RecordList

#endif // ENABLE(AOT)
