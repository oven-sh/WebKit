/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(JIT)

#include "AssemblyHelpers.h"
#include "IndexingType.h"
#include "MacroAssembler.h"
#include "StructureID.h"
#include "ThreadsAccessAssembler.h"
#include <wtf/ScopedLambda.h>

// Accesses to the elements of an object that other threads may be changing ("Elements" in docs/ThreadsJIT.md). Each stands alone:
// all that it takes for granted is a cell. It jumps if it has done nothing, and then holds no lock.
//
// A shape is Int32Shape, DoubleShape or ContiguousShape. Indexes and lengths are zero-extended. An element that is loaded is a JSValue.
// The bits to store are a JSValue that fits the shape, or for DoubleShape those of a double that is no NaN. The write barrier is left to the caller.
// Inputs are kept, and may share a register only with each other. The macro assembler's own registers are used.
namespace JSC::ElementAssembler {

using JumpList = MacroAssembler::JumpList;
using RegisterID = MacroAssembler::RegisterID;

// For an object that the thread has seen to have the shape, which can also be UndecidedShape. The butterfly can be read as that shape for good.
[[nodiscard]] JumpList loadButterflyOfTestedShape(MacroAssembler&, IndexingType shape, RegisterID object, RegisterID result);

// A change of several elements may be under way.
[[nodiscard]] MacroAssembler::Jump branchIfHeld(MacroAssembler&, RegisterID object);

// Of any of those shapes, or UndecidedShape. It does not test for an array.
[[nodiscard]] JumpList loadLength(MacroAssembler&, RegisterID object, RegisterID result, RegisterID scratch);

// Behind the load of an element. An append stores that before the length, so a length from before a pop() can lead to one that is not in the array yet.
[[nodiscard]] MacroAssembler::Jump branchIfNotYetAppended(MacroAssembler&, RegisterID butterfly, RegisterID index, RegisterID bits);

// Jumps for a hole too, which has to be looked at again under the lock.
[[nodiscard]] JumpList loadElement(MacroAssembler&, IndexingType shape, RegisterID object, RegisterID index, RegisterID result, RegisterID scratch1, RegisterID scratch2);
[[nodiscard]] JumpList loadElementOfTestedShape(MacroAssembler&, IndexingType shape, RegisterID object, RegisterID index, RegisterID result, RegisterID scratch);
// The same for either Int32Shape or ContiguousShape.
[[nodiscard]] JumpList loadBoxedElement(MacroAssembler&, RegisterID object, RegisterID index, RegisterID result, RegisterID scratch1, RegisterID scratch2);

// These three are shared writes, for elementsMayMove() and for ArrayStorageShape, which stands for SlowPutArrayStorageShape too. The length is an int32.
[[nodiscard]] JumpList loadMovingLength(MacroAssembler&, RegisterID object, RegisterID result, RegisterID scratch);
[[nodiscard]] JumpList loadMovingElement(MacroAssembler&, IndexingType shape, RegisterID object, RegisterID index, RegisterID result, RegisterID scratch);
// If it jumps for a hole, scratch2 is zero.
[[nodiscard]] JumpList overwriteInArrayStorage(MacroAssembler&, RegisterID object, RegisterID index, RegisterID bits, RegisterID scratch1, RegisterID scratch2);

// An object that has not escaped needs no write.
enum class IsPrivate : bool { No, Yes };

// Fills a hole of the vector, or pushes if there is no index. Gives the index behind the new element.
[[nodiscard]] JumpList addToArrayStorage(AssemblyHelpers&, JSGlobalObject*, RegisterID object, std::optional<RegisterID> index, RegisterID bits, RegisterID result, RegisterID scratch, IsPrivate);

// The object has been seen to have the shape.
enum class Bound : bool { Length, Vector };
[[nodiscard]] JumpList storeElement(MacroAssembler&, IndexingType shape, Bound, RegisterID object, RegisterID index, RegisterID bits, RegisterID scratch1, RegisterID scratch2, IsPrivate = IsPrivate::No);

// The bits to store for a JSValue. Jumps unless it fits DoubleShape.
[[nodiscard]] MacroAssembler::Jump convertToDoubleElement(AssemblyHelpers&, RegisterID value, RegisterID bits, FPRReg scratch);

// Gives the new length.
[[nodiscard]] JumpList push(MacroAssembler&, IndexingType shape, RegisterID array, RegisterID bits, RegisterID result, RegisterID scratch, IsPrivate = IsPrivate::No);

// `loadBits` is generated once and runs for each index below the count, which is not zero. It loads into `bits`.
[[nodiscard]] JumpList pushSeveral(MacroAssembler&, IndexingType shape, RegisterID array, RegisterID count, RegisterID result, RegisterID index, RegisterID bits, RegisterID scratch, ThreadsAccess::RunsBarrier, const ScopedLambda<void()>& loadBits);

[[nodiscard]] JumpList pop(MacroAssembler&, IndexingType shape, RegisterID array, RegisterID result, RegisterID scratch1, RegisterID scratch2, IsPrivate = IsPrivate::No);

// Only by a few elements, or by none. The upper half of `length` is ignored.
[[nodiscard]] JumpList shorten(MacroAssembler&, IndexingType shape, RegisterID array, RegisterID length, RegisterID scratch1, RegisterID scratch2);

// Falls through if the array has one of the structures, which are of that shape, and no such element.
[[nodiscard]] JumpList testForAbsence(MacroAssembler&, IndexingType shape, StructureID, StructureID ifCopyOnWrite, RegisterID array, RegisterID index, RegisterID scratch1, RegisterID scratch2, IsPrivate = IsPrivate::No);

// In a write, for an object that has had the shape.
[[nodiscard]] int32_t bitsAgainstOverwriting(IndexingType shape);

// See "Holds" in docs/ThreadsJIT.md. If holdVector() fails, it leaves the slot to LoopHolds::tryHoldVector() or releaseVectors().
[[nodiscard]] MacroAssembler::Jump branchIfOtherVectorIsHeld(MacroAssembler&, unsigned slot, RegisterID vm, RegisterID butterfly);
[[nodiscard]] MacroAssembler::Jump branchIfIndexIsNotHeld(MacroAssembler&, unsigned slot, RegisterID vm, RegisterID index);
[[nodiscard]] JumpList holdVector(MacroAssembler&, unsigned slot, IndexingType shape, RegisterID vm, RegisterID array, RegisterID butterfly, RegisterID scratch);
[[nodiscard]] JumpList branchIfVectorIsHeld(MacroAssembler&, RegisterID vm, RegisterID cell, RegisterID scratch);
void releaseVectors(MacroAssembler&, unsigned numberOfSlots, RegisterID vm, RegisterID scratch);

// JSArrayIterator::tryAdvance(), but for the end. The new index is a JSValue.
[[nodiscard]] JumpList advanceIterator(MacroAssembler&, RegisterID iterator, RegisterID index, RegisterID newIndex, RegisterID scratch1, RegisterID scratch2);

} // namespace JSC::ElementAssembler

#endif // ENABLE(JIT)
