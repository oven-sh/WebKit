/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTSchemaRuntimeOperations.h"

#if ENABLE(AOT)

#include "AOTAllocationCounts.h"
#include "AOTGlobalBindings.h"
#include "AOTHeapCacheRegistry.h"
#include "AOTInstance.h"
#include "AOTOperationScope.h"
#include "AOTProgramIdentifiers.h"
#include "AOTPropertyCaches.h"
#include "AOTSharedTables.h"
#include "AOTState.h"
#include "ExceptionHelpers.h"
#include "JSCInlines.h"
#include "JSGlobalLexicalEnvironment.h"
#include "JSGlobalProxy.h"
#include "SymbolTableInlines.h"
#include <bit>
#include <wtf/TZoneMallocInlines.h>

namespace JSC { namespace AOT {

static WriteBarrier<Unknown>& globalVariableAt(JSSegmentedVariableObject* scope, const SymbolTableEntry::Fast& entry)
{
    SharedCellLocker locker { scope };
    return scope->variableAt(entry.scopeOffset());
}

static bool canCachePropertiesOf(JSGlobalObject* globalObject)
{
    TypeInfo typeInfo = globalObject->structure()->typeInfo();
    return !typeInfo.prohibitsPropertyCaching() && !typeInfo.getOwnPropertySlotIsImpure() && !typeInfo.getOwnPropertySlotIsImpureForPropertyAbsence();
}

static bool isFixed(const PropertySlot& slot, const Identifier& identifier)
{
    constexpr unsigned fixed = PropertyAttribute::ReadOnly | PropertyAttribute::DontDelete;
    return (slot.attributes() & fixed) == fixed || identifier.isPrivateName();
}

static bool isConstantVariable(const SymbolTableEntry::Fast& entry, const Identifier& identifier)
{
    return !entry.isNull() && (entry.isReadOnly() || identifier.isPrivateName());
}

static ChainWalk walkAboveGlobalObject(JSGlobalObject* globalObject, UniquedStringImpl* uid, ChainWalkMode mode = ChainWalkMode::MayAllocate)
{
    return walkChain({ globalObject, globalObject->structure(), globalObject, mode }, uid);
}

static bool hasProxyInPrototypeChain(JSGlobalObject* globalObject)
{
    JSObject* objectPrototype = globalObject->objectPrototype();
    for (JSValue prototype = globalObject->getPrototypeDirect(); prototype.isObject() && prototype != objectPrototype; prototype = asObject(prototype)->getPrototypeDirect()) {
        if (asObject(prototype)->type() == ProxyObjectType)
            return true;
    }
    return false;
}

static ALWAYS_INLINE void putGlobalName(JSGlobalObject* globalObject, const Identifier& identifier, JSValue value, PutPropertySlot& slot)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    JSGlobalLexicalEnvironment* lexical = globalObject->globalLexicalEnvironment();
    if (SymbolTableEntry::Fast entry = lexical->symbolTable()->get(identifier.impl()); !entry.isNull()) {
        if (!globalVariableAt(lexical, entry).get()) {
            throwException(globalObject, scope, createTDZError(globalObject, identifier));
            return;
        }
        PutPropertySlot lexicalSlot(lexical, true);
        scope.release();
        JSGlobalLexicalEnvironment::put(lexical, globalObject, identifier, value, lexicalSlot);
        return;
    }
    if (slot.isStrictMode()) {
        bool exists = globalObject->hasProperty(globalObject, identifier);
        RETURN_IF_EXCEPTION(scope, void());
        if (!exists) {
            throwException(globalObject, scope, createUndefinedVariableError(globalObject, identifier));
            return;
        }
    }

