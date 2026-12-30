/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTMachineAllocation.h"
#include "AOTMachineChecker.h"
#include "AOTMachineFrame.h"
#include "AOTMachineLiveness.h"
#include "AOTMachineOrder.h"
#include "AOTStaticContents.h"
#include "AOTStaticFunction.h"
#include <wtf/BitVector.h>
#include <wtf/FastBitVector.h>

namespace JSC { namespace AOT {

// Which words of a frame may be read during a call or after it. Word n is the four bytes that end 4 * n below the frame pointer.
// It follows the steps that are encoded: the ranges by which spills get their places also cover paths that never write them.
class StaticFrameLiveness {
public:
    static constexpr int32_t wordSize = sizeof(uint32_t);
    // A live word has the bit of its StaticContent, and those before it.
    static constexpr unsigned bitsPerWord = 3;
    using Layouts = HashMap<const Machine::StackSlot*, StaticFunction::Layout>;

    // A list is a slot that is filled from its start, for calls that are given its address and do not keep it.
    // They may also find that address in a global variable, but no other call may.
    StaticFrameLiveness(const Machine::Procedure& procedure, const BitVector& slotsOfLists, const Layouts& layouts, const StaticContents::Declarations& declarations)
        : m_procedure(procedure)
        , m_allocation(procedure.allocation())
        , m_frame(procedure.frame())
        , m_layouts(layouts)
        , m_contents(procedure, declarations)
        , m_live(m_frame.frameSize() / wordSize * bitsPerWord)
        , m_liveAtHeads(FillWith { }, procedure.numberOfBlocks(), m_live)
        , m_registersAtHeads(FillWith { }, procedure.numberOfBlocks(), 0)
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
                changed |= std::exchange(m_registersAtHeads[block->index()], m_registers) != m_registers;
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
                fillSlot(ofSlots, slot, true, m_contents.ofSlot(slot));
        }
        HashMap<const Machine::Operation*, FastBitVector> untouched = findUntouchedSlots();
        FastBitVector live(m_live.size());
        for (const Machine::Block* block : m_procedure.order().blocksInOrder()) {
            walkBack(block, [&](const Machine::Step& step) {
                const Machine::PatchAssignment& assignment = m_allocation.patchAssignment(step.patchAssignment);
                live = m_live | ofSlots;
                if (auto entry = untouched.find(step.operation); entry != untouched.end())
                    live &= ~entry->value;
                for (Machine::Location location : assignment.locations) {
                    if (location.kind() == Machine::Location::Outgoing)
                        fill(live, static_cast<intptr_t>(location.offsetFromSP()) - m_frame.frameSize(), sizeof(CPURegister), true);
                }
                for (const RegisterAtOffset& save : m_frame.calleeSaveRegisterAtOffsetList())
                    fill(live, save.offset(), sizeof(CPURegister), (assignment.usedRegisters & m_registers & Machine::maskOf(save.reg())) || save.reg() == m_allocation.baseOfFarWords(), m_contents.ofRegistersAt(step)[save.reg().index()]);
                functor(step.operation, live);
            });
        }
    }

private:
    static void fill(FastBitVector& words, intptr_t offset, unsigned size, bool isLive, StaticContent content = StaticContent::Any)
    {
        RELEASE_ASSERT(!(offset % wordSize) && offset + size <= 0 && static_cast<size_t>(-offset / wordSize) * bitsPerWord <= words.size());
        for (intptr_t at = offset; at < offset + size; at += wordSize) {
            bool takesAll = !isLive || (content == StaticContent::Whole && (offset | size) % sizeof(CPURegister));
            bool isHighHalf = content == StaticContent::Whole && at % sizeof(CPURegister);
            for (unsigned bit = 0; bit <= static_cast<unsigned>(takesAll ? StaticContent::Any : isHighHalf ? StaticContent::Number : content); ++bit)
                words[firstBitAt(at) + bit] = isLive;
        }
    }

