/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTStubsPropertyKeys.h"
#include "CCallHelpers.h"

namespace JSC { namespace AOT {

// These are safe while other threads change the receiver. The other stubs for properties are not.
constexpr StubKey getSharedById() { return StubKey(StubFamily::GetSharedById); }
constexpr StubKey getSharedByVal() { return StubKey(StubFamily::GetSharedByVal); }
// The empty value says nothing.
constexpr StubKey findSharedById() { return StubKey(StubFamily::FindSharedById); }
constexpr StubKey findSharedByVal() { return StubKey(StubFamily::FindSharedByVal); }
// These ask the answers of a site for SiteUse::Read, and then go on by name.
constexpr StubKey getSharedAtSite(bool asksShapeFirst) { return StubKey(StubFamily::GetSharedAtSite).withForm(asksShapeFirst); }
constexpr StubKey findSharedAtSite(bool asksShapeFirst) { return StubKey(StubFamily::FindSharedAtSite).withForm(asksShapeFirst); }
constexpr StubKey putSharedById(PutMode mode) { return StubKey(StubFamily::PutSharedById).withForm(static_cast<uint8_t>(mode)); }
constexpr StubKey putSharedByVal(PutMode mode) { return StubKey(StubFamily::PutSharedByVal).withForm(static_cast<uint8_t>(mode)); }
constexpr StubKey putSharedAtSite(PutMode mode) { return StubKey(StubFamily::PutSharedAtSite).withForm(static_cast<uint8_t>(mode)); }
constexpr StubKey hasSharedByVal(PresenceQuestion question) { return StubKey(StubFamily::HasSharedByVal).withForm(static_cast<uint8_t>(question)); }
// Leaves the barrier to its caller.
constexpr StubKey tryPutSharedSlotOrAdd(PlaceOfCreatedSlot place, SlotRepresentation representation)
{
    return StubKey(StubFamily::TryPutSharedSlotOrAdd).withForm(static_cast<uint8_t>(place)).withCount(countForPutSlotOrAdd(representation));
}

// Takes the arguments of that function of Atomics. It has done nothing where it answers with the empty value.
enum class AtomicOnField : uint8_t { Load, Store, Exchange, CompareExchange, Add, Sub };
constexpr StubKey tryAtomicOnField(AtomicOnField operation) { return StubKey(StubFamily::TryAtomicOnField).withForm(static_cast<uint8_t>(operation)); }
constexpr unsigned numberOfArgumentsOf(AtomicOnField operation) { return operation == AtomicOnField::Load ? 2 : operation == AtomicOnField::CompareExchange ? 4 : 3; }

// Each takes the operands of the operation of that name, and runs nothing in front of it.
enum class OperationOnSharedObject : uint8_t {
    DeleteById, DeleteByIdSloppy, DeleteByVal, DeleteByValSloppy, SuperGet, ReflectSet,
    CopyObject, AssignToNewObject, CopyObjectAndDefine, CopyAllDataProperties, CopyDataProperties,
};
constexpr StubKey callForSharedObject(OperationOnSharedObject operation) { return StubKey(StubFamily::CallForSharedObject).withForm(static_cast<uint8_t>(operation)); }
constexpr StubKey hasOwnSharedByValBoxed() { return StubKey(StubFamily::HasOwnSharedByValBoxed); }

// The one of the above that does the same with the same operands, or else the given stub.
StubKey stubForSharedReceiver(StubKey);

// This thread may have seen a change of a prototype that its caches do not know of yet.
CCallHelpers::Jump branchIfChainChangesArePosted(StubAssembler&, GPRReg scratch);

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
