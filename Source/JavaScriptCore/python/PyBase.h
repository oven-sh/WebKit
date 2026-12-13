#pragma once

#include "JSCInlines.h"
#include "JSPromise.h"
#include "MarkedVector.h"
#include "VMInlines.h"
#include <charconv>
#include <complex>
#include <numeric>
#include <ranges>
#include <string>

#include <wtf/ListHashSet.h>
#include <wtf/RecursiveLockAdapter.h>
#include <wtf/Scope.h>
#include <wtf/text/StringBuilder.h>

#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage-in-container"
#pragma clang diagnostic ignored "-Winvalid-offsetof"
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
#pragma clang diagnostic ignored "-Wc23-extensions"

#if CPU(ARM64)
#define PY_MACHINE "aarch64"
#else
#define PY_MACHINE "x86_64"
#endif
#if OS(DARWIN)
#define PY_PLATFORM "darwin"
#define PY_MULTIARCH "darwin"
#elif OS(FREEBSD)
#define PY_PLATFORM "freebsd" STRINGIZE_VALUE_OF(__FreeBSD__)
#define PY_MULTIARCH PY_MACHINE "-freebsd"
#else
#define PY_PLATFORM "linux"
#if defined(__GLIBC__)
#define PY_MULTIARCH PY_MACHINE "-linux-gnu"
#elif OS(ANDROID)
#define PY_MULTIARCH PY_MACHINE "-linux-android"
#else
#define PY_MULTIARCH PY_MACHINE "-linux-musl"
#endif
#endif

namespace JSC::Py {
struct PyInstance;
}
template<> inline constexpr JSC::CellVisitKind JSC::cellVisitKindFor<JSC::Py::PyInstance> = JSC::CellVisitKind::FinalObject;

