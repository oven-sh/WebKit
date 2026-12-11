/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTBarrierEmitter.h"

#if ENABLE(AOT)

#include "AOTBurstEmitter.h"
#include "AOTCellFormat.h"
#include "AOTConversionEmitter.h"
#include "AOTIRProgram.h"
#include "AOTInstance.h"
#include "AOTStringTable.h"
#include "AOTStubsBarriers.h"
#include "AOTSweep.h"
#include "AOTThrowEmitter.h"
#include "AOTTypeArena.h"
#include "CellLockAssembler.h"
#include "CellState.h"
#include "JSCell.h"
#include "RememberedSlot.h"
#include "StoredCellLog.h"
#include <algorithm>
#include <utility>
#include <wtf/HashMap.h>
#include "AOTPublishedOperands.h"

#if COMPILER(CLANG)
#pragma clang attribute push(__attribute__((minsize)), apply_to = function)
#endif

namespace JSC { namespace AOT { namespace Typed {

template<typename Functor>
void BarrierEmitter::forEachStoredOperand(const Operation& store, const Functor& functor) const
{
    store.forEachOperand([&](ValueID operand, uint32_t operandIndex) {
        if (retainedInOf(store.opcode, operandIndex) == RetainedIn::Operand)
            functor(operand);
    });
}

// The VM marks them whoever holds them. Such a store runs no barrier, so Sweep::lookForCoveredBarrier() must not let it cover an earlier one.
bool BarrierEmitter::storesOnlyStringsOfVM(const Operation& store) const
{
    if (!runsOwnerBarrierOf(store.opcode))
        return false;
    bool storesString = false;
    bool storesOtherCell = false;
    forEachStoredOperand(store, [&](ValueID operand) {
        if (!typeOf(operand).hasCells())
            return;
        const Operation& stored = operationAt(operand);
        bool isOfVM = stored.opcode == Opcode::String && hasCellOfVM(m_generator.inputs().types.bytesOf(stored.string()));
        storesString |= isOfVM;
        storesOtherCell |= !isOfVM;
    });
    return storesString && !storesOtherCell;
}

ValueID BarrierEmitter::ownerOperandOf(const Operation& store) const
{
    uint32_t numberOfDeclaredOperands = numberOfNamedOperandsOf(store.opcode) + hasVariadicOperand(store.opcode);
    for (uint32_t operandIndex = 0; operandIndex < numberOfDeclaredOperands; ++operandIndex) {
        if (retainedInOf(store.opcode, operandIndex) == RetainedIn::Operand)
            return store.operand(*retainingOperandOf(store.opcode, operandIndex));
    }
    RELEASE_ASSERT_NOT_REACHED();
}

bool BarrierEmitter::ownerIsInFrame(const Operation& store) const
{
    ValueID owner = ownerOperandOf(store);
    const Operation& definition = operationAt(definitionOf(owner));
    return Operation::opcodesWithStorage.contains(definition.opcode) && definition.storage() == AllocationStorage::Frame;
}

bool BarrierEmitter::ownerIsYoung(const ValueContext& store) const
{
    return m_generator.ownerIsYoung(store.id()) && !m_generator.mayHaveCollectedBehindBirthOf(underlyingCellOf(m_code, ownerOperandOf(store.value())));
}

BarrierEmitter::BarrierDecision BarrierEmitter::decide(const ValueContext& store, bool mayStoreCell) const
{
    if (!mayStoreCell)
        return BarrierDecision::StoresNoCell;
    if (!runsOwnerBarrierOf(store.opcode()))
        return BarrierDecision::Emit;
    if (ownerIsInFrame(store.value()))
        return BarrierDecision::OwnerIsInFrame;
    if (ownerIsYoung(store))
        return BarrierDecision::OwnerCannotBeMarked;
    if (m_generator.laterBarrierCovers(store.id())) {
        m_generator.noteThatBarrierIsLeft(store.id());
        return BarrierDecision::LaterBarrierCovers;
    }
    return BarrierDecision::Emit;
}

bool BarrierEmitter::shouldEmitBarrier(const ValueContext& store, bool mayStoreCell)
{
    m_owesFenceBehindStores = false;
    switch (decide(store, mayStoreCell)) {
    case BarrierDecision::Emit:
        return true;
    case BarrierDecision::OwnerCannotBeMarked:
        // While the collector marks, the barrier that is left out would have fenced. So the store stays in front of the store that hands the cell on, as the stores that fill a new cell do.
        mutatorFence();
        m_generator.noteThatOwnerIsRememberedBehind(store.id());
        return false;
    case BarrierDecision::OwnerIsInFrame:
        m_generator.noteThatOwnerIsRememberedBehind(store.id());
        return false;
    case BarrierDecision::StoresNoCell:
    case BarrierDecision::LaterBarrierCovers:
        return false;
    }
    RELEASE_ASSERT_NOT_REACHED();
}

void BarrierEmitter::barrierAfterStore(const ValueContext& store, CellPointer owner, const Type& storedType)
{
    if (!shouldEmitBarrier(store, storedType.hasCells() && !storesOnlyStringsOfVM(store.value()))) {
        if (ownerIsYoung(store) && (AOT::hasFlag(m_generator.build().options().testing, Wire::TestingSwitch::CheckProofsAtRunTime) || AOT::hasFlag(m_generator.build().options().testing, Wire::TestingSwitch::CheckBoundsInEmittersOnly)))
            stopIfCellIsOldAndNotRemembered(store, owner);
        return;
    }
    // publishRetainedOperands() may have taken the owner for young.
    if (m_generator.ownerIsYoung(store.id()))
        barrier(store, owner);
    else
        barrierWithoutPublication(store, owner);
    m_generator.noteThatOwnerIsRememberedBehind(store.id());
}

void BarrierEmitter::stopIfCellIsOldAndNotRemembered(const ValueContext& store, CellPointer owner)
{
    LValue state = m_out.load8ZeroExt32(m_out.address(m_heaps.collectorState, owner.value(), JSCell::cellStateOffset()));
    emitter<ThrowEmitter>().requireOrCrash(store, Condition(m_out.notEqual(state, m_out.constInt32(static_cast<int32_t>(CellState::PossiblyBlack)))), std::nullopt, ProofSource::RememberedFact);
}

void BarrierEmitter::callBarrierStub(const OperationContext& context, StubKey key, std::initializer_list<LValue> operands, CallOptions options)
{
    options.accessesCollectorState = true;
    callStub(context, key, operands, options);
}

void BarrierEmitter::barrier(const OperationContext& context, CellPointer owner)
{
    barrier(context, owner, writeBarrier());
}

void BarrierEmitter::barrierWithoutPublication(const OperationContext& context, CellPointer owner)
{
    barrier(context, owner, writeBarrierWithoutPublication(m_generator.program().publishesCells));
}

void BarrierEmitter::barrier(const OperationContext& context, CellPointer owner, StubKey slowStub)
{
    m_owesFenceBehindStores = false;
    LBasicBlock slowPath = newBlock();
    LBasicBlock continuation = newBlock();
    Condition isBeyondThreshold = isBeyondBarrierThreshold(owner);
    ScopeFork fork = m_out.forkScope();
    m_out.branch(isBeyondThreshold.value(), normalEdge(continuation), rareEdge(slowPath));
    m_out.appendToArm(slowPath, fork);
    callBarrierStub(context, slowStub, { owner.value() }, { .isOnRarePath = true });
    m_out.jump(continuation);
    m_out.appendToJoin(continuation, fork);
}

OwnerBarrier BarrierEmitter::barrierOfExtension(const ValueContext& store) const
{
    BarrierDecision decision = decide(store, true);
    // The later barrier would not publish the extension.
    if (decision == BarrierDecision::LaterBarrierCovers && m_generator.program().publishesCells)
        return OwnerBarrier::Emitted;
    return decision == BarrierDecision::Emit || decision == BarrierDecision::OwnerCannotBeMarked ? OwnerBarrier::Emitted : OwnerBarrier::Omitted;
}

void BarrierEmitter::markCard(uint32_t cardMention)
{
    m_out.store32As8(m_out.constInt32(RememberedSlotSet::writtenCard), instanceWord(m_heaps.cards, cardMention));
}

Condition BarrierEmitter::isBeyondBarrierThreshold(CellPointer owner)
{
    if (isARM64()) {
        LValue leastHeader = m_out.load64(instanceField(m_heaps.collectorState, AOT_INSTANCE_OFFSET(barrierHeaderThreshold)));
        LValue header = m_out.load64(m_out.address(m_heaps.collectorState, owner.value(), 0));
        return Condition(m_out.aboveOrEqual(header, leastHeader));
    }
    LValue threshold = m_out.load32(instanceField(m_heaps.collectorState, AOT_INSTANCE_OFFSET(barrierThreshold)));
    LValue state = m_out.load8ZeroExt32(m_out.address(m_heaps.collectorState, owner.value(), JSCell::cellStateOffset()));
    return Condition(m_out.above(state, threshold));
}

void BarrierEmitter::elementBarrierAfterStore(const ValueContext& store, CellPointer array, std::span<const Boxed> stored)
{
    // The stub remembers only the stored elements, so this barrier covers no earlier store into the array: the row of the operation must not say remembersOwner.
    RELEASE_ASSERT(!remembersOwnerOf(store.opcode()));
    if (!shouldEmitBarrier(store, true))
        return;
    LBasicBlock slowPath = newBlock();
    LBasicBlock continuation = newBlock();
    Condition isBeyondThreshold = isBeyondBarrierThreshold(array);
    ScopeFork fork = m_out.forkScope();
    m_out.branch(isBeyondThreshold.value(), normalEdge(continuation), rareEdge(slowPath));
    m_out.appendToArm(slowPath, fork);
    bool isPublished = false;
    forEachStoredOperand(store.value(), [&](ValueID) { isPublished = !m_generator.ownerIsYoung(store.id()); });
    for (Boxed value : stored) {
        // An old value can be local.
        if (m_generator.program().publishesCells && !isPublished) {
            callBarrierStub(store, rememberElement(), { array.value(), value.value() }, { .isOnRarePath = true });
            continue;
        }
        LBasicBlock remembers = newBlock();
        LBasicBlock next = newBlock();
        LBasicBlock nothingMarks = newBlock();
        LBasicBlock isLong = newBlock();
        LBasicBlock isStoredCell = newBlock();
        m_out.branch(m_out.load8ZeroExt32(instanceField(m_heaps.collectorState, AOT_INSTANCE_OFFSET(mutatorShouldBeFenced))), rareEdge(remembers), normalEdge(nothingMarks));
        m_out.appendTo(nothingMarks);
        Word32 vectorLength = loadField<Word32>(loadField<Pointer>(array, m_heaps.JSArray_butterfly), m_heaps.Butterfly_vectorLength);
        m_out.branch(m_out.below(vectorLength.value(), m_out.constInt32(StoredCellLog::minVectorLengthOfOwner)), normalEdge(remembers), normalEdge(isLong));
        m_out.appendTo(isLong);
        m_out.branch(isCell(value).value(), normalEdge(isStoredCell), normalEdge(next));
        m_out.appendTo(isStoredCell);
        static_assert(!static_cast<unsigned>(CellState::PossiblyBlack));
        m_out.branch(m_out.load8ZeroExt32(m_out.address(m_heaps.collectorState, value.value(), JSCell::cellStateOffset())), normalEdge(remembers), normalEdge(next));
        m_out.appendTo(remembers);
        callBarrierStub(store, rememberElement(), { array.value(), value.value() }, { .isOnRarePath = true });
        m_out.jump(next);
        m_out.appendTo(next);
    }
    m_out.jump(continuation);
    m_out.appendToJoin(continuation, fork);
}

void BarrierEmitter::fenceAfterInitialization()
{
    mutatorFence();
}

void BarrierEmitter::fenceAfterInitialization(const OperationContext& allocation)
{
    m_owesFenceBehindStores = false;
    if (allocation.valueID() && m_generator.laterFenceCovers(allocation.valueID()))
        return;
    mutatorFence();
}

void BarrierEmitter::deferFenceToLastFirstStore()
{
    m_owesFenceBehindStores = false;
}

void BarrierEmitter::fenceAfterFirstStores(ValueID allocation)
{
    if (!m_generator.laterFenceCovers(allocation))
        mutatorFence();
}

void BarrierEmitter::fenceAfterLateStores()
{
    if (AOT::hasFlag(m_generator.build().options().testing, Wire::TestingSwitch::SkipFencesAfterLateStores)) [[unlikely]]
        return;
    mutatorFence();
}

// A thread that loads the cell relies on every store that came before, not only on those of its allocation: that a field is filled, that a list has grown.
// One fence here orders them all, and cells that stay with their thread pay nothing.
void BarrierEmitter::fenceBeforePublication(const ValueContext& shared)
{
    // A compiled callee has fences of its own.
    if (shared.opcode() == Opcode::CallDirect || shared.opcode() == Opcode::CallTable || m_generator.effectsOf(shared).mayBeRunAgainUnseen())
        return;
    bool mayRetainCell = false;
    shared->forEachOperand([&](ValueID operand, uint32_t operandIndex) {
        OperandUses uses = shared->operandUses(operandIndex);
        mayRetainCell |= (uses.contains(OperandUse::Retains) || uses.contains(OperandUse::RetainsContents)) && typeOf(operand).hasCells();
    });
    if (mayRetainCell)
        m_out.fence();
}

// A young owner has been given to nothing yet. A later barrier does not cover this one.
void BarrierEmitter::publishRetainedOperands(const ValueContext& store)
{
    forEachOperandToPublish(store.opcode(), store.value(), m_plan, [&](ValueID owner, ValueID stored) {
        auto mayBeCell = [&](ValueID id) {
            Representation representation = operationAt(id).representation;
            return typeOf(id).hasCells() && (representation == Representation::Cell32 || isSameWord(representation, Representation::JSValue));
        };
        if (!mayBeCell(stored) || (owner && !mayBeCell(owner)))
            return;
        if (owner && m_generator.ownerIsYoung(store.id()) && !m_generator.mayHaveCollectedBehindBirthOf(underlyingCellOf(m_code, owner)))
            return;
        auto widen = [&](ValueID id, Operand operand) {
            if (operand.representation != Representation::Cell32)
                return operand.value;
            return emitter<ConversionEmitter>().decode(operand.as<NarrowReference>(), typeOf(id), Representation::JSValue).value;
        };
        Operand value = get(stored);
        if (!owner)
            return callBarrierStub(store, publish(), { m_out.constInt64(0), widen(stored, value) }, { });
        const Operation& definition = operationAt(definitionOf(owner));
        if (Operation::opcodesWithStorage.contains(definition.opcode) && definition.storage() == AllocationStorage::Frame)
            return;
        publishUnlessOwnerIsLocal(store, widen(owner, get(owner)), operationAt(owner).representation == Representation::Cell, [&] { return widen(stored, value); });
    });
}

void BarrierEmitter::publishUnlessOwnerIsLocal(const OperationContext& context, LValue owner, bool ownerIsCell, const ScopedLambda<LValue()>& value)
{
    LBasicBlock slowPath = newBlock();
    LBasicBlock continuation = newBlock();
    ScopeFork fork = m_out.forkScope();
    if (!ownerIsCell) {
        LBasicBlock hasCell = newBlock();
        m_out.branch(isCell(Boxed(owner)).value(), normalEdge(hasCell), rareEdge(continuation));
        m_out.appendToArm(hasCell, fork);
    }
    LValue state = m_out.load8ZeroExt32(m_out.address(m_heaps.collectorState, owner, JSCell::cellStateOffset()));
    LValue threshold = m_out.load32(instanceField(m_heaps.collectorState, AOT_INSTANCE_OFFSET(barrierThreshold)));
    ScopeFork forkOfCell = m_out.forkScope();
    m_out.branch(m_out.above(state, threshold), normalEdge(continuation), rareEdge(slowPath));
    m_out.appendToArm(slowPath, forkOfCell);
    callBarrierStub(context, publish(), { owner, value() }, { .isOnRarePath = true });
    m_out.jump(continuation);
    m_out.appendToJoin(continuation, fork);
}

bool BarrierEmitter::maySubscribe(const ValueContext& value) const
{
    // These pass if nothing has been added or changed. A compiled callee has fences of its own, and no read of a shared element rests on a test.
    static constexpr OpcodeSet showNothingNew {
        Opcode::ShapeTest, Opcode::HasNoExtraProperties, Opcode::HasNoFieldOutsideSlot, Opcode::IsNotFrozen, Opcode::HasLayoutPrototype, Opcode::IsPristine, Opcode::PassesStoresAbove,
        Opcode::IsPlainInstanceOf, Opcode::CallDirect, Opcode::CallTable, Opcode::IsElementInStorage, Opcode::HasArrayElement,
        Opcode::BurstGoesOn, Opcode::HoldListForBurst, Opcode::HasArrayStorage,
    };
    const Opcode opcode = value.opcode();
    const bool readsBinding = opcode == Opcode::GetModuleVariable || opcode == Opcode::GetEnvironmentField;
    if ((!value.hasSharedMark() && !readsBinding) || resultRuleOf(opcode) == ResultRule::None || showNothingNew.contains(opcode))
        return false;
    if ((opcode == Opcode::IsElementPresent || opcode == Opcode::GetArrayElement) && BurstEmitter::partOf(m_code, value.id()) && isNumericStorage(value->arrayStorage()))
        return false;
    // Where Link knows the one function that a place can hold, a test that it is filled is all that is left of the read.
    if (value.isBranchCondition() || branchesOf(opcode) != Branches::No)
        return value.isShared();
    const Type& type = typeOf(value.id());
    if (type.isJavaScriptValue() && !type.hasObjects())
        return false;
    if (value.isShared())
        return true;

    // The read of a binding that is stored once is not shared, but it can race with that store.
    if (!(type.primitives & (Primitive::Absent | Primitive::Undefined)))
        return false;
    const Program& program = m_generator.program();
    const SharingFacts& sharing = m_generator.facts().sharing();
    if (opcode == Opcode::GetModuleVariable) {
        VariableID variable = value->variable();
        return variable.index() < program.variables.size() && program.at(variable).flags.contains(VariableFlags::IsImmutable) && sharing.ofVariable(variable) == Sharing::Shared;
    }
    FieldReference field { value->layout(), value->field() };
    return fieldAt(program, field).flags.contains(FieldFlags::IsImmutable) && sharing.ofField(field) == Sharing::Shared;
}

// What the plan keeps in the Instance for an object (promoted captures and scopes, static fields, variables that are stored
// before a function is used) is loaded with no address dependency on that object, and with no test that it is there.
void BarrierEmitter::fenceAfterSubscription()
{
    m_out.suspendDeclaredAccesses();
    Machine::PatchOperation* fence = m_out.patchpoint(Machine::Void);
    fence->effects = Machine::Effects::none();
    fence->effects.reads = Machine::HeapSet::top();
    fence->effects.writes = Machine::HeapSet::top();
    fence->setRunsWithoutFrame(true);
    fence->setGenerator([](CCallHelpers& jit, const Machine::PatchParameters&) {
        CellLockAssembler::acquireFence(jit);
    });
    m_out.resumeDeclaredAccesses();
}

static bool machineOperationWritesMemory(const Machine::Operation* operation)
{
    if (operation->opcode() == Machine::Patch)
        return !operation->as<Machine::PatchOperation>()->effects.writes.isEmpty();
    return Machine::isStore(operation->opcode());
}

static bool machineOperationMayCollectOrLeave(const Machine::Operation* operation)
{
    if (operation->opcode() != Machine::Patch)
        return operation->opcode() == Machine::Return;
    const Machine::PatchOperation* patch = operation->as<Machine::PatchOperation>();
    return !patch->onlyKeepsChildrenAlive && (patch->effects.mayCollect || patch->calleeMayStopFunction() || patch->entersCompiledCode());
}

namespace {

struct StepOfLeftBarriers {
    enum class Kind : uint8_t { Stops, WritesWithBarrierLeft, Settles };

