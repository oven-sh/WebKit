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
WTF_MAKE_TZONE_ALLOCATED_IMPL(KeptSlots);

constinit std::atomic<uint64_t> RetiredSlots::s_epoch;

static WriteBarrierBase<Unknown>& retiredSlotOf(JSObject* object, PropertyOffset offset)
{
    if (isInlineOffset(offset))
        return object->inlineStorageUnsafe()[offsetInInlineStorage(offset)];
    return object->butterflyWithoutLock()->propertyStorage()[offsetInOutOfLineStorage(offset)];
}

void RetiredSlots::add(VM& vm, JSObject* object, PropertyOffset offset)
{
    auto& slot = retiredSlotOf(object, offset);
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
        retiredSlotOf(entry.object, entry.offset).setUndefined();
        return true;
    });
}

void RetiredSlots::removeDeadObjects(VM& vm)
{
    m_entries.removeAllMatching([&](const Entry& entry) { return !vm.heap.isMarked(entry.object); });
    m_entries.shrinkToFit();
}

// The same for each structure that an object gets. Neither 0 nor -1.
static unsigned keyOfSlot(Structure* structure, UniquedStringImpl* name, PropertyOffset offset)
{
    return pairIntHash(name->existingSymbolAwareHash(), static_cast<unsigned>(offset) << 8 | structure->inlineCapacity()) >> 2 | 1 << 30;
}

// Returns the state that it has found.
auto KeptSlots::leaveUnused(unsigned key, State wanted) -> State
{
    auto& states = m_states[key % numberOfBuckets / 4];
    for (uint8_t found = states.load();;) {
        auto state = static_cast<State>(found >> key % 4 * 2 & 3);
        if (state != Unused || states.compare_exchange_weak(found, found | wanted << key % 4 * 2))
            return state;
    }
}

WatchpointSet* KeptSlots::tryKeep(VM& vm, Structure* structure, UniquedStringImpl* name, PropertyOffset offset)
{
    if (structure->classInfoForCells() != JSFinalObject::info() || vm.hasCompiledCode() || !Options::useKeptSlotsWithThreads())
        return nullptr;
    KeptSlots& slots = vm.group()->keptSlots();
    unsigned key = keyOfSlot(structure, name, offset);
    Locker locker { slots.m_lock };
    State state = slots.leaveUnused(key, Kept);
    if (state == Unused)
        slots.m_sets.add(key, WatchpointSet::create(IsWatched));
    return state == Released ? nullptr : slots.m_sets.get(key);
}

bool KeptSlots::release(VM& vm, unsigned key)
{
    if (leaveUnused(key, Released) != Kept)
        return false;
    WatchpointSet* set;
    {
        Locker locker { m_lock };
        set = m_sets.get(key);
    }
    if (!set)
        return false;
    vm.group()->runWithOtherThreadsStopped(vm, [&] {
        set->fireAll(vm, "A property leaves a slot that is read without a test");
        m_states[key % numberOfBuckets / 4].fetch_or(Released << key % 4 * 2);
    });
    return true;
}

bool KeptSlots::release(VM& vm, JSObject* object, UniquedStringImpl* onlyName)
{
    if (!threadsUseJIT() || object->type() != FinalObjectType)
        return false;
    for (bool didStop = false;; didStop = true) {
        Structure* structure = object->structure();
        Vector<unsigned, 8> keys;
        auto add = [&](UniquedStringImpl* name, PropertyOffset offset, unsigned attributes) {
            if (isValidOffset(offset) && !(attributes & PropertyAttribute::AccessorOrCustomAccessorOrValue) && structure->retires(offset))
                keys.append(keyOfSlot(structure, name, offset));
            return true;
        };
        if (onlyName) {
            unsigned attributes = 0;
            PropertyOffset offset = structure->getForLockedObject(vm, onlyName, attributes);
            add(onlyName, offset, attributes);
        } else
            structure->forEachProperty(vm, [&](const PropertyTableEntry& entry) { return add(entry.key(), entry.offset(), entry.attributes()); });
        if (!keys.containsIf([&](unsigned key) { return vm.group()->keptSlots().release(vm, key); }))
            return didStop;
    }
}

void KeptSlots::willDestroyAllVMs()
{
    auto sets = [&] {
        Locker locker { m_lock };
        return std::exchange(m_sets, { });
    }();
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
