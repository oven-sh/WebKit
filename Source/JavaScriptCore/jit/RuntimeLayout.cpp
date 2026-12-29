/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "RuntimeLayout.h"

#include "RuntimeLayoutInlines.h"

namespace JSC {

constinit const RuntimeLayout layoutOfThisRuntime = computeLayoutOfThisRuntime();

} // namespace JSC