    scope.release();
    globalObject->methodTable()->put(globalObject, globalObject, identifier, value, slot);
}

static PropertyAnswer answerInStorage(PropertyAnswerKind kind, SlotAccess access, JSObject* holder, PropertyOffset offset)
{
    return { .kind = kind, .access = access, .offset = offset, .holder = holder };
}

static PropertyAnswer classifyAbsentRead(JSGlobalObject* globalObject, UniquedStringImpl* uid)
{
    if (!canCachePropertiesOf(globalObject))
        return PropertyAnswer::uncacheable(SlotAccess::Read);
    ChainWalk walk = walkAboveGlobalObject(globalObject, uid);
    if (walk.result != ChainWalkResult::Absent)
        return PropertyAnswer::uncacheableAfter(SlotAccess::Read, WTF::move(walk));
    return { .kind = PropertyAnswerKind::Absent, .changeableObjects = WTF::move(walk.changeableObjects) };
}

static PropertyAnswer classifyInheritedRead(JSGlobalObject* globalObject, UniquedStringImpl* uid, const PropertySlot& slot)
{
    ChainWalk walk = walkAboveGlobalObject(globalObject, uid);
    bool isValue = slot.isCacheableValue() && !(walk.attributes & PropertyAttribute::AccessorOrCustomAccessorOrValue);
    bool isGetter = slot.isCacheableGetter() && walk.attributes & PropertyAttribute::Accessor;
    if (walk.result != ChainWalkResult::Found || walk.holder != slot.slotBase() || (!isValue && !isGetter))
        return PropertyAnswer::uncacheableAfter(SlotAccess::Read, WTF::move(walk));
    return PropertyAnswer::above(isValue ? PropertyAnswerKind::Value : PropertyAnswerKind::Accessor, SlotAccess::Read, WTF::move(walk));
}

PropertyAnswer classifyGlobalProxyRead(const ReadQuery& query)
{
    JSGlobalObject* globalObject = query.globalObject;
    if (threadsEnabled()) [[unlikely]] {
        willRelyOnChainObjectSlow(globalObject->vm(), globalObject);
        globalObject->didBecomePrototype(globalObject->vm());
    }
    SharedCellLocker threadLocker { globalObject };
    auto classify = [&] {
        if (!canCachePropertiesOf(globalObject) || query.slot.isTaintedByOpaqueObject())
            return PropertyAnswer::uncacheable(SlotAccess::Read);
        unsigned attributes = 0;
        PropertyOffset offset = globalObject->structure()->get(globalObject->vm(), query.uid, attributes);
        if (isValidOffset(offset))
            return attributes & PropertyAttribute::AccessorOrCustomAccessorOrValue ? PropertyAnswer::uncacheable(SlotAccess::Read) : answerInStorage(PropertyAnswerKind::Value, SlotAccess::Read, globalObject, offset);
        if (threadsEnabled() && globalObject->symbolTable()->contains(query.uid)) [[unlikely]]
            return PropertyAnswer::uncacheable(SlotAccess::Read);
        if (query.slot.isUnset())
            return classifyAbsentRead(globalObject, query.uid);
        if (query.slot.slotBase() == globalObject || query.slot.isAccessor())
            return PropertyAnswer::uncacheable(SlotAccess::Read);
        return classifyInheritedRead(globalObject, query.uid, query.slot);
    };
    PropertyAnswer answer = classify();
    answer.changeableObjects.append(globalObject);
    return answer;
}

ChainWalk walkChainThroughGlobalProxy(JSGlobalObject* globalObject, const Slot& slot, UniquedStringImpl* uid)
{
    ChainWalk walk;
    if (slot.structureID.decode()->realm() != globalObject)
        return walk;
    if (slot.kind == Slot::Kind::Value && slot.holder == globalObject)
        walk.result = ChainWalkResult::Found;
    else
        walk = walkAboveGlobalObject(globalObject, uid, ChainWalkMode::AllocatesNothing);
    walk.changeableObjects.append(globalObject);
    return walk;
}

static bool findGlobalName(JSGlobalObject* globalObject, PropertyName name, PropertySlot& slot)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    bool isOwn = globalObject->methodTable()->getOwnPropertySlot(globalObject, globalObject, name, slot);
    RETURN_IF_EXCEPTION(scope, false);
    if (isOwn)
        return true;
    if (hasProxyInPrototypeChain(globalObject)) [[unlikely]] {
        globalObject->hasProperty(globalObject, name);
        RETURN_IF_EXCEPTION(scope, false);
        bool exists = globalObject->hasProperty(globalObject, name);
        RETURN_IF_EXCEPTION(scope, false);
        if (!exists)
            return false;
        RELEASE_AND_RETURN(scope, globalObject->getPropertySlot(globalObject, name, slot));
    }
    JSValue prototype = globalObject->getPrototypeDirect();
    if (!prototype.isObject())
        return false;
    RELEASE_AND_RETURN(scope, asObject(prototype)->getPropertySlot(globalObject, name, slot));
}

