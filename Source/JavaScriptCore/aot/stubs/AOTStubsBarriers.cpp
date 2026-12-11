/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTStubsBarriers.h"

#if ENABLE(AOT)

#include "AOTCellFormat.h"
#include "AOTConvention.h"
#include "AOTHeapHooks.h"
#include "AOTInstance.h"
#include "AOTStubHelpers.h"
#include "AOTStubRegisters.h"
#include "AOTStubsPublication.h"
#include "Butterfly.h"
#include "CellState.h"
#include "JSObject.h"
#include "LocalCollector.h"
#include "StoredCellLog.h"

namespace JSC { namespace AOT {

using Returns = OperationCall::Returns;
using Saves = OperationCall::Saves;

Jump branchIfBarrierIsNeeded(StubAssembler& jit, GPRReg owner, GPRReg scratch)
{
#if CPU(ARM64)
    jit.load64(Address(owner), scratch);
    return jit.branch64(CCallHelpers::Below, scratch, Address(instanceGPR, AOT_INSTANCE_OFFSET(barrierHeaderThreshold)));
#else
    jit.load8(Address(owner, JSCell::cellStateOffset()), scratch);
    return jit.branch32(CCallHelpers::BelowOrEqual, scratch, Address(instanceGPR, AOT_INSTANCE_OFFSET(barrierThreshold)));
#endif
}

Jump branchIfOwnerIsInFrame(StubAssembler& jit, GPRReg scratch)
{
#if CPU(ARM64)
    constexpr uint8_t bitInState = 1 << 2;
    static_assert(hasOneBitSet(static_cast<unsigned>(bitInState)) && (frameCellState & bitInState) && static_cast<uint8_t>(CellState::PossiblyGrey) < bitInState);
    return jit.branchTest64(CCallHelpers::NonZero, scratch, TrustedImm64(static_cast<int64_t>(bitInState) << 8 * JSCell::cellStateOffset()));
#else
    return jit.branch32(CCallHelpers::Equal, scratch, TrustedImm32(frameCellState));
#endif
}

// LocalCollector::isShared(). Its callers have no register to spare.
static Jump branchOnSharedBit(StubAssembler& jit, CCallHelpers::ResultCondition condition, GPRReg cell)
{
#if CPU(X86_64)
    constexpr GPRReg word = CCallHelpers::s_scratchRegister;
    JumpList hasWord;
    Jump isInBlock = jit.branchTest32(CCallHelpers::Zero, cell, TrustedImm32(PreciseAllocation::halfAlignment));
    jit.load8(Address(cell, LocalCollector::offsetOfIsSharedFromPreciseCell()), word);
    hasWord.append(jit.jump());

    isInBlock.link(&jit);
    jit.move(cell, word);
    jit.and64(TrustedImm32(-static_cast<int32_t>(MarkedBlock::blockSize)), word);
    jit.loadPtr(Address(word, LocalCollector::offsetOfHandleInBlock()), word);
    jit.loadPtr(Address(word, LocalCollector::offsetOfSharedBitsInHandle()), word);
    hasWord.append(jit.branchTestPtr(CCallHelpers::Zero, word));
    jit.preserving({ cell }, [&] {
        jit.and32(TrustedImm32(MarkedBlock::blockSize - 1), cell);
        jit.urshift32(TrustedImm32(10), cell);
        jit.load64(BaseIndex(word, cell, CCallHelpers::TimesEight), word);
    });
    jit.rotateRight64(TrustedImm32(4), cell);
    jit.urshift64(cell, word);
    jit.rotateRight64(TrustedImm32(60), cell);

    hasWord.link(&jit);
    return jit.branchTest32(condition, word, TrustedImm32(1));
#else
    // Either branch leads to C++, which asks again.
    UNUSED_PARAM(condition);
    UNUSED_PARAM(cell);
    return jit.jump();
#endif
}

static Jump branchIfKnownToBeLocal(StubAssembler& jit, GPRReg cell)
{
    return jit.branch8(CCallHelpers::Above, Address(cell, JSCell::cellStateOffset()), TrustedImm32(sharedThreshold));
}

JumpList branchIfPublished(StubAssembler& jit, GPRReg cell)
{
    if (!jit.options().publishesCells)
        return { };
    Jump isLocal = branchIfKnownToBeLocal(jit, cell);
    Jump isShared = branchOnSharedBit(jit, CCallHelpers::NonZero, cell);
    isLocal.link(&jit);
    return isShared;
}

JumpList branchUnlessWhite(StubAssembler& jit, GPRReg cell)
{
    const Address state(cell, JSCell::cellStateOffset());
    JumpList isWhite;
    if (jit.options().publishesCells)
        isWhite.append(jit.branch8(CCallHelpers::Equal, state, TrustedImm32(static_cast<int8_t>(CellState::LocalWhite))));
    Jump isOther = jit.branch8(CCallHelpers::NotEqual, state, TrustedImm32(static_cast<int32_t>(CellState::DefinitelyWhite)));
    isWhite.link(&jit);
    return isOther;
}

// For a cell that is not black and has no shared bit. That proves nothing while publication is suspended.
static void noteThatCellIsLocal(StubAssembler& jit, GPRReg cell)
{
    Jump isUnknown = jit.branch32(CCallHelpers::NotEqual, Address(instanceGPR, AOT_INSTANCE_OFFSET(barrierThreshold)), TrustedImm32(sharedThreshold));
    jit.store8(TrustedImm32(static_cast<int8_t>(CellState::LocalGrey)), Address(cell, JSCell::cellStateOffset()));
    isUnknown.link(&jit);
}

// Nothing is marking. A grey cell is within sharedThreshold, and has been remembered.
static void returnIfGrey(StubAssembler& jit, GPRReg owner)
{
    if (!jit.options().publishesCells)
        return;
    const Address state(owner, JSCell::cellStateOffset());
    Jump isBlack = jit.branchTest8(CCallHelpers::Zero, state);
    Jump isShared = branchOnSharedBit(jit, CCallHelpers::NonZero, owner);
    noteThatCellIsLocal(jit, owner);
    isShared.link(&jit);
    jit.returnToCaller();
    isBlack.link(&jit);
}

// Does what Heap::addToRememberedSet() does for a black owner while no collector runs concurrently. Falls through when the segment is full, which the operation handles.
static void returnIfMarkStackTakes(StubAssembler& jit, GPRReg owner, GPRReg scratch)
{
#if CPU(X86_64)
    constexpr GPRReg top = CCallHelpers::s_scratchRegister;
    RELEASE_ASSERT(noOverlap(owner, scratch, top));
    JumpList leftToOperation;
    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(heap.mutatorMarkStack)), scratch);
    leftToOperation.append(jit.branchTestPtr(CCallHelpers::Zero, scratch));
    jit.loadPtr(Address(scratch, MutatorMarkStackLayout::offsetOfTop()), top);
    leftToOperation.append(jit.branch64(CCallHelpers::AboveOrEqual, top, TrustedImm32(MutatorMarkStackLayout::segmentCapacity)));
    jit.addPtr(TrustedImm32(1), Address(scratch, MutatorMarkStackLayout::offsetOfTop()));
    jit.loadPtr(Address(scratch, MutatorMarkStackLayout::offsetOfHeadSegment()), scratch);
#if ASSERT_ENABLED
    jit.addPtr(TrustedImm32(1), Address(scratch, MutatorMarkStackLayout::offsetOfTopInSegment));
#endif
    jit.storePtr(owner, BaseIndex(scratch, top, CCallHelpers::TimesEight, MutatorMarkStackLayout::offsetOfFirstCellInSegment));
    if (jit.options().usesThreads) {
        // Another thread may have remembered it and then tagged it.
        jit.move(TrustedImm32(static_cast<int32_t>(CellState::PossiblyBlack)), scratch);
        jit.move(TrustedImm32(static_cast<int32_t>(CellState::PossiblyGrey)), top);
        jit.atomicStrongCAS8(scratch, top, Address(owner, JSCell::cellStateOffset()));
    } else
        jit.store8(TrustedImm32(static_cast<int32_t>(CellState::PossiblyGrey)), Address(owner, JSCell::cellStateOffset()));
    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(heap.barriersExecuted)), scratch);
    jit.addPtr(TrustedImm32(1), Address(scratch));
    jit.returnToCaller();
    leftToOperation.link(&jit);
