/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <wtf/Platform.h>

#if ENABLE(AOT)

#include "AOTWireEnums.h"
#include "CPU.h"
#include "CPUFeatureSet.h"
#include "FPRInfo.h"
#include "GPRInfo.h"
#include "RegisterSet.h"
#include "RuntimeLayout.h"
#include <array>
#include <span>
#include <type_traits>

// The compiler is compiled once and writes code for either processor, so what depends on the processor is read at run time, from the thread.
// What runs beside compiled code means the processor that it runs on. It says so: onThisCPU(), JSC::GPRInfo, CPU().

namespace JSC { namespace AOT {

using Architecture = Wire::Architecture;

constexpr Architecture hostArchitecture() { return ThisCPU::isX86_64() ? Architecture::X86_64 : Architecture::ARM64; }

enum class BuiltinPlatform : uint8_t;

#define FOR_EACH_AOT_FACT_OF_TARGET_RUNTIME(macro) \
    macro(size_t, imagePageSize, imagePageSizeOfThisRuntime) \
    macro(size_t, largestPageSizeOfInstance, instancePagesOfThisRuntime.largestPageSize) \
    macro(size_t, distanceFromInstanceToPageEdge, instancePagesOfThisRuntime.distanceToPageEdge) \
    macro(bool, loopPollPageLiesAboveInstance, instancePagesOfThisRuntime.loopPollPageLiesAboveInstance) \
    macro(size_t, sizeOfLoopPoll, sizeOfLoopPollOfThisRuntime) \
    macro(bool, leavesPreserveMost, AOT_LEAVES_PRESERVE_MOST) \
    macro(uint32_t, minLengthOfGrowingText, minLengthOfGrowingTextOfThisRuntime)

// The executable that is going to load the image, as its RuntimeDescription tells it.
struct TargetRuntime {
    Architecture architecture;
    BuiltinPlatform platform;
    Wire::ImageForm imageForm;
    CPUFeatureSet cpuFeatures;
    uint64_t stampOfFacts;
    RuntimeLayout layout;
#define AOT_DECLARE_FACT(Type, name, valueInThisRuntime) Type name;
    FOR_EACH_AOT_FACT_OF_TARGET_RUNTIME(AOT_DECLARE_FACT)
#undef AOT_DECLARE_FACT
};

extern JS_EXPORT_PRIVATE constinit const TargetRuntime thisRuntimeAsTarget;

#if ENABLE(AOT_CROSS_COMPILATION)

struct TargetOfThread {
    static constexpr int64_t lowestChoice = -1;
    static constexpr int64_t endOfChoicesOnX86_64 = 16;
    static constexpr int64_t endOfChoicesOnARM64 = 32;
    static constexpr bool holdsChoice(int64_t onX86_64, int64_t onARM64) { return onX86_64 >= lowestChoice && onX86_64 < endOfChoicesOnX86_64 && onARM64 >= lowestChoice && onARM64 < endOfChoicesOnARM64; }

    constexpr TargetOfThread(Architecture architecture, const TargetRuntime& targetRuntime)
        : runtime(&targetRuntime)
        , isARM64(architecture == Architecture::ARM64)
    {
        for (int64_t onX86_64 = lowestChoice; onX86_64 < endOfChoicesOnX86_64; ++onX86_64) {
            for (int64_t onARM64 = lowestChoice; onARM64 < endOfChoicesOnARM64; ++onARM64)
                choices[onX86_64 - lowestChoice][onARM64 - lowestChoice] = static_cast<int8_t>(isARM64 ? onARM64 : onX86_64);
        }
    }