static JSValue getFreeName(Instance* instance, uint32_t key, bool isForTypeOf)
{
    JSGlobalObject* globalObject = instance->globalObject;
    VM& vm = *instance->vm;
    auto scope = DECLARE_THROW_SCOPE(vm);
    const Identifier& identifier = identifierAt(instance, key);

    JSGlobalLexicalEnvironment* lexical = globalObject->globalLexicalEnvironment();
    if (SymbolTableEntry::Fast entry = lexical->symbolTable()->get(identifier.impl()); !entry.isNull()) {
        JSValue value = globalVariableAt(lexical, entry).get();
        if (!value)
            throwException(globalObject, scope, createTDZError(globalObject, identifier));
        return value;
    }

    PropertySlot slot(globalObject, PropertySlot::InternalMethodType::Get);
    bool found = findGlobalName(globalObject, identifier, slot);
    RETURN_IF_EXCEPTION(scope, { });
    if (!found) {
        if (!isForTypeOf) {
            throwException(globalObject, scope, createUndefinedVariableError(globalObject, identifier));
            return { };
        }
        return jsUndefined();
    }

    RELEASE_AND_RETURN(scope, slot.getValue(globalObject, identifier));
}

JSC_DEFINE_JIT_OPERATION(operationAOTGetFreeName, EncodedJSValue, (Instance* instance, uint32_t key, SiteCache))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTGetFreeName);
    OPERATION_RETURN(scope, JSValue::encode(getFreeName(instance, key, false)));
}

JSC_DEFINE_JIT_OPERATION(operationAOTGetFreeNameForTypeOf, EncodedJSValue, (Instance* instance, uint32_t key, SiteCache))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTGetFreeNameForTypeOf);
    OPERATION_RETURN(scope, JSValue::encode(getFreeName(instance, key, true)));
}

static ALWAYS_INLINE void setFreeName(Instance* instance, uint32_t key, JSValue value, bool isStrict)
{
    JSGlobalObject* globalObject = instance->globalObject;
    PutPropertySlot slot(globalObject, isStrict, isStrict ? PutPropertySlot::UnknownContext : PutPropertySlot::SloppyGlobalName);
    putGlobalName(globalObject, identifierAt(instance, key), value, slot);
}

JSC_DEFINE_JIT_OPERATION(operationAOTSetFreeName, void, (Instance* instance, uint32_t key, SiteCache, EncodedJSValue value))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTSetFreeName);
    setFreeName(instance, key, JSValue::decode(value), true);
    OPERATION_RETURN(scope);
}

JSC_DEFINE_JIT_OPERATION(operationAOTSetFreeNameSloppy, void, (Instance* instance, uint32_t key, SiteCache, EncodedJSValue value))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTSetFreeNameSloppy);
    setFreeName(instance, key, JSValue::decode(value), false);
    OPERATION_RETURN(scope);
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTStoreFirstObject, void, (Instance*, uint64_t place, EncodedJSValue object))
{
    auto* word = std::bit_cast<EncodedJSValue*>(place);
    EncodedJSValue found = WTF::atomicLoad(word);
    if (JSValue held = JSValue::decode(found); !held || !held.isCell())
        WTF::atomicCompareExchangeStrong(word, found, object);
}

JSC_DEFINE_JIT_OPERATION(operationAOTCheckEvaluation, void, (Instance* instance))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTCheckEvaluation);
    if (instance->state->home.disallowsEvaluation) [[unlikely]]
        throwException(globalObject, scope, createEvalError(globalObject, globalObject->evalDisabledErrorMessage().impl()));
    OPERATION_RETURN(scope);
}

JSC_DEFINE_JIT_OPERATION(operationAOTDeclareGlobal, void, (Instance* instance, uint32_t key, uint32_t step, uint32_t isFunction))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTDeclareGlobal);
    const Identifier& name = identifierAt(instance, key);
    CellLocker locker { globalObject };
    auto checkProperty = [&] {
        if (!isFunction && globalObject->isStructureExtensible())
            return;
        bool canDeclare = isFunction ? globalObject->canDeclareGlobalFunction(name) : globalObject->canDeclareGlobalVar(name);
        RETURN_IF_EXCEPTION(scope, void());
        if (!canDeclare)
            throwException(globalObject, scope, isFunction ? createErrorForInvalidGlobalFunctionDeclaration(globalObject, name) : createErrorForInvalidGlobalVarDeclaration(globalObject, name));
    };
    switch (static_cast<Typed::GlobalDeclarationStep>(step)) {
    case Typed::GlobalDeclarationStep::FindDuplicate: {
        JSValue holder = JSScope::resolveScopeForHoistingFuncDeclInEval(globalObject, globalObject->globalScope(), name);
        OPERATION_RETURN_IF_EXCEPTION(scope);
        if (holder.isUndefined())
            throwSyntaxError(globalObject, scope, makeString("Can't create duplicate variable in eval: '"_s, StringView(name.impl()), '\'').impl());
        break;
    }
    case Typed::GlobalDeclarationStep::CheckProperty:
        checkProperty();
        break;
    case Typed::GlobalDeclarationStep::Create:
        // The lock is not held from one step to the next.
        if (threadsEnabled()) [[unlikely]] {
            checkProperty();
            OPERATION_RETURN_IF_EXCEPTION(scope);
        }
        if (isFunction)
            globalObject->createGlobalFunctionBinding<BindingCreationContext::Eval>(name);
        else
            globalObject->createGlobalVarBinding<BindingCreationContext::Eval>(name);
        break;
    }
    OPERATION_RETURN(scope);
}