    Kind kind;
    uint32_t owner { 0 };
};

// Sets of owners that share what they have in common: one owner more, or the intersection of a set with one that grew out of it, costs a way down the tree.
class SetsOfOwners {
public:
    using Set = uint32_t;
    static constexpr Set none = 0;
    static constexpr Set all = 1;

    explicit SetsOfOwners(size_t numberOfOwners)
    {
        while ((static_cast<size_t>(64) << m_levels) < numberOfOwners)
            ++m_levels;
    }

    Set with(Set set, uint32_t owner) { return with(set, owner, m_levels); }
    Set intersection(Set one, Set other) { return intersection(one, other, m_levels); }

    bool contains(Set set, uint32_t owner) const
    {
        for (unsigned level = m_levels; level && set > all; --level)
            set = liesInUpperHalf(owner, level) ? m_branches[set - firstStored].upper : m_branches[set - firstStored].lower;
        return set == all || (set != none && (m_words[set - firstStored] >> (owner % 64)) & 1);
    }

private:
    struct Branch {
        Set lower;
        Set upper;
    };
    static constexpr Set firstStored = 2;

    static bool liesInUpperHalf(uint32_t owner, unsigned level) { return (owner / 64) >> (level - 1) & 1; }
    Branch branchesOf(Set set) const { return set > all ? m_branches[set - firstStored] : Branch { set, set }; }