    const TargetRuntime* runtime;
    bool isARM64;
    // One load chooses between two small constants, such as the numbers of registers.
    std::array<std::array<int8_t, endOfChoicesOnARM64 - lowestChoice>, endOfChoicesOnX86_64 - lowestChoice> choices { };
};

extern JS_EXPORT_PRIVATE constinit thread_local TargetOfThread t_targetOfThread;
#if ASSERT_ENABLED
extern JS_EXPORT_PRIVATE constinit thread_local unsigned t_numberOfTargetScopes;
#endif

ALWAYS_INLINE const TargetOfThread& targetOfThread()
{
    ASSERT_WITH_MESSAGE(t_numberOfTargetScopes, "Only a thread that compiles has a target. What runs beside compiled code asks onThisCPU().");
    return t_targetOfThread;
}

ALWAYS_INLINE const TargetRuntime& targetRuntime() { return *targetOfThread().runtime; }
ALWAYS_INLINE const TargetRuntime& targetRuntimeOrThisRuntime() { return *t_targetOfThread.runtime; }
ALWAYS_INLINE bool isARM64() { return targetOfThread().isARM64; }
ALWAYS_INLINE bool isX86_64() { return !isARM64(); }
ALWAYS_INLINE bool isX86() { return !isARM64(); }

#define AOT_TARGET_FUNCTION ALWAYS_INLINE
#define AOT_OF_TARGET_CPU(function) (JSC::AOT::isForOtherCPU() ? function##OfOtherCPU : function)

#else

ALWAYS_INLINE const TargetRuntime& targetRuntime() { return thisRuntimeAsTarget; }
ALWAYS_INLINE const TargetRuntime& targetRuntimeOrThisRuntime() { return thisRuntimeAsTarget; }
using ThisCPU::isARM64;
using ThisCPU::isX86_64;
using ThisCPU::isX86;

#define AOT_TARGET_FUNCTION constexpr
#define AOT_OF_TARGET_CPU(function) function

#endif

AOT_TARGET_FUNCTION Architecture targetArchitecture() { return isARM64() ? Architecture::ARM64 : Architecture::X86_64; }
AOT_TARGET_FUNCTION bool isForOtherCPU() { return isARM64() != ThisCPU::isARM64(); }

ALWAYS_INLINE const RuntimeLayout& targetLayout() { return targetRuntime().layout; }
inline bool isForOtherPlatform() { return isForOtherCPU() || targetRuntime().platform != thisRuntimeAsTarget.platform; }

void constantDependsOnTarget();

// A constant with a value for each processor. It is a constant expression of type T where the two agree.
template<typename T>
struct PerCPU {
    using Type = T;
    using IsChosenByTarget = void;

    constexpr PerCPU(T x86_64, T arm64)
        : onX86_64(x86_64)
        , onARM64(arm64)
    {
    }

    explicit constexpr PerCPU(T both)
        : onX86_64(both)
        , onARM64(both)
    {
    }

    template<typename U> requires (!std::is_same_v<T, U>)
    explicit constexpr PerCPU(PerCPU<U> other)
        : onX86_64(static_cast<T>(other.onX86_64))
        , onARM64(static_cast<T>(other.onARM64))
    {
    }

    constexpr T on(Architecture architecture) const { return architecture == Architecture::ARM64 ? onARM64 : onX86_64; }
    constexpr T onThisCPU() const { return on(hostArchitecture()); }

    ALWAYS_INLINE constexpr T ofTarget() const
    {
#if ENABLE(AOT_CROSS_COMPILATION)
        if consteval {
            if (!(onX86_64 == onARM64))
                constantDependsOnTarget();
            return onX86_64;
        } else {
            if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) {
                if ((ASSERT_ENABLED || __builtin_constant_p(onX86_64 == onARM64)) && onX86_64 == onARM64)
                    return onX86_64;
                if constexpr (!std::is_same_v<T, bool>) {
                    int64_t x86_64 = static_cast<int64_t>(onX86_64);
                    int64_t arm64 = static_cast<int64_t>(onARM64);
                    if (__builtin_constant_p(x86_64) && __builtin_constant_p(arm64) && TargetOfThread::holdsChoice(x86_64, arm64))
                        return static_cast<T>(targetOfThread().choices[x86_64 - TargetOfThread::lowestChoice][arm64 - TargetOfThread::lowestChoice]);
                }
            }
            return isARM64() ? onARM64 : onX86_64;
        }
#else
        return onThisCPU();
#endif
    }

    ALWAYS_INLINE constexpr operator T() const { return ofTarget(); }