#elif CPU(ARM64)
    static_assert(MutatorMarkStackLayout::segmentCapacity < 1 << 12, "The capacity is the immediate of one comparison.");
    const OwnedScratchRegister ownedScratch(jit);
    const GPRReg top = ownedScratch;
    RELEASE_ASSERT(noOverlap(owner, scratch, top));
    JumpList leftToOperation;
    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(heap.mutatorMarkStack)), scratch);
    leftToOperation.append(jit.branchTestPtr(CCallHelpers::Zero, scratch));
    jit.loadPtr(Address(scratch, MutatorMarkStackLayout::offsetOfTop()), top);
    leftToOperation.append(jit.branch64(CCallHelpers::AboveOrEqual, top, TrustedImm32(MutatorMarkStackLayout::segmentCapacity)));
    jit.add64(TrustedImm32(1), top);
    jit.storePtr(top, Address(scratch, MutatorMarkStackLayout::offsetOfTop()));
    jit.loadPtr(Address(scratch, MutatorMarkStackLayout::offsetOfHeadSegment()), scratch);
#if ASSERT_ENABLED
    jit.storePtr(top, Address(scratch, MutatorMarkStackLayout::offsetOfTopInSegment));
#endif
    jit.getEffectiveAddress(BaseIndex(scratch, top, CCallHelpers::TimesEight), scratch);
    jit.storePtr(owner, Address(scratch, MutatorMarkStackLayout::offsetOfFirstCellInSegment - static_cast<ptrdiff_t>(sizeof(JSCell*))));
    jit.store8(TrustedImm32(static_cast<int32_t>(CellState::PossiblyGrey)), Address(owner, JSCell::cellStateOffset()));
    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(heap.barriersExecuted)), scratch);
    jit.addPtr(TrustedImm32(1), Address(scratch));
    jit.returnToCaller();
    leftToOperation.link(&jit);
