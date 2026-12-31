/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTOwnership.h"
#include "AOTStubAssembler.h"
#include "CellLockAssembler.h"

// Sections for generated code. One has no poll, and ends where an operation is called. Threads that read without the lock do not see it,
// so it stores a value and then releases the length, the order word or the structure that tells of it.
namespace JSC::AOT::Ownership {

#define AOT_OWNERSHIP_WORD(member) CCallHelpers::Address(instanceGPR, AOT_INSTANCE_OFFSET(ownership) + offsetof(OwnershipWords, member))

void emitBeginSection(CCallHelpers&, GPRReg cell);
void emitBeginSection(CCallHelpers&, GPRReg cell, GPRReg secondCell, GPRReg scratch);
void emitEndSection(CCallHelpers&);

enum class Owned : uint8_t { Cell, ReadableCell, Contiguous, Int32OrContiguous, Doubles };

// In a section. A cell that passes needs no write barrier either, and later loads of it need no ordering.
[[nodiscard]] CCallHelpers::JumpList branchUnlessOwned(CCallHelpers&, Owned, GPRReg cell, GPRReg scratch);

// The same for an array that is SharedWrite.
[[nodiscard]] CCallHelpers::JumpList loadButterflyIfWrittenByAll(CCallHelpers&, Owned, GPRReg array, GPRReg scratch, GPRReg butterfly);

struct VectorsToTry {
    Owned first;
    bool thenDoubles { false };
    bool storesInt32s { false };
};
// Into fpTempRegister.
void unboxForVectorOfDoubles(CCallHelpers&, VectorsToTry, GPRReg value, GPRReg scratch, CCallHelpers::JumpList& failed);
// These take what branchUnlessOwned() has left of the header. Those for doubles go on where Int32OrContiguous has failed.
void requireThatVectorTakes(CCallHelpers&, VectorsToTry, GPRReg header, std::span<const GPRReg> values, CCallHelpers::JumpList& failed);
[[nodiscard]] CCallHelpers::Jump branchUnlessVectorHoldsDoubles(CCallHelpers&, GPRReg header);
// Ends the section unless it fails. The second jumps to the label of the first.
CCallHelpers::Label emitAppend(CCallHelpers&, VectorsToTry, GPRReg array, std::span<const GPRReg> values, GPRReg butterfly, GPRReg headerAndNewLength, CCallHelpers::JumpList& failed);
void emitAppendToDoubles(CCallHelpers&, VectorsToTry, GPRReg array, GPRReg value, GPRReg butterfly, GPRReg headerAndNewLength, CCallHelpers::Label, CCallHelpers::JumpList& failed);

// For Int32OrContiguous. Ends the section unless it fails.
void emitPop(CCallHelpers&, GPRReg array, GPRReg butterfly, GPRReg index, GPRReg result, CCallHelpers::JumpList& failed);

// For a stub that has more to do before it may lock. The section goes on behind the jumps of the first, which leaves the tag for the second.
[[nodiscard]] CCallHelpers::JumpList enterAndBranchUnlessOwned(CCallHelpers&, GPRReg cell, GPRReg tag);
[[nodiscard]] CCallHelpers::Jump branchIfReadByAll(CCallHelpers&, GPRReg cell, GPRReg tag);

// As CellLockAssembler::tryLock(), but it enters a section where the tag allows that.
[[nodiscard]] CCallHelpers::JumpList tryEnterOrLock(StubAssembler&, GPRReg cell, GPRReg bits, GPRReg scratch, Use = Use::Write, CCallHelpers::Label afterChangeOfTag = { });
void leaveOrUnlock(StubAssembler&, GPRReg cell, GPRReg scratch);

// In front of a section that has no form with a lock. It is by trying to lock a cell that a stub gives it a tag.
void askForTag(StubAssembler&, GPRReg cell, GPRReg bits, GPRReg scratch, Use);

// For a SharedWrite array. Any other jumps, and is in no section.
[[nodiscard]] CCallHelpers::JumpList tryEnterArrayOfAll(StubAssembler&, GPRReg array, GPRReg header, GPRReg butterfly);

} // namespace JSC::AOT::Ownership

#endif // ENABLE(AOT)
