/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTStubsSharedArrays.h"

#if ENABLE(AOT)

#include "AOTInstance.h"
#include "AOTRuntimeTable.h"
#include "AOTStubHelpers.h"
#include "AOTStubRegisters.h"
#include "AOTStubsCallLists.h"
#include "AOTStubsCollections.h"
#include "Butterfly.h"
#include "CellLockAssembler.h"
#include "IndexingType.h"
#include "JSArrayBufferView.h"
#include "JSObject.h"
#include "VM.h"

namespace JSC { namespace AOT {

namespace SharedArrayStubs {

using Address = CCallHelpers::Address;
using BaseIndex = CCallHelpers::BaseIndex;
using Jump = CCallHelpers::Jump;
using JumpList = CCallHelpers::JumpList;
using TrustedImm32 = CCallHelpers::TrustedImm32;

// The header word is the indexing byte, the type, the inline flags and the cell state. A change of the last only costs a slow path.
static constexpr int32_t elementsMayMoveBit = TypeInfoPerCellBit << 16;
static_assert(JSCell::typeInfoFlagsOffset() == JSCell::indexingTypeAndMiscOffset() + 2);
static_assert(UndecidedShape + 2 == Int32Shape && Int32Shape + 2 == DoubleShape && DoubleShape + 2 == ContiguousShape);

static constexpr OperationCall slowPathReturning(OperationCall::Returns returns) { return { .returns = returns, .saves = OperationCall::Saves::CallerSavedRegisters }; }
static constexpr OperationCall slowPathThatOnlyReads { .saves = OperationCall::Saves::CallerSavedRegisters, .checksException = false };

static Jump branchIfHeaderChanged(StubAssembler& jit, GPRReg cell, GPRReg header)
{
    CellLockAssembler::acquireFence(jit);
    return jit.branch32(CCallHelpers::NotEqual, header, Address(cell, JSCell::indexingTypeAndMiscOffset()));
}

static Jump branchIfShapeIsNotIn(StubAssembler& jit, GPRReg bits, IndexingType mask, IndexingType firstShape, GPRReg scratch)
{
    jit.and32(TrustedImm32(mask), bits, scratch);
    jit.sub32(TrustedImm32(firstShape), scratch);
    return jit.branch32(CCallHelpers::Above, scratch, TrustedImm32(ContiguousShape - firstShape));
}

// Whatever is read from the butterfly counts only if the header is unchanged afterwards.
static void loadButterflyWithoutLock(StubAssembler& jit, GPRReg cell, IndexingType firstShape, GPRReg header, GPRReg butterfly, JumpList& failed)
{
    jit.load32(Address(cell, JSCell::indexingTypeAndMiscOffset()), header);
    failed.append(jit.branchTest32(CCallHelpers::NonZero, header, TrustedImm32(ThreadLocks::heldBit | elementsMayMoveBit)));
    failed.append(branchIfShapeIsNotIn(jit, header, IndexingShapeMask, firstShape, butterfly));
    CellLockAssembler::acquireFence(jit);
    jit.loadPtr(Address(cell, JSObject::butterflyOffset()), butterfly);
    failed.append(branchIfHeaderChanged(jit, cell, header));
}

static Jump branchIfHasNoVector(StubAssembler& jit, GPRReg cell)
{
    return jit.branchTest8(CCallHelpers::Zero, Address(cell, JSCell::indexingTypeAndMiscOffset()), TrustedImm32(IndexingShapeMask));
}

// The word is in the register of the result.
static void returnElementUnlessHole(StubAssembler& jit, GPRReg header, GPRReg scratch, JumpList& isHole)
{
    const GPRReg result = jit.result();
    const FPRReg number = FPRInfo::fpRegT0;

    jit.and32(TrustedImm32(IndexingShapeMask), header, scratch);
    Jump holdsNumbers = jit.branch32(CCallHelpers::NotEqual, scratch, TrustedImm32(ContiguousShape));
    isHole.append(jit.branchTest64(CCallHelpers::Zero, result));
    jit.returnToCaller();

    holdsNumbers.link(&jit);
    Jump holdsDoubles = jit.branch32(CCallHelpers::Equal, scratch, TrustedImm32(DoubleShape));
    isHole.append(jit.branchIfNotInt32(result));
    jit.returnToCaller();

    holdsDoubles.link(&jit);
    jit.move64ToDouble(result, number);
    PureDouble element = PureDouble::branchIfNaN(jit, number, isHole);
    JumpList isNotInt32;
    branchIfNotExactInt32(jit, number, result, isNotInt32, FPRInfo::fpRegT1);
    boxExactInt32(jit, result, result);
    jit.returnToCaller();
    isNotInt32.link(&jit);
    boxDouble(jit, element, result);
    jit.returnToCaller();
}

struct FailedRead {
    Jump isNoCell;
    Jump keyIsNoInt32;
    Jump hasNoVector;
    JumpList isUnknown;
    // With the header as it was then.
    JumpList isAbsent;
    GPRReg header;
};

static FailedRead returnElement(StubAssembler& jit)
{
    const GPRReg base = jit.operand(0);
    const GPRReg key = jit.operand(1);
    const GPRReg result = jit.result();
    const GPRReg header = jit.allocateScratch(StubRegister::T9);
    const GPRReg butterfly = jit.allocateScratch(StubRegister::T10);
    jit.allocateScratch(FPRInfo::fpRegT0);
    jit.allocateScratch(FPRInfo::fpRegT1);
    auto loadElement = [&] {
        jit.zeroExtend32ToWord(key, result);
        jit.load64(BaseIndex(butterfly, result, CCallHelpers::TimesEight), result);
    };

    FailedRead failed;
    failed.header = header;
    failed.isNoCell = jit.branchIfNotCell(base);
    failed.keyIsNoInt32 = jit.branchIfNotInt32(key);

    JumpList needsLock;
    loadButterflyWithoutLock(jit, base, Int32Shape, header, butterfly, needsLock);
    jit.load32(Address(butterfly, Butterfly::offsetOfPublicLength()), result);
    // The first shift() can put an element where the length was.
    needsLock.append(branchIfHeaderChanged(jit, base, header));
    failed.isAbsent.append(jit.branch32(CCallHelpers::AboveOrEqual, key, result));
    loadElement();
    needsLock.append(branchIfHeaderChanged(jit, base, header));
    CellLockAssembler::acquireFence(jit);
    // A hole may have been there only while another thread had the lock.
    returnElementUnlessHole(jit, header, butterfly, needsLock);

    needsLock.link(&jit);
    failed.hasNoVector = branchIfHasNoVector(jit, base);
    emitLockForReading(jit, base, result, butterfly, failed.isUnknown);
    jit.load32(Address(base, JSCell::indexingTypeAndMiscOffset()), header);
    Jump hasOtherShape = branchIfShapeIsNotIn(jit, header, IndexingShapeMask, UndecidedShape, butterfly);
    Jump isUndecided = jit.branchTest32(CCallHelpers::Zero, butterfly);
    jit.loadPtr(Address(base, JSObject::butterflyOffset()), butterfly);
    Jump isOutside = jit.branch32(CCallHelpers::AboveOrEqual, key, Address(butterfly, Butterfly::offsetOfPublicLength()));
    loadElement();
    emitUnlockAfterReading(jit, base, butterfly);
    returnElementUnlessHole(jit, header, butterfly, failed.isAbsent);

    isUndecided.link(&jit);
    isOutside.link(&jit);
    emitUnlockAfterReading(jit, base, butterfly);
    failed.isAbsent.append(jit.jump());

    hasOtherShape.link(&jit);
    emitUnlockAfterReading(jit, base, butterfly);
    failed.isUnknown.append(jit.jump());
    return failed;
}

static bool takesViews(StubAssembler& jit)
{
    return static_cast<SharedBase>(jit.key().form() & 1) == SharedBase::AnyValue;
}

static void returnImmediate(StubAssembler& jit, JSValue value)
{
    jit.move(CCallHelpers::TrustedImm64(JSValue::encode(value)), jit.result());
    jit.returnToCaller();
}

static void generateGet(StubAssembler& jit)
{
    FailedRead failed = returnElement(jit);
    JumpList& slowPath = failed.isUnknown;
    slowPath.append(failed.isNoCell);
    slowPath.append(failed.keyIsNoInt32);

    static_assert(pristineFlagOfCellCoversElements(ArrayType) && pristineFlagOfCellCoversElements(DerivedArrayType));
    constexpr int32_t pristineArray = IsArray | IsPristine << 16;
    failed.isAbsent.link(&jit);
    jit.and32(TrustedImm32(pristineArray), failed.header);
    slowPath.append(jit.branch32(CCallHelpers::NotEqual, failed.header, TrustedImm32(pristineArray)));
    slowPath.append(jit.branchTest32(CCallHelpers::Signed, jit.operand(1)));
    returnImmediate(jit, jsUndefined());

    failed.hasNoVector.link(&jit);
    if (takesViews(jit))
        emitReturnElementOfViewOrString(jit, slowPath);
    slowPath.link(&jit);
    jit.callOperationAndReturn(Entry::operationAOTGetByVal, slowPathReturning(OperationCall::Returns::Value));
}

static void generateFind(StubAssembler& jit)
{
    FailedRead failed = returnElement(jit);
    failed.keyIsNoInt32.link(&jit);
    failed.isAbsent.append(branchIfHasNoVector(jit, jit.operand(0)));
    failed.isUnknown.link(&jit);
    jit.callOperationAndReturn(Entry::operationAOTFindSharedElement, slowPathThatOnlyReads);

    failed.hasNoVector.link(&jit);
    failed.isNoCell.link(&jit);
    failed.isAbsent.link(&jit);
    returnImmediate(jit, JSValue());
}

struct StoreRegisters {
    explicit StoreRegisters(StubAssembler& jit, GPRReg bits)
        : bits(bits)
        , scratch(jit.allocateScratch(StubRegister::T9))
        , butterfly(jit.allocateScratch(StubRegister::T10))
        , index(jit.allocateScratch(StubRegister::T11))
        , number(jit.allocateScratch(FPRInfo::fpRegT0))
    {
    }

