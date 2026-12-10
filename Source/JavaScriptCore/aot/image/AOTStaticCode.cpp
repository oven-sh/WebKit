/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTStaticCode.h"

#if ENABLE(AOT)

#include "AOTRelocation.h"
#include "AOTThreads.h"
#include "AirCode.h"
#include "B3ArgumentRegValue.h"
#include "B3BasicBlockInlines.h"
#include "B3CCallValue.h"
#include "B3FixSSA.h"
#include "B3Generate.h"
#include "B3InsertionSetInlines.h"
#include "B3MemoryValueInlines.h"
#include "B3PatchpointValue.h"
#include "B3ProcedureInlines.h"
#include "B3RelocatableValue.h"
#include "B3RelocationLowering.h"
#include "B3SlotBaseValue.h"
#include "B3StackmapGenerationParams.h"
#include "B3SwitchValue.h"
#include "B3ValueInlines.h"
#include "B3VariableValue.h"
#include <charconv>
#include <wtf/NumberOfCores.h>
#include <wtf/UnalignedAccess.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC { namespace AOT {

namespace {

enum class StaticCodeSpace : uint32_t { Constants = B3::runtimeFunctionSpace + 1, JumpTables, Functions };

struct StaticCodeFixup {
    CCallHelpers::Label behind;
    StaticCodeSpace space;
    // The number of a function, or an offset in this one.
    uint32_t target;
    uint32_t end { 0 };
};

struct StaticFunctionCode {
    Vector<uint8_t> bytes;
    Vector<StaticCodeFixup> fixups;
};

class StaticFunctionCompiler final : public B3::RelocationLowering {
public:
    explicit StaticFunctionCompiler(std::string_view text)
        : m_text(text)
        , m_procedure(policy(this))
    {
    }