#else
    UNUSED_PARAM(jit);
    UNUSED_PARAM(owner);
    UNUSED_PARAM(scratch);
#endif
}

static void returnUnlessOperationRemembers(StubAssembler& jit, GPRReg owner, GPRReg scratch)
{
    // An operation that fills a new array can have copied elements into it, and a frame that holds that can be shared.
    JumpList isPublishedArray;
    if (jit.options().publishesCells) {
        Jump isNoArray = jit.branchIfNotType(owner, ArrayType);
        isPublishedArray = branchIfPublished(jit, owner);
        isNoArray.link(&jit);
    }
    Jump isNotFenced = jit.branchTest8(CCallHelpers::Zero, Address(instanceGPR, AOT_INSTANCE_OFFSET(mutatorShouldBeFenced)));
    jit.memoryFence();
    Jump isBlack = jit.barrierBranchWithoutFence(owner, true);
    jit.returnToCaller();

    isNotFenced.link(&jit);
    returnIfGrey(jit, owner);
    returnIfMarkStackTakes(jit, owner, scratch);
    isBlack.link(&jit);
    isPublishedArray.link(&jit);
}

static void rememberOwnerAndReturn(StubAssembler& jit, GPRReg owner)
{
    if (jit.key().family() == StubFamily::ReflectSet) {
        jit.callOperationAndReturn(Entry::operationAOTBarrierSlow, { .returns = Returns::Void, .saves = Saves::CallerSavedRegisters, .checksException = false, .secondArgumentIn = owner }, [&] {
            jit.move(TrustedImm32(1), jit.result());
        });
        return;
    }
    jit.callOperationAndReturn(Entry::operationAOTBarrierSlow, { .returns = Returns::Void, .saves = Saves::CallerSavedRegisters, .checksException = false, .secondArgumentIn = owner });
}

