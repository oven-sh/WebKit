/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTChainReliance.h"

#if ENABLE(AOT)

#include "AOTChainDependents.h"
#include "AOTHeapCacheRegistry.h"
#include "AOTObject.h"
#include "AOTRuntimeHooks.h"
#include "JSCInlines.h"
#include "VMGroup.h"
#include <wtf/SetForScope.h>
#include <wtf/TZoneMallocInlines.h>

namespace JSC { namespace AOT {

WTF_MAKE_TZONE_ALLOCATED_IMPL(ChainReliance);

ChainReliance::ChainReliance(VM& vm)
    : m_vm(vm)
    , m_visitors(vm.isThreadVM() ? vm.rootVM().aotState().chainReliance->m_visitors.copyRef() : adoptRef(*new Visitors))
{
    vm.aotState().caches->add(CacheKind::WeakByKey, "ChainReliance"_s, *this);
    SharedStateLocker locker { m_visitors->lock };
    m_visitors->all.add(this);
}

ChainReliance::~ChainReliance()
{
    SharedStateLocker locker { m_visitors->lock };
    m_visitors->all.remove(this);
    m_visitors->byObject.removeIf([&](auto& entry) {
        entry.value.removeFirst(this);
        return entry.value.isEmpty();
    });
}

static VM* vmWhoseHeapHasChainObject(JSObject* object)
{
    Object* compiled = compiledObjectOrNull(object);
    return compiled && compiled->isInFrame() ? nullptr : &object->owningVM();
}

bool ChainReliance::add(JSObject* object)
{
    VM* owner = vmWhoseHeapHasChainObject(object);
    if (!owner)
        return false;
    if (owner == &m_vm)
        return !m_hashesOfOwnObjects.concurrentTestAndSet(hashOf(object));
    if (!m_objectsOfOtherHeaps.add(object).isNewEntry)
        return false;
    m_hasAddedSinceCollection = true;
    SharedStateLocker locker { m_visitors->lock };
    m_visitors->byObject.add(object, Vector<ChainReliance*, 1>()).iterator->value.append(this);
    return true;
}

void ChainReliance::didRead(JSObject* object)
{
    if (add(object) && m_vm.group()->hasThreads())
        post(object, nullptr);
}

void ChainReliance::forEachOther(JSObject* object, const Invocable<void(ChainReliance&)> auto& functor) const
{
    VM* owner = vmWhoseHeapHasChainObject(object);
    if (!owner || !m_vm.group()->hasThreads())
        return;
    if (ChainReliance* ofOwner = owner->aotState().chainReliance.get(); ofOwner && ofOwner != this && ofOwner->m_hashesOfOwnObjects.get(hashOf(object)))
        functor(*ofOwner);
    SharedStateReadLocker locker { m_visitors->lock };
    auto found = m_visitors->byObject.find(object);
    if (found == m_visitors->byObject.end())
        return;
    for (ChainReliance* visitor : found->value) {
        if (visitor != this)
            functor(*visitor);
    }
}

bool ChainReliance::othersRelyOn(JSObject* object) const
{
    bool result = false;
    forEachOther(object, [&](ChainReliance&) {
        result = true;
    });
    return result;
}

void ChainReliance::post(JSObject* changed, UniquedStringImpl* nameOrNull)
{
    Locker locker { m_postLock };
    m_namesOfDeadObjects.clear();
    if (auto added = m_posted.add(changed, nameOrNull); added.iterator->value != nameOrNull)
        added.iterator->value = nullptr;
    didPost();
}

void ChainReliance::didPost()
{
    if (!m_vm.aotState().hasPostedChainChanges.exchange(true))
        m_vm.traps().fireTrap(VMTraps::NeedSafepoint);
}

void ChainReliance::willAddElementsToPrototype()
{
    if (m_hasHeardOfElements || !m_vm.group()->hasThreads())
        return;
    m_hasHeardOfElements = true;
    SharedStateLocker locker { m_visitors->lock };
    if (m_visitors->somePrototypeHasGotElements.exchange(true))
        return;
    for (ChainReliance* each : m_visitors->all) {
        if (each != this)
            each->didPost();
    }
}

void ChainReliance::postToOthers(JSObject* changed, UniquedStringImpl* nameOrNull)
{
    bool othersRely = false;
    forEachOther(changed, [&](ChainReliance& other) {
        other.post(changed, nameOrNull);
        othersRely = true;
    });
    if (othersRely && m_vm.group()->currentThreadHasStoppedOthers()) {
        m_vm.group()->actAsEachVM([&](VM& each) {
            if (ChainReliance* reliance = each.aotState().chainReliance.get(); reliance && reliance != this)
                reliance->takePostedChanges();
        });
    }
}

void ChainReliance::takePostedChanges()
{
    DeferGCForAWhile deferGC(m_vm);
    HashMap<JSObject*, RefPtr<UniquedStringImpl>> posted;
    {
        Locker locker { m_postLock };
        posted = std::exchange(m_posted, { });
        m_vm.aotState().hasPostedChainChanges = false;
    }
    for (auto& [changed, nameOrNull] : posted)
        didChangeChainObjectOnOtherThread(m_vm, changed, nameOrNull.get());
    if (!m_hasHeardOfElements && somePrototypeHasGotElements())
        RuntimeHooks::willAddElementsToPrototype(m_vm);
}

size_t ChainReliance::removeDeadEntries(VM& vm, CollectionScope scope)
{
    {
        Locker locker { m_postLock };
        m_posted.removeIf([&](auto& entry) {
            assertIsHeld(m_postLock);
            if (vm.heap.isMarked(entry.key))
                return false;
            m_namesOfDeadObjects.append(WTF::move(entry.value));
            return true;
        });
    }
    if (!std::exchange(m_hasAddedSinceCollection, false) && scope == CollectionScope::Eden)
        return 0;
    size_t sizeBefore = m_objectsOfOtherHeaps.size();
    SharedStateLocker locker { m_visitors->lock };
    m_objectsOfOtherHeaps.removeIf([&](JSObject* object) {
        if (vm.heap.isMarked(object))
            return false;
        m_visitors->byObject.remove(object);
        return true;
    });
    return sizeBefore - m_objectsOfOtherHeaps.size();
}

void willRelyOnChainObjectSlow(VM& vm, JSObject* object)
{
    vm.aotState().chainReliance->willRead(object);
}

bool RuntimeHooks::isReadInPlaceByOtherThreads(VM& vm, JSObject* object)
{
    ChainReliance* reliance = vm.aotState().chainReliance.get();
    if (!reliance || !vm.group()->hasThreads() || vm.group()->currentThreadHasStoppedOthers())
        return false;
    // Every thread reads the same global bindings.
    if (object->isGlobalObject() && uncheckedDowncast<JSGlobalObject>(object)->aotInstance())
        return true;
    return object->mayBePrototype() && reliance->othersRelyOn(object);
}

static bool replacesMoreThanValue(const PropertyDescriptor& current, const PropertyDescriptor& descriptor)
{
    if (current.isAccessorDescriptor())
        return current.configurable() && ((descriptor.getterPresent() && descriptor.getter() != current.getter()) || (descriptor.setterPresent() && descriptor.setter() != current.setter()));
    if (!descriptor.value() || descriptor.value() == current.value())
        return false;
    bool changesWritable = descriptor.writablePresent() && descriptor.writable() != current.writable();
    bool changesEnumerable = descriptor.enumerablePresent() && descriptor.enumerable() != current.enumerable();
    if (!current.configurable())
        return changesWritable && current.writable() && !changesEnumerable && !descriptor.configurable();
    return changesWritable || changesEnumerable;
}

bool RuntimeHooks::redefinitionStopsOtherThreads(VM& vm, JSObject* object, const PropertyDescriptor& current, const PropertyDescriptor& descriptor)
{
    return !object->isGlobalObject() && replacesMoreThanValue(current, descriptor) && isReadInPlaceByOtherThreads(vm, object);
}

bool VMState::tryTakePostedChainChanges()
{
    if (!chainReliance)
        return true;
    // The caller may be filling a cache.
    if (ThreadLocks::holdsAny() || chainReliance->vm().heap.mutatorState() != MutatorState::Running)
        return false;
    // The caller may have blocked in a system call.
    SetForScope keepErrno { errno, errno };
    chainReliance->takePostedChanges();
    return true;
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