    StaticFunctionCode compile()
    {
        while (!m_text.empty()) {
            m_line = takeUntil(m_text, '\n');
            m_values.append(parseLine());
        }
        m_procedure.resetReachability();
        B3::fixSSA(m_procedure);
        B3::prepareForGeneration(m_procedure);
        RELEASE_ASSERT(!m_procedure.report().failure);

        ImageAssembler jit;
        AssemblerPolicy assemblerPolicy = AssemblerPolicy::forImage(CPUFeatureSet::buildTarget());
        assemblerPolicy.recordsLinkedSites = false;
        jit.setPolicy(assemblerPolicy);
        B3::generate(m_procedure, jit);
        ImageLinkBuffer buffer(jit, LinkBuffer::Profile::Uncategorized);
        buffer.finalize(false, "static function"_s);

        Vector<uint8_t> bytes(buffer.bytes());
        auto align = [&] {
            while (bytes.size() % 16)
                bytes.append(0);
            return static_cast<uint32_t>(bytes.size());
        };
        Vector<uint32_t> constants;
        for (const auto& section : m_procedure.dataSections()) {
            constants.append(align());
            bytes.append(std::span { static_cast<const uint8_t*>(section.data), section.size });
        }
        Vector<uint32_t> tables;
        for (unsigned table = 0; table < m_procedure.numberOfJumpTables(); ++table) {
            tables.append(align());
            for (uint32_t target : m_procedure.jumpTable(table).targetOffsets) {
                uint32_t distance = target - tables.last();
                bytes.append(asByteSpan(distance));
            }
        }
        align();
        for (StaticCodeFixup& fixup : m_fixups) {
            fixup.end = buffer.linkBuffer().offsetOf(fixup.behind);
            if (fixup.space != StaticCodeSpace::Functions)
                fixup.target = (fixup.space == StaticCodeSpace::Constants ? constants : tables)[fixup.target];
        }
        return { WTF::move(bytes), WTF::move(m_fixups) };
    }

private:
    static B3::Policy policy(B3::RelocationLowering* lowering)
    {
        B3::Policy policy;
        policy.targetFeatures = CPUFeatureSet::buildTarget();
        policy.addressing.isPositionIndependent = true;
        policy.addressing.dataSectionSpace = static_cast<uint32_t>(StaticCodeSpace::Constants);
        policy.addressing.jumpTableSpace = static_cast<uint32_t>(StaticCodeSpace::JumpTables);
        policy.addressing.relocationLowering = lowering;
        policy.loops.hoistsOnlyFromLikelyPaths = true;
        policy.loops.rotates = true;
        policy.optimization.convertsBranchesToSelects = true;
        policy.optimization.estimatesFrequencies = true;
        policy.optimization.foldsImpliedComparisons = true;
        policy.optimization.mergesAdjacentConstantStores = true;
        policy.optimization.narrowsIntegers = true;
        policy.optimization.placesConstantsByFrequency = true;
        policy.optimization.reducesWithRanges = true;
        policy.optimization.redundancyElimination = B3::RedundancyElimination::MemoryNumbering;
        policy.optimization.sinksValues = true;
        policy.optimization.splitsBranchConditions = true;
        policy.optimization.stopsSwitchInferenceAtRareEdges = true;
        policy.optimization.threadsJumps = true;
        policy.selection.extendsInstructionSelection = true;
        policy.switchLowering.usesBitTests = true;
        policy.air.frame.emitsFrame = true;
        policy.air.frame.hoistsFrameAboveSwitches = true;
        policy.air.frame.mayPushCalleeSaves = true;
        policy.air.frame.needsLikelyFramelessPath = true;
        policy.air.frame.ordersSlotsByUse = true;
        policy.air.frame.registersClobberedByFrameSetup = RegisterSet::macroClobberedGPRs();
        policy.air.frame.shrinkWraps = true;
        policy.air.layout.duplicatesReturns = true;
        policy.air.layout.mergesIdenticalBlocks = true;
        policy.air.layout.ordersBlocksByEdgeFrequency = true;
        policy.air.peepholes.emitsShufflesInPairOrder = true;
        policy.air.peepholes.forwardsRegisterCopies = true;
        policy.air.peepholes.hoistsCommonMoves = true;
        policy.air.peepholes.reusesConditionFlags = true;
        policy.air.registers.chargesForCalleeSaves = true;
        policy.air.registers.hintsTwoAddressOperands = true;
        policy.air.registers.usesSecondPreferredRegister = true;
        policy.air.splitting.keepsUnusedTmpsOnStackThroughLoops = true;
        policy.air.splitting.splitsAroundClobbersEarly = true;
        policy.air.splitting.splitsAroundClobbersThatRead = true;
        policy.air.splitting.splitsAroundFrame = true;
        return policy;
    }

    B3::Value* lower(B3::Procedure&, B3::InsertionSet& insertionSet, size_t index, const B3::RelocatableValue& value) final
    {
        B3::RelocationSymbol symbol = value.symbol();
        if (symbol.space == B3::runtimeFunctionSpace)
            return nullptr;
        auto* address = insertionSet.insert<B3::PatchpointValue>(index, B3::Int64, value.origin());
        address->effects = B3::Effects::none();
        address->setRunsWithoutFrame(true);
        address->setGenerator([this, symbol](CCallHelpers& jit, const B3::StackmapGenerationParams& params) {
#if CPU(ARM64)
            jit.m_assembler.movz<32>(params[0].gpr(), 0, 0);
            jit.m_assembler.movk<32>(params[0].gpr(), 0, 16);
#else
            jit.m_assembler.movl_i32r(INT32_MAX, params[0].gpr());
#endif
            m_fixups.append({ jit.label(), static_cast<StaticCodeSpace>(symbol.space), symbol.index });
        });
        if (!value.addend())
            return address;
        return insertionSet.insert<B3::Value>(index, B3::Add, value.origin(), address, insertionSet.insertIntConstant(index, address, value.addend()));
    }

