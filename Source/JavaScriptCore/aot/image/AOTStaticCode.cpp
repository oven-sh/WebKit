/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTStaticCode.h"

#if ENABLE(AOT)

#include "AOTMachineBuilder.h"
#include "AOTMachineFolding.h"
#include "AOTMachineFrame.h"
#include "AOTMachinePrinter.h"
#include "AOTMachineTarget.h"
#include "AOTRelocation.h"
#include "AOTStaticFrameLiveness.h"
#include "AOTStaticFunction.h"
#include "AOTThreads.h"
#include "RegisterAtOffsetList.h"
#include <wtf/NumberOfCores.h>
#include <wtf/SetForScope.h>
#include <wtf/UnalignedAccess.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC { namespace AOT {

namespace {

struct StaticCodeFixup {
    uint32_t end;
    uint32_t callee;
    uint32_t note { 0 };
    uint32_t handler { 0 };
};

struct StaticFunctionCode {
    Vector<uint8_t> bytes;
    Vector<StaticCodeFixup> fixups;
    RegisterAtOffsetList saves;
    Vector<uint32_t> liveWords { };
    uint32_t unpaddedSize { 0 };
    bool hasData { false };
    bool hasSites { false };
};

class StaticFunctionCompiler {
    using Kind = StaticFunction::Kind;
    using Line = StaticFunction::Line;
    using Value = Machine::Operation*;

public:
    StaticFunctionCompiler(Machine::Arena& arena, std::string_view text)
        : m_function(text)
        , m_procedure(arena, m_function.heaps, traits())
        , m_out(m_procedure)
        , m_blocks(m_function.blocks.size())
        , m_values(FillWith { }, m_function.lines.size(), nullptr)
        , m_variables(FillWith { }, m_function.variables.size(), nullptr)
        , m_lastStores(m_function.heaps.size())
    {
    }

    StaticFunctionCode compile()
    {
        for (size_t position = 0; position < m_function.order.size();) {
            m_current = m_function.order[position];
            if (!enterBlock()) {
                position += m_function.blocks[m_current].numberDominated;
                continue;
            }
            for (uint32_t number : m_function.blocks[m_current].lines)
                declare(m_function.lines[number], m_values[number] = append(m_function.lines[number]));
            leaveBlock();
            ++position;
        }
        reconcileDeclarations();
        Machine::prepareForGeneration(m_procedure);
        stopAtFailure();

        forgetDeadRegisters(m_procedure);
        stopAtFailure();
        m_staleRegisters = findStaleRegisters(m_procedure);
        ImageAssembler jit;
        AssemblerPolicy policy = AssemblerPolicy::forImage(CPUFeatureSet::buildTarget());
        RelocationRecorder recorder(jit, policy);
        Machine::generate(m_procedure, jit, recorder);
        stopAtFailure();
        ImageLinkBuffer buffer(jit, LinkBuffer::Profile::Uncategorized);
        buffer.finalize(false, "static function"_s);
        auto relocations = recorder.link(buffer, nullptr);
        RELEASE_ASSERT(relocations);
        return layOut(buffer, relocations->span());
    }

private:
    struct BlockState {
        Machine::Block* block { nullptr };
        Vector<Value> phis;
        // What all edges so far have given a phi, or the phi if they differ.
        Vector<Value> onlyInputs;
        Machine::ScopeFork scopeAtEnd;
        size_t assignmentsAtEnd { 0 };
        size_t narrowingsAtEnd { 0 };
        // Of its branch or switch.
        Value subject { nullptr };
        // Calls share it for as long as they have the same inputs for the phis.
        Machine::Block* landingPad { nullptr };
        Vector<Value> inputsOfLandingPad;
    };
    struct LastStore {
        Value base { nullptr };
        int64_t offset { 0 };
        Value value { nullptr };
        uint32_t block { 0 };
        uint32_t epoch { 0 };
        uint32_t noteOfSite { 0 };
    };
    struct CallSite {
        CCallHelpers::Label behind;
        const Line* line;
        const CCallHelpers::Label* handler;
        const Machine::Operation* patch;
    };
    struct ArgumentPlaces {
        Machine::ValueRep next(Machine::Type type)
        {
            if (type.isInt() && integers < GPRInfo::numberOfArgumentRegisters)
                return Machine::ValueRep::reg(GPRInfo::toArgumentRegister(integers++));
            if (type.isFloat() && doubles < FPRInfo::numberOfArgumentRegisters)
                return Machine::ValueRep::reg(FPRInfo::toArgumentRegister(doubles++));
            return Machine::ValueRep::stackArgument(std::exchange(stackBytes, stackBytes + 8));
        }

        unsigned integers { 0 };
        unsigned doubles { 0 };
        int32_t stackBytes { 0 };
    };

    Machine::ProcedureTraits traits() const
    {
        static const bool checks = ASSERT_ENABLED || getenv("BUN_STATIC_VERIFY");
        return { .hasHandlers = m_function.hasHandlers, .usesNarrowReferences = false, .chargesForCalleeSaves = isX86_64(), .checksAllocation = checks, .features = CPUFeatureSet::buildTarget() };
    }

    void stopAtFailure()
    {
        if (!m_procedure.failure())
            return;
        Machine::printFailure(WTF::dataFile(), m_procedure);
        RELEASE_ASSERT_NOT_REACHED();
    }

