/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "StableSlots.h"

#include "JSCInlines.h"
#include "VMGroup.h"
#include <wtf/TZoneMallocInlines.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

WTF_MAKE_TZONE_ALLOCATED_IMPL(RetiredSlots);

constinit std::atomic<uint64_t> RetiredSlots::s_epoch;

static WriteBarrierBase<Unknown>& slotWithoutLock(JSObject* object, PropertyOffset offset)
{
    if (isInlineOffset(offset))
        return object->inlineStorageUnsafe()[offsetInInlineStorage(offset)];
    return object->butterflyWithoutLock()->propertyStorage()[offsetInOutOfLineStorage(offset)];
}

void RetiredSlots::add(VM& vm, JSObject* object, PropertyOffset offset)
{
    auto& slot = slotWithoutLock(object, offset);
    if (!slot.get().isCell())
        return;
    if (!vm.group()->hasThreads())
        return slot.setUndefined();
    // Whoever sees a later epoch sees the new structure.
    WTF::storeLoadFence();
    vm.groupMember()->retiredSlots->m_entries.append({ object, offset, s_epoch.load() });
}

// A thread that has stopped in an allocation keeps what it knows of structures. The one that retired a slot has forgotten that.
void RetiredSlots::releaseValues(VM& vm)
{
    if (m_entries.isEmpty())
        return;
    uint64_t oldestEpochInUse = ++s_epoch;
    for (VM* other : vm.group()->vms()) {
        if (other == &vm || VMGroup::isStoppedForAnyChange(*other->groupMember()))
            continue;
        oldestEpochInUse = std::min(oldestEpochInUse, other->groupMember()->retiredSlots->m_epochOfLastPoll);
        other->traps().fireTrap(VMTraps::NeedSafepoint);
    }
    m_entries.removeAllMatching([&](const Entry& entry) {
        if (entry.epoch >= oldestEpochInUse)
            return false;
        slotWithoutLock(entry.object, entry.offset).setUndefined();
        return true;
    });
}

void RetiredSlots::removeDeadObjects(VM& vm)
{
    m_entries.removeAllMatching([&](const Entry& entry) { return !vm.heap.isMarked(entry.object); });
    m_entries.shrinkToFit();
}

PropertyMoveScope::PropertyMoveScope(VM& vm)
{
    if (!threadsUseJIT())
        return;
    m_slots = vmOfCurrentThread(vm).groupMember()->retiredSlots.get();
    ++m_slots->m_numberOfMoveScopes;
}

bool PropertyMoveScope::isActive(VM& vm)
{
    return vmOfCurrentThread(vm).groupMember()->retiredSlots->m_numberOfMoveScopes;
}

NEVER_INLINE void PropertyMoveScope::releaseAssertIsActive(VM& vm)
{
    RELEASE_ASSERT_WITH_MESSAGE(isActive(vm), "With the JIT for threads, change the kind of a property by JSObject::replaceValueAndAttributesAtomically(), under the object's lock");
}

#if ASSERT_ENABLED
// Only the attributes tell a custom value from a custom accessor, so either gets both bits.
static unsigned kindsThatCanHold(JSValue value)
{
    if (value.isGetterSetter())
        return static_cast<unsigned>(PropertyAttribute::Accessor);
    return value.isCustomGetterSetter() ? static_cast<unsigned>(PropertyAttribute::CustomAccessorOrValue) : 0;
}

bool JSObject::storeKeepsKindOfSlot(PropertyOffset offset, JSValue value)
{
    Structure* structure = this->structure();
    // This also avoids reading the slots of a new ClonedArguments, which may not be initialized.
    if (value && !kindsThatCanHold(value) && !structure->hasAnyKindOfGetterSetterProperties())
        return true;
    if (offset > structure->maxOffset() || !structure->retires(offset))
        return true;
    JSValue before = slotWithoutLock(this, offset).get();
    return !before || (value && kindsThatCanHold(before) == kindsThatCanHold(value));
}

std::optional<HashMap<UniquedStringImpl*, PropertyTableEntry>> Structure::tryGetPropertiesWithoutWaiting()
{
    HashMap<UniquedStringImpl*, PropertyTableEntry> entries;
    for (Structure* structure = this; structure;) {
        ConcurrentJSLock& lock = structure->m_lock;
        if (!lock.tryLock())
            return std::nullopt;
        PropertyTable* table = structure->propertyTableOrNull();
        if (table) {
            table->forEachProperty([&](const PropertyTableEntry& entry) {
                entries.add(entry.key(), entry);
                return IterationStatus::Continue;
            });
        } else if (UniquedStringImpl* name = structure->m_transitionPropertyName.get()) {
            bool isPresent = structure->transitionKind() == TransitionKind::PropertyAddition || structure->transitionKind() == TransitionKind::PropertyAttributeChange;
            entries.add(name, PropertyTableEntry(name, isPresent ? structure->transitionOffset() : invalidOffset, structure->transitionPropertyAttributes()));
        }
        structure = table ? nullptr : structure->previousID();
        lock.unlock();
    }
    entries.removeIf([](auto& entry) { return entry.value.offset() == invalidOffset; });
    return entries;
}

bool JSObject::structureKeepsSlots(VM& vm, Structure* next)
{
    Structure* previous = structure();
    if (next->maxOffset() < previous->maxOffset())
        return false;
    if (next == previous || !isValidOffset(next->maxOffset()))
        return true;

    auto isNewAndFilled = [&](PropertyOffset offset, unsigned attributes) {
        if (offset <= previous->maxOffset())
            return false;
        JSValue value = slotWithoutLock(this, offset).get();
        unsigned kind = attributes & PropertyAttribute::AccessorOrCustomAccessorOrValue;
        return value && (kind ? !!(kind & kindsThatCanHold(value)) : !kindsThatCanHold(value));
    };
    if (next->previousID() == previous) {
        if (next->transitionKind() == TransitionKind::PropertyAddition)
            return isNewAndFilled(next->transitionOffset(), next->transitionPropertyAttributes());
        if (next->transitionKind() == TransitionKind::PropertyDeletion)
            return true;
    }

    // The object is half changed, and others could read it while this waited for a lock.
    auto entriesBefore = previous->tryGetPropertiesWithoutWaiting();
    auto entriesAfter = next->tryGetPropertiesWithoutWaiting();
    if (!entriesBefore || !entriesAfter)
        return true;
    for (auto& entry : entriesAfter->values()) {
        auto before = entriesBefore->getOptional(entry.key());
        if (before && before->offset() == entry.offset()) {
            if ((before->attributes() ^ entry.attributes()) & PropertyAttribute::AccessorOrCustomAccessorOrValue)
                return false;
        } else if ((before && !PropertyMoveScope::isActive(vm)) || !isNewAndFilled(entry.offset(), entry.attributes()))
            return false;
    }
    return true;
}
#endif

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
