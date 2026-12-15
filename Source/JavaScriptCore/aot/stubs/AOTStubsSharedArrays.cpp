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
#include "AOTStubsArrays.h"
#include "AOTStubsCallLists.h"
#include "AOTStubsCollections.h"
#include "AOTStubsOwnership.h"
#include "AOTStubsPropertyExtraProperties.h"
#include "AOTStubsSharedProperties.h"
#include "Butterfly.h"
#include "CellLockAssembler.h"
#include "DirectArguments.h"
#include "IndexingType.h"
#include "JSArrayBufferView.h"
#include "JSArrayIterator.h"
#include "JSObject.h"
#include "SparseArrayValueMap.h"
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

static Address addressOfHeader(GPRReg cell)
{
    return Address(cell, JSCell::indexingTypeAndMiscOffset());
}

static Jump branchIfShapeIsNotIn(StubAssembler& jit, GPRReg bits, IndexingType mask, IndexingType firstShape, GPRReg scratch)
{
    jit.and32(TrustedImm32(mask), bits, scratch);
    jit.sub32(TrustedImm32(firstShape), scratch);
    return jit.branch32(CCallHelpers::Above, scratch, TrustedImm32(ContiguousShape - firstShape));
}

// For the first shape plus any of the further bits.
static Jump loadHeaderWithoutLock(CCallHelpers& jit, GPRReg cell, IndexingType firstShape, IndexingType furtherBits, GPRReg header, GPRReg scratch)
{
    jit.load32(Address(cell, JSCell::indexingTypeAndMiscOffset()), header);
    jit.add32(TrustedImm32(-firstShape), header, scratch);
    return jit.branchTest32(CCallHelpers::NonZero, scratch, TrustedImm32(ThreadLocks::heldBit | elementsMayMoveBit | (firstShape & IsArray) | (IndexingShapeMask & ~furtherBits)));
}

// Its lengths can be loaded, but count only if the header is unchanged afterwards: the first shift() can put an element where they were.
static Jump loadButterflyWithoutLock(CCallHelpers& jit, GPRReg cell, IndexingType firstShape, IndexingType furtherBits, GPRReg header, GPRReg butterfly)
{
    Jump failed = loadHeaderWithoutLock(jit, cell, firstShape, furtherBits, header, butterfly);
    jit.loadPtr(Ordering::behind32(jit, header, Address(cell, JSObject::butterflyOffset())), butterfly);
    return failed;
}

// For an array whose elements may move. Another thread takes the tag off before it changes anything, and only this one puts it back.
static Jump branchUnlessHeaderIsOwned(CCallHelpers& jit, GPRReg header, IndexingType firstShape, IndexingType furtherBits, GPRReg scratch)
{
    jit.add32(TrustedImm32(-firstShape), header, scratch);
    jit.sub32(AOT_OWNERSHIP_WORD(owned), scratch);
    return jit.branchTest32(CCallHelpers::NonZero, scratch, TrustedImm32(Ownership::tagMask | Ownership::lockBits | (IndexingShapeMask & ~furtherBits)));
}

static void loadElementOfButterfly(CCallHelpers& jit, GPRReg cell, GPRReg index, GPRReg header, GPRReg butterfly, GPRReg result, JumpList& failed)
{
    failed.append(Ordering::branch32AndMakeDependent(jit, CCallHelpers::AboveOrEqual, index, Address(butterfly, Butterfly::offsetOfPublicLength()), butterfly));
    failed.append(jit.branch32(CCallHelpers::NotEqual, header, Ordering::behind(jit, butterfly, addressOfHeader(cell))));
    emitLoadSharedElementBelowLength(jit, cell, index, header, butterfly, result, failed);
}

static Jump branchIfHasNoVector(StubAssembler& jit, GPRReg cell)
{
    return jit.branchTest8(CCallHelpers::Zero, Address(cell, JSCell::indexingTypeAndMiscOffset()), TrustedImm32(IndexingShapeMask));
}

