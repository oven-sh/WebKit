/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "OtherCPUPrefix.h"

#if ENABLE(AOT_CROSS_COMPILATION)

#include "assembler/LinkBuffer.cpp"
#include "assembler/MacroAssembler.cpp"
#include "ffi/FFIStubEmitters.cpp"
#include "jit/AssemblyHelpers.cpp"
#include "jit/BinarySwitch.cpp"
#include "jit/CCallHelpers.cpp"
#include "jit/RegisterSet.cpp"
#include "jit/ScratchRegisterAllocator.cpp"

#endif