    GPRReg bits;
    GPRReg scratch;
    GPRReg butterfly;
    GPRReg index;
    FPRReg number;
};

// Under the lock. Leaves in the scratch register what storeElement() needs.
static void loadWritableButterfly(StubAssembler& jit, GPRReg cell, const StoreRegisters& registers, JumpList& failed)
{
    failed.append(branchIfShapeIsNotIn(jit, registers.bits, IndexingShapeAndWritabilityMask, Int32Shape, registers.scratch));
    jit.loadPtr(Address(cell, JSObject::butterflyOffset()), registers.butterfly);
}

static void storeElement(StubAssembler& jit, GPRReg value, const StoreRegisters& registers, JumpList& failed)
{
    BaseIndex place(registers.butterfly, registers.index, CCallHelpers::TimesEight);
    Jump holdsValues = jit.branch32(CCallHelpers::Equal, registers.scratch, TrustedImm32(ContiguousShape - Int32Shape));
    Jump holdsIntegers = jit.branchTest32(CCallHelpers::Zero, registers.scratch);

    failed.append(jit.branchIfNotNumber(value));
    Jump isInt32 = jit.branchIfInt32(value);
    unboxDouble(jit, value, registers.scratch, registers.number);
    failed.append(jit.branchIfNaN(registers.number));
    Jump isDouble = jit.jump();
    isInt32.link(&jit);
    jit.convertInt32ToDouble(value, registers.number);
    isDouble.link(&jit);
    jit.storeDouble(registers.number, place);
    Jump isStored = jit.jump();

    holdsIntegers.link(&jit);
    failed.append(jit.branchIfNotInt32(value));
    holdsValues.link(&jit);
    jit.store64(value, place);
    isStored.link(&jit);
}

// At the index, which is the length. Leaves the new length there.
static void appendElement(StubAssembler& jit, GPRReg value, const StoreRegisters& registers, JumpList& failed)
{
    failed.append(jit.branch32(CCallHelpers::AboveOrEqual, registers.index, Address(registers.butterfly, Butterfly::offsetOfVectorLength())));
    storeElement(jit, value, registers, failed);
    jit.add32(TrustedImm32(1), registers.index);
    jit.storeFence();
    jit.store32(registers.index, Address(registers.butterfly, Butterfly::offsetOfPublicLength()));
}

static void loadSlotOfThread(StubAssembler& jit, GPRReg slot)
{
    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(vm)), slot);
    jit.loadPtr(Address(slot, VM::offsetOfSlotOfMachineCode()), slot);
}

static void generatePut(StubAssembler& jit)
{
    const GPRReg base = jit.operand(0);
    const GPRReg key = jit.operand(1);
    const GPRReg value = jit.operand(2);
    const bool onlyTries = jit.key() == tryPutSharedElement();
    const StoreRegisters registers(jit, onlyTries ? jit.result() : jit.allocateScratch(StubRegister::R0));
    const Address length(registers.butterfly, Butterfly::offsetOfPublicLength());

    JumpList slowPath;
    slowPath.append(jit.branchIfNotCell(base));
    slowPath.append(jit.branchIfNotInt32(key));
    Jump hasNoVector = branchIfHasNoVector(jit, base);
    jit.zeroExtend32ToWord(key, registers.index);

    JumpList isInUse = CellLockAssembler::tryLock(jit, base, registers.bits, registers.scratch);
    JumpList failedWithLock;
    loadWritableButterfly(jit, base, registers, failedWithLock);
    Jump isOutside = jit.branch32(CCallHelpers::AboveOrEqual, registers.index, length);
    storeElement(jit, value, registers, failedWithLock);
    CCallHelpers::Label unlock = jit.label();
    CellLockAssembler::unlock(jit, base, registers.bits, registers.scratch);
    CCallHelpers::Label barrier = jit.label();
    if (onlyTries)
        jit.move(TrustedImm32(1), jit.result());
    emitElementBarrierAndReturn(jit, base, value);

    isOutside.link(&jit);
    failedWithLock.append(jit.branch32(CCallHelpers::NotEqual, registers.index, length));
    appendElement(jit, value, registers, failedWithLock);
    jit.jump().linkTo(unlock, &jit);

    failedWithLock.link(&jit);
    CellLockAssembler::unlock(jit, base, registers.bits, registers.scratch);
    slowPath.append(jit.jump());

    // Threads that only overwrite elements share the lock, and so do not write to the header.
    isInUse.link(&jit);
    JumpList failedWithSharedLock;
    loadSlotOfThread(jit, registers.scratch);
    failedWithSharedLock.append(CellLockAssembler::tryLockShared(jit, base, registers.scratch, registers.bits));
    loadWritableButterfly(jit, base, registers, failedWithSharedLock);
    failedWithSharedLock.append(jit.branch32(CCallHelpers::AboveOrEqual, registers.index, length));
    storeElement(jit, value, registers, failedWithSharedLock);
    loadSlotOfThread(jit, registers.scratch);
    CellLockAssembler::unlockShared(jit, registers.scratch);
    jit.jump().linkTo(barrier, &jit);

    failedWithSharedLock.link(&jit);
    loadSlotOfThread(jit, registers.scratch);
    CellLockAssembler::unlockShared(jit, registers.scratch);

    hasNoVector.link(&jit);
    if (onlyTries) {
        slowPath.link(&jit);
        jit.move(TrustedImm32(0), jit.result());
        jit.returnToCaller();
        return;
    }
    if (takesViews(jit))
        emitStoreElementOfViewAndReturn(jit, value, registers.butterfly, slowPath);
    slowPath.link(&jit);
    jit.move(TrustedImm32(jit.key().form() < putSharedElement(false).form()), jit.reuseScratch(StubRegister::A4));
    jit.callOperationAndReturn(Entry::operationAOTPutByVal, slowPathReturning(OperationCall::Returns::Void));
}

static void generatePush(StubAssembler& jit)
{
    const GPRReg array = jit.operand(0);
    const GPRReg value = jit.operand(1);
    const StoreRegisters registers(jit, jit.result());

    JumpList slowPath = CellLockAssembler::tryLock(jit, array, registers.bits, registers.scratch);
    JumpList failedWithLock;
    loadWritableButterfly(jit, array, registers, failedWithLock);
    jit.load32(Address(registers.butterfly, Butterfly::offsetOfPublicLength()), registers.index);
    appendElement(jit, value, registers, failedWithLock);
    CellLockAssembler::unlock(jit, array, registers.bits, registers.scratch);
    boxInt32(jit, registers.index, jit.result());
    emitElementBarrierAndReturn(jit, array, value);

    failedWithLock.link(&jit);
    CellLockAssembler::unlock(jit, array, registers.bits, registers.scratch);
    slowPath.link(&jit);
    jit.callOperationAndReturn(Entry::operationAOTArrayPush, slowPathReturning(OperationCall::Returns::Value));
}

static void generatePop(StubAssembler& jit)
{
    const GPRReg array = jit.operand(0);
    const StoreRegisters registers(jit, jit.result());
    const GPRReg element = jit.allocateScratch(StubRegister::A2);
    jit.allocateScratch(FPRInfo::fpRegT1);
    const Address length(registers.butterfly, Butterfly::offsetOfPublicLength());
    const BaseIndex place(registers.butterfly, registers.index, CCallHelpers::TimesEight);

    JumpList failed = CellLockAssembler::tryLock(jit, array, registers.bits, registers.scratch);
    JumpList failedWithLock;
    loadWritableButterfly(jit, array, registers, failedWithLock);
    jit.load32(length, registers.index);
    Jump isEmpty = jit.branchTest32(CCallHelpers::Zero, registers.index);
    jit.sub32(TrustedImm32(1), registers.index);
    jit.load64(place, element);

    Jump holdsDoubles = jit.branch32(CCallHelpers::Equal, registers.scratch, TrustedImm32(DoubleShape - Int32Shape));
    failedWithLock.append(jit.branchTest64(CCallHelpers::Zero, element));
    jit.move(TrustedImm32(0), registers.scratch);
    Jump hasHole = jit.jump();
    holdsDoubles.link(&jit);
    jit.move64ToDouble(element, registers.number);
    failedWithLock.append(jit.branchIfNaN(registers.number));
    jit.move(CCallHelpers::TrustedImm64(std::bit_cast<int64_t>(PNaN)), registers.scratch);
    hasHole.link(&jit);
    jit.store64(registers.scratch, place);
    jit.store32(registers.index, length);
    CellLockAssembler::unlock(jit, array, registers.bits, registers.scratch);
    jit.move(registers.bits, registers.index);
    jit.move(element, jit.result());
    returnElementUnlessHole(jit, registers.index, registers.scratch, failed);

    isEmpty.link(&jit);
    CellLockAssembler::unlock(jit, array, registers.bits, registers.scratch);
    returnImmediate(jit, jsUndefined());

    failedWithLock.link(&jit);
    CellLockAssembler::unlock(jit, array, registers.bits, registers.scratch);
    failed.link(&jit);
    returnImmediate(jit, JSValue());
}

// Leaves it in the register of the result.
static void loadLength(StubAssembler& jit, GPRReg array, const ScopedLambda<void()>& returnLength, JumpList& failed)
{
    const GPRReg header = jit.allocateScratch(StubRegister::T9);
    const GPRReg length = jit.result();

    JumpList needsLock;
    loadButterflyWithoutLock(jit, array, UndecidedShape, header, length, needsLock);
    jit.load32(Address(length, Butterfly::offsetOfPublicLength()), length);
    needsLock.append(branchIfHeaderChanged(jit, array, header));
    returnLength();

    needsLock.link(&jit);
    failed.append(branchIfHasNoVector(jit, array));
    emitLockForReading(jit, array, length, header, failed);
    jit.loadPtr(Address(array, JSObject::butterflyOffset()), length);
    jit.load32(Address(length, Butterfly::offsetOfPublicLength()), length);
    emitUnlockAfterReading(jit, array, header);
    failed.append(jit.branchTest32(CCallHelpers::Signed, length));
    returnLength();
}

static void generateLength(StubAssembler& jit)
{
    JumpList slowPath;
    loadLength(jit, jit.operand(0), [&] { jit.returnToCaller(); }, slowPath);
    slowPath.link(&jit);
    jit.callOperationAndReturn(Entry::operationAOTLengthOfSharedArray, slowPathThatOnlyReads);
}

static void generateFindLength(StubAssembler& jit)
{
    const GPRReg base = jit.operand(0);
    const GPRReg length = jit.result();
    auto returnLength = [&] {
        boxInt32(jit, length, length);
        jit.returnToCaller();
    };

    JumpList failed;
    failed.append(jit.branchIfNotCell(base));
    Jump isNoArray = jit.branchIfNotType(base, JSTypeRange { ArrayType, DerivedArrayType });
    loadLength(jit, base, returnLength, failed);

    isNoArray.link(&jit);
    Jump isNoString = jit.branchIfNotString(base);
    jit.loadPtr(Address(base, JSString::offsetOfValue()), length);
    Jump isRope = jit.branchIfRopeStringImpl(length);
    jit.load32(Address(length, StringImpl::lengthMemoryOffset()), length);
    returnLength();
    isRope.link(&jit);
    jit.load32(Address(base, JSRopeString::offsetOfLength()), length);
    returnLength();

    isNoString.link(&jit);
    failed.append(jit.branchIfNotType(base, JSTypeRange { static_cast<JSType>(FirstTypedArrayType), static_cast<JSType>(LastTypedArrayTypeExcludingDataView) }));
    Jump isPristine = jit.branchTest8(CCallHelpers::NonZero, Address(base, JSCell::typeInfoFlagsOffset()), TrustedImm32(IsPristine));
    jit.load32(Address(base, JSCell::structureIDOffset()), length);
    failed.append(jit.branch32(CCallHelpers::NotEqual, length, Address(instanceGPR, Instance::offsetOfReceiverStructureID(Receiver::Buffer))));
    isPristine.link(&jit);
    failed.append(jit.branchTest8(CCallHelpers::NonZero, Address(instanceGPR, AOT_INSTANCE_OFFSET(builtins.someClassOfViewsWasWrittenAbove))));
    failed.append(jit.branchTest8(CCallHelpers::NonZero, Address(base, JSArrayBufferView::offsetOfMode()), TrustedImm32(isResizableOrGrowableSharedMode)));
    jit.loadPtr(Address(base, JSArrayBufferView::offsetOfLength()), length);
    failed.append(jit.branch64(CCallHelpers::Above, length, TrustedImm32(INT32_MAX)));
    returnLength();

    failed.link(&jit);
    returnImmediate(jit, JSValue());
}

} // namespace SharedArrayStubs