JSC_DEFINE_JIT_OPERATION(operationAOTDeleteFreeName, size_t, (Instance* instance, uint32_t key))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTDeleteFreeName);
    const Identifier& identifier = identifierAt(instance, key);
    if (globalObject->globalLexicalEnvironment()->symbolTable()->contains(identifier.impl()))
        OPERATION_RETURN(scope, false);
    OPERATION_RETURN(scope, JSCell::deleteProperty(globalObject, globalObject, identifier));
}

namespace {

struct BindingAccess {
    UniquedStringImpl* uid() const { return name.impl(); }

    VM& vm;
    JSGlobalObject* globalObject;
    GlobalBindings& bindings;
    uint32_t number;
    Identifier name;
};

} // anonymous namespace

static ALWAYS_INLINE BindingAccess bindingAccess(Instance* instance, uint32_t number)
{
    GlobalBindings& bindings = *instance->state->globalBindings;
    return { *instance->vm, instance->globalObject, bindings, number, bindings.nameOf(number) };
}

static bool structureSaysWherePropertiesAre(const BindingAccess& access)
{
    Structure* structure = access.globalObject->structure();
    if (structure->propertyAccessesAreCacheable())
        return true;
    if (structure->isUncacheableDictionary() && !structure->hasBeenFlattenedBefore())
        access.globalObject->flattenDictionaryObject(access.vm);
    return false;
}

static int64_t locationOfVariable(JSSegmentedVariableObject* scope, const SymbolTableEntry::Fast& entry)
{
    return std::bit_cast<int64_t>(globalVariableAt(scope, entry).slot());
}

static int64_t locationOfProperty(JSGlobalObject* globalObject, PropertyOffset offset)
{
    if (isInlineOffset(offset))
        return std::bit_cast<int64_t>(globalObject->locationForOffset(offset));
    return offsetInButterfly(offset) * static_cast<int64_t>(sizeof(EncodedJSValue));
}

static EncodedJSValue* filedLocationOrNull(Instance* instance, uint32_t number, bool seesScriptBindings)
{
    const GlobalBinding& record = instance->state->globalBindings->at(number);
    JSGlobalObject* globalObject = instance->globalObject;
    if (record.structureID != globalObject->structureID().bits() || (seesScriptBindings && record.lexicalBindingEpoch != globalObject->globalLexicalBindingEpoch()))
        return nullptr;
    subscriptionFence();
    int64_t location = record.location;
    subscriptionFence();
    int64_t base = location < 0 ? std::bit_cast<int64_t>(globalObject->butterfly()) : 0;
    return std::bit_cast<EncodedJSValue*>(base + location);
}

static bool tryStoreAtFiledLocation(Instance* instance, uint32_t number, bool seesScriptBindings, JSValue value)
{
    EncodedJSValue* location = filedLocationOrNull(instance, number, seesScriptBindings);
    if (!location)
        return false;
    *location = JSValue::encode(value);
    instance->vm->writeBarrier(instance->globalObject, value);
    return true;
}

static bool isHiddenByScriptBinding(const BindingAccess& access)
{
    return access.bindings.seesScriptBindings(access.number) && access.globalObject->globalLexicalEnvironment()->symbolTable()->contains(access.uid());
}

// The slot was filled before the global object was locked.
static bool isStillAsRead(const BindingAccess& access, const PropertySlot& slot, JSValue value)
{
    if (isHiddenByScriptBinding(access))
        return false;
    if (!slot.isCacheableValue())
        return true;
    unsigned attributes = 0;
    PropertyOffset offset = access.globalObject->getDirectOffset(access.vm, access.name, attributes);
    return offset == slot.cachedOffset() && attributes == slot.attributes() && access.globalObject->getDirect(offset) == value;
}

