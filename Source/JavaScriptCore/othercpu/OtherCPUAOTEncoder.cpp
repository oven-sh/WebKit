/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "OtherCPUAOTPrefix.h"

#if ENABLE(AOT_CROSS_COMPILATION)

#include "aot/machine/AOTMachineEncoder.cpp"
#include "aot/machine/AOTMachineEncoderAddresses.cpp"
#include "aot/machine/AOTMachineEncoderComparisonsARM64.cpp"
#include "aot/machine/AOTMachineEncoderComparisonsX86_64.cpp"
#include "aot/machine/AOTMachineEncoderConstantStoresX86_64.cpp"
#include "aot/machine/AOTMachineEncoderControl.cpp"
#include "aot/machine/AOTMachineEncoderIntegersARM64.cpp"
#include "aot/machine/AOTMachineEncoderIntegersX86_64.cpp"
#include "aot/machine/AOTMachineEncoderMemoryARM64.cpp"
#include "aot/machine/AOTMachineEncoderMemoryX86_64.cpp"
#include "aot/machine/AOTMachineEncoderMoves.cpp"
#include "aot/machine/AOTMachineEncoderNumbersARM64.cpp"
#include "aot/machine/AOTMachineEncoderNumbersX86_64.cpp"
#include "aot/machine/AOTMachineEncoderPairsOfLoads.cpp"
#include "aot/machine/AOTMachineEncoderPatches.cpp"
#include "aot/machine/AOTMachineEncoderPushes.cpp"
#include "aot/machine/AOTMachineFixedRegistersX86_64.cpp"
#include "aot/machine/AOTMachineFrameEmissionARM64.cpp"
#include "aot/machine/AOTMachineFrameEmissionX86_64.cpp"
#include "aot/machine/AOTMachineFrameForms.cpp"
#include "aot/machine/AOTMachineFrameFormsX86_64.cpp"
#include "aot/machine/AOTMachineTargetARM64.cpp"
#include "aot/machine/AOTMachineTargetX86_64.cpp"
#include "aot/support/AOTTargetAssembler.cpp"

#endif