    Value constant(Machine::Type type, int64_t bits)
    {
        if (type.isInt())
            return m_out.constantOfType(type, bits);
        return type == Machine::Double ? m_out.constDouble(std::bit_cast<double>(bits)) : m_out.constFloat(std::bit_cast<float>(static_cast<int32_t>(bits)));
    }

    bool isDominatedBy(uint32_t block) const { return m_function.blocks[block].dominates(m_function.blocks[m_current]); }

    void forgetStoresTo(Machine::HeapIndex heap)
    {
        m_lastStores[heap] = { };
        m_epoch += heap == Machine::rootHeapIndex;
    }

    // The arms of a dispatch that an object on the stack does not take may reach beyond it.
    static Value makeRoomFor(Value access)
    {
        if (Value base = access->lastChild(); base->opcode() == Machine::SlotBase && access->offset() >= 0)
            base->slot()->ensureSize(roundUpToMultipleOf<8>(access->offset() + bytesForWidth(access->accessWidth())));
        return access;
    }

    Value load(Machine::Opcode opcode, Machine::Type type, Value base, int64_t offset, Machine::HeapIndex heap)
    {
        const LastStore& last = m_lastStores[heap];
        if (opcode == Machine::Load && last.base == base && last.offset == offset && last.epoch == m_epoch && last.value->type() == type && !last.noteOfSite && isDominatedBy(last.block))
            return last.value;
        return makeRoomFor(m_out.load(opcode, type, base, offset, Machine::AbstractHeap(heap)));
    }

    Value store(Machine::Opcode opcode, Value value, Value base, int64_t offset, Machine::HeapIndex heap)
    {
        forgetStoresTo(heap);
        if (opcode == Machine::Store && heap != Machine::rootHeapIndex)
            m_lastStores[heap] = { base, offset, value, m_current, m_epoch };
        return makeRoomFor(m_out.store(opcode, value, base, offset, Machine::AbstractHeap(heap)));
    }

    Value slotOf(uint32_t variable) { return m_variables[variable] ?: (m_variables[variable] = m_out.slotBase(m_procedure.addStackSlot(8))); }

    Value get(uint32_t variable)
    {
        if (Machine::HeapIndex heap = m_function.heapsOfVariables[variable])
            return load(Machine::Load, m_function.variables[variable], slotOf(variable), 0, heap);
        return m_variables[variable] ?: constant(m_function.variables[variable], 0);
    }

    void set(uint32_t variable, Value value)
    {
        if (Machine::HeapIndex heap = m_function.heapsOfVariables[variable])
            store(Machine::Store, value, slotOf(variable), 0, heap);
        else
            m_assignments.append({ variable, std::exchange(m_variables[variable], value) });
    }

    // Otherwise both halves of the extension would be kept in registers, and it could not be the base of an indexed address.
    Value pointerFrom(Value extension)
    {
        if (extension->opcode() != Machine::ZExt32)
            return extension;
        auto& [pointer, block] = m_pointers.add(extension, std::pair<Value, uint32_t> { }).iterator->value;
        if (!pointer || !isDominatedBy(block)) {
            pointer = m_out.opaque(extension);
            block = m_current;
        }
        return pointer;
    }

    // What the branches that lead here have shown about integers.

    Machine::IntegerRange rangeOf(Value value) const { return m_ranges.getOptional(value).value_or(Machine::rangeOf(value)); }

    void narrow(Value value, Machine::IntegerRange range)
    {
        Machine::IntegerRange before = rangeOf(value);
        m_narrowings.append({ value, before });
        m_ranges.set(value, Machine::IntegerRange { std::max(before.min, range.min), std::min(before.max, range.max) });
    }

    // A range that has every first operand with which the comparison has this outcome. It may be empty.
    std::optional<Machine::IntegerRange> rangeThatGives(Value comparison, bool outcome) const
    {
        if (!Machine::isComparison(comparison->opcode()) || !comparison->child(1)->hasInt())
            return std::nullopt;
        auto [min, max] = rangeOf(comparison->child(0));
        int64_t limit = comparison->child(1)->asInt();
        if (limit == INT64_MIN || limit == INT64_MAX)
            return std::nullopt;
        auto within = [&](int64_t from, int64_t to) { return Machine::IntegerRange { std::max(min, from), std::min(max, to) }; };
        Machine::Opcode opcode = comparison->opcode();
        if (opcode == Machine::Equal || opcode == Machine::NotEqual)
            return outcome == (opcode == Machine::Equal) ? within(limit, limit) : within(min + (min == limit), max - (max == limit));
        bool isUnsigned = Machine::comparisonFoldIsUnsignedOrder(opcode);
        bool isLess = outcome == (opcode == Machine::LessThan || opcode == Machine::LessEqual || opcode == Machine::Below || opcode == Machine::BelowEqual);
        int64_t firstOfGreater = limit + (opcode == Machine::LessEqual || opcode == Machine::BelowEqual || opcode == Machine::GreaterThan || opcode == Machine::Above);
        if (isUnsigned && (limit < 0 || (!isLess && min < 0)))
            return std::nullopt;
        return isLess ? within(isUnsigned ? 0 : min, firstOfGreater - 1) : within(firstOfGreater, max);
    }