// Such an object has no elements but those of its butterfly. A restricted one overrides getPrototype.
static JumpList branchUnlessElementsAreOrdinary(StubAssembler& jit, GPRReg object)
{
    const Address flags(object, JSCell::typeInfoFlagsOffset());
    JumpList isOther { jit.branchTest8(CCallHelpers::NonZero, flags, TrustedImm32(OverridesGetPrototype)) };
    Jump isArray = jit.branchIfType(object, ArrayType);
    Jump isArguments = jit.branchIfType(object, ClonedArgumentsType);
    isOther.append(jit.branchTest8(CCallHelpers::NonZero, flags, TrustedImm32(OverridesGetOwnPropertySlot)));
    isArray.link(&jit);
    isArguments.link(&jit);
    return isOther;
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
    JumpList isHole { jit.branchTest64(CCallHelpers::Zero, result) };
    jit.returnToCaller();

    holdsNoBoxedValues.link(&jit);
    failed.hasNoVector = jit.branchTest32(CCallHelpers::Zero, header, TrustedImm32(IndexingShapeMask));
    JumpList holdsNoDoubles;
    emitLoadSharedElement(jit, SharedVector::Doubles, base, index, header, result, holdsNoDoubles, isNotFound);
    returnDoubleUnlessHole(jit, isHole);

    holdsNoDoubles.link(&jit);
    needsLock.append(branchUnlessHeaderIsOwned(jit, header, Int32Shape, ContiguousShape - Int32Shape, result));
    jit.loadPtr(Address(base, JSObject::butterflyOffset()), result);
    loadElementOfButterfly(jit, base, index, header, result, result, needsLock);
    isHole.append(jit.branchTest64(CCallHelpers::Zero, result));
    jit.returnToCaller();

    // It may have been there only while another thread had the lock.
    isHole.link(&jit);
    jit.load32(addressOfHeader(base), header);
    jit.urshift32(header, TrustedImm32(Ownership::tagShift), result);
    failed.isAbsent.append(jit.branch32(CCallHelpers::Equal, result, AOT_OWNERSHIP_WORD(tag)));
    needsLock.append(jit.jump());

    isNotFound.link(&jit);
    emitLoadSharedLength(jit, base, header, result, needsLock);
    failed.isAbsent.append(jit.branch32(CCallHelpers::AboveOrEqual, key, result));

    needsLock.link(&jit);
    CCallHelpers::Label looksAtTag = jit.label();
    inArrayOfAll(jit, base, header, butterfly, failed.isAbsent, [&](JumpList& isOutside) {
        isOutside.append(Ordering::branch32AndMakeDependent(jit, CCallHelpers::AboveOrEqual, key, Address(butterfly, Butterfly::offsetOfPublicLength()), butterfly));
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
    // A shared lock does not keep other threads from appending to a SharedWrite array.
    Jump isOutside = Ordering::branch32AndMakeDependent(jit, CCallHelpers::AboveOrEqual, key, Address(butterfly, Butterfly::offsetOfPublicLength()), butterfly);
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

// Its variables are read without a lock, and its own length never changes.
static JumpList branchUnlessArgumentsAreAsMade(StubAssembler& jit, GPRReg arguments)
{
    JumpList isOther { jit.branchTestPtr(CCallHelpers::NonZero, Address(arguments, DirectArguments::offsetOfMappedArguments())) };
    isOther.append(jit.branchTest8(CCallHelpers::NonZero, Address(arguments, JSCell::typeInfoFlagsOffset()), TrustedImm32(OverridesGetPrototype)));
    return isOther;
}

static void returnElementOfAnyCell(StubAssembler& jit, FailedRead& failed, JumpList& isAbsent, JumpList& slowPath)
{
    const GPRReg base = jit.operand(0);
    const GPRReg key = jit.operand(1);
    const GPRReg result = jit.result();
    const std::array scratches { jit.reuseScratch(StubRegister::T9), jit.reuseScratch(StubRegister::T10), jit.reuseScratch(StubRegister::T11), jit.reuseScratch(StubRegister::T12) };

    failed.hasNoVector.link(&jit);
    JumpList isOtherObject { jit.branchIfType(base, CompiledObjectType) };
    emitReturnElementOfViewOrString(jit, isOtherObject);

    isOtherObject.link(&jit);
    Jump isNoArguments = jit.branchIfNotType(base, DirectArgumentsType);
    slowPath.append(branchUnlessArgumentsAreAsMade(jit, base));
    slowPath.append(jit.branch32(CCallHelpers::AboveOrEqual, key, Address(base, DirectArguments::offsetOfLength())));
    jit.zeroExtend32ToWord(key, result);
    jit.load64(BaseIndex(base, result, CCallHelpers::TimesEight, DirectArguments::storageOffset()), result);
    slowPath.append(jit.branchTest64(CCallHelpers::Zero, result));
    jit.returnToCaller();

    isNoArguments.link(&jit);
    failed.isUnknown.link(&jit);
    JumpList isDouble;
    emitFindOwnSharedElement(jit, { base, key, result, scratches }, isDouble, isAbsent, slowPath);
    jit.returnToCaller();
    isDouble.link(&jit);
    returnDoubleUnlessHole(jit, isAbsent);

    isAbsent.link(&jit);
    emitRequireNoElementsAbove(jit, base, scratches[0], scratches[1], slowPath);
    returnImmediate(jit, jsUndefined());
}

static void generateGet(StubAssembler& jit)
{
    FailedRead failed = returnElement(jit);
    JumpList slowPath { failed.isNoCell };
    slowPath.append(failed.keyIsNoInt32);

    static_assert(pristineFlagOfCellCoversElements(ArrayType) && pristineFlagOfCellCoversElements(DerivedArrayType));
    constexpr int32_t pristineArray = IsArray | IsPristine << 16;
    failed.isAbsent.link(&jit);
    jit.and32(TrustedImm32(pristineArray), failed.header);
    Jump isNoPristineArray = jit.branch32(CCallHelpers::NotEqual, failed.header, TrustedImm32(pristineArray));
    Jump isIndex = jit.branchTest32(CCallHelpers::PositiveOrZero, jit.operand(1));
    const GPRReg structure = failed.header;
    slowPath.append(jit.branchIfNotType(jit.operand(0), ArrayType));
    loadStructure(jit, jit.operand(0), structure);
    slowPath.append(jit.branchTest32(CCallHelpers::Zero, Address(structure, Structure::bitFieldOffset()), TrustedImm32(Structure::s_hasPristineElementsBits)));
    branchIfHasNamesOrIsNotOfThisRealm(jit, structure, slowPath);
    isIndex.link(&jit);
    returnImmediate(jit, jsUndefined());

    isNoPristineArray.link(&jit);
    if (takesViews(jit)) {
        slowPath.append(jit.branchTest32(CCallHelpers::Signed, jit.operand(1)));
        slowPath.append(branchUnlessElementsAreOrdinary(jit, jit.operand(0)));
        JumpList isAbsent { jit.jump() };
        returnElementOfAnyCell(jit, failed, isAbsent, slowPath);
    } else {
        failed.hasNoVector.link(&jit);
        failed.isUnknown.link(&jit);
    }
    slowPath.link(&jit);
    if (takesViews(jit))
        jumpThroughSharedProxyAtIndex(jit, TrapOfProxy::Get);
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

// At the index, which is not below the length. Leaves the new length there.
static void appendElement(StubAssembler& jit, GPRReg value, const StoreRegisters& registers, JumpList& failed)
{
    failed.append(jit.branch32(CCallHelpers::AboveOrEqual, registers.index, Address(registers.butterfly, Butterfly::offsetOfVectorLength())));
    storeElement(jit, value, registers, failed);
    jit.add32(TrustedImm32(1), registers.index);
    Ordering::storeRelease32(jit, registers.index, Address(registers.butterfly, Butterfly::offsetOfPublicLength()));
}

// These two are for the exclusive lock, after a store has failed. They fall through unless they have made the vector take any value, or made room in a full one.
static void retryWithVectorOfAnyValues(StubAssembler& jit, GPRReg array, GPRReg value, const StoreRegisters& registers, CCallHelpers::Label retry)
{
    JumpList cannot { jit.branchIfNumber(value) };
    jit.load32(Address(array, JSCell::structureIDOffset()), registers.scratch);
    cannot.append(jit.branch32(CCallHelpers::NotEqual, registers.scratch, Address(instanceGPR, Instance::offsetOfNewArrayHeader(ArrayWithInt32))));
    jit.load32(Address(instanceGPR, Instance::offsetOfNewArrayHeader(ArrayWithContiguous)), registers.scratch);
    cannot.append(jit.branchTest32(CCallHelpers::Zero, registers.scratch));
    jit.store32(registers.scratch, Address(array, JSCell::structureIDOffset()));
    jit.load8(CellLockAssembler::addressOfLock(array), registers.bits);
    jit.xor32(TrustedImm32(Int32Shape ^ ContiguousShape), registers.bits);
    jit.store8(registers.bits, CellLockAssembler::addressOfLock(array));
    Ordering::fenceStores(jit);
    jit.jump().linkTo(retry, &jit);
    cannot.link(&jit);
}

static void retryWithLargerVector(StubAssembler& jit, GPRReg array, const StoreRegisters& registers, CCallHelpers::Label retry)
{
    JumpList cannot;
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
    Ownership::leaveOrUnlock(jit, base, registers.scratch);
    CCallHelpers::Label barrier = jit.label();
    if (onlyTries)
        jit.move(TrustedImm32(1), jit.result());
    emitElementBarrierAndReturn(jit, base, value);

    isOutside.link(&jit);
    if (onlyTries)
        failedWithLock.append(jit.branch32(CCallHelpers::NotEqual, registers.index, length));
    appendElement(jit, value, registers, doesNotFit);
    jit.jump().linkTo(unlock, &jit);

    doesNotFit.link(&jit);
    retryWithVectorOfAnyValues(jit, base, value, registers, hasLock);
    if (!onlyTries)
        retryWithLargerVector(jit, base, registers, hasLock);
    failedWithLock.link(&jit);
    Ownership::leaveOrUnlock(jit, base, registers.scratch);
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
    if (takesViews(jit)) {
        Jump isCompiledObject = jit.branchIfType(base, CompiledObjectType);
        emitStoreElementOfViewAndReturn(jit, value, registers.butterfly, slowPath);
        isCompiledObject.link(&jit);
        Ownership::askForTag(jit, base, registers.bits, registers.scratch, Ownership::Use::Write);
        Ownership::emitBeginSection(jit, base);
        JumpList givesUp = Ownership::branchUnlessOwned(jit, Ownership::Owned::Cell, base, registers.scratch);
        // A restricted object has that bit.
        givesUp.append(jit.branchTest32(CCallHelpers::NonZero, Address(base, offsetOfOrderWord), TrustedImm32(orderWordHasFieldOutsideSlot)));
        emitStoreElementOfOwnedCompiledObjectAndReturn(jit, givesUp);
        givesUp.link(&jit);
        Ownership::emitEndSection(jit);
    }
    slowPath.link(&jit);
    const bool isStrict = jit.key().form() < putSharedElement(false).form();
    if (takesViews(jit))
        jumpThroughSharedProxyAtIndex(jit, TrapOfProxy::Set, isStrict);
    jit.move(TrustedImm32(isStrict), jit.reuseScratch(StubRegister::A4));
    jit.callOperationAndReturn(Entry::operationAOTPutByVal, slowPathReturning(OperationCall::Returns::Void));
}

static void generatePush(StubAssembler& jit)
{
    const GPRReg array = jit.operand(0);
    const GPRReg value = jit.operand(1);
    const StoreRegisters registers(jit, jit.result());
    constexpr Ownership::VectorsToTry vectors { Ownership::Owned::Int32OrContiguous };
    Ownership::emitBeginSection(jit, array);
    JumpList isOther = Ownership::branchUnlessOwned(jit, vectors.first, array, jit.result());
    JumpList failed;
    CCallHelpers::Label isStored = Ownership::emitAppend(jit, vectors, array, singleElementSpan(value), registers.butterfly, jit.result(), failed);
    boxInt32(jit, jit.result(), jit.result());
    jit.returnToCaller();
    isOther.link(&jit);
    Ownership::emitAppendToDoubles(jit, vectors, array, value, registers.butterfly, jit.result(), isStored, failed);
    failed.link(&jit);
    Ownership::emitEndSection(jit);

    JumpList slowPath;
    CCallHelpers::Label looksAtTag = jit.label();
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
        failed.append(Ordering::branchCompareAndSwap<64>(jit, CCallHelpers::Failure, hole, word, BaseIndex(registers.butterfly, registers.index, CCallHelpers::TimesEight)));
        jit.move(registers.index, registers.bits);
        jit.add32(TrustedImm32(1), registers.index);
        Ordering::compareAndSwap32(jit, registers.bits, registers.index, length);
        Ownership::emitEndSection(jit);
        boxInt32(jit, registers.index, jit.result());
        jit.returnToCaller();
    });
    slowPath.append(Ownership::tryEnterOrLock(jit, array, registers.bits, registers.scratch, Ownership::Use::StoreElement, looksAtTag));
    JumpList failedWithLock;
    JumpList doesNotFit;
    CCallHelpers::Label hasLock = jit.label();
    loadWritableButterfly(jit, array, registers, failedWithLock);
    jit.load32(Address(registers.butterfly, Butterfly::offsetOfPublicLength()), registers.index);
    appendElement(jit, value, registers, doesNotFit);
    Ownership::leaveOrUnlock(jit, array, registers.scratch);
    boxInt32(jit, registers.index, jit.result());
    emitElementBarrierAndReturn(jit, array, value);

    doesNotFit.link(&jit);
    retryWithVectorOfAnyValues(jit, array, value, registers, hasLock);
    retryWithLargerVector(jit, array, registers, hasLock);
    failedWithLock.link(&jit);
    Ownership::leaveOrUnlock(jit, array, registers.scratch);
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
    jit.store32(registers.index, length);
    Ordering::storeRelease64(jit, registers.scratch, place);
    Ownership::leaveOrUnlock(jit, array, registers.scratch);
    jit.move(registers.bits, registers.index);
    jit.move(element, jit.result());
    returnElementUnlessHole(jit, registers.index, registers.scratch, failed);

    isEmpty.link(&jit);
    Ownership::leaveOrUnlock(jit, array, registers.scratch);
    returnImmediate(jit, jsUndefined());

    failedWithLock.link(&jit);
    Ownership::leaveOrUnlock(jit, array, registers.scratch);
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
    JumpList isOther { branchUnlessHeaderIsOwned(jit, header, UndecidedShape, ContiguousShape - UndecidedShape, length) };
    jit.loadPtr(Address(array, JSObject::butterflyOffset()), length);
    emitLoadLengthOfSharedVector(jit, array, header, length, length, isOther);
    returnLength();
    isOther.link(&jit);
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
    Jump isNoArguments = jit.branchIfNotType(base, DirectArgumentsType);
    failed.append(branchUnlessArgumentsAreAsMade(jit, base));
    jit.load32(Address(base, DirectArguments::offsetOfLength()), length);
    returnLength();

    isNoArguments.link(&jit);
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

void emitFindOwnSharedElement(StubAssembler& jit, const SharedElementSearch& search, CCallHelpers::JumpList& isDouble, CCallHelpers::JumpList& isAbsent, CCallHelpers::JumpList& isUnknown)
{
    using namespace SharedArrayStubs;
    const GPRReg base = search.base;
    const GPRReg word = search.word;
    const auto [holder, index, storage, scratch] = search.scratches;
    const Address orderWord(base, offsetOfOrderWord);
    isUnknown.append(jit.branchTest32(CCallHelpers::Signed, search.key));
    isUnknown.append(jit.branchIfNotObject(base));

    // An object that has had elements never looks again as if it had not.
    Jump isCompiledObject = jit.branchIfType(base, CompiledObjectType);
    isUnknown.append(branchUnlessElementsAreOrdinary(jit, base));
    isAbsent.append(jit.branchTest8(CCallHelpers::Zero, CellLockAssembler::addressOfLock(base), TrustedImm32(IndexingShapeMask | MayHaveIndexedAccessors)));
    Jump locks = jit.jump();
    isCompiledObject.link(&jit);
    isAbsent.append(jit.branchTest32(CCallHelpers::Zero, orderWord, TrustedImm32(orderWordHasExtraProperties | orderWordHasFieldOutsideSlot)));
    locks.link(&jit);

    // To lock an array that all threads write would close it.
    isUnknown.append(jit.branch8(CCallHelpers::Equal, Address(base, JSCell::cellStateOffset()), TrustedImm32(Ownership::SharedWrite)));
    emitLockForReading(jit, base, word, scratch, isUnknown);
    JumpList isUnknownWithLock;
    JumpList isAbsentWithLock;
    JumpList hasWord;
    jit.move(base, holder);
    Jump holdsItsElements = jit.branchIfNotType(base, CompiledObjectType);
    // The lock covers the extra properties. A restricted object has that bit.
    isUnknownWithLock.append(jit.branchTest32(CCallHelpers::NonZero, orderWord, TrustedImm32(orderWordHasFieldOutsideSlot)));
    loadStructure(jit, base, holder);
    loadExtraPropertiesByStructure(jit, base, holder, scratch, holder, isUnknownWithLock);
    isUnknownWithLock.append(jit.branchIfNotType(holder, FinalObjectType));
    holdsItsElements.link(&jit);
    jit.load8(CellLockAssembler::addressOfLock(holder), scratch);
    jit.and32(TrustedImm32(IndexingShapeMask | MayHaveIndexedAccessors), scratch);
    isAbsentWithLock.append(jit.branch32(CCallHelpers::BelowOrEqual, scratch, TrustedImm32(UndecidedShape)));
    jit.loadPtr(Address(holder, JSObject::butterflyOffset()), storage);
    jit.zeroExtend32ToWord(search.key, index);
    Jump hasArrayStorage = jit.branch32(CCallHelpers::Above, scratch, TrustedImm32(ContiguousShape));
    isAbsentWithLock.append(jit.branch32(CCallHelpers::AboveOrEqual, index, Address(storage, Butterfly::offsetOfPublicLength())));
    jit.load64(BaseIndex(storage, index, CCallHelpers::TimesEight), word);
    hasWord.append(jit.branch32(CCallHelpers::NotEqual, scratch, TrustedImm32(DoubleShape)));
    emitUnlockAfterReading(jit, base, scratch);
    isDouble.append(jit.jump());

    hasArrayStorage.link(&jit);
    isUnknownWithLock.append(jit.branch32(CCallHelpers::NotEqual, scratch, TrustedImm32(ArrayStorageShape)));
    Jump isOutsideVector = jit.branch32(CCallHelpers::AboveOrEqual, index, Address(storage, ArrayStorage::vectorLengthOffset()));
    jit.load64(BaseIndex(storage, index, CCallHelpers::TimesEight, ArrayStorage::vectorOffset()), word);
    hasWord.append(jit.branchTest64(CCallHelpers::NonZero, word));
    isOutsideVector.link(&jit);
    // On x86-64 the hash is computed in these two, which may hold operands.
    const GPRReg entry = isX86_64() ? gprOf(StubRegister::R0) : word;
    const GPRReg probe = isX86_64() ? gprOf(StubRegister::A2) : scratch;
    RELEASE_ASSERT(noOverlap(holder, index, storage, entry, probe));
    jit.move(entry, word);
    jit.move(probe, scratch);
    JumpList hasNoEntry;
    emitFindSparseElement(jit, { holder, index, entry, probe, storage }, hasNoEntry);
    Jump hasEntry = jit.jump();
    hasNoEntry.link(&jit);
    jit.move(TrustedImm32(0), entry);
    hasEntry.link(&jit);
    if (entry != word)
        jit.swap(entry, word);
    jit.move(scratch, probe);
    isAbsentWithLock.append(jit.branchTestPtr(CCallHelpers::Zero, word));
    isUnknownWithLock.append(jit.branchTest32(CCallHelpers::NonZero, Address(word, SparseArrayEntry::offsetOfAttributes()), TrustedImm32(static_cast<int32_t>(PropertyAttribute::Accessor))));
    jit.load64(Address(word, SparseArrayEntry::offsetOfValue()), word);
    hasWord.append(jit.jump());

    isUnknownWithLock.link(&jit);
    emitUnlockAfterReading(jit, base, scratch);
    isUnknown.append(jit.jump());

    isAbsentWithLock.link(&jit);
    jit.move(TrustedImm32(0), word);
    hasWord.link(&jit);
    emitUnlockAfterReading(jit, base, scratch);
    isAbsent.append(jit.branchTest64(CCallHelpers::Zero, word));
}

// Each prototype is a step of its own, as it is in the specification, and what is tested of one is never cleared.
void emitRequireNoElementsAbove(StubAssembler& jit, GPRReg object, GPRReg above, GPRReg scratch, CCallHelpers::JumpList& isUnknown)
{
    using namespace SharedArrayStubs;
    const Address flags(above, JSCell::typeInfoFlagsOffset());
    JumpList hasNone;
    jit.move(object, above);
    CCallHelpers::Label climbs = jit.label();
    isUnknown.append(jit.branchTest8(CCallHelpers::NonZero, flags, TrustedImm32(OverridesGetPrototype)));
    Ordering::makeDependent32(jit, above, addressOfHeader(above));
    loadStructure(jit, above, scratch);
    hasNone.append(jit.branchTest32(CCallHelpers::NonZero, Address(scratch, Structure::bitFieldOffset()), TrustedImm32(Structure::s_hasPristineElementsBits)));
    jit.load64(Address(scratch, Structure::prototypeOffset()), above);
    hasNone.append(jit.branch64(CCallHelpers::Equal, above, TrustedImm32(JSValue::ValueNull)));
    isUnknown.append(jit.branchTest64(CCallHelpers::Zero, above));
    isUnknown.append(jit.branchIfNotCell(above));
    isUnknown.append(jit.branchTest8(CCallHelpers::NonZero, CellLockAssembler::addressOfLock(above), TrustedImm32(IndexingShapeMask | MayHaveIndexedAccessors)));
    jit.branchTest8(CCallHelpers::Zero, flags, TrustedImm32(OverridesGetOwnPropertySlot)).linkTo(climbs, &jit);
    Jump isCompiledObject = jit.branchIfType(above, CompiledObjectType);
    loadStructure(jit, above, scratch);
    jit.loadPtr(Address(scratch, Structure::classInfoOffset()), scratch);
    jit.branchPtr(CCallHelpers::Equal, scratch, Address(instanceGPR, AOT_INSTANCE_OFFSET(propertyCaches.infoOfClassPrototypes))).linkTo(climbs, &jit);
    isUnknown.append(jit.jump());
    isCompiledObject.link(&jit);
    jit.branchTest32(CCallHelpers::Zero, Address(above, offsetOfOrderWord), TrustedImm32(orderWordHasExtraProperties)).linkTo(climbs, &jit);
    isUnknown.append(jit.jump());
    hasNone.link(&jit);
}

void emitLoadSharedElement(CCallHelpers& jit, SharedVector elements, GPRReg cell, GPRReg index, GPRReg header, GPRReg result, CCallHelpers::JumpList& hasOtherKind, CCallHelpers::JumpList& failed, std::optional<GPRReg> spare)
{
    const bool holdsDoubles = elements == SharedVector::Doubles;
    const GPRReg butterfly = spare.value_or(result);
    hasOtherKind.append(SharedArrayStubs::loadButterflyWithoutLock(jit, cell, holdsDoubles ? DoubleShape : Int32Shape, holdsDoubles ? 0 : ContiguousShape - Int32Shape, header, butterfly));
    SharedArrayStubs::loadElementOfButterfly(jit, cell, index, header, butterfly, result, failed);
}

void emitLoadSharedElementBelowLength(CCallHelpers& jit, GPRReg cell, GPRReg index, GPRReg header, GPRReg butterfly, GPRReg result, CCallHelpers::JumpList& failed)
{
    jit.load64(CCallHelpers::BaseIndex(butterfly, index, CCallHelpers::TimesEight), result);
    // The element may have been made under the lock.
    failed.append(Ordering::branch32AndMakeDependent(jit, CCallHelpers::NotEqual, header, Ordering::behind(jit, result, SharedArrayStubs::addressOfHeader(cell)), result));
    // The array may have been cut meanwhile, and the element be that of an append which has not yet stored its length.
    CCallHelpers::Address length(butterfly, Butterfly::offsetOfPublicLength());
    if (butterfly == result) {
        jit.loadPtr(Ordering::behind(jit, result, CCallHelpers::Address(cell, JSObject::butterflyOffset())), header);
        length.base = header;
    } else
        length = Ordering::behind(jit, result, length);
    failed.append(jit.branch32(CCallHelpers::AboveOrEqual, index, length));
}

void emitLoadHeaderOfSharedVector(CCallHelpers& jit, GPRReg cell, GPRReg header, GPRReg scratch, CCallHelpers::JumpList& failed)
{
    failed.append(SharedArrayStubs::loadHeaderWithoutLock(jit, cell, UndecidedShape, ContiguousShape - UndecidedShape, header, scratch));
}

void emitLoadLengthOfSharedVector(CCallHelpers& jit, GPRReg cell, GPRReg header, GPRReg butterfly, GPRReg result, CCallHelpers::JumpList& failed)
{
    jit.load32(CCallHelpers::Address(butterfly, Butterfly::offsetOfPublicLength()), result);
    failed.append(jit.branch32(CCallHelpers::NotEqual, header, Ordering::behind32(jit, result, SharedArrayStubs::addressOfHeader(cell))));
}

void emitLoadSharedLength(CCallHelpers& jit, GPRReg cell, GPRReg header, GPRReg result, CCallHelpers::JumpList& failed)
{
    failed.append(SharedArrayStubs::loadButterflyWithoutLock(jit, cell, UndecidedShape, ContiguousShape - UndecidedShape, header, result));
    emitLoadLengthOfSharedVector(jit, cell, header, result, result, failed);
}

void emitLoadLengthIfSharedArray(CCallHelpers& jit, GPRReg cell, GPRReg header, GPRReg result, CCallHelpers::JumpList& failed)
{
    failed.append(SharedArrayStubs::loadButterflyWithoutLock(jit, cell, ArrayWithUndecided, ContiguousShape - UndecidedShape, header, result));
    emitLoadLengthOfSharedVector(jit, cell, header, result, result, failed);
}

void emitLockForReading(StubAssembler& jit, GPRReg cell, GPRReg bits, GPRReg scratch, CCallHelpers::JumpList& isHeld)
{
    lockSharedArrayForReading(jit, cell, bits, scratch, isHeld, { });
}

// tryLockShared(), but not for an array that all threads may append to. That has to show in one load with the lock, as in C++: see loadBitsAndTag().
// It can have become one since tryEnterOrLock() has looked at its tag, and a stub that has the lock does not order its loads of the length and
// the elements. x86-64 keeps their order.
static CCallHelpers::JumpList tryLockSharedUnlessWrittenByAll(StubAssembler& jit, GPRReg cell, GPRReg slot, GPRReg bits)
{
    CCallHelpers::JumpList failed;
#if CPU(ARM64)
    constexpr int32_t shiftOfTag = (JSCell::cellStateOffset() - ThreadLocks::offsetOfWordInCell) * 8;
    static_assert(!(ThreadLocks::offsetOfWordInCell % sizeof(uint32_t)) && shiftOfTag == 24);
    jit.addPtr(TrustedImm32(ThreadLocks::offsetOfWordInCell), cell, bits);
    jit.storeRel64(bits, Address(slot));
    jit.loadAcq32(Address(bits), bits);
    jit.xor32(CellLockAssembler::sharedBit, bits);
    failed.append(jit.branchTest32(CCallHelpers::NonZero, bits, CellLockAssembler::bothBits));
    jit.urshift32(TrustedImm32(shiftOfTag), bits);
    failed.append(jit.branch32(CCallHelpers::Equal, bits, TrustedImm32(Ownership::SharedWrite)));
#else
    failed.append(CellLockAssembler::tryLockShared(jit, cell, slot, bits));
#endif
    return failed;
}

static void lockSharedArrayForReading(StubAssembler& jit, GPRReg cell, GPRReg bits, GPRReg scratch, CCallHelpers::JumpList& isHeld, CCallHelpers::Label afterChangeOfTag)
{
    CCallHelpers::JumpList hasLock;
    CCallHelpers::JumpList isInUse = Ownership::tryEnterOrLock(jit, cell, bits, scratch, afterChangeOfTag.isSet() ? Ownership::Use::ReadElement : Ownership::Use::Read, afterChangeOfTag);
    hasLock.append(jit.jump());

    isInUse.link(&jit);
    SharedArrayStubs::loadSlotOfThread(jit, scratch);
    CCallHelpers::JumpList isNotShared;
    if (afterChangeOfTag.isSet())
        isNotShared.append(CellLockAssembler::tryLockShared(jit, cell, scratch, bits));
    else
        isNotShared = tryLockSharedUnlessWrittenByAll(jit, cell, scratch, bits);
    hasLock.append(jit.jump());

    isNotShared.link(&jit);
    CellLockAssembler::unlockShared(jit, scratch);
    isHeld.append(jit.jump());
    hasLock.link(&jit);
}

void emitUnlockAfterReading(StubAssembler& jit, GPRReg cell, GPRReg scratch)
{
    CCallHelpers::JumpList hasLeft;
    CCallHelpers::Jump hasLock = jit.branchTestPtr(CCallHelpers::Zero, AOT_OWNERSHIP_WORD(section));
    Ownership::emitEndSection(jit);
    hasLeft.append(jit.jump());
    hasLock.link(&jit);
    SharedArrayStubs::loadSlotOfThread(jit, scratch);
    CCallHelpers::Jump holdsBit = jit.branchTestPtr(CCallHelpers::Zero, CCallHelpers::Address(scratch));
    CellLockAssembler::unlockShared(jit, scratch);
    CCallHelpers::Jump isUnlocked = jit.jump();
    holdsBit.link(&jit);
    CellLockAssembler::unlockWithoutBits(jit, cell, scratch);
    isUnlocked.link(&jit);
    hasLeft.link(&jit);
}

CCallHelpers::JumpList LockOfOperand::take(StubAssembler& jit, GPRReg bits, GPRReg scratch) const
{
    CCallHelpers::JumpList isInUse;
    if (mode == Mode::Read)
        emitLockForReading(jit, cell, bits, scratch, isInUse);
    else if (mode == Mode::Write)
        isInUse = Ownership::tryEnterOrLock(jit, cell, bits, scratch);
    return isInUse;
}

void LockOfOperand::release(StubAssembler& jit, GPRReg scratch) const
{
    if (mode == Mode::Read)
        emitUnlockAfterReading(jit, cell, scratch);
    else if (mode == Mode::Write)
        Ownership::leaveOrUnlock(jit, cell, scratch);
}

void LockOfOperand::releaseAndReturn(StubAssembler& jit, GPRReg scratch) const
{
    release(jit, scratch);
    jit.returnToCaller();
}

StubSignature signatureOfGetSharedElement(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1), gprOf(StubRegister::A2) }); }
StubSignature signatureOfFindSharedElement(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1), gprOf(StubRegister::A2) }); }
StubSignature signatureOfPutSharedElement(StubKey) { return StubSignature::withoutResult({ gprOf(StubRegister::A1), gprOf(StubRegister::A2), gprOf(StubRegister::A3) }); }
StubSignature signatureOfPushToSharedArray(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1), gprOf(StubRegister::A2) }); }
StubSignature signatureOfPopFromSharedArray(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1) }); }
StubSignature signatureOfTryPutSharedElement(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1), gprOf(StubRegister::A2), gprOf(StubRegister::A3) }); }
StubSignature signatureOfGetSharedArrayLength(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1) }); }
StubSignature signatureOfFindSharedLength(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1) }); }
StubSignature signatureOfAskForTag(StubKey) { return StubSignature::withoutResult({ gprOf(StubRegister::A1) }); }

