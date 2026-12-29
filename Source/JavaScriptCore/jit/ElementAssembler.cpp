/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ElementAssembler.h"

#if ENABLE(JIT)

#include "AOTOwnership.h"
#include "ArrayPrototype.h"
#include "Butterfly.h"
#include "CellLockAssembler.h"
#include "CompileForSize.h"
#include "JSArrayIterator.h"
#include "JSObject.h"
#include "LoopHolds.h"
#include "ObjectPrototype.h"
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

static constexpr int32_t elementsMayMoveBit = TypeInfoPerCellBit << 8 * (JSCell::typeInfoFlagsOffset() - JSCell::indexingTypeAndMiscOffset());
static constexpr int32_t bitsTestedByReaders = IndexingShapeMask | ThreadLocks::heldBit | elementsMayMoveBit;

BEGIN_COMPILE_FOR_SIZE

// A shape only gets greater, unless elementsMayMoveBit is set. So a later one has a bit that this one lacks.
static Jump branchIfNoLongerReadable(MacroAssembler& jit, IndexingType shape, RegisterID object, RegisterID butterfly)
{
    return jit.branchTest32(MacroAssembler::NonZero, Ordering::behind(jit, butterfly, headerOf(object)), TrustedImm32(bitsTestedByReaders & ~shape));
}

static JumpList loadButterfly(MacroAssembler& jit, IndexingType shape, RegisterID object, RegisterID butterfly)
{
    jit.load32(headerOf(object), butterfly);
    jit.and32(TrustedImm32(bitsTestedByReaders), butterfly);
    JumpList failed = jit.branch32(MacroAssembler::NotEqual, butterfly, TrustedImm32(shape));
    jit.loadPtr(Ordering::behind32(jit, butterfly, butterflyOf(object)), butterfly);
    failed.append(branchIfNoLongerReadable(jit, shape, object, butterfly));
    return failed;
}

JumpList loadButterflyOfTestedShape(MacroAssembler& jit, IndexingType shape, RegisterID object, RegisterID butterfly)
{
    if (hasWeakMemoryOrder)
        return loadButterfly(jit, shape, object, butterfly);
    jit.loadPtr(butterflyOf(object), butterfly);
    return branchIfNoLongerReadable(jit, shape, object, butterfly);
}

Jump branchIfHeld(MacroAssembler& jit, RegisterID object)
{
    return jit.branchTest8(MacroAssembler::NonZero, headerOf(object), TrustedImm32(ThreadLocks::heldBit));
}

static Jump boxUnlessHole(MacroAssembler& jit, IndexingType shape, RegisterID bits)
{
    // The butterfly may have been converted since.
    if (shape == Int32Shape)
        return jit.branch64(MacroAssembler::Below, bits, TrustedImm64(JSValue::NumberTag));
    if (shape != DoubleShape)
        return jit.branchTest64(MacroAssembler::Zero, bits);
    // With the sign as the lowest bit, only a NaN is above the infinities.
    jit.rotateRight64(TrustedImm32(63), bits);
    Jump isHole = jit.branch64(MacroAssembler::Above, bits, TrustedImm64(std::rotl(std::bit_cast<uint64_t>(-std::numeric_limits<double>::infinity()), 1)));
    jit.rotateRight64(TrustedImm32(1), bits);
    jit.add64(TrustedImm64(JSValue::DoubleEncodeOffset), bits);
    return isHole;
}

// From UndecidedShape on.
static constexpr IndexingType anyShape = IndexingModeMask;

static Jump branchIfNotWritable(MacroAssembler& jit, IndexingType shape, RegisterID indexingByte)
{
    jit.and32(TrustedImm32(IndexingShapeMask | CopyOnWrite), indexingByte);
    if (shape != anyShape && shape != ArrayStorageShape)
        return jit.branch32(MacroAssembler::NotEqual, indexingByte, TrustedImm32(shape));
    IndexingType first = shape == anyShape ? UndecidedShape : shape;
    jit.sub32(TrustedImm32(first), indexingByte);
    return jit.branch32(MacroAssembler::Above, indexingByte, TrustedImm32(SlowPutArrayStorageShape - first));
}