    Value foldIfKnown(Value value)
    {
        if (!value->type().isInt())
            return value;
        if (auto [min, max] = rangeOf(value); min == max)
            return constant(value->type(), min);
        for (bool outcome : { false, true }) {
            if (auto range = rangeThatGives(value, outcome); range && range->min > range->max)
                return m_out.const32(!outcome);
        }
        return value;
    }

    void learnFromEdge(uint32_t from)
    {
        const auto& block = m_function.blocks[from];
        Value subject = m_blocks[from].subject;
        size_t index = block.successors.findIf([&](const auto& next) { return next.block == m_current; });
        if (!subject || subject->isConstant())
            return;
        if (m_function.lines[block.lines.last()].opcode == Machine::Switch) {
            if (index)
                narrow(subject, { block.successors[index].caseValue, block.successors[index].caseValue });
            return;
        }
        if (auto range = rangeThatGives(subject, !index))
            narrow(subject->child(0), *range);
        if (index || Machine::isComparison(subject->opcode()))
            narrow(subject, { !index, !index });
    }

    BlockState& stateOf(uint32_t index)
    {
        BlockState& state = m_blocks[index];
        if (state.block)
            return state;
        state.block = m_out.newBlock();
        for (uint32_t variable : m_function.blocks[index].variablesWithPhis) {
            state.phis.append(m_out.phiIn(state.block, m_function.variables[variable]));
            state.onlyInputs.append(nullptr);
        }
        return state;
    }

    // False if constants have shown that nothing leads there.
    bool enterBlock()
    {
        if (!m_current) {
            m_out.appendTo(m_procedure.addEntrypoint(primaryEntry));
            return true;
        }
        const auto& block = m_function.blocks[m_current];
        bool isLoopHead = false;
        bool mayBeReached = m_blocks[m_current].block && m_blocks[m_current].block->numberOfIncomingEdges();
        for (uint32_t index : block.predecessors) {
            const auto& from = m_function.blocks[index];
            isLoopHead |= from.position >= block.position;
            mayBeReached |= from.position >= block.position && !block.dominates(from);
        }
        if (!mayBeReached) {
            if (m_blocks[m_current].block) {
                m_out.appendTo(m_blocks[m_current].block);
                m_out.oops();
            }
            return false;
        }
        BlockState& state = stateOf(m_current);
        const BlockState& dominator = m_blocks[block.dominator];
        while (m_assignments.size() > dominator.assignmentsAtEnd) {
            auto [variable, before] = m_assignments.takeLast();
            m_variables[variable] = before;
        }
        while (m_narrowings.size() > dominator.narrowingsAtEnd) {
            auto [value, before] = m_narrowings.takeLast();
            m_ranges.set(value, before);
        }
        if (block.predecessors.size() == 1)
            learnFromEdge(block.dominator);
        // A rare block computes for itself, and so keeps nothing alive.
        if (state.block->numberOfIncomingEdges() == 1 && state.block->classOfSingleIncomingEdge() == Machine::EdgeClass::Rare)
            m_out.appendTo(state.block);
        else
            m_out.appendToDominated(state.block, dominator.scopeAtEnd);
        if (isLoopHead) {
            for (Machine::HeapIndex heap : m_function.heapsWrittenAround(m_current)) {
                m_out.forgetLoadsFrom(Machine::AbstractHeap(heap));
                forgetStoresTo(heap);
            }
        }
        for (size_t index = 0; index < state.phis.size(); ++index)
            set(block.variablesWithPhis[index], isLoopHead ? state.phis[index] : state.onlyInputs[index]);
        return true;
    }

    void leaveBlock()
    {
        m_blocks[m_current].scopeAtEnd = m_out.forkScope();
        m_blocks[m_current].assignmentsAtEnd = m_assignments.size();
        m_blocks[m_current].narrowingsAtEnd = m_narrowings.size();
        for (auto [between, target] : std::exchange(m_splitEdges, { })) {
            m_out.appendTo(between);
            between->numberOfIncomingEdges() ? jumpTo(target) : m_out.oops();
        }
    }

    void jumpTo(uint32_t target)
    {
        BlockState& state = stateOf(target);
        for (size_t index = 0; index < state.phis.size(); ++index) {
            Value input = get(m_function.blocks[target].variablesWithPhis[index]);
            m_out.upsilon(input, state.phis[index]);
            Value& only = state.onlyInputs[index];
            only = !only || only == input ? input : state.phis[index];
        }
        m_out.jump(state.block);
    }

    Machine::Block* splitEdgeTo(uint32_t target)
    {
        for (auto [between, known] : m_splitEdges) {
            if (known == target)
                return between;
        }
        m_splitEdges.append({ m_out.newBlock(), target });
        return m_splitEdges.last().first;
    }

    Machine::Edge edge(unsigned index)
    {
        auto [target, edgeClass, caseValue] = m_function.blocks[m_current].successors[index];
        return { m_function.blocks[target].variablesWithPhis.isEmpty() ? stateOf(target).block : splitEdgeTo(target), edgeClass };
    }

    Machine::Edge edgeToHandler()
    {
        uint32_t target = m_function.blocks[m_current].successors[1].block;
        BlockState& state = m_blocks[target];
        Vector<Value> inputs;
        for (uint32_t variable : m_function.blocks[target].variablesWithPhis)
            inputs.append(m_variables[variable]);
        if (!state.landingPad || inputs != state.inputsOfLandingPad) {
            state.landingPad = splitEdgeTo(target);
            state.inputsOfLandingPad = WTF::move(inputs);
        }
        return { state.landingPad, Machine::EdgeClass::Rare };
    }