static bool tryFileRead(const BindingAccess& access, const PropertySlot& slot, JSValue value)
{
    JSGlobalObject* globalObject = access.globalObject;
    if (!canCachePropertiesOf(globalObject) || slot.isTaintedByOpaqueObject() || slot.slotBase() != globalObject || !value || !slot.isValue())
        return false;
    if (threadsEnabled() && slot.isCacheableValue() && !globalObject->structure()->propertyAccessesAreCacheable() && globalObject->structure()->hasBeenFlattenedBefore() && !isFixed(slot, access.name) && !globalObject->structure()->isImmutablePropertyForReader(access.uid())) [[unlikely]]
        return false;
    CellLocker threadLocker { globalObject };
    TablesLocker tablesLocker { access.vm };
    if (threadsEnabled() && !isStillAsRead(access, slot, value)) [[unlikely]]
        return false;
    int64_t location;
    const bool filesConstants = !access.bindings.filesLocationAlone(access.number);
    if (slot.isCacheableValue()) {
        if (filesConstants && (isFixed(slot, access.name) || globalObject->structure()->isImmutablePropertyForReader(access.uid())))
            return access.bindings.fileConstant(access.vm, access.number, nullptr, value);
        if (filesConstants && access.bindings.fileConstant(access.vm, access.number, globalObject, value))
            return true;
        if (!structureSaysWherePropertiesAre(access))
            return false;
        location = locationOfProperty(globalObject, slot.cachedOffset());
    } else {
        SymbolTableEntry::Fast entry = globalObject->symbolTable()->get(access.uid());
        if (entry.isNull())
            return false;
        // Another thread may have stored into it since, and then made it read-only.
        if (threadsEnabled()) [[unlikely]]
            value = globalVariableAt(globalObject, entry).get();
        if (filesConstants && isConstantVariable(entry, access.name))
            return access.bindings.fileConstant(access.vm, access.number, nullptr, value);
        location = locationOfVariable(globalObject, entry);
    }
    access.bindings.fileLocation(access.number, globalObject->structure(), location);
    return true;
}

static bool tryFileAbsence(const BindingAccess& access)
{
    CellLocker threadLocker { access.globalObject };
    TablesLocker tablesLocker { access.vm };
    if (threadsEnabled() && (isValidOffset(access.globalObject->getDirectOffset(access.vm, access.name)) || access.globalObject->symbolTable()->contains(access.uid()) || isHiddenByScriptBinding(access))) [[unlikely]]
        return false;
    if (!canCachePropertiesOf(access.globalObject))
        return false;
    ChainWalk walk = walkAboveGlobalObject(access.globalObject, access.uid());
    if (walk.result != ChainWalkResult::Absent)
        return false;
    access.bindings.fileAbsence(access.vm, access.number, walk.changeableObjects.span());
    return true;
}

static bool forwardsToGlobalObject(JSGlobalObject* globalObject)
{
    JSObject* globalThis = globalObject->globalThis();
    return globalThis == globalObject || (globalThis->classInfo() == JSGlobalProxy::info() && uncheckedDowncast<JSGlobalProxy>(globalThis)->target() == globalObject);
}