StubSignature signatureOfWriteBarrier(StubKey)
{
    return StubSignature::withoutResult({ gprOf(firstStubOperandRegister) });
}

void generateWriteBarrier(StubAssembler& jit)
{
    const GPRReg owner = jit.operand(0);
    const GPRReg state = jit.allocateScratch(StubRegister::T9);

    Jump isWithinThreshold = branchIfBarrierIsNeeded(jit, owner, state);
    jit.returnToCaller();

    isWithinThreshold.link(&jit);
    returnUnlessOperationRemembers(jit, owner, state);
    rememberOwnerAndReturn(jit, owner);
}

void returnAfterAddingExtraProperty(StubAssembler& jit, GPRReg object, std::optional<GPRReg> extraProperties, GPRReg scratch)
{
    static_assert(!static_cast<unsigned>(CellState::PossiblyBlack));
    RELEASE_ASSERT(signatureOfWriteBarrier(writeBarrier()).operands[0] == Reg(object));
    jit.load8(Address(object, JSCell::cellStateOffset()), scratch);
    Jump isWithinThreshold = jit.branch32(CCallHelpers::BelowOrEqual, scratch, Address(instanceGPR, AOT_INSTANCE_OFFSET(barrierThreshold)));
    jit.returnToCaller();

    isWithinThreshold.link(&jit);
    if (extraProperties) {
        Jump isNotFenced = jit.branchTest8(CCallHelpers::Zero, Address(instanceGPR, AOT_INSTANCE_OFFSET(mutatorShouldBeFenced)));
        jit.memoryFence();
        JumpList isBlack;
        isBlack.append(jit.branchTest8(CCallHelpers::Zero, Address(*extraProperties, JSCell::cellStateOffset())));
        isBlack.append(jit.branchTest8(CCallHelpers::Zero, Address(object, JSCell::cellStateOffset())));
        jit.returnToCaller();

        isBlack.link(&jit);
        jit.callOperationAndReturn(Entry::operationAOTRememberObjects,
            { .returns = Returns::Void, .saves = Saves::CallerSavedRegisters, .checksException = false, .secondArgumentIn = *extraProperties, .thirdArgumentIn = object });
        isNotFenced.link(&jit);
    }
    jit.jumpToStub(writeBarrier());
}

StubSignature signatureOfPublish(StubKey)
{
    return StubSignature::withoutResult({ gprOf(StubRegister::T9), gprOf(StubRegister::T11) });
}

// The owner is any value, or empty for a root that all threads use. A SavedFrame is passed as both once it has been stored into,
// which is in time because no other thread reads a frame that is running.
void generatePublish(StubAssembler& jit)
{
    const GPRReg owner = jit.operand(0);
    const GPRReg value = jit.operand(1);
    const Address state(owner, JSCell::cellStateOffset());
    JumpList done;
    JumpList ownerIsShared;
    done.append(jit.branchIfNotCell(value));
    ownerIsShared.append(jit.branchTest64(CCallHelpers::Zero, owner));
    done.append(jit.branchIfNotCell(owner));
    done.append(branchIfKnownToBeLocal(jit, owner));
    ownerIsShared.append(branchOnSharedBit(jit, CCallHelpers::NonZero, owner));
    done.append(jit.branchTest8(CCallHelpers::Zero, state));
    noteThatCellIsLocal(jit, owner);
    jit.returnToCaller();

    ownerIsShared.link(&jit);
    done.append(jit.branchTest64(CCallHelpers::Zero, value));
    JumpList valueIsLocal = branchIfKnownToBeLocal(jit, value);
    valueIsLocal.append(jit.branch64(CCallHelpers::Equal, owner, value));
    valueIsLocal.append(branchOnSharedBit(jit, CCallHelpers::Zero, value));
    done.link(&jit);
    jit.returnToCaller();

    valueIsLocal.link(&jit);
    jit.callOperationAndReturn(Entry::operationAOTPublish,
        { .returns = Returns::Void, .saves = Saves::CallerSavedRegisters, .checksException = false, .secondArgumentIn = owner, .thirdArgumentIn = value });
}