    static std::string_view takeUntil(std::string_view& text, char separator)
    {
        std::string_view taken = text.substr(0, text.find(separator));
        text.remove_prefix(std::min(text.size(), taken.size() + 1));
        return taken;
    }

    std::string_view word() { return takeUntil(m_line, ' '); }

    int64_t number()
    {
        std::string_view digits = word();
        int64_t result = 0;
        RELEASE_ASSERT(std::from_chars(digits.data(), digits.data() + digits.size(), result).ec == std::errc());
        return result;
    }

    B3::Type type()
    {
        static constexpr std::array types { B3::Void, B3::Int32, B3::Int64, B3::Float, B3::Double };
        return types.at(std::string_view("vwifd").find(word()));
    }

    // Values are named by the number of their line.
    B3::Value* operand() { return m_values[number()]; }

    Vector<B3::Value*> operands()
    {
        Vector<B3::Value*> result;
        while (!m_line.empty())
            result.append(operand());
        return result;
    }

    // A negative number makes the edge rare.
    B3::FrequentedBlock successor()
    {
        int64_t index = number();
        while (m_procedure.size() <= std::abs(index))
            m_procedure.addBlock();
        return { m_procedure[std::abs(index)], index < 0 ? B3::FrequencyClass::Rare : B3::FrequencyClass::Normal };
    }

    B3::Variable* variable(B3::Type type)
    {
        size_t index = number();
        while (m_variables.size() <= index)
            m_variables.append(nullptr);
        if (!m_variables[index])
            m_variables[index] = m_procedure.addVariable(type);
        return m_variables[index];
    }

    template<typename ValueType = B3::Value> ValueType* append(auto... arguments) { return m_block->appendNew<ValueType>(m_procedure, arguments...); }

    // Accesses of different heaps do not alias. Heap 0 is all of memory.
    B3::Value* access(B3::MemoryValue* value)
    {
        value->setOffset(safeCast<int32_t>(number()));
        if (unsigned heap = number())
            value->setRange(B3::HeapRange(heap));
        return value;
    }

    struct ArgumentPlaces {
        B3::ValueRep next(B3::Type type)
        {
            if (type.isInt() && integers < GPRInfo::numberOfArgumentRegisters)
                return B3::ValueRep::reg(GPRInfo::toArgumentRegister(integers++));
            if (type.isFloat() && doubles < FPRInfo::numberOfArgumentRegisters)
                return B3::ValueRep::reg(FPRInfo::toArgumentRegister(doubles++));
            return B3::ValueRep::stackArgument(std::exchange(stackBytes, stackBytes + 8));
        }

        unsigned integers { 0 };
        unsigned doubles { 0 };
        int32_t stackBytes { 0 };
    };

    B3::Value* parameter(B3::Type type, B3::ValueRep place)
    {
        B3::Origin origin;
        if (!place.isReg())
            return append<B3::MemoryValue>(B3::Load, type, origin, append(B3::FramePointer, origin), static_cast<int32_t>(sizeof(CallerFrameAndPC) + place.offsetFromSP()));
        B3::Value* whole = append<B3::ArgumentRegValue>(origin, place.reg());
        return whole->type() == type ? whole : append(B3::Trunc, origin, whole);
    }

    B3::Value* directCall()
    {
        auto* call = append<B3::PatchpointValue>(type(), B3::Origin());
        uint32_t callee = number();
        ArgumentPlaces places;
        for (B3::Value* argument : operands())
            call->append(argument, places.next(argument->type()));
        m_procedure.requestCallArgAreaSizeInBytes(roundUpToMultipleOf<16>(static_cast<unsigned>(places.stackBytes)));
        if (call->type() != B3::Void)
            call->resultConstraints = { call->type().isInt() ? B3::ValueRep::reg(GPRInfo::returnValueGPR) : B3::ValueRep::reg(FPRInfo::returnValueFPR) };
        call->clobberEarly(RegisterSet::macroClobberedGPRs());
        call->clobberLate(RegisterSet::registersToSaveForCCall(RegisterSet::allScalarRegisters()));
        call->setGenerator([this, callee](CCallHelpers& jit, const B3::StackmapGenerationParams&) {
#if CPU(ARM64)
            jit.m_assembler.bl();
#else
            jit.m_assembler.call();
#endif
            m_fixups.append({ jit.label(), StaticCodeSpace::Functions, callee });
        });
        return call;
    }

