/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadRestriction.h"

#include "AOTClassPrototype.h"
#include "AOTObject.h"
#include "DateInstance.h"
#include "ErrorInstance.h"
#include "JSArrayBuffer.h"
#include "JSCInlines.h"
#include "JSDataView.h"
#include "JSMap.h"
#include "JSPromise.h"
#include "JSSet.h"
#include "JSThread.h"
#include "JSWeakMap.h"
#include "JSWeakSet.h"
#include "ObjectConstructor.h"
#include "ProxyObject.h"
#include "RegExpObject.h"
#include "StableSlots.h"
#include "ThreadScheduler.h"
#include "VMGroup.h"
#include <wtf/NeverDestroyed.h>

namespace JSC {

namespace ThreadRestriction {

static constexpr unsigned structureFlags = OverridesGetOwnPropertySlot | InterceptsGetOwnPropertySlotByIndexEvenWhenLengthIsNotZero | ProhibitsPropertyCaching
    | OverridesPut | OverridesGetPrototype | OverridesGetOwnPropertyNames | OverridesGetOwnSpecialPropertyNames | OverridesIsExtensible;

// The property that has the ID of the thread.
static PropertyName ownerName()
{
    static constinit SymbolImpl::StaticSymbolImpl symbol { "owningThread", SymbolImpl::s_flagIsPrivate };
    return PropertyName(&static_cast<SymbolImpl&>(symbol));
}

// A Thread that runs the callbacks of one that has ended acts as that one.
static uint64_t ownerOfNewRestrictions(VM& vm)
{
    return (vm.isThreadVM() ? vm.group()->scheduler().client().inheritedOwner(vm) : 0) ?: JSThread::currentID(vm);
}

static bool isOnOwningThread(VM& vm, JSCell* cell)
{
    SharedCellLocker locker { cell };
    double owner = asObject(cell)->getDirect(vm, ownerName()).asNumber();
    return owner == JSThread::currentID(vm) || owner == ownerOfNewRestrictions(vm);
}

static void throwAccessError(JSGlobalObject* globalObject, ThrowScope& scope)
{
    throwConcurrentAccessError(globalObject, scope, "Object is restricted to another thread"_s);
}

static const MethodTable& unrestrictedMethods(JSCell* cell)
{
    ASSERT(isRestrictedToThread(cell));
    return cell->classInfo()->parentClass->methodTable;
}

// Private names are the engine's internal slots, which it reads where it expects no exception.
template<typename Argument>
static bool isPrivateName(const Argument& argument)
{
    if constexpr (std::same_as<Argument, PropertyName>)
        return argument.isPrivateName();
    return false;
}

template<auto method, typename Result, typename Cell, typename... Arguments>
static Result checked(Cell* cell, JSGlobalObject* globalObject, Arguments... arguments)
{
    VM& vm = globalObject->vm();
    if ((isPrivateName(arguments) || ...) || isOnOwningThread(vm, cell))
        return (unrestrictedMethods(cell).*method)(cell, globalObject, arguments...);
    auto scope = DECLARE_THROW_SCOPE(vm);
    throwAccessError(globalObject, scope);
    return Result();
}

template<auto method, typename Key>
static bool checkedLookup(JSObject* object, JSGlobalObject* globalObject, Key key, PropertySlot& slot)
{
    slot.disableCaching();
    if (slot.isVMInquiry() && !isOnOwningThread(globalObject->vm(), object)) {
        slot.setIsTaintedByOpaqueObject();
        return false;
    }
    return checked<method, bool, JSObject, Key, PropertySlot&>(object, globalObject, key, slot);
}

static bool put(JSCell* cell, JSGlobalObject* globalObject, PropertyName name, JSValue value, PutPropertySlot& slot)
{
    slot.disableCaching();
    return checked<&MethodTable::put, bool, JSCell, PropertyName, JSValue, PutPropertySlot&>(cell, globalObject, name, value, slot);
}

static NEVER_INLINE ClassInfo createSubclass(const ClassInfo* base)
{
    MethodTable methods = base->methodTable;
    methods.getOwnPropertySlot = checkedLookup<&MethodTable::getOwnPropertySlot>;
    methods.getOwnPropertySlotByIndex = checkedLookup<&MethodTable::getOwnPropertySlotByIndex>;
    methods.put = put;
    methods.putByIndex = checked<&MethodTable::putByIndex>;
    methods.deleteProperty = checked<&MethodTable::deleteProperty>;
    methods.deletePropertyByIndex = checked<&MethodTable::deletePropertyByIndex>;
    methods.getOwnPropertyNames = checked<&MethodTable::getOwnPropertyNames>;
    methods.getOwnSpecialPropertyNames = checked<&MethodTable::getOwnSpecialPropertyNames>;
    methods.defineOwnProperty = checked<&MethodTable::defineOwnProperty>;
    methods.preventExtensions = checked<&MethodTable::preventExtensions>;
    methods.isExtensible = checked<&MethodTable::isExtensible>;
    methods.setPrototype = checked<&MethodTable::setPrototype>;
    methods.getPrototype = checked<&MethodTable::getPrototype>;
    return { base->className, base, nullptr, nullptr, std::nullopt, methods, base->staticClassSize, base->isResizableOrGrowableSharedTypedArray, CellVisitKind::MethodTable };
}

template<typename... Classes>
static const ClassInfo* findSubclass(const ClassInfo* base)
{
    static_assert(((!std::is_final_v<Classes> || JSCastingHelpers::InheritsTraits<Classes>::typeRange) && ...), "A cast to a final class compares the ClassInfo, unless the class has a JSType");
    static LazyNeverDestroyed<std::array<ClassInfo, sizeof...(Classes)>> subclasses;
    static std::once_flag once;
    std::call_once(once, [] {
        subclasses.construct(std::array { createSubclass(Classes::info())... });
    });
    for (auto& subclass : subclasses.get()) {
        if (subclass.parentClass == base)
            return &subclass;
    }
    return nullptr;
}

// Every operation on a proxy starts by looking for a trap. So it gets a restricted handler that has none, and a copy of itself as the target.
static void restrictProxy(JSGlobalObject* globalObject, ProxyObject* proxy)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    JSObject* handler = proxy->handler().getObject();
    if (!handler)
        return;
    if (isRestrictedToThread(handler))
        RELEASE_AND_RETURN(scope, handler->restrictToCurrentThread(globalObject));

