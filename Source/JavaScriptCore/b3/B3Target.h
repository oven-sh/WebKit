/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <wtf/Platform.h>

#if ENABLE(B3_JIT)

#include "CPU.h"
#include "CPUFeatureSet.h"
#include "FPRInfo.h"
#include "GPRInfo.h"
#include "RegisterSet.h"
#include <atomic>
#include <wtf/SetForScope.h>

#if JSC_KNOWS_ARM64
#include "ARM64Assembler.h"
#endif

namespace JSC { namespace B3 {

class CheckSpecial;
class Procedure;

namespace Air {
class CCallSpecial;
class Code;
struct GenerationContext;
struct Inst;
}

// What othercpu/ compiles and the rest of B3 calls. Only the ahead-of-time compiler names the table, so an executable without that compiler has nothing of it.
struct PhasesOfOtherCPU {
    bool (*lowerMacros)(Procedure&);
    void (*lowerToAir)(Procedure&);
    void (*generate)(Air::Code&, CCallHelpersOfOtherCPU&);
    bool (*isValidForm)(Air::Inst&, CPUFeatureSet);
    bool (*admitsStack)(Air::Inst&, unsigned argIndex);
    unsigned (*maxBytesOfFrameTeardown)(const Air::Code&);
    MacroAssemblerOperands::Jump (*generateCheck)(CheckSpecial&, Air::Inst&, CCallHelpersOfOtherCPU&, Air::GenerationContext&);
    MacroAssemblerOperands::Jump (*generateCCall)(Air::CCallSpecial&, Air::Inst&, CCallHelpersOfOtherCPU&);
    void (*generateDefaultPrologue)(CCallHelpersOfOtherCPU&, Air::Code&, Air::GenerationContext&);
};

#if ENABLE(AOT_CROSS_COMPILATION)

extern JS_EXPORT_PRIVATE const PhasesOfOtherCPU tableOfPhasesOfOtherCPU;
// Where a variable of the thread is not read by one instruction. It is never reset.
extern JS_EXPORT_PRIVATE std::atomic<bool> hasGeneratedForOtherCPU;
extern JS_EXPORT_PRIVATE constinit thread_local const PhasesOfOtherCPU* phasesOfOtherCPUOnThisThread;

ALWAYS_INLINE const PhasesOfOtherCPU* phasesOfOtherCPU()
{
#if OS(DARWIN) || OS(WINDOWS) || OS(ANDROID)
    if (!hasGeneratedForOtherCPU.load(std::memory_order_relaxed)) [[likely]]
        return nullptr;
#endif
    return phasesOfOtherCPUOnThisThread;
}

// A procedure is made, compiled and generated in one such scope, and nothing else that uses B3 runs in it.
class GeneratesForOtherCPUIf {
    WTF_MAKE_NONCOPYABLE(GeneratesForOtherCPUIf);
public:
    explicit GeneratesForOtherCPUIf(bool isForOtherCPU)
        : m_scope(phasesOfOtherCPUOnThisThread, isForOtherCPU ? &tableOfPhasesOfOtherCPU : nullptr)
    {
        if (isForOtherCPU)
            hasGeneratedForOtherCPU.store(true, std::memory_order_relaxed);
    }

private:
    SetForScope<const PhasesOfOtherCPU*> m_scope;
};

#define B3_TARGET_FUNCTION ALWAYS_INLINE

#else

constexpr const PhasesOfOtherCPU* phasesOfOtherCPU() { return nullptr; }

class GeneratesForOtherCPUIf {
public:
    explicit GeneratesForOtherCPUIf(bool) { }
};

#define B3_TARGET_FUNCTION constexpr

#endif

template<typename Choice>
struct TargetChosenBy {
    static B3_TARGET_FUNCTION bool isForOtherCPU() { return Choice::isForOtherCPU(); }
    static B3_TARGET_FUNCTION bool isARM64() { return isForOtherCPU() ? OtherCPU::isARM64() : ThisCPU::isARM64(); }
    static B3_TARGET_FUNCTION bool isX86() { return isForOtherCPU() ? OtherCPU::isX86() : ThisCPU::isX86(); }
    static B3_TARGET_FUNCTION bool isX86_64() { return isForOtherCPU() ? OtherCPU::isX86_64() : ThisCPU::isX86_64(); }
    static B3_TARGET_FUNCTION size_t prologueStackPointerDelta() { return isForOtherCPU() ? OtherCPU::prologueStackPointerDelta() : ThisCPU::prologueStackPointerDelta(); }

#if ENABLE(AOT_CROSS_COMPILATION)
#define B3_REGISTER_OF_TARGET(Type, Info, name) static B3_TARGET_FUNCTION Type name() { return isARM64() ? Info##ARM64::name : Info##X86_64::name; }
#define B3_REGISTER_SET_OF_TARGET(name) static RegisterSet name() { return isForOtherCPU() ? RegisterSetsOfOtherCPU::name() : RegisterSetsOfThisCPU::name(); }
    static B3_TARGET_FUNCTION GPRReg stackPointerRegister() { return isARM64() ? ARM64Registers::sp : X86Registers::esp; }
    static RegisterSet registersToSaveForCCall(RegisterSet live, const RuntimeLayout& layout) { return isForOtherCPU() ? RegisterSetsOfOtherCPU::registersToSaveForCCall(live, layout) : RegisterSetsOfThisCPU::registersToSaveForCCall(live, layout); }
    static RegisterSet reservedHardwareRegisters(const RuntimeLayout& layout) { return isForOtherCPU() ? RegisterSetsOfOtherCPU::reservedHardwareRegisters(layout) : RegisterSetsOfThisCPU::reservedHardwareRegisters(layout); }
#else
#define B3_REGISTER_OF_TARGET(Type, Info, name) static B3_TARGET_FUNCTION Type name() { return JSC::Info::name; }
#define B3_REGISTER_SET_OF_TARGET(name) static RegisterSet name() { return RegisterSet::name(); }
    static B3_TARGET_FUNCTION GPRReg stackPointerRegister() { return JSC::MacroAssembler::stackPointerRegister; }
    static RegisterSet registersToSaveForCCall(RegisterSet live, const RuntimeLayout& layout) { return RegisterSet::registersToSaveForCCall(live, layout); }
    static RegisterSet reservedHardwareRegisters(const RuntimeLayout& layout) { return RegisterSet::reservedHardwareRegisters(layout); }
#endif

