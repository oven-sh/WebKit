/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTTargetAssembler.h"

#if ENABLE(AOT)

#include "AOTInliningAcrossFiles.h"
#include "AOTInstance.h"
#include "CCallHelpers.h"

namespace JSC { namespace AOT {

#include "TargetCPUBegin.h"

using CCallHelpersOfTarget = JSC::CCallHelpers;
using MacroAssemblerBaseOfTarget = JSC::MacroAssemblerBase;
using LinkBufferOfTarget = JSC::LinkBuffer;

#define AOT_ON_Both(onTarget, elsewhere) onTarget
#if CPU(X86_64)
#define AOT_ON_X86_64(onTarget, elsewhere) onTarget
#define AOT_ON_ARM64(onTarget, elsewhere) elsewhere
#else
#define AOT_ON_X86_64(onTarget, elsewhere) elsewhere
#define AOT_ON_ARM64(onTarget, elsewhere) onTarget
#endif

#include "TargetCPUEnd.h"

namespace {

struct RealAssembler final : CCallHelpersOfTarget {
    template<size_t size> void shuffleGPRs(std::array<GPRReg, size> sources, std::array<GPRReg, size> destinations) { shuffleRegisters<GPRReg, size>(sources, destinations); }
    template<typename Self>
    Call callThrough(this Self& self, Address target, PtrTag tag)
    {
        if constexpr (std::is_void_v<decltype(self.call(target, tag))>) {
            self.call(target, tag);
            return Call(self.m_assembler.label(), Call::None);
        } else
            return self.call(target, tag);
    }
    Label nearCallBehindLabel()
    {
        Label site = labelInLine(*this);
        nearCall();
        return site;
    }
    void linkToHere(const auto& jumps) { jumps.link(this); }
    void linkToLabel(const auto& jumps, Label target) { jumps.linkTo(target, this); }
};

struct RealLinkBuffer final : LinkBufferOfTarget {
    using LinkBufferOfTarget::LinkBufferOfTarget;
    void linkNearCall(JSC::MacroAssemblerOperands::Call call, JSC::MacroAssemblerOperands::Label target) { link<JITThunkPtrTag>(call, locationOf<JITThunkPtrTag>(target)); }
    void finalize(bool dumpsDisassembly, ASCIILiteral name) { FINALIZE_CODE_IF(dumpsDisassembly, *this, JITThunkPtrTag, nullptr, "%s", name.characters()); }
};

template<typename... Bases, typename Real, typename Front>
ALWAYS_INLINE void checkThatAllBeginAt(Front* front, Real* real)
{
    RELEASE_ASSERT(((static_cast<void*>(static_cast<Bases*>(real)) == front) && ...));
}

template<typename Front>
void addLinkTaskTo(RealAssembler& assembler, Ref<SharedTask<void(Front&)>>&& task)
{
    assembler.addLinkTask([task = WTF::move(task)](LinkBufferOfTarget& linkBuffer) {
        task->run(Front::inFrontOf(&linkBuffer));
    });
}

#if ASSERT_ENABLED && JSC_COMPILES_FOR_THIS_CPU
template<typename... Operands>
bool targetTakesOperands(const Operands&... operands)
{
    [[maybe_unused]] auto extendsIndex = []<typename Operand>(const Operand& operand) {
        if constexpr (std::is_same_v<Operand, JSC::MacroAssemblerOperands::BaseIndex>)
            return operand.extend != JSC::MacroAssemblerOperands::Extend::None;
        else
            return false;
    };
    return isARM64() || !(extendsIndex(operands) || ...);
}
#endif

} // anonymous namespace

#define AOT_DEFAULT(...)

#if JSC_COMPILES_FOR_THIS_CPU

#if ENABLE(AOT_CROSS_COMPILATION)
#define AOT_HAND_ON_IF_FOR_OTHER_CPU(...) \
    if (isForOtherCPU()) [[unlikely]] \
        return __VA_ARGS__
#define AOT_HAND_ON_TO_OTHER_CPU(...) ASSERT(isForOtherCPU()); return __VA_ARGS__
#define AOT_IF_FOR_OTHER_CPU(...) __VA_ARGS__
#define AOT_IS_FOR_OTHER_CPU : m_isForOtherCPU(AOT::isForOtherCPU())
#else
#define AOT_HAND_ON_IF_FOR_OTHER_CPU(...)
#define AOT_HAND_ON_TO_OTHER_CPU(...) RELEASE_ASSERT_NOT_REACHED()
#define AOT_IF_FOR_OTHER_CPU(...)
#define AOT_IS_FOR_OTHER_CPU
#endif

#define AOT_HAND_ON_FROM_Both(...) AOT_HAND_ON_IF_FOR_OTHER_CPU(__VA_ARGS__)
#define AOT_HAND_ON_FROM_X86_64(...) ASSERT(!isForOtherCPU())
#define AOT_HAND_ON_FROM_ARM64(...) ASSERT(!isForOtherCPU())

IGNORE_WARNINGS_BEGIN("unused-parameter")
#define AOT_DEFINE_OPERATION(attributeOfFunction, attributeOfCall, cpus, Result, name, parameters, arguments) \
    attributeOfFunction auto TargetAssembler::name parameters -> Result \
    { \
        ASSERT(targetTakesOperands arguments); \
        AOT_ON_##cpus( \
            AOT_HAND_ON_FROM_##cpus(OperationsOfOtherCPU::name arguments); attributeOfCall return as<RealAssembler>().name arguments, \
            AOT_HAND_ON_TO_OTHER_CPU(OperationsOfOtherCPU::name arguments)); \
    }
#define AOT_ASSEMBLER_OPERATION(...) AOT_DEFINE_OPERATION(, , __VA_ARGS__)
#define AOT_ASSEMBLER_OPERATION_IN_LINE(...) AOT_DEFINE_OPERATION(ALWAYS_INLINE_INTO_OTHER_FILES, [[clang::always_inline]], __VA_ARGS__)
#include "AOTTargetAssemblerOperations.def"
#undef AOT_ASSEMBLER_OPERATION
#undef AOT_DEFINE_OPERATION
IGNORE_WARNINGS_END

TargetAssembler::TargetAssembler()
    AOT_IS_FOR_OTHER_CPU
{
    if (isForOtherCPU()) [[unlikely]] {
        AOT_IF_FOR_OTHER_CPU(construct());
        return;
    }
    static_assert(sizeof(RealAssembler) <= sizeof(m_storage) && alignof(RealAssembler) <= alignof(void*));
    checkThatAllBeginAt<CCallHelpersOfTarget, MacroAssemblerBaseOfTarget, AbstractMacroAssemblerBase>(this, new (NotNull, m_storage.data()) RealAssembler);
}

TargetAssembler::~TargetAssembler()
{
    if (isForOtherCPU()) [[unlikely]] {
        AOT_IF_FOR_OTHER_CPU(destroy());
        return;
    }
    as<RealAssembler>().~RealAssembler();
}

void TargetAssembler::addLinkTaskImpl(Ref<SharedTask<void(TargetLinkBuffer&)>>&& task)
{
    AOT_HAND_ON_IF_FOR_OTHER_CPU(OperationsOfOtherCPU::addLinkTaskImpl(WTF::move(task)));
    addLinkTaskTo(as<RealAssembler>(), WTF::move(task));
}

ALWAYS_INLINE static auto withNumberTag(const TargetAssembler& jit, const auto& functor)
{
    if (jit.isForARM64())
        return functor(GPRInfoARM64::numberTagRegister);
    return functor(TargetAssembler::Address(GPRInfoX86_64::jitDataRegister, AOT_INSTANCE_OFFSET(numberTag)));
}

auto TargetAssembler::branch64(RelationalCondition condition, GPRReg left, NumberTagOperand) -> Jump { return withNumberTag(*this, [&](auto tag) { return branch64(condition, left, tag); }); }
auto TargetAssembler::branchTest64(ResultCondition condition, GPRReg value, NumberTagOperand) -> Jump { return withNumberTag(*this, [&](auto tag) { return branchTest64(condition, value, tag); }); }
auto TargetAssembler::or64(NumberTagOperand, GPRReg dest) -> void { return withNumberTag(*this, [&](auto tag) { return or64(tag, dest); }); }
auto TargetAssembler::add64(NumberTagOperand, GPRReg dest) -> void { return withNumberTag(*this, [&](auto tag) { return add64(tag, dest); }); }
auto TargetAssembler::add64(NumberTagOperand, GPRReg source, GPRReg dest) -> void { return withNumberTag(*this, [&](auto tag) { return add64(tag, source, dest); }); }
auto TargetAssembler::sub64(NumberTagOperand, GPRReg dest) -> void { return withNumberTag(*this, [&](auto tag) { return sub64(tag, dest); }); }
auto TargetAssembler::test64(ResultCondition condition, NumberTagOperand, GPRReg value, GPRReg dest) -> void { return withNumberTag(*this, [&](auto tag) { return test64(condition, tag, value, dest); }); }

ALWAYS_INLINE static auto withAddress(PlaceOperand place, const auto& functor)
{
    if (place.index == InvalidGPRReg)
        return functor(TargetAssembler::Address(place.base, place.offset));
    return functor(TargetAssembler::BaseIndex(place.base, place.index, place.scale, place.offset));
}

auto TargetAssembler::branch32(RelationalCondition condition, PlaceOperand place, GPRReg right) -> Jump { return withAddress(place, [&](auto address) { return branch32(condition, address, right); }); }
auto TargetAssembler::branch32(RelationalCondition condition, PlaceOperand place, TrustedImm32 right) -> Jump { return withAddress(place, [&](auto address) { return branch32(condition, address, right); }); }
auto TargetAssembler::branchPtr(RelationalCondition condition, PlaceOperand place, GPRReg right) -> Jump { return withAddress(place, [&](auto address) { return branchPtr(condition, address, right); }); }
auto TargetAssembler::branchTest32(ResultCondition condition, PlaceOperand place) -> Jump { return withAddress(place, [&](auto address) { return branchTest32(condition, address); }); }
auto TargetAssembler::xor32(PlaceOperand place, GPRReg dest) -> void { return withAddress(place, [&](auto address) { return xor32(address, dest); }); }
auto TargetAssembler::load8(PlaceOperand place, GPRReg dest) -> void { return withAddress(place, [&](auto address) { return load8(address, dest); }); }
auto TargetAssembler::load16(PlaceOperand place, GPRReg dest) -> void { return withAddress(place, [&](auto address) { return load16(address, dest); }); }
auto TargetAssembler::load16SignedExtendTo32(PlaceOperand place, GPRReg dest) -> void { return withAddress(place, [&](auto address) { return load16SignedExtendTo32(address, dest); }); }
auto TargetAssembler::load32(PlaceOperand place, GPRReg dest) -> void { return withAddress(place, [&](auto address) { return load32(address, dest); }); }
auto TargetAssembler::load32SignedExtendTo64(PlaceOperand place, GPRReg dest) -> void { return withAddress(place, [&](auto address) { return load32SignedExtendTo64(address, dest); }); }
auto TargetAssembler::load64(PlaceOperand place, GPRReg dest) -> void { return withAddress(place, [&](auto address) { return load64(address, dest); }); }
auto TargetAssembler::store16(GPRReg source, PlaceOperand place) -> void { return withAddress(place, [&](auto address) { return store16(source, address); }); }
auto TargetAssembler::store32(GPRReg source, PlaceOperand place) -> void { return withAddress(place, [&](auto address) { return store32(source, address); }); }
auto TargetAssembler::storePtr(GPRReg source, PlaceOperand place) -> void { return withAddress(place, [&](auto address) { return storePtr(source, address); }); }

ALWAYS_INLINE_INTO_OTHER_FILES TargetLinkBuffer::TargetLinkBuffer(TargetAssembler& jit, std::span<uint8_t> memory, Profile profile)
#if ENABLE(AOT_CROSS_COMPILATION)
    : m_isForOtherCPU(jit.isForOtherCPU())
#endif
{
    if (isForOtherCPU()) [[unlikely]] {
        AOT_IF_FOR_OTHER_CPU(construct(jit, memory, profile));
        return;
    }
    static_assert(sizeof(RealLinkBuffer) <= sizeof(m_storage) && alignof(RealLinkBuffer) <= alignof(void*));
    checkThatAllBeginAt<LinkBufferOfTarget>(this, ::new (NotNull, m_storage.data()) RealLinkBuffer(jit.as<RealAssembler>(), CodePtr<LinkBufferPtrTag>::fromUntaggedPtr(memory.data()), memory.size(), profile));
}

TargetLinkBuffer::~TargetLinkBuffer()
{
    if (isForOtherCPU()) [[unlikely]] {
        AOT_IF_FOR_OTHER_CPU(destroy());
        return;
    }
    as<RealLinkBuffer>().~RealLinkBuffer();
}

#define AOT_LINK_BUFFER_OPERATION(Result, name, parameters, arguments) \
    ALWAYS_INLINE_INTO_OTHER_FILES Result TargetLinkBuffer::name parameters \
    { \
        AOT_HAND_ON_IF_FOR_OTHER_CPU(LinkBufferOperationsOfOtherCPU::name arguments); \
        return as<RealLinkBuffer>().name arguments; \
    }
AOT_FOR_EACH_LINK_BUFFER_OPERATION(AOT_LINK_BUFFER_OPERATION)
#undef AOT_LINK_BUFFER_OPERATION

#undef AOT_HAND_ON_IF_FOR_OTHER_CPU
#undef AOT_HAND_ON_TO_OTHER_CPU
#undef AOT_IF_FOR_OTHER_CPU
#undef AOT_IS_FOR_OTHER_CPU
#undef AOT_HAND_ON_FROM_Both
#undef AOT_HAND_ON_FROM_X86_64
#undef AOT_HAND_ON_FROM_ARM64

#else // JSC_COMPILES_FOR_THIS_CPU

#define AOT_ASSEMBLER_OPERATION(cpus, Result, name, parameters, arguments) \
    AOT_ON_##cpus(auto OperationsOfOtherCPU::name parameters -> Result { return static_cast<TargetAssembler*>(this)->as<RealAssembler>().name arguments; }, )
#include "AOTTargetAssemblerOperations.def"
#undef AOT_ASSEMBLER_OPERATION

void OperationsOfOtherCPU::construct()
{
    static_assert(sizeof(RealAssembler) <= sizeof(TargetAssembler::m_storage) && alignof(RealAssembler) <= alignof(void*));
    auto* front = static_cast<TargetAssembler*>(this);
    checkThatAllBeginAt<CCallHelpersOfTarget, MacroAssemblerBaseOfTarget, AbstractMacroAssemblerBase>(front, new (NotNull, front->m_storage.data()) RealAssembler);
}

void OperationsOfOtherCPU::destroy()
{
    static_cast<TargetAssembler*>(this)->as<RealAssembler>().~RealAssembler();
}

void OperationsOfOtherCPU::addLinkTaskImpl(Ref<SharedTask<void(TargetLinkBuffer&)>>&& task)
{
    addLinkTaskTo(static_cast<TargetAssembler*>(this)->as<RealAssembler>(), WTF::move(task));
}

void LinkBufferOperationsOfOtherCPU::construct(TargetAssembler& jit, std::span<uint8_t> memory, LinkBufferProfile profile)
{
    static_assert(sizeof(RealLinkBuffer) <= sizeof(TargetLinkBuffer::m_storage) && alignof(RealLinkBuffer) <= alignof(void*));
    auto* front = static_cast<TargetLinkBuffer*>(this);
    checkThatAllBeginAt<LinkBufferOfTarget>(front, ::new (NotNull, front->m_storage.data()) RealLinkBuffer(jit.as<RealAssembler>(), CodePtr<LinkBufferPtrTag>::fromUntaggedPtr(memory.data()), memory.size(), profile));
}

void LinkBufferOperationsOfOtherCPU::destroy()
{
    static_cast<TargetLinkBuffer*>(this)->as<RealLinkBuffer>().~RealLinkBuffer();
}

#define AOT_LINK_BUFFER_OPERATION(Result, name, parameters, arguments) \
    Result LinkBufferOperationsOfOtherCPU::name parameters { return static_cast<TargetLinkBuffer*>(this)->as<RealLinkBuffer>().name arguments; }
AOT_FOR_EACH_LINK_BUFFER_OPERATION(AOT_LINK_BUFFER_OPERATION)
#undef AOT_LINK_BUFFER_OPERATION

#endif // JSC_COMPILES_FOR_THIS_CPU

#undef AOT_DEFAULT
#undef AOT_ON_Both
#undef AOT_ON_X86_64
#undef AOT_ON_ARM64

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