    ProxyObject* copy = ProxyObject::create(proxy->realm(), proxy->target(), handler);
    RETURN_IF_EXCEPTION(scope, void());
    JSObject* guard = constructEmptyObject(vm, globalObject->nullPrototypeObjectStructure());
    guard->restrictToCurrentThread(globalObject);
    RETURN_IF_EXCEPTION(scope, void());
    proxy->internalField(ProxyObject::Field::Handler).set(vm, proxy, guard);
    proxy->internalField(ProxyObject::Field::Target).set(vm, proxy, copy);
}

} // namespace ThreadRestriction

bool isClassOfRestrictedObjects(const ClassInfo* classInfo)
{
#if ENABLE(AOT)
    if (classInfo->parentClass == AOT::Object::info())
        return true;
#endif
    return classInfo->methodTable.put == ThreadRestriction::put;
}

bool isRestrictedToThreadSlow(const JSCell* cell)
{
    // The cell's own flags are stored after its structure, whose class the caller may have seen.
    if (!cell->structure()->typeInfo().overridesGetPrototype()) [[likely]]
        return false;
#if ENABLE(AOT)
    if (AOT::Object* compiled = AOT::compiledObjectOrNull(cell))
        return compiled->isRestricted();
#endif
    return isClassOfRestrictedObjects(cell->classInfo());
}

bool isRestrictedToOtherThread(VM& vm, JSCell* cell)
{
    if (!isRestrictedToThread(cell))
        return false;
#if ENABLE(AOT)
    if (AOT::compiledObjectOrNull(cell))
        return true;
#endif
    return !ThreadRestriction::isOnOwningThread(vm, cell);
}

