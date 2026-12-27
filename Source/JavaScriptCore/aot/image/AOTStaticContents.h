/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTMachineAllocation.h"
#include "AOTMachineOrder.h"
#include "AOTStaticFunction.h"
#include <wtf/BitVector.h>

namespace JSC { namespace AOT {

// What the spills, slots and registers of a function hold. The text declares that of some parameters, loads and results of calls.
// All else follows from those, and is Any where no rule says otherwise. So a pass that makes an operation can only lose precision.
class StaticContents {
public:
    static constexpr Machine::PureFunction truncation { .id = 1, .dependsOnChildren = true };
    using Registers = std::array<StaticContent, 8 * sizeof(Machine::RegisterMask)>;

    struct Declarations {
        HashMap<const Machine::Operation*, StaticContent> contents;
        // From any other heap, the function only loads numbers. That also holds for a load that a pass has made out of another.
        BitVector mixedHeaps;
    };

    StaticContents(const Machine::Procedure& procedure, const Declarations& declarations)
        : m_procedure(procedure)
        , m_allocation(procedure.allocation())
        , m_declarations(declarations)
        , m_contents(FillWith { }, procedure.numberOfOperations(), StaticContent::Number)
        , m_slots(FillWith { }, procedure.stackSlots().size(), StaticContent::Number)
        , m_spills(FillWith { }, m_allocation.spills().size(), StaticContent::Number)
    {
        forEachOperation([&](const Machine::Operation* operation) { list(operation); });
        propagate();
        forEachOperation([&](const Machine::Operation* operation) {
            if (m_allocation.isSpilled(operation))
                addToSpill(m_allocation.spillOf(operation), operation);
        });
        for (size_t index = 0; index < m_spills.size(); ++index)
            addToSpill(index, m_allocation.spills()[index].value);
        for (const Machine::Step& step : m_allocation.steps()) {
            if (step.destination.isSpill())
                addToSpill(step.destination.spillIndex(), step.operation);
            // Its upper half is left over from something else.
            if (step.destination.isSpill() && step.width != Width64 && of(step.operation) == StaticContent::Whole)
                m_spills[step.destination.spillIndex()] = StaticContent::Any;
        }
        followRegisters();
    }

    StaticContent ofSpill(Machine::SpillIndex index) const { return m_spills[index]; }
    // Of each eight bytes.
    StaticContent ofSlot(const Machine::StackSlot* slot) const { return m_slots[slot->index()]; }
    const Registers& ofRegistersAt(const Machine::Step& patch) const { return m_registersAtPatches[patch.patchAssignment]; }

private:
    using enum StaticContent;

    StaticContent of(const Machine::Operation* value) const { return value && m_isListed.get(value->index()) ? m_contents[value->index()] : Any; }

    void addToSpill(Machine::SpillIndex index, const Machine::Operation* value) { m_spills[index] = std::max(m_spills[index], of(value)); }

    void forEachOperation(const auto& functor) const
    {
        for (const Machine::Block* block : m_procedure.order().blocksInOrder()) {
            for (auto operations : { block->phis(), block->operations(), block->upsilons() }) {
                for (const Machine::Operation* operation : operations)
                    functor(operation);
            }
        }
    }

    void list(const Machine::Operation* operation)
    {
        if (m_isListed.set(operation->index()))
            return;
        for (const Machine::Operation* child : operation->children())
            list(child);
        m_operations.append(operation);
    }

    StaticContent derive(const Machine::Operation* operation) const
    {
        auto child = [&](unsigned index) { return of(operation->child(index)); };
        auto declared = [&] { return m_declarations.contents.getOptional(operation).value_or(Any); };
        auto hasOperandWithin = [&](int64_t min, int64_t max) { return operation->child(1)->hasInt() && operation->child(1)->asInt() >= min && operation->child(1)->asInt() <= max; };
        // Far below the limit of a Whole, and above what boxes a double.
        constexpr int64_t smallOperand = 1ll << 37;
        StaticContent most = Number;
        for (const Machine::Operation* operand : operation->children())
            most = std::max(most, of(operand));
        if (operation->isConstant() || Machine::isComparison(operation->opcode()))
            return Number;
        switch (operation->opcode()) {
        case Machine::Phi:
            return Number;
        case Machine::Load:
            if (const Machine::Operation* base = operation->child(0); base->opcode() == Machine::SlotBase)
                return std::min(declared(), ofSlot(base->slot()));
            return operation->heap() == Machine::rootHeapIndex || m_declarations.mixedHeaps.get(operation->heap()) ? declared() : Number;
        case Machine::Load8Z:
        case Machine::Load8S:
        case Machine::Load16Z:
        case Machine::Load16S:
            return Number;
        case Machine::ArgumentReg:
            return declared();
        case Machine::Patch:
            if (auto function = operation->as<Machine::PatchOperation>()->pureFunction; function && function->id == truncation.id)
                return Number;
            // Arithmetic that needs certain registers.
            if (auto function = operation->as<Machine::PatchOperation>()->pureFunction; function && function->id >= Machine::PureFunction::firstIDOfBackEnd)
                break;
            return declared();
        case Machine::SlotBase:
        case Machine::FramePointer:
            return Whole;
        case Machine::Select:
            return std::max(child(1), child(2));
        case Machine::Opaque:
        case Machine::BitwiseCast:
            return most;
        case Machine::ZExt32:
            return std::min(most, Whole);
        case Machine::BitAnd:
            if (hasOperandWithin(0, 255))
                return Number;
            if (operation->type() == Machine::Int64 && hasOperandWithin(0, smallOperand))
                return std::min(most, Whole);
            break;
        case Machine::Add:
        case Machine::Sub:
            if (hasOperandWithin(-smallOperand, smallOperand))
                return most;
            break;
        default:
            if (!operation->numChildren() || Machine::isMemoryAccess(operation->opcode()))
                return Any;
        }
        // As a double, a Whole that has an address is a NaN or next to zero. Nothing gets that back out of a computation.
        bool computesWithDoubles = operation->child(0)->type().isFloat();
        return most == Number || (most == Whole && computesWithDoubles) ? Number : Any;
    }

