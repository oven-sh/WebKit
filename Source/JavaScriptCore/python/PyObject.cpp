#include "config.h"
#include "PyCode.h"
#include "PyTables.h"

namespace JSC::Py {

JSValue reprObject(JSValue object)
{
    TRY(checkSignals());
    if (!object)
        return STR("<NULL>");
    auto slot = typeOf(object)->tp_repr;
    if (!slot)
        return format("<%s object at %p>", object, object);
    TRY(checkStack(" while getting the repr of an object"));
    JSValue result = TRY(slot(object));
    return isStr(result) ? result : typeError("%T.__repr__() must return a str, not %T", object, result);
}

JSValue strObject(JSValue object)
{
    TRY(checkSignals());
    if (!object)
        return STR("<NULL>");
    if (isExactStr(object))
        return object;
    auto slot = typeOf(object)->tp_str;
    if (!slot)
        return reprObject(object);
    TRY(checkStack(" while getting the str of an object"));
    JSValue result = TRY(slot(object));
    return isStr(result) ? result : typeError("%T.__str__() must return a str, not %T", object, result);
}

static JSString* textOf(JSValue text) { return text.isString() ? asStr(text) : (forget(text), text = asStr(text), settle(), asStr(text)); }
JSString* repr(JSValue object) { PoolScope poolScope; return textOf(TRY(reprObject(object))); }
JSString* str(JSValue object) { PoolScope poolScope; return asStr(TRY(strObject(object))); }

JSValue ascii(JSValue object)
{
    JSValue text = TRY(reprObject(object));
    return isASCII(asStr(text)) ? text : decodeLatin1(TRY(encodeASCII(text, "backslashreplace"))->span());
}

JSValue toBytes(JSValue object)
{
    if (isExactBytes(object))
        return object;
    JSValue result = TRY(applySpecial(object, ID(__bytes__), { }));
    if (!result)
        return bytesFromObject(object);
    return isBytes(result) ? result : typeError("%T.__bytes__() must return a bytes, not %T", object, result);
}

constexpr unsigned manyGuards = 32;
ReprGuard::ReprGuard(JSValue object)
    : object(object = identityOf(object))
    , previous(std::exchange(rt().topReprGuard, this))
    , all(previous ? previous->all : nullptr)
    , depth(previous ? previous->depth + 1 : 0)
{
    if (depth == manyGuards)
        all = new UncheckedKeyHashSet<EncodedJSValue>;
    for (ReprGuard* guard = depth <= manyGuards ? previous : nullptr; guard; guard = guard->previous)
        all ? all->addVoid(JSValue::encode(guard->object)) : void(isRecursive |= guard->object == object);
    isRecursive |= all && !all->add(JSValue::encode(object));
}
ReprGuard::~ReprGuard()
{
    if (rt().topReprGuard = previous; all) [[unlikely]]
        depth == manyGuards ? delete all : void(isRecursive || all->remove(JSValue::encode(object)));
}

JSString* functionStr(JSValue function)
{
    JSValue qualname = TRY(getOptionalAttr(function, ID(__qualname__)));
    if (!qualname)
        return str(function);
    JSValue module = TRY(getOptionalAttr(function, ID(__module__)));
    if (module && !isNone(module) && TRY(compare(module, ID(builtins), NE)))
        return format("%S.%S()", module, qualname);
    return format("%S()", qualname);
}

// Identity

bool isSameSlow(JSValue a, JSValue b)
{
    return canonical(a) == canonical(b);
}

JSValue idOf(JSValue object)
{
    if (object = canonical(object); object.isInt32())
        return pyInt(static_cast<int64_t>(static_cast<uint32_t>(object.asInt32())) << 4 | 1);
    return pyInt(hasJSType(object, PyStandInType) || isTypeCell(object) ? lastingAddressOf(object.asCell()) : static_cast<uint64_t>(JSValue::encode(object)));
}
uintptr_t addressFromID(uintptr_t id) { return id % 16 == 1 && !(id >> 36) ? JSValue::encode(jsNumber(static_cast<int32_t>(id >> 4))) : id; }

Size identityHash(JSValue object) { return hashPointer(std::bit_cast<void*>(canonical(identityOf(object)))); }
Size hashSlow(JSValue value)
{
    if (isSmallInt(value))
        return smallIntValue(value) == -1 ? -2 : smallIntValue(value);
    if (isExactTuple(value) && asTuple(value)->cachedHash())
        return asTuple(value)->cachedHash();
    auto slot = typeOf(value)->tp_hash;
    return slot ? slot(value) : hashNotImplemented(value);
}
Size hashNotImplemented(JSValue object) { return typeError("unhashable type: '%.200s'", object); }

static Truth compareQuickly(JSValue v, JSValue w, CompareOp op, unsigned depth)
{
    if (v.isNumber() && w.isNumber())
        return compareWith(op, v.asNumber(), w.asNumber());
    auto& types = ty();
    auto left = TRY_KEEPING(typeIfKnown(v))->tp_richcompare, right = TRY_KEEPING(typeIfKnown(w))->tp_richcompare;
    bool isEquality = op == EQ || op == NE;
    auto isPlain = [&](auto slot) { return slot == objectRichCompare || slot == types.str->tp_richcompare || slot == types.int_->tp_richcompare || slot == types.tuple->tp_richcompare; };
    if (left != right || left == objectRichCompare)
        return isEquality && isPlain(left) && isPlain(right) ? Truth(isSameObject(v, w) == (op == EQ)) : std::nullopt;
    if (left == types.str->tp_richcompare)
        return isEquality ? equalStrings(asStr(v), asStr(w)) == (op == EQ) : compareWith(op, compareStrings(asStr(v), asStr(w)), 0);
    if (left == types.int_->tp_richcompare)
        return compareWith(op, compareInts(v, w), 0);
    TRY_KEEPING(left == types.tuple->tp_richcompare && depth);
    for (auto [a, b] : std::views::zip(*asTuple(v), *asTuple(w))) {
        if (a != b && !TRY_KEEPING(compareQuickly(a, b, EQ, depth - 1)))
            return isEquality ? op == NE : compareQuickly(a, b, op, depth - 1);
    }
    return compareWith(op, asTuple(v)->size(), asTuple(w)->size());
}
Truth compareQuickly(JSValue v, JSValue w, CompareOp op) { return compareQuickly(v, w, op, 4); }

JSValue richCompare(JSValue v, JSValue w, CompareOp op) { return pyBool(compareQuickly(v, w, op)) ?: compareWithSlots(v, w, op); }
JSValue tryCompare(JSValue v, JSValue w, CompareOp op)
{
    TRY(checkStack(" in comparison"));
    PyType* left = typeOf(v);
    PyType* right = typeOf(w);
    if (rt().refusal) [[unlikely]]
        return std::exchange(rt().refusal, { }) == Runtime::OfLeftOperand && right->tp_richcompare ? right->tp_richcompare(w, v, swapped(op)) : NotImplemented;
    bool reverseFirst = left != right && shown(left) != right && right->isSubtypeOf(shown(left)) && right->tp_richcompare;
    if (reverseFirst) {
        if (JSValue result = right->tp_richcompare(w, v, swapped(op)); result != NotImplemented)
            return result;
    }
    if (auto slot = typeOf(v)->tp_richcompare) {
        if (JSValue result = slot(v, w, op); result != NotImplemented)
            return result;
    }
    auto slot = typeOf(w)->tp_richcompare;
    return slot && !reverseFirst ? slot(w, v, swapped(op)) : NotImplemented;
}
JSValue compareWithSlots(JSValue v, JSValue w, CompareOp op)
{
    if (JSValue result = tryCompare(v, w, op); result != NotImplemented || hasStickyError())
        return hasStickyError() ? JSValue() : result;
    if (op == EQ || op == NE)
        return pyBool(isSameObject(v, w) == (op == EQ));
    static constexpr const char* names[] = { "<", "<=", "==", "!=", ">", ">=" };
    return typeError("'%s' not supported between instances of '%.100s' and '%.100s'", names[op], v, w);
}

Truth compareSlow(JSValue v, JSValue w, CompareOp op)
{
    if (v == w && (op == EQ || op == NE))
        return op == EQ;
    Truth result = compareQuickly(v, w, op);
    return result ? result : (op == EQ || op == NE) && identityOf(v) == identityOf(w) ? op == EQ : TIDY(isTrue((noted(w), compareWithSlots(noted(v), w, op))));
}

Truth isTrueSlow(JSValue object)
{
    PyType* type = typeOf(TRY(object));
    if (type->nb_bool)
        return type->nb_bool(object);
    if (auto slot = type->mp_length ? type->mp_length : type->sq_length)
        return TRY(slot(object)) > 0;
    return true;
}

bool isCallable(JSValue object) { return object && typeOf(object)->tp_call; }

// The __dict__ of an instance: properties, until something needs a real dict.

static PropertyName dictKey() { return rt().dictKey; }
JSValue storedProperty(JSObject* object, PropertyName key, unsigned& attributes)
{
    TRY_OR(return object->getDirect(vm(), key, attributes), !isForeign(object));
    PropertyOffset offset = object->structure()->get(vm(), key, attributes);
    return offset == invalidOffset ? JSValue() : object->getDirect(offset);
}
static PyDict* materializedDict(JSObject* object)
{
    if (PyDict* dict = dictAtHand(object))
        return dict;
    unsigned attributes;
    JSValue dict = storedProperty(object, dictKey(), attributes);
    return dict ? asOrNull<PyDict>(dict) : dictOfNative(object);
}
static bool isAttribute(const PropertyTableEntry& entry) { return !entry.attributes() && !entry.key()->isSymbol(); }

void startOver(JSObject* object, Structure* empty)
{
    VM& vm = Py::vm();
    Vector<std::tuple<RefPtr<UniquedStringImpl>, JSValue, unsigned>, 4> properties;
    Structure* old = object->structure();
    DeferGC deferGC(vm);
    old->forEachProperty(vm, [&](const PropertyTableEntry& entry) { return isAttribute(entry) ? void() : properties.append({ entry.key(), object->getDirect(entry.offset()), entry.attributes() }), true; });
    DeferredStructureTransitionWatchpointFire deferred(vm, old);
    if (old != empty)
        old->didAbandonForPython(&deferred);
    object->nukeStructureAndSetButterfly(vm, old->id(), nullptr);
    for (unsigned i = 0; i < old->inlineCapacity(); ++i)
        object->putDirectWithoutBarrier(i, JSValue());
    object->setStructure(vm, empty);
    for (auto& [key, value, attributes] : properties)
        object->putDirectForPython(vm, key.get(), value, attributes);
}

constexpr unsigned attributesOfDict = PropertyAttribute::ReadOnly | PropertyAttribute::DontEnum;
Structure* structureWithDict(PyType* type)
{
    if (PropertyOffset offset; !type->structureWithDict)
        type->structureWithDict = Structure::addPropertyTransition(vm(), type->newStructure(type->instanceStructure()->typeInfo(), PyInstance::info(), NonArray, 2), dictKey(), attributesOfDict, offset), type->structureWithDict->setContainsReadOnlyProperties();
    return type->structureWithDict;
}
static void replaceProperties(JSObject* object, PyDict* dict)
{
    Structure* old = object->structure();
    Structure* structure = structureWithDict(typeOf(object));
    DeferredStructureTransitionWatchpointFire deferred(vm(), old);
    old->didAbandonForPython(&deferred);
    object->nukeStructureAndSetButterfly(vm(), old->id(), nullptr);
    std::fill_n(reinterpret_cast<JSValue*>(object->inlineStorage()), old->inlineCapacity(), JSValue());
    object->putDirectWithoutBarrier(0, orNone(dict));
    object->setStructure(vm(), structure);
    vm().writeBarrier(object);
}

void setInstanceDict(JSObject* object, PyDict* dict)
{
    VM& vm = Py::vm();
    TRY_VOID(!isForeign(object));
    if (hasMaterializedDict(object)) {
        PropertyOffset offset = dictAtHand(object) ? object->structure()->transitionOffset() : object->getDirectOffset(vm, dictKey());
        if (offset == invalidOffset)
            return setDictOfNative(object, dict);
        object->structure()->didReplaceProperty(offset);
        didReplace(object, object->getDirect(offset), dict);
        return object->putDirectOffset(vm, offset, orNone(dict));
    }
    // Start over from the empty structure, so that objects of a type share their structure in this mode too.
    Structure* old = object->structure();
    DeferGC deferGC(vm);
    didReplace(object, { }, dict);
    Structure* empty = typeOf(object)->instanceStructure();
    bool mayStartOver = !old->mayBePrototype() && old->storedPrototype() == empty->storedPrototype(), isPlain = mayStartOver && object->type() == PyInstanceType && old->inlineCapacity() >= 2;
    if (old->maxOffset() == invalidOffset)
        return isPlain ? replaceProperties(object, dict) : object->putDirectForPython(vm, dictKey(), orNone(dict), attributesOfDict);
    old->forEachProperty(vm, [&](const PropertyTableEntry& entry) { return isAttribute(entry) ? didReplace(object, object->getDirect(entry.offset()), { }) : void(isPlain = false), true; });
    if (isPlain)
        return replaceProperties(object, dict);
    if (mayStartOver && !old->hasIndexingHeader(object) && old->inlineCapacity() == empty->inlineCapacity() && old->classInfoForCells() == empty->classInfoForCells())
        startOver(object, empty);
    else {
        Vector<RefPtr<UniquedStringImpl>, 8> attributes;
        old->forEachProperty(vm, [&](const PropertyTableEntry& entry) {
            if (isAttribute(entry))
                attributes.append(entry.key());
            return true;
        });
        for (auto& key : attributes) {
            DeletePropertySlot slot;
            JSObject::deleteProperty(object, global(), key.get(), slot);
        }
    }
    object->putDirectForPython(vm, dictKey(), orNone(dict), attributesOfDict);
}

PyDict* instanceDict(JSObject* object)
{
    if (isForeign(object))
        return dictOfForeign(object);
    if (PyDict* dict = hasMaterializedDict(object) ? materializedDict(object) : nullptr)
        return dict;
    if (isType(object))
        return asType(object)->dict();
    TRY_OR(return newDict(), mayHaveEffects());
    DeferGC deferGC(vm());
    Structure* old = object->structure();
    auto& known = rt().dictTemplates[(old->id().bits() >> 7) % std::size(rt().dictTemplates)];
    if (PyDict* dict = known.structureID == old->id() && countsAndLives(object) ? known.names->copy() : nullptr) {
        for (unsigned i = 0; i < dict->used; ++i)
            dict->table->entries()[i].value = object->getDirect(offsetForPropertyNumber(i, old->inlineCapacity()));
        return vm().writeBarrier(dict), replaceProperties(object, retained(dict)), dict;
    }
    PyDict* dict = newDict();
    bool isRegular = !old->isDictionary();
    old->forEachProperty(vm(), [&](const PropertyTableEntry& entry) {
        isRegular &= isAttribute(entry) && entry.offset() == offsetForPropertyNumber(dict->used, old->inlineCapacity());
        if (isAttribute(entry))
            dict->set(intern(static_cast<AtomStringImpl*>(entry.key())), object->getDirect(entry.offset()));
        return true;
    });
    if (PyType* type = typeOf(object); type->staticAttributes && type->staticAttributes->size() && dict->reserve(!dict->size()))
        dict->table->sharesKeysWith = type->instanceStructure()->id();
    setInstanceDict(object, dict);
    if (PyDict* names = isRegular && dict->used && typeOf(object)->structureWithDict == object->structure() ? dict->copy() : nullptr) {
        known = { old->id(), uncounted(names) };
        std::for_each_n(names->table->entries(), names->used, [](auto& entry) { entry.value = None; });
    }
    return dict;
}

ssize sizeOfInstanceDict(JSObject* object)
{
    if (isForeign(object) || hasMaterializedDict(object)) {
        PyDict* dict = isForeign(object) ? instanceDict(object) : materializedDict(object);
        return dict ? dict->size() : 0;
    }
    ssize size = 0;
    object->structure()->forEachProperty(vm(), [&](const PropertyTableEntry& entry) { return size += isAttribute(entry), true; });
    return size;
}

PyDict* dictIfAny(JSObject* object) { return !isInstanceDictEmpty(object) ? instanceDict(object) : hasMaterializedDict(object) && !isForeign(object) ? materializedDict(object) : nullptr; }
static bool hasOddKeys(JSObject* object) { return hasMaterializedDict(object) && !TRY_OR(return true, dictAtHand(object))->table->hasOnlyStringKeys; } // For all one knows.
static bool usesProperties(JSObject* object, JSValue name) { return !hasMaterializedDict(object) && name.isString() && PyType::of(object->structure()); }

Maybe instanceAttr(JSObject* object, JSValue name)
{
    if (isForeign(object)) [[unlikely]]
        return foreignAttr(object, name);
    if (PyDict* dict = dictAtHand(object); dict && dict->table->hasOnlyStringKeys && !dict->absentCells && name.isString())
        return dict->get(as<JSString>(name));
    if (JSValue found = rt().seesJavaScript ? TRY(concealedAttr(object, name)) : JSValue())
        return found;
    if (rt().hasGuards && isGuarded(object) && !isType(object) && typeOf(object)->hasDict()) [[unlikely]]
        return boundIfMethod(object, name, TRY_KEEPING(asDict(noted(instanceDict(object)))->find(name)));
    if (!usesProperties(object, name))
        return (hasMaterializedDict(object) ? !materializedDict(object) : !typeOf(object)->has(InlineValues | TypeSubclass) && object->structure()->maxOffset() == invalidOffset) || (isType(object) && asType(object)->has(StaticBuiltin)) ? JSValue() : TIDY(asDict(noted(instanceDict(object)))->find(name));
    unsigned attributes;
    PropertyOffset offset = object->structure()->get(vm(), atomOf(as<JSString>(name)), attributes);
    return offset != invalidOffset && !attributes ? noted(object->getDirect(offset)) : JSValue();
}

bool replaceProperty(JSObject* object, PropertyName key, JSValue old, JSValue value, unsigned attributes)
{
    DeletePropertySlot slot;
    !value ? void(JSObject::deleteProperty(object, global(), key, slot)) : isForeign(object) ? void(object->putDirect(vm(), key, value, attributes)) : object->putDirectForPython(vm(), key, value, attributes);
    return didReplace(object, old, value), true;
}

bool setInstanceAttr(JSObject* object, JSValue name, JSValue value)
{
    if (isForeign(object)) [[unlikely]]
        return setForeignAttr(object, name, value);
    if (usesProperties(object, name)) {
        PropertyName key = atomOf(as<JSString>(name));
        unsigned attributes = 0;
        PropertyOffset offset = object->structure()->get(vm(), key, attributes);
        if (!value && (offset == invalidOffset || attributes))
            return keyError(name);
        if (offset != invalidOffset ? !attributes : !parseIndex(key))
            return replaceProperty(object, key, offset != invalidOffset ? object->getDirect(offset) : JSValue(), value, 0);
    }
    PyDict* dict = asDict(noted(instanceDict(object)));
    if (dict->mayRunCode() && TRY(setConcealedAttr(object, name, value)))
        return true;
    if (!dict->mayRunCode() && dict->absentCells && value && dict->get(asStr(name)) == value && typeOf(object)->has(InlineValues)) [[unlikely]]
        tellWatchers(WatchedDicts, 1, dict, name, value);
    return value ? dict->set(name, value) : dict->remove(name);
}

JSValue genericGetDict(JSValue object) { return !shownTypeOf(object)->hasDict() ? attributeError("This object has no __dict__") : (object = instanceDict(asObject(object)), hasError()) ? JSValue() : object; }

bool genericSetDict(JSValue object, JSValue value)
{
    if (!value)
        return typeError("cannot delete __dict__");
    if (!isDict(value))
        return typeError("__dict__ must be set to a dictionary, not a '%.200s'", value);
    if (!shownTypeOf(object)->hasDict())
        return attributeError("This object has no __dict__");
    if (value = dictBehindView(value); identityOf(object) != object)
        return setForeignAttr(asObject(object), ID(__dict__), value);
    if (isForeign(object) || isGuarded(asObject(object)))
        return typeError("the __dict__ of this object cannot be replaced");
    setInstanceDict(asObject(object), asDict(value));
    return true;
}

// Attributes

static ALWAYS_INLINE bool checkName(JSValue name) { return isStr(name) || typeError("attribute name must be string, not '%.200s'", name); }

Failure setAttributeErrorContext(JSValue object, JSValue name)
{
    if (!errorMatches(ty().AttributeError))
        return { };
    auto* error = static_cast<PyAttributeError*>(currentError());
    if (error->name || error->object)
        return { };
    if (isExactly(error, ty().AttributeError)) {
        error->name = name;
        error->object = object;
        return { };
    }
    PoolScope scope;
    takeError();
    TRY(setAttr(error, ID(name), name) && setAttr(error, ID(obj), object));
    return restoreError(error);
}

static Failure noAttribute(JSValue object, JSValue name)
{
    attributeError("'%.100s' object has no attribute '%U'", object, name);
    return setAttributeErrorContext(object, name);
}

JSValue getAttr(JSValue object, JSValue name)
{
    TRY(object && checkName(name));
    auto slot = typeOf(object)->tp_getattro;
    if (!slot)
        return noAttribute(object, name);
    JSValue result = slot(object, name);
    return result ? result : setAttributeErrorContext(object, name);
}

Maybe getOptionalAttr(JSValue object, JSValue name)
{
    TRY(checkName(name));
    auto slot = typeOf(object)->tp_getattro;
    JSValue result;
    if (slot == genericGetAttr)
        result = genericGetAttrWithDict(object, name, nullptr, true);
    else if (slot == typeGetAttr)
        result = typeFindAttr(asType(object), name, true);
    else if (slot == moduleGetAttr)
        result = moduleFindAttr(as<PyModule>(object), name, true);
    else if (slot)
        result = slot(object, name);
    TRY(result || !hasError() || swallow(ty().AttributeError));
    return result;
}

Truth hasAttr(JSValue object, JSValue name)
{
    if (PyType* type = typeOf(object); type->tp_getattro == genericGetAttr && name.isString() && (!type->hasDict() || (!isForeign(object) && !hasOddKeys(asObject(object))))) {
        if (JSValue found = type->lookup(name); found && (!typeOf(found)->tp_descr_get || isFunction(found)))
            return true;
    }
    return TIDY(!!TRY(getOptionalAttr(object, name)));
}

bool setAttr(JSValue object, JSValue name, JSValue value)
{
    TRY((value || !hasError()) && checkName(name) && mayHaveEffects());
    PyType* type = typeOf(object);
    if (type->tp_setattro)
        return type->tp_setattro(object, name, value);
    return typeError("'%.100s' object has %s attributes (%s .%U)", object, type->tp_getattro ? "only read-only" : "no", value ? "assign to" : "del", name);
}

static ALWAYS_INLINE bool isDefinedByJS(JSValue object, JSValue name) { return rt().hasGuards && hasDefinedAttr(object, name); }
JSValue getMethod(JSValue object, JSValue name, bool& isUnbound, bool willBeCalledWithThis)
{
    isUnbound = false;
    PyType* type = typeOf(object);
    if (type->tp_getattro != genericGetAttr || !name.isString())
        return getAttr(object, name);
    JSValue descriptor = type->lookup(name);
    bool hasProperties = rt().seesJavaScript && isForeign(object);
    if (descriptor ? !typeOf(descriptor)->has(MethodDescriptor) || isDefinedByJS(object, name) : !hasProperties)
        return genericGetAttr(object, name);
    if (noted(descriptor); hasProperties || type->hasDict()) {
        if (JSValue value = TRY(hasProperties ? foreignAttr(asObject(object), name, !willBeCalledWithThis) : instanceAttr(asObject(object), name)))
            return value;
    }
    isUnbound = !!descriptor;
    return descriptor ?: TRY(lastResort(object, name)) ?: noAttribute(object, name);
}

static bool isUpToProxy(JSValue object, JSValue name) { return hasJSType(object, ProxyObjectType) && !view(asStr(name)).startsWith("__"_s) && standsForPythonObject(asObject(object)); }
JSValue genericGetAttrWithDict(JSValue object, JSValue name, PyDict* dict, bool suppress)
{
    TRY(checkName(name));
    PyType* type = typeOf(object);
    JSValue descriptor = type->lookup(name);
    TernarySlot get;
    if (descriptor) {
        if (isDefinedByJS(object, name) && !dict) [[unlikely]]
            return TRY(instanceAttr(asObject(object), name));
        PyType* descriptorType = typeOf(descriptor);
        get = descriptorType->tp_descr_get;
        if (get && descriptorType->tp_descr_set && !isUpToProxy(object, name))
            return get(descriptor, object, type);
    }
    if (dict || type->hasDict() || (rt().seesJavaScript && isForeign(object))) {
        noted(descriptor);
        Maybe value = dict ? dict->find(name) : instanceAttr(asObject(object), name);
        TRY(value || (suppress && swallow(ty().AttributeError) && !hasJSType(object, ProxyObjectType)));
        if (value && *value)
            return *value;
    }
    if (get)
        return get(descriptor, object, typeOf(object));
    if (!descriptor && rt().seesJavaScript)
        descriptor = TRY(lastResort(object, name));
    return descriptor || suppress ? descriptor : noAttribute(object, name);
}

JSValue genericGetAttr(JSValue object, JSValue name) { return genericGetAttrWithDict(object, name, nullptr, false); }

bool genericSetAttrWithDict(JSValue object, JSValue name, JSValue value, PyDict* dict)
{
    TRY(checkName(name));
    PyType* type = typeOf(object);
    if (isDefinedByJS(object, name) && !dict) [[unlikely]]
        return TRY(setConcealedAttr(asObject(object), name, value)) || setInstanceAttr(asObject(object), name, value);
    JSValue descriptor = type->lookup(name);
    if (descriptor) {
        if (auto set = typeOf(descriptor)->tp_descr_set; set && !isUpToProxy(object, name))
            return set(descriptor, object, value);
    }
    if (!dict && !type->hasDict() && (!mayBeForeignDict(object) || type == rt().arrayLike || type == ty().set)) {
        if (descriptor)
            return attributeError("'%.100s' object attribute '%U' is read-only", object, name);
        if (type->tp_setattro != genericSetAttr)
            return noAttribute(object, name);
        attributeError("'%.100s' object has no attribute '%U' and no __dict__ for setting new attributes", object, name);
        return setAttributeErrorContext(object, name);
    }
    if (!dict ? setInstanceAttr(asObject(object), name, value) : value ? dict->set(name, value) : dict->remove(name))
        return true;
    return errorMatches(ty().KeyError) && !(isForeign(object) && currentError()->traceback) && noAttribute(object, name);
}

bool genericSetAttr(JSValue object, JSValue name, JSValue value) { return genericSetAttrWithDict(object, name, value, nullptr); }

Maybe lookupSpecial(JSValue object, JSString* name)
{
    PyType* type = typeOf(object);
    JSValue result = type->lookup(name);
    if (auto get = result ? typeOf(result)->tp_descr_get : nullptr)
        return TRY(get(result, object, type));
    return noted(result);
}

Maybe lookupSpecialMethod(JSValue object, JSString* name, bool& isUnbound)
{
    JSValue result = typeOf(object)->lookup(name);
    isUnbound = result && typeOf(result)->has(MethodDescriptor);
    return isUnbound || !result ? result : lookupSpecial(object, name);
}

Truth isAbstract(JSValue object)
{
    JSValue result = object ? TRY(getOptionalAttr(object, ID(__isabstractmethod__))) : JSValue();
    return result ? isTrue(result) : false;
}

JSValue dir(JSValue object)
{
    PyList* names;
    if (object) {
        JSValue result = TRY(applySpecial(object, ID(__dir__), { }));
        if (!result)
            return typeError("object does not provide __dir__");
        names = TRY(toList(result));
    } else
        names = TRY(mappingKeys(TRY(localsToList())));
    TRY(names->sort());
    return names;
}

PY_TYPE(NoneType, "NoneType", PyObject, object)
NEW(NoneType)(PyType*, const Args& args) { return args.isEmpty() ? None : typeError("NoneType takes no arguments"); }
SLOT(NoneType, tp_repr)(JSValue) { return STR("None"); }
SLOT(NoneType, tp_hash)(JSValue) { return 0xFCA86420; }
SLOT(NoneType, nb_bool)(JSValue) { return false; }
USE_SLOT(NoneType, tp_richcompare, objectRichCompare)

PY_TYPE(NotImplementedType, "NotImplementedType", PyStandIn, object)
NEW(NotImplementedType)(PyType*, const Args& args) { return args.isEmpty() ? NotImplemented : typeError("NotImplementedType takes no arguments"); }
SLOT(NotImplementedType, tp_repr)(JSValue) { return STR("NotImplemented"); }
SLOT(NotImplementedType, nb_bool)(JSValue) { return typeError("NotImplemented should not be used in a boolean context"); }
DEF(NotImplementedType, __reduce__)(JSValue) { return STR("NotImplemented"); }

#include "PyObject.inc"

} // namespace JSC::Py
