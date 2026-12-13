#pragma once

// The markers that generate_defs.py looks for, at the start of a line. A file that uses them ends with #include "<file>.inc".
// Signatures and docstrings come from Docs.json; an optional last argument overrides the signature used for parsing.

#define PY_TYPE(owner, name, ...) extern TypeSpec owner##_spec; // (owner, "module.name", C++ class, base owner, more flags...)
#define PY_STRUCT(owner, name, ...) extern TypeSpec owner##_spec; // A struct sequence: (owner, "module.name", fields...). An unnamed field is `_`.
#define PY_MODULE(owner, name) static bool owner##_exec
#define DEF(owner, name, ...) static JSValue owner##_##name
#define CLASSMETHOD(owner, name, ...) static JSValue owner##_##name
#define STATICMETHOD(owner, name, ...) static JSValue owner##_##name
#define NEW(owner, ...) static JSValue owner##___new__
#define INIT(owner, ...) static bool owner##___init__
#define CALL(owner, ...) static JSValue owner##___call__
#define GETTER(owner, name) static JSValue owner##_get_##name
#define SETTER(owner, name) static bool owner##_set_##name
#define SLOT(owner, slot) static decltype(Slots::slot)::ResultType owner##_##slot
#define USE_SLOT(owner, slot, function)
#define USE_GETSET(owner, name, getter, setter)
#define USE_METHOD(owner, name, nativeMethod, kind, convention)
#define MEMBER(owner, name, ...) // (owner, name, field, flags = ReadOnly)
#define CONSTANT(owner, name, ...) // A class attribute.
#define PY_MACROS(function, ...) static PyDict* function(PyDict*); // Adds the macros that the platform defines.
#define ALIAS(owner, name, otherOwner, otherName)
#define SHARE(owner, otherOwner, ...)
#define ONLY_WRITES(owner, memory, ...) // These functions (or ALL) change nothing else, and nothing at all before they can no longer fail.

namespace JSC::Py {

struct Signature {
    const char* name;
    const char* const* names;
    uint8_t count;
    uint8_t positionalOnly;
    uint8_t minPositional;
    uint8_t maxPositional;
    uint8_t requiredKeywords;
    bool varargs;
    bool varkeywords;
    MethodDef::Style style; // ParseKeywords: what is missing or left over is complained of after the last value, as conversions come first.

