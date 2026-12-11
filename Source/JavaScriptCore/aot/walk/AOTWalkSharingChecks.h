/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTWalk.h"

namespace JSC { namespace AOT { namespace Typed {

bool checksSharing(const Walker&);

// These build the events of AOTSharingCheck.h for an operation of the input.
void checkSharingInFrontOf(Walker&, const BodyValue&);
void checkSharingBehind(Walker&, const BodyValue&);

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
