/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTMachineAllocation.h"
#include "AOTMachineFrame.h"
#include "AOTMachineLiveness.h"
#include "AOTMachineOrder.h"
#include <wtf/BitVector.h>
#include <wtf/FastBitVector.h>

namespace JSC { namespace AOT {

// Which words of a frame may be read during a call or after it. Word n is the four bytes that end 4 * n below the frame pointer.
// It follows the steps that are encoded: the ranges by which spills get their places also cover paths that never write them.
class StaticFrameLiveness {
public:
    static constexpr int32_t wordSize = sizeof(uint32_t);

    // A list is a slot that is filled from its start, for calls that are given its address and do not keep it.
    // They may also find that address in a global variable, but no other call may.
    StaticFrameLiveness(const Machine::Procedure& procedure, const BitVector& slotsOfLists)
        : m_procedure(procedure)
        , m_allocation(procedure.allocation())
        , m_frame(procedure.frame())
        , m_live(m_frame.frameSize() / wordSize)
        , m_liveAtHeads(FillWith { }, procedure.numberOfBlocks(), m_live)
    {
        for (const Machine::Block* block : procedure.order().blocksInOrder()) {
            for (auto operations : { block->operations(), block->upsilons() }) {
                for (const Machine::Operation* operation : operations)
                    findEscapedSlots(operation, slotsOfLists);
            }
        }
        for (bool changed = true; std::exchange(changed, false);) {
            for (const Machine::Block* block : procedure.order().blocksInOrder() | std::views::reverse) {
                walkBack(block, [](const Machine::Step&) { });
                changed |= m_liveAtHeads[block->index()].setAndCheck(m_live);
            }
        }
        m_checksLists = true;
        for (const Machine::Block* block : procedure.order().blocksInOrder())
            walkBack(block, [](const Machine::Step&) { });
    }

    // The place of a saved register stands for what this function has in the register.
    void forEachPatch(const Invocable<void(const Machine::Operation*, const FastBitVector&)> auto& functor)
    {
        FastBitVector ofSlots(m_live.size());
        for (const Machine::StackSlot* slot : m_procedure.stackSlots()) {
            if (m_escapedSlots.get(slot->index()))
                fill(ofSlots, slot->offsetFromFP(), slot->byteSize(), true);
        }
        FastBitVector live(m_live.size());
        for (const Machine::Block* block : m_procedure.order().blocksInOrder()) {
            walkBack(block, [&](const Machine::Step& step) {
                const Machine::PatchAssignment& assignment = m_allocation.patchAssignment(step.patchAssignment);
                live = m_live | ofSlots;
                for (Machine::Location location : assignment.locations) {
                    if (location.kind() == Machine::Location::Outgoing)
                        fill(live, static_cast<intptr_t>(location.offsetFromSP()) - m_frame.frameSize(), sizeof(CPURegister), true);
                }
                for (const RegisterAtOffset& save : m_frame.calleeSaveRegisterAtOffsetList())
                    fill(live, save.offset(), sizeof(CPURegister), (assignment.usedRegisters & Machine::maskOf(save.reg())) || save.reg() == m_allocation.baseOfFarWords());
                functor(step.operation, live);
            });
        }
    }

private:
    static void fill(FastBitVector& words, intptr_t offset, unsigned size, bool isLive)
    {
        RELEASE_ASSERT(!(offset % wordSize) && offset + size <= 0 && static_cast<size_t>(-offset / wordSize) <= words.size());
        for (intptr_t at = offset; at < offset + size; at += wordSize)
            words[-at / wordSize - 1] = isLive;
    }

    void findEscapedSlots(const Machine::Operation* user, const BitVector& slotsOfLists)
    {
        for (unsigned index = 0; index < user->numChildren(); ++index) {
            const Machine::Operation* child = user->child(index);
            if (child->hasNoPosition())
                findEscapedSlots(child, slotsOfLists);
            if (child->opcode() != Machine::SlotBase || Machine::isComparison(user->opcode()))
                continue;
            bool usesAsList = user->opcode() == Machine::Patch || (user->opcode() == Machine::Store && (index || user->child(1)->opcode() == Machine::Const64));
            if (!usesAsList || !slotsOfLists.get(child->slot()->index()))
                m_escapedSlots.set(child->slot()->index());
        }
    }

    void accessList(const Machine::Operation* address, bool reads)
    {
        if (address->opcode() == Machine::SlotBase)
            fill(m_live, address->slot()->offsetFromFP(), address->slot()->byteSize(), reads);
    }

    void storeToList(const Machine::Operation* store)
    {
        const Machine::Operation* address = store->lastChild();
        if (!store->offset())
            return accessList(address, false);
        // What is filled in another order is no list.
        if (m_checksLists && address->opcode() == Machine::SlotBase && !m_live[-address->slot()->offsetFromFP() / wordSize - 1])
            m_escapedSlots.set(address->slot()->index());
    }

    unsigned sizeOf(Machine::SpillIndex spill) const { return bytesForWidth(m_allocation.spills()[spill].width); }

    void read(Machine::Location location)
    {
        if (location.isSpill())
            fill(m_live, m_frame.offsetFromFPOf(location.spillIndex()), sizeOf(location.spillIndex()), true);
    }

    void write(Machine::SpillIndex spill, unsigned size) { fill(m_live, m_frame.offsetFromFPOf(spill), size, false); }