void emitLockForReading(StubAssembler& jit, GPRReg cell, GPRReg bits, GPRReg scratch, CCallHelpers::JumpList& isHeld)
{
    CCallHelpers::JumpList hasLock;
    CCallHelpers::JumpList isInUse = CellLockAssembler::tryLock(jit, cell, bits, scratch);
    hasLock.append(jit.jump());

    isInUse.link(&jit);
    SharedArrayStubs::loadSlotOfThread(jit, scratch);
    CCallHelpers::Jump isNotShared = CellLockAssembler::tryLockShared(jit, cell, scratch, bits);
    hasLock.append(jit.jump());

    isNotShared.link(&jit);
    CellLockAssembler::unlockShared(jit, scratch);
    isHeld.append(jit.jump());
    hasLock.link(&jit);
}

void emitUnlockAfterReading(StubAssembler& jit, GPRReg cell, GPRReg scratch)
{
    SharedArrayStubs::loadSlotOfThread(jit, scratch);
    CCallHelpers::Jump holdsBit = jit.branchTestPtr(CCallHelpers::Zero, CCallHelpers::Address(scratch));
    CellLockAssembler::unlockShared(jit, scratch);
    CCallHelpers::Jump isUnlocked = jit.jump();
    holdsBit.link(&jit);
    CellLockAssembler::unlockWithoutBits(jit, cell, scratch);
    isUnlocked.link(&jit);
}

