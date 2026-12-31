/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTBursts.h"

#if ENABLE(AOT)

#include "AOTBuiltinMembers.h"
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
static bool positionsDifferForBursts(const Code& code, ValueID one, ValueID other)
{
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
    auto [first, firstOffset] = split(one);
    auto [second, secondOffset] = split(other);
    return first == second && firstOffset != secondOffset;
}

static bool positionsDifferForBursts(const Code& code, const Operation& one, const Operation& other)
{
    static constexpr OpcodeSet havePositions { Opcode::GetArrayElement, Opcode::IsElementPresent, Opcode::PutContiguousIndex, Opcode::PutDoubleIndex };
    if (!havePositions.contains(one.opcode) || !havePositions.contains(other.opcode))
        return false;
    return positionsDifferForBursts(code, one.positionOperand(), other.positionOperand());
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
    auto mayThrow = [&](ValueID id) {
        // See mayWaitOrLeave() and canLeaveRopeAlone().
        static constexpr OpcodeSet admittedOnlyWithoutThrow { Opcode::GetArrayElement, Opcode::FlattenString };
        return code.at(id).traits().mayExitSideways() && !(admittedOnlyWithoutThrow.contains(code.at(id).opcode) && contains(code, burst, id));
    };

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
        // A throw takes none of those edges, and would lose the store.
        for (BlockID block : passed) {
            for (ValueID id = code.lastOperationOf(block); id && id != store; id = code.at(id).previous) {
                if (mayThrow(id))
                    return false;
            }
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
        m_storesBeforeDelay.set(delayed.index(), store);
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

    String findFault(LocationMasks& aliased);

private:
    struct Holds {
        uint16_t surely { 0 }; // By slot.
        bool perhapsAny { false };
        bool operator==(const Holds&) const = default;
    };

    // What is missing may be anything.
    struct Place {
        LocationMasks locations;
        ValueID holder { };
        ValueID position { };
        ValueID access { };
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
    void noteBuiltin(ValueID use, BuiltinID);
    void noteBuiltinsAmong(std::span<const ValueID> operands);
    bool mayWaitOrLeave(const Operation&) const;
    bool readSamePlace(const Operation&, const Operation&) const;
    bool believesOneLengthOf(ValueID list) const;
    bool mayShowOlderLengthOf(ValueID list, bool isRow) const;
    bool tryShareLength(ValueID list, ValueID other);
    void followHolds();
    void followLookup(ValueID, Holds);
    void followAccessOfList(ValueID, Holds&, uint16_t& takenByBranch);
    BitVector blocksReachedFrom(BlockID, const BitVector& among) const;
    void findWhatIsWatched(ValueID guard);
    Place placeOf(ValueID access) const;
    bool haveSameName(const Place&, const Place&) const;
    bool mayAlias(const Place&, const Place&) const;
    void keepApart(const Place&, const Place&);
    bool canTakeValueOf(ValueID read, ValueID earlier) const;
    bool tryShareValue(ValueID earlier, ValueID later);
    bool followsTestOfItsPlace(ValueID read) const;
    void keepReadsInOrder();
    void findWhatIsRemembered(const BitVector& turn, std::span<const ValueID> sharedAccesses);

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
    LocationMasks m_aliased;
    unsigned m_numberOfPairsThatShareValue { 0 };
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

void BurstChecker::noteBuiltin(ValueID use, BuiltinID builtin)
{
    // The program can tell when that code runs, and the loop may never get to this use.
    if (isMadeWithCodeOfLibrary(m_program.builtins(), builtin))
        return fail(use, "needs a built-in that code of the library makes"_s);
    partOf(m_burst.begin).usesOfLazyCells.appendIfNotContains(use);
}

void BurstChecker::noteBuiltinsAmong(std::span<const ValueID> operands)
{
    for (ValueID operand : operands) {
        if (operand && m_code.isConstant(operand) && m_code.at(operand).opcode == Opcode::Builtin)
            noteBuiltin(operand, m_code.at(operand).builtin());
    }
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
        return !field || m_plan.slots().slot(layout, *field).isOutOfLine();
    };
    if (operation.opcode == Opcode::PutSlot && std::ranges::any_of(membersOf(m_types, operation.receivers()), locksExtension))
        return true;
    auto locksToTellAbsence = [&](LayoutID layout) {
        std::optional<FieldIndex> field = m_plan.slots().findField(m_program, layout, operation.key());
        const PlacedSlot* slot = field ? &m_plan.slots().slot(layout, *field) : nullptr;
        return slot && (operation.holdsDeclaredType() ? isListedOnlyByKeyOrder(slot->representation) : slot->mayLookEmptyWhenFilled());
    };
    if (operation.opcode == Opcode::IsSlotFilled && std::ranges::any_of(membersOf(m_types, operation.receivers()), locksToTellAbsence))
        return true;
    // The stub leaves long ones to an operation, behind which it may throw for a termination.
    auto mayBeBigIntCell = [&](ValueID id) {
        const Operation& operand = m_code.at(id);
        return (operand.representation == Representation::JSValue || operand.representation == Representation::Cell) && (m_types.at(operand.type).primitives & Primitive::BigInt);
    };
    if ((operation.opcode == Opcode::StrictEq || operation.opcode == Opcode::Eq) && mayBeBigIntCell(operation.leftOperand()) && mayBeBigIntCell(operation.rightOperand()))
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
            noteBuiltinsAmong(operation.operands());
            if (operation.opcode == Opcode::TypeTest) {
                forEachBuiltinOf(m_types, m_types.at(operation.testedType()), [&](BuiltinID builtin) { noteBuiltin(id, builtin); });
                if (m_types.at(operation.testedType()).symbolLiterals)
                    partOf(m_burst.begin).usesOfLazyCells.appendIfNotContains(id);
            }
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
            noteBuiltinsAmong(m_code.at(end.edge(edge)).arguments());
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
    if (m_burst.loadsInPlace)
        findWhatIsRemembered(turn, shared.span());
}

// Those that the list of a read, or of a test that has passed, can have. A list keeps its kind while it is held.
static unsigned kindsOfStorageForBursts(const Operation& access)
{
    auto bitOf = [](ArrayStorage kind) { return 1u << std::to_underlying(kind); };
    if (access.opcode == Opcode::GetOwnDoubleIndex || access.opcode == Opcode::GetOwnInt32Index)
        return bitOf(ArrayStorage::Double) | bitOf(ArrayStorage::Int32);
    if (access.opcode == Opcode::HoldListForBurst || access.arrayStorage() == ArrayStorage::Other || (access.opcode == Opcode::GetArrayElement && access.level() != KnowledgeLevel::Proven))
        return ~0u;
    return bitOf(access.arrayStorage()) | (access.admitsInt32Storage() ? bitOf(ArrayStorage::Int32) : 0);
}

static bool readsWordOfListForBursts(const Operation& read)
{
    return read.opcode == Opcode::GetArrayElement && (read.representation == Representation::JSValue || read.representation == Representation::Cell);
}

// No vector is made of a list of this kind, and no sum takes its words.
static bool readsRowForBursts(const Operation& read)
{
    return readsWordOfListForBursts(read) && kindsOfStorageForBursts(read) == 1u << std::to_underlying(ArrayStorage::Contiguous);
}

BurstChecker::Place BurstChecker::placeOf(ValueID id) const
{
    const Operation& access = m_code.at(id);
    Place place { { }, rootOf(access.operand(0)), { }, id };
    if (Bursts::accessesOfHeldLists.contains(access.opcode)) {
        place.locations.add(AbstractHeap::Elements);
        place.position = access.positionOperand();
    } else
        place.locations.add(m_program, access.opcode == Opcode::GetEnvironmentField ? MemoryLocation::environmentField(access.layout(), access.field()) : MemoryLocation::objectField(access.key()));
    return place;
}

bool BurstChecker::haveSameName(const Place& one, const Place& other) const
{
    if (!one.holder || one.holder != other.holder || !one.locations.overlaps(other.locations))
        return false;
    if (!one.position || !other.position)
        return !one.locations.contains(AbstractHeap::Elements);
    ValueID first = m_code.valueBehindNames<valuePreservingOpcodes>(one.position);
    ValueID second = m_code.valueBehindNames<valuePreservingOpcodes>(other.position);
    return first == second || (m_code.at(first).opcode == Opcode::Integer && m_code.at(second).opcode == Opcode::Integer && m_code.at(first).integer() == m_code.at(second).integer());
}

bool BurstChecker::mayAlias(const Place& one, const Place& other) const
{
    if (!one.locations.overlaps(other.locations) || (one.position && other.position && positionsDifferForBursts(m_code, one.position, other.position)))
        return false;
    auto mustDiffer = [&](ValueID list, ValueID another) { return m_listsThatMustDiffer.contains(std::pair { list, another }); };
    if (one.position && other.position && m_lists.contains(one.holder) && m_lists.contains(other.holder) && (mustDiffer(one.holder, other.holder) || mustDiffer(other.holder, one.holder)))
        return false;
    if (!one.access || !other.access)
        return true;
    const Operation& first = m_code.at(one.access);
    const Operation& second = m_code.at(other.access);
    if (first.opcode == Opcode::GetEnvironmentField)
        return first.layout() == second.layout() && first.field() == second.field();
    if (!one.position) {
        // Two objects can inherit one property.
        bool looksUp = first.opcode == Opcode::GetValueAtSiteOrAbsent || second.opcode == Opcode::GetValueAtSiteOrAbsent;
        return first.key() == second.key() && (looksUp || m_types.overlap(m_code.at(first.objectOperand()).type, m_code.at(second.objectOperand()).type));
    }
    if (readsWordOfListForBursts(first) && readsWordOfListForBursts(second) && !(m_types.at(first.type).primitives & m_types.at(second.type).primitives & Primitive::Null)
        && !m_types.overlap(m_types.withoutNullish(first.type), m_types.withoutNullish(second.type)))
        return false;
    return kindsOfStorageForBursts(first) & kindsOfStorageForBursts(second);
}

void BurstChecker::keepApart(const Place& one, const Place& other)
{
    if (m_burst.tellsListsApart && one.locations.contains(AbstractHeap::Elements) && one.holder != other.holder && m_lists.contains(one.holder) && m_lists.contains(other.holder))
        m_listsThatMustDiffer.appendIfNotContains(std::pair { one.holder, other.holder });
    else
        m_aliased.merge(one.access ? one.locations : other.locations);
}

bool BurstChecker::canTakeValueOf(ValueID id, ValueID earlierID) const
{
    static constexpr std::array words { Representation::JSValue, Representation::Cell };
    static constexpr std::array integers { Representation::Int32, Representation::Int64 };
    const Operation& read = m_code.at(id);
    const Operation& earlier = m_code.at(earlierID);
    static constexpr OpcodeSet loads = Bursts::loadsOfElements | OpcodeSet { Opcode::GetSlot, Opcode::GetSlotOrUndefined, Opcode::GetArrayLength };
    if (read.opcode != earlier.opcode || !loads.contains(read.opcode))
        return false;
    // The word has the type of the later read, which would have found it too if no other thread had written.
    bool takesRow = readsWordOfListForBursts(read) && readsRowForBursts(earlier) && earlier.isPresent();
    if (!takesRow && (read.flags != earlier.flags || read.representation != earlier.representation || !m_types.isSubset(earlier.type, read.type)))
        return false;
    auto isIn = [&](ValueID value, const auto& forms) { return std::ranges::contains(forms, m_code.at(value).representation); };
    if (!isIn(id, words) && !isIn(id, integers) && read.representation != Representation::Double)
        return false;
    for (const Operation* each : { &read, &earlier }) {
        if (!isIn(each->operand(0), words) || (Bursts::loadsOfElements.contains(read.opcode) && !isIn(each->positionOperand(), integers)))
            return false;
    }
    if (read.block() == earlier.block()) {
        std::span<const ValueID> values = valuesOf(read.block());
        return std::ranges::find(values, earlierID) < std::ranges::find(values, id);
    }
    return earlier.block() == m_begin || !blocksLeadingToForBursts(m_code, { read.block() }, earlier.block()).get(m_begin.index());
}

bool BurstChecker::tryShareValue(ValueID earlier, ValueID later)
{
    // Each pair has code of its own.
    static constexpr unsigned mostPairsThatShareValue = 1024;
    if (m_numberOfPairsThatShareValue >= mostPairsThatShareValue || !canTakeValueOf(later, earlier))
        return false;
    partOf(earlier).givesValueToAliases = true;
    m_numberOfPairsThatShareValue += partOf(later).aliases.appendIfNotContains(earlier);
    return true;
}

bool BurstChecker::followsTestOfItsPlace(ValueID read) const
{
    const Place place = placeOf(read);
    for (BlockID block = m_code.blockOf(read); block != m_begin;) {
        std::span<const ValueID> values = valuesOf(block);
        for (ValueID id : values.first(std::ranges::find(values, read) - values.begin()) | std::views::reverse) {
            Opcode opcode = m_code.at(id).opcode;
            if ((Bursts::loadsOfPlaces | Bursts::testsOfPlaces).contains(opcode) && m_code.at(id).hasSharedMark() && placeOf(id).locations.overlaps(place.locations))
                return Bursts::testsOfPlaces.contains(opcode) && haveSameName(placeOf(id), place);
        }
        EdgeID edge = m_code.at(block).firstEdgeIn();
        if (m_code.at(block).isLoopHead || !edge || m_code.at(edge).nextInto())
            break;
        block = m_code.at(edge).from;
    }
    return false;
}

// Only the load of `a[i]` has to be made in each turn, and not `Math.exp(a[i])`. A wrong guess here only costs time.
void BurstChecker::findWhatIsRemembered(const BitVector& turn, std::span<const ValueID> sharedAccesses)
{
    static constexpr std::array dearFunctions { InlineBuiltin::MathFunction, InlineBuiltin::MathATan2, InlineBuiltin::MathHypot, InlineBuiltin::MathPow, InlineBuiltin::MathSqrt };
    static constexpr OpcodeSet dearOperators { Opcode::Div, Opcode::Pow };
    static constexpr std::array numbers { Representation::Double, Representation::Int32, Representation::Int64 };
    auto isStored = [&](ValueID load) {
        return std::ranges::any_of(sharedAccesses, [&](ValueID store) {
            if (!accessOf(store).writes.overlaps(accessOf(load).reads))
                return false;
            return Bursts::accessesOfHeldLists.contains(m_code.at(store).opcode) ? haveSameName(placeOf(store), placeOf(load)) : rootOf(m_code.at(store).operand(0)) == placeOf(load).holder;
        });
    };
    auto becomesProduct = [&](const Operation& operation) {
        const Operation& right = m_code.at(operation.rightOperand());
        if (operation.opcode != Opcode::Div || (right.opcode != Opcode::Integer && right.opcode != Opcode::Double))
            return false;
        double number = right.opcode == Opcode::Integer ? static_cast<double>(right.integer()) : right.number();
        int exponent = 0;
        return std::abs(std::frexp(number, &exponent)) == 0.5;
    };
    Vector<ValueID> values;
    for (size_t block : turn)
        values.append(valuesOf(BlockID(block)));
    std::ranges::sort(values);
    BitVector steady;
    for (ValueID id : values) {
        const Operation& operation = m_code.at(id);
        bool isSteady = operation.traits().isPure() || (operation.hasSharedMark() && Bursts::loadsOfPlaces.contains(operation.opcode) && !isStored(id));
        bool takesLoad = false;
        bool takesNumbers = true;
        operation.forEachChild([&](ValueID operand) {
            takesLoad |= steady.get(operand.index());
            isSteady &= m_code.isConstant(operand) || steady.get(operand.index()) || !turn.get(m_code.blockOf(operand).index());
            const Operation& given = m_code.at(operand);
            takesNumbers &= m_code.isConstant(operand) || std::ranges::contains(numbers, given.representation) || (given.opcode == Opcode::GetArrayElement && given.representation == Representation::OptionalDouble);
        });
        steady.set(id.index(), isSteady);
        bool isDear = operation.opcode == Opcode::CallInline ? std::ranges::contains(dearFunctions, operation.inlineBuiltin()) : dearOperators.contains(operation.opcode) && operation.form() == OperatorForm::Numbers && !becomesProduct(operation);
        if (isSteady && isDear && takesLoad && takesNumbers && operation.representation == Representation::Double && !std::exchange(partOf(id).remembersResult, true))
            partOf(m_burst.begin).remembered.append(id);
    }
}

// A place may be read under two names. No read may then give the value of a load that is older than that of an earlier read.
void BurstChecker::keepReadsInOrder()
{
    BitVector behindHeads;
    for (size_t block : m_burst.blocks) {
        if (m_code.isReached(BlockID(block)) && m_code.at(BlockID(block)).isLoopHead && BlockID(block) != m_begin) {
            behindHeads.set(block);
            behindHeads.merge(blocksReachedFrom(BlockID(block), m_burst.blocks));
        }
    }
    // A variable has one name, since no lookup answers for a namespace. Storage stays while it is held or until a stop, and findFault() sees to lengths.
    // The rest are stores, and tests whose other answer a burst has no code for.
    static constexpr OpcodeSet showNoPlaceUnderTwoNames = Bursts::accessesOfHeldLists | Bursts::hints | OpcodeSet {
        Opcode::GetModuleVariable, Opcode::GetTypedArrayLength, Opcode::GetTypedArrayVector, Opcode::GetTypedArrayElement, Opcode::PutTypedArrayElement, Opcode::PutSlot,
        Opcode::TypeTest, Opcode::ShapeTest, Opcode::IsPristine, Opcode::IsNotFrozen, Opcode::HasNoExtraProperties, Opcode::HasLayoutPrototype, Opcode::AreMembersUnchanged,
    };
    Vector<Place> inFront;
    Vector<Place> inTurn;
    Vector<Place> stored;
    bool mayReplaceRow = false;
    for (size_t block : m_burst.blocks) {
        for (ValueID id : m_code.isReached(BlockID(block)) ? valuesOf(BlockID(block)) : std::span<const ValueID>()) {
            const Operation& access = m_code.at(id);
            mayReplaceRow |= (accessOf(id).writes.maskOf(AbstractHeap::Elements) & cellHoldingElementsMask) && !Bursts::hints.contains(access.opcode);
            if (!access.hasSharedMark())
                continue;
            if (Bursts::accessesOfHeldLists.contains(access.opcode) && accessOf(id).writes.contains(AbstractHeap::Elements))
                stored.append(placeOf(id));
            bool isLoad = Bursts::loadsOfPlaces.contains(access.opcode);
            if (!isLoad && !Bursts::testsOfPlaces.contains(access.opcode)) {
                if (accessOf(id).reads.containsAny(Bursts::heapsThatThreadsChange) && !showNoPlaceUnderTwoNames.contains(access.opcode))
                    return fail(id, "reads what may have another name"_s);
                continue;
            }
            // A turn of one copy of the loop can be in front of another.
            const Bursts::Part* part = m_bursts.find(id);
            if (part && part->isWatched)
                inFront.append(placeOf(id));
            if (part && part->isWatched ? part->isInTurn : isLoad || behindHeads.get(block))
                inTurn.append(placeOf(id));
            if (isLoad && part)
                partOf(id).followsTestOfItsPlace = followsTestOfItsPlace(id);
        }
    }

    auto endsBurstUnlessFilled = [&](ValueID test) {
        const Terminator& end = m_code.at(m_code.blockOf(test)).terminator;
        return m_code.at(test).opcode == Opcode::IsSlotFilled && end.kind == TerminatorKind::Branch && end.conditionOperand() == test && !m_burst.blocks.get(m_code.at(end.notTaken()).to.index());
    };
    auto tryShareRow = [&](ValueID earlier, ValueID later) {
        return earlier && later && !mayReplaceRow && readsRowForBursts(m_code.at(earlier)) && behindHeads.get(m_code.blockOf(later).index()) && tryShareValue(earlier, later);
    };
    for (const Place& ahead : inFront) {
        const Operation& read = m_code.at(ahead.access);
        // Only a turn can store between two loads in front.
        const bool isBehindTurns = behindHeads.get(read.block().index());
        for (const Place& other : inTurn) {
            const Operation& later = m_code.at(other.access);
            if (other.access == ahead.access || !mayAlias(ahead, other) || (read.opcode == Opcode::GetSlot && endsBurstUnlessFilled(other.access)))
                continue;
            // A held list loses no element.
            if (read.opcode == Opcode::GetArrayElement && read.isPresent() && later.opcode == Opcode::IsElementPresent)
                continue;
            if (isBehindTurns || !tryShareRow(ahead.access, other.access))
                keepApart(ahead, other);
        }
        for (const Place& earlier : inFront) {
            if (earlier.access.index() < ahead.access.index() && mayAlias(earlier, ahead) && (isBehindTurns || !tryShareValue(earlier.access, ahead.access)))
                keepApart(earlier, ahead);
        }
    }

    // The records of a turn run in the order of their numbers. A read without a known load has that of some access under its name.
    struct Seen {
        Place place;
        uint32_t latest;
    };
    Vector<Seen> seen;
    for (const Bursts::Read& read : m_burst.readsOfTurn) {
        if (read.load && (!m_code.isNeeded(read.load) || std::ranges::contains(inFront, read.load, &Place::access)))
            continue;
        bool isLoadedInTurn = read.load && std::ranges::contains(inTurn, read.load, &Place::access);
        Place place = isLoadedInTurn ? placeOf(read.load) : Place { read.locations, read.holder };
        if (read.position)
            place.position = read.position;
        Vector<uint32_t, 4> sources;
        for (const Vector<Place>* accesses : { &inTurn, &stored }) {
            for (const Place& access : *accesses) {
                if (isLoadedInTurn ? access.access == read.load : haveSameName(access, place) && (accesses == &stored || !read.followsOwnStore))
                    sources.append(m_bursts.m_storesBeforeDelay.getOptional(access.access.index()).value_or(access.access).index());
            }
        }
        if (sources.isEmpty() && inFront.containsIf([&](const Place& ahead) { return haveSameName(ahead, place); }))
            continue;
        uint32_t earliest = sources.isEmpty() ? 0 : std::ranges::min(sources);
        for (const Seen& earlier : seen) {
            if (earlier.latest > earliest && mayAlias(earlier.place, place) && (!haveSameName(earlier.place, place) || (isLoadedInTurn && earlier.place.access)) && !tryShareRow(place.access, earlier.place.access))
                keepApart(earlier.place, place);
        }
        seen.append({ place, sources.isEmpty() ? 0 : std::ranges::max(sources) });
    }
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

// A list that was long enough stays so. And a row that a turn reads once has its length loaded for that read.
bool BurstChecker::mayShowOlderLengthOf(ValueID list, bool isRow) const
{
    auto onlyShowsListLongEnough = [&](ValueID length) {
        const Terminator& end = m_code.at(m_code.blockOf(length)).terminator;
        if (isRow || end.kind != TerminatorKind::Branch || end.conditionOperand() != m_code.onlyUserOf(length) || m_burst.blocks.get(m_code.at(end.notTaken()).to.index()))
            return false;
        const Operation& test = m_code.at(end.conditionOperand());
        const Bursts::Part* part = m_bursts.find(length);
        return part && !part->isInTurn && (test.opcode == Opcode::Less || test.opcode == Opcode::LessEq) && test.rightOperand() == length && m_code.useCountOf(end.conditionOperand()) == 1;
    };
    unsigned kindsRead = 0;
    for (size_t block : m_burst.blocks) {
        for (ValueID id : m_code.isReached(BlockID(block)) ? valuesOf(BlockID(block)) : std::span<const ValueID>()) {
            const Operation& access = m_code.at(id);
            if (!Bursts::accessesOfHeldLists.contains(access.opcode) || rootOf(access.operand(0)) != list || isGuessAtCapacity(id))
                continue;
            if (access.opcode == Opcode::GetArrayLength ? !onlyShowsListLongEnough(id) : access.opcode == Opcode::PutArrayElement && !access.isInBounds())
                return true;
            bool testsBounds = access.opcode == Opcode::GetArrayElement ? !access.isInBounds() && !access.isPresent() : access.opcode == Opcode::IsElementPresent && !access.isInBounds();
            if (!testsBounds)
                continue;
            if (!isRow || (kindsRead & kindsOfStorageForBursts(access)))
                return true;
            kindsRead |= kindsOfStorageForBursts(access);
        }
    }
    return false;
}

bool BurstChecker::tryShareLength(ValueID list, ValueID other)
{
    auto onlyLengthInFront = [&](ValueID holder) {
        for (size_t block : m_burst.blocks) {
            for (ValueID id : m_code.isReached(BlockID(block)) ? valuesOf(BlockID(block)) : std::span<const ValueID>()) {
                if (m_code.at(id).opcode != Opcode::GetArrayLength || rootOf(m_code.at(id).operand(0)) != holder || isGuessAtCapacity(id))
                    continue;
                const Bursts::Part* part = m_bursts.find(id);
                return part && !part->isInTurn && believesOneLengthOf(holder) ? id : ValueID();
            }
        }
        return ValueID();
    };
    ValueID one = onlyLengthInFront(list);
    ValueID another = onlyLengthInFront(other);
    return one && another && (tryShareValue(one, another) || tryShareValue(another, one));
}

String BurstChecker::findFault(LocationMasks& aliased)
{
    if (m_code.isReached(m_begin) && m_burst.blocks.get(m_begin.index())) {
        partOf(m_burst.begin).hasBlocks = true;
        followHolds();
    }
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
    if (m_fault.isNull())
        keepReadsInOrder();
    for (ValueID test : testsThatHold) {
        Bursts::Part& part = partOf(test);
        ValueID list = m_lists[*part.slotTaken];
        part.listMayGrow = believesOneLengthOf(list) && (Bursts::loadsOfTurnStayInOrder || !part.isInTurn);
        // It may be held under another name too, which would show a later length. Those that are held in front of a row show none.
        auto mayShowLaterLength = [&](ValueID other) {
            const Bursts::Part& hold = *m_bursts.find(other);
            if (hold.slotTaken == part.slotTaken || (part.isInTurn && !hold.isInTurn) || !(kindsOfStorageForBursts(m_code.at(other)) & kindsOfStorageForBursts(m_code.at(test))))
                return false;
            return hold.isInTurn || !tryShareLength(list, m_lists[*hold.slotTaken]);
        };
        if (part.listMayGrow && mayShowOlderLengthOf(list, part.isInTurn) && testsThatHold.containsIf(mayShowLaterLength))
            part.listMayGrow = false;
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
    if (m_fault.isNull() && !m_aliased.isEmpty()) {
        aliased = m_aliased;
        fail(m_burst.begin, "may show an older value after a newer one"_s);
    }
    return m_fault;
}

void Bursts::countAddedUses(Code& code) const
{
    for (const auto& [index, part] : m_parts) {
        if (part.remembersResult) {
            code.countUseBehindSweep(ValueID(index));
            code.at(ValueID(index)).forEachChild([&](ValueID operand) { code.countUseBehindSweep(operand); });
        }
        if (!part.givesValueToAliases && part.aliases.isEmpty())
            continue;
        const Operation& read = code.at(ValueID(index));
        for (ValueID used : { ValueID(index), read.operand(0), loadsOfElements.contains(read.opcode) ? read.positionOperand() : ValueID() }) {
            if (used)
                code.countUseBehindSweep(used);
        }
    }
}

String Bursts::findFault(const Program& program, const Plan& plan, TypeArena& types, const Code& code, const Burst& burst, LocationMasks& aliased)
{
    return BurstChecker(*this, program, plan, types, code, burst).findFault(aliased);
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
