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
inline bool isSharedAndDeletedInSight(const Program& program, const auto& facts, FieldReference field, PropertyKeyID key)
{
    if (facts.sharing().ofLayout(field.layout) != Sharing::Shared)
        return false;
    const LinkedLayout& layout = facts.linked().layout(field.layout);
    if (!layout.possibleChanges.contains(LayoutChange::LosesProperty))
        return false;
    bool isExpected = facts.sharing().expectsDeletion(field.layout, key);
    if (field.field >= program.at(field.layout).fields.size())
        return isExpected || !layout.reachesUnseenCode;
    if (fieldAt(program, field).flags.containsAny({ FieldFlags::IsPrivate, FieldFlags::IsHidden }))
        return false;
    return facts.linked().field(field).isDeletedByName || (!layout.losesNamedFieldsAlone && (isExpected || !layout.reachesUnseenCode || layout.isFilledUnderComputedKeys));
}

// They also have to be stopped to freeze an object that they store to in line. So where that is expected, the stores go by name.
inline bool sharedAccessGoesByName(const Program& program, const auto& facts, const Plan& plan, std::span<const LayoutID> receivers, PropertyKeyID key, bool isStore)
{
    return std::ranges::any_of(receivers, [&](LayoutID layout) {
        std::optional<FieldIndex> field = plan.slots().findField(program, layout, key);
        if (!field)
            return false;
        bool isPrivate = *field < program.at(layout).fields.size() && fieldAt(program, { layout, *field }).flags.contains(FieldFlags::IsPrivate);
        return (isStore && !isPrivate && facts.sharing().expectsFreezing(layout)) || isSharedAndDeletedInSight(program, facts, { layout, *field }, key);
    });
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