// Goes on behind its code only for a private object.
static void emitWrite(MacroAssembler& jit, IsPrivate isPrivate, ThreadsAccess::WriteMode mode, RegisterID object, RegisterID vm, RegisterID scratch, JumpList& done, JumpList& failed, const ScopedLambda<void(JumpList&)>& body, ThreadsAccess::RunsBarrier runsBarrier = ThreadsAccess::RunsBarrier::No)
{
    RELEASE_ASSERT(isPrivate == IsPrivate::No || runsBarrier == ThreadsAccess::RunsBarrier::No);
    if (isPrivate == IsPrivate::Yes)
        return body(failed);

    jit.loadCurrentVM(vm);
    auto begin = ThreadsAccess::beginWrite(jit, vm, object, scratch, mode);
    JumpList givesUp;
    body(givesUp);
    jit.loadCurrentVM(vm);
    auto end = ThreadsAccess::endWrite(jit, vm, runsBarrier);
    done.append(jit.jump());

    givesUp.link(&jit);
    jit.loadCurrentVM(vm);
    auto endWithoutChange = ThreadsAccess::endWrite(jit, vm, ThreadsAccess::RunsBarrier::No);
    failed.append(jit.jump());

    for (auto& slowPath : { begin, end, endWithoutChange })
        slowPath.generate(jit);
}

// Readers do not see a section, so the change keeps its stores in order.
static void changeInWrite(MacroAssembler& jit, IsPrivate isPrivate, ThreadsAccess::WriteMode mode, IndexingType shape, RegisterID object, RegisterID butterfly, RegisterID scratch, JumpList& done, JumpList& failed, const ScopedLambda<void(JumpList&)>& change, ThreadsAccess::RunsBarrier runsBarrier = ThreadsAccess::RunsBarrier::No)
{
    emitWrite(jit, isPrivate, mode, object, butterfly, scratch, done, failed, [&](JumpList& givesUp) {
        jit.load8(headerOf(object), scratch);
        givesUp.append(branchIfNotWritable(jit, shape, scratch));
        jit.loadPtr(butterflyOf(object), butterfly);
        change(givesUp);
    }, runsBarrier);
}

JumpList loadLength(MacroAssembler& jit, RegisterID object, RegisterID result, RegisterID header)
{
    jit.load32(headerOf(object), header);
    jit.and32(TrustedImm32(bitsTestedByReaders), header, result);
    jit.sub32(TrustedImm32(UndecidedShape), result);
    JumpList failed = jit.branch32(MacroAssembler::Above, result, TrustedImm32(ContiguousShape - UndecidedShape));
    jit.loadPtr(Ordering::behind32(jit, header, butterflyOf(object)), result);
    failed.append(jit.branch32(MacroAssembler::NotEqual, header, Ordering::behind(jit, result, headerOf(object))));
    jit.load32(lengthOf(result), result);
    return failed;
}

Jump branchIfNotYetAppended(MacroAssembler& jit, RegisterID butterfly, RegisterID index, RegisterID bits)
{
    return jit.branch32(MacroAssembler::AboveOrEqual, index, Ordering::behind(jit, bits, lengthOf(butterfly)));
}

static JumpList loadBelowLength(MacroAssembler& jit, RegisterID butterfly, RegisterID index, RegisterID result)
{
    JumpList failed = jit.branch32(MacroAssembler::AboveOrEqual, index, lengthOf(butterfly));
    jit.load64(slotOf(butterfly, index), result);
    failed.append(branchIfNotYetAppended(jit, butterfly, index, result));
    return failed;
}

JumpList loadElement(MacroAssembler& jit, IndexingType shape, RegisterID object, RegisterID index, RegisterID result, RegisterID butterfly, RegisterID)
{
    JumpList failed = loadButterfly(jit, shape, object, butterfly);
    failed.append(loadBelowLength(jit, butterfly, index, result));
    failed.append(boxUnlessHole(jit, shape, result));
    return failed;
}

JumpList loadElementOfTestedShape(MacroAssembler& jit, IndexingType shape, RegisterID object, RegisterID index, RegisterID result, RegisterID butterfly)
{
    JumpList failed = loadButterflyOfTestedShape(jit, shape, object, butterfly);
    failed.append(loadBelowLength(jit, butterfly, index, result));
    failed.append(boxUnlessHole(jit, shape, result));
    return failed;
}