    void fillSlot(FastBitVector& words, const Machine::StackSlot* slot, bool isLive, StaticContent content) const
    {
        fill(words, slot->offsetFromFP(), slot->byteSize(), isLive, content);
        auto [wholes, numbers] = m_layouts.get(slot);
        for (unsigned offset = 0; (wholes | numbers) && offset < slot->byteSize(); offset += wordSize, wholes >>= 1, numbers >>= 1) {
            size_t first = firstBitAt(slot->offsetFromFP() + offset);
            if ((wholes | numbers) & 1)
                words[first + static_cast<size_t>(StaticContent::Any)] = false;
            if (numbers & 1)
                words[first + static_cast<size_t>(StaticContent::Whole)] = false;
        }
    }

    static size_t firstBitAt(intptr_t offset) { return (-offset / wordSize - 1) * bitsPerWord; }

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

    static void fillSlotsOf(const Machine::Operation* user, FastBitVector& words, bool value)
    {
        for (const Machine::Operation* child : user->children()) {
            if (child->opcode() == Machine::SlotBase)
                fill(words, child->slot()->offsetFromFP(), child->slot()->byteSize(), value);
            else if (child->hasNoPosition())
                fillSlotsOf(child, words, value);
        }
    }

    bool isList(const Machine::Operation* address) const { return address->opcode() == Machine::SlotBase && !m_escapedSlots.get(address->slot()->index()); }

    // A list only has what has been stored since its start was. The rest is left over from a longer one.
    void touch(const Machine::Operation* user, FastBitVector& untouched) const
    {
        if (user->opcode() == Machine::Store && isList(user->lastChild())) {
            const Machine::StackSlot* slot = user->lastChild()->slot();
            if (!user->offset())
                fill(untouched, slot->offsetFromFP(), slot->byteSize(), true);
            fill(untouched, slot->offsetFromFP() + user->offset(), bytesForWidth(user->accessWidth()), false);
        }
        for (const Machine::Operation* child : user->children()) {
            if (child->opcode() != Machine::SlotBase) {
                if (child->hasNoPosition())
                    touch(child, untouched);
                continue;
            }
            // A patch that is no call may be a store.
            auto* patch = user->as<Machine::PatchOperation>();
            if (!isList(child) || (patch && !patch->needsFrameRecord()))
                fill(untouched, child->slot()->offsetFromFP(), child->slot()->byteSize(), false);
        }
    }

    // For a patch, the words of the slots whose address no path has used by then. They only have what earlier calls have left there.
    HashMap<const Machine::Operation*, FastBitVector> findUntouchedSlots() const
    {
        HashMap<const Machine::Operation*, FastBitVector> result;
        FastBitVector words(m_live.size());
        auto walk = [&](const Machine::Block* block, bool value, bool records) {
            for (auto operations : { block->operations(), block->upsilons() }) {
                for (const Machine::Operation* operation : operations) {
                    value ? fillSlotsOf(operation, words, value) : touch(operation, words);
                    if (records && operation->opcode() == Machine::Patch && !words.isEmpty())
                        result.add(operation, words);
                }
            }
        };
        for (const Machine::Block* block : m_procedure.order().blocksInOrder())
            walk(block, true, false);
        if (words.isEmpty())
            return result;

        Vector<FastBitVector> atHeads(FillWith { }, m_procedure.numberOfBlocks(), words);
        for (bool changed = true; std::exchange(changed, false);) {
            for (const Machine::Block* block : m_procedure.order().blocksInOrder()) {
                words = atHeads[block->index()];
                walk(block, false, false);
                for (const Machine::Edge& edge : block->successors()) {
                    FastBitVector& next = atHeads[edge.block()->index()];
                    changed |= next.setAndCheck(next & words);
                }
            }
        }
        for (const Machine::Block* block : m_procedure.order().blocksInOrder()) {
            words = atHeads[block->index()];
            walk(block, false, true);
        }
        return result;
    }

    void accessList(const Machine::Operation* address, bool reads)
    {
        if (address->opcode() == Machine::SlotBase)
            fillSlot(m_live, address->slot(), reads, m_contents.ofSlot(address->slot()));
    }

