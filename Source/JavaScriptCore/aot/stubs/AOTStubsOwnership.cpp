/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTStubsOwnership.h"

#if ENABLE(AOT)

#include "JSCInlines.h"

#if CPU(ARM64)
JSC::MacroAssembler::Jump JSC::Ordering::branchIfProcessorHasLSE(MacroAssembler& jit, RegisterID scratch)
{
    using namespace AOT;
    const MacroAssembler::Address word = AOT_OWNERSHIP_WORD(processorHasLSE);
    if (ARM64Assembler::canEncodePImmOffset<32>(word.offset))
        jit.load32(word, scratch);
    else {
        jit.move(MacroAssembler::TrustedImm32(word.offset), scratch);
        jit.load32(MacroAssembler::BaseIndex(word.base, scratch, MacroAssembler::TimesOne), scratch);
    }
    return jit.branchTest32(MacroAssembler::NonZero, scratch);
}
#endif

namespace JSC::AOT::Ownership {

using Address = CCallHelpers::Address;
using Jump = CCallHelpers::Jump;
using JumpList = CCallHelpers::JumpList;
using Label = CCallHelpers::Label;
using TrustedImm32 = CCallHelpers::TrustedImm32;

static Address addressOfTag(GPRReg cell)
{
    return Address(cell, JSCell::cellStateOffset());
}

void emitBeginSection(CCallHelpers& jit, GPRReg cell)
{
    jit.storePtr(cell, AOT_OWNERSHIP_WORD(section));
}

void emitBeginSection(CCallHelpers& jit, GPRReg cell, GPRReg secondCell, GPRReg scratch)
{
    jit.storePtr(secondCell, AOT_OWNERSHIP_WORD(secondCellOfSection));
    jit.addPtr(TrustedImm32(sectionHasSecondCell), cell, scratch);
    emitBeginSection(jit, scratch);
}

void emitEndSection(CCallHelpers& jit)
{
    jit.store64(TrustedImm32(0), AOT_OWNERSHIP_WORD(section));
}

JumpList branchUnlessOwned(CCallHelpers& jit, Owned kind, GPRReg cell, GPRReg scratch)
{
    JumpList failed;
    jit.load32(CellLockAssembler::addressOfLock(cell), scratch);
    auto require = [&](Address expected, uint32_t bitsOfShape) {
        jit.sub32(expected, scratch);
        failed.append(jit.branchTest32(CCallHelpers::NonZero, scratch, TrustedImm32(tagMask | lockBits | bitsOfShape)));
    };
    switch (kind) {
    case Owned::Cell:
        require(AOT_OWNERSHIP_WORD(owned), 0);
        break;
    case Owned::ReadableCell: {
        jit.and32(TrustedImm32(tagMask | ThreadLocks::heldBit), scratch);
        Jump isOwned = jit.branch32(CCallHelpers::Equal, scratch, AOT_OWNERSHIP_WORD(owned));
        failed.append(jit.branch32(CCallHelpers::NotEqual, scratch, AOT_OWNERSHIP_WORD(sharedRead)));
        Ordering::fenceLoads(jit);
        isOwned.link(&jit);
        break;
    }
    case Owned::Contiguous:
        require(AOT_OWNERSHIP_WORD(ownedContiguous), IndexingShapeAndWritabilityMask);
        break;
    case Owned::Int32OrContiguous:
        require(AOT_OWNERSHIP_WORD(ownedInt32), IndexingShapeAndWritabilityMask & ~(ContiguousShape - Int32Shape));
        break;
    case Owned::Doubles:
        require(AOT_OWNERSHIP_WORD(ownedDouble), IndexingShapeAndWritabilityMask);
        break;
    }
    return failed;
}

JumpList loadButterflyIfWrittenByAll(CCallHelpers& jit, Owned kind, GPRReg array, GPRReg scratch, GPRReg butterfly)
{
    const bool takesInt32 = kind == Owned::Int32OrContiguous;
    JumpList failed;
    jit.load32(CellLockAssembler::addressOfLock(array), scratch);
    jit.sub32(AOT_OWNERSHIP_WORD(sharedWrite), scratch);
    jit.sub32(TrustedImm32(takesInt32 ? Int32Shape : kind == Owned::Doubles ? DoubleShape : ContiguousShape), scratch);
    failed.append(jit.branchTest32(CCallHelpers::NonZero, scratch, TrustedImm32(tagMask | (IndexingShapeMask & ~(takesInt32 ? ContiguousShape - Int32Shape : 0)))));
    jit.loadPtr(Ordering::behind32(jit, scratch, Address(array, JSObject::butterflyOffset())), butterfly);
    return failed;
}

void requireThatVectorTakes(CCallHelpers& jit, VectorsToTry vectors, GPRReg header, std::span<const GPRReg> values, JumpList& failed)
{
    if (vectors.first != Owned::Int32OrContiguous || vectors.storesInt32s)
        return;
    Jump takesAnyValue = jit.branchTest32(CCallHelpers::NonZero, header, TrustedImm32(ContiguousShape - Int32Shape));
    for (GPRReg value : values)
        failed.append(jit.branch64(CCallHelpers::Below, value, Address(instanceGPR, AOT_INSTANCE_OFFSET(numberTag))));
    takesAnyValue.link(&jit);
}

Jump branchUnlessVectorHoldsDoubles(CCallHelpers& jit, GPRReg header)
{
    jit.sub32(TrustedImm32(DoubleShape - Int32Shape), header);
    return jit.branchTest32(CCallHelpers::NonZero, header, TrustedImm32(tagMask | lockBits | IndexingShapeAndWritabilityMask));
}

void unboxForVectorOfDoubles(CCallHelpers& jit, VectorsToTry vectors, GPRReg value, GPRReg scratch, JumpList& failed)
{
    constexpr FPRReg number = CCallHelpers::fpTempRegister;
    const Address numberTag(instanceGPR, AOT_INSTANCE_OFFSET(numberTag));
    jit.moveZeroToDouble(number);
    jit.convertInt32ToDouble(value, number);
    if (vectors.storesInt32s)
        return;
    Jump isInt32 = jit.branch64(CCallHelpers::AboveOrEqual, value, numberTag);
    // Any value but a number comes out as a NaN.
    jit.move(value, scratch);
    jit.add64(numberTag, scratch);
    jit.move64ToDouble(scratch, number);
    failed.append(jit.branchIfNaN(number));
    isInt32.link(&jit);
}

static Jump branchUnlessHasRoomToAppend(CCallHelpers& jit, GPRReg array, int32_t count, GPRReg butterfly, GPRReg newLength)
{
    jit.loadPtr(Address(array, JSObject::butterflyOffset()), butterfly);
    jit.load32(Address(butterfly, Butterfly::offsetOfPublicLength()), newLength);
    jit.add32(TrustedImm32(count), newLength);
    return jit.branch32(CCallHelpers::Above, newLength, Address(butterfly, Butterfly::offsetOfVectorLength()));
}

Label emitAppend(CCallHelpers& jit, VectorsToTry vectors, GPRReg array, std::span<const GPRReg> values, GPRReg butterfly, GPRReg headerAndNewLength, JumpList& failed)
{
    const int32_t count = values.size();
    requireThatVectorTakes(jit, vectors, headerAndNewLength, values, failed);
    failed.append(branchUnlessHasRoomToAppend(jit, array, count, butterfly, headerAndNewLength));
    for (int32_t index = 0; index < count; ++index)
        jit.store64(values[index], CCallHelpers::BaseIndex(butterfly, headerAndNewLength, CCallHelpers::TimesEight, 8 * (index - count)));
    Label storesLength = jit.label();
    Ordering::storeRelease32(jit, headerAndNewLength, Address(butterfly, Butterfly::offsetOfPublicLength()));
    emitEndSection(jit);
    return storesLength;
}

void emitAppendToDoubles(CCallHelpers& jit, VectorsToTry vectors, GPRReg array, GPRReg value, GPRReg butterfly, GPRReg headerAndNewLength, Label storesLength, JumpList& failed)
{
    failed.append(branchUnlessVectorHoldsDoubles(jit, headerAndNewLength));
    unboxForVectorOfDoubles(jit, vectors, value, headerAndNewLength, failed);
    failed.append(branchUnlessHasRoomToAppend(jit, array, 1, butterfly, headerAndNewLength));
    jit.storeDouble(CCallHelpers::fpTempRegister, CCallHelpers::BaseIndex(butterfly, headerAndNewLength, CCallHelpers::TimesEight, -8));
    jit.jump().linkTo(storesLength, &jit);
}

void emitPop(CCallHelpers& jit, GPRReg array, GPRReg butterfly, GPRReg index, GPRReg result, JumpList& failed)
{
    const Address length(butterfly, Butterfly::offsetOfPublicLength());
    const CCallHelpers::BaseIndex place(butterfly, index, CCallHelpers::TimesEight);
    jit.loadPtr(Address(array, JSObject::butterflyOffset()), butterfly);
    jit.load32(length, index);
    failed.append(jit.branchSub32(CCallHelpers::Signed, TrustedImm32(1), index));
    jit.load64(place, result);
    failed.append(jit.branchTest64(CCallHelpers::Zero, result));
    jit.store32(index, length);
    Ordering::storeZeroRelease64(jit, place);
    emitEndSection(jit);
}

// Jumps if it has given the tag of this thread to a young cell of its heap, which C++ has made without one. No lock bit means that nobody holds it.
static Jump adopt(StubAssembler& jit, GPRReg cell, GPRReg header, GPRReg scratch)
{
    constexpr int32_t white = static_cast<int32_t>(CellState::DefinitelyWhite) << tagShift;
    JumpList cannot;
    JumpList hasType { jit.branchIfType(cell, ArrayType) };
    hasType.append(jit.branchIfType(cell, FinalObjectType));
    hasType.append(jit.branchIfType(cell, JSArrayIteratorType));
    hasType.append(jit.branchIfType(cell, JSAsyncGeneratorType));
    hasType.append(jit.branchIfType(cell, JSTypeRange { JSMapIteratorType, JSSetIteratorType }));
    hasType.append(jit.branchIfType(cell, JSTypeRange { JSMapType, JSWeakSetType }));
    cannot.append(jit.branchIfNotType(cell, CompiledObjectType));
    hasType.link(&jit);
    cannot.append(jit.branchTestPtr(CCallHelpers::NonZero, cell, TrustedImm32(PreciseAllocation::halfAlignment)));
    jit.and64(TrustedImm32(static_cast<int32_t>(MarkedBlock::blockMask)), cell, scratch);
    jit.loadPtr(Address(scratch, MarkedBlock::offsetOfHeader + MarkedBlock::Header::offsetOfVM()), scratch);
    cannot.append(jit.branchPtr(CCallHelpers::NotEqual, scratch, Address(instanceGPR, AOT_INSTANCE_OFFSET(vm))));
    jit.load32(AOT_OWNERSHIP_WORD(owned), scratch);
    cannot.append(jit.branchTest32(CCallHelpers::Signed, scratch));
    jit.load32(CellLockAssembler::addressOfLock(cell), header);
    jit.and32(TrustedImm32(~(tagMask | lockBits)), header);
    jit.or32(header, scratch);
    jit.or32(TrustedImm32(white), header);
    Jump isAdopted = Ordering::branchCompareAndSwap<32>(jit, CCallHelpers::Success, header, scratch, CellLockAssembler::addressOfLock(cell));
    cannot.link(&jit);
    return isAdopted;
}

JumpList enterAndBranchUnlessOwned(CCallHelpers& jit, GPRReg cell, GPRReg tag)
{
    emitBeginSection(jit, cell);
    jit.load8(addressOfTag(cell), tag);
    jit.lshift32(TrustedImm32(tagShift), tag);
    JumpList isNotOwned { jit.branch32(CCallHelpers::NotEqual, tag, AOT_OWNERSHIP_WORD(owned)) };
    isNotOwned.append(jit.branchTest8(CCallHelpers::NonZero, CellLockAssembler::addressOfLock(cell), CellLockAssembler::bothBits));
    return isNotOwned;
}

Jump branchIfReadByAll(CCallHelpers& jit, GPRReg cell, GPRReg tag)
{
    Ordering::makeDependent32(jit, cell, tag);
    return jit.branch32(CCallHelpers::Equal, tag, AOT_OWNERSHIP_WORD(sharedRead));
}

JumpList tryEnterOrLock(StubAssembler& jit, GPRReg cell, GPRReg bits, GPRReg scratch, Use use, Label afterChangeOfTag)
{
    // The header is loaded in pieces, since a load of the whole would wait for the store of the last unlock.
    const Address lock = CellLockAssembler::addressOfLock(cell);
    Label retry = afterChangeOfTag.isSet() ? afterChangeOfTag : jit.label();
    emitBeginSection(jit, cell);
    jit.load8(addressOfTag(cell), scratch);
    jit.load8(lock, bits);
    jit.lshift32(TrustedImm32(tagShift), scratch);
    JumpList isNotOwned;
    isNotOwned.append(jit.branch32(CCallHelpers::NotEqual, scratch, AOT_OWNERSHIP_WORD(owned)));
    isNotOwned.append(jit.branchTest32(CCallHelpers::NonZero, bits, CellLockAssembler::bothBits));
    Label failsUnlessZero = jit.label();
    Jump failed = jit.branchOnFlags(CCallHelpers::NotEqual);
    Label done = jit.label();

    jit.addOutOfLinePart([=](StubAssembler& jit) {
        isNotOwned.link(&jit);
        if (onlyReads(use)) {
            Jump isNotReadByAll = jit.branch32(CCallHelpers::NotEqual, scratch, AOT_OWNERSHIP_WORD(sharedRead));
            // Another thread has given it that tag.
            Ordering::makeDependent32(jit, cell, scratch);
            Ordering::loadAgain8(jit, lock, bits);
            jit.and32(TrustedImm32(~lockBits), bits);
            jit.jump().linkTo(done, &jit);
            isNotReadByAll.link(&jit);
        }
        emitEndSection(jit);
        Jump mayBeAdopted = jit.branch32(CCallHelpers::Equal, scratch, TrustedImm32(static_cast<int32_t>(CellState::DefinitelyWhite) << tagShift));
        Label isNotAdopted = jit.label();
        JumpList reviews;
        reviews.append(jit.branchAdd32(CCallHelpers::Signed, TrustedImm32(-1), AOT_OWNERSHIP_WORD(locksUntilReview)));
        Jump mayBeInTheWay = jit.branch32(CCallHelpers::GreaterThanOrEqual, scratch, TrustedImm32((onlyReads(use) ? SharedWrite : SharedRead) << tagShift));
        Label locks = jit.label();
        jit.branchTest32(CCallHelpers::NonZero, bits, CellLockAssembler::bothBits).linkTo(failsUnlessZero, &jit);
        jit.or32(scratch, bits);
        jit.load16(Address(cell, JSCell::typeInfoTypeOffset()), scratch);
        jit.lshift32(TrustedImm32(8), scratch);
        jit.or32(scratch, bits);
        jit.add32(CellLockAssembler::heldBit, bits, scratch);
        Ordering::branchCompareAndSwap<32>(jit, CCallHelpers::Failure, bits, scratch, lock).linkTo(failsUnlessZero, &jit);
        if (!onlyReads(use))
            Ordering::fenceStores(jit);
        jit.zeroExtend8To32(bits, bits);
        jit.jump().linkTo(done, &jit);

        mayBeInTheWay.link(&jit);
        jit.urshift32(TrustedImm32(tagShift), scratch);
        reviews.append(jit.branch32(CCallHelpers::NotEqual, scratch, AOT_OWNERSHIP_WORD(tag)));
        jit.lshift32(TrustedImm32(tagShift), scratch);
        jit.jump().linkTo(locks, &jit);

        mayBeAdopted.link(&jit);
        adopt(jit, cell, bits, scratch).linkTo(retry, &jit);
        jit.move(TrustedImm32(static_cast<int32_t>(CellState::DefinitelyWhite) << tagShift), scratch);
        jit.load8(lock, bits);
        jit.jump().linkTo(isNotAdopted, &jit);

        reviews.link(&jit);
        jit.addPtr(TrustedImm32(static_cast<int32_t>(use)), cell, scratch);
        jit.storePtr(scratch, AOT_OWNERSHIP_WORD(cellAndUseToReview));
        emitPushLinkRegister(jit);
        jit.callStub(StubKey(StubFamily::ReviewOwnership));
        emitPopLinkRegister(jit);
        jit.jump().linkTo(retry, &jit);
    });
    return failed;
}

void leaveOrUnlock(StubAssembler& jit, GPRReg cell, GPRReg scratch)
{
    Jump hasLock = jit.branchTestPtr(CCallHelpers::Zero, AOT_OWNERSHIP_WORD(section));
    emitEndSection(jit);
    Label done = jit.label();
    jit.addOutOfLinePart([=](StubAssembler& jit) {
        hasLock.link(&jit);
        CellLockAssembler::unlockWithoutBits(jit, cell, scratch);
        jit.jump().linkTo(done, &jit);
    });
}

void askForTag(StubAssembler& jit, GPRReg cell, GPRReg bits, GPRReg scratch, Use use)
{
    JumpList isInUse = tryEnterOrLock(jit, cell, bits, scratch, use);
    leaveOrUnlock(jit, cell, scratch);
    isInUse.link(&jit);
}

JumpList tryEnterArrayOfAll(StubAssembler& jit, GPRReg array, GPRReg header, GPRReg butterfly)
{
    JumpList isOther;
    isOther.append(jit.branch8(CCallHelpers::NotEqual, addressOfTag(array), TrustedImm32(SharedWrite)));
    emitBeginSection(jit, array);
    jit.load32(CellLockAssembler::addressOfLock(array), header);
    jit.and32(TrustedImm32(tagMask), header, butterfly);
    Jump matches = jit.branch32(CCallHelpers::Equal, butterfly, AOT_OWNERSHIP_WORD(sharedWrite));
    emitEndSection(jit);
    isOther.append(jit.jump());
    matches.link(&jit);
    jit.loadPtr(Ordering::behind32(jit, header, Address(array, JSObject::butterflyOffset())), butterfly);
    return isOther;
}

} // namespace JSC::AOT::Ownership

