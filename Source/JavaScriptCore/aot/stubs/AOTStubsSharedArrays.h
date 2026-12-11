/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTStubsArrays.h"
#include "AOTStubsBoxedCalls.h"

namespace JSC { namespace AOT {

enum class Entry : uint16_t;
enum class TableMethod : uint8_t;
struct StubOptions;

// Both are right for any base. The second has no code for views and strings, and keeps more registers.
enum class SharedBase : uint8_t { AnyValue, Array };

// These are safe while other threads use the array or the collection. Base and key are any boxed values.
constexpr StubKey getSharedElement(SharedBase base = SharedBase::AnyValue) { return StubKey(StubFamily::GetSharedElement).withForm(static_cast<uint8_t>(base)); }
constexpr StubKey putSharedElement(bool isStrict, SharedBase base = SharedBase::AnyValue) { return StubKey(StubFamily::PutSharedElement).withForm(static_cast<uint8_t>(base) + 2 * !isStrict); }
// The empty value if the element is not in a vector of the base.
constexpr StubKey findSharedElement() { return StubKey(StubFamily::FindSharedElement); }
// The boxed length of an array, a string or a view. The empty value leaves it to a read of the property.
constexpr StubKey findSharedLength() { return StubKey(StubFamily::FindSharedLength); }
constexpr StubKey pushToSharedArray() { return StubKey(StubFamily::PushToSharedArray); }
// These two do nothing where they answer with the empty value or with zero.
constexpr StubKey popFromSharedArray() { return StubKey(StubFamily::PopFromSharedArray); }
constexpr StubKey tryPutSharedElement() { return StubKey(StubFamily::TryPutSharedElement); }
constexpr StubKey getSharedArrayLength() { return StubKey(StubFamily::GetSharedArrayLength); }
constexpr StubKey tryGetCharactersInSharedMap(bool is8Bit) { return StubKey(StubFamily::TryGetCharactersInSharedMap).withForm(!is8Bit); }
constexpr StubKey methodOfSharedTable(TableMethod method) { return StubKey(StubFamily::MethodOfSharedTable).withForm(static_cast<uint8_t>(method)); }

// Takes the operands of StepSharedCollection, and answers whether it has read that very entry.
constexpr StubKey tryStepSharedTable(bool isSet) { return StubKey(StubFamily::TryStepSharedTable).withForm(isSet); }

// The boxed size of a pristine Map or Set, and the next value of an iterator over an array. The empty value says nothing.
constexpr StubKey findSharedSize() { return StubKey(StubFamily::FindSharedSize); }
constexpr StubKey tryStepSharedArrayIterator() { return StubKey(StubFamily::TryStepSharedArrayIterator); }
// Ownership::askForTag(), for any cell.
constexpr StubKey askForTag(bool writes) { return StubKey(StubFamily::AskForTag).withForm(writes); }

// Whether its own code counts on no other thread changing one of its operands.
bool needsUnsharedOperand(StubKey, const StubOptions&);
bool needsUnsharedOperand(Entry, const StubOptions&);
bool receiverMayBeShared(BoxedCallForm, const StubOptions&);

// Reads without the lock, for stubs and for code in line. The cell is that of any value. The element may be a hole, which says nothing.
enum class SharedVector : bool { Boxed, Doubles };
void emitLoadSharedElement(CCallHelpers&, SharedVector, GPRReg cell, GPRReg zeroExtendedIndex, GPRReg header, GPRReg result, CCallHelpers::JumpList& hasOtherKind, CCallHelpers::JumpList& failed);
// The steps of such a read. The butterfly is loaded behind the first.
void emitLoadHeaderOfSharedVector(CCallHelpers&, GPRReg cell, GPRReg header, GPRReg scratch, CCallHelpers::JumpList& failed);
void emitLoadLengthOfSharedVector(CCallHelpers&, GPRReg cell, GPRReg header, GPRReg butterfly, GPRReg result, CCallHelpers::JumpList& failed);
void emitLoadSharedElementBelowLength(CCallHelpers&, GPRReg cell, GPRReg zeroExtendedIndex, GPRReg header, GPRReg butterfly, GPRReg result, CCallHelpers::JumpList& failed);
void emitLoadLengthIfSharedArray(CCallHelpers&, GPRReg cell, GPRReg header, GPRReg result, CCallHelpers::JumpList& failed);
void emitLoadSharedLength(CCallHelpers&, GPRReg cell, GPRReg header, GPRReg result, CCallHelpers::JumpList& failed);

// Takes the lock in whichever way it can be had at once. Leaves the indexing byte in `bits`.
void emitLockForReading(StubAssembler&, GPRReg cell, GPRReg bits, GPRReg scratch, CCallHelpers::JumpList& isHeld);
void emitUnlockAfterReading(StubAssembler&, GPRReg cell, GPRReg scratch);

// For a cell and a boxed int32, which both stay. Falls through with the word of a data property. That of a vector of doubles is not boxed.
struct SharedElementSearch {
    GPRReg base;
    GPRReg key;
    GPRReg word;
    std::array<GPRReg, 4> scratches;
};
void emitFindOwnSharedElement(StubAssembler&, const SharedElementSearch&, CCallHelpers::JumpList& isDouble, CCallHelpers::JumpList& isAbsent, CCallHelpers::JumpList& isUnknown);
// Falls through if none of the prototypes of the object has any element.
void emitRequireNoElementsAbove(StubAssembler&, GPRReg object, GPRReg above, GPRReg scratch, CCallHelpers::JumpList& isUnknown);

// The first operand is a cell and the second an int32. They are as they were where these give up. fpRegT0, and for a read fpRegT1, are the caller's to allocate.
void emitReturnElementOfViewOrString(StubAssembler&, CCallHelpers::JumpList& slowPath);
void emitStoreElementOfViewAndReturn(StubAssembler&, GPRReg value, GPRReg scratch, CCallHelpers::JumpList& slowPath);
// Likewise, in a section for the object, which it ends unless it gives up.
void emitStoreElementOfOwnedCompiledObjectAndReturn(StubAssembler&, CCallHelpers::JumpList& givesUp);

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
