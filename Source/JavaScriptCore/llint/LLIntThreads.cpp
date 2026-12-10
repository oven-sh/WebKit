/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "LLIntThreads.h"

#include "BytecodeStructs.h"
#include "CodeBlock.h"
#include "JSCInlines.h"
#include "StringPrototype.h"
#include "VMEntryScopeInlines.h"
#include "VMGroup.h"
#include <wtf/TZoneMallocInlines.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC { namespace LLInt {

WTF_MAKE_TZONE_ALLOCATED_IMPL(PropertyCacheOfThread);

PropertyCacheOfThread& PropertyCacheOfThread::of(VM& vm)
{
    auto& cache = vm.groupMember()->propertyCacheOfInterpreter;
    if (!cache) [[unlikely]]
        cache = makeUnique<PropertyCacheOfThread>();
    return *cache;
}

template<typename Entry>
void PropertyCacheOfThread::Table<Entry>::add(Entry&& entry)
{
    if (m_evictions > m_entries.size() / 4 && m_entries.size() < maxSize) {
        m_entries = Vector<Entry>(m_entries.size() * 4);
        m_evictions = 0;
    }
    m_hasNewEntries = true;
    if (Entry* outdated = find(entry.structureID, WTF::getPtr(entry.key))) {
        *outdated = WTF::move(entry);
        return;
    }
    auto places = placesOf(entry.structureID, WTF::getPtr(entry.key));
    if (places[0].structureID) {
        m_evictions += !!places[1].structureID;
        places[1] = WTF::move(places[0]);
    }
    places[0] = WTF::move(entry);
}

template<typename Entry>
void PropertyCacheOfThread::Table<Entry>::removeDeadEntries(CollectionScope scope, NOESCAPE const Invocable<bool(Entry&)> auto& isLive)
{
    if (!std::exchange(m_hasNewEntries, false) && scope == CollectionScope::Eden)
        return;
    for (Entry& entry : m_entries) {
        if (entry.structureID && !isLive(entry))
            entry = { };
    }
}

void PropertyCacheOfThread::reconcileWeakReferencesAtGCEnd(VM& vm)
{
    CollectionScope scope = vm.heap.collectionScope().value_or(CollectionScope::Full);
    auto isLive = [&](StructureID structureID) {
        return !structureID || vm.heap.isMarked(structureID.decode());
    };
    m_gets.removeDeadEntries(scope, [&](GetEntry& entry) {
        return isLive(entry.structureID) && std::ranges::all_of(std::span { entry.prototypes }.first(entry.depth), isLive);
    });
    m_puts.removeDeadEntries(scope, [&](PutEntry& entry) {
        return vm.heap.isMarked(entry.codeBlock) && isLive(entry.structureID) && isLive(entry.newStructureID) && (!entry.chain || vm.heap.isMarked(entry.chain));
    });
}

void PropertyCacheOfThread::addPut(PutEntry&& entry)
{
    m_puts.add(WTF::move(entry));
}

static ALWAYS_INLINE JSValue loadPropertyWithoutLock(JSCell* object, PropertyOffset offset)
{
    auto wordAt = [](const void* base, ptrdiff_t bytes) {
        return WTF::atomicLoad<MemoryOrder::Acquire>(std::bit_cast<EncodedJSValue*>(static_cast<const char*>(base) + bytes));
    };
    const void* storage = isInlineOffset(offset) ? object : std::bit_cast<const void*>(wordAt(object, JSObject::butterflyOffset()));
    return JSValue::decode(wordAt(storage, offsetRelativeToBase(offset)));
}

static ALWAYS_INLINE StructureID loadStructureIDWithoutLock(JSCell* cell)
{
    static_assert(!JSCell::structureIDOffset());
    return std::bit_cast<StructureID>(WTF::atomicLoad<MemoryOrder::Acquire>(std::bit_cast<uint32_t*>(cell)));
}