StubSignature signatureOfGetSharedElement(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1), gprOf(StubRegister::A2) }); }
StubSignature signatureOfFindSharedElement(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1), gprOf(StubRegister::A2) }); }
StubSignature signatureOfPutSharedElement(StubKey) { return StubSignature::withoutResult({ gprOf(StubRegister::A1), gprOf(StubRegister::A2), gprOf(StubRegister::A3) }); }
StubSignature signatureOfPushToSharedArray(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1), gprOf(StubRegister::A2) }); }
StubSignature signatureOfPopFromSharedArray(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1) }); }
StubSignature signatureOfTryPutSharedElement(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1), gprOf(StubRegister::A2), gprOf(StubRegister::A3) }); }
StubSignature signatureOfGetSharedArrayLength(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1) }); }
StubSignature signatureOfFindSharedLength(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1) }); }

void generateGetSharedElement(StubAssembler& jit) { SharedArrayStubs::generateGet(jit); }
void generateFindSharedElement(StubAssembler& jit) { SharedArrayStubs::generateFind(jit); }
void generateFindSharedLength(StubAssembler& jit) { SharedArrayStubs::generateFindLength(jit); }
void generatePutSharedElement(StubAssembler& jit) { SharedArrayStubs::generatePut(jit); }
void generatePushToSharedArray(StubAssembler& jit) { SharedArrayStubs::generatePush(jit); }
void generatePopFromSharedArray(StubAssembler& jit) { SharedArrayStubs::generatePop(jit); }
void generateTryPutSharedElement(StubAssembler& jit) { SharedArrayStubs::generatePut(jit); }
void generateGetSharedArrayLength(StubAssembler& jit) { SharedArrayStubs::generateLength(jit); }

