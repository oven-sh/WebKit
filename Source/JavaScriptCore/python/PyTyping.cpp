#include "config.h"
#include "PyCode.h"

namespace JSC::Py {

template<typename... Arguments> static JSValue callTyping(JSString* name, const Arguments&... arguments) { return call(importAttr(ID(typing), name), arguments...); }
static JSValue callerModule() { return orNone(TRY_OR(return None, shownFunction())->module); }
static PyTuple* asArgs(JSValue item) { return isTuple(item) ? asTuple(item) : tupleOf(item); }
static ssize indexIn(Values items, JSValue item) { return std::ranges::find_if(items, [&](JSValue other) { return isSame(item, other); }) - items.begin(); }

JSValue typeRepr(JSValue type)
{
    if (type == ellipsis() || type == ty().NoneType)
        return type == ellipsis() ? STR("...") : STR("None");
    JSValue qualname = TRY(hasAttr(type, ID(__origin__))) && TRY(hasAttr(type, ID(__args__))) ? JSValue() : TRY(getOptionalAttr(type, ID(__qualname__)));
    JSValue module = qualname ? unlessNone(TRY(getOptionalAttr(type, ID(__module__)))) : JSValue();
    return !module ? repr(type) : isStr(module) && equalStrings(asStr(module), ID(builtins)) ? str(qualname) : format("%S.%S", module, qualname);
}

static bool appendTypes(StrBuilder& builder, FastSequence items, const char* separator, bool expandsLists = false)
{
    PoolScope poolScope;
    for (ssize i = 0, size = items.size(), mark = pool.size; i < size; ++i, drainPool(mark)) {
        builder.append(i ? separator : "");
        if (i >= items.size())
            return indexError("list index out of range");
        if (!expandsLists || !isExactList(items[i]))
            builder.append(asStr(TRY(typeRepr(items[i]))));
        else {
            builder.append('[');
            TRY(appendTypes(builder, FastSequence(items[i]), separator));
            builder.append(']');
        }
    }
    return true;
}

// GenericAlias

struct PyGenericAlias : PyObject {
    PY_CELL(PyGenericAlias, PyObject)
    PY_FIELDS(JSValue, origin, PyTuple*, args, PyTuple*, parameters)
    bool isStarred { false };
};

static PyTuple* makeParameters(JSValue args)
{
    TRY(checkStack(" in __parameter__ calculation"));
    PyList* parameters = newList();
    for (JSValue arg : tidily(*(isTuple(args) ? asTuple(args) : TRY(toTuple(args))))) {
        if (isType(arg))
            continue;
        JSValue more = TRY(hasAttr(arg, ID(__typing_subst__))) ? tupleOf(arg) : TRY(getOptionalAttr(arg, ID(__parameters__)));
        if (!more && (isTuple(arg) || givesList(arg)))
            more = TRY(makeParameters(arg));
        for (JSValue parameter : more && isTuple(more) ? asTuple(more)->span() : Values { })
            TRY(indexIn(parameters->span(), parameter) < parameters->size() || parameters->append(parameter));
    }
    return parameters->toTuple();
}
static PyTuple* parametersOf(PyGenericAlias* self) { return self->parameters ?: (self->parameters = TRY(makeParameters(self->args))); }

static JSValue substituteIn(JSValue object, PyTuple* parameters, PyTuple* items)
{
    JSValue own = TRY(getOptionalAttr(object, ID(__parameters__)));
    if (!own || !isTuple(own) || !asTuple(own)->size())
        return object;
    PyList* args = newList();
    for (JSValue arg : *asTuple(own)) {
        ssize i = indexIn(parameters->span(), arg);
        TRY(i == parameters->size() ? args->append(arg) : typeOf(arg)->tp_iter && isTuple(items->at(i)) ? args->extend(asTuple(items->at(i))->span()) : args->append(items->at(i)));
    }
    return getItem(object, args->toTuple());
}

static PyTuple* substituteParameters(JSValue self, JSValue args, PyTuple* parameters, JSValue item)
{
    if (!parameters->size())
        return typeError("%R is not a generic class", self);
    PoolMark mark;
    PyList* unpacked = newList();
    for (JSValue arg : tidily(*asArgs(item))) {
        JSValue inner = isType(arg) ? JSValue() : TRY(getOptionalAttr(arg, ID(__typing_unpacked_tuple_args__)));
        TRY(inner && isTuple(inner) && !(asTuple(inner)->size() && asTuple(inner)->span().back() == ellipsis()) ? unpacked->extend(TRY(FastSequence::of(inner, "can only assign an iterable")).span()) : unpacked->append(arg));
    }
    item = mark.returning(unpacked->toTuple());
    for (JSValue parameter : *parameters) {
        if (JSValue prepare = unlessNone(TRY(getOptionalAttr(parameter, ID(__typing_prepare_subst__)))))
            item = mark.returning(TRY(call(prepare, self, asArgs(item))));
    }
    PyTuple* items = asArgs(item);
    if (items->size() != parameters->size())
        return typeError("Too %s arguments for %R; actual %zd, expected %zd", items->size() > parameters->size() ? "many" : "few", self, items->size(), parameters->size());
    PyList* result = newList();
    for (JSValue arg : tidily(*(isTuple(args) ? asTuple(args) : TRY(toTuple(args))))) {
        if (isType(arg) || isTuple(arg) || givesList(arg)) {
            JSValue substituted = isType(arg) ? arg : TRY(substituteParameters(self, arg, parameters, item));
            result->append(isList(arg) ? toList(substituted) : substituted);
            continue;
        }
        bool unpacks = TRY(isTrue(TRY(getOptionalAttr(arg, ID(__typing_is_unpacked_typevartuple__))) ?: False));
        JSValue substitute = TRY(getOptionalAttr(arg, ID(__typing_subst__)));
        ssize i = indexIn(parameters->span(), arg);
        if (substitute && i == parameters->size())
            return typeError("argument %R with __typing_subst__ was not found in __parameters__", arg);
        JSValue substituted = TRY(substitute ? callOnce(substitute, items->at(i)) : substituteIn(arg, parameters, items));
        if (unpacks && !isTuple(substituted))
            return typeError("expected __typing_subst__ of %T objects to return a tuple, not %T", arg, substituted);
        TRY(unpacks ? result->extend(asTuple(substituted)->span()) : result->append(substituted));
    }
    return result->toTuple();
}

static JSValue newAlias(PyType* type, JSValue origin, JSValue args, bool isStarred)
{
    auto* self = make<PyGenericAlias>(type);
    self->origin = origin;
    self->args = asArgs(args);
    self->isStarred = isStarred;
    return self;
}
JSValue newGenericAlias(JSValue origin, JSValue args, bool isStarred) { return newAlias(ty().GenericAlias, origin, args, isStarred); }
JSValue genericAliasMethod(JSValue cls, const Args& args) { return newGenericAlias(cls, args[0]); }

constexpr const char* ownAttributes[] = { "__bases__", "__copy__", "__deepcopy__",
    "__class__", "__origin__", "__args__", "__unpacked__", "__parameters__", "__typing_unpacked_tuple_args__", "__mro_entries__", "__reduce_ex__", "__reduce__" };

PY_TYPE(GenericAlias, "types.GenericAlias", PyGenericAlias, object)
PY_TYPE(alias_iterator, "generic_alias_iterator", PyIndexIterator, object)
NEW(GenericAlias)(PyType* type, const Args& args) { return unpackArgs("GenericAlias", args, 2, 2) ? newAlias(type, args[0], args[1], false) : JSValue(); }
SLOT(GenericAlias, tp_repr)(PyGenericAlias* self)
{
    StrBuilder builder;
    TRY(builder.appendFormat("%s%U[", self->isStarred ? "*" : "", TRY(typeRepr(self->origin))) && appendTypes(builder, FastSequence(self->args), ", ", true));
    builder.append(self->args->size() ? "]" : "()]");
    return builder.finish();
}
SLOT(GenericAlias, mp_subscript)(PyGenericAlias* self, JSValue item) { return newGenericAlias(self->origin, TRY(substituteParameters(self, self->args, TRY(parametersOf(self)), item)), self->isStarred); }
SLOT(GenericAlias, tp_hash)(PyGenericAlias* self) { return TRY(hash(self->origin)) ^ TRY(hash(self->args)); }
SLOT(GenericAlias, tp_call)(PyGenericAlias* self, const Args& args)
{
    JSValue object = TRY(apply(self->origin, args));
    return setAttr(object, ID(__orig_class__), self) || swallow(ty().AttributeError) || swallow(ty().TypeError) ? object : JSValue();
}
SLOT(GenericAlias, tp_getattro)(PyGenericAlias* self, JSValue name)
{
    return !isStr(name) || std::ranges::any_of(ownAttributes, [&](const char* own) { return equalStrings(asStr(name), own); }) ? genericGetAttr(self, name) : getAttr(self->origin, name);
}
SLOT(GenericAlias, tp_richcompare)(PyGenericAlias* self, JSValue other, CompareOp op)
{
    if (!isInstanceOf(other, ty().GenericAlias) || (op != EQ && op != NE))
        return NotImplemented;
    auto* alias = as<PyGenericAlias>(other);
    JSValue result = self->isStarred == alias->isStarred && TRY(equals(self->origin, alias->origin)) ? TRY(richCompare(self->args, alias->args, EQ)) : False;
    return op == EQ ? result : pyBool(!result.isTrue());
}
SLOT(GenericAlias, tp_iter)(JSValue self) { return PyIndexIterator::create(TYPE(alias_iterator), self); }
USE_SLOT(GenericAlias, nb_or, unionOf)
DEF(GenericAlias, __mro_entries__)(PyGenericAlias* self, JSValue) { return tupleOf(self->origin); }
DEF(GenericAlias, __instancecheck__)(JSValue, JSValue) { return typeError("isinstance() argument 2 cannot be a parameterized generic"); }
DEF(GenericAlias, __subclasscheck__)(JSValue, JSValue) { return typeError("issubclass() argument 2 cannot be a parameterized generic"); }
DEF(GenericAlias, __reduce__)(PyGenericAlias* self)
{
    return self->isStarred ? tupleOf(TRY(builtin(ID(next))), tupleOf(iter(newGenericAlias(self->origin, self->args)))) : tupleOf(typeOf(self), tupleOf(self->origin, self->args));
}
DEF(GenericAlias, __dir__)(PyGenericAlias* self)
{
    JSValue names = TRY(dir(self->origin));
    for (const char* name : std::span(ownAttributes).subspan(3))
        TRY(TRY(contains(names, intern(name))) || asList(names)->append(intern(name)));
    return names;
}
MEMBER(GenericAlias, __origin__, origin)
MEMBER(GenericAlias, __args__, args)
MEMBER(GenericAlias, __unpacked__, isStarred)
GETTER(GenericAlias, __parameters__)(PyGenericAlias* self) { return parametersOf(self); }
GETTER(GenericAlias, __typing_unpacked_tuple_args__)(PyGenericAlias* self) { return self->isStarred && self->origin == ty().tuple ? self->args : None; }
SLOT(alias_iterator, tp_iternext)(PyIndexIterator* self)
{
    auto* alias = as<PyGenericAlias>(TRY(self->sequence.take() ?: raiseObject(ty().StopIteration)));
    return newGenericAlias(alias->origin, alias->args, true);
}
DEF(alias_iterator, __reduce__)(PyIndexIterator* self)
{
    JSValue function = TRY(builtin(ID(iter)));
    return tupleOf(function, tupleOf(self->sequence.get() ?: emptyTuple()));
}

// Union

struct PyUnion : PyGenericAlias {
    PY_CELL(PyUnion, PyGenericAlias)
    PY_FIELDS(PySet*, hashable, PyTuple*, unhashable)
};
PY_TYPE(Union, "typing.Union", PyUnion, object)
PY_TYPE(sentinel, "sentinel", PySentinel, object)
PY_TYPE(TypeAliasType, "typing.TypeAliasType", PyTypeAlias, object)
PyTuple* unionArgs(JSValue value) { return as<PyUnion>(value)->args; }
static bool isUnionable(JSValue value) { return isNone(value) || isType(value) || isExactly(value, TYPE(sentinel)) || isInstanceOf(value, ty().GenericAlias) || isExactly(value, ty().Union) || isExactly(value, TYPE(TypeAliasType)); }

static JSValue unionOfAll(Values members)
{
    PyList* args = newList();
    PyList* unhashable = newList();
    PySet* hashable = newSet();
    for (JSValue member : members) {
        for (JSValue arg : tidily(isExactly(member, ty().Union) ? unionArgs(member)->span() : Values { &member, 1 })) {
            arg = isNone(arg) ? ty().NoneType : isUnionable(arg) ? arg : TRY(callTyping(ID(_type_check), arg, STR("Union[arg, ...]: each arg must be a type.")));
            bool isHashable = !!hash(arg);
            clearError();
            TRY(TRY(isHashable ? hashable->contains(arg) : contains(unhashable, arg)) || ((isHashable ? hashable->add(arg) : unhashable->append(arg)) && args->append(arg)));
        }
    }
    if (args->size() < 2)
        return args->size() ? args->at(0) : typeError("Cannot take a Union of no types.");
    auto* result = make<PyUnion>(ty().Union);
    result->args = args->toTuple();
    result->hashable = OWN(TRY(newFrozenSet(hashable)));
    result->unhashable = unhashable->toTuple();
    return result;
}
static JSValue checkedUnionOf(JSValue a, JSValue b) { return unionOfAll({ { a, b } }); }
JSValue unionOf(JSValue a, JSValue b) { return isUnionable(a) && isUnionable(b) ? checkedUnionOf(a, b) : NotImplemented; }

SLOT(Union, tp_hash)(PyUnion* self) { return !self->unhashable->size() ? hash(self->hashable) : std::ranges::all_of(*self->unhashable, [](JSValue item) { return SUCCEEDS(hash(item)); }) ? typeError("union contains %zd unhashable elements", self->unhashable->size()) : Size(); }
SLOT(Union, tp_richcompare)(PyUnion* self, JSValue value, CompareOp op)
{
    if (!isExactly(value, ty().Union) || (op != EQ && op != NE))
        return NotImplemented;
    auto* other = as<PyUnion>(value);
    bool isEqual = TRY(equals(self->hashable, other->hashable)) && self->unhashable->size() == other->unhashable->size();
    for (auto [a, b] : { std::pair { self, other }, { other, self } }) {
        for (JSValue arg : *a->unhashable)
            isEqual = isEqual && TRY(contains(b->unhashable, arg));
    }
    return pyBool(isEqual == (op == EQ));
}
SLOT(Union, tp_repr)(PyUnion* self)
{
    StrBuilder builder;
    return appendTypes(builder, FastSequence(self->args), " | ") ? builder.finish() : nullptr;
}
SLOT(Union, mp_subscript)(PyUnion* self, JSValue item) { return unionOfAll(TRY(substituteParameters(self, self->args, TRY(parametersOf(self)), item))->span()); }
SLOT(Union, tp_getattro)(JSValue self, JSValue name) { return isStr(name) && equalStrings(asStr(name), ID(__module__)) ? getAttr(ty().Union, name) : genericGetAttr(self, name); }
USE_SLOT(Union, nb_or, checkedUnionOf)
SHARE(Union, GenericAlias, __args__, __parameters__)
GETTER(Union, __name__)(JSValue) { return ID(Union); }
GETTER(Union, __qualname__)(JSValue) { return ID(Union); }
GETTER(Union, __origin__)(JSValue) { return ty().Union; }
CLASSMETHOD(Union, __class_getitem__)(JSValue, JSValue args) { return unionOfAll(isExactTuple(args) ? asTuple(args)->span() : Values { &args, 1 }); }
DEF(Union, __mro_entries__)(JSValue self, JSValue) { return typeError("Cannot subclass %R", self); }

// sentinel

struct PySentinel : PyObject { PY_CELL(PySentinel, PyObject) PY_FIELDS(JSValue, name, JSValue, module, JSValue, text) };
JSValue newSentinel(JSValue name, JSValue module, JSValue text)
{
    auto* self = make<PySentinel>(TYPE(sentinel));
    self->name = name;
    self->module = module;
    self->text = text ?: name;
    return self;
}
NEW(sentinel)(PyType*, StrObject name, JSValue text) { return isNone(text) || isStr(text) ? newSentinel(name, callerModule(), unlessNone(text)) : typeError("sentinel() argument 'repr' must be str or None, not %.50s", text); }
SLOT(sentinel, tp_repr)(PySentinel* self) { return self->text; }
USE_SLOT(sentinel, tp_hash, identityHash)
USE_SLOT(sentinel, tp_richcompare, objectRichCompare)
USE_SLOT(sentinel, nb_or, unionOf)
DEF(sentinel, __copy__)(JSValue self) { return self; }
DEF(sentinel, __deepcopy__)(JSValue self, JSValue) { return self; }
DEF(sentinel, __reduce__)(PySentinel* self) { return self->name; }
MEMBER(sentinel, __name__, name)
MEMBER(sentinel, __module__, module, MayBeUnset)

// Type parameters

PY_TYPE(NoDefaultType, "NoDefaultType", PyObject, object)
static JSValue noDefault() { return LAZY(TYPE(NoDefaultType)->allocate()); }
NEW(NoDefaultType)(PyType*, const Args& args) { return args.isEmpty() ? noDefault() : typeError("NoDefaultType takes no arguments"); }
SLOT(NoDefaultType, tp_repr)(JSValue) { return STR("typing.NoDefault"); }
DEF(NoDefaultType, __reduce__)(JSValue) { return ID(NoDefault); }

PY_TYPE(ConstEvaluator, "_typing._ConstEvaluator", PyBox, object)
SLOT(ConstEvaluator, tp_repr)(PyBox* self) { return format("<constevaluator %R>", self->value); }
SLOT(ConstEvaluator, tp_call)(PyBox* self, const Args& args)
{
    int kind;
    TRY(noKeywords("constevaluator.__call__", args) && parseTuple("constevaluator.__call__", args, 1, kind));
    if (kind != 4 || !isTuple(self->value))
        return kind == 4 ? typeRepr(self->value) : self->value;
    StrBuilder builder;
    return appendTypes(builder, FastSequence(self->value), ", ") ? format("(%U)", builder.finish()) : nullptr;
}
static JSValue evaluated(auto& value, JSValue evaluate, JSValue otherwise) { return value ? value : evaluate ? (value = call(evaluate)) : otherwise; }
static JSValue evaluator(JSValue value, JSValue evaluate) { return evaluate ?: value ? boxUnless(false, TYPE(ConstEvaluator), value) : None; }

struct PyTypeParameter : PyObject {
    PY_CELL(PyTypeParameter, PyObject)
    PY_FIELDS(JSValue, name, JSValue, bound, JSValue, evaluateBound, JSValue, constraints, JSValue, evaluateConstraints, JSValue, defaultValue, JSValue, evaluateDefault)
    void clearBeforeWeakRefs() { forEachField(this, [](auto& field) { field.clear(); }); }
    static PyTypeParameter* create(PyType* type, JSValue name)
    {
        auto* self = make<PyTypeParameter>(type);
        self->name = name;
        return self;
    }
    bool isCovariant { false };
    bool isContravariant { false };
    bool infersVariance { true };
};
PY_TYPE(TypeVar, "typing.TypeVar", PyTypeParameter, object)
PY_TYPE(ParamSpec, "typing.ParamSpec", PyTypeParameter, object)
PY_TYPE(TypeVarTuple, "typing.TypeVarTuple", PyTypeParameter, object)
PY_TYPE(ParamSpecArgs, "typing.ParamSpecArgs", PyBox, object)
PY_TYPE(ParamSpecKwargs, "typing.ParamSpecKwargs", PyBox, object)
PY_TYPE(Generic, "typing.Generic", PyInstance, object)

NEW(ParamSpec, "(name, *, bound=None, default=<unrepresentable>, covariant=False, contravariant=False, infer_variance=False)")(PyType* type, StrObject name, JSValue bound, JSValue defaultValue, bool isCovariant, bool isContravariant, bool infersVariance)
{
    if (isCovariant + isContravariant + infersVariance > 1)
        return valueError(isCovariant && isContravariant ? "Bivariant types are not supported." : "Variance cannot be specified with infer_variance.");
    auto* self = PyTypeParameter::create(type, name);
    self->bound = unlessNone(bound);
    self->defaultValue = defaultValue ?: noDefault();
    self->isCovariant = isCovariant;
    self->isContravariant = isContravariant;
    self->infersVariance = infersVariance;
    return setAttr(self, ID(__module__), callerModule()) ? self : nullptr;
}
NEW(TypeVar, "typevar(name, *constraints, bound=None, default=<unrepresentable>, covariant=False, contravariant=False, infer_variance=False)")(PyType* type, StrObject name, Values constraints, JSValue bound, JSValue defaultValue, bool isCovariant, bool isContravariant, bool infersVariance)
{
    auto* self = as<PyTypeParameter>(TRY(ParamSpec___new__(type, name, bound, defaultValue, isCovariant, isContravariant, infersVariance)));
    if (self->bound)
        self->bound = OWN(TRY(callTyping(ID(_type_check), bound, STR("Bound must be a type."))));
    if (constraints.size() == 1 || (constraints.size() && self->bound))
        return typeError(constraints.size() == 1 ? "A single constraint is not allowed" : "Constraints cannot be combined with bound=...");
    self->constraints = constraints.size() ? newTuple(constraints) : nullptr;
    return self;
}
SLOT(TypeVar, tp_repr)(PyTypeParameter* self) { return self->infersVariance ? self->name : JSValue(format("%c%U", self->isCovariant ? '+' : self->isContravariant ? '-' : '~', self->name)); }
USE_SLOT(TypeVar, nb_or, checkedUnionOf)
MEMBER(TypeVar, __name__, name)
MEMBER(TypeVar, __covariant__, isCovariant)
MEMBER(TypeVar, __contravariant__, isContravariant)
MEMBER(TypeVar, __infer_variance__, infersVariance)
GETTER(TypeVar, __bound__)(PyTypeParameter* self) { return evaluated(self->bound, self->evaluateBound, None); }
GETTER(TypeVar, __constraints__)(PyTypeParameter* self) { return evaluated(self->constraints, self->evaluateConstraints, emptyTuple()); }
GETTER(TypeVar, __default__)(PyTypeParameter* self) { return evaluated(self->defaultValue, self->evaluateDefault, noDefault()); }
GETTER(TypeVar, evaluate_bound)(PyTypeParameter* self) { return evaluator(self->bound, self->evaluateBound); }
GETTER(TypeVar, evaluate_constraints)(PyTypeParameter* self) { return evaluator(self->constraints, self->evaluateConstraints); }
GETTER(TypeVar, evaluate_default)(PyTypeParameter* self) { return evaluator(self->defaultValue, self->evaluateDefault); }
DEF(TypeVar, __typing_subst__)(JSValue self, JSValue arg) { return callTyping(ID(_typevar_subst), self, arg); }
DEF(TypeVar, __typing_prepare_subst__)(PyTypeParameter* self, JSValue alias, JSValue args)
{
    ssize i = TRY(iterSearch(TRY(getAttr(alias, ID(__parameters__))), self, Search::Index));
    ssize count = TRY(sequenceLength(args));
    if (i < count)
        return args;
    JSValue defaultValue = i == count ? TRY(TypeVar_get___default__(self)) : noDefault();
    return defaultValue != noDefault() ? sequenceConcat(args, tupleOf(defaultValue)) : typeError("Too few arguments for %S; actual %zd, expected at least %zd", alias, count, i + 1);
}
DEF(TypeVar, __reduce__)(PyTypeParameter* self) { return self->name; }
DEF(TypeVar, has_default)(PyTypeParameter* self) { return pyBool(self->evaluateDefault || (self->defaultValue && self->defaultValue != noDefault())); }
DEF(TypeVar, __mro_entries__)(JSValue self, JSValue) { return typeError("Cannot subclass an instance of %s", typeOf(self)->shortName()); }

SHARE(ParamSpec, TypeVar, ALL_SLOTS, __name__, __covariant__, __contravariant__, __infer_variance__, __default__, evaluate_default, __reduce__, has_default, __mro_entries__)
MEMBER(ParamSpec, __bound__, bound)
GETTER(ParamSpec, args)(JSValue self) { return boxUnless(false, TYPE(ParamSpecArgs), self); }
GETTER(ParamSpec, kwargs)(JSValue self) { return boxUnless(false, TYPE(ParamSpecKwargs), self); }
DEF(ParamSpec, __typing_subst__)(JSValue self, JSValue arg) { return callTyping(ID(_paramspec_subst), self, arg); }
DEF(ParamSpec, __typing_prepare_subst__)(JSValue self, JSValue alias, JSValue args) { return callTyping(ID(_paramspec_prepare_subst), self, alias, args); }

NEW(ParamSpecArgs, "(origin)")(PyType* type, JSValue origin) { return boxUnless(false, type, origin); }
SLOT(ParamSpecArgs, tp_repr)(PyBox* self)
{
    return format("%U.%s", isExactly(self->value, TYPE(ParamSpec)) ? as<PyTypeParameter>(self->value)->name : TRY(reprObject(self->value)), isExactly(self, TYPE(ParamSpecArgs)) ? "args" : "kwargs");
}
SLOT(ParamSpecArgs, tp_richcompare)(PyBox* self, JSValue other, CompareOp op) { return typeOf(self) == typeOf(other) && (op == EQ || op == NE) ? richCompare(self->value, as<PyBox>(other)->value, op) : NotImplemented; }
MEMBER(ParamSpecArgs, __origin__, value)
SHARE(ParamSpecArgs, TypeVar, __mro_entries__)
SHARE(ParamSpecKwargs, TypeVar, __mro_entries__)
SHARE(ParamSpecKwargs, ParamSpecArgs, ALL_SLOTS, __new__, __origin__)

static JSValue unpack(JSValue value) { return getItem(TRY(importAttr(ID(typing), ID(Unpack))), value); }
static PyTuple* unpackTypeVarTuples(PyTuple* parameters)
{
    PyTuple* result = parameters;
    for (ssize i = 0; i < parameters->size(); ++i) {
        if (isExactly(parameters->at(i), TYPE(TypeVarTuple)))
            (result = result == parameters ? newTuple(parameters->span()) : result)->set(i, TRY(unpack(parameters->at(i))));
    }
    return result;
}
SHARE(TypeVarTuple, TypeVar, tp_repr, __name__, __covariant__, __contravariant__, __infer_variance__, __default__, evaluate_default, __reduce__, has_default, __mro_entries__)
SHARE(TypeVarTuple, ParamSpec, __new__, __bound__)
SLOT(TypeVarTuple, tp_iter)(JSValue self) { return iter(tupleOf(TRY(unpack(self)))); }
DEF(TypeVarTuple, __typing_subst__)(JSValue, JSValue) { return typeError("Substitution of bare TypeVarTuple is not supported"); }
DEF(TypeVarTuple, __typing_prepare_subst__)(JSValue self, JSValue alias, JSValue args) { return callTyping(ID(_typevartuple_prepare_subst), self, alias, args); }

JSValue makeTypeVar(JSValue name, JSValue evaluateBound, JSValue evaluateConstraints)
{
    auto* self = PyTypeParameter::create(TYPE(TypeVar), name);
    self->evaluateBound = evaluateBound;
    self->evaluateConstraints = evaluateConstraints;
    return self;
}
JSValue makeParamSpec(JSValue name) { return PyTypeParameter::create(TYPE(ParamSpec), name); }
JSValue makeTypeVarTuple(JSValue name) { return PyTypeParameter::create(TYPE(TypeVarTuple), name); }
static PyTypeParameter* toTypeParameter(JSValue value) { return typeOf(value)->layout.classInfo == PyTypeParameter::info() ? as<PyTypeParameter>(value) : typeError("Expected a type param, got %R", value); }
JSValue setTypeParamDefault(JSValue parameter, JSValue evaluate)
{
    TRY(toTypeParameter(parameter))->evaluateDefault = evaluate;
    return parameter;
}

CLASSMETHOD(Generic, __class_getitem__)(JSValue cls, const Args& args) { return applyWithSelf(TRY(importAttr(ID(typing), ID(_generic_class_getitem))), cls, args); }
CLASSMETHOD(Generic, __init_subclass__)(JSValue cls, const Args& args) { return applyWithSelf(TRY(importAttr(ID(typing), ID(_generic_init_subclass))), cls, args); }
JSValue subscriptGeneric(JSValue parameters) { return callTyping(ID(_GenericAlias), TYPE(Generic), TRY(unpackTypeVarTuples(asTuple(parameters)))); }

struct PyTypeAlias : PyObject { PY_CELL(PyTypeAlias, PyObject) PY_FIELDS(JSValue, name, JSValue, qualname, PyTuple*, parameters, PyFunction*, evaluate, JSValue, value, JSValue, module) };
JSValue makeTypeAlias(PyTuple* args)
{
    auto* self = make<PyTypeAlias>(TYPE(TypeAliasType));
    self->name = args->at(0);
    self->parameters = asOrNull<PyTuple>(args->at(1)) ?: emptyTuple();
    self->evaluate = as<PyFunction>(args->at(2));
    self->qualname = self->evaluate->code()->qualname;
    return self;
}
NEW(TypeAliasType, "(name, value, *, type_params=(), qualname=None)")(PyType* type, StrObject name, JSValue value, JSValue parameters, JSValue qualname)
{
    if (!isTuple(parameters))
        return typeError("type_params must be a tuple");
    for (bool sawDefault = false; JSValue parameter : tidily(*asTuple(parameters))) {
        if (std::exchange(sawDefault, TRY(TypeVar_get___default__(TRY(toTypeParameter(parameter)))) != noDefault()) && !sawDefault)
            return typeError("non-default type parameter '%R' follows default type parameter", parameter);
    }
    if (!isNone(qualname) && !isStr(qualname))
        return typeError("qualname must be a string");
    auto* self = make<PyTypeAlias>(type);
    self->name = name;
    self->qualname = unlessNone(qualname) ?: name.value;
    self->parameters = asTuple(parameters)->size() ? asTuple(parameters) : emptyTuple();
    self->value = value;
    self->module = callerModule();
    return self;
}
SLOT(TypeAliasType, tp_repr)(PyTypeAlias* self) { return self->qualname; }
SLOT(TypeAliasType, mp_subscript)(PyTypeAlias* self, JSValue args) { return self->parameters->size() ? newGenericAlias(self, args) : typeError("Only generic type aliases are subscriptable"); }
USE_SLOT(TypeAliasType, nb_or, unionOf)
SHARE(TypeAliasType, TypeVarTuple, tp_iter)
DEF(TypeAliasType, __reduce__)(PyTypeAlias* self) { return self->name; }
MEMBER(TypeAliasType, __name__, name)
MEMBER(TypeAliasType, __qualname__, qualname)
GETTER(TypeAliasType, __parameters__)(PyTypeAlias* self) { return unpackTypeVarTuples(self->parameters); }
GETTER(TypeAliasType, __type_params__)(PyTypeAlias* self) { return self->parameters; }
GETTER(TypeAliasType, __value__)(PyTypeAlias* self) { return self->value ?: (self->value = TRY(call(self->evaluate))); }
GETTER(TypeAliasType, evaluate_value)(PyTypeAlias* self) { return evaluator(self->value, self->evaluate); }
GETTER(TypeAliasType, __module__)(PyTypeAlias* self) { return orNone(self->module || !self->evaluate ? self->module.get() : self->evaluate->module.get()); }
SETTER(TypeAliasType, __module__)(PyTypeAlias* self, JSValue value)
{
    self->module = value;
    return true;
}

PY_MODULE(typing, "_typing")(PyModule* module)
{
    for (PyType* type : { TYPE(TypeVar), TYPE(TypeVarTuple), TYPE(ParamSpec), TYPE(ParamSpecArgs), TYPE(ParamSpecKwargs), TYPE(Generic), TYPE(TypeAliasType), ty().Union })
        module->add(type);
    return module->add("NoDefault", noDefault());
}
DEF(typing, _idfunc)(JSValue value) { return value; }

// Template strings

struct PyInterpolation : PyObject { PY_CELL(PyInterpolation, PyObject) PY_FIELDS(JSValue, value, JSValue, expression, JSValue, conversion, JSValue, formatSpec) };
struct PyTemplate : PyObject { PY_CELL(PyTemplate, PyObject) PY_FIELDS(PyTuple*, strings, PyTuple*, interpolations) };
PY_TYPE(Interpolation, "string.templatelib.Interpolation", PyInterpolation, object)
PY_TYPE(Template, "string.templatelib.Template", PyTemplate, object)
PY_TYPE(TemplateIter, "string.templatelib.TemplateIter", PyIndexIterator, object)
struct ConversionName { JSValue name { None }; };
static bool convert(JSValue value, ConversionName& result, Parameter)
{
    if (!isStr(result.name = value))
        return isNone(value) || typeError("Interpolation() argument 'conversion' must be str, not %T", value);
    return (Str(value).size() == 1 && Str(STR("sar")).find(Str(value)[0]) >= 0) || valueError("Interpolation() argument 'conversion' must be one of 's', 'a' or 'r'");
}
NEW(Interpolation, "(value, expression='', conversion=None, format_spec='')")(PyType* type, JSValue value, StrObject expression /* = { emptyStr() } */, ConversionName conversion /* = { } */, StrObject formatSpec /* = { emptyStr() } */)
{
    auto* self = make<PyInterpolation>(type);
    self->value = value;
    self->expression = expression;
    self->conversion = conversion.name;
    self->formatSpec = formatSpec;
    return self;
}
JSValue newInterpolation(JSValue value, JSValue expression, int conversion, JSValue formatSpec)
{
    if (!isValidIndex(conversion, 4))
        return systemError("Interpolation() argument 'conversion' must be one of 's', 'a' or 'r'");
    return Interpolation___new__(TYPE(Interpolation), value, { expression }, { conversion ? characterStr(" sra"[conversion]) : None }, { formatSpec });
}
SLOT(Interpolation, tp_repr)(PyInterpolation* self) { return format("Interpolation(%R, %R, %R, %R)", self->value, self->expression, self->conversion, self->formatSpec); }
DEF(Interpolation, __reduce__)(PyInterpolation* self) { return tupleOf(typeOf(self), tupleOf(self->value, self->expression, self->conversion, self->formatSpec)); }
MEMBER(Interpolation, value, value)
MEMBER(Interpolation, expression, expression)
MEMBER(Interpolation, conversion, conversion)
MEMBER(Interpolation, format_spec, formatSpec)
CONSTANT(Interpolation, __match_args__, tupleOf(ID(value), ID(expression), ID(conversion), ID(format_spec)))

JSValue newTemplate(JSValue strings, JSValue interpolations)
{
    auto* self = make<PyTemplate>(ty().Template);
    self->strings = asTuple(strings);
    self->interpolations = asTuple(interpolations);
    return self;
}
NEW(Template)(PyType*, const Args& args)
{
    if (args.keywords)
        return typeError("Template.__new__ only accepts *args arguments");
    PyList* strings = listOf(emptyStr());
    PyList* interpolations = newList();
    for (bool followsString = false; JSValue item : args.positional()) {
        if (isStr(item))
            strings->set(strings->size() - 1, followsString ? TRY(concat(asStr(strings->at(strings->size() - 1)), asStr(item))) : item);
        else
            TRY(isExactly(item, TYPE(Interpolation)) ? interpolations->append(item) && strings->append(emptyStr()) : typeError("Template.__new__ *args need to be of type 'str' or 'Interpolation', got %T", item));
        followsString = isStr(item);
    }
    return newTemplate(strings->toTuple(), interpolations->toTuple());
}
SLOT(Template, tp_repr)(PyTemplate* self) { return format("Template(strings=%R, interpolations=%R)", self->strings, self->interpolations); }
SLOT(Template, tp_iter)(JSValue self) { return PyIndexIterator::create(TYPE(TemplateIter), self); }
SLOT(Template, sq_concat)(JSValue self, JSValue other)
{
    if (!isExactly(other, ty().Template))
        return typeError("can only concatenate string.templatelib.Template (not \"%T\") to string.templatelib.Template", other);
    return Template___new__(nullptr, asTuple(sequenceConcat(toTuple(self), toTuple(other)))->span());
}
DEF(Template, __reduce__)(PyTemplate* self) { return tupleOf(TRY(importAttr(STR("string.templatelib"), ID(_template_unpickle))), tupleOf(self->strings, self->interpolations)); }
MEMBER(Template, strings, strings)
MEMBER(Template, interpolations, interpolations)
GETTER(Template, values)(PyTemplate* self)
{
    PyTuple* values = newTuple(self->interpolations->size());
    for (ssize i = 0; i < values->size(); ++i)
        values->set(i, as<PyInterpolation>(self->interpolations->at(i))->value);
    return values;
}
SLOT(TemplateIter, tp_iternext)(PyIndexIterator* self)
{
    auto* items = as<PyTemplate>(TRY(self->sequence.get()));
    self->index += !(self->index & 1) && !asStr(items->strings->at(self->index / 2))->length();
    PyTuple* source = self->index & 1 ? items->interpolations.get() : items->strings.get();
    return self->index / 2 < source->size() ? source->at(self->index++ / 2) : self->finish();
}

#include "PyTyping.inc"

} // namespace JSC::Py
