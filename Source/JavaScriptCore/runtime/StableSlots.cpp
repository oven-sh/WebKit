/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "StableSlots.h"

#include "JSCInlines.h"
#include "VMGroup.h"
#include "VMRelativeAddress.h"
#include <wtf/TZoneMallocInlines.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

WTF_MAKE_TZONE_ALLOCATED_IMPL(RetiredSlots);
WTF_MAKE_TZONE_ALLOCATED_IMPL(PlainStores);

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
    // A late store can still put a cell into the object itself.
    if (!slot.get().isCell() && !isInlineOffset(offset))
        return;
    if (!vm.group()->hasThreads())
        return slot.setUndefined();
    // Whoever sees a later epoch sees the new structure.
    WTF::storeLoadFence();
    vm.groupMember()->retiredSlots->m_entries.append({ object, offset, s_epoch.load() });
}

bool RetiredSlots::haveAllThreadsSeen(VM& vm, Structure* dictionary)
{
    // One that is flattened never becomes a dictionary again.
    ASSERT(dictionary->isUncacheableDictionary());
    uint64_t& epoch = m_epochsOfDictionaries.ensure(dictionary, [] {
        WTF::storeLoadFence();
        return ++s_epoch;
    }).iterator->value;
    if (!epoch)
        return true;
    bool haveAllPolled = true;
    for (VM* other : vm.group()->vms()) {
        if (other == &vm || VMGroup::isStoppedForAnyChange(*other->groupMember()) || other->groupMember()->retiredSlots->m_epochOfLastPoll >= epoch)
            continue;
        haveAllPolled = false;
        if (!other->traps().needHandling(VMTraps::NeedSafepoint))
            other->traps().fireTrap(VMTraps::NeedSafepoint);
    }
    if (haveAllPolled)
        epoch = 0;
    return haveAllPolled;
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
        oldestEpochInUse = std::min(oldestEpochInUse, other->groupMember()->retiredSlots->m_epochOfLastPoll.load());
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
    m_epochsOfDictionaries.removeIf([&](auto& entry) { return !vm.heap.isMarked(entry.key); });
}

static bool mayHavePlainStores(Structure* structure, PropertyOffset offset)
{
    return isInlineOffset(offset) && structure->typeInfo().type() == FinalObjectType;
}

// None of these changes while the property has the slot, whatever structures its object goes through.
unsigned PlainStores::keyOf(Structure* structure, UniquedStringImpl* name, PropertyOffset offset)
{
    return pairIntHash(name->existingSymbolAwareHash(), offset << 8 | structure->inlineCapacity()) % numberOfKeys;
}

auto PlainStores::claim(unsigned key, Claim wanted) -> Claim
{
    auto& byte = m_bits[key / 4];
    unsigned shift = key % 4 * 2;
    for (uint8_t bits = byte.load();;) {
        auto found = static_cast<Claim>(bits >> shift & 3);
        if (found == Plain || found >= wanted)
            return found;
        if (byte.compare_exchange_weak(bits, bits | wanted << shift))
            break;
    }
    m_numberOfPassingClaims += wanted == GuardedWhileLocked;
    return wanted;
}

void PlainStores::willDestroyAllVMs()
{
    auto users = [&] {
        Locker locker { m_lock };
        return std::exchange(m_users, { });
    }();
}

void PlainStores::dropPassingClaimsIfMany()
{
    if (m_numberOfPassingClaims < numberOfKeys / 16)
        return;
    m_numberOfPassingClaims = 0;
    for (auto& byte : m_bits) {
        uint8_t bits = byte.load(std::memory_order_relaxed);
        byte.store(bits & (bits & 0x55) * 3, std::memory_order_relaxed);
    }
}

WatchpointSet* PlainStores::tryAllow(VM& vm, Structure* structure, UniquedStringImpl* name, PropertyOffset offset)
{
    if (!mayHavePlainStores(structure, offset) || structure->mayBePrototype())
        return nullptr;
    PlainStores& stores = vm.group()->plainStores();
    unsigned key = keyOf(structure, name, offset);
    Locker locker { stores.m_lock };
    if (stores.claim(key, Plain) != Plain)
        return nullptr;
    Users& users = stores.m_users.ensure(key, [&] { return Users { WatchpointSet::create(IsWatched), &vm }; }).iterator->value;
    if (users.isClosed)
        return nullptr;
    if (users.onlyVM != &vm || SharedCodeScope::vm())
        users.onlyVM = nullptr;
    return users.set.get();
}

bool PlainStores::tryRuleOut(VM& vm, Structure* structure, UniquedStringImpl* name, PropertyOffset offset)
{
    return !mayHavePlainStores(structure, offset) || vm.group()->plainStores().claim(keyOf(structure, name, offset), Guarded) == Guarded;
}

void PlainStores::revoke(VM& vm, std::span<const unsigned> keys)
{
    Vector<WatchpointSet*> sets;
    bool concernsOthers = false;
    for (unsigned key : keys) {
        Locker locker { m_lock };
        Users& users = m_users.find(key)->value;
        users.isClosed = true;
        concernsOthers |= users.onlyVM != &vm;
        sets.append(users.set.get());
    }
    auto fire = [&] {
        for (WatchpointSet* set : sets)
            set->fireAll(vm, "A property that is overwritten without a lock is redefined");
        for (unsigned key : keys)
            m_bits[key / 4].fetch_or(Guarded << key % 4 * 2);
    };
    if (concernsOthers)
        vm.group()->runWithOtherThreadsStopped(vm, fire);
    else
        fire();
}

bool PlainStores::ruleOutSlow(VM& vm, JSObject* object, UniquedStringImpl* onlyName)
{
    if (object->type() != FinalObjectType)
        return false;
    PlainStores& stores = vm.group()->plainStores();
    for (bool didRevoke = false;; didRevoke = true) {
        Structure* structure = object->structure();
        Vector<unsigned> keys;
        auto check = [&](UniquedStringImpl* name, PropertyOffset offset, unsigned attributes) {
            if (!isInlineOffset(offset) || attributes & PropertyAttribute::ReadOnlyOrAccessorOrCustomAccessorOrValue)
                return;
            if (unsigned key = keyOf(structure, name, offset); stores.claim(key, GuardedWhileLocked) == Plain)
                keys.append(key);
        };
        if (onlyName) {
            unsigned attributes = 0;
            if (PropertyOffset offset = structure->getForLockedObject(vm, onlyName, attributes); isValidOffset(offset))
                check(onlyName, offset, attributes);
        } else {
            structure->forEachProperty(vm, [&](const PropertyTableEntry& entry) {
                if (!PropertyName(entry.key()).isPrivateName())
                    check(entry.key(), entry.offset(), entry.attributes());
                return true;
            });
        }
        if (keys.isEmpty())
            return didRevoke;
        stores.revoke(vm, keys.span());
    }
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
