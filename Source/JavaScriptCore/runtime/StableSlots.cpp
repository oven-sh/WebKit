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

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
