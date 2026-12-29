/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <wtf/Platform.h>

#if ENABLE(FFI) && ENABLE(CODE_GENERATION) && (CPU(X86_64) || CPU(ARM64))

#include "CCallHelpers.h"
#include "FFICallingConvention.h"

#include "TargetCPUBegin.h"

namespace JSC { namespace FFI {

#if CPU(X86_64)
static constexpr GPRReg shuffleGPR = X86Registers::eax;
static constexpr GPRReg thunkScratchGPR = X86Registers::eax;
#else
static constexpr GPRReg shuffleGPR = ARM64Registers::x8;
static constexpr GPRReg thunkScratchGPR = ARM64Registers::x9;
#endif

static constexpr unsigned win64XMMSaveCount = 10; // xmm6 .. xmm15
static constexpr unsigned win64SaveAreaBytes = win64XMMSaveCount * 16 + 2 * 8;
static_assert(!(win64SaveAreaBytes % 16), "the Win64 save area keeps rsp 16-byte aligned");

constexpr unsigned saveAreaBytesOfCallback(NativeCC cc) { return cc == NativeCC::Win64 ? win64SaveAreaBytes : 0; }

#if CPU(X86_64)

static constexpr FPRReg win64SaveTempFPR = X86Registers::xmm4;

inline void emitSaveWin64Nonvolatiles(CCallHelpers& jit, int saveAreaOffsetFromFP)
{
    for (unsigned i = 0; i < win64XMMSaveCount; ++i) {
        FPRReg reg = static_cast<FPRReg>(X86Registers::xmm6 + i);
        CCallHelpers::Address low(GPRInfo::callFrameRegister, saveAreaOffsetFromFP + static_cast<int>(i * 16));
        jit.storeDouble(reg, low);
        jit.vectorExtractLaneFloat64(CCallHelpers::TrustedImm32(1), reg, win64SaveTempFPR);
        jit.storeDouble(win64SaveTempFPR, low.withOffset(8));
    }
    jit.storePtr(X86Registers::esi, CCallHelpers::Address(GPRInfo::callFrameRegister, saveAreaOffsetFromFP + static_cast<int>(win64XMMSaveCount * 16)));
    jit.storePtr(X86Registers::edi, CCallHelpers::Address(GPRInfo::callFrameRegister, saveAreaOffsetFromFP + static_cast<int>(win64XMMSaveCount * 16 + 8)));
}

inline void emitRestoreWin64Nonvolatiles(CCallHelpers& jit, int saveAreaOffsetFromFP)
{
    for (unsigned i = 0; i < win64XMMSaveCount; ++i) {
        FPRReg reg = static_cast<FPRReg>(X86Registers::xmm6 + i);
        CCallHelpers::Address low(GPRInfo::callFrameRegister, saveAreaOffsetFromFP + static_cast<int>(i * 16));
        jit.loadDouble(low, reg);
        jit.loadDouble(low.withOffset(8), win64SaveTempFPR);
        jit.vectorReplaceLaneFloat64(CCallHelpers::TrustedImm32(1), win64SaveTempFPR, reg);
    }
    jit.loadPtr(CCallHelpers::Address(GPRInfo::callFrameRegister, saveAreaOffsetFromFP + static_cast<int>(win64XMMSaveCount * 16)), X86Registers::esi);
    jit.loadPtr(CCallHelpers::Address(GPRInfo::callFrameRegister, saveAreaOffsetFromFP + static_cast<int>(win64XMMSaveCount * 16 + 8)), X86Registers::edi);
}

#endif

} } // namespace JSC::FFI

#include "TargetCPUEnd.h"

#endif
