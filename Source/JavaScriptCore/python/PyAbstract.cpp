#include "config.h"
#include "PyCode.h"

namespace JSC::Py {

Size length(JSValue object)
{
    if (auto slot = typeOf(object)->sq_length)
        return slot(object);
    return mappingLength(object);
}

Size lengthHint(JSValue object, ssize defaultValue)
{
    if (PyType* type = typeOf(object); type->sq_length || type->mp_length) {
        if (Size result = length(object))
            return result;
        TRY(swallow(ty().TypeError));
    }
    JSValue hint = TRY(lookupSpecial(object, ID(__length_hint__)));
    if (!hint)
        return defaultValue;
    JSValue result = callOnce(hint);
    if (!result) {
        TRY(swallow(ty().TypeError));
        return defaultValue;
    }
    if (result == NotImplemented)
        return defaultValue;
    if (!isInt(result))
        return typeError("%T.__length_hint__() must return an int, not %T", object, result);
    ssize size = TRY(toInt64(result, "ssize_t"));
    if (size < 0)
        return valueError("%T.__length_hint__() must return a non-negative int", object);
    return size;
}

JSValue getItem(JSValue object, JSValue key)
{
    PyType* type = typeOf(object);
    if (type->mp_subscript)
        return type->mp_subscript(object, key);
    if (type->sq_item) {
        if (!hasIndex(key))
            return typeError("sequence index must be integer, not '%.200s'", key);
        return sequenceItem(object, TRY(toSize(key, ty().IndexError)));
    }
    if (!isType(object))
        return typeError("'%.200s' object is not subscriptable", object);
    if (asType(object) == ty().type)
        return newGenericAlias(object, key);
    if (JSValue found = asType(object)->involvesJS ? TRY(itemOfClass(object, key)) : JSValue())
        return found;
    if (JSValue method = TRY(getOptionalAttr(object, ID(__class_getitem__))); method && !isNone(method))
        return call(method, key);
    return typeError("type '%.200s' is not subscriptable", asType(object));
}

Maybe getOptionalItem(JSValue object, JSValue key)
{
    if (isExactAnyDict(object))
        return asDict(object)->find(key);
    JSValue result = getItem(object, key);
    TRY(result || swallow(ty().KeyError));
    return result;
}

static bool storeItem(JSValue object, JSValue key, JSValue value)
{
    PyType* type = typeOf(object);
    if (type->mp_ass_subscript)
        return type->mp_ass_subscript(object, key, value);
    if (type->hasSequenceSlots()) {
        if (hasIndex(key))
            return setSequenceItem(object, TRY(toSize(key, ty().IndexError)), value);
        if (type->sq_ass_item)
            return typeError("sequence index must be integer, not '%.200s'", key);
    }
    return typeError("'%.200s' object does not support item %s", object, value ? "assignment" : "deletion");
}
bool setItem(JSValue object, JSValue key, JSValue value) { return storeItem(object, key, TRY(value)); }
bool delItem(JSValue object, JSValue key) { return storeItem(object, key, { }); }

// Buffers

bool hasBuffer(JSValue object) { return !!typeOf(object)->bf_getbuffer; }

bool Buffer::acquire(JSValue exporter, int flags)
{
    if (flags == PyBUF_READ || flags == PyBUF_WRITE)
        return badInternalCall();
    if (auto slot = typeOf(exporter)->bf_getbuffer)
        return slot(exporter, *this, flags);
    return typeError("a bytes-like object is required, not '%.100s'", exporter);
}

bool Buffer::fill(JSValue exporter, const void* memory, ssize size, bool isReadOnly, int flags)
{
    if (flags == PyBUF_READ || flags == PyBUF_WRITE)
        return badInternalCall();
    if ((flags & PyBUF_WRITABLE) && isReadOnly)
        return bufferError("Object is not writable.");
    static_cast<BufferInfo&>(*this) = { static_cast<uint8_t*>(const_cast<void*>(memory)), retained(exporter), size, 1, isReadOnly, 1, flags & PyBUF_FORMAT ? "B" : nullptr,
        flags & PyBUF_ND ? &length : nullptr, (flags & PyBUF_STRIDES) == PyBUF_STRIDES ? &itemSize : nullptr };
    return true;
}

JSValue Buffer::giveBack()
{
    if (auto slot = typeOf(TRY(object))->bf_releasebuffer)
        slot(object, *this);
    if (internal && isForeign(object) && hasJSType(object, ArrayBufferType, DataViewType))
        releaseForeignBuffer(*this);
    return std::exchange(object, { });
}

bool BufferInfo::isContiguous(char order) const
{
    if (suboffsets)
        return false;
    if (order == 'A')
        return isContiguous('C') || isContiguous('F');
    if (!length)
        return true;
    if (!strides)
        return order == 'C' || ndim <= 1 || std::count_if(shape, shape + ndim, [](ssize size) { return size > 1; }) <= 1;
    ssize expected = itemSize;
    for (int k = 0; k < ndim; ++k) {
        int i = order == 'F' ? k : ndim - 1 - k;
        if (shape[i] > 1 && strides[i] != expected)
            return false;
        expected *= shape[i];
    }
    return true;
}

uint8_t* BufferInfo::pointer(const ssize* indices) const
{
    uint8_t* result = data;
    for (int i = 0; i < ndim; ++i) {
        result += strides[i] * indices[i];
        if (suboffsets && suboffsets[i] >= 0)
            result = *reinterpret_cast<uint8_t**>(result) + suboffsets[i];
    }
    return result;
}

JSValue formatObject(JSValue object, JSValue spec)
{
    if (spec && !isStr(spec))
        return systemError("Format specifier must be a string, not %.200s", spec);
    if (!spec || !asStr(spec)->length()) {
        if (isExactStr(object))
            return object;
        if (isExactInt(object))
            return intToStr(object);
    }
    JSValue result = TRY(applySpecial(object, ID(__format__), { spec ? spec : emptyStr() }));
    if (!result)
        return typeError("Type %.100s doesn't define __format__", object);
    if (!isStr(result))
        return typeError("%T.__format__() must return a str, not %T", object, result);
    return result;
}

// Numbers

bool isNumber(JSValue object)
{
    PyType* type = typeOf(object);
    return type->nb_index || type->nb_int || type->nb_float || isComplex(object);
}

template<typename SlotType, typename... Rest>
static ALWAYS_INLINE JSValue tryBothSides(JSValue v, JSValue w, SlotType Slots::* member, SlotType& left, SlotType& right, Rest... rest)
{
    PyType* leftType = typeOf(v);
    PyType* rightType = typeOf(w);
    if (auto refusal = rt().refusal; refusal && std::exchange(rt().refusal, { }) != Runtime::OfInPlaceMethod) [[unlikely]]
        return refusal == Runtime::OfLeftOperand && leftType != rightType && (right = rightType->*member) ? TRY(callReflectedMethod(std::bit_cast<void*>(right), v, w)) ?: right(v, w, rest...) : NotImplemented;
    left = leftType->*member;
    if (leftType != rightType && rightType->*member != left)
        right = rightType->*member;
    if (left) {
        if (right && shown(leftType) != rightType && rightType->isSubtypeOf(shown(leftType))) {
            if (JSValue result = right(v, w, rest...); result != NotImplemented)
                return result;
            right = nullptr;
        }
        if (JSValue result = left(v, w, rest...); result != NotImplemented)
            return result;
    }
    return right ? right(v, w, rest...) : NotImplemented;
}

JSValue tryBinary(JSValue v, JSValue w, BinarySlot Slots::* member)
{
    BinarySlot left, right;
    return tryBothSides(v, w, member, left, right);
}

// For the operations that cannot fail.
static ALWAYS_INLINE JSValue withNumbers(JSValue v, JSValue w, const auto& operation)
{
    if (v.isInt32() && w.isInt32())
        return pyInt(operation(static_cast<int64_t>(v.asInt32()), w.asInt32()));
    return v.isNumber() && w.isNumber() && (isUnboxedFloat(v) || isUnboxedFloat(w)) ? pyFloat(operation(isSmallInt(v) ? smallIntValue(v) : v.asDouble(), isSmallInt(w) ? smallIntValue(w) : w.asDouble())) : JSValue();
}

static ALWAYS_INLINE JSValue withNumbers(JSValue v, JSValue w, std::string_view symbol)
{
    if (symbol == "-")
        return withNumbers(v, w, std::minus());
    if (symbol == "/")
        return v.isNumber() && w.isNumber() && w.asNumber() ? pyFloat((isSmallInt(v) ? smallIntValue(v) : v.asDouble()) / w.asNumber()) : JSValue();
    TRY(isSmallInt(v) && isSmallInt(w));
    int64_t x = smallIntValue(v), y = smallIntValue(w);
    switch (symbol[0]) {
    case '&': return pyInt(x & y);
    case '|': return pyInt(x | y);
    case '^': return pyInt(x ^ y);
    case '/': return y > 0 ? pyInt(x / y - (x % y < 0)) : JSValue();
    case '%': return y > 0 ? pyInt(x % y + (x % y < 0) * y) : JSValue();
    case '>': return y >= 0 ? pyInt(x >> std::min<int64_t>(y, 63)) : JSValue();
    case '<': return isValidIndex(y, 63) && x << y >> y == x ? pyInt(x << y) : JSValue();
    default: return { };
    }
}

static JSValue tryInPlace(JSValue v, JSValue w, BinarySlot Slots::* inPlace, BinarySlot Slots::* member)
{
    if (auto slot = typeOf(v)->*inPlace; slot && !rt().refusal) {
        TRY(willHaveEffects());
        if (JSValue result = slot(v, w); result != NotImplemented)
            return result;
    }
    return tryBinary(v, w, member);
}

static JSValue unlessNotImplemented(JSValue result, JSValue v, JSValue w, const char* name)
{
    return result != NotImplemented ? result : typeError("unsupported operand type(s) for %.100s: '%.100s' and '%.100s'", name, v, w);
}

#define DEFINE(name, Name, slot, symbol) \
    JSValue name(JSValue v, JSValue w) { return withNumbers(v, w, std::string_view(symbol)) ?: unlessNotImplemented(tryBinary(v, w, &Slots::nb_##slot), v, w, symbol); } \
    JSValue inPlace##Name(JSValue v, JSValue w) { return withNumbers(v, w, std::string_view(symbol)) ?: unlessNotImplemented(tryInPlace(v, w, &Slots::nb_inplace_##slot, &Slots::nb_##slot), v, w, symbol "="); }
FOR_EACH_PY_SIMPLE_OPERATOR(DEFINE)
#undef DEFINE
JSValue divmod(JSValue v, JSValue w) { return unlessNotImplemented(tryBinary(v, w, &Slots::nb_divmod), v, w, "divmod()"); }

JSValue tryPower(JSValue v, JSValue w)
{
    TernarySlot left, right;
    return tryBothSides(v, w, &Slots::nb_power, left, right, None);
}
static JSValue power(JSValue v, JSValue w, JSValue z, const char* name)
{
    TernarySlot left, right;
    if (JSValue result = tryBothSides(v, w, &Slots::nb_power, left, right, z); result != NotImplemented)
        return result;
    if (auto slot = typeOf(z)->nb_power; slot && slot != left && slot != right) {
        if (JSValue result = slot(v, w, z); result != NotImplemented)
            return result;
    }
    if (isNone(z))
        return unlessNotImplemented(NotImplemented, v, w, name);
    return typeError("unsupported operand type(s) for %.100s: '%.100s', '%.100s', '%.100s'", name, v, w, z);
}
JSValue power(JSValue v, JSValue w, JSValue z) { return power(v, w, z, "** or pow()"); }

JSValue inPlacePower(JSValue v, JSValue w, JSValue z)
{
    if (auto slot = typeOf(v)->nb_inplace_power; slot && !rt().refusal) {
        if (JSValue result = slot(v, w, z); result != NotImplemented)
            return result;
    }
    return power(v, w, z, "**=");
}

JSValue tryConcat(JSValue v, JSValue w, bool inPlace)
{
    inPlace = inPlace && typeOf(v)->sq_inplace_concat;
    auto slot = TRY_KEEPING_OR(return NotImplemented, inPlace ? typeOf(v)->sq_inplace_concat : typeOf(v)->sq_concat);
    JSValue target = hasJSType(w, ProxyObjectType) && !isArrayLike(w) ? selfForNativeCode(w) : w;
    return slot(v, !inPlace || typeOf(target)->sq_concat ? target : w);
}

JSValue add(JSValue v, JSValue w)
{
    JSValue result = withNumbers(v, w, std::plus()) ?: v.isString() && w.isString() ? concat(asStr(v), asStr(w)) : tryBinary(v, w, &Slots::nb_add);
    if (result == NotImplemented && typeOf(v)->sq_concat)
        return tryConcat(v, w, false);
    return unlessNotImplemented(result, v, w, "+");
}

JSValue inPlaceAdd(JSValue v, JSValue w)
{
    JSValue result = withNumbers(v, w, std::plus()) ?: v.isString() && w.isString() ? concat(asStr(v), asStr(w)) : tryInPlace(v, w, &Slots::nb_inplace_add, &Slots::nb_add);
    if (result == NotImplemented) {
        PyType* type = typeOf(v);
        TRY(!type->sq_inplace_concat || mayHaveEffects());
        if (type->sq_inplace_concat || type->sq_concat)
            return tryConcat(v, w, true);
    }
    return unlessNotImplemented(result, v, w, "+=");
}

JSValue repeat(IndexSlot slot, JSValue sequence, JSValue count)
{
    if (!hasIndex(count))
        return typeError("can't multiply sequence by non-int of type '%.200s'", count);
    return slot(sequence, TRY(toSize(count, ty().OverflowError)));
}

JSValue multiply(JSValue v, JSValue w)
{
    JSValue result = withNumbers(v, w, std::multiplies()) ?: tryBinary(v, w, &Slots::nb_multiply);
    if (result == NotImplemented) {
        if (auto slot = typeOf(v)->sq_repeat)
            return repeat(slot, v, w);
        if (auto slot = typeOf(w)->sq_repeat)
            return repeat(slot, w, v);
    }
    return unlessNotImplemented(result, v, w, "*");
}

JSValue inPlaceMultiply(JSValue v, JSValue w)
{
    JSValue result = withNumbers(v, w, std::multiplies()) ?: tryInPlace(v, w, &Slots::nb_inplace_multiply, &Slots::nb_multiply);
    if (result == NotImplemented) {
        if (PyType* type = typeOf(v); type->hasSequenceSlots()) {
            TRY(!type->sq_inplace_repeat || willHaveEffects());
            if (auto slot = type->sq_inplace_repeat ? type->sq_inplace_repeat : type->sq_repeat)
                return repeat(slot, v, w);
        } else if (auto slot = typeOf(w)->sq_repeat)
            return repeat(slot, w, v);
    }
    return unlessNotImplemented(result, v, w, "*=");
}

JSValue binaryOperation(int oparg, JSValue v, JSValue w)
{
    static constexpr JSValue (*operations[])(JSValue, JSValue) = {
        add, bitAnd, floorDivide, leftShift, matrixMultiply, multiply, remainder, bitOr, [](JSValue v, JSValue w) { return power(v, w); }, rightShift, subtract, trueDivide, bitXor,
        inPlaceAdd, inPlaceBitAnd, inPlaceFloorDivide, inPlaceLeftShift, inPlaceMatrixMultiply, inPlaceMultiply, inPlaceRemainder, inPlaceBitOr,
        [](JSValue v, JSValue w) { return inPlacePower(v, w); }, inPlaceRightShift, inPlaceSubtract, inPlaceTrueDivide, inPlaceBitXor, getItem,
    };
    return operations[oparg](v, w);
}

static JSValue unary(JSValue object, UnarySlot slot, const char* name) { return slot ? slot(object) : typeError("bad operand type for %s: '%.200s'", name, object); }
JSValue negative(JSValue object) { return unary(object, typeOf(object)->nb_negative, "unary -"); }
JSValue positive(JSValue object) { return unary(object, typeOf(object)->nb_positive, "unary +"); }
JSValue invert(JSValue object) { return unary(object, typeOf(object)->nb_invert, "unary ~"); }
JSValue absolute(JSValue object) { return unary(object, typeOf(object)->nb_absolute, "abs()"); }

static bool checkConversion(JSValue object, JSValue result, PyType* type, const char* method, const char* article)
{
    if (isExactly(result, type))
        return true;
    if (!isInstanceOf(result, type))
        return typeError("%T.%s() must return %s %s, not %T", object, method, article, type, result);
    return deprecationWarning("%T.%s() must return %s %s, not %T.  The ability to return an instance of a strict subclass of %s is deprecated, and may be removed in a future version of Python.",
        object, method, article, type, result, type);
}

JSValue toIndex(JSValue item)
{
    if (isInt(item))
        return exactInt(item);
    if (!hasIndex(item))
        return typeError("'%.200s' object cannot be interpreted as an integer", item);
    PoolMark mark;
    JSValue result = TRY(typeOf(item)->nb_index(item));
    TRY(checkConversion(item, result, ty().int_, "__index__", "an"));
    return mark.returning(exactInt(result));
}

Size toSizeSlow(JSValue item, PyType* error)
{
    JSValue value = TRY(toIndex(item));
    if (error && !int64IfFits(value))
        return raise(error, "cannot fit '%.200s' into an index-sized integer", item);
    return clampToInt64(value);
}

bool toSliceIndexSlow(JSValue value, ssize& result)
{
    if (isNone(value))
        return true;
    if (!hasIndex(value))
        return typeError("slice indices must be integers or have an __index__ method");
    result = TRY(toSize(value, nullptr));
    return true;
}

JSValue toInt(JSValue object)
{
    if (isExactInt(object))
        return object;
    PyType* type = typeOf(object);
    if (PoolMark mark; type->nb_int) {
        JSValue result = TRY(type->nb_int(object));
        TRY(checkConversion(object, result, ty().int_, "__int__", "an"));
        return mark.returning(exactInt(result));
    }
    if (type->nb_index)
        return toIndex(object);
    if (isStr(object))
        return intFromStr(object, 10);
    if (isBytes(object) || isByteArray(object))
        return intFromBytesLiteral(isBytes(object) ? as<PyBytes>(object)->span() : as<PyByteArray>(object)->span(), 10);
    if (Buffer buffer; buffer.acquire(object))
        return intFromBytesLiteral(buffer.span(), 10);
    return typeError("int() argument must be a string, a bytes-like object or a real number, not '%.200s'", object);
}

static JSValue callFloatSlot(JSValue object)
{
    PoolMark mark;
    JSValue result = TRY(typeOf(object)->nb_float(object));
    if (isSmallInt(result) && isForeignMember(orNone(typeOf(object)->lookup(ID(__float__)))))
        result = pyFloat(result.asNumber());
    TRY(checkConversion(object, result, ty().float_, "__float__", "a"));
    return isExactFloat(result) ? result : mark.returning(pyFloat(floatValue(result)));
}

JSValue toFloat(JSValue object)
{
    PyType* type = typeOf(object);
    if (type == ty().float_)
        return object;
    if (type->nb_float)
        return callFloatSlot(object);
    if (type->nb_index)
        return pyFloat(TRY(intToDouble(TRY(toIndex(object)))));
    if (isFloat(object))
        return pyFloat(floatValue(object));
    return floatFromString(object);
}

std::optional<double> toDouble(JSValue object)
{
    if (object.isNumber())
        return isSmallInt(object) ? smallIntValue(object) : object.asDouble();
    if (isFloat(object))
        return floatValue(object);
    PyType* type = typeOf(object);
    if (type->nb_float)
        return floatValue(TRY(callFloatSlot(object)));
    if (type->nb_index)
        return intToDouble(TRY(toIndex(object)));
    return typeError("must be real number, not %.50s", object);
}

// Sequences

bool isSequence(JSValue object) { return !isDict(object) && typeOf(object)->sq_item; }
bool isMapping(JSValue object) { return !!typeOf(object)->mp_subscript; }

Size sequenceLength(JSValue object)
{
    PyType* type = typeOf(object);
    if (type->sq_length)
        return type->sq_length(object);
    return typeError(type->mp_length ? "%.200s is not a sequence" : "object of type '%.200s' has no len()", object);
}

Size mappingLength(JSValue object)
{
    PyType* type = typeOf(object);
    if (type->mp_length)
        return type->mp_length(object);
    return typeError(type->sq_length ? "%.200s is not a mapping" : "object of type '%.200s' has no len()", object);
}

static JSValue concatenate(JSValue sequence, JSValue other, bool inPlace)
{
    PyType* type = typeOf(sequence);
    if ((inPlace && type->sq_inplace_concat) || type->sq_concat)
        return tryConcat(sequence, other, inPlace);
    if (isSequence(sequence) && isSequence(other)) {
        JSValue result = inPlace ? tryInPlace(sequence, other, &Slots::nb_inplace_add, &Slots::nb_add) : tryBinary(sequence, other, &Slots::nb_add);
        if (result != NotImplemented)
            return result;
    }
    return typeError("'%.200s' object can't be concatenated", sequence);
}
JSValue sequenceConcat(JSValue sequence, JSValue other) { return concatenate(sequence, other, false); }
JSValue sequenceInPlaceConcat(JSValue sequence, JSValue other) { return concatenate(sequence, other, true); }

static JSValue repeatSequence(JSValue sequence, ssize count, bool inPlace)
{
    PyType* type = typeOf(sequence);
    if (auto slot = inPlace && type->sq_inplace_repeat ? type->sq_inplace_repeat : type->sq_repeat)
        return slot(sequence, count);
    if (isSequence(sequence)) {
        JSValue result = inPlace ? tryInPlace(sequence, pyInt(count), &Slots::nb_inplace_multiply, &Slots::nb_multiply) : tryBinary(sequence, pyInt(count), &Slots::nb_multiply);
        if (result != NotImplemented)
            return result;
    }
    return typeError("'%.200s' object can't be repeated", sequence);
}
JSValue sequenceRepeat(JSValue sequence, ssize count) { return repeatSequence(sequence, count, false); }
JSValue sequenceInPlaceRepeat(JSValue sequence, ssize count) { return repeatSequence(sequence, count, true); }

JSValue sequenceItem(JSValue sequence, ssize i)
{
    PyType* type = typeOf(sequence);
    if (!type->sq_item)
        return typeError(type->mp_subscript ? "%.200s is not a sequence" : "'%.200s' object does not support indexing", sequence);
    if (i < 0 && type->sq_length)
        i += TRY(type->sq_length(sequence));
    return type->sq_item(sequence, i);
}

bool setSequenceItem(JSValue sequence, ssize i, JSValue value)
{
    PyType* type = typeOf(sequence);
    if (!type->sq_ass_item)
        return typeError(type->mp_ass_subscript ? "%.200s is not a sequence" : value ? "'%.200s' object does not support item assignment" : "'%.200s' object doesn't support item deletion", sequence);
    if (i < 0 && type->sq_length)
        i += TRY(type->sq_length(sequence));
    return type->sq_ass_item(sequence, i, value);
}

JSValue sequenceSlice(JSValue sequence, ssize start, ssize stop)
{
    if (auto slot = typeOf(sequence)->mp_subscript)
        return slot(sequence, newSlice(pyInt(start), pyInt(stop)));
    return typeError("'%.200s' object is unsliceable", sequence);
}

bool setSequenceSlice(JSValue sequence, ssize start, ssize stop, JSValue value)
{
    if (auto slot = typeOf(sequence)->mp_ass_subscript)
        return slot(sequence, newSlice(pyInt(start), pyInt(stop)), value);
    return typeError("'%.200s' object doesn't support slice %s", sequence, value ? "assignment" : "deletion");
}

PyTuple* toTuple(JSValue iterable)
{
    if (isExactTuple(TRY(iterable)))
        return asTuple(iterable);
    if (isExactList(iterable))
        return asList(iterable)->toTuple();
    PoolMark mark;
    PyList* list = newList();
    FOR_EACH(item, iterable)
        TRY(list->append(item));
    return asTuple(mark.returning(TRY(list->toTuple())));
}

PyTuple* toTuple(JSValue iterable, const char* message) { return toTuple(TRY(FastSequence::of(iterable, message)).object()); }

PyList* toList(JSValue iterable)
{
    PyList* list = newList();
    TRY(list->extend(TRY(iterable)));
    return list;
}

std::optional<FastSequence> FastSequence::of(JSValue iterable, const char* message)
{
    if (isExactList(iterable) || isExactTuple(iterable))
        return FastSequence(iterable);
    PoolMark mark;
    JSValue iterator = iter(iterable);
    if (!iterator && errorMatches(ty().TypeError))
        return typeError("%s", message);
    return FastSequence(mark.returning(TRY(toList(iterator))));
}

Size iterSearch(JSValue sequence, JSValue wanted, Search search)
{
    auto iteration = Iteration::of(sequence);
    if (!iteration) {
        if (errorMatches(ty().TypeError))
            typeError(search == Search::Contains ? "argument of type '%.200s' is not a container or iterable" : "argument of type '%.200s' is not iterable", sequence);
        return { };
    }
    ssize n = 0;
    while (JSValue item = TRY(iteration->next())) {
        bool found = TRY(equals(item, wanted));
        ensureStillAliveHere(item);
        if (found && search != Search::Count)
            return letGoInOrder({ { item, iteration->object() } }), search == Search::Index ? n : 1;
        n += found || search == Search::Index;
    }
    if (search == Search::Index)
        return valueError("sequence.index(x): x not in sequence");
    return n;
}

Truth contains(JSValue container, JSValue item)
{
    if (auto slot = typeOf(container)->sq_contains)
        return slot(container, item);
    return !!TRY(iterSearch(container, item, Search::Contains));
}

static PyList* methodOutputAsList(JSValue object, JSString* method)
{
    PoolMark mark;
    JSValue output = TRY(callMethod(object, method));
    if (isExactList(output))
        return asList(output);
    JSValue iterator = iter(output);
    if (!iterator && errorMatches(ty().TypeError))
        return typeError("%T.%U() must return an iterable, not %T", object, method, output);
    return mark.returning(toList(mark.returning(iterator)));
}
PyList* mappingKeys(JSValue object) { return isExactAnyDict(object) ? asDict(object)->keys() : methodOutputAsList(object, ID(keys)); }
PyList* mappingValues(JSValue object) { return isExactAnyDict(object) ? asDict(object)->values() : methodOutputAsList(object, ID(values)); }
PyList* mappingItems(JSValue object) { return isExactAnyDict(object) ? asDict(object)->items() : methodOutputAsList(object, ID(items)); }

// isinstance() and issubclass()

static std::optional<PyTuple*> abstractBases(JSValue cls)
{
    JSValue bases = TRY(getOptionalAttr(cls, ID(__bases__)));
    return bases && isTuple(bases) ? asTuple(bases) : nullptr;
}

static Truth abstractIsSubclass(JSValue derived, JSValue cls)
{
    PyTuple* bases;
    for (PoolMark mark;; derived = bases->at(0)) {
        if (isSameObject(derived, cls))
            return true;
        bases = mark.returning(TRY(abstractBases(derived)));
        if (!bases)
            return false;
        if (bases->size() != 1)
            break;
    }
    TRY(checkStack(" in __issubclass__"));
    for (JSValue base : *bases) {
        if (TRY(abstractIsSubclass(base, cls)))
            return true;
    }
    return false;
}

static bool checkClass(JSValue cls, const char* message) { return TRY(abstractBases(cls)) || typeError(message); }

Truth realIsInstance(JSValue instance, JSValue cls)
{
    if (isType(cls)) {
        if (isInstanceOf(instance, asType(cls)) || imitatedBy(typeOf(instance)) == asType(cls) || (isForeign(cls) && TRY(isInstanceForJS(instance, asObject(cls)))))
            return true;
        JSValue claimed = TRY(getOptionalAttr(instance, ID(__class__)));
        return claimed && claimed != typeOf(instance) && isType(claimed) && (asType(claimed)->isSubtypeOf(asType(cls)) || imitatedBy(asType(claimed)) == asType(cls));
    }
    TRY(checkClass(cls, "isinstance() arg 2 must be a type, a tuple of types, or a union"));
    JSValue claimed = TRY(getOptionalAttr(instance, ID(__class__)));
    return claimed ? abstractIsSubclass(claimed, cls) : false;
}

Truth realIsSubclass(JSValue derived, JSValue cls)
{
    if (isType(cls) && isType(derived))
        return asType(derived)->isSubtypeOf(asType(cls)) || imitatedBy(asType(derived)) == asType(cls) || (isForeign(cls) && isSubclassForJS(asType(derived), asType(cls)));
    TRY(checkClass(derived, "issubclass() arg 1 must be a class"));
    TRY(isExactly(cls, ty().Union) || checkClass(cls, "issubclass() arg 2 must be a class, a tuple of classes, or a union"));
    return abstractIsSubclass(derived, cls);
}

template<Truth recurse(JSValue, JSValue), Truth real(JSValue, JSValue)>
static Truth checkAgainstClassInfo(JSValue object, JSValue cls, JSString* method, const char* where)
{
    PyType* type = typeOf(cls);
    if (type == ty().type || (type->shownAs == ty().type && isType(cls)))
        return real(object, cls);
    if (type == ty().Union)
        cls = unionArgs(cls);
    TRY(checkStack(where));
    if (isTuple(cls)) {
        for (JSValue item : *asTuple(cls)) {
            if (TRY(recurse(object, item)))
                return true;
        }
        return false;
    }
    JSValue result = TRY(applySpecial(cls, method, { object }));
    return result ? isTrue(result) : real(object, cls);
}

JSValue isInstanceOfAny(Runtime& runtime, PyType* type, const JSValue& classes)
{
    for (JSValue candidate : isExactTuple(classes) ? as<PyTuple>(classes)->span() : Values { &classes, 1 }) {
        if (candidate == type)
            return True;
        TRY_KEEPING(isTypeCell(candidate) && as<PyType>(candidate)->metatype == runtime.types.type);
        if (type->isSubtypeOf(as<PyType>(candidate)))
            return True;
        TRY_KEEPING(type->has(ImmutableType) ? type->spec && !type->involvesJS && (type->tp_getattro == genericGetAttr || type == runtime.types.type) : type->ownCell && type->tellsItsClass);
    }
    return False;
}

Truth isInstance(JSValue instance, JSValue cls)
{
    if (JSValue result = isInstanceOfAny(rt(), typeOf(instance), cls))
        return result.isTrue();
    return checkAgainstClassInfo<isInstance, realIsInstance>(instance, cls, ID(__instancecheck__), " in __instancecheck__");
}

Truth isSubclass(JSValue derived, JSValue cls) { return checkAgainstClassInfo<isSubclass, realIsSubclass>(derived, cls, ID(__subclasscheck__), " in __subclasscheck__"); }

// Iteration

JSValue iter(JSValue object)
{
    auto slot = typeOf(TRY(object))->tp_iter;
    if (!slot)
        return isSequence(object) ? newSequenceIterator(object) : typeError("'%.200s' object is not iterable", object);
    JSValue result = TRY(slot(object));
    TRY(result != object || willHaveEffects());
    return checkIterator(object, result) ?: (letGoInOrder({ &result, 1 }), JSValue());
}
JSValue checkIterator(JSValue object, JSValue result) { return isIterator(result) ? result : typeError("%T.__iter__() must return an iterator, not %T", object, result); }

JSValue aiter(JSValue object)
{
    auto slot = typeOf(object)->am_aiter;
    if (!slot)
        return typeError("'%.200s' object is not an async iterable", object);
    JSValue result = TRY(slot(object));
    if (auto next = typeOf(result)->am_anext; !next || next == nextNotImplemented)
        return typeError("%T.__aiter__() must return an async iterator, not %T", object, result);
    return result;
}

bool isIterator(JSValue object)
{
    auto slot = typeOf(object)->tp_iternext;
    return slot && slot != nextNotImplemented;
}

JSValue selfIter(JSValue object) { return object; }
JSValue nextNotImplemented(JSValue object) { return typeError("'%.200s' object is not iterable", object); }

SendResult iterSend(JSValue iterator, JSValue argument, JSValue& result)
{
    if (hasJSType(iterator, PyGeneratorType))
        return generatorSend(as<PyGenerator>(iterator), argument, result);
    if (typeOf(iterator)->spec == &asend_spec)
        return asyncGeneratorSend(iterator, argument, result);
    if (typeOf(iterator)->spec == &FutureIter_spec)
        return futureIteratorSend(iterator, result);
    if (auto status = typeOf(iterator)->native ? sendToNative(iterator, argument, result) : std::nullopt)
        return *status;
    result = isNone(argument) && isIterator(iterator) ? rawNext(iterator) : callMethod(iterator, ID(send), argument);
    if (result)
        return SendResult::Next;
    result = takeStopIterationValue();
    return result ? SendResult::Return : SendResult::Error;
}

} // namespace JSC::Py
