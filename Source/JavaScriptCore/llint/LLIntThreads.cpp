/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "LLIntThreads.h"

#include "BytecodeStructs.h"
#include "CodeBlock.h"
#include "GetterSetter.h"
#include "JSCInlines.h"
#include "JSLexicalEnvironment.h"
#include "Publication.h"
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

static ALWAYS_INLINE JSValue tryLoadPropertyOfStructure(JSCell* object, StructureID structureID, PropertyOffset offset)
{
    JSValue value = loadPropertyWithoutLock(object, offset);
    if ((ThreadLocks::wordOf(object).load(std::memory_order_acquire) & ThreadLocks::heldBit) || loadStructureIDWithoutLock(object) != structureID)
        return { };
    return value;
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

ALWAYS_INLINE auto PropertyCacheOfThread::findGet(JSCell*& object, StructureID& structureID, UniquedStringImpl* uid) -> GetEntry*
{
    structureID = loadStructureIDWithoutLock(object);
    GetEntry* entry = m_gets.find(structureID, uid);
    if (!entry)
        return nullptr;
    for (StructureID expected : std::span { entry->prototypes.data(), entry->depth }) {
        object = loadPrototypeWithoutLock(object, structureID);
        if (!object || (structureID = loadStructureIDWithoutLock(object)) != expected)
            return nullptr;
    }
    return entry;
}

ALWAYS_INLINE JSValue PropertyCacheOfThread::tryGet(JSCell* object, UniquedStringImpl* uid, GetByIdModeMetadata* site)
{
    StructureID structureID;
    GetEntry* entry = findGet(object, structureID, uid);
    if (!entry)
        return { };
    if (!isValidOffset(entry->offset))
        return jsUndefined();

    // A CodeBlock that runs is remembered, so this needs no barrier.
    static_assert(OBJECT_OFFSETOF(GetByIdModeMetadataDefault, padding1) == OBJECT_OFFSETOF(GetByIdModeMetadataDefault, cachedOffset) + sizeof(uint32_t));
    if (site && entry->fitsAtSite)
        site->defaultMode = { entry->structureID, entry->offset, entry->depth ? structureID.bits() : 0 };
    return tryLoadPropertyOfStructure(object, structureID, entry->offset);
}

ALWAYS_INLINE JSObject* PropertyCacheOfThread::tryGetSetter(JSCell* object, UniquedStringImpl* uid)
{
    StructureID structureID;
    GetEntry* entry = findGet(object, structureID, uid);
    if (!entry || !entry->storeCallsSetter)
        return nullptr;
    JSValue accessor = tryLoadPropertyOfStructure(object, structureID, entry->offset);
    return accessor ? uncheckedDowncast<GetterSetter>(accessor.asCell())->setter() : nullptr;
}

// The handlers call an accessor themselves once its executable has cached this entry point.
static void cacheEntryPointOfAccessor(JSObject* function)
{
    if (function->type() != JSFunctionType)
        return;
    if (ExecutableBase* executable = uncheckedDowncast<JSFunction>(function)->executable(); executable->hasJITCodeForCall())
        executable->entrypointFor(CodeSpecializationKind::CodeForCall, ArityCheckMode::MustCheckArity);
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

static bool tryFlattenForCaching(VM& vm, JSCell* object)
{
    Structure* structure = object->structure();
    if (!structure->isDictionary() || !structure->canFlattenForCaching() || !structure->prototypeQueriesAreCacheable() || structure->isCompiledStructure())
        return false;
    structure->flattenDictionaryStructure(vm, asObject(object));
    return true;
}

bool PropertyCacheOfThread::getPropertySlotAndRemember(JSGlobalObject* globalObject, JSCell* base, PropertyName name, PropertySlot& slot)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    // An object never gets a structure back. So if the chain is the same after the lookup, that is what the lookup went through.
    struct Link {
        JSCell* object;
        Structure* structure;
    };
    Vector<Link, GetEntry::maxDepth + 1> chain;
    JSCell* obstacle = firstObjectOfLookup(globalObject, base);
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

    VMEntryObserver entryObserver(vm);
    bool isPresent = JSValue(base).getPropertySlot(globalObject, name, slot);
    RETURN_IF_EXCEPTION(scope, false);
    if (isPresent && !slot.isCacheableValue() && !slot.isCacheableGetter())
        return true;
    if (slot.isTaintedByOpaqueObject() || slot.watchpointSet() || entryObserver.didEnter() || !Options::useLLIntICs())
        return isPresent;

    size_t depth = chain.findIf([&](auto& link) {
        return isPresent ? link.object == slot.slotBase() : !obstacle && link.structure->hasMonoProto() && link.structure->storedPrototype().isNull();
    });
    bool lookupReachedObstacle = obstacle && (depth == notFound || chain[depth].object == obstacle);
    bool obstacleIsUsedAsTable = obstacle == base && (!isPresent || slot.slotBase() == base);
    if ((lookupReachedObstacle && !obstacleIsUsedAsTable && tryFlattenForCaching(vm, obstacle)) || depth == notFound)
        return isPresent;

    WTF::loadLoadFence();
    decltype(GetEntry::prototypes) prototypes;
    bool storeCallsSetter = isPresent && slot.isAccessor() && !(slot.attributes() & PropertyAttribute::ReadOnly);
    for (size_t i = 0; i <= depth; ++i) {
        auto [object, structure] = chain[i];
        if (loadStructureIDWithoutLock(object) != structure->id() || (i < depth && loadPrototypeWithoutLock(object, structure->id()) != chain[i + 1].object))
            return isPresent;
        // Objects of one structure can differ in what they have yet to reify.
        if (!isPresent && structure->typeInfo().overridesGetOwnPropertySlot() && !(structure->indexingType() & IsArray))
            return false;
        if (i)
            prototypes[i - 1] = structure->id();
        storeCallsSetter &= !structure->typeInfo().overridesPut() && !structure->mayHaveImmutableProperties();
    }
    bool fitsAtSite = isPresent && slot.isValue() && (!depth || (depth == 1 && chain[0].structure->hasMonoProto()));
    m_gets.add({ name.uid(), chain[0].structure->id(), isPresent ? slot.cachedOffset() : invalidOffset, static_cast<uint8_t>(depth), fitsAtSite, storeCallsSetter, prototypes });
    return isPresent;
}

JSValue PropertyCacheOfThread::get(JSGlobalObject* globalObject, JSValue base, JSValue receiver, PropertyName name, GetByIdModeMetadata* site)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    PropertySlot slot(receiver, PropertySlot::InternalMethodType::Get);
    if (!base.isCell())
        RELEASE_AND_RETURN(scope, base.get(globalObject, name, slot));
    if (name == vm.propertyNames->length) {
        if (base.isString())
            return jsNumber(asString(base)->length());
        if (isJSArray(base) && !isRestrictedToThread(base.asCell()))
            return jsNumber(asArray(base)->length());
    }

    // A site whose prototype has changed comes here without a look at this cache.
    if (site && site->defaultMode.padding1)
        site->defaultMode = { };

    if (JSValue value = tryGet(firstObjectOfLookup(globalObject, base.asCell()), name.uid(), site)) {
        if (!value.isGetterSetter())
            return value;
        auto* accessor = uncheckedDowncast<GetterSetter>(value.asCell());
        cacheEntryPointOfAccessor(accessor->getter());
        RELEASE_AND_RETURN(scope, accessor->callGetter(globalObject, receiver));
    }

    bool isPresent = getPropertySlotAndRemember(globalObject, base.asCell(), name, slot);
    RETURN_IF_EXCEPTION(scope, { });
    RELEASE_AND_RETURN(scope, isPresent ? slot.getValue(globalObject, name) : jsUndefined());
}

