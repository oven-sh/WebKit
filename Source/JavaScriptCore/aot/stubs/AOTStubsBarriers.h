/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTStubDescriptor.h"
#include "AOTStubFrontEnds.h"

namespace JSC { namespace AOT {

constexpr StubKey writeBarrier() { return StubKey(StubFamily::WriteBarrier); }
constexpr StubKey rememberElement() { return StubKey(StubFamily::RememberElement); }
constexpr StubKey publish() { return StubKey(StubFamily::Publish); }
// writeBarrier() has a shared owner scanned for local cells. This is for where all that was stored is known to have been published.
constexpr StubKey writeBarrierWithoutPublication(bool programPublishesCells) { return programPublishesCells ? StubKey(StubFamily::RememberOwner) : writeBarrier(); }


static_assert(exists(writeBarrier()) && exists(rememberElement()));
static_assert(!exists(rememberElement().withCallerFrame(CallerFrame::Frameless)) && !exists(writeBarrier().withCount(1)));

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