    void storeToList(const Machine::Operation* store)
    {
        const Machine::Operation* address = store->lastChild();
        if (!store->offset())
            return accessList(address, false);
        // What is filled in another order is no list.
        if (m_checksLists && address->opcode() == Machine::SlotBase && !m_live[firstBitAt(address->slot()->offsetFromFP())])
            m_escapedSlots.set(address->slot()->index());
    }

    unsigned sizeOf(Machine::SpillIndex spill) const { return bytesForWidth(m_allocation.spills()[spill].width); }

    void read(Machine::Location location)
    {
        if (location.isRegister())
            m_registers |= Machine::maskOf(location.reg());
        if (location.isSpill())
            fill(m_live, m_frame.offsetFromFPOf(location.spillIndex()), sizeOf(location.spillIndex()), true, m_contents.ofSpill(location.spillIndex()));
    }

    void write(Machine::SpillIndex spill, unsigned size) { fill(m_live, m_frame.offsetFromFPOf(spill), size, false); }

    void define(const Machine::Operation* value)
    {
        if (m_allocation.isStoredBehindDefinition(value))
            write(m_allocation.spillOf(value), sizeOf(m_allocation.spillOf(value)));
    }

    // The allocator moves a value around for as long as its range lasts, also on the paths that never use it.
    bool isIdleCopy(const Machine::Step& step) const
    {
        if (step.kind == Machine::StepKind::Save && step.destination.isSpill())
            return !m_live[firstBitAt(m_frame.offsetFromFPOf(step.destination.spillIndex()))];
        bool isCopy = step.kind == Machine::StepKind::Move || step.kind == Machine::StepKind::Reload;
        return isCopy && step.destination.isRegister() && !(m_registers & Machine::maskOf(step.destination.reg()));
    }

    void walkBack(uint32_t begin, uint32_t end, const auto& atPatch)
    {
        for (const Machine::Step& step : m_allocation.steps().subspan(begin, end - begin) | std::views::reverse) {
            bool executes = step.kind == Machine::StepKind::Execute;
            if (isIdleCopy(step))
                continue;
            if (step.kind == Machine::StepKind::Swap && step.destination.isRegister() && step.sources[0].isRegister()) {
                Machine::RegisterMask both = Machine::maskOf(step.destination.reg()) | Machine::maskOf(step.sources[0].reg());
                if (std::popcount(m_registers & both) == 1)
                    m_registers ^= both;
                continue;
            }
            if (executes && !step.operation->endsBlock())
                define(step.operation);
            if (step.kind == Machine::StepKind::Save && step.destination.isSpill())
                write(step.destination.spillIndex(), bytesForWidth(step.width));
            else if (step.destination.isRegister() && step.kind != Machine::StepKind::KeepPointer && step.kind != Machine::StepKind::Swap)
                m_registers &= ~Machine::maskOf(step.destination.reg());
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
            auto locations = m_allocation.patchAssignment(step.patchAssignment).locations;
            if (step.operation->type() != Machine::Void && locations[0].isRegister()) {
                m_registers &= ~Machine::maskOf(locations[0].reg());
                locations = locations.subspan(1);
            }
            for (Machine::Location location : locations)
                read(location);
            atPatch(step);
        }
    }

