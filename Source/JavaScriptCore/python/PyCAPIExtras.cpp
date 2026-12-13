#include "config.h"
#include "PyCAPI.h"

#include <cwchar>
#include <wtf/ParkingLot.h>

// What is outside the stable ABI, but needs no knowledge of the layout of objects.

namespace JSC::Py {

extern TypeSpec Context_spec, ContextVar_spec, Token_spec, OrderedDict_spec, pickleBuffer_spec, sentinel_spec;
template<Literal name, typename T = JSValue> static JSValue attribute(T object) { return getAttr(object, internedLiteral<name>()); }
template<Literal name, typename T> static JSValue attributeUnlessNone(T object) { return unlessNone(attribute<name>(object)); }
static Truth storeIfWanted(New* result, Maybe value) { return result ? store(result, value) : value.transform([](JSValue value) { return !!value; }); }

// Objects

struct CIdentifier {
    const char* string;
};
API(_PyUnicode_FromId)(CIdentifier* name) -> Object 
{
    JSString* result = TRY(nameFromC(name->string));
    return ext().immortals.add(result).isNewEntry && incRef(toC(result)), JSValue(result);
}
API(_PyObject_GetAttrId)(JSValue object, CIdentifier* name) -> JSValue { return getAttr(object, TRY(nameFromC(name->string))); }
PY_EXPORT New _PyObject_CallMethodId(Object object, CIdentifier* name, const char* format, ...) { return CallFromC(), applyMethod(*object, TRY(nameFromC(name->string)), TRY(WITH_ARGUMENTS(format, buildArguments(format, arguments)))->span()); }
API(PyObject_CallOneArg)(JSValue callable, JSValue argument) { return call(callable, argument); }
API(PyObject_VectorcallDict)(JSValue callable, Object* args, size_t count, Optional keywords) { return count &= ssizeMax, Py::apply(callable, { Translated<JSValue>(std::span(args, count)).items, count }, asOrNull<PyDict>(keywords)); }
API(_PyStack_AsDict)(Object* values, PyTuple* names) { return Args { Translated<JSValue>(std::span(values, names->size())).items, 0, names }.keywordsAsDict(); }
EXPORT(PyObject_LengthHint, lengthHint) EXPORT(PyObject_GenericHash, +[](Optional object) { return object ? identityHash(object) : 0; }) EXPORT(_PyObject_FunctionStr, functionStr) EXPORT(PyUnstable_IsImmortal, test<isImmortal>)
API(PyObject_Dump)(Object object)
{
    PyThread* former = ensureAttachedTo(currentRuntime ?: mainRuntime);
    dumpObject(*object), releaseAttachment(former);
}
API(PyObject_Print)(Object object, FILE* file, int flags) -> bool
{
    TRY(checkSignals() && checkStack(" printing an object"));
    clearerr(file);
    PyBytes* text = TRY(encodeUTF8(TRY(!*object ? STR("<nil>") : referenceCountForC(object) <= 0 ? format("<refcnt 0 at %p>", *object) : flags & 1 ? str(*object) : repr(*object))));
    return (fwrite(text->data(), 1, text->size(), file) == text->span().size() && !ferror(file)) || (clearerr(file), osError());
}
API(_PyObject_AssertFailed)(Optional object, const char* expression, const char* message, const char* file, int line, const char* function)
{
    fprintf(stderr, "%s:%d: %s%s", file, line, function ?: "", function ? ": " : ""), fprintf(stderr, expression ? "Assertion \"%s\" failed" : "Assertion failed", expression), fprintf(stderr, message ? ": %s\n" : "\n", message);
    dumpOrigin(JSValue::encode(object)), dumpObject(object), fputc('\n', stderr);
    fatalError("_PyObject_AssertFailed: _PyObject_AssertFailed");
}
API(_PyObject_GenericGetAttrWithDict)(JSValue object, JSValue name, Optional dict, int suppress) { return genericGetAttrWithDict(object, name, asOrNull<PyDict>(dict), suppress); }
API(_PyObject_GenericSetAttrWithDict)(JSValue object, JSValue name, Optional value, Optional dict) { return genericSetAttrWithDict(object, name, value, asOrNull<PyDict>(dict)); }
API(PyObject_CallFinalizer)(JSObject* object) { hasFinalizer(object) ? (typeOf(object)->has(HaveGC) ? markAsFinalized(object) : void()), callFinalizer(object) : void(); }
API(PyObject_ClearManagedDict)(JSObject* object) { typeOf(object)->has(ManagedDict) && object->structure()->maxOffset() != invalidOffset ? setInstanceDict(object, nullptr) : void(); }
API(PyObject_VisitManagedDict)() { } // The collector knows of it.
API(PyObject_IS_GC)(JSValue object) -> int { return typeOf(object)->has(HaveGC) && (!isProperType(object) || asType(object)->has(HeapType)); }
API(PyUnstable_GC_VisitObjects)(void* visit, void* argument) { std::ignore = std::ranges::all_of(allTrackedObjects()->span(), [&](JSValue object) { return static_cast<int>(callC(visit, toC(object), argument)); }); }
API(PyUnstable_Object_ClearWeakRefsNoCallbacks)(JSObject* object) { clearWeakRefs(object, false); }
API(PyUnstable_Object_EnableDeferredRefcount)() { }
API(PyUnstable_EnableTryIncRef)() { }
API(PyUnstable_TryIncRef)(Object object) -> int { return !(isCounted(object.bits) && (isDead((*object).asCell()) || (*object == ext().beingDeallocated && !referenceCountForC(object)))) && incRef(object.bits); }
API(PyUnstable_Object_IsUniquelyReferenced)(Object object) -> int { return referenceCountForC(object, true) == 1; }
API(PyUnstable_Object_IsUniqueReferencedTemporary)(Object object) -> int { return isCounting(*object) && isOperandOfCurrentInstruction(*object) && referenceCountForC(object) == 1 && !countFromC((*object).asCell()); }
API(PyUnstable_SetImmortal)(Object object) -> int { return !isStr(*object) && referenceCountForC(object, true) == 1 && incRef(object.bits) && ext().immortals.add((*object).asCell()).isNewEntry; }
API(PyWeakref_IsDead)(Optional ref) -> Truth { return !ref ? badInternalCall() : isWeakRef(ref) ? Truth(!weakRefTarget(ref)) : typeError("expected a weakref, got %T", ref); }
API(_PyWeakref_ClearRef)(JSValue ref) { clearWeakRef(ref); }
API(_PyType_Name)(PyType* type) { return type->shortName(); }
API(_PyType_Lookup)(PyType* type, JSValue name) -> Object { return type->lookup(name); }
API(_PyType_LookupRef)(PyType* type, JSValue name) { return type->lookup(name); }
API(PyType_GetDict)(PyType* type) { return type->dict(); }
API(PyType_SUPPORTS_WEAKREFS)(PyType* type) -> int { return !!type->weakListOffset; }
API(PyUnstable_Type_AssignVersionTag)(PyType* type) -> int { return assignVersion(type); }
API(PyDescr_IsData)(JSValue descriptor) -> int { return !!typeOf(descriptor)->tp_descr_set; }
API(PySentinel_New)(const char* name, const char* module, const char* text) -> JSValue { return newSentinel(TRY(strFromC(name)), module ? TRY(strFromC(module)) : None, text ? TRY(strFromC(text)) : nullptr); }
API(Py_HashPointer)(void* pointer) -> ssize { return ~std::bit_cast<ssize>(pointer) ? std::rotr(std::bit_cast<size_t>(pointer), 4) : -2; }
API(Py_HashBuffer)(void* data, ssize size) { return hashBytes(bytesAt(data, size)); }
PY_EXPORT ssize _Py_HashDouble(Object identity, double value) { return hashDouble(*identity, value); }
API(PyHash_GetFuncDef)()
{
    static struct {
        ssize (*hash)(void*, ssize);
        const char* name;
        int hashBits, seedBits;
    } definition { Py_HashBuffer_, "siphash13", 64, 128 };
    return &definition;
}

// Numbers

static bool checkInt(JSValue value) { return isInt(value) || typeError("expected int, got %T", value); }
API(PyLong_FromUnicodeObject)(JSValue text, int base) { return !isStr(text) ? badInternalCall() : base == 1 || !isValidIndex(base, 37) ? valueError("int() arg 2 must be >= 2 and <= 36") : intFromStr(text, base); }
EXPORT(_PyLong_Sign, intSign) EXPORT(_PyLong_NumBits, bitLength) EXPORT(_PyLong_GCD, intGCD) EXPORT(_PyLong_Copy, exactInt) EXPORT(PyUnstable_Long_CompactValue, clampToInt64)
API(PyUnstable_Long_IsCompact)(JSValue value) -> int { return bitLength(value) <= 30; }
API(PyLong_IsPositive)(JSValue value) -> Truth { return TRY(checkInt(value)) && intSign(value) > 0; }
API(PyLong_IsNegative)(JSValue value) -> Truth { return TRY(checkInt(value)) && intSign(value) < 0; }
API(PyLong_IsZero)(JSValue value) -> Truth { return TRY(checkInt(value)) && !intSign(value); }
API(PyLong_GetSign)(JSValue value, int* sign) { return isInt(value) ? !assign(sign, intSign(value)) : typeError("expect int, got %T", value); }
API(_PyLong_FromByteArray)(uint8_t* data, size_t size, int isLittleEndian, int isSigned) { return intFromByteArray({ data, size }, isLittleEndian, isSigned); }
API(_PyLong_AsByteArray)(JSValue value, uint8_t* data, size_t size, int isLittleEndian, int isSigned, int raises) { return intToByteArray(value, { data, size }, isLittleEndian, isSigned) || (raises ? void() : clearError(), false); }
API(_PyLong_FromDigits)(int isNegative, ssize count, uint32_t* digits) -> JSValue
{
    JSValue result = jsNumber(0);
    while (count--)
        result = TRY(bitOr(TRY(intShiftLeft(result, 30)), pyInt(digits[count])));
    return isNegative ? negative(result) : result;
}
#define DEFINE(size) PY_EXPORT int PyFloat_Pack##size(double value, uint8_t* data, int isLittleEndian) { return packFloat(value, data, size, isLittleEndian) - 1; } \
    PY_EXPORT double PyFloat_Unpack##size(const uint8_t* data, int isLittleEndian) { return unpackFloat(data, size, isLittleEndian); }
DEFINE(2) DEFINE(4) DEFINE(8)
#undef DEFINE
PY_EXPORT Complex _Py_c_sum(Complex a, Complex b) { return a + b; }
PY_EXPORT Complex _Py_c_diff(Complex a, Complex b) { return a - b; }
PY_EXPORT Complex _Py_c_neg(Complex a) { return -a; }
PY_EXPORT Complex _Py_c_prod(Complex a, Complex b) { return complexProduct(a, b); }
PY_EXPORT Complex _Py_c_quot(Complex a, Complex b) { return complexQuotient(a, b); }
PY_EXPORT Complex _Py_c_pow(Complex a, Complex b) { return complexPower(a, b); }
PY_EXPORT double _Py_c_abs(Complex a) { return complexAbs(a); }
PY_EXPORT New PyComplex_FromCComplex(Complex value) { return CallFromC(), newComplex(value); }
PY_EXPORT Complex PyComplex_AsCComplex(Object value) { return CallFromC(), (*value ? toComplex(*value) : badArgument()).value_or(Complex { -1, 0 }); }
API(_PyEval_SliceIndex)(JSValue value, ssize* result) -> int { return toSliceIndex(value, *result); }
API(_PyEval_SliceIndexNotNone)(JSValue value, ssize* result) -> int { return hasIndex(value) ? toSliceIndex(value, *result) : typeError("slice indices must be integers or have an __index__ method"); }
API(_PySlice_FromIndices)(ssize start, ssize stop) { return newSlice(pyInt(start), pyInt(stop)); }
API(_PySlice_GetLongIndices)(JSValue slice, JSValue length, New* start, New* stop, New* step) -> bool
{
    PyTuple* indices = asTuple(TRY(callUnbound(ty().slice, ID(indices), slice, length)));
    return *start = indices->at(0), *stop = indices->at(1), *step = indices->at(2), true;
}
PY_EXPORT double PyTime_AsSecondsDouble(Nanoseconds time) { return timeToSeconds(time); }
API(PyTime_Monotonic)(Nanoseconds* result) { *result = monotonicTime(); }
API(PyTime_Time)(Nanoseconds* result) { *result = wallTime(); }
API(PyTime_TimeRaw)(Nanoseconds* result)
{
    timespec now;
    clock_gettime(CLOCK_REALTIME, &now), *result = now.tv_sec * 1'000'000'000 + now.tv_nsec;
}
EXPORT(PyTime_MonotonicRaw, PyTime_Monotonic_) EXPORT(PyTime_PerfCounter, PyTime_Monotonic_) EXPORT(PyTime_PerfCounterRaw, PyTime_Monotonic_)

// Containers

API(PyTuple_FromArray)(Object* items, ssize size) -> PyTuple* { return size < 0 ? badInternalCall() : size > PyTuple::maxSize ? memoryError() : newTuple({ Translated<JSValue>(std::span(items, size)).items, static_cast<size_t>(size) }); }
API(_PyTuple_Resize)(New* tuple, ssize size) -> bool
{
    bool isValid = **tuple && isExactTuple(**tuple) && size >= 0 && (!asTuple(**tuple)->size() || isOwnedByC(**tuple));
    if (isValid && size == asTuple(**tuple)->size())
        return true;
    JSValue old = tuple->take();
    PyTuple* result = TRY(isValid ? newTuple(size) : badInternalCall());
    copyValues(result->data(), asTuple(old)->span().first(std::min(size, asTuple(old)->size())));
    return retainAll(result->span()), *tuple = result, true;
}
API(PyList_Extend)(AnyList list, JSValue iterable) { return list.isPlain ? list->extend(iterable) : !!list.call(ID(extend), { iterable }); }
API(PyList_Clear)(AnyList list) { return list.isPlain ? list->resize(0) : !!list.call(ID(clear)); }
static PyDict* anyDict(JSValue dict) { return isAnyDict(dict) ? asDict(dict) : badInternalCall(); }
API(_PyDict_GetItem_KnownHash)(JSValue dict, JSValue key, ssize hash) -> Object { return TRY(TRY(anyDict(dict))->find(key, hash)); }
API(_PyDict_GetItemStringWithError)(JSValue dict, const char* key) -> Object { return TRY(TRY(anyDict(dict))->find(TRY(strFromC(key)))); }
API(PyDict_ContainsString)(JSValue dict, const char* key) -> Truth { return TRY(anyDict(dict))->contains(TRY(strFromC(key))); }
API(PyDict_SetDefault)(JSValue dict, JSValue key, JSValue value) -> Object { return TRY(mutableDict(dict, "assignment"))->setDefault(key, value); }
API(PyDict_Pop)(Optional dict, Optional key, New* result) { return storeIfWanted(result, !dict ? badInternalCall() : mutableDict(dict, "deletion") && (key || (!hasError() && !asDict(dict)->size()) || nullArgument()) ? (key ? asDict(dict)->pop(key) : JSValue()) : std::nullopt); }
API(PyDict_PopString)(Optional dict, const char* key, New* result) { return PyDict_Pop_(dict, { strFromC(key) }, result); }
API(_PyDict_Pop)(JSValue dict, JSValue key, Optional fallback) -> JSValue { return TRY(TRY(mutableDict(dict, "deletion"))->pop(key)) ?: fallback ? JSValue(fallback) : keyError(key); }
API(_PyDict_NewPresized)(ssize size)
{
    PyDict* result = newDict();
    return result->reserve(std::clamp<ssize>(size, 0, 1 << 16), false) ? result : nullptr;
}
API(PyFrozenDict_New)(Optional iterable) { return iterable ? call(ty().frozendict, iterable) : call(ty().frozendict); }
API(PyODict_New)() { return call(TYPE(OrderedDict)); }
API(PyODict_SetItem)(JSValue dict, JSValue key, JSValue value) { return TYPE(OrderedDict)->mp_ass_subscript(dict, key, value); }
API(PyODict_DelItem)(JSValue dict, JSValue key) { return TYPE(OrderedDict)->mp_ass_subscript(dict, key, { }); }
API(PyCell_New)(Optional value) { return newCell(value); }
API(_PyCell_InitValue)(PyCell* cell, Stolen value) { New(cell->value.get()), cell->value = value; }
API(PyCell_Get)(PyCell* cell) { return cell->value.get(); }
API(PyCell_Set)(PyCell* cell, Optional value) { return cell->value = value, true; }
static bool checkPickleBuffer(JSValue buffer) { return isExactly(buffer, TYPE(pickleBuffer)) || typeError("expected PickleBuffer, %.200s found", buffer); }
API(PyPickleBuffer_FromObject)(JSValue exporter) { return call(TYPE(pickleBuffer), exporter); }
API(PyPickleBuffer_GetBuffer)(JSValue buffer) { return checkPickleBuffer(buffer) ? viewOfPickleBuffer(buffer) : nullptr; }
API(PyPickleBuffer_Release)(JSValue buffer) { return checkPickleBuffer(buffer) && callMethod(buffer, ID(release)); }

// Bytes

API(PyBytes_Join)(Optional separator, JSValue iterable) { return !separator ? badInternalCall() : isBytes(separator) ? callUnbound(ty().bytes, ID(join), separator, iterable) : typeError("sep: expected bytes, got %T", separator); }
API(_PyBytes_ResizeKeepOnError)(New* bytes, ssize size) -> bool
{
    PyBytes* old = TRY(isBytes(**bytes) && size >= 0 ? asBytesObject(**bytes) : badInternalCall());
    if (size == old->size())
        return true;
    bool isMoved = countFromC(old) == 1;
    isMoved ? announceDeath(old) : void();
    PyBytes* result = TRY_OR(return (isMoved ? announceBirth(old) : void(), false), !size || mayAllocate(size) ? newBytesToFill(size) : nullptr);
    memcpy(result->data(), old->data(), std::min(size, old->size()));
    return bytes->take(), *bytes = result, true;
}
API(_PyBytes_Resize)(New* bytes, ssize size) { return _PyBytes_ResizeKeepOnError_(bytes, size) || !bytes->take(); }

struct BytesWriter {
    uint8_t* data() { return *large ? asBytesObject(*large)->data() : small; }
    bool resize(ssize newSize, bool leavesRoom = true)
    {
        if (newSize > (*large ? asBytesObject(*large)->size() : std::ssize(small))) {
            ssize capacity = newSize + (leavesRoom && !makesByteArray && newSize <= ssizeMax - newSize / 4 ? newSize / 4 : 0);
            PyBytes* larger = TRY(mayAllocate(capacity) ? newBytes(capacity) : nullptr);
            memcpy(larger->data(), data(), size), large.take(), large = larger;
        }
        return size = newSize, true;
    }
    uint8_t small[256];
    New large;
    ssize size;
    int makesByteArray;
};
API(PyBytesWriter_Discard)(BytesWriter* writer) { TRY_VOID(writer)->large.take(), freeForC(writer); }
template<bool makesByteArray> static BytesWriter* createBytesWriter(ssize size)
{
    auto* writer = new (TRY(size < 0 ? valueError("size must be >= 0") : allocateForC(sizeof(BytesWriter)) ?: memoryError())) BytesWriter { { }, { }, 0, makesByteArray };
    return writer->resize(size, false) ? writer : (PyBytesWriter_Discard_(writer), nullptr);
}
EXPORT(PyBytesWriter_Create, createBytesWriter<false>) EXPORT(_PyBytesWriter_CreateByteArray, createBytesWriter<true>)
API(PyBytesWriter_FinishWithSize)(BytesWriter* writer, ssize size) -> JSValue
{
    auto discard = makeScopeExit([&] { PyBytesWriter_Discard_(writer); });
    if (!isValidIndex(size, writer->size + 1))
        return valueError(size < 0 ? "size must be positive" : "size larger than allocated size");
    return writer->makesByteArray ? JSValue(newByteArray(bytesAt(writer->data(), size))) : *writer->large ? asBytesObject(*writer->large)->shrink(size) : newBytes(bytesAt(writer->small, size));
}
API(PyBytesWriter_Finish)(BytesWriter* writer) { return PyBytesWriter_FinishWithSize_(writer, writer->size); }
API(PyBytesWriter_FinishWithPointer)(BytesWriter* writer, uint8_t* end) { return PyBytesWriter_FinishWithSize_(writer, end - writer->data()); }
API(PyBytesWriter_GetData)(BytesWriter* writer) { return writer->data(); }
API(PyBytesWriter_GetSize)(BytesWriter* writer) { return writer->size; }
API(PyBytesWriter_Resize)(BytesWriter* writer, ssize size) { return size < 0 ? valueError("size must be >= 0") : writer->resize(size); }
API(PyBytesWriter_Grow)(BytesWriter* writer, ssize count) { return count > ssizeMax - writer->size ? memoryError() : writer->size + count < 0 ? valueError("invalid size") : writer->resize(writer->size + count); }
API(PyBytesWriter_GrowAndUpdatePointer)(BytesWriter* writer, ssize count, uint8_t* position)
{
    ssize offset = position - writer->data();
    return PyBytesWriter_Grow_(writer, count) ? writer->data() + offset : nullptr;
}
API(PyBytesWriter_WriteBytes)(BytesWriter* writer, const char* data, ssize size) { return PyBytesWriter_Grow_(writer, size = size < 0 ? strlen(data) : size) && memcpy(writer->data() + writer->size - size, data, size); }
extern "C" New PyBytes_FromFormatV(const char*, va_list);
PY_EXPORT int PyBytesWriter_Format(BytesWriter* writer, const char* format, ...)
{
    CallFromC scope;
    auto* text = as<PyBytes>(TRY_OR(return -1, WITH_ARGUMENTS(format, PyBytes_FromFormatV(format, arguments)).take()));
    return PyBytesWriter_WriteBytes_(writer, text->chars(), text->size()) - 1;
}

// Strings

template<typename T> static constexpr auto tableOf(auto function)
{
    std::array<T, 256> result;
    return std::ranges::transform(std::views::iota(0, 256), result.begin(), function), result;
}
VARIABLE(const char*, Py_hexdigits, "0123456789abcdef") VARIABLE(auto, _Py_ctype_tolower, tableOf<uint8_t>([](uint8_t c) { return c | isASCIIUpper(c) << 5; })) VARIABLE(auto, _Py_ctype_toupper, tableOf<uint8_t>([](uint8_t c) { return c ^ isASCIILower(c) << 5; }))
VARIABLE(auto, _Py_ctype_table, tableOf<unsigned>([](uint8_t c) { return isASCIILower(c) | isASCIIUpper(c) << 1 | isASCIIDigit(c) << 2 | (c == ' ' || (c >= '\t' && c <= '\r')) << 3 | isASCIIHexDigit(c) << 4; }))
VARIABLE(auto, _Py_ascii_whitespace, tableOf<uint8_t>([](int c) { return c <= ' ' && (0x1f0003e00ULL >> c & 1); }))
template<auto function> static int ofCharacter(char32_t c) { return function(c); }
#define DEFINE(name, function) EXPORT(_PyUnicode_##name, ofCharacter<function>)
DEFINE(IsLowercase, Unicode::isLower) DEFINE(IsUppercase, Unicode::isUpper) DEFINE(IsTitlecase, Unicode::isTitle) DEFINE(IsWhitespace, Unicode::isSpace) DEFINE(IsLinebreak, Unicode::isLineBreak) DEFINE(ToLowercase, Unicode::toLower)
DEFINE(ToUppercase, Unicode::toUpper) DEFINE(ToDecimalDigit, Unicode::decimalValue) DEFINE(ToDigit, Unicode::digitValue) DEFINE(IsNumeric, Unicode::isNumeric) DEFINE(IsPrintable, Unicode::isPrintable) DEFINE(IsAlpha, Unicode::isAlpha)
#undef DEFINE
API(_PyUnicode_ToTitlecase)(char32_t c) { return Str(callUnbound(ty().str, ID(title), characterStr(c)))[0]; }
API(_PyUnicode_IsDecimalDigit)(char32_t c) -> int { return Unicode::decimalValue(c) >= 0; }
API(_PyUnicode_IsDigit)(char32_t c) -> int { return Unicode::digitValue(c) >= 0; }
PY_EXPORT double _PyUnicode_ToNumeric(char32_t c) { return Unicode::numericValue(c); }
API(PyUnicode_AsUTF8)(StrObject string) { return utf8ForC(string); }
API(PyUnicode_FromKindAndData)(int kind, void* data, ssize size) -> JSString*
{
    TRY(size < 0 ? valueError("size must be positive") : kind == 1 || kind == 2 || kind == 4 || systemError("invalid kind"));
    TRY(kind < 4 || !size || *std::max_element(static_cast<char32_t*>(data), static_cast<char32_t*>(data) + size) <= maxCodePoint || systemError("invalid maximum character passed to PyUnicode_New"));
    StrBuilder builder;
    for (ssize i = (builder.reserve(size), 0); i < size; ++i)
        builder.append(char32_t { kind == 1 ? static_cast<uint8_t*>(data)[i] : kind == 2 ? static_cast<char16_t*>(data)[i] : static_cast<char32_t*>(data)[i] });
    return builder.finish();
}
static char32_t limitFor(char32_t c) { return c < 0x80 ? 0x7f : c < 0x100 ? 0xff : c < 0x10000 ? 0xffff : maxCodePoint; }
static char32_t limitOf(JSString* string)
{
    auto found = ext().texts.find(string);
    if (found != ext().texts.end() && found->value.limit)
        return found->value.limit;
    char32_t limit = limitFor(Str(string).maxCharacter());
    return string->length() > 32 ? textForC(string).limit = limit : limit;
}
// What C writes a wide string to, until it passes it on.
struct Draft : CObject {
    static Draft* of(Object object) { return unlessCell(object.bits) && (unlessCell(object.bits)->word & IsBeingWritten) ? std::bit_cast<Draft*>(object) : nullptr; }
    ssize size, width;
};
void finishDraft(CObject* object)
{
    auto* draft = static_cast<Draft*>(object);
    replaceContents(std::bit_cast<JSString*>((draft->word -= draft->IsBeingWritten) - draft->IsNoCell), view(PyUnicode_FromKindAndData_(draft->width, draft + 1, draft->size)).toString());
}
static bool hasRoomForTerminator(StringImpl* impl)
{
    Bytes data = impl->is8Bit() ? asBytes(impl->span8()) : asBytes(impl->span16());
    return data.data() == reinterpret_cast<uint8_t*>(impl) + StringImpl::headerSize<char16_t>() && !impl->isStatic() && (StringImpl::headerSize<char16_t>() + data.size()) % 8 && !ASAN_ENABLED;
}
API(PyUnicode_New)(ssize size, char32_t max) -> uintptr_t
{
    if (size <= 0 || max > maxCodePoint || size > String::MaxLength)
        return convertToC(!size ? emptyStr() : size > 0 && max <= maxCodePoint ? memoryError() : systemError(max > maxCodePoint ? "invalid maximum character passed to PyUnicode_New" : "Negative size passed to PyUnicode_New"));
    std::span<Latin1Character> characters;
    JSString* result = TRY(newUninitializedStr(max < 0x100 ? std::max<ssize>(size, 2) : 2, characters));
    auto& text = textForC(result);
    if (text.limit = limitFor(max), std::ranges::fill(characters, 0); max < 0x100 && size > 1 && hasRoomForTerminator(implOf(result)))
        return convertToC(result);
    ssize width = max < 0x100 ? 1 : max < 0x10000 ? 2 : 4;
    text.draft = static_cast<Draft*>(TRY((size <= String::MaxLength ? calloc(sizeof(Draft) + (size + 1) * width, 1) : nullptr) ?: memoryError()));
    return std::bit_cast<uintptr_t>(&(*text.draft = { { convertToC(result) | Draft::IsNoCell | Draft::IsBeingWritten, toC(ty().str) }, size, width }));
}
static JSString* checkedStr(Object object) { return isStr(*object) ? asStr(*object) : typeError("expect str, got %T", *object); }
API(_PyUnicode_MaxCharValue)(Object string) { return limitOf(Draft::of(string) ? std::bit_cast<JSString*>(Draft::of(string)->word & ~3) : asStr(*string)); }
API(_PyUnicode_Length)(Object string) { return Draft::of(string) ? Draft::of(string)->size : strLength(asStr(*string)); }
API(_PyUnicode_InternedState)(Object string) -> int { return !isExactStr(*string) || !isInterned(asStr(*string)) ? 0 : isImmortal(*string) ? 3 - ext().immortals.contains((*string).asCell()) : 1; }
API(_PyUnicode_CachedHash)(JSString* string) { return implOf(string)->hasHash() ? hashStr(string) : -1; }
API(PyUnicode_KIND)(Object string) -> Size { return Draft::of(string) ? Draft::of(string)->width : limitOf(TRY(checkedStr(string))) > 0xffff ? 4 : 1 + (limitOf(asStr(*string)) > 0xff); }
API(PyUnicode_DATA)(Object object) -> const void*
{
    if (Draft* draft = Draft::of(object))
        return draft + 1;
    JSString* string = TRY(checkedStr(object));
    Str text(string);
    unsigned width = *PyUnicode_KIND_(string);
    if (StringImpl* impl = implOf(string); width == text.width() && width < 4 && hasRoomForTerminator(impl))
        return impl->isAtom() || (textForC(string).impl = impl), text.visit([&](auto characters) -> const void* { return memset(std::bit_cast<void*>(std::to_address(characters.end())), 0, width), characters.data(); });
    void*& copy = textForC(string).copy;
    if (!copy && (copy = calloc(text.size() + 1, width)))
        text.visit([&](auto all) { width == 1 ? void(std::ranges::copy(all, static_cast<uint8_t*>(copy))) : width == 2 ? void(std::ranges::copy(all, static_cast<char16_t*>(copy))) : void(std::ranges::copy(all, static_cast<char32_t*>(copy))); });
    return copy;
}
static bool checkModifiable(Object string) { return Draft::of(string) || (isOwnedByC(*string) && isExactStr(*string) && !implOf(asStr(*string))->hasHash()) || systemError("Cannot modify a string currently used"); }
static ssize overwrite(Object object, ssize start, ssize count, char32_t max, const auto& characterAt)
{
    auto writeTo = [&]<typename T>(const T* data) {
        for (ssize i = 0; i < count; ++i)
            const_cast<T*>(data)[start + i] = characterAt(i);
        return count;
    };
    if (Draft* draft = Draft::of(object))
        return draft->width == 1 ? writeTo(reinterpret_cast<uint8_t*>(draft + 1)) : draft->width == 2 ? writeTo(reinterpret_cast<char16_t*>(draft + 1)) : writeTo(reinterpret_cast<char32_t*>(draft + 1));
    Str text(*object);
    StringImpl* impl = implOf(text);
    textForC(text.string()).didChange(limitOf(text));
    if (impl->hasOneRef() && !impl->isSubString() && text.width() < 4 && max < (impl->is8Bit() ? 0x100 : 0xd800))
        return impl->is8Bit() ? writeTo(byteCast<uint8_t>(impl->span8()).data()) : writeTo(impl->span16().data());
    StrBuilder builder;
    for (ssize i = 0; i < text.size(); ++i)
        builder.append(isValidIndex(i - start, count) ? characterAt(i - start) : text[i]);
    return replaceContents(text, view(builder.finish()).toString()), count;
}
static bool isText(Object object) { return Draft::of(object) || (*object && isStr(*object)); }
API(PyUnicode_WriteChar)(Object string, ssize i, char32_t c) -> bool
{
    TRY((isText(string) || badArgument()) && (isValidIndex(i, _PyUnicode_Length_(string)) || indexError("string index out of range")) && checkModifiable(string));
    return c <= _PyUnicode_MaxCharValue_(string) ? !!overwrite(string, i, 1, c, [&](ssize) { return c; }) : valueError("character out of range");
}
API(PyUnicode_Fill)(Object string, ssize start, ssize count, char32_t c) -> Size
{
    TRY((isText(string) || badInternalCall()) && checkModifiable(string) && (start >= 0 || indexError("string index out of range")));
    TRY(c <= _PyUnicode_MaxCharValue_(string) || valueError("fill character is bigger than the string maximum character"));
    return overwrite(string, start, std::max<ssize>(std::min(_PyUnicode_Length_(string) - start, count), 0), c, [&](ssize) { return c; });
}
API(PyUnicode_CopyCharacters)(Object target, ssize start, JSValue from, ssize first, ssize count) -> Size
{
    Str source(TRY(isText(target) && isStr(from) ? from : badInternalCall()));
    ssize size = _PyUnicode_Length_(target);
    TRY(((isValidIndex(first, source.size() + 1) && isValidIndex(start, size + 1)) || indexError("string index out of range")) && (count >= 0 || systemError("how_many cannot be negative")));
    if (start + (count = std::min(source.size() - first, count)) > size)
        return systemError("Cannot write %zi characters at %zi in a string of %zi characters", count, start, size);
    Str part(source.substring(first, first + count));
    auto kind = [](char32_t limit) { return limit == 0x7f ? "ascii" : limit == 0xff ? "latin1" : limit == 0xffff ? "UCS2" : "UCS4"; };
    char32_t limit = _PyUnicode_MaxCharValue_(target);
    TRY(!count || (checkModifiable(target) && (part.maxCharacter() <= limit || systemError("Cannot copy %s characters into a string of %s characters", kind(limitOf(source)), kind(limit)))));
    return count ? overwrite(target, start, count, part.maxCharacter(), [&](ssize i) { return part[i]; }) : 0;
}
API(PyUnicode_Resize)(New* string, ssize size) -> bool
{
    Str old(TRY(string && **string && isStr(**string) && size >= 0 ? **string : badInternalCall()));
    TRY_OR(return true, size != old.size());
    auto result = std::bit_cast<Object>(TRY(mayAllocate(size) ? PyUnicode_New_(size, limitOf(old)) : 0));
    return size && overwrite(result, 0, std::min(size, old.size()), limitOf(old), [&](ssize i) { return old[i]; }), std::exchange(*string, std::bit_cast<New>(ext().onlyKnownToC = result.bits)).take(), true;
}

struct StrWriter {
    void visit(const auto& function) { width == 1 ? function(static_cast<uint8_t*>(data)) : width == 2 ? function(static_cast<char16_t*>(data)) : function(static_cast<char32_t*>(data)); }
    bool prepare(ssize count, char32_t max)
    {
        TRY(count <= String::MaxLength - position ? mayAllocate(count) : memoryError());
        TRY_OR(return true, max > limit || count > size - position);
        StrWriter old = *this;
        limit = limitFor(std::max({ max, limit, minLimit })), width = limit > 0xffff ? 4 : 1 + (limit > 0xff);
        size = std::max({ size, minSize, (position + count) * (4 + overallocates) / 4 });
        buffer = data = TRY_OR(return (*this = old, memoryError()), realloc(width == old.width ? data : nullptr, size * width + 1));
        return width == old.width || (old.visit([&](auto* from) { visit([&](auto* to) { std::copy_n(from, position, to); }); }), free(old.data), true);
    }
    bool write(JSString* string)
    {
        Str text(TRY(string));
        TRY(prepare(text.size(), limit > 0x7f && text.width() == 1 ? 0 : text.maxCharacter()));
        return text.visit([&](auto from) { visit([&](auto* to) { std::ranges::copy(from, to + position); }); }), position += text.size(), true;
    }
    void* buffer { nullptr };
    void* data { nullptr };
    int width { 0 };
    char32_t limit { 0 };
    ssize size { 0 }, position { 0 }, minSize { 0 };
    char32_t minLimit { 0x7f };
    bool overallocates { false }, isReadOnly { false };
};
API(_PyUnicodeWriter_Init)(StrWriter* writer) { *writer = { }; }
API(_PyUnicodeWriter_PrepareInternal)(StrWriter* writer, ssize count, char32_t max) { return writer->prepare(count, max); }
API(_PyUnicodeWriter_PrepareKindInternal)(StrWriter* writer, int width) { return writer->prepare(0, width == 1 ? 0xff : width == 2 ? 0xffff : maxCodePoint); }
API(_PyUnicodeWriter_Dealloc)(StrWriter* writer) { free(std::exchange(writer->buffer, nullptr)); }
API(_PyUnicodeWriter_Finish)(StrWriter* writer)
{
    JSString* result = mayAllocate(writer->position) ? PyUnicode_FromKindAndData_(writer->width ?: 1, writer->data, writer->position) : nullptr;
    return _PyUnicodeWriter_Dealloc_(writer), result;
}
API(PyUnicodeWriter_Create)(ssize size) { return size < 0 ? valueError("length must be positive") : size > String::MaxLength ? memoryError() : new StrWriter { .minSize = size, .overallocates = true }; }
API(PyUnicodeWriter_Discard)(StrWriter* writer) { _PyUnicodeWriter_Dealloc_(TRY_VOID(writer)), delete writer; }
API(PyUnicodeWriter_Finish)(StrWriter* writer) { return _PyUnicodeWriter_Finish_(std::unique_ptr<StrWriter>(writer).get()); }
API(PyUnicodeWriter_WriteChar)(StrWriter* writer, char32_t c) { return writer->write(c > maxCodePoint ? valueError("character must be in range(0x110000)") : characterStr(c)); }
API(PyUnicodeWriter_DecodeUTF8Stateful)(StrWriter* writer, const char* text, ssize size, const char* errors, ssize* consumed)
{
    return writer->write(decodeUTF8(bytesAt(text, size < 0 ? strlen(text) : size), errors, consumed)) || (consumed && assign(consumed, 0));
}
API(PyUnicodeWriter_WriteUTF8)(StrWriter* writer, const char* text, ssize size) { return PyUnicodeWriter_DecodeUTF8Stateful_(writer, text, size, nullptr, nullptr); }
API(PyUnicodeWriter_WriteASCII)(StrWriter* writer, const char* text, ssize size) { return writer->write(decodeLatin1(bytesAt(text, size < 0 ? strlen(text) : size))); }
API(PyUnicodeWriter_WriteWideChar)(StrWriter* writer, const wchar_t* text, ssize size) { return writer->write(strFromWide(text, std::max<ssize>(size, -1))); }
API(PyUnicodeWriter_WriteUCS4)(StrWriter* writer, char32_t* text, ssize size) -> bool
{
    TRY(size < 0 ? valueError("size must be positive") : !size || writer->prepare(size, *std::max_element(text, text + size)));
    return writer->visit([&](auto* to) { std::copy_n(text, size, to + writer->position); }), writer->position += size, true;
}
API(PyUnicodeWriter_WriteStr)(StrWriter* writer, JSValue object) { return writer->write(str(object)); }
API(PyUnicodeWriter_WriteRepr)(StrWriter* writer, Optional object) { return writer->write(object ? repr(object) : STR("<NULL>")); }
API(PyUnicodeWriter_WriteSubstring)(StrWriter* writer, JSValue text, ssize start, ssize end)
{
    return writer->write(!isStr(text) ? typeError("expect str, not %T", text) : start < 0 || start > end ? valueError("invalid start argument") : end > Str(text).size() ? valueError("invalid end argument") : Str(text).substring(start, end));
}
PY_EXPORT int PyUnicodeWriter_Format(StrWriter* writer, const char* format, ...) { return CallFromC(), writer->write(WITH_ARGUMENTS(format, formatFromC(format, arguments))) - 1; }
EXPORT(_PyUnicodeWriter_WriteChar, PyUnicodeWriter_WriteChar_) EXPORT(_PyUnicodeWriter_WriteStr, PyUnicodeWriter_WriteStr_) EXPORT(_PyUnicodeWriter_WriteSubstring, PyUnicodeWriter_WriteSubstring_)
EXPORT(_PyUnicodeWriter_WriteASCIIString, PyUnicodeWriter_WriteASCII_) EXPORT(_PyUnicodeWriter_WriteLatin1String, PyUnicodeWriter_WriteASCII_)

// Code, functions and frames

API(PyCode_NewEmpty)(const char* filename, const char* name, int line) -> PyCode* { return PyCode::createEmpty(fsDecode(filename), TRY(strFromC(name)), line); }
PY_EXPORT New PyUnstable_Code_NewWithPosOnlyArgs(int count, int positionalOnly, int keywordOnly, int locals, int stackSize, int flags, Object code, Object constants, Object names, Object variables, Object free, Object cells, Object filename,
    Object name, Object qualname, int line, Object lines, Object handlers)
{
    return call(ty().code, pyInt(count), pyInt(positionalOnly), pyInt(keywordOnly), pyInt(locals), pyInt(stackSize), pyInt(flags), *code, *constants, *names, *variables, *filename, *name, *qualname, pyInt(line), *lines, *handlers, *free, *cells);
}
PY_EXPORT New PyUnstable_Code_New(int count, int keywordOnly, int locals, int stackSize, int flags, Object code, Object constants, Object names, Object variables, Object free, Object cells, Object filename, Object name, Object qualname, int line,
    Object lines, Object handlers)
{
    return PyUnstable_Code_NewWithPosOnlyArgs(count, 0, keywordOnly, locals, stackSize, flags, code, constants, names, variables, free, cells, filename, name, qualname, line, lines, handlers);
}
API(PyCode_Addr2Line)(PyCode* code, int offset) { return code->lineAt(offset); }
API(PyCode_Addr2Location)(PyCode* code, int offset, int* line, int* column, int* endLine, int* endColumn)
{
    auto position = offset < 0 ? PyCode::Position { code->firstLine, code->firstLine, 0, 0 } : code->positionAt(offset);
    return *line = position.line, *column = position.column, *endLine = position.endLine, *endColumn = position.endColumn, 1;
}
API(PyCode_Optimize)(Optional code) -> JSValue { return code; }
EXPORT(PyCode_GetCode, attribute<"co_code">) EXPORT(PyCode_GetVarnames, attribute<"co_varnames">) EXPORT(PyCode_GetCellvars, attribute<"co_cellvars">) EXPORT(PyCode_GetFreevars, attribute<"co_freevars">)
API(PyCompile_OpcodeStackEffectWithJump)(int opcode, int argument, int jump) -> int { return stackEffectOf(opcode, argument, jump).value_or(INT_MAX); }
API(PyCompile_OpcodeStackEffect)(int opcode, int argument) -> int { return stackEffectOf(opcode, argument, true).value_or(INT_MAX); }
API(PyEval_MergeCompilerFlags)(CompilerFlags* flags) -> int { return !!(flags->bits |= inheritedCompilerFlags()); }
API(PyUnstable_Eval_RequestCodeExtraIndex)(void* free) -> ssize { return ext().freeFunctionsOfExtras.size() == 254 ? -1 : (ext().freeFunctionsOfExtras.append(free), ext().freeFunctionsOfExtras.size() - 1); }
API(PyUnstable_Code_GetExtra)(PyCode* code, ssize index, void** extra) { return *extra = isValidIndex(index, ext().extras.get(code).size()) ? ext().extras.get(code)[index] : nullptr, true; }
static void freeExtra(ssize index, void* extra) { extra && ext().freeFunctionsOfExtras[index] && callC(ext().freeFunctionsOfExtras[index], extra); }
API(PyUnstable_Code_SetExtra)(PyCode* code, ssize index, void* extra) -> bool
{
    TRY(isValidIndex(index, ext().freeFunctionsOfExtras.size()) || badInternalCall());
    auto& extras = ext().extras.add(code, Vector<void*> { }).iterator->value;
    extras.insertFill(extras.size(), nullptr, ext().freeFunctionsOfExtras.size() - extras.size());
    return reportDeath(code), freeExtra(index, std::exchange(extras[index], extra)), true;
}

API(PyFunction_NewWithQualName)(PyCode* code, PyDict* globals, Optional qualname) -> PyFunction*
{
    PyFunction* function = TRY(PyFunction::create(code, globals));
    return function->qualname = qualname ? JSValue(qualname) : code->qualname.get(), function;
}
API(PyFunction_New)(PyCode* code, PyDict* globals) { return PyFunction::create(code, globals); }
API(PyFunction_GetCode)(PyFunction* function) -> Object { return unlessRedirected(function)->code(); }
API(PyFunction_GetGlobals)(PyFunction* function) -> Object { return function->globals.get(); }
API(PyFunction_GetModule)(PyFunction* function) -> Object { return function->module.get(); }
API(PyFunction_GetDefaults)(PyFunction* function) -> Object { return function->defaults.get(); }
API(PyFunction_GetKwDefaults)(PyFunction* function) -> Object { return function->keywordDefaults.get(); }
API(PyFunction_GetClosure)(PyFunction* function) -> Object { return function->closure.get(); }
API(PyFunction_GetAnnotations)(PyFunction* function) -> Object { return function->annotations || (function->annotate && isCallable(function->annotate)) ? getAttr(function, ID(__annotations__)) : None; }
API(PyFunction_SetDefaults)(PyFunction* function, Optional value) { return value && (isNone(value) || isTuple(value)) ? setAttr(function, ID(__defaults__), value) : systemError("non-tuple default args"); }
API(PyFunction_SetKwDefaults)(PyFunction* function, Optional value) { return value && (isNone(value) || isDict(value)) ? setAttr(function, ID(__kwdefaults__), value) : systemError("non-dict keyword only default args"); }
API(PyFunction_SetAnnotations)(PyFunction* function, Optional value) { return value && (isNone(value) || isDict(value)) ? setAttr(function, ID(__annotations__), value) : systemError("non-dict annotations"); }
API(PyFunction_SetClosure)(PyFunction* function, JSValue value) -> bool
{
    TRY(isNone(value) || isTuple(value) || systemError("expected tuple for closure, got '%.100s'", value));
    function->setClosure(function->methodForm()->closure = asOrNull<PyTuple>(value));
    return discardOptimizedCode(), true;
}
EXPORT(PyClassMethod_New, newClassMethod) EXPORT(PyStaticMethod_New, newStaticMethod)
API(PyMethod_New)(JSValue function, Optional self) { return self ? newMethod(function, self) : badInternalCall(); }
API(PyMethod_Function)(PyMethod* method) -> Object { return method->function.get(); }
API(PyMethod_Self)(PyMethod* method) -> Object { return method->self.get(); }
struct PyInstanceMethod : PyObject {
    PY_CELL(PyInstanceMethod, PyObject)
    PY_FIELDS(JSValue, function)
    static PyType* pythonType();
};
PY_TYPE(instancemethod, "instancemethod", PyInstanceMethod, object)
PyType* PyInstanceMethod::pythonType() { return TYPE(instancemethod); }
API(PyInstanceMethod_New)(JSValue function)
{
    auto* self = make<PyInstanceMethod>(TYPE(instancemethod));
    return self->function = function, self;
}
API(PyInstanceMethod_Function)(PyInstanceMethod* self) -> Object { return self->function.get(); }
NEW(instancemethod)(PyType*, JSValue function) { return isCallable(function) ? PyInstanceMethod_New_(function) : typeError("first argument must be callable"); }
MEMBER(instancemethod, __func__, function)
GETTER(instancemethod, __doc__)(PyInstanceMethod* self) { return getAttr(self->function, ID(__doc__)); }
SLOT(instancemethod, tp_call)(PyInstanceMethod* self, const Args& args) { return apply(self->function, args); }
SLOT(instancemethod, tp_getattro)(PyInstanceMethod* self, JSValue name) { return isStr(name) && typeOf(self)->lookup(name) ? genericGetAttr(self, name) : getAttr(self->function, name); }
SLOT(instancemethod, tp_descr_get)(PyInstanceMethod* self, JSValue object, JSValue) { return object ? newMethod(self->function, object) : self->function.get(); }
SLOT(instancemethod, tp_richcompare)(PyInstanceMethod* self, JSValue other, CompareOp op)
{
    return (op == EQ || op == NE) && isExactly(other, typeOf(self)) ? pyBool(TRY(equals(self->function, as<PyInstanceMethod>(other)->function)) == (op == EQ)) : NotImplemented;
}
SLOT(instancemethod, tp_repr)(PyInstanceMethod* self)
{
    JSValue name = TRY(getOptionalAttr(self->function, ID(__name__)));
    return format("<instancemethod %U at %p>", name && isStr(name) ? name : STR("?"), self);
}

API(PyFrame_New)(void*, PyCode* code, PyDict* globals, Optional locals) -> PyFrame* { return newDetachedFrame(TRY(PyFunction::create(code, globals)), locals); }
API(PyEval_EvalFrame)(PyFrame* frame) { return evalCode(frame->code, frame->function->globals, frame->locals.get() ?: frame->function->globals.get()); }
API(PyEval_EvalFrameEx)(PyFrame* frame, int throws) { return throws ? addTraceback(currentError(), frame, 0), JSValue() : PyEval_EvalFrame_(frame); }
API(PyGen_NewWithQualName)(Stolen frame, Optional name, Optional qualname) -> JSValue
{
    JSValue generator = TRY(as<PyFrame>(frame)->code->isResumable() ? PyEval_EvalFrame_(as<PyFrame>(frame)) : badInternalCall());
    return (!name || setAttr(generator, ID(__name__), name)) && (!qualname || setAttr(generator, ID(__qualname__), qualname)) ? generator : JSValue();
}
API(PyGen_New)(Stolen frame) { return PyGen_NewWithQualName_(frame, { }, { }); }
EXPORT(PyCoro_New, PyGen_NewWithQualName_) EXPORT(PyAsyncGen_New, PyGen_NewWithQualName_) EXPORT(PyGen_GetCode, attribute<"gi_code">)
EXPORT(PyFrame_GetBack, attributeUnlessNone<"f_back", PyFrame*>) EXPORT(PyFrame_GetLocals, attribute<"f_locals">) EXPORT(PyFrame_GetGlobals, attribute<"f_globals">) EXPORT(PyFrame_GetBuiltins, attribute<"f_builtins">)
API(PyFrame_GetGenerator)(PyFrame* frame) { return orNone(frame->generator); }
API(PyFrame_GetLasti)(PyFrame* frame) { return frame->lasti(); }
API(PyFrame_GetVar)(PyFrame* frame, JSValue name) -> JSValue
{
    TRY(isStr(name) || typeError("name must be str, not %s", name));
    JSValue value = (frame->code->flags & CO_OPTIMIZED) && TRY(contains(frame->code->localNames, name)) ? TRY(getOptionalItem(frame->localsObject(), name)) : JSValue();
    return value ?: raise(ty().NameError, "variable %R does not exist", name);
}
API(PyFrame_GetVarString)(PyFrame* frame, const char* name) -> JSValue { return PyFrame_GetVar_(frame, TRY(strFromC(name))); }
API(_PyFrame_IsEntryFrame)(PyFrame* frame) -> int { return frame->running() && frame->running()->callFrame->callerFrameOrEntryFrame() == frame->running()->entryFrame; }
API(PyFrame_LocalsToFast)() { }
EXPORT(PyFrame_FastToLocals, PyFrame_LocalsToFast_) EXPORT(PyFrame_FastToLocalsWithError, PyFrame_LocalsToFast_)
EXPORT(PyUnstable_InterpreterFrame_GetCode, attribute<"f_code">) EXPORT(PyUnstable_InterpreterFrame_GetLasti, PyFrame_GetLasti_)
API(PyUnstable_InterpreterFrame_GetLine)(PyFrame* frame) { return frame->line(); }

// Contexts

static bool check(JSValue value, PyType* type) { return isExactly(value, type) || typeError("an instance of %s was expected", type->shortName()); }
API(PyContext_New)() { return call(TYPE(Context)); }
API(PyContext_Copy)(JSValue context) { return check(context, TYPE(Context)) ? callMethod(context, ID(copy)) : JSValue(); }
API(PyContext_Exit)(JSValue context) { return check(context, TYPE(Context)) && exitContext(context); }
EXPORT(PyContext_CopyCurrent, copyCurrentContext) EXPORT(PyContext_Enter, enterContext)
JSValue contextVarValueOr(JSValue variable, JSValue fallback);
API(PyContextVar_New)(const char* name, Optional fallback) -> JSValue { return newContextVar(TRY(strFromC(name)), fallback); }
API(PyContextVar_Get)(JSValue variable, Optional fallback, New* result) { return check(variable, TYPE(ContextVar)) && (*result = contextVarValueOr(variable, fallback), true); }
API(PyContextVar_Set)(JSValue variable, JSValue value) { return check(variable, TYPE(ContextVar)) ? setContextVar(variable, value) : JSValue(); }
API(PyContextVar_Reset)(JSValue variable, JSValue token) { return check(variable, TYPE(ContextVar)) && check(token, TYPE(Token)) && callMethod(variable, ID(reset), token); }

// Watchers

constexpr const char* namesOfWatched[] = { "dict", "type", "code", "func", "context" };
template<Watched kind> static Size addWatcher(void* callback)
{
    auto& callbacks = ext().watchers[kind];
    auto* free = std::find(callbacks + (kind == WatchedDicts ? 3 : kind == WatchedTypes), std::end(callbacks), nullptr);
    TRY(free != std::end(callbacks) || runtimeError("no more %s watcher IDs available", namesOfWatched[kind]));
    *free = callback, rt().watchedKinds |= 1 << kind;
    discardOptimizedCode();
    for (JSValue object : kind == WatchedCode || kind == WatchedFunctions ? allInstancesOf(kind == WatchedCode ? ty().code : ty().function)->span() : Values { })
        reportDeath(object.asCell());
    return free - callbacks;
}
static bool checkWatcher(Watched kind, int id)
{
    return (isValidIndex(id, 8) && ext().watchers[kind][id]) || valueError(isValidIndex(id, 8) ? "%co %s watcher set for ID %d" : "%cnvalid %s watcher ID %d", "INin"[isValidIndex(id, 8) + 2 * (kind == WatchedFunctions)], namesOfWatched[kind], id);
}
template<Watched kind> static bool clearWatcher(int id) { return checkWatcher(kind, id) && std::exchange(ext().watchers[kind][id], nullptr); }
#define DEFINE(name, kind) EXPORT(name##_AddWatcher, addWatcher<kind>) EXPORT(name##_ClearWatcher, clearWatcher<kind>)
DEFINE(PyDict, WatchedDicts) DEFINE(PyType, WatchedTypes) DEFINE(PyCode, WatchedCode) DEFINE(PyFunction, WatchedFunctions) DEFINE(PyContext, WatchedContexts)
#undef DEFINE
template<Watched kind, bool starts> static bool setWatched(int id, JSValue object)
{
    TRY((kind == WatchedDicts ? hasJSType(object, PyDictType, PyDerivedDictType) || valueError("Cannot watch non-dictionary") : isProperType(object = properType(object)) || valueError("Cannot watch non-type")) && checkWatcher(kind, id));
    uint8_t& bits = ext().watched.add(object.asCell(), 0).iterator->value;
    bits = (bits & ~(1 << id)) | starts << id;
    kind == WatchedDicts ? asDict(object)->reportChanges() : void(assignVersion(asType(object)));
    return reportDeath(object.asCell()), true;
}
EXPORT(PyDict_Watch, setWatched<WatchedDicts, true>) EXPORT(PyDict_Unwatch, setWatched<WatchedDicts, false>) EXPORT(PyType_Watch, setWatched<WatchedTypes, true>) EXPORT(PyType_Unwatch, setWatched<WatchedTypes, false>)
void tellWatchersSlow(Watched kind, int event, JSValue object, JSValue first, JSValue second)
{
    constexpr const char* events[][6] = { { "ADDED", "MODIFIED", "DELETED", "CLONED", "CLEARED", "DEALLOCATED" }, { }, { "CREATE", "DESTROY" }, { "CREATE", "DESTROY", "MODIFY_CODE", "MODIFY_DEFAULTS", "MODIFY_KWDEFAULTS", "MODIFY_QUALNAME" }, { } };
    TRY_VOID(mayHaveEffects());
    if (!event && (kind == WatchedCode || kind == WatchedFunctions))
        reportDeath(object.asCell());
    auto restore = makeScopeExit([pending = noted(currentError())] { pending && !hasError() ? void(restoreError(pending)) : void(); });
    for (int bits = kind <= WatchedTypes ? ext().watched.get(object.asCell()) : 0xff, i = 0; bits >> i; ++i) {
        void* callback = TRY_OR(continue, bits >> i & 1 ? ext().watchers[kind][i] : nullptr);
        if (static_cast<int>(kind == WatchedTypes ? callC(callback, toC(object)) : callC(callback, event, toC(object), toC(first), toC(second))) >= 0)
            continue;
        kind == WatchedDicts ? reportUnraisable("Exception ignored in PyDict_EVENT_%s watcher callback for <dict at %p>", events[kind][event], object) : kind == WatchedTypes ? reportUnraisable("Exception ignored in type watcher callback #%d for %R", i, object)
            : kind == WatchedFunctions ? reportUnraisable("Exception ignored in PyFunction_EVENT_%s watcher callback for function %U at %p", events[kind][event], as<PyFunction>(object)->qualname, object)
            : reportUnraisable(kind == WatchedCode ? "Exception ignored in PY_CODE_EVENT_%s watcher callback for %R" : "Exception ignored in Py_CONTEXT_SWITCHED%s watcher callback for %R", events[kind][event], object);
    }
}
void tellWatchersOfDeath(JSCell* cell)
{
    TRY_VOID(cell->isObject());
    isDict(cell) ? tellWatchers(WatchedDicts, 5, cell) : isProperType(cell) ? tellWatchers(WatchedTypes, 0, cell) : isCode(cell) ? tellWatchers(WatchedCode, 1, cell) : isFunction(cell) ? tellWatchers(WatchedFunctions, 1, cell) : void();
}
void tellExtensionsOfDeath(JSCell* cell)
{
    announceDeath(cell);
    ext().watched.remove(cell);
    for (ssize index = 0; void* extra : ext().extras.take(cell))
        freeExtra(index++, extra);
}

// Errors

PY_EXPORT void PyErr_FormatUnraisable(const char* format, ...)
{
    CallFromC scope;
    PyException* error = takeError();
    JSString* message = format ? WITH_ARGUMENTS(format, formatFromC(format, arguments)) : nullptr;
    clearError(), restoreError(error), writeUnraisable(message);
}
API(_PyErr_ChainExceptions1)(Stolen error) { error && chainError(as<PyException>(error)); }
API(PyUnstable_Exc_PrepReraiseStar)(Optional original, Optional errors) -> JSValue
{
    TRY_KEEPING(((original && isException(original)) || typeError("orig must be an exception instance")) && ((errors && givesList(errors)) || typeError("excs must be a list of exception instances")));
    for (ssize i = 0; JSValue error : asList(errors)->span())
        TRY((error && (isException(error) || isNone(error)) && ++i) || typeError("item %zd of excs is not an exception", i));
    return as<PyException>(original)->wholeTraceback() ? prepareReraiseStar(original, asList(errors)) : valueError("orig must be a raised exception");
}
API(PyErr_ProgramTextObject)(Optional filename, int line) { return filename ? programText(filename, line, nullptr) : nullptr; }
API(PyErr_WarnExplicitObject)(PyType* category, JSValue message, JSValue filename, int line, Optional module, Optional registry) { return warnExplicit(category ?: ty().RuntimeWarning, message, filename, line, module, registry); }
PY_EXPORT int PyErr_WarnExplicitFormat(Object category, const char* filename, int line, const char* module, Object registry, const char* format, ...)
{
    CallFromC scope;
    JSString* message = WITH_ARGUMENTS(format, formatFromC(format, arguments));
    return (message && warnExplicit(*category, message, fsDecode(filename), line, module ? TRY_OR(return -1, strFromC(module)) : nullptr, *registry)) - 1;
}

// Files and modules

API(_Py_UniversalNewlineFgetsWithSize)(char* buffer, int size, FILE* file, void* object, size_t* length) -> char*
{
    char* end = TRY(object ? errno = ENXIO, nullptr : buffer);
    for (int c = 0; c != '\n' && --size > 0 && (c = getc(file)) != EOF; *end++ = c) {
        if (c == '\r' && (c = getc(file)) != '\n')
            ungetc(std::exchange(c, '\n'), file);
    }
    return *end = 0, (*length = end - buffer) ? buffer : nullptr;
}
API(Py_UniversalNewlineFgets)(char* buffer, int size, FILE* file, void* object, size_t length) { return _Py_UniversalNewlineFgetsWithSize_(buffer, size, file, object, &length); }
API(PyFile_NewStdPrinter)(int file) { return file == 1 || file == 2 ? newStandardPrinter(file) : JSValue(); }
API(PyFile_OpenCodeObject)(JSValue path) { return isStr(path) ? callIn(ID(_io), ID(open_code), path) : typeError("'path' must be 'str', not '%.200s'", path); }
API(PyFile_OpenCode)(const char* path) -> JSValue { return PyFile_OpenCodeObject_(TRY(strFromC(path))); }
static std::pair<void*, void*> openCodeHook;
API(PyFile_SetOpenCodeHook)(void* hook, void* data) 
{
    return (!attachedThread() || AUDIT("setopencodehook")) && (!openCodeHook.first ? openCodeHook = { hook, data }, true : attachedThread() && systemError("failed to change existing open_code hook"));
}
void forgetOpenCodeHook() { openCodeHook = { }; }
Maybe openCodeWithHook(JSValue path) { return openCodeHook.first ? TRY((prepareForExtensions(), decRef(callC(openCodeHook.first, toC(path), openCodeHook.second)))) : JSValue(); }
template<typename T> static std::optional<long> readNumber(FILE* file, T result) { return fread(&result, sizeof(T), 1, file) ? std::optional<long>(result) : raise(ty().EOFError, "EOF read where not expected"); }
EXPORT(PyMarshal_ReadLongFromFile, readNumber<int32_t>) EXPORT(PyMarshal_ReadShortFromFile, readNumber<int16_t>) EXPORT(PyMarshal_ReadObjectFromFile, unmarshalFrom)
API(PyMarshal_ReadLastObjectFromFile)(FILE* file) { return unmarshal(bytesOf(readRest(file))); }
API(PyMarshal_WriteLongToFile)(int32_t value, FILE* file) { fwrite(&value, sizeof(value), 1, file) || osError(); }
API(PyMarshal_WriteObjectToFile)(JSValue value, FILE* file, int version)
{
    auto* data = as<PyBytes>(TRY_VOID(callIn(ID(marshal), ID(dumps), value, pyInt(version))));
    fwrite(data->data(), data->size(), 1, file) || osError();
}
API(PyImport_ImportModuleAttr)(JSValue module, JSValue name) -> JSValue { return getAttr(TRY(importModule(module)), name); }
API(PyImport_ImportModuleAttrString)(const char* module, const char* name) -> JSValue { return PyImport_ImportModuleAttr_(TRY(strFromC(module)), TRY(strFromC(name))); }
API(PyImport_SetLazyImportsMode)(int mode) { rt().config.lazyImports = mode; }
API(PyImport_GetLazyImportsMode)() { return rt().config.lazyImports; }
API(PyImport_SetLazyImportsFilter)(Optional filter) { return !!callIn(ID(sys), ID(set_lazy_imports_filter), orNone(filter)); }
API(PyImport_GetLazyImportsFilter)() { return lazyImportsFilter().get(); }

// Threads

using CMutex = Atomic<uint8_t>;
enum { IsLocked = 1, HasParked = 2 };
API(PyMutex_Lock)(CMutex* mutex)
{
    while (mutex->exchangeOr(IsLocked) & IsLocked) {
        auto park = [&] { mutex->exchangeOr(HasParked), ParkingLot::compareAndPark(mutex, IsLocked | HasParked); };
        attachedThread() ? runWithoutLock(park) : park();
    }
}
API(PyMutex_Unlock)(CMutex* mutex)
{
    if (uint8_t old = mutex->exchange(0); !(old & IsLocked))
        fatalError("PyMutex_Unlock: unlocking mutex that is not locked");
    else if (old & HasParked)
        ParkingLot::unparkAll(mutex);
}
API(PyMutex_IsLocked)(CMutex* mutex) { return mutex->load() & IsLocked; }
EXPORT(PyThreadState_GetUnchecked, attachedThread)

API(PyThreadState_EnterTracing)(PyThread* thread) { ++stateOf(thread).tracingDepth; }
API(PyThreadState_LeaveTracing)(PyThread* thread) { --stateOf(thread).tracingDepth; }
API(_PyThread_CurrentFrames)() { return callIn(ID(sys), ID(_current_frames)); }

#include "PyCAPIExtras.inc"

} // namespace JSC::Py
