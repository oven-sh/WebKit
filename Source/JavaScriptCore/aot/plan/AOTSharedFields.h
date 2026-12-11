/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTFacts.h"
#include "AOTLinkTables.h"
#include "AOTPlan.h"
#include <algorithm>

namespace JSC { namespace AOT { namespace Typed {

// To empty a slot that other threads access in line, they have to be stopped. So a shared field that the program is seen to delete is
// accessed by name, with one load for a read and the object's lock for a store.
inline bool isSharedAndDeletedInSight(const Program& program, const auto& facts, FieldReference field)
{
    if (facts.sharing().ofLayout(field.layout) != Sharing::Shared)
        return false;
    const LinkedLayout& layout = facts.linked().layout(field.layout);
    if (!layout.possibleChanges.contains(LayoutChange::LosesProperty))
        return false;
    if (field.field >= program.at(field.layout).fields.size())
        return !layout.reachesUnseenCode;
    if (fieldAt(program, field).flags.containsAny({ FieldFlags::IsPrivate, FieldFlags::IsHidden }))
        return false;
    return facts.linked().field(field).isDeletedByName || (!layout.losesNamedFieldsAlone && (!layout.reachesUnseenCode || layout.isFilledUnderComputedKeys));
}

inline bool isSharedAndDeletedInSight(const Program& program, const auto& facts, const Plan& plan, std::span<const LayoutID> receivers, PropertyKeyID key)
{
    return std::ranges::any_of(receivers, [&](LayoutID layout) {
        std::optional<FieldIndex> field = plan.slots().findField(program, layout, key);
        return field && isSharedAndDeletedInSight(program, facts, { layout, *field });
    });
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
