/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTFacts.h"
#include <algorithm>
#include "AOTLinkTables.h"
#include "AOTSlotPlan.h"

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

// Likewise one that a definition is expected to give other attributes, which moves it to the extra properties.
inline bool isSharedAndRedefinedInSight(const Program& program, const auto& facts, FieldReference field, PropertyKeyID key)
{
    if (facts.sharing().ofLayout(field.layout) != Sharing::Shared || !key || program.at(key).kind == PropertyKeyKind::PrivateName)
        return false;
    const FieldFacts known = facts.field(field);
    OptionSet<FieldForm> form = known.formOfValue;
    if (known.facts.contains(FieldFact::IsAccessor))
        form.add(FieldForm::IsAccessor);
    if (field.field < program.at(field.layout).fields.size()) {
        if (fieldAt(program, field).flags.containsAny({ FieldFlags::IsPrivate, FieldFlags::IsHidden }))
            return false;
        form.add(fieldAt(program, field).form);
    }
    return !known.stability.contains(FieldStability::IsNeverRedefined) && facts.sharing().expectsRedefinition(field.layout, key, form);
}

// They also have to be stopped to freeze an object that they store to in line. So where that is expected, the stores go by name.
inline bool sharedAccessGoesByName(const Program& program, const auto& facts, FieldReference field, PropertyKeyID key, bool isStore)
{
    bool isPrivate = field.field < program.at(field.layout).fields.size() && fieldAt(program, field).flags.contains(FieldFlags::IsPrivate);
    return (isStore && !isPrivate && facts.sharing().expectsFreezing(field.layout)) || isSharedAndDeletedInSight(program, facts, field, key) || isSharedAndRedefinedInSight(program, facts, field, key);
}

inline bool isSharedInSomeReceiver(const Program& program, const auto& facts, const auto& plan, std::span<const LayoutID> receivers, PropertyKeyID key)
{
    return facts.sharing().hasThreads() && std::ranges::any_of(receivers, [&](LayoutID layout) {
        std::optional<FieldIndex> field = plan.slots().findField(program, layout, key);
        return field && facts.sharing().ofField({ layout, *field }) == Sharing::Shared;
    });
}

// The IsSlotFilled of that slot, if passing it is the only way into the block.
inline ValueID testOfSlotThatLeadsTo(const auto& code, BlockID block, ValueID object, PropertyKeyID key)
{
    auto edge = code.at(block).firstEdgeIn();
    if (!edge || code.at(edge).nextInto())
        return { };
    const auto& end = code.at(code.at(edge).from).terminator;
    if (end.kind != TerminatorKind::Branch || end.taken() != edge || code.isConstant(end.conditionOperand()) || code.blockOf(end.conditionOperand()) != code.at(edge).from)
        return { };
    const auto& test = code.at(end.conditionOperand());
    return test.opcode == Opcode::IsSlotFilled && test.key() == key && underlyingCellOf(code, test.objectOperand()) == underlyingCellOf(code, object) ? end.conditionOperand() : ValueID();
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