    // One operation may stand for several lines.
    void declare(const Line& line, Value value)
    {
        if (line.opcode != Machine::Load && line.kind != Kind::Call && line.kind != Kind::Invoke && line.kind != Kind::CCall)
            return;
        bool isSite = line.opcode == Machine::Load && line.note;
        StaticContent content = isSite ? StaticContent::Whole : line.content;
        if (line.opcode == Machine::Load && content != StaticContent::Number)
            m_declarations.mixedHeaps.set(line.heap);
        StaticContent& known = m_declarations.contents.add(value, content).iterator->value;
        known = std::max(known, content);
    }

    // Blocks that are alike are merged, and a load of one then stands for that of the other. Its heap would tell them apart, if it had one.
    void reconcileDeclarations()
    {
        if (m_generators.isEmpty())
            return;
        HashMap<std::pair<unsigned, int64_t>, StaticContent> byPlace;
        for (unsigned round = 0; round < 2; ++round) {
            for (auto& [load, content] : m_declarations.contents) {
                if (load->opcode() != Machine::Load || load->heap() != Machine::rootHeapIndex)
                    continue;
                StaticContent& most = byPlace.add({ bytesForWidth(load->accessWidth()) + load->type().isFloat(), load->offset() }, content).iterator->value;
                content = most = std::max(most, content);
            }
        }
    }

    void appendParameters(unsigned count)
    {
        ArgumentPlaces places;
        Vector<Machine::ValueRep> reps(count, [&](size_t index) { return places.next(m_function.variables[index]); });
        Vector<Value> registers(count, [&](size_t index) { return reps[index].isReg() ? m_out.argumentRegister(reps[index].reg()) : nullptr; });
        for (unsigned index = 0; index < count; ++index) {
            Machine::Type type = m_function.variables[index];
            RELEASE_ASSERT(type != Machine::Float);
            if (registers[index])
                m_declarations.contents.add(registers[index], m_function.contentsOfParameters[index]);
            if (Value whole = registers[index])
                set(index, whole->type() == type ? whole : m_out.unary(Machine::Trunc, whole));
            else {
                Value load = m_out.load(Machine::Load, type, m_out.framePointer(), sizeof(CallerFrameAndPC) + reps[index].offsetFromSP(), Machine::AbstractHeap(Machine::rootHeapIndex));
                m_declarations.contents.add(load, m_function.contentsOfParameters[index]);
                set(index, load);
            }
        }
    }

    Value appendCall(const Line& line)
    {
        static const RegisterSet clobbered = RegisterSet::registersToSaveForCCall(RegisterSet::allScalarRegisters());
        Machine::Edge next = line.hasHandler ? edge(0) : Machine::Edge();
        Machine::Edge handler = line.hasHandler ? edgeToHandler() : Machine::Edge();
        auto operands = m_function.operandsOf(line);
        // The table of the runtime's functions never changes.
        Value callee = line.isIndirect ? m_values[operands[0]] : nullptr;
        bool isInTable = isX86_64() && line.kind == Kind::CCall && callee->opcode() == Machine::Load && callee->child(0)->hasInt();
        int32_t entry = isInTable ? callee->child(0)->asInt() + callee->offset() : 0;
        Machine::PatchOperation* call = m_out.patch(line.type);
        call->effects.mayCollect = false;
        if (line.access != StaticFunction::Access::Writes) {
            call->effects = Machine::Effects::none();
            call->effects.controlDependent = true;
            call->effects.reads = Machine::HeapSet::top();
        } else
            forgetStoresTo(Machine::rootHeapIndex);
        if (callee && !entry)
            call->append(callee, Machine::ValueRep::reg(GPRInfo::nonArgGPR0));
        ArgumentPlaces places;
        for (uint32_t operand : operands.subspan(line.isIndirect)) {
            if (operand == StaticFunction::none)
                places.next(Machine::Int64);
            else
                call->append(m_values[operand], places.next(m_values[operand]->type()));
        }
        m_procedure.requestCallArgAreaSizeInBytes(roundUpToMultipleOf<16>(static_cast<unsigned>(places.stackBytes)));
        if (line.type != Machine::Void)
            call->resultConstraints = { call->type().isInt() ? Machine::ValueRep::reg(GPRInfo::returnValueGPR) : Machine::ValueRep::reg(FPRInfo::returnValueFPR) };
        call->clobberLate(clobbered);
        call->setNeedsFrameRecord(true);
        if (line.hasHandler) {
            call->owner()->setSuccessors(next, handler);
            call->clobberLateOnSuccessor(1, clobbered);
            call->effects.terminal = true;
        }
        auto makeGenerator = [&] {
            return m_procedure.createGenerator([=, this, &line](CCallHelpers& jit, const Machine::PatchParameters& params) {
                Machine::forEachRegister(m_staleRegisters.get(params.value()), [&](Reg reg) { jit.move(CCallHelpers::TrustedImm32(0), reg.gpr()); });
#if CPU(ARM64)
                line.isIndirect ? jit.m_assembler.blr(GPRInfo::nonArgGPR0) : jit.m_assembler.bl();
#else
                if (entry) {
                    // call *entry
                    for (uint8_t byte : { 0xff, 0x14, 0x25 })
                        jit.m_assembler.buffer().putByte(byte);
                    jit.m_assembler.buffer().putInt(entry);
                } else
                    line.isIndirect ? jit.m_assembler.call(GPRInfo::nonArgGPR0) : jit.m_assembler.call();
#endif
                RELEASE_ASSERT(params.frameIsSetUp() && params.frame().hasFrameRecord());
                m_calls.append({ jit.label(), &line, line.hasHandler ? params.successorLabels()[1] : nullptr, params.value() });
                if (line.hasHandler && !params.fallsThroughToSuccessor(0))
                    params.addLatePath([jump = jit.jump(), next = params.successorLabels()[0]](CCallHelpers& jit) { jump.linkTo(*next, &jit); });
            });
        };
        // Blocks can only be merged if their calls have the same one.
        call->setGenerator(line.kind == Kind::Invoke ? makeGenerator() : m_generators.ensure({ line.isIndirect ? entry + 1 : line.number + 2, line.moment }, makeGenerator).iterator->value);
        return call;
    }

