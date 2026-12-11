/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTStubsOwnership.h"

#if ENABLE(AOT)

#include "JSCInlines.h"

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
    jit.loadPtr(Address(array, JSObject::butterflyOffset()), butterfly);
    return failed;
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
    jit.store64(TrustedImm32(0), place);
    emitEndSection(jit);
}

JumpList tryEnterOrLock(StubAssembler& jit, GPRReg cell, GPRReg bits, GPRReg scratch, Use use, Label afterChangeOfTag)
{
#if !AOT_HAS_OWNERS
    UNUSED_PARAM(use);
    UNUSED_PARAM(afterChangeOfTag);
    return CellLockAssembler::tryLock(jit, cell, bits, scratch);
#else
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
    Jump failed(jit.m_assembler.jne());
    Label done = jit.label();

    jit.addOutOfLinePart([=](StubAssembler& jit) {
        isNotOwned.link(&jit);
        if (onlyReads(use)) {
            Jump isNotReadByAll = jit.branch32(CCallHelpers::NotEqual, scratch, AOT_OWNERSHIP_WORD(sharedRead));
            jit.and32(TrustedImm32(~lockBits), bits);
            jit.jump().linkTo(done, &jit);
            isNotReadByAll.link(&jit);
        }
        emitEndSection(jit);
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
        jit.branchAtomicStrongCAS32(CCallHelpers::Failure, bits, scratch, lock).linkTo(failsUnlessZero, &jit);
        jit.zeroExtend8To32(bits, bits);
        jit.jump().linkTo(done, &jit);

        mayBeInTheWay.link(&jit);
        jit.urshift32(TrustedImm32(tagShift), scratch);
        reviews.append(jit.branch32(CCallHelpers::NotEqual, scratch, AOT_OWNERSHIP_WORD(tag)));
        jit.lshift32(TrustedImm32(tagShift), scratch);
        jit.jump().linkTo(locks, &jit);

        reviews.link(&jit);
        jit.addPtr(TrustedImm32(static_cast<int32_t>(use)), cell, scratch);
        jit.push(scratch);
        jit.CCallHelpers::call(AOT_OWNERSHIP_WORD(review), OperationPtrTag);
        jit.pop(scratch);
        jit.jump().linkTo(retry, &jit);
    });
    return failed;
#endif
}

void leaveOrUnlock(StubAssembler& jit, GPRReg cell, GPRReg scratch)
{
    if (!isOn())
        return CellLockAssembler::unlockWithoutBits(jit, cell, scratch);
    Jump hasLock = jit.branchTestPtr(CCallHelpers::Zero, AOT_OWNERSHIP_WORD(section));
    emitEndSection(jit);
    Label done = jit.label();
    jit.addOutOfLinePart([=](StubAssembler& jit) {
        hasLock.link(&jit);
        CellLockAssembler::unlockWithoutBits(jit, cell, scratch);
        jit.jump().linkTo(done, &jit);
    });
}

void leaveOrUnlock(StubAssembler& jit, GPRReg cell, GPRReg bits, GPRReg scratch)
{
    if (!isOn())
        return CellLockAssembler::unlock(jit, cell, bits, scratch);
    leaveOrUnlock(jit, cell, scratch);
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
    jit.loadPtr(Address(array, JSObject::butterflyOffset()), butterfly);
    return isOther;
}

} // namespace JSC::AOT::Ownership

#endif // ENABLE(AOT)