    T onX86_64;
    T onARM64;
};

template<typename T> inline constexpr bool isPerCPU = false;
template<typename T> inline constexpr bool isPerCPU<PerCPU<T>> = true;

template<typename T> constexpr T valueOn(Architecture, T value) { return value; }
template<typename T> constexpr T valueOn(Architecture architecture, PerCPU<T> value) { return value.on(architecture); }
template<typename T> ALWAYS_INLINE constexpr T valueOfTarget(T value) { return value; }
template<typename T> ALWAYS_INLINE constexpr T valueOfTarget(PerCPU<T> value) { return value.ofTarget(); }

consteval bool holdsOnX86_64(auto condition) { return valueOn(Architecture::X86_64, condition); }
consteval bool holdsOnARM64(auto condition) { return valueOn(Architecture::ARM64, condition); }

// The functor is called with each Architecture.
constexpr auto onEachCPU(const auto& functor) { return PerCPU { functor(Architecture::X86_64), functor(Architecture::ARM64) }; }
constexpr bool holdsOnEachCPU(const auto& functor) { return functor(Architecture::X86_64) && functor(Architecture::ARM64); }

// The functor is compiled for each Architecture, which it takes as a constant. For what would ask at each turn of a loop.
ALWAYS_INLINE decltype(auto) withTargetArchitectureAsConstant(const auto& functor)
{
#if ENABLE(AOT_CROSS_COMPILATION)
    if (isARM64())
        return functor(std::integral_constant<Architecture, Architecture::ARM64> { });
    return functor(std::integral_constant<Architecture, Architecture::X86_64> { });
#else
    return functor(std::integral_constant<Architecture, hostArchitecture()> { });
#endif
}

template<typename T> concept NumberOrEnum = std::is_arithmetic_v<T> || std::is_enum_v<T>;

#define AOT_PER_CPU_OPERATOR(op) \
    template<typename T, typename U> \
    ALWAYS_INLINE constexpr auto operator op(PerCPU<T> left, PerCPU<U> right) { return PerCPU { left.onX86_64 op right.onX86_64, left.onARM64 op right.onARM64 }; } \
    template<typename T, NumberOrEnum U> \
    ALWAYS_INLINE constexpr auto operator op(PerCPU<T> left, U right) \
    { \
        if (__builtin_is_constant_evaluated() || __builtin_constant_p(right)) \
            return PerCPU { left.onX86_64 op right, left.onARM64 op right }; \
        return PerCPU { left.ofTarget() op right }; \
    } \
    template<NumberOrEnum T, typename U> \
    ALWAYS_INLINE constexpr auto operator op(T left, PerCPU<U> right) \
    { \
        if (__builtin_is_constant_evaluated() || __builtin_constant_p(left)) \
            return PerCPU { left op right.onX86_64, left op right.onARM64 }; \
        return PerCPU { left op right.ofTarget() }; \
    }
AOT_PER_CPU_OPERATOR(+)
AOT_PER_CPU_OPERATOR(-)
AOT_PER_CPU_OPERATOR(*)
AOT_PER_CPU_OPERATOR(/)
AOT_PER_CPU_OPERATOR(%)
AOT_PER_CPU_OPERATOR(&)
AOT_PER_CPU_OPERATOR(|)
AOT_PER_CPU_OPERATOR(<<)
AOT_PER_CPU_OPERATOR(>>)
IGNORE_WARNINGS_BEGIN("sign-compare")
AOT_PER_CPU_OPERATOR(==)
AOT_PER_CPU_OPERATOR(!=)
AOT_PER_CPU_OPERATOR(<)
AOT_PER_CPU_OPERATOR(<=)
AOT_PER_CPU_OPERATOR(>)
AOT_PER_CPU_OPERATOR(>=)
IGNORE_WARNINGS_END
#undef AOT_PER_CPU_OPERATOR

template<typename T> ALWAYS_INLINE constexpr auto operator!(PerCPU<T> value) { return PerCPU { !value.onX86_64, !value.onARM64 }; }
template<typename T> ALWAYS_INLINE constexpr auto operator-(PerCPU<T> value) { return PerCPU { -value.onX86_64, -value.onARM64 }; }
template<typename T> ALWAYS_INLINE constexpr auto operator~(PerCPU<T> value) { return PerCPU { ~value.onX86_64, ~value.onARM64 }; }

template<typename T>
struct PerCPUSpan {
    constexpr std::span<const T> on(Architecture architecture) const { return architecture == Architecture::ARM64 ? onARM64 : onX86_64; }
    constexpr std::span<const T> onThisCPU() const { return on(hostArchitecture()); }
    std::span<const T> ofTarget() const { return isARM64() ? onARM64 : onX86_64; }
    operator std::span<const T>() const { return ofTarget(); }