static ALWAYS_INLINE JSValue getGlobalBinding(Instance* instance, uint32_t number, bool seesScriptBindings)
{
    if (EncodedJSValue* location = filedLocationOrNull(instance, number, seesScriptBindings)) {
        if (JSValue value = JSValue::decode(*location))
            return value;
    }
    BindingAccess access = bindingAccess(instance, number);
    ASSERT(access.bindings.seesScriptBindings(number) == seesScriptBindings);
    VM& vm = access.vm;
    JSGlobalObject* globalObject = access.globalObject;
    const Identifier& identifier = access.name;
    auto scope = DECLARE_THROW_SCOPE(vm);

    JSObject* receiver = globalObject;
    if (seesScriptBindings) {
        JSGlobalLexicalEnvironment* lexical = globalObject->globalLexicalEnvironment();
        if (SymbolTableEntry::Fast entry = lexical->symbolTable()->get(access.uid()); !entry.isNull()) {
            JSValue value = globalVariableAt(lexical, entry).get();
            if (!value)
                throwException(globalObject, scope, createTDZError(globalObject, identifier));
            else if (entry.isReadOnly() && vm.globalConstRedeclarationShouldThrow() && !vm.allowRedeclaringSymbols() && !access.bindings.filesLocationAlone(number))
                access.bindings.fileConstant(vm, number, nullptr, value);
            else
                access.bindings.fileLocation(number, globalObject->structure(), locationOfVariable(lexical, entry));
            return value;
        }
    } else {
        receiver = globalObject->globalThis();
        if (!forwardsToGlobalObject(globalObject)) [[unlikely]]
            RELEASE_AND_RETURN(scope, JSValue(receiver).get(globalObject, identifier));
    }

    PropertySlot slot(receiver, PropertySlot::InternalMethodType::Get);
    bool found = seesScriptBindings ? findGlobalName(globalObject, identifier, slot) : globalObject->getPropertySlot(globalObject, identifier, slot);
    RETURN_IF_EXCEPTION(scope, { });
    if (!found) {
        if (access.bindings.answersUndefinedWhereAbsent(number)) {
            tryFileAbsence(access);
            return jsUndefined();
        }
        throwException(globalObject, scope, createUndefinedVariableError(globalObject, identifier));
        return { };
    }

    if (slot.isAccessor())
        RELEASE_AND_RETURN(scope, slot.getValue(globalObject, identifier));
    JSValue value = slot.getValue(globalObject, identifier);
    RETURN_IF_EXCEPTION(scope, { });
    tryFileRead(access, slot, value);
    return value;
}

JSC_DEFINE_JIT_OPERATION(operationAOTGetGlobalBinding, EncodedJSValue, (Instance* instance, uint32_t binding))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTGetGlobalBinding);
    OPERATION_RETURN(scope, JSValue::encode(getGlobalBinding(instance, binding, true)));
}

JSC_DEFINE_JIT_OPERATION(operationAOTGetGlobalObjectBinding, EncodedJSValue, (Instance* instance, uint32_t binding))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTGetGlobalObjectBinding);
    OPERATION_RETURN(scope, JSValue::encode(getGlobalBinding(instance, binding, false)));
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTFileGlobalProperty, uint64_t, (Instance* instance, uint32_t binding))
{
    LeafOperationScope leaf(*instance->vm);
    BindingAccess access = bindingAccess(instance, binding);
    JSGlobalObject* globalObject = access.globalObject;
    Structure* structure = globalObject->structure();
    if (!forwardsToGlobalObject(globalObject) || !canCachePropertiesOf(globalObject) || !structure->propertyAccessesAreCacheable())
        return 0;
    unsigned attributes = 0;
    PropertyOffset offset = structure->getConcurrently(access.uid(), attributes);
    if (!isValidOffset(offset) || attributes & (PropertyAttribute::Accessor | PropertyAttribute::CustomAccessorOrValue) || !globalObject->getDirect(offset))
        return 0;
    if (!access.bindings.filesLocationAlone(binding) && access.bindings.fileConstant(access.vm, binding, globalObject, globalObject->getDirect(offset)))
        return std::bit_cast<uint64_t>(&access.bindings.at(binding).constant);
    int64_t location = locationOfProperty(globalObject, offset);
    access.bindings.fileLocation(binding, globalObject->structure(), location);
    return std::bit_cast<uint64_t>(location);
}

static bool tryReplaceAndFileLocation(const BindingAccess& access, JSValue value)
{
    VM& vm = access.vm;
    JSGlobalObject* globalObject = access.globalObject;
    if (globalObject->methodTable()->put != JSGlobalObject::info()->methodTable.put || !canCachePropertiesOf(globalObject))
        return false;
    unsigned attributes = 0;
    if (!isValidOffset(globalObject->structure()->get(vm, access.uid(), attributes)) || attributes & PropertyAttribute::ReadOnlyOrAccessorOrCustomAccessorOrValue)
        return false;
    if (globalObject->structure()->isImmutableProperty(access.uid()) || isWriteJudgedByWriter(globalObject->structure(), access.uid()) || !structureSaysWherePropertiesAre(access))
        return false;
    Structure* structure = globalObject->structure();
    PropertyOffset offset = structure->get(vm, access.uid());
    structure->didCachePropertyReplacement(vm, offset);
    access.bindings.didFileStore(access.number);
    access.bindings.fileLocation(access.number, structure, locationOfProperty(globalObject, offset));
    globalObject->putDirectOffset(vm, offset, value);
    return true;
}