void JSObject::restrictToCurrentThread(JSGlobalObject* globalObject)
{
#if ENABLE(AOT)
    if (AOT::Object* compiled = AOT::compiledObjectOrNull(this))
        return compiled->restrictToCurrentThread(globalObject);
    AOT::ClassPrototype::ensureMembers(this);
#endif
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    if (auto* proxy = dynamicDowncast<ProxyObject>(this))
        RELEASE_AND_RETURN(scope, vm.group()->runWithOtherThreadsStopped(vm, [&] { ThreadRestriction::restrictProxy(globalObject, proxy); }));
    // Unlike a property, lastIndex cannot move away from optimized code that has tested the structure.
    bool hasFixedSlot = type() == RegExpObjectType && threadsUseJIT() && vm.group()->hasThreads() && !vm.group()->currentThreadHasStoppedOthers();
    if (hasFixedSlot || otherThreadsMayTakeForPristineArray(vm, this))
        RELEASE_AND_RETURN(scope, vm.group()->runWithOtherThreadsStopped(vm, [&] { restrictToCurrentThread(globalObject); }));

    // Before the lock, because it can run JavaScript.
    if (auto* error = dynamicDowncast<ErrorInstance>(this); error && !isRestrictedToThread(this)) {
        error->materializeErrorInfoIfNeeded(vm);
        RETURN_IF_EXCEPTION(scope, void());
    }

    CellLocker locker { this };
    PlainStores::ruleOut(vm, this);
    if (isRestrictedToThread(this)) {
        if (!ThreadRestriction::isOnOwningThread(vm, this))
            ThreadRestriction::throwAccessError(globalObject, scope);
        return;
    }

    if (hasFrozenElementsInPlace())
        moveFrozenElementsToSparseMap(vm);

    // Not functions or typed arrays: calls and elements do not go through the method table.
    const ClassInfo* subclass = ThreadRestriction::findSubclass<JSFinalObject, JSArray, JSMap, JSSet, JSWeakMap, JSWeakSet, DateInstance, RegExpObject, ErrorInstance, JSArrayBuffer, JSDataView, JSPromise>(classInfo());
    if (!subclass || structure()->mayHaveImmutableProperties()) {
        throwTypeError(globalObject, scope, "Thread.restrict cannot restrict this kind of object"_s);
        return;
    }

    // Elements in a vector, and that there are none, are told by the indexing type alone.
    ensureArrayStorageExistsAndEnterDictionaryIndexingMode(vm);
    putDirect(vm, ThreadRestriction::ownerName(), jsNumber(ThreadRestriction::ownerOfNewRestrictions(vm)), PropertyAttribute::ReadOnly | PropertyAttribute::DontEnum | PropertyAttribute::DontDelete);

    Structure* oldStructure = structure();
    // Compiled code tells classes apart by the type of the cell, and never asks twice.
    TypeInfo typeInfo(type() == ArrayType && !vm.hasCompiledCode() ? DerivedArrayType : type(), oldStructure->typeInfo().flags() | ThreadRestriction::structureFlags);
    DeferredStructureTransitionWatchpointFire deferred(vm, oldStructure);
    changeStructure(vm, Structure::restrictToThreadTransition(vm, oldStructure, subclass, typeInfo, &deferred));
    // Optimized code that has tested the old structure must not find what the owner stores from now on.
    if (threadsUseJIT() && vm.group()->hasThreads()) {
        Vector<std::tuple<RefPtr<UniquedStringImpl>, PropertyOffset, unsigned>, 8> properties;
        structure()->forEachProperty(vm, [&](const PropertyTableEntry& entry) {
            if (!PropertyName(entry.key()).isPrivateName())
                properties.append({ entry.key(), entry.offset(), entry.attributes() });
            return true;
        });
        for (auto& [name, offset, attributes] : properties) {
            JSValue value = getDirect(offset);
            structure()->removePropertyWithoutTransition(vm, name.get(), [](const GCSafeConcurrentJSLocker&, PropertyOffset, PropertyOffset) { });
            if (structure()->retires(offset))
                RetiredSlots::add(vm, this, offset);
            else
                locationForOffset(offset)->clear();
            putDirectOffset(vm, prepareToPutDirectWithoutTransition(vm, name.get(), attributes, structureID(), structure()), value);
        }
    }
    if (mayBePrototype())
        vm.invalidateStructureChainIntegrity(VM::StructureChainIntegrityEvent::Prototype, this);

    // Otherwise a store under an index does not look at the prototypes.
    notifyPresenceOfIndexedAccessors(vm);
}

} // namespace JSC