    // Out of range, x86-64 gives the minimum and ARM64 saturates.
    Value appendTruncation(Value number)
    {
        if (number->opcode() == Machine::IToD && number->child(0)->type() == Machine::Int32)
            return m_out.unary(Machine::SExt32, number->child(0));
        static constexpr Machine::PureFunction truncation = StaticContents::truncation;
        if (Value known = m_out.findPurePatch(truncation, Machine::Int64, std::span { &number, 1 }))
            return known;
        Machine::PatchOperation* patch = m_out.patch(Machine::Int64);
        patch->effects = Machine::Effects::none();
        patch->setRunsWithoutFrame(true);
        patch->pureFunction = truncation;
        patch->appendSomeRegister(number);
        patch->setGenerator([](CCallHelpers& jit, const Machine::PatchParameters& params) { jit.truncateDoubleToInt64(params[1].fpr(), params[0].gpr()); });
        m_out.recordPurePatch(patch);
        return patch;
    }

    // An instruction that does nothing, by which the caller finds a block in the machine code.
    Value appendMark(uint8_t number)
    {
        Machine::PatchOperation* patch = m_out.patch(Machine::Void);
        patch->effects = Machine::Effects::none();
        patch->effects.writesLocalState = true;
        patch->setRunsWithoutFrame(true);
        patch->setGenerator(m_marks.ensure(number + 1, [&] {
            return m_procedure.createGenerator([=](CCallHelpers& jit, const Machine::PatchParameters&) {
                // movz wzr, #number, or nopl number(%rcx).
                jit.m_assembler.buffer().putInt(isARM64() ? 0x5280001f | number << 5 : 0x411f0f | number << 24);
            });
        }).iterator->value);
        return patch;
    }

    struct SiteForm {
        uint32_t note;
        int32_t offset;
        bool stores;
        bool hasBase;
        bool hasIndex;
        uint8_t scale;

        friend bool operator==(const SiteForm&, const SiteForm&) = default;
    };

    void generateSite(CCallHelpers& jit, const Machine::PatchParameters& params, SiteForm form)
    {
        auto& buffer = jit.m_assembler.buffer();
        size_t start = buffer.codeSize();
        uint32_t value = params[0].gpr();
#if CPU(ARM64)
        uint32_t operand = form.hasIndex ? 0x206800 | params[2].gpr() << 16 | !!form.scale << 12 : 0x1000000 | form.offset << 8;
        buffer.putInt(0xb8000000 | !form.stores << 22 | operand | params[1].gpr() << 5 | value);
#else
        uint32_t base = form.hasBase ? params[1].gpr() : X86Registers::ebp;
        uint32_t index = form.hasIndex ? params[1 + form.hasBase].gpr() : X86Registers::esp;
        uint32_t mode = !form.hasBase ? 0 : isRepresentableAs<int8_t>(form.offset) ? 1 : 2;
        buffer.putByte(0x40 | value >> 3 << 2 | index >> 3 << 1 | base >> 3);
        buffer.putByte(form.stores ? 0x89 : 0x8b);
        buffer.putByte(mode << 6 | (value & 7) << 3 | 4);
        buffer.putByte(form.scale << 6 | (index & 7) << 3 | (base & 7));
        mode == 1 ? buffer.putByte(form.offset) : buffer.putInt(form.offset);
#endif
        m_sites.append({ jit.labelIgnoringWatchpoints(), static_cast<uint32_t>(form.note + buffer.codeSize() - start) });
    }

