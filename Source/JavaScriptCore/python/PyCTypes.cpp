#include "config.h"
#include "CCallHelpers.h"
#include "LinkBuffer.h"
#include "Py.h"

#include "PyCAPI.h"
#include <dlfcn.h>
#if OS(DARWIN)
#include <mach-o/dyld.h>
#else
#include <link.h>
#endif
#include <wtf/InlineASM.h>



namespace JSC::Py {

enum { FUNCFLAG_CDECL = 1, FUNCFLAG_PYTHONAPI = 4, FUNCFLAG_USE_ERRNO = 8, FUNCFLAG_USE_LASTERROR = 16, CTYPES_MAX_ARGCOUNT = 1024, SIZEOF_TIME_T = 8 };
enum Sort : char { Simple, Pointer, Array, Structure_, Union, Function };
struct Prototype : PyObject {
    PY_CELL(Prototype, PyObject)
    PY_FIELDS(PyTuple*, argumentTypes, PyTuple*, converters, JSValue, resultType, JSValue, checker, JSValue, errorCheck)
};
struct Info : Prototype {
    PY_CELL(Info, Prototype)
    PY_FIELDS(JSValue, proto, JSValue, pointerType, PyList*, fields)
    ssize size { 0 }, align { 1 }, length { 0 };
    std::string format;
    Vector<ssize> shape;
    int flags { 0 };
    Sort kind { Simple };
    char code { 0 }; // F, D and G are complex; s and U are arrays as text.
    bool isSwapped { false }, isFinal { false }, hasPointer { false }, isReady { false };
};
PY_TYPE(info, "_ctypes.StructParam_Type", Info, object)
static Info* infoOf(JSValue type) { return isType(type) && asType(type)->storageInfo && as<Info>(asType(type)->storageInfo.get())->isReady ? as<Info>(asType(type)->storageInfo.get()) : nullptr; }
static Info* concrete(JSValue type) { return infoOf(type) ?: typeError("abstract class"); }
static Info* ensureInfo(PyType* type) { return as<Info>(type->storageInfo ? type->storageInfo.get() : (type->storageInfo = make<Info>(TYPE(info)), type->storageInfo.get())); }
static Info* newInfo(PyType* type, Sort kind, ssize size, ssize length)
{
    Info* info = TRY(infoOf(type) ? systemError("StgInfo of '%s' is already initialized.", type->name()) : ensureInfo(type));
    return info->kind = kind, info->size = size, info->align = size ?: 1, info->length = length, info->hasPointer = kind == Pointer || kind == Function, info->isReady = true, info;
}

struct PyCData : Prototype {
    PY_CELL(PyCData, Prototype)
    PY_FIELDS(PyCData*, base, JSValue, objects, PyBytes*, memory, PyTuple*, parameterFlags)
    static PyType* pythonType();
    static PyCData* create(JSValue type, void* address = nullptr, PyCData* base = nullptr, ssize index = 0)
    {
        Info* info = TRY(concrete(type));
        auto* self = make<PyCData>(asType(type));
        info->isFinal = true, self->base = base, self->index = index, self->size = info->size, self->data = static_cast<uint8_t*>(address);
        return TRY(address || self->allocate(info->size)), self;
    }
    bool allocate(ssize bytes) { return memory = OWN(TRY(newBytes(std::max<ssize>(bytes, 16) + storage()->align))), memset(memory->data(), 0, 16 + storage()->align), data = memory->data() + -std::bit_cast<size_t>(memory->data()) % (storage()->align ?: 1), memset(data, 0, size = bytes); }
    Info* storage() { return infoOf(typeOf(this)); }
    uint8_t*& pointer() { return *reinterpret_cast<uint8_t**>(data); }
    JSValue kept() { return base ? base->kept() : objects ? objects : (objects = storage()->length ? JSValue(newDict()) : None, objects); }
    bool keep(ssize slot, JSValue value)
    {
        JSString* key = format("%x", slot);
        PyCData* root = this;
        for (; root->base; root = root->base)
            key = format("%U:%x", key, root->index);
        return value && (isNone(value) || (typeOf(kept()) == ty().dict ? setItem(kept(), key, value) : (root->objects = value, true)));
    }
    uint8_t* data { nullptr };
    ssize size { 0 }, index { 0 };
};
PY_TYPE(cdata, "_ctypes._CData", PyCData, object)
PY_TYPE(simple, "_ctypes._SimpleCData", PyCData, cdata)
PyType* PyCData::pythonType() { return TYPE(cdata); }
static PyCData* asData(JSValue value) { return typeOf(value)->isSubtypeOf(TYPE(cdata)) ? as<PyCData>(value) : nullptr; }
static bool isKind(JSValue value, Sort kind) { return asData(value) && asData(value)->storage()->kind == kind; }
static bool isFundamental(JSValue type) { return asType(type)->base == TYPE(simple); }
template<typename T> static T& at(const void* address) { return *static_cast<T*>(const_cast<void*>(address)); }
static constexpr std::string_view codes = "cbBhHiIlLdfuzZqQPO?vgFDG";
static int sizeOfCode(char code) { return (code | 32) == 'g' ? sizeof(long double) << (code == 'G') : (code | 32) == 'l' ? sizeof(long) : code == 'u' ? sizeof(wchar_t) : "11122448884488888812@8@P"[codes.find(code)] - '0'; }
static PyBytes* wide(JSValue text) { return as<PyBytes>(add(TRY(encodeUTF32(text, "surrogatepass", -1)), newBytes(std::string_view("\0\0\0", 3)))); }
static JSValue fromWide(const void* data, ssize count)
{
    for (uint32_t c : std::span { static_cast<const uint32_t*>(data), static_cast<size_t>(count) })
        TRY(c <= maxCodePoint || valueError("character U+%x is not in range [U+0000; U+10ffff]", c));
    return decode(Bytes(static_cast<const uint8_t*>(data), count * 4), "utf-32-le", "surrogatepass");
}
static double loadReal(const uint8_t* data, int size, bool isSwapped) { return size == 16 ? at<long double>(data) : unpackFloat(data, size, !isSwapped); }
static void storeReal(uint8_t* data, int size, bool isSwapped, double value) { size == 16 ? void(at<long double>(memset(data, 0, 16)) = value) : void(packFloat(size == 4 ? static_cast<float>(value) : value, data, size, !isSwapped)); }
static uint64_t loadBits(const uint8_t* data, int size, bool isSwapped, uint64_t bits = 0) { return memcpy(&bits, data, size), isSwapped ? std::byteswap(bits) >> (64 - 8 * size) : bits; }

static JSValue load(char code, const uint8_t* data, ssize size, bool isSwapped = false, int bitCount = 0, int bitOffset = 0)
{
    switch (code) {
    case 'c': return newBytes(Bytes(data, 1));
    case 'u': return fromWide(data, 1);
    case 's': return newBytes(Bytes(data, strnlen(at<char*>(&data), size)));
    case 'U': return fromWide(data, wcsnlen(at<wchar_t*>(&data), size / 4));
    case 'z': case 'Z': return at<void*>(data) ? load(code == 'z' ? 's' : 'U', at<uint8_t*>(data), ssizeMax) : None;
    case 'P': return at<void*>(data) ? pyInt(at<uint64_t>(data)) : None;
    case 'O': return at<uintptr_t>(data) ? fromC(at<uintptr_t>(data)) : hasError() ? JSValue() : valueError("PyObject is NULL");
    case 'f': case 'd': case 'g': return pyFloat(loadReal(data, size, isSwapped));
    case 'F': case 'D': case 'G': return newComplex({ loadReal(data, size / 2, isSwapped), loadReal(data + size / 2, size / 2, isSwapped) });
    }
    int unused = 64 - (bitCount ?: 8 * size);
    uint64_t bits = loadBits(data, size, isSwapped) >> bitOffset << unused;
    return code == '?' || code == 'v' ? pyBool(bits) : isASCIIUpper(code) ? pyInt(bits >> unused) : pyInt(static_cast<int64_t>(bits) >> unused);
}
// Returns what has to stay alive.
static JSValue store(char code, uint8_t* data, ssize size, JSValue value, bool isSwapped = false, int bitCount = 0, int bitOffset = 0)
{
    switch (code) {
    case 'c':
        if (isInt(value))
            return TRY(toInt64(value)) >> 8 ? typeError("integer not in range(256)") : (*data = clampToInt64(value), None);
        if (!isBytes(value) && !isByteArray(value))
            return typeError("one character bytes, bytearray, or an integer in range(256) expected, not %T", value);
        return *length(value) == 1 ? *data = *bytesFromObject(value)->data(), None : typeError("one character bytes, bytearray, or an integer in range(256) expected, not %T of length %zd", value, *length(value));
    case 'u':
        return !isStr(value) ? typeError("a unicode character expected, not instance of %T", value) : *length(value) != 1 ? typeError("a unicode character expected, not a string of length %zd", *length(value)) : (at<char32_t>(data) = Str(asStr(value))[0], None);
    case 's': case 'U': {
        int unit = code == 's' ? 1 : 4;
        PyBytes* bytes = TRY(code == 's' ? isBytes(value) ? as<PyBytes>(value) : typeError("expected bytes, %T found", value) : isStr(value) ? wide(value) : typeError("unicode string expected instead of %T instance", value));
        ssize count = code == 's' ? strlen(bytes->chars()) : bytes->size() / 4;
        return count > size / unit ? valueError("%s too long (%zd, maximum length %zd)", code == 's' ? "bytes" : "string", count, size / unit) : (memcpy(data, bytes->data(), std::min(size, (count + 1) * unit)), code == 's' ? None : value);
    }
    case 'z': case 'Z': case 'P':
        if (isNone(value) || isInt(value))
            return at<uint64_t>(data) = isNone(value) ? 0 : *toUInt64Masked(value), None;
        if (code == 'z' ? !isBytes(value) : code == 'P' || !isStr(value))
            return code == 'P' ? typeError("cannot be converted to pointer") : typeError("%s or integer address expected instead of %T instance", code == 'z' ? "bytes" : "unicode string", value);
        return value = code == 'z' ? value : TRY(wide(value)), at<void*>(data) = as<PyBytes>(value)->data(), value;
    case 'O': return at<uintptr_t>(data) = toC(value), value;
    case 'f': case 'd': case 'g': return storeReal(data, size, isSwapped, TRY(toDouble(value))), None;
    case 'F': case 'D': case 'G': {
        Complex number = TRY(toComplex(value));
        return storeReal(data, size / 2, isSwapped, number.real()), storeReal(data + size / 2, size / 2, isSwapped, number.imag()), None;
    }
    }
    uint64_t bits = code == '?' ? TRY(isTrue(value)) : code == 'v' ? -TRY(isTrue(value)) : TRY(toUInt64Masked(value)), mask = ~0ULL >> (64 - (bitCount ?: 64)) << bitOffset;
    bits = (loadBits(data, size, isSwapped) & ~mask) | (bits << bitOffset & mask);
    return bits = loadBits(reinterpret_cast<uint8_t*>(&bits), size, isSwapped), memcpy(data, &bits, size), None;
}
static Failure rephrase(JSValue type, JSString* prefix)
{
    PyException* error = takeError();
    return raise(type, "%U%T: %S", prefix, error, error);
}
static JSValue loadAs(JSValue type, PyCData* base, ssize index, uint8_t* data) { return isFundamental(type) ? load(infoOf(type)->code, data, infoOf(type)->size, infoOf(type)->isSwapped) : PyCData::create(type, data, base, index); }
static JSValue storeAs(JSValue type, uint8_t* data, JSValue value)
{
    Info* info = infoOf(type);
    PyCData* source = asData(value);
    if (!source && (info->code || (isNone(value) && info->kind == Pointer)))
        return store(info->code ?: 'P', data, info->size, value, info->isSwapped);
    if (!source)
        return isTuple(value) ? storeAs(type, data, TRY_OR(return rephrase(ty().RuntimeError, format("(%s) ", asType(type)->name())), Py::apply(type, Args(as<PyTuple>(value)->span())))) : typeError("expected %s instance, got %s", asType(type)->name(), typeOf(value)->name());
    if (TRY(isInstance(value, type)))
        return memmove(data, source->data, info->size), source->kept();
    if (info->kind != Pointer || !isKind(value, Array) || info->proto.get() != source->storage()->proto.get())
        return typeError("incompatible types, %s instance instead of %s instance", typeOf(value)->name(), asType(type)->name());
    return at<void*>(data) = source->data, tupleOf(source->kept(), value);
}

struct PyCArgument : PyObject {
    PY_CELL(PyCArgument, PyObject)
    PY_FIELDS(JSValue, object)
    char code { 'P' };
    alignas(16) uint8_t value[32] { };
};
PY_TYPE(argument, "_ctypes.CArgObject", PyCArgument, object)
MEMBER(argument, _obj, object)
SLOT(argument, tp_repr)(PyCArgument* self)
{
    char code = self->code, c = *self->value;
    if (code == 'c')
        return format(isASCIIPrintable(c) && c != '\\' && c != '\'' ? "<cparam 'c' ('%c')>" : "<cparam 'c' ('\\x%02x')>", *self->value);
    return strchr("zZP", code) ? format("<cparam '%c' (%p)>", code, at<JSCell*>(self->value)) : strchr("bBhHiIlLqQdf", code) ? format("<cparam '%c' (%R)>", code, load(toASCIILower(code), self->value, sizeOfCode(code))) : format(strchr("FDG", code) ? "<cparam 'Z%c' at %p>" : "<cparam '%c' at %p>", strchr("FDG", code) ? toASCIILower(code) : code, self);
}
static JSValue newArgument(char code, JSValue value, bool isSwapped = false)
{
    auto* self = make<PyCArgument>(TYPE(argument));
    return self->object = OWN(TRY(store(self->code = code, self->value, sizeOfCode(code), value, isSwapped))), self;
}
DEF(ctypes, byref)(PyCData* object, ssize offset)
{
    auto* self = make<PyCArgument>(TYPE(argument));
    return self->object = object, at<void*>(self->value) = object->data + offset, self;
}
static NEVER_INLINE JSValue notInTailPosition(JSValue value) { return ensureStillAliveHere(value), value; }
static Maybe substituteFor(JSValue value) { return checkStack(" while processing _as_parameter_") ? getOptionalAttr(value, ID(_as_parameter_)) : std::nullopt; }

// Metatypes

PY_TYPE(ctype, "_ctypes.CType_Type", PyType, type)
PY_TYPE(arrayType, "_ctypes.PyCArrayType", PyType, ctype)
PY_TYPE(carray, "_ctypes.Array", PyCData, cdata)
SLOT(ctype, sq_repeat)(JSValue self, ssize count)
{
    JSValue cache = TRY(STATE(call(importAttr(ID(weakref), ID(WeakValueDictionary))))), key = tupleOf(idOf(self), pyInt(count));
    if (JSValue cached = TRY(count >= 0 ? getOptionalItem(cache, key) : valueError("Array length must be >= 0, not %zd", count)))
        return cached;
    JSValue type = TRY(call(TYPE(arrayType), format("%s_Array_%zd", asType(self), count), tupleOf(TYPE(carray)), instanceDict(namespaceOf({ { "_length_", pyInt(count) }, { "_type_", self } }))));
    return TRY(setItem(cache, key, type)), type;
}
DEF(ctype, __sizeof__)(PyType* self) { return pyInt(sizeof(PyType) + sizeof(Info) + ensureInfo(self)->format.size()); }
GETTER(ctype, __pointer_type__)(PyType* self) { return ensureInfo(self)->pointerType.get() ?: attributeError("%R has no attribute '__pointer_type__'", self); }
SETTER(ctype, __pointer_type__)(PyType* self, JSValue value) { return ensureInfo(self)->pointerType = value, true; }
DEF(arrayType, from_param)(PyType* type, JSValue value)
{
    if (TRY(isInstance(value, type)))
        return value;
    if (JSValue object = typeOf(value) == TYPE(argument) ? as<PyCArgument>(value)->object : JSValue())
        return infoOf(type) && infoOf(type)->proto && TRY(isInstance(object, infoOf(type)->proto)) ? value : typeError("expected %s instance instead of pointer to %s", type->name(), typeOf(object)->name());
    return notInTailPosition(arrayType_from_param(type, TRY_OR(return typeError("expected %s instance instead of %s", type->name(), typeOf(value)->name()), TRY(substituteFor(value)))));
}
DEF(arrayType, from_address)(PyType* type, JSValue address) { return !isInt(address) ? typeError("integer expected") : AUDIT("ctypes.cdata", address) ? PyCData::create(type, std::bit_cast<void*>(*toUInt64Masked(address))) : nullptr; }
static bool fits(PyType* type, Buffer& buffer, ssize offset)
{
    ssize size = TRY(concrete(type))->size;
    return size > buffer.length - offset ? valueError("Buffer size too small (%zd instead of at least %zd bytes)", buffer.length, size + offset) : AUDIT("ctypes.cdata/buffer", pyInt(at<ssize>(&buffer.data)), pyInt(buffer.length), pyInt(offset));
}
DEF(arrayType, from_buffer)(PyType* type, JSValue object, NonNegative offset)
{
    Buffer buffer;
    TRY(concrete(type) && buffer.acquire(object = TRY(newMemoryView(object)), PyBUF_FULL_RO) && (buffer.readOnly ? typeError("underlying buffer is not writable") : buffer.isContiguous('C') || typeError("underlying buffer is not C contiguous")) && fits(type, buffer, offset));
    JSValue self = TRY(arrayType_from_address(type, pyInt(at<ssize>(&buffer.data) + offset)));
    return as<PyCData>(self)->keep(UINT_MAX, object), self;
}
DEF(arrayType, from_buffer_copy)(PyType* type, Buffer& buffer, NonNegative offset)
{
    auto* self = TRY(fits(type, buffer, offset) ? PyCData::create(type) : nullptr);
    return memcpy(self->data, buffer.data + offset, self->size), self;
}
static void* findSymbol(void* handle, const char* name, PyType* error, const char* what = "symbol")
{
    void* address = findSymbol(handle, name);
    const char* message = dlerror();
    return address ?: message ? raise(error, "%U", decodeLocale(message)) : raise(error, "%s '%s' not found", what, name);
}
static void* symbolIn(JSValue library, const char* name, PyType* error, const char* what)
{
    JSValue handle = TRY(AUDIT("ctypes.dlsym", library, fsDecode(name)) ? getAttr(library, ID(_handle)) : JSValue());
    return !isInt(handle) ? typeError("the _handle attribute of the second argument must be an integer") : bitLength(handle) > 64 ? valueError("could not convert the _handle attribute to a pointer") : findSymbol(std::bit_cast<void*>(*toUInt64Masked(handle)), name, error, what);
}
DEF(arrayType, in_dll)(PyType* type, JSValue library, CString& name) { return PyCData::create(type, TRY(symbolIn(library, name.data(), ty().ValueError, "symbol"))); }
template<char code> static JSValue getText(JSValue self) { return code ? load(code, as<PyCData>(self)->data, as<PyCData>(self)->size) : newBytes(Bytes(as<PyCData>(self)->data, as<PyCData>(self)->size)); }
template<char code> static bool setText(JSValue self, JSValue value)
{
    Buffer buffer;
    if (!value || (code && !(code == 's' ? isBytes(value) : isStr(value))))
        return value ? typeError("%s expected instead of %T instance", code == 's' ? "bytes" : "unicode string", value) : raise(code ? ty().TypeError : ty().AttributeError, "can't delete attribute");
    TRY(buffer.acquire(code == 'U' ? TRY(wide(value)) : value));
    return buffer.length - (code == 'U') * 3 > as<PyCData>(self)->size ? valueError(code == 'U' ? "string too long" : "byte string too long") : !!memcpy(as<PyCData>(self)->data, buffer.data, std::min(buffer.length + !!code, as<PyCData>(self)->size));
}
INIT(arrayType)(PyType* type, const Args&)
{
    JSValue count = TRY_OR(return attributeError("class must define a '_length_' attribute"), TRY(getOptionalAttr(type, ID(_length_))));
    if (!isInt(count) || intSign(count) < 0 || !int64IfFits(count))
        return !isInt(count) ? typeError("The '_length_' attribute must be an integer") : intSign(count) < 0 ? valueError("The '_length_' attribute must not be negative") : overflowError("The '_length_' attribute is too large");
    JSValue itemType = TRY_OR(return attributeError("class must define a '_type_' attribute"), TRY(getOptionalAttr(type, ID(_type_))));
    Info* item = TRY_OR(return typeError("_type_ must have storage info"), infoOf(itemType));
    Info* info = TRY(item->size && clampToInt64(count) > ssizeMax / item->size ? overflowError("array too large") : newInfo(type, Array, item->size * clampToInt64(count), clampToInt64(count)));
    info->align = item->align, info->proto = itemType, info->hasPointer = item->hasPointer, info->format = item->format, info->shape = { info->length }, info->shape.appendVector(item->shape), item->isFinal = true;
    static const GetSetDef text[] = { { "raw", getText<0>, setText<0> }, { "value", getText<'s'>, setText<'s'> }, { "value", getText<'U'>, setText<'U'> } };
    for (auto& def : item->code == 'c' ? std::span(text, 2) : std::span(text + 2, item->code == 'u'))
        type->dict()->set(intern(def.name), newDescriptor(type, def)), type->modified();
    return true;
}

PY_TYPE(pointerType, "_ctypes.PyCPointerType", PyType, ctype)
SHARE(pointerType, arrayType, from_address, from_buffer, from_buffer_copy, in_dll)
DEF(pointerType, set_type)(PyType* type, JSValue target)
{
    Info *info = TRY(concrete(type)), *item = TRY(infoOf(target) ?: isType(target) ? typeError("%R must have storage info", target) : typeError("_type_ must be a type"));
    info->proto = target, item->pointerType = item->pointerType.get() ?: type, info->format = "&";
    for (ssize extent : item->shape)
        info->format += (info->format[1] ? "," : "(") + std::to_string(extent);
    info->format += (info->format[1] ? ")" : "") + item->format;
    return type->dict()->set(ID(_type_), target), type->modified(), None;
}
INIT(pointerType)(PyType* type, const Args&)
{
    return newInfo(type, Pointer, 8, 2) && pointerType_set_type(type, TRY_OR(return true, type->dict()->get(ID(_type_))));
}
DEF(pointerType, from_param)(PyType* type, JSValue value)
{
    JSValue target = isNone(value) ? value : TRY_OR(return typeError("cannot convert argument: POINTER _type_ type is not set"), TRY(concrete(type))->proto.get());
    if (isNone(value) || TRY(isInstance(value, target)))
        return isNone(value) ? value : asData(value) ? ctypes_byref(asData(value), 0) : typeError("expected CData instance");
    return (isKind(value, Pointer) || isKind(value, Array)) && TRY(isSubclass(asData(value)->storage()->proto, target)) ? value : arrayType_from_param(type, value);
}

PY_TYPE(simpleType, "_ctypes.PyCSimpleType", PyType, ctype)
SHARE(simpleType, arrayType, from_address, from_buffer, from_buffer_copy, in_dll)
INIT(simpleType)(PyType* type, const Args& args)
{
    JSValue name = TRY_OR(return attributeError("class must define a '_type_' attribute"), TRY(ty().type->tp_init(type, args) ? getOptionalAttr(type, ID(_type_)) : std::nullopt));
    std::string text = TRY(isStr(name) ? utf8(name) : typeError("class must define a '_type_' string attribute")).data();
    if (text.size() == 1 ? codes.find(text[0]) > 20 : text != "Zf" && text != "Zd" && text != "Zg")
        return attributeError("class must define a '_type_' attribute which must be\none of these characters: 'cbBhHiIlLdfuzZqQPOv?g',\nor one of these strings: 'Zf', 'Zd', 'Zg'.");
    char code = text[1] ? toASCIIUpper(text[1]) : text[0];
    auto describe = [&](PyType* target) -> bool {
        Info* info = TRY(newInfo(target, Simple, sizeOfCode(code), 0));
        info->code = code, info->proto = name, info->align /= text.size(), info->hasPointer = strchr("zZPO", code), info->isSwapped = target != type;
        return info->format = (target == type ? "<" : ">") + (code == 'l' ? "q" : code == 'L' ? "Q" : text), true;
    };
    TRY_OR(return true, TRY(describe(type)) && typeOf(type) == TYPE(simpleType) && strchr("bBhHiIlLqQfdFD", code) && args.size() == 3);
    PyType* swapped = asType(TRY(ty().type->tp_new(typeOf(type), Args { format("%S_be", args[0]), args[1], args[2] })));
    return describe(swapped) && setAttr(type, ID(__ctype_be__), swapped) && setAttr(type, ID(__ctype_le__), type) && setAttr(swapped, ID(__ctype_le__), type) && setAttr(swapped, ID(__ctype_be__), swapped);
}
DEF(simpleType, from_param)(PyType* type, JSValue value)
{
    char code = TRY(concrete(type))->code;
    bool isAddress = strchr("zZP", code), isArgument = typeOf(value) == TYPE(argument);
    if ((isAddress && isNone(value)) || TRY(isInstance(value, type)))
        return value;
    if (isAddress && (isBytes(value) ? code != 'Z' : isStr(value) ? code != 'z' : isInt(value) && code == 'P'))
        return newArgument(isBytes(value) ? 'z' : isStr(value) ? 'Z' : 'P', value);
    Info* target = isKind(value, Array) || isKind(value, Pointer) ? infoOf(asData(value)->storage()->proto.get() ?: type) : isArgument ? infoOf(typeOf(as<PyCArgument>(value)->object)) : nullptr;
    if (code == 'P' ? isArgument ? as<PyCArgument>(value)->code == 'P' : target || isKind(value, Function) || (asData(value) && (asData(value)->storage()->code | 32) == 'z') : isAddress && target && target->code == (code == 'z' ? 'c' : 'u'))
        return value;
    if (JSValue result = isAddress ? typeError("'%s' object cannot be interpreted as ctypes.c_%s_p", typeOf(value)->name(), code == 'P' ? "void" : code == 'z' ? "char" : "wchar") : newArgument(code, value))
        return result;
    PyException* error = takeError();
    return notInTailPosition(simpleType_from_param(type, TRY_OR(return restoreError(error), TRY(substituteFor(value)))));
}

struct PyCField : PyObject {
    PY_CELL(PyCField, PyObject)
    PY_FIELDS(JSValue, name, JSValue, proto)
    ssize offset { 0 }, size { 0 }, index { 0 };
    int bitCount { 0 }, bitOffset { 0 };
    char code { 0 };
    bool isAnonymous { false };
};
PY_TYPE(field, "ctypes.CField", PyCField, object)
NEW(field, "(*, name, type, byte_size, byte_offset, index, _internal_use, bit_size=None, bit_offset=None)")(PyType* type, StrObject name, JSValue proto, ssize size, ssize offset, ssize index, bool isInternal, std::optional<ssize> bitCount, std::optional<ssize> bitOffset)
{
    Info* info = TRY(!isInternal ? typeError("cannot create %T object", type) : infoOf(proto) ?: typeError("type of field %R must be a C type", name.value));
    if (size != info->size)
        return valueError("byte size of field %R (%zd) does not match type size (%zd)", name.value, size, info->size);
    if (bitCount && (!info->code || !strchr("bBhHiIlLqQ?", info->code)))
        return typeError("bit fields not allowed for type %s", asType(proto)->name());
    if (bitCount ? *bitCount <= 0 || bitOffset.value_or(-1) < 0 || *bitCount > 8 * size - *bitOffset : !!bitOffset)
        return valueError("bit field %R overflows its type (%zd + %zd > %zd)", name.value, bitOffset.value_or(-1), bitCount.value_or(0), 8 * size);
    auto* self = make<PyCField>(type);
    char item = info->kind == Array ? infoOf(info->proto)->code : 0;
    self->name = name.value, self->proto = proto, self->offset = offset, self->size = size, self->index = index, self->bitCount = bitCount.value_or(0), self->bitOffset = bitOffset.value_or(0);
    return self->code = bitCount ? info->code : item == 'c' ? 's' : item == 'u' ? 'U' : 0, self;
}
SLOT(field, tp_repr)(PyCField* self) { return format(self->bitCount ? "<%T %R type=%s, ofs=%zd, bit_size=%zd, bit_offset=%d>" : "<%T %R type=%s, ofs=%zd, size=%zd>", self, self->name.get(), asType(self->proto)->name(), self->offset, self->bitCount ?: self->size, self->bitOffset); }
SLOT(field, tp_descr_get)(PyCField* self, JSValue object, JSValue)
{
    PyCData* data = TRY_OR(return typeError("not a ctype instance"), asData(TRY_OR(return self, object)));
    return self->code ? load(self->code, data->data + self->offset, self->size, infoOf(self->proto)->isSwapped, self->bitCount, self->bitOffset) : loadAs(self->proto, data, self->index, data->data + self->offset);
}
SLOT(field, tp_descr_set)(PyCField* self, JSValue object, JSValue value)
{
    PyCData* data = TRY(value ? asData(object) ?: typeError("not a ctype instance") : typeError("can't delete attribute"));
    return data->keep(self->index, self->code ? store(self->code, data->data + self->offset, self->size, value, infoOf(self->proto)->isSwapped, self->bitCount, self->bitOffset) : storeAs(self->proto, data->data + self->offset, value));
}
MEMBER(field, name, name)
MEMBER(field, type, proto)
MEMBER(field, offset, offset)
MEMBER(field, byte_offset, offset)
MEMBER(field, byte_size, size)
MEMBER(field, bit_offset, bitOffset)
GETTER(field, size)(PyCField* self) { return pyInt(self->bitCount ? self->bitCount << 16 | self->bitOffset : self->size); }
GETTER(field, bit_size)(PyCField* self) { return self->bitCount ? pyInt(self->bitCount) : intShiftLeft(pyInt(self->size), 3); }
GETTER(field, is_bitfield)(PyCField* self) { return pyBool(self->bitCount); }
GETTER(field, is_anonymous)(PyCField* self) { return pyBool(self->isAnonymous); }
static bool exposeFields(PyType* type, PyCField* outer, ssize index, ssize offset)
{
    for (JSValue pair : tidily(TRY(toTuple(TRY(getAttr(outer->proto, ID(_fields_))), "_fields_ must be a sequence"))->span())) {
        JSValue found = TRY(getAttr(outer->proto, TRY(sequenceItem(pair, 0))));
        auto *inner = TRY(typeOf(found) == TYPE(field) ? as<PyCField>(found) : typeError("unexpected type")), *copy = make<PyCField>(TYPE(field));
        copy->name = inner->name, copy->proto = inner->proto, copy->offset = offset + inner->offset, copy->size = inner->size, copy->index = index + inner->index, copy->bitCount = inner->bitCount, copy->bitOffset = inner->bitOffset, copy->code = inner->code;
        TRY(inner->isAnonymous ? exposeFields(type, inner, copy->index, copy->offset) : setAttr(type, copy->name, copy));
    }
    return true;
}
PY_TYPE(structType, "_ctypes.PyCStructType", PyType, ctype)
SHARE(structType, arrayType, from_param, from_address, from_buffer, from_buffer_copy, in_dll)
static bool layOut(PyType* type, JSValue fields)
{
    PoolScope poolScope;
    Info *info = TRY(infoOf(type) ?: typeError("ctypes state is not initialized")), *base = infoOf(type->base.get());
    JSValue layout = TRY(info->isFinal ? attributeError("_fields_ is final") : call(TRY(importAttr(STR("ctypes._layout"), ID(get_layout))), type, fields, pyBool(info->kind == Structure_), base ? JSValue(type->base) : None));
    PyList* all = newList(base ? base->fields->span() : Values());
    for (JSValue field : TRY(toTuple(TRY(getAttr(layout, ID(fields)))))->span()) {
        Info* member = infoOf(TRY(typeOf(field) == TYPE(field) ? as<PyCField>(field) : typeError("fields must be of type CField, got %T", field))->proto);
        member->isFinal = true, info->hasPointer |= member->hasPointer, as<PyCField>(field)->index = all->size(), all->append(field);
        TRY(setAttr(type, as<PyCField>(field)->name, field));
    }
    info->size = TRY(toInt64(TRY(getAttr(layout, ID(size))))), info->align = TRY(toInt64(TRY(getAttr(layout, ID(align))))), info->format = TRY(utf8(TRY(str(TRY(getAttr(layout, ID(format_spec))))))).data();
    TRY(!std::exchange(info->isFinal, true) || attributeError("Structure or union cannot contain itself"));
    info->fields = all, info->length = all->size();
    for (JSValue name : tidily(TRY(toTuple(TRY(getOptionalAttr(type, ID(_anonymous_))) ?: emptyTuple(), "_anonymous_ must be a sequence"))->span())) {
        JSValue found = TRY(getAttr(type, name));
        auto* field = TRY(typeOf(found) == TYPE(field) ? as<PyCField>(found) : attributeError("'%U' is specified in _anonymous_ but not in _fields_", name));
        TRY(field->isAnonymous = exposeFields(type, field, field->index, field->offset));
    }
    return true;
}
SLOT(structType, tp_setattro)(JSValue type, JSValue name, JSValue value) { return (!value || !isStr(name) || !equalStrings(asStr(name), "_fields_") || layOut(asType(type), value)) && ty().type->tp_setattro(type, name, value); }
INIT(structType)(PyType* type, const Args&)
{
    Info *info = TRY(newInfo(type, TRY_OR(return true, !type->dict()->get(ID(_abstract_))) && typeOf(type)->isSubtypeOf(TYPE(structType)) ? Structure_ : Union, 0, 0)), *base = infoOf(type->base.get());
    info->format = "B", info->fields = newList(), info->align = 0;
    if (base)
        info->size = base->size, info->align = base->align, info->length = base->length, info->format = base->format, info->fields = base->fields, info->hasPointer = base->hasPointer, base->isFinal = true;
    return setAttr(type, ID(_fields_), TRY_OR(return true, type->dict()->get(ID(_fields_))));
}
PY_TYPE(unionType, "_ctypes.UnionType", PyType, ctype)
SHARE(unionType, structType, tp_setattro, __init__)
SHARE(unionType, arrayType, from_param, from_address, from_buffer, from_buffer_copy, in_dll)

// Instances

SLOT(cdata, tp_hash)(JSValue) { return typeError("unhashable type"); }
SLOT(cdata, bf_getbuffer)(PyCData* self, Buffer& view, int flags)
{
    Info *info = self->storage(), *item = info;
    while (item->kind == Array)
        item = infoOf(item->proto);
    if (TRY(view.fill(self, self->data, self->size, false, flags | PyBUF_WRITABLE)) && self->size == info->size)
        view.format = info->format.empty() ? "B" : info->format.c_str(), view.ndim = info->shape.size(), view.shape = info->shape.begin(), view.strides = nullptr, view.itemSize = item->size;
    return view.storage = self->memory, true;
}
DEF(cdata, __ctypes_from_outparam__)(PyCData* self) { return isFundamental(typeOf(self)) ? loadAs(typeOf(self), nullptr, 0, self->data) : self; }
DEF(cdata, __reduce__)(PyCData* self) { return self->storage()->hasPointer ? valueError("ctypes objects containing pointers cannot be pickled") : tupleOf(importAttr(ID(_ctypes), ID(_unpickle)), tupleOf(typeOf(self), tupleOf(TRY(getAttr(self, ID(__dict__))), getText<0>(self)))); }
DEF(cdata, __setstate__)(PyCData* self, PyDict* dict, ReadOnlyText& data)
{
    memmove(self->data, data.data, std::min(data.length, self->size));
    JSValue own = TRY(getAttr(self, ID(__dict__)));
    return isDict(own) ? noneIf(asDict(own)->merge(dict)) : typeError("%.200s.__dict__ must be a dictionary, not %.200s", self, own);
}
MEMBER(cdata, _b_base_, base)
MEMBER(cdata, _objects, objects)
GETTER(cdata, _b_needsfree_)(PyCData* self) { return pyInt(!!self->memory); }

NEW(simple)(PyType* type, const Args&) { return PyCData::create(type); }
SHARE(simple, cdata, bf_getbuffer, __ctypes_from_outparam__)
GETTER(simple, value)(PyCData* self) { return load(self->storage()->code, self->data, self->storage()->size, self->storage()->isSwapped); }
SETTER(simple, value)(PyCData* self, JSValue value) { return value ? self->keep(0, store(self->storage()->code, self->data, self->storage()->size, value, self->storage()->isSwapped)) : typeError("can't delete attribute"); }
INIT(simple)(PyCData* self, const Args& args) { return checkPositional("__init__", args.size(), 0, 1) && (!args.size() || simple_set_value(self, args[0])); }
SLOT(simple, nb_bool)(PyCData* self) { return std::any_of(self->data, self->data + self->size, std::identity()); }
SLOT(simple, tp_repr)(PyCData* self) { return isFundamental(typeOf(self)) ? format("%s(%R)", typeOf(self)->name(), TRY(simple_get_value(self))) : format("<%s object at %p>", typeOf(self)->name(), self); }

PY_TYPE(cstruct, "_ctypes.Structure", PyCData, cdata)
SHARE(cstruct, simple, __new__, bf_getbuffer)
INIT(cstruct)(PyCData* self, const Args& args)
{
    for (ssize i = 0; i < args.size(); ++i) {
        JSValue name = TRY(i < self->storage()->length ? as<PyCField>(self->storage()->fields->at(i)) : typeError("too many initializers"))->name;
        TRY(args.keyword(asStr(name)) ? typeError("duplicate values for field %R", name) : setAttr(self, name, args[i]));
    }
    for (ssize i = 0; i < args.keywordCount(); ++i)
        TRY(setAttr(self, args.keywords->at(i), args.keywordValue(i)));
    return true;
}
PY_TYPE(cunion, "_ctypes.Union", PyCData, cdata)
SHARE(cunion, cstruct, __init__)
SHARE(cunion, simple, __new__, bf_getbuffer)

static uint8_t* itemAt(PyCData* self, ssize index)
{
    bool isArray = self->storage()->kind == Array;
    return TRY(isArray ? isValidIndex(index, self->storage()->length) ? self->data : indexError("invalid index") : self->pointer() ?: valueError("NULL pointer access")) + index * infoOf(self->storage()->proto)->size;
}
SHARE(carray, simple, __new__, bf_getbuffer)
SLOT(carray, sq_length)(PyCData* self) { return self->storage()->length; }
USE_SLOT(carray, mp_length, carray_sq_length)
SLOT(carray, sq_item)(PyCData* self, ssize index) { return loadAs(self->storage()->proto, self, index, TRY(itemAt(self, index))); }
SLOT(carray, sq_ass_item)(PyCData* self, ssize index, JSValue value) { return value ? self->keep(index, storeAs(self->storage()->proto, TRY(itemAt(self, index)), value)) : typeError("%s does not support item deletion", isKind(self, Array) ? "Array" : "Pointer"); }
SLOT(carray, mp_subscript)(PyCData* self, JSValue key)
{
    bool isArray = isKind(self, Array);
    if (ssize index = hasIndex(key) ? TRY(toSize(key, ty().IndexError)) : 0; !isSlice(key))
        return hasIndex(key) ? carray_sq_item(self, index < 0 && isArray ? index + self->storage()->length : index) : typeError(isArray ? "indices must be integers" : "Pointer indices must be integer");
    auto range = TRY(as<PySlice>(key)->unpack());
    if (!isArray && ((range.step < 0 && isNone(as<PySlice>(key)->start)) || isNone(as<PySlice>(key)->stop)))
        return valueError(range.step < 0 && isNone(as<PySlice>(key)->start) ? "slice start is required for step < 0" : "slice stop is required");
    ssize count = isArray ? range.adjust(self->storage()->length) : std::max<ssize>((range.stop - range.start + range.step - (range.step > 0 ? 1 : -1)) / range.step, 0);
    char code = infoOf(self->storage()->proto)->code;
    if (code == 'c' && range.step == 1 && count)
        return newBytes(Bytes(TRY(itemAt(self, range.start)), count));
    PyList* items = newList();
    for (ssize index = range.start; items->size() < count; index += static_cast<size_t>(range.step))
        TRY(items->append(TRY(code == 'c' || code == 'u' ? load(code, TRY(itemAt(self, index)), 0) : carray_sq_item(self, index))));
    return code == 'c' || code == 'u' ? callMethod(code == 'c' ? JSValue(emptyBytes()) : STR(""), ID(join), items) : items;
}
SLOT(carray, mp_ass_subscript)(PyCData* self, JSValue key, JSValue value)
{
    if (ssize index = value && hasIndex(key) ? TRY(toSize(key, ty().IndexError)) : 0; !value || !isSlice(key))
        return hasIndex(key) || !value ? carray_sq_ass_item(self, index < 0 ? index + self->storage()->length : index, value) : typeError("indices must be integer");
    auto range = TRY(as<PySlice>(key)->unpack());
    ssize count = range.adjust(self->storage()->length);
    TRY(sequenceLength(value).value_or(-1) == count || (clearError(), valueError("Can only assign sequence of same size")));
    for (ssize i = 0; i < count; ++i)
        TRY(carray_sq_ass_item(self, range.start + i * range.step, TRY(sequenceItem(value, i))));
    return true;
}
INIT(carray)(PyCData* self, const Args& args)
{
    for (ssize i = 0; i < args.size(); ++i)
        TRY(setSequenceItem(self, i, args[i]));
    return true;
}

PY_TYPE(pointer, "_ctypes._Pointer", PyCData, cdata)
SHARE(pointer, carray, bf_getbuffer, sq_item, sq_ass_item, mp_subscript)
SHARE(pointer, simple, nb_bool)
NEW(pointer)(PyType* type, const Args&) { return infoOf(type) && infoOf(type)->proto ? PyCData::create(type) : typeError("Cannot create instance: has no _type_"); }
GETTER(pointer, contents)(PyCData* self) { return PyCData::create(self->storage()->proto, TRY(itemAt(self, 0)), self); }
SETTER(pointer, contents)(PyCData* self, JSValue value)
{
    PyCData* target = TRY(value ? asData(value) ?: typeError("expected %s instead of %s", asType(self->storage()->proto)->name(), typeOf(value)->name()) : typeError("Pointer does not support item deletion"));
    return self->pointer() = target->data, self->keep(1, value) && self->keep(0, target->kept());
}
INIT(pointer)(PyCData* self, const Args& args) { return checkPositional("POINTER", args.size(), 0, 1) && (!args.size() || pointer_set_contents(self, args[0])); }

// Calls

// An argument has a class for each register: 'i', 'f', 'x' (x87) or else 'm'.
#if OS(WINDOWS)
constexpr bool isWindows = true;
#else
constexpr bool isWindows = false;
#endif
constexpr bool passesLargeValuesByReference = isARM64() || isWindows;
struct Registers {
    // Shows `copy` where each piece of the next argument goes.
    void place(const std::string& classes, ssize size, ssize align, const auto& copy)
    {
        ssize floatCount = std::ranges::count(classes, 'f'), integerCount = std::ranges::count(classes, 'i'), step = isARM64() && floatCount ? size / floatCount : 8;
        usedIntegers += isARM64() && !isDarwin() && align == 16 && integerCount && usedIntegers % 2;
        if (floatCount + integerCount < std::ssize(classes) || usedFloats + floatCount > 8 || usedIntegers + integerCount > (isARM64() ? 8 : isWindows ? 4 - floatCount : 6)) {
            if (isARM64())
                (floatCount ? usedFloats : usedIntegers) = 8;
            return stackSize = roundUpToMultipleOf(align, stackSize), copy(stack + stackSize, 0, size), void(stackSize += roundUpToMultipleOf(std::min<ssize>(align, 8), size));
        }
        if (isWindows && isX86())
            return copy(&integers[usedIntegers], 0, size), floatCount ? copy(floats[usedIntegers], 0, size) : void(), void(++usedIntegers);
        for (ssize offset = 0; offset < size; offset += step)
            copy(classes[offset / step] == 'f' ? floats[usedFloats++] : &integers[usedIntegers++], offset, std::min(size - offset, step));
    }
    uint64_t integers[9];
    uint8_t* stack;
    size_t stackSize, x87Count;
    int usedIntegers, usedFloats;
    alignas(16) uint64_t floats[8][2];
};
constexpr size_t thunkCount = 4096;
extern "C" void SYSV_ABI pythonCallForeign(Registers*, void*) WTF_INTERNAL;
extern "C" void pythonEnterFromForeign() WTF_INTERNAL;
extern "C" const uint64_t pythonForeignThunks[] WTF_INTERNAL;
#if CPU(X86_64)
#if OS(WINDOWS)
#define EACH_INTEGER(move) move("rcx", 0) move("rdx", 8) move("r8", 16) move("r9", 24)
#define SHADOW "32"
#define PASS "mov %rbx, %rcx\n mov %r10, %rdx\n"
#else
#define EACH_INTEGER(move) move("rdi", 0) move("rsi", 8) move("rdx", 16) move("rcx", 24) move("r8", 32) move("r9", 40)
#define SHADOW "0"
#define PASS "mov %rbx, %rdi\n mov %r10, %rsi\n"
#endif
#define EACH_REGISTER(move) EACH_INTEGER(move) move("xmm0", 112) move("xmm1", 128) move("xmm2", 144) move("xmm3", 160) move("xmm4", 176) move("xmm5", 192) move("xmm6", 208) move("xmm7", 224)
#define EACH_RESULT(move) move("rax", 0) move("rdx", 8) move("xmm0", 112) move("xmm1", 128)
#define LOAD(name, offset) "movq " #offset "(%rbx), %" name "\n"
#define SAVE(name, offset) "movq %" name ", " #offset "(%rbx)\n"
asm(".text\n" SYMBOL_STRING(pythonCallForeign) ":\n push %rbp\n mov %rsp, %rbp\n push %rbx\n push %rsi\n mov %rdi, %rbx\n mov 80(%rbx), %rcx\n sub %rcx, %rsp\n and $-64, %rsp\n mov %rsp, %rdi\n mov 72(%rbx), %rsi\n rep movsb\n sub $" SHADOW ", %rsp\n"
    EACH_REGISTER(LOAD) "mov $8, %eax\n call *-16(%rbp)\n" EACH_RESULT(SAVE) "cmpq $1, 88(%rbx)\n jb 1f\n fstpt 112(%rbx)\n je 1f\n fstpt 128(%rbx)\n 1: mov -8(%rbp), %rbx\n leave\n ret\n 2: pop %r10\n" SYMBOL_STRING(pythonEnterFromForeign) ":\n"
    "push %rbp\n mov %rsp, %rbp\n push %rbx\n sub $248, %rsp\n mov %rsp, %rbx\n sub $" SHADOW ", %rsp\n" EACH_REGISTER(SAVE) "lea 16+" SHADOW "(%rbp), %rax\n mov %rax, 72(%rbx)\n" PASS "call " SYMBOL_STRING(pythonCalledByForeign) "\n"
    EACH_RESULT(LOAD) "cmpq $1, 88(%rbx)\n jb 1b\n je 3f\n fldt 128(%rbx)\n 3: fldt 112(%rbx)\n jmp 1b\n .balign 8\n" SYMBOL_STRING(pythonForeignThunks) ":\n .rept 4096\n call 2b\n .balign 8\n .endr\n");
constexpr GPRReg thunkGPR = X86Registers::r10;
#else
#define EACH_RESULT(move) move("x0, x1", 0) move("q0, q1", 112) move("q2, q3", 144)
#define EACH_REGISTER(move) EACH_RESULT(move) move("x2, x3", 16) move("x4, x5", 32) move("x6, x7", 48) move("x8, x10", 64) move("q4, q5", 176) move("q6, q7", 208)
#define LOAD(names, offset) "ldp " names ", [x19, #" #offset "]\n"
#define SAVE(names, offset) "stp " names ", [x19, #" #offset "]\n"
#define ENTER ":\n stp x29, x30, [sp, #-32]!\n mov x29, sp\n str x19, [sp, #16]\n"
asm(".text\n.balign 4\n" SYMBOL_STRING(pythonCallForeign) ENTER "mov x19, x0\n mov x9, x1\n ldp x10, x11, [x19, #72]\n add x11, x11, #15\n and x11, x11, #-16\n add x10, x10, x11\n 2: cbz x11, 3f\n ldp x12, x13, [x10, #-16]!\n stp x12, x13, [sp, #-16]!\n"
    "sub x11, x11, #16\n b 2b\n 3:" EACH_REGISTER(LOAD) "blr x9\n" EACH_RESULT(SAVE) "1: mov sp, x29\n ldr x19, [sp, #16]\n ldp x29, x30, [sp], #32\n ret\n" SYMBOL_STRING(pythonEnterFromForeign) ENTER "sub sp, sp, #240\n mov x19, sp\n add x10, x29, #32\n"
    EACH_REGISTER(SAVE) "mov x0, x19\n mov x1, x9\n bl " SYMBOL_STRING(pythonCalledByForeign) "\n" EACH_RESULT(LOAD) "mov sp, x29\n ldr x19, [sp, #16]\n ldp x29, x30, [sp], #32\n ret\n"
    ".balign 8\n" SYMBOL_STRING(pythonForeignThunks) ":\n .rept 4096\n adr x9, .\n b " SYMBOL_STRING(pythonEnterFromForeign) "\n .endr\n");
constexpr GPRReg thunkGPR = ARM64Registers::x9;
#endif
static void forEachScalar(char code, Info* info, ssize offset, const auto& function)
{
    for (ssize i = 0; info && i < (info->kind == Array || info->fields ? info->length : 0); ++i) {
        Info* item = infoOf(info->fields ? as<PyCField>(info->fields->at(i))->proto.get() : info->proto.get());
        forEachScalar(item->code, item, offset + (info->fields ? as<PyCField>(info->fields->at(i))->offset : i * item->size), function);
    }
    if (info ? !info->fields && info->kind != Array : true)
        function(code | 32, info, offset);
}
static std::string classesOf(char code, Info* info, ssize size, bool usesFloatRegisters = true)
{
    if (isWindows && isX86())
        return size > 8 || !hasOneBitSet(size) ? "m" : code && strchr("fdg", code) ? "f" : "i";
    if (int sizes = 0; isARM64()) {
        size <= 64 ? forEachScalar(code, info, 0, [&](char code, Info*, ssize) { sizes |= strchr("fdg", code) ? sizeOfCode(code) : 3; }) : void();
        return usesFloatRegisters && hasOneBitSet(sizes) && size <= 4 * sizes && !(size % sizes) ? std::string(size / sizes, 'f') : size > 16 ? "m" : std::string((size + 7) / 8, 'i');
    }
    std::string classes((size + 7) / 8, size > 16 && code != 'G' ? 'm' : 'f');
    if (!classes.contains('m'))
        forEachScalar(code, info, 0, [&](char code, Info* info, ssize offset) { classes[offset / 8] = std::max(classes[offset / 8], info && offset % info->align ? 'm' : code == 'g' ? 'x' : (code | 2) == 'f' ? 'f' : 'i'); });
    return classes;
}
static ssize alignOnStack(const std::string& classes, char code, ssize align) { return isDarwin() && isARM64() && (code || classes.contains('f')) ? align : std::max<ssize>(align, 8); }
static void widen(char code, uint8_t* value) { code && strchr("cbhiv", code) ? void(at<int64_t>(value) = at<int64_t>(value) << (64 - 8 * sizeOfCode(code)) >> (64 - 8 * sizeOfCode(code))) : void(); }
static thread_local int savedErrno;
static JSValue argumentError() { return STATE(newExceptionType("ctypes.ArgumentError")); }
static JSValue toArgument(JSValue value, ssize index)
{
    if (PyCData* data = asData(value))
        return data->storage()->kind == Array ? ctypes_byref(data, 0) : value;
    if (isInt(value) && bitLength(value) > 64 - (intSign(value) < 0) && !int64IfFits(value))
        return overflowError("int too long to convert");
    if (typeOf(value) == TYPE(argument) || isNone(value) || isInt(value) || isBytes(value) || isStr(value))
        return typeOf(value) == TYPE(argument) ? value : isStr(value) && view(asStr(value)).contains('\0') ? valueError("embedded null character") : newArgument(isInt(value) ? 'i' : isStr(value) ? 'Z' : 'z', value);
    return notInTailPosition(toArgument(TRY_OR(return typeError("Don't know how to convert parameter %d", index + 1), TRY(substituteFor(value))), index));
}
static JSValue callForeign(void* function, Values values, int flags, PyTuple* converters, JSValue resultType, JSValue checker)
{
    TRY(AUDIT("ctypes.call_function", pyInt(at<ssize>(&function)), newTuple(values)) && (values.size() <= CTYPES_MAX_ARGCOUNT || raise(argumentError(), "too many arguments (%zi), maximum is %i", values.size(), CTYPES_MAX_ARGCOUNT)));
    Info* info = resultType ? infoOf(resultType) : nullptr;
    PyCData* boxed = info && !isFundamental(resultType) ? TRY(PyCData::create(resultType)) : nullptr;
    ssize size = info ? info->kind == Array ? 8 : info->size : 4;
    std::string classes = classesOf(info ? info->code : 'i', info, size);
    alignas(16) uint8_t buffer[32];
    uint8_t* result = boxed ? boxed->data : buffer;
    Registers registers { .x87Count = classes[0] == 'x' ? classes.size() / 2 : 0, .usedIntegers = isX86() && classes.contains('m') };
    registers.integers[isX86() ? 0 : 8] = at<uint64_t>(&result);
    ssize fixedCount = converters && converters->size() ? converters->size() : values.size();
    Vector<uint8_t, 256> stack;
    MarkedArgumentBuffer roots;
    for (ssize i = 0; i < std::ssize(values); ++i) {
        JSValue value = converters && i < converters->size() ? call(converters->at(i), values[i]) : values[i];
        roots.append(value = TRY_OR(return rephrase(argumentError(), format("argument %zd: ", i + 1)), value ? toArgument(value, i) : value));
        PyCData* data = asData(value);
        char code = data ? data->storage()->code : as<PyCArgument>(value)->code;
        ssize bytes = data ? data->storage()->size : sizeOfCode(code), align = data ? data->storage()->align : bytes >> !!strchr("FDG", code);
        std::string classes = classesOf(code, data ? data->storage() : nullptr, bytes, !isWindows || fixedCount >= std::ssize(values));
        uint8_t* source = data ? data->data : as<PyCArgument>(value)->value;
        uint8_t* copy;
        if (passesLargeValuesByReference && classes == "m") {
            roots.append(value = TRY(newBytes(bytes + align + 16)));
            memcpy(copy = std::bit_cast<uint8_t*>(roundUpToMultipleOf(std::max<ssize>(align, 16), std::bit_cast<uintptr_t>(asBytesObject(value)->data()))), source, bytes);
            source = reinterpret_cast<uint8_t*>(&copy), classes = "i", bytes = align = 8;
        }
        if (isDarwin() && isARM64() && i >= fixedCount)
            classes = "m", align = std::max<ssize>(align, 8);
        stack.resize(registers.stackSize + bytes + align + 32), registers.stack = stack.begin();
        registers.place(classes, bytes, alignOnStack(classes, code, align), [&](void* target, ssize offset, ssize count) { widen(code, static_cast<uint8_t*>(memcpy(memset(target, 0, 8), source + offset, count))); });
    }
    auto run = [&] {
        bool swaps = flags & FUNCFLAG_USE_ERRNO;
        swaps ? std::swap(errno, savedErrno) : void(), pythonCallForeign(&registers, function), swaps ? std::swap(errno, savedErrno) : void();
    };
    flags & FUNCFLAG_PYTHONAPI ? reenter(run), didRunC() : allowingThreads(run);
    if (registers.usedIntegers = registers.usedFloats = 0; TRY(!hasError()) && registers.x87Count)
        memcpy(result, registers.floats, size);
    else if (!classes.contains('m'))
        registers.place(classes, size, 8, [&](void* source, ssize offset, ssize count) { memcpy(result + offset, source, count); });
    if (!info)
        return !resultType ? pyInt(at<int>(result)) : isNone(resultType) ? None : call(resultType, pyInt(at<int>(result)));
    JSValue value = boxed ?: info->code == 'O' && at<uintptr_t>(result) ? decRef(at<uintptr_t>(result)) : TRY(loadAs(resultType, nullptr, 0, result));
    return checker ? call(checker, value) : value;
}

struct PyThunk : PyObject {
    PY_CELL(PyThunk, PyObject)
    PY_FIELDS(JSValue, callable, Info*, signature)
    ~PyThunk() { willDie(); }
    void willDie() { slot && WTF::atomicCompareExchangeStrong(std::exchange(slot, nullptr), this, static_cast<PyThunk*>(nullptr)); }
    void run(Registers& registers)
    {
        MarkedArgumentBuffer values;
        Info* type = infoOf(signature->resultType);
        std::string classesOfResult = type ? classesOf(type->code, type, type->size) : "";
        registers.usedIntegers = classesOfResult == "m";
        for (JSValue type : signature->argumentTypes->span()) {
            PyCData* data = TRY_OR(return reportUnraisable("Exception ignored while creating argument %zd for ctypes callback function %R", values.size(), callable.get()), infoOf(type) ? PyCData::create(type) : typeError("cannot build parameter of type %R", type));
            if (std::string classes = classesOf(data->storage()->code, data->storage(), data->size); passesLargeValuesByReference && classes == "m")
                registers.place("i", 8, 8, [&](void* source, ssize, ssize) { memcpy(data->data, at<void*>(source), data->size); });
            else
                registers.place(classes, data->size, alignOnStack(classes, data->storage()->code, data->storage()->align), [&](void* source, ssize offset, ssize count) { memcpy(data->data + offset, source, count); });
            values.append(TRY_OR(return reportUnraisable("Exception ignored while creating argument %zd for ctypes callback function %R", values.size(), callable.get()), cdata___ctypes_from_outparam__(data)));
        }
        alignas(16) uint8_t result[32] { };
        JSValue value = Py::apply(callable, Args(spanOf(values))), kept = value && type ? store(type->code, result, type->size, value) : value ? None : value;
        if (kept && !isNone(kept))
            incRef(toC(kept)), type->code == 'O' || warn(ty().RuntimeWarning, STR("memory leak in callback function."));
        if (hasError())
            reportUnraisable(value ? "Exception ignored while converting result of ctypes callback function %R" : "Exception ignored while calling ctypes callback function %R", callable.get());
        if (widen(TRY_VOID(type)->code, result); classesOfResult[0] > 'i')
            return void(memcpy(isWindows ? at<void*>(registers.integers) : (registers.x87Count = type->size / 16, registers.floats), result, type->size));
        registers.usedIntegers = registers.usedFloats = 0;
        registers.place(classesOfResult, type->size, 8, [&](void* target, ssize offset, ssize count) { memcpy(target, result + offset, std::max<ssize>(count, 8)); });
    }
    const void* entry()
    {
        static std::atomic<size_t> count;
        for (size_t tries = 0; tries < 64 || (tries < thunkCount && !Options::useJIT()); ++tries) {
            if (size_t next = ++count % thunkCount; !WTF::atomicCompareExchangeStrong(all + next, static_cast<PyThunk*>(nullptr), this))
                return slot = all + next, pythonForeignThunks + next;
        }
        CCallHelpers jit;
        jit.move(CCallHelpers::TrustedImmPtr(TRY(Options::useJIT() ? this : nullptr)), thunkGPR);
        jit.farJump(CCallHelpers::TrustedImmPtr(reinterpret_cast<void*>(pythonEnterFromForeign)), NoPtrTag);
        LinkBuffer buffer(jit, nullptr, LinkBuffer::Profile::Thunk, JITCompilationCanFail);
        return buffer.didFailToAllocate() ? nullptr : (code = FINALIZE_CODE(buffer, NoPtrTag, "ctypes callback"_s, "ctypes callback")).code().untaggedPtr();
    }
    MacroAssemblerCodeRef<NoPtrTag> code;
    PyThunk** slot { nullptr };
    static inline PyThunk* all[thunkCount];
};
PY_TYPE(thunk, "_ctypes.CThunkObject", PyThunk, object)
extern "C" REFERENCED_FROM_ASM WTF_INTERNAL void pythonCalledByForeign(Registers* registers, PyThunk* thunk)
{
    if (size_t index = (at<uintptr_t>(&thunk) - std::bit_cast<uintptr_t>(+pythonForeignThunks)) / 8; index < thunkCount)
        thunk = PyThunk::all[index];
    bool swaps = thunk->signature->flags & FUNCFLAG_USE_ERRNO;
    swaps ? std::swap(errno, savedErrno) : void();
    PyThread* former = ensureAttachedTo(thunk->vm().pythonRuntime);
    memset(&registers->stackSize, 0, 24), thunk->run(*registers), releaseAttachment(former), swaps ? std::swap(errno, savedErrno) : void();
}

static bool setArgumentTypes(Prototype* self, JSValue value)
{
    PoolScope poolScope;
    PyTuple* types = TRY(toTuple(value, "_argtypes_ must be a sequence of types"));
    PyList* converters = TRY(types->size() <= CTYPES_MAX_ARGCOUNT ? newList() : raise(argumentError(), "_argtypes_ has too many arguments (%zi), maximum is %i", types->size(), CTYPES_MAX_ARGCOUNT));
    for (JSValue type : tidily(types->span()))
        converters->append(TRY_OR(return typeError("item %zd in _argtypes_ has no from_param method", converters->size() + 1), TRY(getOptionalAttr(type, ID(from_param)))));
    return self->argumentTypes = types, self->converters = newTuple(converters->span()), true;
}
static bool setResultType(Prototype* self, JSValue value, const char* name) { return value && !isNone(value) && !isCallable(value) ? typeError("%s must be a type, a callable, or None", name) : (self->checker = value ? TRY(getOptionalAttr(value, ID(_check_retval_))) : value, self->resultType = value, true); }
PY_TYPE(functionType, "_ctypes.PyCFuncPtrType", PyType, ctype)
SHARE(functionType, arrayType, from_param, from_address, from_buffer, from_buffer_copy, in_dll)
INIT(functionType)(PyType* type, const Args&)
{
    Info* info = TRY(newInfo(type, Function, 8, 1));
    JSValue flags = type->dict()->get(ID(_flags_)), types = type->dict()->get(ID(_argtypes_));
    info->format = "X{}", info->flags = TRY(flags && isInt(flags) ? toInt64(flags) : typeError("class must define _flags_ which must be an integer"));
    return (!types || setArgumentTypes(info, types)) && setResultType(info, type->dict()->get(ID(_restype_)), "_restype_");
}
static bool checkParameterFlags(JSValue flags, PyTuple* types)
{
    TRY_OR(return true, flags && types);
    TRY(!isTuple(flags) ? typeError("paramflags must be a tuple or None") : as<PyTuple>(flags)->size() == types->size() || valueError("paramflags must have the same length as argtypes"));
    for (ssize i = 0; i < types->size(); ++i) {
        auto item = isTuple(as<PyTuple>(flags)->at(i)) ? as<PyTuple>(as<PyTuple>(flags)->at(i))->span() : Values();
        if (item.size() - 1 > 2 || !isInt(item[0]) || !exactInt(item[0]).isInt32() || (item.size() > 1 && !isNone(item[1]) && !isStr(item[1])))
            return typeError("paramflags must be a sequence of (int [,string [,value]]) tuples");
        if (Info* info = infoOf(types->at(i)); (exactInt(item[0]).asInt32() & 7) == 2 && !(info && (info->kind == Pointer || info->kind == Array || (info->code && strchr("PzZ", info->code)))))
            return typeError("'out' parameter %d must be a pointer type, not %s", i + 1, (isType(types->at(i)) ? asType(types->at(i)) : typeOf(types->at(i)))->name());
        TRY(0x2f >> (exactInt(item[0]).asInt32() & 7) & 1 || typeError("paramflag value %d not supported", exactInt(item[0]).asInt32()));
    }
    return true;
}
PY_TYPE(cfunction, "_ctypes.CFuncPtr", PyCData, cdata)
SHARE(cfunction, simple, bf_getbuffer, nb_bool)
NEW(cfunction)(PyType* type, const Args& args)
{
    JSValue target = TRY_OR(return PyCData::create(type), args.get(0)), flags = unlessNone(args.get(1));
    TRY(checkParseTuple(nullptr, args.positional(), 1, 1 + isTuple(target)));
    if (!isTuple(target) && !isInt(target) && !(isCallable(target) && infoOf(type) && infoOf(type)->argumentTypes))
        return typeError(isCallable(target) ? "cannot construct instance of this class: no argtypes" : "argument must be callable or integer function address");
    auto* self = TRY(PyCData::create(type));
    if (JSValue name, library; isTuple(target)) {
        TRY(parseTuple(nullptr, Args(as<PyTuple>(target)->span()), 2, name, library) && (isStr(name) || isBytes(name) || typeError("function name must be string, bytes object or integer")));
        at<void*>(self->data) = TRY(symbolIn(library, TRY(isStr(name) ? encodeUTF8(name) : as<PyBytes>(name))->chars(), ty().AttributeError, "function"));
        return TRY(checkParameterFlags(flags, self->storage()->argumentTypes)), self->parameterFlags = flags ? TRY(toTuple(flags)) : nullptr, self->keep(0, library), self;
    }
    if (isInt(target))
        return store('P', self->data, 8, target), self;
    if (JSValue result = self->storage()->resultType; !isNone(result) && !(result && infoOf(result) && infoOf(result)->code))
        return typeError("invalid result type for callback function");
    auto* thunk = make<PyThunk>(TYPE(thunk));
    thunk->callable = target, thunk->signature = self->storage(), at<const void*>(self->data) = TRY(thunk->entry() ?: memoryError());
    return self->keep(0, thunk), self;
}
SLOT(cfunction, tp_repr)(PyCData* self) { return format("<%s object at %p>", typeOf(self)->name(), self); }
SLOT(cfunction, tp_call)(PyCData* self, const Args& args)
{
    Prototype *in = self->argumentTypes ? static_cast<Prototype*>(self) : self->storage(), *out = self->resultType ? static_cast<Prototype*>(self) : self->storage();
    auto flags = self->parameterFlags && in->argumentTypes ? self->parameterFlags->span() : Values();
    PyList *values = newList(flags.empty() ? Values(args.values, args.size()) : Values()), *results = newList();
    ssize used = 0;
    TRY(!flags.empty() || !args.keywords || typeError("this function takes no keyword arguments"));
    for (JSValue entry : tidily(flags)) {
        auto item = as<PyTuple>(entry)->span();
        JSValue name = item.size() > 1 ? item[1] : None, value = item.size() > 2 ? item[2] : JSValue(), type = in->argumentTypes->at(values->size());
        if (int flag = exactInt(item[0]).asInt32() & 7; flag == 2 || flag == 5)
            value = value ?: flag == 5 ? pyInt(0) : infoOf(type)->code ? typeError("%s 'out' parameter must be passed as default value", asType(type)->name()) : call(infoOf(type)->kind == Array ? type : infoOf(type)->proto.get());
        else if (JSValue given = used < args.size() ? args[used] : isStr(name) ? args.keyword(asStr(name)) : JSValue())
            value = given, ++used;
        values->append(TRY(value ?: hasError() ? value : isStr(name) ? typeError("required argument '%S' missing", name) : typeError("not enough arguments")));
    }
    if (!flags.empty() && used != std::ssize(args.all()))
        return typeError("call takes exactly %d arguments (%zd given)", used, args.all().size());
    if (ssize required = in->converters ? in->converters->size() : values->size(); self->storage()->flags & FUNCFLAG_CDECL ? required > values->size() : required != values->size())
        return typeError("this function takes %s%d argument%s (%d given)", self->storage()->flags & FUNCFLAG_CDECL ? "at least " : "", required, required == 1 ? "" : "s", values->size());
    PyTuple* arguments = newTuple(values->span());
    noted(in->converters), noted(out->resultType), noted(out->checker);
    JSValue result = TRY(callForeign(self->pointer(), arguments->span(), self->storage()->flags, in->converters, out->resultType, out->checker));
    if (JSValue checked = self->errorCheck ? call(self->errorCheck, result, self, arguments) : arguments; checked != arguments)
        return checked;
    for (size_t i = 0, mark = pool.size; i < flags.size(); ++i, drainPool(mark)) {
        if (int flag = exactInt(as<PyTuple>(flags[i])->at(0)).asInt32(); flag & 2)
            results->append(flag & 1 ? arguments->at(i) : TRY(callMethod(arguments->at(i), ID(__ctypes_from_outparam__))));
    }
    return results->size() > 1 ? newTuple(results->span()) : results->size() ? results->at(0) : result;
}
GETTER(cfunction, errcheck)(PyCData* self) { return self->errorCheck.get() ?: None; }
SETTER(cfunction, errcheck)(PyCData* self, JSValue value) { return value && !isCallable(value) ? typeError("the errcheck attribute must be callable") : (self->errorCheck = value, true); }
GETTER(cfunction, restype)(PyCData* self) { return self->resultType.get() ?: self->storage()->resultType.get() ?: None; }
SETTER(cfunction, restype)(PyCData* self, JSValue value) { return setResultType(self, value, "restype"); }
GETTER(cfunction, argtypes)(PyCData* self) { return self->argumentTypes ? getItem(self->kept(), ID(argtypes)) : JSValue(self->storage()->argumentTypes) ?: None; }
SETTER(cfunction, argtypes)(PyCData* self, JSValue value)
{
    if (!value || isNone(value))
        return self->argumentTypes = nullptr, true;
    return checkParameterFlags(self->parameterFlags.get(), TRY(toTuple(value, "_argtypes_ must be a sequence of types"))) && setArgumentTypes(self, value) && setItem(self->kept(), ID(argtypes), value);
}

static JSValue cast(void* address, JSValue source, JSValue type)
{
    if (Info* info = infoOf(type); !info || !info->hasPointer || info->fields || info->kind == Array)
        return typeError("cast() argument 2 must be a pointer type, not %s", (isType(type) ? asType(type) : typeOf(type))->name());
    auto* result = as<PyCData>(TRY(call(type)));
    if (PyCData* data = asData(source)) {
        result->objects = data->objects = isNone(data->kept()) && !data->base ? newDict() : data->objects.get();
        TRY(!data->objects || typeOf(data->objects) != ty().dict || setItem(data->objects, idOf(data), data));
    }
    return at<void*>(result->data) = address, result;
}
static JSValue memoryViewAt(uint8_t* data, ssize size, int isReadOnly) { return TRY(AUDIT("ctypes.memoryview_at", pyInt(at<ssize>(&data)), pyInt(size), pyInt(isReadOnly))), size < 0 ? valueError("memoryview_at: size is negative (or overflowed): %zd", size) : newMemoryView(nullptr, data, size, isReadOnly); }
template<char code> static JSValue textAt(uint8_t* data, int size) { return TRY(AUDIT(code == 's' ? "ctypes.string_at" : "ctypes.wstring_at", pyInt(at<ssize>(&data)), pyInt(size))), size == -1 ? load(code, data, ssizeMax) : size < 0 ? badInternalCall() : code == 's' ? newBytes(Bytes(data, size)) : fromWide(data, size); }
struct Address : Masked<uintptr_t> { };
static bool convert(JSValue value, Address& result, Parameter) { return result.value = TRY(!isInt(value) ? typeError("an integer is required") : intSign(value) < 0 ? toInt64(value).transform([](uint64_t bits) { return bits; }) : toUInt64(value)), true; }
DEF(ctypes, __getattr__, "(name, /)")(JSValue name) { return isStr(name) && equalStrings(asStr(name), "__version__") ? TRY(deprecationWarning("'__version__' is deprecated and slated for removal in Python 3.20")), STR("1.1.0") : attributeError("module '_ctypes' has no attribute %R", name); }
DEF(ctypes, get_errno)() { return TRY(AUDIT("ctypes.get_errno")), pyInt(savedErrno); }
DEF(ctypes, set_errno, "(value, /)")(int value) { return TRY(AUDIT("ctypes.set_errno", pyInt(value))), pyInt(std::exchange(savedErrno, value)); }
DEF(ctypes, _unpickle, "(type, state, /)")(JSValue type, PyTuple* state) { return type = TRY(callMethod(type, ID(__new__), type)), TRY(!!applyMethod(type, ID(__setstate__), Args(state->span()))), type; }
static Info* infoOfEither(JSValue value, const char* complaint) { return infoOf(value) ?: infoOf(typeOf(value)) ?: typeError(complaint); }
DEF(ctypes, buffer_info)(JSValue object)
{
    Info* info = TRY(infoOfEither(object, "not a ctypes type or object"));
    return tupleOf(newStr(info->format), pyInt(info->shape.size()), newTuple(info->shape.map([](ssize extent) { return pyInt(extent); }).span()));
}
DEF(ctypes, resize)(PyCData* self, ssize size)
{
    Bytes old(self->data, std::min(size, self->size));
    return size < self->storage()->size ? valueError("minimum size is %zd", self->storage()->size) : !self->memory ? valueError("Memory cannot be resized because this object doesn't own it") : (TRY(self->allocate(size)), memcpy(self->data, old.data(), old.size()), None);
}
DEF(ctypes, dlopen, "(name, mode=0, /)")(JSValue name, int mode)
{
    const char* path = isNone(name) ? nullptr : TRY(fsConvert(name))->chars();
    return pyInt(std::bit_cast<ssize>(TRY(AUDIT("ctypes.dlopen", name) ? openLibrary(path, mode | RTLD_NOW) ?: raise(ty().OSError, "%U", decodeLocale(dlerror())) : nullptr)));
}
DEF(ctypes, dlclose, "(handle, /)")(Address handle) { return dlclose(at<void*>(&handle)) ? raise(ty().OSError, "%U", decodeLocale(dlerror())) : None; }
DEF(ctypes, dlsym, "(handle, name, /)")(Address handle, CString& name) { return pyInt(std::bit_cast<ssize>(TRY(AUDIT("ctypes.dlsym/handle", pyInt(handle.value), newStr(name.data())) ? findSymbol(at<void*>(&handle), name.data(), ty().OSError) : nullptr))); }
#if !OS(DARWIN)
DEF(ctypes, dllist)()
{
    PyList* names = newList();
    return dl_iterate_phdr([](dl_phdr_info* library, size_t, void* names) -> int { return !static_cast<PyList*>(names)->append(fsDecode(library->dlpi_name)); }, names), names;
}
#else
DEF(ctypes, _dyld_shared_cache_contains_path, "(path, /)")(JSValue path) { return pyBool(!isNone(path) && _dyld_shared_cache_contains_path(TRY(fsConvert(path))->chars())); }
#endif
DEF(ctypes, alignment)(JSValue object) { return pyInt(TRY(infoOfEither(object, "no alignment info"))->align); }
DEF(ctypes, sizeof)(JSValue object) { return pyInt(asData(object) ? asData(object)->size : TRY(infoOfEither(object, "this type has no size"))->size); }
DEF(ctypes, addressof)(PyCData* object) { return TRY(AUDIT("ctypes.addressof", object)), pyInt(at<uint64_t>(&object->data)); }
DEF(ctypes, call_function, "(function, arguments, /)")(Address function, PyTuple* arguments) { return callForeign(at<void*>(&function), arguments->span(), 0, nullptr, { }, { }); }
ALIAS(ctypes, call_cdeclfunction, ctypes, call_function)
DEF(ctypes, PyObj_FromPtr, "(address, /)")(Address address) { return TRY(AUDIT("ctypes.PyObj_FromPtr", fromC(addressFromID(address)))), fromC(addressFromID(address)); }
DEF(ctypes, Py_INCREF)(JSValue object) { return incRef(toC(object)), object; }
DEF(ctypes, Py_DECREF)(JSValue object) { return decRef(toC(object)); }
PY_MODULE(ctypes, "_ctypes")(PyModule* module)
{
    prepareForExtensions();
    for (auto [type, metatype] : { std::pair { TYPE(cstruct), TYPE(structType) }, { TYPE(cunion), TYPE(unionType) }, { TYPE(pointer), TYPE(pointerType) }, { TYPE(carray), TYPE(arrayType) }, { TYPE(simple), TYPE(simpleType) }, { TYPE(cfunction), TYPE(functionType) } })
        type->metatype = metatype, type->metatypeDidChange(), module->add(type);
    auto address = [](auto* function) { return std::bit_cast<int64_t>(function); };
    return module->add(TYPE(field)) && module->add("ArgumentError", argumentError()) && ADD_CONSTANTS(module, FUNCFLAG_CDECL, FUNCFLAG_USE_ERRNO, FUNCFLAG_USE_LASTERROR, FUNCFLAG_PYTHONAPI, RTLD_LOCAL, RTLD_GLOBAL, CTYPES_MAX_ARGCOUNT, SIZEOF_TIME_T)
        && addConstants(module, "_memmove_addr, _memset_addr, _string_at_addr, _wstring_at_addr, _cast_addr, _memoryview_at_addr", { address(memmove), address(memset), address(+[](uint8_t* data, int size) { return New(textAt<'s'>(data, size)).bits; }),
            address(+[](uint8_t* data, int size) { return New(textAt<'U'>(data, size)).bits; }), address(+[](void* data, Object source, Object type) { return New(cast(data, *source, *type)).bits; }), address(+[](uint8_t* data, ssize size, int flag) { return New(memoryViewAt(data, size, flag)).bits; }) });
}

#include "PyCTypes.inc"

} // namespace JSC::Py