JumpList loadBoxedElement(MacroAssembler& jit, RegisterID object, RegisterID index, RegisterID result, RegisterID header, RegisterID butterfly)
{
    static_assert(hasOneBitSet(ContiguousShape - Int32Shape) && !(ContiguousShape & Int32Shape));
    jit.load32(headerOf(object), header);
    jit.and32(TrustedImm32(bitsTestedByReaders), header, result);
    jit.sub32(TrustedImm32(Int32Shape), result);
    JumpList failed = jit.branchTest32(MacroAssembler::NonZero, result, TrustedImm32(~(ContiguousShape - Int32Shape)));
    jit.loadPtr(Ordering::behind32(jit, header, butterflyOf(object)), butterfly);
    failed.append(jit.branch32(MacroAssembler::NotEqual, header, Ordering::behind(jit, butterfly, headerOf(object))));
    failed.append(loadBelowLength(jit, butterfly, index, result));
    failed.append(boxUnlessHole(jit, ContiguousShape, result));
    Jump isContiguous = jit.branchTest32(MacroAssembler::NonZero, header, TrustedImm32(ContiguousShape));
    failed.append(boxUnlessHole(jit, Int32Shape, result));
    isContiguous.link(&jit);
    return failed;
}

// In these two, the branch on the result keeps its load in front of the store that ends the write.
JumpList loadMovingLength(MacroAssembler& jit, RegisterID object, RegisterID result, RegisterID butterfly)
{
    JumpList done;
    JumpList failed;
    changeInWrite(jit, IsPrivate::No, ThreadsAccess::WriteMode::Shared, anyShape, object, butterfly, result, done, failed, [&](JumpList& givesUp) {
        // The mark of Thread.restrict(), which leaves no element in the vector.
        givesUp.append(jit.branchTest8(MacroAssembler::NonZero, Address(object, JSCell::typeInfoFlagsOffset()), TrustedImm32(OverridesGetPrototype)));
        jit.load32(lengthOf(butterfly), result);
        givesUp.append(jit.branch32(MacroAssembler::LessThan, result, TrustedImm32(0)));
    });
    done.link(&jit);
    return failed;
}

JumpList loadMovingElement(MacroAssembler& jit, IndexingType shape, RegisterID object, RegisterID index, RegisterID result, RegisterID butterfly)
{
    JumpList done;
    JumpList failed;
    bool hasStorage = shape == ArrayStorageShape;
    changeInWrite(jit, IsPrivate::No, ThreadsAccess::WriteMode::Shared, shape, object, butterfly, result, done, failed, [&](JumpList& givesUp) {
        givesUp.append(jit.branch32(MacroAssembler::AboveOrEqual, index, hasStorage ? vectorLengthOf(butterfly) : lengthOf(butterfly)));
        jit.load64(slotOf(butterfly, index).withOffset(hasStorage ? ArrayStorage::vectorOffset() : 0), result);
        givesUp.append(boxUnlessHole(jit, shape, result));
    });
    done.link(&jit);
    return failed;
}

JumpList overwriteInArrayStorage(MacroAssembler& jit, RegisterID object, RegisterID index, RegisterID bits, RegisterID butterfly, RegisterID scratch)
{
    JumpList done;
    JumpList failed;
    changeInWrite(jit, IsPrivate::No, ThreadsAccess::WriteMode::Shared, ArrayStorageShape, object, butterfly, scratch, done, failed, [&](JumpList& givesUp) {
        auto slot = slotOf(butterfly, index).withOffset(ArrayStorage::vectorOffset());
        jit.move(TrustedImm32(1), scratch);
        givesUp.append(jit.branch32(MacroAssembler::AboveOrEqual, index, vectorLengthOf(butterfly)));
        jit.load64(slot, scratch);
        givesUp.append(jit.branchTest64(MacroAssembler::Zero, scratch));
        Ordering::storeRelease64(jit, bits, slot);
    });
    done.link(&jit);
    return failed;
}