bool needsUnsharedOperand(StubKey key, const StubOptions& options)
{
    using enum StubFamily;
    static constexpr std::array ofObjects {
        GetByVal, GetByValKeepingRegisters, GetByValAtKnownIndex, GetByValExpecting, PutByVal, PutByValAtKnownIndex, PutByValExpecting,
        StoreElementOfCompiledObject, GetSuperByVal, InByValCached, DeleteByValCached, DefineByValCached,
        GetById, GetByIdKeepingRegisters, GetByIdHashed, ReadOwnSlot, ReadOwnSlotKeepingRegisters, ReadSlot, InById, GetByIdAtSite, ReadAtSite, ReadAtSiteRunningNoCode, FindsNameAtSite,
        FindsNoExtraPropertyAtSite, GetterAtSite, SetterAtSite, GetterByAccessTable, TryGetSuperById, GetByValCached, GetByValRunningNoCode, GetByValOfKeyOfPair, FindReplaceableValue,
        PutById, PutByIdHashed, PutByIdOnce, PutByIdAtSite, PutKnownField, PutByValCached, StoreSlot, PutSlotOrAdd, DidCreateField, DeleteByIdCached, ReflectSet,
        CopyObjectFrontEnd, AssignToNewObjectFrontEnd, CopyAllDataProperties,
    };
    static constexpr std::array ofArrays {
        NewArrayOfList, ArraySlice, ArrayPush, ArrayPushOfKnownKind, AppendElements, ListOfIterable, AppendIterable, DestructureIterable,
        ArrayPutAtIndex, StoreWideningIntegers, ArrayPutAtNumber, ReserveArrayCapacity, SetArrayLength, ArrayGetAtIndex, ArrayGetAtNumber,
        ArrayIndexOfString, ArrayIndexOfValue, NewTypedArrayOfArray, ShiftFewElements, ShiftArrayStart, CallWithArray, CallWithWordsAndArray,
        ConstructWithArray, GetLengthAtSite, GetLengthRunningNoCode, LengthIs, ReadLengthAtSite, SearchArray, FilterArray, MapArrayToTest, FoldArray,
        MapArrayToField, MapArrayToNumber, CallCompiledMethodOfArray, CallCompiledMethodOfArrayLending,
    };
    static constexpr std::array ofCollections {
        AppendMembers, AppendValuesOfMap, MapGet, FindKeyInMap, FindCharactersInMap, MapHas, MapSet, SetAdd, MapDelete, SetDelete, WeakMapSet,
        WeakSetAdd, WeakMapGet, WeakMapHas, WeakSetHas, MapNextFrontEnd, SetNextFrontEnd, NextSetElement, GetSizeOfTable, ReadSizeOfTableAtSite,
    };
    static constexpr std::array ofBoxedCalls { CallMethodOfBuiltinClass, TryCallMethodOfBuiltinClass, CallMethodOfBuiltinClassByValue, CallMethodThatMayBeUnread };
    StubFamily family = key.family();
    if (std::ranges::contains(ofBoxedCalls, family) && receiverMayBeShared(static_cast<BoxedCallForm>(key.form()), options))
        return true;
    if ((family == CallWithArray || family == ConstructWithArray) && (key.form() & formBitOfSharedList))
        return false;
    bool iteratesCollection = family == NewIterator && key != newIterator(IteratedClass::Array);
    return (options.sharesObjects && std::ranges::contains(ofObjects, family))
        || (options.sharesArrays && std::ranges::contains(ofArrays, family))
        || (options.sharesCollections && (iteratesCollection || std::ranges::contains(ofCollections, family)));
}

