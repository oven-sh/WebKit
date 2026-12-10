/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTStubsArrays.h"

namespace JSC { namespace AOT {

enum class TableMethod : uint8_t;

// These are safe while other threads use the array or the collection. Base and key are any boxed values.
constexpr StubKey getSharedElement() { return StubKey(StubFamily::GetSharedElement); }
constexpr StubKey putSharedElement(bool isStrict) { return StubKey(StubFamily::PutSharedElement).withForm(!isStrict); }
// The empty value says nothing: the element may be there.
constexpr StubKey findSharedElement() { return StubKey(StubFamily::FindSharedElement); }
constexpr StubKey pushToSharedArray() { return StubKey(StubFamily::PushToSharedArray); }
constexpr StubKey getSharedArrayLength() { return StubKey(StubFamily::GetSharedArrayLength); }
constexpr StubKey methodOfSharedTable(TableMethod method) { return StubKey(StubFamily::MethodOfSharedTable).withForm(static_cast<uint8_t>(method)); }

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
