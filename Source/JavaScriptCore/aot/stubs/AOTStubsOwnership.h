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
// so it stores a value before the length, the order word or the structure that tells of it. Only for x86-64.
namespace JSC::AOT::Ownership {

#define AOT_OWNERSHIP_WORD(member) CCallHelpers::Address(instanceGPR, AOT_INSTANCE_OFFSET(ownership) + offsetof(OwnershipWords, member))

void emitBeginSection(CCallHelpers&, GPRReg cell, GPRReg scratch);
void emitEndSection(CCallHelpers&);

enum class Owned : uint8_t { Cell, ReadableCell, Contiguous, Int32OrContiguous, Doubles };

// In a section. A cell that passes needs no write barrier either.
[[nodiscard]] CCallHelpers::JumpList branchUnlessOwned(CCallHelpers&, Owned, GPRReg cell, GPRReg scratch);

// The same for a flat array that is SharedWrite.
[[nodiscard]] CCallHelpers::JumpList loadButterflyIfWrittenByAll(CCallHelpers&, Owned, GPRReg array, GPRReg scratch, GPRReg butterfly);

// For Int32OrContiguous. Ends the section unless it fails.
void emitPop(CCallHelpers&, GPRReg array, GPRReg butterfly, GPRReg index, GPRReg result, CCallHelpers::JumpList& failed);

// As CellLockAssembler::tryLock(), but it enters a section where the tag allows that.
[[nodiscard]] CCallHelpers::JumpList tryEnterOrLock(StubAssembler&, GPRReg cell, GPRReg bits, GPRReg scratch, Use = Use::Write, CCallHelpers::Label afterChangeOfTag = { });
void leaveOrUnlock(StubAssembler&, GPRReg cell, GPRReg scratch);

// For a SharedWrite or Segmented array. Any other jumps, and is in no section.
[[nodiscard]] CCallHelpers::JumpList tryEnterArrayOfAll(StubAssembler&, GPRReg array, GPRReg header, GPRReg butterfly);
void findFragment(StubAssembler&, GPRReg header, GPRReg index, GPRReg butterfly, GPRReg scratch);

} // namespace JSC::AOT::Ownership

#endif // ENABLE(AOT)
