/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTBarrierEmitter.h"

#if ENABLE(AOT)

#include "AOTCellFormat.h"
#include "AOTIRProgram.h"
#include "AOTInstance.h"
#include "AOTStringTable.h"
#include "AOTStubsBarriers.h"
#include "AOTSweep.h"
#include "AOTThrowEmitter.h"
#include "AOTTypeArena.h"
#include "CellState.h"
#include "JSCell.h"
#include "RememberedSlot.h"
#include "StoredCellLog.h"
#include <algorithm>
#include <utility>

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
    barrier(store, owner);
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
    m_owesFenceBehindStores = false;
    LBasicBlock slowPath = newBlock();
    LBasicBlock continuation = newBlock();
    Condition isBeyondThreshold = isBeyondBarrierThreshold(owner);
    ScopeFork fork = m_out.forkScope();
    m_out.branch(isBeyondThreshold.value(), normalEdge(continuation), rareEdge(slowPath));
    m_out.appendToArm(slowPath, fork);
    callBarrierStub(context, writeBarrier(), { owner.value() }, { .isOnRarePath = true });
    m_out.jump(continuation);
    m_out.appendToJoin(continuation, fork);
}

OwnerBarrier BarrierEmitter::barrierOfExtension(const ValueContext& store) const
{
    BarrierDecision decision = decide(store, true);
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
    for (Boxed value : stored) {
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

// Asks the sweep's question about left barriers again, of the generated code.
// Checks, and callees of calls that never return, are the sweep's to judge.
bool BarrierEmitter::someWayStopsInFrontOfLaterBarrier() const
{
    Vector<const Machine::Operation*> lastReachedFrom;
    lastReachedFrom.fill(nullptr, m_proc.numberOfBlocks());
    Vector<const Machine::Block*, 16> blocksToVisit;

    auto stopsBehind = [&](const Machine::Block* blockOfWrite, unsigned indexOfWrite, ValueID owner) {
        const Machine::Operation* write = blockOfWrite->at(indexOfWrite);
        const Machine::Block* block = blockOfWrite;
        unsigned begin = indexOfWrite + 1;
        for (;;) {
            bool isCovered = false;
            for (const Machine::Operation* operation : block->operations().subspan(begin)) {
                if (machineOperationMayCollectOrLeave(operation))
                    return true;
                ValueID later = machineOperationWritesMemory(operation) ? valueOfOrigin(operation->origin()) : ValueID();
                isCovered = later && !m_generator.barrierIsLeft(later) && ownerThatSweptStoreAlwaysRemembers(m_code, m_generator.inputs().types, operationAt(later)) == owner;
                if (isCovered)
                    break;
            }
            for (const Machine::Edge& edge : block->successors()) {
                if (!isCovered && !edge.block()->isLandingPad() && std::exchange(lastReachedFrom[edge.block()->index()], write) != write)
                    blocksToVisit.append(edge.block());
            }
            if (blocksToVisit.isEmpty())
                return false;
            block = blocksToVisit.takeLast();
            begin = 0;
        }
    };

    for (const Machine::Block* block : m_proc.blocks()) {
        for (unsigned index = 0; index < block->size(); ++index) {
            ValueID store = machineOperationWritesMemory(block->at(index)) ? valueOfOrigin(block->at(index)->origin()) : ValueID();
            if (store && m_generator.barrierIsLeft(store) && stopsBehind(block, index, underlyingCellOf(m_code, ownerOperandOf(operationAt(store)))))
                return true;
        }
    }
    return false;
}

} } } // namespace JSC::AOT::Typed

#if COMPILER(CLANG)
#pragma clang attribute pop
#endif

#endif // ENABLE(AOT)