    constexpr PerCPU<size_t> size() const { return { onX86_64.size(), onARM64.size() }; }
    bool empty() const { return ofTarget().empty(); }
    auto begin() const { return ofTarget().begin(); }
    auto end() const { return ofTarget().end(); }
    const T& operator[](size_t index) const { return ofTarget()[index]; }

    std::span<const T> onX86_64;
    std::span<const T> onARM64;
};

using PerCPUGPR = PerCPU<GPRReg>;
using PerCPUFPR = PerCPU<FPRReg>;

template<typename... Registers> requires (isPerCPU<Registers> || ...)
constexpr PerCPU<bool> noOverlap(Registers... registers)
{
    if consteval {
        return { JSC::noOverlap(valueOn(Architecture::X86_64, registers)...), JSC::noOverlap(valueOn(Architecture::ARM64, registers)...) };
    } else {
        return PerCPU { JSC::noOverlap(valueOfTarget(registers)...) };
    }
}
using JSC::noOverlap;

template<size_t divisor, typename T>
constexpr PerCPU<T> roundUpToMultipleOf(PerCPU<T> value) { return { WTF::roundUpToMultipleOf<divisor>(value.onX86_64), WTF::roundUpToMultipleOf<divisor>(value.onARM64) }; }
using WTF::roundUpToMultipleOf;

// These hide the names of JSC that mean the processor that we run on.

#define AOT_PER_CPU_MEMBER(Info, name) static constexpr PerCPU name { Info##X86_64::name, Info##ARM64::name };

struct GPRInfo {
    AOT_PER_CPU_MEMBER(GPRInfo, argumentGPR0)
    AOT_PER_CPU_MEMBER(GPRInfo, argumentGPR1)
    AOT_PER_CPU_MEMBER(GPRInfo, argumentGPR2)
    AOT_PER_CPU_MEMBER(GPRInfo, argumentGPR3)
    AOT_PER_CPU_MEMBER(GPRInfo, argumentGPR4)
    AOT_PER_CPU_MEMBER(GPRInfo, argumentGPR5)
    AOT_PER_CPU_MEMBER(GPRInfo, callFrameRegister)
    AOT_PER_CPU_MEMBER(GPRInfo, jitDataRegister)
    AOT_PER_CPU_MEMBER(GPRInfo, nonPreservedNonArgumentGPR0)
    AOT_PER_CPU_MEMBER(GPRInfo, notCellMaskRegister)
    AOT_PER_CPU_MEMBER(GPRInfo, numberOfArgumentRegisters)
    AOT_PER_CPU_MEMBER(GPRInfo, numberTagRegister)
    AOT_PER_CPU_MEMBER(GPRInfo, regCS0)
    AOT_PER_CPU_MEMBER(GPRInfo, regT0)
    AOT_PER_CPU_MEMBER(GPRInfo, regT1)
    AOT_PER_CPU_MEMBER(GPRInfo, regT3)
    AOT_PER_CPU_MEMBER(GPRInfo, returnValueGPR)
    AOT_PER_CPU_MEMBER(GPRInfo, returnValueGPR2)
    AOT_PER_CPU_MEMBER(GPRInfo, wasmBoundsCheckingSizeRegister)
    AOT_PER_CPU_MEMBER(GPRInfo, wasmContextInstancePointer)
    AOT_PER_CPU_MEMBER(GPRInfo, wasmScratchGPR0)

    ALWAYS_INLINE static constexpr PerCPUGPR toArgumentRegister(unsigned index)
    {
        return { index < GPRInfoX86_64::numberOfArgumentRegisters ? GPRInfoX86_64::toArgumentRegister(index) : InvalidGPRReg, GPRInfoARM64::toArgumentRegister(index) };
    }
};

struct FPRInfo {
    AOT_PER_CPU_MEMBER(FPRInfo, argumentFPR0)
    AOT_PER_CPU_MEMBER(FPRInfo, argumentFPR1)
    AOT_PER_CPU_MEMBER(FPRInfo, argumentFPR2)
    AOT_PER_CPU_MEMBER(FPRInfo, fpRegT0)
    AOT_PER_CPU_MEMBER(FPRInfo, fpRegT1)
    AOT_PER_CPU_MEMBER(FPRInfo, fpRegT2)
    AOT_PER_CPU_MEMBER(FPRInfo, fpRegT3)
    AOT_PER_CPU_MEMBER(FPRInfo, nonPreservedNonArgumentFPR0)
    AOT_PER_CPU_MEMBER(FPRInfo, numberOfArgumentRegisters)
    AOT_PER_CPU_MEMBER(FPRInfo, returnValueFPR)

