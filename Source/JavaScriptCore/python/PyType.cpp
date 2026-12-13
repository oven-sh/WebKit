#include "config.h"
#include "PyInterop.h"


namespace JSC::Py {

// Docstrings

static const char* findSignature(const char* name, const char* doc)
{
    if (!doc)
        return nullptr;
    if (const char* dot = strrchr(name, '.'))
        name = dot + 1;
    size_t length = strlen(name);
    return !strncmp(doc, name, length) && doc[length] == '(' ? doc + length : nullptr;
}

static const char* skipSignature(const char* doc)
{
    for (; doc && *doc && !(doc[0] == '\n' && doc[1] == '\n'); ++doc) {
        if (!strncmp(doc, ")\n--\n\n", 6))
            return doc + 6;
    }
    return nullptr;
}

JSValue docWithoutSignature(const char* name, const char* doc)
{
    if (const char* rest = skipSignature(findSignature(name, doc)))
        doc = rest;
    return doc && *doc ? JSValue(newStr(doc)) : None;
}

JSValue signatureFromDoc(const char* name, const char* doc)
{
    const char* start = findSignature(name, doc);
    const char* end = skipSignature(start);
    return end ? JSValue(newStr(std::string_view(start, end - 5))) : None;
}

// Names

const char* PyType::shortName() const
{
    const char* dot = strrchr(fullName, '.');
    return dot ? dot + 1 : fullName;
}

JSValue PyType::nameObject()
{
    if (!heapName)
        heapName = newStr(shortName());
    return heapName;
}

JSValue PyType::qualnameObject() { return qualname ? qualname.get() : nameObject(); }

JSValue PyType::moduleName()
{
    if (has(HeapType)) {
        JSValue result = TRY(dict()->find(ID(__module__)));
        return result ? result : attributeError("__module__");
    }
    return shortName() == fullName ? ID(builtins) : intern(newStr(std::string_view(fullName, shortName() - 1)));
}

JSString* PyType::fullyQualifiedName(char separator)
{
    if (!has(HeapType))
        return newStr(fullName);
    JSValue module = TRY(moduleName());
    if (isStr(module) && !equalStrings(asStr(module), ID(builtins)) && !equalStrings(asStr(module), ID(__main__)))
        return format("%U%c%U", module, separator, qualnameObject());
    return asStr(qualnameObject());
}

bool setName(PyType* type, JSValue name)
{
    CString text = TRY(utf8(name));
    if (strlen(text) != text.length())
        return valueError("type name must not contain null characters");
    type->ownedName = WTF::move(text);
    type->fullName = type->ownedName;
    type->heapName = name;
    return type->didChangeForC(), true;
}

static JSString* nameForRepr(PyType* type)
{
    JSValue module = type->moduleName();
    if (!module)
        clearError();
    if (module && isStr(module) && !equalStrings(asStr(module), ID(builtins)))
        return format("%U.%U", module, type->qualnameObject());
    return newStr(type->name());
}

// Lookup

static bool isInBaseChain(PyType* a, PyType* b)
{
    for (; a; a = a->base) {
        if (a == b)
            return true;
    }
    return b == ty().object;
}

Values PyType::order() { return mro ? mro->span() : Values { }; }
Values PyType::keptOrder() { return noted(mro.get()), order(); }
bool PyType::isSubtypeOfSlow(PyType* other)
{
    Values order = TRY_KEEPING_OR(return isInBaseChain(this, other), mro.get())->span();
    return std::ranges::contains(order, JSValue(other)) || (other->follows.get() && std::ranges::all_of(*other->bases.get(), [&](JSValue base) { return std::ranges::contains(order, base); }));
}

static void clearVersion(PyType* type, Vector<PyType*, 8>& cleared)
{
    type->setVersion(!TRY_VOID(type->version));
    for (PyType* subclass : type->liveSubclasses())
        clearVersion(subclass, cleared);
    cleared.append(type);
}

void PyType::modified(JSValue name)
{
    Vector<PyType*, 8> cleared;
    clearVersion(this, cleared);
    rt().epochOfPrototypes += rt().seesJavaScript && (!name || view(asStr(name)).startsWith("__"_s) || layout.classInfo == PySet::info());
    invalidateAttributeCaches(this, name);
    if (!name)
        didChangeForC();
    for (PyType* type : cleared)
        tellWatchers(WatchedTypes, 0, type);
}

bool assignVersion(PyType* type)
{
    if (type->version)
        return true;
    if (!type->has(Ready) || type->isUncacheable || !std::ranges::all_of(*type->bases, [](JSValue base) { return assignVersion(asType(base)); }))
        return false;
    type->setVersion(rt().nextTypeVersion++);
    return true;
}

JSValue PyType::findInMRO(JSValue name, bool* failed)
{
    Size nameHash = hash(name);
    if (PyTuple* order = nameHash && (mro || (!has(Readying) && base && !Departure::current() && !rt().isFindingType && ready(false))) ? mro.get() : nullptr; noted(order)) {
        Maybe result;
        for (JSValue base : *order) {
            result = asType(base)->dict()->find(name, *nameHash);
            if (!result || *result)
                break;
        }
        if (result)
            return *result;
    }
    clearError();
    if (failed)
        *failed = true;
    return { };
}

JSValue PyType::lookupSlow(JSValue name)
{
    if (!name.isString())
        return findInMRO(name);
    if (rt().nextTypeVersion > 0xfff00000) [[unlikely]] {
        Vector<PyType*, 8> cleared;
        clearVersion(ty().object, cleared);
        std::ranges::fill(rt().methodCache, Runtime::MethodCacheEntry { });
        rt().nextTypeVersion = 1;
    }
    assignVersion(this);
    unsigned usedVersion = version;
    StringImpl* impl = atomOf(as<JSString>(name));
    auto& entry = rt().methodCache[(usedVersion ^ (std::bit_cast<uintptr_t>(impl) >> 4)) % Runtime::methodCacheSize];
    if (entry.version == usedVersion && entry.name == impl)
        return entry.value;
    bool failed = false;
    PoolScope scope;
    JSValue result = findInMRO(name, &failed);
    if (usedVersion && !failed)
        entry = { usedVersion, impl, result };
    return result;
}

void PyType::setFlagsRecursively(unsigned long mask, unsigned long value)
{
    if (has(ImmutableType) || (flags & mask) == value)
        return;
    modified();
    flags = (flags & ~mask) | value;
    if (jsPrototype)
        updatePrototype(this);
    for (PyType* subclass : liveSubclasses())
        subclass->setFlagsRecursively(mask, value);
}

// The method resolution order

static JSValue className(JSValue cls)
{
    JSValue name = TRY(getOptionalAttr(cls, ID(__name__)));
    return name ? name : reprObject(cls);
}

static PyList* linearize(PyType* type)
{
    PyTuple* bases = asTuple(noted(type->bases));
    Vector<Values, 4> remaining;
    for (JSValue base : *bases) {
        if (!asType(base)->mro)
            return typeError("Cannot extend an incomplete type '%.100s'", asType(base));
        remaining.append(asType(base)->mro->span());
    }
    PyList* result = listOf(type);
    if (bases->size() == 1) {
        TRY(result->extend(remaining[0]));
        return result;
    }
    for (JSValue base : *bases) {
        if (std::ranges::count(*bases, base) > 1) {
            JSValue name = TRY(className(base));
            return isStr(name) ? typeError("duplicate base class %U", name) : typeError("duplicate base class");
        }
    }
    remaining.append(bases->span());
    while (true) {
        remaining.removeAllMatching([](Values list) { return list.empty(); });
        if (remaining.isEmpty())
            return std::stable_partition(result->data(), result->data() + result->size() - 1, [](JSValue base) { return !base.inherits<ObjectConstructor>(); }), result;
        auto hasToWait = [&](Values list, const JSValue* exceptForEnd = nullptr) { return std::ranges::any_of(remaining, [&](Values other) { return &other.back() != exceptForEnd && std::ranges::contains(other.subspan(1), list[0]); }); };
        if (auto mixin = std::ranges::find_if(remaining, [&](Values list) { return rt().seesJavaScript && standsIn(asType(list[0])) && hasToWait(list, &bases->span().back()); }); mixin != remaining.end()) {
            *mixin = mixin->subspan(1); // It holds up nothing.
            continue;
        }
        size_t index = remaining.findIf([&](Values list) { return !hasToWait(list); });
        if (index == notFound)
            break;
        JSValue candidate = remaining[index][0];
        TRY(result->append(candidate));
        for (Values& list : remaining)
            list = list.subspan(list[0] == candidate);
    }
    PyList* heads = newList();
    for (Values list : remaining)
        TRY(heads->append(list[0]));
    PyDict* unique = newDict();
    FOR_EACH(head, heads)
        TRY(unique->set(head, None));
    PyList* names = newList();
    for (auto [cls, unused] : *unique) {
        JSValue name = TRY(className(cls));
        TRY(names->append(isStr(name) ? name : STR("?")));
    }
    return typeError("Cannot create a consistent method resolution order (MRO) for bases %.932U", TRY(join(STR(", "), names)));
}

static bool shapeDiffers(PyType* a, PyType* b) { return a->basicSize != b->basicSize || a->itemSize != b->itemSize || a->layout.classInfo != b->layout.classInfo; }

static PyType* solidBase(PyType* type)
{
    PyType* base = type->base ? solidBase(type->base) : ty().object;
    bool isBare = type->layout.classInfo == PyNativeObject::info() && type->basicSize == sizeof(PyObject) && !type->itemSize;
    return !isBare && shapeDiffers(type, base) ? type : base;
}

static PyTuple* invokeMRO(PyType* type)
{
    if (PyList* order = type->follows && type->bases->size() > 1 ? listOf(type) : nullptr)
        return order->extend(type->bases->span()) ? order->toTuple() : nullptr;
    if (typeOf(type) == ty().type || type->isHidden)
        return toTuple(linearize(type));
    PyTuple* mro = properTypes(TRY(toTuple(applyRequiredSpecial(type, ID(mro), { }))));
    if (!mro->size())
        return typeError("type MRO must not be empty");
    PyType* solid = solidBase(type);
    for (JSValue base : *mro) {
        if (!isType(base))
            return typeError("%N.mro() returned a non-class ('%T')", type, base);
        if (!solid->isSubtypeOf(solidBase(asType(base))))
            return typeError("%N.mro() returned base with unsuitable layout ('%N')", type, base);
    }
    return mro;
}

static void setMRO(PyType* type, PyTuple* mro)
{
    type->mro = mro;
    type->involvesJS = rt().seesJavaScript && std::ranges::any_of(type->order(), [](JSValue base) { return asType(base)->isDefinedInJS || asType(base)->isVariant; });
    if (!isPrivate(type))
        lendClasses(type);
    findRestsOfOrder(type);
    if (type->jsPrototype)
        updatePrototype(type);
}
// False if mro() reentered and set it already.
static Truth updateMRO(PyType* type)
{
    PoolScope poolScope;
    PyTuple* old = type->mro;
    PyTuple* mro = TRY(invokeMRO(type));
    if (type->mro != old)
        return false;
    type->modified();
    setMRO(type, mro);
    auto isIrregular = [&](JSValue base) { return asType(base)->isUncacheable || !type->isSubtypeOf(asType(base)); };
    if ((typeOf(type) != ty().type && typeOf(type)->lookup(ID(mro)) != ty().type->lookup(ID(mro))) || std::ranges::any_of(*mro, isIrregular) || std::ranges::any_of(*type->bases, isIrregular))
        type->isUncacheable = true;
    return true;
}

bool finishProvisionalType(PyType*);
PyType* bestBase(PyTuple* bases, bool mayBeFinal)
{
    PyType* base = nullptr;
    PyType* winner = nullptr;
    for (JSValue item : *bases) {
        if (!isType(item))
            return typeError("bases must be types; got '%T'", item);
        TRY(asType(item)->has(Ready) || finishProvisionalType(asType(item)));
        if (!asType(item)->has(BaseType) && !mayBeFinal)
            return typeError("type '%.100s' is not an acceptable base type", asType(item));
        PyType* candidate = solidBase(asType(item));
        if (winner && winner->isSubtypeOf(candidate) && (winner != candidate || base->involvesJS || !(asType(item)->involvesJS || (rt().seesJavaScript && standsIn(base) && !standsIn(asType(item))))))
            continue;
        if (winner && !candidate->isSubtypeOf(winner))
            return typeError("multiple bases have instance lay-out conflict");
        winner = candidate;
        base = asType(item);
    }
    return base;
}

PyType* calculateMetaclass(PyType* winner, PyTuple* bases)
{
    for (JSValue base : *bases) {
        PyType* metatype = typeOf(base);
        if (winner->isSubtypeOf(metatype))
            continue;
        if (!metatype->isSubtypeOf(winner))
            return typeError("metaclass conflict: the metaclass of a derived class must be a (non-strict) subclass of the metaclasses of all its bases");
        winner = metatype;
    }
    return winner;
}

// Making types

static void inheritSlots(PyType* type, PyType* base, bool overridesHash)
{
    if (!type->tp_call && base->has(HaveVectorcall))
        type->flags |= HaveVectorcall;
    if (!type->tp_richcompare && !type->tp_hash && !overridesHash) {
        type->tp_richcompare = base->tp_richcompare;
        type->tp_hash = base->tp_hash;
    }
    for (unsigned i = 0; i < numberOfSlots; ++i) {
        SlotID id = static_cast<SlotID>(i);
        if (type->slot(id) || id == SlotID::tp_richcompare || id == SlotID::tp_hash || id == SlotID::tp_new || id == SlotID::tp_vectorcall)
            continue;
        if (id == SlotID::tp_getattro || id == SlotID::tp_setattro || !base->base || base->slot(id) != base->base->slot(id))
            type->slot(id) = base->slot(id);
    }
    if (base->tp_descr_get && type->tp_descr_get == base->tp_descr_get && type->has(ImmutableType))
        type->flags |= base->flags & MethodDescriptor;
    if (!type->has(Sequence | Mapping) && !(rt().seesJavaScript && type->isSubtypeOf(ty().bytearray) && isMixin(base)))
        type->flags |= base->flags & (Sequence | Mapping);
}

static void addToSubclasses(PyType* type)
{
    for (JSValue base : *type->bases) {
        auto& subclasses = asType(base)->subclasses;
        if (subclasses.size() == subclasses.capacity())
            subclasses.removeAllMatching([](auto& subclass) { return !subclass; });
        subclasses.append(Weak<JSObject>(type));
        if (std::exchange(asType(base)->hasNoSubclasses, false))
            asType(base)->modified();
    }
}

JSObject* PyType::allocateDefault(PyType* metatype)
{
    PyType* type = metatype ? makeWith<PyType>(metatype, rt().typeStructure, rt().typeExecutable) : makeCell<PyType>(rt().typeStructure, sizeof(PyType), rt().typeExecutable);
    type->metatype = metatype;
    return retain(type), release(type), type;
}

PyType* PyType::create(TypeSpec& spec)
{
    PoolScope scope;
    PyType* base = spec.base ? typeFromSpec(*spec.base) : nullptr;
    auto* type = static_cast<PyType*>(allocateDefault(ty().type));
    staticSlot(spec.slot) = immortal(type);
    type->spec = &spec;
    type->fullName = spec.name;
    type->flags = spec.flags | Ready;
    type->layout = spec.layout;
    type->basicSize = spec.basicSize;
    type->itemSize = spec.itemSize;
    type->sizeForC = std::max<ssize>(spec.basicSize, (spec.flags & BaseType) && !spec.itemSize ? spec.layout.classInfo->staticClassSize : 0);
    type->dictOffset = spec.dictOffset;
    type->weakListOffset = spec.weakListOffset;
    type->base = base;
    type->bases = base ? tupleOf(base) : emptyTuple();
    type->mro = newTuple(base ? base->mro->size() + 1 : 1);
    type->mro->set(0, type);
    spec.fillSlots(*type);
    if (base && !type->tp_new && !type->has(DisallowInstantiation))
        type->tp_new = base->tp_new;
    for (ssize i = 1; base; base = base->base) {
        type->mro->set(i++, base);
        inheritSlots(type, base, false);
    }
    if (!type->tp_hash)
        type->tp_hash = hashNotImplemented;
    addToSubclasses(type);
    return type;
}

PyDict* PyType::fillDict()
{
    PoolScope scope;
    PyDict* dict = newDict();
    dictIfFilled = dict;
    if (!spec)
        return dict;
    Slots own;
    spec->fillSlots(own);
    if (own.tp_new)
        addNewWrapper(this, dict);
    addOperators(this, dict, own);
    auto add = [&](const auto* defs) {
        for (; defs->name; ++defs)
            dict->set(intern(defs->name), newDescriptor(this, *defs));
    };
    add(spec->methods);
    add(spec->members);
    add(spec->getsets);
    auto addConstantsLast = makeScopeExit([&] { spec->addConstants(dict), dict->reportChanges(this); });
    if (!dict->get(ID(__doc__)))
        dict->set(ID(__doc__), newStrOrNone(spec->doc));
    if (own.tp_richcompare && !own.tp_hash)
        dict->setDefault(ID(__hash__), None);
    if (const char* dot = strrchr(spec->name, '.'); dot && has(HeapType))
        dict->setDefault(ID(__module__), newStr(std::string_view(spec->name, dot)));
    if (layout.classInfo == PyStructSequence::info())
        describeStructSequence(this, dict);
    return dict;
}

bool PyType::ready(bool isClassStatement, const ScopedLambda<bool()>& addDescriptors)
{
    PyDict* dict = this->dict();
    flags |= Readying;
    bool hasMRO = !!updateMRO(this);
    flags &= ~Readying;
    TRY(hasMRO);
    if (has(DisallowInstantiation))
        tp_new = nullptr;
    else if (tp_new)
        addNewWrapper(this, dict);
    else
        tp_new = base->tp_new;
    addOperators(this, dict, *this);
    TRY(addDescriptors());
    for (JSValue name : slotNames ? slotNames->span() : Values { })
        TRY(!!dict->setDefault(name, newSlotDescriptor(this, asStr(name))));
    TRY(!!dict->setDefault(ID(__doc__), docWithoutSignature(fullName, ownedDoc)));
    flags |= base->flags & (HaveGC | ManagedDict | ManagedWeakRef | MatchSelf | ItemsAtEnd | LongSubclass | ListSubclass | TupleSubclass | BytesSubclass | UnicodeSubclass | DictSubclass | BaseExceptionSubclass | TypeSubclass);
    for (auto field : { &PyType::basicSize, &PyType::itemSize, &PyType::weakListOffset, &PyType::dictOffset }) {
        if (!(this->*field))
            this->*field = base.get()->*field;
    }
    sizeForC = basicSize + base->sizeForC - base->basicSize;
    bool overridesHash = TRY(dict->contains(ID(__eq__))) || TRY(dict->contains(ID(__hash__)));
    for (JSValue ancestor : mro->span().subspan(1))
        inheritSlots(this, asType(ancestor), overridesHash);
    if (!tp_hash && !TRY(dict->contains(ID(__hash__)))) {
        TRY(dict->set(ID(__hash__), None));
        tp_hash = hashNotImplemented;
    }
    if (has(ManagedDict) && !itemSize)
        flags |= InlineValues;
    if (JSValue names = has(InlineValues) ? dict->get(ID(__static_attributes__)) : JSValue(); names && isTuple(names))
        staticAttributes = asTuple(names);
    if (isClassStatement)
        fixupSlots(this);
    flags |= Ready;
    dict->reportChanges(this);
    addToSubclasses(this);
    return didChangeForC(), true;
}

template<typename T> static const ClassInfo* infoOfOpaque()
{
    struct Opaque : T {
        static bool getOwnPropertySlotByIndex(JSObject* object, JSGlobalObject* global, unsigned index, PropertySlot& slot) { return JSView::getOwnPropertySlotByIndex(object, global, index, slot); }
    };
    static constinit const PyClassInfo info = { { T::cellName, parentClassInfo<PyObject::Base>, nullptr, nullptr, CREATE_METHOD_TABLE(Opaque) }, visitReferences<T>, nullptr, nullptr, nullptr, false };
    return &info;
}
Structure* PyType::makeInstanceStructure()
{
    unsigned inlineCapacity = 0;
    if (layout.classInfo == PyInstance::info() && mro) {
        inlineCapacity = (basicSize - 16) / 8;
        if (hasDict()) {
            HashSet<JSCell*> names;
            for (JSValue ancestor : *mro) {
                JSValue attributes = asType(ancestor)->slotsFollowDict ? asType(ancestor)->dict()->get(ID(__static_attributes__)) : JSValue();
                for (JSValue name : attributes && isTuple(attributes) ? asTuple(attributes)->span() : Values { }) {
                    if (name.isCell())
                        names.add(name.asCell());
                }
            }
            inlineCapacity += names.isEmpty() ? 4 : names.size();
        }
        inlineCapacity = std::min<unsigned>(roundUpToMultipleOf<2>(inlineCapacity), JSFinalObject::maxInlineCapacity);
    }
    bool isExact = spec && (!base || base->layout.classInfo != layout.classInfo);
    if ((hidesItems = hasSayInItems(this)) && layout.indexingType)
        structureIfMade = newStructure(TypeInfo(PyObjectType, JSView::structureFlags), has(ListSubclass) ? infoOfOpaque<PyList>() : layout.classInfo == PyTuple::info() ? infoOfOpaque<PyTuple>() : infoOfOpaque<PyStructSequence>());
    else
        structureIfMade = newStructure(TypeInfo(isExact ? layout.exactJSType : layout.derivedJSType, isTupleType(layout.derivedJSType) ? PyTuple::structureFlags : JSView::structureFlags), layout.classInfo, layout.indexingType, inlineCapacity);
    if (native && native->dictOffset)
        structureIfMade->setContainsReadOnlyProperties();
    if (!hasDict() && !slotNames && (has(TupleSubclass) || this == ty().frozenset || this == ty().bytes || this == ty().frozendict || this == ty().range))
        structureIfMade->setDidPreventExtensions(true);
    return structureIfMade;
}

Structure* PyType::newStructure(const TypeInfo& typeInfo, const ClassInfo* classInfo, IndexingType indexingType, unsigned inlineCapacity)
{
    Structure* result = Structure::create(Py::vm(), global(), prototypeOfInstances(this, typeInfo.type(), classInfo), typeInfo, classInfo, indexingType, inlineCapacity);
    return result->setPythonType(Py::vm(), this), result;
}

JSObject* PyInstance::allocateDefault(PyType* type)
{
    Structure* structure = type->instanceStructure();
    auto* object = makeCell<PyInstance>(structure, JSFinalObject::allocationSize(structure->inlineCapacity()));
    gcSafeZeroMemory(object->inlineStorageUnsafe(), structure->inlineCapacity() * sizeof(JSValue));
    return didAllocate(type, object);
}

JSValue genericNew(PyType* type, const Args&) { return type->allocate(); }

static Maybe builtinDictDescriptor(JSValue object)
{
    for (PyType* type = typeOf(object); type->base && !type->has(ManagedDict); type = type->base) {
        if (!type->hasDict() || type->has(HeapType))
            continue;
        JSValue descriptor = type->lookup(ID(__dict__));
        if (!descriptor || !isDataDescriptor(descriptor) || !typeOf(descriptor)->tp_descr_get)
            return typeError("this __dict__ descriptor does not support '%.200s' objects", object);
        return descriptor;
    }
    return JSValue();
}

static JSValue subtypeGetDict(JSValue object)
{
    JSValue descriptor = TRY(builtinDictDescriptor(object));
    return descriptor ? typeOf(descriptor)->tp_descr_get(descriptor, object, typeOf(object)) : genericGetDict(object);
}

static bool subtypeSetDict(JSValue object, JSValue value)
{
    JSValue descriptor = TRY(builtinDictDescriptor(object));
    return descriptor ? typeOf(descriptor)->tp_descr_set(descriptor, object, value) : genericSetDict(object, value ? value : newDict());
}

static JSValue subtypeGetWeakRef(JSValue object) { return !typeOf(object)->weakListOffset ? attributeError("This object has no __weakref__") : isType(object) && asType(object)->has(StaticBuiltin) ? None : firstWeakRefTo(object); }

static constexpr GetSetDef subtypeDictDef { "__dict__", subtypeGetDict, subtypeSetDict, "dictionary for instance variables" };
static constexpr GetSetDef subtypeWeakRefDef { "__weakref__", subtypeGetWeakRef, nullptr, "list of weak references to the object" };

static JSValue processSlots(JSString* className, PyTuple* bases, PyType* base, PyDict* dict, PyList* ofSubclasses, bool& addDict, bool& addWeak)
{
    bool mayAddDict = !base->dictOffset;
    bool mayAddWeak = !base->weakListOffset;
    JSValue declared = TRY(dict->find(ID(__slots__)));
    if (!declared) {
        addDict = mayAddDict;
        addWeak = mayAddWeak && !base->itemSize;
        return None;
    }
    PyTuple* slots = TRY(isStr(declared) ? tupleOf(declared) : toTuple(declared));
    for (JSValue name : *slots) {
        if (!isStr(name))
            return typeError("__slots__ items must be strings, not '%.200s'", name);
        if (!isIdentifier(asStr(name)))
            return typeError("__slots__ must be identifiers");
        if (equalStrings(asStr(name), ID(__dict__)) && (!mayAddDict || std::exchange(addDict, true)))
            return typeError("__dict__ slot disallowed: we already got one");
        if (equalStrings(asStr(name), ID(__weakref__)) && (!mayAddWeak || std::exchange(addWeak, true)))
            return typeError("__weakref__ slot disallowed: we already got one");
    }
    PyList* names = newList();
    for (JSValue slot : *slots) {
        if (equalStrings(asStr(slot), ID(__dict__)) || equalStrings(asStr(slot), ID(__weakref__)))
            continue;
        JSString* name = intern(TRY(mangle(className, asStr(slot))));
        slot = slot.isString() || !equalStrings(name, asStr(slot)) ? name : slot;
        if (TRY(names->append(slot)); TRY(dict->contains(slot)) && name != ID(__qualname__) && name != ID(__classcell__) && name != ID(__classdictcell__))
            return valueError("%R in __slots__ conflicts with class variable", slot);
    }
    TRY(names->sort());
    for (ssize i = 0; i < names->size(); ++i)
        names->at(i).isString() || (ofSubclasses->insert(0, names->at(i)), names->set(i, intern(asStr(names->at(i)))), true);
    ofSubclasses->reverse();
    for (JSValue other : *bases) {
        addDict |= mayAddDict && asType(other)->dictOffset;
        addWeak |= mayAddWeak && asType(other)->weakListOffset;
    }
    return names->size() ? names->toTuple() : None;
}

static bool fillCell(PyDict* dict, JSString* name, JSValue value)
{
    PoolScope poolScope;
    JSValue cell = TRY(dict->find(name));
    if (!cell)
        return true;
    if (!isExactly(cell, ty().cell))
        return typeError("%U must be a nonlocal cell, not %.200R", name, typeOf(cell));
    as<PyCell>(cell)->value = value;
    return dict->remove(name);
}

PyType* newRestOfOrder(PyType* follows, PyTuple* classes)
{
    PyType* base = TRY(bestBase(classes, true));
    PyType* type = TRY(allocateAs<PyType>(ty().type));
    type->flags = HeapType | HaveGC | ImmutableType | DisallowInstantiation;
    type->isHidden = true;
    type->follows = follows, type->bases = classes, type->base = base, type->layout = base->layout, type->native = base->native, type->dictIfFilled = newDict();
    TRY(setName(type, type->qualname = base->nameObject()) && type->ready(true));
    return type->dict()->clear(), type->modified(), type;
}
static JSValue newClass(PyType* metatype, const Args&, bool isHidden);
static JSValue typeNew(PyType* metatype, const Args& args) { return newClass(metatype, args, false); }
PyType* newHiddenType(JSValue name, PyTuple* bases, PyDict* dict) { return asType(TRY(dict->setDefault(ID(__module__), ID(js)) ? newClass(ty().type, { name, bases, dict }, true) : JSValue())); }
static JSValue newClass(PyType* metatype, const Args& args, bool isHidden)
{
    TRY(checkParseTuple("type.__new__", args.positional(), 3, 3));
    if (!isStr(args[0]))
        return typeError("type.__new__() argument 1 must be str, not %s", nameOfTypeOrNone(args[0]));
    if (!isTuple(args[1]))
        return typeError("type.__new__() argument 2 must be tuple, not %s", nameOfTypeOrNone(args[1]));
    if (!isAnyDict(args[2]))
        return typeError("type.__new__() argument 3 must be dict or frozendict, not %T", args[2]);
    PyTuple* bases = asTuple(args[1]);
    PyType* base = ty().object;
    if (bases->size()) {
        for (JSValue item : *bases) {
            if (!isType(item) && !isConstructorOfJS(item) && TRY(hasAttr(item, ID(__mro_entries__))))
                return typeError("type() doesn't support MRO entry resolution; use types.new_class()");
        }
        if (std::ranges::any_of(*bases, isForeign) && !(bases = TRY(resolveBases(bases)))->size())
            bases = tupleOf(base);
        PyType* winner = TRY(calculateMetaclass(metatype, bases));
        if (isHidden ? !!winner->native : winner != metatype && winner->tp_new != typeNew)
            return winner->tp_new && !isHidden ? winner->tp_new(winner, args) : typeError("cannot create '%.400s' instances", winner);
        metatype = winner;
        base = TRY(bestBase(bases, isHidden));
    } else
        bases = tupleOf(base);

    PyDict* dict = TRY(asDict(args[2])->copy());
    bool addDict = false;
    bool addWeak = false;
    PyList* kept = newList();
    PyTuple* slotNames = asOrNull<PyTuple>(TRY(processSlots(asStr(args[0]), bases, base, dict, kept, addDict, addWeak)));
    PyType* type = TRY(allocateAs<PyType>(metatype));
    type->flags = HeapType | HaveGC | (base->flags & BaseType);
    type->isHidden = isHidden;
    type->bases = bases;
    type->base = base;
    type->layout = base->layout;
    type->native = base->native;
    type->dictIfFilled = dict;
    type->slotNames = slotNames, type->slotNamesOfSubclasses = kept->size() ? kept : nullptr;
    TRY(setName(type, args[0]));
    if (PyDict* globals = TRY(dict->contains(ID(__module__))) ? nullptr : shownGlobals()) {
        if (JSValue module = TRY(globals->find(ID(__name__))))
            TRY(dict->set(ID(__module__), module));
    }
    type->isPartOfSupport = rt().seesJavaScript && dict->get(ID(__module__)) == ID(js) && (isHidden || rt().isUnobserved || (frameInfoAt() && isPartOfSupport(frameInfoAt()->function)));
    JSValue qualname = TRY(dict->pop(ID(__qualname__)));
    if (qualname && !isStr(qualname))
        return typeError("type __qualname__ must be a str, not %s", qualname);
    type->qualname = qualname ? qualname : args[0];
    if (JSValue doc = TRY(dict->find(ID(__doc__))); doc && isStr(doc)) {
        // Only __text_signature__ looks at it.
        if (StringView text = view(asStr(doc)); !text.is8Bit() || text.contains(")\n--\n\n"_s))
            type->ownedDoc = TRY(utf8(doc));
    }
    for (JSString* name : { ID(__new__), ID(__init_subclass__), ID(__class_getitem__) }) {
        if (JSValue function = TRY(dict->find(name)); function && (isFunction(function) || takesSelf(function)))
            TRY(dict->set(name, name == ID(__new__) ? newStaticMethod(function) : newClassMethod(function)));
    }
    if (slotNames && base->itemSize && !base->has(TupleSubclass))
        return typeError("arbitrary __slots__ not supported for subtype of '%s'", base);
    type->basicSize = base->basicSize + (slotNames ? slotNames->size() * 8 : 0);
    type->itemSize = base->itemSize;
    if (addDict) {
        type->flags |= ManagedDict;
        type->dictOffset = -1;
        TRY(!!dict->setDefault(ID(__dict__), LAZY(newDescriptor(ty().object, subtypeDictDef))));
    }
    if (addWeak) {
        type->flags |= ManagedWeakRef;
        type->weakListOffset = -32;
        TRY(!!dict->setDefault(ID(__weakref__), LAZY(newDescriptor(ty().object, subtypeWeakRefDef))));
    }
    TRY((!rt().seesJavaScript || adoptClass(type)) && fillCell(dict, ID(__classcell__), type) && fillCell(dict, ID(__classdictcell__), dict));
    if (TRY(type->ready(true)) && isHidden)
        return type;

    for (auto [key, value] : *dict) {
        if (!isStr(key)) {
            TRY(warn(ty().RuntimeWarning, format("non-string key in the __dict__ of class %.200s", type)));
            break;
        }
    }
    PyDict* members = TRY(dict->copy());
    TRY(!type->isDefinedInJS || publishMembers(type));
    for (auto [key, value] : *members) {
        JSValue setNameMethod = TRY(lookupSpecial(value, ID(__set_name__)));
        if (setNameMethod && !callOnce(setNameMethod, type, key))
            return noteError("Error calling __set_name__ on '%.100s' instance %R in '%.100s'", value, key, type);
    }
    TRY(!!apply(TRY(superLookup(type, type, ID(__init_subclass__))), args.onlyKeywords()));
    return type;
}

PyType* newHeapType(const char* qualifiedName, Values bases, PyDict* dict)
{
    const char* dot = strrchr(qualifiedName, '.');
    if (!dict)
        dict = newDict();
    TRY(!!dict->setDefault(ID(__module__), newStr(std::string_view(qualifiedName, dot))));
    return asType(TRY(call(ty().type, newStr(dot + 1), newTuple(bases), dict)));
}

extern TypeSpec filter_spec, map_spec, reversed_spec;
static bool isCalledWithVector(PyType* type)
{
    return type->tp_vectorcall || (type->spec && !type->has(HeapType) && type->tp_init == ty().BaseException->tp_init && type != ty().MemoryError)
        || std::ranges::contains(std::array { ty().bool_, ty().dict, TYPE(filter), ty().float_, ty().frozenset, ty().list, TYPE(map), TYPE(reversed), ty().set, ty().tuple, ty().type }, type);
}

JSValue typeCall(JSValue self, const Args& args)
{
    PyType* type = asType(self);
    TRY(!args.keywords || !rt().keywordsMayBeAnything || !isCalledWithVector(type) || args.checkKeywords());
    if (type->tp_vectorcall)
        return type->tp_vectorcall(type, args);
    return type != ty().type || args.size() != 1 || noKeywords("type", args) ? typeCallThroughSlots(type, args) : JSValue();
}

JSValue typeCallThroughSlots(PyType* type, const Args& args)
{
    if (type == ty().type && args.size() != 3)
        return args.size() == 1 && !args.keywords ? shownTypeOf(args[0]) : typeError("type() takes 1 or 3 arguments");
    if (JSValue result = type->involvesJS ? TRY(constructWithJS(type, args)) : JSValue()) [[unlikely]]
        return result;
    if (!type->triedToConstructDirectly)
        type->tryToConstructDirectly();
    if (!type->isHostFunction())
        return callFunction(type->function, None, args, type);
    if (!type->tp_new)
        return typeError("cannot create '%s' instances", type);
    return initializeInstance(type, TRY(type->tp_new(type, args)), args);
}

JSValue initializeInstance(PyType* type, JSValue object, const Args& args)
{
    PyType* actual = typeOf(object);
    TRY(!actual->isSubtypeOf(type) || !actual->tp_init || actual->tp_init(object, args));
    return actual->involvesJS ? successorOf(object) : object;
}

// Changing __class__ and __bases__

extern TypeSpec tzinfo_spec;
static bool isCompatibleForAssignment(PyType* original, PyType* newType, const char* attribute, bool isSettingClass)
{
    PyType* oldType = isSettingClass ? original : original->base.get();
    auto isBare = [](PyType* type) { return solidBase(type) == ty().object && !type->native; };
    if ((derivesFromObjectOfJS(newType) || derivesFromObjectOfJS(oldType)) && isBare(newType) && isBare(oldType) && original->hasDict() && (newType->hasDict() || !isSettingClass))
        return true;
    if (isSettingClass && newType->has(HaveGC) != oldType->has(HaveGC))
        return typeError("%s assignment: '%s' deallocator differs from '%s'", attribute, newType, oldType);
    auto layoutRoot = [](PyType* type) {
        while (type->base && !shapeDiffers(type, type->base) && (type->slotsFollowDict || type->has(BaseExceptionSubclass) || type->spec == &tzinfo_spec || (type->native && !hasOwnDeallocator(type))))
            type = type->base;
        return type;
    };
    auto sameSlotsAdded = [](PyType* a, PyType* b) {
        ssize size = a->base->basicSize;
        if (!a->slotsFollowDict || !b->slotsFollowDict)
            return false;
        if (a->slotNames && b->slotNames) {
            if (!std::ranges::equal(*a->slotNames, *b->slotNames))
                return false;
            size += 8 * a->slotNames->size();
        }
        return size == a->basicSize && size == b->basicSize;
    };
    constexpr unsigned long mask = HaveGC | InlineValues | ManagedDict | ManagedWeakRef;
    PyType* newRoot = layoutRoot(newType);
    PyType* oldRoot = layoutRoot(oldType);
    if ((isSettingClass ? (original->flags ^ newType->flags) & mask : ~original->flags & newType->flags & mask)
        || ((isSettingClass || newType->dictOffset) && original->dictOffset != newType->dictOffset)
        || ((isSettingClass || newType->weakListOffset) && original->weakListOffset != newType->weakListOffset)
        || (newRoot != oldRoot && (newRoot->base != oldRoot->base || !sameSlotsAdded(newRoot, oldRoot))))
        return typeError("%s assignment: '%s' object layout differs from '%s'", attribute, newType, oldType);
    return true;
}

static bool checkSetSpecial(PyType* type, JSValue value, const char* name)
{
    if (!value)
        return typeError("cannot delete '%s' attribute of type '%s'", name, type);
    if (type->has(ImmutableType))
        return typeError("cannot set '%s' attribute of immutable type '%s'", name, type);
    return AUDIT("object.__setattr__", type, newStr(name), value);
}

static bool updateMROHierarchy(PyType* type, PyList* undo)
{
    PoolScope poolScope;
    JSValue old = noted(type->mro);
    if (!TRY(updateMRO(type)))
        return true;
    TRY(undo->append(tupleOf(type, type->mro, orNone(old))));
    PyList* subclasses = newList();
    for (PyType* subclass : type->liveSubclasses())
        TRY(subclasses->append(subclass));
    FOR_EACH(subclass, subclasses)
        TRY(updateMROHierarchy(asType(subclass), undo));
    return true;
}

PY_TYPE(type, "type", PyType, object)
USE_SLOT(type, tp_new, typeNew)
USE_SLOT(type, tp_call, typeCall)
USE_SLOT(type, tp_getattro, typeGetAttr)
USE_SLOT(type, nb_or, unionOf)
MEMBER(type, __basicsize__, sizeForC)
MEMBER(type, __itemsize__, itemSize)
MEMBER(type, __flags__, flags)
MEMBER(type, __weakrefoffset__, weakListOffset)
GETTER(type, __base__)(PyType* type) { return orNone(type->base); }
MEMBER(type, __dictoffset__, dictOffset)

INIT(type)(JSValue, const Args& args)
{
    if (args.keywords && args.size() == 1)
        return typeError("type.__init__() takes no keyword arguments");
    return args.size() == 1 || args.size() == 3 || typeError("type.__init__() takes 1 or 3 arguments");
}

SLOT(type, tp_repr)(JSValue type) { return asType(type)->name() ? format("<class '%U'>", TRY(nameForRepr(asType(type)))) : format("<class at %p>", type); }

JSValue typeFindAttr(PyType* type, JSValue name, bool suppress)
{
    if (!isStr(name))
        return typeError("attribute name must be string, not '%.200s'", name);
    PyType* metatype = typeOf(type);
    JSValue metaAttribute = noted(metatype->lookup(name));
    TernarySlot metaGet = metaAttribute ? typeOf(metaAttribute)->tp_descr_get : nullptr;
    if (metaGet && isDataDescriptor(metaAttribute))
        return metaGet(metaAttribute, type, metatype);
    if (JSValue property = rt().seesJavaScript ? TRY(staticProperty(type, name)) : JSValue()) [[unlikely]]
        return property;
    if (JSValue attribute = type->lookup(name)) {
        auto get = typeOf(attribute)->tp_descr_get;
        return get ? get(attribute, { }, type) : attribute;
    }
    if (metaGet)
        return metaGet(metaAttribute, type, metatype);
    if (!metaAttribute && type->involvesJS)
        metaAttribute = TRY(lastResort(type, name));
    return metaAttribute || suppress ? metaAttribute : attributeError("type object '%.100s' has no attribute '%U'", type, name);
}

JSValue typeGetAttr(JSValue type, JSValue name) { return typeFindAttr(asType(type), name, false); }

static bool setInDict(PyType* type, JSString* name, JSValue value) { return type->dict()->set(name, value); }
static Maybe popFromDict(PyType* type, JSString* name)
{
    Maybe result = type->dict()->pop(name);
    if (result && !*result)
        type->modified(name);
    return result;
}

SLOT(type, tp_setattro)(JSValue self, JSValue nameObject, JSValue value)
{
    PyType* type = asType(self);
    if (type->has(ImmutableType))
        return typeError("cannot set %R attribute of immutable type '%s'", nameObject, type);
    if (!isStr(nameObject))
        return typeError("attribute name must be string, not '%.200s'", nameObject);
    JSString* name = intern(asStr(nameObject));
    if (JSValue descriptor = typeOf(type)->lookup(name); descriptor && isDataDescriptor(descriptor))
        return typeOf(descriptor)->tp_descr_set(descriptor, type, value);
    return setMember(type, name, value);
}
bool setMember(PyType* type, JSString* name, JSValue value)
{
    if (type->isDefinedInJS ? TRY(setInForeignClass(type, name, value)) : type->dict()->isGuarded() && TRY(setConcealedAttr(type, name, value)))
        return true;
    if (value)
        TRY(setInDict(type, name, value));
    else if (!TRY(popFromDict(type, name))) {
        attributeError("type object '%.50s' has no attribute '%U'", type, name);
        return setAttributeErrorContext(type, name);
    }
    return updateSlot(type, name), !rt().seesJavaScript || uncover(type, name);
}

static JSValue bindToType(PyType* type, JSValue value)
{
    auto get = typeOf(value)->tp_descr_get;
    return get ? get(value, { }, type) : value;
}

GETTER(type, __name__)(PyType* type) { return type->nameObject(); }
SETTER(type, __name__)(PyType* type, JSValue value)
{
    TRY(checkSetSpecial(type, value, "__name__"));
    type->qualname = type->qualnameObject();
    return isStr(value) ? setName(type, value) && (!type->isDefinedInJS || publishName(type)) : typeError("can only assign string to %s.__name__, not '%s'", type, value);
}

GETTER(type, __qualname__)(PyType* type) { return type->qualnameObject(); }
SETTER(type, __qualname__)(PyType* type, JSValue value)
{
    TRY(checkSetSpecial(type, value, "__qualname__"));
    if (!isStr(value))
        return typeError("can only assign string to %s.__qualname__, not '%s'", type, value);
    type->qualname = value;
    return type->didChangeForC(), true;
}

GETTER(type, __module__)(PyType* type) { return type->moduleName(); }
SETTER(type, __module__)(PyType* type, JSValue value) { return checkSetSpecial(type, value, "__module__") && SUCCEEDS(popFromDict(type, ID(__firstlineno__))) && setInDict(type, ID(__module__), value); }

GETTER(type, __abstractmethods__)(PyType* type)
{
    JSValue result = type == ty().type ? JSValue() : TRY(type->dict()->find(ID(__abstractmethods__)));
    return result ? result : raiseObject(ty().AttributeError, ID(__abstractmethods__));
}
SETTER(type, __abstractmethods__)(PyType* type, JSValue value)
{
    bool isAbstract = value && TRY(isTrue(value));
    if (value)
        TRY(setInDict(type, ID(__abstractmethods__), value));
    else if (!TRY(popFromDict(type, ID(__abstractmethods__))))
        return raiseObject(ty().AttributeError, ID(__abstractmethods__));
    type->flags = (type->flags & ~IsAbstract) | (isAbstract ? IsAbstract : 0);
    return type->didChangeForC(), true;
}

GETTER(type, __mro__)(PyType* type) { return orNone(type->mro); }
GETTER(type, __dict__)(PyType* type) { return viewOfDict(type); }
GETTER(type, __bases__)(PyType* type) { return orNone(type->bases); }
SETTER(type, __bases__)(PyType* type, JSValue value)
{
    TRY(checkSetSpecial(type, value, "__bases__"));
    if (!isTuple(value))
        return typeError("can only assign tuple to %s.__bases__, not %s", type, value);
    PyTuple* newBases = properTypes(asTuple(value));
    if (!newBases->size())
        return typeError("can only assign non-empty tuple to %s.__bases__, not ()", type);
    for (JSValue base : *newBases) {
        if (!isType(base))
            return typeError("%s.__bases__ must be tuple of classes, not '%s'", type, base);
        if (asType(base)->isSubtypeOf(type) || (asType(base)->mro && isInBaseChain(asType(base), type)))
            return typeError("a __bases__ item causes an inheritance cycle");
    }
    return (type->isDefinedInJS && TRY(isCompatibleForAssignment(type, TRY(bestBase(newBases)), "__bases__", false)) && TRY(setBasesOfForeignClass(type, newBases))) || assignBases(type, newBases);
}
bool assignBases(PyType* type, PyTuple* newBases)
{
    PyType* newBase = TRY(bestBase(newBases));
    TRY(isCompatibleForAssignment(type, newBase, "__bases__", false));
    PyTuple* oldBases = type->bases.exchange(newBases);
    PyType* oldBase = type->base.exchange(newBase);
    PyList* undo = newList();
    if (isPrivate(type) ? void() : lendClasses(type); !updateMROHierarchy(type, undo)) {
        if (type->bases == newBases)
            type->bases = oldBases, type->base = oldBase;
        ErrorSaver saver;
        for (JSValue item : undo->span() | std::views::reverse) {
            if (PyType* cls = asType(asTuple(item)->at(0)); cls->mro == asTuple(item)->at(1))
                setMRO(cls, asOrNull<PyTuple>(asTuple(item)->at(2)));
        }
        for (JSValue item : undo->span())
            findRestsOfOrder(asType(asTuple(item)->at(0)));
        type->modified();
        return false;
    }
    if (type->bases == newBases) {
        for (PyTuple* bases : { oldBases, newBases }) {
            for (JSValue base : *bases)
                asType(base)->subclasses.removeAllMatching([&](auto& subclass) { return subclass.get() == type; });
        }
        addToSubclasses(type);
        updateAllSlots(type);
        type->modified();
    }
    return true;
}

GETTER(type, __doc__)(PyType* type)
{
    if (!type->has(HeapType) && type->spec && type->spec->doc)
        return newStr(type->spec->doc);
    if (const char* doc = type->has(HeapType) || type->spec ? nullptr : docOfNative(type))
        return docWithoutSignature(type->name(), doc);
    JSValue doc = TRY(type->dict()->find(ID(__doc__)));
    return doc ? bindToType(type, doc) : None;
}
SETTER(type, __doc__)(PyType* type, JSValue value) { return checkSetSpecial(type, value, "__doc__") && setInDict(type, ID(__doc__), value); }
GETTER(type, __text_signature__)(PyType* type) { return type->spec ? newStrOrNone(type->spec->signature) : signatureFromDoc(type->name(), type->has(HeapType) ? type->ownedDoc.data() : docOfNative(type)); }

static Maybe findEither(PyType* type, JSString* name, JSString* otherName)
{
    if (!type->has(HeapType))
        return attributeError("type object '%s' has no attribute '%U'", type, name);
    JSValue result = TRY(type->dict()->find(name));
    if (!result)
        result = TRY(type->dict()->find(otherName));
    return result ? TRY(bindToType(type, result)) : result;
}

GETTER(type, __annotate__)(PyType* type)
{
    JSValue result = TRY(findEither(type, ID(__annotate__), ID(__annotate_func__)));
    return result ? result : noneIf(setInDict(type, ID(__annotate_func__), None));
}
SETTER(type, __annotate__)(PyType* type, JSValue value)
{
    if (!value)
        return typeError("cannot delete __annotate__ attribute");
    if (type->has(ImmutableType))
        return typeError("cannot set '__annotate__' attribute of immutable type '%s'", type);
    if (!isNone(value) && !isCallable(value))
        return typeError("__annotate__ must be callable or None");
    return setInDict(type, ID(__annotate_func__), value) && (isNone(value) || popFromDict(type, ID(__annotations_cache__)));
}

GETTER(type, __annotations__)(PyType* type)
{
    if (JSValue result = TRY(findEither(type, ID(__annotations__), ID(__annotations_cache__))))
        return result;
    JSValue annotate = TRY(getAttr(type, ID(__annotate__)));
    JSValue annotations = TRY(isCallable(annotate) ? callOnce(annotate, pyInt(1)) : newDict());
    if (!isDict(annotations))
        return typeError("__annotate__() must return a dict, not %T", annotations);
    TRY(setInDict(type, ID(__annotations_cache__), annotations));
    return annotations;
}
SETTER(type, __annotations__)(PyType* type, JSValue value)
{
    if (type->has(ImmutableType))
        return typeError("cannot set '__annotations__' attribute of immutable type '%s'", type);
    bool isExplicit = TRY(type->dict()->contains(ID(__annotations__)));
    JSString* key = isExplicit ? ID(__annotations__) : ID(__annotations_cache__);
    if (value)
        TRY(setInDict(type, key, value));
    else if (!SUCCEEDS(TRY(popFromDict(type, key))))
        return attributeError("__annotations__");
    return (!isExplicit || SUCCEEDS(popFromDict(type, ID(__annotations_cache__)))) && SUCCEEDS(popFromDict(type, ID(__annotate_func__))) && SUCCEEDS(popFromDict(type, ID(__annotate__)));
}

GETTER(type, __type_params__)(PyType* type)
{
    JSValue result = type == ty().type ? JSValue() : TRY(type->dict()->find(ID(__type_params__)));
    return result ? result : emptyTuple();
}
SETTER(type, __type_params__)(PyType* type, JSValue value) { return checkSetSpecial(type, value, "__type_params__") && setInDict(type, ID(__type_params__), value); }

static bool mergeClassDict(PyDict* dict, JSValue cls)
{
    TRY(checkStack(" in __dir__"));
    if (Held classDict = OWN(TRY(getOptionalAttr(cls, ID(__dict__)))))
        TRY(dict->merge(classDict));
    if (JSValue bases = TRY(getOptionalAttr(cls, ID(__bases__)))) {
        for (ssize i = 0, n = TRY(sequenceLength(bases)); i < n; ++i)
            TRY(mergeClassDict(dict, TRY(sequenceItem(bases, i))));
    }
    return true;
}

DEF(type, mro)(PyType* type) { return linearize(type); }
#define PY_STATIC_TYPE(name) extern TypeSpec name##_spec;
#include "PyBuiltinModules.inc"
#undef PY_STATIC_TYPE
DEF(type, __subclasses__)(PyType* type)
{
#define PY_STATIC_TYPE(name) &name##_spec,
    static constexpr TypeSpec* lazilyMade[] = {
#include "PyBuiltinModules.inc"
    };
    for (TypeSpec* spec : lazilyMade)
        spec->base == type->spec && typeFromSpec(*spec);
    PyList* result = newList();
    for (bool isStatic : { true, false }) {
        for (PyType* subclass : type->liveSubclasses())
            TRY(subclass->has(StaticBuiltin) != isStatic || subclass->isHidden || (subclass->spec && !subclass->has(HeapType | StaticBuiltin) && !strchr(subclass->name(), '.')) || result->append(subclass));
    }
    return result;
}
CLASSMETHOD(type, __prepare__)(JSValue, const Args&) { return newDict(); }
DEF(type, __instancecheck__)(JSValue type, JSValue instance) { return pyBool(realIsInstance(instance, type)); }
DEF(type, __subclasscheck__)(JSValue type, JSValue subclass) { return pyBool(realIsSubclass(subclass, type)); }
DEF(type, __dir__)(JSValue type)
{
    PyDict* dict = newDict();
    TRY(mergeClassDict(dict, type) && addForeignNames(type, dict));
    return dict->keys();
}
DEF(type, __sizeof__)(PyType* self) { return pyInt(!self->has(HeapType) ? 424 : ty().type->sizeForC + self->has(ManagedDict) * 768); }

PY_TYPE(object, "object", PyInstance, object)
USE_SLOT(object, tp_new, objectNew)
USE_SLOT(object, tp_init, objectInit)
USE_SLOT(object, tp_hash, identityHash)
USE_SLOT(object, tp_richcompare, objectRichCompare)

bool objectInit(JSValue self, const Args& args)
{
    if (args.isEmpty())
        return true;
    PyType* type = shownTypeOf(self);
    if (type->tp_init != objectInit)
        return typeError("object.__init__() takes exactly one argument (the instance to initialize)");
    return type->tp_new != objectNew || typeError("%.200s.__init__() takes exactly one argument (the instance to initialize)", type);
}

JSValue objectNew(PyType* type, const Args& args)
{
    if (!args.isEmpty()) {
        if (type->tp_new != objectNew)
            return typeError("object.__new__() takes exactly one argument (the type to instantiate)");
        if (type->tp_init == objectInit)
            return typeError("%.200s() takes no arguments", type);
    }
    if (type->has(IsAbstract)) {
        PyList* methods = TRY(toList(type_get___abstractmethods__(type)));
        TRY(methods->sort());
        return typeError("Can't instantiate abstract class %s without an implementation for abstract method%s '%U'", type, methods->size() > 1 ? "s" : "", TRY(join(STR("', '"), methods)));
    }
    return type->allocate();
}

SLOT(object, tp_repr)(JSValue self) { return format("<%U object at %p>", TRY(nameForRepr(shownTypeOf(self))), identityOf(self)); }
SLOT(object, tp_str)(JSValue self) { return typeOf(self)->tp_repr ? typeOf(self)->tp_repr(self) : object_tp_repr(self); }

JSValue objectRichCompare(JSValue self, JSValue other, CompareOp op)
{
    if (op == EQ)
        return isSameObject(self, other) ? True : NotImplemented;
    if (op != NE || !typeOf(self)->tp_richcompare)
        return NotImplemented;
    JSValue result = TRY(typeOf(self)->tp_richcompare(self, other, EQ));
    return result == NotImplemented ? result : pyBool(!TRY(isTrue(result)));
}

GETTER(object, __class__)(JSValue self) { return shownTypeOf(self); }
SETTER(object, __class__)(JSValue self, JSValue value)
{
    if (!value)
        return typeError("can't delete __class__ attribute");
    if (!isType(value))
        return typeError("__class__ must be set to a class, not '%s' object", value);
    TRY(AUDIT("object.__setattr__", self, ID(__class__), value));
    PyType* newType = asType(value);
    PyType* oldType = typeOf(self);
    TRY(!self.isObject() || mayChange(asObject(self), { }, Change::Add));
    if (!(newType->isSubtypeOf(ty().module) && oldType->isSubtypeOf(ty().module)) && std::ranges::any_of(std::array { newType, oldType }, [](PyType* type) { return type->has(ImmutableType) && !type->isDefinedInJS; }))
        return typeError("__class__ assignment only supported for mutable types or ModuleType subclasses");
    return isCompatibleForAssignment(oldType, newType, "__class__", true) && setClass(asObject(self), newType);
}
bool setClass(JSObject* object, PyType* newType)
{
    PoolScope poolScope;
    PyType* oldType = typeOf(object);
    if (object->type() == PyStandInType)
        willChangeClass(as<PyStandIn>(object), newType);
    if (isType(object)) {
        asType(object)->metatype = newType;
        asType(object)->metatypeDidChange();
    } else if (isForeign(object))
        return newType == oldType || setClassOfForeign(object, newType);
    else if (newType != oldType && oldType->structureWithDict == object->structure()) {
        DeferredStructureTransitionWatchpointFire deferred(vm(), object->structure());
        object->structure()->didAbandonForPython(&deferred);
        object->setStructure(vm(), structureWithDict(newType));
    } else if (JSValue prototype = newType != oldType ? prototypeOfInstances(newType, object->type(), object->classInfo()) : JSValue())
        object->setPrototypeDirect(vm(), object->mayBePrototype() && leadsTo(prototype, object) ? jsNull() : prototype, newType);
    if (newType->instanceStructure(), newType->hidesItems)
        hideItems(object);
    if (!isPrivate(object))
        lendClasses(object);
    if (oldType->tp_descr_get != newType->tp_descr_get || oldType->tp_descr_set != newType->tp_descr_set || newType->changesOfInstances)
        descriptorsWillChange(oldType);
    newType->hasInstancesInClasses |= oldType->hasInstancesInClasses;
    if (!oldType->tp_finalize && newType->tp_finalize)
        watch(object);
    countInstances(newType, 1), countInstances(oldType, -1);
    rt().owners.didBecomeInstance(object, newType);
    return true;
}

static JSValue copyreg()
{
    JSValue module = TRY(loadedModule(ID(copyreg)));
    return module ? module : importModule(ID(copyreg));
}

static JSValue slotNamesForPickling(PyType* type)
{
    if (JSValue names = TRY(type->dict()->find(ID(__slotnames__))))
        return isNone(names) || givesList(names) ? names : typeError("%.200s.__slotnames__ should be a list or None, not %.200s", type, names);
    JSValue names = TRY(callMethod(TRY(copyreg()), ID(_slotnames), type));
    return isNone(names) || givesList(names) ? names : typeError("copyreg._slotnames didn't return a list or None");
}

static JSValue defaultState(JSValue object, bool isRequired)
{
    PyType* type = typeOf(object);
    if (isRequired && type->itemSize)
        return typeError("cannot pickle %.200s objects", object);
    JSValue state = !type->hasDict() || (isType(object) ? asType(object)->has(StaticBuiltin) || !asType(object)->dict()->size() : isInstanceDictEmpty(asObject(object))) ? None : TRY(genericGetDict(object));
    PyList* names = asOrNull<PyList>(TRY(slotNamesForPickling(type)));
    ssize count = names ? names->size() : 0;
    if (isRequired && type->basicSize > 16 + 8 * ((type->dictOffset && !type->has(ManagedDict)) + (type->weakListOffset > 0) + count))
        return typeError("cannot pickle '%.200s' object", object);
    if (!count)
        return state;
    PyDict* slots = newDict();
    for (ssize i = 0; i < count; ++i) {
        PoolScope scope;
        JSValue name = noted(names->at(i));
        if (JSValue value = TRY(getOptionalAttr(object, name)))
            TRY(slots->set(name, value));
        if (count != names->size())
            return runtimeError("__slotnames__ changed size during iteration");
    }
    return slots->size() ? tupleOf(state, slots) : state;
}

static JSValue getState(JSValue object, bool isRequired)
{
    JSValue method = TRY(getAttr(object, ID(__getstate__)));
    if (isBuiltin(method) && as<PyBuiltin>(method)->self == object && as<PyBuiltin>(method)->def == as<PyMethodDescriptor>(ty().object->lookup(ID(__getstate__)))->def)
        return defaultState(object, isRequired);
    return call(method);
}

JSValue objectGetState(JSValue object) { return getState(object, false); }

static JSValue reduce(JSValue object, int protocol)
{
    if (protocol < 2)
        return callAttr(TRY(copyreg()), ID(_reduce_ex), object, pyInt(protocol));
    if (!typeOf(object)->tp_new)
        return typeError("cannot pickle '%.200s' object", object);
    JSValue args, keywords;
    if (Held both = OWN(TRY(applySpecial(object, ID(__getnewargs_ex__), { })))) {
        if (!isTuple(both))
            return typeError("__getnewargs_ex__ should return a tuple, not '%.200s'", both);
        if (asTuple(both)->size() != 2)
            return valueError("__getnewargs_ex__ should return a tuple of length 2, not %zd", asTuple(both)->size());
        keywords = noted(asTuple(both)->at(1));
        args = noted(asTuple(both)->at(0));
        both.clear();
        if (!isTuple(args))
            return typeError("first item of the tuple returned by __getnewargs_ex__ must be a tuple, not '%.200s'", args);
        if (!isDict(keywords))
            return typeError("second item of the tuple returned by __getnewargs_ex__ must be a dict, not '%.200s'", keywords);
    } else if ((args = TRY(applySpecial(object, ID(__getnewargs__), { }))) && !isTuple(args))
        return typeError("__getnewargs__ should return a tuple, not '%.200s'", args);
    bool hasKeywords = keywords && asDict(keywords)->size();
    JSValue constructor = TRY(getAttr(TRY(copyreg()), hasKeywords ? ID(__newobj_ex__) : ID(__newobj__)));
    JSValue newArgs = hasKeywords ? tupleOf(typeOf(object), args, keywords) : TRY(sequenceConcat(tupleOf(typeOf(object)), args ? args : emptyTuple()));
    forgetOnce(args), forgetOnce(keywords);
    JSValue state = TRY(getState(object, !(args || isList(object) || isDict(object))));
    JSValue listItems = isList(object) ? TRY(iter(object)) : None;
    JSValue dictItems = isDict(object) ? TRY(iter(callMethod(object, ID(items)))) : None;
    return tupleOf(constructor, newArgs, state, listItems, dictItems);
}

DEF(object, __getstate__)(JSValue self) { return defaultState(selfForNativeCode(self), false); }
DEF(object, __reduce__)(JSValue self) { return reduce(self, 0); }
DEF(object, __reduce_ex__)(JSValue self, int protocol)
{
    JSValue method = TRY(getOptionalAttr(self, ID(__reduce__)));
    if (method && SUCCEEDS(TRY(getAttr(typeOf(selfForNativeCode(self)), ID(__reduce__))) != ty().object->lookup(ID(__reduce__))))
        return call(method);
    return forgetOnce(method), reduce(selfForNativeCode(self), protocol);
}
CLASSMETHOD(object, __subclasshook__)(JSValue, JSValue) { return NotImplemented; }
CLASSMETHOD(object, __init_subclass__)(JSValue) { return None; }
DEF(object, __format__)(JSValue self, JSString* spec) { return spec->length() ? typeError("unsupported format string passed to %.200s.__format__", self) : strObject(self); }
DEF(object, __sizeof__)(JSValue self) { return pyInt(typeOf(self)->basicSize + typeOf(self)->itemSize * (isTuple(self) ? asTuple(self)->size() : isBytes(self) ? asBytesObject(self)->size() : itemCountOf(self))); }
DEF(object, __dir__)(JSValue self)
{
    JSValue instanceDict = TRY(getOptionalAttr(self, ID(__dict__)));
    PyDict* dict = TRY(instanceDict && isDict(instanceDict) ? asDict(instanceDict)->copy() : newDict());
    if (forgetOnce(instanceDict); JSValue cls = TRY(getOptionalAttr(self, ID(__class__))))
        TRY(mergeClassDict(dict, cls));
    TRY(addForeignNames(self, dict));
    return dict->keys();
}

struct PySuper : PyObject {
    PY_CELL(PySuper, PyObject)
    PY_FIELDS(PyType*, thisClass, JSValue, self, PyType*, selfClass)
};
PY_TYPE(super, "super", PySuper, object)
GETTER(super, __thisclass__)(PySuper* self) { return orNone(self->thisClass); }
MEMBER(super, __self__, self)
GETTER(super, __self_class__)(PySuper* self) { return orNone(self->selfClass); }

static Maybe lookupAfter(PyType* thisClass, JSValue self, PyType* selfClass, JSValue name, bool* isMethod)
{
    if (!selfClass || !selfClass->mro)
        return JSValue();
    bool isClass = self && properType(self) == selfClass;
    if (JSValue property = selfClass->involvesJS && isClass ? TRY(staticProperty(selfClass, name, thisClass)) : JSValue())
        return property;
    bool isAfter = false;
    for (JSValue base : *asTuple(noted(selfClass->mro))) {
        if (JSValue result = isAfter ? TRY(asType(base)->dict()->find(name)) : JSValue()) {
            PyType* type = typeOf(result);
            if (isMethod && (*isMethod = type->has(MethodDescriptor)))
                return result;
            return type->tp_descr_get ? TRY(type->tp_descr_get(result, isClass ? JSValue() : self, selfClass)) : result;
        }
        isAfter |= base == thisClass;
    }
    return JSValue();
}

static PyType* superCheck(PyType* type, JSValue object)
{
    if (isType(object) && asType(object)->isSubtypeOfSlow(type))
        return asType(object);
    if (isInstanceOf(object, type))
        return typeOf(object);
    if (JSValue claimed = TRY(getOptionalAttr(object, ID(__class__))); claimed && isType(claimed) && claimed != typeOf(object) && asType(claimed)->isSubtypeOf(type))
        return asType(claimed);
    return typeError("super(type, obj): obj (%s %.200s) is not an instance or subtype of type (%.200s).", isType(object) ? "type" : "instance of", isType(object) ? asType(object) : typeOf(object), type);
}

JSValue superLookup(PyType* type, JSValue self, JSValue name, bool* isMethod)
{
    JSValue result = isNone(self) ? JSValue() : TRY(lookupAfter(type, self, TRY(superCheck(type, self)), name, isMethod));
    return result ? result : genericGetAttr(TRY(call(ty().super, type, self)), name);
}

SLOT(super, tp_repr)(PySuper* self)
{
    const char* name = self->thisClass ? self->thisClass->name() : "NULL";
    return self->selfClass ? format("<super: <class '%s'>, <%s object>>", name, self->selfClass) : format("<super: <class '%s'>, NULL>", name);
}

SLOT(super, tp_getattro)(PySuper* self, JSValue name)
{
    JSValue result = isStr(name) && equalStrings(asStr(name), ID(__class__)) ? JSValue() : TRY(lookupAfter(self->thisClass, self->self, self->selfClass, name, nullptr));
    return result ? result : genericGetAttr(self, name);
}

SLOT(super, tp_descr_get)(PySuper* self, JSValue object, JSValue)
{
    if (!object || isNone(object) || self->self)
        return self;
    return self->thisClass ? call(typeOf(self), self->thisClass, object) : call(typeOf(self));
}

SLOT(super, tp_vectorcall)(PyType* type, const Args& args)
{
    TRY(noKeywords("super", args) && checkPositional("super()", args.size(), 0, 2));
    return !args.size() || isType(args[0]) ? typeCallThroughSlots(type, args) : typeError("super() argument 1 must be a type, not %.200s", args[0]);
}
INIT(super)(PySuper* self, const Args& args)
{
    TRY(noKeywords("super", args) && checkParseTuple("super", args, 0, 2));
    JSValue type = args.get(0);
    JSValue object = args.get(1);
    if (type && !isType(type))
        return typeError("super() argument 1 must be type, not %.50s", nameOfTypeOrNone(type));
    if (!type) {
        auto frame = frameInfoAt();
        if (!frame)
            return runtimeError("super(): no current frame");
        PyCode* code = frame->code;
        if (!code->argCount)
            return runtimeError("super(): no arguments");
        object = frame->slot(0);
        if (object && (code->kindOf(0) & CO_FAST_CELL))
            object = as<PyCell>(object)->value;
        if (!object)
            return runtimeError("super(): arg[0] deleted");
        for (int i = code->slotCount() - code->freeCount; i < code->slotCount() && !type; ++i) {
            if (!equalStrings(asStr(code->localNames->at(i)), ID(__class__)))
                continue;
            JSValue cell = frame->slot(i);
            if (!cell || !isExactly(cell, ty().cell))
                return runtimeError("super(): bad __class__ cell");
            type = as<PyCell>(cell)->value;
            if (!type)
                return runtimeError("super(): empty __class__ cell");
            if (!isType(type))
                return runtimeError("super(): __class__ is not a type (%s)", type);
        }
        if (!type)
            return runtimeError("super(): __class__ cell not found");
    }
    object = unlessNone(object);
    PyType* selfClass = object ? TRY(superCheck(asType(type), object)) : nullptr;
    noted(selfClass), noted(object), self->thisClass = asType(type), settle();
    self->self = object, settle();
    self->selfClass = selfClass;
    return true;
}

#include "PyType.inc"

} // namespace JSC::Py