    B3::Value* parseLine()
    {
        std::string_view mnemonic = word();
        B3::Origin origin;
        if (mnemonic == "Const") {
            B3::Type kind = type();
            B3::Value* constant = m_procedure.addConstant(origin, kind, static_cast<uint64_t>(number()));
            m_block->append(constant);
            return constant;
        }
        if (mnemonic == "Get")
            return append<B3::VariableValue>(B3::Get, origin, variable(type()));
        if (mnemonic == "Set") {
            B3::Value* value = operand();
            return append<B3::VariableValue>(B3::Set, origin, variable(value->type()), value);
        }
        if (mnemonic == "Block") {
            m_block = successor().block();
            return nullptr;
        }
        if (mnemonic == "Jump") {
            m_block->setSuccessors(successor());
            return append(B3::Jump, origin);
        }
        if (mnemonic == "Branch") {
            B3::Value* condition = operand();
            B3::FrequentedBlock taken = successor();
            m_block->setSuccessors(taken, successor());
            return append(B3::Branch, origin, condition);
        }
        if (mnemonic == "Switch") {
            auto* value = append<B3::SwitchValue>(origin, operand());
            value->setFallThrough(successor());
            while (!m_line.empty()) {
                int64_t label = number();
                value->appendCase(B3::SwitchCase(label, successor()));
            }
            return value;
        }
        if (mnemonic == "Return")
            return m_line.empty() ? append(B3::Return, origin) : append(B3::Return, origin, operand());
        if (mnemonic == "Oops")
            return append(B3::Oops, origin);
        if (mnemonic == "Load") {
            B3::Type kind = type();
            return access(append<B3::MemoryValue>(B3::Load, kind, origin, operand()));
        }
        if (mnemonic == "Slot")
            return append<B3::SlotBaseValue>(origin, m_procedure.addStackSlot(number()));
        if (mnemonic == "Call")
            return directCall();
        if (mnemonic == "CCall") {
            B3::Type kind = type();
            std::string_view access = word();
            B3::Effects effects = access == "writes" ? B3::Effects::forCall() : B3::Effects::none();
            effects.controlDependent = true;
            if (access == "reads")
                effects.reads = B3::HeapRange::top();
            auto* call = append<B3::CCallValue>(kind, origin, effects, operand());
            call->appendArgs(operands());
            return call;
        }
        // They become the first variables.
        if (mnemonic == "Parameters") {
            ArgumentPlaces places;
            while (!m_line.empty()) {
                B3::Type kind = type();
                m_variables.append(m_procedure.addVariable(kind));
                append<B3::VariableValue>(B3::Set, origin, m_variables.last(), parameter(kind, places.next(kind)));
            }
            return nullptr;
        }
        // Out of range, x86-64 gives the minimum and ARM64 saturates.
        if (mnemonic == "DToI") {
            auto* value = append<B3::PatchpointValue>(B3::Int64, origin);
            value->effects = B3::Effects::none();
            value->setRunsWithoutFrame(true);
            value->pureFunction.emplace().dependsOnChildren = true;
            value->appendSomeRegister(operand());
            value->setGenerator([](CCallHelpers& jit, const B3::StackmapGenerationParams& params) {
                jit.truncateDoubleToInt64(params[1].fpr(), params[0].gpr());
            });
            return value;
        }

#define NAMED(opcode) { #opcode, B3::opcode }
        static constexpr std::pair<std::string_view, B3::Opcode> opcodes[] = {
            NAMED(ZExt32), NAMED(SExt32), NAMED(Trunc), NAMED(Store), NAMED(Store8), NAMED(Store16), NAMED(Load8Z), NAMED(Load8S), NAMED(Load16Z), NAMED(Load16S),
            NAMED(Add), NAMED(Sub), NAMED(Mul), NAMED(MulHigh), NAMED(Div), NAMED(Mod), NAMED(UMod), NAMED(BitAnd), NAMED(BitOr), NAMED(BitXor), NAMED(Shl), NAMED(SShr), NAMED(ZShr),
            NAMED(Equal), NAMED(NotEqual), NAMED(LessThan), NAMED(LessEqual), NAMED(GreaterThan), NAMED(GreaterEqual), NAMED(Below), NAMED(Select), NAMED(Clz),
            NAMED(BitwiseCast), NAMED(IToD), NAMED(DoubleToFloat), NAMED(FloatToDouble), NAMED(Sqrt), NAMED(Ceil), NAMED(Floor), NAMED(FTrunc),
        };
#undef NAMED
        auto found = std::ranges::find_if(opcodes, [&](auto& entry) { return entry.first == mnemonic; });
        RELEASE_ASSERT(found != std::end(opcodes));
        B3::Opcode opcode = found->second;
        B3::Value* first = operand();
        if (B3::isLoad(opcode))
            return access(append<B3::MemoryValue>(opcode, origin, first));
        if (m_line.empty())
            return append(opcode, origin, first);
        B3::Value* second = operand();
        if (B3::isStore(opcode))
            return access(append<B3::MemoryValue>(opcode, origin, first, second));
        return m_line.empty() ? append(opcode, origin, first, second) : append(opcode, origin, first, second, operand());
    }