bool PropertyCacheOfThread::has(JSGlobalObject* globalObject, JSObject* object, PropertyName name)
{
    JSCell* holder = object;
    StructureID structureID;
    if (GetEntry* entry = findGet(holder, structureID, name.uid()))
        return isValidOffset(entry->offset);
    PropertySlot slot(object, PropertySlot::InternalMethodType::HasProperty);
    return getPropertySlotAndRemember(globalObject, object, name, slot);
}

void PropertyCacheOfThread::didCallSetter(JSGlobalObject* globalObject, JSObject* object, PropertyName name)
{
    if (JSObject* setter = tryGetSetter(object, name.uid()))
        return cacheEntryPointOfAccessor(setter);
    if (tryGet(object, name.uid(), nullptr))
        return;
    PropertySlot slot(object, PropertySlot::InternalMethodType::VMInquiry, &globalObject->vm());
    getPropertySlotAndRemember(globalObject, object, name, slot);
}

static ALWAYS_INLINE JSValue tryGetFromCacheOfThread(VM& vm, JSCell* object, UniquedStringImpl* uid, GetByIdModeMetadata* site)
{
    auto* cache = vm.groupMember()->propertyCacheOfInterpreter.get();
    return cache ? cache->tryGet(object, uid, site) : JSValue();
}