    void propagate()
    {
        bool changed = true;
        auto raise = [&](StaticContent& content, StaticContent least) { changed |= std::exchange(content, std::max(content, least)) < least; };
        while (std::exchange(changed, false)) {
            for (const Machine::Operation* operation : m_operations) {
                if (operation->opcode() == Machine::Upsilon) {
                    StaticContent input = of(operation->child(0));
                    raise(m_contents[operation->phi()->index()], input == Number || operation->phi()->type() == operation->child(0)->type() ? input : Any);
                } else if (operation->type() != Machine::Void)
                    raise(m_contents[operation->index()], derive(operation));
                for (unsigned index = 0; index < operation->numChildren(); ++index) {
                    if (operation->child(index)->opcode() != Machine::SlotBase)
                        continue;
                    StaticContent& slot = m_slots[operation->child(index)->slot()->index()];
                    if (!Machine::isMemoryAccess(operation->opcode()) || index + 1 < operation->numChildren())
                        raise(slot, Any);
                    else if (slot == Whole && (operation->accessWidth() != Width64 || operation->offset() % 8))
                        raise(slot, Any);
                    else if (Machine::isStore(operation->opcode()))
                        raise(slot, of(operation->child(0)));
                }
            }
        }
    }

    void follow(Registers& registers, const Machine::Step& step)
    {
        auto at = [&](Machine::Location location) -> StaticContent& { return registers[location.reg().index()]; };
        if (step.kind == Machine::StepKind::Execute && step.operation->opcode() == Machine::Patch) {
            m_registersAtPatches[step.patchAssignment] = registers;
            if (auto locations = m_allocation.patchAssignment(step.patchAssignment).locations; step.operation->type() != Machine::Void && locations[0].isRegister())
                at(locations[0]) = of(step.operation);
        }
        if (!step.destination.isRegister())
            return;
        if (step.kind == Machine::StepKind::Swap)
            std::swap(at(step.destination), at(step.sources[0]));
        else if (step.kind == Machine::StepKind::Move && step.sources[0].isRegister())
            at(step.destination) = at(step.sources[0]);
        else if (step.kind == Machine::StepKind::Reload && step.sources[0].isSpill())
            at(step.destination) = std::max(of(step.operation), ofSpill(step.sources[0].spillIndex()));
        else
            at(step.destination) = of(step.operation);
    }

    void followRegisters()
    {
        Registers unknown;
        unknown.fill(StaticContent::Any);
        m_registersAtPatches.fill(unknown, m_allocation.numberOfPatchAssignments());
        Vector<Registers> atHeads(FillWith { }, m_procedure.numberOfBlocks(), Registers { });
        atHeads[m_procedure.order().blocksInOrder()[0]->index()] = unknown;
        for (bool changed = true; std::exchange(changed, false);) {
            for (const Machine::Block* block : m_procedure.order().blocksInOrder()) {
                Registers registers = atHeads[block->index()];
                auto walk = [&](uint32_t begin, uint32_t end) {
                    for (const Machine::Step& step : m_allocation.steps().subspan(begin, end - begin))
                        follow(registers, step);
                };
                if (m_allocation.hasFramedPart() && m_allocation.isHeadOfFramedPart(block))
                    walk(m_allocation.headOfFramedPartAbove(block).beginOfSteps, m_allocation.headOfFramedPartAbove(block).endOfSteps);
                const Machine::BlockSteps& steps = m_allocation.stepsOf(block);
                walk(steps.begin, steps.end);
                walk(steps.beginOfEdgeMoves, steps.endOfEdgeMoves);
                walk(steps.terminator, steps.terminator + 1);
                for (const Machine::Edge& edge : block->successors()) {
                    Registers& next = atHeads[edge.block()->index()];
                    Registers before = next;
                    for (size_t index = 0; index < next.size(); ++index)
                        next[index] = std::max(next[index], registers[index]);
                    changed |= next != before;
                }
            }
        }
        if (!m_procedure.traits().checksAllocation)
            return;
        Machine::RegisterMask saved = m_procedure.frame().calleeSavesMask();
        for (const Machine::Block* block : m_procedure.order().blocksInOrder()) {
            for (auto [reg, value] : m_allocation.registersAtHeadOf(block))
                RELEASE_ASSERT(!(saved & Machine::maskOf(reg)) || atHeads[block->index()][reg.index()] != StaticContent::Number || of(value) == StaticContent::Number);
        }
    }

    const Machine::Procedure& m_procedure;
    const Machine::Allocation& m_allocation;
    const Declarations& m_declarations;
    Vector<const Machine::Operation*> m_operations;
    BitVector m_isListed;
    Vector<StaticContent> m_contents;
    Vector<StaticContent> m_slots;
    Vector<StaticContent> m_spills;
    Vector<Registers> m_registersAtPatches;
};

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