    Value appendSite(const Line& line, Value base, Value stored = nullptr)
    {
        RELEASE_ASSERT(base->type() == Machine::Int64 && (!stored || stored->type() == Machine::Int64));
        int64_t offset = line.number;
        while (base->opcode() == Machine::Add && base->child(1)->hasInt() && isRepresentableAs<int32_t>(offset + base->child(1)->asInt())) {
            offset += base->child(1)->asInt();
            base = base->child(0);
        }
        // See makeRoomFor().
        if (base->opcode() == Machine::SlotBase && offset >= 0)
            base->slot()->ensureSize(roundUpToMultipleOf<8>(offset + 4));

        auto isScaled = [](Value value) {
            return value->opcode() == Machine::Shl && value->child(1)->hasInt() && (isARM64() ? value->child(1)->asInt() == 2 : value->child(1)->asInt() >> 2 == 0);
        };
        Value index = nullptr;
        if (base->opcode() == Machine::Add && (isX86_64() || !offset)) {
            bool isSwapped = isScaled(base->child(0));
            index = base->child(!isSwapped);
            base = base->child(isSwapped);
        } else if (isX86_64() && isScaled(base))
            std::swap(base, index);
        if (isX86_64() && base && base->hasInt() && isRepresentableAs<int32_t>(offset + base->asInt()))
            offset += std::exchange(base, nullptr)->asInt();
        if (isARM64() && offset & ~0x3ffc)
            base = m_out.binary(Machine::Add, base, constant(Machine::Int64, std::exchange(offset, 0)));
        SiteForm form { line.note, safeCast<int32_t>(offset), !!stored, !!base, !!index, 0 };
        if (index && isScaled(index)) {
            form.scale = index->child(1)->asInt();
            index = index->child(0);
        }

        Machine::PatchOperation* patch = m_out.patch(stored ? Machine::Void : Machine::Int64);
        patch->effects = Machine::Effects::none();
        patch->effects.controlDependent = true;
        const Machine::AbstractHeap heap(line.heap);
        const std::array heaps { &heap };
        stored ? patch->setWrites(heaps) : patch->setReads(heaps);
        patch->setRunsWithoutFrame(true);
        for (Value operand : { stored, base, index }) {
            if (operand)
                patch->appendSomeRegister(operand);
        }
        auto& [known, generator] = m_generatorsOfSites.add(uint64_t { form.note + form.scale + 4 * form.hasIndex + 8 * form.stores } << 32 | static_cast<uint32_t>(form.offset), std::pair<SiteForm, Machine::PatchGenerator*> { }).iterator->value;
        if (std::exchange(known, form) != form)
            generator = m_procedure.createGenerator([=, this](CCallHelpers& jit, const Machine::PatchParameters& params) { generateSite(jit, params, form); });
        patch->setGenerator(generator);
        return patch;
    }

    Value loadAtSite(const Line& line, Value base)
    {
        const LastStore& last = m_lastStores[line.heap];
        if (last.noteOfSite == line.note && last.base == base && last.offset == line.number && last.epoch == m_epoch && isDominatedBy(last.block))
            return last.value;
        // Nothing uses this one. It only tells whether the word has been loaded before.
        Value word = m_out.load(Machine::Load, Machine::Int32, base, line.number, Machine::AbstractHeap(line.heap));
        auto& [value, block] = m_loadsAtSites.add({ word, line.note }, std::pair<Value, uint32_t> { }).iterator->value;
        if (!value || word->opcode() != Machine::Load || !isDominatedBy(block)) {
            value = appendSite(line, base);
            block = m_current;
        }
        return value;
    }

    Value storeAtSite(const Line& line, Value value, Value base)
    {
        forgetStoresTo(line.heap);
        if (line.heap != Machine::rootHeapIndex)
            m_lastStores[line.heap] = { base, line.number, value, m_current, m_epoch, line.note };
        return appendSite(line, base, value);
    }

    void appendTerminal(Machine::Opcode opcode, Value operand)
    {
        const auto& successors = m_function.blocks[m_current].successors;
        if (successors.size() > 1)
            m_blocks[m_current].subject = operand = foldIfKnown(operand);
        switch (opcode) {
        case Machine::Jump:
            return jumpTo(successors[0].block);
        case Machine::Branch:
            return operand->hasInt() ? jumpTo(successors[!operand->asInt()].block) : m_out.branch(operand, edge(0), edge(1));
        case Machine::Switch: {
            Vector<Machine::SwitchCase> cases(successors.size() - 1, [&](size_t index) { return Machine::SwitchCase { successors[index + 1].caseValue, edge(index + 1) }; });
            return m_out.switchOn(operand, cases.span(), edge(0));
        }
        case Machine::Return:
            return operand ? m_out.ret(operand) : m_out.retVoid();
        default:
            return m_out.oops();
        }
    }

