/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTBursts.h"

#if ENABLE(AOT)

#include "AOTBuiltinPristine.h"
#include "AOTOwnership.h"
#include "AOTPlan.h"
#include "AOTSweep.h"
#include "LoopHolds.h"
#include <wtf/text/MakeString.h>

namespace JSC { namespace AOT { namespace Typed {

auto Bursts::find(ValueID id) const -> const Part*
{
    auto found = m_parts.find(id.index());
    return found == m_parts.end() ? nullptr : &found->value;
}

bool Bursts::looksUpDataProperty(const Program& program, const Operation& read)
{
    return read.opcode == Opcode::GetValueAtSiteOrAbsent && program.nameClassOf(read.key()) != NameClass::Length && program.nameClassOf(read.key()) != NameClass::LastIndex;
}

void Bursts::noteAccess(ValueID id, const LocationMasks& reads, const LocationMasks& writes)
{
    m_accesses.set(id.index(), Access { reads, writes });
}

static void forEachSuccessorForBursts(const Code& code, BlockID block, NOESCAPE const Invocable<void(BlockID)> auto& functor)
{
    const Block& from = code.at(block);
    for (uint32_t edge = 0; from.hasEnded() && edge < from.terminator.numberOfEdges; ++edge) {
        if (BlockID to = code.at(from.terminator.edge(edge)).to)
            functor(to);
    }
}

// The blocks on the ways from `begin` to those given. It has an entry of the unit if there is a way past `begin`.
static BitVector blocksLeadingToForBursts(const Code& code, Vector<BlockID> pending, BlockID begin)
{
    BitVector blocks;
    while (!pending.isEmpty()) {
        BlockID block = pending.takeLast();
        if ((code.isSwept() && !code.isReached(block)) || blocks.set(block.index()) || block == begin)
            continue;
        code.forEachIncomingEdgeUnsealed(block, [&](const Edge& edge) {
            if (edge.to == block)
                pending.append(edge.from);
        });
    }
    return blocks;
}

bool Bursts::mayPublish(const Code& code, ValueID user, ValueID list)
{
    static constexpr OpcodeSet keepFirstOperand = accessesOfHeldLists | accessesOfOwnLists | hints | OpcodeSet { Opcode::IsPristine, Opcode::TypeTest, Opcode::RequireObjectCoercible };
    const Operation& operation = code.at(user);
    auto isList = [&](ValueID operand) { return operand && underlyingCellOf(code, operand) == list; };
    unsigned uses = 0;
    operation.forEachChild([&](ValueID operand) { uses += isList(operand); });
    if (!uses || isList(user))
        return false;
    return uses > 1 || !keepFirstOperand.contains(operation.opcode) || !isList(operation.operand(0)) || operation.traits().mayRunOtherCode();
}

bool Bursts::isUnpublishedUpTo(const Code& code, ValueID list, Vector<BlockID> ends)
{
    auto isList = [&](ValueID operand) { return operand && underlyingCellOf(code, operand) == list; };
    for (size_t index : blocksLeadingToForBursts(code, WTF::move(ends), code.blockOf(list))) {
        const BlockID block(index);
        bool mayBePublished = false;
        if (code.isSwept())
            mayBePublished = std::ranges::any_of(code.valuesOf(block), [&](ValueID id) { return mayPublish(code, id, list); });
        for (ValueID id = code.isSwept() ? ValueID() : code.lastOperationOf(block); id && id != list; id = code.at(id).previous)
            mayBePublished |= mayPublish(code, id, list);
        if (block != code.blockOf(list)) {
            bool mayGetMoreEdges = !code.isSwept() && (code.at(block).isLoopHead || !code.at(block).firstEdgeIn());
            mayBePublished |= code.at(block).isEntry || code.at(block).isHandlerBlock() || mayGetMoreEdges;
            code.forEachIncomingEdgeUnsealed(block, [&](const Edge& edge) {
                if (edge.to == block)
                    mayBePublished |= std::ranges::any_of(edge.arguments(), isList) || std::ranges::any_of(code.at(edge.from).terminator.operands(), isList);
            });
        }
        if (mayBePublished)
            return false;
    }
    return true;
}

bool Bursts::findBlocks(const Code& code, Burst& burst)
{
    BlockID begin = code.blockOf(burst.begin);
    burst.blocks = blocksLeadingToForBursts(code, burst.blocksThatRelyOnIt, begin);
    for (size_t index : burst.blocks) {
        if (const Block& block = code.at(BlockID(index)); BlockID(index) != begin && (block.isEntry || block.isHandlerBlock()))
            return false;
    }
    return true;
}

bool Bursts::contains(const Code& code, const Burst& burst, ValueID id)
{
    return burst.blocks.get(code.blockOf(id).index()) && (code.blockOf(id) != code.blockOf(burst.begin) || id.index() > burst.begin.index());
}

void Bursts::addEnds(Code& code, Burst& burst)
{
    BitVector exits;
    for (size_t block : burst.blocks) {
        forEachSuccessorForBursts(code, BlockID(block), [&](BlockID to) {
            if (!burst.blocks.get(to.index()) || to == code.blockOf(burst.begin))
                exits.set(to.index());
        });
    }
    for (size_t block : exits)
        burst.ends.append(code.prepend(BlockID(block), Opcode::EndBurst, code.at(burst.begin).origin(), code.at(burst.begin).traits()));
}

static constexpr OpcodeSet readsForUndoingInBursts { Opcode::GetOwnDoubleIndex, Opcode::GetOwnInt32Index, Opcode::GetElementWord };

// Only the low half of the distance counts, since a sum may have been cut to 32 bits.
static bool positionsDifferForBursts(const Code& code, const Operation& one, const Operation& other)
{
    static constexpr OpcodeSet havePositions { Opcode::GetArrayElement, Opcode::IsElementPresent, Opcode::PutContiguousIndex, Opcode::PutDoubleIndex };
    if (!havePositions.contains(one.opcode) || !havePositions.contains(other.opcode))
        return false;
    auto split = [&](ValueID id) -> std::pair<ValueID, uint32_t> {
        static constexpr OpcodeSet steps { Opcode::Increment, Opcode::Decrement };
        static constexpr OpcodeSet sums { Opcode::Add, Opcode::Sub };
        for (uint32_t offset = 0;; id = code.at(id).operand(0)) {
            id = code.valueBehindNames<valuePreservingOpcodes>(id);
            const Operation& term = code.at(id);
            if (term.opcode == Opcode::Integer)
                return { ValueID(), offset + static_cast<uint32_t>(term.integer()) };
            bool addsConstant = steps.contains(term.opcode) || (sums.contains(term.opcode) && code.at(term.operand(1)).opcode == Opcode::Integer);
            if (!addsConstant || term.form() != OperatorForm::Integers)
                return { id, offset };
            uint32_t step = steps.contains(term.opcode) ? 1 : static_cast<uint32_t>(code.at(term.operand(1)).integer());
            offset += term.opcode == Opcode::Add || term.opcode == Opcode::Increment ? step : -step;
        }
    };
    auto [first, firstOffset] = split(one.positionOperand());
    auto [second, secondOffset] = split(other.positionOperand());
    return first == second && firstOffset != secondOffset;
}

// Another thread may see a store, so none is undone. It is made behind the last test that can restart the turn instead.
bool Bursts::delayUndoableStores(Code& code, Burst& burst)
{
    auto leadingInTurnTo = [&](Vector<BlockID> pending, BlockID from) {
        BitVector blocks;
        while (!pending.isEmpty()) {
            BlockID block = pending.takeLast();
            if (!blocks.set(block.index()) && block != from && !code.at(block).isLoopHead)
                code.forEachIncomingEdgeUnsealed(block, [&](const Edge& edge) { pending.append(edge.from); });
        }
        return blocks;
    };
    auto listOf = [&](ValueID access) { return underlyingCellOf(code, code.at(access).operand(0)); };

    BitVector mayRestart = leadingInTurnTo(burst.undoingStores.map([&](ValueID undo) { return code.blockOf(undo); }), { });
    Vector<ValueID> accesses;
    for (const auto& [index, access] : m_accesses) {
        if (ValueID id(index); mayRestart.get(code.blockOf(id).index()) && (access.reads.contains(AbstractHeap::Elements) || access.writes.contains(AbstractHeap::Elements)))
            accesses.append(id);
    }
    std::ranges::sort(accesses);

    for (ValueID store : accesses | std::views::reverse) {
        Access access = m_accesses.get(store.index());
        if (access.writes.isEmpty())
            continue;
        if (!code.at(store).hasSharedMark() || (code.at(store).opcode != Opcode::PutDoubleIndex && code.at(store).opcode != Opcode::PutContiguousIndex))
            return false;

        Vector<BlockID> passed { code.blockOf(store) };
        Vector<BlockID> waysOn;
        for (size_t place = 0; place < passed.size(); ++place) {
            if (burst.undoingStores.containsIf([&](ValueID undo) { return code.blockOf(undo) == passed[place]; }))
                continue;
            forEachSuccessorForBursts(code, passed[place], [&](BlockID to) {
                (mayRestart.get(to.index()) && !code.at(to).isLoopHead ? passed : waysOn).appendIfNotContains(to);
            });
        }
        if (waysOn.size() != 1 || code.at(waysOn[0]).isLoopHead || !burst.blocks.get(waysOn[0].index()))
            return false;
        for (size_t block : leadingInTurnTo(waysOn, passed[0])) {
            if (BlockID(block) != waysOn[0] && !passed.contains(BlockID(block)))
                return false;
        }

        for (ValueID read : accesses) {
            // What is read only to be put back is dropped with the undoing store.
            bool isForUndoing = burst.undoingStores.containsIf([&](ValueID undo) { return code.at(undo).valueOperand() == read; }) && readsForUndoingInBursts.contains(code.at(read).opcode);
            if (read.index() < store.index() || !m_accesses.get(read.index()).writes.isEmpty() || isForUndoing || positionsDifferForBursts(code, code.at(read), code.at(store)))
                continue;
            if (!code.at(read).hasSharedMark() || listOf(read) == listOf(store))
                return false;
            burst.listsThatMustDiffer.append({ listOf(read), listOf(store) });
        }
        ValueID delayed = code.prepend(waysOn[0], code.at(store));
        if (const PassedTest* passedTests = code.testsPassedFor(store))
            code.noteTestsPassedFor(delayed, PassedTest(*passedTests));
        m_accesses.set(delayed.index(), access);
        code.removeStore(store);
    }
    for (ValueID undo : burst.undoingStores)
        code.removeStore(undo);
    return true;
}

class BurstChecker {
public:
    BurstChecker(Bursts& bursts, const Program& program, const Plan& plan, TypeArena& types, const Code& code, const Bursts::Burst& burst)
        : m_bursts(bursts)
        , m_program(program)
        , m_plan(plan)
        , m_types(types)
        , m_code(code)
        , m_burst(burst)
        , m_begin(code.blockOf(burst.begin))
        , m_listsThatMustDiffer(burst.listsThatMustDiffer)
    {
    }