void generateGetSharedElement(StubAssembler& jit) { SharedArrayStubs::generateGet(jit); }
void generateFindSharedElement(StubAssembler& jit) { SharedArrayStubs::generateFind(jit); }
void generateFindSharedLength(StubAssembler& jit) { SharedArrayStubs::generateFindLength(jit); }
void generatePutSharedElement(StubAssembler& jit) { SharedArrayStubs::generatePut(jit); }
void generatePushToSharedArray(StubAssembler& jit) { SharedArrayStubs::generatePush(jit); }
void generatePopFromSharedArray(StubAssembler& jit) { SharedArrayStubs::generatePop(jit); }
void generateTryPutSharedElement(StubAssembler& jit) { SharedArrayStubs::generatePut(jit); }
void generateGetSharedArrayLength(StubAssembler& jit) { SharedArrayStubs::generateLength(jit); }

void generateAskForTag(StubAssembler& jit)
{
    const GPRReg cell = jit.operand(0);
    CCallHelpers::Jump isOther = jit.branchIfNotType(cell, ArrayType);
    Ownership::askForTag(jit, cell, jit.allocateScratch(StubRegister::R0), jit.allocateScratch(StubRegister::T9), jit.key() == askForTag(true) ? Ownership::Use::Write : Ownership::Use::Read);
    isOther.link(&jit);
    jit.returnToCaller();
}