// JSObject::attemptToInterceptPutByIndexOnHole(). In a bad time, an indexed accessor of Array.prototype shows only as a sparse map.
static JumpList branchIfHolesMayBeIntercepted(AssemblyHelpers& jit, JSGlobalObject* globalObject, RegisterID object, RegisterID scratch)
{
    JumpList areNot = jit.branchTest8(MacroAssembler::Zero, headerOf(object), TrustedImm32(SlowPutArrayStorageShape & ~ArrayStorageShape));
    // It had that shape when all other threads were stopped, and keeps it.
    if (!globalObject->isHavingABadTime() || !hasSlowPutArrayStorage(globalObject->arrayPrototype()->indexingType())) {
        Jump mayBe = jit.jump();
        areNot.link(&jit);
        return mayBe;
    }

    StructureID original = globalObject->originalArrayStructureForIndexingType(ArrayWithSlowPutArrayStorage)->id();
    JumpList mayBe = jit.branch32(MacroAssembler::NotEqual, Address(object, JSCell::structureIDOffset()), TrustedImm32(original.bits()));

    MacroAssembler::TrustedImmPtr prototype(globalObject->arrayPrototype());
    jit.move(prototype, scratch);
    jit.emitLoadStructure(scratch, scratch);
    mayBe.append(jit.branchPtr(MacroAssembler::NotEqual, Address(scratch, Structure::prototypeOffset()), MacroAssembler::TrustedImmPtr(globalObject->objectPrototype())));
    jit.move(prototype, scratch);
    jit.loadPtr(butterflyOf(scratch), scratch);
    mayBe.append(jit.branchTestPtr(MacroAssembler::NonZero, Address(scratch, ArrayStorage::sparseMapOffset())));
    areNot.append(jit.branchIfInlineWatchpointSetIsStillValid(globalObject->objectPrototypeChainIsSaneWatchpointSet(), scratch));
    mayBe.append(jit.jump());
    areNot.link(&jit);
    return mayBe;
}

JumpList addToArrayStorage(AssemblyHelpers& jit, JSGlobalObject* globalObject, RegisterID object, std::optional<RegisterID> givenIndex, RegisterID bits, RegisterID end, RegisterID butterfly, IsPrivate isPrivate)
{
    JumpList done;
    JumpList failed;
    changeInWrite(jit, isPrivate, ThreadsAccess::WriteMode::Exclusive, ArrayStorageShape, object, butterfly, end, done, failed, [&](JumpList& givesUp) {
        givesUp.append(branchIfHolesMayBeIntercepted(jit, globalObject, object, end));
        RegisterID index = givenIndex.value_or(end);
        if (!givenIndex)
            jit.load32(lengthOf(butterfly), index);
        auto slot = slotOf(butterfly, index).withOffset(ArrayStorage::vectorOffset());
        givesUp.append(jit.branch32(MacroAssembler::AboveOrEqual, index, vectorLengthOf(butterfly)));
        if (givenIndex)
            givesUp.append(jit.branchTest64(MacroAssembler::NonZero, slot));
        Ordering::storeRelease64(jit, bits, slot);
        jit.add32(TrustedImm32(1), Address(butterfly, ArrayStorage::numValuesInVectorOffset()));
        jit.add32(TrustedImm32(1), index, end);
        JumpList isWithinLength;
        if (givenIndex)
            isWithinLength = jit.branch32(MacroAssembler::BelowOrEqual, end, lengthOf(butterfly));
        jit.store32(end, lengthOf(butterfly));
        isWithinLength.link(&jit);
    });
    done.link(&jit);
    return failed;
}