    Set addWord(uint64_t word)
    {
        if (!word || word == ~static_cast<uint64_t>(0))
            return word ? all : none;
        m_words.append(word);
        return m_words.size() - 1 + firstStored;
    }

    Set addBranch(Branch branch)
    {
        if (branch.lower == branch.upper && branch.lower <= all)
            return branch.lower;
        m_branches.append(branch);
        return m_branches.size() - 1 + firstStored;
    }

    Set with(Set set, uint32_t owner, unsigned level)
    {
        if (set == all)
            return all;
        if (!level) {
            uint64_t word = set == none ? 0 : m_words[set - firstStored];
            uint64_t grown = word | static_cast<uint64_t>(1) << (owner % 64);
            return grown == word ? set : addWord(grown);
        }
        Branch branch = branchesOf(set);
        Set& half = liesInUpperHalf(owner, level) ? branch.upper : branch.lower;
        Set grown = with(half, owner, level - 1);
        if (grown == half)
            return set;
        half = grown;
        return addBranch(branch);
    }

    // Returns the first set itself if the other one holds all of it.
    Set intersection(Set one, Set other, unsigned level)
    {
        if (one == other || one == none || other == all)
            return one;
        if (other == none || one == all)
            return other;
        if (!level) {
            uint64_t wordOfOne = m_words[one - firstStored];
            uint64_t wordOfOther = m_words[other - firstStored];
            uint64_t both = wordOfOne & wordOfOther;
            return both == wordOfOne ? one : both == wordOfOther ? other : addWord(both);
        }
        Branch branchOfOne = branchesOf(one);
        Branch branchOfOther = branchesOf(other);
        Branch both { intersection(branchOfOne.lower, branchOfOther.lower, level - 1), intersection(branchOfOne.upper, branchOfOther.upper, level - 1) };
        if (both.lower == branchOfOne.lower && both.upper == branchOfOne.upper)
            return one;
        if (both.lower == branchOfOther.lower && both.upper == branchOfOther.upper)
            return other;
        return addBranch(both);
    }

