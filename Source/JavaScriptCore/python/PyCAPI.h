#pragma once

#include "PyCode.h"
#include <cfenv>
#include <cstdarg>

// The stable ABI with opaque objects (abi3t), and what the adapted headers need for the rest of the API. A PyObject* is a JSValue, or points to a CObject.

#pragma clang diagnostic ignored "-Wreturn-type-c-linkage"
#pragma clang diagnostic ignored "-Wmissing-prototypes"
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#define PY_EXPORT extern "C" __attribute__((visibility("default"), used))
#define VARIABLE(type, name, ...) extern "C" { __attribute__((visibility("default"), used)) constinit type name = __VA_ARGS__; }

extern "C" int Py_UTF8Mode;

namespace JSC::Py {

// The head of what is not in the heap: types, and what C has allocated.
struct CObject {
    // No StructureID has the first bit. The rest is a cell, or the index of a symbol, which every interpreter has a value for.
    enum : uintptr_t { IsNoCell = 2, IsSymbol = 4, IsBeingWritten = 1, Static = IsNoCell, Fresh = IsNoCell | 8 };
    uintptr_t word;
    uintptr_t type;
};
enum { NoneSymbol, FalseSymbol, TrueSymbol, EllipsisSymbol, NotImplementedSymbol, UTCSymbol };
JSValue bindToSymbol(JSValue standIn, unsigned index);

// What C has been given of a string.
struct TextForC {
    void didChange(char32_t newLimit) { free(utf8.data()), free(copy), *this = { { }, nullptr, newLimit, draft }; }
    void didDie() { free(draft), didChange(0); }
    std::span<char> utf8;
    void* copy { nullptr }; // With the characters of the width that C expects.
    char32_t limit { 0 }; // Of what may be written to it.
    struct Draft* draft { nullptr };
    RefPtr<StringImpl> impl { };
};
struct Extensions {
    Vector<JSValue> symbols;
    Vector<PyType*> staleTypes, typesOfModule, provisionalTypes;
    bool isRunningModule { false };
    JSCell* lastPlainTuple { nullptr };
    uintptr_t onlyKnownToC { 0 }, declaredDead { 0 };
    std::pair<uintptr_t, ssize> lastCounted; // With the references that C does not have.
    bool isAllocating { false }, hasNews { false };
    Vector<JSCell*> unannounced;
    UncheckedKeyHashSet<JSCell*> announcedAtoms;
    // The references that C owns. Most are gone before they get into the table.
    JSCell* log[256];
    unsigned logSize { 0 };
    UncheckedKeyHashMap<JSCell*, ssize> counts;
    Vector<JSCell*> newlyCounted;
    HeapVersion lastFullVisit { 0 };
    UncheckedKeyHashSet<JSCell*> untracked;
    JSObject* beingDeallocated { nullptr };
    PyType* nextToDeallocate { nullptr };
    UncheckedKeyHashMap<const ClassInfo*, PyType*> typesOfRemains;
    UncheckedKeyHashMap<const TypeSpec*, CMemberDef*> members;
    UncheckedKeyHashMap<std::pair<void*, PyType*>, struct NativeMethodDef*> methods;
    UncheckedKeyHashMap<JSCell*, TextForC> texts;
    Vector<JSCell*> newTexts;
    UncheckedKeyHashSet<JSCell*> immortals;
    void* watchers[numberOfWatchedKinds][8] { };
    UncheckedKeyHashMap<JSCell*, uint8_t> watched;
    UncheckedKeyHashMap<JSCell*, Vector<void*>> extras; // Of code objects.
    Vector<void*> freeFunctionsOfExtras;
    size_t extraBytes { 0 }; // Of the next object.
    const char* packageContext { nullptr };
    bool trustsDefinitions { true };
};
inline Extensions& ext() { return *rt().extensions; }

JSValue valueOf(CObject*);
uintptr_t addressOf(JSCell*);
void tellNews();
void announceNewObjects();
void announceBirth(JSCell*);
void announceDeath(JSCell*);
bool wasFreed(JSCell*);
uintptr_t hookOfModule(JSValue, char firstLetter);
void finishDraft(CObject*);
void takeBackCopies();
ALWAYS_INLINE void didRunC() { rt().life.debts.copied ? takeBackCopies() : void(); }
ALWAYS_INLINE void willReturnToC() { ext().hasNews ? tellNews() : void(); }
ALWAYS_INLINE bool isAddress(uintptr_t bits) { return bits && !(bits & JSValue::NotCellMask); }
ALWAYS_INLINE CObject* unlessCell(uintptr_t bits) { return isAddress(bits) && (std::bit_cast<CObject*>(bits)->word & CObject::IsNoCell) ? std::bit_cast<CObject*>(bits) : nullptr; }
ALWAYS_INLINE JSValue fromC(uintptr_t bits) { return unlessCell(bits) ? valueOf(unlessCell(bits)) : JSValue::decode(bits); }
ALWAYS_INLINE uintptr_t toC(JSValue value) { return value && (hasJSType(value, PyCallableType, PyStandInType) || mayBeForeignClass(value) || hasJSType(value, ProxyObjectType)) ? addressOf(value.asCell()) : JSValue::encode(value.isNull() ? None : value); }

// C asks whether it has the only reference.
inline PyBytes* newBytesToFill(ssize size)
{
    PyBytes* result = TRY(newBytes(size));
    return size ? lifeOf(result) = Life::newborn, noteNew(result) : result;
}
bool isOwnedByC(JSValue);
enum class Surrender { Returned, Dropped, Stolen };
bool decRefSlow(JSCell*, Surrender);
void leaveToC(JSValue item);
ALWAYS_INLINE bool isCounted(uintptr_t bits) { return unlessCell(bits) ? !(unlessCell(bits)->word & CObject::IsSymbol) && unlessCell(bits)->word != CObject::Static : isAddress(bits); }
ALWAYS_INLINE uintptr_t incRef(uintptr_t bits)
{
    if (auto& state = ext(); isCounted(bits)) {
        JSCell* cell = fromC(bits).asCell();
        if (state.logSize == std::size(state.log)) [[unlikely]]
            countReferencesFromC();
        retain(state.log[state.logSize++] = cell);
    }
    return bits;
}
ALWAYS_INLINE JSValue decRef(uintptr_t bits, Surrender surrender = Surrender::Returned)
{
    JSValue value = fromC(bits);
    if (!isCounted(bits))
        return value;
    auto& state = ext();
    return (state.logSize && state.log[state.logSize - 1] == value.asCell() ? state.logSize-- : decRefSlow(value.asCell(), surrender)) ? noteOwned(value) : value;
}

// A borrowed reference.
struct Object {
    Object() = default;
    Object(JSValue value) : bits(toC(value)) { }
    Object(JSCell* cell) : bits(toC(cell)) { }
    Object(Failure) { }
    JSValue operator*() const { return fromC(bits); }
    uintptr_t bits { 0 };
};
// A reference that C owns.
struct New {
    New() = default;
    New(JSValue value) : bits(incRef(toC(value))) { }
    New(JSCell* cell) : New(JSValue(cell)) { }
    New(Failure) { }
    JSValue operator*() const { return fromC(bits); }
    JSValue take() { return decRef(std::exchange(bits, 0)); }
    uintptr_t bits { 0 };
};
struct Optional : JSValue { }; // A parameter that may be null.
struct Stolen : JSValue { }; // Likewise.
inline Truth store(New* result, Maybe value) { return *result = value.value_or(JSValue()), value.transform([](JSValue value) { return !!value; }); }

// An array of values for C, or from C.
template<typename To> struct Translated {
    Translated(const auto& values)
        : buffer(values.size() + 1)
    {
        To* data = values.size() > inlineCount && std::same_as<To, JSValue> ? reinterpret_cast<To*>(ValueArray::create(values.size())->data()) : buffer.begin() + 1; // The callee may borrow the slot in front.
        for (items = data; auto value : values) {
            if constexpr (std::same_as<To, JSValue>)
                *data++ = *value;
            else
                *data++ = value;
        }
    }
    static constexpr size_t inlineCount = 11;
    Vector<To, inlineCount + 1> buffer;
    To* items;
};

struct AnyList : JSValue {
    PyList* operator->() { return asList(*this); }
    JSValue call(JSString* name, const Args& args = { }) { return applyWithSelf(ty().list->lookup(name), *this, args); }
    bool isPlain;
};

Failure nullArgument();
Failure badArgument();
template<typename T> ALWAYS_INLINE bool convertFromC(uintptr_t bits, T& result)
{
    if constexpr (std::same_as<T, Stolen>)
        result = { decRef(bits, Surrender::Stolen) };
    else if constexpr (std::same_as<T, Optional>)
        result = { fromC(bits) };
    else if constexpr (std::same_as<T, JSValue>)
        return (result = fromC(bits)) || nullArgument();
    else if constexpr (std::same_as<T, AnyList>)
        return (bits && ((result = { fromC(bits), isList(fromC(bits)) }).isPlain || isArrayLike(result))) || badInternalCall();
    else if constexpr (std::same_as<T, JSString*>)
        return bits && isStr(fromC(bits)) ? !!(result = asStr(fromC(bits))) : badArgument();
    else if constexpr (std::same_as<T, StrObject>)
        return (bits && isStr(result.value = fromC(bits))) || badArgument();
    else if constexpr (std::same_as<T, PyType*>)
        result = (bits && (mayBeForeignClass(fromC(bits)) || hasJSType(fromC(bits), ProxyObjectType)) ? typeBehind(fromC(bits).asCell()) : nullptr) ?: std::bit_cast<T>(fromC(bits));
    else if constexpr (std::same_as<T, PyException*> || std::same_as<T, PyUnicodeError*> || std::same_as<T, JSObject*>)
        result = std::bit_cast<T>(fromC(bits));
    else if constexpr (std::convertible_to<T, JSCell*>) {
        result = std::bit_cast<T>(bits);
        if (PyType* type = typeFor<std::remove_pointer_t<T>>(); !bits || (!isInstanceOf(fromC(bits), type) && !((result = std::bit_cast<T>(selfForNativeCode(fromC(bits)))), isInstanceOf(std::bit_cast<JSValue>(result), type)))) [[unlikely]]
            return std::same_as<T, PyModule*> ? badArgument() : std::same_as<T, PyBytes*> && bits ? typeError("expected bytes, %.200s found", fromC(bits)) : badInternalCall();
    } else if constexpr (std::is_pointer_v<T> || std::is_class_v<T>)
        result = std::bit_cast<T>(bits);
    else
        result = static_cast<T>(bits);
    return true;
}
ALWAYS_INLINE uintptr_t convertToC(bool success) { return success - 1LL; }
ALWAYS_INLINE uintptr_t convertToC(Failure) { return 0; }
ALWAYS_INLINE uintptr_t convertToC(Object borrowed) { return borrowed.bits; }
ALWAYS_INLINE uintptr_t convertToC(JSValue value) { return New(value).bits; }
template<std::integral T> ALWAYS_INLINE uintptr_t convertToC(T value) { return value; }
template<std::integral T> ALWAYS_INLINE uintptr_t convertToC(std::optional<T> value) { return value ? static_cast<uintptr_t>(*value) : -1; }
template<typename T> ALWAYS_INLINE uintptr_t convertToC(T* value)
{
    if constexpr (std::convertible_to<T*, JSCell*>)
        return New(value).bits;
    else
        return std::bit_cast<uintptr_t>(value);
}
inline void forgetWhatOnlyCKnows() { currentRuntime && rt().extensions && (ext().onlyKnownToC = 0); }
// Handling values raises "invalid operation" for reasons that do not concern C.
struct FloatStatus {
    ALWAYS_INLINE ~FloatStatus() { restores && fetestexcept(FE_INVALID) && feclearexcept(FE_INVALID); }
    ALWAYS_INLINE uintptr_t returning(JSValue value) { return restores = restores && !(value && isFloat(value) && std::isnan(floatValue(value))), convertToC(value); }
    ALWAYS_INLINE uintptr_t returning(auto value) { return convertToC(value); }
    static inline constinit thread_local bool isWatched;
    bool restores { isWatched && !fetestexcept(FE_INVALID) };
};
struct CallFromC : FloatStatus {
    ALWAYS_INLINE CallFromC(bool isAttached = true) : thread(isAttached ? rt().thread : nullptr), poolSize(isAttached ? pool.size : 0) { }
    ALWAYS_INLINE ~CallFromC() { thread && thread == attachedThread() ? drainPool(poolSize), settle(), willReturnToC() : void(); }
    PyThread* thread;
    unsigned poolSize;
#if ASSERT_ENABLED
    bool hadError { thread && hasError() && (rt().wasCalledWithError = true) };
#endif
};
template<typename T> constexpr bool isValue = std::derived_from<T, JSValue> || std::same_as<T, StrObject> || std::convertible_to<T, JSCell*>;
template<typename Result, typename... Parameters> ALWAYS_INLINE uintptr_t callFromC(Result (*function)(Parameters...), std::array<uintptr_t, 6> words)
{
    CallFromC status((isValue<Result> || ... || isValue<Parameters>) || (attachedThread() && rt().extensions));
    if constexpr (((isValue<Parameters> && !std::same_as<Parameters, PyBytes*> && !std::same_as<Parameters, PyType*> && (isValue<Result> || !(std::same_as<Parameters, JSString*> || std::same_as<Parameters, StrObject>))) || ...))
        ext().onlyKnownToC = 0, showWhatCWrote(std::span(words).first(sizeof...(Parameters)));
    std::tuple<Parameters...> arguments;
    bool isValid = [&]<size_t... i>(std::index_sequence<i...>) { return (true & ... & convertFromC(words[i], std::get<i>(arguments))); }(std::index_sequence_for<Parameters...>());
    if constexpr (std::is_void_v<Result>)
        return isValid ? std::apply(function, arguments), 0 : 0;
    else if constexpr ((std::same_as<Result, PyBytes*> || std::same_as<Result, JSString*>) && !((isValue<Parameters> || std::same_as<Parameters, Object>) || ...))
        return ext().onlyKnownToC = convertToC(std::apply(function, arguments));
    else
        return status.returning(isValid ? std::apply(function, arguments) : Result { });
}

// Functions that only take and return integers and pointers are converted by the types of their definitions: bool, Truth and Size return -1 for failure, cells are new references.
#define EXPORT(name, ...) PY_EXPORT uintptr_t name(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { return callFromC(__VA_ARGS__, { a, b, c, d, e, f }); }
#define API(name) static auto name##_


template<typename... Words> ALWAYS_INLINE uintptr_t callPureC(void* function, Words... words) { return reinterpret_cast<uintptr_t (*)(Words...)>(function)(words...); }
// What must not run code, in the middle of something.
uintptr_t callObserver(void* function, auto... words)
{
    SetForScope keepsPool(pool.base, pool.size);
    SetForScope isOnlyLooking(rt().isOnlyLooking, true);
    return callPureC(function, words...);
}
uintptr_t callCWith(void* function, const std::array<uintptr_t, 5>&);
template<typename... Words> ALWAYS_INLINE uintptr_t callC(void* function, Words... words) { return callCWith(function, { (uintptr_t)words... }); }
JSValue checkResult(JSValue callable, uintptr_t newReference);

enum MethodFlag { METH_VARARGS = 1, METH_KEYWORDS = 2, METH_NOARGS = 4, METH_O = 8, METH_CLASS = 0x10, METH_STATIC = 0x20, METH_COEXIST = 0x40, METH_FASTCALL = 0x80, METH_METHOD = 0x200 };
struct CMethodDef {
    const char* name;
    void* function;
    int flags;
    const char* doc;
};
struct CMemberDef {
    enum Type { Short, Int, Long, Float, Double, String, Object, Char, Byte, UByte, UShort, UInt, ULong, StringInPlace, Bool, ObjectEx = 16, LongLong, ULongLong, SSize, NoneType, OfRuntime /* The offset is a MemberDef*. */ };
    static constexpr int relativeOffset = 8;
    const char* name;
    int type;
    ssize offset;
    int flags;
    const char* doc;
};
struct CGetSetDef {
    const char* name;
    void* get;
    void* set;
    const char* doc;
    void* closure;
};
struct CBuffer {
    uint8_t* data;
    New object;
    uint8_t rest[offsetof(BufferInfo, storage) - offsetof(BufferInfo, length)];
    BufferInfo& info() { return *reinterpret_cast<BufferInfo*>(this); } // Without the object and the storage.
};

struct BuiltinEntry {
    const char* name;
    void* hook;
};
void addBuiltinModules(std::span<const BuiltinEntry>, const char* function);
Status initializeFrom(Config&&);
void makeInterpreter(Config&&);
void deleteInterpreter();
void forgetExtensions();
void forgetEarlyConfig(bool forgetsPaths);
const char* stateBeforeRuntime();
void clearNativeAuditHooks();
void describeBuiltinModules();
void forgetAddedModules();
void forgetOpenCodeHook();
JSValue createModuleWith(void* hook, JSValue spec);
CString firstEntryOfPath(const char* script);
CString narrow(const wchar_t*);
wchar_t* widen(const char*);

bool getBuffer(JSValue, CBuffer*, int flags);
bool fillBuffer(CBuffer*, Optional object, void* data, ssize length, int readOnly, int flags);
void releaseBuffer(CBuffer*);
void adoptBuffer(BufferInfo&);
TextForC& textForC(JSCell*);
const char* utf8ForC(JSValue, ssize* size = nullptr);
ssize referenceCountForC(Object, bool maySearchHeap = false);
void dumpOrigin(uintptr_t block);
enum Domain { RawDomain, MemDomain, ObjectDomain };
void* allocateForC(size_t, Domain = MemDomain);
void* allocateZeroedForC(size_t count, size_t, Domain = MemDomain);
void* reallocateForC(void*, size_t, Domain = MemDomain);
void freeForC(void*, Domain = MemDomain);
extern constinit thread_local std::pair<void*, size_t> lastBlockForObject;
char* copyForC(std::string_view);
JSString* strFromWide(const wchar_t*, ssize size);
JSString* formatFromC(const char*, va_list);
JSValue buildValue(const char*, va_list);
PyTuple* buildArguments(const char*, va_list);
JSString* strFromC(const char* utf8);
inline JSString* nameFromC(const char* text) { return intern(TRY(strFromC(text))); }
inline Bytes bytesAt(const void* data, ssize size) { return { static_cast<const uint8_t*>(data), static_cast<size_t>(size) }; }
JSValue callIn(JSString* module, JSString* name, const auto&... arguments) { return call(importAttr(module, name), arguments...); }
JSValue callUnbound(PyType* type, JSString* name, const auto&... arguments) { return call(type->lookup(name), arguments...); }
template<auto predicate> int test(Optional value) { return value && predicate(value); }
template<typename T> int assign(T* result, auto value) { return *result = value, 0; }
inline PyDict* mutableDict(JSValue dict, const char* what) { return isDict(dict) ? asDict(dict) : isFrozenDict(dict) ? typeError("frozendict object does not support item %s", what) : badInternalCall(); }
#define WITH_ARGUMENTS(last, ...) ({ forgetWhatOnlyCKnows(); va_list arguments; va_start(arguments, last); auto result = (__VA_ARGS__); va_end(arguments); result; })

} // namespace JSC::Py