extern "C" EncodedJSValue SYSV_ABI llint_get_by_id_from_cache_of_thread(JSCell*, UniquedStringImpl*, GetByIdModeMetadata&, VM&) REFERENCED_FROM_ASM WTF_INTERNAL;
extern "C" EncodedJSValue SYSV_ABI llint_get_by_id_from_cache_of_thread(JSCell* base, UniquedStringImpl* uid, GetByIdModeMetadata& site, VM& vm)
{
    return JSValue::encode(tryGetFromCacheOfThread(vm, base, uid, &site));
}

extern "C" EncodedJSValue SYSV_ABI llint_get_by_symbol_from_cache_of_thread(JSCell*, Symbol*, VM&) REFERENCED_FROM_ASM WTF_INTERNAL;
extern "C" EncodedJSValue SYSV_ABI llint_get_by_symbol_from_cache_of_thread(JSCell* base, Symbol* symbol, VM& vm)
{
    return JSValue::encode(tryGetFromCacheOfThread(vm, base, &symbol->uid(), nullptr));
}

extern "C" EncodedJSValue SYSV_ABI llint_get_length_from_cache_of_thread(JSCell*, GetByIdModeMetadata&, VM&) REFERENCED_FROM_ASM WTF_INTERNAL;
extern "C" EncodedJSValue SYSV_ABI llint_get_length_from_cache_of_thread(JSCell* base, GetByIdModeMetadata& site, VM& vm)
{
    return JSValue::encode(tryGetFromCacheOfThread(vm, base, vm.propertyNames->length.impl(), &site));
}

extern "C" EncodedJSValue SYSV_ABI llint_write_barrier_of_current_thread(JSCell*, EncodedJSValue) REFERENCED_FROM_ASM WTF_INTERNAL;
extern "C" EncodedJSValue SYSV_ABI llint_write_barrier_of_current_thread(JSCell* cell, EncodedJSValue resultOfCaller)
{
    VMGroup::currentVM()->heap.writeBarrierWithoutPublication(cell);
    return resultOfCaller;
}

extern "C" void SYSV_ABI llint_will_store(JSCell*, JSCell*, OpPutToScope::Metadata*, VM&) REFERENCED_FROM_ASM WTF_INTERNAL;
extern "C" void SYSV_ABI llint_will_store(JSCell* owner, JSCell* value, OpPutToScope::Metadata* site, VM& vm)
{
    const void* slot = nullptr;
    if (site && owner->type() == LexicalEnvironmentType && (site->m_getPutInfo.resolveType() == ClosureVar || site->m_getPutInfo.resolveType() == ResolvedClosureVar))
        slot = uncheckedDowncast<JSLexicalEnvironment>(owner)->variables() + site->m_operand;
    if (value)
        Publication::willStoreSlow(vm, owner, value, slot);
}

// Returns 1 if the site now has the base's structure, or the setter to call, or 0. A direct store passes no name.
extern "C" uintptr_t SYSV_ABI llint_put_by_id_from_cache_of_thread(JSCell*, UniquedStringImpl*, OpPutById::Metadata*, VM&) REFERENCED_FROM_ASM WTF_INTERNAL;
extern "C" uintptr_t SYSV_ABI llint_put_by_id_from_cache_of_thread(JSCell* base, UniquedStringImpl* uid, OpPutById::Metadata* site, VM& vm)
{
    auto* cache = vm.groupMember()->propertyCacheOfInterpreter.get();
    if (!cache)
        return 0;
    auto* entry = cache->findPut(loadStructureIDWithoutLock(base), site);
    if (!entry)
        return std::bit_cast<uintptr_t>(cache->tryGetSetter(base, uid));
    site->m_oldStructureID = entry->structureID;
    site->m_newStructureID = entry->newStructureID;
    site->m_offset = entry->offset;
    site->m_structureChain.setWithoutWriteBarrier(entry->chain);
    return 1;
}

} } // namespace JSC::LLInt

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