    // The reverse of the order of Encoder::encodeBlock(). A handler is a successor like any other.
    void walkBack(const Machine::Block* block, const auto& atPatch)
    {
        m_live.clearAll();
        m_registers = 0;
        for (unsigned index = 0; index < block->numSuccessors(); ++index) {
            m_live |= m_liveAtHeads[block->successor(index).block()->index()];
            m_registers |= m_registersAtHeads[block->successor(index).block()->index()];
            if (!index)
                define(block->last());
        }
        const Machine::BlockSteps& steps = m_allocation.stepsOf(block);
        walkBack(steps.terminator, steps.terminator + 1, atPatch);
        walkBack(steps.beginOfEdgeMoves, steps.endOfEdgeMoves, atPatch);
        walkBack(steps.begin, steps.end, atPatch);
        for (const Machine::Operation* phi : block->phis()) {
            if (m_procedure.liveness().isDropped(phi))
                continue;
            if (m_allocation.isStoredBehindDefinition(phi))
                m_registers |= Machine::maskOf(m_allocation.registerAtDefinitionOf(phi));
            define(phi);
        }
        if (m_allocation.hasFramedPart() && m_allocation.isHeadOfFramedPart(block))
            walkBack(m_allocation.headOfFramedPartAbove(block).beginOfSteps, m_allocation.headOfFramedPartAbove(block).endOfSteps, atPatch);
    }

    const Machine::Procedure& m_procedure;
    const Machine::Allocation& m_allocation;
    const Machine::Frame& m_frame;
    const Layouts& m_layouts;
    StaticContents m_contents;
    BitVector m_escapedSlots;
    bool m_checksLists { false };
    FastBitVector m_live;
    Vector<FastBitVector> m_liveAtHeads;
    Machine::RegisterMask m_registers { 0 };
    Vector<Machine::RegisterMask> m_registersAtHeads;
};

inline Machine::RegisterMask savedRegistersOfValues(const Machine::Procedure& procedure)
{
    Machine::RegisterMask saved = procedure.frame().calleeSavesMask() & Machine::maskOf(RegisterSet::allGPRs());
    if (Reg base = procedure.allocation().baseOfFarWords())
        saved &= ~Machine::maskOf(base);
    return saved;
}

inline const Machine::PatchOperation* callOf(const Machine::Step& step)
{
    auto* patch = step.kind == Machine::StepKind::Execute ? step.operation->as<Machine::PatchOperation>() : nullptr;
    return patch && patch->needsFrameRecord() ? patch : nullptr;
}

// The allocator may leave a value in its register past its last use on a path. This takes such registers out of those that a call must preserve.
inline void forgetDeadRegisters(Machine::Procedure& procedure)
{
    auto& allocation = const_cast<Machine::Allocation&>(procedure.allocation());
    Machine::RegisterMask saved = savedRegistersOfValues(procedure);
    if (!saved)
        return;

    Vector<Machine::RegisterMask> liveAtHeads(FillWith { }, procedure.numberOfBlocks(), 0);
    Vector<Machine::RegisterMask> deadAtCalls(FillWith { }, allocation.numberOfPatchAssignments(), 0);
    for (bool changed = true; std::exchange(changed, false);) {
        for (const Machine::Block* block : procedure.order().blocksInOrder() | std::views::reverse) {
            Machine::RegisterMask live = 0;
            auto read = [&](Machine::Location location) {
                if (location.isRegister())
                    live |= Machine::maskOf(location.reg());
            };
            auto define = [&](const Machine::Operation* value) {
                if (allocation.isStoredBehindDefinition(value))
                    live |= Machine::maskOf(allocation.registerAtDefinitionOf(value));
            };
            auto walkBack = [&](uint32_t begin, uint32_t end) NEVER_INLINE {
                for (const Machine::Step& step : allocation.steps().subspan(begin, end - begin) | std::views::reverse) {
                    bool executes = step.kind == Machine::StepKind::Execute;
                    if (executes)
                        define(step.operation);
                    if (step.kind == Machine::StepKind::Swap || step.kind == Machine::StepKind::KeepPointer)
                        read(step.destination);
                    else if (step.destination.isRegister())
                        live &= ~Machine::maskOf(step.destination.reg());
                    for (Machine::Location source : step.sources)
                        read(source);
                    if (!executes || step.patchAssignment == UINT32_MAX)
                        continue;
                    for (Machine::Location location : allocation.patchAssignment(step.patchAssignment).locations)
                        read(location);
                    if (callOf(step))
                        deadAtCalls[step.patchAssignment] = saved & ~live;
                }
            };
            for (const Machine::Edge& edge : block->successors())
                live |= liveAtHeads[edge.block()->index()];
            const Machine::BlockSteps& steps = allocation.stepsOf(block);
            walkBack(steps.terminator, steps.terminator + 1);
            walkBack(steps.beginOfEdgeMoves, steps.endOfEdgeMoves);
            walkBack(steps.begin, steps.end);
            for (const Machine::Operation* phi : block->phis()) {
                if (!procedure.liveness().isDropped(phi))
                    define(phi);
            }
            if (allocation.hasFramedPart() && allocation.isHeadOfFramedPart(block))
                walkBack(allocation.headOfFramedPartAbove(block).beginOfSteps, allocation.headOfFramedPartAbove(block).endOfSteps);
            live &= saved;
            changed |= std::exchange(liveAtHeads[block->index()], live) != live;
        }
    }
    for (uint32_t index = 0; index < deadAtCalls.size(); ++index)
        allocation.forgetRegistersAtPatch(index, deadAtCalls[index]);
    if (!procedure.traits().checksAllocation)
        return;
    for (const Machine::Block* block : procedure.order().blocksInOrder())
        allocation.forgetRegistersAtHeadOf(procedure.arena(), block, saved & ~liveAtHeads[block->index()]);
    // The checker takes every register that a call does not preserve for overwritten.
    Machine::checkAllocation(procedure);
}