StubSignature signatureOfRememberElement(StubKey)
{
    return StubSignature::withoutResult({ gprOf(StubRegister::T9), gprOf(StubRegister::T11) });
}

void generateRememberElement(StubAssembler& jit)
{
    static_assert(!static_cast<unsigned>(CellState::PossiblyBlack));
    const GPRReg array = jit.operand(0);
    const GPRReg value = jit.operand(1);
    const GPRReg scratch = jit.allocateScratch(StubRegister::T12);
    const GPRReg log = jit.allocateScratch(StubRegister::T13);
    JumpList slowPath;
    JumpList done;

    // This finds a local value only if the test in front of the store is missing, which the verifier then reports.
    if (JumpList isPublished = branchIfPublished(jit, array); !isPublished.empty()) {
        JumpList needsNothing = jit.jump();
        isPublished.link(&jit);
        needsNothing.append(jit.branchIfNotCell(value));
        needsNothing.append(jit.branchTest64(CCallHelpers::Zero, value));
        slowPath.append(branchOnSharedBit(jit, CCallHelpers::Zero, value));
        needsNothing.link(&jit);
    }

    Jump isFenced = jit.branchTest8(CCallHelpers::NonZero, Address(instanceGPR, AOT_INSTANCE_OFFSET(mutatorShouldBeFenced)));
    returnIfGrey(jit, array);
    jit.loadPtr(Address(array, JSObject::butterflyOffset()), scratch);
    Jump isTooShortForLog = jit.branch32(CCallHelpers::Below, Address(scratch, Butterfly::offsetOfVectorLength()), TrustedImm32(StoredCellLog::minVectorLengthOfOwner));
    done.append(jit.branchIfNotCell(value));
    done.append(jit.branchTest8(CCallHelpers::Zero, Address(value, JSCell::cellStateOffset())));
    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(heap.storedCellLog)), log);
    jit.loadPtr(Address(log, StoredCellLog::offsetOfCursor()), scratch);
    slowPath.append(jit.branchPtr(CCallHelpers::Equal, scratch, Address(log, StoredCellLog::offsetOfEnd())));
    jit.storePtr(value, Address(scratch));
    jit.addPtr(TrustedImm32(sizeof(JSCell*)), scratch);
    jit.storePtr(scratch, Address(log, StoredCellLog::offsetOfCursor()));
    done.link(&jit);
    jit.returnToCaller();

    isFenced.link(&jit);
    jit.memoryFence();
    slowPath.append(jit.barrierBranchWithoutFence(array, true));
    jit.returnToCaller();

    isTooShortForLog.link(&jit);
    returnIfMarkStackTakes(jit, array, scratch);

    slowPath.link(&jit);
    jit.callOperationAndReturn(Entry::operationAOTRememberElement,
        { .returns = Returns::Void, .saves = Saves::CallerSavedRegisters, .checksException = false, .secondArgumentIn = array, .thirdArgumentIn = value });
}

Label returnAfterStoring(StubAssembler& jit, GPRReg owner, GPRReg value)
{
    const GPRReg state = jit.reuseScratch(StubRegister::T11);
    RELEASE_ASSERT(noOverlap(owner, value, state));

    Jump isNotCell = jit.branchIfNotCell(value);
    Label storedCell = jit.label();
    Jump isWithinThreshold = branchIfBarrierIsNeeded(jit, owner, state);
    isNotCell.link(&jit);
    jit.returnToCaller();

    isWithinThreshold.link(&jit);
    returnUnlessOperationRemembers(jit, owner, state);
    if (descriptorOf(jit.key().family()).clobbers == StubClobbers::ClobbersLikeCall && jit.key().family() != StubFamily::ReflectSet) {
        jit.move(owner, operationArgumentGPR(1));
        jit.tailCallOperation(Entry::operationAOTBarrierSlow, OperationCall::FirstArgument::Instance);
    } else
        rememberOwnerAndReturn(jit, owner);
    return storedCell;
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
