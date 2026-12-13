#include "config.h"
#include "Py.h"

#include "PyStringLib.h"
#include <sys/mman.h>
#include <wtf/OSAllocator.h>

namespace JSC::Py {

using namespace StringLib;

PY_STATIC(spareBytes) // What a read was given more room in than it needed.
PyBytes* PyBytes::create(PyType* type, ssize size)
{
    if (size >= 4096 && type == ty().bytes && spareBytes() && as<PyBytes>(spareBytes())->size() == size)
        return as<PyBytes>(spareBytes().take());
    VM& vm = Py::vm();
    if (!size && type == ty().bytes && emptyBytes())
        return emptyBytes();
    if (size > ssizeMax - 33)
        return overflowError("byte string is too large");
    Structure* structure = type->instanceStructure();
    void* memory = size < 1LL << 46 ? vm.cellSpace().allocate(vm, roundUpToMultipleOf<16>(sizeof(PyBytes) + size + 1), nullptr, AllocationFailureMode::ReturnNull) : nullptr;
    if (!memory)
        return memoryError();
    auto* bytes = new (NotNull, memory) PyBytes(vm, structure);
    *reinterpret_cast<uint64_t*>(bytes->data() + (size & ~7)) = 0;
    vm.mutatorFence();
    bytes->expose(bytes->data(), size), type->hidesItems ? bytes->intercept() : void();
    return type->spec ? neverCount(bytes), bytes : didAllocate(type, noteNew(bytes));
}

PyBytes* PyBytes::shrink(ssize size)
{
    if (size <= 1 || byteCount - size > size / 4 + 32) {
        PyBytes* copy = newBytes(span().first(size));
        if (byteCount >= 4096 && byteCount <= 1 << 24 && !Py::vm().heap.isObservedByPython)
            spareBytes() = this;
        return copy;
    }
    expose(data(), size);
    data()[size] = 0;
    return this;
}

PyBytes* replacementFor(PyBytes* unshared, Bytes kept, ssize size)
{
    if (unshared && vm().heap.isObservedByPython) [[unlikely]]
        forgetAllocation(unshared);
    PyBytes* result = TRY(newBytes(size));
    memcpy(result->data(), kept.data(), std::min<ssize>(kept.size(), size));
    return unshared && unshared->size() >= unlessStressed(MB) ? abandonStorage(unshared) : void(), result;
}

static void fillWithZeros(std::span<uint8_t> bytes)
{
#if OS(LINUX)
    if (bytes.size() >= 32 * MB) {
        size_t head = -std::bit_cast<size_t>(bytes.data()) % pageSize(), pages = roundDownToMultipleOf(pageSize(), bytes.size() - head);
        if (!madvise(bytes.data() + head, pages, MADV_DONTNEED))
            zeroSpan(bytes.first(head)), bytes = bytes.subspan(head + pages);
    }
#endif
    zeroSpan(bytes);
}

static PyBytes* copyOf(PyType* type, Bytes source)
{
    PyBytes* result = TRY(PyBytes::create(type, source.size()));
    std::ranges::copy(source, result->data());
    return result;
}

PyBytes* newBytes(Bytes source)
{
    if (source.size() != 1)
        return copyOf(ty().bytes, source);
    PyTuple* singles = asTuple(LAZY(newTuple(256)));
    if (!singles->at(source[0]))
        singles->set(source[0], copyOf(ty().bytes, source));
    return as<PyBytes>(singles->at(source[0]));
}

bool BytesBuilder::grow(ssize count)
{
    ssize capacity = std::max(m_size + std::min<ssize>(count, 1LL << 60), m_size * 2);
    if (m_failed || !(m_object = replacementFor(m_object, span(), capacity))) {
        if (!std::exchange(m_failed, true))
            clearError(), m_isTooLarge = count > ssizeMax - 33;
        return false;
    }
    m_data = m_object->data();
    m_capacity = capacity;
    return true;
}

PyBytes* BytesBuilder::finish() { return m_isTooLarge ? overflowError("byte string is too large") : m_failed ? memoryError() : m_object ? m_object->shrink(m_size) : newBytes(span()); }
static ssize sipHash13(Bytes bytes)
{
    auto [k0, k1] = rt().sipHashKey;
    uint64_t v0 = k0 ^ 0x736f6d6570736575, v1 = k1 ^ 0x646f72616e646f6d, v2 = k0 ^ 0x6c7967656e657261, v3 = k1 ^ 0x7465646279746573, last = bytes.size() << 56;
    auto halfRound = [&](uint64_t& a, uint64_t& c, int s, int t) {
        v1 = std::rotl(v1, s) ^ (a += v1);
        v3 = std::rotl(v3, t) ^ (c += v3);
        a = std::rotl(a, 32);
    };
    auto round = [&](uint64_t word) {
        v3 ^= word;
        halfRound(v0, v2, 13, 16);
        halfRound(v2, v0, 17, 21);
        v0 ^= word;
    };
    while (bytes.size() >= 8)
        round(WTF::unalignedLoad<uint64_t>(consumeSpan(bytes, 8).data()));
    memcpy(&last, bytes.data(), bytes.size());
    round(last);
    v2 ^= 0xff;
    round(0), round(0), round(0);
    return std::min<uint64_t>(v0 ^ v1 ^ v2 ^ v3, -2);
}

ssize reproducibleHash(JSString* string)
{
    auto& [impl, hash] = rt().reproducibleHashes[std::bit_cast<uintptr_t>(implOf(string)) / 16 % rt().reproducibleHashes.size()];
    if (impl == implOf(string))
        return hash;
    Str text(string);
    impl = implOf(string);
    return hash = text.width() == 1 ? hashBytes(asBytes(text.span<Latin1Character>())) : text.visit([&, max = text.maxCharacter()](auto characters) {
        auto hashAs = [&]<typename T>(T) { return hashBytes(asBytes(Vector<T>(characters.size(), [&](size_t i) { return T(characters[i]); }).span())); };
        return max < 0x100 ? hashAs(uint8_t()) : max < 0x10000 ? hashAs(char16_t()) : hashAs(char32_t());
    });
}

ssize hashBytes(Bytes bytes) { return bytes.empty() ? 0 : !rt().hashSeed ? sipHash13(bytes) : mixHash(StringHasher::computeHashAndMaskTop8Bits(byteCast<Latin1Character>(bytes))); }

PyByteArray::PyByteArray(VM& vm, Structure* structure) : Base(vm, ConstructionContext(structure, 0, nullptr)) { expose(emptyBytes()->data(), 0), PyType::of(structure)->hidesItems ? intercept() : void(); }

constexpr const char* hasExports = "Existing exports of data: object cannot be re-sized";
bool PyByteArray::canWrite() { return !isImmutable() || typeError("cannot modify read-only memory"); }
bool PyByteArray::canResizeSlow()
{
    TRY(mayHaveEffects());
    ArrayBuffer* buffer = hasArrayBuffer() ? existingBuffer() : nullptr;
    if (!isNative() && (mode() != ResizableNonSharedAutoLengthWastefulTypedArray || isOutOfBounds() || buffer->isWasmMemory() || (buffer->owner() && !isByteArray(buffer->owner()))))
        return bufferError("'%T' object cannot be re-sized", this);
    auto* owner = static_cast<PyByteArray*>(buffer ? buffer->owner() : this);
    return holdsWithoutLoans([&, oldSize = size()] { return !(owner && owner->exports) && !(hasArrayBuffer() && existingBuffer()->isPinned()) && size() == oldSize; }) || bufferError(hasExports);
}

// Views have to be told, and to stay aligned.
bool PyByteArray::canSkip(ssize count, ssize rest)
{
    ArrayBuffer* buffer = TRY_OR(return true, hasArrayBuffer() ? existingBuffer() : nullptr);
    size_t users = buffer->numberOfIncomingReferences();
    auto hasBytes = [&](size_t i) { return !isTypedArrayType(buffer->incomingReferenceAt(i)->type()) || JSC::elementSize(buffer->incomingReferenceAt(i)->type()) == 1; };
    return isNative() && users * 64 < static_cast<size_t>(rest) && (!(count % 8) || (!buffer->refCount() && std::ranges::all_of(std::views::iota(0UZ, users), hasBytes)));
}

bool alignView(JSArrayBufferView* view)
{
    auto* self = static_cast<PyByteArray*>(view);
    TRY(isByteArray(view) && !self->exports && !self->existingBuffer()->isPinned());
    return memmove(self->storage->data(), self->data(), self->byteCount), self->adopt(self->storage, self->byteCount), true;
}

bool PyByteArray::resize(ssize size)
{
    if (size < 0)
        return valueError("Can only resize to positive sizes, got %zd", size);
    if (size == this->size())
        return true;
    TRY(canResize() && (size > ssizeMax / 2 ? memoryError() : true));
    if (ArrayBuffer* buffer = isNative() ? nullptr : existingBuffer())
        return buffer->owner() ? static_cast<PyByteArray*>(buffer->owner())->resize(size + m_byteOffset) : buffer->resize(Py::vm(), size + m_byteOffset) || memoryError();
    ssize capacity = storage ? storage->size() : 0;
    bool fits = storage && size <= storage->data() + capacity - data();
    if (fits && size && size >= capacity / 2)
        return setSize(size), true;
    TRY(!size || mayAllocate(size));
    adopt(TRY(replacementFor(storage, span(), !fits && size <= capacity + (capacity >> 3) ? size + (size >> (size < ssize { MB } ? 3 : 1)) + (size < 9 ? 3 : 6) : size)), size);
    return true;
}

bool PyByteArray::resizeWithZeros(ssize newSize)
{
    ssize oldSize = size();
    return resize(newSize) && (fillWithZeros(span().subspan(std::min(newSize, oldSize))), true);
}

bool PyByteArray::replace(ssize from, ssize to, Bytes bytes)
{
    ssize growth = bytes.size() - (to - from), tail = size() - to;
    TRY(canWrite() && (growth >= 0 || canResize()));
    bool skips = growth < 0 && !from && canSkip(growth, tail);
    if (growth < 0)
        skips ? m_vector.setWithoutBarrier(data() - growth) : void(memmove(data() + to + growth, data() + to, tail));
    if (!resize(size() + growth))
        return skips ? m_vector.setWithoutBarrier(data() + growth) : growth < 0 && isNative() ? setSize(byteCount + growth) : void(), false;
    if (growth > 0)
        memmove(data() + to + growth, data() + to, tail);
    memmove(data() + from, bytes.data(), bytes.size());
    return true;
}

PyByteArray* newByteArray(Bytes bytes)
{
    auto* result = make<PyByteArray>(ty().bytearray);
    TRY(result->replace(0, 0, bytes));
    return result;
}

std::optional<uint8_t> toByte(JSValue value)
{
    int overflow;
    int64_t result = TRY(toInt64(value, overflow));
    return isValidIndex(result, 256) ? std::optional<uint8_t>(result) : valueError("byte must be in range(0, 256)");
}

static PyBytes* bytesFromBuffer(JSValue object)
{
    Buffer buffer;
    TRY(buffer.acquire(object, PyBUF_FULL_RO));
    PyBytes* result = TRY(newBytes(buffer.length));
    buffer.copyTo(result->data(), 'C');
    return result;
}

static std::optional<Iteration> iterate(JSValue object, const char* message)
{
    auto result = Iteration::of(object);
    return !result && errorMatches(ty().TypeError) ? typeError(message, object) : result;
}

PyBytes* bytesFromObject(JSValue object)
{
    if (hasBuffer(object))
        return isExactBytes(object) ? as<PyBytes>(object) : bytesFromBuffer(object);
    if (isStr(object))
        return typeError("cannot convert '%.200s' object to bytes", object);
    Iteration iteration = TRY(iterate(object, "cannot convert '%.200s' object to bytes"));
    BytesBuilder builder;
    builder.reserve(TRY(lengthHint(object, 64)));
    while (JSValue item = TRY(iteration.next())) {
        ssize value = TRY(toSize(item, nullptr));
        if (!isValidIndex(value, 256))
            return valueError("bytes must be in range(0, 256)");
        builder.append(value);
    }
    return builder.finish();
}

JSString* hexOf(Bytes bytes, char separator, ssize bytesPerGroup)
{
    if (bytes.empty())
        return emptyStr();
    size_t group = bytesPerGroup < 0 ? -static_cast<size_t>(bytesPerGroup) : bytesPerGroup ?: bytes.size();
    std::span<Latin1Character> characters;
    JSString* result = TRY(newUninitializedStr(bytes.size() * 2 + (bytes.size() - 1) / group, characters));
    size_t untilSeparator = bytesPerGroup < 0 ? group : (bytes.size() - 1) % group + 1;
    for (auto* output = characters.data(); uint8_t byte : bytes) {
        if (!untilSeparator--) {
            *output++ = separator;
            untilSeparator = group - 1;
        }
        *output++ = upperNibbleToLowercaseASCIIHexDigit(byte);
        *output++ = lowerNibbleToLowercaseASCIIHexDigit(byte);
    }
    return result;
}

JSValue hexWithSeparator(Bytes bytes, JSValue separator, ssize bytesPerGroup, bool asBytes)
{
    char32_t c = 0;
    if (separator) {
        if (TRY(length(separator)) != 1)
            return valueError("sep must be length 1.");
        if (!isStr(separator) && !isBytes(separator))
            return typeError("sep must be str or bytes.");
        if ((c = isBytes(separator) ? as<PyBytes>(separator)->data()[0] : Str(separator).size() ? Str(separator)[0] : 0) > (asBytes ? 255 : 127))
            return valueError("sep must be ASCII.");
    }
    JSString* result = TRY(hexOf(bytes, c, separator ? bytesPerGroup : 0));
    return asBytes ? JSValue(encodeLatin1(result)) : result;
}

struct ByteSpan {
    ByteSpan(Bytes bytes) : bytes(bytes) { }
    ByteSpan(const Buffer& buffer) : bytes(buffer.span()) { }
    ssize size() const { return bytes.size(); }
    uint8_t operator[](ssize i) const { return bytes[i]; }
    auto visit(const auto& function) const { return function(bytes); }
    Bytes bytes;
};

static Bytes contentsOf(JSValue object) { return isBytes(object) ? as<PyBytes>(object)->span() : as<PyByteArray>(object)->span(); }
static PyByteArray* byteArrayOf(PyBytes* fresh)
{
    if (TRY(fresh)->size() <= 1)
        return newByteArray(fresh->span());
    auto* result = make<PyByteArray>(ty().bytearray);
    return result->adopt(fresh, fresh->size()), result;
}

// The contents of a bytes or bytearray object, which cannot be resized meanwhile.
struct ByteText : ByteSpan {
    using Builder = BytesBuilder;
    ByteText(JSValue object)
        : ByteSpan(contentsOf(object))
        , object(object)
        , array(isBytes(object) ? nullptr : as<PyByteArray>(object))
        , pinned(!array || array->mode() == FastTypedArray || array->isNative() || rt().attempt != Runtime::Attempt::None ? nullptr : array->possiblySharedBuffer())
    {
        if (array && array->isNative())
            ++array->exports;
    }
    ByteText(const ByteText&) = delete;
    ~ByteText()
    {
        if (array && array->isNative())
            --array->exports;
        ensureStillAliveHere(bytes.data()), ensureStillAliveHere(object);
    }
    JSValue makeLike(Bytes contents) const { return array ? JSValue(newByteArray(contents)) : newBytes(contents); }
    JSValue substring(ssize start, ssize end) const { return end - start == size() && isExactBytes(object) ? object : makeLike(bytes.subspan(start, end - start)); }
    JSValue wrap(PyBytes* fresh) const { return array ? JSValue(byteArrayOf(fresh)) : fresh; }
    JSValue finish(BytesBuilder& builder) const { return wrap(builder.finish()); }
    JSValue transform(const auto& function) const
    {
        PyBytes* result = TRY(newBytes(size()));
        for (ssize i = 0; i < size(); ++i)
            result->data()[i] = function(bytes[i], i);
        return wrap(result);
    }
    static bool isSpace(uint8_t c) { return isSpaceByte(c); }
    static bool isLineBreak(uint8_t c) { return c == '\n' || c == '\r'; }
    JSValue object;
    PyByteArray* array;
    PinnedMemory pinned;
};

static JSValue withBuffer(JSValue object, const auto& function)
{
    Buffer buffer;
    TRY(buffer.acquire(object));
    return function(ByteSpan(buffer));
}

static JSValue withNeedle(JSValue object, const auto& function)
{
    if (hasBuffer(object))
        return withBuffer(object, function);
    if (!hasIndex(object))
        return typeError("argument should be integer or bytes-like object, not '%.200s'", object);
    uint8_t byte = TRY(toByte(object));
    return function(ByteSpan({ &byte, 1 }));
}

static JSValue findIn(const ByteText& self, JSValue part, ssize start, ssize end, Direction direction, bool isRequired = false)
{
    return withNeedle(part, [&](ByteSpan needle) {
        ssize index = find(self, needle, start, end, direction);
        return index < 0 && isRequired ? valueError("subsection not found") : pyInt(index);
    });
}

static JSValue hasAffix(const ByteText& self, JSValue affix, ssize start, ssize end, Direction direction, const char* name)
{
    auto matches = [&](ByteSpan needle) { return pyBool(matchesAtEdge(self, needle, start, end, direction)); };
    auto withBuffer = [](JSValue object, auto& function) { return isBytes(object) ? function(as<PyBytes>(object)->span()) : Py::withBuffer(object, function); };
    if (!isTuple(affix)) {
        JSValue result = withBuffer(affix, matches);
        return !result && errorMatches(ty().TypeError) ? typeError("%s first arg must be bytes or a tuple of bytes, not %s", name, affix) : result;
    }
    for (JSValue item : *asTuple(affix)) {
        if (TRY(withBuffer(item, matches)).isTrue())
            return True;
    }
    return False;
}

static JSValue stripOf(JSValue self, JSValue set, Sides sides)
{
    return isNone(set) ? strip(ByteText(self), sides, isSpaceByte) : withBuffer(set, [&](ByteSpan set) { return strip(ByteText(self), sides, [&](char c) { return textOf(set.bytes).contains(c); }); });
}

static JSValue splitAt(const ByteText& self, JSValue separator, ssize max, Direction direction)
{
    return isNone(separator) ? splitWhitespace(self, max, direction) : withBuffer(separator, [&](ByteSpan separator) { return split(self, separator, max, direction); });
}

static JSValue partitionAt(JSValue object, JSValue separator, Direction direction)
{
    PyBytes* copy = isBytes(object) ? nullptr : TRY(bytesFromBuffer(separator));
    ByteText self(object);
    Buffer buffer;
    TRY(buffer.acquire(copy ? TRY(self.wrap(copy)) : separator));
    return partition(self, copy ? self.makeLike(self.bytes) : object, ByteSpan(buffer), buffer.object, direction);
}

static bool warnAbout(bool condition, const char* message) { return !condition || !rt().config.bytesWarning || warn(ty().BytesWarning, newStr(message)); }
static JSValue compareBytes(Bytes a, Bytes b, CompareOp op) { return pyBool(op == EQ || op == NE ? (textOf(a) == textOf(b)) == (op == EQ) : compareWith(op, textOf(a).compare(textOf(b)), 0)); }
static Failure withoutString(const char* encoding) { return typeError("%s without a string argument", encoding ? "encoding" : "errors"); }

static Size countArgument(JSValue source) // -1 if it is not one.
{
    Size count = hasIndex(source) ? toSize(source, ty().OverflowError) : std::nullopt;
    if (!count)
        return !hasError() || swallow(ty().TypeError) ? Size(-1) : count;
    return *count < 0 ? valueError("negative count") : count;
}

struct FillByte {
    FillByte() = default;
    JSValue object;
};
static bool convert(JSValue value, FillByte& result, Parameter parameter)
{
    if (!isBytes(result.object = value) && !isByteArray(value))
        return parameter.wrongType("a byte string of length 1", value);
    return contentsOf(value).size() == 1
        || typeError("%s(): argument 2 must be a byte string of length 1, not a %s object of length %zd", parameter.signature.name, isBytes(value) ? "bytes" : "bytearray", contentsOf(value).size());
}
static JSValue padWith(const ByteText& self, ssize width, Sides sides, FillByte fill) { return pad(self, width, sides, fill.object ? contentsOf(fill.object).data()[0] : ' '); }

PY_TYPE(bytes_iterator, "bytes_iterator", PyIndexIterator, object)
PY_TYPE(bytes, "bytes", PyBytes, object)
ONLY_WRITES(bytes, Nothing, ALL)
NEW(bytes, "(source=<unrepresentable>, encoding=<unrepresentable>, errors=<unrepresentable>)")(PyType* type, JSValue source, CString encoding, CString errors)
{
    if ((encoding || errors) && !(source && isStr(source)))
        return withoutString(encoding);
    PyBytes* result;
    if (!source || encoding)
        result = TRY(source ? encode(source, encoding, errors) : emptyBytes());
    else if (!errors && typeOf(source)->lookup(ID(__bytes__)))
        result = as<PyBytes>(TRY(toBytes(source)));
    else if (isStr(source))
        return typeError("string argument without an encoding");
    else if (ssize count = TRY(countArgument(source)); count >= 0)
        fillWithZeros({ (result = TRY(newBytes(count)))->data(), static_cast<size_t>(count) });
    else
        result = TRY(bytesFromObject(source));
    return type == ty().bytes ? result : copyOf(type, result->span());
}
SLOT(bytes, tp_repr)(PyBytes* self) { return bytesRepr(self->span()); }
SLOT(bytes, tp_str)(PyBytes* self) { return warnAbout(true, "str() on a bytes instance") ? bytesRepr(self->span()) : nullptr; }
SLOT(bytes, tp_hash)(PyBytes* self) { return self->cachedHash != -1 ? self->cachedHash : self->cachedHash = hashBytes(self->span()); }
SLOT(bytes, tp_richcompare)(PyBytes* self, JSValue other, CompareOp op)
{
    if (isBytes(other))
        return compareBytes(self->span(), as<PyBytes>(other)->span(), op);
    TRY((op != EQ && op != NE) || (warnAbout(isStr(other), "Comparison between bytes and string") && warnAbout(isInt(other), "Comparison between bytes and int")));
    return NotImplemented;
}
SLOT(bytes, tp_iter)(JSValue self) { return PyIndexIterator::create(TYPE(bytes_iterator), self); }
SLOT(bytes, bf_getbuffer)(PyBytes* self, Buffer& buffer, int flags) { return buffer.fill(self, self->data(), self->size(), true, flags); }
SLOT(bytes, nb_remainder)(JSValue self, JSValue arguments) { return isBytes(self) ? encodeLatin1(TRY(percentFormat(TRY(decodeLatin1(as<PyBytes>(self)->span())), arguments, true))) : NotImplemented; }
SLOT(bytes, sq_length)(PyBytes* self) { return self->size(); }
USE_SLOT(bytes, mp_length, bytes_sq_length)
SLOT(bytes, sq_item)(PyBytes* self, ssize i) { return isValidIndex(i, self->size()) ? jsNumber(self->data()[i]) : indexError("index out of range"); }
SLOT(bytes, sq_concat)(JSValue self, JSValue other)
{
    Buffer left, right;
    if (!left.acquire(self) || !right.acquire(other))
        return typeError("can't concat %.100s to %.100s", other, self);
    if (isBytes(self) && ((!left.length && isExactBytes(other)) || (!right.length && isExactBytes(self))))
        return left.length || !isExactBytes(other) ? self : other;
    PyBytes* result = TRY(newBytes(left.length + right.length));
    std::ranges::copy(right.span(), std::ranges::copy(left.span(), result->data()).out);
    return isBytes(self) ? result : JSValue(byteArrayOf(result));
}
SLOT(bytes, sq_repeat)(JSValue object, ssize count)
{
    ByteText self(object);
    if (PyBytes* result; count <= 0 && self.size() && isBytes(object))
        return result = TRY(newBytes(1)), result->data()[0] = 0, result->expose(result->data(), 0), result; // Not the shared one.
    if (count <= 1 || !self.size())
        return self.substring(0, count > 0 ? self.size() : 0);
    if (self.size() > (ssizeMax - 33) / count)
        return self.array || self.size() <= ssizeMax / count ? memoryError() : overflowError("repeated bytes are too long");
    PyBytes* result = TRY(newBytes(self.size() * count));
    std::ranges::copy(self.bytes, result->data());
    repeatInPlace(result->data(), self.size(), result->size());
    return self.wrap(result);
}
SLOT(bytes, sq_contains)(JSValue object, JSValue part)
{
    ByteText self(object);
    if (Size byte = hasIndex(part) ? toSize(part, nullptr) : std::nullopt)
        return isValidIndex(*byte, 256) ? Truth(textOf(self.bytes).contains(*byte)) : valueError("byte must be in range(0, 256)");
    clearError();
    return TRY(withBuffer(part, [&](ByteSpan needle) { return pyBool(find(self, needle, 0, ssizeMax) >= 0); })).isTrue();
}
SLOT(bytes, mp_subscript)(PyBytes* self, JSValue key)
{
    if (!hasIndex(key))
        return isSlice(key) ? slice(ByteText(self), TRY(as<PySlice>(key)->unpack())) : typeError("byte indices must be integers or slices, not %.200s", key);
    ssize i = TRY(toSize(key, ty().IndexError));
    return bytes_sq_item(self, i < 0 ? i + self->size() : i);
}
DEF(bytes, __bytes__)(ByteText self) { return self.substring(0, self.size()); }
DEF(bytes, __getnewargs__)(PyBytes* self) { return tupleOf(TRY(newBytes(self->span()))); }
DEF(bytes, decode)(JSValue self, CString encoding /* = { } */, CString errors /* = { } */) { return decodeObject(self, encoding, errors); }
DEF(bytes, hex)(ByteText self, JSValue separator, ssize bytesPerGroup) { return hexWithSeparator(self.bytes, separator, bytesPerGroup); }
DEF(bytes, lower)(ByteText self) { return self.transform([](uint8_t c, ssize) { return toASCIILower(c); }); }
DEF(bytes, upper)(ByteText self) { return self.transform([](uint8_t c, ssize) { return toASCIIUpper(c); }); }
DEF(bytes, swapcase)(ByteText self) { return self.transform([](uint8_t c, ssize) { return isASCIIAlpha(c) ? c ^ 0x20 : c; }); }
DEF(bytes, capitalize)(ByteText self) { return self.transform([](uint8_t c, ssize i) { return i ? toASCIILower(c) : toASCIIUpper(c); }); }
DEF(bytes, title)(ByteText self) { return self.transform([&](uint8_t c, ssize i) { return i && isASCIIAlpha(self[i - 1]) ? toASCIILower(c) : toASCIIUpper(c); }); }
DEF(bytes, center)(ByteText self, ssize width, FillByte fill) { return padWith(self, width, Both, fill); }
DEF(bytes, ljust)(ByteText self, ssize width, FillByte fill) { return padWith(self, width, Right, fill); }
DEF(bytes, rjust)(ByteText self, ssize width, FillByte fill) { return padWith(self, width, Left, fill); }
DEF(bytes, zfill)(ByteText self, ssize width) { return zeroFill(self, width); }
DEF(bytes, expandtabs)(ByteText self, int tabSize) { return StringLib::expandTabs(self, tabSize); }
DEF(bytes, count)(ByteText self, JSValue part, SliceIndex start, SliceIndex end /* = ssizeMax */) { return withNeedle(part, [&](ByteSpan needle) { return pyInt(count(self, needle, start, end)); }); }
DEF(bytes, find)(ByteText self, JSValue part, SliceIndex start, SliceIndex end /* = ssizeMax */) { return findIn(self, part, start, end, Forward); }
DEF(bytes, rfind)(ByteText self, JSValue part, SliceIndex start, SliceIndex end /* = ssizeMax */) { return findIn(self, part, start, end, Backward); }
DEF(bytes, index)(ByteText self, JSValue part, SliceIndex start, SliceIndex end /* = ssizeMax */) { return findIn(self, part, start, end, Forward, true); }
DEF(bytes, rindex)(ByteText self, JSValue part, SliceIndex start, SliceIndex end /* = ssizeMax */) { return findIn(self, part, start, end, Backward, true); }
DEF(bytes, startswith)(ByteText self, JSValue prefix, SliceIndex start, SliceIndex end /* = ssizeMax */) { return hasAffix(self, prefix, start, end, Forward, "startswith"); }
DEF(bytes, endswith)(ByteText self, JSValue suffix, SliceIndex start, SliceIndex end /* = ssizeMax */) { return hasAffix(self, suffix, start, end, Backward, "endswith"); }
DEF(bytes, removeprefix)(ByteText self, Buffer& prefix) { return removeEdge(self, ByteSpan(prefix), Forward); }
DEF(bytes, removesuffix)(ByteText self, Buffer& suffix) { return removeEdge(self, ByteSpan(suffix), Backward); }
DEF(bytes, replace)(ByteText self, Buffer& old, Buffer& replacement, ssize max) { return StringLib::replace(self, ByteSpan(old), ByteSpan(replacement), max); }
DEF(bytes, strip)(JSValue self, JSValue set) { return stripOf(self, set, Both); }
DEF(bytes, lstrip)(JSValue self, JSValue set) { return stripOf(self, set, Left); }
DEF(bytes, rstrip)(JSValue self, JSValue set) { return stripOf(self, set, Right); }
DEF(bytes, split)(ByteText self, JSValue separator, ssize max) { return splitAt(self, separator, max, Forward); }
DEF(bytes, rsplit)(ByteText self, JSValue separator, ssize max) { return splitAt(self, separator, max, Backward); }
DEF(bytes, splitlines)(ByteText self, bool keepEnds) { return splitLines(self, keepEnds); }
DEF(bytes, partition)(JSValue self, JSValue separator) { return partitionAt(self, separator, Forward); }
DEF(bytes, rpartition)(JSValue self, JSValue separator) { return partitionAt(self, separator, Backward); }
DEF(bytes, isascii)(ByteText self) { return pyBool(charactersAreAllASCII(byteCast<Latin1Character>(self.bytes))); }
DEF(bytes, islower)(ByteText self) { return hasOnlyCase(self, isASCIILower<uint8_t>, isASCIIUpper<uint8_t>); }
DEF(bytes, isupper)(ByteText self) { return hasOnlyCase(self, isASCIIUpper<uint8_t>, isASCIILower<uint8_t>); }
DEF(bytes, istitle)(ByteText self) { return isTitle(self, isASCIIUpper<uint8_t>, isASCIILower<uint8_t>); }
DEF(bytes, isspace)(ByteText self) { return all(self, isSpaceByte); }
DEF(bytes, isalpha)(ByteText self) { return all(self, isASCIIAlpha<uint8_t>); }
DEF(bytes, isalnum)(ByteText self) { return all(self, isASCIIAlphanumeric<uint8_t>); }
DEF(bytes, isdigit)(ByteText self) { return all(self, isASCIIDigit<uint8_t>); }
DEF(bytes, join)(ByteText self, JSValue iterable)
{
    FastSequence items = TRY(FastSequence::of(iterable, "can only join an iterable"));
    ssize size = items.size();
    if (size == 1 && !self.array && isExactBytes(items[0]))
        return items[0];
    Vector<BufferInfo, 16> buffers;
    MarkedArgumentBuffer exporters;
    auto releaseAll = makeScopeExit([&] { std::ranges::for_each(buffers, [](BufferInfo& buffer) { static_cast<Buffer&>(buffer).release(); }); });
    bool arePlain = std::ranges::all_of(items.span(), isExactBytes);
    for (ssize i = 0, mark = pool.size; i < size && !arePlain; ++i, drainPool(mark)) {
        if (JSValue item = noted(items[i]); buffers.append({ }), !static_cast<Buffer&>(buffers.last()).acquire(item))
            return typeError("sequence item %zd: expected a bytes-like object, %.80s found", i, item);
        if (exporters.appendWithCrashOnOverflow(buffers.last().object); size != items.size())
            return runtimeError("sequence changed size during iteration");
    }
    auto part = [&](ssize i) { return arePlain ? as<PyBytes>(items[i])->span() : buffers[i].span(); };
    Checked<ssize, RecordOverflow> total = Checked<ssize, RecordOverflow>(std::max<ssize>(size - 1, 0)) * self.size();
    for (ssize i = 0; i < size; ++i)
        total += std::ssize(part(i));
    PyBytes* result = TRY(total.hasOverflowed() ? overflowError("join() result is too long") : newBytes(total.value()));
    uint8_t* output = result->data();
    for (ssize i = 0; i < size; ++i)
        output = std::ranges::copy(part(i), i ? std::ranges::copy(self.bytes, output).out : output).out;
    return total == 1 ? self.makeLike(result->span()) : self.wrap(result);
}
DEF(bytes, translate)(JSValue object, JSValue tableObject, JSValue deleteObject)
{
    Buffer table, deleted;
    auto acquire = [&](Buffer& buffer, JSValue argument) { return isBytes(object) && isBytes(argument) ? ty().bytes->bf_getbuffer(argument, buffer, 0) : buffer.acquire(argument); };
    if (!isNone(tableObject) && TRY(acquire(table, tableObject)) && table.length != 256)
        return valueError("translation table must be 256 characters long");
    TRY(acquire(deleted, deleteObject));
    ByteText self(object);
    bool isDeleted[256] { };
    for (uint8_t c : deleted.span())
        isDeleted[c] = true;
    BytesBuilder builder;
    builder.reserve(self.size());
    for (uint8_t c : self.bytes) {
        if (!isDeleted[c])
            builder.append(table ? table.data[c] : c);
    }
    return textOf(builder.span()) == textOf(self.bytes) ? self.substring(0, self.size()) : self.finish(builder);
}
STATICMETHOD(bytes, maketrans)(Buffer& from, Buffer& to)
{
    if (from.length != to.length)
        return valueError("maketrans arguments must have same length");
    PyBytes* result = newBytes(256);
    std::iota(result->data(), result->data() + 256, 0);
    for (ssize i = 0; i < from.length; ++i)
        result->data()[from.data[i]] = to.data[i];
    return result;
}
CLASSMETHOD(bytes, fromhex)(PyType* type, JSValue string)
{
    if (!isStr(string) && !hasBuffer(string))
        return typeError("fromhex() argument must be str or bytes-like, not %T", string);
    auto parse = [](const auto& text, ssize i = 0) -> JSValue {
        BytesBuilder builder;
        for (; i < text.size(); ++i) {
            if (text[i] < 128 && isSpaceByte(text[i]))
                continue;
            if (isASCIIHexDigit(text[i]) && ++i == text.size())
                return valueError("fromhex() arg must contain an even number of hexadecimal digits");
            if (!isASCIIHexDigit(text[i]))
                return valueError("non-hexadecimal number found in fromhex() arg at position %zd", i);
            builder.append(toASCIIHexValue(text[i - 1], text[i]));
        }
        return builder.finish();
    };
    JSValue result = TRY(!isStr(string) ? withBuffer(string, parse) : parse(Str(string), isASCII(asStr(string)) ? 0 : view(asStr(string)).find([](char16_t c) { return c >= 128; })));
    return type == ty().bytes ? result : call(type, result);
}

SLOT(bytes_iterator, tp_iternext)(PyIndexIterator* self)
{
    ByteSpan bytes = contentsOf(TRY(self->index >= 0 ? self->sequence.get() : JSValue()));
    return self->index < bytes.size() ? jsNumber(bytes[self->index++]) : self->finish();
}
DEF(bytes_iterator, __length_hint__)(PyIndexIterator* self) { return pyInt(self->sequence && self->index >= 0 ? std::max<ssize>(std::ssize(contentsOf(self->sequence)) - self->index, 0) : 0); }
DEF(bytes_iterator, __reduce__)(PyIndexIterator* self) { return self->reduce(ID(iter), emptyTuple()); }
DEF(bytes_iterator, __setstate__)(PyIndexIterator* self, JSValue state) { return self->setState(state, 0, [&] { return std::ssize(contentsOf(self->sequence)); }); }

// bytearray

static bool appendBuffer(PyByteArray* self, JSValue other, const char* message, ssize position = ssizeMax)
{
    Buffer buffer;
    return buffer.acquire(other) ? self->replace(std::min(position, self->size()), std::min(position, self->size()), buffer.span()) : typeError(message, other, self);
}

static bool insertByte(PyByteArray* self, ssize index, JSValue item)
{
    uint8_t byte = TRY(toByte(item));
    index = std::clamp<ssize>(index < 0 ? index + self->size() : index, 0, self->size());
    return self->replace(index, index, { &byte, 1 });
}

PY_TYPE(bytearray_iterator, "bytearray_iterator", PyIndexIterator, object)
SHARE(bytearray_iterator, bytes_iterator, tp_iternext, __length_hint__)
DEF(bytearray_iterator, __reduce__)(PyIndexIterator* self)
{
    auto* result = asTuple(TRY(bytes_iterator___reduce__(self)));
    return self->index >= 0 ? result : tupleOf(result->at(0), tupleOf(emptyTuple()));
}
DEF(bytearray_iterator, __setstate__)(PyIndexIterator* self, JSValue state) { return self->setState(state, -1, [&] { return self->index < 0 ? -1 : std::ssize(contentsOf(self->sequence)); }); }
PY_TYPE(bytearray, "bytearray", PyByteArray, object)
ONLY_WRITES(bytearray, Tables, append, pop)
SHARE(bytearray, bytes, sq_concat, sq_repeat, sq_contains, decode, hex, lower, upper, swapcase, capitalize, title, center, ljust, rjust, zfill, expandtabs, count, find, rfind, index, rindex, startswith,
    endswith, removeprefix, removesuffix, replace, strip, lstrip, rstrip, split, rsplit, splitlines, partition, rpartition, isascii, islower, isupper, istitle, isspace, isalpha, isalnum, isdigit, join,
    translate, maketrans, fromhex)
ALIAS(bytearray, copy, bytes, __bytes__)
INIT(bytearray, "(source=<unrepresentable>, encoding=<unrepresentable>, errors=<unrepresentable>)")(PyByteArray* self, JSValue source, CString encoding, CString errors)
{
    TRY(self->canResize() && self->resize(0));
    if (source && isStr(source))
        return encoding ? self->replace(0, 0, TRY(encode(source, encoding, errors))->span()) : typeError("string argument without an encoding");
    if (encoding || errors)
        return withoutString(encoding);
    if (ssize count = source ? TRY(countArgument(source)) : 0; count >= 0)
        return self->resizeWithZeros(count);
    if (hasBuffer(source)) {
        Buffer buffer;
        return buffer.acquire(source, PyBUF_FULL_RO) && self->resize(buffer.length) && buffer.copyTo(self->data(), 'C');
    }
    bool isPlain = isExactList(source) || isExactTuple(source);
    for (Iteration iteration = TRY(iterate(source, "cannot convert '%.200s' object to bytearray")); JSValue item = TRY(iteration.next());)
        TRY_OR(return isPlain && !self->resize(0), (isPlain &= isExactInt(item), insertByte(self, ssizeMax, item)));
    return true;
}
SLOT(bytearray, tp_repr)(PyByteArray* self) { return format("%s(%U)", typeOf(self)->shortName(), bytesRepr(self->span())); }
SLOT(bytearray, tp_str)(PyByteArray* self) { return warnAbout(true, "str() on a bytearray instance") ? bytearray_tp_repr(self) : JSValue(); }
SLOT(bytearray, tp_richcompare)(JSValue self, JSValue other, CompareOp op)
{
    Buffer right, left;
    if (hasBuffer(other) && left.acquire(self) && right.acquire(other))
        return compareBytes(left.span(), right.span(), op);
    clearError();
    TRY(warnAbout(isStr(other) && (op == EQ || op == NE), "Comparison between bytearray and string"));
    return NotImplemented;
}
SLOT(bytearray, tp_iter)(JSValue self) { return PyIndexIterator::create(TYPE(bytearray_iterator), self); }
SLOT(bytearray, bf_getbuffer)(PyByteArray* self, Buffer& buffer, int flags)
{
    if (!self->isNative())
        return exportForeignBuffer(self, buffer, flags);
    TRY(buffer.fill(self, self->data(), self->size(), false, flags));
    buffer.storage = self->storage;
    return ++self->exports;
}
SLOT(bytearray, bf_releasebuffer)(PyByteArray* self, Buffer&) { self->isNative() ? void(--self->exports) : void(); }
SLOT(bytearray, nb_remainder)(JSValue object, JSValue arguments)
{
    if (!isByteArray(object))
        return NotImplemented;
    ByteText self(object);
    return self.makeLike(bytesOf(asciiView(asStr(TRY(percentFormat(TRY(decodeLatin1(self.bytes)), arguments, true))))));
}
SLOT(bytearray, sq_length)(PyByteArray* self) { return self->size(); }
USE_SLOT(bytearray, mp_length, bytearray_sq_length)
SLOT(bytearray, sq_item)(PyByteArray* self, ssize i) { return isValidIndex(i, self->size()) ? jsNumber(self->data()[i]) : indexError("bytearray index out of range"); }
SLOT(bytearray, sq_ass_item)(PyByteArray* self, ssize i, JSValue value)
{
    uint8_t byte = value ? TRY(toByte(value)) : 0;
    if (i < 0)
        i += self->size();
    return isValidIndex(i, self->size()) ? self->replace(i, i + 1, { &byte, !!value }) : indexError("bytearray index out of range");
}
SLOT(bytearray, sq_inplace_concat)(PyByteArray* self, JSValue other) { return other == self && self->size() ? Buffer().acquire(other) && bufferError(hasExports), nullptr : appendBuffer(self, other, "can't concat %.100s to %.100s") ? self : nullptr; }
SLOT(bytearray, sq_inplace_repeat)(PyByteArray* self, ssize count)
{
    ssize size = self->size();
    if (count > 0 && size > ssizeMax / count)
        return memoryError();
    TRY(self->resize(size * std::max<ssize>(count, 0)));
    if (self->size())
        repeatInPlace(self->data(), size, self->size());
    return self;
}
SLOT(bytearray, mp_subscript)(PyByteArray* self, JSValue key)
{
    if (isSlice(key)) {
        auto range = TRY(as<PySlice>(key)->unpack());
        return slice(ByteText(self), range);
    }
    if (!hasIndex(key))
        return typeError("bytearray indices must be integers or slices, not %.200s", key);
    ssize i = TRY(toSize(key, ty().IndexError));
    return bytearray_sq_item(self, i < 0 ? i + self->size() : i);
}
SLOT(bytearray, mp_ass_subscript)(PyByteArray* self, JSValue key, JSValue value)
{
    if (hasIndex(key))
        return bytearray_sq_ass_item(self, TRY(toSize(key, ty().IndexError)), value);
    if (!isSlice(key))
        return typeError("bytearray indices must be integers or slices, not %.200s", key);
    auto range = TRY(as<PySlice>(key)->unpack());
    if (value && isExactBytes(value))
        range = TRY(as<PySlice>(key)->unpack());
    else if (value && (value == self || !isByteArray(value) || isForeign(value))) {
        if (isNumber(value) || isStr(value))
            return typeError("can assign only bytes, buffers, or iterables of ints in range(0, 256)");
        return bytearray_mp_ass_subscript(self, key, TRY(call(ty().bytearray, value)));
    }
    ByteText text(value ?: emptyBytes());
    Bytes bytes = text.bytes;
    ssize length = range.adjust(self->size());
    if (range.step == 1)
        return self->replace(range.start, range.start + length, bytes);
    if (bytes.empty()) {
        TRY(self->canResize());
        removeExtendedSlice(self->span(), range, length);
        return self->resize(self->size() - length);
    }
    if (std::ssize(bytes) != length)
        return valueError("attempt to assign bytes of size %zd to extended slice of size %zd", bytes.size(), length);
    TRY(self->canWrite());
    for (ssize i = 0; i < length; ++i)
        self->data()[range.start + i * range.step] = bytes[i];
    return true;
}
DEF(bytearray, __alloc__)(PyByteArray* self) { return pyInt(!self->isNative() ? self->size() : self->storage && self->storage->size() ? self->storage->size() + 33 : 0); }
DEF(bytearray, __sizeof__)(PyByteArray* self) { return add(pyInt(typeOf(self)->basicSize), bytearray___alloc__(self)); }
DEF(bytearray, __reduce_ex__)(PyByteArray* self, int protocol)
{
    JSValue state = TRY(objectGetState(self));
    return tupleOf(typeOf(self), !self->size() ? emptyTuple() : protocol < 3 ? tupleOf(TRY(decodeLatin1(self->span())), newStr("latin-1")) : tupleOf(TRY(newBytes(self->span()))), state);
}
DEF(bytearray, __reduce__)(PyByteArray* self) { return bytearray___reduce_ex__(self, 2); }
DEF(bytearray, clear)(PyByteArray* self) { return noneIf(self->resize(0)); }
DEF(bytearray, resize)(PyByteArray* self, ssize size) { return noneIf(self->resizeWithZeros(size)); }
DEF(bytearray, append)(PyByteArray* self, JSValue item) { return noneIf(insertByte(self, ssizeMax, item)); }
DEF(bytearray, insert)(PyByteArray* self, ssize index, JSValue item) { return noneIf(insertByte(self, index, item)); }
DEF(bytearray, extend)(PyByteArray* self, JSValue iterable)
{
    if (hasBuffer(iterable))
        return noneIf(appendBuffer(self, identityOf(iterable) == self ? TRY(newBytes(self->span())) : iterable, "can't set bytearray slice from %.100s", self->size()));
    Iteration iteration = TRY(iterate(iterable, "can't extend bytearray with %.100s"));
    BytesBuilder builder;
    builder.reserve(TRY(lengthHint(iterable, 32)));
    while (JSValue item = TRY(iteration.next())) {
        auto byte = toByte(item);
        if (!byte)
            return isStr(iterable) && errorMatches(ty().TypeError) ? typeError("expected iterable of integers; got: 'str'") : Failure { };
        builder.append(*byte);
    }
    return builder.hasOverflowed() ? memoryError() : noneIf(self->replace(self->size(), self->size(), builder.span()));
}
DEF(bytearray, pop)(PyByteArray* self, ssize index)
{
    if (index < 0)
        index += self->size();
    if (!isValidIndex(index, self->size()))
        return indexError(self->size() ? "pop index out of range" : "pop from empty bytearray");
    uint8_t result = self->data()[index];
    TRY(self->replace(index, index + 1, { }));
    return jsNumber(result);
}
DEF(bytearray, remove)(PyByteArray* self, JSValue value)
{
    char byte = TRY(toByte(value));
    ssize i = textOf(self->span()).find(byte);
    return i >= 0 ? noneIf(self->replace(i, i + 1, { })) : valueError("value not found in bytearray");
}
DEF(bytearray, reverse)(PyByteArray* self) { return noneIf(self->canWrite() && (std::ranges::reverse(self->span()), true)); }
DEF(bytearray, take_bytes)(PyByteArray* self, JSValue n)
{
    if (!isNone(n) && !hasIndex(n))
        return typeError("n must be an integer or None");
    ssize count = isNone(n) ? self->size() : TRY(toSize(n, ty().IndexError));
    if (count < 0)
        count += self->size();
    if (!isValidIndex(count, self->size() + 1))
        return indexError("can't take %zd bytes outside size %zd", count, self->size());
    TRY(self->canResize());
    bool takesStorage = count && count == self->size() && !self->hasArrayBuffer() && self->data() == self->storage->data();
    TRY(takesStorage || !count || mayAllocate(count));
    TRY(count == self->size() || count < self->size() - count || mayAllocate(self->size() - count));
    PyBytes* result = TRY(takesStorage ? self->storage->shrink(count) : newBytes(self->span().first(count)));
    return takesStorage ? self->adopt(emptyBytes(), 0), result : self->replace(0, count, { }) ? result : nullptr;
}

#include "PyBytes.inc"

} // namespace JSC::Py