    Value append(const Line& line)
    {
        auto operand = [&](unsigned index) { return index < line.numberOfOperands ? m_values[m_function.operandsOf(line)[index]] : nullptr; };
        switch (line.kind) {
        case Kind::Block:
            RELEASE_ASSERT_NOT_REACHED();
        case Kind::Parameters:
            appendParameters(line.number);
            return nullptr;
        case Kind::Const:
            return constant(line.type, line.number);
        case Kind::Get:
            return get(line.number);
        case Kind::Set:
            set(line.number, operand(0));
            return nullptr;
        case Kind::Slot: {
            Machine::StackSlot* slot = m_procedure.addStackSlot(roundUpToMultipleOf<8>(static_cast<unsigned>(line.number)));
            m_slotsOfLists.set(slot->index(), line.isList);
            if (line.note)
                m_layoutsOfSlots.add(slot, m_function.layouts[line.note - 1]);
            if (line.moment)
                m_lifetimes.append({ slot, &m_function.lifetimes[line.moment - 1] });
            return m_out.slotBase(slot);
        }
        case Kind::Frame:
            return m_out.framePointer();
        case Kind::Mark:
            return appendMark(line.number);
        case Kind::DToI:
            return appendTruncation(operand(0));
        case Kind::Call:
        case Kind::Invoke:
        case Kind::CCall:
            return appendCall(line);
        case Kind::Operation:
            break;
        }
        if (Machine::isTerminal(line.opcode)) {
            appendTerminal(line.opcode, operand(0));
            return nullptr;
        }
        if (line.note)
            return line.opcode == Machine::Load ? loadAtSite(line, operand(0)) : storeAtSite(line, operand(0), operand(1));
        if (Machine::isLoad(line.opcode))
            return load(line.opcode, line.type, operand(0), line.number, line.heap);
        if (Machine::isStore(line.opcode))
            return store(line.opcode, operand(0), operand(1), line.number, line.heap);
        if (line.opcode == Machine::Trunc)
            return m_out.lowWord(operand(0));
        if (line.opcode == Machine::ZExt32 && line.isUsedAsPointer)
            return pointerFrom(m_out.unary(line.opcode, operand(0)));
        if (line.opcode == Machine::BitwiseCast)
            return m_out.bitwiseCast(operand(0), operand(0)->type().isInt() ? Machine::Double : Machine::Int64);
        if (line.opcode == Machine::Select)
            return m_out.select(operand(0), operand(1), operand(2));
        return operand(1) ? m_out.binary(line.opcode, operand(0), operand(1)) : m_out.unary(line.opcode, operand(0));
    }

    Vector<uint32_t> findLiveWords(const auto& offsetOf)
    {
        uint32_t frameSize = m_procedure.frame().frameSize();
        size_t planeSize = divideRoundedUp<size_t>(frameSize, 32 * StaticFrameLiveness::wordSize);
        // The collector leaves larger frames alone.
        if (m_calls.isEmpty() || frameSize >= 8 * KB || (1 + planeSize) * std::max<size_t>(m_calls.size(), m_procedure.numberOfBlocks()) >= 1 << 23)
            return { };
        Vector<uint32_t> result { frameSize + 1 };
        HashMap<const Machine::Operation*, size_t> rows;
        for (const CallSite& call : m_calls) {
            result.append(offsetOf(call.behind));
            rows.add(call.patch, result.size());
            result.insertFill(result.size(), UINT32_MAX, planeSize);
            result.insertFill(result.size(), 0, planeSize);
        }
        StaticFrameLiveness(m_procedure, m_slotsOfLists, m_layoutsOfSlots, m_declarations).forEachPatch([&](const Machine::Operation* patch, const FastBitVector& live) {
            size_t row = rows.get(patch);
            if (!row)
                return;
            zeroSpan(result.mutableSpan().subspan(row, planeSize));
            // The bits of a word take it from dead to each StaticContent in turn.
            live.forEachSetBit([&](size_t bit) {
                size_t word = bit / StaticFrameLiveness::bitsPerWord;
                result[row + word / 32] ^= 1u << word % 32;
                if (static_cast<StaticContent>(bit % StaticFrameLiveness::bitsPerWord) != StaticContent::Whole)
                    result[row + planeSize + word / 32] ^= 1u << word % 32;
            });
        });
        for (auto [slot, lifetime] : m_lifetimes) {
            size_t end = -slot->offsetFromFP() / StaticFrameLiveness::wordSize;
            // One that nothing uses has no place.
            if (!end)
                continue;
            for (const CallSite& call : m_calls) {
                if (lifetime->has(call.line->moment))
                    continue;
                size_t row = rows.get(call.patch);
                for (size_t word = end - slot->byteSize() / StaticFrameLiveness::wordSize; word < end; ++word) {
                    result[row + word / 32] &= ~(1u << word % 32);
                    result[row + planeSize + word / 32] &= ~(1u << word % 32);
                }
            }
        }
        return result;
    }

    StaticFunctionCode layOut(ImageLinkBuffer& buffer, std::span<const Relocation> relocations)
    {
        StaticFunctionCode code { .bytes = Vector<uint8_t>(buffer.bytes()), .fixups = { }, .saves = m_procedure.frame().calleeSaveRegisterAtOffsetList(), .hasData = !relocations.empty(), .hasSites = !m_sites.isEmpty() };
        auto offsetOf = [&](CCallHelpers::Label label) -> uint32_t { return buffer.linkBuffer().offsetOf(label); };
        auto align = [&](unsigned alignment) -> uint32_t {
            while (code.bytes.size() % alignment)
                code.bytes.append(0);
            return code.bytes.size();
        };
        Vector<uint32_t> constants;
        for (const auto& data : m_procedure.constantData()) {
            constants.append(align(data.alignment));
            code.bytes.append(data.bytes);
        }
        Vector<uint32_t> tables;
        for (const auto& table : m_procedure.jumpTables()) {
            tables.append(align(sizeof(uint32_t)));
            for (CCallHelpers::Label target : table.targets) {
                uint32_t distance = offsetOf(target) - tables.last();
                code.bytes.append(asByteSpan(distance));
            }
        }
        code.unpaddedSize = code.bytes.size();
        align(16);
        for (const CallSite& call : m_calls) {
            if (call.line->kind != Kind::CCall)
                code.fixups.append({ offsetOf(call.behind), static_cast<uint32_t>(call.line->number), call.line->note, call.handler ? offsetOf(*call.handler) : 0 });
        }
        for (auto [behind, note] : m_sites)
            code.fixups.append({ offsetOf(behind), 0, note });
        std::ranges::inplace_merge(code.fixups, code.fixups.end() - m_sites.size(), { }, &StaticCodeFixup::end);
        code.liveWords = findLiveWords(offsetOf);

        // Not applyRelocations(), whose adrp would need the function to start a page.
        for (const Relocation& relocation : relocations) {
            RELEASE_ASSERT(relocation.space == SymbolSpace::Constant || relocation.space == SymbolSpace::JumpTable);
            int64_t target = (relocation.space == SymbolSpace::Constant ? constants : tables)[relocation.symbol];
            auto instructions = code.bytes.mutableSpan().subspan(relocation.offset, MacroAssembler::relocationSize(relocation.kind));
            RELEASE_ASSERT(MacroAssembler::setRelocationDistance(relocation.kind, instructions, target - relocation.offset));
        }
        return code;
    }

