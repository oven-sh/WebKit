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
        return field && plan.isInUse(layout) && facts.sharing().ofField({ layout, *field }) == Sharing::Shared;
    });
}

inline bool storeMayEmptySlot(const Program& program, const auto& slot)
{
    return slot.hasStorage() && !slot.holdsAccessor && traitsOf(slot.representation).hasAbsent && (slot.mayBeReshapedUnderLock || !fieldStaysInSlot(program, slot));
}

// A store of another type empties a typed slot with the other threads stopped, until that has been needed too often for the shape. From then on
// (OwnershipWords::fieldsLeaveSlotsUnderLock) it takes only the lock, and every test fails that code would go on from to access the slot.
// The one exception is a test whose word the read takes.
// So does a delete, a redefinition or a freeze of such a slot. For those, the untyped slots of a layout that mayBeReshapedUnexpectedly() have the tests too.
inline bool mayLeaveSlotUnderLock(const Program& program, const auto& plannedLayout, const auto& slot)
{
    return plannedLayout.fieldsMayLeaveSlotsUnderLock && storeMayEmptySlot(program, slot);
}

// One load of such a slot tells whether it is filled, and with what. So a burst may read it, if the read takes the word of its test.
inline bool isDeletedInSightAndReadInOneLoad(const Program& program, const auto& facts, const auto& plan, std::span<const LayoutID> receivers, PropertyKeyID key)
{
    bool isDeleted = false;
    for (LayoutID layout : receivers) {
        std::optional<FieldIndex> field = plan.slots().findField(program, layout, key);
        if (!field)
            return false;
        const auto& slot = plan.slots().slot(layout, *field);
        if (slot.isOutOfLine() || slot.representation != SlotRepresentation::JSValue || slot.holdsAccessor || slot.deferredFunction || slot.typeOfRawValue)
            return false;
        if (!slot.hasLocationOf(plan.slots().slot(receivers[0], *plan.slots().findField(program, receivers[0], key))))
            return false;
        isDeleted |= isSharedAndDeletedInSight(program, facts, { layout, *field }, key);
    }
    return isDeleted;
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
