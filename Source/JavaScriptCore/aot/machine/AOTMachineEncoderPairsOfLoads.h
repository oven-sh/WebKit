/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTMachineEncoder.h"

#include "TargetCPUBegin.h"

namespace JSC { namespace AOT { namespace Machine { namespace ON_TARGET_CPU {

bool tryEncodePairOfLoads(Encoder&, const Step& first, const Step& second);

} } } } // namespace JSC::AOT::Machine::ON_TARGET_CPU

#include "TargetCPUEnd.h"

#endif // ENABLE(AOT)