    // One value for each parameter, empty if omitted.
    ALWAYS_INLINE const JSValue* bind(const Args& args, JSValue* buffer) const
    {
        if (count && count == maxPositional && args.count == count && !args.keywords)
            return args.values;
        if (args.keywords || requiredKeywords || args.count < minPositional || (varargs ? style == MethodDef::ParseKeywords : args.count > maxPositional))
            return bindSlow(args, buffer);
        for (int i = 0; i < maxPositional && i < args.count; ++i)
            buffer[i] = args.values[i];
        return buffer;
    }
    const JSValue* bindSlow(const Args&, JSValue* buffer) const;
};

// For a function that takes `const Args&` because only some calls follow a signature.
#define BIND_ARGUMENTS(values, args, name, required, ...) \
    static constexpr const char* values##Names[] = { __VA_ARGS__, nullptr }; \
    JSValue values##Buffer[std::size(values##Names)]; \
    static constexpr Signature values##Signature { name, values##Names, std::size(values##Names) - 1, 0, required, std::size(values##Names) - 1 }; \
    const JSValue* values = TRY(values##Signature.bind(args, values##Buffer))

// What __new__ does not take is left to the __init__ of a subclass, and the other way around.
inline Args withoutExcess(const Args& args, bool takesNothing) { return takesNothing ? Args { } : Args { args.positional() }; }
inline Args argsForNew(PyType* type, PyType* base, const Args& args, bool takesNothing) { return type->tp_init == base->tp_init ? args : withoutExcess(args, takesNothing); }
inline Args argsForInit(JSValue self, PyType* base, const Args& args, bool takesNothing) { return typeOf(self)->tp_new == base->tp_new ? args : withoutExcess(args, takesNothing); }

struct Parameter {
    const Signature& signature;
    int index;
    Failure wrongType(const char* expected, JSValue) const;
};

struct SliceIndex { // Clamped. None keeps the default.
    SliceIndex(ssize value = 0) : value(value) { }
    operator ssize() const { return value; }
    ssize value;
};
struct SizeOrNone : SliceIndex { using SliceIndex::SliceIndex; }; // Overflow raises. None keeps the default.
struct SliceIndexNotNone : SliceIndex { using SliceIndex::SliceIndex; };
struct StrObject { // An instance of str, not unboxed.
    operator JSValue() const { return value; }
    JSValue value;
};
struct NonNegative : SliceIndex { using SliceIndex::SliceIndex; };
struct DecodedPath : StrObject { };
struct EncodedPath {
    operator const char*() const { return bytes->chars(); }
    PyBytes* bytes;
};
struct WritableBuffer : Buffer { };
struct TextOrBuffer : Buffer { };
struct ReadOnlyText : TextOrBuffer { };
struct FileDescriptor { // An int, or an object with fileno().
    operator int() const { return value; }
    int value;
};
template<typename T> struct Opt : std::optional<T> { }; // nullopt only if omitted; std::optional also accepts None.
template<typename T> struct Masked { // Wraps around.
    Masked(T value = 0) : value(value) { }
    operator T() const { return value; }
    T value;
};
enum AcceptNoneTag { AcceptNone };
template<typename> bool checkSelf(JSValue) { return true; } // Before the arguments.

inline bool convert(JSValue value, JSValue& result, Parameter) { return !!(result = value); }
bool convert(JSValue, bool&, Parameter);
bool convert(JSValue, int&, Parameter);
bool convert(JSValue, unsigned&, Parameter);
bool convert(JSValue, short&, Parameter);
bool convert(JSValue, unsigned short&, Parameter);
bool convert(JSValue, uint8_t&, Parameter);
bool convert(JSValue, double&, Parameter);
bool convert(JSValue, float&, Parameter);
bool convert(JSValue, Complex&, Parameter);
bool convert(JSValue, char&, Parameter);
bool convert(JSValue, char32_t&, Parameter);
bool convert(JSValue, JSString*&, Parameter);
bool convert(JSValue, JSString*&, Parameter, AcceptNoneTag);
bool convert(JSValue, Str&, Parameter);
bool convert(JSValue, StrObject&, Parameter);
inline bool convert(JSValue value, DecodedPath& result, Parameter) { return !!(result.value = fsDecodePath(value)); }
inline bool convert(JSValue value, EncodedPath& result, Parameter) { return result.bytes = fsConvert(value); }
inline bool convert(JSValue value, NonNegative& result, Parameter parameter) { return (result.value = TRY(toInt64(value, "ssize_t"))) >= 0 || valueError("%s cannot be negative", parameter.signature.names[parameter.index]); }
bool convert(JSValue, SliceIndexNotNone&, Parameter);
bool convert(JSValue, CString&, Parameter);
bool convert(JSValue, CString&, Parameter, AcceptNoneTag);
bool convert(JSValue, SliceIndex&, Parameter);
bool convert(JSValue, SizeOrNone&, Parameter);
bool convert(JSValue, Buffer&, Parameter);
bool convert(JSValue, WritableBuffer&, Parameter);
bool convert(JSValue, TextOrBuffer&, Parameter);
bool convert(JSValue, ReadOnlyText&, Parameter);
bool convert(JSValue, FileDescriptor&, Parameter);
bool checkParameterType(JSValue&, PyType*, Parameter);

template<std::integral T> requires(sizeof(T) == 8) bool convert(JSValue value, T& result, Parameter, const char* cType = "ssize_t")
{
    if constexpr (std::is_signed_v<T>)
        result = TRY(toInt64(value, cType));
    else
        result = TRY(toUnsignedArgument(value, cType));
    return true;
}
Size toNativeBytes(JSValue, uint8_t*, ssize size, int flags);
template<typename T> bool convert(JSValue value, Masked<T>& result, Parameter parameter)
{
    if (sizeof(T) == 8 && !hasIndex(value))
        return parameter.wrongType("int", value);
    return TRY(toNativeBytes(value, reinterpret_cast<uint8_t*>(&result.value), sizeof(T), 3 | 4 | 16)) <= ssize { sizeof(T) } || deprecationWarning("integer value out of range");
}
template<typename T> T castSelf(JSValue self)
{
    if constexpr (std::same_as<T, JSString*>)
        return asStr(self);
    else if constexpr (std::same_as<T, PyType*>)
        return asType(self);
    else if constexpr (std::same_as<T, PyOSError*> || std::same_as<T, PyExceptionGroup*>)
        return static_cast<T>(as<PyException>(self)->fields());
    else if constexpr (std::is_pointer_v<T>)
        return as<std::remove_pointer_t<T>>(self);
    else
        return T(self);
}
template<typename T> bool convert(JSValue value, T*& result, Parameter parameter)
{
    TRY_KEEPING(checkParameterType(value, typeFor<T>(), parameter));
    result = castSelf<T*>(value);
    return true;
}
template<typename T> bool convert(JSValue value, T*& result, Parameter parameter, AcceptNoneTag) { return isNone(value) || convert(value, result, parameter); }
template<typename T> bool convert(JSValue value, Opt<T>& result, Parameter parameter, auto... cType) { return convert(value, result.emplace(), parameter, cType...); }
inline bool convert(JSValue value, std::optional<CString>& result, Parameter parameter) { return isNone(value) || convert(value, result.emplace(), parameter, AcceptNone); }
template<typename T> bool convert(JSValue value, std::optional<T>& result, Parameter parameter, auto... cType) { return isNone(value) || convert(value, result.emplace(), parameter, cType...); }

bool convert(JSValue, sigset_t&, Parameter);
#define ADD_CONSTANTS(module, ...) addConstants(module, #__VA_ARGS__, { __VA_ARGS__ })
bool addConstants(PyModule*, std::string_view names, std::initializer_list<int64_t>);

// PyArg_ParseTuple
template<typename... Results> bool parseTuple(const char* nameOrNull, const Args& args, ssize required, Results&... results)
{
    TRY(checkParseTuple(nameOrNull, args, required, sizeof...(results)));
    Signature signature { nameOrNull, nullptr, 255, 255 };
    int i = -1;
    return ((++i >= args.size() || convert(args[i], results, { signature, i })) && ...);
}
bool parseOne(JSValue value, auto& result, const char* name = nullptr) { return convert(value, result, { { name, nullptr, 1, 1, 1, 1 }, 0 }); } // PyArg_Parse

template<typename Result, typename Self, typename... Rest> Self selfTypeOf(Result (*)(Self, Rest...));
template<auto function> JSValue adaptGetter(JSValue self) { return function(castSelf<decltype(selfTypeOf(function))>(self)); }
using Given = JSValue; // To the setter of an attribute that cannot be deleted.
template<auto function, Literal name> bool unlessDeleted(JSValue self, JSValue value) { return value ? function(self, value) : attributeError("attribute '%s' of '%.100s' objects cannot be deleted", name.characters, self); }
template<auto function> bool adaptSetter(JSValue self, JSValue value) { return function(castSelf<decltype(selfTypeOf(function))>(self), value); }

// A slot function may take its first argument as a pointer to the cell.
template<typename Result, typename First, typename Self, typename... Rest> void setSlot(Slot<Result(First, Rest...)>& slot, Result (*function)(Self, Rest...))
{
    static_assert(std::same_as<First, Self> || (std::is_pointer_v<Self> && !std::same_as<Self, JSString*> && !std::same_as<Self, PyType*>));
    slot = reinterpret_cast<Result (*)(First, Rest...)>(function);
}

template<typename T> constexpr MemberDef::Kind memberKind = std::same_as<T, bool> ? MemberDef::Bool : std::same_as<T, char> ? MemberDef::Char : std::same_as<T, int> ? MemberDef::Int
    : std::same_as<T, unsigned> ? MemberDef::Unsigned : std::same_as<T, double> ? MemberDef::Double : std::is_signed_v<T> ? MemberDef::Int64 : std::is_unsigned_v<T> ? MemberDef::UInt64 : MemberDef::Object;

template<typename T> JSObject* allocateDefault(PyType* type)
{
    if constexpr (requires { T::allocateDefault(type); })
        return T::allocateDefault(type);
    else
        return make<T>(type);
}
template<typename T> constexpr Layout layoutOf { T::info(), allocateDefault<T>, T::exactJSType, T::derivedJSType, T::initialIndexingType };

} // namespace JSC::Py
