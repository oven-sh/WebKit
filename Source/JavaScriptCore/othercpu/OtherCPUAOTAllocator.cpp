/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "OtherCPUAOTPrefix.h"

#if ENABLE(AOT_CROSS_COMPILATION)

#include "aot/machine/AOTMachineAllocator.cpp"
#include "aot/machine/AOTMachineAllocatorCalleeSaves.cpp"
#include "aot/machine/AOTMachineAllocatorJoins.cpp"
#include "aot/machine/AOTMachineAllocatorLoops.cpp"
#include "aot/machine/AOTMachineAllocatorPatches.cpp"
#include "aot/machine/AOTMachineAllocatorRareRegions.cpp"
#include "aot/machine/AOTMachineAllocatorRegisters.cpp"
#include "aot/machine/AOTMachineCallsOnWays.cpp"
#include "aot/machine/AOTMachineFrame.cpp"
#include "aot/machine/AOTMachineFusion.cpp"
#include "aot/machine/AOTMachineParallelMoves.cpp"
#include "aot/machine/AOTMachineReferences.cpp"
#include "aot/machine/AOTMachineScan.cpp"
#include "aot/machine/AOTMachineSinking.cpp"

#endif
