#include "config.h"
#include "PyCode.h"

namespace JSC::Py {

// A number as C lays it out.
struct Scalar {
    enum Kind : uint8_t { Signed, Unsigned, Float, ComplexFloat, Character, Other };
    JSValue load(const uint8_t* data, bool isLittleEndian = true) const
    {
        if (kind == Float || kind == ComplexFloat)
            return kind == Float ? pyFloat(unpackFloat(data, size, isLittleEndian)) : newComplex({ unpackFloat(data, size / 2, isLittleEndian), unpackFloat(data + size / 2, size / 2, isLittleEndian) });
        uint64_t bits = 0;
        memcpy(&bits, data, size);
        int shift = 64 - size * 8;
        bits = isLittleEndian ? bits << shift : std::byteswap(bits);
        if (kind == Character)
            return bits >> shift <= maxCodePoint ? characterStr(bits >> shift) : valueError("chr() arg not in range(0x110000)");
        return kind == Signed ? pyInt(static_cast<int64_t>(bits) >> shift) : pyInt(bits >> shift);
    }
    int alignment() const { return size >> (kind == ComplexFloat); }
    const char* code;
    uint8_t size;
    Kind kind;
    uint8_t machineFormat { 0 }; // As pickles of arrays name it.
};
static constexpr Scalar scalars[] = { { "b", 1, Scalar::Signed, 1 }, { "B", 1, Scalar::Unsigned, 0 }, { "u", 4, Scalar::Character, 20 }, { "w", 4, Scalar::Character, 20 }, { "h", 2, Scalar::Signed, 4 },
    { "H", 2, Scalar::Unsigned, 2 }, { "i", 4, Scalar::Signed, 8 }, { "I", 4, Scalar::Unsigned, 6 }, { "l", 8, Scalar::Signed, 12 }, { "L", 8, Scalar::Unsigned, 10 }, { "q", 8, Scalar::Signed, 12 },
    { "Q", 8, Scalar::Unsigned, 10 }, { "e", 2, Scalar::Float, 26 }, { "f", 4, Scalar::Float, 14 }, { "d", 8, Scalar::Float, 16 }, { "Zf", 8, Scalar::ComplexFloat, 22 }, { "Zd", 16, Scalar::ComplexFloat, 24 },
    { "F", 8, Scalar::ComplexFloat }, { "D", 16, Scalar::ComplexFloat }, { "x", 1, Scalar::Other }, { "c", 1, Scalar::Other }, { "s", 1, Scalar::Other }, { "p", 1, Scalar::Other }, { "?", 1, Scalar::Other },
    { "n", 8, Scalar::Signed }, { "N", 8, Scalar::Unsigned }, { "P", 8, Scalar::Unsigned } };
static constexpr auto arrayScalars = std::span(scalars).first(17);
template<typename T> static bool store(uint8_t* data, T value) { return memcpy(data, &value, sizeof(T)); }

// _struct

static JSValue structErrorType() { return STATE(newExceptionType("struct.error")); }
static Failure structError(const char* text, const auto&... arguments) { return clearError(), raise(structErrorType(), text, arguments...); }

struct PyStruct : PyObject {
    PY_CELL(PyStruct, PyObject)
    ssize size { -1 };
    ssize itemCount { -1 };
    PY_FIELDS(JSValue, format, PyBytes*, storage)
    struct Run : Scalar {
        ssize offset;
        ssize count;
        bool isLittleEndian;
    };
    std::span<const Run> runs() { return spanReinterpretCast<const Run>(storage->span()); }
    bool isReady() { return format || runtimeError("Struct object is not initialized"); }
    static JSString* formatOf(JSValue value) { return isStr(value) ? asStr(value) : isBytes(value) ? decodeASCII(asBytesObject(value)->span(), "surrogateescape") : nullptr; }
    bool setFormat(JSValue value)
    {
        JSString* string = TRY(formatOf(value) ?: typeError("Struct() argument 1 must be a str or bytes object, not %T", value));
        CString owner = TRY(isASCII(string) ? utf8(string) : valueError("non-ASCII character in struct format"));
        std::string_view text = owner.view();
        TRY(!text.contains('\0') || structError("embedded null character"));
        char order = text.find_first_of("<>!=@") ? '@' : std::exchange(text, text.substr(1))[0];
        BytesBuilder builder;
        CheckedInt64 offset, items;
        while (!(text = trimSpaces(text)).empty()) {
            ssize count = 1;
            auto [end, error] = std::from_chars(text.begin(), text.begin() + (isASCIIDigit(text[0]) ? text.size() : 0), count);
            text.remove_prefix(end - text.begin());
            if (error == std::errc::result_out_of_range || (text.empty() && owner.view().ends_with(end[-1])))
                return structError(error == std::errc() ? "repeat count given without format specifier" : "total struct size too long");
            auto* found = std::ranges::find_if(scalars, [&](auto& scalar) { return text.starts_with(scalar.code) && scalar.kind != Scalar::Character; });
            TRY(found < std::end(scalars) - (order == '@' ? 0 : 3) || structError("bad char in struct format"));
            text.remove_prefix(strlen(found->code));
            Run run { *found, offset, count, order != '>' && order != '!' };
            run.size >>= order != '@' && (*run.code | 32) == 'l';
            int padding = order == '@' ? -run.offset & (run.alignment() - 1) : 0;
            ssize runItems = *run.code == 'x' ? 0 : *run.code == 's' || *run.code == 'p' ? 1 : count;
            TRY((!(offset += CheckedInt64(count) * +run.size + padding).hasOverflowed() && !(items += runItems).hasOverflowed()) || structError("total struct size too long"));
            run.offset += padding;
            builder.append(runItems ? asByteSpan(run) : Bytes { });
        }
        storage = OWN(TRY(builder.finish()));
        format = string;
        size = offset;
        itemCount = items;
        return true;
    }
    JSValue unpack(const uint8_t* data)
    {
        PyTuple* result = TRY(newTuple(itemCount));
        for (ssize i = 0; auto& run : runs()) {
            const uint8_t* item = data + run.offset;
            if (*run.code == 's' || *run.code == 'p')
                result->set(i++, *run.code == 's' || !run.count ? newBytes(Bytes(item, run.count)) : newBytes(Bytes(item + 1, std::min<ssize>(*item, run.count - 1))));
            else {
                for (ssize j = run.count; j--; item += run.size)
                    result->set(i++, *run.code == 'c' ? newBytes(Bytes(item, 1)) : *run.code == '?' ? pyBool(!!*item) : run.load(item, run.isLittleEndian));
            }
        }
        return result;
    }
    static bool packItem(const Run& run, uint8_t* data, JSValue value)
    {
        if (*run.code == 'c')
            return isBytes(value) && asBytesObject(value)->size() == 1 ? store(data, *asBytesObject(value)->data()) : structError("char format requires a bytes object of length 1");
        if (*run.code == '?')
            return store(data, TRY(isTrue(value)));
        if (run.kind == Scalar::Float)
            return packFloat(TRY_OR(return structError("required argument is not a float"), toDouble(value)), data, run.size, run.isLittleEndian);
        if (run.kind == Scalar::ComplexFloat) {
            Complex z = TRY_OR(return structError("required argument is not a complex"), toComplex(value));
            return run.isLittleEndian ? run.size == 8 ? store(data, std::complex<float>(z)) : store(data, z) : packFloat(z.real(), data, run.size / 2, false) && packFloat(z.imag(), data + run.size / 2, run.size / 2, false);
        }
        value = TRY(hasIndex(value) ? toIndex(value) : structError("required argument is not an integer"));
        if (intToByteArray(value, { data, run.size }, run.isLittleEndian, *run.code == 'P' ? intSign(value) < 0 : run.kind == Scalar::Signed) || *run.code == 'P')
            return !hasError();
        uint64_t max = UINT64_MAX >> (64 - run.size * 8 + (run.kind == Scalar::Signed));
        return structError("'%s' format requires %zd <= number <= %zu", run.code, static_cast<int64_t>(run.kind == Scalar::Signed ? ~max : 0), max);
    }
    bool pack(uint8_t* data, Values values)
    {
        memset(data, 0, size);
        for (auto& run : runs()) {
            uint8_t* item = data + run.offset;
            if (bool hasLength = *run.code == 'p' && run.count; *run.code == 's' || *run.code == 'p') {
                JSValue value = consume(values);
                Bytes bytes = isBytes(value) ? asBytesObject(value)->span() : TRY(isByteArray(value) ? as<PyByteArray>(value) : structError("argument for '%s' must be a bytes object", run.code))->span();
                memmove(item + hasLength, bytes.data(), std::min<ssize>(bytes.size(), run.count - hasLength));
                memset(item, std::min<ssize>({ std::ssize(bytes), run.count - 1, 255 }), hasLength);
                continue;
            }
            for (JSValue value : consumeSpan(values, run.count))
                TRY(packItem(run, std::exchange(item, item + run.size), value) || (isInt(value) && errorMatches(ty().OverflowError) && structError("int too large to convert")));
        }
        return true;
    }
    uint8_t* locate(Buffer& buffer, ssize offset, bool isPacking)
    {
        if (offset < 0 && offset + size > 0)
            return structError("%s %zd bytes at offset %zd", isPacking ? "no space to pack" : "not enough data to unpack", size, offset);
        if (offset < 0 && (offset += buffer.length) < 0)
            return structError("offset %zd out of range for %zd-byte buffer", offset - buffer.length, buffer.length);
        return buffer.length - offset >= size ? buffer.data + offset : structError("%s requires a buffer of at least %zu bytes for %spacking %zd bytes at offset %zd (actual buffer size is %zd)",
            isPacking ? "pack_into" : "unpack_from", static_cast<size_t>(size) + offset, isPacking ? "" : "un", size, offset, buffer.length);
    }
    bool checkCount(const char* method, Values values) { return isReady() && (std::ssize(values) == itemCount || structError("%s expected %zd items for packing (got %zd)", method, itemCount, values.size())); }
    bool wasInitialized { false };
};
struct PyUnpackIterator : PyIndexIterator {
    PY_CELL(PyUnpackIterator, PyIndexIterator)
    PY_FIELDS(PyStruct*, layout)
    ssize length;
};
PY_TYPE(Struct, "_struct.Struct", PyStruct, object)
PY_TYPE(unpack_iterator, "_struct.unpack_iterator", PyUnpackIterator, object)
MEMBER(Struct, format, format, ReadOnly | MayBeUnset)
MEMBER(Struct, size, size)
NEW(Struct)(PyType* type, const Args& args)
{
    if (type->tp_new != TYPE(Struct)->tp_new) {
        BIND_ARGUMENTS(values, args, "Struct", 1, "format");
        auto* self = make<PyStruct>(type);
        return self->setFormat(values[0]) ? self : nullptr;
    }
    bool overridesInit = type->tp_init != TYPE(Struct)->tp_init;
    JSValue format = args.all().size() != 1 ? JSValue() : args.get(0) ?: args.keyword(ID(format));
    if (auto* self = format ? make<PyStruct>(type) : nullptr)
        return self->setFormat(format) || (overridesInit && deprecationWarning("Invalid 'format' argument for Struct.__new__(): %S", takeError())) ? self : nullptr;
    return !overridesInit || deprecationWarning(args.all().size() > 1 ? "Struct() takes at most 1 argument (%zd given)" : "Struct() missing required argument 'format' (pos 1)", args.all().size()) ? make<PyStruct>(type) : nullptr;
}
INIT(Struct)(PyStruct* self, const Args& args)
{
    if (!self->wasInitialized && typeOf(self)->tp_init == TYPE(Struct)->tp_init && self->format)
        return self->wasInitialized = true;
    BIND_ARGUMENTS(values, args, "Struct", 1, "format");
    if (JSString* format = PyStruct::formatOf(values[0]); self->format && !(format && equalStrings(format, asStr(self->format))))
        TRY(warn(ty().FutureWarning, self->wasInitialized ? STR("Re-initialization of Struct by calling the __init__() method will not work in future Python versions") : STR("Different format arguments for __new__() and __init__() methods of Struct")));
    return self->wasInitialized = TRY(self->setFormat(values[0]));
}
SLOT(Struct, tp_repr)(PyStruct* self) { return self->isReady() ? format("%s(%R)", typeOf(self)->shortName(), self->format) : nullptr; }
DEF(Struct, __sizeof__)(PyStruct* self) { return self->isReady() ? pyInt(typeOf(self)->basicSize + 32 * (self->runs().size() + 1)) : JSValue(); }
DEF(Struct, unpack)(PyStruct* self, Buffer& buffer) { return TRY(self->isReady()) && buffer.length == self->size ? self->unpack(buffer.data) : structError("unpack requires a buffer of %zd bytes", self->size); }
DEF(Struct, unpack_from)(PyStruct* self, Buffer& buffer, ssize offset) { return self->unpack(TRY(self->isReady() ? self->locate(buffer, offset, false) : nullptr)); }
DEF(Struct, iter_unpack)(PyStruct* self, JSValue object)
{
    Buffer buffer;
    TRY(self->isReady() && (self->size || structError("cannot iteratively unpack with a struct of length 0")) && buffer.acquire(object = TRY(holdBuffer(object))));
    TRY(!(buffer.length % self->size) || structError("iterative unpacking requires a buffer of a multiple of %zd bytes", self->size));
    auto* iterator = make<PyUnpackIterator>(TYPE(unpack_iterator));
    iterator->sequence = object;
    iterator->layout = self;
    iterator->length = buffer.length;
    return iterator;
}
DEF(Struct, pack)(PyStruct* self, Values values)
{
    PyBytes* result = TRY(self->checkCount("pack", values) ? newBytes(self->size) : nullptr);
    return self->pack(result->data(), values) ? result : nullptr;
}
DEF(Struct, pack_into)(PyStruct* self, WritableBuffer& buffer, ssize offset, Values values) { return noneIf(self->checkCount("pack_into", values) && self->pack(TRY(self->locate(buffer, offset, true)), values)); }
SLOT(unpack_iterator, tp_iternext)(PyUnpackIterator* self)
{
    if (Buffer buffer; self->index + self->layout->size <= self->length)
        return buffer.acquire(self->sequence) ? self->layout->unpack(buffer.data + std::exchange(self->index, self->index + self->layout->size)) : JSValue();
    return callMethod(TRY(self->sequence.take()), ID(release)), JSValue();
}
DEF(unpack_iterator, __length_hint__)(PyUnpackIterator* self) { return pyInt((self->length - self->index) / (self->layout->size ?: 1)); }

static PyDict* structCache() { return asDict(STATE(newDict())); }
static bool convert(JSValue format, PyStruct*& result, Parameter)
{
    if ((result = as<PyStruct>(TRY(structCache()->find(format = isBytes(format) ? PyStruct::formatOf(format) : format)))))
        return true;
    if (structCache()->size() >= 100)
        structCache()->clear();
    return structCache()->set(format, result = as<PyStruct>(call(TYPE(Struct), format)));
}
PY_MODULE(struct, "_struct")(PyModule* module) { return module->add(TYPE(Struct)) && module->add("error", structErrorType()); }
SHARE(struct, Struct, iter_unpack, pack, pack_into, unpack, unpack_from)
DEF(struct, calcsize)(PyStruct* format) { return pyInt(format->size); }
DEF(struct, _clearcache)() { return structCache()->clear(), None; }

// array

// Or a typed array, which has none of the fields.
struct PyArray : PyArrayFields {
    PY_CELL(PyArray, PyArrayFields)
    static PyArray* create(PyType* type, const Scalar& scalar, ssize size)
    {
        auto* self = makeWith<PyArray>(type, structureOfView<PyArray>(type, scalar.code, scalar.size));
        self->storage = TRY(size <= ssizeMax / scalar.size ? newBytes(size * scalar.size) : memoryError());
        self->scalar = &scalar;
        self->code = *scalar.code;
        self->size = size;
        return self;
    }
    bool isNative() { return !isForeign(this); }
    ssize count() { return isNative() ? size : length(); }
    const Scalar* kind() { return isNative() ? scalar : scalars + "\0\1\1\4\5\6\7\14\15\16\12\13"[toIndex(typedArrayType(JSCell::type()))]; }
    bool canWrite() { return isNative() || !isImmutable() || typeError("cannot modify read-only memory"); }
    uint8_t* pointer(ssize i) { return (isNative() ? storage->data() : static_cast<uint8_t*>(vector() ?: const_cast<char*>(""))) + i * kind()->size; }
    std::span<uint8_t> bytes() { return { pointer(0), pointer(count()) }; }
    JSValue at(ssize i) { return *kind()->code == 'd' ? pyFloat(*reinterpret_cast<double*>(pointer(i))) : *kind()->code == 'B' ? jsNumber(*pointer(i)) : kind()->load(pointer(i)); }
    bool canResize() { return (isNative() || bufferError("a typed array cannot be re-sized")) && (!hasArrayBuffer() || mayHaveEffects()) && (holdsWithoutLoans([&, oldSize = size] { return !exports && !isPinned() && size == oldSize; }) || bufferError("cannot resize an array that is exporting buffers")); }
    bool resize(ssize newSize)
    {
        TRY(newSize == count() || canResize());
        TRY_OR(return true, isNative());
        if (newSize > storage->size() / kind()->size || size >= newSize + 16) {
            storage = TRY(newSize < ssizeMax / 32 ? replacementFor(storage, bytes(), (newSize / (size && size < newSize && newSize > 100000 ? 2 : 16) + (size < 8 ? 3 : 7) + newSize) * kind()->size * !!newSize) : memoryError());
        }
        size = newSize;
        return hasArrayBuffer() ? expose() : void(), true;
    }
    bool replace(ssize start, ssize stop, Bytes items)
    {
        ssize oldSize = count(), end = start + items.size() / kind()->size;
        TRY(end > stop ? resize(count() + end - stop) : end == stop ? canWrite() : canResize());
        memmove(pointer(end), pointer(stop), (oldSize - stop) * kind()->size);
        memmove(pointer(start), items.data(), items.size());
        return resize(oldSize + end - stop);
    }
    bool encode(JSValue value, uint8_t* data)
    {
        auto as = [&]<typename T>(T item, const char* narrowType = nullptr, T min = { }, T max = { }) {
            return parseTuple(nullptr, { value }, 1, item) && (!narrowType || (item >= min && item <= max) || overflowError("%s is %s", narrowType, item < min ? "less than minimum" : "greater than maximum")) && store(data, item);
        };
        switch (*kind()->code) {
        case 'b': return as.operator()<short>(0, "signed char", INT8_MIN, INT8_MAX);
        case 'B': return as(uint8_t { });
        case 'h': return as(short { });
        case 'H': return as(0, "unsigned short", 0, UINT16_MAX);
        case 'i': return as(0);
        case 'l': case 'q': return store(data, TRY(toInt64(value, *kind()->code == 'l' ? "long" : "long long")));
        case 'I': case 'L': case 'Q':
            store(data, TRY(toUInt64(TRY(toIndex(value)), *kind()->code == 'Q' ? "unsigned long long" : "unsigned long")));
            return kind()->size == 8 || !(data[4] | data[5] | data[6] | data[7]) || overflowError("unsigned int is greater than maximum");
        case 'e': return packFloat(static_cast<float>(TRY(toDouble(value))), data, 2, true);
        case 'f': return as(0.0f);
        case 'd': return as(0.0);
        case 'Z': return kind()->size == 8 ? store(data, std::complex<float>(TRY(toComplex(value)))) : store(data, TRY(toComplex(value)));
        }
        Str text = TRY(isStr(value) ? value : typeError("array item must be a unicode character, not %T", value));
        return text.size() == 1 ? store(data, text[0]) : typeError("array item must be a unicode character, not a string of length %zd", text.size());
    }
    bool checkIndex(ssize i) { return isValidIndex(i, count()) || indexError("array assignment index out of range"); }
    bool set(ssize i, JSValue value)
    {
        if (TRY(canWrite()) && *kind()->code == 'd' && isUnboxedFloat(value) && isValidIndex(i, count()))
            return store(pointer(i), floatValue(value));
        uint8_t item[16];
        return encode(value, item) && (i < 0 || (checkIndex(i) && memcpy(pointer(i), item, kind()->size)));
    }
    bool insert(ssize i, JSValue value)
    {
        uint8_t item[16] { };
        ssize oldSize = count();
        TRY((*kind()->code == 'e' ? !!toDouble(value) : encode(value, item)) && (count() <= oldSize || replace(oldSize, count(), { })));
        i = std::clamp<ssize>(i + (i < 0 ? count() : 0), 0, count());
        return replace(i, i, { item, kind()->size }) && ((!value.isObject() && *kind()->code != 'e') || set(i, value));
    }
    Size find(JSValue value, ssize start = 0, ssize stop = ssizeMax)
    {
        for (; start < stop && start < count(); ++start) {
            if (TRY(equals(TRY(at(start)), value)))
                return start;
        }
        return -1;
    }
    bool isText(const char* method = nullptr) { return kind()->kind == Scalar::Character || (method && valueError("%s() may only be called on unicode type arrays ('u' or 'w')", method)); }
    const Scalar* scalar;
    ssize exports { 0 };
};
ONLY_WRITES(Struct, Nothing, pack, unpack, unpack_from)
ONLY_WRITES(array, Tables, append, pop)
PY_TYPE(array, "array.array", PyArray, object)
PY_TYPE(arrayiterator, "array.arrayiterator", PyIndexIterator, object)
static bool isArray(JSValue& value) { return isInstanceOf(identityOf(value), TYPE(array)) && (value = identityOf(value)); }
bool resizeArray(JSCell* array, ssize byteCount)
{
    ssize kept = std::min<ssize>(as<PyArray>(array)->bytes().size(), byteCount);
    return as<PyArray>(array)->resize(byteCount / as<PyArray>(array)->kind()->size) && (zeroSpan(as<PyArray>(array)->bytes().subspan(kept)), true);
}
static PyArray* ofSameKind(PyArray* self, JSValue other, const char* message)
{
    return !isArray(other) ? typeError(message, other) : as<PyArray>(other)->kind() == self->kind() ? as<PyArray>(other) : typeError("bad argument type for built-in operation");
}
static bool appendEach(PyArray* self, JSValue iterable)
{
    FOR_EACH(item, iterable)
        TRY(self->insert(ssizeMax, item));
    return true;
}

SLOT(array, sq_length)(PyArray* self) { return profileSite(self, ID(__len__)), self->count(); }
USE_SLOT(array, mp_length, array_sq_length)
SLOT(array, sq_item)(PyArray* self, ssize i) { return isValidIndex(i, self->count()) ? self->at(i) : indexError("array index out of range"); }
SLOT(array, sq_ass_item)(PyArray* self, ssize i, JSValue value) { return self->checkIndex(i) && (value ? self->set(i, value) : self->replace(i, i + 1, { })); }
SLOT(array, sq_contains)(PyArray* self, JSValue value) { return TRY(self->find(value)) >= 0; }
SLOT(array, sq_repeat)(PyArray* self, ssize count)
{
    ssize size = self->count(), byteCount = size * self->kind()->size;
    PyArray* result = TRY(count <= ssizeMax / (size ?: 1) ? PyArray::create(TYPE(array), *self->kind(), size * std::max<ssize>(count, 0)) : memoryError());
    if (result->count())
        repeatInPlace(static_cast<uint8_t*>(memcpy(result->pointer(0), self->pointer(0), byteCount)), byteCount, result->bytes().size());
    return result;
}
SLOT(array, sq_inplace_repeat)(PyArray* self, ssize count)
{
    TRY(count == 1 || !self->count() || count > ssizeMax / std::ssize(self->bytes()) || self->canResize());
    return self->replace(0, self->count(), as<PyArray>(TRY(array_sq_repeat(self, count)))->bytes()) ? self : nullptr;
}
DEF(array, __copy__)(PyArray* self) { return array_sq_repeat(self, 1); }
DEF(array, __deepcopy__)(PyArray* self, JSValue) { return array_sq_repeat(self, 1); }
DEF(array, extend)(PyArray* self, JSValue other)
{
    return noneIf(!isArray(other) ? appendEach(self, other) : as<PyArray>(other)->kind() == self->kind() ? self->replace(self->count(), self->count(), as<PyArray>(isForeign(other) ? TRY(array_sq_repeat(as<PyArray>(other), 1)) : other)->bytes()) : typeError("can only extend with array of same kind"));
}
SLOT(array, sq_inplace_concat)(PyArray* self, JSValue other) { return !isArray(other) ? typeError("can only extend array with array (not \"%.200s\")", other) : array_extend(self, other) ? self : nullptr; }
SLOT(array, sq_concat)(PyArray* self, JSValue other) { return array_sq_inplace_concat(as<PyArray>(TRY(array___copy__(self))), TRY(ofSameKind(self, other, "can only append array (not \"%.200s\") to array"))); }
SLOT(array, mp_subscript)(PyArray* self, JSValue key)
{
    if (ssize i = hasIndex(key) ? TRY(toSize(key, ty().IndexError)) : 0; hasIndex(key))
        return profileSite(self, ID(__getitem__)), array_sq_item(self, i + (i < 0 ? self->count() : 0));
    auto range = TRY(isSlice(key) ? as<PySlice>(key)->unpack() : typeError("array indices must be integers"));
    PyArray* result = TRY(PyArray::create(TYPE(array), *self->kind(), range.adjust(self->count())));
    for (ssize i = 0, count = range.step == 1 ? result->count() : 1; i < result->count(); i += count)
        memcpy(result->pointer(i), self->pointer(range.start + i * range.step), count * self->kind()->size);
    return result;
}
SLOT(array, mp_ass_subscript)(PyArray* self, JSValue key, JSValue value)
{
    if (ssize i = hasIndex(key) ? TRY(toSize(key, ty().IndexError)) : 0; hasIndex(key))
        return profileSite(self, ID(__setitem__)), array_sq_ass_item(self, i + (i < 0 ? self->count() : 0), value);
    auto range = TRY(isSlice(key) ? as<PySlice>(key)->unpack() : typeError("array indices must be integers"));
    ssize count = range.adjust(self->count());
    PyArray* other = TRY(ofSameKind(self, value && !(isArray(value) && (value == self || isForeign(value) || isForeign(self))) ? value : TRY(array_sq_repeat(as<PyArray>(value ?: self), !!value)), "can only assign array (not \"%.200s\") to array slice"));
    TRY(other->count() == count && (count || !self->isNative()) ? self->canWrite() : self->canResize());
    if (range.step == 1)
        return self->replace(range.start, range.start + count, other->bytes());
    TRY(!other->count() || other->count() == count || valueError("attempt to assign array of size %zd to extended slice of size %zd", other->count(), count));
    for (ssize i = 0; i < other->count(); ++i)
        memcpy(self->pointer(range.start + i * range.step), other->pointer(i), self->kind()->size);
    for (ssize i = 0, step = std::abs(range.step), removed = std::min(range.start, range.start + range.step * (count - 1)); !other->count() && i < count; removed += ++i < count ? step : 0)
        memmove(self->pointer(removed - i), self->pointer(removed + 1), (i + 1 < count ? step - 1 : self->count() - removed - 1) * self->kind()->size);
    return self->resize(self->count() - count + other->count());
}
SLOT(array, tp_richcompare)(PyArray* self, JSValue value, CompareOp op)
{
    if (!isArray(value))
        return NotImplemented;
    auto* other = as<PyArray>(value);
    ssize first = 0;
    if (auto* scalar = self->kind(); scalar == other->kind() && scalar->kind != Scalar::Float && scalar->kind != Scalar::ComplexFloat) {
        first = (std::ranges::mismatch(self->bytes(), other->bytes()).in1 - self->bytes().begin()) / scalar->size;
        if (Scalar code { "", 4, *scalar->code == 'u' && std::is_signed_v<wchar_t> ? Scalar::Signed : Scalar::Unsigned }; self->isText() && first < std::min(self->count(), other->count()))
            return richCompare(code.load(self->pointer(first)), code.load(other->pointer(first)), op);
    }
    for (ssize i = first; i < std::min(self->count(), other->count()) && (self->count() == other->count() || (op != EQ && op != NE)); ++i) {
        if (JSValue a = TRY(self->at(i)), b = TRY(other->at(i)); !TRY(equals(a, b)))
            return richCompare(a, b, op);
    }
    return pyBool(compareWith(op, self->count(), other->count()));
}
SLOT(array, bf_getbuffer)(PyArray* self, Buffer& buffer, int flags)
{
    if (!self->isNative())
        return exportForeignBuffer(self, buffer, flags);
    buffer.fill(self, self->pointer(0), self->bytes().size(), false, flags | PyBUF_WRITABLE);
    buffer.itemSize = self->kind()->size;
    buffer.shape = buffer.shape ? &self->size : nullptr;
    buffer.format = !buffer.format ? nullptr : self->isText() ? "w" : self->kind()->code;
    return ++self->exports;
}
SLOT(array, bf_releasebuffer)(PyArray* self, Buffer&) { self->isNative() ? void(--self->exports) : void(); }
SLOT(array, tp_iter)(JSValue self) { return PyIndexIterator::create(TYPE(arrayiterator), self); }
SLOT(arrayiterator, tp_iternext)(PyIndexIterator* self) { return self->sequence && self->index < as<PyArray>(self->sequence)->count() ? as<PyArray>(self->sequence)->at(self->index++) : self->finish(); }
DEF(arrayiterator, __reduce__)(PyIndexIterator* self) { return self->reduce(ID(iter), emptyTuple()); }
DEF(arrayiterator, __setstate__)(PyIndexIterator* self, JSValue state) { return self->setState(state, 0, [&] { return as<PyArray>(self->sequence)->count(); }); }
GETTER(array, typecode)(PyArray* self) { return intern(self->kind()->code); }
GETTER(array, itemsize)(PyArray* self) { return pyInt(self->kind()->size); }
DEF(array, append)(PyArray* self, JSValue value) { return noneIf(self->insert(ssizeMax, value)); }
DEF(array, insert)(PyArray* self, ssize i, JSValue value) { return noneIf(self->insert(i, value)); }
DEF(array, clear)(PyArray* self) { return noneIf(self->resize(0)); }
DEF(array, buffer_info)(PyArray* self) { return tupleOf(pyInt((self->isNative() ? self->storage->size() : !!self->possiblySharedBuffer()) ? std::bit_cast<uintptr_t>(self->pointer(0)) : 0), pyInt(self->count())); }
DEF(array, byteswap)(PyArray* self)
{
    for (auto rest = (TRY(self->canWrite()), self->bytes()); !rest.empty();)
        std::ranges::reverse(consumeSpan(rest, self->kind()->alignment()));
    return None;
}
DEF(array, reverse)(PyArray* self)
{
    for (ssize i = 0; TRY(self->canWrite()) && i < self->count() / 2; ++i)
        std::swap_ranges(self->pointer(i), self->pointer(i + 1), self->pointer(self->count() - i - 1));
    return None;
}
DEF(array, count)(PyArray* self, JSValue value)
{
    ssize count = 0;
    for (ssize i = -1; (i = TRY(self->find(value, i + 1))) >= 0;)
        ++count;
    return pyInt(count);
}
DEF(array, index)(PyArray* self, JSValue value, SliceIndexNotNone start, SliceIndexNotNone stop)
{
    ssize i = TRY(self->find(value, start < 0 ? std::max<ssize>(start + self->count(), 0) : +start, stop + (stop < 0 ? self->count() : 0)));
    return i >= 0 ? pyInt(i) : valueError("array.index(x): x not in array");
}
DEF(array, remove)(PyArray* self, JSValue value)
{
    ssize i = TRY(self->find(value));
    return i >= 0 ? noneIf(i >= self->count() || self->replace(i, i + 1, { })) : valueError("array.remove(x): x not in array");
}
DEF(array, pop)(PyArray* self, ssize i)
{
    JSValue item = TRY(isValidIndex(i += i < 0 ? self->count() : 0, self->count()) ? self->at(i) : indexError(self->count() ? "pop index out of range" : "pop from empty array"));
    return self->replace(i, i + 1, { }) ? item : JSValue();
}
static JSValue appendBytes(PyArray* self, Bytes bytes) { return bytes.size() % self->kind()->size ? valueError("bytes length not a multiple of item size") : noneIf(self->replace(self->count(), self->count(), bytes)); }
DEF(array, frombytes)(PyArray* self, Buffer& buffer) { return buffer.itemSize == 1 ? appendBytes(self, buffer.span()) : typeError("a bytes-like object is required"); }
DEF(array, tobytes)(PyArray* self) { return newBytes(self->bytes()); }
DEF(array, fromfile)(PyArray* self, JSValue file, NonNegative count)
{
    JSValue data = TRY(count <= ssizeMax / self->kind()->size ? callAttr(file, ID(read), pyInt(count * self->kind()->size)) : memoryError());
    TRY(!!(isBytes(data) ? call(TYPE(array)->lookup(ID(frombytes)), self, data) : typeError("read() didn't return bytes")));
    return asBytesObject(data)->size() == count * self->kind()->size ? None : raise(ty().EOFError, "read() didn't return enough bytes");
}
DEF(array, tofile)(PyArray* self, JSValue file)
{
    for (size_t i = 0, size = self->bytes().size(); i < (size = std::min(size, self->bytes().size())); i += 64 * KB)
        TRY(!!callMethod(file, ID(write), newBytes(self->bytes().subspan(i, std::min(64 * KB, size - i)))));
    return None;
}
DEF(array, fromlist)(PyArray* self, JSValue value)
{
    PyList* list = TRY(givesList(value) ? asList(value) : typeError("arg must be list"));
    ssize oldSize = self->count(), count = list->size();
    TRY(self->resize(oldSize + count));
    memset(self->pointer(oldSize), 0, count * self->kind()->size);
    for (ssize i = 0; i < count; ++i)
        TRY_OR(return (self->resize(oldSize), JSValue()), self->set(self->count() - count + i, list->at(i)) && (count == list->size() || runtimeError("list changed size during iteration")));
    return None;
}
DEF(array, tolist)(PyArray* self) { return toList(array_tp_iter(self)); }
DEF(array, fromunicode)(PyArray* self, JSString* text) { return self->isText("fromunicode") ? appendBytes(self, TRY(encodeUTF32(text, "surrogatepass", -1))->span()) : JSValue(); }
DEF(array, tounicode)(PyArray* self)
{
    if (TRY(self->isText("tounicode")) && *self->kind()->code == 'w')
        return decode(self->bytes(), "utf-32", nullptr);
    auto characters = spanReinterpretCast<const char32_t>(self->bytes());
    auto invalid = std::ranges::find_if(characters, [](char32_t c) { return c > maxCodePoint; });
    return invalid == characters.end() ? newStr(characters) : valueError("character U+%x is not in range [U+0000; U+10ffff]", *invalid);
}
SLOT(array, tp_repr)(PyArray* self) { return format(self->count() ? "%s('%s', %R)" : "%s('%s')", typeOf(self)->shortName(), self->kind()->code, TRY(self->isText() ? array_tounicode(self) : array_tolist(self))); }
DEF(array, __sizeof__)(PyArray* self) { return pyInt(typeOf(self)->basicSize + (self->isNative() ? self->storage->size() : self->bytes().size())); }
DEF(array, __reduce_ex__)(PyArray* self, JSValue value)
{
    JSValue reconstructor = TRY(STATE(importAttr(ID(array), ID(_array_reconstructor))));
    int64_t protocol = TRY(isInt(value) ? toInt64(value) : typeError("__reduce_ex__ argument should be an integer"));
    JSValue dict = orNone(TRY(getOptionalAttr(self, ID(__dict__))));
    if (protocol < 3)
        return tupleOf(typeOf(self), tupleOf(array_get_typecode(self), TRY(array_tolist(self))), dict);
    return tupleOf(reconstructor, tupleOf(typeOf(self), array_get_typecode(self), pyInt(self->kind()->machineFormat), TRY(array_tobytes(self))), dict);
}
static JSValue newArray(PyType* type, const CString& code, JSValue initial)
{
    TRY(AUDIT("array.__new__", newStr(code.view()), orNone(initial)) && (code != "u" || deprecationWarning("The 'u' type code is deprecated and will be removed in Python 3.16")));
    if (initial && code != "u" && code != "w" && (isStr(initial) || (isArray(initial) && as<PyArray>(initial)->isText())))
        return typeError("cannot use a %s to initialize an array with typecode '%s'", isStr(initial) ? "str" : "unicode array", code);
    if (initial && !isList(initial) && !isTuple(initial) && !isBytes(initial) && !isByteArray(initial) && !isStr(initial) && !isArray(initial))
        initial = TRY(iter(initial));
    auto scalar = std::ranges::find(arrayScalars, code.view(), &Scalar::code);
    TRY(scalar != arrayScalars.end() || valueError("bad typecode (must be b, B, u, w, h, H, i, I, l, L, q, Q, e, f, d, Zf or Zd)"));
    bool isSized = !initial || isList(initial) || isTuple(initial);
    PyArray* self = TRY(PyArray::create(type, *scalar, initial && isSized ? FastSequence(initial).size() : 0));
    for (ssize i = 0; i < self->count(); ++i)
        TRY(self->set(i, TRY(sequenceItem(initial, i))));
    if (Buffer buffer; !isSized && (isBytes(initial) || isByteArray(initial) || (isArray(initial) && as<PyArray>(initial)->kind() == self->kind())))
        return buffer.acquire(initial) && appendBytes(self, buffer.span()) ? self : nullptr;
    if (!isSized && isStr(initial))
        return self->storage = OWN(TRY(encodeUTF32(initial, "surrogatepass", -1))), self->size = self->storage->size() / 4, self;
    return isSized || appendEach(self, initial) ? self : nullptr;
}
NEW(array)(PyType* type, const Args& args)
{
    CString code;
    JSValue initial;
    return noKeywords("array.array", argsForNew(type, TYPE(array), args, false)) && parseTuple("array", args.positional(), 1, code, initial) ? newArray(type, code, initial) : JSValue();
}
PY_MODULE(arrays, "array")(PyModule* module)
{
    return module->add("ArrayType", TYPE(array)) && callAttr(TRY(importAttr(STR("collections.abc"), ID(MutableSequence))), ID(register), TYPE(array)) && module->add(TYPE(array))
        && module->add("typecodes", split(STR("b B u w h H i I l L q Q e f d Zf Zd"), nullptr)->toTuple());
}
DEF(arrays, _array_reconstructor)(JSValue type, const CString& code, int machineFormat, JSValue items)
{
    if (!isType(type) || !asType(type)->isSubtypeOf(TYPE(array)))
        return isType(type) ? typeError("%.200s is not a subtype of array.array", asType(type)) : typeError("first argument must be a type object, not %.200s", type);
    auto scalar = std::ranges::find(arrayScalars, code.view(), &Scalar::code);
    if (scalar == arrayScalars.end() || !isValidIndex(machineFormat, 28))
        return valueError(scalar == arrayScalars.end() ? "second argument must be a valid type code" : "third argument must be a valid machine format code.");
    Bytes bytes = TRY(isBytes(items) ? asBytesObject(items) : typeError("fourth argument should be bytes, not %.200s", items))->span();
    if (machineFormat == scalar->machineFormat)
        return newArray(asType(type), code, items);
    if (isValidIndex(machineFormat - 18, 4) && TRY(!(bytes.size() % (machineFormat < 20 ? 4 : 8)) || valueError("string length not a multiple of item size")))
        return newArray(asType(type), code, TRY(decode(bytes, std::array { "utf-16-le", "utf-16-be", "utf-32-le", "utf-32-be" }[machineFormat - 18], nullptr)));
    auto& source = *std::ranges::find(arrayScalars | std::views::reverse, machineFormat < 2 ? machineFormat : machineFormat & ~1, &Scalar::machineFormat);
    TRY(!(bytes.size() % source.size) || valueError("string length not a multiple of item size"));
    PyList* converted = newList();
    while (!bytes.empty())
        converted->append(source.load(consumeSpan(bytes, source.size).data(), !(machineFormat & 1)));
    return newArray(asType(type), source.kind < Scalar::Float ? CString(source.code) : code, converted);
}

// binascii

static JSValue encodingErrorType() { return STATE(newExceptionType("binascii.Error", ty().ValueError)); }
static Failure encodingError(const char* text, const auto&... arguments) { return raise(encodingErrorType(), text, arguments...); }
struct ASCIIBuffer : Buffer { };
static bool convert(JSValue value, ASCIIBuffer& result, Parameter)
{
    if (isStr(value))
        return isASCII(asStr(value)) ? result.acquire(TRY(encodeASCII(value))) : valueError("string argument should contain only ASCII characters");
    return result.acquire(value) || (clearError(), typeError("argument should be bytes, buffer or ASCII string, not '%.100s'", value));
}
#define UPPER "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
#define LOWER "abcdefghijklmnopqrstuvwxyz"
#define DIGITS "0123456789"
constexpr std::string_view base64 = UPPER LOWER DIGITS "+/", base32 = UPPER "234567", base85 = DIGITS UPPER LOWER "!#$%&()*+-;<=>?@^_`{|}~", printable = " !\"#$%&'()*+,-./" DIGITS ":;<=>?@" UPPER "[\\]^_`" LOWER;
constexpr std::string_view ascii85 = printable.substr(1, 85);
static const char* alphabetOr(std::string_view standard, Bytes given) { return !given.data() ? standard.data() : given.size() == standard.size() ? textOf(given).data() : valueError("alphabet must have length %d", standard.size()); }
static std::optional<std::array<uint8_t, 256>> digitValues(std::string_view standard, PyBytes* given)
{
    const char* alphabet = TRY(alphabetOr(standard, given ? given->span() : Bytes { }));
    std::array<uint8_t, 256> values;
    values.fill(255);
    for (size_t i = 0; i < standard.size(); ++i)
        values[static_cast<uint8_t>(alphabet[i])] = i;
    return values;
}
static PyBytes* wrapLines(BytesBuilder& text, size_t width, size_t groupSize, const char* end = "")
{
    BytesBuilder lines;
    for (Bytes rest = width ? text.span() : Bytes { }; !rest.empty(); lines.append(rest.empty() ? "" : "\n"))
        lines.append(consumeSpan(rest, std::min(rest.size(), std::max(width / groupSize * groupSize, groupSize))));
    BytesBuilder& result = width && !text.hasOverflowed() ? lines : text;
    return result.append(end), result.finish();
}

template<int bits> constexpr int digitsPerGroup = std::lcm(bits, 8) / bits;
template<int bits> static void encodeBits(BytesBuilder& result, Bytes data, const char* alphabet, char padding)
{
    size_t digits = (data.size() * 8 + bits - 1) / bits;
    uint8_t* out = TRY_VOID(result.extend(digits));
    unsigned pending = 0, count = 0;
    for (uint8_t byte : data) {
        for (pending = pending << 8 | byte, count += 8; count >= bits;)
            *out++ = alphabet[pending >> (count -= bits) & ((1 << bits) - 1)];
    }
    if (count)
        *out = alphabet[pending << (bits - count) & ((1 << bits) - 1)];
    result.appendRepeated(padding, padding ? -digits % digitsPerGroup<bits> : 0);
}
template<int bits> static JSValue decodeBits(Bytes text, std::array<uint8_t, 256> values, bool isStrict, bool isPadded, Bytes ignored, bool mustBeCanonical)
{
    constexpr int group = digitsPerGroup<bits>;
    auto ignores = [&](char c) { return !isStrict || textOf(ignored).contains(c); };
    BytesBuilder result;
    result.reserve(text.size() * bits / 8);
    values['='] = 255;
    int position = 0, pads = 0, count = 0, pending = 0;
    for (uint8_t c : text) {
        if (values[c] != 255) {
            TRY(!pads || ignores('=') || encodingError(position + pads == group ? "Excess data after padding" : "Discontinuous padding not allowed"));
            pending = pending << bits | values[c];
            if ((count += bits) >= 8)
                result.append(std::exchange(pending, pending & ((1 << (count - 8)) - 1)) >> (count - 8));
            count %= 8;
            pads *= (++position %= group) && bits == 5;
        } else if (!isPadded || c != '=')
            TRY(ignores(c) || encodingError(c == '=' ? "Padding not allowed" : "Only base%d data is allowed", 1 << bits));
        else if (!(position + ++pads <= group && position && count < bits) && !ignores(c) && TRY(count >= bits || encodingError(position || result.size() ? "Excess padding not allowed" : "Leading padding not allowed")))
            break;
    }
    if (count >= bits)
        return encodingError("Invalid base%d-encoded string: number of data characters (%zd) cannot be %s more than a multiple of %d", 1 << bits, result.size() / (group * bits / 8) * group + position, bits == 6 ? "1" : "1, 3, or 6", group);
    return isPadded && position && position + pads < group ? encodingError("Incorrect padding") : mustBeCanonical && pending ? encodingError("Non-zero padding bits") : result.finish();
}
static void encode85(BytesBuilder& result, Bytes data, const char* alphabet, bool pads, bool foldsZeros = false, bool foldsSpaces = false)
{
    while (size_t count = std::min<size_t>(data.size(), 4)) {
        uint32_t group = 0;
        memcpy(&group, consumeSpan(data, count).data(), count);
        if (group ? foldsSpaces && group == 0x20202020 : foldsZeros && (pads || count == 4))
            result.append(group ? 'y' : 'z');
        else {
            for (uint32_t power = 85 * 85 * 85 * 85, digits = pads ? 5 : count + 1; digits--; power /= 85)
                result.append(alphabet[std::byteswap(group) / power % 85]);
        }
    }
}
static JSValue decode85(Bytes text, const std::array<uint8_t, 256>& values, Bytes ignored, bool mustBeCanonical, bool isAscii85 = false, bool foldsSpaces = false)
{
    BytesBuilder result;
    uint64_t group = 0, power = 1;
    for (size_t i = 0, position = 0; i < text.size() || position; ++i) {
        size_t missing = i < text.size() ? 0 : i + 1 - text.size();
        uint8_t c = missing ? 0 : text[i];
        if (isAscii85 && (c == 'z' || (c == 'y' && foldsSpaces)))
            result.appendRepeated(c == 'y' ? ' ' : 0, TRY(!position || encodingError("'%c' inside Ascii85 5-tuple", c)) * 4);
        else if (!missing && values[c] == 255)
            TRY(textOf(ignored).contains(c) || (isAscii85 ? encodingError("Non-Ascii85 digit found: %c", c) : encodingError("bad Base85 character at position %zd", i)));
        else if (group = group * 85 + (missing ? 84 : values[c]), power *= missing ? 85 : 1; !(++position %= 5)) {
            TRY(group <= UINT32_MAX || encodingError(isAscii85 ? "Ascii85 overflow" : "Base85 overflow in hunk starting at byte %zd", i / 5 * 5));
            TRY(missing < 4 || encodingError("Incomplete %s85 group", isAscii85 ? "Ascii" : "Base"));
            TRY(!mustBeCanonical || (isAscii85 && !group ? encodingError("Non-canonical encoding, use 'z' for all-zero groups") : (group >> missing * 8 << missing * 8) / power == group / power || encodingError("Non-zero padding bits")));
            result.append(asByteSpan(std::byteswap<uint32_t>(std::exchange(group, 0))).first(4 - missing));
        }
    }
    return result.finish();
}

PY_MODULE(binascii, "binascii")(PyModule* module)
{
    module->add("Error", encodingErrorType());
    module->add("Incomplete", newExceptionType("binascii.Incomplete"));
    for (auto [name, alphabet] : { std::pair { "BASE64", base64 }, { "URLSAFE_BASE64", UPPER LOWER DIGITS "-_" }, { "CRYPT", "./" DIGITS UPPER LOWER }, { "UU", printable.substr(0, 64) },
        { "BINHEX", "!\"#$%&'()*+,-012345689@ABCDEFGHIJKLMNPQRSTUVXYZ[`abcdefhijklmpqr" }, { "BASE85", base85 }, { "ASCII85", ascii85 }, { "Z85", DIGITS LOWER UPPER ".-:+=^!/*?&<>()[]{}@%$#" }, { "BASE32", base32 },
        { "BASE32HEX", base85.substr(0, 32) } })
        module->dict->set(format("%s_ALPHABET", name), newBytes(alphabet));
    return true;
}
DEF(binascii, a2b_uu)(ASCIIBuffer& data)
{
    TRY(data.length || encodingError("Missing length byte"));
    BytesBuilder result;
    Bytes text = data.span().subspan(1);
    for (unsigned pending = 0, count = 0; result.size() < ((*data.data - ' ') & 63); count %= 8) {
        uint8_t c = text.empty() ? ' ' : consume(text);
        pending = pending << 6 | (c == '\n' || c == '\r' ? 0 : TRY(isValidIndex(c - ' ', 65) || encodingError("Illegal char")) * (c - ' ') & 63);
        if ((count += 6) >= 8)
            result.append(pending >> (count - 8));
    }
    return textOf(text).find_first_not_of(" `\n\r") == std::string_view::npos ? result.finish() : encodingError("Trailing garbage");
}
DEF(binascii, b2a_uu)(Buffer& data, bool usesBacktick)
{
    TRY(data.length <= 45 || encodingError("At most 45 bytes at once"));
    BytesBuilder result;
    result.append(' ' + data.length);
    encodeBits<6>(result, data.span(), printable.data(), ' ');
    std::replace(result.data(), result.data() + result.size(), ' ', usesBacktick ? '`' : ' ');
    return wrapLines(result, 0, 4, "\n");
}
DEF(binascii, a2b_base64)(ASCIIBuffer& data, Opt<bool> isStrict, bool isPadded, PyBytes* alphabet /* = { } */, Buffer& ignored, bool mustBeCanonical)
{
    return decodeBits<6>(data.span(), TRY(digitValues(base64, alphabet)), isStrict.value_or(!!ignored), isPadded, ignored.span(), mustBeCanonical);
}
DEF(binascii, a2b_base32)(ASCIIBuffer& data, bool isPadded, PyBytes* alphabet /* = { } */, Buffer& ignored, bool mustBeCanonical)
{
    return decodeBits<5>(data.span(), TRY(digitValues(base32, alphabet)), true, isPadded, ignored.span(), mustBeCanonical);
}
DEF(binascii, a2b_base85)(ASCIIBuffer& data, PyBytes* alphabet /* = { } */, Buffer& ignored, bool mustBeCanonical) { return decode85(data.span(), TRY(digitValues(base85, alphabet)), ignored.span(), mustBeCanonical); }
DEF(binascii, a2b_ascii85)(ASCIIBuffer& data, bool foldsSpaces, bool isFramed, Buffer& ignored, bool mustBeCanonical)
{
    std::string_view text = textOf(data.span());
    text.remove_suffix(TRY(!isFramed || text.ends_with("~>") || encodingError("Ascii85 encoded byte sequences must end with b'~>'")) * isFramed * 2);
    return decode85(bytesOf(text.substr(isFramed && text.starts_with("<~") ? 2 : 0)), *digitValues(ascii85, nullptr), ignored.span(), mustBeCanonical, true, foldsSpaces);
}
DEF(binascii, b2a_base64)(Buffer& data, bool isPadded, size_t width, bool endsLine, Buffer& alphabet /* = { } */)
{
    BytesBuilder result;
    encodeBits<6>(result, data.span(), TRY(alphabetOr(base64, alphabet.span())), isPadded ? '=' : 0);
    return wrapLines(result, width, 4, endsLine ? "\n" : "");
}
DEF(binascii, b2a_base32)(Buffer& data, bool isPadded, size_t width, Buffer& alphabet /* = { } */)
{
    BytesBuilder result;
    encodeBits<5>(result, data.span(), TRY(alphabetOr(base32, alphabet.span())), isPadded ? '=' : 0);
    return wrapLines(result, width, 8);
}
DEF(binascii, b2a_base85)(Buffer& data, bool pads, size_t width, Buffer& alphabet /* = { } */)
{
    BytesBuilder result;
    encode85(result, data.span(), TRY(alphabetOr(base85, alphabet.span())), pads);
    return wrapLines(result, width, 5);
}
DEF(binascii, b2a_ascii85)(Buffer& data, bool foldsSpaces, size_t width, bool pads, bool isFramed)
{
    BytesBuilder text;
    text.append(isFramed ? "<~" : "");
    encode85(text, data.span(), ascii85.data(), pads, true, foldsSpaces);
    text.append(isFramed ? "~>" : "");
    PyBytes* result = TRY(wrapLines(text, width + (isFramed && width == 1), 1));
    if (uint8_t* end = result->data() + result->size(); isFramed && end[-2] == '\n')
        std::swap(end[-2], end[-3]);
    return result;
}
DEF(binascii, a2b_hex)(ASCIIBuffer& data, Buffer& ignored)
{
    BytesBuilder result;
    uint8_t first = 0;
    for (uint8_t c : data.span()) {
        if (!isASCIIHexDigit(c))
            TRY(textOf(ignored.span()).contains(c) || encodingError("Non-hexadecimal digit found"));
        else if (uint8_t high = std::exchange(first, first ? 0 : c))
            result.append(toASCIIHexValue(high, c));
    }
    return first ? encodingError("Odd number of hexadecimal digits") : result.finish();
}
ALIAS(binascii, unhexlify, binascii, a2b_hex)
DEF(binascii, b2a_hex)(Buffer& data, JSValue separator, ssize groupSize) { return hexWithSeparator(data.span(), separator, groupSize, true); }
ALIAS(binascii, hexlify, binascii, b2a_hex)
DEF(binascii, crc_hqx)(Buffer& data, Masked<unsigned> initial)
{
    uint16_t crc = initial;
    for (uint8_t byte : data.span()) {
        unsigned x = crc >> 8 ^ byte;
        x ^= x >> 4;
        crc = crc << 8 ^ x << 12 ^ x << 5 ^ x;
    }
    return pyInt(crc);
}
DEF(binascii, crc32)(Buffer& data, Masked<unsigned> initial)
{
    static constexpr auto table = [] {
        std::array<uint32_t, 256> table;
        for (uint32_t i = 0, value = 0; i < 256; table[i] = value, value = ++i) {
            for (int bit = 8; bit--;)
                value = value >> 1 ^ (value & 1 ? 0xedb88320 : 0);
        }
        return table;
    }();
    return pyInt(~std::accumulate(data.data, data.data + data.length, ~initial, [](uint32_t crc, uint8_t byte) { return table[(crc ^ byte) & 255] ^ crc >> 8; }));
}
DEF(binascii, a2b_qp)(ASCIIBuffer& data, bool isHeader)
{
    BytesBuilder result;
    for (Bytes text = data.span(); !text.empty();) {
        if (uint8_t c = consume(text); c != '=')
            result.append(isHeader && c == '_' ? ' ' : c);
        else if (text.empty() || text[0] == '\n' || text[0] == '\r')
            skip(text, std::min(textOf(text).find('\n'), text.size() - 1) + 1);
        else if (text.size() > 1 && isASCIIHexDigit(text[0]) && isASCIIHexDigit(text[1])) {
            result.append(toASCIIHexValue(text[0], text[1]));
            skip(text, 2);
        } else
            result.append(text[0] == '=' ? consume(text) : c);
    }
    return result.finish();
}
DEF(binascii, b2a_qp)(Buffer& data, bool quotesTabs, bool isText, bool isHeader)
{
    std::string_view text = textOf(data.span()), newline = text.substr(0, text.find('\n') + 1).ends_with("\r\n") ? "\r\n" : "\n";
    BytesBuilder result;
    auto quote = [&](uint8_t c) { result.append(std::string { '=', upperNibbleToASCIIHexDigit(c), lowerNibbleToASCIIHexDigit(c) }); };
    for (size_t i = 0, column = 0; i < text.size(); ++i) {
        bool isLast = i + 1 == text.size();
        uint8_t c = text[i], next = isLast ? 0 : text[i + 1];
        bool needsQuoting = c > 126 || c == '=' || (isHeader && c == '_') || (c == '.' && !column && (!next || next == '\n' || next == '\r')) || (c == '\r' || c == '\n' ? !isText : c == '\t' || c == ' ' ? isLast || quotesTabs : c < 33);
        if (isText && (c == '\n' || (c == '\r' && next == '\n'))) {
            if (uint8_t last = result.size() ? result.span().back() : 0; last == ' ' || last == '\t') {
                result.shrink(result.size() - 1);
                quote(last);
            }
            result.append(newline);
            column = 0;
            i += c == '\r';
            continue;
        }
        if (needsQuoting ? column + 3 >= 76 : !isLast && next != '\n' && column + 1 >= 76) {
            result.append('=');
            result.append(newline);
            column = 0;
        }
        needsQuoting ? quote(c) : result.append(isHeader && c == ' ' ? '_' : c);
        column += needsQuoting ? 3 : 1;
    }
    return result.finish();
}

#include "PyBinary.inc"

} // namespace JSC::Py
