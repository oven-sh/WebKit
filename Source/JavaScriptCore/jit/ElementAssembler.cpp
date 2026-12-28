/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ElementAssembler.h"

#if ENABLE(JIT)

#include "Butterfly.h"
#include "CellLockAssembler.h"
#include "JSObject.h"
#include "VM.h"

namespace JSC::ElementAssembler {

using Address = MacroAssembler::Address;
using Jump = MacroAssembler::Jump;
using TrustedImm32 = MacroAssembler::TrustedImm32;
using TrustedImm64 = MacroAssembler::TrustedImm64;

// The indexing byte, the type, the flags and the cell state.
static Address headerOf(RegisterID object) { return Address(object, JSCell::indexingTypeAndMiscOffset()); }
static Address butterflyOf(RegisterID object) { return Address(object, JSObject::butterflyOffset()); }
static Address lengthOf(RegisterID butterfly) { return Address(butterfly, Butterfly::offsetOfPublicLength()); }
static Address vectorLengthOf(RegisterID butterfly) { return Address(butterfly, Butterfly::offsetOfVectorLength()); }
static MacroAssembler::BaseIndex slotOf(RegisterID butterfly, RegisterID index) { return { butterfly, index, MacroAssembler::TimesEight }; }

enum class ShapesBetween : bool { No, Yes };

// Loads through the butterfly come after the second look at the header.
static JumpList loadButterfly(MacroAssembler& jit, IndexingType firstShape, IndexingType lastShape, ShapesBetween shapesBetween, RegisterID object, RegisterID header, RegisterID butterfly)
{
    constexpr int32_t elementsMayMove = TypeInfoPerCellBit << 8 * (JSCell::typeInfoFlagsOffset() - JSCell::indexingTypeAndMiscOffset());
    JumpList failed;
    jit.load32(headerOf(object), header);
    jit.and32(TrustedImm32(IndexingShapeMask | ThreadLocks::heldBit | elementsMayMove), header, butterfly);
    if (firstShape == lastShape)
        failed.append(jit.branch32(MacroAssembler::NotEqual, butterfly, TrustedImm32(firstShape)));
    else {
        jit.sub32(TrustedImm32(firstShape), butterfly);
        if (shapesBetween == ShapesBetween::Yes)
            failed.append(jit.branch32(MacroAssembler::Above, butterfly, TrustedImm32(lastShape - firstShape)));
        else {
            ASSERT(hasOneBitSet(lastShape - firstShape));
            failed.append(jit.branchTest32(MacroAssembler::NonZero, butterfly, TrustedImm32(~(lastShape - firstShape))));
        }
    }
    jit.loadPtr(Ordering::behind32(jit, header, butterflyOf(object)), butterfly);
    failed.append(Ordering::branch32AndMakeDependent(jit, MacroAssembler::NotEqual, header, Ordering::behind(jit, butterfly, headerOf(object)), butterfly));
    return failed;
}

static Jump boxUnlessHole(MacroAssembler& jit, IndexingType shape, RegisterID bits)
{
    if (shape != DoubleShape)
        return jit.branchTest64(MacroAssembler::Zero, bits);
    // With the sign as the lowest bit, only a NaN is above the infinities.
    jit.rotateRight64(TrustedImm32(63), bits);
    Jump isHole = jit.branch64(MacroAssembler::Above, bits, TrustedImm64(std::rotl(std::bit_cast<uint64_t>(-std::numeric_limits<double>::infinity()), 1)));
    jit.rotateRight64(TrustedImm32(1), bits);
    jit.add64(TrustedImm64(JSValue::DoubleEncodeOffset), bits);
    return isHole;
}

static Jump branchIfNotWritable(MacroAssembler& jit, IndexingType shape, RegisterID indexingByte)
{
    jit.and32(TrustedImm32(IndexingShapeMask | CopyOnWrite), indexingByte);
    return jit.branch32(MacroAssembler::NotEqual, indexingByte, TrustedImm32(shape));
}

// Goes on behind its code only if the lock could not be had.
static void changeUnderLock(MacroAssembler& jit, IndexingType shape, RegisterID object, RegisterID butterfly, RegisterID scratch, JumpList& done, JumpList& failed, NOESCAPE const Invocable<void(JumpList&)> auto& change)
{
    JumpList notLocked = CellLockAssembler::tryLock(jit, object, scratch, butterfly);
    JumpList givesUp = branchIfNotWritable(jit, shape, scratch);
    jit.loadPtr(butterflyOf(object), butterfly);
    change(givesUp);
    CellLockAssembler::unlockWithoutBits(jit, object, butterfly);
    done.append(jit.jump());

    givesUp.link(&jit);
    CellLockAssembler::unlockWithoutBits(jit, object, butterfly);
    failed.append(jit.jump());
    notLocked.link(&jit);
}

JumpList loadLength(MacroAssembler& jit, RegisterID object, RegisterID result, RegisterID scratch)
{
    JumpList failed = loadButterfly(jit, UndecidedShape, ContiguousShape, ShapesBetween::Yes, object, scratch, result);
    jit.load32(lengthOf(result), result);
    return failed;
}

static JumpList loadElementOfEitherShape(MacroAssembler& jit, IndexingType shape, IndexingType otherShape, RegisterID object, RegisterID index, RegisterID result, RegisterID header, RegisterID butterfly)
{
    JumpList failed = loadButterfly(jit, shape, otherShape, ShapesBetween::No, object, header, butterfly);
    failed.append(Ordering::branch32AndMakeDependent(jit, MacroAssembler::AboveOrEqual, index, lengthOf(butterfly), butterfly));
    jit.load64(slotOf(butterfly, index), result);
    failed.append(Ordering::branch32AndMakeDependent(jit, MacroAssembler::NotEqual, header, Ordering::behind(jit, result, headerOf(object)), butterfly));
    failed.append(Ordering::branch32AndMakeDependent(jit, MacroAssembler::AboveOrEqual, index, lengthOf(butterfly), result));
    failed.append(boxUnlessHole(jit, shape, result));
    return failed;
}

JumpList loadElement(MacroAssembler& jit, IndexingType shape, RegisterID object, RegisterID index, RegisterID result, RegisterID header, RegisterID butterfly)
{
    return loadElementOfEitherShape(jit, shape, shape, object, index, result, header, butterfly);
}

JumpList loadBoxedElement(MacroAssembler& jit, RegisterID object, RegisterID index, RegisterID result, RegisterID header, RegisterID butterfly)
{
    return loadElementOfEitherShape(jit, Int32Shape, ContiguousShape, object, index, result, header, butterfly);
}

JumpList storeElement(MacroAssembler& jit, IndexingType shape, Bound bound, RegisterID object, RegisterID index, RegisterID bits, RegisterID butterfly, RegisterID scratch, const ScopedLambda<void(RegisterID)>& loadVM)
{
    JumpList done;
    JumpList failed;
    changeUnderLock(jit, shape, object, butterfly, scratch, done, failed, [&](JumpList& givesUp) {
        givesUp.append(jit.branch32(MacroAssembler::AboveOrEqual, index, bound == Bound::Length ? lengthOf(butterfly) : vectorLengthOf(butterfly)));
        jit.store64(bits, slotOf(butterfly, index));
        if (bound == Bound::Length)
            return;
        Jump isBelowLength = jit.branch32(MacroAssembler::Below, index, lengthOf(butterfly));
        jit.add32(TrustedImm32(1), index, scratch);
        jit.store32(scratch, lengthOf(butterfly));
        isBelowLength.link(&jit);
    });

    // JSObject::tryOverwriteElement()
    loadVM(scratch);
    jit.loadPtr(Address(scratch, VM::offsetOfSlotOfMachineCode()), scratch);
    JumpList givesUp = CellLockAssembler::tryLockShared(jit, object, scratch, butterfly);
    givesUp.append(branchIfNotWritable(jit, shape, butterfly));
    jit.loadPtr(butterflyOf(object), butterfly);
    givesUp.append(jit.branch32(MacroAssembler::AboveOrEqual, index, lengthOf(butterfly)));
    jit.store64(bits, slotOf(butterfly, index));
    CellLockAssembler::unlockShared(jit, scratch);
    done.append(jit.jump());

    givesUp.link(&jit);
    CellLockAssembler::unlockShared(jit, scratch);
    failed.append(jit.jump());
    done.link(&jit);
    return failed;
}

JumpList push(MacroAssembler& jit, IndexingType shape, RegisterID array, RegisterID bits, RegisterID length, RegisterID butterfly)
{
    JumpList done;
    JumpList failed;
    changeUnderLock(jit, shape, array, butterfly, length, done, failed, [&](JumpList& givesUp) {
        jit.load32(lengthOf(butterfly), length);
        givesUp.append(jit.branch32(MacroAssembler::AboveOrEqual, length, vectorLengthOf(butterfly)));
        jit.store64(bits, slotOf(butterfly, length));
        jit.add32(TrustedImm32(1), length);
        jit.store32(length, lengthOf(butterfly));
    });
    failed.append(jit.jump());
    done.link(&jit);
    return failed;
}

JumpList pop(MacroAssembler& jit, IndexingType shape, RegisterID array, RegisterID result, RegisterID length, RegisterID butterfly)
{
    JumpList done;
    JumpList failed;
    changeUnderLock(jit, shape, array, butterfly, length, done, failed, [&](JumpList& givesUp) {
        jit.load32(lengthOf(butterfly), length);
        givesUp.append(jit.branchTest32(MacroAssembler::Zero, length));
        jit.sub32(TrustedImm32(1), length);
        jit.load64(slotOf(butterfly, length), result);
        givesUp.append(boxUnlessHole(jit, shape, result));
        jit.store32(length, lengthOf(butterfly));
        jit.store64(TrustedImm64(shape == DoubleShape ? PNaNAsBits : JSValue::encode(JSValue())), slotOf(butterfly, length));
    });
    failed.append(jit.jump());
    done.link(&jit);
    return failed;
}

} // namespace JSC::ElementAssembler

#endif // ENABLE(JIT)
