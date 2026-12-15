/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <wtf/Platform.h>

#if ENABLE(AOT)

#include "AOTTarget.h"
#include "JSType.h"
#include "LinkBuffer.h"
#include "MacroAssemblerARM64.h"
#include "MacroAssemblerX86_64.h"
#include "TagRegistersMode.h"
#include "VirtualRegister.h"
#include <algorithm>
#include <wtf/ScopedLambda.h>
#include <wtf/SharedTask.h>

namespace JSC { namespace AOT {

// The number tag, which compiled code reads from the instance on X86_64 and keeps in a register on ARM64.
struct NumberTagOperand { };

// An address whose index is left out where `index` is InvalidGPRReg.
struct PlaceOperand {
    static PlaceOperand at(GPRReg base, int32_t offset) { return { base, InvalidGPRReg, JSC::MacroAssemblerOperands::TimesOne, offset }; }
    PlaceOperand withOffset(int32_t more) const { return { base, index, scale, offset + more }; }

    GPRReg base;
    GPRReg index;
    JSC::MacroAssemblerOperands::Scale scale;
    int32_t offset;
};

using TwoGPRs = std::array<GPRReg, 2>;
using ThreeGPRs = std::array<GPRReg, 3>;

// A build that is optimized for size calls a function for label().
template<typename AssemblerType>
[[gnu::flatten]] ALWAYS_INLINE JSC::MacroAssemblerOperands::Label labelInLine(AbstractMacroAssembler<AssemblerType>& jit) { return JSC::MacroAssemblerOperands::Label(&jit); }

#define AOT_DEFAULT(...) = __VA_ARGS__
#define AOT_ASSEMBLER_OPERATION(cpus, Result, name, parameters, arguments) Result name parameters;

class OperationsOfOtherCPU : public JSC::MacroAssemblerOperands {
protected:
    void construct();
    void destroy();
    void addLinkTaskImpl(Ref<SharedTask<void(TargetLinkBuffer&)>>&&);
#include "AOTTargetAssemblerOperations.def"
};

// It has a CCallHelpers for the processor that the thread compiles for, and it is what JSC::AOT means by that name.
class JS_EXPORT_PRIVATE TargetAssembler : public OperationsOfOtherCPU {
    WTF_MAKE_NONCOPYABLE(TargetAssembler);
    WTF_FORBID_HEAP_ALLOCATION;
public:
    using IsMacroAssemblerFront = void;

    static TargetAssembler& inFrontOf(void* realAssembler) { return *static_cast<TargetAssembler*>(realAssembler); }

    bool isForARM64() const { return isForOtherCPU() != ThisCPU::isARM64(); }

    template<typename T> T& as() { return *reinterpret_cast<T*>(m_storage.data()); }
    template<typename T> const T& as() const { return *reinterpret_cast<const T*>(m_storage.data()); }
    operator AbstractMacroAssemblerBase&() { return as<AbstractMacroAssemblerBase>(); }

    // For generators outside aot/, which have a definition for each processor.
    decltype(auto) withCCallHelpers(const auto& functor)
    {
#if ENABLE(AOT_CROSS_COMPILATION)
        if (isForOtherCPU()) [[unlikely]]
            return functor(as<CCallHelpersOfOtherCPU>());
#endif
        return functor(as<CCallHelpersOfThisCPU>());
    }

    CCallHelpersOfEitherCPU ofEitherCPU() { return withCCallHelpers([](auto& helpers) { return CCallHelpersOfEitherCPU { helpers }; }); }

    X86Assembler& x86Assembler()
    {
        ASSERT(!isForARM64());
        return as<MacroAssemblerX86_64>().m_assembler;
    }

    MacroAssemblerARM64::Assembler& arm64Assembler()
    {
        ASSERT(isForARM64());
        return as<MacroAssemblerARM64>().m_assembler;
    }

#if ENABLE(RETURN_ADDRESS_SIGNING)
    Label moveSignedPCRelativeAddress(PCRelativeReach reach) { return as<MacroAssemblerARM64>().moveSignedPCRelativeAddress(reach); }
#endif

#if ENABLE(BRANCH_TARGET_IDENTIFICATION)
    void emitIndirectCallTarget() { as<MacroAssemblerARM64>().emitIndirectCallTarget(); }
    void emitIndirectJumpTarget() { as<MacroAssemblerARM64>().emitIndirectJumpTarget(); }
    void emitIndirectCallOrJumpTarget() { as<MacroAssemblerARM64>().emitIndirectCallOrJumpTarget(); }
#else
    void emitIndirectCallTarget() { }
    void emitIndirectJumpTarget() { }
    void emitIndirectCallOrJumpTarget() { }
#endif

