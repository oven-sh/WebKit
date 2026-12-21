/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "FFIStubEmitters.h"

#if USE(BUN_JSC_ADDITIONS) && FFI_STUBS_SUPPORTED

#include "FFIThunkHelpers.h"
#include "RuntimeLayout.h"
#include <wtf/MathExtras.h>

#include "TargetCPUBegin.h"

namespace JSC { namespace FFI {

static NativeCC nativeCCFor(const CCallHelpers& jit)
{
    if (isARM64())
        return NativeCC::AAPCS64;
    return jit.runtimeLayout().usesWin64CallingConvention ? NativeCC::Win64 : NativeCC::SysV64;
}

void emitInvokeStub(CCallHelpers& jit)
{
    const NativeCC cc = nativeCCFor(jit);

    auto [argumentsReg, targetReg] = scratchGPRsForInvoke(cc);
    ASSERT(argumentsReg != shuffleGPR && targetReg != shuffleGPR);

    std::span<const GPRReg> integerArgumentRegs = integerArgumentRegisters(cc);
    std::span<const FPRReg> floatArgumentRegs = floatArgumentRegisters(cc);

    GPRReg remaining = shuffleGPR;
    GPRReg source = integerArgumentRegs[0];
    GPRReg destination = integerArgumentRegs[1];
    GPRReg word = integerArgumentRegs[2];

    jit.emitFunctionPrologue();
#if CPU(X86_64)
    ASSERT(argumentsReg == X86Registers::ebx);
    jit.pushToSave(X86Registers::ebx);
    jit.subPtr(CCallHelpers::TrustedImm32(8), MacroAssembler::stackPointerRegister);
#elif CPU(ARM64)
    ASSERT(argumentsReg == ARM64Registers::x19);
    jit.pushPair(ARM64Registers::x19, ARM64Registers::x20);
#endif

    jit.move(GPRInfo::argumentGPR1, argumentsReg);
    jit.move(GPRInfo::argumentGPR0, targetReg);

    jit.load32(CCallHelpers::Address(argumentsReg, InvokeArguments::offsetOfStackBytes()), remaining);
    jit.move(MacroAssembler::stackPointerRegister, destination);
    jit.subPtr(remaining, destination);
    jit.move(destination, MacroAssembler::stackPointerRegister);
    jit.addPtr(CCallHelpers::TrustedImm32(InvokeArguments::offsetOfStack()), argumentsReg, source);

    auto done = jit.branchTest32(CCallHelpers::Zero, remaining);
    auto loop = jit.label();
    for (int32_t offset : { 0, 8 }) {
        jit.load64(CCallHelpers::Address(source, offset), word);
        jit.store64(word, CCallHelpers::Address(destination, offset));
    }
    jit.addPtr(CCallHelpers::TrustedImm32(16), source);
    jit.addPtr(CCallHelpers::TrustedImm32(16), destination);
    jit.branchSub32(CCallHelpers::NonZero, CCallHelpers::TrustedImm32(16), remaining).linkTo(loop, &jit);
    done.link(&jit);

    for (unsigned i = 0; i < floatArgumentRegs.size(); ++i)
        jit.loadDouble(CCallHelpers::Address(argumentsReg, InvokeArguments::offsetOfFPR(i)), floatArgumentRegs[i]);
    for (unsigned i = 0; i < integerArgumentRegs.size(); ++i)
        jit.load64(CCallHelpers::Address(argumentsReg, InvokeArguments::offsetOfGPR(i)), integerArgumentRegs[i]);

#if CPU(X86_64)
    if (cc == NativeCC::SysV64)
        jit.load32(CCallHelpers::Address(argumentsReg, InvokeArguments::offsetOfNumberOfFPRsUsed()), X86Registers::eax);
#endif

    jit.call(targetReg, CFunctionPtrTag);

    jit.store64(GPRInfo::returnValueGPR, CCallHelpers::Address(argumentsReg, InvokeArguments::offsetOfReturnGPR()));
    jit.storeDouble(FPRInfo::returnValueFPR, CCallHelpers::Address(argumentsReg, InvokeArguments::offsetOfReturnFPR()));

    jit.addPtr(CCallHelpers::TrustedImm32(-16), GPRInfo::callFrameRegister, MacroAssembler::stackPointerRegister);
#if CPU(X86_64)
    jit.addPtr(CCallHelpers::TrustedImm32(8), MacroAssembler::stackPointerRegister);
    jit.popToRestore(X86Registers::ebx);
#elif CPU(ARM64)
    jit.popPair(ARM64Registers::x19, ARM64Registers::x20);
#endif
    jit.emitFunctionEpilogue();
    jit.ret();
}

Vector<CCallHelpers::Label> emitCallbackEntries(CCallHelpers& jit, unsigned numberOfEntries, const ContextAddressEmitter& moveContextAddress)
{
    const NativeCC cc = nativeCCFor(jit);
    const auto integerArgumentGPRs = integerArgumentRegisters(cc);
    const auto floatArgumentFPRs = floatArgumentRegisters(cc);

    const unsigned frameBytes = saveAreaBytesOfCallback(cc) + static_cast<unsigned>(WTF::roundUpToMultipleOf<16>(sizeof(CallbackRegisters)));
    const int registersOffsetFromFP = -static_cast<int>(frameBytes);
#if CPU(X86_64)
    constexpr int saveAreaOffsetFromFP = -static_cast<int>(win64SaveAreaBytes);
#endif

    Vector<CCallHelpers::Label> entries;
    entries.reserveInitialCapacity(numberOfEntries);
    CCallHelpers::JumpList toBody;
    for (unsigned i = 0; i < numberOfEntries; ++i) {
        entries.append(jit.label());
        jit.emitIndirectCallTarget();
        jit.move(CCallHelpers::TrustedImm32(i), thunkScratchGPR);
        toBody.append(jit.jump());
    }

    toBody.link(&jit);
    jit.emitFunctionPrologue();

    jit.subPtr(CCallHelpers::TrustedImm32(frameBytes), CCallHelpers::stackPointerRegister);

#if CPU(X86_64)
    if (cc == NativeCC::Win64)
        emitSaveWin64Nonvolatiles(jit, saveAreaOffsetFromFP);
#endif

    for (unsigned i = 0; i < integerArgumentGPRs.size(); ++i)
        jit.store64(integerArgumentGPRs[i], CCallHelpers::Address(GPRInfo::callFrameRegister, registersOffsetFromFP + static_cast<int>(CallbackRegisters::offsetOfGPR(i))));
    for (unsigned i = 0; i < floatArgumentFPRs.size(); ++i)
        jit.storeDouble(floatArgumentFPRs[i], CCallHelpers::Address(GPRInfo::callFrameRegister, registersOffsetFromFP + static_cast<int>(CallbackRegisters::offsetOfFPR(i))));

    jit.move(thunkScratchGPR, GPRInfo::argumentGPR0);
    jit.addPtr(CCallHelpers::TrustedImm32(registersOffsetFromFP), GPRInfo::callFrameRegister, GPRInfo::argumentGPR1);
    jit.move(GPRInfo::callFrameRegister, GPRInfo::argumentGPR2);
    moveContextAddress(thunkScratchGPR);
    jit.loadPtr(CCallHelpers::Address(thunkScratchGPR, CallbackEntryContext::offsetOfCallbacks()), GPRInfo::argumentGPR3);
    jit.loadPtr(CCallHelpers::Address(thunkScratchGPR, CallbackEntryContext::offsetOfEnter()), thunkScratchGPR);
    jit.call(thunkScratchGPR, OperationPtrTag);

    // The body serves every signature: the caller reads the return register its signature names.
    const CCallHelpers::Address returnValue(GPRInfo::callFrameRegister, registersOffsetFromFP + static_cast<int>(CallbackRegisters::offsetOfReturnValue()));
    jit.load64(returnValue, GPRInfo::returnValueGPR);
    jit.loadDouble(returnValue, FPRInfo::returnValueFPR);

#if CPU(X86_64)
    if (cc == NativeCC::Win64)
        emitRestoreWin64Nonvolatiles(jit, saveAreaOffsetFromFP);
#endif
    jit.emitFunctionEpilogue();
    jit.ret();

    return entries;
}

} } // namespace JSC::FFI

#include "TargetCPUEnd.h"

#endif // USE(BUN_JSC_ADDITIONS) && FFI_STUBS_SUPPORTED
