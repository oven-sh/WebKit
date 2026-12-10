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
#include "Butterfly.h"
#include "CellLockAssembler.h"
#include "IndexingType.h"
#include "JSObject.h"
#include "VM.h"

namespace JSC { namespace AOT {

namespace SharedElements {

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

static Jump branchIfHeaderChanged(StubAssembler& jit, GPRReg cell, GPRReg header)
{
    jit.loadFence();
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
    jit.loadFence();
    jit.loadPtr(Address(cell, JSObject::butterflyOffset()), butterfly);
    failed.append(branchIfHeaderChanged(jit, cell, header));
}

static JumpList returnElement(StubAssembler& jit)
{
    const GPRReg base = jit.operand(0);
    const GPRReg key = jit.operand(1);
    const GPRReg result = jit.result();
    const GPRReg header = jit.allocateScratch(StubRegister::T9);
    const GPRReg butterfly = jit.allocateScratch(StubRegister::T10);
    const FPRReg number = jit.allocateScratch(FPRInfo::fpRegT0);
    const FPRReg numberScratch = jit.allocateScratch(FPRInfo::fpRegT1);

    JumpList failed;
    failed.append(jit.branchIfNotCell(base));
    failed.append(jit.branchIfNotInt32(key));
    loadButterflyWithoutLock(jit, base, Int32Shape, header, butterfly, failed);
    jit.zeroExtend32ToWord(key, result);
    failed.append(jit.branch32(CCallHelpers::AboveOrEqual, result, Address(butterfly, Butterfly::offsetOfPublicLength())));
    // The first shift() can put an element where the length was.
    failed.append(branchIfHeaderChanged(jit, base, header));
    jit.load64(BaseIndex(butterfly, result, CCallHelpers::TimesEight), result);
    failed.append(branchIfHeaderChanged(jit, base, header));

    jit.and32(TrustedImm32(IndexingShapeMask), header);
    Jump holdsDoubles = jit.branch32(CCallHelpers::Equal, header, TrustedImm32(DoubleShape));
    Jump holdsValues = jit.branch32(CCallHelpers::Equal, header, TrustedImm32(ContiguousShape));
    failed.append(jit.branchIfNotInt32(result));
    jit.returnToCaller();

    holdsValues.link(&jit);
    failed.append(jit.branchTest64(CCallHelpers::Zero, result));
    jit.returnToCaller();

    holdsDoubles.link(&jit);
    jit.move64ToDouble(result, number);
    PureDouble element = PureDouble::branchIfNaN(jit, number, failed);
    JumpList isNotInt32;
    branchIfNotExactInt32(jit, number, result, isNotInt32, numberScratch);
    boxExactInt32(jit, result, result);
    jit.returnToCaller();
    isNotInt32.link(&jit);
    boxDouble(jit, element, result);
    jit.returnToCaller();
    return failed;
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
    const StoreRegisters registers(jit, jit.allocateScratch(StubRegister::R0));
    const Address length(registers.butterfly, Butterfly::offsetOfPublicLength());

    JumpList slowPath;
    slowPath.append(jit.branchIfNotCell(base));
    slowPath.append(jit.branchIfNotInt32(key));
    slowPath.append(jit.branchTest8(CCallHelpers::Zero, Address(base, JSCell::indexingTypeAndMiscOffset()), TrustedImm32(IndexingShapeMask)));
    jit.zeroExtend32ToWord(key, registers.index);

    JumpList isInUse = CellLockAssembler::tryLock(jit, base, registers.bits, registers.scratch);
    JumpList failedWithLock;
    loadWritableButterfly(jit, base, registers, failedWithLock);
    Jump isOutside = jit.branch32(CCallHelpers::AboveOrEqual, registers.index, length);
    storeElement(jit, value, registers, failedWithLock);
    CCallHelpers::Label unlock = jit.label();
    CellLockAssembler::unlock(jit, base, registers.bits, registers.scratch);
    CCallHelpers::Label barrier = jit.label();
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

    slowPath.link(&jit);
    jit.move(TrustedImm32(jit.key() == putSharedElement(true)), jit.reuseScratch(StubRegister::A4));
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

static void generateLength(StubAssembler& jit)
{
    const GPRReg array = jit.operand(0);
    const GPRReg header = jit.allocateScratch(StubRegister::T9);

    JumpList slowPath;
    loadButterflyWithoutLock(jit, array, UndecidedShape, header, jit.result(), slowPath);
    jit.load32(Address(jit.result(), Butterfly::offsetOfPublicLength()), jit.result());
    slowPath.append(branchIfHeaderChanged(jit, array, header));
    jit.returnToCaller();

    slowPath.link(&jit);
    OperationCall call = slowPathReturning(OperationCall::Returns::Value);
    call.checksException = false;
    jit.callOperationAndReturn(Entry::operationAOTLengthOfSharedArray, call);
}

} // namespace SharedElements

StubSignature signatureOfGetSharedElement(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1), gprOf(StubRegister::A2) }); }
StubSignature signatureOfFindSharedElement(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1), gprOf(StubRegister::A2) }); }
StubSignature signatureOfPutSharedElement(StubKey) { return StubSignature::withoutResult({ gprOf(StubRegister::A1), gprOf(StubRegister::A2), gprOf(StubRegister::A3) }); }
StubSignature signatureOfPushToSharedArray(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1), gprOf(StubRegister::A2) }); }
StubSignature signatureOfGetSharedArrayLength(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1) }); }

void generateGetSharedElement(StubAssembler& jit)
{
    SharedElements::returnElement(jit).link(&jit);
    jit.callOperationAndReturn(Entry::operationAOTGetByVal, SharedElements::slowPathReturning(OperationCall::Returns::Value));
}

void generateFindSharedElement(StubAssembler& jit)
{
    SharedElements::returnElement(jit).link(&jit);
    jit.move(CCallHelpers::TrustedImm64(JSValue::encode(JSValue())), jit.result());
    jit.returnToCaller();
}

void generatePutSharedElement(StubAssembler& jit) { SharedElements::generatePut(jit); }
void generatePushToSharedArray(StubAssembler& jit) { SharedElements::generatePush(jit); }
void generateGetSharedArrayLength(StubAssembler& jit) { SharedElements::generateLength(jit); }

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