    AssemblerBuffer& buffer() { return isForARM64() ? arm64Assembler().buffer() : x86Assembler().buffer(); }
    size_t codeSize() const { return const_cast<TargetAssembler*>(this)->buffer().codeSize(); }
    const AssemblerPolicy& policy() const { return as<AbstractMacroAssemblerBase>().policy(); }
    unsigned boundLabelCount() const { return as<AbstractMacroAssemblerBase>().boundLabelCount(); }

    bool supportsAVX() const { return !isForARM64() && MacroAssemblerX86_64::supportsAVX(policy().features); }
    static bool supportsCountPopulation(CPUFeatureSet features) { return isARM64() || MacroAssemblerX86_64::supportsCountPopulation(features); }
    static bool supportsDoubleToInt32ConversionUsingJavaScriptSemantics(CPUFeatureSet features) { return isARM64() && MacroAssemblerARM64::supportsDoubleToInt32ConversionUsingJavaScriptSemantics(features); }

    static constexpr PerCPU stackPointerRegister { MacroAssemblerX86_64::stackPointerRegister, MacroAssemblerARM64::stackPointerRegister };
    static constexpr PerCPU framePointerRegister { MacroAssemblerX86_64::framePointerRegister, MacroAssemblerARM64::framePointerRegister };
    static constexpr PerCPU fpTempRegister { MacroAssemblerX86_64::fpTempRegister, MacroAssemblerARM64::fpTempRegister };
    static constexpr PerCPU<unsigned> numberOfRegisters() { return { MacroAssemblerX86_64::numberOfRegisters(), MacroAssemblerARM64::numberOfRegisters() }; }
    static constexpr PerCPU<unsigned> numberOfFPRegisters() { return { MacroAssemblerX86_64::numberOfFPRegisters(), MacroAssemblerARM64::numberOfFPRegisters() }; }
    // Of X86_64.
    static constexpr GPRReg s_scratchRegister = MacroAssemblerX86_64::s_scratchRegister;
    // Of ARM64.
    static constexpr GPRReg linkRegister = MacroAssemblerARM64::linkRegister;
    static constexpr GPRReg dataTempRegister = MacroAssemblerARM64::dataTempRegister;
    static constexpr GPRReg memoryTempRegister = MacroAssemblerARM64::memoryTempRegister;

    static constexpr PerCPU<bool> isMacroScratchRegister(PerCPUGPR reg) { return { reg.onX86_64 == s_scratchRegister, reg.onARM64 == dataTempRegister || reg.onARM64 == memoryTempRegister }; }

    static Address addressFor(VirtualRegister virtualRegister) { return Address(GPRInfo::callFrameRegister, virtualRegister.offset() * sizeof(Register)); }
    static Address lowWordFor(VirtualRegister virtualRegister) { return addressFor(virtualRegister).withOffset(LowWordOffset); }

#define AOT_OF_TARGET(call) (isARM64() ? MacroAssemblerARM64::call : MacroAssemblerX86_64::call)
    ALWAYS_INLINE static unsigned relocationSize(RelocationKind kind) { return AOT_OF_TARGET(relocationSize(kind)); }
    ALWAYS_INLINE static int64_t relocationReach(RelocationKind kind) { return AOT_OF_TARGET(relocationReach(kind)); }
    template<RelocationKind kind> static constexpr PerCPU<int64_t> reachOf { MacroAssemblerX86_64::relocationReach(kind), MacroAssemblerARM64::relocationReach(kind) };
    [[nodiscard]] ALWAYS_INLINE static bool setRelocationDistance(RelocationKind kind, std::span<uint8_t> instructions, int64_t distance) { return AOT_OF_TARGET(setRelocationDistance(kind, instructions, distance)); }
    [[nodiscard]] ALWAYS_INLINE static bool applyRelocation(RelocationKind kind, std::span<uint8_t> code, size_t site, size_t target) { return AOT_OF_TARGET(applyRelocation(kind, code, site, target)); }
    ALWAYS_INLINE static void clearRelocation(RelocationKind kind, std::span<uint8_t> instructions) { AOT_OF_TARGET(clearRelocation(kind, instructions)); }
#undef AOT_OF_TARGET

    template<typename Functor>
    void addLinkTask(const Functor& functor) { addLinkTaskImpl(createSharedTask<void(TargetLinkBuffer&)>(functor)); }

    template<typename RegisterType, unsigned numberOfRegisters>
    void shuffleRegisters(std::array<RegisterType, numberOfRegisters> sources, std::array<RegisterType, numberOfRegisters> destinations) { shuffleGPRs(sources, destinations); }

#include "AOTTargetAssemblerOperations.def"

