/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTStubBodyConvention.h"

#if ENABLE(AOT)

#include "AOTConvention.h"

namespace JSC { namespace AOT {

static_assert([] {
    for (unsigned index = 0; index < StubBodyConvention::maxNumberOfOperandGPRs; ++index) {
        if (StubBodyConvention::operandGPR(index) != directArgumentGPR(index) || !noOverlap(StubBodyConvention::operandGPR(index), instanceGPR, cellCageBaseGPR))
            return false;
    }
    for (unsigned index = 0; index < StubBodyConvention::maxNumberOfOperandFPRs; ++index) {
        if (StubBodyConvention::operandFPR(index) != directArgumentFPR(index))
            return false;
    }
    return true;
}());
static_assert(StubBodyConvention::maxNumberOfOperandGPRs <= numberOfDirectArgumentGPRs && StubBodyConvention::maxNumberOfOperandFPRs <= numberOfDirectArgumentFPRs);
static_assert(StubBodyConvention::resultGPR(0) != StubBodyConvention::resultGPR(1));

RegisterSet StubBodyConvention::registersClobberedByCalls()
{
    RegisterSet clobbered;
    for (unsigned index = 0; index < maxNumberOfOperandGPRs; ++index)
        clobbered.add(operandGPR(index), IgnoreVectors);
    for (unsigned index = 0; index < maxNumberOfOperandFPRs; ++index)
        clobbered.add(operandFPR(index), IgnoreVectors);
    for (unsigned index = 0; index < maxNumberOfResultGPRs; ++index)
        clobbered.add(resultGPR(index), IgnoreVectors);
    clobbered.add(resultFPR(), IgnoreVectors);
    clobbered.merge(unsavedCalleeSaves());
    clobbered.merge(TargetRegisters::macroClobberedGPRs());
    clobbered.merge(TargetRegisters::macroClobberedFPRs());
    return clobbered;
}

RegisterSet StubBodyConvention::registersSavedByCallee()
{
    RegisterSet saved = TargetRegisters::allScalarRegisters();
    saved.exclude(registersClobberedByCalls());
    saved.exclude(TargetRegisters::stackRegisters());
    saved.exclude(TargetRegisters::reservedHardwareRegisters());
    saved.remove(instanceGPR);
    saved.remove(cellCageBaseGPR);
    if (isARM64())
        saved.exclude(TargetRegisters::runtimeTagRegisters());
    return saved;
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