static ALWAYS_INLINE JSCell* loadPrototypeWithoutLock(JSCell* object, StructureID structureID)
{
    Structure* structure = structureID.decode();
    JSValue prototype = structure->hasMonoProto() ? structure->storedPrototype() : loadPropertyWithoutLock(object, knownPolyProtoOffset);
    return prototype.isCell() ? prototype.asCell() : nullptr;
}

// A string has no named property of its own but its length, and that of its prototype is never cached.
static ALWAYS_INLINE JSCell* firstObjectOfLookup(JSGlobalObject* globalObject, JSCell* base)
{
    return base->isString() ? globalObject->stringPrototype() : base;
}

ALWAYS_INLINE JSValue PropertyCacheOfThread::tryGet(JSGlobalObject* globalObject, JSCell* base, UniquedStringImpl* uid, GetByIdModeMetadata& site)
{
    JSCell* holder = firstObjectOfLookup(globalObject, base);
    StructureID structureID = loadStructureIDWithoutLock(holder);
    GetEntry* entry = m_gets.find(structureID, uid);
    if (!entry)
        return { };

    for (StructureID expected : std::span { entry->prototypes.data(), entry->depth }) {
        holder = loadPrototypeWithoutLock(holder, structureID);
        if (!holder || (structureID = loadStructureIDWithoutLock(holder)) != expected)
            return { };
    }
    if (!isValidOffset(entry->offset))
        return jsUndefined();

    JSValue value = loadPropertyWithoutLock(holder, entry->offset);
    if ((ThreadLocks::wordOf(holder).load(std::memory_order_acquire) & ThreadLocks::heldBit) || loadStructureIDWithoutLock(holder) != structureID)
        return { };

    // A CodeBlock that runs is remembered, so this needs no barrier.
    if (entry->fitsAtSite)
        site.defaultMode = { entry->structureID, entry->offset, entry->depth ? structureID.bits() : 0 };
    return value;
}

static bool structureTellsWherePropertiesAre(Structure* structure)
{
    return structure->isObject() && structure->propertyAccessesAreCacheable() && !structure->needImpurePropertyWatchpoint()
        && !structure->isProxy() && !structure->isCompiledStructure() && !isCompiledCalleeType(structure->typeInfo().type());
}

static bool structureTellsWhatIsAbsent(Structure* structure)
{
    JSType type = structure->typeInfo().type();
    return !structure->isDictionary() && structure->propertyAccessesAreCacheableForAbsence() && !structure->typeInfo().overridesGetPrototype()
        && (type < FirstScopeType || type > LastScopeType);
}

