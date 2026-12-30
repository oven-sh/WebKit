/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTLinkFlow.h"
#include "AOTLinkTables.h"

namespace JSC { namespace AOT { namespace Typed {

// The calls, under the name of a method of Decimal, whose receivers may be one that the program makes, and the fields in which one is laid. Both ascend.
LinkedDecimals followDecimalsWhileWaysOfFlowStand(const LinkFlow&);

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