bool needsUnsharedOperand(StubKey key, const StubOptions& options)
{
    using enum StubFamily;
    static constexpr std::array ofObjects {
        GetByVal, GetByValKeepingRegisters, GetByValAtKnownIndex, GetByValExpecting, PutByVal, PutByValAtKnownIndex, PutByValExpecting,
        StoreElementOfCompiledObject, GetSuperByVal, InByValCached, DeleteByValCached, DefineByValCached,
        GetById, GetByIdKeepingRegisters, GetByIdHashed, ReadOwnSlot, ReadOwnSlotKeepingRegisters, ReadSlot, InById, GetByIdAtSite, ReadAtSite, ReadAtSiteRunningNoCode, FindsNameAtSite,
        FindsNoExtraPropertyAtSite, GetterAtSite, SetterAtSite, GetterByAccessTable, TryGetSuperById, GetByValCached, GetByValRunningNoCode, GetByValOfKeyOfPair, FindReplaceableValue,
        PutById, PutByIdHashed, PutByIdOnce, PutByIdAtSite, PutKnownField, PutByValCached, StoreSlot, PutSlotOrAdd, DidCreateField, DeleteByIdCached, ReflectSet,
        CopyObjectFrontEnd, AssignToNewObjectFrontEnd, CopyAllDataProperties, ListOwnKeys,
    };
    static constexpr std::array ofArrays {
        NewArrayOfList, ArrayPush, ArrayPushOfKnownKind, AppendElements, AppendIterable, DestructureIterable,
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
    if ((family == CallWithArray || family == CallWithWordsAndArray || family == ConstructWithArray) && (key.form() & formBitOfSharedList))
        return false;
    static constexpr std::array withFormsThatLock { AppendElements, AppendIterable, AppendMembers, AppendValuesOfMap, DestructureIterable };
    if (std::ranges::contains(withFormsThatLock, family) && key.form())
        return false;
    return (options.sharesObjects && std::ranges::contains(ofObjects, family))
        || (options.sharesArrays && std::ranges::contains(ofArrays, family))
        || (options.sharesCollections && std::ranges::contains(ofCollections, family));
}

bool needsUnsharedOperand(Entry entry, const StubOptions& options)
{
    using enum RuntimeOperation;
    static constexpr std::array ofArrays {
        ArraySpliceTwoItemsGeneric, ArrayUnshift, ArrayPushTwo, ArrayPushThree, ArrayPushFour,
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