JumpList storeElement(MacroAssembler& jit, IndexingType shape, Bound bound, RegisterID object, RegisterID index, RegisterID bits, RegisterID butterfly, RegisterID scratch, IsPrivate isPrivate)
{
    JumpList done;
    JumpList failed;
    if (bound == Bound::Length || isPrivate == IsPrivate::No) {
        // This length only picks the kind of write. Threads that overwrite in exclusive ones would never get to share the object.
        JumpList isUnknown;
        if (bound == Bound::Vector) {
            isUnknown = loadButterflyOfTestedShape(jit, shape, object, butterfly);
            failed.append(jit.branch32(MacroAssembler::AboveOrEqual, index, lengthOf(butterfly)));
        }
        // JSObject::tryOverwriteElement()
        auto overwrite = jit.label();
        changeInWrite(jit, isPrivate, ThreadsAccess::WriteMode::Shared, shape, object, butterfly, scratch, done, failed, [&](JumpList& givesUp) {
            givesUp.append(jit.branch32(MacroAssembler::AboveOrEqual, index, lengthOf(butterfly)));
            Ordering::storeRelease64(jit, bits, slotOf(butterfly, index));
        });
        if (!isUnknown.empty()) {
            isUnknown.link(&jit);
            jit.branchTest8(MacroAssembler::NonZero, headerOf(object), CellLockAssembler::bothBits).linkTo(overwrite, &jit);
        }
    }
    if (bound == Bound::Vector) {
        std::exchange(failed, { }).link(&jit);
        changeInWrite(jit, isPrivate, ThreadsAccess::WriteMode::Exclusive, shape, object, butterfly, scratch, done, failed, [&](JumpList& givesUp) {
            givesUp.append(jit.branch32(MacroAssembler::AboveOrEqual, index, vectorLengthOf(butterfly)));
            Ordering::storeRelease64(jit, bits, slotOf(butterfly, index));
            Jump isBelowLength = jit.branch32(MacroAssembler::Below, index, lengthOf(butterfly));
            jit.add32(TrustedImm32(1), index, scratch);
            Ordering::storeRelease32(jit, scratch, lengthOf(butterfly));
            isBelowLength.link(&jit);
        });
    }
    done.link(&jit);
    return failed;
}

Jump convertToDoubleElement(AssemblyHelpers& jit, RegisterID value, RegisterID bits, FPRReg number)
{
    // What is no double becomes a NaN.
    jit.unboxDoubleWithoutAssertions(value, bits, number);
    Jump isDouble = jit.branchIfNotNaN(number);
    Jump doesNotFit = jit.branchIfNotInt32(value);
    jit.convertInt32ToDouble(value, number);
    jit.moveDoubleTo64(number, bits);
    isDouble.link(&jit);
    return doesNotFit;
}

JumpList push(MacroAssembler& jit, IndexingType shape, RegisterID array, RegisterID bits, RegisterID length, RegisterID butterfly, IsPrivate isPrivate)
{
    JumpList done;
    JumpList failed;
    changeInWrite(jit, isPrivate, ThreadsAccess::WriteMode::Exclusive, shape, array, butterfly, length, done, failed, [&](JumpList& givesUp) {
        jit.load32(lengthOf(butterfly), length);
        givesUp.append(jit.branch32(MacroAssembler::AboveOrEqual, length, vectorLengthOf(butterfly)));
        Ordering::storeRelease64(jit, bits, slotOf(butterfly, length));
        jit.add32(TrustedImm32(1), length);
        Ordering::storeRelease32(jit, length, lengthOf(butterfly));
    });
    done.link(&jit);
    return failed;
}

JumpList pushSeveral(MacroAssembler& jit, IndexingType shape, RegisterID array, RegisterID count, RegisterID length, RegisterID index, RegisterID bits, RegisterID butterfly, ThreadsAccess::RunsBarrier runsBarrier, const ScopedLambda<void()>& loadBits)
{
    JumpList done;
    JumpList failed;
    changeInWrite(jit, IsPrivate::No, ThreadsAccess::WriteMode::Exclusive, shape, array, butterfly, length, done, failed, [&](JumpList& givesUp) {
        jit.load32(lengthOf(butterfly), length);
        jit.add32(length, count, index);
        givesUp.append(jit.branch32(MacroAssembler::Above, index, vectorLengthOf(butterfly)));
        jit.move(TrustedImm32(0), index);
        auto loop = jit.label();
        loadBits();
        Ordering::storeRelease64(jit, bits, slotOf(butterfly, length));
        jit.add32(TrustedImm32(1), length);
        jit.add32(TrustedImm32(1), index);
        jit.branch32(MacroAssembler::Below, index, count).linkTo(loop, &jit);
        Ordering::storeRelease32(jit, length, lengthOf(butterfly));
    }, runsBarrier);
    done.link(&jit);
    return failed;
}

