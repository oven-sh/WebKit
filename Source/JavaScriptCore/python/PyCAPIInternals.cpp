#include "config.h"
#include "PyInterpreters.h"

#include <fcntl.h>
#include <sys/time.h>

// What has left the headers but not the stable ABI, and what the modules of the reference implementation use.

namespace JSC::Py {

API(PyEval_CallObjectWithKeywords)(JSValue callable, Optional args, Optional keywords)
{
    return args && !isTuple(args) ? typeError("argument list must be a tuple") : keywords && !isDict(keywords) ? typeError("keyword list must be a dictionary") : apply(callable, args ? asTuple(args)->span() : Values { }, asOrNull<PyDict>(keywords));
}
API(PyEval_ThreadsInitialized)() -> int { return !!mainRuntime; }
template<int flags> static bool exposeBuffer(JSValue object, void** data, ssize* size)
{
    Buffer buffer;
    TRY((data && size) || nullArgument());
    TRY(buffer.acquire(object, flags) || (flags && typeError("expected a writable bytes-like object")));
    return *data = buffer.data, *size = buffer.length, true;
}
EXPORT(PyObject_AsCharBuffer, exposeBuffer<PyBUF_SIMPLE>) EXPORT(PyObject_AsReadBuffer, exposeBuffer<PyBUF_SIMPLE>) EXPORT(PyObject_AsWriteBuffer, exposeBuffer<PyBUF_WRITABLE>)
API(PyObject_CheckReadBuffer)(JSValue object) -> int { return Buffer().acquire(object) || (clearError(), false); }
template<bool encodes, bool wantsStr> static JSValue transcode(JSString* text, const char* encoding, const char* errors)
{
    JSValue result = TRY(callIn(ID(_codecs), encodes ? ID(encode) : ID(decode), text, TRY(strFromC(encoding = encoding ?: "utf-8")), TRY(strFromC(errors ?: "strict"))));
    const char* prefix = encodes ? "en" : "de";
    return !wantsStr || isStr(result) ? result : typeError("'%.400s' %scoder returned '%.400s' instead of 'str'; use codecs.%scode() to %scode to arbitrary types", encoding, prefix, encodes ? result : text, prefix, prefix);
}
EXPORT(PyUnicode_AsDecodedObject, transcode<false, false>) EXPORT(PyUnicode_AsDecodedUnicode, transcode<false, true>) EXPORT(PyUnicode_AsEncodedObject, transcode<true, false>) EXPORT(PyUnicode_AsEncodedUnicode, transcode<true, true>)
API(PyUnicode_GetSize)() -> Size { return runtimeError("PyUnicode_GetSize has been removed."); }
API(PyUnicode_InternImmortal)(New* string)
{
    JSString* interned = intern(asStr(TRY_VOID(isExactStr(**string) ? string->take() : JSValue())));
    *string = interned, ext().immortals.add(*New(interned) ? interned : nullptr);
}
API(_PyThreadState_Init)() { fatalError("_PyThreadState_Init: _PyThreadState_Init() is for internal use only"); }
API(_Py_CheckRecursiveCall)(void*, const char* where) -> bool { return stackOverflow(where); }
API(_Py_GetBuiltWithAssert)() { return 0; }
API(PyObject_GET_WEAKREFS_LISTPTR)(Object object) { return object.bits + typeOf(*object)->weakListOffset; }

// Arguments

Failure nullArgument() { return hasError() ? Failure() : systemError("null argument to internal routine"); }
Failure badArgument() { return typeError("bad argument type for built-in operation"); }
API(_PyArg_BadArgument)(const char* function, const char* name, const char* expected, JSValue value) { typeError("%.200s() %.200s must be %.50s, not %.50s", function, name, expected, nameOfTypeOrNone(value)); }
API(_PyArg_NoKeywords)(const char* name, Optional keywords) -> int { return !keywords || (isExactDict(keywords) ? !asDict(keywords)->size() || typeError("%.200s() takes no keyword arguments", name) : badInternalCall()); }
API(_PyArg_NoPositional)(const char* name, Optional args) -> int { return !args || (isExactTuple(args) ? noPositional(name, asTuple(args)->span()) : badInternalCall()); }
struct CArgumentParser {
    const char* format;
    const char* const* names;
    const char* function;
};
PY_EXPORT Object* _PyArg_UnpackKeywords(Object* args, ssize count, Object dict, Object names, CArgumentParser* parser, int min, int max, int requiredKeywords, int isVariadic, Object* buffer)
{
    CallFromC scope;
    TRY((parser && (!*names || isTuple(*names))) || badInternalCall());
    Translated<JSValue> values(std::span(args, count + (*names ? asTuple(*names)->size() : 0)));
    ArgsBuffer all;
    TRY_KEEPING(*dict ? all.initialize({ values.items, static_cast<size_t>(count) }, asDict(*dict)) : (all.args = { values.items, count, asOrNull<PyTuple>(*names) }, true));
    if (!all.args.keywordCount() && !requiredKeywords && min <= count && (isVariadic || count <= max))
        return args ?: buffer;
    Signature signature { parser->function, parser->names, 0, 0, static_cast<uint8_t>(min), static_cast<uint8_t>(max), static_cast<uint8_t>(requiredKeywords), !!isVariadic, false, MethodDef::Unpack };
    for (; parser->names[signature.count]; ++signature.count)
        signature.positionalOnly += !*parser->names[signature.count];
    Vector<JSValue, 16> bound(signature.count);
    return std::copy_n(TRY(signature.bindSlow(all.args, bound.begin())), signature.count, buffer), buffer;
}
#define CONVERTER(name, type) EXPORT(_PyLong_##name##_Converter, +[](JSValue value, uint8_t* result) -> int { return TRY(toNativeBytes(value, result, sizeof(type), 31)) <= ssize { sizeof(type) } || overflowError("Python int too large for C " #type); })
CONVERTER(UnsignedShort, unsigned short) CONVERTER(UnsignedInt, unsigned int) CONVERTER(UnsignedLong, unsigned long) CONVERTER(UnsignedLongLong, unsigned long long) CONVERTER(Size_t, size_t)
CONVERTER(UInt8, uint8_t) CONVERTER(UInt16, uint16_t) CONVERTER(UInt32, uint32_t) CONVERTER(UInt64, uint64_t)
API(_PyLong_FileDescriptor_Converter)(JSValue value, int* result) -> int { return !assign(result, TRY(toFileDescriptor(value))); }
API(_Py_convert_optional_to_ssize_t)(JSValue value, ssize* result) -> int
{
    return isNone(value) || !assign(result, TRY(hasIndex(value) ? toSize(value, ty().OverflowError) : typeError("argument should be integer or None, not '%.200s'", value)));
}
API(_Py_convert_optional_to_non_negative_ssize_t)(JSValue value, ssize* result) -> int { return _Py_convert_optional_to_ssize_t_(value, result) && (isNone(value) || *result >= 0 || valueError("argument cannot be negative")); }
API(_PyNumber_Index)(JSValue value) { return isInt(value) ? value : toIndex(value); }
API(_PyEval_UnpackIndices)(JSValue start, JSValue stop, ssize size, ssize* first, ssize* last) -> int
{
    PySlice::Range range { 0, ssizeMax, 1 };
    TRY(size >= 0 && toSliceIndex(start, range.start) && toSliceIndex(stop, range.stop));
    return range.adjust(size), *first = range.start, *last = range.stop, 1;
}

// Time

template<auto convert> static bool timeFrom(Nanoseconds* result, JSValue value, Round round) { return !assign(result, TRY(convert(value, round))); }
template<long denominator> static bool timeIn(JSValue value, time_t* seconds, long* fraction, Round round) { return std::tie(*seconds, *fraction) = TRY(splitTime(value, denominator, round)), true; }
template<int64_t unit> static int64_t countOfUnits(Nanoseconds time, Round round) { return divideTime(time, unit, round); }
template<typename T, int64_t perSecond> static T inTwoParts(int64_t count) { return { divideTime(count, perSecond, Round::Floor), static_cast<int>((count % perSecond + perSecond) % perSecond) }; }
EXPORT(_PyTime_FromSecondsObject, timeFrom<timeFromSeconds>) EXPORT(_PyTime_FromMillisecondsObject, timeFrom<timeFromMilliseconds>) EXPORT(_PyTime_ObjectToTimeval, timeIn<1'000'000>) EXPORT(_PyTime_ObjectToTimespec, timeIn<1'000'000'000>)
EXPORT(_PyTime_AsMilliseconds, countOfUnits<1'000'000>) EXPORT(_PyTime_AsMicroseconds, countOfUnits<1000>)
API(_PyTime_FromSeconds)(int seconds) { return seconds * 1'000'000'000LL; }
API(_PyTime_ObjectToTime_t)(JSValue value, time_t* result, Round round) -> bool { return !assign(result, TRY(toTimeT(value, round))); }
API(_PyTime_AsTimeval)(Nanoseconds time, timeval* result, Round round) { *result = inTwoParts<timeval, 1'000'000>(divideTime(time, 1000, round)); }
API(_PyTime_AsTimespec)(Nanoseconds time, timespec* result) { *result = inTwoParts<timespec, 1'000'000'000>(time); }
EXPORT(_PyTime_AsTimeval_clamp, _PyTime_AsTimeval_) EXPORT(_PyTime_AsTimespec_clamp, _PyTime_AsTimespec_)
API(_PyLong_FromTime_t)(time_t time) { return pyInt(time); }
API(_PyLong_AsTime_t)(JSValue value) -> std::optional<int64_t> { return toTimeT(TRY(toIndex(value))); }
API(_PyDeadline_Init)(Nanoseconds timeout) { return Deadline(std::max<Nanoseconds>(timeout, 0)).time; }
API(_PyDeadline_Get)(Nanoseconds deadline) { return deadline - monotonicTime(); }

// Objects

template<auto operation> static Complex calculate(auto a, auto b)
{
    auto box = [](auto value) { return sizeof(value) == sizeof(Complex) ? newComplex(value) : pyFloat(Complex(value).real()); };
    return as<PyComplex>(TRY_OR(return (clearError(), errno = EDOM, Complex()), operation(box(a), box(b))))->value();
}
#define MIXED(name, operation, A, B) PY_EXPORT Complex _Py_##name(A a, B b) { return calculate<operation>(a, b); }
MIXED(cr_sum, add, Complex, double) MIXED(cr_diff, subtract, Complex, double) MIXED(rc_diff, subtract, double, Complex) MIXED(cr_prod, multiply, Complex, double) MIXED(cr_quot, trueDivide, Complex, double) MIXED(rc_quot, trueDivide, double, Complex)
template<typename Reference> static Truth nextEntry(JSValue set, ssize* position, Reference* key, ssize* hash)
{
    SetEntry entry;
    return isAnySet(set) ? Truth(as<PySet>(set)->next(*position, entry) && (*key = entry.key, *hash = entry.hash == -1 ? TRY(Py::hash(entry.key)) : entry.hash, true)) : badInternalCall();
}
EXPORT(_PySet_NextEntry, nextEntry<Object>) EXPORT(_PySet_NextEntryRef, nextEntry<New>)
API(_PySet_Update)(JSValue set, JSValue iterable) { return isSet(set) ? as<PySet>(set)->update(iterable) : badInternalCall(); }
API(_PyList_Extend)(AnyList list, JSValue iterable) { return list.isPlain ? noneIf(list->extend(iterable)) : list.call(ID(extend), { iterable }); }
API(_PyTuple_FromPair)(JSValue first, JSValue second) { return tupleOf(first, second); }
API(_PyTuple_FromPairSteal)(Stolen first, Stolen second) { return tupleOf(first, second); }
API(_PyDict_SetItem_KnownHash)(PyDict* dict, JSValue key, JSValue value, ssize hash) { return dict->set(key, hash, value); }
API(_PyDict_GetItemRef_KnownHash)(PyDict* dict, JSValue key, ssize hash, New* result) { return store(result, dict->find(key, hash)); }
API(_PyNamespace_New)(Optional dict) { return newNamespace(dict ? asDict(dict)->copy() : nullptr); }
API(_PyBytes_Find)(const char* text, size_t size, const char* part, size_t partSize, ssize offset) { return TRY_OR(return ~0UL, std::string_view(text, size).find({ part, partSize }) + 1) - 1 + offset; }
API(_PyBytes_ReverseFind)(const char* text, size_t size, const char* part, size_t partSize, ssize offset) { return TRY_OR(return ~0UL, std::string_view(text, size).rfind({ part, partSize }) + 1) - 1 + offset; }
API(_Py_UTF8_Edit_Cost)(JSString* a, JSString* b, ssize limit) -> Size
{
    CString first = TRY(utf8(a)), second = TRY(utf8(b));
    return editDistance(first.view(), second.view(), limit == -1 ? 2 * std::max(first.length(), second.length()) : limit);
}
API(_PyUnicode_TransformDecimalAndSpaceToASCII)(JSValue text) { return isStr(text) ? digitsAndSpacesToASCII(asStr(text)) : badInternalCall(); }
API(_PyUnicode_EqualToASCIIString)(JSString* text, const char* other) -> int { return equalStrings(text, other); }
API(_PyUnicode_AsUTF8NoNUL)(JSString* text, ssize size) -> const char* { return static_cast<ssize>(strlen(TRY(utf8ForC(text, &size)))) == size ? utf8ForC(text) : valueError("embedded null character"); }
API(_PyObject_IsFreed)(CObject* object) -> int
{
    auto isFiller = [](uintptr_t word) { return !word || word == 0xcdcdcdcdcdcdcdcd || word == 0xdddddddddddddddd || word == 0xfdfdfdfdfdfdfdfd; };
    auto bits = std::bit_cast<uintptr_t>(object);
    return isFiller(bits) || (unlessCell(bits) ? isFiller(object->type) : isAddress(bits) && wasFreed(std::bit_cast<JSCell*>(bits)));
}
API(_PyObject_LookupSpecial)(JSValue object, JSString* name) { return lookupSpecial(object, name).value_or(JSValue()); }
API(_PyType_GetDict)(PyType* type) -> Object { return type->dict(); }
API(_PyType_SetVersion)(PyType* type, unsigned version) { type->setVersion(version); }
API(_PyStaticType_GetBuiltins)()
{
    PyList* result = newList({ { ty().object } });
    for (ssize i = 0; i < result->size(); ++i) {
        for (JSValue type : asList(callUnbound(ty().type, ID(__subclasses__), result->at(i)))->span())
            asType(type)->has(StaticBuiltin) && strncmp(asType(type)->name(), "datetime.", 9) && asType(type)->base == result->at(i) && result->append(type);
    }
    return result;
}
EXPORT(_PyObject_GetState, objectGetState) EXPORT(_PySys_GetSizeOf, sizeOf) EXPORT(_PyEval_GetBuiltin, builtin) EXPORT(_PyType_GetSlotWrapperNames, namesOfSlotWrappers) EXPORT(_PyCompile_CleanDoc, cleanDocString)
API(_PyErr_SetKeyError)(JSValue key) { clearError(), keyError(key); }
API(_PyErr_SetLocaleString)(JSValue type, const char* text) { raiseObject(type, decodeLocale(text)); }
PY_EXPORT New _PyErr_FormatFromCause(Object type, const char* format, ...)
{
    CallFromC scope;
    PyException* cause = takeError();
    JSString* message = TRY(WITH_ARGUMENTS(format, formatFromC(format, arguments)));
    return restoreError(cause), raiseFromCause(*type, "%U", message);
}
API(_PyGen_FetchStopIterationValue)(New* result) -> bool { return *result = TRY(takeStopIterationValue()), true; }
API(_PyGen_SetStopIterationValue)(JSValue value) { return raiseStopIteration(value), errorMatches(ty().StopIteration); }
API(_PyTraceback_Add)(const char* function, const char* filename, int line)
{
    ErrorSaver saver;
    addTraceback(TRY_VOID(saver.error), TRY_VOID(strFromC(function)), fsDecode(filename), line);
}
API(_PyImport_SetModule)(JSValue name, JSValue module) { return setItem(rt().modules, name, module); }
API(_PyImport_SetModuleString)(const char* name, JSValue module) -> bool { return setItem(rt().modules, TRY(strFromC(name)), module); }
API(_PyMem_Strdup)(const char* text) { return copyForC(text); }
API(_PyOS_IsMainThread)() -> int { return isMainThread(); }
API(_Py_IsValidFD)(int file) -> int { return fcntl(file, F_GETFD) >= 0; }
API(_Py_normpath)(wchar_t* path, ssize size) -> wchar_t*
{
    Str result(fsDecode(normalizedPath(textOf(TRY(fsEncode(TRY(strFromWide(path, size))))->span()))));
    return *result.visit([&](auto characters) { return characters.size() == 1 && characters[0] == '.' ? path : std::ranges::copy(characters, path).out; }) = 0, path;
}

// Code

struct VariableCounts {
    int total, locals, arguments, positionalOnly, positionalOrKeyword, keywordOnly, varargs, varkeywords, pure, cells, argumentCells, otherCells, hidden, hiddenPure, hiddenCells, free;
    int unbound, globalNames, globals, builtins, unknownGlobals, attributes, unknown;
};
API(_PyCode_GetVarCounts)(PyCode* code, VariableCounts* counts)
{
    int names = code->names->size();
    auto& c = *counts = { .total = code->slotCount() + names, .unbound = names, .unknown = names };
    for (uint8_t kind : code->localKinds->span()) {
        bool isCell = kind & CO_FAST_CELL, isHidden = kind & CO_FAST_HIDDEN, isPositional = kind & CO_FAST_ARG_POS;
        if (++(kind & CO_FAST_FREE ? c.free : c.locals), c.cells += isCell; isPositional || (kind & CO_FAST_ARG_KW))
            ++c.arguments, c.argumentCells += isCell, ++(kind & CO_FAST_ARG_VAR ? isPositional ? c.varargs : c.varkeywords : !isPositional ? c.keywordOnly : kind & CO_FAST_ARG_KW ? c.positionalOrKeyword : c.positionalOnly);
        else if (!(kind & CO_FAST_FREE))
            ++(isCell ? c.otherCells : c.pure), c.hidden += isHidden, (isCell ? c.hiddenCells : c.hiddenPure) += isHidden;
    }
}
PY_EXPORT int _PyCode_SetUnboundVarCounts(void*, PyCode* code, VariableCounts* c, Object globalNames, Object attributeNames, PyDict* globals, PyDict* builtins)
{
    CallFromC scope;
    auto setOf = [](JSValue value, const char* name) { return !value ? newSet() : isSet(value) ? as<PySet>(value) : typeError("expected a set for \"%s\", got %R", name, value); };
    UnboundNames names;
    TRY_OR(return -1, names.count(code, TRY_OR(return -1, setOf(*globalNames, "globalnames")), TRY_OR(return -1, setOf(*attributeNames, "attrnames")), globals, builtins));
    c->globalNames = (c->globals = names.globals) + (c->builtins = names.builtins) + (c->unknownGlobals = names.unknown);
    return c->total += names.duplicates, c->unknown = (c->unbound += names.duplicates) - c->globalNames - (c->attributes = names.attributes), 0;
}
API(_PyCode_VerifyStateless)(void*, PyCode* code, Optional names, Optional globals, Optional builtins)
{
    return names && !isSet(names) ? typeError("expected a set for \"globalnames\", got %R", names) : verifyStateless(code, asOrNull<PySet>(names), asOrNull<PyDict>(globals), asOrNull<PyDict>(builtins));
}
API(_PyCode_ReturnsOnlyNone)(PyCode* code) -> int { return returnsOnlyNone(code); }
API(_PyCode_GetFirstFree)(PyCode* code) { return code->slotCount() - code->freeCount; }
struct AddressRange {
    int start, end, line;
    PyCode* code;
};
API(_PyCode_InitAddressRange)(PyCode* code, AddressRange* range) { return *range = { -1, 0, -1, code }, -1; }
API(_PyCode_CheckLineNumber)(int offset, AddressRange* range) -> int
{
    for (PyCode::Ranges ranges(range->code); ranges.next();) {
        if (offset < ranges.end)
            return (*range = { ranges.start, ranges.end, ranges.position.line, range->code }).line;
    }
    return -1;
}
API(_PyLineTable_NextAddressRange)(AddressRange* range) -> int { return _PyCode_CheckLineNumber_(range->start = range->end, range), range->start < range->end; }

// Data for other interpreters

using SharedData = std::optional<Shared>;
API(_PyXIData_New)() { return new SharedData; }
API(_PyXIData_Release)(SharedData* data) { data->reset(); }
API(_PyXIData_Free)(SharedData* data) { delete data; }
API(_PyXIData_NewObject)(SharedData* data) { return (*data)->restore(); }
API(_PyObject_GetXIData)(void*, JSValue object, int fallsBack, SharedData* data) { return !!(*data = Shared::of(object, fallsBack)); }
#define SHARE_AS(name, ...) EXPORT(name, +[](void*, JSValue object, SharedData* data) { return !!(*data = __VA_ARGS__); })
SHARE_AS(_PyObject_GetXIDataNoFallback, Shared::of(object, false)) SHARE_AS(_PyPickle_GetXIData, Shared::pickled(object)) SHARE_AS(_PyMarshal_GetXIData, Shared::marshalled(object)) SHARE_AS(_PyFunction_GetXIData, Shared::function(object))
SHARE_AS(_PyCode_GetXIData, isCode(object) ? Shared::marshalled(object) : notShareable("expected code object, got %R", object))
SHARE_AS(_PyCode_GetScriptXIData, Shared::script(object, false)) SHARE_AS(_PyCode_GetPureScriptXIData, Shared::script(object, true))

// For the tests, in place of the fields of structures.
API(_PyRuntime_Inspect)(const char* name, Object object) -> uintptr_t
{
    std::string_view what = name;
    auto* code = std::bit_cast<PyCode*>(object);
    auto* runtime = std::bit_cast<Runtime*>(object);
    auto& stack = Thread::currentSingleton().stack();
    auto hasInlineValues = [&] { return typeOf(*object)->has(InlineValues) && !hasMaterializedDict(asObject(*object)); };
    if (auto& config = runtime->config; what == "feature_flags")
        return config.usesMainAllocator << 5 | config.checksExtensions << 8 | config.allowsThreads << 10 | config.allowsDaemonThreads << 11 | config.allowsFork << 15 | config.allowsExec << 16;
    if (what == "clear_context")
        return rt().context.clear(), ++rt().contextVersion, toC(None);
    return what == "depth" ? recursionDepth() : what == "stack_margin" ? stackMargin : what == "c_stack_soft_limit" ? std::bit_cast<uintptr_t>(vm().softStackLimit()) : what == "c_stack_hard_limit" ? std::bit_cast<uintptr_t>(vm().softStackLimit()) - stackMargin
        : what == "c_stack_top" && rt().topOfForeignStack ? rt().topOfForeignStack : what.starts_with("c_stack") ? std::bit_cast<uintptr_t>(what.ends_with("top") ? stack.origin() : stack.end())
        : what == "ceval.own_gil" ? runtime->config.ownsLock : what == "id_refcount" ? runtime->idReferenceCount.load() : what == "next_id" ? nextInterpreterID()
        : what == "co_framesize" ? code->slotCount() + code->stackSize + 10 : what == "co_nlocalsplus" ? code->slotCount() : what == "co_localsplusnames" ? toC(code->localNames.get()) : what == "co_localspluskinds" ? toC(code->localKinds.get())
        : what == "function" ? toC(as<PyFrame>(*object)->function.get()) : what == "inline" ? hasInlineValues() : what == "gc.heap_size" ? asList(callIn(ID(gc), ID(get_objects)))->size()
        : what.starts_with("md_state_") ? hookOfModule(*object, what[9]) : 0;
}

#include "PyCAPIInternals.inc"

} // namespace JSC::Py