    std::string_view m_text;
    std::string_view m_line;
    B3::Procedure m_procedure;
    B3::BasicBlock* m_block { nullptr };
    Vector<B3::Value*> m_values;
    Vector<B3::Variable*> m_variables;
    Vector<StaticCodeFixup> m_fixups;
};

} // namespace

WTF::Vector<uint8_t> compileStaticCode(std::span<const std::string_view> texts, uint32_t address)
{
    Vector<StaticFunctionCode> functions(texts.size());
    ParallelLoops loops(WTF::numberOfProcessorCores());
    forEachIndexInParallel(loops, texts.size(), [&](unsigned index) {
        functions[index] = StaticFunctionCompiler(texts[index]).compile();
    });

    Vector<uint32_t> addresses;
    uint32_t next = address + roundUpToMultipleOf<16>(sizeof(uint32_t) * functions.size());
    for (const StaticFunctionCode& function : functions)
        addresses.append(std::exchange(next, safeCast<int32_t>(next + function.bytes.size())));
    // The reach of a call on ARM64.
    RELEASE_ASSERT(next - address < 128 * MB);

    WTF::Vector<uint8_t> result(asBytes(addresses.span()));
    while (result.size() % 16)
        result.append(0);
    for (StaticFunctionCode& function : functions) {
        uint32_t start = address + result.size();
        for (const StaticCodeFixup& fixup : function.fixups) {
            uint8_t* last = &function.bytes[fixup.end - sizeof(uint32_t)];
            bool isCall = fixup.space == StaticCodeSpace::Functions;
            uint32_t value = isCall ? addresses[fixup.target] - (start + fixup.end) : start + fixup.target;
#if CPU(ARM64)
            auto insert = [](uint8_t* instruction, uint32_t bits) { WTF::unalignedStore<uint32_t>(instruction, WTF::unalignedLoad<uint32_t>(instruction) | bits); };
            if (isCall)
                insert(last, (value / 4 + 1) & 0x3ffffff);
            else {
                insert(last - sizeof(uint32_t), (value & 0xffff) << 5);
                insert(last, (value >> 16) << 5);
            }
#else
            WTF::unalignedStore<uint32_t>(last, value);
#endif
        }
        result.append(function.bytes.span());
    }
    return result;
}

} } // namespace JSC::AOT

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

#endif // ENABLE(AOT)