    StaticFunction m_function;
    Machine::Procedure m_procedure;
    Machine::Builder m_out;
    Vector<BlockState> m_blocks;
    Vector<Value> m_values;
    Vector<Value> m_variables;
    Vector<LastStore> m_lastStores;
    // Counts the writes to all of memory.
    uint32_t m_epoch { 0 };
    HashMap<Value, std::pair<Value, uint32_t>> m_pointers;
    HashMap<Value, Machine::IntegerRange> m_ranges;
    Vector<std::pair<Value, Machine::IntegerRange>> m_narrowings;
    // Each with the value before it.
    Vector<std::pair<uint32_t, Value>> m_assignments;
    Vector<std::pair<Machine::Block*, uint32_t>> m_splitEdges;
    Vector<CallSite> m_calls;
    Vector<std::pair<CCallHelpers::Label, uint32_t>> m_sites;
    HashMap<std::pair<Value, uint32_t>, std::pair<Value, uint32_t>> m_loadsAtSites;
    HashMap<uint64_t, std::pair<SiteForm, Machine::PatchGenerator*>> m_generatorsOfSites;
    BitVector m_slotsOfLists;
    StaticFrameLiveness::Layouts m_layoutsOfSlots;
    StaticContents::Declarations m_declarations;
    HashMap<const Machine::Operation*, Machine::RegisterMask> m_staleRegisters;
    Vector<std::pair<const Machine::StackSlot*, const StaticFunction::Lifetime*>> m_lifetimes;
    HashMap<std::pair<uint64_t, uint32_t>, Machine::PatchGenerator*> m_generators;
    HashMap<unsigned, Machine::PatchGenerator*> m_marks;
    uint32_t m_current { 0 };
};

Vector<StaticFunctionCode> compileStaticFunctions(std::span<const std::string_view> texts)
{
    Vector<StaticFunctionCode> functions(texts.size());
    ParallelLoops loops(WTF::numberOfProcessorCores());
    constexpr size_t functionsPerArena = 32;
    forEachIndexInParallel(loops, (texts.size() + functionsPerArena - 1) / functionsPerArena, [&](unsigned run) {
        SetForScope convention(Machine::t_followsCConvention, true);
        Machine::Arena arena;
        for (size_t index = run * functionsPerArena; index < std::min((run + 1) * functionsPerArena, texts.size()); ++index) {
            functions[index] = StaticFunctionCompiler(arena, texts[index]).compile();
            arena.reset();
        }
    });
    return functions;
}

} // namespace

WTF::Vector<uint8_t> compileUnlinkedStaticCode(std::span<const std::string_view> texts)
{
    WTF::Vector<uint8_t> result;
    auto words = [&](auto... values) {
        for (uint32_t value : { static_cast<uint32_t>(values)... })
            result.append(asByteSpan(value));
    };
    for (const StaticFunctionCode& function : compileStaticFunctions(texts)) {
        words(function.unpaddedSize, (function.hasData ? 16 : 4) | function.liveWords.size() << 8, function.saves.registerCount(), function.fixups.size());
        for (const RegisterAtOffset& save : function.saves)
            words(save.reg().isGPR() ? static_cast<unsigned>(save.reg().gpr()) : 32 + static_cast<unsigned>(save.reg().fpr()), -save.offset());
        for (const StaticCodeFixup& fixup : function.fixups)
            words(fixup.end, fixup.callee, fixup.note, fixup.handler);
        result.append(function.bytes.span().first(roundUpToMultipleOf<4>(function.unpaddedSize)));
        result.append(asBytes(function.liveWords.span()));
    }
    return result;
}

WTF::Vector<uint8_t> compileStaticCode(std::span<const std::string_view> texts, uint32_t address)
{
    Vector<StaticFunctionCode> functions = compileStaticFunctions(texts);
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
        RELEASE_ASSERT(!function.hasSites);
        uint32_t start = address + result.size();
        for (const StaticCodeFixup& fixup : function.fixups) {
            uint8_t* last = &function.bytes[fixup.end - sizeof(uint32_t)];
            uint32_t distance = addresses[fixup.callee] - (start + fixup.end);
            WTF::unalignedStore<uint32_t>(last, isARM64() ? WTF::unalignedLoad<uint32_t>(last) | ((distance / 4 + 1) & 0x3ffffff) : distance);
        }
        result.append(function.bytes.span());
    }
    return result;
}

} } // namespace JSC::AOT

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

#endif // ENABLE(AOT)
