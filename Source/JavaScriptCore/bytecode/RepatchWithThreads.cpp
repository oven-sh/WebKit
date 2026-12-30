/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "RepatchWithThreads.h"

#if ENABLE(JIT)

#include "CacheableIdentifierInlines.h"
#include "CodeBlock.h"
#include "CommonSlowPathsInlines.h"
#include "CustomGetterSetter.h"
#include "DirectArguments.h"
#include "ErrorConstructor.h"
#include "FrameTracers.h"
#include "GetterSetter.h"
#include "GetterSetterAccessCase.h"
#include "InlineCacheCompiler.h"
#include "InstanceOfAccessCase.h"
#include "IntrinsicGetterAccessCase.h"
#include "JITOperations.h"
#include "JSCInlines.h"
#include "JSGlobalProxy.h"
#include "JSModuleNamespaceObject.h"
#include "LLIntThreads.h"
#include "MegamorphicCacheWithThreads.h"
#include "ModuleNamespaceAccessCase.h"
#include "PropertyNameInlines.h"
#include "PrototypeChainSnapshot.h"
#include "Repatch.h"
#include "RetainedStrings.h"
#include "ScopedArguments.h"
#include "VMEntryScopeInlines.h"

IGNORE_WARNINGS_BEGIN("frame-address")

namespace JSC {

namespace {

// One miss of a cache. Other threads can change any object between two steps, so a case is made from structures that the access
// is known to have gone through, and not from the objects as they are afterwards. It then holds whenever its code finds those.
class AccessWithThreads {
    WTF_FORBID_HEAP_ALLOCATION;
public:
    ALWAYS_INLINE AccessWithThreads(VM& vm, CallFrame* callFrame, PropertyInlineCache& cache)
        : m_vm(vm)
        , m_globalObject(cache.m_globalObject)
        , m_codeBlock(callFrame->codeBlock())
        , m_cache(cache)
    {
        callFrame->setCallSiteIndex(cache.callSiteIndex);
        ++vm.groupMember()->missesOfInlineCaches;
    }

    JSValue get(JSValue base, JSValue receiver, CacheableIdentifier);
    JSValue getOwn(JSValue base, CacheableIdentifier);
    JSValue getByVal(JSValue base, JSValue receiver, JSValue key, ArrayProfile*);
    bool has(JSValue base, CacheableIdentifier);
    bool hasByVal(JSValue base, JSValue key, ArrayProfile*);
    bool hasPrivate(JSValue base, JSValue key);
    void put(JSValue base, CacheableIdentifier, JSValue);
    void putByVal(JSValue base, JSValue key, JSValue, ArrayProfile*);
    bool remove(JSValue base, CacheableIdentifier);
    bool removeByVal(JSValue base, JSValue key);
    void accessBrand(JSValue base, JSValue brand);
    bool instanceOf(JSValue, JSValue prototype);

private:
    using enum AccessType;
    using Link = PrototypeChainSnapshot::Link;
    using Links = std::span<const Link>;
    using Entry = MegamorphicCacheWithThreads::Entry;
    using Kind = MegamorphicCacheWithThreads::Kind;

    // The code of a case compares the chain. The conditions say the same to the DFG.
    struct Prototypes {
        ObjectPropertyConditionSet conditions;
        RefPtr<PolyProtoAccessChain> chain;
    };

    bool is(auto... types) const { return ((m_cache.accessType == types) || ...); }
    bool isStrict() const { return !is(PutByIdSloppy, PutByIdDirectSloppy, PutByValSloppy, PutByValDirectSloppy, DeleteByIdSloppy, DeleteByValSloppy); }
    bool isDirectPut() const { return is(PutByIdDirectStrict, PutByIdDirectSloppy, PutByValDirectStrict, PutByValDirectSloppy); }
    bool isPrivatePut() const { return is(DefinePrivateNameById, DefinePrivateNameByVal, SetPrivateNameById, SetPrivateNameByVal); }
    bool isQuery() const { return is(InById, InByVal, HasPrivateName, HasPrivateBrand); }
    bool shouldUseTable(CacheableIdentifier name) const { return m_cache.tookSlowPath && !m_cache.throwsIfAbsent && (m_cache.identifier() || name.isSymbol()); }
    LLInt::PropertyCacheOfThread& table() { return LLInt::PropertyCacheOfThread::of(m_vm); }

    JSObject* operandOfIn(JSValue);
    CacheableIdentifier nameOf(JSValue key);
    CacheableIdentifier nameOfKeyOfOtherWidth(JSString*);

    bool shouldLearn(JSValue base, CacheableIdentifier);
    bool shouldLearnElement(JSValue base, JSValue key, ArrayProfile*);
    bool isLikelyToRepeat(JSCell*, Structure*, CacheableIdentifier, bool isThrottled);
    bool mayAddCase();
    size_t numberOfCasesToKeep();
    bool tryPutByCase(JSObject*, CacheableIdentifier, JSValue, PutPropertySlot&);
    std::optional<AccessCase::AccessType> megamorphicCase() const;
    bool tryBecomeMegamorphic(bool callsGetter = false);
    bool tryUseEntries(bool callsGetter = false);
    void cannotCache() { m_cache.tookSlowPath = true; }
    void flattenOrGiveUp(JSCell* obstacle);
    size_t cacheableDepth(const PrototypeChainSnapshot&, JSCell* holder);
    std::optional<Prototypes> describe(Structure* base, Links prototypes, NOESCAPE const Invocable<ObjectPropertyCondition(JSObject*, Structure*)> auto&);
    std::optional<Prototypes> describeLookup(Structure* base, Links prototypes, UniquedStringImpl*, JSObject* holder, const void* customFunction = nullptr);
    void addCase(RefPtr<AccessCase>&&, RefPtr<PolyProtoAccessChain>&& = nullptr);
    void addEntry(bool isStore, Structure* base, Links prototypes, CacheableIdentifier, PropertyOffset, Entry&& = { });
    void addEntriesOfLookup(Links, CacheableIdentifier, PropertyOffset, Kind);

    bool lookUp(JSValue base, CacheableIdentifier, PropertySlot&, bool learns);
    bool tryLearnSpecialProperty(JSCell*, CacheableIdentifier, const PropertySlot&);
    void learnLookup(const PrototypeChainSnapshot&, JSCell* base, CacheableIdentifier, bool found, const PropertySlot&);
    void learnOwnLookup(const PrototypeChainSnapshot&, CacheableIdentifier, bool found, PropertyOffset);
    void learnAbsentElement(JSCell*, int32_t index);
    void learnProxy(CacheableIdentifier);
    void learnStore(const PrototypeChainSnapshot&, Structure* newStructure, CacheableIdentifier, const PutPropertySlot&);
    void learnStoreToGlobalObject(const PrototypeChainSnapshot&, CacheableIdentifier, const PutPropertySlot&);
    void learnSetter(const PrototypeChainSnapshot&, CacheableIdentifier, const PutPropertySlot&);
    void learnInstanceOf(JSCell*, JSObject* prototype);

