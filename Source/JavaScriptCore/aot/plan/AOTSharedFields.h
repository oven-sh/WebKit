/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTEnforcedFields.h"
#include "AOTFacts.h"
#include "AOTLinkTables.h"

namespace JSC { namespace AOT { namespace Typed {

// To empty a slot that other threads access in line, they have to be stopped. So a shared field that the program is seen to delete is
// accessed by name, with one load for a read and the object's lock for a store.
inline bool isSharedAndDeletedInSight(const Program& program, const auto& facts, FieldReference field, PropertyKeyID key)
{
    if (facts.sharing().ofLayout(field.layout) != Sharing::Shared)
        return false;
    const LinkedLayout& layout = facts.linked().layout(field.layout);
    if (!layout.possibleChanges.contains(LayoutChange::LosesProperty))
        return false;
    // Link does not say what a deletion from an unknown object may hit.
    bool isNamed = facts.sharing().isNamedByDeletion(key, isLibraryLayout(program, field.layout));
    if (field.field >= program.at(field.layout).fields.size())
        return isNamed || !layout.reachesUnseenCode;
    if (fieldAt(program, field).flags.containsAny({ FieldFlags::IsPrivate, FieldFlags::IsHidden }))
        return false;
    return facts.linked().field(field).isDeletedByName || (!layout.losesNamedFieldsAlone && (isNamed || !layout.reachesUnseenCode || layout.isFilledUnderComputedKeys));
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
