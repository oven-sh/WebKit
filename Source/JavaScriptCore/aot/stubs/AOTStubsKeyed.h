/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTStubsPropertyProbes.h"
#include <array>

namespace JSC { namespace AOT {

void loadNameOfKey(StubAssembler&, GPRReg key, GPRReg uid, GPRReg scratch, JumpList& hasNoName);
// Also of a short text that is no atom, if this thread remembers its name.
void findNameOfKey(StubAssembler&, GPRReg key, GPRReg uid, const std::array<GPRReg, 4>& scratches, CCallHelpers::JumpList& hasNoName);
// Leaves the number in the third scratch register if the key is the text of a small index, and the base may have elements.
void findIndexOfKey(StubAssembler&, GPRReg base, GPRReg key, const std::array<GPRReg, 5>& scratches, CCallHelpers::JumpList& isNoIndex);
// Goes on if the receiver is the base, or a Proxy of it whose handler is among the ForwardingProxyHandlers.
void branchUnlessReceiverDefinesInTarget(StubAssembler&, GPRReg base, GPRReg receiver, const std::array<GPRReg, 4>& scratches, CCallHelpers::JumpList& otherwise);
void findNameOfText(StubAssembler&, GPRReg characters, GPRReg length, GPRReg first, GPRReg last, GPRReg uid, JumpList& isNotFound);
void callLeafLookup(StubAssembler&, Entry, GPRReg second, std::optional<GPRReg> value, GPRReg baseAfterCall, const RegisterSet& lostAnyway = { });
void returnValueOfKeyByPlace(StubAssembler&, GPRReg base, GPRReg key, const std::array<GPRReg, 4>& scratches, FPRReg number, FPRReg numberScratch, JumpList& isNotAnswered);
void rememberAbsenceOfKey(StubAssembler&, GPRReg key, GPRReg header, GPRReg place, GPRReg scratch);
void rememberOwnGetterOfKey(StubAssembler&, GPRReg key, GPRReg header, GPRReg wordIndex, GPRReg place, GPRReg scratch);
void rememberGetterAboveOfKey(StubAssembler&, GPRReg key, GPRReg header, GPRReg addressOfWord, GPRReg place, GPRReg scratch);
void rememberPlaceOfExtraProperty(StubAssembler&, SlotAccess, const CachedSlot&, GPRReg object, GPRReg key, GPRReg place, GPRReg structureID);
void rememberPlaceOfAddition(StubAssembler&, const CachedSlot&, GPRReg object, GPRReg key, GPRReg place, GPRReg scratch);
void branchUnlessKindOfValueIsAccepted(StubAssembler&, GPRReg value, GPRReg type, GPRReg kind, GPRReg entry, JumpList& isNotKnownToBeAccepted);
void rememberAcceptedKindOfValue(StubAssembler&, GPRReg value, GPRReg type, GPRReg filedInPlaceOfType, GPRReg place, GPRReg scratch, GPRReg secondScratch);
void branchUnlessKindOfValueIsRefused(StubAssembler&, GPRReg entryOfFieldTable, GPRReg kind, GPRReg entry, JumpList& isNotKnownToBeRefused);
void rememberPlaceOfValueInField(StubAssembler&, GPRReg object, GPRReg key, GPRReg value, GPRReg type, GPRReg address, GPRReg classOfSlot, GPRReg place, GPRReg scratch, GPRReg secondScratch);
void rememberPlaceOfFieldOfAnyValue(StubAssembler&, GPRReg object, GPRReg key, GPRReg offsetOfSlot, GPRReg place, GPRReg scratch);

static_assert(firstStubOperandRegister == StubRegister::R0 && keyCellRegister == StubRegister::A1 && storedValueByValRegister == StubRegister::A2);

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