    String findFault();

private:
    struct Holds {
        uint16_t surely { 0 }; // By slot.
        bool perhapsAny { false };
        bool operator==(const Holds&) const = default;
    };

    Bursts::Part& partOf(ValueID id) { return m_bursts.m_parts.add(id.index(), Bursts::Part { }).iterator->value; }
    Bursts::Access accessOf(ValueID id) const { return m_bursts.m_accesses.get(id.index()); }
    ValueID rootOf(ValueID id) const { return underlyingCellOf(m_code, id); }
    void fail(ValueID id, ASCIILiteral why) { m_fault = makeString(nameOf(m_code.at(id).opcode), " v"_s, id.index(), ' ', why); }
    std::span<const ValueID> valuesOf(BlockID) const;

    bool isBrief(const Operation&) const;
    bool canLeaveRopeAlone(const Operation&) const;
    bool isGuessAtCapacity(ValueID) const;
    bool makesConstantCell(std::span<const ValueID> operands) const;
    bool mayWaitOrLeave(const Operation&) const;
    bool readSamePlace(const Operation&, const Operation&) const;
    bool believesOneLengthOf(ValueID list) const;
    void followHolds();
    void followLookup(ValueID, Holds);
    void followAccessOfList(ValueID, Holds&, uint16_t& takenByBranch);
    BitVector blocksReachedFrom(BlockID, const BitVector& among) const;
    void findWhatIsWatched(ValueID guard);