namespace JSC::Py {

struct AttributeCell;
struct CMemberDef;
struct CObject;
struct CType;
struct CodeMonitoring;
struct Extensions;
struct LinkedCode;
struct MarshalledCode;
struct NativeModule;
struct PyBytes;
struct PyCallee;
struct PyCode;
struct PyDict;
struct PyException;
struct PyFrame;
struct PyFunction;
struct PyList;
struct PyModule;
struct PySet;
struct PyTuple;
struct PyType;
struct Runtime;
struct ValueArray;

using ssize = ptrdiff_t;
constexpr ssize ssizeMax = std::numeric_limits<ssize>::max();
constexpr ssize ssizeMin = std::numeric_limits<ssize>::min();
using Bytes = std::span<const uint8_t>;
using Values = std::span<const JSValue>;
// The collector only looks at the storage of a list that is alive.
struct Items : Values {
    Items(Values values, JSValue owner = { }) : Values(values), owner(owner) { }
    ~Items() { ensureStillAliveHere(owner); }
    JSValue owner;
};
using Complex = std::complex<double>;

// An owned `const char*`, which may be null.
class CString {
public:
    CString() = default;
    CString(const char* text) : m_text(text ? text : ""), m_isNull(!text) { }
    CString(std::string_view text) : m_text(text), m_isNull(false) { }
    CString(std::span<const char> text) : m_text(text.data(), text.size()), m_isNull(false) { }
    CString(std::string&& text) : m_text(WTF::move(text)), m_isNull(false) { }
    const char* data() const { return m_isNull ? nullptr : m_text.c_str(); }
    operator const char*() const { return data(); }
    size_t length() const { return m_text.size(); }
    bool isNull() const { return m_isNull; }
    std::span<const char> span() const { return m_text; }
    std::string_view view() const { return m_text; }
    bool operator==(const char* other) const { return !m_isNull && m_text == other; }
    bool operator==(const CString& other) const = default;

private:
    std::string m_text;
    bool m_isNull { true };
};

// nullopt: an exception is pending. The empty value: not found.
using Maybe = std::optional<JSValue>;
using Truth = std::optional<bool>;
using Size = std::optional<ssize>;

constexpr JSValue None { JSValue::JSUndefined };
constexpr JSValue True { JSValue::JSTrue };
constexpr JSValue False { JSValue::JSFalse };
inline bool isNone(JSValue value) { return value.isUndefinedOrNull(); }
inline JSValue orNone(JSValue value) { return value ? value : None; }
inline JSValue unlessNone(JSValue value) { return isNone(value) ? JSValue() : value; }

// What raising returns: the "exception pending" value of any result type.
struct Failure {
    operator JSValue() const { return { }; }
    template<std::same_as<bool> T> operator T() const { return false; }
    operator std::nullptr_t() const { return nullptr; }
    template<typename T> operator T*() const { return nullptr; }
    template<typename T> operator std::optional<T>() { return std::nullopt; }
    operator Maybe() { return std::nullopt; } // These two have to be preferred to the converting constructor of std::optional.
    operator Truth() { return std::nullopt; }

};

template<typename T> ALWAYS_INLINE T unwrap(T&& value) { return WTF::move(value); }
template<typename T> ALWAYS_INLINE T unwrap(std::optional<T>&& value) { return WTF::move(*value); }

// The references that native code has got.
struct Pool {
    JSCell** cells;
    unsigned size, capacity;
    unsigned base; // Of the running native code.
    unsigned work; // How many of the following it has put aside.
    uintptr_t *firstToRelease, *endOfWork, *limitOfWork;
};
extern constinit thread_local Pool pool __attribute__((tls_model("local-exec"))); // Empty while the thread does not hold the lock.
void shrinkPool(unsigned size);
void shrinkPool(unsigned size, JSValue kept);
ALWAYS_INLINE void drainPool(unsigned size = pool.base) { pool.size > size ? shrinkPool(size) : void(); }
template<typename T> constexpr bool holdsNothing = std::is_scalar_v<T> || std::same_as<T, CString> || std::same_as<T, std::string> || std::same_as<T, Complex>;
template<typename T> constexpr bool holdsNothing<std::optional<T>> = holdsNothing<T> && !std::is_pointer_v<T>;
template<typename T> requires(!std::is_pointer_v<T>) ALWAYS_INLINE void tidy(unsigned size, const T&) { holdsNothing<T> ? drainPool(size) : void(); }
ALWAYS_INLINE void tidy(unsigned, const void*) { }
ALWAYS_INLINE void tidy(unsigned size, JSString*) { drainPool(size); }
ALWAYS_INLINE void tidy(unsigned size, JSValue result) { pool.size > size && (pool.size > size + 1 || JSValue(pool.cells[size]) != result) ? shrinkPool(size, result) : void(); }
ALWAYS_INLINE void tidy(unsigned size, const JSCell* result) { tidy(size, JSValue(result)); }
ALWAYS_INLINE void tidy(unsigned size, const Maybe& result) { tidy(size, result.value_or(JSValue())); }

// These let go of what the expression has got, except for its value.
#define TRY_OR(otherwise, ...) ({ unsigned tryMark = ::JSC::Py::pool.size; auto tryResult = (__VA_ARGS__); ::JSC::Py::tidy(tryMark, tryResult); if (!tryResult) [[unlikely]] otherwise; ::JSC::Py::unwrap(WTF::move(tryResult)); })
#define TRY(...) TRY_OR(return { }, __VA_ARGS__)
#define TRY_VOID(...) TRY_OR(return, __VA_ARGS__)
#define SUCCEEDS(...) ({ unsigned testMark = ::JSC::Py::pool.size; bool testResult = !!(__VA_ARGS__); ::JSC::Py::drainPool(testMark); testResult; })
// A loop that lets go of what each round has got.
template<typename Range> struct tidily {
    struct Iterator {
        decltype(auto) operator*() { return *inner; }
        void operator++() { drainPool(mark), ++inner; }
        bool operator!=(const auto& end) { return inner != end; }
        decltype(std::declval<Range&>().begin()) inner;
        unsigned mark { pool.size };
    };
    Iterator begin() { return { range.begin() }; }
    auto end() { return range.end(); }
    Range range;
};
template<typename Range> tidily(Range&&) -> tidily<Range>;
// For an expression that leaves something in a variable.
#define TRY_KEEPING_OR(otherwise, ...) ({ auto tryResult = (__VA_ARGS__); if (!tryResult) [[unlikely]] otherwise; ::JSC::Py::unwrap(WTF::move(tryResult)); })
#define TRY_KEEPING(...) TRY_KEEPING_OR(return { }, __VA_ARGS__)

extern constinit thread_local Runtime* currentRuntime __attribute__((tls_model("local-exec")));
extern constinit thread_local VM* currentVM __attribute__((tls_model("local-exec")));
ALWAYS_INLINE Runtime& rt() { return *currentRuntime; }
ALWAYS_INLINE VM& vm() { return *currentVM; }
inline JSGlobalObject* global();

enum CompareOp : int { LT, LE, EQ, NE, GT, GE };
inline CompareOp swapped(CompareOp op) { return op == EQ || op == NE ? op : static_cast<CompareOp>(op ^ 4); }
template<typename T> bool compareWith(CompareOp op, T a, T b)
{
    switch (op) {
    case LT: return a < b;
    case LE: return a <= b;
    case EQ: return a == b;
    case NE: return a != b;
    case GT: return a > b;
    default: return a >= b;
    }
}

enum CodeFlag : int {
    CO_OPTIMIZED = 0x1, CO_NEWLOCALS = 0x2, CO_VARARGS = 0x4, CO_VARKEYWORDS = 0x8, CO_NESTED = 0x10, CO_GENERATOR = 0x20, CO_COROUTINE = 0x80, CO_ITERABLE_COROUTINE = 0x100,
    CO_ASYNC_GENERATOR = 0x200, CO_FUTURE_BARRY_AS_BDFL = 0x400000, CO_FUTURE_ANNOTATIONS = 0x1000000, CO_NO_MONITORING_EVENTS = 0x2000000, CO_HAS_DOCSTRING = 0x4000000, CO_METHOD = 0x8000000,
    PyCF_MASK = 0x1fe0000, PyCF_SOURCE_IS_UTF8 = 0x100, PyCF_DONT_IMPLY_DEDENT = 0x200, PyCF_ONLY_AST = 0x400, PyCF_IGNORE_COOKIE = 0x800, PyCF_TYPE_COMMENTS = 0x1000,
    PyCF_ALLOW_TOP_LEVEL_AWAIT = 0x2000, PyCF_ALLOW_INCOMPLETE_INPUT = 0x4000, PyCF_OPTIMIZED_AST = 0x8400, PyCF_COMPILE_MASK = 0xf600,
    PyCF_SOURCE_IS_FILE = 0x10000000, PyCF_AWAIT_RESULT = 0x20000000,
};
struct CompilerFlags {
    int bits { 0 };
    int featureVersion { 15 };
};

// Keyword values follow the positional ones.
struct Args {
    Args() = default;
    Args(Values values) : values(values.data()), count(values.size()) { }
    Args(std::initializer_list<JSValue> list) : values(std::data(list)), count(list.size()) { }
    Args(const JSValue* values, ssize count, PyTuple* keywords) : values(values), count(count), keywords(keywords) { }
    ssize size() const { return count; }
    bool isEmpty() const { return !count && !keywords; }
    JSValue operator[](ssize i) const { ASSERT(i < count); return values[i]; }
    JSValue get(ssize i) const { return i < count ? values[i] : JSValue(); }
    Values positional() const { return { values, static_cast<size_t>(count) }; }
    Args dropFirst(ssize n = 1) const { return { values + n, count - n, keywords }; }
    Args onlyKeywords() const { return dropFirst(count); }
    inline ssize keywordCount() const;
    inline JSString* keywordName(ssize) const;
    JSValue keywordValue(ssize i) const { return values[count + i]; }
    JSValue keyword(JSString* name) const;
    PyDict* keywordsAsDict() const;
    inline bool checkKeywords() const; // What gets its arguments as a tuple and a dict in the reference implementation takes any keys.
    Values all() const { return { values, static_cast<size_t>(count + keywordCount()) }; }