    B3_REGISTER_OF_TARGET(GPRReg, GPRInfo, callFrameRegister)
    B3_REGISTER_OF_TARGET(GPRReg, GPRInfo, returnValueGPR)
    B3_REGISTER_OF_TARGET(GPRReg, GPRInfo, returnValueGPR2)
    B3_REGISTER_OF_TARGET(GPRReg, GPRInfo, argumentGPR0)
    B3_REGISTER_OF_TARGET(GPRReg, GPRInfo, argumentGPR3)
    B3_REGISTER_OF_TARGET(GPRReg, GPRInfo, nonPreservedNonArgumentGPR0)
    B3_REGISTER_OF_TARGET(FPRReg, FPRInfo, returnValueFPR)
    B3_REGISTER_OF_TARGET(unsigned, GPRInfo, numberOfArgumentRegisters)

    B3_REGISTER_SET_OF_TARGET(allGPRs)
    B3_REGISTER_SET_OF_TARGET(allFPRs)
    B3_REGISTER_SET_OF_TARGET(allRegisters)
    B3_REGISTER_SET_OF_TARGET(allScalarRegisters)
    B3_REGISTER_SET_OF_TARGET(stackRegisters)
    B3_REGISTER_SET_OF_TARGET(macroClobberedGPRs)
    B3_REGISTER_SET_OF_TARGET(macroClobberedFPRs)
    B3_REGISTER_SET_OF_TARGET(calleeSaveRegisters)

#undef B3_REGISTER_OF_TARGET
#undef B3_REGISTER_SET_OF_TARGET
};

struct ChoiceOfThisThread {
    static B3_TARGET_FUNCTION bool isForOtherCPU() { return !!phasesOfOtherCPU(); }
};

template<bool choice>
struct ChoiceOfTranslationUnit {
    static constexpr bool isForOtherCPU() { return choice; }
};

// Behind TargetCPUBegin.h this name means the processor that the translation unit is compiled for, and the questions are answered by the compiler.
using B3Target = TargetChosenBy<ChoiceOfThisThread>;

#if ENABLE(AOT_CROSS_COMPILATION)

// These hide the names of JSC that mean the processor that we run on. Behind `using namespace B3` those win, because they are no templates.
template<typename = void> ALWAYS_INLINE bool isARM64() { return B3Target::isARM64(); }
template<typename = void> ALWAYS_INLINE bool isX86() { return B3Target::isX86(); }
template<typename = void> ALWAYS_INLINE bool isX86_64() { return B3Target::isX86_64(); }
template<typename = void> ALWAYS_INLINE size_t prologueStackPointerDelta() { return B3Target::prologueStackPointerDelta(); }
#if defined(BUILDING_JavaScriptCore)
class GPRInfo;
class FPRInfo;
#endif
#if JSC_COMPILES_FOR_THIS_CPU
using MacroAssembler = MacroAssemblerOperands;
#endif

#endif

#undef B3_TARGET_FUNCTION

} // namespace B3

#if ENABLE(AOT_CROSS_COMPILATION) && JSC_COMPILES_FOR_THIS_CPU

// `using namespace B3` would leave them with two meanings.
#define B3_KEEP_NAMES_OF_THIS_CPU_IN(name) \
    namespace name { \
    using JSC::GPRInfo; \
    using JSC::FPRInfo; \
    using JSC::MacroAssembler; \
    }
B3_KEEP_NAMES_OF_THIS_CPU_IN(FTL)
B3_KEEP_NAMES_OF_THIS_CPU_IN(Wasm)
#undef B3_KEEP_NAMES_OF_THIS_CPU_IN

#endif

} // namespace JSC

#endif // ENABLE(B3_JIT)