    Bursts& m_bursts;
    const Program& m_program;
    const Plan& m_plan;
    TypeArena& m_types;
    const Code& m_code;
    const Bursts::Burst& m_burst;
    BlockID m_begin;
    Vector<ValueID> m_lists; // By slot.
    Vector<std::pair<ValueID, ValueID>> m_listsThatMustDiffer;
    Vector<ValueID> m_lookups;
    String m_fault;
};

std::span<const ValueID> BurstChecker::valuesOf(BlockID block) const
{
    std::span<const ValueID> values = m_code.valuesOf(block);
    return block == m_begin ? values.subspan(std::ranges::find(values, m_burst.begin) - values.begin() + 1) : values;
}

// It neither polls nor loops, so the turns between two pauses take a short time, in which no thread stops the others.
bool BurstChecker::isBrief(const Operation& operation) const
{
    static constexpr OpcodeSet others {
        Opcode::BurstGoesOn, Opcode::GuessFailsUnasked, Opcode::CheckInitialized, Opcode::RequireObjectCoercible, Opcode::TypeTest, Opcode::IsPristine, Opcode::ShapeTest, Opcode::IsNotFrozen,
        Opcode::HasNoExtraProperties, Opcode::HasLayoutPrototype, Opcode::AreMembersUnchanged, Opcode::IsSlotFilled, Opcode::GetSlot, Opcode::GetSlotOrUndefined, Opcode::PutSlot,
        Opcode::GetModuleVariable, Opcode::PutModuleVariable, Opcode::GetEnvironmentField, Opcode::PutEnvironmentField,
        Opcode::GetTypedArrayLength, Opcode::GetTypedArrayVector, Opcode::GetTypedArrayElement, Opcode::PutTypedArrayElement,
    };
    EffectTraits traits = operation.traits();
    if (traits.mayRunOtherCode() || traits.mayBeTerminated() || operation.opcode == Opcode::CallDirect || operation.opcode == Opcode::CallBuiltin)
        return false;
    if (Bursts::accessesOfOwnLists.contains(operation.opcode))
        return !operation.hasSharedMark();
    if (operation.opcode == Opcode::GetStringCodeUnit)
        return m_types.at(m_code.at(operation.stringOperand()).type).isOpaque(OpaqueKind::FlatString);
    return traits.isPure() || (others | Bursts::hints | Bursts::accessesOfHeldLists).contains(operation.opcode);
}

// In a burst TryResolveRope fails for a rope, which leaves it to the generic copy. So a FlattenString behind it has nothing to resolve.
bool BurstChecker::canLeaveRopeAlone(const Operation& operation) const
{
    if ((operation.opcode != Opcode::TryResolveRope && operation.opcode != Opcode::FlattenString) || makesConstantCell(operation.operands()))
        return false;
    if (operation.opcode == Opcode::TryResolveRope)
        return true;
    if (operation.mayStayRope())
        return false;
    bool isBehindTest = operation.block() != m_begin;
    m_code.forEachIncomingEdgeUnsealed(operation.block(), [&](const Edge& edge) {
        const Terminator& end = m_code.at(edge.from).terminator;
        const Operation* test = end.kind == TerminatorKind::Branch && m_code.at(end.notTaken()).to != operation.block() ? &m_code.at(end.conditionOperand()) : nullptr;
        isBehindTest &= test && test->opcode == Opcode::TryResolveRope && test->stringOperand() == operation.stringOperand() && Bursts::contains(m_code, m_burst, end.conditionOperand());
    });
    return isBehindTest;
}

// Such a length stands alone, in front of the first hold.
bool BurstChecker::isGuessAtCapacity(ValueID id) const
{
    if (m_code.at(id).opcode != Opcode::GetArrayLength || m_bursts.m_accesses.contains(id.index()))
        return false;
    do
        id = m_code.onlyUserOf(id);
    while (id && m_code.at(id).traits().isPure());
    return id && m_code.at(id).opcode == Opcode::ReserveArrayCapacity;
}

// Its first use makes it, under the lock of the tables.
bool BurstChecker::makesConstantCell(std::span<const ValueID> operands) const
{
    return std::ranges::any_of(operands, [&](ValueID operand) {
        TypeID type = operand && m_code.isConstant(operand) ? m_code.at(operand).type : TypeID();
        return type && (m_types.at(type).hasObjects() || (m_types.at(type).primitives & cellPrimitives));
    });
}

bool BurstChecker::mayWaitOrLeave(const Operation& operation) const
{
    if (makesConstantCell(operation.operands()))
        return true;
    if (Bursts::hints.contains(operation.opcode))
        return !operation.hasSharedMark();
    if (operation.opcode == Opcode::BurstGoesOn)
        return false;
    // operationAOTThrowAtSite() empties the slots.
    if (operation.opcode == Opcode::CheckInitialized || operation.opcode == Opcode::RequireObjectCoercible)
        return operation.traits().mayThrow() && m_code.handlerOf(operation.block());
    if (operation.opcode == Opcode::GetArrayElement || operation.opcode == Opcode::IsElementPresent) {
        Type position = m_types.at(m_code.at(operation.positionOperand()).type);
        bool isIndex = operation.opcode == Opcode::IsElementPresent || operation.isInBounds() || operation.isPresent() || (position.isInteger() && position.integers.isSubsetOf({ 0, MAX_ARRAY_INDEX }));
        return !isIndex || operation.arrayStorage() == ArrayStorage::Other;
    }
    if (operation.opcode == Opcode::GetTypedArrayElement && operation.isInsideView() && isTypedView(operation.typedArrayType()) && m_types.at(operation.type).hasOnlyPrimitives(Primitive::Number | Primitive::Undefined))
        return operation.traits().mayThrow();
    if (operation.opcode == Opcode::GetModuleVariable) {
        PlannedVariable planned = m_plan.variable(operation.variable());
        return planned.storage != VariableStorage::Statics || planned.encoding != VariableEncoding::Plain;
    }
    auto locksExtension = [&](LayoutID layout) {
        std::optional<FieldIndex> field = m_plan.slots().findField(m_program, layout, operation.key());
        return !field || m_plan.slots().layout(layout).slots[*field].isOutOfLine();
    };
    if (operation.opcode == Opcode::PutSlot && std::ranges::any_of(membersOf(m_types, operation.receivers()), locksExtension))
        return true;
    return operation.traits().mayCollect() || operation.traits().mayThrow();
}

void BurstChecker::followAccessOfList(ValueID id, Holds& holds, uint16_t& takenByBranch)
{
    const Operation& access = m_code.at(id);
    ValueID list = rootOf(access.operand(0));
    m_lists.appendIfNotContains(list);
    size_t slot = m_lists.find(list);
    if (slot >= LoopHolds::numberOfSlots)
        return fail(id, "needs one slot too many"_s);
    if (!accessOf(id).writes.containsOnly({ AbstractHeap::Elements }))
        return fail(id, "may reshape its list"_s);
    access.forEachChild([&](ValueID operand) {
        const Operation& storage = m_code.at(operand);
        if (storage.representation == Representation::RawWord && (storage.opcode != Opcode::GetArrayStorage || rootOf(storage.operand(0)) != list || !Bursts::contains(m_code, m_burst, operand)))
            fail(id, "takes storage from elsewhere"_s);
    });

    Bursts::Part& part = partOf(id);
    if (holds.surely >> slot & 1)
        return;
    const Terminator& end = m_code.at(access.block()).terminator;
    bool canTakeSlot = access.opcode == Opcode::HoldListForBurst || (access.opcode == Opcode::HasArrayStorage && !access.data());
    if (!canTakeSlot || end.kind != TerminatorKind::Branch || end.conditionOperand() != id)
        return fail(id, "is of a list that is not held"_s);
    part.slotTaken = slot;
    holds.perhapsAny = true;
    takenByBranch = 1 << slot;
}

void BurstChecker::followLookup(ValueID id, Holds holds)
{
    m_lookups.appendIfNotContains(id);
    if (!holds.perhapsAny)
        return;
    // Of the names that the holder has in front of the burst, only the last is sure to be kept across a suspension.
    ValueID holder = m_code.at(id).objectOperand();
    while (holder != rootOf(holder) && (!m_code.hasSuspensions() || Bursts::contains(m_code, m_burst, holder)))
        holder = m_code.at(holder).operand(0);
    Representation form = m_code.at(holder).representation;
    if (m_code.isConstant(holder) || Bursts::contains(m_code, m_burst, holder) || (form != Representation::JSValue && form != Representation::Cell) || (m_types.at(m_code.at(holder).type).primitives & Primitive::Absent))
        return fail(id, "may lock while a list is held"_s);
    partOf(id).holderAtBegin = holder;
    partOf(m_burst.begin).lookups.appendIfNotContains(id);
}

void BurstChecker::followHolds()
{
    Bursts::ByIndex<Holds> atStart;
    Vector<BlockID> pending { m_begin };
    while (!pending.isEmpty() && m_fault.isNull()) {
        BlockID block = pending.takeLast();
        Holds holds = atStart.get(block.index());
        if (holds.perhapsAny)
            m_bursts.m_blocksThatHoldLists.set(block.index());
        uint16_t takenByBranch = 0;
        for (ValueID id : valuesOf(block)) {
            const Operation& operation = m_code.at(id);
            if (canLeaveRopeAlone(operation)) {
                partOf(id);
                continue;
            }
            if (operation.hasSharedMark() && Bursts::looksUpDataProperty(m_program, operation)) {
                followLookup(id, holds);
                continue;
            }
            if (!holds.perhapsAny && isGuessAtCapacity(id))
                continue;
            if (!isBrief(operation))
                return fail(id, "is not brief"_s);
            if (holds.perhapsAny && mayWaitOrLeave(operation))
                return fail(id, "may wait or leave while a list is held"_s);
            if (operation.hasSharedMark() && Bursts::accessesOfHeldLists.contains(operation.opcode))
                followAccessOfList(id, holds, takenByBranch);
            // It locks the list.
            if (operation.opcode == Opcode::ConvertToDoubleStorage && holds.perhapsAny)
                m_bursts.m_parts.remove(id.index());
            else if (operation.opcode == Opcode::ConvertToDoubleStorage)
                partOf(id);
        }

        const Terminator& end = m_code.at(block).terminator;
        bool isSwitchOfNumber = end.kind == TerminatorKind::Switch && m_types.at(m_code.at(end.subjectOperand()).type).isNumber();
        if (end.kind != TerminatorKind::Jump && end.kind != TerminatorKind::Branch && !isSwitchOfNumber)
            return fail(m_burst.begin, "leads to a block that does more than branch"_s);
        for (uint32_t edge = 0; edge < end.numberOfEdges; ++edge) {
            BlockID to = m_code.at(end.edge(edge)).to;
            if (holds.perhapsAny && makesConstantCell(m_code.at(end.edge(edge)).arguments()))
                return fail(m_burst.begin, "passes a constant cell while a list is held"_s);
            if (to == m_begin || !m_burst.blocks.get(to.index())) {
                std::span<const ValueID> values = m_code.valuesOf(to);
                auto first = std::ranges::find_if(values, [&](ValueID id) { return m_code.at(id).opcode == Opcode::EndBurst ? m_burst.ends.contains(id) : !m_code.at(id).traits().isPure() || mayWaitOrLeave(m_code.at(id)); });
                if (holds.perhapsAny && (first == values.end() || !m_burst.ends.contains(*first)))
                    return fail(m_burst.begin, "is left while a list is held"_s);
                continue;
            }
            Holds brought = holds;
            if (takenByBranch && end.edge(edge) == end.taken())
                brought.surely |= takenByBranch;
            auto result = atStart.add(to.index(), brought);
            Holds& known = result.iterator->value;
            Holds joined { static_cast<uint16_t>(known.surely & brought.surely), known.perhapsAny || brought.perhapsAny };
            if (std::exchange(known, joined) != joined || result.isNewEntry)
                pending.append(to);
        }
    }
}

BitVector BurstChecker::blocksReachedFrom(BlockID from, const BitVector& among) const
{
    BitVector reached;
    Vector<BlockID> pending { from };
    while (!pending.isEmpty()) {
        forEachSuccessorForBursts(m_code, pending.takeLast(), [&](BlockID to) {
            if (to != m_begin && among.get(to.index()) && !reached.set(to.index()))
                pending.append(to);
        });
    }
    return reached;
}

bool BurstChecker::readSamePlace(const Operation& one, const Operation& other) const
{
    static constexpr OpcodeSet readsOfSlots { Opcode::GetSlot, Opcode::GetSlotOrUndefined, Opcode::GetValueAtSiteOrAbsent };
    static constexpr OpcodeSet readsOfElements { Opcode::GetArrayElement, Opcode::GetOwnDoubleIndex, Opcode::GetOwnInt32Index };
    auto areBoth = [&](OpcodeSet opcodes) { return opcodes.contains(one.opcode) && opcodes.contains(other.opcode); };
    auto haveSameOperand = [&](unsigned index) {
        ValueID first = m_code.valueBehindNames<valuePreservingOpcodes>(rootOf(one.operand(index)));
        ValueID second = m_code.valueBehindNames<valuePreservingOpcodes>(rootOf(other.operand(index)));
        if (m_code.isConstant(first) && m_code.isConstant(second))
            return m_code.at(first).type == m_code.at(second).type;
        return first == second || readSamePlace(m_code.at(first), m_code.at(second));
    };
    if (areBoth({ Opcode::GetModuleVariable }))
        return one.variable() == other.variable();
    if (areBoth({ Opcode::GetEnvironmentField }))
        return one.layout() == other.layout() && one.field() == other.field();
    if (areBoth(readsOfSlots))
        return one.key() == other.key() && haveSameOperand(0);
    return areBoth(readsOfElements) && haveSameOperand(0) && haveSameOperand(1);
}

void BurstChecker::findWhatIsWatched(ValueID guard)
{
    // Changing these takes the lock of a held list or a stop of all threads, and so does making one of the tests fail.
    static constexpr OpcodeSet constantInBursts { Opcode::BurstGoesOn, Opcode::HoldListForBurst, Opcode::HasArrayStorage, Opcode::GetArrayLength, Opcode::GetArrayStorage, Opcode::GetTypedArrayLength, Opcode::GetTypedArrayVector };
    static constexpr OpcodeSet testsThatKeepPassing { Opcode::TypeTest, Opcode::IsPristine, Opcode::IsElementPresent, Opcode::ShapeTest, Opcode::IsSlotFilled, Opcode::IsNotFrozen };

    BitVector leading = blocksLeadingToForBursts(m_code, { m_code.blockOf(guard) }, m_begin);
    BitVector turn = blocksReachedFrom(m_code.blockOf(guard), leading);
    Vector<ValueID> shared;
    Vector<ValueID> watched;
    LocationMasks written;
    for (size_t index : leading) {
        const Terminator& end = m_code.at(BlockID(index)).terminator;
        for (ValueID id : valuesOf(BlockID(index))) {
            const Operation& operation = m_code.at(id);
            if (!operation.hasSharedMark() || Bursts::hints.contains(operation.opcode) || isGuessAtCapacity(id))
                continue;
            shared.append(id);
            written.merge(accessOf(id).writes);
            partOf(id).isInTurn |= turn.get(index);
            bool hasPassed = testsThatKeepPassing.contains(operation.opcode) && end.kind == TerminatorKind::Branch && end.conditionOperand() == id && !leading.get(m_code.at(end.notTaken()).to.index());
            // A view is not held, and gets a `length` or a prototype of its own without a stop.
            bool asksNamesOfView = operation.opcode == Opcode::IsPristine && operation.aspects().containsAny({ PristineAspects::Names, PristineAspects::InheritedNamesKept })
                && (isTypedView(m_program.builtins().typedArrayTypeOf(operation.builtinClass())) || standsAboveClassesOfViews(m_program.builtins(), operation.builtinClass()));
            if (!turn.get(index) && hasPassed && asksNamesOfView)
                partOf(guard).askedAgain.append(id);
            if (!turn.get(index) && !hasPassed && !constantInBursts.contains(operation.opcode))
                watched.append(id);
        }
    }

    // Without the guard, a loop over views may be vectorized.
    if (shared.size() == 1 && m_burst.unpublishedLists.isEmpty())
        return fail(guard, "gains nothing"_s);

    auto listOf = [&](ValueID access) { return Bursts::accessesOfHeldLists.contains(m_code.at(access).opcode) ? rootOf(m_code.at(access).operand(0)) : ValueID(); };
    for (ValueID read : watched) {
        // The turns would carry their own value, and miss it when another thread puts the first one back.
        if (accessOf(read).reads.overlaps(written.without({ AbstractHeap::Elements })))
            return fail(read, "reads in front what the turns write"_s);
        for (ValueID store : accessOf(read).reads.overlaps(written) ? shared.span() : std::span<const ValueID>()) {
            if (!accessOf(store).writes.contains(AbstractHeap::Elements))
                continue;
            if (!listOf(read) || !listOf(store) || listOf(read) == listOf(store))
                return fail(read, "reads in front what the turns write"_s);
            bool readsRow = m_code.at(read).opcode == Opcode::GetArrayElement && m_code.at(read).arrayStorage() == ArrayStorage::Contiguous;
            if (!readsRow)
                m_listsThatMustDiffer.append({ listOf(read), listOf(store) });
        }
        // What the front has found out about one would be believed of the other.
        if (shared.containsIf([&](ValueID other) { return other != read && readSamePlace(m_code.at(read), m_code.at(other)); }))
            return fail(read, "is read a second time"_s);
        partOf(read).isWatched = true;
    }
    partOf(guard).watched = WTF::move(watched);
}

// What it has found out about one load of a length would be believed of another.
bool BurstChecker::believesOneLengthOf(ValueID list) const
{
    unsigned lengths = 0;
    unsigned testsOfBounds = 0;
    bool readsElements = false;
    bool readsLengthInTurn = false;
    for (size_t block : m_burst.blocks) {
        for (ValueID id : m_code.isReached(BlockID(block)) ? valuesOf(BlockID(block)) : std::span<const ValueID>()) {
            const Operation& access = m_code.at(id);
            if (!Bursts::accessesOfHeldLists.contains(access.opcode) || rootOf(access.operand(0)) != list || isGuessAtCapacity(id))
                continue;
            lengths += access.opcode == Opcode::GetArrayLength;
            const Bursts::Part* part = m_bursts.find(id);
            readsLengthInTurn |= access.opcode == Opcode::GetArrayLength && (!part || part->isInTurn);
            readsElements |= OpcodeSet { Opcode::IsElementPresent, Opcode::GetArrayElement, Opcode::GetOwnDoubleIndex, Opcode::GetOwnInt32Index }.contains(access.opcode);
            // It is given the length.
            if (access.numberOfVariadicOperands())
                continue;
            if (access.opcode == Opcode::GetArrayElement)
                testsOfBounds += !access.isInBounds() && !access.isPresent();
            else if (access.opcode == Opcode::PutArrayElement || access.opcode == Opcode::IsElementPresent)
                testsOfBounds += !access.isInBounds();
        }
    }
    if (!Bursts::loadsOfTurnStayInOrder && readsElements && (!lengths || readsLengthInTurn))
        return false;
    return !lengths || lengths + testsOfBounds == 1;
}

String BurstChecker::findFault()
{
    if (m_code.isReached(m_begin) && m_burst.blocks.get(m_begin.index()))
        followHolds();
    for (ValueID undo : m_burst.undoingStores) {
        ValueID old = m_code.at(undo).valueOperand();
        if (readsForUndoingInBursts.contains(m_code.at(old).opcode) && m_code.isNeeded(old))
            fail(old, "is not only read to be put back"_s);
    }
    for (ValueID list : m_burst.unpublishedLists) {
        if (!Bursts::isUnpublishedUpTo(m_code, list, m_burst.blocksThatUseUnpublishedLists))
            fail(list, "may have been published"_s);
    }
    for (ValueID end : m_burst.ends)
        partOf(end).numberOfSlots = m_lists.size();

    BitVector withoutGuard = m_burst.blocks;
    Vector<ValueID> testsThatHold;
    for (size_t block : m_burst.blocks) {
        for (ValueID id : m_code.isReached(BlockID(block)) ? valuesOf(BlockID(block)) : std::span<const ValueID>()) {
            if (!m_fault.isNull())
                return m_fault;
            if (const Bursts::Part* part = m_bursts.find(id); part && part->slotTaken)
                testsThatHold.append(id);
            if (m_code.at(id).opcode != Opcode::BurstGoesOn)
                continue;
            const Terminator& end = m_code.at(BlockID(block)).terminator;
            if (end.kind != TerminatorKind::Branch || end.conditionOperand() != id || m_burst.blocks.get(m_code.at(end.notTaken()).to.index()))
                fail(id, "does not lead out"_s);
            withoutGuard.clear(block);
            findWhatIsWatched(id);
        }
    }
    for (ValueID test : testsThatHold) {
        Bursts::Part& part = partOf(test);
        ValueID list = m_lists[*part.slotTaken];
        part.listMayGrow = believesOneLengthOf(list) && (Bursts::loadsOfTurnStayInOrder || !part.isInTurn);
        for (auto [one, other] : m_listsThatMustDiffer) {
            if (size_t slot = one == list ? m_lists.find(other) : other == list ? m_lists.find(one) : notFound; slot != notFound)
                part.slotsOfOtherLists |= 1 << slot;
        }
    }
    for (ValueID lookup : m_lookups) {
        if (m_fault.isNull() && (!partOf(lookup).isWatched || partOf(lookup).isInTurn))
            fail(lookup, "is not in front of the loop"_s);
    }
    for (size_t block : withoutGuard) {
        if (m_code.isReached(BlockID(block)) && m_code.at(BlockID(block)).isLoopHead && blocksReachedFrom(BlockID(block), withoutGuard).get(block))
            fail(m_burst.begin, "has a turn without a pause"_s);
    }
    return m_fault;
}

String Bursts::findFault(const Program& program, const Plan& plan, TypeArena& types, const Code& code, const Burst& burst)
{
    return BurstChecker(*this, program, plan, types, code, burst).findFault();
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