    Jump branch64(RelationalCondition, GPRReg left, NumberTagOperand);
    Jump branchTest64(ResultCondition, GPRReg value, NumberTagOperand);
    void or64(NumberTagOperand, GPRReg dest);
    void add64(NumberTagOperand, GPRReg dest);
    void add64(NumberTagOperand, GPRReg source, GPRReg dest);
    void sub64(NumberTagOperand, GPRReg dest);
    void test64(ResultCondition, NumberTagOperand, GPRReg value, GPRReg dest);
    Jump branch32(RelationalCondition, PlaceOperand, GPRReg right);
    Jump branch32(RelationalCondition, PlaceOperand, TrustedImm32);
    Jump branchPtr(RelationalCondition, PlaceOperand, GPRReg right);
    Jump branchTest32(ResultCondition, PlaceOperand);
    void xor32(PlaceOperand, GPRReg dest);
    void load8(PlaceOperand, GPRReg dest);
    void load16(PlaceOperand, GPRReg dest);
    void load16SignedExtendTo32(PlaceOperand, GPRReg dest);
    void load32(PlaceOperand, GPRReg dest);
    void load32SignedExtendTo64(PlaceOperand, GPRReg dest);
    void load64(PlaceOperand, GPRReg dest);
    void store16(GPRReg source, PlaceOperand);
    void store32(GPRReg source, PlaceOperand);
    void storePtr(GPRReg source, PlaceOperand);

protected:
    TargetAssembler();
    ~TargetAssembler();

private:
    friend class OperationsOfOtherCPU;
    friend class TargetLinkBuffer;

    void addLinkTaskImpl(Ref<SharedTask<void(TargetLinkBuffer&)>>&&);

#if ENABLE(AOT_CROSS_COMPILATION)
    bool isForOtherCPU() const { return m_isForOtherCPU; }
#else
    static constexpr bool isForOtherCPU() { return false; }
#endif

    static constexpr size_t sizeOfMembersOfAssemblyHelpers = 2 * sizeof(void*) + 2 * sizeof(std::optional<Address>);
    alignas(void*) std::array<std::byte, std::max(sizeof(MacroAssemblerX86_64), sizeof(MacroAssemblerARM64)) + sizeOfMembersOfAssemblyHelpers> m_storage;
#if ENABLE(AOT_CROSS_COMPILATION)
    const bool m_isForOtherCPU;
#endif
};

#undef AOT_ASSEMBLER_OPERATION
#undef AOT_DEFAULT

#define AOT_FOR_EACH_LINK_BUFFER_OPERATION(macro) \
    macro(bool, didFailToAllocate, (), ()) \
    macro(bool, hasBranchOutOfReach, (), ()) \
    macro(bool, hasProcessAddress, (), ()) \
    macro(const AssemblerPolicy&, policy, (), ()) \
    macro(void*, debugAddress, (), ()) \
    macro(size_t, size, (), ()) \
    macro(uint32_t, offsetOf, (JSC::MacroAssemblerOperands::Label label), (label)) \
    macro(bool, link, (JSC::MacroAssemblerOperands::Label site, RelocationKind kind, JSC::MacroAssemblerOperands::Label target), (site, kind, target)) \
    macro(void, linkNearCall, (JSC::MacroAssemblerOperands::Call call, JSC::MacroAssemblerOperands::Label target), (call, target)) \
    macro(void, finalize, (bool dumpsDisassembly, ASCIILiteral name), (dumpsDisassembly, name))

#define AOT_DECLARE_LINK_BUFFER_OPERATION(Result, name, parameters, arguments) Result name parameters;

class LinkBufferOperationsOfOtherCPU {
protected:
    void construct(TargetAssembler&, std::span<uint8_t> memory, LinkBufferProfile);
    void destroy();
    AOT_FOR_EACH_LINK_BUFFER_OPERATION(AOT_DECLARE_LINK_BUFFER_OPERATION)
};

// The same for LinkBuffer.
class JS_EXPORT_PRIVATE TargetLinkBuffer : private LinkBufferOperationsOfOtherCPU {
    WTF_MAKE_NONCOPYABLE(TargetLinkBuffer);
    WTF_FORBID_HEAP_ALLOCATION;
public:
    using Profile = LinkBufferProfile;

    TargetLinkBuffer(TargetAssembler&, std::span<uint8_t> memory, Profile);
    ~TargetLinkBuffer();

    static TargetLinkBuffer& inFrontOf(void* realLinkBuffer) { return *static_cast<TargetLinkBuffer*>(realLinkBuffer); }

    AOT_FOR_EACH_LINK_BUFFER_OPERATION(AOT_DECLARE_LINK_BUFFER_OPERATION)

private:
    friend class LinkBufferOperationsOfOtherCPU;

    template<typename T> T& as() { return *reinterpret_cast<T*>(m_storage.data()); }

#if ENABLE(AOT_CROSS_COMPILATION)
    bool isForOtherCPU() const { return m_isForOtherCPU; }
#else
    static constexpr bool isForOtherCPU() { return false; }
#endif

    alignas(void*) std::array<std::byte, 48 * sizeof(void*)> m_storage;
#if ENABLE(AOT_CROSS_COMPILATION)
    const bool m_isForOtherCPU;
#endif
};

#undef AOT_DECLARE_LINK_BUFFER_OPERATION

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
