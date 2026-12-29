/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(JIT)

#include "IndexingType.h"
#include "MacroAssembler.h"
#include <wtf/ScopedLambda.h>

// Accesses to the elements of an object that other threads may be changing ("Elements" in docs/ThreadsJIT.md). Each stands alone:
// all that it takes for granted is a cell that can have no owner. It jumps if it has done nothing, and then holds no lock.
//
// A shape is Int32Shape, DoubleShape or ContiguousShape. Indexes and lengths are zero-extended. An element that is loaded is a JSValue.
// The bits to store are a JSValue that fits the shape, or for DoubleShape those of a double that is no NaN. The write barrier is left to the caller.
// Inputs are kept, and may share a register only with each other. The macro assembler's own registers are used.
namespace JSC::ElementAssembler {

using JumpList = MacroAssembler::JumpList;
using RegisterID = MacroAssembler::RegisterID;

// For an object that the thread has seen to have the shape, which can also be UndecidedShape. The butterfly can be read as that shape for good.
[[nodiscard]] JumpList loadButterflyOfTestedShape(MacroAssembler&, IndexingType shape, RegisterID object, RegisterID result);

// Of any of those shapes, or UndecidedShape. It does not test for an array.
[[nodiscard]] JumpList loadLength(MacroAssembler&, RegisterID object, RegisterID result, RegisterID scratch);

// Jumps for a hole too, which has to be looked at again under the lock.
[[nodiscard]] JumpList loadElement(MacroAssembler&, IndexingType shape, RegisterID object, RegisterID index, RegisterID result, RegisterID scratch1, RegisterID scratch2);
// The same for either Int32Shape or ContiguousShape.
[[nodiscard]] JumpList loadBoxedElement(MacroAssembler&, RegisterID object, RegisterID index, RegisterID result, RegisterID scratch);

enum class Bound : bool { Length, Vector };
[[nodiscard]] JumpList storeElement(MacroAssembler&, IndexingType shape, Bound, RegisterID object, RegisterID index, RegisterID bits, RegisterID scratch1, RegisterID scratch2, const ScopedLambda<void(RegisterID)>& loadVM);

// Gives the new length.
[[nodiscard]] JumpList push(MacroAssembler&, IndexingType shape, RegisterID array, RegisterID bits, RegisterID result, RegisterID scratch);

[[nodiscard]] JumpList pop(MacroAssembler&, IndexingType shape, RegisterID array, RegisterID result, RegisterID scratch1, RegisterID scratch2);

} // namespace JSC::ElementAssembler

#endif // ENABLE(JIT)