JumpList pop(MacroAssembler& jit, IndexingType shape, RegisterID array, RegisterID result, RegisterID length, RegisterID butterfly, IsPrivate isPrivate)
{
    JumpList done;
    JumpList failed;
    changeInWrite(jit, isPrivate, ThreadsAccess::WriteMode::Exclusive, shape, array, butterfly, length, done, failed, [&](JumpList& givesUp) {
        jit.load32(lengthOf(butterfly), length);
        jit.move(TrustedImm32(JSValue::ValueUndefined), result);
        Jump isEmpty = jit.branchTest32(MacroAssembler::Zero, length);
        jit.sub32(TrustedImm32(1), length);
        jit.load64(slotOf(butterfly, length), result);
        givesUp.append(boxUnlessHole(jit, shape, result));
        jit.store32(length, lengthOf(butterfly));
        Ordering::fenceStores(jit);
        jit.store64(TrustedImm64(shape == DoubleShape ? PNaNAsBits : JSValue::encode(JSValue())), slotOf(butterfly, length));
        isEmpty.link(&jit);
    });
    done.link(&jit);
    return failed;
}

JumpList shorten(MacroAssembler& jit, IndexingType shape, RegisterID array, RegisterID length, RegisterID index, RegisterID butterfly)
{
    // Beyond this, JSArray::setLength() may give the array a smaller butterfly.
    constexpr int32_t maxElementsToClear = 64;
    JumpList done;
    JumpList failed;
    changeInWrite(jit, IsPrivate::No, ThreadsAccess::WriteMode::Exclusive, shape, array, butterfly, index, done, failed, [&](JumpList& givesUp) {
        jit.load32(lengthOf(butterfly), index);
        Jump isSame = jit.branch32(MacroAssembler::Equal, length, index);
        givesUp.append(jit.branch32(MacroAssembler::Above, length, index));
        jit.sub32(length, index);
        givesUp.append(jit.branch32(MacroAssembler::Above, index, TrustedImm32(maxElementsToClear)));
        jit.add32(length, index);
        jit.store32(length, lengthOf(butterfly));
        Ordering::fenceStores(jit);
        auto loop = jit.label();
        jit.sub32(TrustedImm32(1), index);
        jit.store64(TrustedImm64(shape == DoubleShape ? PNaNAsBits : JSValue::encode(JSValue())), slotOf(butterfly, index));
        jit.branch32(MacroAssembler::NotEqual, index, length).linkTo(loop, &jit);
        isSame.link(&jit);
    });
    done.link(&jit);
    return failed;
}

JumpList testForAbsence(MacroAssembler& jit, IndexingType shape, StructureID structure, StructureID ifCopyOnWrite, RegisterID array, RegisterID index, RegisterID butterfly, RegisterID scratch, IsPrivate isPrivate)
{
    JumpList done;
    JumpList failed = jit.branchTest32(MacroAssembler::Signed, index);
    emitWrite(jit, isPrivate, ThreadsAccess::WriteMode::Shared, array, butterfly, scratch, done, failed, [&](JumpList& givesUp) {
        jit.load32(Address(array, JSCell::structureIDOffset()), scratch);
        Jump hasStructure = jit.branch32(MacroAssembler::Equal, scratch, TrustedImm32(ifCopyOnWrite.bits()));
        givesUp.append(jit.branch32(MacroAssembler::NotEqual, scratch, TrustedImm32(structure.bits())));
        hasStructure.link(&jit);
        jit.loadPtr(butterflyOf(array), butterfly);
        JumpList isAbsent = jit.branch32(MacroAssembler::AboveOrEqual, index, lengthOf(butterfly));
        jit.load64(slotOf(butterfly, index), scratch);
        isAbsent.append(boxUnlessHole(jit, shape, scratch));
        givesUp.append(jit.jump());
        isAbsent.link(&jit);
    });
    done.link(&jit);
    return failed;
}

int32_t bitsAgainstOverwriting(IndexingType shape)
{
    return (IndexingShapeMask & ~shape) | CopyOnWrite | elementsMayMoveBit;
}

static Address loopHoldsOf(RegisterID vm) { return Address(vm, VM::offsetOfOwnership() + OBJECT_OFFSETOF(AOT::OwnershipWords, loopHolds)); }
static Address heldButterflyOf(RegisterID vm, unsigned slot) { return Address(vm, VM::offsetOfHeldVector(slot) + OBJECT_OFFSETOF(HeldVector, butterfly)); }
static Address heldLengthOf(RegisterID vm, unsigned slot) { return Address(vm, VM::offsetOfHeldVector(slot) + OBJECT_OFFSETOF(HeldVector, length)); }