namespace JSC::AOT {

StubSignature signatureOfReviewOwnership(StubKey)
{
    return StubSignature::withoutResult({ });
}

// Its callers are in the middle of their work. They may have pushed anything, and may have values in the assembler's own registers.
void generateReviewOwnership(StubAssembler& jit)
{
    RegisterSet saved = registersClobberedByOperations();
    saved.merge(RegisterSet::macroClobberedGPRs());
    saved.merge(RegisterSet::allFPRs());
    constexpr int32_t sizeOfPlace = sizeof(v128_t);
    auto forEachPlace = [&](const auto& functor) {
        int32_t index = 0;
        saved.forEach([&](Reg reg) { functor(reg, CCallHelpers::Address(sp, index++ * sizeOfPlace)); });
    };
    jit.emitFunctionPrologue();
    jit.subPtr(CCallHelpers::TrustedImm32(saved.numberOfSetRegisters() * sizeOfPlace), sp);
    emitAlignStackPointer(jit);
    forEachPlace([&](Reg reg, CCallHelpers::Address place) { reg.isGPR() ? jit.storePtr(reg.gpr(), place) : jit.storeVector(reg.fpr(), place); });
    jit.withSavedRegisters(saved, [&] {
        jit.move(instanceGPR, leafArgumentGPR(0));
        jit.callLeaf(Entry::operationAOTReviewOwnership, prologueStackPointerDelta());
    });
    forEachPlace([&](Reg reg, CCallHelpers::Address place) { reg.isGPR() ? jit.loadPtr(place, reg.gpr()) : jit.loadVector(place, reg.fpr()); });
    jit.emitFunctionEpilogue();
    jit.returnToCaller();
}

} // namespace JSC::AOT

#endif // ENABLE(AOT)
