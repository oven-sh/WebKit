/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "CPU.h"
#include "CallLinkInfo.h"
#include "EntryFrame.h"
#include "FunctionExecutable.h"
#include "MarkedSpace.h"
#include "OSCheck.h"
#include "PreciseAllocation.h"
#include "RuntimeLayout.h"
#include "VM.h"
#include "WasmTable.h"
#include "WeakSet.h"

namespace JSC {

constexpr RuntimeLayout computeLayoutOfThisRuntime()
{
    return {
#define COMPUTE_FACT(Type, name, valueInThisRuntime) valueInThisRuntime,
        FOR_EACH_FACT_OF_RUNTIME_LAYOUT(COMPUTE_FACT)
#undef COMPUTE_FACT
    };
}

} // namespace JSC