    void define(const Machine::Operation* value)
    {
        if (m_allocation.isStoredBehindDefinition(value))
            write(m_allocation.spillOf(value), sizeOf(m_allocation.spillOf(value)));
    }

    void walkBack(uint32_t begin, uint32_t end, const auto& atPatch)
    {
        for (const Machine::Step& step : m_allocation.steps().subspan(begin, end - begin) | std::views::reverse) {
            bool executes = step.kind == Machine::StepKind::Execute;
            if (executes && !step.operation->endsBlock())
                define(step.operation);
            if (step.kind == Machine::StepKind::Save && step.destination.isSpill())
                write(step.destination.spillIndex(), bytesForWidth(step.width));
            else
                read(step.destination);
            for (Machine::Location source : step.sources)
                read(source);
            if (executes && step.operation->opcode() == Machine::Store)
                storeToList(step.operation);
            if (!executes || step.patchAssignment == UINT32_MAX)
                continue;
            for (const Machine::Operation* child : step.operation->children())
                accessList(child, true);
            for (Machine::Location location : m_allocation.patchAssignment(step.patchAssignment).locations)
                read(location);
            atPatch(step);
        }
    }

    // The reverse of the order of Encoder::encodeBlock(). A handler is a successor like any other.
    void walkBack(const Machine::Block* block, const auto& atPatch)
    {
        m_live.clearAll();
        for (unsigned index = 0; index < block->numSuccessors(); ++index) {
            m_live |= m_liveAtHeads[block->successor(index).block()->index()];
            if (!index)
                define(block->last());
        }
        const Machine::BlockSteps& steps = m_allocation.stepsOf(block);
        walkBack(steps.terminator, steps.terminator + 1, atPatch);
        walkBack(steps.beginOfEdgeMoves, steps.endOfEdgeMoves, atPatch);
        walkBack(steps.begin, steps.end, atPatch);
        for (const Machine::Operation* phi : block->phis()) {
            if (!m_procedure.liveness().isDropped(phi))
                define(phi);
        }
        if (m_allocation.hasFramedPart() && m_allocation.isHeadOfFramedPart(block))
            walkBack(m_allocation.headOfFramedPartAbove(block).beginOfSteps, m_allocation.headOfFramedPartAbove(block).endOfSteps, atPatch);
    }

    const Machine::Procedure& m_procedure;
    const Machine::Allocation& m_allocation;
    const Machine::Frame& m_frame;
    BitVector m_escapedSlots;
    bool m_checksLists { false };
    FastBitVector m_live;
    Vector<FastBitVector> m_liveAtHeads;
};

// For each call in a loop, and for the first one behind it, the saved registers that may have been dead since the head of a loop, and have not been cleared.
// The collector cannot do that once a C function has saved them, since it does not know where.
inline HashMap<const Machine::Operation*, Machine::RegisterMask> findStaleRegisters(const Machine::Procedure& procedure)
{
    const Machine::Allocation& allocation = procedure.allocation();
    Machine::RegisterMask saved = procedure.frame().calleeSavesMask() & Machine::maskOf(RegisterSet::allGPRs());
    if (Reg base = allocation.baseOfFarWords())
        saved &= ~Machine::maskOf(base);
    if (!saved || procedure.order().loops().empty())
        return { };

    struct State {
        Machine::RegisterMask written { 0 };
        Machine::RegisterMask old { 0 };
    };
    Vector<State> atHeads(procedure.numberOfBlocks());
    HashMap<const Machine::Operation*, Machine::RegisterMask> result;
    for (bool changed = true; std::exchange(changed, false);) {
        for (const Machine::Block* block : procedure.order().blocksInOrder()) {
            const Machine::BlockPlace& place = procedure.order().of(block);
            auto [written, old] = atHeads[block->index()];
            if (place.isLoopHead)
                old = written;
            auto walk = [&](uint32_t begin, uint32_t end) {
                for (const Machine::Step& step : allocation.steps().subspan(begin, end - begin)) {
                    if (step.destination.isRegister()) {
                        written |= saved & Machine::maskOf(step.destination.reg());
                        old &= ~Machine::maskOf(step.destination.reg());
                    }
                    auto* call = step.kind == Machine::StepKind::Execute ? step.operation->as<Machine::PatchOperation>() : nullptr;
                    if (!call || !call->needsFrameRecord() || (place.loop == Machine::noLoop && place.isRare()))
                        continue;
                    Machine::RegisterMask stale = old & ~allocation.patchAssignment(step.patchAssignment).usedRegisters;
                    if (stale)
                        result.set(call, stale);
                    written &= ~stale;
                    old = 0;
                }
            };
            const Machine::BlockSteps& steps = allocation.stepsOf(block);
            walk(steps.begin, steps.end);
            walk(steps.beginOfEdgeMoves, steps.endOfEdgeMoves);
            walk(steps.terminator, steps.terminator + 1);
            for (const Machine::Edge& edge : block->successors()) {
                State& next = atHeads[edge.block()->index()];
                bool leavesLoops = place.loop != Machine::noLoop && procedure.order().of(edge.block()).loop == Machine::noLoop;
                Machine::RegisterMask oldOnEdge = leavesLoops ? written : old;
                changed |= (written & ~next.written) || (oldOnEdge & ~next.old);
                next.written |= written;
                next.old |= oldOnEdge;
            }
        }
    }
    return result;
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