// A wrong answer only keeps garbage.
inline bool mayBeReference(const Machine::Operation* value)
{
    if (!value)
        return true;
    switch (value->opcode()) {
    case Machine::Load8Z:
    case Machine::Load16Z:
    case Machine::SShr:
    case Machine::ZShr:
        return false;
    default:
        return !value->hasNoPosition() && !Machine::isComparison(value->opcode());
    }
}

// For each call, the saved registers that may have a dead reference, and have not been cleared.
// The collector cannot do that once a C function has saved them, since it does not know where.
inline HashMap<const Machine::Operation*, Machine::RegisterMask> findStaleRegisters(const Machine::Procedure& procedure)
{
    const Machine::Allocation& allocation = procedure.allocation();
    Machine::RegisterMask saved = savedRegistersOfValues(procedure);
    if (!saved)
        return { };

    Vector<Machine::RegisterMask> writtenAtHeads(FillWith { }, procedure.numberOfBlocks(), 0);
    HashMap<const Machine::Operation*, Machine::RegisterMask> result;
    for (bool changed = true; std::exchange(changed, false);) {
        for (const Machine::Block* block : procedure.order().blocksInOrder()) {
            Machine::RegisterMask written = writtenAtHeads[block->index()];
            const Machine::BlockSteps& steps = allocation.stepsOf(block);
            for (auto [begin, end] : { std::pair(steps.begin, steps.end), std::pair(steps.beginOfEdgeMoves, steps.endOfEdgeMoves), std::pair(steps.terminator, steps.terminator + 1) }) {
                for (uint32_t index = begin; index < end; ++index) {
                    const Machine::Step& step = allocation.step(index);
                    if (step.destination.isRegister()) {
                        Machine::RegisterMask destination = saved & Machine::maskOf(step.destination.reg());
                        if (step.kind == Machine::StepKind::Swap)
                            written |= destination | (saved & Machine::maskOf(step.sources[0].reg()));
                        else
                            written = mayBeReference(step.operation) ? written | destination : written & ~destination;
                    }
                    auto* call = callOf(step);
                    // One that only reads or only throws allocates little.
                    if (!call || call->effects.writes.isEmpty() || (index + 1 == steps.end && block->last()->opcode() == Machine::Oops))
                        continue;
                    if (Machine::RegisterMask stale = written & ~allocation.patchAssignment(step.patchAssignment).usedRegisters) {
                        result.set(call, stale);
                        written &= ~stale;
                    }
                }
            }
            for (const Machine::Edge& edge : block->successors()) {
                Machine::RegisterMask& next = writtenAtHeads[edge.block()->index()];
                changed |= !!(written & ~next);
                next |= written;
            }
        }
    }
    return result;
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