static ALWAYS_INLINE void setGlobalBinding(Instance* instance, uint32_t number, JSValue value, bool isStrict)
{
    CellLocker threadLocker { instance->globalObject };
    if (tryStoreAtFiledLocation(instance, number, true, value))
        return;
    BindingAccess access = bindingAccess(instance, number);
    ASSERT(access.bindings.seesScriptBindings(number));
    if (!access.globalObject->globalLexicalEnvironment()->symbolTable()->contains(access.uid()) && tryReplaceAndFileLocation(access, value))
        return;
    PutPropertySlot slot(access.globalObject, isStrict, isStrict ? PutPropertySlot::UnknownContext : PutPropertySlot::SloppyGlobalName);
    putGlobalName(access.globalObject, access.name, value, slot);
}

static ALWAYS_INLINE void setGlobalObjectBinding(Instance* instance, uint32_t number, JSValue value, bool isStrict)
{
    CellLocker threadLocker { instance->globalObject };
    if (tryStoreAtFiledLocation(instance, number, false, value))
        return;
    BindingAccess access = bindingAccess(instance, number);
    ASSERT(!access.bindings.seesScriptBindings(number));
    JSGlobalObject* globalObject = access.globalObject;
    if (forwardsToGlobalObject(globalObject) && tryReplaceAndFileLocation(access, value))
        return;
    JSObject* receiver = globalObject->globalThis();
    PutPropertySlot slot(receiver, isStrict);
    receiver->methodTable()->put(receiver, globalObject, access.name, value, slot);
}

JSC_DEFINE_JIT_OPERATION(operationAOTSetGlobalBinding, void, (Instance* instance, uint32_t binding, EncodedJSValue value))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTSetGlobalBinding);
    setGlobalBinding(instance, binding, JSValue::decode(value), true);
    OPERATION_RETURN(scope);
}

JSC_DEFINE_JIT_OPERATION(operationAOTSetGlobalBindingSloppy, void, (Instance* instance, uint32_t binding, EncodedJSValue value))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTSetGlobalBindingSloppy);
    setGlobalBinding(instance, binding, JSValue::decode(value), false);
    OPERATION_RETURN(scope);
}

JSC_DEFINE_JIT_OPERATION(operationAOTSetGlobalObjectBinding, void, (Instance* instance, uint32_t binding, EncodedJSValue value))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTSetGlobalObjectBinding);
    setGlobalObjectBinding(instance, binding, JSValue::decode(value), true);
    OPERATION_RETURN(scope);
}

JSC_DEFINE_JIT_OPERATION(operationAOTSetGlobalObjectBindingSloppy, void, (Instance* instance, uint32_t binding, EncodedJSValue value))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTSetGlobalObjectBindingSloppy);
    setGlobalObjectBinding(instance, binding, JSValue::decode(value), false);
    OPERATION_RETURN(scope);
}

WTF_MAKE_TZONE_ALLOCATED_IMPL(GlobalBindings);

GlobalBindings::GlobalBindings(State& state)
    : m_state(state)
    , m_records(unsafeMakeSpan(state.instance.runtime.bindings.globalBindings, state.tables.globalBindings().size()))
    , m_names(state.tables.globalBindings())
    , m_chainDependentOwner(ChainDependents::ofAllThreads(state).addOwner(*this))
{
    RELEASE_ASSERT(m_records.data() == state.instance.tableAt<GlobalBinding>(InstanceLayout::offsetOfGlobalBindings(state.tables.instanceSizes)));
    RELEASE_ASSERT(m_records.size() == state.tables.instanceSizes.numberOfGlobalBindings);
    state.caches->add(CacheKind::WeakByKey, "GlobalBindings"_s, *this);
}

Identifier GlobalBindings::nameOf(uint32_t number) const
{
    RELEASE_ASSERT(number < m_names.size());
    return identifiersOf(m_state.instance).identifier(identifierNumberOf(number));
}