    unsigned m_levels { 0 };
    Vector<uint64_t, 8> m_words;
    Vector<Branch> m_branches;
};

} // anonymous namespace

// Asks the sweep's question about left barriers again, of the generated code.
// Checks, and callees of calls that never return, are the sweep's to judge.
// Where a way meets another store into the same owner whose barrier is left too, the rest of the way is asked of that store.
// All owners are followed at once, against the flow: the ones that every way from a point on settles.
bool BarrierEmitter::someWayStopsInFrontOfLaterBarrier() const
{
    auto storeWrittenBy = [](const Machine::Operation* operation) {
        return machineOperationWritesMemory(operation) ? valueOfOrigin(operation->origin()) : ValueID();
    };
    auto ownerOfLeftBarrier = [&](ValueID store) {
        return underlyingCellOf(m_code, ownerOperandOf(operationAt(store)));
    };

    HashMap<uint32_t, uint32_t, DefaultHash<uint32_t>, WTF::UnsignedWithZeroKeyHashTraits<uint32_t>> numbersOfOwners;
    Vector<const Machine::Block*, 8> blocksWithLeftBarriers;
    for (const Machine::Block* block : m_proc.blocks()) {
        for (const Machine::Operation* operation : block->operations()) {
            ValueID store = storeWrittenBy(operation);
            if (!store || !m_generator.barrierIsLeft(store))
                continue;
            numbersOfOwners.add(ownerOfLeftBarrier(store).index(), numbersOfOwners.size());
            if (blocksWithLeftBarriers.isEmpty() || blocksWithLeftBarriers.last() != block)
                blocksWithLeftBarriers.append(block);
        }
    }
    if (blocksWithLeftBarriers.isEmpty())
        return false;

    struct AskedBlock {
        const Machine::Block* block;
        uint32_t firstStep;
        uint32_t endOfSteps;
        uint32_t numberOfSuccessorsVisited { 0 };
        bool someOwnerMayPassEnd;
    };
    static constexpr uint32_t isNotAsked = UINT32_MAX;
    static constexpr uint32_t isBeingVisited = UINT32_MAX - 1;
    Vector<uint32_t> places;
    places.fill(isNotAsked, m_proc.numberOfBlocks());
    Vector<StepOfLeftBarriers, 16> steps;
    Vector<AskedBlock, 8> blocksBeingVisited;
    Vector<AskedBlock, 8> blocksInOrder;
    bool someEdgeGoesBack = false;

    auto visit = [&](const Machine::Block* block) {
        places[block->index()] = isBeingVisited;
        AskedBlock asked { .block = block, .firstStep = static_cast<uint32_t>(steps.size()), .endOfSteps = 0, .someOwnerMayPassEnd = true };
        for (const Machine::Operation* operation : block->operations()) {
            if (machineOperationMayCollectOrLeave(operation)) {
                if (steps.size() == asked.firstStep || steps.last().kind != StepOfLeftBarriers::Kind::Stops)
                    steps.append({ StepOfLeftBarriers::Kind::Stops });
                asked.someOwnerMayPassEnd = false;
            }
            ValueID store = storeWrittenBy(operation);
            if (!store)
                continue;
            if (m_generator.barrierIsLeft(store)) {
                steps.append({ StepOfLeftBarriers::Kind::WritesWithBarrierLeft, numbersOfOwners.get(ownerOfLeftBarrier(store).index()) });
                asked.someOwnerMayPassEnd = true;
                continue;
            }
            ValueID owner = ownerThatSweptStoreAlwaysRemembers(m_code, m_generator.inputs().types, operationAt(store));
            if (!owner)
                continue;
            if (auto found = numbersOfOwners.find(owner.index()); found != numbersOfOwners.end())
                steps.append({ StepOfLeftBarriers::Kind::Settles, found->value });
        }
        asked.endOfSteps = steps.size();
        blocksBeingVisited.append(asked);
    };

    for (const Machine::Block* root : blocksWithLeftBarriers) {
        if (places[root->index()] != isNotAsked)
            continue;
        visit(root);
        while (!blocksBeingVisited.isEmpty()) {
            AskedBlock& asked = blocksBeingVisited.last();
            if (!asked.someOwnerMayPassEnd || asked.numberOfSuccessorsVisited == asked.block->numSuccessors()) {
                places[asked.block->index()] = blocksInOrder.size();
                blocksInOrder.append(asked);
                blocksBeingVisited.removeLast();
                continue;
            }
            const Machine::Block* successor = asked.block->successors()[asked.numberOfSuccessorsVisited++].block();
            if (successor->isLandingPad())
                continue;
            uint32_t place = places[successor->index()];
            someEdgeGoesBack |= place == isBeingVisited;
            if (place == isNotAsked)
                visit(successor);
        }
    }

    SetsOfOwners sets(numbersOfOwners.size());
    Vector<SetsOfOwners::Set> settledAtHeads;
    settledAtHeads.fill(SetsOfOwners::all, blocksInOrder.size());
    bool hasChanged;
    do {
        hasChanged = false;
        for (size_t place = 0; place < blocksInOrder.size(); ++place) {
            const AskedBlock& asked = blocksInOrder[place];
            SetsOfOwners::Set settled = SetsOfOwners::all;
            for (const Machine::Edge& edge : asked.block->successors()) {
                uint32_t placeOfSuccessor = places[edge.block()->index()];
                if (!edge.block()->isLandingPad() && placeOfSuccessor != isNotAsked)
                    settled = sets.intersection(settled, settledAtHeads[placeOfSuccessor]);
            }
            for (uint32_t index = asked.endOfSteps; index-- > asked.firstStep;) {
                const StepOfLeftBarriers& step = steps[index];
                if (step.kind == StepOfLeftBarriers::Kind::Stops) {
                    settled = SetsOfOwners::none;
                    continue;
                }
                if (step.kind == StepOfLeftBarriers::Kind::WritesWithBarrierLeft && !sets.contains(settled, step.owner))
                    return true;
                settled = sets.with(settled, step.owner);
            }
            settled = sets.intersection(settledAtHeads[place], settled);
            hasChanged |= std::exchange(settledAtHeads[place], settled) != settled;
        }
    } while (hasChanged && someEdgeGoesBack);
    return false;
}

} } } // namespace JSC::AOT::Typed

#if COMPILER(CLANG)
#pragma clang attribute pop
#endif

#endif // ENABLE(AOT)