JSValue PropertyCacheOfThread::get(JSGlobalObject* globalObject, JSValue base, const Identifier& name, GetByIdModeMetadata& site)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    if (!base.isCell() || !Options::useLLIntICs())
        RELEASE_AND_RETURN(scope, base.get(globalObject, name));
    if (name == vm.propertyNames->length) {
        if (base.isString())
            return jsNumber(asString(base)->length());
        if (isJSArray(base))
            return jsNumber(asArray(base)->length());
    }
    if (JSValue value = tryGet(globalObject, base.asCell(), name.impl(), site))
        return value;

    // An object never gets a structure back. So if the chain is the same after the lookup, that is what the lookup went through.
    struct Link {
        JSCell* object;
        Structure* structure;
    };
    Vector<Link, GetEntry::maxDepth + 1> chain;
    JSCell* obstacle = firstObjectOfLookup(globalObject, base.asCell());
    while (obstacle && chain.size() <= GetEntry::maxDepth) {
        Structure* structure = loadStructureIDWithoutLock(obstacle).decode();
        if (!structureTellsWherePropertiesAre(structure))
            break;
        chain.append({ obstacle, structure });
        if (!structureTellsWhatIsAbsent(structure))
            break;
        obstacle = loadPrototypeWithoutLock(obstacle, structure->id());
    }
    WTF::loadLoadFence();

    PropertySlot slot(base, PropertySlot::InternalMethodType::Get);
    VMEntryObserver entryObserver(vm);
    bool isPresent = base.getPropertySlot(globalObject, name, slot);
    RETURN_IF_EXCEPTION(scope, { });

    auto remember = [&] {
        if ((isPresent && !slot.isCacheableValue()) || slot.isTaintedByOpaqueObject() || slot.watchpointSet() || entryObserver.didEnter())
            return;
        size_t depth = chain.findIf([&](auto& link) {
            return isPresent ? link.object == slot.slotBase() : !obstacle && link.structure->hasMonoProto() && link.structure->storedPrototype().isNull();
        });
        if (depth == notFound) {
            Structure* structure = obstacle ? obstacle->structure() : nullptr;
            bool isUsedAsTable = obstacle == base.asCell() && (!isPresent || slot.slotBase() == obstacle);
            if (structure && structure->isDictionary() && structure->canFlattenForCaching() && structure->prototypeQueriesAreCacheable() && !structure->isCompiledStructure() && !isUsedAsTable)
                structure->flattenDictionaryStructure(vm, asObject(obstacle));
            return;
        }

        WTF::loadLoadFence();
        GetEntry entry { name.impl(), chain[0].structure->id(), isPresent ? slot.cachedOffset() : invalidOffset, static_cast<uint8_t>(depth), false, { } };
        for (size_t i = 0; i <= depth; ++i) {
            StructureID structureID = chain[i].structure->id();
            if (loadStructureIDWithoutLock(chain[i].object) != structureID || (i < depth && loadPrototypeWithoutLock(chain[i].object, structureID) != chain[i + 1].object))
                return;
            // Objects of one structure can differ in what they have yet to reify.
            if (!isPresent && chain[i].structure->typeInfo().overridesGetOwnPropertySlot() && !(chain[i].structure->indexingType() & IsArray))
                return;
            if (i)
                entry.prototypes[i - 1] = structureID;
        }
        entry.fitsAtSite = !depth || (depth == 1 && chain[0].structure->hasMonoProto());
        m_gets.add(WTF::move(entry));
    };
    remember();
    RELEASE_AND_RETURN(scope, isPresent ? slot.getValue(globalObject, name) : jsUndefined());
}

extern "C" EncodedJSValue SYSV_ABI llint_get_by_id_from_cache_of_thread(JSCell*, unsigned, GetByIdModeMetadata*, CodeBlock*) REFERENCED_FROM_ASM WTF_INTERNAL;
extern "C" EncodedJSValue SYSV_ABI llint_get_by_id_from_cache_of_thread(JSCell* base, unsigned identifierIndex, GetByIdModeMetadata* site, CodeBlock* codeBlock)
{
    auto* cache = codeBlock->vmThatRunsIt().groupMember()->propertyCacheOfInterpreter.get();
    if (!cache) [[unlikely]]
        return JSValue::encode(JSValue());
    return JSValue::encode(cache->tryGet(codeBlock->globalObject(), base, codeBlock->unlinkedCodeBlock()->identifier(identifierIndex).impl(), *site));
}

extern "C" uintptr_t SYSV_ABI llint_refill_put_by_id_from_cache_of_thread(JSCell*, OpPutById::Metadata*, CodeBlock*) REFERENCED_FROM_ASM WTF_INTERNAL;
extern "C" uintptr_t SYSV_ABI llint_refill_put_by_id_from_cache_of_thread(JSCell* base, OpPutById::Metadata* site, CodeBlock* codeBlock)
{
    auto* cache = codeBlock->vmThatRunsIt().groupMember()->propertyCacheOfInterpreter.get();
    auto* entry = cache ? cache->findPut(base->structureID(), site) : nullptr;
    if (!entry)
        return false;
    site->m_oldStructureID = entry->structureID;
    site->m_newStructureID = entry->newStructureID;
    site->m_offset = entry->offset;
    site->m_structureChain.setWithoutWriteBarrier(entry->chain);
    return true;
}

} } // namespace JSC::LLInt

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
