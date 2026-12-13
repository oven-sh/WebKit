#include "config.h"
#include "PyCAPI.h"
#include "PyInterop.h"

#include <cfloat>
#include <cwchar>
#include <signal.h>

namespace JSC::Py {

JSString* strFromC(const char* text) { return text ? decodeUTF8(bytesOf(text)) : nullArgument(); }
static int ignoringErrors(Truth result, const char* function, const char* alternatives)
{
    if (!result)
        reportUnraisable("Exception ignored in %s(); consider using %s", function, alternatives);
    return result.value_or(false);
}

// Objects

static JSValue textOrNull(JSValue value, JSValue (*convert)(JSValue)) { return value ? convert(value) : STR("<NULL>"); }
API(PyObject_Repr)(Optional value) { return textOrNull(value, reprObject); }
API(PyObject_Str)(Optional value) { return textOrNull(value, strObject); }
API(PyObject_ASCII)(Optional value) { return textOrNull(value, ascii); }
API(PyObject_Bytes)(Optional value) { return value ? toBytes(value) : newBytes("<NULL>"); }
API(PyObject_Format)(JSValue value, Optional spec) { return spec && !isStr(spec) ? systemError("Format specifier must be a string, not %.200s", spec) : formatObject(value, spec); }
API(PyObject_Dir)(Optional value) { return value ? dir(value) : frameInfoAt() ? call(rt().initialBuiltins->get(ID(dir))) : JSValue(); }
API(PyObject_Type)(JSValue value) { return typeForC(value); }
API(PyObject_Not)(JSValue value) -> Truth { return !TRY(isTrue(value)); }
EXPORT(PyObject_IsTrue, isTrue) EXPORT(PyObject_Hash, hash) EXPORT(PyObject_IsInstance, isInstance) EXPORT(PyObject_IsSubclass, isSubclass) EXPORT(PyObject_RichCompare, richCompare) EXPORT(PyObject_RichCompareBool, compare)
EXPORT(PyObject_GetIter, iter) EXPORT(PyObject_GetAIter, aiter) EXPORT(PyObject_Size, length) EXPORT(PyObject_Length, length) EXPORT(PyObject_AsFileDescriptor, toFileDescriptor) EXPORT(PyOS_FSPath, fsPath)
EXPORT(PyObject_GetItem, getItem) EXPORT(PyObject_SetItem, setItem) EXPORT(PyObject_DelItem, delItem) EXPORT(PyObject_GetAttr, getAttr) EXPORT(PyObject_HasAttrWithError, hasAttr)
EXPORT(PyObject_GenericGetDict, genericGetDict) EXPORT(PyCallable_Check, test<isCallable>) EXPORT(PyObject_CheckBuffer, test<hasBuffer>) EXPORT(PyIter_Check, test<isIterator>) EXPORT(PyIndex_Check, test<hasIndex>)
API(PyObject_GenericSetDict)(JSValue object, Optional dict) { return genericSetDict(object, dict); }
API(PyAIter_Check)(JSValue value) -> int { return typeOf(value)->am_anext && typeOf(value)->am_anext != nextNotImplemented; }

static bool mayDelete(const char* function)
{
    PyException* error = TRY_OR(return true, takeError());
    return systemError("%s() must not be called with NULL value and an exception set", function), chainError(error);
}
API(PyObject_SetAttr)(JSValue object, JSValue name, Optional value) { return (value || mayDelete("PyObject_SetAttr")) && setAttr(object, name, value); }
API(PyObject_DelAttr)(JSValue object, JSValue name) { return PyObject_SetAttr_(object, name, { }); }
API(PyObject_GetAttrString)(JSValue object, const char* name) -> JSValue { return getAttr(object, TRY(nameFromC(name))); }
API(PyObject_SetAttrString)(JSValue object, const char* name, Optional value) -> bool { return (value || mayDelete("PyObject_SetAttrString")) && setAttr(object, TRY(nameFromC(name)), value); }
API(PyObject_DelAttrString)(JSValue object, const char* name) { return PyObject_SetAttrString_(object, name, { }); }
API(PyObject_GetOptionalAttr)(JSValue object, JSValue name, New* result) { return store(result, getOptionalAttr(object, name)); }
API(PyObject_GetOptionalAttrString)(JSValue object, const char* name, New* result) -> Truth { return *result = { }, store(result, getOptionalAttr(object, TRY(nameFromC(name)))); }
API(PyObject_HasAttrStringWithError)(JSValue object, const char* name) -> Truth { return hasAttr(object, TRY(nameFromC(name))); }
API(PyObject_HasAttr)(JSValue object, JSValue name) { return ignoringErrors(hasAttr(object, name), "PyObject_HasAttr", "PyObject_HasAttrWithError(), PyObject_GetOptionalAttr() or PyObject_GetAttr()"); }
API(PyObject_HasAttrString)(JSValue object, const char* name)
{
    return ignoringErrors(PyObject_HasAttrStringWithError_(object, name), "PyObject_HasAttrString", "PyObject_HasAttrStringWithError(), PyObject_GetOptionalAttrString() or PyObject_GetAttrString()");
}
API(PyObject_DelItemString)(JSValue object, const char* key) -> bool { return delItem(object, TRY(strFromC(key))); }
API(Py_Is)(Optional a, Optional b) -> int { return a == b; }
API(Py_IsNone)(Optional value) -> int { return value == None; }
API(Py_IsTrue)(Optional value) -> int { return value == True; }
API(Py_IsFalse)(Optional value) -> int { return value == False; }
API(Py_GetConstantBorrowed)(unsigned index) -> Object
{
    if (index <= NotImplementedSymbol)
        return std::array { None, False, True, ellipsis(), NotImplemented }[index];
    return index < 7 ? jsNumber(index - 5) : index == 7 ? emptyStr() : index == 8 ? emptyBytes() : index == 9 ? JSValue(emptyTuple()) : badInternalCall();
}
API(Py_GetConstant)(unsigned index) { return *Py_GetConstantBorrowed_(index); }
API(Py_GenericAlias)(JSValue origin, JSValue arguments) { return newGenericAlias(origin, arguments); }
API(Py_ReprEnter)(JSValue object) -> int
{
    auto guard = std::make_unique<ReprGuard>(object);
    return guard->isRecursive || !guard.release();
}
API(Py_ReprLeave)(JSValue object) { delete (rt().topReprGuard && rt().topReprGuard->object == object ? rt().topReprGuard : nullptr); }
API(Py_EnterRecursiveCall)(const char* where) { return checkStack(where); }
API(PyIter_Next)(JSValue iterator) { return next(iterator).value_or(JSValue()); }
API(PyIter_NextItem)(JSValue iterator, New* item) { return store(item, typeOf(iterator)->tp_iternext ? next(iterator) : typeError("expected an iterator, got '%T'", iterator)); }
API(PyIter_Send)(JSValue iterator, JSValue argument, New* result) -> int
{
    JSValue value;
    auto status = iterSend(iterator, argument, value);
    *result = status == SendResult::Error ? JSValue() : value;
    return status == SendResult::Error ? -1 : status == SendResult::Next;
}
API(PySeqIter_New)(JSValue sequence) { return isSequence(sequence) ? newSequenceIterator(sequence) : badInternalCall(); }
EXPORT(PyCallIter_New, newCallIterator)
API(PyWeakref_NewRef)(JSValue target, Optional callback) { return newWeakRef(target, callback); }
API(PyWeakref_NewProxy)(JSValue target, Optional callback) { return callIn(ID(_weakref), ID(proxy), target, orNone(callback)); }
API(PyWeakref_GetRef)(Optional ref, New* result) { return store(result, !ref ? badInternalCall() : isWeakRef(ref) ? Maybe(weakRefTarget(ref)) : typeError("expected a weakref")); }
API(PyWeakref_GetObject)(JSValue ref) -> Object { return isWeakRef(ref) ? orNone(weakRefTarget(ref)) : badInternalCall(); }

// Calls

API(PyObject_Call)(JSValue callable, PyTuple* args, Optional keywords) { return Py::apply(callable, args->span(), asOrNull<PyDict>(keywords)); }
API(PyObject_CallObject)(JSValue callable, Optional args) { return args && !isTuple(args) ? typeError("argument list must be a tuple") : Py::apply(callable, args ? asTuple(args)->span() : Values()); }
EXPORT(PyCFunction_Call, PyObject_Call_)
API(PyObject_CallNoArgs)(JSValue callable) { return call(callable); }
API(PyVectorcall_NARGS)(size_t count) { return count & ssizeMax; }
API(PyObject_Vectorcall)(JSValue callable, Object* args, ssize count, Optional names)
{
    PyTuple* keywords = names && asTuple(names)->size() ? asTuple(names) : nullptr;
    Translated<JSValue> values(std::span(args, (count &= ssizeMax) + (keywords ? keywords->size() : 0)));
    return Py::apply(callable, { values.items, count, keywords });
}
API(PyObject_VectorcallMethod)(JSValue name, Object* args, ssize count, Optional names) -> JSValue
{
    bool isUnbound;
    JSValue method = TRY(getMethod(**args, name, isUnbound));
    return PyObject_Vectorcall_(method, args + !isUnbound, count - !isUnbound, names);
}

// Numbers

#define BINARY(name, function, Function) EXPORT(PyNumber_##name, function) EXPORT(PyNumber_InPlace##name, inPlace##Function)
BINARY(Add, add, Add) BINARY(Subtract, subtract, Subtract) BINARY(Multiply, multiply, Multiply) BINARY(MatrixMultiply, matrixMultiply, MatrixMultiply) BINARY(FloorDivide, floorDivide, FloorDivide) BINARY(Power, power, Power)
BINARY(TrueDivide, trueDivide, TrueDivide) BINARY(Lshift, leftShift, LeftShift) BINARY(Rshift, rightShift, RightShift) BINARY(And, bitAnd, BitAnd) BINARY(Or, bitOr, BitOr) BINARY(Xor, bitXor, BitXor) BINARY(Remainder, Py::remainder, Remainder)
EXPORT(PyNumber_Divmod, divmod) EXPORT(PyNumber_Negative, negative) EXPORT(PyNumber_Positive, positive) EXPORT(PyNumber_Invert, invert) EXPORT(PyNumber_Absolute, absolute) EXPORT(PyNumber_Index, toIndex)
EXPORT(PyNumber_Long, toInt) EXPORT(PyNumber_Float, toFloat) EXPORT(PyNumber_Check, test<isNumber>) EXPORT(PyFloat_FromString, floatFromString)
API(PyNumber_ToBase)(JSValue value, int base) -> JSValue { return base == 2 || base == 8 || base == 10 || base == 16 ? intToStr(TRY(toIndex(value)), base) : systemError("PyNumber_ToBase: base must be 2, 8, 10 or 16"); }
API(PyBool_FromLong)(long value) { return pyBool(value); }
template<typename T> static JSValue intFrom(T value) { return pyInt(value); }
EXPORT(PyLong_FromInt32, intFrom<int32_t>) EXPORT(PyLong_FromUInt32, intFrom<uint32_t>) EXPORT(PyLong_FromInt64, intFrom<int64_t>) EXPORT(PyLong_FromLong, intFrom<int64_t>) EXPORT(PyLong_FromLongLong, intFrom<int64_t>)
EXPORT(PyLong_FromSsize_t, intFrom<int64_t>) EXPORT(PyLong_FromUInt64, intFrom<uint64_t>) EXPORT(PyLong_FromUnsignedLong, intFrom<uint64_t>) EXPORT(PyLong_FromUnsignedLongLong, intFrom<uint64_t>)
EXPORT(PyLong_FromSize_t, intFrom<uint64_t>) EXPORT(PyLong_FromVoidPtr, intFrom<uint64_t>)
EXPORT(PyLong_AsInt, toCInt) EXPORT(PyLong_AsSsize_t, intToSize) EXPORT(PyLong_AsUnsignedLongMask, toUInt64Masked) EXPORT(PyLong_AsUnsignedLongLongMask, toUInt64Masked)
API(PyLong_AsLong)(JSValue value) { return toInt64(value); }
API(PyLong_AsLongLong)(JSValue value) { return toInt64(value, "long long"); }
API(PyLong_AsLongAndOverflow)(Optional value, int* overflow) { return *overflow = 0, value ? toInt64(value, *overflow) : badInternalCall(); }
EXPORT(PyLong_AsLongLongAndOverflow, PyLong_AsLongAndOverflow_)
template<Literal type> static std::optional<uint64_t> unsignedOf(JSValue value) { return isInt(value) ? toUInt64(value, type.characters) : typeError("an integer is required"); }
EXPORT(PyLong_AsUnsignedLong, unsignedOf<"unsigned long">) EXPORT(PyLong_AsUnsignedLongLong, unsignedOf<"unsigned long long">) EXPORT(PyLong_AsSize_t, unsignedOf<"size_t">)
API(PyLong_AsVoidPtr)(JSValue value) -> uint64_t { return isInt(value) && intSign(value) < 0 ? toInt64(value).value_or(0) : unsignedOf<"unsigned long">(value).value_or(0); }
static bool isLittleEndian(int flags) { return flags & 3; }
Size toNativeBytes(JSValue value, uint8_t* buffer, ssize size, int flags)
{
    if (size < 0 || (!isInt(value) && (flags == -1 || !(flags & 16))))
        return size < 0 ? badInternalCall() : typeError("expect int, got %T", value);
    bool isNegative = intSign(value = TRY(toIndex(value))) < 0;
    if (isNegative && flags != -1 && (flags & 8))
        return valueError("Cannot convert negative int");
    ssize needed = bitLength(value) / 8 + 1;
    Vector<uint8_t, 16> bytes(std::max(size, needed));
    intToByteArray(value, bytes.mutableSpan(), true, true);
    isLittleEndian(flags) ? std::copy_n(bytes.begin(), size, buffer) : std::reverse_copy(bytes.begin(), bytes.begin() + size, buffer);
    bool isCompact = bitLength(value) <= 30;
    if (ssize bits = isNegative ? bitLength(invert(value)) + 1 : bitLength(value) + !(flags & 4); size && bits <= size * 8)
        return std::min(size, isCompact ? 8 : needed);
    return isCompact && (isNegative || !size || bitLength(value) > size * 8) ? 8 : needed;
}
EXPORT(PyLong_AsNativeBytes, toNativeBytes)
template<Literal type, ssize size> static bool toFixedSize(JSValue value, uint8_t* result)
{
    uint8_t bytes[size];
    return TRY(toNativeBytes(value, bytes, size, 3 | 16 | (type.characters[0] == 'u') * 12)) <= size ? !!memcpy(result, bytes, size) : overflowError("Python int too large to convert to C %s", type.characters);
}
EXPORT(PyLong_AsInt32, toFixedSize<"int32_t", 4>) EXPORT(PyLong_AsUInt32, toFixedSize<"uint32_t", 4>) EXPORT(PyLong_AsInt64, toFixedSize<"int64_t", 8>) EXPORT(PyLong_AsUInt64, toFixedSize<"uint64_t", 8>)
API(PyLong_FromNativeBytes)(uint8_t* buffer, ssize size, int flags) { return buffer ? intFromByteArray(bytesAt(buffer, size), isLittleEndian(flags), flags == -1 || !(flags & 4)) : badInternalCall(); }
API(PyLong_FromUnsignedNativeBytes)(uint8_t* buffer, ssize size, int flags) { return PyLong_FromNativeBytes_(buffer, size, (flags & 3) | 4); }
API(PyLong_FromString)(const char* text, const char** end, int base)
{
    JSValue result = (base && base < 2) || base > 36 ? valueError("int() arg 2 must be >= 2 and <= 36") : intFromString(text, base);
    if (end)
        *end = text + (result ? strlen(text) : 0);
    return result;
}
constexpr int digitBits = 30;
API(PyLong_GetNativeLayout)() { return "\x1e\x04\xff\xff"; }
struct LongExport {
    int64_t value;
    uint8_t isNegative;
    ssize count;
    uint32_t* digits;
    void* owned;
};
API(PyLong_Export)(JSValue value, LongExport* result) -> bool
{
    *result = { };
    if (auto small = TRY(isInt(value) || typeError("expect int, got %T", value)) ? int64IfFits(value) : std::nullopt)
        return result->value = *small, true;
    ssize count = (bitLength(value) + digitBits - 1) / digitBits;
    Vector<uint8_t> bytes(count * 4 + 8);
    intToByteArray(absolute(exactInt(value)), bytes.mutableSpan(), true, false);
    auto* digits = static_cast<uint32_t*>(malloc(count * 4));
    for (ssize i = 0; i < count; ++i)
        digits[i] = WTF::unalignedLoad<uint64_t>(&bytes[i * digitBits / 8]) >> i * digitBits % 8 & ((1 << digitBits) - 1);
    return *result = { 0, intSign(value) < 0, count, digits, digits }, true;
}
API(PyLong_FreeExport)(LongExport* exported) { free(std::exchange(exported->owned, nullptr)); }
API(PyLongWriter_Create)(int isNegative, ssize count, void** digits) -> LongExport*
{
    *digits = nullptr;
    auto* writer = static_cast<LongExport*>(TRY(count <= 0 ? valueError("ndigits must be positive") : calloc(count + sizeof(LongExport), 4) ?: memoryError()));
    return &(*writer = { 0, !!isNegative, count, static_cast<uint32_t*>(*digits = writer + 1) });
}
API(PyLongWriter_Finish)(LongExport* writer) -> JSValue
{
    auto discard = makeScopeExit([&] { free(writer); });
    Vector<uint8_t> bytes(FillWith { }, writer->count * 4 + 8, 0);
    for (ssize i = 0; i < writer->count; ++i)
        WTF::unalignedStore<uint64_t>(&bytes[i * digitBits / 8], bytes[i * digitBits / 8] | static_cast<uint64_t>(writer->digits[i]) << i * digitBits % 8);
    JSValue magnitude = TRY(intFromByteArray(bytes.span(), true, false));
    return writer->isNegative ? negative(magnitude) : magnitude;
}
PY_EXPORT New PyLong_FromDouble(double value) { return FloatStatus(), intFromDouble(value); }
PY_EXPORT double PyLong_AsDouble(Object value) { return FloatStatus(), (!*value ? badInternalCall() : isInt(*value) ? intToDouble(*value) : typeError("an integer is required")).value_or(-1); }
PY_EXPORT New PyFloat_FromDouble(double value) { return FloatStatus(), pyFloat(value); }
PY_EXPORT double PyFloat_AsDouble(Object value) { return CallFromC(), (*value ? toDouble(*value) : badArgument()).value_or(-1); }
PY_EXPORT double PyFloat_GetMax() { return DBL_MAX; }
PY_EXPORT double PyFloat_GetMin() { return DBL_MIN; }
PY_EXPORT New PyComplex_FromDoubles(double real, double imag) { return CallFromC(), newComplex({ real, imag }); }
PY_EXPORT double PyComplex_RealAsDouble(Object value) { return CallFromC(), toComplex(*value).value_or(Complex(-1, -1)).real(); }
PY_EXPORT double PyComplex_ImagAsDouble(Object value) { return CallFromC(), toComplex(*value).value_or(Complex(-1, -1)).imag(); }
PY_EXPORT char* PyOS_double_to_string(double value, char code, int precision, int flags, int* type)
{
    TRY((code && strchr("eEfFgG", code)) || (code == 'r' && !precision) || badInternalCall());
    if (type)
        *type = std::isnan(value) ? 2 : std::isinf(value);
    std::string text = doubleToString(value, code, precision, flags);
    return copyForC(text);
}
PY_EXPORT double PyOS_string_to_double(const char* text, const char** end, Object overflowType)
{
    size_t length;
    double result = parseDouble(text, length);
    if (end)
        *end = text + length;
    if (!length || (!end && text[length]))
        return valueError("could not convert string to float: '%.200s'", text), -1;
    return *overflowType && std::isinf(result) && !isASCIIAlpha(text[length - 1]) ? raise(*overflowType, "value too large to convert to float: '%.200s'", text), -1 : result;
}

// Containers

EXPORT(PySequence_Check, test<isSequence>) EXPORT(PySequence_Size, sequenceLength) EXPORT(PySequence_Length, sequenceLength) EXPORT(PySequence_Concat, sequenceConcat) EXPORT(PySequence_InPlaceConcat, sequenceInPlaceConcat)
EXPORT(PySequence_Repeat, sequenceRepeat) EXPORT(PySequence_InPlaceRepeat, sequenceInPlaceRepeat) EXPORT(PySequence_GetItem, sequenceItem) EXPORT(PySequence_GetSlice, sequenceSlice) EXPORT(PySequence_List, toList)
EXPORT(PyMapping_Check, test<isMapping>) EXPORT(PyMapping_Size, mappingLength) EXPORT(PyMapping_Length, mappingLength) EXPORT(PyMapping_Keys, mappingKeys) EXPORT(PyMapping_Values, mappingValues) EXPORT(PyMapping_Items, mappingItems)
API(PySequence_Contains)(JSValue sequence, Optional item) -> Truth { return item ? contains(sequence, item) : TRY(length(sequence)) ? nullArgument() : Truth(false); }
EXPORT(PySequence_In, PySequence_Contains_)
API(PySequence_SetItem)(JSValue sequence, ssize i, Optional value) { return setSequenceItem(sequence, i, typeOf(sequence)->sq_ass_item ? JSValue(value) : None); }
API(PySequence_DelItem)(JSValue sequence, ssize i) { return setSequenceItem(sequence, i, { }); }
API(PySequence_SetSlice)(JSValue sequence, ssize start, ssize stop, Optional value) { return setSequenceSlice(sequence, start, stop, value); }
API(PySequence_DelSlice)(JSValue sequence, ssize start, ssize stop) { return setSequenceSlice(sequence, start, stop, { }); }
API(PySequence_Count)(JSValue sequence, JSValue item) { return iterSearch(sequence, item, Search::Count); }
API(PySequence_Index)(JSValue sequence, JSValue item) { return iterSearch(sequence, item, Search::Index); }
API(PySequence_Tuple)(JSValue sequence) { return toTuple(sequence); }
API(PySequence_Fast)(JSValue sequence, const char* message) -> JSValue { return isExactList(sequence) || isExactTuple(sequence) ? sequence : newList(TRY(toTuple(sequence, message))->span()); }
API(PyMapping_GetItemString)(JSValue mapping, const char* key) -> JSValue { return getItem(mapping, TRY(strFromC(key))); }
API(PyMapping_SetItemString)(JSValue mapping, const char* key, JSValue value) -> bool { return setItem(mapping, TRY(strFromC(key)), value); }
API(PyMapping_GetOptionalItem)(Optional mapping, Optional key, New* result) { return store(result, mapping && key ? getOptionalItem(mapping, key) : nullArgument()); }
API(PyMapping_GetOptionalItemString)(Optional mapping, const char* key, New* result) { return PyMapping_GetOptionalItem_(mapping, { strFromC(key) }, result); }
API(PyMapping_HasKeyWithError)(Optional mapping, Optional key) -> Truth { return !!TRY(mapping && key ? getOptionalItem(mapping, key) : nullArgument()); }
API(PyMapping_HasKeyStringWithError)(Optional mapping, const char* key) { return PyMapping_HasKeyWithError_(mapping, { strFromC(key) }); }
API(PyMapping_HasKey)(Optional mapping, Optional key) { return ignoringErrors(PyMapping_HasKeyWithError_(mapping, key), "PyMapping_HasKey", "PyMapping_HasKeyWithError(), PyMapping_GetOptionalItem() or PyObject_GetItem()"); }
API(PyMapping_HasKeyString)(Optional mapping, const char* key)
{
    return ignoringErrors(PyMapping_HasKeyStringWithError_(mapping, key), "PyMapping_HasKeyString", "PyMapping_HasKeyStringWithError(), PyMapping_GetOptionalItemString() or PyMapping_GetItemString()");
}

static void clampSlice(ssize& start, ssize& stop, ssize size) { stop = std::clamp(stop, start = std::clamp<ssize>(start, 0, size), size); }
template<typename T> static Size sizeOfContainer(T* container) { return container->size(); }
template<typename T> static T* sliceOf(T* sequence, ssize start, ssize stop) { return clampSlice(start, stop, sequence->size()), sequence->slice(start, stop); }
template<typename T> static Object itemOf(T* sequence, ssize i) { return isValidIndex(i, sequence->size()) ? sequence->at(i) : indexError("%s index out of range", typeFor<T>()); }
template<typename T> static bool setItemOf(T* sequence, ssize i, Stolen item)
{
    bool isValid = isValidIndex(i, sequence->size());
    TRY(std::same_as<T, PyList> || (isValid && !sequence->at(i)) || isOwnedByC(sequence) || badInternalCall());
    if constexpr (std::same_as<T, PyTuple>)
        typeOf(sequence)->layout.classInfo == PyTuple::info() && isValid && (sequence->cachedHash() = 0);
    return isValid ? ext().lastPlainTuple = nullptr, sequence->set(i, item), !hasError() : indexError("%s assignment index out of range", typeFor<T>());
}
EXPORT(PyTuple_Size, sizeOfContainer<PyTuple>) EXPORT(PyTuple_GetSlice, sliceOf<PyTuple>) EXPORT(PyTuple_GetItem, itemOf<PyTuple>) EXPORT(PyTuple_SetItem, setItemOf<PyTuple>)
static PyList* keeperOfItems(JSValue arrayLike, ssize first, bool wantsRest) // Something has to own what C borrows.
{
    JSWeakMap* known = WEAK_MAP;
    if (!known->has(arrayLike.asCell()))
        known->set(vm(), arrayLike.asCell(), lent(newList()));
    PyList* keeper = asList(known->get(arrayLike.asCell()));
    ssize size = TRY(length(arrayLike));
    for (ssize i = first; isValidIndex(i, size) && (wantsRest || i == first); ++i) {
        JSValue item = TRY(sequenceItem(arrayLike, i));
        TRY(keeper->resize(size) && keeper->set(i, item));
    }
    return keeper->resize(size) ? keeper : nullptr;
}
static JSValue sliceFrom(ssize start, ssize stop) { return newSlice(pyInt(std::max<ssize>(start, 0)), pyInt(std::max<ssize>(stop, 0)), None); }
API(PyList_Size)(AnyList list) { return list.isPlain ? list->size() : length(list); }
API(PyList_GetSlice)(AnyList list, ssize start, ssize stop) { return list.isPlain ? sliceOf(asList(list), start, stop) : getItem(list, sliceFrom(start, stop)); }
API(PyList_GetItem)(AnyList list, ssize i) -> Object { return itemOf(list.isPlain ? asList(list) : TRY(keeperOfItems(list, i, false)), i); }
API(PyList_SetItem)(AnyList list, ssize i, Stolen item) { return list.isPlain ? setItemOf(asList(list), i, item) : setItem(list, pyInt(i < 0 ? ssizeMax : i), orNone(item)); }
// What follows is valid as well if it is one of the first.
API(_PySequence_ItemAddress)(Object object, ssize i) -> void*
{
    JSCell* cell = (*object).asCell();
    if (static Object none = None; !isTuple(cell) && !ownsItems(cell) && isArrayLike(cell) && (!(cell = (ErrorSaver(), keeperOfItems(cell, i, i <= 1) ?: (deferError(), nullptr))) || i >= asList(cell)->size()))
        return &none;
    bool isShared = !isTuple(cell) && !ownsItems(cell);
    ssize size = FastSequence(cell).size();
    JSValue* items = isTuple(cell) ? asTuple(cell)->data() : asList(cell)->isDense() ? asList(cell)->data() : nullptr;
    auto isPlain = [&](JSValue item) { return toC(item) == std::bit_cast<uintptr_t>(item) && (item || !isShared); };
    if (items && (i > 1 && i < size ? isPlain(items[i]) : cell == ext().lastPlainTuple || std::all_of(items, items + size, isPlain)))
        return i <= 1 && isTuple(cell) && (ext().lastPlainTuple = cell), items + i;
    auto& known = textForC(cell);
    bool isNew = std::exchange(known.limit, size) != static_cast<size_t>(size);
    auto* copy = static_cast<Object*>(known.copy = isNew ? realloc(known.copy, size * sizeof(Object)) : known.copy);
    for (ssize j = isNew || i <= 1 ? 0 : i, end = j ? std::min(j + 1, size) : size; j < end; ++j)
        copy[j] = isShared ? asList(cell)->at(j) : items[j];
    return copy + i;
}
API(_PySequence_InitItem)(JSValue sequence, ssize i, Stolen item)
{
    ext().lastPlainTuple = nullptr;
    isTuple(sequence) ? (leaveToC(asTuple(sequence)->at(i)), asTuple(sequence)->set(i, item)) : void((isList(sequence) ? leaveToC(asList(sequence)->at(i)), asList(sequence)->set(i, item) : setItem(sequence, pyInt(i), orNone(item))) || deferError());
}
API(_PyObject_FromField)(Object value) -> Object { return *value; }
API(_PyException_Field)(PyException* error, size_t offset) { return reinterpret_cast<char*>(error->fields()) + offset; }
API(_PyObject_BorrowAttr)(JSValue object, const char* name) -> Object { return getAttr(object, intern(name)); }
API(PyTuple_New)(ssize size) { return size < 0 ? badInternalCall() : newTuple(size); }
API(PyList_New)(ssize size) { return size < 0 ? badInternalCall() : newList(size); }
API(PyList_GetItemRef)(JSValue list, ssize i) { return isList(list) ? *itemOf(asList(list), i) : isArrayLike(list) ? getItem(list, pyInt(i < 0 ? ssizeMax : i)) : typeError("expected a list"); }
API(PyList_Append)(AnyList list, JSValue item) { return list.isPlain ? list->append(item) : !!list.call(ID(append), { item }); }
API(PyList_Insert)(AnyList list, ssize i, JSValue item) { return list.isPlain ? list->insert(i, item) : !!list.call(ID(insert), { pyInt(i), item }); }
API(PyList_SetSlice)(AnyList list, ssize start, ssize stop, Optional value) -> bool
{
    PyTuple* items = value ? TRY(toTuple(value, "can only assign an iterable")) : emptyTuple();
    return list.isPlain ? clampSlice(start, stop, list->size()), list->replace(start, stop, items->span()) : setItem(list, sliceFrom(start, stop), items);
}
API(PyList_Sort)(AnyList list) { return list.isPlain ? list->sort() : !!list.call(ID(sort)); }
API(PyList_Reverse)(AnyList list) { return list.isPlain ? list->reverse() : !!list.call(ID(reverse)); }
API(PyList_AsTuple)(AnyList list) { return list.isPlain ? list->toTuple() : toTuple(list); }
API(PyStructSequence_New)(PyType* type) { return type->allocate(); }
API(PyStructSequence_GetItem)(PyTuple* sequence, ssize i) -> Object { return sequence->at(i); }
API(PyStructSequence_SetItem)(PyTuple* sequence, ssize i, Stolen item) { sequence->set(i, item); }

static PyDict* anyDict(JSValue value) { return value && isAnyDict(value) ? asDict(value) : badInternalCall(); }
EXPORT(PyDict_New, newDict)
API(PyDictProxy_New)(JSValue mapping) { return call(ty().mappingproxy, mapping); }
API(PyDict_Size)(JSValue dict) -> Size { return TRY(anyDict(dict))->size(); }
API(PyDict_Clear)(JSValue dict) { !isDict(dict) || asDict(dict)->tryClear() || deferError(); }
API(PyDict_Copy)(PyDict* dict) { return dict->copy(); }
API(PyDict_Keys)(JSValue dict) -> JSValue { return TRY(anyDict(dict))->keys(); }
API(PyDict_Values)(JSValue dict) -> JSValue { return TRY(anyDict(dict))->values(); }
API(PyDict_Items)(JSValue dict) -> JSValue { return TRY(anyDict(dict))->items(); }
API(PyDict_Contains)(JSValue dict, JSValue key) -> Truth { return TRY(anyDict(dict))->contains(key); }
API(PyDict_SetItem)(JSValue dict, JSValue key, JSValue value) { return mutableDict(dict, "assignment") && asDict(dict)->set(key, value); }
API(PyDict_SetItemString)(JSValue dict, const char* key, JSValue value) -> bool { return PyDict_SetItem_(dict, TRY(nameFromC(key)), value); }
API(PyDict_DelItem)(JSValue dict, JSValue key) { return mutableDict(dict, "deletion") && asDict(dict)->remove(key); }
API(PyDict_DelItemString)(JSValue dict, const char* key) -> bool { return PyDict_DelItem_(dict, TRY(strFromC(key))); }
API(PyDict_GetItemWithError)(JSValue dict, JSValue key) -> Object { return TRY(TRY(anyDict(dict))->find(key)); }
API(PyDict_GetItemRef)(JSValue dict, JSValue key, New* result) { return store(result, key && anyDict(dict) ? asDict(dict)->find(key) : std::nullopt); }
API(PyDict_GetItemStringRef)(JSValue dict, const char* key, New* result) { return PyDict_GetItemRef_(dict, strFromC(key), result); }
static Object getQuietly(JSValue dict, const auto& makeKey, const char* function, const char* alternatives)
{
    ErrorSaver saver;
    JSValue key = makeKey();
    Maybe result = !key ? std::nullopt : !isAnyDict(dict) ? JSValue() : hash(key).and_then([&](ssize hash) { return asDict(dict)->find(key, hash); });
    return ignoringErrors(result || swallow(ty().KeyError) ? Truth(true) : std::nullopt, function, alternatives), result.value_or(JSValue());
}
API(PyDict_GetItem)(JSValue dict, JSValue key) { return getQuietly(dict, [&] { return key; }, "PyDict_GetItem", "PyDict_GetItemRef() or PyDict_GetItemWithError()"); }
API(PyDict_GetItemString)(JSValue dict, const char* key) { return getQuietly(dict, [&] { return strFromC(key); }, "PyDict_GetItemString", "PyDict_GetItemStringRef()"); }
API(PyDict_SetDefaultRef)(JSValue dict, JSValue key, JSValue otherwise, New* result) -> Truth
{
    Maybe found = mutableDict(dict, "assignment") ? asDict(dict)->find(key) : std::nullopt;
    JSValue value = !found ? JSValue() : *found ?: asDict(dict)->setDefault(key, otherwise);
    if (result)
        *result = value;
    return value ? Truth(!!*found) : std::nullopt;
}
API(PyDict_Next)(JSValue dict, ssize* position, Object* key, Object* value) -> int
{
    DictEntry entry;
    TRY(isAnyDict(dict) && *position >= 0 && asDict(dict)->next(*position, entry));
    return !(key && assign(key, entry.key)) && !(value && assign(value, entry.value));
}
API(PyDict_Merge)(JSValue dict, JSValue other, int overrides) { return mutableDict(dict, "assignment") && asDict(dict)->merge(other, static_cast<PyDict::Merge>(!!overrides)); }
API(PyDict_Update)(JSValue dict, JSValue other) { return PyDict_Merge_(dict, other, true); }
API(PyDict_MergeFromSeq2)(JSValue dict, JSValue pairs, int overrides) { return mutableDict(dict, "assignment") && asDict(dict)->mergePairs(pairs, static_cast<PyDict::Merge>(!!overrides)); }

static PySet* anySet(JSValue value) { return isAnySet(value) ? as<PySet>(value) : badInternalCall(); }
API(PySet_New)(Optional iterable) { return newSet(iterable); }
API(PyFrozenSet_New)(Optional iterable) { return newFrozenSet(iterable); }
API(PySet_Size)(JSValue set) -> Size { return TRY(anySet(set))->size(); }
API(PySet_Contains)(JSValue set, JSValue key) -> Truth { return TRY(anySet(set))->contains(key); }
API(PySet_Add)(JSValue set, JSValue key) { return (isSet(set) || (isAnySet(set) && isOwnedByC(set)) || badInternalCall()) && as<PySet>(set)->add(key); }
API(PySet_Discard)(PySet* set, JSValue key) { return set->discard(key); }
API(PySet_Pop)(PySet* set) { return set->pop(); }
API(PySet_Clear)(PySet* set) { return set->clear(), true; }

API(PySlice_New)(Optional start, Optional stop, Optional step) { return newSlice(orNone(start), orNone(stop), step); }
API(PySlice_AdjustIndices)(ssize length, ssize* start, ssize* stop, ssize step)
{
    PySlice::Range range { *start, *stop, step };
    length = range.adjust(length);
    return *start = range.start, *stop = range.stop, length;
}
API(PySlice_Unpack)(PySlice* slice, ssize* start, ssize* stop, ssize* step) -> bool
{
    auto range = TRY(slice->unpack());
    return *start = range.start, *stop = range.stop, *step = range.step;
}
API(PySlice_GetIndicesEx)(PySlice* slice, ssize length, ssize* start, ssize* stop, ssize* step, ssize* count) { return PySlice_Unpack_(slice, start, stop, step) && !assign(count, PySlice_AdjustIndices_(length, start, stop, *step)); }
API(PySlice_GetIndices)(PySlice* slice, ssize length, ssize* start, ssize* stop, ssize* step)
{
    auto read = [](JSValue value, ssize* result, ssize otherwise, ssize length) { return isNone(value) ? !assign(result, otherwise) : isInt(value) && !assign(result, intToSize(value).value_or(-1) + (intSign(value) < 0) * length); };
    return read(slice->step, step, 1, 0) && read(slice->start, start, *step < 0 ? length - 1 : 0, length) && read(slice->stop, stop, *step < 0 ? -1 : length, length) && *stop <= length && *start < length && *step;
}

// Bytes and buffers

API(PyBytes_FromStringAndSize)(const char* data, ssize size) { return size < 0 ? systemError("Negative size passed to PyBytes_FromStringAndSize") : data ? newBytes(bytesAt(data, size)) : newBytesToFill(size); }
API(PyBytes_FromString)(const char* text) { return newBytes(text); }
EXPORT(PyBytes_FromObject, bytesFromObject) EXPORT(PyBytes_Size, sizeOfContainer<PyBytes>)
API(PyBytes_AsString)(PyBytes* bytes) { return bytes->chars(); }
API(PyBytes_AsStringAndSize)(PyBytes* bytes, const char** data, ssize* size) { return (*data = bytes->chars()) && (size ? !assign(size, bytes->size()) : !std::ranges::count(bytes->span(), 0) || valueError("embedded null byte")); }
API(PyBytes_Concat)(New* left, Optional right)
{
    Buffer a, b;
    JSValue first = left->take();
    TRY_VOID(first && right && ((a.acquire(first) && b.acquire(right)) || typeError("can't concat %.100s to %.100s", right, first)));
    *left = sequenceConcat(newBytes(a.span()), right);
}
API(PyBytes_ConcatAndDel)(New* left, Stolen right) { PyBytes_Concat_(left, { right }); }
API(PyBytes_Repr)(PyBytes* bytes, int smartQuotes)
{
    Str text(bytesRepr(bytes->span()));
    return smartQuotes || text[1] == '\'' ? text.string() : format("b'%U'", replace(text.substring(2, text.size() - 1), STR("'"), STR("\\'")));
}
static JSValue firstOf(JSValue pair) { return pair ? asTuple(pair)->at(0) : pair; }
static JSValue viewOfMemory(const char* data, ssize size, int flags = PyBUF_READ) { return size < 0 ? badInternalCall() : newMemoryView(nullptr, std::bit_cast<uint8_t*>(data), size, flags != PyBUF_WRITE); }
API(PyBytes_DecodeEscape)(const char* data, ssize size, const char* errors) { return size > ssizeMax - 33 ? newBytes(size) : decodeBytesEscape(bytesAt(data, size), errors); }
API(PyByteArray_FromStringAndSize)(const char* data, ssize size)
{
    return size < 0 ? systemError("Negative size passed to PyByteArray_FromStringAndSize") : size > ssizeMax - 33 ? overflowError("byte string is too large") : data ? newByteArray(bytesAt(data, size)) : call(ty().bytearray, pyInt(size));
}
API(PyByteArray_FromObject)(JSValue source) { return call(ty().bytearray, source); }
// No zero follows the contents of a Uint8Array, so C gets a copy. Another one tells who has written.
static bool mergeWithCopy(JSCell* cell)
{
    auto& known = textForC(cell);
    auto actual = as<PyByteArray>(cell)->span(), copy = asWritableBytes(known.utf8);
    auto* before = static_cast<uint8_t*>(known.copy);
    for (size_t i = 0, end = before && memcmp(copy.data(), before, copy.size()) && !as<PyByteArray>(cell)->isImmutable() ? std::min(actual.size(), copy.size()) : 0; i < end; ++i)
        copy[i] == before[i] || (actual[i] = copy[i]);
    if (!copy.data() || actual.size() != copy.size())
        known.didChange(known.limit), copy = asWritableBytes(known.utf8 = { static_cast<char*>(TRY(calloc(actual.size() + 1, 1))), actual.size() });
    return memcpySpan(copy, actual), (known.copy = known.copy ?: malloc(actual.size() + 1)) && memcpy(known.copy, actual.data(), actual.size());
}
void showWhatCWroteSlow(std::span<const uintptr_t> to)
{
    rt().life.debts.copied->fresh.removeAllMatching([&](JSCell* array) { return (to.empty() || std::ranges::contains(to, std::bit_cast<uintptr_t>(array))) && (mergeWithCopy(array), true); });
}
void takeBackCopies()
{
    for (std::unique_ptr<Debts::Copied> copied(std::exchange(rt().life.debts.copied, nullptr)); JSCell* array : copied->all) {
        if (vm().heap.unprotect(array); !--textForC(array).limit)
            mergeWithCopy(array), free(std::exchange(textForC(array).copy, nullptr));
    }
}
static PyByteArray* byteArrayFrom(Object object) { return object.bits && isByteArray(*object) ? as<PyByteArray>(*object) : badInternalCall(); }
API(PyByteArray_Size)(Object array) -> Size { return TRY(byteArrayFrom(array))->size(); }
API(PyByteArray_AsString)(Object object) -> void*
{
    PyByteArray* array = TRY(byteArrayFrom(object));
    if (auto*& copied = rt().life.debts.copied; !array->isNative() && !(copied = copied ?: new Debts::Copied)->fresh.contains(array)) {
        if (TRY(mergeWithCopy(array) || memoryError()) && copied->fresh.size() == 8)
            mergeWithCopy(copied->fresh[0]), copied->fresh.removeAt(0);
        copied->fresh.append(array), copied->all.append(array), vm().heap.protect(array), ++textForC(array).limit;
    }
    return array->isNative() ? array->data() : static_cast<void*>(textForC(array).utf8.data());
}
API(PyByteArray_Resize)(PyByteArray* array, ssize size) { return size < 0 ? valueError("Can only resize to positive sizes, got %zd", size) : array->resize(size); }
API(PyByteArray_Concat)(JSValue a, JSValue b) -> JSValue { return isBytes(a = TRY(ty().bytearray->sq_concat(a, b))) ? newByteArray(asBytesObject(a)->span()) : a; }

// `internal` has the low bit set if it stands for the storage.
bool getBuffer(JSValue object, CBuffer* view, int flags)
{
    Buffer buffer;
    TRY(view || !hasBuffer(object) ? buffer.acquire(object, flags) : bufferError("%s: view==NULL argument is obsolete", isByteArray(object) ? "bytearray_getbuffer" : isBytes(object) ? "PyBuffer_FillInfo" : typeOf(object)->sq_item ? "array_buffer_getbuf" : "bytesiobuf_getbuffer"));
    for (ssize** pointer : { &buffer.shape, &buffer.strides, &buffer.suboffsets }) {
        if (size_t offset = std::bit_cast<uintptr_t>(*pointer) - std::bit_cast<uintptr_t>(&buffer); offset < sizeof(CBuffer))
            *pointer = reinterpret_cast<ssize*>(view) + offset / sizeof(ssize);
    }
    if (buffer.storage)
        buffer.internal = std::bit_cast<void*>(New(buffer.storage).bits | 1);
    memcpy(view, static_cast<BufferInfo*>(&buffer), sizeof(CBuffer));
    view->object = noteOwned(std::exchange(buffer.object, { }));
    return true;
}
void adoptBuffer(BufferInfo& buffer)
{
    buffer.object = retained(decRef(JSValue::encode(buffer.object)));
    if (auto bits = std::bit_cast<uintptr_t>(buffer.internal); (bits & 1) && buffer.object && !typeOf(buffer.object)->bf_getbuffer.isExtension())
        buffer.storage = decRef(bits - 1).asCell(), buffer.internal = nullptr;
}
void releaseBuffer(CBuffer* view)
{
    Buffer buffer;
    memcpy(static_cast<BufferInfo*>(&buffer), view, sizeof(CBuffer));
    adoptBuffer(buffer);
    view->object = { };
}
bool fillBuffer(CBuffer* view, Optional object, void* data, ssize length, int readOnly, int flags)
{
    Buffer buffer;
    TRY(!view ? bufferError("PyBuffer_FillInfo: view==NULL argument is obsolete") : buffer.fill({ }, data, length, readOnly, readOnly == 1 ? flags : flags & ~PyBUF_WRITABLE));
    buffer.shape = buffer.shape ? &view->info().length : nullptr;
    buffer.strides = buffer.strides ? &view->info().itemSize : nullptr;
    memcpy(view, static_cast<BufferInfo*>(&buffer), sizeof(CBuffer));
    view->object = object;
    return true;
}
static BufferInfo infoOf(CBuffer* view)
{
    BufferInfo result;
    memcpy(&result.length, view->rest, sizeof(view->rest));
    result.data = view->data;
    return result;
}
EXPORT(PyObject_GetBuffer, getBuffer) EXPORT(PyBuffer_Release, releaseBuffer) EXPORT(PyBuffer_FillInfo, fillBuffer) EXPORT(PyMemoryView_FromMemory, viewOfMemory) EXPORT(PyMemoryView_GetContiguous, contiguousMemoryView)
API(PyBuffer_IsContiguous)(CBuffer* view, char order) -> int { return view->info().isContiguous(order); }
API(PyBuffer_GetPointer)(CBuffer* view, ssize* indices) { return view->info().pointer(indices); }
API(PyBuffer_SizeFromFormat)(const char* format) -> Size { return intToSize(TRY(callIn(ID(struct), ID(calcsize), TRY(strFromC(format))))); }
API(PyBuffer_ToContiguous)(uint8_t* destination, CBuffer* view, ssize length, char order) { return length == view->info().length ? infoOf(view).copyTo(destination, order) : valueError("PyBuffer_ToContiguous: len != view->len"); }
API(PyBuffer_FromContiguous)(CBuffer* view, uint8_t* source, ssize length, char order) { infoOf(view).copyFrom(bytesAt(source, length), order); }
API(PyBuffer_FillContiguousStrides)(int count, ssize* shape, ssize* strides, int itemSize, char order)
{
    for (ssize k = 0, stride = itemSize; k < count; ++k)
        strides[order == 'F' ? k : count - 1 - k] = std::exchange(stride, stride * shape[order == 'F' ? k : count - 1 - k]);
}
API(PyObject_CopyData)(JSValue destination, JSValue source) -> bool
{
    Buffer to, from;
    TRY(hasBuffer(destination) && hasBuffer(source) ? to.acquire(destination, PyBUF_FULL) && from.acquire(source, PyBUF_FULL_RO) : typeError("both destination and source must be bytes-like objects"));
    PyBytes* copy = TRY(to.length < from.length ? bufferError("destination is too small to receive data from source") : newBytes(from.length));
    return from.copyTo(copy->data(), 'C') && (to.copyFrom(copy->span(), 'C'), true);
}
API(PyMemoryView_FromObject)(JSValue object) { return newMemoryView(object); }
API(PyMemoryView_FromBuffer)(CBuffer* view) { return view->data ? newMemoryView(infoOf(view)) : valueError("PyMemoryView_FromBuffer(): info->buf must not be NULL"); }

// Text

TextForC& textForC(JSCell* string) { return ext().texts.ensure(string, [&] { return ext().newTexts.append(string), TextForC { }; }).iterator->value; }
const char* utf8ForC(JSValue object, ssize* size)
{
    JSString* string = asStr(object);
    auto& text = textForC(string).utf8;
    if (!text.data()) {
        DeferGC deferGC(vm());
        Bytes bytes = string->is8Bit() && isASCII(string) ? bytesOf(asciiView(string)) : TRY(encodeUTF8(object))->span();
        text = { static_cast<char*>(malloc(bytes.size() + 1)), bytes.size() };
        *std::ranges::copy(bytes, text.data()).out = 0;
    }
    return size && assign(size, text.size()), text.data();
}
JSString* strFromWide(const wchar_t* text, ssize size)
{
    TRY(((text || !size) && size >= -1) || badInternalCall());
    std::span characters(reinterpret_cast<const char32_t*>(text), size < 0 ? wcslen(text) : size);
    auto invalid = std::ranges::find_if(characters, [](char32_t c) { return c > maxCodePoint; });
    return invalid == characters.end() ? newStr(characters) : valueError("character U+%x is not in range [U+0000; U+10ffff]", *invalid);
}
static char32_t* copyCharacters(const Str& text, char32_t* buffer, ssize countIncludingNull)
{
    for (ssize i = 0; i < countIncludingNull; ++i)
        buffer[i] = i < text.size() ? text[i] : 0;
    return buffer;
}
static JSString* mustBeStr(JSValue value) { return isStr(value) ? asStr(value) : typeError("must be str, not %T", value); }
EXPORT(PyUnicode_FromString, strFromC) EXPORT(PyUnicode_InternFromString, nameFromC) EXPORT(PyUnicode_FromWideChar, strFromWide) EXPORT(PyUnicode_EncodeFSDefault, +[](StrObject text) { return realFile(fsEncode(text)); }) EXPORT(PyUnicode_FromEncodedObject, decodeObject)
API(PyUnicode_AsEncodedString)(StrObject text, const char* encoding, const char* errors) { return encode(text, encoding, errors); }
EXPORT(PyUnicode_AsRawUnicodeEscapeString, encodeRawUnicodeEscape)
API(PyUnicode_FromStringAndSize)(const char* data, ssize size)
{
    return size < 0 ? systemError("Negative size passed to PyUnicode_FromStringAndSize") : size && !data ? systemError("NULL string with positive size with NULL passed to PyUnicode_FromStringAndSize") : size > 4LL * String::MaxLength ? memoryError() : decodeUTF8(bytesAt(data, size));
}
API(PyUnicode_FromObject)(JSValue value) { return isExactStr(value) ? asStr(value) : isStr(value) ? newStr(String(implOf(asStr(value)))) : typeError("Can't convert '%.100s' object to str implicitly", value); }
API(PyUnicode_FromOrdinal)(unsigned character) { return character > maxCodePoint ? valueError("chr() arg not in range(0x110000)") : characterStr(character); }
API(PyUnicode_AsUTF8AndSize)(JSValue value, ssize* size) { return size && assign(size, -1), isStr(value) ? utf8ForC(value, size) : badArgument(); }
API(PyUnicode_GetLength)(JSString* string) -> Size { return strLength(string); }
API(PyUnicode_GetDefaultEncoding)() { return "utf-8"; }
API(PyUnicode_IsIdentifier)(JSString* string) -> int { return isIdentifier(string); }
API(PyUnicode_InternInPlace)(New* string) { (**string).isString() ? void(*string = intern(asStr(string->take()))) : void(); }
API(PyUnicode_ReadChar)(JSString* string, ssize i) { return isValidIndex(i, strLength(string)) ? Size(Str(string)[i]) : indexError("string index out of range"); }
API(PyUnicode_Substring)(JSString* string, ssize start, ssize end) { return start < 0 || end < 0 ? indexError("string index out of range") : (clampSlice(start, end, strLength(string)), Str(string).substring(start, end)); }
API(PyUnicode_AsUCS4)(JSString* string, char32_t* buffer, ssize size, int copiesNull) -> char32_t*
{
    if (ssize needed = strLength(string) + !!copiesNull; buffer && size >= needed)
        return copyCharacters(string, buffer, needed);
    return buffer && copiesNull && size > 0 && assign(buffer, 0), systemError("string is longer than the buffer");
}
API(PyUnicode_AsUCS4Copy)(JSString* string) -> char32_t* { return copyCharacters(string, static_cast<char32_t*>(TRY(allocateForC(strLength(string) * 4 + 4) ?: memoryError())), strLength(string) + 1); }
API(PyUnicode_AsWideChar)(JSValue string, char32_t* buffer, ssize size) -> Size
{
    ssize length = strLength(TRY(isStr(string) ? asStr(string) : badArgument()));
    return buffer ? copyCharacters(string, buffer, std::min(size, length + 1)), std::min(size, length) : length + 1;
}
API(PyUnicode_AsWideCharString)(JSValue string, ssize* size) -> char32_t*
{
    Str text(TRY(isStr(string) ? string : badArgument()));
    return !size && text.find(0) >= 0 ? valueError("embedded null character") : (size && assign(size, text.size()), PyUnicode_AsUCS4Copy_(text.string()));
}
API(PyUnicode_AsUTF8String)(StrObject string) { return encodeUTF8(string); }
API(PyUnicode_AsASCIIString)(StrObject string) { return encodeASCII(string); }
API(PyUnicode_AsLatin1String)(StrObject string) { return encodeLatin1(string); }
API(PyUnicode_AsUTF16String)(StrObject string) { return encodeUTF16(string, nullptr, 0); }
API(PyUnicode_AsUTF32String)(StrObject string) { return encodeUTF32(string, nullptr, 0); }
API(PyUnicode_AsUnicodeEscapeString)(JSString* string) { return firstOf(callIn(ID(_codecs), ID(unicode_escape_encode), string)); }
API(PyUnicode_AsCharmapString)(StrObject string, Optional mapping) { return mapping ? firstOf(callIn(ID(_codecs), ID(charmap_encode), string, None, mapping)) : badArgument(); }
API(PyUnicode_BuildEncodingMap)(JSString* string) { return callIn(ID(_codecs), ID(charmap_build), string); }
API(PyUnicode_Decode)(const char* data, ssize size, const char* encoding, const char* errors) { return size < 0 ? badInternalCall() : decode(bytesAt(data, size), encoding, errors); }
API(PyUnicode_DecodeUTF8Stateful)(const char* data, ssize size, const char* errors, ssize* consumed) -> JSValue
{
    JSString* result = TRY(size < 0 ? badInternalCall() : decodeUTF8(bytesAt(data, size), errors, consumed ? &size : nullptr));
    return consumed && assign(consumed, size), result;
}
API(PyUnicode_DecodeUTF8)(const char* data, ssize size, const char* errors) { return PyUnicode_DecodeUTF8Stateful_(data, size, errors, nullptr); }
API(PyUnicode_DecodeASCII)(const char* data, ssize size, const char* errors) { return PyUnicode_Decode_(data, size, "ascii", errors); }
API(PyUnicode_DecodeLatin1)(const char* data, ssize size, const char* errors) { return PyUnicode_Decode_(data, size, "latin1", errors); }
template<Literal name> static JSValue decodeWith(const char* data, ssize size, const char* errors) { return firstOf(callIn(ID(_codecs), internedLiteral<name>(), TRY(viewOfMemory(data, size)), newStrOrNone(errors), True)); }
EXPORT(PyUnicode_DecodeUnicodeEscape, decodeWith<"unicode_escape_decode">) EXPORT(PyUnicode_DecodeRawUnicodeEscape, decodeWith<"raw_unicode_escape_decode">) EXPORT(PyUnicode_DecodeUTF7, decodeWith<"utf_7_decode">)
API(PyUnicode_DecodeCharmap)(const char* data, ssize size, Optional mapping, const char* errors) -> JSValue { return firstOf(callIn(ID(_codecs), ID(charmap_decode), TRY(viewOfMemory(data, size)), newStrOrNone(errors), orNone(mapping))); }
API(PyUnicode_DecodeUTF7Stateful)(const char* data, ssize size, const char* errors, ssize* consumed) -> JSValue
{
    PyTuple* result = asTuple(TRY(callIn(ID(_codecs), ID(utf_7_decode), TRY(viewOfMemory(data, size)), newStrOrNone(errors), pyBool(!consumed))));
    return consumed && assign(consumed, clampToInt64(result->at(1))), result->at(0);
}
template<Literal name, bool isStateful> static JSValue decodeInOrder(const char* data, ssize size, const char* errors, int* order, ssize* consumed)
{
    PyTuple* result = asTuple(TRY(callIn(ID(_codecs), internedLiteral<name>(), TRY(viewOfMemory(data, size)), newStrOrNone(errors), pyInt(order ? *order : 0), pyBool(!isStateful || !consumed))));
    return order && assign(order, result->at(2).asInt32()), isStateful && consumed && assign(consumed, clampToInt64(result->at(1))), result->at(0);
}
EXPORT(PyUnicode_DecodeUTF16, decodeInOrder<"utf_16_ex_decode", false>) EXPORT(PyUnicode_DecodeUTF16Stateful, decodeInOrder<"utf_16_ex_decode", true>)
EXPORT(PyUnicode_DecodeUTF32, decodeInOrder<"utf_32_ex_decode", false>) EXPORT(PyUnicode_DecodeUTF32Stateful, decodeInOrder<"utf_32_ex_decode", true>)
API(PyUnicode_DecodeFSDefaultAndSize)(const char* data, ssize size) { return size < 0 ? badInternalCall() : fsDecode({ data, data + size }); }
API(PyUnicode_DecodeFSDefault)(const char* text) { return fsDecode(text); }
static bool checkLocaleErrors(const char* errors) { return !errors || !strcmp(errors, "strict") || !strcmp(errors, "surrogateescape") || valueError("unsupported error handler"); }
API(PyUnicode_DecodeLocaleAndSize)(const char* data, ssize size, const char* errors) -> JSValue
{
    return static_cast<ssize>(strlen(data)) != size ? valueError("embedded null byte") : checkLocaleErrors(errors) ? decodeLocale(data, errors && errors[1] == 'u') : nullptr;
}
API(PyUnicode_DecodeLocale)(const char* text, const char* errors) { return PyUnicode_DecodeLocaleAndSize_(text, strlen(text), errors); }
API(PyUnicode_EncodeLocale)(StrObject string, const char* errors) { return checkLocaleErrors(errors) ? encodeLocale(string, errors && errors[1] == 'u') : nullptr; }
template<auto convert> static int pathConverter(Optional path, New* result) { return path ? assign(result, TRY(convert(path))) | 0x20000 : (result->take(), 1); }
EXPORT(PyUnicode_FSConverter, pathConverter<+[](JSValue path) { return realFile(fsConvert(path)); }>) EXPORT(PyUnicode_FSDecoder, pathConverter<fsDecodePath>)
API(PyUnicode_Concat)(JSValue a, JSValue b) -> JSValue { return ty().str->sq_concat(TRY(mustBeStr(a)), b); }
API(PyUnicode_Append)(New* left, Optional right)
{
    JSValue first = left ? left->take() : JSValue();
    first && right && isStr(first) && isStr(right) ? void(*left = concat(asStr(first), asStr(right))) : void(nullArgument());
}
API(PyUnicode_AppendAndDel)(New* left, Stolen right) { PyUnicode_Append_(left, { right }); }
API(PyUnicode_Contains)(JSValue string, JSValue part) -> Truth { return ty().str->sq_contains(isStr(part) ? TRY(mustBeStr(string)) : emptyStr(), part); }
API(PyUnicode_Compare)(JSValue a, JSValue b) { return isStr(a) && isStr(b) ? Size(std::clamp(compareStrings(asStr(a), asStr(b)), -1, 1)) : typeError("Can't compare %.100s and %.100s", a, b); }
API(PyUnicode_CompareWithASCIIString)(JSString* string, const char* text) { return std::clamp(compareStrings(string, decodeLatin1(bytesOf(text))), -1, 1); }
API(PyUnicode_Equal)(JSValue a, JSValue b) { return isStr(a) && isStr(b) ? Truth(equalStrings(asStr(a), asStr(b))) : typeError("%s argument must be str, not %T", isStr(a) ? "second" : "first", isStr(a) ? b : a); }
API(PyUnicode_EqualToUTF8AndSize)(JSString* string, const char* text, size_t size) -> int
{
    if (string->is8Bit() && isASCII(string))
        return asciiView(string) == std::string_view(text, size);
    ErrorSaver saver;
    return TRY_OR(return (clearError(), 0), utf8(string)).view() == std::string_view(text, size);
}
API(PyUnicode_EqualToUTF8)(JSString* string, const char* text) { return PyUnicode_EqualToUTF8AndSize_(string, text, strlen(text)); }
API(PyUnicode_RichCompare)(JSValue a, JSValue b, CompareOp op) { return isStr(a) ? ty().str->tp_richcompare(a, b, op) : NotImplemented; }
static Size search(JSString* method, JSValue string, JSValue part, ssize start, ssize end) { return intToSize(TRY(callUnbound(ty().str, method, string, TRY(mustBeStr(string) ? mustBeStr(part) : nullptr), pyInt(start), pyInt(end)))); }
API(PyUnicode_Count)(JSValue string, JSValue part, ssize start, ssize end) { return search(ID(count), string, part, start, end); }
API(PyUnicode_Find)(JSValue string, JSValue part, ssize start, ssize end, int direction) { return search(direction > 0 ? ID(find) : ID(rfind), string, part, start, end).value_or(-2); }
API(PyUnicode_FindChar)(JSValue string, char32_t character, ssize start, ssize end, int direction) { return character > maxCodePoint ? -1 : PyUnicode_Find_(string, characterStr(character), start, end, direction); }
API(PyUnicode_Tailmatch)(JSValue string, JSValue part, ssize start, ssize end, int direction) { return search(direction > 0 ? ID(endswith) : ID(startswith), string, part, start, end); }
API(PyUnicode_Format)(JSValue format, JSValue args) -> JSValue { return percentFormat(TRY(mustBeStr(format)), args); }
API(PyUnicode_Join)(Optional separator, JSValue items) -> JSValue
{
    TRY_OR(return join(separator ? asStr(separator) : STR(" "), items), separator && !isStr(separator));
    auto sequence = TRY(FastSequence::of(items, "can only join an iterable"));
    return !sequence.size() ? emptyStr() : sequence.size() > 1 ? typeError("separator: expected str instance, %.80s found", separator) : join(emptyStr(), tupleOf(sequence[0]));
}
API(PyUnicode_Partition)(JSValue string, JSValue separator) -> JSValue { return callUnbound(ty().str, ID(partition), TRY(mustBeStr(string)), separator); }
API(PyUnicode_RPartition)(JSValue string, JSValue separator) -> JSValue { return callUnbound(ty().str, ID(rpartition), TRY(mustBeStr(string)), separator); }
API(PyUnicode_Split)(JSValue string, Optional separator, ssize count) -> JSValue { return TRY(mustBeStr(string) && (!separator || mustBeStr(separator))), callUnbound(ty().str, ID(split), string, orNone(separator), pyInt(count)); }
API(PyUnicode_RSplit)(JSValue string, Optional separator, ssize count) -> JSValue { return TRY(mustBeStr(string) && (!separator || mustBeStr(separator))), callUnbound(ty().str, ID(rsplit), string, orNone(separator), pyInt(count)); }
API(PyUnicode_Splitlines)(JSValue string, int keepsEnds) -> JSValue { return callUnbound(ty().str, ID(splitlines), TRY(mustBeStr(string)), pyBool(keepsEnds)); }
API(PyUnicode_Replace)(JSValue string, JSValue old, JSValue replacement, ssize count) -> JSValue { return TRY(mustBeStr(string) && mustBeStr(old) && mustBeStr(replacement)), callUnbound(ty().str, ID(replace), string, old, replacement, pyInt(count)); }
API(PyUnicode_Translate)(JSValue string, Optional table, const char* errors) -> JSValue { return table ? translateCharmap(TRY(mustBeStr(string)), table, errors) : badArgument(); }
// These two need no thread state.
enum ErrorHandler { UnknownHandler, Strict, Escape, Replace, Ignore, Backslash, Pass, CharacterReference, OtherHandler };
API(_Py_GetErrorHandler)(const char* name) -> int
{
    constexpr std::string_view names[] = { "strict", "surrogateescape", "replace", "ignore", "backslashreplace", "surrogatepass", "xmlcharrefreplace" };
    return std::ranges::find(names, name ?: "strict") - names + Strict;
}
static int failAt(size_t position, const char* reason, size_t* positionResult, const char** reasonResult) { return positionResult && assign(positionResult, position), reasonResult && assign(reasonResult, reason), -2; }
API(_Py_DecodeLocaleEx)(const uint8_t* text, char32_t** output, size_t* size, const char** reason, int usesLocale, int handler) -> int
{
    bool isUTF8 = !usesLocale && (isDarwin() || Py_UTF8Mode > 0);
    TRY_OR(return -3, handler == Strict || handler == Escape || (handler == Pass && isUTF8));
    size_t length = strlen(byteCast<char>(text)), count = 0;
    auto* result = static_cast<char32_t*>(TRY_OR(return -1, allocateZeroedForC(length + 1, 4, RawDomain)));
    for (size_t i = 0, start; (start = i) < length; ++count) {
        if (mbstate_t state { }; isUTF8)
            U8_NEXT(text, i, length, result[count]);
        else if ((i += mbrtowc(reinterpret_cast<wchar_t*>(result + count), byteCast<char>(text + i), length - i, &state)) - start > length || U_IS_SURROGATE(result[count]))
            result[count] = -1;
        if (const uint8_t* bad = text + start; result[count] <= maxCodePoint)
            continue;
        else if (handler == Escape)
            result[count] = 0xdc00 + *bad, i = start + 1;
        else if (handler == Pass && bad[0] >> 4 == 14 && bad[1] >> 6 == 2 && bad[2] >> 6 == 2)
            result[count] = (bad[0] & 15) << 12 | (bad[1] & 63) << 6 | (bad[2] & 63), i = start + 3;
        else
            return freeForC(result, RawDomain), failAt(start, !isUTF8 ? "decoding error" : *bad < 0xc2 || *bad > 0xf4 ? "invalid start byte" : i == length ? "unexpected end of data" : "invalid continuation byte", size, reason);
    }
    return size && assign(size, count), assign(output, result);
}
API(Py_DecodeLocale)(const uint8_t* text, size_t* size, char32_t* result) { return _Py_DecodeLocaleEx_(text, &result, size, nullptr, false, Escape) ? size && assign(size, -1), nullptr : result; }
template<Domain domain> static int encodeWide(const wchar_t* text, uint8_t** output, size_t* errorPosition, const char** reason, int usesLocale, int handler)
{
    bool isUTF8 = !usesLocale && (isDarwin() || Py_UTF8Mode > 0);
    TRY_OR(return -3, handler == Strict || handler == Escape || (handler == Pass && isUTF8));
    auto* result = static_cast<uint8_t*>(TRY_OR(return -1, allocateZeroedForC(wcslen(text) + 1, MB_LEN_MAX, domain)));
    for (size_t i = 0, length = 0; char32_t c = text[i]; ++i) {
        int count = 0;
        if (c - 0xdc80 < 0x80 && handler == Escape)
            result[length++] = c;
        else if (isUTF8 ? (U_IS_SURROGATE(c) && handler != Pass) || c > maxCodePoint : c - 0xdc80 < 0x80 || (count = wctomb(byteCast<char>(result + length), c)) < 0)
            return freeForC(result, domain), failAt(i, "encoding error", errorPosition, reason);
        else if (length += count; isUTF8)
            U8_APPEND_UNSAFE(result, length, c);
    }
    return assign(output, result);
}
EXPORT(_Py_EncodeLocaleEx, encodeWide<RawDomain>)
API(Py_EncodeLocale)(const wchar_t* text, size_t* errorPosition, uint8_t* result) { return errorPosition && assign(errorPosition, -1), encodeWide<MemDomain>(text, &result, errorPosition, nullptr, false, Escape) ? nullptr : result; }
wchar_t* widen(const char* text) { return reinterpret_cast<wchar_t*>(Py_DecodeLocale_(byteCast<uint8_t>(text), nullptr, nullptr)); }
CString narrow(const wchar_t* text)
{
    uint8_t* bytes = nullptr;
    if (text && encodeWide<RawDomain>(text, &bytes, nullptr, nullptr, false, Escape)) {
        SetForScope hasAllCharacters(Py_UTF8Mode, 1);
        encodeWide<RawDomain>(text, &bytes, nullptr, nullptr, false, Pass);
    }
    CString result = byteCast<char>(bytes);
    return freeForC(bytes, RawDomain), result;
}

API(PyCodec_Register)(Optional function) { return function ? !!callIn(ID(_codecs), ID(register), function) : badArgument(); }
API(PyCodec_Unregister)(Optional function) { return !!callIn(ID(_codecs), ID(unregister), orNone(function)); }
API(PyCodec_RegisterError)(const char* name, JSValue handler) -> bool { return !!callIn(ID(_codecs), ID(register_error), TRY(strFromC(name)), handler); }
API(PyCodec_KnownEncoding)(const char* encoding) -> int { return (encoding && lookupCodec(encoding)) || (clearError(), false); }
static JSValue codecFor(const char* encoding) { return encoding ? lookupCodec(encoding) : badArgument(); }
template<auto function> static JSValue transcode(JSValue object, const char* encoding, const char* errors) { return encoding ? function(object, encoding, errors) : badArgument(); }
template<int index> static JSValue partOfCodec(const char* encoding) { return asTuple(TRY(codecFor(encoding)))->at(index); }
template<int index> static JSValue streamOf(const char* encoding, JSValue stream, const char* errors) { return errors ? call(partOfCodec<index>(encoding), stream, newStr(errors)) : call(partOfCodec<index>(encoding), stream); }
template<Literal name> static JSValue incremental(const char* encoding, const char* errors) { return errors ? callMethod(codecFor(encoding), internedLiteral<name>(), newStr(errors)) : callMethod(codecFor(encoding), internedLiteral<name>()); }
template<Literal name> static JSValue handleError(JSValue error) { return callIn(ID(codecs), internedLiteral<name>(), error); }
EXPORT(PyCodec_Encode, transcode<codecEncode>) EXPORT(PyCodec_Decode, transcode<codecDecode>) EXPORT(PyCodec_Encoder, partOfCodec<0>) EXPORT(PyCodec_Decoder, partOfCodec<1>) EXPORT(PyCodec_StreamReader, streamOf<2>)
EXPORT(PyCodec_StreamWriter, streamOf<3>) EXPORT(PyCodec_IncrementalEncoder, incremental<"incrementalencoder">) EXPORT(PyCodec_IncrementalDecoder, incremental<"incrementaldecoder">) EXPORT(PyCodec_LookupError, lookupErrorHandler)
EXPORT(PyCodec_StrictErrors, handleError<"strict_errors">) EXPORT(PyCodec_IgnoreErrors, handleError<"ignore_errors">) EXPORT(PyCodec_ReplaceErrors, handleError<"replace_errors">)
EXPORT(PyCodec_XMLCharRefReplaceErrors, handleError<"xmlcharrefreplace_errors">) EXPORT(PyCodec_BackslashReplaceErrors, handleError<"backslashreplace_errors">) EXPORT(PyCodec_NameReplaceErrors, handleError<"namereplace_errors">)

// Errors

EXPORT(PyErr_Clear, clearError) EXPORT(PyErr_NoMemory, memoryError) EXPORT(PyErr_BadArgument, badArgument) EXPORT(PyErr_BadInternalCall, badInternalCall) EXPORT(PyErr_GetRaisedException, takeError) EXPORT(PyErr_CheckSignals, checkSignals)
EXPORT(Py_MakePendingCalls, checkSignals)
API(_PyErr_BadInternalCall)(const char* file, int line) { return systemError("%s:%d: bad argument to internal function", file, line); }
API(PyErr_Occurred)() -> Object { return hasError() ? typeOf(currentError()) : nullptr; }
API(PyErr_SetObject)(JSValue type, Optional value) { return clearError(), isExceptionClass(type) ? raiseObject(type, value) : systemError("_PyErr_SetObject: exception %R is not a BaseException subclass", type); }
API(PyErr_SetNone)(JSValue type) { return PyErr_SetObject_(type, { }); }
API(PyErr_SetString)(JSValue type, const char* message) -> Failure { return clearError(), PyErr_SetObject_(type, { TRY(strFromC(message)) }); }
PY_EXPORT New PyErr_FormatV(Object type, const char* format, va_list arguments) { return CallFromC(), clearError(), PyErr_SetObject_(*type, { TRY(formatFromC(format, arguments)) }); }
PY_EXPORT New PyErr_Format(Object type, const char* format, ...) { return CallFromC(), WITH_ARGUMENTS(format, PyErr_FormatV(type, format, arguments)); }
API(PyErr_SetRaisedException)(Stolen error) { return clearError(), restoreError(error); }
API(PyErr_GivenExceptionMatches)(Optional error, Optional type) -> int { return error && type && exceptionMatches(error, type); }
API(PyErr_ExceptionMatches)(Optional type) -> int { return type && errorMatches(type); }
static void spread(JSValue error, New* type, New* value, New* traceback, JSValue otherwise)
{
    *type = error ? typeOf(error) : otherwise;
    *value = error ?: otherwise;
    *traceback = error && as<PyException>(error)->wholeTraceback() ? as<PyException>(error)->traceback.get() : otherwise;
}
API(PyErr_Fetch)(New* type, New* value, New* traceback) { spread(takeError(), type, value, traceback, { }); }
API(PyErr_Restore)(Stolen type, Stolen value, Stolen traceback) -> Failure { return clearError(), restoreError(TRY(type), value, traceback); }
API(PyErr_NormalizeException)(New* type, New* value, New* traceback)
{
    JSValue kind = TRY_VOID(type->take()), error = orNone(value->take()), trace = traceback->take();
    normalizeError(kind, error, trace);
    *type = kind, *value = error, *traceback = trace;
}
API(PyErr_GetHandledException)() { return unlessNone(handledException()); }
API(PyErr_SetHandledException)(Optional error) { rt().handledException = error; }
API(PyErr_GetExcInfo)(New* type, New* value, New* traceback) { spread(unlessNone(handledException()), type, value, traceback, None); }
API(PyErr_SetExcInfo)(Stolen, Stolen value, Stolen) { rt().handledException = value; }
API(PyNumber_AsSsize_t)(JSValue item, Optional error) -> Size
{
    Size result = toSize(item, !error ? nullptr : isExceptionClass(error) ? asType(error) : ty().OverflowError);
    return result || !error || isExceptionClass(error) || !errorMatches(ty().OverflowError) ? result : raiseObject(error);
}
API(PyErr_NewExceptionWithDoc)(const char* name, const char* doc, Optional base, Optional dict)
{
    return !strchr(name, '.') ? systemError("PyErr_NewException: name must be module.class") : dict && !isDict(dict) ? badInternalCall() : newExceptionType(name, base, doc, asOrNull<PyDict>(dict));
}
API(PyErr_NewException)(const char* name, Optional base, Optional dict) { return PyErr_NewExceptionWithDoc_(name, nullptr, base, dict); }
API(PyErr_SetFromErrnoWithFilenameObjects)(JSValue type, Optional first, Optional second) { return raiseFromErrno(type, first, second); }
API(PyErr_SetFromErrnoWithFilenameObject)(JSValue type, Optional filename) { return raiseFromErrno(type, filename); }
API(PyErr_SetFromErrnoWithFilename)(JSValue type, const char* filename) { return raiseFromErrno(type, filename ? fsDecode(filename) : nullptr); }
API(PyErr_SetFromErrno)(JSValue type) { return raiseFromErrno(type); }
API(PyErr_SetImportErrorSubclass)(JSValue type, Optional message, Optional name, Optional path) -> Failure
{
    if (!TRY(isSubclass(type, ty().ImportError)) || !message)
        return typeError(message ? "expected a subclass of ImportError" : "expected a message argument");
    return raiseObject(type, TRY(Py::apply(type, { std::array<JSValue, 3> { message, orNone(name), orNone(path) }.data(), 1, tupleOf(ID(name), ID(path)) })));
}
API(PyErr_SetImportError)(Optional message, Optional name, Optional path) { return PyErr_SetImportErrorSubclass_(ty().ImportError, message, name, path); }
API(PyErr_SetInterruptEx)(int signal) { return signal > 0 && signal < NSIG && (tripSignal(signal), true); }
API(PyErr_SetInterrupt)() { tripSignal(SIGINT); }
API(PyErr_PrintEx)(int setsVariables)
{
    if (auto code = hasError() ? takeSystemExit() : std::nullopt)
        exitProcess(*code);
    hasError() ? printError(setsVariables) : void();
}
API(PyErr_Print)() { PyErr_PrintEx_(true); }
API(PyErr_DisplayException)(JSValue error) { displayException(error); }
API(PyErr_Display)(Optional, JSValue error, Optional traceback)
{
    if (isException(error) && !as<PyException>(error)->traceback && traceback && isExactly(traceback, ty().traceback))
        as<PyException>(error)->traceback = as<PyTraceback>(traceback);
    displayException(error);
}
API(PyErr_WriteUnraisable)(Optional object) { writeUnraisable(nullptr, object); }
API(PyErr_ProgramText)(const char* filename, int line) { return filename ? programText(fsDecode(filename), line, nullptr) : nullptr; }
API(PyErr_RangedSyntaxLocationObject)(Optional filename, int line, int column, int endLine, int endColumn)
{
    ErrorSaver saver;
    auto set = [&](JSString* name, JSValue value) { value && setAttr(saver.error, name, value) ? void() : clearError(); };
    set(ID(lineno), pyInt(line)), set(ID(offset), column >= 0 ? pyInt(column) : None), set(ID(end_lineno), endLine >= 0 ? pyInt(endLine) : None), set(ID(end_offset), endColumn >= 0 ? pyInt(endColumn) : None);
    set(ID(filename), filename), set(ID(text), filename ? programText(filename, line, nullptr) : nullptr);
    set(ID(msg), hasAttr(saver.error, ID(msg)) == false ? str(saver.error) : nullptr), set(ID(print_file_and_line), hasAttr(saver.error, ID(print_file_and_line)) == false ? None : JSValue());
}
API(PyErr_SyntaxLocationObject)(Optional filename, int line, int column) { PyErr_RangedSyntaxLocationObject_(filename, line, column, line, -1); }
API(PyErr_SyntaxLocationEx)(const char* filename, int line, int column) { PyErr_SyntaxLocationObject_({ filename ? fsDecode(filename) : nullptr }, line, column); }
API(PyErr_SyntaxLocation)(const char* filename, int line) { PyErr_SyntaxLocationEx_(filename, line, -1); }
static int warnOf(JSValue category, JSString* message, ssize level, JSValue source = { }) { return convertToC(message && warn(category ?: ty().RuntimeWarning, message, level, source)); }
API(PyErr_WarnEx)(Optional category, const char* message, ssize level) { return warnOf(category, strFromC(message), level); }
PY_EXPORT int PyErr_WarnFormat(Object category, ssize level, const char* format, ...) { return CallFromC(), warnOf(*category, WITH_ARGUMENTS(format, formatFromC(format, arguments)), level); }
PY_EXPORT int PyErr_ResourceWarning(Object source, ssize level, const char* format, ...) { return CallFromC(), warnOf(ty().ResourceWarning, WITH_ARGUMENTS(format, formatFromC(format, arguments)), level, *source); }
API(PyErr_WarnExplicit)(PyType* category, const char* message, const char* filename, int line, const char* module, Optional registry) -> bool
{
    return warnExplicit(category ?: ty().RuntimeWarning, TRY(strFromC(message)), fsDecode(filename), line, module ? TRY(strFromC(module)) : nullptr, registry);
}
API(PyExceptionClass_Name)(PyType* type) { return type->name(); }
API(PyException_GetArgs)(PyException* error) { return error->args.get(); }
API(PyException_SetArgs)(PyException* error, PyTuple* args) { error->args = args, error->didChange(); }
API(PyException_GetCause)(PyException* error) { return error->cause.get(); }
API(PyException_SetCause)(PyException* error, Stolen cause) { error->setCause(asOrNull<PyException>(cause)); }
API(PyException_GetContext)(PyException* error) { return error->context.get(); }
API(PyException_SetContext)(PyException* error, Stolen context) { error->context = asOrNull<PyException>(context); }
API(PyException_GetTraceback)(PyException* error) { return error->wholeTraceback(); }
API(PyException_SetTraceback)(PyException* error, Optional traceback) { return ty().getset_descriptor->tp_descr_set(ty().BaseException->lookup(ID(__traceback__)), error, traceback); }
API(PyTraceBack_Here)(PyFrame* frame)
{
    ErrorSaver saver;
    addTraceback(saver.error, frame, frame->lasti());
}
API(PyTraceBack_Print)(Optional traceback, JSValue file) { return !traceback || (isExactly(traceback, ty().traceback) ? printTraceback(traceback, file) : badInternalCall()); }
API(PyUnicodeDecodeError_Create)(const char* encoding, const char* data, ssize size, ssize start, ssize end, const char* reason)
{
    return call(ty().UnicodeDecodeError, newStr(encoding), newBytes(bytesAt(data, size)), pyInt(start), pyInt(end), newStr(reason));
}
template<Literal kind> struct UnicodeErrors {
    static constexpr bool ofBytes = kind.characters[0] == 'D';
    static bool check(JSValue error) { return isInstanceOf(error, ty().UnicodeError) || typeError("expecting a Unicode%sError object, got %T", kind.characters, error); }
    static JSValue get(JSValue value, const char* name, bool mustBeBytes = false)
    {
        return !value ? typeError("UnicodeError '%s' attribute is not set", name) : (mustBeBytes ? isBytes : isStr)(value) ? value : typeError("UnicodeError '%s' attribute must be a %s", name, mustBeBytes ? "bytes" : "string");
    }
    static JSValue GetEncoding(PyUnicodeError* error) { return check(error) ? get(error->encoding, "encoding") : JSValue(); }
    static JSValue GetObject(PyUnicodeError* error) { return check(error) ? get(error->object, "object", ofBytes) : JSValue(); }
    static JSValue GetReason(PyUnicodeError* error) { return check(error) ? get(error->reason, "reason") : JSValue(); }
    static bool GetStart(PyUnicodeError* error, ssize* start, ssize end) { return check(error) && error->range(ofBytes, *start, end); }
    static bool GetEnd(PyUnicodeError* error, ssize* end, ssize start) { return check(error) && error->range(ofBytes, start, *end); }
    static bool SetStart(PyUnicodeError* error, ssize start) { return check(error) && !assign(&error->start, start); }
    static bool SetEnd(PyUnicodeError* error, ssize end) { return check(error) && !assign(&error->end, end); }
    static bool SetReason(PyUnicodeError* error, const char* reason) { return check(error) && (error->reason = TRY(strFromC(reason))); }
};
#define ACCESSOR(name) EXPORT(PyUnicodeEncodeError_##name, UnicodeErrors<"Encode">::name) EXPORT(PyUnicodeDecodeError_##name, UnicodeErrors<"Decode">::name) EXPORT(PyUnicodeTranslateError_##name, UnicodeErrors<"Translate">::name)
ACCESSOR(GetEncoding) ACCESSOR(GetObject) ACCESSOR(GetReason) ACCESSOR(GetStart) ACCESSOR(GetEnd) ACCESSOR(SetStart) ACCESSOR(SetEnd) ACCESSOR(SetReason)

// Running code

API(Py_CompileStringObject)(const char* source, JSValue filename, int start, CompilerFlags* flags, int optimize) -> JSValue
{
    JSValue result = TRY(compileSource(source, filename, TRY(modeOfStartSymbol(start)), flags ? flags->bits : 0, optimize, { }, flags && (flags->bits & PyCF_ONLY_AST) ? flags->featureVersion : -1));
    if (flags && isCode(result))
        flags->bits |= as<PyCode>(result)->flags & PyCF_MASK;
    return result;
}
API(Py_CompileStringExFlags)(const char* source, const char* filename, int start, CompilerFlags* flags, int optimize) { return Py_CompileStringObject_(source, fsDecode(filename), start, flags, optimize); }
API(Py_CompileStringFlags)(const char* source, const char* filename, int start, CompilerFlags* flags) { return Py_CompileStringExFlags_(source, filename, start, flags, -1); }
API(Py_CompileString)(const char* source, const char* filename, int start) { return Py_CompileStringExFlags_(source, filename, start, nullptr, -1); }
API(PyEval_EvalCode)(PyCode* code, PyDict* globals, Optional locals) -> JSValue
{
    // How Cython makes the frames of tracebacks. It would discard what a signal handler raises.
    if (code->names->size() == 1 && code->names->at(0) == ID(_getframe) && code->code->size() == 18 && code->instructionAt(4).op == Op::CALL && isBuiltin(orNone(globals->get(ID(_getframe)))))
        return code->lineTable = as<PyBytes>(LAZY(newBytes(bytesAt("\xef\0\xe8", 4)))), newDetachedFrame(TRY(PyFunction::create(code, globals)), locals);
    return evalCode(code, globals, locals ? JSValue(locals) : globals);
}
PY_EXPORT New PyEval_EvalCodeEx(Object code, Object globals, Object locals, Object* args, int count, Object* keywords, int keywordCount, Object* defaults, int defaultCount, Object keywordDefaults, Object closure)
{
    CallFromC scope;
    TRY((*globals && isDict(*globals) && (!*keywordDefaults || isDict(*keywordDefaults))) || badInternalCall());
    if (!(as<PyCode>(*code)->flags & CO_OPTIMIZED))
        return evalCode(as<PyCode>(*code), asDict(*globals), *locals ?: *globals, asOrNull<PyTuple>(*closure));
    PyDict* named = newDict();
    for (int i = 0; i < keywordCount; ++i)
        TRY(named->set(*keywords[2 * i], *keywords[2 * i + 1]));
    auto tupleAt = [](Object* items, size_t count) { return newTuple(Values { Translated<JSValue>(std::span(items, count)).items, count }); };
    return Py::apply(call(ty().function, *code, *globals, None, tupleAt(defaults, defaultCount), orNone(*closure), orNone(*keywordDefaults)), tupleAt(args, count)->span(), named);
}
EXPORT(PyEval_GetFrameBuiltins, currentBuiltins) EXPORT(PyEval_GetFrameGlobals, shownGlobals)
API(PyEval_GetFrameLocals)() { return currentLocals(); }
API(PyEval_GetBuiltins)() -> Object { return currentBuiltins(); }
API(PyEval_GetGlobals)() -> Object { return shownGlobals(); }
PY_STATIC(lastLocals, &endings[EndOfModules])
API(PyEval_GetLocals)() -> Object { return (lastLocals() = PyEval_GetFrameLocals_()).get(); }
PY_STATIC(lastFrameOfJS)
API(PyEval_GetFrame)() -> Object
{
    PyFrame* frame = TRY(shownFrame());
    return frame->key ? frame : (lastFrameOfJS() = frame).get();
}
API(PyEval_GetFuncName)(JSValue function) -> const char*
{
    return isMethod(function) ? PyEval_GetFuncName_(as<PyMethod>(function)->function) : isFunction(function) ? utf8ForC(as<PyFunction>(function)->name) : isBuiltin(function) ? as<PyBuiltin>(function)->def->name : typeOf(function)->name();
}
API(PyEval_GetFuncDesc)(JSValue function) { return isMethod(function) || isFunction(function) || isBuiltin(function) ? "()" : " object"; }
API(PyFrame_GetCode)(PyFrame* frame) { return frame->code.get(); }
API(PyFrame_GetLineNumber)(PyFrame* frame) { return frame->line(); }
API(Py_GetRecursionLimit)() { return rt().recursionLimit; }
API(Py_SetRecursionLimit)(int limit) { rt().recursionLimit = limit, vm().recountPythonFrames(); }
API(PyMarshal_ReadObjectFromString)(const char* data, ssize size) { return unmarshal(bytesAt(data, size)); }
API(PyMarshal_WriteObjectToString)(JSValue value, int version) { return callIn(ID(marshal), ID(dumps), value, pyInt(version)); }

API(PyImport_Import)(JSValue name) { return importModule(name); }
API(PyImport_ImportModule)(const char* name) -> JSValue { return PyImport_Import_(TRY(strFromC(name))); }
API(PyImport_ImportModuleLevelObject)(Optional name, Optional globals, Optional locals, Optional fromList, int level) { return SetRootForScope(rt().statedImporter, None), name ? importModuleLevel(name, globals, locals, fromList, level) : valueError("Empty module name"); }
API(PyImport_ImportModuleLevel)(const char* name, Optional globals, Optional locals, Optional fromList, int level) -> JSValue { return SetRootForScope(rt().statedImporter, None), importModuleLevel(TRY(strFromC(name)), globals, locals, fromList, level); }
API(PyImport_AddModuleRef)(const char* name) -> JSValue { return addModule(TRY(strFromC(name))); }
API(PyImport_AddModule)(const char* name) -> Object { return PyImport_AddModuleRef_(name); }
API(PyImport_AddModuleObject)(JSValue name) -> Object { return addModule(name); }
API(PyImport_GetModule)(JSValue name) { return loadedModule(name).value_or(JSValue()); }
API(PyImport_GetModuleDict)() -> Object { return rt().modules.get(); }
API(PyImport_GetMagicNumber)() { return pycMagicNumberToken; }
API(PyImport_GetMagicTag)() -> const char* { return utf8ForC(LAZY(format("%s-315", rt().config.implementationName))); }
API(PyImport_ReloadModule)(JSValue module) { return callIn(ID(importlib), ID(reload), module); }
EXPORT(PyImport_GetImporter, pathImporter)
API(PyImport_ImportModuleNoBlock)(const char* name)
{
    return deprecationWarning("PyImport_ImportModuleNoBlock() is deprecated and scheduled for removal in Python 3.15. Use PyImport_ImportModule() instead.") ? PyImport_ImportModule_(name) : JSValue();
}
API(PyImport_ImportFrozenModuleObject)(Optional name) -> Truth { return name && isStr(name) && !isNone(TRY(callIn(ID(_imp), ID(init_frozen), name))); }
API(PyImport_ImportFrozenModule)(const char* name) -> Truth { return PyImport_ImportFrozenModuleObject_({ TRY(strFromC(name)) }); }
API(PyImport_ExecCodeModuleObject)(JSValue name, PyCode* code, Optional path, Optional cachedPath) -> JSValue
{
    PyDict* globals = as<PyModule>(TRY(addModule(name)))->dict;
    TRY(globals->setDefault(ID(__builtins__), currentBuiltins()) && callIn(ID(_frozen_importlib_external), ID(_fix_up_module), globals, name, path ? JSValue(path) : code->filename, orNone(cachedPath)));
    if (SUCCEEDS(evalCode(code, globals, globals)))
        return TRY(loadedModule(name)) ?: raise(ty().ImportError, "Loaded module %R not found in sys.modules", name);
    ErrorSaver saver;
    return delItem(rt().modules, name), clearError(), JSValue();
}
API(PyImport_ExecCodeModuleWithPathnames)(const char* name, PyCode* code, const char* path, const char* cachedPath) -> JSValue
{
    JSValue cached = cachedPath ? fsDecode(cachedPath) : nullptr, source = path ? fsDecode(path) : cached ? callIn(ID(_frozen_importlib_external), ID(_get_sourcefile), cached) : JSValue();
    return clearError(), PyImport_ExecCodeModuleObject_(TRY(strFromC(name)), code, { source }, { cached });
}
API(PyImport_ExecCodeModuleEx)(const char* name, PyCode* code, const char* path) { return PyImport_ExecCodeModuleWithPathnames_(name, code, path, nullptr); }
API(PyImport_ExecCodeModule)(const char* name, PyCode* code) { return PyImport_ExecCodeModuleEx_(name, code, nullptr); }

// The system

API(PySys_GetOptionalAttr)(JSValue name, New* result) { return store(result, !name ? std::nullopt : isStr(name) ? rt().sys->find(name) : typeError("attribute name must be string, not '%T'", name)); }
API(PySys_GetOptionalAttrString)(const char* name, New* result) { return PySys_GetOptionalAttr_(strFromC(name), result); }
API(PySys_GetAttr)(JSValue name) { return isStr(name) ? sysAttr(asStr(name)) : typeError("attribute name must be string, not '%T'", name); }
API(PySys_GetAttrString)(const char* name) -> JSValue { return sysAttr(TRY(strFromC(name))); }
API(PySys_GetObject)(const char* name) -> Object
{
    ErrorSaver saver;
    return rt().sys->get(TRY_OR(return (reportUnraisable("Exception ignored in PySys_GetObject()"), Object()), strFromC(name)));
}
API(PySys_SetObject)(const char* name, Optional value) -> bool { return value ? rt().sys->set(TRY(nameFromC(name)), value) : !!rt().sys->pop(TRY(strFromC(name))); }
API(PySys_GetXOptions)() -> Object { return isDict(orNone(rt().sys->get(ID(_xoptions)))) || rt().sys->set(ID(_xoptions), newDict()), rt().sys->get(ID(_xoptions)); }
API(PySys_SetArgvEx)(int count, wchar_t** arguments, int updatesPath)
{
    PyList* list = count > 0 && arguments ? newList() : listOf(emptyStr());
    std::for_each_n(arguments, count * !list->size(), [&](wchar_t* argument) { list->append(TRY_OR(fatalError("PySys_SetArgvEx: no mem for sys.argv"), strFromWide(argument, -1))); });
    rt().sys->set(ID(argv), list);
    if (CString first = updatesPath && rt().sys->get(ID(path)) ? firstEntryOfPath(count > 0 && arguments ? narrow(*arguments) : "") : nullptr)
        TRY_OR(fatalError("PySys_SetArgvEx: can't prepend path0 to sys.path"), !!callUnbound(ty().list, ID(insert), rt().sys->get(ID(path)), pyInt(0), fsDecode(first.view())));
}
API(PySys_SetArgv)(int count, wchar_t** arguments) { PySys_SetArgvEx_(count, arguments, !rt().config.isolated); }
API(PySys_AuditTuple)(const char* event, Optional args) { return args && !isTuple(args) ? typeError("args must be tuple, got %s", args) : !isAudited() || auditSlow(event, args ? asTuple(args)->span() : Values()); }
PY_EXPORT int PySys_Audit(const char* event, const char* format, ...) { return CallFromC(), convertToC(!isAudited() || auditSlow(event, TRY_OR(return -1, WITH_ARGUMENTS(format, buildArguments(format, arguments)))->span())); }
static int print(FILE* fallback, const char* format, va_list arguments, bool isPrintf)
{
    ErrorSaver saver;
    char buffer[1001 + 13];
    if (isPrintf && static_cast<unsigned>(vsnprintf(buffer, 1001, format, arguments)) > 1000)
        strcat(buffer, "... truncated");
    JSString* text = isPrintf ? newStr(buffer) : formatFromC(format, arguments);
    if (JSValue file = rt().sys->get(fallback == stdout ? STR("stdout") : STR("stderr")); text && !(file && writeToFile(file, text)))
        clearError(), fputs(utf8(text).value_or("").data(), fallback);
    return clearError(), 0;
}
PY_EXPORT int PySys_WriteStdout(const char* format, ...) { return CallFromC(), WITH_ARGUMENTS(format, print(stdout, format, arguments, true)); }
PY_EXPORT int PySys_WriteStderr(const char* format, ...) { return CallFromC(), WITH_ARGUMENTS(format, print(stderr, format, arguments, true)); }
PY_EXPORT int PySys_FormatStdout(const char* format, ...) { return CallFromC(), WITH_ARGUMENTS(format, print(stdout, format, arguments, false)); }
PY_EXPORT int PySys_FormatStderr(const char* format, ...) { return CallFromC(), WITH_ARGUMENTS(format, print(stderr, format, arguments, false)); }
template<Literal name> static JSValue initialSys() { return rt().initialSys->get(internedLiteral<name>()); }
EXPORT(PyFloat_GetInfo, initialSys<"float_info">) EXPORT(PyLong_GetInfo, initialSys<"int_info">) EXPORT(PyThread_GetInfo, initialSys<"thread_info">) EXPORT(Py_GetVersion, versionString)
API(Py_GetPlatform)() { return utf8ForC(initialSys<"platform">()); }
API(Py_GetCopyright)() { return utf8ForC(initialSys<"copyright">()); }
API(Py_GetCompiler)() { return strchr(versionString(), '['); }
API(Py_GetBuildInfo)() { return utf8ForC(LAZY(newStr(std::string_view(strchr(versionString(), '(') + 1, strchr(versionString(), ')'))))); }
API(Py_PACK_FULL_VERSION)(uint8_t major, uint8_t minor, uint8_t micro, unsigned level, unsigned serial) { return major << 24 | minor << 16 | micro << 8 | (level & 15) << 4 | (serial & 15); }
API(Py_PACK_VERSION)(uint8_t major, uint8_t minor) { return Py_PACK_FULL_VERSION_(major, minor, 0, 0, 0); }
API(PyGC_IsEnabled)() -> int { return callIn(ID(gc), ID(isenabled)).isTrue(); }
template<Literal name> static int switchCollector(int wasEnabled) { return wasEnabled = PyGC_IsEnabled_(), callIn(ID(gc), internedLiteral<name>()), wasEnabled; }
EXPORT(PyGC_Enable, switchCollector<"enable">) EXPORT(PyGC_Disable, switchCollector<"disable">)
API(PyGC_Collect)()
{
    ErrorSaver saver;
    return PyGC_IsEnabled_() ? collectGarbage() : 0;
}
API(PyObject_GC_IsTracked)(JSValue object) -> int { return callIn(ID(gc), ID(is_tracked), object).isTrue(); }
API(PyObject_GC_IsFinalized)(JSValue object) -> int { return callIn(ID(gc), ID(is_finalized), object).isTrue(); }

PY_EXPORT New PyFile_FromFd(int file, const char*, const char* mode, int buffering, const char* encoding, const char* errors, const char* newline, int closes)
{
    CallFromC scope;
    return callIn(ID(_io), ID(open), pyInt(file), newStrOrNone(mode), pyInt(buffering), newStrOrNone(encoding), newStrOrNone(errors), newStrOrNone(newline), pyBool(closes));
}
API(PyFile_GetLine)(JSValue file, int limit) -> JSValue
{
    JSValue line = TRY(limit > 0 ? callAttr(file, ID(readline), pyInt(limit)) : callMethod(file, ID(readline)));
    if (!isBytes(line) && !isStr(line))
        return typeError("%T.readline() must return a str, not %T", file, line);
    return limit >= 0 ? line : TRY(length(line)) ? callMethod(line, ID(removesuffix), isStr(line) ? JSValue(STR("\n")) : newBytes("\n")) : raise(ty().EOFError, "EOF when reading a line");
}
API(PyFile_WriteObject)(Optional value, Optional file, int flags) -> bool { return file ? writeObject(file, value ? JSValue(value) : STR("<NULL>"), !value || (flags & 1) ? strObject : reprObject) : typeError("writeobject with NULL file"); }
API(PyFile_WriteString)(const char* text, Optional file) -> bool { return !hasError() && (file ? writeToFile(file, TRY(strFromC(text))) : systemError("null file for PyFile_WriteString")); }

EXPORT(PyOS_BeforeFork, willFork) EXPORT(PyOS_mystricmp, strcasecmp) EXPORT(PyOS_mystrnicmp, strncasecmp)
API(PyOS_AfterFork_Parent)() { didFork(false); }
API(PyOS_AfterFork_Child)() { didFork(true); }
EXPORT(PyOS_AfterFork, PyOS_AfterFork_Child_)
API(PyOS_InterruptOccurred)() -> int { return takeInterrupt(); }
API(PyOS_getsig)(int signal)
{
    struct sigaction action;
    return sigaction(signal, nullptr, &action) ? SIG_ERR : action.sa_handler;
}
API(PyOS_setsig)(int signal, void (*handler)(int))
{
    struct sigaction action { };
    action.sa_handler = handler;
    action.sa_flags = SA_ONSTACK;
    auto old = PyOS_getsig_(signal);
    return sigaction(signal, &action, nullptr) ? SIG_ERR : old;
}
PY_EXPORT int PyOS_vsnprintf(char* buffer, size_t size, const char* format, va_list arguments) { return vsnprintf(buffer, size, format, arguments); }
PY_EXPORT int PyOS_snprintf(char* buffer, size_t size, const char* format, ...) { return WITH_ARGUMENTS(format, vsnprintf(buffer, size, format, arguments)); }
API(PyOS_strtoul)(const char* text, const char** end, int base)
{
    text += strspn(text, " \t\n\v\f\r");
    char prefix = *text == '0' ? toASCIILower(text[1]) : 0;
    if (int implied = prefix == 'x' ? 16 : prefix == 'o' ? 8 : prefix == 'b' ? 2 : 0; implied && (base ?: implied) == implied && isASCIIHexDigit(text[2]) && toASCIIHexValue(text[2]) < implied)
        text += 2, base = implied;
    unsigned long result = 0;
    auto [stop, error] = base == 1 || !isValidIndex(base, 37) ? std::from_chars_result { text } : std::from_chars(text, text + (!base && *text == '0' ? strspn(text, "0") : strlen(text)), result, base ?: 10);
    return end && assign(end, stop), error == std::errc::result_out_of_range ? errno = ERANGE, ULONG_MAX : result;
}
API(PyOS_strtol)(const char* text, const char** end, int base) -> long
{
    text += strspn(text, " \t\n\v\f\r");
    unsigned long magnitude = PyOS_strtoul_(text + (*text == '+' || *text == '-'), end, base);
    return magnitude > static_cast<unsigned long>(LONG_MAX) + (*text == '-') ? errno = ERANGE, LONG_MAX : *text == '-' ? -magnitude : magnitude;
}

#include "PyCAPIObjects.inc"

} // namespace JSC::Py
