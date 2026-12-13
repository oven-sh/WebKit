#include "config.h"
#include "PyStaticCode.h"

namespace JSC::Py {

template<typename T> static T* makeDescriptor(PyType* kind, PyType* owner, JSString* name)
{
    T* descriptor = make<T>(kind);
    descriptor->owner = owner;
    descriptor->name = name;
    return descriptor;
}

JSValue newDescriptor(PyType* owner, const MethodDef& def)
{
    if (def.kind == MethodDef::Staticmethod) {
        const char* dot = owner->shortName();
        return newStaticMethod(newBuiltin(def, owner, dot == owner->name() ? ID(builtins) : newStr(std::string_view(owner->name(), dot - 1))));
    }
    auto* descriptor = makeDescriptor<PyMethodDescriptor>(def.kind == MethodDef::Def ? ty().method_descriptor : ty().classmethod_descriptor, owner, intern(def.name));
    descriptor->def = &def;
    return descriptor;
}

JSValue newDescriptor(PyType* owner, const MemberDef& def)
{
    auto* descriptor = makeDescriptor<PyMemberDescriptor>(ty().member_descriptor, owner, intern(def.name));
    descriptor->def = def;
    return descriptor;
}

JSValue newDescriptor(PyType* owner, const GetSetDef& def)
{
    auto* descriptor = makeDescriptor<PyGetSetDescriptor>(ty().getset_descriptor, owner, intern(def.name));
    descriptor->def = &def;
    return descriptor;
}

JSValue newDescriptor(PyType* owner, const SlotDef& def, void* wrapped)
{
    auto* descriptor = makeDescriptor<PyWrapperDescriptor>(ty().wrapper_descriptor, owner, intern(def.name));
    descriptor->def = &def;
    descriptor->wrapped = wrapped;
    return descriptor;
}

PyMemberDescriptor* newSlotDescriptor(PyType* owner, JSString* name)
{
    auto* descriptor = makeDescriptor<PyMemberDescriptor>(ty().member_descriptor, owner, name);
    descriptor->def = { nullptr, MemberDef::Property, MayBeUnset };
    int earlier = 0;
    for (PyType* base = owner->base; base; base = base->base)
        earlier += base->slotNames && std::ranges::contains(*base->slotNames, JSValue(name));
    // Types with the same layout agree on the key, since an object can change its class.
    descriptor->propertyKey = earlier ? asDict(LAZY(newDict()))->setDefault(tupleOf(name, pyInt(earlier)), Symbol::create(vm())).asCell() : name;
    return descriptor;
}

// JavaScript compares functions by identity.
static ALWAYS_INLINE JSValue lentMethod(const void* function, JSValue self)
{
    auto& all = rt().owners.lentMethods;
    JSCell* method = all.isEmpty() ? nullptr : all.get({ function, JSValue::encode(self) });
    return method && isLent(method) ? noted(method) : JSValue();
}

static bool appliesTo(PyDescriptor* self, JSValue object)
{
    return isInstanceOf(object, self->owner) || typeError("descriptor '%U' for '%.100s' objects doesn't apply to a '%.100s' object", self->name, self->owner, object);
}

static JSValue getFromImitation(PyDescriptor* self, JSValue object)
{
    if (JSValue other = self->owner == ty().list && isArrayLike(object) ? rt().arrayLike->base->dict()->get(self->name) : JSValue())
        return typeOf(other)->tp_descr_get(other, object, { });
    return selfForNativeCode(object) != object ? typeOf(self)->tp_descr_get(self, selfForNativeCode(object), { }) : getAttr(object, self->name);
}
#define UNLESS_IMITATED(object, ...) \
    if (!isInstanceOf(object, self->owner) && imitates(object, self->owner)) [[unlikely]] \
        return TRY(checkStack("")), __VA_ARGS__;

static JSValue describe(PyDescriptor* self, const char* kind)
{
    return self->owner == ty().object ? format("<%s '%U'>", kind, self->name) : format("<%s '%U' of '%s' objects>", kind, self->name, self->owner);
}

static JSValue reduceToGetAttr(JSValue object, JSValue name) { return tupleOf(TRY(builtin(ID(getattr))), tupleOf(object, name)); }
static Size combineHashes(ssize a, ssize b) { return (a ^ b) == -1 ? -2 : a ^ b; }

DEF(descriptor, __reduce__)(PyDescriptor* self) { return reduceToGetAttr(self->owner, self->name); }
GETTER(descriptor, __qualname__)(PyDescriptor* self)
{
    if (!self->qualname) {
        JSValue typeName = TRY(getAttr(self->owner, ID(__qualname__)));
        if (!isStr(typeName))
            return typeError("<descriptor>.__objclass__.__qualname__ is not a unicode object");
        self->qualname = format("%S.%S", typeName, self->name);
    }
    return self->qualname;
}

PY_TYPE(method_descriptor, "method_descriptor", PyMethodDescriptor, object)
SHARE(method_descriptor, descriptor, __reduce__, __qualname__)
GETTER(method_descriptor, __objclass__)(PyDescriptor* self) { return self->owner; }
MEMBER(method_descriptor, __name__, name)
static JSValue docOf(const MethodDef* def) { return def->convention == MethodDef::Extension ? docWithoutSignature(def->name, docOfNative(def)) : newStrOrNone(def->doc); }
static JSValue signatureOf(const MethodDef* def) { return (def->convention == MethodDef::Extension ? unlessNone(signatureFromDoc(def->name, docOfNative(def))) : JSValue()) ?: newStrOrNone(def->signature); }
GETTER(method_descriptor, __doc__)(PyMethodDescriptor* self) { return docOf(self->def); }
GETTER(method_descriptor, __text_signature__)(PyMethodDescriptor* self) { return signatureOf(self->def); }
SLOT(method_descriptor, tp_repr)(PyDescriptor* self) { return describe(self, "method"); }
SLOT(method_descriptor, tp_descr_get)(PyMethodDescriptor* self, JSValue object, JSValue type)
{
    if (!object)
        return self;
    UNLESS_IMITATED(object, getFromImitation(self, object))
    TRY(appliesTo(self, object) && (self->def->style != MethodDef::DefiningClass || !type || isType(type) || typeError("descriptor '%U' needs a type, not '%s', as arg 2", self->name, type)));
    return lentMethod(self->def, object) ?: newBuiltin(*self->def, object);
}
SLOT(method_descriptor, tp_call)(PyMethodDescriptor* self, const Args& args)
{
    if (!args.size())
        return typeError("unbound method %U needs an argument", TRY(functionStr(self)));
    UNLESS_IMITATED(args[0], apply(TRY(getFromImitation(self, args[0])), args.dropFirst()))
    TRY(appliesTo(self, args[0]));
    return callNative(*self->def, self, args[0], args.dropFirst());
}

static bool needsArgument(PyDescriptor* self, const Args& args) { return args.size() || typeError("descriptor '%U' of '%.100s' object needs an argument", self->name, self->owner); }

PY_TYPE(classmethod_descriptor, "classmethod_descriptor", PyMethodDescriptor, object)
SHARE(classmethod_descriptor, descriptor, __qualname__)
SHARE(classmethod_descriptor, method_descriptor, __doc__, __text_signature__, tp_repr)
GETTER(classmethod_descriptor, __objclass__)(PyDescriptor* self) { return self->owner; }
MEMBER(classmethod_descriptor, __name__, name)
SLOT(classmethod_descriptor, tp_descr_get)(PyMethodDescriptor* self, JSValue object, JSValue type)
{
    if (!isType(type = type ? properType(type) : typeOf(object)))
        return typeError("descriptor '%U' for type '%.100s' needs a type, not a '%.100s' as arg 2", self->name, self->owner, type);
    if (!asType(type)->isSubtypeOf(self->owner))
        return typeError("descriptor '%U' requires a subtype of '%.100s' but received '%.100s'", self->name, self->owner, asType(type));
    return lentMethod(self->def, type) ?: newBuiltin(*self->def, type);
}
SLOT(classmethod_descriptor, tp_call)(PyMethodDescriptor* self, const Args& args)
{
    TRY(needsArgument(self, args));
    return apply(classmethod_descriptor_tp_descr_get(self, { }, args[0]), args.dropFirst());
}

PY_TYPE(member_descriptor, "member_descriptor", PyMemberDescriptor, object)
SHARE(member_descriptor, descriptor, __reduce__, __qualname__)
GETTER(member_descriptor, __objclass__)(PyDescriptor* self) { return self->owner; }
MEMBER(member_descriptor, __name__, name)
GETTER(member_descriptor, __doc__)(PyMemberDescriptor* self) { return newStrOrNone(self->def.extension ? docOfNative(self->def.extension) : self->def.doc); }
SLOT(member_descriptor, tp_repr)(PyDescriptor* self) { return describe(self, "member"); }

template<typename T> static T& fieldAt(JSValue object, const MemberDef& def) { return *reinterpret_cast<T*>(reinterpret_cast<uint8_t*>(object.asCell()) + def.offset); }

static JSValue holderOf(PyMemberDescriptor* self, JSValue object) { return self->owner->has(TypeSubclass) ? asType(object)->cell() : self->owner->has(BaseExceptionSubclass) && self->owner->spec && self->owner != ty().BaseException ? as<PyException>(object)->fields() : object; }
SLOT(member_descriptor, tp_descr_get)(PyMemberDescriptor* self, JSValue object, JSValue)
{
    if (!object)
        return self;
    const MemberDef& def = self->def;
    UNLESS_IMITATED(object, getFromImitation(self, object))
    TRY(appliesTo(self, object) && (!(def.flags & AuditRead) || AUDIT("object.__getattr__", object, self->name)));
    object = holderOf(self, object);
    JSValue value;
    switch (def.kind) {
    case MemberDef::Extension:
        return getMember(asObject(object), def.extension);
    case MemberDef::Computed:
        return def.get(object);
    case MemberDef::Bool:
        return pyBool(fieldAt<bool>(object, def));
    case MemberDef::Char:
        return characterStr(fieldAt<uint8_t>(object, def));
    case MemberDef::Int:
        return pyInt(fieldAt<int>(object, def));
    case MemberDef::Unsigned:
        return pyInt(fieldAt<unsigned>(object, def));
    case MemberDef::Int64:
        return pyInt(fieldAt<int64_t>(object, def));
    case MemberDef::UInt64:
        return pyInt(fieldAt<uint64_t>(object, def));
    case MemberDef::Double:
        return pyFloat(fieldAt<double>(object, def));
    case MemberDef::Object:
        value = fieldAt<JSValue>(object, def);
        break;
    case MemberDef::Property:
        unsigned attributes = 0;
        value = isForeign(object) ? TRY(ownProperty(asObject(object), self->key())) : storedProperty(asObject(object), self->key(), attributes);
        if (!attributes && !isForeign(object))
            value = { };
    }
    return value || !(def.flags & MayBeUnset) ? orNone(value) : attributeError("'%T' object has no attribute '%U'", object, self->name);
}

SLOT(member_descriptor, tp_descr_set)(PyMemberDescriptor* self, JSValue object, JSValue value)
{
    const MemberDef& def = self->def;
    TRY(appliesTo(self, object = isInstanceOf(object, self->owner) ? object : selfForNativeCode(object)));
    if (def.flags & ReadOnly)
        return attributeError("readonly attribute");
    if (!value && def.kind != MemberDef::Object && def.kind < MemberDef::Property)
        return typeError("can't delete numeric/char attribute");
    object = holderOf(self, object);
    switch (def.kind) {
    case MemberDef::Extension:
    case MemberDef::Computed:
        return setMember(asObject(object), def.extension, value);
    case MemberDef::Bool:
        if (!value.isBoolean())
            return typeError("attribute value type must be bool");
        fieldAt<bool>(object, def) = value.isTrue();
        return true;
    case MemberDef::Char:
        if (!isStr(value) || asStr(value)->length() != 1 || !isASCII(asStr(value)))
            return typeError("bad argument type for built-in operation");
        fieldAt<char>(object, def) = Str(value)[0];
        return true;
    case MemberDef::Int:
    case MemberDef::Unsigned: {
        int64_t number = TRY(toInt64(value));
        fieldAt<int>(object, def) = number;
        if (def.kind == MemberDef::Int)
            return std::in_range<int>(number) || warn(ty().RuntimeWarning, STR("Truncation of value to int"));
        return std::in_range<unsigned>(number) || warn(ty().RuntimeWarning, number < 0 ? STR("Writing negative value into unsigned field") : STR("Truncation of value to unsigned int"));
    }
    case MemberDef::Int64:
        fieldAt<int64_t>(object, def) = TRY(intToSize(value));
        return true;
    case MemberDef::UInt64:
        fieldAt<uint64_t>(object, def) = TRY(toUInt64(value));
        return true;
    case MemberDef::Double:
        fieldAt<double>(object, def) = TRY(toDouble(value));
        return true;
    case MemberDef::Object:
        if (!fieldAt<JSValue>(object, def) && !value && (def.flags & MayBeUnset))
            return attributeError("%U", self->name);
        didReplace(object.asCell(), std::exchange(fieldAt<JSValue>(object, def), value), value);
        vm().writeBarrier(object.asCell(), value);
        return true;
    case MemberDef::Property:
        break;
    }
    JSObject* instance = asObject(object);
    if (isForeign(instance))
        return setOwnProperty(instance, self->key(), value) || (swallow(ty().KeyError) && attributeError("%U", self->name));
    unsigned attributes = 0;
    JSValue old = storedProperty(instance, self->key(), attributes);
    if (!value && (!old || !attributes))
        return attributeError("%U", self->name);
    TRY(mayChange(instance, self->name, !value ? Change::Remove : old && attributes ? Change::Replace : Change::Add));
    if (!attributes && std::exchange(old, { }))
        instanceDict(instance);
    return replaceProperty(instance, self->key(), old, value, static_cast<unsigned>(PropertyAttribute::DontEnum));
}

PY_TYPE(getset_descriptor, "getset_descriptor", PyGetSetDescriptor, object)
SHARE(getset_descriptor, descriptor, __qualname__)
GETTER(getset_descriptor, __objclass__)(PyDescriptor* self) { return self->owner; }
MEMBER(getset_descriptor, __name__, name)
GETTER(getset_descriptor, __doc__)(PyGetSetDescriptor* self) { return newStrOrNone(self->def->closure ? static_cast<const char*>(self->def->closure[-1]) : self->def->doc); }
SLOT(getset_descriptor, tp_repr)(PyDescriptor* self) { return describe(self, "attribute"); }
SLOT(getset_descriptor, tp_descr_get)(PyGetSetDescriptor* self, JSValue object, JSValue)
{
    if (!object)
        return self;
    UNLESS_IMITATED(object, getFromImitation(self, object))
    TRY(appliesTo(self, object) && (self->owner == ty().object || mayHaveEffects()));
    return self->def->get ? self->def->closure ? getFromExtension(*self->def, object) : self->def->get(object) : attributeError("attribute '%U' of '%.100s' objects is not readable", self->name, self->owner);
}
SLOT(getset_descriptor, tp_descr_set)(PyGetSetDescriptor* self, JSValue object, JSValue value)
{
    TRY(appliesTo(self, object = isInstanceOf(object, self->owner) ? object : selfForNativeCode(object)));
    return self->def->set ? self->def->closure ? setInExtension(*self->def, object, value) : self->def->set(object, value) : attributeError("attribute '%U' of '%.100s' objects is not writable", self->name, self->owner);
}

struct PyMethodWrapper : PyCallable {
    PY_CELL(PyMethodWrapper, PyCallable)
    PY_FIELDS(PyWrapperDescriptor*, descriptor, JSValue, self)
};

JSValue descriptorBehind(JSValue method, JSValue self)
{
    if (!isBuiltin(method))
        return isMethod(method) ? as<PyMethod>(method)->self == self ? as<PyMethod>(method)->function.get() : JSValue() : isLaidOutAs<PyMethodWrapper>(method) && as<PyMethodWrapper>(method)->self == self ? as<PyMethodWrapper>(method)->descriptor.get() : nullptr;
    JSValue found = TRY(as<PyBuiltin>(method)->self == self ? typeOf(self)->lookup(intern(as<PyBuiltin>(method)->def->name)) : JSValue());
    return isExactly(found, ty().method_descriptor) && as<PyMethodDescriptor>(found)->def == as<PyBuiltin>(method)->def ? found : JSValue();
}

PY_TYPE(wrapper_descriptor, "wrapper_descriptor", PyWrapperDescriptor, object)
SHARE(wrapper_descriptor, descriptor, __reduce__, __qualname__)
GETTER(wrapper_descriptor, __objclass__)(PyDescriptor* self) { return self->owner; }
MEMBER(wrapper_descriptor, __name__, name)
GETTER(wrapper_descriptor, __doc__)(PyWrapperDescriptor* self) { return self->ownerForC ? docOfWrapper(self) : newStr(self->def->doc); }
GETTER(wrapper_descriptor, __text_signature__)(PyWrapperDescriptor* self) { return newStrOrNone(self->def->signature); }
SLOT(wrapper_descriptor, tp_repr)(PyDescriptor* self) { return describe(self, "slot wrapper"); }
SLOT(wrapper_descriptor, tp_descr_get)(PyWrapperDescriptor* self, JSValue object, JSValue)
{
    if (!object)
        return self;
    UNLESS_IMITATED(object, getFromImitation(self, object))
    TRY(appliesTo(self, object));
    auto* wrapper = make<PyMethodWrapper>(ty().method_wrapper);
    wrapper->descriptor = self;
    wrapper->self = object;
    return wrapper;
}
SLOT(wrapper_descriptor, tp_call)(PyWrapperDescriptor* self, const Args& args)
{
    TRY(needsArgument(self, args));
    UNLESS_IMITATED(args[0], apply(TRY(getFromImitation(self, args[0])), args.dropFirst()))
    if (!isInstanceOf(args[0], self->owner))
        return typeError("descriptor '%U' requires a '%.100s' object but received a '%.100s'", self->name, self->owner, args[0]);
    return self->def->call(self->wrapped, args[0], args.dropFirst());
}

PY_TYPE(method_wrapper, "method-wrapper", PyMethodWrapper, object)
MEMBER(method_wrapper, __self__, self)
SLOT(method_wrapper, tp_richcompare)(PyMethodWrapper* a, JSValue b, CompareOp op)
{
    if ((op != EQ && op != NE) || !isExactly(b, ty().method_wrapper))
        return NotImplemented;
    return pyBool((a->descriptor == as<PyMethodWrapper>(b)->descriptor && isSame(a->self, as<PyMethodWrapper>(b)->self)) == (op == EQ));
}
SLOT(method_wrapper, tp_hash)(PyMethodWrapper* self) { return combineHashes(*identityHash(self->self), hashPointer(self->descriptor)); }
SLOT(method_wrapper, tp_repr)(PyMethodWrapper* self) { return format("<method-wrapper '%U' of %s object at %p>", self->descriptor->name, self->self, self->self); }
SLOT(method_wrapper, tp_call)(PyMethodWrapper* self, const Args& args) { return self->descriptor->def->call(self->descriptor->wrapped, self->self, args); }
DEF(method_wrapper, __reduce__)(PyMethodWrapper* self) { return reduceToGetAttr(self->self, self->descriptor->name); }
GETTER(method_wrapper, __objclass__)(PyMethodWrapper* self) { return self->descriptor->owner; }
GETTER(method_wrapper, __name__)(PyMethodWrapper* self) { return self->descriptor->name; }
GETTER(method_wrapper, __qualname__)(PyMethodWrapper* self) { return descriptor_get___qualname__(self->descriptor); }
GETTER(method_wrapper, __doc__)(PyMethodWrapper* self) { return wrapper_descriptor_get___doc__(self->descriptor); }
GETTER(method_wrapper, __text_signature__)(PyMethodWrapper* self) { return newStrOrNone(self->descriptor->def->signature); }

struct PyMappingProxy : PyObject {
    PY_CELL(PyMappingProxy, PyObject)
    PY_FIELDS(JSValue, mapping, PyType*, foreignClass)
    JSValue current() { return foreignClass ? dictOfForeignClass(foreignClass) : mapping.get(); }
};
extern TypeSpec OrderedDict_spec;

JSValue newMappingProxy(JSValue mapping)
{
    if (!isMapping(mapping) || isList(mapping) || isArrayLike(mapping) || isTuple(mapping))
        return typeError("mappingproxy() argument must be a mapping, not %s", mapping);
    auto* proxy = make<PyMappingProxy>(ty().mappingproxy);
    proxy->mapping = mapping;
    return proxy;
}
JSValue viewOfDict(PyType* type)
{
    JSValue proxy = newMappingProxy(type->dict());
    return as<PyMappingProxy>(proxy)->foreignClass = type->isDefinedInJS ? type : nullptr, proxy;
}

static JSValue mappingBehind(JSValue object) { return isExactly(object, ty().mappingproxy) ? as<PyMappingProxy>(object)->current() : object; }

PY_TYPE(mappingproxy, "mappingproxy", PyMappingProxy, object)
NEW(mappingproxy)(PyType*, JSValue mapping) { return newMappingProxy(mapping); }
SLOT(mappingproxy, mp_length)(PyMappingProxy* self) { return length(TRY(self->current())); }
SLOT(mappingproxy, mp_subscript)(PyMappingProxy* self, JSValue key) { return !self->foreignClass ? getItem(self->mapping, key) : TRY(findInForeignClass(self->foreignClass, key)) ?: keyError(key); }
SLOT(mappingproxy, sq_contains)(PyMappingProxy* self, JSValue key) { return !self->foreignClass ? contains(self->mapping, key) : !!TRY(findInForeignClass(self->foreignClass, key)); }
SLOT(mappingproxy, nb_or)(JSValue left, JSValue right) { return bitOr(TRY(mappingBehind(left)), TRY(mappingBehind(right))); }
SLOT(mappingproxy, nb_inplace_or)(JSValue self, JSValue) { return typeError("'|=' is not supported by %s; use '|' instead", self); }
SLOT(mappingproxy, tp_iter)(PyMappingProxy* self) { return iter(TRY(self->current())); }
SLOT(mappingproxy, tp_hash)(PyMappingProxy* self) { return hash(self->mapping); }
SLOT(mappingproxy, tp_str)(PyMappingProxy* self) { return strObject(TRY(self->current())); }
SLOT(mappingproxy, tp_repr)(PyMappingProxy* self) { return format("mappingproxy(%R)", TRY(self->current())); }
SLOT(mappingproxy, tp_richcompare)(PyMappingProxy* self, JSValue other, CompareOp op)
{
    if (op != EQ && op != NE)
        return NotImplemented;
    bool mayLeak = isExactDict(self->mapping) && !self->foreignClass && !isExactAnyDict(other) && !isExactly(other, ty().mappingproxy) && !isExactly(other, TYPE(OrderedDict));
    return richCompare(mayLeak ? TRY(asDict(self->mapping)->copy()) : TRY(self->current()), other, op);
}
DEF(mappingproxy, get)(PyMappingProxy* self, JSValue key, JSValue otherwise) { return !self->foreignClass ? callMethod(self->mapping, ID(get), key, otherwise) : TRY(findInForeignClass(self->foreignClass, key)) ?: otherwise; }
DEF(mappingproxy, keys)(PyMappingProxy* self) { return callMethod(TRY(self->current()), ID(keys)); }
DEF(mappingproxy, values)(PyMappingProxy* self) { return callMethod(TRY(self->current()), ID(values)); }
DEF(mappingproxy, items)(PyMappingProxy* self) { return callMethod(TRY(self->current()), ID(items)); }
DEF(mappingproxy, copy)(PyMappingProxy* self) { return callMethod(TRY(self->current()), ID(copy)); }
DEF(mappingproxy, __reversed__)(PyMappingProxy* self) { return callMethod(TRY(self->current()), ID(__reversed__)); }

PY_TYPE(property, "property", PyProperty, object)
MEMBER(property, fget, getter)
MEMBER(property, fset, setter)
MEMBER(property, fdel, deleter)
MEMBER(property, __doc__, doc, Writable)

static Maybe propertyName(PyProperty* self) { return self->name || !self->getter ? self->name.get() : getOptionalAttr(self->getter, ID(__name__)); }

static Failure missingAccessor(PyProperty* self, JSValue object, const char* kind)
{
    if (JSValue name = TRY(propertyName(self)))
        return attributeError("property %R of %R object has no %s", name, shownTypeOf(object)->qualnameObject(), kind);
    return attributeError("property of %R object has no %s", shownTypeOf(object)->qualnameObject(), kind);
}

SLOT(property, tp_descr_get)(PyProperty* self, JSValue object, JSValue)
{
    if (!object || isNone(object))
        return self;
    return self->getter ? applyWithSelf(self->getter, object, { }) : missingAccessor(self, object, "getter");
}

SLOT(property, tp_descr_set)(PyProperty* self, JSValue object, JSValue value)
{
    if (value)
        return self->setter ? !!applyWithSelf(self->setter, object, { value }) : missingAccessor(self, object, "setter");
    return self->deleter ? !!applyWithSelf(self->deleter, object, { }) : missingAccessor(self, object, "deleter");
}

static JSValue copyProperty(PyProperty* self, JSValue getter, JSValue setter, JSValue deleter)
{
    auto choose = [](JSValue given, JSValue old) { return isNone(given) ? orNone(old) : given; };
    getter = choose(getter, self->getter);
    JSValue result = TRY(call(typeOf(self), getter, choose(setter, self->setter), choose(deleter, self->deleter), self->usesGetterDoc && !isNone(getter) ? None : orNone(self->doc)));
    if (isInstanceOf(result, ty().property))
        as<PyProperty>(result)->name = self->name;
    return result;
}

DEF(property, getter)(PyProperty* self, JSValue function) { return copyProperty(self, function, None, None); }
DEF(property, setter)(PyProperty* self, JSValue function) { return copyProperty(self, None, function, None); }
DEF(property, deleter)(PyProperty* self, JSValue function) { return copyProperty(self, None, None, function); }
DEF(property, __set_name__)(PyProperty* self, const Args& args)
{
    if (args.size() != 2)
        return typeError("__set_name__() takes 2 positional arguments but %zd were given", args.size());
    self->name = args[1];
    return None;
}

INIT(property)(PyProperty* self, JSValue getter, JSValue setter, JSValue deleter, JSValue doc)
{
    auto replace = [mayBeInUse = self->getter || self->setter](auto& field, JSValue value) { mayBeInUse ? descriptorWillChange() : void(), field = unlessNone(value), settle(); };
    replace(self->getter, getter), replace(self->setter, setter), replace(self->deleter, deleter), replace(self->doc, None), replace(self->name, None);
    self->usesGetterDoc = false;
    if (isNone(doc) && !isNone(getter)) {
        doc = orNone(TRY(getOptionalAttr(getter, ID(__doc__))));
        self->usesGetterDoc = !isNone(doc);
    }
    if (!isExactly(self, ty().property))
        return setAttr(self, ID(__doc__), doc) || (!self->usesGetterDoc && swallow(ty().AttributeError));
    self->doc = unlessNone(doc);
    return true;
}

GETTER(property, __name__)(PyProperty* self)
{
    JSValue name = TRY(propertyName(self));
    return name ? name : attributeError("'property' object has no attribute '__name__'");
}
SETTER(property, __name__)(PyProperty* self, JSValue value)
{
    self->name = value;
    return true;
}
GETTER(property, __isabstractmethod__)(PyProperty* self) { return pyBool(TRY(isAbstract(self->getter)) || TRY(isAbstract(self->setter)) || TRY(isAbstract(self->deleter))); }

PY_TYPE(builtin_method, "builtin_method", PyBuiltin, builtin_function_or_method)
PyBuiltin* newBuiltin(const MethodDef& def, JSValue self, JSValue module)
{
    auto* function = make<PyBuiltin>(def.style == MethodDef::DefiningClass ? TYPE(builtin_method) : ty().builtin_function_or_method);
    function->def = &def;
    if (initialize(function->self, self, function->module, module); module)
        noteIfKnown(function);
    return function;
}

static bool isUnbound(PyBuiltin* self) { return !self->self || isModule(self->self); }

PY_TYPE(builtin_function_or_method, "builtin_function_or_method", PyBuiltin, object)
MEMBER(builtin_function_or_method, __module__, module, Writable)
GETTER(builtin_function_or_method, __doc__)(PyBuiltin* self) { return docOf(self->def); }
GETTER(builtin_function_or_method, __text_signature__)(PyBuiltin* self) { return signatureOf(self->def); }
GETTER(builtin_function_or_method, __name__)(PyBuiltin* self) { return newStr(self->def->name); }
GETTER(builtin_function_or_method, __self__)(PyBuiltin* self) { return self->def->kind == MethodDef::Staticmethod ? None : orNone(self->self); }
GETTER(builtin_function_or_method, __qualname__)(PyBuiltin* self)
{
    if (isUnbound(self))
        return newStr(self->def->name);
    JSValue typeName = TRY(getAttr(isType(self->self) ? self->self.get() : typeOf(self->self), ID(__qualname__)));
    return isStr(typeName) ? format("%S.%s", typeName, self->def->name) : typeError("<method>.__class__.__qualname__ is not a unicode object");
}
DEF(builtin_function_or_method, __reduce__)(PyBuiltin* self) { return isUnbound(self) ? newStr(self->def->name) : reduceToGetAttr(self->self, newStr(self->def->name)); }
SLOT(builtin_function_or_method, tp_repr)(PyBuiltin* self)
{
    return isUnbound(self) ? format("<built-in function %s>", self->def->name) : format("<built-in method %s of %s object at %p>", self->def->name, self->self, self->self);
}
SLOT(builtin_function_or_method, tp_richcompare)(PyBuiltin* a, JSValue b, CompareOp op)
{
    if ((op != EQ && op != NE) || !isBuiltin(b))
        return NotImplemented;
    return pyBool((isSame(a->self, as<PyBuiltin>(b)->self) && a->def == as<PyBuiltin>(b)->def) == (op == EQ));
}
SLOT(builtin_function_or_method, tp_hash)(PyBuiltin* self) { return combineHashes(*identityHash(orNone(self->self)), hashPointer(self->def)); }
SLOT(builtin_function_or_method, tp_call)(PyBuiltin* self, const Args& args) { return callNative(*self->def, self, self->self, args); }

PyMethod* newMethod(JSValue function, JSValue self, bool isFresh)
{
    if (JSValue known = isFresh ? JSValue() : lentMethod(std::bit_cast<void*>(function), self)) [[unlikely]]
        return as<PyMethod>(known);
    PyCallee* form = function && isFunction(function) ? as<PyFunction>(function)->methodForm() : nullptr;
    auto* method = make<PyMethod>(ty().method, form ? rt().methodExecutable : rt().callSlotExecutable);
    return retain(form ?: function), initialize(method->form, form, method->function, function, method->self, self), method;
}

PY_TYPE(method, "method", PyMethod, object)
MEMBER(method, __func__, function)
MEMBER(method, __self__, self)
NEW(method)(PyType*, JSValue function, JSValue instance)
{
    if (!isCallable(function))
        return typeError("first argument must be callable");
    return isNone(instance) ? typeError("instance must not be None") : newMethod(function, instance);
}
DEF(method, __reduce__)(PyMethod* self)
{
    JSValue name = TRY(getAttr(self->function, ID(__name__)));
    if (isStr(name))
        name = TRY(mangle(asStr((isType(self->self) ? asType(self->self) : typeOf(self->self))->nameObject()), asStr(name)));
    return reduceToGetAttr(self->self, name);
}
GETTER(method, __doc__)(PyMethod* self) { return getAttr(self->function, ID(__doc__)); }
SLOT(method, tp_getattro)(PyMethod* self, JSValue name) { return (isStr(name) || hash(name) || (clearError(), false)) && isStr(name) && ty().method->lookup(name) ? genericGetAttr(self, name) : getAttr(self->function, name); }
SLOT(method, tp_richcompare)(PyMethod* a, JSValue b, CompareOp op)
{
    if ((op != EQ && op != NE) || !isMethod(b))
        return NotImplemented;
    return pyBool((TRY(equals(a->function, as<PyMethod>(b)->function)) && isSameObject(a->self, as<PyMethod>(b)->self)) == (op == EQ));
}
SLOT(method, tp_repr)(PyMethod* self)
{
    JSValue name = TRY(getOptionalAttr(self->function, ID(__qualname__)));
    if (!name)
        name = TRY(getOptionalAttr(self->function, ID(__name__)));
    return format("<bound method %U of %R>", name && isStr(name) ? name : STR("?"), self->self);
}
SLOT(method, tp_hash)(PyMethod* self) { return combineHashes(*identityHash(self->self), TRY(hash(self->function))); }
SLOT(method, tp_descr_get)(JSValue self, JSValue, JSValue) { return self; }
SLOT(method, tp_call)(PyMethod* self, const Args& args) { return args.checkKeywords() ? applyWithSelf(self->function, self->self, args) : JSValue(); }

static bool setCallable(PyMethodDecorator* self, JSValue callable)
{
    if (self->callable == callable)
        return true;
    if (self->callable)
        descriptorWillChange();
    self->callable = callable, settle(), callable = noted(self->callable);
    for (JSString* name : tidily(std::array { ID(__module__), ID(__name__), ID(__qualname__), ID(__doc__) })) {
        if (JSValue value = TRY(getOptionalAttr(callable, name)))
            TRY(setAttr(self, name, value));
    }
    return true;
}

static JSValue decorate(PyType* type, JSValue callable)
{
    auto* result = allocateAs<PyMethodDecorator>(type);
    TRY(setCallable(result, callable));
    return result;
}
JSValue newClassMethod(JSValue callable) { return decorate(ty().classmethod, callable); }
JSValue newStaticMethod(JSValue callable) { return decorate(ty().staticmethod, callable); }

static JSValue wrappedAttribute(PyMethodDecorator* self, JSString* name)
{
    PyDict* dict = instanceDict(self);
    if (JSValue value = TRY(dict->find(name)))
        return value;
    JSValue value = TRY(getAttr(self->callable, name));
    TRY(dict->set(name, value));
    return value;
}

static bool setWrappedAttribute(PyMethodDecorator* self, JSString* name, JSValue value)
{
    if (value)
        return instanceDict(self)->set(name, value);
    return TRY(instanceDict(self)->pop(name)) || attributeError("'%.200s' object has no attribute '%U'", isInstanceOf(self, ty().classmethod) ? ty().classmethod : ty().staticmethod, name);
}

PY_TYPE(classmethod, "classmethod", PyMethodDecorator, object)
MEMBER(classmethod, __func__, callable)
MEMBER(classmethod, __wrapped__, callable)
NEW(classmethod)(PyType* type, const Args& args) { return unpackArgs("classmethod", args, 1, 1) ? decorate(type, args[0]) : JSValue(); }
INIT(classmethod)(PyMethodDecorator* self, const Args& args) { return unpackArgs("classmethod", args, 1, 1) && setCallable(self, args[0]); }
SLOT(classmethod, tp_repr)(PyMethodDecorator* self) { return format("<classmethod(%R)>", self->callable); }
SLOT(classmethod, tp_descr_get)(PyMethodDecorator* self, JSValue object, JSValue type) { return newMethod(self->callable, type ? type : typeOf(object)); }
GETTER(classmethod, __isabstractmethod__)(PyMethodDecorator* self) { return pyBool(isAbstract(self->callable)); }
GETTER(classmethod, __annotations__)(PyMethodDecorator* self) { return wrappedAttribute(self, ID(__annotations__)); }
SETTER(classmethod, __annotations__)(PyMethodDecorator* self, JSValue value) { return setWrappedAttribute(self, ID(__annotations__), value); }
GETTER(classmethod, __annotate__)(PyMethodDecorator* self) { return wrappedAttribute(self, ID(__annotate__)); }
SETTER(classmethod, __annotate__)(PyMethodDecorator* self, JSValue value) { return setWrappedAttribute(self, ID(__annotate__), value); }

PY_TYPE(staticmethod, "staticmethod", PyMethodDecorator, object)
SHARE(staticmethod, classmethod, __isabstractmethod__, __annotations__, __annotate__)
MEMBER(staticmethod, __func__, callable)
MEMBER(staticmethod, __wrapped__, callable)
NEW(staticmethod)(PyType* type, const Args& args) { return unpackArgs("staticmethod", args, 1, 1) ? decorate(type, args[0]) : JSValue(); }
INIT(staticmethod)(PyMethodDecorator* self, const Args& args) { return unpackArgs("staticmethod", args, 1, 1) && setCallable(self, args[0]); }
SLOT(staticmethod, tp_repr)(PyMethodDecorator* self) { return format("<staticmethod(%R)>", self->callable); }
SLOT(staticmethod, tp_descr_get)(PyMethodDecorator* self, JSValue, JSValue) { return self->callable; }
SLOT(staticmethod, tp_call)(PyMethodDecorator* self, const Args& args) { return apply(self->callable, args); }

#include "PyDescriptor.inc"

} // namespace JSC::Py
