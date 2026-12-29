/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTStubsCallFrames.h"

#if ENABLE(AOT)

#include "AOTInstance.h"
#include "AOTSavedCodeAddresses.h"
#include "AOTStubAssembler.h"
#include "AOTStubFrames.h"
#include "CallFrame.h"
#include <wtf/MathExtras.h>

namespace JSC { namespace AOT {

using Address = CCallHelpers::Address;
using Jump = CCallHelpers::Jump;
using Label = CCallHelpers::Label;
using TrustedImm32 = CCallHelpers::TrustedImm32;

static constexpr PerCPUGPR frameRecordGPR { CCallHelpers::s_scratchRegister, ARM64Registers::x12 };
static constexpr PerCPUGPR stackWordGPR { X86Registers::eax, ARM64Registers::x13 };
static constexpr PerCPUGPR listReturnAddressGPR { X86Registers::r10, ARM64Registers::x14 };

// Of X86_64.
static constexpr GPRReg returnAddressGPR = CCallHelpers::s_scratchRegister;
static constexpr FPRReg parkedStackWordFPR = X86Registers::xmm8;
static constexpr FPRReg parkedListReturnAddressFPR = X86Registers::xmm9;

static_assert([] {
    for (unsigned index = 0; index < numberOfDirectArgumentGPRs; ++index) {
        if (directArgumentGPR(index).onX86_64 == frameRecordGPR.onX86_64)
            return false;
    }
    for (unsigned index = 0; index < numberOfDirectArgumentFPRs; ++index) {
        if (directArgumentFPR(index) == parkedStackWordFPR || directArgumentFPR(index) == parkedListReturnAddressFPR)
            return false;
    }
    return noOverlap(frameRecordGPR, stackWordGPR, listReturnAddressGPR, calleeGPR, valueEntryGPR, instanceGPR, cellCageBaseGPR).onX86_64;
}());

static_assert([] {
    for (unsigned index = 0; index < numberOfDirectArgumentGPRs; ++index) {
        if (!noOverlap(directArgumentGPR(index), frameRecordGPR, stackWordGPR, listReturnAddressGPR).onARM64)
            return false;
    }
    return noOverlap(frameRecordGPR, stackWordGPR, listReturnAddressGPR, thisGPR, countGPR, calleeGPR, valueEntryGPR, instanceGPR, cellCageBaseGPR).onARM64;
}());

void emitSpillArgumentRegisters(CCallHelpers& jit)
{
    if (isX86_64()) {
        jit.pop(returnAddressGPR);
        for (unsigned i = numberOfArgumentGPRs; i--;)
            jit.push(argumentGPR(i));
        jit.push(returnAddressGPR);
    } else {
        static_assert(holdsOnARM64(!(numberOfArgumentGPRs % 2)));
        jit.subPtr(TrustedImm32(sizeOfSpilledArgumentRegisters), sp);
        for (unsigned i = 0; i < numberOfArgumentGPRs; i += 2)
            jit.storePair64(argumentGPR(i), argumentGPR(i + 1), sp, TrustedImm32(i * sizeOfStackWord));
    }
}

void emitDropSpilledArgumentRegisters(CCallHelpers& jit)
{
    if (isX86_64()) {
        jit.pop(returnAddressGPR);
        jit.addPtr(TrustedImm32(sizeOfSpilledArgumentRegisters), sp);
        jit.push(returnAddressGPR);
    } else
        jit.addPtr(TrustedImm32(sizeOfSpilledArgumentRegisters), sp);
}

void emitReturnDroppingSpilledArgumentRegisters(CCallHelpers& jit)
{
    if (isX86_64())
        jit.retAndPop(sizeOfSpilledArgumentRegisters);
    else {
        emitDropSpilledArgumentRegisters(jit);
        jit.ret();
    }
}

void emitDropArgumentListFrames(CCallHelpers& jit, GPRReg scratch)
{
    ASSERT(scratch != instanceGPR);
    Label again = jit.label();
    Jump isNotArgumentListFrame = emitBranchOnCallerReturnAddress(jit, CCallHelpers::NotEqual, StubFrameKind::ArgumentList, scratch);
    jit.emitFunctionEpilogue();
    jit.jump().linkTo(again, &jit);
    isNotArgumentListFrame.link(&jit);
}

static void emitFindListFrameRecord(CCallHelpers& jit, unsigned bytesAboveFrameRecord)
{
    jit.move(fp, frameRecordGPR);
#if ENABLE(RETURN_ADDRESS_SIGNING)
    const HeldReturnAddress returnAddress = HeldReturnAddress::loadLosingLinkRegister(jit, frameRecordGPR, stackWordGPR);
    Jump isNotOnListFrame = returnAddress.branch(jit, CCallHelpers::NotEqual, StubFrameKind::ArgumentList);
    Label nextFrame = jit.label();
    jit.loadPtr(Address(frameRecordGPR, CallFrame::callerFrameOffset()), frameRecordGPR);
    emitBranchOnReturnAddressOfFrameRecord(jit, CCallHelpers::Equal, frameRecordGPR, StubFrameKind::ArgumentList, stackWordGPR).linkTo(nextFrame, &jit);
    jit.move(TrustedImm32(1), listReturnAddressGPR);
#else
    jit.loadPtr(returnAddressOfStubWithoutSignature(StubFrameKind::ArgumentList), listReturnAddressGPR);
    const HeldReturnAddress returnAddress = HeldReturnAddress::loadLosingLinkRegister(jit, frameRecordGPR, stackWordGPR);
    Jump isNotOnListFrame = jit.branchPtr(CCallHelpers::NotEqual, stackWordGPR, listReturnAddressGPR);
    Label nextFrame = jit.label();
    jit.loadPtr(Address(frameRecordGPR, CallFrame::callerFrameOffset()), frameRecordGPR);
    jit.loadPtr(Address(frameRecordGPR, CallFrame::returnPCOffset()), stackWordGPR);
    jit.branchPtr(CCallHelpers::Equal, stackWordGPR, listReturnAddressGPR).linkTo(nextFrame, &jit);
#endif
    Jump reusesListFrame = jit.jump();

    isNotOnListFrame.link(&jit);
    if (bytesAboveFrameRecord) {
        const GPRReg callerFrame = listReturnAddressGPR;
        jit.loadPtr(Address(frameRecordGPR, CallFrame::callerFrameOffset()), callerFrame);
        jit.addPtr(TrustedImm32(bytesAboveFrameRecord), frameRecordGPR);
        jit.storePtr(callerFrame, Address(frameRecordGPR, CallFrame::callerFrameOffset()));
        returnAddress.storeInFrameRecord(jit, frameRecordGPR);
    }
    jit.move(TrustedImm32(0), listReturnAddressGPR);
    reusesListFrame.link(&jit);
}

static void emitRestoreParkedRegisters([[maybe_unused]] CCallHelpers& jit)
{
    if (isX86_64()) {
        jit.moveDoubleTo64(parkedStackWordFPR, stackWordGPR);
        jit.moveDoubleTo64(parkedListReturnAddressFPR, listReturnAddressGPR);
    }
}

static void emitMoveStackWords(CCallHelpers& jit, unsigned numberOfWords, unsigned bytesAboveFrameRecord)
{
    ASSERT(!(bytesAboveFrameRecord % stackAlignmentBytes()));
    if (isX86_64()) {
        jit.move64ToDouble(stackWordGPR, parkedStackWordFPR);
        jit.move64ToDouble(listReturnAddressGPR, parkedListReturnAddressFPR);
    }
    emitFindListFrameRecord(jit, bytesAboveFrameRecord);
    const int32_t size = static_cast<int32_t>(WTF::roundUpToMultipleOf<stackAlignmentBytes()>(numberOfWords * sizeOfStackWord));
    for (unsigned k = numberOfWords; k--;) {
        const int32_t offset = static_cast<int32_t>(k * sizeOfStackWord);
        jit.load64(Address(sp, offset), stackWordGPR);
        jit.store64(stackWordGPR, Address(frameRecordGPR, offset - size));
    }
    jit.move(frameRecordGPR, fp);
    jit.addPtr(TrustedImm32(-size), frameRecordGPR, sp);
}

void emitMoveStackWordsToArgumentListFrame(CCallHelpers& jit, unsigned numberOfWords, unsigned bytesAboveFrameRecord)
{
    emitMoveStackWords(jit, numberOfWords, bytesAboveFrameRecord);
    emitRestoreParkedRegisters(jit);
}

Jump emitMoveStackWordsKeepingReturnAddress(CCallHelpers& jit, unsigned numberOfWords, unsigned bytesAboveFrameRecord)
{
    emitMoveStackWords(jit, numberOfWords, bytesAboveFrameRecord);
    Jump isNewListFrame = jit.branchTestPtr(CCallHelpers::Zero, listReturnAddressGPR);
#if !ENABLE(RETURN_ADDRESS_SIGNING)
    if (isX86_64())
        jit.push(listReturnAddressGPR);
    else
        jit.move(listReturnAddressGPR, CCallHelpers::linkRegister);
#endif
    emitRestoreParkedRegisters(jit);
    Jump keepsReturnAddress = jit.jump();

    isNewListFrame.link(&jit);
    emitRestoreParkedRegisters(jit);
    return keepsReturnAddress;
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