    const JSValue* values { nullptr };
    ssize count { 0 };
    PyTuple* keywords { nullptr }; // Null if there are none.
};

ALWAYS_INLINE void FieldOffset::writeBarrier(JSCell* cell, JSValue value) { vm().writeBarrier(cell, value); }

template<typename T> constexpr const ClassInfo* parentClassInfo = T::info();
template<> inline constexpr const ClassInfo* parentClassInfo<JSCell> = nullptr;
#define DECLARE(Class) template<> inline constexpr bool mayCountReferences<Class*> = false;
DECLARE(AttributeCell) DECLARE(CodeMonitoring) DECLARE(JSString) DECLARE(LinkedCode) DECLARE(MarshalledCode) DECLARE(PyCallee) DECLARE(Structure) DECLARE(ValueArray)
#undef DECLARE

struct ReferenceVisitor {
    ALWAYS_INLINE void operator()(JSValue value)
    {
        uint8_t* life = reinterpret_cast<uint8_t*>(JSValue::encode(value)) + JSCell::typeInfoFlagsOffset();
        if (value.isCell() && value && (*life & CountsReferences))
            *life >= releasesFrom ? void(*life -= OneReference) : function(*this, value);
        else if (wantsAll && value)
            function(*this, value);
    }
    ALWAYS_INLINE void operator()(auto& first, auto&... rest) requires (sizeof...(rest) > 0) { (*this)(JSValue(first)), (*this)(rest...); }
    void properties(JSObject*);
    void (*function)(ReferenceVisitor&, JSValue);
    bool wantsAll;
    unsigned releasesFrom { UINT_MAX }; // Without calling the function.
    bool traverses { false };
    bool isForPrograms { false };
    bool releases { false };
};
template<typename T> concept HasOwnOrder = requires(T cell, ReferenceVisitor& visitor) { cell.visitAllReferences(visitor); };
template<typename T> void visitReferences(JSCell* cell, ReferenceVisitor& visitor)
{
    T* object = static_cast<T*>(cell);
    if constexpr (HasOwnOrder<T>)
        return object->visitAllReferences(visitor);
    if constexpr (requires { requires std::same_as<typename T::FieldOwner, T>; })
        T::forEachField(object, [&]<typename Field>(Field& field) { Field::isVisible && !(requires { Field::isUntraversed; } && visitor.traverses) ? visitor(*reinterpret_cast<JSValue*>(&field)) : void(); });
    if constexpr (requires { requires std::same_as<decltype(&T::visitMoreReferences), void (T::*)(ReferenceVisitor&)>; })
        object->visitMoreReferences(visitor);
    if constexpr (requires { T::Base::cellName; })
        visitReferences<typename T::Base>(cell, visitor);
}
// A class may define `void visitMoreReferences(ReferenceVisitor&)` or else `void visitAllReferences(ReferenceVisitor&)`, `void willDie()` to let go of what is not memory, `void clearBeforeWeakRefs()`, and `bool needsFinalizing()` if that or tp_finalize often has nothing to do.
struct PyClassInfo : ClassInfo {
    void (*visitReferences)(JSCell*, ReferenceVisitor&);
    void (*willDie)(JSCell*);
    void (*clearBeforeWeakRefs)(JSCell*);
    bool (*needsFinalizing)(JSCell*);
    bool visitsProperties;
};

template<typename T> constexpr void (*willDieOf)(JSCell*) = nullptr;
template<typename T> requires requires(T cell) { cell.willDie(); } constexpr void (*willDieOf<T>)(JSCell*) = [](JSCell* cell) { static_cast<T*>(cell)->willDie(); };
template<typename T> constexpr void (*clearBeforeWeakRefsOf)(JSCell*) = nullptr;
template<typename T> requires requires(T cell) { cell.clearBeforeWeakRefs(); } constexpr void (*clearBeforeWeakRefsOf<T>)(JSCell*) = [](JSCell* cell) { static_cast<T*>(cell)->clearBeforeWeakRefs(); };
template<typename T> constexpr bool (*needsFinalizingOf)(JSCell*) = nullptr;
template<typename T> requires requires(T cell) { cell.needsFinalizing(); } constexpr bool (*needsFinalizingOf<T>)(JSCell*) = [](JSCell* cell) { return static_cast<T*>(cell)->needsFinalizing(); };
template<typename T> struct ClassInfoOf { static const PyClassInfo info; };
template<typename T> constinit const PyClassInfo ClassInfoOf<T>::info = { { T::cellName, parentClassInfo<typename T::Base>, nullptr, nullptr, CREATE_METHOD_TABLE(T) }, visitReferences<T>, willDieOf<T>, clearBeforeWeakRefsOf<T>, needsFinalizingOf<T>, HasOwnOrder<T> || requires { T::visitsProperties; } };
struct LazySlot { unsigned index { 0 }; };
template<typename T> inline constinit LazySlot isoSubspaceSlotOf;
GCClient::IsoSubspace* isoSubspace(LazySlot&, const ClassInfo*);
GCClient::IsoSubspace* isoSubspace(const ClassInfo*, unsigned size);

template<typename T, typename Visitor> void visitCell(JSCell* cell, Visitor& visitor)
{
    T* object = static_cast<T*>(cell);
    T::Base::visitChildren(cell, visitor);
    if constexpr (requires { requires std::same_as<typename T::FieldOwner, T>; })
        visitor.appendValues(T::firstField(object), T::fieldCount(nullptr));
    if constexpr (requires { requires std::same_as<decltype(&T::template visitMore<Visitor>), void (T::*)(Visitor&)>; })
        object->visitMore(visitor);
}

// Define `template<typename Visitor> void visitMore(Visitor&)` for references that are not PY_FIELDS.
#define PY_CELL(name, base) \
    using Self = name; \
    using Base = base; \
    using Base::Base; \
    static constexpr ASCIILiteral cellName = #name ""_s; \
    friend struct ClassInfoOf<Self>; \
    static constexpr const ClassInfo* info() { return &ClassInfoOf<Self>::info; } \
    static void destroy(JSCell* cell) { static_cast<Self*>(cell)->~name(); } \
    static void visitChildren(JSCell* cell, SlotVisitor& visitor) { visitCell<Self>(cell, visitor); } \
    static void visitChildren(JSCell* cell, AbstractSlotVisitor& visitor) { visitCell<Self>(cell, visitor); } \
    template<typename T, SubspaceAccess> static auto* subspaceFor(VM& vm) \
    { \
        if constexpr (std::is_trivially_destructible_v<T>) \
            return &vm.cellSpace(); \
        else \
            return isoSubspace(isoSubspaceSlotOf<T>, T::info()); \
    }

// How JavaScript sees any Python object. See PyInterop.cpp.
struct JSView {
    static CallData getCallData(JSCell*);
    static CallData getConstructData(JSCell*);
    static bool getOwnPropertySlot(JSObject*, JSGlobalObject*, PropertyName, PropertySlot&);
    static bool getOwnPropertySlotByIndex(JSObject*, JSGlobalObject*, unsigned, PropertySlot&);
    static bool put(JSCell*, JSGlobalObject*, PropertyName, JSValue, PutPropertySlot&);
    static bool putByIndex(JSCell*, JSGlobalObject*, unsigned, JSValue, bool shouldThrow);
    static bool deleteProperty(JSCell*, JSGlobalObject*, PropertyName, DeletePropertySlot&);
    static bool deletePropertyByIndex(JSCell*, JSGlobalObject*, unsigned);
    static bool defineOwnProperty(JSObject*, JSGlobalObject*, PropertyName, const PropertyDescriptor&, bool shouldThrow);
    static void getOwnPropertyNames(JSObject*, JSGlobalObject*, PropertyNameArrayBuilder&, DontEnumPropertiesMode);
    static bool customHasInstance(JSObject*, JSGlobalObject*, JSValue);
    static bool preventExtensions(JSObject*, JSGlobalObject*);
    static bool setPrototype(JSObject*, JSGlobalObject*, JSValue, bool shouldThrow);
    static JSValue getPrototype(JSObject*, JSGlobalObject*);
    static constexpr unsigned structureFlags = IsPythonObject | OverridesGetCallData | OverridesGetOwnPropertySlot | OverridesGetPrototype | OverridesGetOwnPropertyNames | OverridesGetOwnSpecialPropertyNames | OverridesPut
        | ImplementsHasInstance | InterceptsGetOwnPropertySlotByIndexEvenWhenLengthIsNotZero | GetOwnPropertySlotIsImpureForPropertyAbsence | ProhibitsPropertyCaching;
};

// The root of each layout family: the JSC class, with the methods of JSView.
template<typename JSClass, JSType type>
struct PyObjectOn : JSClass {
    using JSClass::JSClass;
    static constexpr JSType exactJSType = type;
    static constexpr JSType derivedJSType = type;
    static constexpr IndexingType initialIndexingType = NonArray;
#define PY_FORWARD(method) template<typename... Arguments> static auto method(Arguments... arguments) { return JSView::method(arguments...); }
    PY_FORWARD(getCallData) PY_FORWARD(getConstructData) PY_FORWARD(getOwnPropertySlot) PY_FORWARD(getOwnPropertySlotByIndex) PY_FORWARD(put) PY_FORWARD(putByIndex) PY_FORWARD(deleteProperty)
    PY_FORWARD(deletePropertyByIndex) PY_FORWARD(defineOwnProperty) PY_FORWARD(getOwnPropertyNames) PY_FORWARD(customHasInstance) PY_FORWARD(preventExtensions)
    PY_FORWARD(setPrototype) PY_FORWARD(getPrototype)
#undef PY_FORWARD
    static void getOwnSpecialPropertyNames(JSObject*, JSGlobalObject*, PropertyNameArrayBuilder&, DontEnumPropertiesMode) { }
};

struct PyObject : PyObjectOn<JSObjectWithButterfly, PyObjectType> {
    PY_CELL(PyObject, PyObjectOn)
    PyObject(VM& vm, Structure* structure) : Base(vm, structure) { }
};

// What C knows by another address.
struct PyStandIn : PyObject {
    PY_CELL(PyStandIn, PyObject)
    static constexpr JSType exactJSType = PyStandInType;
    CObject* forC { nullptr };
};

template<> inline constexpr const ClassInfo* parentClassInfo<PyObjectOn<JSFunction, PyCallableType>> = JSCallee::info();

// Anything that op_call should link to. Without an executable of its own it goes through tp_call.
struct PyCallable : PyObjectOn<JSFunction, PyCallableType> {
    PY_CELL(PyCallable, PyObjectOn)
    inline PyCallable(VM&, Structure*);
    PyCallable(VM& vm, Structure* structure, NativeExecutable* executable) : Base(vm, executable, global(), structure) { }
    PyCallable(VM& vm, Structure* structure, FunctionExecutable* executable) : Base(vm, executable, global(), structure) { }
};

// The callee of every Python frame.
struct PyCallee : PyCallable {
    PY_CELL(PyCallee, PyCallable)
    PY_FIELDS(Unowned<PyTuple*>, closure, Unowned<PyFunction*>, function, LinkedCode*, linked)
    void setExecutable(ExecutableBase*);
};

// Slots. The high bit marks a function of an extension module, which follows the conventions of the C API.
template<typename> class Slot;
template<typename Result, typename... Parameters> Result callExtensionSlot(void*, Parameters...);
inline JSValue noted(JSValue);
template<typename Result, typename... Parameters>
class Slot<Result(Parameters...)> {
public:
    using Function = Result (*)(Parameters...);
    using ResultType = Result;
    Slot() = default;
    Slot(Function function) : m_bits(std::bit_cast<intptr_t>(function)) { }
    Slot(std::nullptr_t) { }
    explicit operator bool() const { return m_bits; }
    bool isExtension() const { return m_bits < 0; }
    friend bool operator==(Slot, Slot) = default;
    ALWAYS_INLINE Result operator()(Parameters... arguments) const
    {
        if (m_bits < 0) [[unlikely]]
            return callExtensionSlot<Result, Parameters...>(std::bit_cast<void*>(m_bits & std::numeric_limits<intptr_t>::max()), arguments...);
        if constexpr (std::is_void_v<Result> || (std::same_as<Parameters, JSValue&> || ...))
            return std::bit_cast<Function>(m_bits)(arguments...);
        else {
            unsigned mark = pool.size;
            Result result = std::bit_cast<Function>(m_bits)(arguments...);
            if constexpr (std::same_as<Result, JSValue>) {
                if (pool.size == mark)
                    return noted(result);
            }
            return tidy(mark, result), result;
        }
    }

private:
    intptr_t m_bits { 0 };
};

struct Buffer;
using UnarySlot = Slot<JSValue(JSValue)>;
using BinarySlot = Slot<JSValue(JSValue, JSValue)>;
using TernarySlot = Slot<JSValue(JSValue, JSValue, JSValue)>;
using SizeSlot = Slot<Size(JSValue)>;
using IndexSlot = Slot<JSValue(JSValue, ssize)>;
using StoreSlot = Slot<bool(JSValue, JSValue, JSValue)>; // An empty value deletes.

#define FOR_EACH_PY_SLOT(macro) \
    macro(tp_repr, UnarySlot) macro(tp_str, UnarySlot) macro(tp_hash, SizeSlot) macro(tp_call, Slot<JSValue(JSValue, const Args&)>) \
    macro(tp_getattro, BinarySlot) macro(tp_setattro, StoreSlot) macro(tp_richcompare, Slot<JSValue(JSValue, JSValue, CompareOp)>) \
    macro(tp_iter, UnarySlot) macro(tp_iternext, UnarySlot) macro(tp_descr_get, TernarySlot) macro(tp_descr_set, StoreSlot) \
    macro(tp_init, Slot<bool(JSValue, const Args&)>) macro(tp_new, Slot<JSValue(PyType*, const Args&)>) macro(tp_finalize, Slot<void(JSValue)>) \
    macro(tp_vectorcall, Slot<JSValue(PyType*, const Args&)>) /* Replaces tp_new and tp_init when exactly this type is called. */ \
    macro(bf_getbuffer, Slot<bool(JSValue, Buffer&, int)>) macro(bf_releasebuffer, Slot<void(JSValue, Buffer&)>) \
    macro(am_await, UnarySlot) macro(am_aiter, UnarySlot) macro(am_anext, UnarySlot) \
    macro(nb_add, BinarySlot) macro(nb_subtract, BinarySlot) macro(nb_multiply, BinarySlot) macro(nb_remainder, BinarySlot) macro(nb_divmod, BinarySlot) macro(nb_power, TernarySlot) \
    macro(nb_negative, UnarySlot) macro(nb_positive, UnarySlot) macro(nb_absolute, UnarySlot) macro(nb_bool, Slot<Truth(JSValue)>) macro(nb_invert, UnarySlot) \
    macro(nb_lshift, BinarySlot) macro(nb_rshift, BinarySlot) macro(nb_and, BinarySlot) macro(nb_xor, BinarySlot) macro(nb_or, BinarySlot) macro(nb_int, UnarySlot) macro(nb_float, UnarySlot) \
    macro(nb_inplace_add, BinarySlot) macro(nb_inplace_subtract, BinarySlot) macro(nb_inplace_multiply, BinarySlot) macro(nb_inplace_remainder, BinarySlot) macro(nb_inplace_power, TernarySlot) \
    macro(nb_inplace_lshift, BinarySlot) macro(nb_inplace_rshift, BinarySlot) macro(nb_inplace_and, BinarySlot) macro(nb_inplace_xor, BinarySlot) macro(nb_inplace_or, BinarySlot) \
    macro(nb_floor_divide, BinarySlot) macro(nb_true_divide, BinarySlot) macro(nb_inplace_floor_divide, BinarySlot) macro(nb_inplace_true_divide, BinarySlot) macro(nb_index, UnarySlot) \
    macro(nb_matrix_multiply, BinarySlot) macro(nb_inplace_matrix_multiply, BinarySlot) \
    macro(mp_length, SizeSlot) macro(mp_subscript, BinarySlot) macro(mp_ass_subscript, StoreSlot) \
    macro(sq_length, SizeSlot) macro(sq_concat, BinarySlot) macro(sq_repeat, IndexSlot) macro(sq_item, IndexSlot) macro(sq_ass_item, Slot<bool(JSValue, ssize, JSValue)>) \
    macro(sq_contains, Slot<Truth(JSValue, JSValue)>) macro(sq_inplace_concat, BinarySlot) macro(sq_inplace_repeat, IndexSlot)

struct Slots {
#define DECLARE(name, ...) __VA_ARGS__ name;
    FOR_EACH_PY_SLOT(DECLARE)
#undef DECLARE
};

enum class SlotID : uint8_t {
#define DECLARE(name, ...) name,
    FOR_EACH_PY_SLOT(DECLARE)
#undef DECLARE
};
constexpr unsigned numberOfSlots = sizeof(Slots) / sizeof(void*);

} // namespace JSC::Py