Jump branchIfOtherVectorIsHeld(MacroAssembler& jit, unsigned slot, RegisterID vm, RegisterID butterfly)
{
    return jit.branchPtr(MacroAssembler::NotEqual, butterfly, heldButterflyOf(vm, slot));
}

Jump branchIfIndexIsNotHeld(MacroAssembler& jit, unsigned slot, RegisterID vm, RegisterID index)
{
    return jit.branch32(MacroAssembler::AboveOrEqual, index, heldLengthOf(vm, slot));
}

JumpList holdVector(MacroAssembler& jit, unsigned slot, IndexingType shape, RegisterID vm, RegisterID array, RegisterID butterfly, RegisterID scratch)
{
    jit.loadPtr(loopHoldsOf(vm), scratch);
    Ordering::storeRelease64(jit, array, Address(scratch, LoopHolds::offsetOfSlot(slot)));
    jit.load32(headerOf(array), scratch);
    jit.and32(TrustedImm32(AOT::Ownership::tagMask | AOT::Ownership::lockBits | bitsAgainstOverwriting(shape)), scratch);
    Jump isOwner = jit.branch32(MacroAssembler::Equal, scratch, Address(vm, VM::offsetOfOwnership() + OBJECT_OFFSETOF(AOT::OwnershipWords, owned)));
    jit.and32(TrustedImm32(~AOT::Ownership::tagMask), scratch);
    JumpList failed = jit.branch32(MacroAssembler::NotEqual, scratch, TrustedImm32(ThreadLocks::sharedBit));
    Ordering::fenceLoads(jit);
    jit.loadPtr(loopHoldsOf(vm), scratch);
    failed.append(jit.branch32(MacroAssembler::NotEqual, Address(scratch, LoopHolds::offsetOfLimitWithoutFence()), TrustedImm32(LoopHolds::limitOfSharedWords)));
    isOwner.link(&jit);

    failed.append(jit.branchPtr(MacroAssembler::NotEqual, butterfly, butterflyOf(array)));
    jit.storePtr(butterfly, heldButterflyOf(vm, slot));
    jit.load32(lengthOf(butterfly), scratch);
    jit.store32(scratch, heldLengthOf(vm, slot));
    return failed;
}

JumpList branchIfVectorIsHeld(MacroAssembler& jit, RegisterID vm, RegisterID cell, RegisterID scratch)
{
    JumpList isHeld;
    jit.loadPtr(loopHoldsOf(vm), scratch);
    for (unsigned slot = 0; slot < HeldVector::count; ++slot)
        isHeld.append(jit.branchPtr(MacroAssembler::Equal, Address(scratch, LoopHolds::offsetOfSlot(slot)), cell));
    return isHeld;
}

void releaseVectors(MacroAssembler& jit, unsigned numberOfSlots, RegisterID vm, RegisterID scratch)
{
    jit.loadPtr(loopHoldsOf(vm), scratch);
    Ordering::fenceStores(jit);
    for (unsigned slot = 0; slot < numberOfSlots; ++slot) {
        jit.store64(TrustedImm32(0), Address(scratch, LoopHolds::offsetOfSlot(slot)));
        jit.store32(TrustedImm32(0), heldLengthOf(vm, slot));
    }
}

JumpList advanceIterator(MacroAssembler& jit, RegisterID iterator, RegisterID index, RegisterID newIndex, RegisterID scratch1, RegisterID scratch2)
{
    Address field(iterator, JSArrayIterator::offsetOfInternalField(static_cast<unsigned>(JSArrayIterator::Field::Index)));
    JumpList done;
    JumpList failed = jit.branchTest32(MacroAssembler::Signed, newIndex);
    emitWrite(jit, IsPrivate::No, ThreadsAccess::WriteMode::Exclusive, iterator, scratch1, scratch2, done, failed, [&](JumpList& givesUp) {
        jit.or64(TrustedImm64(JSValue::NumberTag), index, scratch1);
        givesUp.append(jit.branch64(MacroAssembler::NotEqual, scratch1, field));
        jit.store64(newIndex, field);
    });
    done.link(&jit);
    return failed;
}

END_COMPILE_FOR_SIZE

} // namespace JSC::ElementAssembler

#endif // ENABLE(JIT)