bool needsUnsharedOperand(Entry entry, const StubOptions& options)
{
    using enum RuntimeOperation;
    static constexpr std::array ofArrays {
        ArraySplice, ArraySpliceDiscarding, ArraySpliceGeneric, ArraySpliceItemGeneric, ArraySpliceTwoItemsGeneric, ArrayUnshift, ArrayUnshiftGeneric,
        ArrayUnshiftTwo, ArrayUnshiftThree, ArrayUnshiftFour, ArrayPushTwo, ArrayPushThree, ArrayPushFour, ArrayConcatGeneric, ArraySortInDefaultOrder,
        ArrayIndexOfDouble, ArrayIndexOfInt32, ArrayIndexOfString, ArraySlice, ArrayCopy, ArrayPutAtIndex, ArrayPutAtIndexInSloppyCode,
        ArrayPutNumberAtIndex, ArrayPutAtNumber, ShiftArrayStart, SortNumbers, SortByKeys, NewArrayOfList, ReserveArrayCapacity, GrowFilledArray,
        ConvertToDoubleStorage, CopyElements, CopyElementsDown, CountCopyableElements, CopyCountedElements, FillElements, PrefetchElements,
    };
    static constexpr std::array ofCollections {
        MapGet, MapHas, MapNext, SetNext, FindCharacters8InMap, FindCharacters16InMap, ReserveTableCapacity,
    };
    auto isEntry = [&](RuntimeOperation operation) { return entryOf(operation) == entry; };
    return (options.sharesArrays && std::ranges::any_of(ofArrays, isEntry)) || (options.sharesCollections && std::ranges::any_of(ofCollections, isEntry));
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
