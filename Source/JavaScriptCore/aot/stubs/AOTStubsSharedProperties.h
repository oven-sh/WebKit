/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTStubsPropertyKeys.h"

namespace JSC { namespace AOT {

// These are safe while other threads change the receiver. The other stubs for properties are not.
constexpr StubKey getSharedById() { return StubKey(StubFamily::GetSharedById); }
constexpr StubKey getSharedByVal() { return StubKey(StubFamily::GetSharedByVal); }
// The empty value says nothing.
constexpr StubKey findSharedById() { return StubKey(StubFamily::FindSharedById); }
constexpr StubKey findSharedByVal() { return StubKey(StubFamily::FindSharedByVal); }
constexpr StubKey putSharedById(PutMode mode) { return StubKey(StubFamily::PutSharedById).withForm(static_cast<uint8_t>(mode)); }
constexpr StubKey putSharedByVal(PutMode mode) { return StubKey(StubFamily::PutSharedByVal).withForm(static_cast<uint8_t>(mode)); }
// Leaves the barrier to its caller.
constexpr StubKey tryPutSharedSlotOrAdd(PlaceOfCreatedSlot place, SlotRepresentation representation)
{
    return StubKey(StubFamily::TryPutSharedSlotOrAdd).withForm(static_cast<uint8_t>(place)).withCount(countForPutSlotOrAdd(representation));
}

// Each takes the operands of the operation of that name, and runs nothing in front of it.
enum class OperationOnSharedObject : uint8_t {
    DeleteById, DeleteByIdSloppy, DeleteByVal, DeleteByValSloppy, SuperGet, ReflectSet,
    CopyObject, AssignToNewObject, CopyObjectAndDefine, CopyAllDataProperties, CopyDataProperties,
};
constexpr StubKey callForSharedObject(OperationOnSharedObject operation) { return StubKey(StubFamily::CallForSharedObject).withForm(static_cast<uint8_t>(operation)); }

// The one of the above that does the same with the same operands, or else the given stub.
StubKey stubForSharedReceiver(StubKey);

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