bool GlobalBindings::fileConstant(VM& vm, uint32_t number, JSObject* holderToWatch, JSValue value)
{
    TablesLocker tablesLocker { m_state };
    EngineLocker watchpointsLocker { EngineLock::Watchpoints };
    RELEASE_ASSERT(value);
    RELEASE_ASSERT_WITH_MESSAGE(!m_isStoredThrough.get(number), "A store through a global binding has a record of its own.");
    if (!holderToWatch)
        m_watches.remove(number);
    else {
        if (m_names[number] & isStoredByNameFlag || m_identifiersStoredThrough.contains(identifierNumberOf(number)) || !holderToWatch->structure()->propertyAccessesAreCacheable())
            return false;
        auto isValue = [&](JSValue held) { return held == value; };
        auto watch = PropertyValueWatchpoint::tryWatch(vm, holderToWatch, nameOf(number).impl(), isValue, [](PropertyValueWatchpoint& fired) {
            auto& bindings = fired.owner<GlobalBindings>();
            bindings.at(fired.number()).constant = 0;
            bindings.m_writtenSinceCollection.recordAll();
        }, this, number);
        if (!watch)
            return false;
        m_watches.set(number, WTF::move(watch));
    }
    setConstant(number, value, false);
    return true;
}

void GlobalBindings::setConstant(uint32_t number, JSValue value, bool isAbsence)
{
    m_isFiledAsAbsent.set(number, isAbsence);
    publicationFence();
    at(number).constant = JSValue::encode(value);
    if (!m_isListedAsConstant.set(number))
        m_filedConstants.append(number);
}

void GlobalBindings::fileAbsence(VM& vm, uint32_t number, std::span<JSObject* const> objectsAboveGlobalObject)
{
    RELEASE_ASSERT(answersUndefinedWhereAbsent(number));
    ChainObjects objects;
    objects.append(m_state.instance.globalObject);
    objects.append(objectsAboveGlobalObject);
    for (JSObject* object : objects) {
        if (object->mayBePrototype()) [[likely]]
            continue;
        DeferGCForAWhile deferGC(vm);
        object->didBecomePrototype(vm);
    }
    ChainDependents::ofAllThreads(m_state).add(objects.span(), { nameOf(number).impl(), number, m_chainDependentOwner });
    m_watches.remove(number);
    setConstant(number, jsUndefined(), true);
    if (filesLocationAlone(number))
        fileLocation(number, m_state.instance.globalObject->structure(), std::bit_cast<int64_t>(&at(number).constant));
}

void GlobalBindings::dropChainDependent(VM&, uint32_t number, UniquedStringImpl*)
{
    if (m_isFiledAsAbsent.clear(number))
        at(number).constant = 0;
}

void GlobalBindings::fileLocation(uint32_t number, Structure* structure, int64_t location)
{
    TablesLocker tablesLocker { m_state };
    RELEASE_ASSERT(location);
    GlobalBinding& record = at(number);
    if (!record.structureID)
        m_filedLocations.append(number);
    publicationFence();
    record.location = location;
    publicationFence();
    record.structureID = structure->id().bits();
    record.lexicalBindingEpoch = m_state.instance.globalObject->globalLexicalBindingEpoch();
    m_writtenSinceCollection.recordAll();
}

void GlobalBindings::didFileStore(uint32_t number)
{
    TablesLocker tablesLocker { m_state };
    RELEASE_ASSERT(!at(number).constant);
    m_isStoredThrough.set(number);
    m_identifiersStoredThrough.add(identifierNumberOf(number));
}

void GlobalBindings::dropConstants()
{
    TablesLocker tablesLocker { m_state };
    for (uint32_t number : m_filedConstants) {
        at(number).constant = 0;
        m_isListedAsConstant.quickClear(number);
        m_isFiledAsAbsent.clear(number);
    }
    m_filedConstants.shrink(0);
}

static void forgetLocation(GlobalBinding& record)
{
    record.structureID = 0;
    record.lexicalBindingEpoch = 0;
    // Another thread may be between its test of the structure and its use of the location.
    if (!threadsEnabled())
        record.location = 0;
}

void GlobalBindings::dropLocations()
{
    TablesLocker tablesLocker { m_state };
    for (uint32_t number : m_filedLocations)
        forgetLocation(at(number));
    m_filedLocations.shrink(0);
}

size_t GlobalBindings::removeDeadEntries(VM& vm, CollectionScope scope)
{
    size_t numberOfRemovedEntries = 0;
    m_writtenSinceCollection.forEachRegionToSweep(scope, [&](size_t, size_t) {
        numberOfRemovedEntries += m_filedLocations.removeAllMatching([&](uint32_t number) {
            GlobalBinding& record = at(number);
            if (vm.heap.isMarked(std::bit_cast<StructureID>(record.structureID).decode()))
                return false;
            forgetLocation(record);
            return true;
        });
        m_watches.removeIf([&](auto& entry) {
            numberOfRemovedEntries += entry.value->hasFired();
            return entry.value->hasFired();
        });
    });
    return numberOfRemovedEntries;
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
