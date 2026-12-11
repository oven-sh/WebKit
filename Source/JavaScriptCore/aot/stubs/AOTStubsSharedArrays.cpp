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
#include "AOTStubsOwnership.h"
#include "AOTStubsPropertyExtraProperties.h"
#include "AOTStubsPublication.h"
#include "Butterfly.h"
#include "CellLockAssembler.h"
#include "IndexingType.h"
#include "JSArrayBufferView.h"
#include "JSObject.h"
#include "VM.h"

namespace JSC { namespace AOT {

static void lockSharedArrayForReading(StubAssembler&, GPRReg cell, GPRReg bits, GPRReg scratch, CCallHelpers::JumpList& isHeld, CCallHelpers::Label afterChangeOfTag);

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

static Jump branchIfHeaderChanged(CCallHelpers& jit, GPRReg cell, GPRReg header)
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

// For the first shape plus any of the further bits. The lengths of the butterfly can be loaded, but count only if the header is
// unchanged afterwards: the first shift() can put an element where they were.
static Jump loadButterflyWithoutLock(CCallHelpers& jit, GPRReg cell, IndexingType firstShape, IndexingType furtherBits, GPRReg header, GPRReg butterfly)
{
    jit.load32(Address(cell, JSCell::indexingTypeAndMiscOffset()), header);
    jit.add32(TrustedImm32(-firstShape), header, butterfly);
    Jump failed = jit.branchTest32(CCallHelpers::NonZero, butterfly, TrustedImm32(ThreadLocks::heldBit | elementsMayMoveBit | (firstShape & IsArray) | (IndexingShapeMask & ~furtherBits)));
    CellLockAssembler::acquireFence(jit);
    jit.loadPtr(Address(cell, JSObject::butterflyOffset()), butterfly);
    return failed;
}

static Jump branchIfHasNoVector(StubAssembler& jit, GPRReg cell)
{
    return jit.branchTest8(CCallHelpers::Zero, Address(cell, JSCell::indexingTypeAndMiscOffset()), TrustedImm32(IndexingShapeMask));
}

// For these two the word is in the register of the result.
static void returnDoubleUnlessHole(StubAssembler& jit, JumpList& isHole)
{
    const GPRReg result = jit.result();
    const FPRReg number = FPRInfo::fpRegT0;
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

static void returnElementUnlessHole(StubAssembler& jit, GPRReg header, GPRReg scratch, JumpList& isHole)
{
    const GPRReg result = jit.result();

    jit.and32(TrustedImm32(IndexingShapeMask), header, scratch);
    Jump holdsNumbers = jit.branch32(CCallHelpers::NotEqual, scratch, TrustedImm32(ContiguousShape));
    isHole.append(jit.branchTest64(CCallHelpers::Zero, result));
    jit.returnToCaller();

    holdsNumbers.link(&jit);
    Jump holdsDoubles = jit.branch32(CCallHelpers::Equal, scratch, TrustedImm32(DoubleShape));
    isHole.append(jit.branchIfNotInt32(result));
    jit.returnToCaller();

    holdsDoubles.link(&jit);
    returnDoubleUnlessHole(jit, isHole);
}

// Falls through for any other cell. The code does not.
static void inArrayOfAll(StubAssembler& jit, GPRReg array, GPRReg header, GPRReg butterfly, JumpList& failed, NOESCAPE const Invocable<void(JumpList&)> auto& emit)
{
    if (!Ownership::isOn())
        return;
    JumpList isOther = Ownership::tryEnterArrayOfAll(jit, array, header, butterfly);
    JumpList failedInSection;
    emit(failedInSection);
    failedInSection.link(&jit);
    Ownership::emitEndSection(jit);
    failed.append(jit.jump());
    isOther.link(&jit);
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

    FailedRead failed;
    failed.header = header;
    failed.isNoCell = jit.branchIfNotCell(base);
    failed.keyIsNoInt32 = jit.branchIfNotInt32(key);

    JumpList holdsNoBoxedValues;
    JumpList needsLock;
    JumpList isNotFound;
    const GPRReg index = butterfly;
    jit.zeroExtend32ToWord(key, index);
    emitLoadSharedElement(jit, SharedVector::Boxed, base, index, header, result, holdsNoBoxedValues, isNotFound);
    // A hole may have been there only while another thread had the lock.
    needsLock.append(jit.branchTest64(CCallHelpers::Zero, result));
    jit.returnToCaller();

    holdsNoBoxedValues.link(&jit);
    failed.hasNoVector = jit.branchTest32(CCallHelpers::Zero, header, TrustedImm32(IndexingShapeMask));
    emitLoadSharedElement(jit, SharedVector::Doubles, base, index, header, result, needsLock, isNotFound);
    returnDoubleUnlessHole(jit, needsLock);

    isNotFound.link(&jit);
    emitLoadSharedLength(jit, base, header, result, needsLock);
    failed.isAbsent.append(jit.branch32(CCallHelpers::AboveOrEqual, key, result));

    needsLock.link(&jit);
    CCallHelpers::Label looksAtTag = jit.label();
    inArrayOfAll(jit, base, header, butterfly, failed.isAbsent, [&](JumpList& isOutside) {
        isOutside.append(jit.branch32(CCallHelpers::AboveOrEqual, key, Address(butterfly, Butterfly::offsetOfPublicLength())));
        jit.zeroExtend32ToWord(key, result);
        jit.load64(BaseIndex(butterfly, result, CCallHelpers::TimesEight), result);
        Ownership::emitEndSection(jit);
        returnElementUnlessHole(jit, header, butterfly, failed.isAbsent);
    });
    lockSharedArrayForReading(jit, base, result, butterfly, failed.isUnknown, looksAtTag);
    jit.load32(Address(base, JSCell::indexingTypeAndMiscOffset()), header);
    Jump hasOtherShape = branchIfShapeIsNotIn(jit, header, IndexingShapeMask, UndecidedShape, butterfly);
    Jump isUndecided = jit.branchTest32(CCallHelpers::Zero, butterfly);
    jit.loadPtr(Address(base, JSObject::butterflyOffset()), butterfly);
    Jump isOutside = jit.branch32(CCallHelpers::AboveOrEqual, key, Address(butterfly, Butterfly::offsetOfPublicLength()));
    jit.zeroExtend32ToWord(key, result);
    jit.load64(BaseIndex(butterfly, result, CCallHelpers::TimesEight), result);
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

// The elements are those of its extra properties, which its lock covers. Falls through for any other cell.
static void returnElementOfCompiledObject(StubAssembler& jit, JumpList& slowPath)
{
    const GPRReg base = jit.operand(0);
    const GPRReg key = jit.operand(1);
    const GPRReg result = jit.result();
    const GPRReg scratch = jit.reuseScratch(StubRegister::T9);
    const GPRReg storage = jit.reuseScratch(StubRegister::T10);
    Jump isOtherCell = jit.branchIfNotType(base, CompiledObjectType);
    emitLockForReading(jit, base, result, scratch, slowPath);
    JumpList findsNothing;
    // A restricted object has the second bit.
    jit.load32(Address(base, offsetOfOrderWord), scratch);
    jit.and32(TrustedImm32(orderWordHasExtraProperties | orderWordHasFieldOutsideSlot), scratch);
    findsNothing.append(jit.branch32(CCallHelpers::NotEqual, scratch, TrustedImm32(orderWordHasExtraProperties)));
    loadStructure(jit, base, storage);
    loadExtraPropertiesByStructure(jit, base, storage, scratch, storage, findsNothing);
    findsNothing.append(jit.branchIfNotType(storage, FinalObjectType));
    jit.load8(Address(storage, JSCell::indexingTypeAndMiscOffset()), scratch);
    jit.and32(TrustedImm32(IndexingShapeMask), scratch);
    Jump holdsValues = jit.branch32(CCallHelpers::Equal, scratch, TrustedImm32(ContiguousShape));
    findsNothing.append(jit.branch32(CCallHelpers::NotEqual, scratch, TrustedImm32(Int32Shape)));
    holdsValues.link(&jit);
    jit.loadPtr(Address(storage, JSObject::butterflyOffset()), storage);
    findsNothing.append(jit.branch32(CCallHelpers::AboveOrEqual, key, Address(storage, Butterfly::offsetOfPublicLength())));
    jit.zeroExtend32ToWord(key, result);
    jit.load64(BaseIndex(storage, result, CCallHelpers::TimesEight), result);
    findsNothing.append(jit.branchTest64(CCallHelpers::Zero, result));
    emitUnlockAfterReading(jit, base, scratch);
    jit.returnToCaller();

    findsNothing.link(&jit);
    emitUnlockAfterReading(jit, base, scratch);
    slowPath.append(jit.jump());
    isOtherCell.link(&jit);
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
    Jump isIndex = jit.branchTest32(CCallHelpers::PositiveOrZero, jit.operand(1));
    const GPRReg structure = failed.header;
    slowPath.append(jit.branchIfNotType(jit.operand(0), ArrayType));
    loadStructure(jit, jit.operand(0), structure);
    slowPath.append(jit.branchTest32(CCallHelpers::Zero, Address(structure, Structure::bitFieldOffset()), TrustedImm32(Structure::s_hasPristineElementsBits)));
    branchIfHasNamesOrIsNotOfThisRealm(jit, structure, slowPath);
    isIndex.link(&jit);
    returnImmediate(jit, jsUndefined());

    failed.hasNoVector.link(&jit);
    if (takesViews(jit)) {
        returnElementOfCompiledObject(jit, slowPath);
        emitReturnElementOfViewOrString(jit, slowPath);
    }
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

static void loadNumberForDoubleVector(StubAssembler& jit, GPRReg value, const StoreRegisters& registers, JumpList& failed)
{
    failed.append(jit.branchIfNotNumber(value));
    Jump isInt32 = jit.branchIfInt32(value);
    unboxDouble(jit, value, registers.scratch, registers.number);
    failed.append(jit.branchIfNaN(registers.number));
    Jump isDouble = jit.jump();
    isInt32.link(&jit);
    jit.convertInt32ToDouble(value, registers.number);
    isDouble.link(&jit);
}

static void storeElement(StubAssembler& jit, GPRReg value, const StoreRegisters& registers, JumpList& failed)
{
    BaseIndex place(registers.butterfly, registers.index, CCallHelpers::TimesEight);
    Jump holdsValues = jit.branch32(CCallHelpers::Equal, registers.scratch, TrustedImm32(ContiguousShape - Int32Shape));
    Jump holdsIntegers = jit.branchTest32(CCallHelpers::Zero, registers.scratch);

    loadNumberForDoubleVector(jit, value, registers, failed);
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

// Under the exclusive lock, after a store has failed. Falls through unless it has made the vector take any value, or made room in a full one.
static void retryWithOtherVector(StubAssembler& jit, GPRReg array, GPRReg value, const StoreRegisters& registers, CCallHelpers::Label retry)
{
    JumpList cannot;
    Jump isNumber = jit.branchIfNumber(value);
    jit.load32(Address(array, JSCell::structureIDOffset()), registers.scratch);
    Jump holdsNoIntegers = jit.branch32(CCallHelpers::NotEqual, registers.scratch, Address(instanceGPR, Instance::offsetOfNewArrayHeader(ArrayWithInt32)));
    jit.load32(Address(instanceGPR, Instance::offsetOfNewArrayHeader(ArrayWithContiguous)), registers.scratch);
    cannot.append(jit.branchTest32(CCallHelpers::Zero, registers.scratch));
    jit.store32(registers.scratch, Address(array, JSCell::structureIDOffset()));
    if (Ownership::isOn()) {
        jit.load8(CellLockAssembler::addressOfLock(array), registers.bits);
        jit.xor32(TrustedImm32(Int32Shape ^ ContiguousShape), registers.bits);
        jit.store8(registers.bits, CellLockAssembler::addressOfLock(array));
    } else
        jit.move(TrustedImm32(ArrayWithContiguous), registers.bits);
    jit.jump().linkTo(retry, &jit);

    isNumber.link(&jit);
    holdsNoIntegers.link(&jit);
    const Address length(registers.butterfly, Butterfly::offsetOfPublicLength());
    const Address vectorLength(registers.butterfly, Butterfly::offsetOfVectorLength());
    cannot.append(jit.branch32(CCallHelpers::NotEqual, registers.index, length));
    cannot.append(jit.branch32(CCallHelpers::NotEqual, registers.index, vectorLength));
    const GPRReg storage = gprOf(StubRegister::T12);
    jit.preserving({ storage, registers.bits }, [&] {
        JumpList staysFull;
        growFullVector(jit, { .array = array, .butterfly = registers.butterfly, .length = registers.index, .storage = storage, .allocator = registers.bits, .scratch = registers.scratch }, staysFull);
        staysFull.link(&jit);
    });
    jit.loadPtr(Address(array, JSObject::butterflyOffset()), registers.butterfly);
    jit.load32(length, registers.index);
    jit.branch32(CCallHelpers::Below, registers.index, vectorLength).linkTo(retry, &jit);
    cannot.link(&jit);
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
    CCallHelpers::Label looksAtTag = jit.label();
    inArrayOfAll(jit, base, registers.bits, registers.butterfly, slowPath, [&](JumpList& failed) {
        failed.append(jit.branch32(CCallHelpers::AboveOrEqual, registers.index, length));
        jit.and32(TrustedImm32(IndexingShapeMask), registers.bits, registers.scratch);
        jit.sub32(TrustedImm32(Int32Shape), registers.scratch);
        storeElement(jit, value, registers, failed);
        Ownership::emitEndSection(jit);
        if (onlyTries)
            jit.move(TrustedImm32(1), jit.result());
        jit.returnToCaller();
    });

    JumpList isInUse = Ownership::tryEnterOrLock(jit, base, registers.bits, registers.scratch, Ownership::Use::StoreElement, looksAtTag);
    JumpList failedWithLock;
    JumpList doesNotFit;
    CCallHelpers::Label hasLock = jit.label();
    loadWritableButterfly(jit, base, registers, failedWithLock);
    Jump isOutside = jit.branch32(CCallHelpers::AboveOrEqual, registers.index, length);
    storeElement(jit, value, registers, doesNotFit);
    CCallHelpers::Label unlock = jit.label();
    Ownership::leaveOrUnlock(jit, base, registers.bits, registers.scratch);
    CCallHelpers::Label barrier = jit.label();
    if (onlyTries)
        jit.move(TrustedImm32(1), jit.result());
    emitElementBarrierAndReturn(jit, base, value);

    isOutside.link(&jit);
    failedWithLock.append(jit.branch32(CCallHelpers::NotEqual, registers.index, length));
    appendElement(jit, value, registers, doesNotFit);
    jit.jump().linkTo(unlock, &jit);

    doesNotFit.link(&jit);
    if (!onlyTries)
        retryWithOtherVector(jit, base, value, registers, hasLock);
    failedWithLock.link(&jit);
    Ownership::leaveOrUnlock(jit, base, registers.bits, registers.scratch);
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

    JumpList slowPath;
    if (jit.options().publishesCells) {
        JumpList needsNothing = jit.branchIfNotCell(value);
        JumpList arrayIsPublished = branchIfPublished(jit, array);
        needsNothing.append(jit.jump());
        arrayIsPublished.link(&jit);
        if (isX86_64())
            needsNothing.append(branchIfPublished(jit, value));
        slowPath.append(jit.jump());
        needsNothing.link(&jit);
    }
    CCallHelpers::Label looksAtTag = jit.label();
#if AOT_HAS_OWNERS
    inArrayOfAll(jit, array, registers.bits, registers.butterfly, slowPath, [&](JumpList& failed) {
        // Whoever fills the first hole has appended, and any thread moves the length past it.
        const Address length(registers.butterfly, Butterfly::offsetOfPublicLength());
        jit.and32(TrustedImm32(IndexingShapeMask), registers.bits);
        const GPRReg word = registers.scratch;
        const GPRReg hole = registers.bits;
        Jump holdsNoDoubles = jit.branch32(CCallHelpers::NotEqual, registers.bits, TrustedImm32(DoubleShape));
        loadNumberForDoubleVector(jit, value, registers, failed);
        jit.moveDoubleTo64(registers.number, word);
        jit.move(CCallHelpers::TrustedImm64(std::bit_cast<int64_t>(PNaN)), hole);
        Jump hasWords = jit.jump();
        holdsNoDoubles.link(&jit);
        Jump takesAnyValue = jit.branch32(CCallHelpers::Equal, registers.bits, TrustedImm32(ContiguousShape));
        failed.append(jit.branch32(CCallHelpers::NotEqual, registers.bits, TrustedImm32(Int32Shape)));
        failed.append(jit.branchIfNotInt32(value));
        takesAnyValue.link(&jit);
        jit.move(value, word);
        jit.move(TrustedImm32(0), hole);
        hasWords.link(&jit);
        jit.load32(length, registers.index);
        failed.append(jit.branch32(CCallHelpers::AboveOrEqual, registers.index, Address(registers.butterfly, Butterfly::offsetOfVectorLength())));
        failed.append(jit.branchAtomicStrongCAS64(CCallHelpers::Failure, hole, word, BaseIndex(registers.butterfly, registers.index, CCallHelpers::TimesEight)));
        jit.move(registers.index, registers.bits);
        jit.add32(TrustedImm32(1), registers.index);
        jit.atomicStrongCAS32(registers.bits, registers.index, length);
        Ownership::emitEndSection(jit);
        boxInt32(jit, registers.index, jit.result());
        jit.returnToCaller();
    });
#endif
    slowPath.append(Ownership::tryEnterOrLock(jit, array, registers.bits, registers.scratch, Ownership::Use::StoreElement, looksAtTag));
    JumpList failedWithLock;
    JumpList doesNotFit;
    CCallHelpers::Label hasLock = jit.label();
    loadWritableButterfly(jit, array, registers, failedWithLock);
    jit.load32(Address(registers.butterfly, Butterfly::offsetOfPublicLength()), registers.index);
    appendElement(jit, value, registers, doesNotFit);
    Ownership::leaveOrUnlock(jit, array, registers.bits, registers.scratch);
    boxInt32(jit, registers.index, jit.result());
    emitElementBarrierAndReturn(jit, array, value);

    doesNotFit.link(&jit);
    retryWithOtherVector(jit, array, value, registers, hasLock);
    failedWithLock.link(&jit);
    Ownership::leaveOrUnlock(jit, array, registers.bits, registers.scratch);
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

    JumpList failed = Ownership::tryEnterOrLock(jit, array, registers.bits, registers.scratch);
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
    Ownership::leaveOrUnlock(jit, array, registers.bits, registers.scratch);
    jit.move(registers.bits, registers.index);
    jit.move(element, jit.result());
    returnElementUnlessHole(jit, registers.index, registers.scratch, failed);

    isEmpty.link(&jit);
    Ownership::leaveOrUnlock(jit, array, registers.bits, registers.scratch);
    returnImmediate(jit, jsUndefined());

    failedWithLock.link(&jit);
    Ownership::leaveOrUnlock(jit, array, registers.bits, registers.scratch);
    failed.link(&jit);
    returnImmediate(jit, JSValue());
}

// Leaves it in the register of the result.
static void loadLength(StubAssembler& jit, GPRReg array, GPRReg header, const ScopedLambda<void()>& returnLength, JumpList& failed)
{
    const GPRReg length = jit.result();

    JumpList needsLock;
    emitLoadSharedLength(jit, array, header, length, needsLock);
    returnLength();

    needsLock.link(&jit);
    failed.append(branchIfHasNoVector(jit, array));
    CCallHelpers::Label looksAtTag = jit.label();
    inArrayOfAll(jit, array, header, length, failed, [&](JumpList&) {
        jit.load32(Address(length, Butterfly::offsetOfPublicLength()), length);
        Ownership::emitEndSection(jit);
        returnLength();
    });
    lockSharedArrayForReading(jit, array, length, header, failed, looksAtTag);
    jit.loadPtr(Address(array, JSObject::butterflyOffset()), length);
    jit.load32(Address(length, Butterfly::offsetOfPublicLength()), length);
    emitUnlockAfterReading(jit, array, header);
    failed.append(jit.branchTest32(CCallHelpers::Signed, length));
    returnLength();
}

static void generateLength(StubAssembler& jit)
{
    JumpList slowPath;
    loadLength(jit, jit.operand(0), jit.allocateScratch(StubRegister::T9), [&] { jit.returnToCaller(); }, slowPath);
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
    const GPRReg header = jit.allocateScratch(StubRegister::T9);
    JumpList isNoPlainArray;
    emitLoadLengthIfSharedArray(jit, base, header, length, isNoPlainArray);
    returnLength();
    isNoPlainArray.link(&jit);
    Jump isNoArray = jit.branchTest32(CCallHelpers::Zero, header, TrustedImm32(IsArray));
    failed.append(jit.branchIfNotType(base, JSTypeRange { ArrayType, DerivedArrayType }));
    loadLength(jit, base, header, returnLength, failed);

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

void emitLoadSharedElement(CCallHelpers& jit, SharedVector elements, GPRReg cell, GPRReg index, GPRReg header, GPRReg result, CCallHelpers::JumpList& hasOtherKind, CCallHelpers::JumpList& failed)
{
    const bool holdsDoubles = elements == SharedVector::Doubles;
    hasOtherKind.append(SharedArrayStubs::loadButterflyWithoutLock(jit, cell, holdsDoubles ? DoubleShape : Int32Shape, holdsDoubles ? 0 : ContiguousShape - Int32Shape, header, result));
    failed.append(jit.branch32(CCallHelpers::AboveOrEqual, index, CCallHelpers::Address(result, Butterfly::offsetOfPublicLength())));
    failed.append(SharedArrayStubs::branchIfHeaderChanged(jit, cell, header));
    jit.load64(CCallHelpers::BaseIndex(result, index, CCallHelpers::TimesEight), result);
    failed.append(SharedArrayStubs::branchIfHeaderChanged(jit, cell, header));
    CellLockAssembler::acquireFence(jit);
}

void emitLoadSharedLength(CCallHelpers& jit, GPRReg cell, GPRReg header, GPRReg result, CCallHelpers::JumpList& failed)
{
    failed.append(SharedArrayStubs::loadButterflyWithoutLock(jit, cell, UndecidedShape, ContiguousShape - UndecidedShape, header, result));
    jit.load32(CCallHelpers::Address(result, Butterfly::offsetOfPublicLength()), result);
    failed.append(SharedArrayStubs::branchIfHeaderChanged(jit, cell, header));
}

void emitLoadLengthIfSharedArray(CCallHelpers& jit, GPRReg cell, GPRReg header, GPRReg result, CCallHelpers::JumpList& failed)
{
    failed.append(SharedArrayStubs::loadButterflyWithoutLock(jit, cell, ArrayWithUndecided, ContiguousShape - UndecidedShape, header, result));
    jit.load32(CCallHelpers::Address(result, Butterfly::offsetOfPublicLength()), result);
    failed.append(SharedArrayStubs::branchIfHeaderChanged(jit, cell, header));
}

void emitLockForReading(StubAssembler& jit, GPRReg cell, GPRReg bits, GPRReg scratch, CCallHelpers::JumpList& isHeld)
{
    lockSharedArrayForReading(jit, cell, bits, scratch, isHeld, { });
}

static void lockSharedArrayForReading(StubAssembler& jit, GPRReg cell, GPRReg bits, GPRReg scratch, CCallHelpers::JumpList& isHeld, CCallHelpers::Label afterChangeOfTag)
{
    CCallHelpers::JumpList hasLock;
    CCallHelpers::JumpList isInUse = Ownership::tryEnterOrLock(jit, cell, bits, scratch, afterChangeOfTag.isSet() ? Ownership::Use::ReadElement : Ownership::Use::Read, afterChangeOfTag);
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
    CCallHelpers::JumpList hasLeft;
    if (Ownership::isOn()) {
        CCallHelpers::Jump hasLock = jit.branchTestPtr(CCallHelpers::Zero, AOT_OWNERSHIP_WORD(section));
        Ownership::emitEndSection(jit);
        hasLeft.append(jit.jump());
        hasLock.link(&jit);
    }
    SharedArrayStubs::loadSlotOfThread(jit, scratch);
    CCallHelpers::Jump holdsBit = jit.branchTestPtr(CCallHelpers::Zero, CCallHelpers::Address(scratch));
    CellLockAssembler::unlockShared(jit, scratch);
    CCallHelpers::Jump isUnlocked = jit.jump();
    holdsBit.link(&jit);
    CellLockAssembler::unlockWithoutBits(jit, cell, scratch);
    isUnlocked.link(&jit);
    hasLeft.link(&jit);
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
        NewArrayOfList, ArrayPush, ArrayPushOfKnownKind, AppendElements, ListOfIterable, AppendIterable, DestructureIterable,
        ArrayPutAtIndex, StoreWideningIntegers, ArrayPutAtNumber, ReserveArrayCapacity, SetArrayLength, ArrayGetAtIndex, ArrayGetAtNumber,
        ArrayIndexOfString, ArrayIndexOfValue, NewTypedArrayOfArray, ShiftFewElements, ShiftArrayStart, CallWithArray, CallWithWordsAndArray,
        ConstructWithArray, GetLengthAtSite, GetLengthRunningNoCode, LengthIs, ReadLengthAtSite, SearchArray, FilterArray, MapArrayToTest, FoldArray,
        MapArrayToField, MapArrayToNumber, CallCompiledMethodOfArray, CallCompiledMethodOfArrayLending,
    };
    static constexpr std::array ofCollections {
        AppendMembers, AppendValuesOfMap, MapGet, FindKeyInMap, FindCharactersInMap, MapHas, MapSet, SetAdd, MapDelete, SetDelete,
        MapNextFrontEnd, SetNextFrontEnd, NextSetElement, GetSizeOfTable, ReadSizeOfTableAtSite,
    };
    static constexpr std::array ofBoxedCalls { CallMethodOfBuiltinClass, TryCallMethodOfBuiltinClass, CallMethodOfBuiltinClassByValue, CallMethodThatMayBeUnread };
    StubFamily family = key.family();
    if (std::ranges::contains(ofBoxedCalls, family) && receiverMayBeShared(static_cast<BoxedCallForm>(key.form()), options))
        return true;
    if ((family == CallWithArray || family == ConstructWithArray) && (key.form() & formBitOfSharedList))
        return false;
    // Only then does it lock.
    if (family == ArraySlice)
        return options.sharesArrays && !Ownership::isOn();
    bool iteratesCollection = family == NewIterator && key != newIterator(IteratedClass::Array);
    return (options.sharesObjects && std::ranges::contains(ofObjects, family))
        || (options.sharesArrays && std::ranges::contains(ofArrays, family))
        || (options.sharesCollections && (iteratesCollection || std::ranges::contains(ofCollections, family)));
}

bool needsUnsharedOperand(Entry entry, const StubOptions& options)
{
    using enum RuntimeOperation;
    static constexpr std::array ofArrays {
        ArraySpliceTwoItemsGeneric, ArrayUnshift, ArrayUnshiftGeneric,
        ArrayUnshiftTwo, ArrayUnshiftThree, ArrayUnshiftFour, ArrayPushTwo, ArrayPushThree, ArrayPushFour, ArraySortInDefaultOrder,
        ArrayIndexOfDouble, ArrayIndexOfInt32, ArrayIndexOfString, ArrayPutAtIndex, ArrayPutAtIndexInSloppyCode,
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