    VM& m_vm;
    JSGlobalObject* m_globalObject;
    CodeBlock* m_codeBlock;
    PropertyInlineCache& m_cache;
    // undefined, null or a boolean, if the name stands for one.
    JSValue m_primitiveKey;
    // What the key has in place of its atom, which is of the other width. The name then only lives as long as the key, and makes no case.
    StringImpl* m_keyOfOtherWidth { nullptr };
    MegamorphicCacheWithThreads::Miss* m_noteOfMiss { nullptr };
    bool m_isForPolyProto { false };
};

// A case compares the key with an atom, so only a megamorphic site can know this one. It has no atom at its first use.
CacheableIdentifier AccessWithThreads::nameOfKeyOfOtherWidth(JSString* key)
{
    if (!is(GetByVal, PutByValStrict, PutByValSloppy, PutByValDirectStrict, PutByValDirectSloppy, InByVal) || key->isRope())
        return { };
    AtomStringImpl* atom = m_vm.retainedStrings().atomOfOtherWidth(key);
    if (!atom || parseIndex(*atom))
        return { };
    m_keyOfOtherWidth = key->tryGetValueImpl();
    return CacheableIdentifier::createFromImmortalIdentifier(atom);
}

// The caller keeps the key alive.
ALWAYS_INLINE CacheableIdentifier AccessWithThreads::nameOf(JSValue key)
{
    if (auto name = CacheableIdentifier::getCacheableIdentifier(key))
        return key.isSymbol() || !parseIndex(*name.data) ? CacheableIdentifier::createFromCell(key.asCell()) : CacheableIdentifier();
    if (key.isString())
        return nameOfKeyOfOtherWidth(asString(key));
    if (key.isCell() || key.isNumber() || is(InByVal, DeleteByValStrict, DeleteByValSloppy))
        return { };
    m_primitiveKey = key;
    return nonStringPrimitiveKeyForSubscript(key);
}

// A site never stops trying for good. Its cool-down makes that rare, and it is how the cases of changed prototypes get dropped.
// A case does not name the prototype of a poly proto object. If that changes, the case stays until its old structure dies.
ALWAYS_INLINE bool AccessWithThreads::shouldLearn(JSValue base, CacheableIdentifier name)
{
    // The code raises the countdown if it has found an entry that it cannot use.
    if (m_cache.isMegamorphicWithThreads) {
        if (std::exchange(m_cache.countdown, 0) || !base.isCell())
            return false;
        // The usual cool-down is too long for filling a table. This only limits the attempts that give no entry, or one for a poly proto object.
        constexpr unsigned freeAttempts = 32;
        constexpr unsigned missesPerAttempt = 32;
        bool isThrottled = m_cache.repatchCount >= freeAttempts;
        if (Structure* structure = base.asCell()->structure(); structure->hasPolyProto() && isLikelyToRepeat(base.asCell(), structure, name, isThrottled))
            return true;
        // A fixed interval could meet the same access of a loop each time.
        if (isThrottled)
            return !(WTF::intHash(m_vm.groupMember()->missesOfInlineCaches) % missesPerAttempt);
        ++m_cache.repatchCount;
        return true;
    }
    if (!m_cache.considerRepatchingCacheBy(m_vm, m_codeBlock, base.structureOrNull(), name))
        return false;
    // Optimized code can have used the table in line, and then this access is not typical.
    if (m_cache.canBeMegamorphic)
        tryBecomeMegamorphic();
    return true;
}

NEVER_INLINE bool AccessWithThreads::isLikelyToRepeat(JSCell* base, Structure* structure, CacheableIdentifier name, bool isThrottled)
{
    if (!name || m_keyOfOtherWidth || structure->isDictionary())
        return false;
    auto& cache = MegamorphicCacheWithThreads::of(m_vm);
    uint8_t hashOfSite = PtrHash<void*>::hash(&m_cache);
    auto& site = cache.site(hashOfSite);
    if (isThrottled && std::exchange(site.shouldHaveLearned, false)) {
        m_cache.repatchCount -= std::exchange(site.grant, std::min(4 * site.grant + 2, 32));
        return true;
    }
    uint64_t key = (std::bit_cast<uintptr_t>(name.uid()) << 32 | structure->id().bits()) ^ std::bit_cast<uintptr_t>(loadPrototypeWithoutLock(base, structure->id())) << 12;
    m_noteOfMiss = cache.noteIfSecondMiss(key + static_cast<uint8_t>(m_cache.accessType), hashOfSite);
    if (isThrottled && !m_noteOfMiss)
        site.grant /= 2;
    return m_noteOfMiss;
}

bool AccessWithThreads::mayAddCase()
{
    if (m_keyOfOtherWidth) {
        cannotCache();
        return false;
    }
    return !m_cache.isMegamorphicWithThreads || !m_cache.isFullWithThreads || !numberOfCasesToKeep();
}

// The next case drops them all if one is out of date.
size_t AccessWithThreads::numberOfCasesToKeep()
{
    ConcurrentJSLocker locker(m_codeBlock->m_lock);
    auto cases = m_cache.listedAccessCases(locker);
    return std::ranges::all_of(cases, &AccessCase::couldStillSucceed) ? cases.size() : 0;
}

std::optional<AccessCase::AccessType> AccessWithThreads::megamorphicCase() const
{
    if (is(GetById, GetByIdWithThis, GetPrivateNameById))
        return AccessCase::LoadMegamorphic;
    if (is(GetByVal, GetByValWithThis, GetPrivateName))
        return AccessCase::IndexedMegamorphicLoad;
    if (is(PutByIdStrict, PutByIdSloppy, PutByIdDirectStrict, PutByIdDirectSloppy))
        return AccessCase::StoreMegamorphic;
    if (is(PutByValStrict, PutByValSloppy, PutByValDirectStrict, PutByValDirectSloppy))
        return AccessCase::IndexedMegamorphicStore;
    if (is(InById))
        return AccessCase::InMegamorphic;
    if (is(InByVal, HasPrivateName))
        return AccessCase::IndexedMegamorphicIn;
    return std::nullopt;
}

// The handler replaces all cases. What no entry can stand for gets its case again later.
bool AccessWithThreads::tryBecomeMegamorphic(bool callsGetter)
{
    // So the DFG uses a cache there too. Its megamorphic nodes read the MegamorphicCache.
    m_cache.tookSlowPath = true;
    if (Options::forceICFailure())
        return false;
    callsGetter |= m_cache.hasMegamorphicGetterWithThreads;
    Ref accessCase = AccessCase::create(m_vm, m_codeBlock, callsGetter ? AccessCase::LoadMegamorphicGetter : *megamorphicCase(), callsGetter ? m_cache.identifier() : CacheableIdentifier());
    GCSafeConcurrentJSLocker locker(m_codeBlock->m_lock, m_vm);
    if (!m_cache.addAccessCase(locker, m_globalObject, m_codeBlock, ECMAMode::fromBool(isStrict()), m_cache.identifier(), WTF::move(accessCase)).generatedMegamorphicCode())
        return false;
    m_cache.canBeMegamorphic = true;
    m_cache.hasMegamorphicGetterWithThreads = callsGetter;
    return true;
}

// For an access that an entry can stand for. False if it is to get a case.
bool AccessWithThreads::tryUseEntries(bool callsGetter)
{
    if (m_primitiveKey || (callsGetter && !is(GetById)))
        return false;
    if (m_cache.isMegamorphicWithThreads && (!callsGetter || m_cache.hasMegamorphicGetterWithThreads))
        return true;
    if (!megamorphicCase() || (!m_keyOfOtherWidth && numberOfCasesToKeep() + !m_cache.isMegamorphicWithThreads < Options::maxAccessVariantListSize()))
        return false;
    return tryBecomeMegamorphic(callsGetter);
}

ALWAYS_INLINE bool AccessWithThreads::shouldLearnElement(JSValue base, JSValue key, ArrayProfile* profile)
{
    if (!base.isCell() || !key.isInt32() || !shouldLearn(base, { }) || !mayAddCase())
        return false;
    if (profile)
        profile->computeUpdatedPrediction(m_codeBlock, base.asCell()->structure());
    return true;
}

void AccessWithThreads::flattenOrGiveUp(JSCell* obstacle)
{
    // What a megamorphic site sees is likely to be used as a table.
    if (!obstacle || (m_cache.isMegamorphicWithThreads && !obstacle->structure()->mayBePrototype()) || !tryFlattenForCaching(m_vm, obstacle))
        cannotCache();
}

// notFound if there is nothing to learn this time.
size_t AccessWithThreads::cacheableDepth(const PrototypeChainSnapshot& chain, JSCell* holder)
{
    size_t depth = chain.depthOf(holder);
    if (depth == notFound) {
        // Without an obstacle, the chain has changed or ends in a poly proto object.
        if (chain.obstacle() || chain.isUnchanged(0, chain.links().size() - 1))
            flattenOrGiveUp(chain.obstacle());
        return notFound;
    }
    // The DFG cannot watch a dictionary.
    return depth && chain.reachesObstacle(depth) && tryFlattenForCaching(m_vm, holder) ? notFound : depth;
}

static bool leadsThroughPolyProto(Structure* structure, std::span<const PrototypeChainSnapshot::Link> prototypes)
{
    return std::ranges::any_of(prototypes, [&](auto& link) {
        return std::exchange(structure, link.structure)->hasPolyProto();
    });
}

static Vector<PolyProtoAccessChain::Prototype, PrototypeChainSnapshot::maxDepth + 1> prototypesToCompare(Structure* structure, std::span<const PrototypeChainSnapshot::Link> links)
{
    Vector<PolyProtoAccessChain::Prototype, PrototypeChainSnapshot::maxDepth + 1> prototypes;
    for (auto& link : links)
        prototypes.append({ std::exchange(structure, link.structure)->hasPolyProto() ? nullptr : link.object, link.structure->id() });
    return prototypes;
}

auto AccessWithThreads::describe(Structure* base, Links prototypes, NOESCAPE const Invocable<ObjectPropertyCondition(JSObject*, Structure*)> auto& conditionFor) -> std::optional<Prototypes>
{
    if (prototypes.empty())
        return Prototypes { };

    Prototypes result { { }, PolyProtoAccessChain::createWithThreads(prototypesToCompare(base, prototypes).span()) };
    if (result.chain->usesPolyProto())
        return result;

    Vector<ObjectPropertyCondition, 8> conditions;
    for (auto& link : prototypes) {
        ObjectPropertyCondition condition = conditionFor(asObject(link.object), link.structure);
        if (!condition || !condition.condition().isStillValidAssumingImpurePropertyWatchpoint(Concurrency::MainThread, link.structure, asObject(link.object))) {
            cannotCache();
            return std::nullopt;
        }
        conditions.append(condition);
    }
    result.conditions = ObjectPropertyConditionSet::create(WTF::move(conditions));
    return result;
}

auto AccessWithThreads::describeLookup(Structure* base, Links prototypes, UniquedStringImpl* uid, JSObject* holder, const void* customFunction) -> std::optional<Prototypes>
{
    return describe(base, prototypes, [&](JSObject* object, Structure* structure) -> ObjectPropertyCondition {
        if (object != holder)
            return ObjectPropertyCondition::absence(m_vm, m_codeBlock, object, uid, structure->storedPrototypeObject());
        unsigned attributes;
        PropertyOffset offset = structure->get(m_vm, uid, attributes);
        if (!isValidOffset(offset))
            return customFunction && structure->findPropertyHashEntry(uid) ? ObjectPropertyCondition::hasStaticProperty(m_vm, m_codeBlock, object, uid) : ObjectPropertyCondition();
        if (!customFunction)
            return ObjectPropertyCondition::presence(m_vm, m_codeBlock, object, uid, offset, attributes);
        JSValue value = object->getDirect(m_vm, uid);
        if (!value || !value.isCustomGetterSetter())
            return { };
        auto* custom = uncheckedDowncast<CustomGetterSetter>(value.asCell());
        if (custom->getter().untaggedPtr() != customFunction && custom->setter().untaggedPtr() != customFunction)
            return { };
        return ObjectPropertyCondition::equivalence(m_vm, m_codeBlock, object, uid, value);
    });
}

void AccessWithThreads::addCase(RefPtr<AccessCase>&& accessCase, RefPtr<PolyProtoAccessChain>&& chain)
{
    RELEASE_ASSERT(!m_keyOfOtherWidth);
    if (!accessCase || Options::forceICFailure())
        return cannotCache();
    accessCase->setPrototypeChainWithThreads(WTF::move(chain));

    if (m_primitiveKey) {
        switch (accessCase->type()) {
#define CONVERT(what) \
        case AccessCase::what: \
            accessCase->convertToNonStringPrimitiveKeyAccessType(m_primitiveKey.isUndefined() ? AccessCase::IndexedUndefinedKey##what \
                : m_primitiveKey.isNull() ? AccessCase::IndexedNullKey##what : m_primitiveKey.isTrue() ? AccessCase::IndexedTrueKey##what : AccessCase::IndexedFalseKey##what); \
            break;
        CONVERT(Load)
        CONVERT(Miss)
        CONVERT(Replace)
        CONVERT(Transition)
#undef CONVERT
        default:
            return cannotCache();
        }
    }

    AccessGenerationResult result;
    {
        GCSafeConcurrentJSLocker locker(m_codeBlock->m_lock, m_vm);
        result = m_cache.addAccessCase(locker, m_globalObject, m_codeBlock, ECMAMode::fromBool(isStrict()), m_cache.identifier(), WTF::move(accessCase));
        if (!result.shouldResetStubAndFireWatchpoints())
            return;
    }
    result.fireWatchpoints(m_vm);
    GCSafeConcurrentJSLocker locker(m_codeBlock->m_lock, m_vm);
    m_cache.reset(locker, m_codeBlock);
}

void AccessWithThreads::addEntry(bool isStore, Structure* base, Links prototypes, CacheableIdentifier name, PropertyOffset offset, Entry&& entry)
{
    ASSERT(!leadsThroughPolyProto(base, prototypes));
    m_isForPolyProto |= entry.kind == Kind::PolyProto || entry.kind == Kind::PassesStore;
    entry.uid = m_keyOfOtherWidth ? m_keyOfOtherWidth : name.uid();
    entry.structureID = base->id();
    entry.encodedOffset = isValidOffset(offset) ? indexRelativeToBase(offset) : 0;
    auto& cache = MegamorphicCacheWithThreads::of(m_vm);
    cache.add(isStore ? cache.stores() : cache.loads(), WTF::move(entry), prototypesToCompare(base, prototypes).span());
    // The next copies of a class are likely to be used more than once too.
    if (auto* note = std::exchange(m_noteOfMiss, nullptr))
        cache.site(std::exchange(*note, { }).hashOfFirstSite).shouldHaveLearned = true;
    // This pays for two attempts. A key that is no atom may never come again, nor may a copy of a poly proto class.
    if (!m_keyOfOtherWidth && !m_isForPolyProto)
        m_cache.repatchCount -= std::min<uint8_t>(m_cache.repatchCount, 2);
}

void AccessWithThreads::addEntriesOfLookup(Links links, CacheableIdentifier name, PropertyOffset offset, Kind kind)
{
    size_t first = 0;
    for (size_t last = 0; last + 1 < links.size(); ++last) {
        if (!links[last].structure->hasPolyProto())
            continue;
        addEntry(false, links[first].structure, links.subspan(first + 1, last - first), name, knownPolyProtoOffset, { .kind = Kind::PolyProto });
        first = last + 1;
    }
    addEntry(false, links[first].structure, links.subspan(first + 1), name, offset, { .kind = kind });
}

NEVER_INLINE void AccessWithThreads::learnProxy(CacheableIdentifier name)
{
    // The case of a proxy takes any key.
    m_keyOfOtherWidth = nullptr;
    const bool isById = is(GetById, GetByIdWithThis, InById, PutByIdStrict, PutByIdSloppy);
    if (name.isPrivateName() || m_primitiveKey || m_cache.throwsIfAbsent || !mayAddCase() || !(isById || is(GetByVal, GetByValWithThis, InByVal, PutByValStrict, PutByValSloppy)))
        return cannotCache();

    AccessCase::AccessType type = isById ? AccessCase::ProxyObjectStore : AccessCase::IndexedProxyObjectStore;
    if (isQuery())
        type = isById ? AccessCase::ProxyObjectIn : AccessCase::IndexedProxyObjectIn;
    else if (is(GetById, GetByIdWithThis, GetByVal, GetByValWithThis))
        type = isById ? AccessCase::ProxyObjectLoad : AccessCase::IndexedProxyObjectLoad;
    if (isById)
        name.ensureIsCell(m_vm);
    addCase(AccessCase::create(m_vm, m_codeBlock, type, isById ? name : CacheableIdentifier()));
}

// Only with the DFG is it stored without the lock.
static bool isCacheableLastIndex(JSCell* base, CacheableIdentifier name)
{
    return name == Identifiers::lastIndexAtom() && base->type() == RegExpObjectType && Options::useDFGJIT() && !isRestrictedToThread(base);
}

bool AccessWithThreads::tryLearnSpecialProperty(JSCell* base, CacheableIdentifier name, const PropertySlot& slot)
{
    if (isQuery() || isRestrictedToThread(base))
        return false;

    if (auto* module = dynamicDowncast<JSModuleNamespaceObject>(base); module && !name.isSymbol() && slot.moduleNamespaceSlot()) {
        if (mayAddCase())
            addCase(ModuleNamespaceAccessCase::create(m_vm, m_codeBlock, name, module, slot.moduleNamespaceSlot()->environment, ScopeOffset(slot.moduleNamespaceSlot()->scopeOffset)));
        return true;
    }

    if (m_cache.accessType == AccessType::GetById && isCacheableLastIndex(base, name)) {
        if (mayAddCase())
            addCase(AccessCase::create(m_vm, m_codeBlock, AccessCase::RegExpLastIndexLoad, name));
        return true;
    }

    if (name != Identifiers::lengthAtom())
        return false;
    AccessCase::AccessType type;
    if (isJSArray(base))
        type = AccessCase::ArrayLength;
    else if (base->isString())
        type = AccessCase::StringLength;
    else if (base->type() == DirectArgumentsType && !uncheckedDowncast<DirectArguments>(base)->overrodeThings())
        type = AccessCase::DirectArgumentsLength;
    else if (base->type() == ScopedArgumentsType && !uncheckedDowncast<ScopedArguments>(base)->overrodeThings())
        type = AccessCase::ScopedArgumentsLength;
    else
        return false;
    if (mayAddCase())
        addCase(AccessCase::create(m_vm, m_codeBlock, type, CacheableIdentifier::createFromImmortalIdentifier(name.uid())));
    return true;
}

// These read nothing that changes while the thread runs.
static bool isIntrinsicGetterSafeWithThreads(Intrinsic intrinsic)
{
    return intrinsic == TypedArrayLengthIntrinsic || intrinsic == TypedArrayByteLengthIntrinsic || intrinsic == TypedArrayByteOffsetIntrinsic
        || intrinsic == DataViewByteLengthIntrinsic || intrinsic == SpeciesGetterIntrinsic;
}

// Functions of one structure can differ in what they have yet to reify. Those that get no `prototype` have structures of their own.
static bool mayReifyLater(JSCell* object, CacheableIdentifier name)
{
    if (object->type() != JSFunctionType)
        return false;
    auto* function = uncheckedDowncast<JSFunction>(object);
    return name != Identifiers::prototypeAtom() || function->isHostOrBuiltinFunction() || function->jsExecutable()->hasPrototypeProperty();
}

void AccessWithThreads::learnLookup(const PrototypeChainSnapshot& chain, JSCell* base, CacheableIdentifier name, bool found, const PropertySlot& slot)
{
    if ((found && !slot.isCacheable()) || slot.isTaintedByOpaqueObject() || slot.watchpointSet())
        return cannotCache();
    JSObject* holder = found ? slot.slotBase() : nullptr;
    size_t depth = cacheableDepth(chain, holder);
    if (depth == notFound || !chain.isUnchanged(0, depth))
        return;

    Links links = chain.links().first(depth + 1);
    if (JSObject::mightBeSpecialProperty(JSFunctionType, name.uid()) && std::ranges::any_of(links.first(depth + !found), [&](auto& link) { return mayReifyLater(link.object, name); }))
        return cannotCache();

    bool viaGlobalProxy = base->type() == GlobalProxyType;
    Structure* structure = base->isObject() ? chain[0].structure : base->structure();
    Links prototypes = links.subspan(base->isObject());
    bool isCustom = found && slot.isCustom();
    PropertyOffset offset = found && !isCustom ? slot.cachedOffset() : invalidOffset;
    bool isAccessor = found && slot.isAccessor();
    // A string uses the entries of its prototype, which has another length.
    bool fitsEntry = !isCustom && !viaGlobalProxy && (base->isObject() || base->isString()) && name != Identifiers::lengthAtom();
    // A typed array ends the search for such a name, so nothing is known of its prototypes.
    if (!found && leadsThroughPolyProto(structure, prototypes) && isCanonicalNumericIndexString(name.uid()))
        fitsEntry = false;
    if (fitsEntry && tryUseEntries(isAccessor && !isQuery()))
        return addEntriesOfLookup(links, name, offset, isAccessor ? Kind::Accessor : Kind::Plain);
    if (!mayAddCase())
        return;
    if (viaGlobalProxy && (isQuery() || (depth && found && !slot.isValue()) || leadsThroughPolyProto(structure, prototypes)))
        return cannotCache();
    if (isCustom && (leadsThroughPolyProto(structure, prototypes) || (chain[depth].structure->isDictionary() && !isValidOffset(slot.cachedOffset()))))
        return cannotCache();

    // So that the DFG can take the value for a constant.
    if (found && !isQuery() && isValidOffset(slot.cachedOffset()))
        chain[depth].structure->startWatchingPropertyForReplacements(m_vm, slot.cachedOffset());

    auto description = describeLookup(structure, prototypes, name.uid(), holder, isCustom && !isQuery() ? slot.customGetter().untaggedPtr() : nullptr);
    if (!description)
        return;
    auto& conditions = description->conditions;
    addCase([&] -> RefPtr<AccessCase> {
        if (isQuery())
            return AccessCase::create(m_vm, m_codeBlock, found ? AccessCase::InHit : AccessCase::InMiss, name, found ? slot.cachedOffset() : invalidOffset, structure, conditions);
        if (!found || slot.isValue())
            return ProxyableAccessCase::create(m_vm, m_codeBlock, found ? AccessCase::Load : AccessCase::Miss, name, offset, structure, conditions, viaGlobalProxy, nullptr, nullptr);

        if (!isCustom) {
            auto* getter = dynamicDowncast<JSFunction>(slot.getterSetter()->getter());
            if (getter && !viaGlobalProxy && isIntrinsicGetterSafeWithThreads(getter->intrinsic()) && InlineCacheCompiler::canEmitIntrinsicGetter(m_cache, getter, structure))
                return IntrinsicGetterAccessCase::create(m_vm, m_codeBlock, name, offset, structure, conditions, getter, nullptr);
            return GetterSetterAccessCase::create(m_vm, m_codeBlock, AccessCase::Getter, name, offset, structure, conditions, viaGlobalProxy, nullptr, nullptr, nullptr, std::nullopt, nullptr);
        }

        auto domAttribute = slot.domAttribute();
        if (domAttribute) {
            if (m_cache.thisValueIsInExtraGPR())
                return nullptr;
            // The embedder's snippets were written for one thread.
            domAttribute->domJIT = nullptr;
        }
        auto type = slot.attributes() & PropertyAttribute::CustomAccessor ? AccessCase::CustomAccessorGetter : AccessCase::CustomValueGetter;
        return GetterSetterAccessCase::create(m_vm, m_codeBlock, type, name, offset, structure, conditions, viaGlobalProxy, nullptr, slot.customGetter(), prototypes.empty() ? nullptr : holder, domAttribute, nullptr);
    }(), WTF::move(description->chain));
}

ALWAYS_INLINE bool AccessWithThreads::lookUp(JSValue base, CacheableIdentifier name, PropertySlot& slot, bool learns)
{
    auto scope = DECLARE_THROW_SCOPE(m_vm);
    if (learns && base.asCell()->type() == ProxyObjectType) [[unlikely]] {
        learnProxy(name);
        learns = false;
    }

    JSCell* first = learns ? base.asCell() : nullptr;
    if (first && !first->isObject())
        first = first->structure()->prototypeForLookup(m_globalObject).asCell();
    else if (first && first->type() == GlobalProxyType)
        first = uncheckedDowncast<JSGlobalProxy>(first)->target();
    PrototypeChainSnapshot chain(first, /* acceptsGlobalObject */ first && base.asCell()->type() == GlobalProxyType);

    VMEntryObserver entryObserver(m_vm);
    bool found = base.getPropertySlot(m_globalObject, name, slot);
    RETURN_IF_EXCEPTION(scope, false);
    if (!learns || (found ? tryLearnSpecialProperty(base.asCell(), name, slot) : m_cache.throwsIfAbsent))
        return found;
    if (!entryObserver.didEnter())
        learnLookup(chain, base.asCell(), name, found, slot);
    else if (slot.isTaintedByOpaqueObject())
        cannotCache();
    return found;
}

JSValue AccessWithThreads::get(JSValue base, JSValue receiver, CacheableIdentifier name)
{
    bool learns = shouldLearn(base, name);
    if (!learns && (shouldUseTable(name) || (name == Identifiers::lengthAtom() && isJSArray(base))))
        return table().get(m_globalObject, base, receiver, name);

    auto scope = DECLARE_THROW_SCOPE(m_vm);
    PropertySlot slot(receiver, PropertySlot::InternalMethodType::Get);
    bool found = lookUp(base, name, slot, learns);
    RETURN_IF_EXCEPTION(scope, { });
    if (!found && m_cache.throwsIfAbsent) [[unlikely]]
        return throwException(m_globalObject, scope, createUndefinedVariableError(m_globalObject, Identifier::fromUid(m_vm, name.uid())));
    RELEASE_AND_RETURN(scope, found ? slot.getValue(m_globalObject, name) : jsUndefined());
}

void AccessWithThreads::learnOwnLookup(const PrototypeChainSnapshot& chain, CacheableIdentifier name, bool found, PropertyOffset offset)
{
    if (chain.links().empty() || (!found && chain.reachesObstacle(0)))
        return flattenOrGiveUp(chain.obstacle());
    if (!chain.isUnchanged(0, 0))
        return;

    Structure* structure = chain[0].structure;
    if (tryUseEntries())
        return addEntry(false, structure, { }, name, offset);
    if (is(CheckPrivateBrand))
        return addCase(AccessCase::createCheckPrivateBrand(m_vm, m_codeBlock, name, structure));
    if (isQuery())
        return addCase(AccessCase::create(m_vm, m_codeBlock, found ? AccessCase::InHit : AccessCase::InMiss, name, offset, structure));
    if (found)
        structure->startWatchingPropertyForReplacements(m_vm, offset);
    addCase(ProxyableAccessCase::create(m_vm, m_codeBlock, found ? AccessCase::Load : AccessCase::Miss, name, offset, structure, { }, false, nullptr, nullptr));
}

JSValue AccessWithThreads::getOwn(JSValue base, CacheableIdentifier name)
{
    auto scope = DECLARE_THROW_SCOPE(m_vm);
    bool learns = shouldLearn(base, name);
    PrototypeChainSnapshot chain(learns && base.isObject() ? base.asCell() : nullptr);
    PropertySlot slot(base, PropertySlot::InternalMethodType::GetOwnProperty);
    bool found;
    if (is(GetByIdDirect)) {
        SharedCellLocker locker { objectToLock(base) };
        found = base.getOwnPropertySlot(m_globalObject, name, slot);
    } else {
        JSObject* object = base.toObject(m_globalObject);
        RETURN_IF_EXCEPTION(scope, { });
        found = object->getPrivateField(m_globalObject, name, slot);
    }
    RETURN_IF_EXCEPTION(scope, { });

    if (found && (!slot.isCacheableValue() || slot.slotBase() != base || slot.watchpointSet()))
        cannotCache();
    else if (learns)
        learnOwnLookup(chain, name, found, found ? slot.cachedOffset() : invalidOffset);
    RELEASE_AND_RETURN(scope, found ? slot.getValue(m_globalObject, name) : jsUndefined());
}

void AccessWithThreads::learnAbsentElement(JSCell* base, int32_t index)
{
    if (index < 0)
        return cannotCache();
    PrototypeChainSnapshot chain(base);
    if (cacheableDepth(chain, nullptr) == notFound)
        return;
    for (auto [object, structure, polyProtoChanges] : chain.links()) {
        if (structure->hasPolyProto() || hasIndexedProperties(structure->indexingType()) || structure->mayInterceptIndexedAccesses() || structure->typeInfo().interceptsGetOwnPropertySlotByIndexEvenWhenLengthIsNotZero())
            return cannotCache();
    }
    auto description = describe(chain[0].structure, chain.links().subspan(1), [&](JSObject* object, Structure* structure) {
        return ObjectPropertyCondition::absenceOfIndexedProperties(m_vm, m_codeBlock, object, structure->storedPrototypeObject());
    });
    if (description)
        addCase(AccessCase::create(m_vm, m_codeBlock, isQuery() ? AccessCase::IndexedNoIndexingInMiss : AccessCase::IndexedNoIndexingMiss, nullptr, invalidOffset, chain[0].structure, description->conditions), WTF::move(description->chain));
}

static bool hasNoElements(JSCell* cell)
{
    return cell->isObject() && !hasIndexedProperties(cell->indexingType()) && !cell->structure()->typeInfo().interceptsGetOwnPropertySlotByIndexEvenWhenLengthIsNotZero();
}

JSValue AccessWithThreads::getByVal(JSValue base, JSValue receiver, JSValue key, ArrayProfile* profile)
{
    EnsureStillAliveScope ownerOfName(key);
    if (auto name = nameOf(key); name && !base.isUndefinedOrNull())
        return base.isCell() ? get(base, receiver, name) : table().get(m_globalObject, base.synthesizePrototype(m_globalObject), receiver, name);
    if (shouldLearnElement(base, key, profile)) {
        if (hasNoElements(base.asCell()))
            learnAbsentElement(base.asCell(), key.asInt32());
        else
            repatchArrayGetByVal(m_globalObject, m_codeBlock, base, key, m_cache, is(GetByVal) ? GetByKind::ByVal : GetByKind::ByValWithThis);
    }
    return getByValWithThreads(m_globalObject, base, receiver, key, profile);
}

JSObject* AccessWithThreads::operandOfIn(JSValue base)
{
    auto scope = DECLARE_THROW_SCOPE(m_vm);
    if (base.isObject())
        return asObject(base);
    throwException(m_globalObject, scope, createInvalidInParameterError(m_globalObject, base));
    return nullptr;
}

bool AccessWithThreads::has(JSValue base, CacheableIdentifier name)
{
    auto scope = DECLARE_THROW_SCOPE(m_vm);
    JSObject* object = operandOfIn(base);
    RETURN_IF_EXCEPTION(scope, false);
    bool learns = shouldLearn(base, name);
    if (!learns && shouldUseTable(name))
        RELEASE_AND_RETURN(scope, table().has(m_globalObject, object, name));
    PropertySlot slot(object, PropertySlot::InternalMethodType::HasProperty);
    RELEASE_AND_RETURN(scope, lookUp(base, name, slot, learns));
}

bool AccessWithThreads::hasByVal(JSValue base, JSValue key, ArrayProfile* profile)
{
    EnsureStillAliveScope ownerOfName(key);
    if (auto name = nameOf(key))
        return has(base, name);
    if (base.isObject() && shouldLearnElement(base, key, profile)) {
        if (hasNoElements(base.asCell()))
            learnAbsentElement(base.asCell(), key.asInt32());
        else
            repatchArrayInByVal(m_globalObject, m_codeBlock, base, key, m_cache, InByKind::ByVal);
    }
    return CommonSlowPaths::opInByVal(m_globalObject, base, key, profile);
}

bool AccessWithThreads::hasPrivate(JSValue base, JSValue key)
{
    auto scope = DECLARE_THROW_SCOPE(m_vm);
    JSObject* object = operandOfIn(base);
    RETURN_IF_EXCEPTION(scope, false);
    auto name = nameOf(key);
    bool learns = shouldLearn(base, name);
    PrototypeChainSnapshot chain(learns ? object : nullptr);
    PropertySlot slot(object, PropertySlot::InternalMethodType::HasProperty);
    bool found = is(HasPrivateBrand) ? object->hasPrivateBrand(m_globalObject, key) : JSObject::getPrivateFieldSlot(object, m_globalObject, name, slot);
    if (learns)
        learnOwnLookup(chain, name, found, slot.isCacheableValue() ? slot.cachedOffset() : invalidOffset);
    return found;
}

static bool mayInterceptPut(Structure* structure, UniquedStringImpl* uid)
{
    return structure->typeInfo().overridesPut() && JSObject::mightBeSpecialProperty(structure->typeInfo().type(), uid);
}

// The case of a custom value calls its setter without a lock, which only the ErrorSettings are known to allow.
static bool hasCacheableSetter(const PutPropertySlot& slot)
{
    if (!slot.isCacheableCustom())
        return slot.isCacheableSetter();
    return slot.isCustomAccessor() || (slot.base() == slot.thisValue() && slot.base()->classInfo() == ErrorConstructor::info());
}

// The setter has run, and may have changed the receiver. That was locked until the call.
void AccessWithThreads::learnSetter(const PrototypeChainSnapshot& chain, CacheableIdentifier name, const PutPropertySlot& slot)
{
    JSObject* holder = slot.base();
    size_t depth = cacheableDepth(chain, holder);
    if (depth == notFound || !chain.isUnchanged(1, depth))
        return;

    auto* uid = name.uid();
    for (size_t i = 0; i < depth; ++i) {
        Structure* structure = chain[i].structure;
        if (isValidOffset(structure->get(m_vm, uid)) || structure->hasNonReifiedStaticProperty(uid) || (i && mayInterceptPut(structure, uid)))
            return cannotCache();
    }
    unsigned attributes = 0;
    PropertyOffset offset = chain[depth].structure->get(m_vm, uid, attributes);
    Links prototypes = chain.links().subspan(1, depth);
    bool isCustom = slot.isCacheableCustom();
    if (isCustom && leadsThroughPolyProto(chain[0].structure, prototypes))
        return cannotCache();
    if (slot.isCustomAccessor() && std::ranges::any_of(chain.links().first(depth + 1), [](auto& link) { return link.structure->typeInfo().overridesPut(); }))
        return cannotCache();
    // Its case saves little, and leaves most places to others.
    if (slot.isCustomAccessor() && numberOfCasesToKeep() >= Options::maxAccessVariantListSize() / 4)
        return cannotCache();
    if (isValidOffset(offset)) {
        auto kind = !isCustom ? PropertyAttribute::Accessor : slot.isCustomAccessor() ? PropertyAttribute::CustomAccessor : PropertyAttribute::CustomValue;
        if (!(attributes & kind) || (attributes & PropertyAttribute::ReadOnly))
            return cannotCache();
        chain[depth].structure->startWatchingPropertyForReplacements(m_vm, offset);
    } else if (!isCustom || chain[depth].structure->isDictionary() || !chain[depth].structure->hasNonReifiedStaticProperty(uid))
        return cannotCache();

    auto description = describeLookup(chain[0].structure, prototypes, uid, holder, isCustom ? slot.customSetter().untaggedPtr() : nullptr);
    if (!description)
        return;
    if (!isCustom)
        return addCase(GetterSetterAccessCase::create(m_vm, m_codeBlock, AccessCase::Setter, chain[0].structure, name, offset, description->conditions, nullptr, false), WTF::move(description->chain));
    auto type = slot.isCustomAccessor() ? AccessCase::CustomAccessorSetter : AccessCase::CustomValueSetter;
    addCase(GetterSetterAccessCase::create(m_vm, m_codeBlock, type, chain[0].structure, name, offset, description->conditions, nullptr, false, slot.customSetter(), depth ? holder : nullptr), WTF::move(description->chain));
}

void AccessWithThreads::learnStore(const PrototypeChainSnapshot& chain, Structure* newStructure, CacheableIdentifier name, const PutPropertySlot& slot)
{
    if (chain.links().empty())
        return cannotCache();
    Structure* structure = chain[0].structure;
    if (structure->mayHaveImmutableProperties() || newStructure->mayHaveImmutableProperties() || isCopyOnWrite(structure->indexingMode()))
        return cannotCache();
    if (hasCacheableSetter(slot) && mayAddCase())
        return learnSetter(chain, name, slot);
    if (!slot.isCacheablePut() || slot.base() != chain[0].object)
        return cannotCache();

    bool isPlain = isDirectPut() ? structure->typeInfo().type() == FinalObjectType : !structure->typeInfo().overridesPut();
    PropertyOffset offset = slot.cachedOffset();
    if (slot.type() == PutPropertySlot::ExistingProperty) {
        if (newStructure != structure)
            return;
        structure->didCachePropertyReplacement(m_vm, offset);
        if (isPlain && !isDirectPut() && tryUseEntries())
            addEntry(true, structure, { }, name, offset);
        else if (mayAddCase())
            addCase(AccessCase::createReplace(m_vm, m_codeBlock, name, offset, structure, false));
        return;
    }

    if (structure->isDictionary() || (isPrivatePut() && !structure->privateElementAdditionsAreCacheable()))
        return;
    unsigned newCapacity = structure->outOfLineCapacity() == newStructure->outOfLineCapacity() ? 0 : newStructure->outOfLineCapacity();
    bool needsOperation = newCapacity && (newCapacity > MegamorphicCacheWithThreads::maxNewCapacity || structure->couldHaveIndexingHeader());
    if (structure->mayBePrototype() || newStructure->isDictionary() || !newStructure->propertyAccessesAreCacheable()
        || Structure::addPropertyTransitionToExistingStructureConcurrently(structure, name.uid(), static_cast<unsigned>(PropertyAttribute::None), offset) != newStructure)
        return cannotCache();

    Links prototypes;
    if (!isDirectPut() && !isPrivatePut()) {
        size_t depth = cacheableDepth(chain, nullptr);
        if (depth == notFound || !chain.isUnchanged(1, depth))
            return;
        prototypes = chain.links().subspan(1);
    }
    // Only the conditions can say more about such a prototype.
    bool mayBeIntercepted = std::ranges::any_of(prototypes, [&](auto& link) { return mayInterceptPut(link.structure, name.uid()); });
    bool usesPolyProto = leadsThroughPolyProto(structure, prototypes);
    if (mayBeIntercepted && usesPolyProto)
        return cannotCache();
    bool hasPolyProtoAbove = usesPolyProto && leadsThroughPolyProto(prototypes[0].structure, prototypes.subspan(1));
    if (isPlain && !mayBeIntercepted && !hasPolyProtoAbove && !needsOperation && tryUseEntries()) {
        RELEASE_ASSERT(!newCapacity || newCapacity == std::max(structure->outOfLineCapacity() * outOfLineGrowthFactor, initialOutOfLineCapacity));
        if (usesPolyProto)
            addEntry(true, prototypes[0].structure, prototypes.subspan(1), name, invalidOffset, { .kind = Kind::PassesStore });
        Kind kind = isDirectPut() ? Kind::Direct : usesPolyProto ? Kind::PolyProto : Kind::Plain;
        return addEntry(true, structure, usesPolyProto ? Links() : prototypes, name, offset, { .newStructureID = newStructure->id(), .newCapacity = static_cast<uint8_t>(newCapacity), .kind = kind });
    }
    if (!mayAddCase())
        return;
    auto description = describe(structure, prototypes, [&](JSObject* object, Structure* structureOfPrototype) {
        return ObjectPropertyCondition::absenceOfSetEffect(m_vm, m_codeBlock, object, name.uid(), structureOfPrototype->storedPrototypeObject());
    });
    if (description)
        addCase(AccessCase::createTransition(m_vm, m_codeBlock, name, offset, structure, newStructure, description->conditions, nullptr, m_cache), WTF::move(description->chain));
}

// Only its proxy was locked before the store.
void AccessWithThreads::learnStoreToGlobalObject(const PrototypeChainSnapshot& chain, CacheableIdentifier name, const PutPropertySlot& slot)
{
    if (chain.links().empty() || m_primitiveKey || !slot.isCacheablePut() || slot.type() != PutPropertySlot::ExistingProperty || slot.base() != chain[0].object || chain[0].structure->mayHaveImmutableProperties())
        return cannotCache();
    if (!chain.isUnchanged(0, 0) || !mayAddCase())
        return;
    chain[0].structure->didCachePropertyReplacement(m_vm, slot.cachedOffset());
    addCase(AccessCase::createReplace(m_vm, m_codeBlock, name, slot.cachedOffset(), chain[0].structure, /* viaGlobalProxy */ true));
}

// The code of a case neither grows the storage of an array nor calls the setter of a custom accessor, which the caller's lock
// keeps from being hidden meanwhile. The case still saves the lookup.
ALWAYS_INLINE bool AccessWithThreads::tryPutByCase(JSObject* base, CacheableIdentifier name, JSValue value, PutPropertySlot& slot)
{
    auto type = isJSArray(base) ? AccessCase::Transition : AccessCase::CustomAccessorSetter;
    auto matches = [&](AccessCase* accessCase) {
        return accessCase && accessCase->type() == type && accessCase->structureID() == base->structureID() && accessCase->uid() == name.uid();
    };
    auto* handler = m_cache.firstHandler();
    while (handler && !matches(handler->accessCase()))
        handler = handler->next();
    if (!handler)
        return false;
    AccessCase& accessCase = *handler->accessCase();
    if (accessCase.usesPolyProto() || !accessCase.couldStillSucceed())
        return false;
    if (type == AccessCase::Transition) {
        base->putDirect(m_vm, name, value, slot);
        return true;
    }

    auto* chain = accessCase.polyProtoAccessChain();
    JSObject* holder = chain ? asObject(chain->knownPrototypes().last().object) : base;
    PutValueFunc setter = accessCase.as<GetterSetterAccessCase>().customAccessor().retaggedPtr<CFunctionPtrTag, PutValueFunc::Ptr>();
    if (PropertyOffset offset = accessCase.offset(); isValidOffset(offset)) {
        WTF::loadLoadFence();
        JSValue custom = chain ? tryLoadPropertyOfStructure(holder, chain->knownPrototypes().last().structureID, offset) : base->getDirect(offset);
        if (!custom || uncheckedDowncast<CustomGetterSetter>(custom.asCell())->setter() != setter)
            return false;
    }
    // To a test this is a hit.
    --m_vm.groupMember()->missesOfInlineCaches;
    setter(holder->realm(), JSValue::encode(base), JSValue::encode(value), PropertyName(name));
    return true;
}

void AccessWithThreads::put(JSValue base, CacheableIdentifier name, JSValue value)
{
    auto scope = DECLARE_THROW_SCOPE(m_vm);
    if (isPrivatePut()) {
        base = base.toObject(m_globalObject);
        RETURN_IF_EXCEPTION(scope, void());
    }

    bool learns = shouldLearn(base, name);
    if (learns && base.asCell()->type() == ProxyObjectType && !isPrivatePut()) [[unlikely]] {
        learnProxy(name);
        learns = false;
    }
    CellLocker locker { isPrivatePut() || isDirectPut() ? objectToLock(base) : baseOfStoreToLock(base) };
    bool viaGlobalProxy = learns && base.asCell()->type() == GlobalProxyType && !isPrivatePut() && !isDirectPut();
    PrototypeChainSnapshot chain(viaGlobalProxy ? uncheckedDowncast<JSGlobalProxy>(base)->target() : learns ? base.asCell() : nullptr);
    // Many keys at one site are a sign of a table.
    PutPropertySlot slot(base, isStrict(), m_cache.identifier() || !m_cache.tookSlowPath ? m_codeBlock->putByIdContext() : PutPropertySlot::UnknownContext);
    VMEntryObserver entryObserver(m_vm);
    if (is(DefinePrivateNameById, DefinePrivateNameByVal))
        asObject(base)->definePrivateField(m_globalObject, name, value, slot);
    else if (isPrivatePut())
        asObject(base)->setPrivateField(m_globalObject, name, value, slot);
    else if (isDirectPut())
        CommonSlowPaths::putDirectWithReify(m_vm, m_globalObject, asObject(base), name, value, slot);
    else if (learns || !base.isObject() || !tryPutByCase(asObject(base), name, value, slot))
        base.putInline(m_globalObject, name, value, slot);
    RETURN_IF_EXCEPTION(scope, void());
    if (!learns)
        return;

    if (entryObserver.didEnter() && slot.isCacheablePut())
        slot.disableCaching();
    Structure* newStructure = base.asCell()->structure();
    EnsureStillAliveScope keepNewStructure(newStructure);
    locker.unlockEarly();
    if (viaGlobalProxy)
        return learnStoreToGlobalObject(chain, name, slot);
    if (name == Identifiers::lengthAtom() && isJSArray(base) && is(PutByIdStrict, PutByIdSloppy) && mayAddCase())
        return addCase(AccessCase::create(m_vm, m_codeBlock, AccessCase::ArrayLengthStore, name));
    if (is(PutByIdStrict, PutByIdSloppy) && isCacheableLastIndex(base.asCell(), name) && mayAddCase())
        return addCase(AccessCase::create(m_vm, m_codeBlock, AccessCase::RegExpLastIndexStore, name));
    learnStore(chain, newStructure, name, slot);
}

void AccessWithThreads::putByVal(JSValue base, JSValue key, JSValue value, ArrayProfile* profile)
{
    EnsureStillAliveScope ownerOfName(key);
    // The register of the profile is not set for private names.
    if (auto name = nameOf(key); name && (base.isObject() || isPrivatePut()))
        return put(base, name, value);
    if (base.isObject() && !isCopyOnWrite(base.asCell()->indexingMode()) && shouldLearnElement(base, key, profile)) {
        auto kind = isDirectPut() ? (isStrict() ? PutByKind::ByValDirectStrict : PutByKind::ByValDirectSloppy) : (isStrict() ? PutByKind::ByValStrict : PutByKind::ByValSloppy);
        repatchArrayPutByVal(m_globalObject, m_codeBlock, base, key, m_cache, kind);
    }
    putByValWithThreads(m_globalObject, base, key, value, profile, ECMAMode::fromBool(isStrict()), isDirectPut());
}

bool AccessWithThreads::remove(JSValue base, CacheableIdentifier name)
{
    auto scope = DECLARE_THROW_SCOPE(m_vm);
    JSObject* object = base.toObject(m_globalObject);
    RETURN_IF_EXCEPTION(scope, false);

    bool learns = base.isObject() && !parseIndex(name) && shouldLearn(base, name);
    CellLocker locker { learns ? object : nullptr };
    Structure* structure = WTF::opaque(object->structure());
    bool wasDictionary = structure->isDictionary();
    DeletePropertySlot slot;
    bool result = object->methodTable()->deleteProperty(object, m_globalObject, name, slot);
    RETURN_IF_EXCEPTION(scope, false);
    Structure* newStructure = object->structure();
    locker.unlockEarly();
    if (!result && isStrict()) {
        throwTypeError(m_globalObject, scope, UnableToDeletePropertyError);
        return false;
    }
    if (!learns)
        return result;

    if (!slot.isCacheableDelete() || slot.isDeleteHit() || wasDictionary || !structureTellsWherePropertiesAre(structure) || !structureTellsWhatIsAbsent(structure))
        cannotCache();
    else if (newStructure == structure)
        addCase(AccessCase::create(m_vm, m_codeBlock, slot.isNonconfigurable() ? AccessCase::DeleteNonConfigurable : AccessCase::DeleteMiss, name, invalidOffset, structure));
    return result;
}

bool AccessWithThreads::removeByVal(JSValue base, JSValue key)
{
    EnsureStillAliveScope ownerOfName(key);
    if (auto name = nameOf(key))
        return remove(base, name);
    if (key.isNumber())
        cannotCache();
    return deleteByValWithThreads(m_globalObject, base, key, ECMAMode::fromBool(isStrict()));
}

void AccessWithThreads::accessBrand(JSValue base, JSValue brand)
{
    auto scope = DECLARE_THROW_SCOPE(m_vm);
    JSObject* object = base.toObject(m_globalObject);
    RETURN_IF_EXCEPTION(scope, void());
    auto name = nameOf(brand);
    bool learns = shouldLearn(object, name);

    if (is(CheckPrivateBrand)) {
        PrototypeChainSnapshot chain(learns ? object : nullptr);
        object->checkPrivateBrand(m_globalObject, brand);
        RETURN_IF_EXCEPTION(scope, void());
        if (learns)
            learnOwnLookup(chain, name, true, invalidOffset);
        return;
    }

    CellLocker locker { object };
    Structure* structure = WTF::opaque(object->structure());
    object->setPrivateBrand(m_globalObject, brand);
    RETURN_IF_EXCEPTION(scope, void());
    Structure* newStructure = object->structure();
    locker.unlockEarly();
    if (!learns)
        return;
    if (structure->isDictionary() || newStructure->isDictionary() || structure->mayBePrototype() || !structure->privateElementAdditionsAreCacheable() || !structureTellsWherePropertiesAre(structure)
        || Structure::setBrandTransitionFromExistingStructureConcurrently(structure, name.uid()) != newStructure)
        return cannotCache();
    addCase(AccessCase::createSetPrivateBrand(m_vm, m_codeBlock, name, structure, newStructure));
}

// The answer follows from the structures alone.
void AccessWithThreads::learnInstanceOf(JSCell* value, JSObject* prototype)
{
    if (!value->isObject())
        return addCase(InstanceOfAccessCase::create(m_vm, m_codeBlock, AccessCase::InstanceOfMiss, value->structure(), { }, prototype));

    Vector<Link, PrototypeChainSnapshot::maxDepth + 1> links;
    JSCell* object = value;
    do {
        if (object != value)
            tryFlattenForCaching(m_vm, object);
        Structure* structure = loadStructureIDWithoutLock(object).decode();
        if (links.size() == links.capacity() || structure->hasPolyProto() || structure->isDictionary() || structure->isProxy() || structure->isCompiledStructure()
            || !structure->prototypeQueriesAreCacheable() || structure->typeInfo().overridesGetPrototype())
            return addCase(AccessCase::create(m_vm, m_codeBlock, AccessCase::InstanceOfMegamorphic, nullptr));
        links.append({ object, structure, 0 });
        object = structure->storedPrototypeObject();
    } while (object && object != prototype);

    auto description = describe(links[0].structure, links.subspan(1), [&](JSObject* link, Structure* structure) {
        return ObjectPropertyCondition::hasPrototype(m_vm, m_codeBlock, link, structure->storedPrototypeObject());
    });
    if (description)
        addCase(InstanceOfAccessCase::create(m_vm, m_codeBlock, object ? AccessCase::InstanceOfHit : AccessCase::InstanceOfMiss, links[0].structure, description->conditions, prototype), WTF::move(description->chain));
}

bool AccessWithThreads::instanceOf(JSValue value, JSValue prototype)
{
    if (!prototype.isObject())
        cannotCache();
    else if (shouldLearn(value, { }))
        learnInstanceOf(value.asCell(), asObject(prototype));
    return JSObject::defaultHasInstance(m_globalObject, value, prototype);
}

} // namespace

#define DEFINE_OPERATION_WITH_THREADS(name, Result, parameters, ...) \
    JSC_DECLARE_JIT_OPERATION(name, Result, parameters); \
    JSC_DEFINE_JIT_OPERATION(name, Result, parameters) \
    { \
        assumeThreadsEnabledIs<true>(); \
        VM& vm = cache->m_globalObject->vm(); \
        CallFrame* callFrame = DECLARE_CALL_FRAME(vm); \
        JITOperationPrologueCallFrameTracer tracer(vm, callFrame); \
        auto scope = DECLARE_THROW_SCOPE(vm); \
        AccessWithThreads access(vm, callFrame, *cache); \
        constexpr auto decode = JSValue::decode; \
        __VA_ARGS__; \
    }

DEFINE_OPERATION_WITH_THREADS(operationGetByIdWithThreads, EncodedJSValue, (EncodedJSValue base, PropertyInlineCache* cache),
    OPERATION_RETURN(scope, JSValue::encode(access.get(decode(base), decode(base), cache->identifier()))))

DEFINE_OPERATION_WITH_THREADS(operationGetByIdWithThisWithThreads, EncodedJSValue, (EncodedJSValue base, EncodedJSValue receiver, PropertyInlineCache* cache),
    OPERATION_RETURN(scope, JSValue::encode(access.get(decode(base), decode(receiver), cache->identifier()))))

DEFINE_OPERATION_WITH_THREADS(operationGetOwnByIdWithThreads, EncodedJSValue, (EncodedJSValue base, PropertyInlineCache* cache),
    OPERATION_RETURN(scope, JSValue::encode(access.getOwn(decode(base), cache->identifier()))))

DEFINE_OPERATION_WITH_THREADS(operationGetPrivateNameWithThreads, EncodedJSValue, (EncodedJSValue base, EncodedJSValue key, PropertyInlineCache* cache),
    EnsureStillAliveScope ownerOfName(decode(key));
    OPERATION_RETURN(scope, JSValue::encode(access.getOwn(decode(base), CacheableIdentifier::createFromCell(decode(key).asCell())))))

DEFINE_OPERATION_WITH_THREADS(operationGetByValWithThreads, EncodedJSValue, (EncodedJSValue base, EncodedJSValue key, PropertyInlineCache* cache, ArrayProfile* profile),
    OPERATION_RETURN(scope, JSValue::encode(access.getByVal(decode(base), decode(base), decode(key), profile))))

DEFINE_OPERATION_WITH_THREADS(operationGetByValWithThisWithThreads, EncodedJSValue, (EncodedJSValue base, EncodedJSValue key, EncodedJSValue receiver, PropertyInlineCache* cache, ArrayProfile* profile),
    OPERATION_RETURN(scope, JSValue::encode(access.getByVal(decode(base), decode(receiver), decode(key), profile))))

DEFINE_OPERATION_WITH_THREADS(operationInByIdWithThreads, EncodedJSValue, (EncodedJSValue base, PropertyInlineCache* cache),
    OPERATION_RETURN(scope, JSValue::encode(jsBoolean(access.has(decode(base), cache->identifier())))))

DEFINE_OPERATION_WITH_THREADS(operationInByValWithThreads, EncodedJSValue, (EncodedJSValue base, EncodedJSValue key, PropertyInlineCache* cache, ArrayProfile* profile),
    OPERATION_RETURN(scope, JSValue::encode(jsBoolean(access.hasByVal(decode(base), decode(key), profile)))))

DEFINE_OPERATION_WITH_THREADS(operationHasPrivateWithThreads, EncodedJSValue, (EncodedJSValue base, EncodedJSValue key, PropertyInlineCache* cache),
    OPERATION_RETURN(scope, JSValue::encode(jsBoolean(access.hasPrivate(decode(base), decode(key))))))

DEFINE_OPERATION_WITH_THREADS(operationPutByIdWithThreads, void, (EncodedJSValue value, EncodedJSValue base, PropertyInlineCache* cache),
    access.put(decode(base), cache->identifier(), decode(value));
    OPERATION_RETURN(scope))

DEFINE_OPERATION_WITH_THREADS(operationPutByValWithThreads, void, (EncodedJSValue base, EncodedJSValue key, EncodedJSValue value, PropertyInlineCache* cache, ArrayProfile* profile),
    access.putByVal(decode(base), decode(key), decode(value), profile);
    OPERATION_RETURN(scope))

DEFINE_OPERATION_WITH_THREADS(operationDeleteByIdWithThreads, size_t, (EncodedJSValue base, PropertyInlineCache* cache),
    OPERATION_RETURN(scope, access.remove(decode(base), cache->identifier())))

DEFINE_OPERATION_WITH_THREADS(operationDeleteByValWithThreads, size_t, (EncodedJSValue base, EncodedJSValue key, PropertyInlineCache* cache),
    OPERATION_RETURN(scope, access.removeByVal(decode(base), decode(key))))

DEFINE_OPERATION_WITH_THREADS(operationPrivateBrandWithThreads, void, (EncodedJSValue base, EncodedJSValue brand, PropertyInlineCache* cache),
    access.accessBrand(decode(base), decode(brand));
    OPERATION_RETURN(scope))

DEFINE_OPERATION_WITH_THREADS(operationInstanceOfWithThreads, EncodedJSValue, (EncodedJSValue value, EncodedJSValue prototype, PropertyInlineCache* cache),
    OPERATION_RETURN(scope, JSValue::encode(jsBoolean(access.instanceOf(decode(value), decode(prototype))))))

#undef DEFINE_OPERATION_WITH_THREADS

CodePtr<CFunctionPtrTag> slowOperationWithThreads(AccessType type)
{
    switch (type) {
    case AccessType::GetById:
        return operationGetByIdWithThreads;
    case AccessType::GetByIdWithThis:
        return operationGetByIdWithThisWithThreads;
    case AccessType::GetByIdDirect:
    case AccessType::GetPrivateNameById:
        return operationGetOwnByIdWithThreads;
    case AccessType::GetPrivateName:
        return operationGetPrivateNameWithThreads;
    case AccessType::GetByVal:
        return operationGetByValWithThreads;
    case AccessType::GetByValWithThis:
        return operationGetByValWithThisWithThreads;
    case AccessType::InById:
        return operationInByIdWithThreads;
    case AccessType::InByVal:
        return operationInByValWithThreads;
    case AccessType::HasPrivateName:
    case AccessType::HasPrivateBrand:
        return operationHasPrivateWithThreads;
    case AccessType::PutByIdStrict:
    case AccessType::PutByIdSloppy:
    case AccessType::PutByIdDirectStrict:
    case AccessType::PutByIdDirectSloppy:
    case AccessType::DefinePrivateNameById:
    case AccessType::SetPrivateNameById:
        return operationPutByIdWithThreads;
    case AccessType::PutByValStrict:
    case AccessType::PutByValSloppy:
    case AccessType::PutByValDirectStrict:
    case AccessType::PutByValDirectSloppy:
    case AccessType::DefinePrivateNameByVal:
    case AccessType::SetPrivateNameByVal:
        return operationPutByValWithThreads;
    case AccessType::DeleteByIdStrict:
    case AccessType::DeleteByIdSloppy:
        return operationDeleteByIdWithThreads;
    case AccessType::DeleteByValStrict:
    case AccessType::DeleteByValSloppy:
        return operationDeleteByValWithThreads;
    case AccessType::CheckPrivateBrand:
    case AccessType::SetPrivateBrand:
        return operationPrivateBrandWithThreads;
    case AccessType::InstanceOf:
        return operationInstanceOfWithThreads;
    }
    RELEASE_ASSERT_NOT_REACHED();
}

} // namespace JSC

IGNORE_WARNINGS_END

#endif
