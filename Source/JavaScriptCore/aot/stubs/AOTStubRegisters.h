/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTStubLeafConvention.h"
#include "AOTTarget.h"
#include "MacroAssemblerARM64.h"
#include "MacroAssemblerX86_64.h"
#include "RegisterSet.h"
#include <algorithm>
#include <array>
#include <span>

namespace JSC { namespace AOT {

static constexpr PerCPUGPR instanceGPR = GPRInfo::jitDataRegister;
static constexpr PerCPUGPR cellCageBaseGPR { X86Registers::r14, ARM64Registers::x25 };
static constexpr PerCPUGPR throwWordGPR { X86Registers::r11, ARM64Registers::x16 };
static constexpr PerCPUGPR faultCallerLinkGPR { InvalidGPRReg, ARM64Registers::x16 };
static constexpr PerCPUGPR registerWrittenAtFaults { X86Registers::r11, faultCallerLinkGPR.onARM64 };

static constexpr PerCPU numberOfOperationArgumentGPRs = GPRInfo::numberOfArgumentRegisters;
ALWAYS_INLINE constexpr PerCPUGPR operationArgumentGPR(unsigned index) { return GPRInfo::toArgumentRegister(index); }

static constexpr PerCPU numberOfLeafArgumentGPRs = GPRInfo::numberOfArgumentRegisters;
ALWAYS_INLINE constexpr PerCPUGPR leafArgumentGPR(unsigned index) { return GPRInfo::toArgumentRegister(index); }

inline constexpr std::array<GPRReg, 1> unsavedCalleeSaveGPRsOnX86_64 { X86Registers::r12 };
inline constexpr std::array<GPRReg, 1> suspensionClobberedGPRsOnX86_64 { X86Registers::r15 };
inline constexpr std::array<FPRReg, 0> pinnedFPRsInFrameSavingFunctionsOnX86_64 { };
inline constexpr std::array<GPRReg, 0> unsavedCalleeSaveGPRsOnARM64 { };
inline constexpr std::array<GPRReg, 6> suspensionClobberedGPRsOnARM64 { ARM64Registers::x19, ARM64Registers::x20, ARM64Registers::x21, ARM64Registers::x22, ARM64Registers::x23, ARM64Registers::x24 };
inline constexpr std::array<FPRReg, 8> pinnedFPRsInFrameSavingFunctionsOnARM64 { ARM64Registers::q8, ARM64Registers::q9, ARM64Registers::q10, ARM64Registers::q11, ARM64Registers::q12, ARM64Registers::q13, ARM64Registers::q14, ARM64Registers::q15 };
static_assert(!(suspensionClobberedGPRsOnARM64.size() % 2));
inline constexpr PerCPUSpan<GPRReg> unsavedCalleeSaveGPRs { unsavedCalleeSaveGPRsOnX86_64, unsavedCalleeSaveGPRsOnARM64 };
inline constexpr PerCPUSpan<GPRReg> suspensionClobberedGPRs { suspensionClobberedGPRsOnX86_64, suspensionClobberedGPRsOnARM64 };
inline constexpr PerCPUSpan<FPRReg> pinnedFPRsInFrameSavingFunctions { pinnedFPRsInFrameSavingFunctionsOnX86_64, pinnedFPRsInFrameSavingFunctionsOnARM64 };

inline RegisterSet unsavedCalleeSaves() { return RegisterSet::fromIterable(unsavedCalleeSaveGPRs.ofTarget()); }
inline RegisterSet calleeSavesClobberedAtSuspensions() { return RegisterSet::fromIterable(suspensionClobberedGPRs.ofTarget()); }
inline RegisterSet registersClobberedByOperations() { return TargetRegisters::registersToSaveForCCall(TargetRegisters::allScalarRegisters()); }
inline RegisterSet registersClobberedByCompiledCalls() { return registersClobberedByOperations().merge(unsavedCalleeSaves()); }

inline RegisterSet registersClobberedByPreserveMostLeaves()
{
    RegisterSet clobbered = registersClobberedByOperations();
    if (!targetRuntime().leavesPreserveMost)
        return clobbered;
    if (isX86_64())
        clobbered.exclude(RegisterSet(X86Registers::ecx, X86Registers::esi, X86Registers::edi, X86Registers::r8, X86Registers::r9, X86Registers::r10));
    else
        clobbered.exclude(RegisterSet(ARM64Registers::x9, ARM64Registers::x10, ARM64Registers::x11, ARM64Registers::x12, ARM64Registers::x13, ARM64Registers::x14, ARM64Registers::x15));
    return clobbered;
}

enum class StubRegister : uint8_t { R0, A0, A1, A2, A3, A4, A5, A6, A7, T9, T10, T11, T12, T13, T14, T15, EntryT12, EntryT13, Operation };

constexpr GPRReg gprOnX86_64Of(StubRegister reg)
{
    switch (reg) {
    case StubRegister::R0:
    case StubRegister::Operation:
        return X86Registers::eax;
    case StubRegister::A0:
    case StubRegister::T12:
        return X86Registers::edi;
    case StubRegister::A1:
        return X86Registers::esi;
    case StubRegister::A2:
    case StubRegister::EntryT13:
        return X86Registers::edx;
    case StubRegister::A3:
    case StubRegister::T14:
    case StubRegister::EntryT12:
        return X86Registers::ecx;
    case StubRegister::A4:
    case StubRegister::T10:
        return X86Registers::r8;
    case StubRegister::A5:
    case StubRegister::T11:
        return X86Registers::r9;
    case StubRegister::A6:
    case StubRegister::A7:
        return InvalidGPRReg;
    case StubRegister::T9:
    case StubRegister::T15:
        return X86Registers::r10;
    case StubRegister::T13:
        return X86Registers::r12;
    }
    RELEASE_ASSERT_NOT_REACHED_UNDER_CONSTEXPR_CONTEXT();
}

constexpr GPRReg gprOnARM64Of(StubRegister reg)
{
    switch (reg) {
    case StubRegister::R0:
    case StubRegister::A0:
        return ARM64Registers::x0;
    case StubRegister::A1:
        return ARM64Registers::x1;
    case StubRegister::A2:
        return ARM64Registers::x2;
    case StubRegister::A3:
        return ARM64Registers::x3;
    case StubRegister::A4:
        return ARM64Registers::x4;
    case StubRegister::A5:
        return ARM64Registers::x5;
    case StubRegister::A6:
        return ARM64Registers::x6;
    case StubRegister::A7:
        return ARM64Registers::x7;
    case StubRegister::T9:
        return ARM64Registers::x9;
    case StubRegister::T10:
        return ARM64Registers::x10;
    case StubRegister::T11:
    case StubRegister::Operation:
        return ARM64Registers::x11;
    case StubRegister::T12:
    case StubRegister::EntryT12:
        return ARM64Registers::x12;
    case StubRegister::T13:
    case StubRegister::EntryT13:
        return ARM64Registers::x13;
    case StubRegister::T14:
        return ARM64Registers::x14;
    case StubRegister::T15:
        return ARM64Registers::x15;
    }
    RELEASE_ASSERT_NOT_REACHED_UNDER_CONSTEXPR_CONTEXT();
}

inline constexpr unsigned numberOfStubRegisters = static_cast<unsigned>(StubRegister::Operation) + 1;
inline constexpr uint8_t noMachineRegister = 0xff;
inline constexpr std::array<uint8_t, numberOfStubRegisters> stubRegistersOnX86_64 { 0, 7, 6, 2, 1, 8, 9, noMachineRegister, noMachineRegister, 10, 8, 9, 7, 12, 1, 10, 1, 2, 0 };
inline constexpr std::array<uint8_t, numberOfStubRegisters> stubRegistersOnARM64 { 0, 0, 1, 2, 3, 4, 5, 6, 7, 9, 10, 11, 12, 13, 14, 15, 12, 13, 11 };

static_assert(static_cast<uint8_t>(InvalidGPRReg) == noMachineRegister);

ALWAYS_INLINE constexpr PerCPUGPR gprOf(StubRegister reg)
{
    return { static_cast<GPRReg>(stubRegistersOnX86_64[static_cast<unsigned>(reg)]), static_cast<GPRReg>(stubRegistersOnARM64[static_cast<unsigned>(reg)]) };
}

ALWAYS_INLINE constexpr PerCPUGPR gprOf(PerCPU<StubRegister> reg) { return { gprOf(reg.onX86_64).onX86_64, gprOf(reg.onARM64).onARM64 }; }

template<typename... Names>
constexpr bool areDistinctOnEveryISA(Names... names)
{
    for (const auto& registers : { stubRegistersOnX86_64, stubRegistersOnARM64 }) {
        uint32_t seen = 0;
        for (StubRegister name : { names... }) {
            uint8_t number = registers[static_cast<unsigned>(name)];
            if (number == noMachineRegister)
                continue;
            if (seen & (1u << number))
                return false;
            seen |= 1u << number;
        }
    }
    return true;
}

static_assert([] {
    for (unsigned index = 0; index < numberOfStubRegisters; ++index) {
        StubRegister reg = static_cast<StubRegister>(index);
        if (gprOf(reg).onX86_64 != gprOnX86_64Of(reg) || gprOf(reg).onARM64 != gprOnARM64Of(reg))
            return false;
    }
    return true;
}());
static_assert(!areDistinctOnEveryISA(StubRegister::R0, StubRegister::A0) && !areDistinctOnEveryISA(StubRegister::T11, StubRegister::Operation));
static_assert(!areDistinctOnEveryISA(StubRegister::T12, StubRegister::A0) && areDistinctOnEveryISA(StubRegister::R0, StubRegister::A1, StubRegister::T13));

inline constexpr PerCPUGPR assertionScratchGPR { MacroAssemblerX86_64::s_scratchRegister, ARM64Registers::x12 };
inline constexpr PerCPUGPR preservingCallImmediateGPR { MacroAssemblerX86_64::s_scratchRegister, ARM64Registers::x9 };
inline constexpr PerCPUGPR leafFunctionGPR { MacroAssemblerX86_64::s_scratchRegister, ARM64Registers::x16 };

constexpr PerCPUSpan<GPRReg> alternateResultGPRs()
{
    static constexpr GPRReg registersOnX86_64[] = { X86Registers::ecx, X86Registers::edx, X86Registers::ebx, X86Registers::esi, X86Registers::r8, X86Registers::r15 };
    return { registersOnX86_64, { } };
}

constexpr PerCPUSpan<GPRReg> fewAlternateResultGPRs()
{
    static constexpr GPRReg registersOnX86_64[] = { X86Registers::ebx, X86Registers::esi, X86Registers::r15 };
    return { registersOnX86_64, { } };
}

inline constexpr std::array<GPRReg, 11> allocatableGPRsOnX86_64 { X86Registers::eax, X86Registers::ecx, X86Registers::edx, X86Registers::ebx, X86Registers::esi, X86Registers::edi, X86Registers::r8, X86Registers::r9, X86Registers::r10, X86Registers::r12, X86Registers::r15 };
inline constexpr std::array<GPRReg, 22> allocatableGPRsOnARM64 {
    ARM64Registers::x0, ARM64Registers::x1, ARM64Registers::x2, ARM64Registers::x3, ARM64Registers::x4, ARM64Registers::x5, ARM64Registers::x6, ARM64Registers::x7,
    ARM64Registers::x8, ARM64Registers::x9, ARM64Registers::x10, ARM64Registers::x11, ARM64Registers::x12, ARM64Registers::x13, ARM64Registers::x14, ARM64Registers::x15,
    ARM64Registers::x19, ARM64Registers::x20, ARM64Registers::x21, ARM64Registers::x22, ARM64Registers::x23, ARM64Registers::x24
};
inline constexpr PerCPUSpan<GPRReg> allocatableGPRs { allocatableGPRsOnX86_64, allocatableGPRsOnARM64 };
inline constexpr PerCPUGPR scratchImmediateGPR { MacroAssemblerX86_64::s_scratchRegister, MacroAssemblerARM64::memoryTempRegister };

inline constexpr StubRegister firstStubOperandRegister = StubRegister::R0;
inline constexpr StubRegister receiverAtSiteRegister = StubRegister::A2;
inline constexpr StubRegister stubImmediateRegister = StubRegister::T9;
inline constexpr PerCPU shortStubImmediateRegister { StubRegister::T12, StubRegister::T9 };
inline constexpr PerCPU scratchBesideShortStubImmediate { StubRegister::T9, StubRegister::T12 };
inline constexpr PerCPU copyEndOffsetRegister { StubRegister::T10, StubRegister::T14 };

static_assert(gprOf(StubRegister::R0) == GPRInfo::returnValueGPR);
static_assert(holdsOnEachCPU([](Architecture cpu) {
    const auto alternates = alternateResultGPRs().on(cpu);
    for (GPRReg reg : alternates) {
        if (!noOverlap(reg, gprOf(StubRegister::R0), gprOf(StubRegister::T9), gprOf(StubRegister::T11), gprOf(StubRegister::T12), gprOf(StubRegister::T13)).on(cpu))
            return false;
    }
    for (GPRReg reg : fewAlternateResultGPRs().on(cpu)) {
        if (std::ranges::find(alternates, reg) == alternates.end() || reg == gprOf(StubRegister::T10).on(cpu))
            return false;
        for (unsigned index = 2; index < numberOfOperationArgumentGPRs.on(cpu); ++index) {
            if (reg == operationArgumentGPR(index).on(cpu))
                return false;
        }
    }
    return true;
}));
static_assert(gprOf(StubRegister::A0) == GPRInfo::argumentGPR0 && gprOf(StubRegister::A1) == GPRInfo::argumentGPR1 && gprOf(StubRegister::A2) == GPRInfo::argumentGPR2);
static_assert(gprOf(StubRegister::A3) == GPRInfo::argumentGPR3 && gprOf(StubRegister::A4) == GPRInfo::argumentGPR4 && gprOf(StubRegister::A5) == GPRInfo::argumentGPR5);
static_assert(gprOf(StubRegister::A6).onARM64 == GPRInfoARM64::argumentGPR6 && gprOf(StubRegister::A7).onARM64 == GPRInfoARM64::argumentGPR7);
static_assert(holdsOnARM64(assertionScratchGPR == gprOf(StubRegister::T12)) && holdsOnARM64(preservingCallImmediateGPR == gprOf(stubImmediateRegister)));
static_assert(faultCallerLinkGPR.onARM64 == MacroAssemblerARM64::dataTempRegister && leafFunctionGPR.onARM64 == MacroAssemblerARM64::dataTempRegister);
static_assert(holdsOnEachCPU([](Architecture cpu) {
    for (unsigned index = 0; index < numberOfOperationArgumentGPRs.on(cpu); ++index) {
        if (!noOverlap(operationArgumentGPR(index), gprOf(StubRegister::Operation), gprOf(stubImmediateRegister)).on(cpu))
            return false;
    }
    return true;
}));
static_assert(holdsOnEachCPU([](Architecture cpu) {
    for (unsigned index = 0; index < numberOfLeafArgumentGPRs.on(cpu); ++index) {
        if (leafArgumentGPR(index).on(cpu) == leafFunctionGPR.on(cpu))
            return false;
    }
    return true;
}));

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
