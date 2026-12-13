#include "config.h"
#include "PyCode.h"

#include "BytecodeStructs.h"
#include "BytecodeUseDef.h"
#include "CodeBlockSet.h"
#include "FunctionCodeBlock.h"
#include "InlineCallFrame.h"
#include "PyTables.h"

#undef TRY_OR
#define TRY_OR TRY_KEEPING_OR

namespace JSC::Py {

using Entry = PyAttributeCache::Entry;
using enum AttributeCell::Kind;
using enum AttributeCell::Flavor;
static_assert(offsetOfGlobalValue == AttributeCell::valueOffset::get() && offsetOfAttributeCellAfter == AttributeCell::afterOffset::get());
static_assert(offsetOfTypeBoolSlot == OBJECT_OFFSETOF(PyType, nb_bool));
static_assert(offsetOfMethodSelf == PyMethod::selfOffset::get() && offsetOfMethodForm == PyMethod::formOffset::get() && offsetOfTypeCallCell == PyType::callCellOffset::get());
extern TypeSpec tuplegetter_spec;

// Cells

constexpr unsigned bucketCount = 16;
static unsigned bucketOf(StringImpl* name) { return (std::bit_cast<uintptr_t>(name) >> 4) % bucketCount; }

static uint64_t bitOf(StringImpl* name) { return 1ULL << (std::bit_cast<uintptr_t>(name) * 0x9e3779b97f4a7c15 >> 58); }
static uint64_t bitOf(JSString* name) { return bitOf(atomOf(name)); }
static bool isFickle(JSValue found) { return found && (typeOf(found)->hasInstancesInClasses = true) && typeOf(found)->changesOfInstances >= 2; }

PyType* AttributeCell::guarantorOf(Structure* structure) { return structure->typeInfo().isPythonObject() ? PyType::of(structure) : structure->isObject() && structure->typeInfo().type() != ArrayType ? structure->vm().pythonRuntime->guarantorOfBoundary : nullptr; }
AttributeCell* AttributeCell::find(PyType* type, StringImpl* name, unsigned flavor, PyType* after, PropertyOffset offset)
{
    auto* cell = as<AttributeCell>(TRY(type->attributeCells.get())->data()[bucketOf(name)]);
    while (cell && (cell->name->tryGetValueImpl() != name || cell->flavor != flavor || cell->after != after || ((flavor & IsProperty) && cell->offset != offset)))
        cell = cell->next;
    return cell;
}

static JSValue lookupAfter(PyType* type, PyType* after, JSString* name)
{
    for (JSValue base : type->order() | std::views::drop_while([&](JSValue base) { return base != after; }) | std::views::drop(1)) {
        if (JSValue result = asType(base)->dict()->get(name))
            return result;
    }
    return { };
}

// A getter that fails tells which object it was called for.
static bool keepsSelf(JSValue getter)
{
    using enum Op;
    PyCode* code = TRY(getter && isFunction(getter) ? as<PyFunction>(getter)->code() : nullptr);
    for (int unit = 0; unit < code->unitCount();) {
        auto [op, arg, last, next] = code->instructionAt(unit);
        TRY(op == STORE_FAST_STORE_FAST ? arg >> 4 && arg & 15 : op == STORE_FAST_LOAD_FAST ? arg >> 4 : arg || !std::ranges::contains(std::array { STORE_FAST, DELETE_FAST, STORE_DEREF, DELETE_DEREF }, op));
        unit = next;
    }
    return code->argCount;
}
static std::pair<AttributeCell::Kind, JSValue> describe(PyType* type, JSString* name, unsigned flavor, PyType* after)
{
    if (flavor & IsInDict)
        return { InDict, flavor & IsPut ? nullptr : AttributeCell::ensure(type, name, flavor ^ IsInDict) };
    JSValue found = after ? lookupAfter(type, after, name) : type->lookup(name);
    if (bool isAccessor; JSObject* holder = found && !after && !(flavor & ~IsMethod) ? holderOfMember(found, isAccessor) : nullptr)
        return { isAccessor ? InheritedGetter : Inherited, holder };
    if (type->involvesJS ? !found || (flavor & OfClass) || isForeignMember(found) : found && (flavor & OfClass) && isForeignMember(found))
        return { Generic, { } };
    if ((flavor & OfClass) && !after) {
        JSValue meta = type->metatype->lookup(name);
        if (isFickle(meta))
            return { Generic, { } };
        if (!found || (meta && isDataDescriptor(meta) && typeOf(meta)->tp_descr_get))
            return describe(type->metatype, name, flavor ^ OfClass, nullptr);
    }
    if (JSValue hook = found || after ? JSValue() : type->lookup(ID(__getattr__)); !found)
        return keepsSelf(hook) ? std::pair { Hook, JSValue(as<PyFunction>(hook)->methodForm()) } : std::pair { Missing, JSValue() };
    PyType* kind = typeOf(found);
    if (isFickle(found))
        return { Generic, { } };
    if (flavor & IsPut) {
        JSValue setter = kind->tp_descr_set == ty().property->tp_descr_set ? as<PyProperty>(found)->setter : JSValue();
        return setter && isFunction(setter) ? std::pair { Accessor, JSValue(as<PyFunction>(setter)->methodForm()) } : std::pair { Descriptor, found };
    }
    bool isProperty = kind->tp_descr_get == ty().property->tp_descr_get;
    bool isNativeMethod = kind == ty().method_descriptor || kind == ty().wrapper_descriptor;
    if (!kind->tp_descr_get || ((flavor & OfClass) && (isProperty || isNativeMethod || kind == ty().function || kind == ty().member_descriptor || kind == ty().getset_descriptor)))
        return { Value, found };
    if (kind == ty().staticmethod)
        return { Value, as<PyMethodDecorator>(found)->callable };
    if (JSValue getter = isProperty ? as<PyProperty>(found)->getter : JSValue(); keepsSelf(getter))
        return { Accessor, as<PyFunction>(getter)->methodForm() };
    if (flavor & IsMethod) {
        if (JSValue callable = kind == ty().classmethod ? as<PyMethodDecorator>(found)->callable : JSValue())
            return { Value, (flavor & OfClass) && isFunction(callable) ? JSValue(as<PyFunction>(callable)->methodForm()) : newMethod(callable, type, true) };
        if (kind == ty().classmethod_descriptor && type->isSubtypeOf(as<PyDescriptor>(found)->owner))
            return { Value, newBuiltin(*as<PyMethodDescriptor>(found)->def, type) };
        if (JSObject* form = (flavor & OfClass) && kind->native ? nullptr : methodFormOf(found, type))
            return { Value, form };
        if (isNativeMethod)
            return { Generic, { } };
    }
    if (auto* getter = as<PyGetSetDescriptor>(found); kind == ty().getset_descriptor && getter->def->get && !getter->def->closure && type->isSubtypeOf(getter->owner))
        return !after && found == ty().object->lookup(ID(__class__)) ? std::pair { Value, JSValue(type) } : std::pair { NativeGetter, found };
    return { flavor & OfClass ? ClassDescriptor : kind == ty().function ? BindsFunction : Descriptor, found };
}

static void dependOn(PyType* type, uint64_t names)
{
    for (JSValue base : type->order())
        asType(base)->hasDependentCaches = true, asType(base)->namesInCaches |= names;
}
static void dependOnMetatype(PyType* type, uint64_t names)
{
    dependOn(type->metatype, names);
    TRY_VOID(type->metatype != ty().type && !std::exchange(type->isKnownToMetatype, true));
    auto& classes = type->metatype->classesInCaches;
    if (classes.size() == classes.capacity())
        classes.removeAllMatching([](auto& other) { return !other; });
    classes.append(Weak<JSObject>(type));
}

static AttributeCell* newAttributeCell(AttributeCell::Kind kind)
{
    auto* cell = makeCell<AttributeCell>(plainCellStructure<AttributeCell>(), sizeof(AttributeCell));
    cell->kind = kind;
    return cell;
}

static bool wasJustMade(JSValue value) { return isCounting(value) && isUnique(value.asCell()) && std::ranges::contains(pool.cells + pool.base, pool.cells + pool.size, value.asCell()); }
void AttributeCell::setValue(PyType* type, JSValue newValue)
{
    JSValue old = isValueOwn ? value : JSValue();
    didReplace(type, old, (isValueOwn = wasJustMade(value = newValue)) ? newValue : JSValue());
}
void PyType::visitMoreReferences(ReferenceVisitor& visitor)
{
    for (unsigned bucket = 0; attributeCells && !visitor.isForPrograms && bucket < bucketCount; ++bucket) {
        for (auto* cell = as<AttributeCell>(attributeCells->data()[bucket]); cell; cell = cell->next)
            cell->isValueOwn ? visitor(cell->value) : void();
    }
}

AttributeCell* AttributeCell::ensure(PyType* type, JSString* name, unsigned flavor, PyType* after, PropertyOffset offset)
{
    if (AttributeCell* existing = find(type, atomOf(name), flavor, after, offset))
        return existing;
    auto [kind, value] = flavor & (IsMember | IsProperty) ? std::pair { flavor & IsMember ? Own : Property, JSValue() } : describe(type, name, flavor, after);
    dependOn(type, bitOf(name)), flavor & OfClass ? dependOnMetatype(type, bitOf(name)) : void();
    AttributeCell* cell = newAttributeCell(kind);
    kind == Value ? cell->setValue(type, value) : void(cell->target = value);
    cell->name = name;
    cell->hash = hashStr(name);
    cell->after = after;
    cell->flavor = flavor;
    cell->offset = offset;
    if (!type->attributeCells)
        type->attributeCells = ValueArray::create(bucketCount);
    unsigned bucket = bucketOf(atomOf(name));
    cell->next = as<AttributeCell>(type->attributeCells->data()[bucket]);
    WTF::storeStoreFence();
    type->attributeCells->set(bucket, cell);
    return cell;
}

static bool inheritsFromObject(PyType* type, JSString* name) { return type->lookup(name) == ty().object->lookup(name); }
static AttributeCell* ownCellOf(PyType* type)
{
    if (type->ownCell)
        return type->ownCell;
    type->tellsItsClass = !imitatedBy(type) && inheritsFromObject(type, ID(__class__)) && (type->tp_getattro == genericGetAttr || inheritsFromObject(type, ID(__getattribute__)));
    WTF::storeStoreFence();
    return dependOn(type, 0), type->ownCell = newAttributeCell(Own);
}

// Invalidation

static void forEachCache(CodeBlock* codeBlock, const auto& function)
{
    if (auto* sites = codeBlock->pythonSites()) {
        for (auto& cache : sites->values())
            function(*cache, false);
    }
    MetadataTable* table = TRY_VOID(codeBlock->metadataTable());
    table->forEach<OpPyGetAttr>([&](auto& metadata) { function(metadata.m_cache, false); });
    table->forEach<OpPyGetMethod>([&](auto& metadata) { function(metadata.m_cache, false); });
    table->forEach<OpPyGetSuper>([&](auto& metadata) { function(metadata.m_cache, false); });
    table->forEach<OpPyPutAttr>([&](auto& metadata) { function(metadata.m_cache, true); });
}

static void removeIf(PyAttributeCache& cache, const auto& predicate)
{
    if (cache.first.structureID && predicate(cache.first))
        cache.first = { };
    if (Entry* more = cache.moreAndFlags & PyAttributeCache::IsMegamorphic ? nullptr : cache.more())
        std::fill(std::remove_if(more, more + PyAttributeCache::capacityOfMore, [&](auto& entry) { return !entry.structureID || predicate(entry); }), more + PyAttributeCache::capacityOfMore, Entry { });
}

void reconcileCachesAtGCEnd(CodeBlock* codeBlock)
{
    auto& heap = codeBlock->vm().heap;
    forEachCache(codeBlock, [&](auto& cache, bool isPut) {
        removeIf(cache, [&](auto& entry) { return !heap.isMarked(entry.structureID.decode()) || (isPut && entry.offset ? entry.newStructureID && !heap.isMarked(entry.newStructureID.decode()) : !heap.isMarked(entry.cell)); });
        if ((cache.moreAndFlags & PyAttributeCache::IsMegamorphic) && cache.more()[1].cell && !heap.isMarked(cache.more()[1].cell))
            cache.more()[1].cell = nullptr;
    });
}

void discardOptimizedCode()
{
    if (auto* old = std::exchange(rt().optimizedCodeCell, makeCell<AttributeCell>(plainCellStructure<AttributeCell>(), sizeof(AttributeCell))))
        old->isValid.fireAll(vm(), "Python assumptions changed");
}

static void invalidate(AttributeCell* cell)
{
    cell->kind = Invalid;
    cell->value.clear();
    cell->target.clear();
    cell->isValid.fireAll(vm(), "Python attribute redefined");
    cell->isConstant.fireAll(vm(), "Python attribute redefined");
}

struct Invalidation {
    // Whether one of them stands for a member.
    bool ofCells(PyType* type, unsigned flavor)
    {
        bool result = false;
        for (unsigned bucket = name ? bucketOf(atomOf(name)) : 0, end = name ? bucket + 1 : bucketCount; type->attributeCells && bucket < end; ++bucket) {
            AttributeCell* previous = nullptr;
            for (auto* cell = as<AttributeCell>(type->attributeCells->data()[bucket]); cell; cell = cell->next) {
                if ((name && atomOf(cell->name) != atomOf(name)) || (~cell->flavor & flavor)) {
                    previous = cell;
                    continue;
                }
                if (auto [kind, value] = name && cell->kind == Value ? describe(type, name, cell->flavor, cell->after) : std::pair { Invalid, JSValue() }; kind == Value) {
                    if (previous = cell; value != cell->value)
                        cell->isConstant.fireAll(vm(), "Python attribute changed"), cell->setValue(type, value);
                    continue;
                }
                result |= cell->kind == Own;
                cell->setValue(type, { }), invalidate(cell);
                previous ? void(previous->next = cell->next) : type->attributeCells->set(bucket, cell->next);
            }
        }
        return result;
    }
    static bool hides(JSValue found) { return found && (isFickle(found) || isDataDescriptor(found)); }
    void of(PyType* type)
    {
        TRY_VOID(type->hasDependentCaches && (mayHide || (type->namesInCaches & bitOf(name))) && std::exchange(type->lastInvalidation, number) != number);
        if ((ofCells(type, 0) || !name || (mayHide && type->ownCell && hides(type->lookup(name)))) && type->ownCell)
            type->ownCell->kind = Invalid, typesToSweep.append(type);
        for (PyType* instance : PyType::LiveSubclasses { type->classesInCaches })
            ofCells(instance, OfClass), name ? void() : instance->stopConstructingDirectly();
        if (!name)
            type->stopConstructingDirectly(), type->hasDependentCaches = type->namesInCaches = 0;
        for (PyType* subclass : type->liveSubclasses())
            of(subclass);
    }
    JSString* name;
    bool mayHide; // What instances have under that name.
    uint64_t number { ++rt().invalidationCount };
    Vector<PyType*, 4> typesToSweep { };
};

static void sweep(CodeBlock* codeBlock)
{
    TRY_VOID(codeBlock->isPython() && !JITCode::isOptimizingJIT(codeBlock->jitType()));
    ConcurrentJSLocker locker(codeBlock->m_lock);
    forEachCache(codeBlock, [](auto& cache, bool) {
        removeIf(cache, [](auto& entry) {
            AttributeCell* own = AttributeCell::ownCellOf(entry.structureID.decode());
            return own && own->kind == Invalid;
        });
    });
}
static Vector<CodeBlock*>& usersOfOwnCellOf(PyType* type)
{
    auto& all = vm().heap.codeBlockSet();
    Locker locker { all.getLock() };
    std::ranges::sort(type->usersOfOwnCell);
    CodeBlock* previous = nullptr;
    type->usersOfOwnCell.removeAllMatching([&](CodeBlock* user) { return std::exchange(previous, user) == user || !all.contains(locker, user); });
    return type->usersOfOwnCell;
}

void invalidateAttributeCaches(PyType* type, JSValue name)
{
    if (uint64_t& seen = type->namesInSights) [[unlikely]] {
        bool isSpecial = !name || view(asStr(name)).startsWith("__"_s) || std::ranges::contains(std::array { ID(close), ID(send), ID(throw), ID(aclose), ID(athrow) }, asStr(name));
        uint64_t changed = type->spec ? 0 : isSpecial ? seen : bitOf(asStr(name));
        if (auto& [once, twice] = type->namesChangedInSight; isSpecial || (seen & changed))
            twice |= once & changed, once |= changed, seen = 0, invalidateAttributeCaches(rt().guarantorOfBoundary, { });
    }
    TRY_VOID(type->hasDependentCaches);
    DeferGC deferGC(vm());
    type = type == ty().type ? ty().object : type;
    bool affectsAll = !name || type == ty().object || std::ranges::contains(std::array { ID(__getattribute__), ID(__getattr__), ID(__setattr__), ID(__delattr__), ID(__init__), ID(__new__), ID(__del__), ID(__abstractmethods__), ID(__class__) }, asStr(name));
    JSValue value = affectsAll ? JSValue() : type->dict()->get(asStr(name));
    Invalidation invalidation { affectsAll ? nullptr : asStr(name), !value || Invalidation::hides(value) };
    invalidation.of(type);
    if (invalidation.typesToSweep.containsIf([](PyType* swept) { return swept->isInSharedCache; }))
        std::ranges::fill(rt().sharedAttributeCache, Runtime::SharedCacheEntry { });
    if (invalidation.typesToSweep.contains(rt().guarantorOfBoundary))
        forgetSights();
    if (type == ty().object)
        vm().heap.forEachCodeBlockIgnoringJITPlans(Locker { vm().heap.codeBlockSet().getLock() }, [](CodeBlock* codeBlock) { sweep(codeBlock); });
    for (PyType* swept : invalidation.typesToSweep)
        type == ty().object ? void() : void(std::ranges::for_each(usersOfOwnCellOf(swept), sweep)), swept->usersOfOwnCell.clear(), swept->isInSharedCache = false, invalidate(swept->ownCell.take());
}

void descriptorWillChange() { invalidateAttributeCaches(ty().object, { }); }
void descriptorsWillChange(PyType* kind) { std::exchange(kind->hasInstancesInClasses, false) && kind->changesOfInstances < 2 ? ++kind->changesOfInstances, descriptorWillChange() : void(); }

// Calling a class

void PyType::tryToConstructDirectly()
{
    hasDependentCaches = triedToConstructDirectly = true;
    TRY_VOID(!involvesJS);
    if (metatype == ty().type && tp_new == slotNew && tp_init == objectInit && lookup(ID(__new__)) && version) {
        ownCellOf(this);
        newCell = AttributeCell::ensure(this, ID(__new__), OfClass);
    }
    TRY_VOID(metatype->tp_call == typeCall && !tp_vectorcall && (tp_new == objectNew || tp_new == genericNew) && !has(IsAbstract) && !native && (tp_init == slotInit || tp_init == objectInit));
    JSValue initializer = lookup(ID(__init__));
    TRY_VOID(version);
    ownCellOf(this), dependOnMetatype(this, 0);
    if (layout.classInfo == PyInstance::info() && !tp_finalize)
        ensureRareData(Py::vm())->initializeObjectAllocationProfile(Py::vm(), instanceStructure());
    TRY_VOID(function ? function == initializer : isFunction(initializer)); // Running frames count on the function.
    PyCode* code = as<PyFunction>(initializer)->code();
    TRY_VOID(code->argCount && (code->flags & CO_OPTIMIZED) && !code->isResumable() && !divertsFrames());
    metatype->callCell = AttributeCell::ensure(metatype, ID(__call__), IsMethod);
    function = as<PyFunction>(initializer);
    closure = function->closure;
    linked = function->linked;
    setExecutable(linked->executable(Form::Construct));
}

void PyType::stopConstructingDirectly()
{
    triedToConstructDirectly = false;
    if (rareData())
        rareData()->clear("Python class changed");
    TRY_VOID(!isHostFunction());
    keepWhatIsRunning(linked);
    withoutCompilers([&] { setExecutable(rt().typeExecutable); });
    linked->functionDidChange();
}

JSObject* createThis(JSObject* callee) { return asObject(extractFromPool(static_cast<PyType*>(callee)->allocate())); }

bool prepareToCallInstances(JSValue callee)
{
    TRY(hasJSType(callee, PyStandInType, LastPythonType));
    PyType* type = typeOf(callee);
    return type->lookup(ID(__call__)) && type->version && (type->callCell = AttributeCell::ensure(type, ID(__call__), IsMethod))->value && type->callCell->value->isObject();
}

// Entries

static int32_t offsetInBytes(PropertyOffset offset) { return offsetRelativeToBase(offset); }

static StructureID uniqueStructureOf(PyType* type)
{
    if (!std::exchange(type->hasUniqueStructure, true)) {
        Structure* structure = Structure::create(vm(), global(), type->getPrototypeDirect(), type->structure()->typeInfo(), PyType::info());
        structure->setMayBePrototype(true), structure->setDidPreventExtensions(!type->isStructureExtensible());
        startOver(type, structure);
    }
    return type->structureID();
}

void PyType::metatypeDidChange()
{
    if (std::exchange(hasUniqueStructure, false))
        uniqueStructureOf(this);
    isKnownToMetatype = false;
    modified();
}

static bool isCacheable(PyType* type, JSString* name) { return type->mro && !isFickle(type->lookup(name)) && type->version && !(type->native && type->native->dictOffset); }
static bool tellsType(Structure* structure) { return !structure->isDictionary() && (structure->typeInfo().isPythonObject() || !structure->isObject() || (global()->isOriginalArrayStructure(structure) && !hasAnyArrayStorage(structure->indexingType()))); }
static PyMemberDescriptor* memberOf(PyType* type, JSValue found) { return typeOf(found) == ty().member_descriptor && type->isSubtypeOf(as<PyDescriptor>(found)->owner) ? as<PyMemberDescriptor>(found) : nullptr; }
static AttributeCell* genericCell() { return as<AttributeCell>(LAZY(newAttributeCell(Generic))); }
static std::optional<Entry> unlessMissing(StructureID structureID, AttributeCell* cell) { return cell->kind == Missing || (cell->kind == Generic && cell->after) ? std::nullopt : std::optional(Entry { structureID, 0, { cell->kind == Generic ? genericCell() : cell } }); }

bool watchForJS(JSObject* object, PropertyName name)
{
    auto watch = [&](PyType* type) {
        return (isCacheable(type, name.isSymbol() ? ID(__class__) : jsString(vm(), String(name.uid())))) && std::ranges::all_of(type->order(), [&](PyType* base) { return base->namesInSights |= bitOf(name.uid()), !(base->namesChangedInSight[1] & bitOf(name.uid())); }, asType);
    };
    TRY(tellsType(object->structure()) && watchPrototypesOf(object) && watch(typeOf(object)));
    return (!isTypeCell(object) || (watch(asType(object)) && uniqueStructureOf(asType(object)))) && ownCellOf(rt().guarantorOfBoundary);
}

static bool isOrdinary(JSObject* base)
{
    Structure* structure = base->structure();
    return !structure->isDictionary() && !structure->mayBePrototype() && !structure->isCompiledStructure() && !structure->typeInfo().overridesGetOwnPropertySlot() && !structure->typeInfo().overridesPut() && !structure->hasNonReifiedStaticProperties()
        && structure->propertyAccessesAreCacheable() && structure->propertyAccessesAreCacheableForAbsence() && !structure->needImpurePropertyWatchpoint() && !base->isCallable() && base->type() != JSDateType;
}
static std::optional<Entry> resolveForeign(JSObject* base, PyType* type, JSString* name, unsigned flavor)
{
    Structure* structure = base->structure();
    Entry generic { structure->id(), 0, { genericCell() } };
    if (!isOrdinary(base) || !isCacheable(type, name) || (flavor & IsPut ? type->tp_setattro != genericSetAttr : type->tp_getattro != genericGetAttr) || parseIndex(*atomOf(name)) || !watchPrototypesOf(base))
        return generic;
    ownCellOf(rt().guarantorOfBoundary);
    unsigned attributes;
    PropertyOffset offset = structure->get(vm(), atomOf(name), attributes);
    JSValue found = type->lookup(name);
    if (offset == invalidOffset)
        return found && (!(flavor & IsPut) || isDataDescriptor(found)) ? unlessMissing(structure->id(), AttributeCell::ensure(type, name, flavor)) : generic;
    if ((attributes & PropertyAttribute::AccessorOrCustomAccessorOrValue) || (found && (!isForeignMember(found) || isDataDescriptor(found))))
        return generic;
    if (PutPropertySlot slot(base); (flavor & IsPut) && !(JSObject::put(base, global(), atomOf(name), base->getDirect(offset), slot) && slot.isCacheablePut() && slot.type() == slot.ExistingProperty))
        return generic;
    flavor & IsPut ? structure->didCachePropertyReplacement(vm(), offset) : structure->startWatchingPropertyForReplacements(vm(), offset);
    return Entry { structure->id(), 0, { AttributeCell::ensure(type, name, flavor | IsProperty, nullptr, offset) } };
}
static bool hasProperties(JSCell* base) { return rt().seesJavaScript && isForeign(base) && base->type() != ArrayType; }

static std::optional<Entry> resolveGet(JSCell* base, JSString* name, unsigned flavor)
{
    PyType* type = typeOf(base);
    if (hasProperties(base))
        return resolveForeign(asObject(base), type, name, flavor);
    bool isRegular = isCacheable(type, name) && tellsType(base->structure()) && !(base->isObject() && isGuarded(asObject(base)));
    auto slot = type->tp_getattro;
    if (isTypeCell(base))
        return unlessMissing(uniqueStructureOf(asType(base)), isRegular && slot == typeGetAttr && isCacheable(asType(base), name) ? AttributeCell::ensure(asType(base), name, flavor | OfClass) : genericCell());
    Structure* structure = base->structure();
    if (!isRegular || (slot != genericGetAttr && slot != moduleGetAttr && (slot != slotGetAttrHook || !inheritsFromObject(type, ID(__getattribute__)))))
        return Entry { structure->id(), 0, { genericCell() } };
    auto own = [&](int32_t offset) { return Entry { structure->id(), offset, { ownCellOf(type) } }; };
    unsigned attributes = 0;
    if (JSValue found = type->lookup(name); found && isDataDescriptor(found) && typeOf(found)->tp_descr_get) {
        auto* member = memberOf(type, found);
        int32_t offset = 0;
        if (member && member->def.kind == MemberDef::Property) {
            PropertyOffset property = structure->get(vm(), member->key(), attributes);
            offset = TRY(attributes ? offsetInBytes(property) : 0);
        } else if (member && member->def.kind == MemberDef::Object && !(member->def.flags & AuditRead))
            offset = slotAt(base, member->def.offset) ? member->def.offset : 0;
        else if (typeOf(found) == TYPE(tuplegetter) && isTuple(base) && isValidIndex(as<PyTupleGetter>(found)->index, asTuple(base)->size()))
            offset = ~(as<PyTupleGetter>(found)->index * 2);
        if (offset)
            return AttributeCell::ensure(type, name, IsMember), own(offset);
    } else if (slot == moduleGetAttr) {
        ownCellOf(type);
        TRY(!isLazyImport(TRY(as<PyModule>(base)->dict->get(name))));
        return Entry { structure->id(), 0, { as<PyModule>(base)->dict->cellFor(name) } };
    } else if (type->hasDict() && hasMaterializedDict(asObject(base)))
        flavor |= IsInDict;
    else if (PropertyOffset offset = type->hasDict() ? structure->get(vm(), atomOf(name), attributes) : invalidOffset; offset != invalidOffset && !attributes)
        return own(offsetInBytes(offset));
    AttributeCell* cell = AttributeCell::ensure(type, name, flavor);
    auto kind = (cell->kind == InDict ? as<AttributeCell>(cell->target) : cell)->kind;
    return unlessMissing(structure->id(), (kind == InheritedGetter ? !hasMaterializedDict(asObject(base)) && !isValidOffset(structure->get(vm(), atomOf(name))) && slot == genericGetAttr : slot == genericGetAttr || kind == Value || kind == Hook) ? cell : genericCell());
}

static std::optional<Entry> resolveSuper(JSCell* self, PyType* after, JSString* name, unsigned flavor)
{
    bool isClass = isProperType(self) && asType(self)->isSubtypeOf(after);
    PyType* type = isClass ? asType(self) : typeOf(self);
    TRY(type->isSubtypeOf(after) && isCacheable(type, name) && tellsType(self->structure()));
    return unlessMissing(isType(self) ? uniqueStructureOf(asType(self)) : self->structureID(), AttributeCell::ensure(type, name, flavor | isClass * OfClass, after));
}

// After the store, which ran no code unless there is a descriptor.
static std::optional<Entry> resolvePut(JSCell* base, Structure* old, JSString* name)
{
    PyType* type = typeOf(base);
    Structure* structure = base->structure();
    if (hasProperties(base))
        return old == structure ? resolveForeign(asObject(base), type, name, IsPut) : Entry { old->id(), 0, { genericCell() } };
    if (type->tp_setattro != genericSetAttr || !isCacheable(type, name) || !tellsType(structure) || name == ID(__class__) || isGuarded(asObject(base)))
        return Entry { structure->id(), 0, { genericCell() } };
    TRY(tellsType(old) && PyType::of(old) == type);
    PropertyName key = atomOf(name);
    if (JSValue found = type->lookup(name); found && isDataDescriptor(found)) {
        auto* member = memberOf(type, found);
        if (!member || (member->def.kind != MemberDef::Property && member->def.kind != MemberDef::Object))
            return Entry { old->id(), 0, { AttributeCell::ensure(type, name, IsPut) } };
        AttributeCell::ensure(type, name, IsMember);
        if (member->def.kind == MemberDef::Object)
            return ownCellOf(type), Entry { old->id(), member->def.offset };
        key = member->key();
    } else if (hasMaterializedDict(asObject(base)))
        return Entry { structure->id(), 0, { AttributeCell::ensure(type, name, IsPut | IsInDict) } };
    ownCellOf(type);
    PropertyOffset offset = structure->get(vm(), key);
    TRY(isValidOffset(offset));
    Entry entry { old->id(), offsetInBytes(offset) };
    if (old == structure)
        return structure->didCachePropertyReplacement(vm(), offset), entry;
    TRY(structure->previousID() == old);
    if (isTuple(base) && old->outOfLineCapacity() != structure->outOfLineCapacity())
        return Entry { old->id(), 0, { genericCell() } };
    entry.offset |= old->outOfLineCapacity() != structure->outOfLineCapacity();
    entry.newStructureID = structure->id();
    return entry;
}

static PyDict* dictOf(JSCell* base) { return dictAtHand(base) ?: instanceDict(asObject(base)); }

static JSValue propertyOf(JSCell* base, AttributeCell* cell)
{
    if (JSValue result = cell->property(base))
        return result;
    unsigned attributes;
    Structure* structure = cell->target->asCell()->structure();
    PropertyOffset offset = structure->get(vm(), atomOf(cell->name), attributes);
    TRY(isValidOffset(offset) && !(attributes & PropertyAttribute::CustomAccessorOrValue) && !(attributes & PropertyAttribute::Accessor) == (cell->kind == Inherited));
    if (!structure->isDictionary())
        structure->startWatchingPropertyForReplacements(vm(), cell->offset = offset), cell->structureOfTarget = structure->id();
    return asObject(cell->target)->getDirect(offset);
}

// Empty if the entry cannot tell.
static Maybe getByCell(JSCell* base, AttributeCell* cell)
{
    JSValue result = cell->value;
    switch (result || cell->classInfo() != AttributeCell::info() ? Value : cell->kind) {
    case Accessor:
        result = callFunction(as<PyCallee>(cell->target)->function, base, { });
        break;
    case Hook:
        result = callFunction(as<PyCallee>(cell->target)->function, base, { cell->name.get() });
        break;
    case Descriptor:
        result = typeOf(cell->target)->tp_descr_get(cell->target, base, typeOf(base));
        break;
    case ClassDescriptor:
        result = typeOf(cell->target)->tp_descr_get(cell->target, { }, base);
        break;
    case NativeGetter:
        result = as<PyGetSetDescriptor>(cell->target)->def->get(base);
        break;
    case BindsFunction:
        return newMethod(cell->target, base);
    case Property: case Inherited:
        result = noted(propertyOf(base, cell));
        return !(cell->flavor & IsMethod) ? bindThis(result, base) : cell->kind == Property || (isForeign(result) && result.isCallable()) ? result : JSValue();
    case InheritedGetter:
        result = callGetter(TRY_OR(return JSValue(), propertyOf(base, cell)), base);
        break;
    case InDict:
        TRY_OR(return JSValue(), dictOf(base)->isNative() && dictOf(base)->table->hasOnlyStringKeys);
        result = TRY(dictOf(base)->find(cell->name, cell->hash));
        return result ? result : getByCell(base, as<AttributeCell>(cell->target));
    default:
        return result;
    }
    return result ? Maybe(result) : cell->after || ((cell->flavor & IsMethod) && typeOf(base)->tp_getattro == genericGetAttr) ? Failure() : setAttributeErrorContext(base, cell->name);
}

static Maybe getByEntry(JSCell* base, const Entry& entry)
{
    if (!entry.offset)
        return getByCell(base, static_cast<AttributeCell*>(entry.cell));
    if (std::optional<DeferGCForAWhile> keepsEntry; entry.offset & 1)
        return ~entry.offset / 2 < as<PyTuple>(base)->size() ? as<PyTuple>(base)->at(~entry.offset / 2) : JSValue();
    return slotAt(base, entry.offset);
}

// False if the entry cannot tell.
static Truth putByEntry(JSCell* base, const Entry& entry, JSValue value)
{
    if (auto* cell = entry.offset ? nullptr : static_cast<AttributeCell*>(entry.cell)) {
        if (cell->kind == Invalid || cell->kind == Generic || rt().watchedKinds)
            return false;
        if (cell->kind == Property)
            return asObject(base)->putDirectOffset(vm(), cell->offset, lent(value)), true;
        return TRY(cell->kind == InDict ? dictOf(base)->set(cell->name, cell->hash, value) : cell->kind == Accessor ? !!callFunction(as<PyCallee>(cell->target)->function, base, { value }) : typeOf(cell->target)->tp_descr_set(cell->target, base, value));
    }
    if (std::optional<DeferGCForAWhile> keepsEntry; entry.offset & 1)
        keepsEntry.emplace(vm()), asObject(base)->nukeStructureAndSetButterfly(vm(), entry.structureID, asObject(base)->allocateMoreOutOfLineStorage(vm(), entry.structureID.decode()->outOfLineCapacity(), entry.newStructureID.decode()->outOfLineCapacity()));
    JSValue old = std::exchange(slotAt(base, entry.offset & ~1), value);
    if (entry.newStructureID)
        base->setStructure(vm(), entry.newStructureID.decode());
    didReplace(base, entry.newStructureID ? JSValue() : old, value);
    vm().writeBarrier(base, value);
    return true;
}

// The cache of the sites that see too many structures

static void share(uintptr_t key, Entry entry)
{
    if (Structure* structure = entry.structureID.decode(); AttributeCell::ownCellOf(structure))
        AttributeCell::guarantorOf(structure)->isInSharedCache = true;
    sharedEntry(entry.structureID, key) = { key, entry };
}

template<unsigned flavor> static JSValue getThroughSharedCache(JSValue base, JSValue name)
{
    if (base.isCell() && name.isString()) [[likely]] {
        auto* shared = sharedEntryFor(base.asCell(), name, flavor);
        if (JSValue result = shared ? TRY(getByEntry(base.asCell(), *shared)) : JSValue())
            return result;
        if (auto entry = shared && shared->cell == genericCell() ? std::nullopt : resolveGet(base.asCell(), asStr(name), flavor))
            share(JSValue::encode(name) | flavor, *entry);
    }
    return flavor ? loadMethod(base, name) : getAttr(base, name);
}
JSValue cachedProperty(JSCell* base, JSString* name)
{
    if (auto entry = TRY(hasProperties(base)) && sharedEntryFor(base, name, IsMethod) ? std::nullopt : resolveGet(base, name, IsMethod))
        share(JSValue::encode(name) | IsMethod, *entry);
    auto* entry = TRY(sharedEntryFor(base, name, IsMethod));
    auto* cell = static_cast<AttributeCell*>(entry->cell);
    return cell->kind == Property || cell->kind == Inherited ? propertyOf(base, cell) : JSValue();
}
JSValue cachedGetAttr(JSValue base, JSValue name) { return getThroughSharedCache<0>(base, name); }
JSValue cachedLoadMethod(JSValue base, JSValue name) { return getThroughSharedCache<IsMethod>(base, name); }

bool cachedSetAttr(JSValue base, JSValue name, JSValue value)
{
    if (!base.isCell() || !name.isString())
        return setAttr(base, name, value);
    Structure* old = base.asCell()->structure();
    auto* shared = sharedEntryFor(base.asCell(), name, IsPut);
    if (shared && TRY(putByEntry(base.asCell(), *shared, value)))
        return true;
    bool isGeneric = shared && !shared->offset && shared->cell == genericCell();
    TRY(setAttr(base, name, value));
    if (auto entry = isGeneric ? std::nullopt : resolvePut(base.asCell(), old, asStr(name)))
        share(JSValue::encode(name) | IsPut, *entry);
    return true;
}

// The caches of the instructions

static void remember(CodeBlock* codeBlock, PyAttributeCache& cache, std::optional<Entry> entry)
{
    if (!entry || (cache.moreAndFlags & PyAttributeCache::IsMegamorphic))
        return void(cache.moreAndFlags |= PyAttributeCache::TookSlowPath);
    if (Structure* structure = entry->structureID.decode(); AttributeCell::ownCellOf(structure)) {
        auto& users = AttributeCell::guarantorOf(structure)->usersOfOwnCell;
        if (users.size() >= 16 && users.size() == users.capacity())
            users.reserveCapacity(usersOfOwnCellOf(AttributeCell::guarantorOf(structure)).size() * 2);
        if (users.isEmpty() || users.last() != codeBlock)
            users.append(codeBlock);
    }
    ConcurrentJSLocker locker(codeBlock->m_lock);
    vm().writeBarrier(codeBlock);
    removeIf(cache, [&](auto& old) { return old.structureID == entry->structureID; });
    if (!cache.first.structureID)
        return void(cache.first = *entry);
    if (!cache.more())
        cache.moreAndFlags |= std::bit_cast<uintptr_t>(fastZeroedMalloc(sizeof(Entry) * (PyAttributeCache::capacityOfMore + 1)));
    if (Entry* unused = std::ranges::find(cache.more(), std::unreachable_sentinel, StructureID(), &Entry::structureID); unused < cache.more() + PyAttributeCache::capacityOfMore)
        return void(*unused = *entry);
    std::fill_n(cache.more(), PyAttributeCache::capacityOfMore, Entry { });
    cache.moreAndFlags |= PyAttributeCache::TookSlowPath | PyAttributeCache::IsMegamorphic;
}

template<typename Opcode> struct Site {
    // It spares looking for the site, until the next collection.
    AttributeCell* cellWithName(AttributeCell::Kind kind)
    {
        AttributeCell* cell = newAttributeCell(kind);
        return cell->name = asStr(name), vm().writeBarrier(codeBlock), cell;
    }
    void remember(std::optional<Entry> entry)
    {
        if (DeferGCForAWhile deferGC(vm()); entry && !entry->offset && entry->cell == genericCell())
            entry->cell = cellWithName(Generic), Py::remember(codeBlock, cache, { });
        Py::remember(codeBlock, cache, entry);
    }
    bool isMegamorphic() const { return cache.moreAndFlags & PyAttributeCache::IsMegamorphic; }
    bool shares() { return isMegamorphic() && (cache.more()[1].cell || (cache.more()[1].cell = cellWithName(Shared))); }
    CodeOrigin origin { vm().topCallFrame->codeOrigin() };
    CodeBlock* codeBlock { baselineCodeBlockForOriginAndBaselineCodeBlock(origin, vm().topCallFrame->codeBlock()->baselineAlternative()) };
    Opcode bytecode { codeBlock->instructions().at(origin.bytecodeIndex())->template as<Opcode>() };
    PyAttributeCache& cache { bytecode.metadata(codeBlock).m_cache };
    JSValue name { codeBlock->getConstant(bytecode.m_name) };
};

template<typename Opcode, unsigned flavor> static JSValue getAtSite(JSValue base, AttributeCell* cell)
{
    if (JSValue result = cell ? TRY(getByCell(base.asCell(), cell)) : JSValue())
        return result;
    if (cell && cell->kind == Generic)
        return flavor ? loadMethod(base, cell->name) : getAttr(base, cell->name);
    if (cell && cell->kind == Shared)
        return getThroughSharedCache<flavor>(base, cell->name);
    Site<Opcode> site;
    if (site.shares())
        return getThroughSharedCache<flavor>(base, site.name);
    site.remember(base.isCell() && site.name.isString() ? resolveGet(base.asCell(), asStr(site.name), flavor) : std::nullopt);
    return flavor ? loadMethod(base, site.name) : getAttr(base, site.name);
}
JSValue getAttrAtSite(JSValue base, AttributeCell* cell) { return getAtSite<OpPyGetAttr, 0>(base, cell); }
JSValue getMethodAtSite(JSValue base, AttributeCell* cell) { return getAtSite<OpPyGetMethod, IsMethod>(base, cell); }

JSValue getSuperAtSite(JSValue self, AttributeCell* cell, JSValue type)
{
    if (JSValue result = cell && cell->after == type ? TRY(getByCell(self.asCell(), cell)) : JSValue())
        return result;
    Site<OpPyGetSuper> site;
    bool isMethod = site.bytecode.m_isMethod && !isInstrumented(site.codeBlock);
    if (!site.isMegamorphic())
        site.remember(self.isCell() && site.name.isString() && isType(type) ? resolveSuper(self.asCell(), asType(type), asStr(site.name), isMethod * IsMethod) : std::nullopt);
    return isMethod ? superMethod(type, self, site.name) : superAttribute(type, self, site.name);
}

bool putAttrAtSite(JSValue base, JSValue value, const Entry* entry)
{
    if (auto* cell = entry && !entry->offset ? static_cast<AttributeCell*>(entry->cell) : nullptr; cell && (cell->kind == Generic || cell->kind == Shared))
        return cell->kind == Generic ? setAttr(base, cell->name, value) : cachedSetAttr(base, cell->name, value);
    if (entry && entry->structureID && TRY(putByEntry(base.asCell(), *entry, value)))
        return true;
    Site<OpPyPutAttr> site;
    if (site.shares() || !base.isCell())
        return cachedSetAttr(base, site.name, value);
    Structure* old = base.asCell()->structure();
    TRY(setAttr(base, site.name, value));
    site.remember(site.name.isString() ? resolvePut(base.asCell(), old, asStr(site.name)) : std::nullopt);
    return true;
}

// The profiles of the other instructions

using F = Operation;
static PyAttributeCache& profileOf(CodeBlock* codeBlock, BytecodeIndex index)
{
    ConcurrentJSLocker locker(codeBlock->m_lock);
    return *codeBlock->ensurePythonSites().ensure(index.offset(), [] { return makeUnique<PyAttributeCache>(); }).iterator->value;
}

struct Operands {
    static std::optional<Operands> of(CallFrame* callFrame)
    {
        auto instruction = callFrame->codeBlock()->instructions().at(callFrame->bytecodeIndex());
        auto at = [&](VirtualRegister reg) { return callFrame->r(reg).jsValue(); };
        switch (instruction->opcodeID()) {
#define CASE(Opcode) case Opcode::opcodeID: return Operands { static_cast<F>(instruction->as<Opcode>().m_function), at(instruction->as<Opcode>().m_lhs), at(instruction->as<Opcode>().m_rhs) };
        FOR_EACH_PY_BINARY_OPCODE(CASE) CASE(OpPyPutItem) CASE(OpPyJcompare)
#undef CASE
        case op_py_jtrue: return Operands { F::toBool, at(instruction->as<OpPyJtrue>().m_condition) };
        case op_py_jfalse: return Operands { F::toBool, at(instruction->as<OpPyJfalse>().m_condition) };
        case op_py_for_iter: return Operands { F::forIter, at(instruction->as<OpPyForIter>().m_iterator) };
        case op_call:
            if (auto bytecode = instruction->as<OpCall>(); bytecode.m_argc == 3 && at(bytecode.m_callee) == rt().initialBuiltins->get(ID(len)))
                return Operands { F::length, at(virtualRegisterForArgumentIncludingThis(2, -bytecode.m_argv)) };
            [[fallthrough]];
        default:
            return { };
        }
    }
    JSString* firstMethod(PyType* type, bool isReflected) const
    {
        constexpr const char* binary[] = { "add", "and", "floordiv", "lshift", "matmul", "mul", "mod", "or", "pow", "rshift", "sub", "truediv", "xor" };
        constexpr const char* comparisons[] = { "lt", "le", "eq", "ne", "gt", "ge" };
        auto special = [](const char* prefix, const char* stem) { return intern((std::string("__") + prefix + stem + "__").c_str()); };
        int index = static_cast<int>(operation);
        if (const char* stem = binary[index % 13]; operation <= F::inPlaceBitXor)
            return special(isReflected ? "r" : index >= 13 && type->lookup(special("i", stem)) ? "i" : "", stem);
        if (auto op = static_cast<CompareOp>((index - static_cast<int>(F::compareLT)) % 6); operation >= F::compareLT && operation <= F::testGE)
            return special("", comparisons[op == NE && inheritsFromObject(type, ID(__ne__)) ? EQ : isReflected ? swapped(op) : op]);
        switch (isReflected ? F::add : operation) {
        case F::getItem: return ID(__getitem__);
        case F::setItem: return ID(__setitem__);
        case F::delItem: return ID(__delitem__);
        case F::contains: case F::doesNotContain: return ID(__contains__);
        case F::negative: return ID(__neg__);
        case F::positive: return ID(__pos__);
        case F::invert: return ID(__invert__);
        case F::getIter: return ID(__iter__);
        case F::unpack: return type->tp_iter == ty().tuple->tp_iter ? ID(__iter__) : nullptr;
        case F::toBool: return type->nb_bool ? ID(__bool__) : ID(__len__);
        case F::length: return ID(__len__);
        default: return nullptr;
        }
    }
    F operation;
    JSValue lhs;
    JSValue rhs { };
};

Ending endingOf(F operation, JSString* method)
{
    char initial = method->getValueImpl()->at(2);
    switch (operation) {
    case F::compareNE: return initial == 'e' ? Ending::Negated : Ending::Implemented;
    case F::testNE: return initial == 'e' ? Ending::Negated : Ending::Boolean;
    case F::doesNotContain: return Ending::Negated;
    case F::contains: return Ending::Boolean;
    case F::toBool: return initial == 'l' ? Ending::NonZeroLength : Ending::Boolean;
    case F::length: return Ending::Length;
    case F::getIter: return Ending::Iterator;
    default: return operation == F::getItem || operation > F::testGE ? Ending::None : operation >= F::testLT ? Ending::Boolean : operation >= F::inPlaceAdd && operation <= F::inPlaceBitXor && initial != 'i' ? Ending::ImplementedBySubstitute : Ending::Implemented;
    }
}

static int32_t shapesOf(JSValue object)
{
    Shape shape = shapeOf(object);
    JSValue source = shape == Shape::Zip || shape == Shape::Enumerate ? as<PyEnumerate>(object)->source : JSValue();
    Values sources = shape == Shape::Zip ? asTuple(source)->span() : Values { &source, !!source };
    return sources.size() > 4 ? static_cast<int>(Shape::Atomic) : std::accumulate(sources.rbegin(), sources.rend(), 0, [](int rest, JSValue item) { return (rest | static_cast<int>(shapeOf(item))) << 4; }) | static_cast<int>(shape);
}

static ALWAYS_INLINE CallFrame* frameToProfile(JSCell* self)
{
    CallFrame* callFrame = TRY_KEEPING(profiledFrame());
    std::pair site { static_cast<const uint8_t*>(callFrame->codeBlock()->instructionsRawPointer()) + callFrame->callSiteIndex().bytecodeIndex().offset(), self->structureID() };
    return std::exchange(rt().profiledSites[(std::bit_cast<uintptr_t>(site.first) ^ site.second.bits()) * hashMultiplier >> 56], site) != site && !hasError() ? callFrame : nullptr;
}

void profileItem(JSObject* self, JSValue key)
{
    CallFrame* callFrame = TRY_VOID(frameToProfile(self));
    Operands operands = TRY_VOID(Operands::of(callFrame));
    TRY_VOID(operands.lhs == self && operands.rhs == key && (operands.operation == F::getItem || operands.operation == F::setItem));
    Structure* structure = self->structure();
    PropertyOffset offset = structure->get(vm(), atomOf(asString(key)));
    bool isReliable = isValidOffset(offset) && !structure->hasBeenDictionary() && typeOf(self) == ty().dict && isOrdinary(self) && watchPrototypesOf(self);
    if (isReliable && operands.operation == F::setItem)
        structure->didCachePropertyReplacement(vm(), offset);
    remember(callFrame->codeBlock(), profileOf(callFrame->codeBlock(), callFrame->bytecodeIndex()), isReliable ? std::optional(Entry { structure->id(), ItemInProperty | offset << 4, { ownCellOf(rt().guarantorOfBoundary) } }) : std::nullopt);
}

void profileSite(JSValue self, JSString* name)
{
    CallFrame* callFrame = TRY_VOID(self.isCell() ? frameToProfile(self.asCell()) : nullptr);
    Structure* structure = self.asCell()->structure();
    Operands operands = TRY_VOID(Operands::of(callFrame));
    PyType* type = typeOf(self);
    bool isReflected = operands.lhs != self;
    TRY_VOID(!isReflected || (operands.rhs == self && operands.lhs.isNumber() && hasJSType(self, PyInstanceType)));
    TRY_VOID(!name || operands.operation == F::loadSpecial || name == operands.firstMethod(type, isReflected));
    auto& cache = profileOf(callFrame->codeBlock(), callFrame->bytecodeIndex());
    TRY_VOID(!(cache.moreAndFlags & PyAttributeCache::TookSlowPath));
    if (!name)
        return remember(callFrame->codeBlock(), cache, Entry { structure->id(), NativeObject | shapesOf(self) << 4, { genericCell() } });
    AttributeCell* cell = !isType(self) && isCacheable(type, name) && tellsType(structure) ? AttributeCell::ensure(type, name, IsMethod) : nullptr;
    type->hasNoSubclasses = type->subclasses.isEmpty();
    PyType* owner = cell && cell->value && isBuiltin(cell->value) && (cell->value->asCell()->structureID() == vm().pythonFormStructures[1]) && !isCounting(cell->value) ? as<PyDescriptor>(as<PyBuiltin>(cell->value)->self)->owner : nullptr;
    bool isInherited = owner && operands.operation != F::loadSpecial && (owner == ty().list || owner == ty().tuple || owner == ty().dict || owner->spec == &array_spec) && equalStrings(as<PyDescriptor>(as<PyBuiltin>(cell->value)->self)->name, name);
    TRY_VOID(!isInherited || owner != ty().list || !asList(self)->isOpaque());
    int32_t kind = isInherited ? InheritedMethod | (owner->spec == &array_spec ? as<PyArrayFields>(self)->code << 4 : 0) : isReflected ? ReflectedMethod : SpecialMethod;
    remember(callFrame->codeBlock(), cache, cell && cell->value ? std::optional(Entry { structure->id(), kind, { cell } }) : std::nullopt);
}

void willLinkCall(CodeBlock* caller, BytecodeIndex index, JSValue callee)
{
    TRY_VOID(callee.isObject() && callee.asCell()->structure()->typeInfo().isPythonObject() && index.offset());
    Entry entry { callee.asCell()->structureID(), BoundMethod, { nullptr } };
    if (isMethod(callee))
        entry.cell = as<PyMethod>(callee)->form;
    else if (prepareToCallInstances(callee) && tellsType(callee.asCell()->structure()))
        return remember(caller, profileOf(caller, index), Entry { entry.structureID, CallableInstance, { typeOf(callee)->callCell } });
    else if (auto* builtin = as<PyBuiltin>(callee); isBuiltin(callee) && builtin->executable() == rt().builtinExecutable && builtin->self) {
        JSValue method = TRY_VOID(typeOf(builtin->self)->lookup(intern(builtin->def->name)));
        TRY_VOID(isExactly(method, ty().method_descriptor) && as<PyMethodDescriptor>(method)->def == builtin->def);
        entry = { entry.structureID, BoundBuiltin, { methodFormOf(method, typeOf(builtin->self)) } };
    }
    TRY_VOID(entry.cell);
    auto& cache = profileOf(caller, index);
    remember(caller, cache, !cache.first.structureID || cache.first.cell == entry.cell ? std::optional(entry) : std::nullopt);
}

static JSValue resultOfSpecialCall(CallFrame* callFrame, CallFrame* arguments, JSValue result, bool wasSubstitute)
{
    auto operands = Operands::of(callFrame);
    if (auto instruction = callFrame->codeBlock()->instructions().at(callFrame->bytecodeIndex()); !operands && arguments && isTypeCell(arguments->jsCallee())) {
        PyType* type = asType(arguments->jsCallee());
        if (typeOf(result)->tp_init != objectInit)
            type->newCell.clear();
        return extractFromPool(initializeInstance(type, noteOwned(result), argsOf(arguments)));
    } else if (instruction->is<OpPyPutAttr>() || instruction->is<OpPyPutItem>() || (operands && operands->operation == F::delItem))
        return release(result), None;
    if (!operands || endingOf(operands->operation, ID(__len__)) == Ending::None)
        return result;
    if (Ending ending = endingOf(operands->operation, ID(__eq__)); result == NotImplemented || (ending == Ending::Length ? !result.isInt32() : ending > Ending::ImplementedBySubstitute && ending != Ending::Iterator && !result.isBoolean()))
        remember(callFrame->codeBlock(), profileOf(callFrame->codeBlock(), callFrame->bytecodeIndex()), { });
    return extractFromPool(unlessDeferred(conclude(operands->operation, wasSubstitute, { result }, operands->lhs, operands->rhs)));
}

static bool complete(JSValue result, bool wasSubstitute)
{
    CallFrame* callFrame = vm().topCallFrame;
    CallFrame* arguments = nullptr;
    JSValue completed = std::exchange(rt().completedResult, { });
    MarkedArgumentBuffer unmapped;
    auto keep = [&](VirtualRegister reg) { unmapped.appendWithCrashOnOverflow(callFrame->r(reg).jsValue()); };
    if (completed == Runtime::isToCome())
        return computeUsesForBytecodeIndexImpl(callFrame->currentVPC(), noCheckpoints, keep), rt().framesBeforeInstruction.append(callFrame), settleSlow(), rt().framesBeforeInstruction.removeFirst(callFrame);
    if (completed == Runtime::isStored())
        return computeDefsForBytecodeIndexImpl(0, callFrame->currentVPC(), noCheckpoints, keep), settleSlow(), completeInstruction(completed);
    if (auto instruction = callFrame->codeBlock()->instructions().at(callFrame->bytecodeIndex()); instruction->is<OpCall>()) {
        arguments = CallFrame::create(callFrame->registers() - instruction->as<OpCall>().m_argv);
        arguments->setArgumentCountIncludingThis(instruction->as<OpCall>().m_argc);
        arguments->uncheckedR(VirtualRegister(CallFrameSlot::callee)) = callFrame->r(instruction->as<OpCall>().m_callee);
    }
    result = !completed ? resultOfSpecialCall(callFrame, arguments, result, wasSubstitute) : completed == rt().dictSymbol ? JSValue() : completed;
    vm().topCallFrame = callFrame;
    arguments ? releaseArguments(arguments) : void(), settleSlow();
    return completeInstruction(result);
}
bool completeSpecialCall(JSValue result) { return complete(result, false); }
bool completeSubstituteCall(JSValue result) { return complete(result, true); }

} // namespace JSC::Py
