/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "OtherCPUPrefix.h"

#if ENABLE(AOT_CROSS_COMPILATION)

#include "b3/B3CheckSpecial.cpp"
#include "b3/air/AirCCallSpecial.cpp"
#include "b3/air/AirFrameEmission.cpp"
#include "b3/air/AirGenerate.cpp"
#include "b3/air/AirGenerated.cpp"

#include "B3LowerMacros.h"
#include "B3LowerToAir.h"

namespace JSC { namespace B3 {

constinit const PhasesOfOtherCPU tableOfPhasesOfOtherCPU {
    .lowerMacros = lowerMacrosForOtherCPU,
    .lowerToAir = lowerToAirForOtherCPU,
    .generate = Air::generate,
    .isValidForm = [](Air::Inst& inst, CPUFeatureSet features) { return inst.isValidFormOnOtherCPU(features); },
    .admitsStack = [](Air::Inst& inst, unsigned argIndex) { return inst.admitsStackOnOtherCPU(argIndex); },
    .maxBytesOfFrameTeardown = Air::maxBytesOfFrameTeardownOnOtherCPU,
    .generateCheck = [](CheckSpecial& special, Air::Inst& inst, CCallHelpersOfOtherCPU& jit, Air::GenerationContext& context) { return special.generateImpl(inst, jit, context); },
    .generateCCall = [](Air::CCallSpecial& special, Air::Inst& inst, CCallHelpersOfOtherCPU& jit) { return special.generateImpl(inst, jit); },
    .generateDefaultPrologue = [](CCallHelpersOfOtherCPU& jit, Air::Code& code, Air::GenerationContext& context) { code.emitDefaultPrologue(jit, context); },
};

} } // namespace JSC::B3

#endif