    ALWAYS_INLINE static constexpr PerCPUFPR toArgumentRegister(unsigned index) { return { FPRInfoX86_64::toArgumentRegister(index), FPRInfoARM64::toArgumentRegister(index) }; }
};

#undef AOT_PER_CPU_MEMBER

constexpr PerCPU<size_t> prologueStackPointerDelta() { return { sizeof(CPURegister), 2 * sizeof(CPURegister) }; }
static_assert(prologueStackPointerDelta().onThisCPU() == ThisCPU::prologueStackPointerDelta());

inline constexpr PerCPU numberOfCPUFeatures { numberOfX86_64CPUFeatures, numberOfARM64CPUFeatures };

// The static functions of RegisterSet mean the processor that the translation unit is compiled for.
struct TargetRegisters {
#if ENABLE(AOT_CROSS_COMPILATION)
#define AOT_OF_TARGET(call) (isForOtherCPU() ? RegisterSetsOfOtherCPU::call : RegisterSetsOfThisCPU::call)
#else
#define AOT_OF_TARGET(call) RegisterSet::call
#endif
    static RegisterSet allFPRs() { return AOT_OF_TARGET(allFPRs()); }
    static RegisterSet allGPRs() { return AOT_OF_TARGET(allGPRs()); }
    static RegisterSet allScalarRegisters() { return AOT_OF_TARGET(allScalarRegisters()); }
    static RegisterSet calleeSaveRegisters() { return AOT_OF_TARGET(calleeSaveRegisters()); }
    static RegisterSet macroClobberedFPRs() { return AOT_OF_TARGET(macroClobberedFPRs()); }
    static RegisterSet macroClobberedGPRs() { return AOT_OF_TARGET(macroClobberedGPRs()); }
    static RegisterSet reservedHardwareRegisters() { return AOT_OF_TARGET(reservedHardwareRegisters(targetRuntime().layout)); }
    static RegisterSet runtimeTagRegisters() { return AOT_OF_TARGET(runtimeTagRegisters()); }
    static RegisterSet stackRegisters() { return AOT_OF_TARGET(stackRegisters()); }
    static RegisterSet vmCalleeSaveRegisters() { return AOT_OF_TARGET(vmCalleeSaveRegisters()); }
    static RegisterSet registersToSaveForCCall(RegisterSet live) { return AOT_OF_TARGET(registersToSaveForCCall(live, targetRuntime().layout)); }
    static RegisterAtOffsetList* vmCalleeSaveRegisterOffsets() { return AOT_OF_TARGET(vmCalleeSaveRegisterOffsets()); }
#undef AOT_OF_TARGET
};

#undef AOT_TARGET_FUNCTION

class TargetAssembler;
class TargetLinkBuffer;
using AssemblyHelpers = TargetAssembler;
using CCallHelpers = TargetAssembler;
using LinkBuffer = TargetLinkBuffer;
using MacroAssembler = TargetAssembler;

// While it lives, the thread compiles for that runtime.
class TargetScope {
    WTF_MAKE_NONCOPYABLE(TargetScope);
public:
#if ENABLE(AOT_CROSS_COMPILATION)
    explicit TargetScope(const TargetRuntime& target)
        : m_outer(targetRuntimeOrThisRuntime())
    {
        if (&target != &m_outer) [[unlikely]]
            enter(target);
#if ASSERT_ENABLED
        ++t_numberOfTargetScopes;
#endif
    }

    ~TargetScope()
    {
        if (&targetRuntime() != &m_outer) [[unlikely]]
            enter(m_outer);
#if ASSERT_ENABLED
        --t_numberOfTargetScopes;
#endif
    }

private:
    JS_EXPORT_PRIVATE static void enter(const TargetRuntime&);

    const TargetRuntime& m_outer;
#else
    explicit TargetScope(const TargetRuntime& target) { RELEASE_ASSERT(target.architecture == thisRuntimeAsTarget.architecture && target.platform == thisRuntimeAsTarget.platform && target.stampOfFacts == thisRuntimeAsTarget.stampOfFacts); }
#endif
};

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
