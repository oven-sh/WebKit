#include "config.h"
#include "PyCode.h"

namespace JSC::Py {

JSValue wrapGetBuffer(JSValue self, int flags, void* wrapped);
JSValue wrapReleaseBuffer(JSValue self, JSValue view);
bool slotGetBuffer(JSValue, Buffer&, int);
void slotReleaseBuffer(JSValue, Buffer&);

// Slots that call special methods

static JSValue invoke(JSString* name, JSValue method, bool isUnbound, JSValue self, const Args& args)
{
    if (!isUnbound || !isFunction(method))
        return isUnbound ? applyWithSelf(method, self, args) : apply(method, args);
    profileSite(self, name);
    return callFunction(as<PyFunction>(method), self, args);
}

Maybe applySpecial(JSValue self, JSString* name, const Args& args)
{
    bool isUnbound;
    JSValue method = TRY(lookupSpecialMethod(self, name, isUnbound));
    return method ? TRY(invoke(name, method, isUnbound, self, args)) : method;
}

JSValue applyRequiredSpecial(JSValue self, JSString* name, const Args& args)
{
    JSValue result = TRY(applySpecial(self, name, args));
    return result ? result : raiseObject(ty().AttributeError, name);
}

static Maybe lookupMaybe(JSValue self, JSString* name, bool& isUnbound)
{
    Maybe method = lookupSpecialMethod(self, name, isUnbound);
    return method || !swallow(ty().AttributeError) ? method : JSValue();
}

static Maybe callMaybe(JSValue self, JSString* name, const Args& args, bool* wasNone = nullptr)
{
    bool isUnbound;
    JSValue method = TRY(lookupMaybe(self, name, isUnbound));
    if (!method || (wasNone && (*wasNone = isNone(method))))
        return JSValue();
    return TRY(invoke(name, method, isUnbound, self, args));
}

static JSValue callOrNotImplemented(JSValue self, JSString* name, const Args& args)
{
    JSValue result = TRY(callMaybe(self, name, args));
    return result ? result : NotImplemented;
}

static Truth isOverloaded(JSValue left, JSValue right, JSString* name)
{
    JSValue b = TRY(getOptionalAttr(typeOf(right), name));
    if (!b)
        return false;
    JSValue a = TRY(getOptionalAttr(typeOf(left), name));
    return a ? compare(a, b, NE) : true;
}

static JSValue callBinary(JSValue self, JSValue other, JSValue modulus, SlotID slot, void* function, JSString* name, JSString* reflected)
{
    auto callOn = [&](JSValue a, JSString* method, JSValue b) {
        JSValue values[] = { b, modulus };
        return callOrNotImplemented(a, method, { values, modulus ? 2 : 1, nullptr });
    };
    bool doOther = typeOf(self) != typeOf(other) && typeOf(other)->slot(slot) == function;
    if (typeOf(self)->slot(slot) == function) {
        if (doOther && shownTypeOf(self) != typeOf(other) && typeOf(other)->isSubtypeOf(shownTypeOf(self)) && TRY(isOverloaded(self, other, reflected))) {
            if (JSValue result = callOn(other, reflected, self); result != NotImplemented)
                return result;
            doOther = false;
        }
        if (JSValue result = callOn(self, name, other); result != NotImplemented || typeOf(other) == typeOf(self))
            return result;
    }
    return doOther ? callOn(other, reflected, self) : NotImplemented;
}

template<Literal name> static JSValue slot0(JSValue self) { return applyRequiredSpecial(self, internedLiteral<name>(), { }); }
template<Literal name> static JSValue slot1(JSValue self, JSValue argument) { return applyRequiredSpecial(self, internedLiteral<name>(), { argument }); }
template<SlotID slot, Literal name, Literal reflected> static JSValue slotBinary(JSValue self, JSValue other)
{
    return callBinary(self, other, { }, slot, reinterpret_cast<void*>(slotBinary<slot, name, reflected>), internedLiteral<name>(), internedLiteral<reflected>());
}
template<Literal set, Literal remove> static bool slotStore(JSValue self, JSValue key, JSValue value)
{
    return !!(value ? applyRequiredSpecial(self, internedLiteral<set>(), { key, value }) : applyRequiredSpecial(self, internedLiteral<remove>(), { key }));
}
template<Literal name> static JSValue slotAsync(JSValue self)
{
    JSValue result = TRY(callMaybe(self, internedLiteral<name>(), { }));
    return result ? result : attributeError("object %.50s does not have %s method", self, name.characters);
}
static constexpr auto slotSetAttr = slotStore<"__setattr__", "__delattr__">;
static constexpr auto slotSetItem = slotStore<"__setitem__", "__delitem__">;
static constexpr auto slotDescriptorSet = slotStore<"__set__", "__delete__">;

static JSValue slotPower(JSValue self, JSValue other, JSValue modulus) { return callBinary(self, other, unlessNone(modulus), SlotID::nb_power, reinterpret_cast<void*>(slotPower), ID(__pow__), ID(__rpow__)); }
static JSValue slotInPlacePower(JSValue self, JSValue other, JSValue) { return slot1<"__ipow__">(self, other); }
static JSValue slotSequenceItem(JSValue self, ssize i) { return slot1<"__getitem__">(self, pyInt(i)); }
static bool slotSequenceStore(JSValue self, ssize i, JSValue value) { return slotSetItem(self, pyInt(i), value); }
JSValue slotIterNext(JSValue self) { return slot0<"__next__">(self); }
JSValue slotCall(JSValue self, const Args& args) { return applyRequiredSpecial(self, ID(__call__), args); }
JSValue slotNew(PyType* type, const Args& args) { return applyWithSelf(TRY(getAttr(type, ID(__new__))), type, args); }

static Size checkLength(JSValue result)
{
    JSValue index = TRY(toIndex(result));
    return intSign(index) < 0 ? valueError("__len__() should return >= 0") : toSize(isInt(result) ? result : index, ty().OverflowError);
}
static Size slotLength(JSValue self)
{
    PoolMark mark;
    Size size = checkLength(TRY(slot0<"__len__">(self)));
    return mark.finish(), size;
}

static Truth slotContains(JSValue self, JSValue value)
{
    bool wasNone = false;
    if (JSValue result = TRY(callMaybe(self, ID(__contains__), { value }, &wasNone)))
        return isTrue(result);
    if (wasNone)
        return typeError("'%.200s' object is not a container", self);
    return !!TRY(iterSearch(self, value, Search::Contains));
}

static Truth checkTruth(JSValue self, JSValue value) { return value.isBoolean() ? Truth(value.isTrue()) : typeError("%T.__bool__() must return a bool, not %T", self, value); }
static Truth slotBool(JSValue self)
{
    bool wasNone = false;
    if (JSValue value = TRY(callMaybe(self, ID(__bool__), { }, &wasNone)))
        return checkTruth(self, value);
    if (wasNone)
        return typeError("'%.200s' cannot be interpreted as a boolean", self);
    JSValue value = TRY(callMaybe(self, ID(__len__), { }));
    return value ? isTrue(value) : true;
}

static JSValue slotRepr(JSValue self)
{
    JSValue result = TRY(callMaybe(self, ID(__repr__), { }));
    return result ? result : format("<%s object at %p>", self, self);
}

static Size slotHash(JSValue self)
{
    bool wasNone = false;
    JSValue result = TRY(callMaybe(self, ID(__hash__), { }, &wasNone));
    if (!result)
        return hashNotImplemented(self);
    if (!isInt(result))
        return typeError("__hash__ method should return an integer");
    auto hash = int64IfFits(result);
    return !hash ? hashInt(result) : *hash == -1 ? -2 : *hash;
}

static JSValue callAttribute(JSValue self, JSValue method, JSValue name)
{
    PyType* type = typeOf(method);
    if (type->has(MethodDescriptor))
        return applyWithSelf(method, self, { name });
    return call(type->tp_descr_get ? TRY(type->tp_descr_get(method, self, typeOf(self))) : method, name);
}

JSValue slotGetAttrHook(JSValue self, JSValue name)
{
    PyType* type = typeOf(self);
    JSValue fallback = noted(type->lookup(ID(__getattr__)));
    if (!fallback)
        return slot1<"__getattribute__">(self, name);
    JSValue method = type->lookup(ID(__getattribute__));
    bool isGeneric = !method || (isExactly(method, ty().wrapper_descriptor) && as<PyWrapperDescriptor>(method)->wrapped == reinterpret_cast<void*>(genericGetAttr));
    if (JSValue result = isGeneric ? genericGetAttrWithDict(self, name, nullptr, true) : callAttribute(self, method, name))
        return result;
    TRY(!hasError() || swallow(ty().AttributeError));
    return callAttribute(self, fallback, name);
}

static JSValue slotRichCompare(JSValue self, JSValue other, CompareOp op)
{
    return callOrNotImplemented(self, op == EQ ? ID(__eq__) : op == LT ? ID(__lt__) : op == LE ? ID(__le__) : op == NE ? ID(__ne__) : op == GT ? ID(__gt__) : ID(__ge__), { other });
}

static JSValue slotIter(JSValue self)
{
    bool wasNone = false;
    if (JSValue result = TRY(callMaybe(self, ID(__iter__), { }, &wasNone)))
        return result;
    if (bool isUnbound; wasNone || !lookupMaybe(self, ID(__getitem__), isUnbound).value_or(JSValue()))
        return typeError("'%.200s' object is not iterable", self);
    return newSequenceIterator(self);
}

JSValue conclude(Operation operation, bool wasSubstitute, Owned owned, JSValue lhs, JSValue rhs)
{
    using F = Operation;
    JSValue result = noteOwned(owned.value);
    switch (operation) {
    case F::toBool: return pyBool(wasSubstitute ? Truth(TRY(checkLength(result)) > 0) : checkTruth(lhs, result));
    case F::length: return pyInt(checkLength(result));
    case F::contains: case F::doesNotContain: return pyBool(TRY(isTrue(result)) == (operation == F::contains));
    case F::getIter: return checkIterator(lhs, result);
    default: break;
    }
    if (int index = static_cast<int>(operation); result == NotImplemented) {
        SetForScope refusal(rt().refusal, lhs.isNumber() ? Runtime::OfBothOperands : operation >= F::inPlaceAdd && operation <= F::inPlaceBitXor && !wasSubstitute ? Runtime::OfInPlaceMethod : Runtime::OfLeftOperand);
        result = operation < F::compareLT ? binaryOperation(index, lhs, rhs) : compareWithSlots(lhs, rhs, static_cast<CompareOp>((index - static_cast<int>(F::compareLT)) % 6));
    } else if (wasSubstitute && operation >= F::compareLT)
        return pyBool(!TRY(isTrue(result)));
    return operation >= F::testLT ? pyBool(isTrue(result)) : result;
}

static JSValue slotDescriptorGet(JSValue self, JSValue object, JSValue type)
{
    JSValue get = typeOf(self)->lookup(ID(__get__));
    return get ? applyWithSelf(get, self, { orNone(object), orNone(type) }) : self;
}

bool checkInitResult(JSValue result) { return result && (isNone(result) || typeError("__init__() should return None, not '%.200s'", result)); }
bool slotInit(JSValue self, const Args& args) { return checkInitResult(TRY(applyRequiredSpecial(self, ID(__init__), args))); }

void slotFinalize(JSValue self)
{
    ErrorSaver saver;
    bool isUnbound;
    JSValue method = lookupMaybe(self, ID(__del__), isUnbound).value_or(JSValue());
    if (method && !invoke(ID(__del__), method, isUnbound, self, { }))
        reportUnraisable("Exception ignored while calling deallocator %R", method);
}

// Special methods that call slots

static bool canApplySetAttr(JSValue self, StoreSlot function, const char* what)
{
    PyType* type = typeOf(self);
    if (!isType(self) || !type->mro)
        return true;
    PyType* definingType = type;
    for (JSValue base : type->mro->span() | std::views::reverse) {
        if (asType(base)->tp_setattro != slotSetAttr && asType(base)->tp_setattro == type->tp_setattro) {
            definingType = asType(base);
            break;
        }
    }
    for (PyType* base = definingType; base && base->tp_setattro != function; base = base->base) {
        if (base->tp_setattro != slotSetAttr)
            return typeError("can't apply this %s to %s object", what, type);
    }
    return true;
}

static Size wrappedIndex(JSValue self, JSValue argument)
{
    ssize i = TRY(toSize(argument, ty().OverflowError));
    if (auto slot = typeOf(self)->sq_length; i < 0 && slot)
        i += TRY(slot(self));
    return i;
}

JSValue SlotDef::call(void* wrapped, JSValue self, const Args& args) const
{
#define AS(slot) std::bit_cast<decltype(Slots::slot)>(wrapped)
    if (wrapper == Extension)
        return callExtensionWrapper(function, wrapped, self, args);
    if (wrapper == Call)
        return AS(tp_call) == typeCall ? typeCallThroughSlots(asType(self), args) : AS(tp_call)(self, args);
    if (wrapper == Init)
        return noneIf(AS(tp_init)(self, args));
    if (args.keywords)
        return typeError("wrapper %s() takes no keyword arguments", name);
    switch (wrapper) {
    case Length: case Inquiry: case Unary: case Hash: case Del: case Next:
        if (args.size())
            return typeError("expected 0 arguments, got %zd", args.size());
        break;
    case Ternary: case TernaryRight:
        if (args.size() < 1 || args.size() > 2)
            return typeError("expected 1 or 2 arguments, got %zd", args.size());
        break;
    case SequenceSetItem: case SetItem: case SetAttr: case DescriptorSet:
        TRY(checkPositional(name, args.size(), 2, 2));
        break;
    case DescriptorGet: case GetBuffer: case ReleaseBuffer:
        TRY(checkPositional(name, args.size(), 1, wrapper == DescriptorGet ? 2 : 1));
        break;
    default:
        if (args.size() != 1)
            return typeError("expected 1 argument, got %zd", args.size());
    }
    JSValue first = args.get(0);
    JSValue second = args.get(1);
    switch (wrapper) {
    case Length: case Hash:
        return pyInt(AS(tp_hash)(self));
    case Inquiry:
        return pyBool(AS(nb_bool)(self));
    case Binary: case BinaryLeft:
        return AS(nb_add)(self, first);
    case BinaryRight:
        return AS(nb_add)(first, self);
    case Ternary:
        return AS(nb_power)(self, first, orNone(second));
    case TernaryRight:
        return AS(nb_power)(first, self, orNone(second));
    case Unary:
        return AS(tp_repr)(self);
    case IndexArgument:
        return AS(sq_repeat)(self, TRY(toSize(first, ty().OverflowError)));
    case SequenceItem:
        return AS(sq_item)(self, TRY(wrappedIndex(self, first)));
    case SequenceSetItem: case SequenceDelItem:
        return noneIf(AS(sq_ass_item)(self, TRY(wrappedIndex(self, first)), second));
    case Contains:
        return pyBool(AS(sq_contains)(self, first));
    case SetAttr: case DelAttr:
        TRY(canApplySetAttr(self, AS(tp_setattro), name));
        [[fallthrough]];
    case SetItem: case DelItem: case DescriptorSet: case DescriptorDelete:
        return noneIf(AS(tp_setattro)(self, first, second));
    case Del:
        AS(tp_finalize)(self);
        return None;
    case Next: {
        JSValue result = AS(tp_iternext)(self);
        return result || hasError() ? result : raiseObject(ty().StopIteration);
    }
    case DescriptorGet:
        if (isNone(first) && isNone(orNone(second)))
            return typeError("__get__(None, None) is invalid");
        return AS(tp_descr_get)(self, unlessNone(first), unlessNone(second));
    case GetBuffer: {
        ssize flags = TRY(toSize(first, ty().OverflowError));
        return std::in_range<int>(flags) ? wrapGetBuffer(self, flags, wrapped) : overflowError("buffer flags out of range");
    }
    case ReleaseBuffer:
        return wrapReleaseBuffer(self, first);
    default:
        return AS(tp_richcompare)(self, first, static_cast<CompareOp>(wrapper - CompareLT));
    }
#undef AS
}

static JSValue newWrapper(JSValue self, const Args& args)
{
    PyType* type = asType(self);
    if (!args.size())
        return typeError("%s.__new__(): not enough arguments", type);
    if (!isType(args[0]))
        return typeError("%s.__new__(X): X is not a type object (%s)", type, args[0]);
    PyType* subtype = asType(args[0]);
    if (!subtype->isSubtypeOf(type))
        return typeError("%s.__new__(%s): %s is not a subtype of %s", type, subtype, subtype, type);
    PyType* staticBase = subtype;
    while (staticBase && staticBase->tp_new == slotNew)
        staticBase = staticBase->base;
    if ((staticBase && staticBase->tp_new != type->tp_new) || subtype->follows) {
        if (subtype->follows || !staticBase->tp_new)
            return typeError("cannot create '%s' instances", subtype);
        return typeError("%s.__new__(%s) is not safe, use %s.__new__()", type, subtype, staticBase);
    }
    return type->tp_new(subtype, args.dropFirst());
}

static constexpr MethodDef newWrapperDef { "__new__", newWrapper, MethodDef::Def, MethodDef::Generic, "($type, *args, **kwargs)", "Create and return a new object.  See help(type) for accurate signature.", Everything, MethodDef::Usual, nativeID("__new__") };
void addNewWrapper(PyType* type, PyDict* dict) { dict->setDefault(ID(__new__), newBuiltin(newWrapperDef, type)); }

#define ENTRY(name, slot, function, wrapper, parameters, doc) { "__" #name "__", SlotID::slot, SlotDef::wrapper, (void*)(function), "($self, " parameters ")", doc },
#define UNARY(name, slot, doc) ENTRY(name, slot, slot0<"__" #name "__">, Unary, "/", doc)
#define COMPARE(name, op, symbol) ENTRY(name, tp_richcompare, slotRichCompare, Compare##op, "value, /", "Return self" symbol "value.")
#define PAIR(name, slot, doc, reflectedDoc) \
    ENTRY(name, slot, (slotBinary<SlotID::slot, "__" #name "__", "__r" #name "__">), BinaryLeft, "value, /", doc) \
    ENTRY(r##name, slot, (slotBinary<SlotID::slot, "__" #name "__", "__r" #name "__">), BinaryRight, "value, /", reflectedDoc)
#define BINARY(name, slot, symbol) PAIR(name, slot, "Return self" symbol "value.", "Return value" symbol "self.")
#define INPLACE(name, slot, symbol) ENTRY(name, slot, slot1<"__" #name "__">, Binary, "value, /", "Return self" symbol "value.")
static const SlotDef slotDefs[] = {
    ENTRY(repr, tp_repr, slotRepr, Unary, "/", "Return repr(self).")
    ENTRY(hash, tp_hash, slotHash, Hash, "/", "Return hash(self).")
    ENTRY(call, tp_call, slotCall, Call, "/, *args, **kwargs", "Call self as a function.")
    UNARY(str, tp_str, "Return str(self).")
    ENTRY(getattribute, tp_getattro, slotGetAttrHook, Binary, "name, /", "Return getattr(self, name).")
    ENTRY(getattr, tp_getattro, slotGetAttrHook, NoWrapper, "", "")
    ENTRY(setattr, tp_setattro, slotSetAttr, SetAttr, "name, value, /", "Implement setattr(self, name, value).")
    ENTRY(delattr, tp_setattro, slotSetAttr, DelAttr, "name, /", "Implement delattr(self, name).")
    COMPARE(lt, LT, "<") COMPARE(le, LE, "<=") COMPARE(eq, EQ, "==") COMPARE(ne, NE, "!=") COMPARE(gt, GT, ">") COMPARE(ge, GE, ">=")
    ENTRY(iter, tp_iter, slotIter, Unary, "/", "Implement iter(self).")
    ENTRY(next, tp_iternext, slotIterNext, Next, "/", "Implement next(self).")
    ENTRY(get, tp_descr_get, slotDescriptorGet, DescriptorGet, "instance, owner=None, /", "Return an attribute of instance, which is of type owner.")
    ENTRY(set, tp_descr_set, slotDescriptorSet, DescriptorSet, "instance, value, /", "Set an attribute of instance to value.")
    ENTRY(delete, tp_descr_set, slotDescriptorSet, DescriptorDelete, "instance, /", "Delete an attribute of instance.")
    ENTRY(init, tp_init, slotInit, Init, "/, *args, **kwargs", "Initialize self.  See help(type(self)) for accurate signature.")
    ENTRY(new, tp_new, slotNew, NoWrapper, "", "")
    ENTRY(del, tp_finalize, slotFinalize, Del, "/", "Called when the instance is about to be destroyed.")
    ENTRY(buffer, bf_getbuffer, slotGetBuffer, GetBuffer, "flags, /", "Return a buffer object that exposes the underlying memory of the object.")
    ENTRY(release_buffer, bf_releasebuffer, slotReleaseBuffer, ReleaseBuffer, "buffer, /", "Release the buffer object that exposes the underlying memory of the object.")
    ENTRY(await, am_await, slotAsync<"__await__">, Unary, "/", "Return an iterator to be used in await expression.")
    ENTRY(aiter, am_aiter, slotAsync<"__aiter__">, Unary, "/", "Return an awaitable, that resolves in asynchronous iterator.")
    ENTRY(anext, am_anext, slotAsync<"__anext__">, Unary, "/", "Return a value or raise StopAsyncIteration.")
    BINARY(add, nb_add, "+") BINARY(sub, nb_subtract, "-") BINARY(mul, nb_multiply, "*") BINARY(mod, nb_remainder, "%")
    PAIR(divmod, nb_divmod, "Return divmod(self, value).", "Return divmod(value, self).")
    ENTRY(pow, nb_power, slotPower, Ternary, "value, mod=None, /", "Return pow(self, value, mod).")
    ENTRY(rpow, nb_power, slotPower, TernaryRight, "value, mod=None, /", "Return pow(value, self, mod).")
    UNARY(neg, nb_negative, "-self") UNARY(pos, nb_positive, "+self") UNARY(abs, nb_absolute, "abs(self)")
    ENTRY(bool, nb_bool, slotBool, Inquiry, "/", "True if self else False")
    UNARY(invert, nb_invert, "~self")
    BINARY(lshift, nb_lshift, "<<") BINARY(rshift, nb_rshift, ">>") BINARY(and, nb_and, "&") BINARY(xor, nb_xor, "^") BINARY(or, nb_or, "|")
    UNARY(int, nb_int, "int(self)") UNARY(float, nb_float, "float(self)")
    INPLACE(iadd, nb_inplace_add, "+=") INPLACE(isub, nb_inplace_subtract, "-=") INPLACE(imul, nb_inplace_multiply, "*=") INPLACE(imod, nb_inplace_remainder, "%=")
    ENTRY(ipow, nb_inplace_power, slotInPlacePower, Ternary, "value, /", "Return self**=value.")
    INPLACE(ilshift, nb_inplace_lshift, "<<=") INPLACE(irshift, nb_inplace_rshift, ">>=") INPLACE(iand, nb_inplace_and, "&=") INPLACE(ixor, nb_inplace_xor, "^=") INPLACE(ior, nb_inplace_or, "|=")
    BINARY(floordiv, nb_floor_divide, "//") BINARY(truediv, nb_true_divide, "/")
    INPLACE(ifloordiv, nb_inplace_floor_divide, "//=") INPLACE(itruediv, nb_inplace_true_divide, "/=")
    UNARY(index, nb_index, "Return self converted to an integer, if self is suitable for use as an index into a list.")
    BINARY(matmul, nb_matrix_multiply, "@") INPLACE(imatmul, nb_inplace_matrix_multiply, "@=")
    ENTRY(len, mp_length, slotLength, Length, "/", "Return len(self).")
    ENTRY(getitem, mp_subscript, slot1<"__getitem__">, Binary, "key, /", "Return self[key].")
    ENTRY(setitem, mp_ass_subscript, slotSetItem, SetItem, "key, value, /", "Set self[key] to value.")
    ENTRY(delitem, mp_ass_subscript, slotSetItem, DelItem, "key, /", "Delete self[key].")
    ENTRY(len, sq_length, slotLength, Length, "/", "Return len(self).")
    ENTRY(add, sq_concat, nullptr, Binary, "value, /", "Return self+value.")
    ENTRY(mul, sq_repeat, nullptr, IndexArgument, "value, /", "Return self*value.")
    ENTRY(rmul, sq_repeat, nullptr, IndexArgument, "value, /", "Return value*self.")
    ENTRY(getitem, sq_item, slotSequenceItem, SequenceItem, "key, /", "Return self[key].")
    ENTRY(setitem, sq_ass_item, slotSequenceStore, SequenceSetItem, "key, value, /", "Set self[key] to value.")
    ENTRY(delitem, sq_ass_item, slotSequenceStore, SequenceDelItem, "key, /", "Delete self[key].")
    ENTRY(contains, sq_contains, slotContains, Contains, "key, /", "Return bool(key in self).")
    ENTRY(iadd, sq_inplace_concat, nullptr, Binary, "value, /", "Implement self+=value.")
    ENTRY(imul, sq_inplace_repeat, nullptr, IndexArgument, "value, /", "Implement self*=value.")
};

static JSValue nameOf(const SlotDef& def)
{
    return asTuple(LAZY([] {
        PyTuple* names = newTuple(std::size(slotDefs));
        for (size_t i = 0; i < std::size(slotDefs); ++i)
            names->set(i, intern(slotDefs[i].name));
        return names;
    }()))->at(&def - slotDefs);
}

// A name has at most two.
static std::array<const SlotDef*, 2> slotDefsNamed(JSValue name)
{
    JSValue indices = asDict(LAZY([] {
        PyDict* result = newDict();
        for (const SlotDef& def : slotDefs) {
            JSValue earlier = *result->find(nameOf(def));
            result->set(nameOf(def), pyInt(earlier ? earlier.asInt32() | (&def - slotDefs) << 8 : &def - slotDefs));
        }
        return result;
    }()))->get(asStr(name));
    if (!indices)
        return { };
    return { slotDefs + (indices.asInt32() & 255), indices.asInt32() >> 8 ? slotDefs + (indices.asInt32() >> 8) : nullptr };
}
const SlotDef* slotDefNamed(JSValue name) { return slotDefsNamed(name)[0]; }
PyList* namesOfSlotWrappers() { return newList(WTF::map(slotDefs, nameOf).span()); }

// Takes the first definition for a slot, and returns the first for the next.
static const SlotDef* updateOneSlot(PyType* type, const SlotDef* def)
{
    void* specific = nullptr;
    void* generic = nullptr;
    bool useGeneric = false;
    SlotID slot = def->slot;
    for (; def != std::end(slotDefs) && def->slot == slot; ++def) {
        JSValue descriptor = type->findInMRO(nameOf(*def));
        if (!descriptor) {
            if (slot == SlotID::tp_iternext)
                specific = reinterpret_cast<void*>(nextNotImplemented);
            continue;
        }
        PyType* kind = typeOf(descriptor);
        if (auto* wrapper = as<PyWrapperDescriptor>(kind == ty().wrapper_descriptor ? descriptor : kind); kind == ty().wrapper_descriptor && wrapper->def->wrapper != SlotDef::Extension && nameOf(*wrapper->def) == nameOf(*def)) {
            auto [first, second] = slotDefsNamed(nameOf(*def));
            if (!second || type->slot(slot) || !type->slot((first == def ? second : first)->slot))
                generic = def->function;
            if ((!specific || specific == wrapper->wrapped) && wrapper->def->wrapper == def->wrapper && type->isSubtypeOf(wrapper->owner))
                specific = wrapper->wrapped;
            else
                useGeneric = true;
        } else if (slot == SlotID::tp_new && kind == ty().builtin_function_or_method && as<PyBuiltin>(descriptor)->def == &newWrapperDef)
            specific = type->slot(slot);
        else if (slot == SlotID::tp_hash && isNone(descriptor))
            specific = reinterpret_cast<void*>(hashNotImplemented);
        else {
            useGeneric = true;
            generic = def->function;
            // list.__getitem__, dict.__contains__ and the like are methods that do what the slot does.
            if (kind == ty().method_descriptor && (slot == SlotID::mp_subscript || slot == SlotID::sq_contains) && as<PyDescriptor>(descriptor)->name == nameOf(*def)) {
                if (PyType* owner = as<PyDescriptor>(descriptor)->owner; owner->has(StaticBuiltin) && owner->slot(slot) && type->isSubtypeOf(owner))
                    generic = owner->slot(slot);
            }
            if (slot == SlotID::tp_call)
                type->flags &= ~HaveVectorcall;
        }
    }
    type->slot(slot) = specific && !useGeneric ? specific : generic;
    return def;
}

static bool updateSlotsNamed(PyType* type, JSValue name)
{
    PoolScope poolScope;
    auto defs = slotDefsNamed(name);
    for (const SlotDef* def : defs) {
        if (!def)
            break;
        while (def > slotDefs && def[-1].slot == def->slot)
            --def;
        updateOneSlot(type, def);
    }
    return defs[0];
}

static bool updateSlotBelow(PyType* type, JSValue name) // Whether there are items to hide.
{
    Slots old = *type;
    TRY(updateSlotsNamed(type, name) || equalStrings(asStr(name), ID(append)) || equalStrings(asStr(name), ID(insert)));
    bool result = startsToHideItems(type);
    type->didChangeForC();
    if (old.tp_descr_get != type->tp_descr_get || old.tp_descr_set != type->tp_descr_set)
        descriptorsWillChange(type);
    type->modified();
    if (type->jsPrototype)
        updatePrototype(type);
    for (PyType* subclass : type->liveSubclasses()) {
        if (!subclass->dict()->get(asStr(name)))
            result |= updateSlotBelow(subclass, name);
    }
    return result;
}
Maybe callReflectedMethod(void* slot, JSValue left, JSValue right)
{
    auto* def = std::ranges::find_if(slotDefs, [&](auto& def) { return def.function == slot && (def.wrapper == SlotDef::BinaryRight || def.wrapper == SlotDef::TernaryRight); });
    return def == std::end(slotDefs) ? JSValue() : TRY(callOrNotImplemented(right, intern(def->name), { left }));
}
void updateSlot(PyType* type, JSValue name) { (view(asStr(name)).startsWith("__"_s) || type->has(Sequence)) && updateSlotBelow(type, name) ? hideItems() : void(); }

void updateAllSlots(PyType* type)
{
    for (const SlotDef& def : slotDefs)
        updateSlot(type, nameOf(def));
}

void fixupSlots(PyType* type)
{
    PoolScope poolScope;
    type->slotsFollowDict = true;
    PyType* base = type->base;
    if (type->bases->size() == 1 && !type->isUncacheable && (base->slotsFollowDict || base == ty().object) && type->dict()->table->hasOnlyStringKeys) {
        static_cast<Slots&>(*type) = *base;
        type->tp_vectorcall = nullptr;
        if (base == ty().object)
            type->tp_iternext = nextNotImplemented;
        for (auto [name, value] : *type->dict())
            updateSlotsNamed(type, name);
        return;
    }
    for (const SlotDef* def = slotDefs; def != std::end(slotDefs);)
        def = updateOneSlot(type, def);
}

void addOperators(PyType* type, PyDict* dict, Slots& own)
{
    PoolScope poolScope;
    for (const SlotDef& def : slotDefs) {
        void* function = reinterpret_cast<void**>(&own)[static_cast<unsigned>(def.slot)];
        if (function && def.wrapper != SlotDef::NoWrapper && !dict->get(asStr(nameOf(def))))
            dict->set(nameOf(def), function == reinterpret_cast<void*>(hashNotImplemented) ? None : newDescriptor(type, def, function));
    }
}

} // namespace JSC::Py
