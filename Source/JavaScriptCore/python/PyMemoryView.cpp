#include "config.h"
#include "Py.h"

namespace JSC::Py {

constexpr int maxDimensions = 64;

// What all the views of one export share.
struct PyManagedBuffer : PyObject {
    PY_CELL(PyManagedBuffer, PyObject)
    PY_FIELDS(JSValue, exporter)
    Buffer& buffer() { return static_cast<Buffer&>(master); }
    void removeView() { --exports ? void() : (buffer().giveBack(), exporter.clear()); }
    template<typename Visitor> void visitMore(Visitor& visitor)
    {
        visitor.appendUnbarriered(master.object);
        visitor.appendUnbarriered(master.storage);
    }
    BufferInfo master;
    ssize exports { 0 };
};
PY_TYPE(managedbuffer, "managedbuffer", PyManagedBuffer, object)

struct PyMemoryView : PyMaybeView, BufferInfo {
    PY_CELL(PyMemoryView, PyMaybeView)
    PY_FIELDS(PyManagedBuffer*, managed)
    using BufferInfo::length, BufferInfo::span;
    PyMemoryView(VM& vm, Structure* structure, bool isReadOnly = true) : Base(vm, structure) { m_mode = static_cast<TypedArrayMode>(isReadOnly * isImmutableMode); }
    void expose()
    {
        if (isReleased)
            return possiblySharedBuffer()->detach(Py::vm());
        m_length = length / itemSize;
        m_vector.setWithoutBarrier(length ? data : emptyBytes()->data());
    }
    ssize userCount() { return exports + isPinned(); }
    bool checkReleased() { return !isReleased || valueError("operation forbidden on released memoryview object"); }
    bool checkRestricted() { return checkReleased() && (!isRestricted || valueError("cannot create new view on restricted memoryview")); }
    bool hasOrder(char order) { return !ndim || (ndim == 1 ? !suboffsets && (shape[0] == 1 || strides[0] == itemSize) : isContiguous(order)); }
    void release()
    {
        TRY_VOID(userCount() == exports && !std::exchange(isReleased, true));
        if (hasVector() && !isPrivate(this))
            expose();
        managed->removeView();
    }
    bool needsFinalizing() { return !isReleased && managed->exporter && (isCounting(managed->exporter.get()) || isForeign(managed->exporter) || typeOf(managed->exporter)->bf_releasebuffer); }
    void willDie() { release(); }
    void clearBeforeWeakRefs() { release(); }
    template<typename Visitor> void visitMore(Visitor& visitor) { visitor.appendUnbarriered(object); }
    ssize cachedHash { -1 };
    ssize exports { 0 };
    bool isReleased { false };
    bool isRestricted { false };
};

static bool isMemoryView(JSValue value) { return isExactly(value, ty().memoryview); }
ssize itemCountOf(JSValue value) { return isMemoryView(value) ? 3 * as<PyMemoryView>(value)->ndim : typeOf(value)->itemSize && value.inherits<PyNativeObject>() ? std::bit_cast<ssize*>(value)[2] : 0; }

static void setStridesFromShape(BufferInfo& view, char order = 'C')
{
    ssize stride = view.itemSize;
    for (int k = 0; k < view.ndim; ++k) {
        int i = order == 'F' ? k : view.ndim - 1 - k;
        view.strides[i] = std::exchange(stride, stride * view.shape[i]);
    }
}

// Fills in what an exporter may leave out.
static void describeFully(BufferInfo& view, const BufferInfo& source, ssize* arrays, int capacity)
{
    view = source;
    view.format = source.format ?: "B";
    view.shape = arrays;
    view.strides = arrays + capacity;
    if (source.shape)
        std::copy_n(source.shape, source.ndim, view.shape);
    else if (source.ndim)
        view.shape[0] = source.length / source.itemSize;
    if (source.strides)
        std::copy_n(source.strides, source.ndim, view.strides);
    else
        setStridesFromShape(view);
    if (source.suboffsets)
        std::copy_n(source.suboffsets, source.ndim, view.suboffsets = arrays + 2 * capacity);
}

struct FullBuffer : BufferInfo {
    FullBuffer(const BufferInfo& source) : arrays(3 * source.ndim + 3) { describeFully(*this, source, arrays.begin(), source.ndim + 1); }
    Vector<ssize, 12> arrays;
};

static Structure* structureFor(const BufferInfo& view)
{
    bool fits = !(std::bit_cast<ssize>(view.data) & (view.itemSize - 1)) && view.span().size() <= MAX_ARRAY_BUFFER_SIZE && view.isContiguous('C');
    return structureOfView<PyMemoryView>(ty().memoryview, !fits ? "" : !view.format ? "B" : view.format + (*view.format && strchr("@=<", *view.format)), view.itemSize);
}
void exposeView(JSCell* cell)
{
    if (rt().attempt == Runtime::Attempt::Running)
        rt().attempt = Runtime::Attempt::ChangedStructure;
    isMemoryView(cell) ? as<PyMemoryView>(cell)->expose() : isBytes(cell) ? void() : isByteArray(cell) ? void(as<PyByteArray>(cell)->possiblySharedBuffer()) : as<PyArrayFields>(cell)->expose();
}

static PyMemoryView* addView(PyManagedBuffer* managed, const BufferInfo& source, bool isRestricted = false)
{
    if (source.ndim > maxDimensions)
        return valueError("memoryview: number of dimensions must not exceed 64");
    int capacity = std::max(1, source.ndim);
    auto* view = makeCell<PyMemoryView>(isRestricted ? ty().memoryview->instanceStructure() : structureFor(source), sizeof(PyMemoryView) + 3 * capacity * sizeof(ssize), source.readOnly);
    describeFully(*view, source, reinterpret_cast<ssize*>(view + 1), capacity);
    view->managed = managed;
    view->isRestricted = isRestricted;
    ++managed->exports;
    return didAllocate(ty().memoryview, view);
}

static PyMemoryView* viewOf(const auto& acquire, bool isRestricted = false)
{
    PoolMark mark;
    auto* managed = make<PyManagedBuffer>(TYPE(managedbuffer));
    TRY(acquire(managed->buffer()));
    managed->exporter.adopt(managed->master.object);
    vm().writeBarrier(managed);
    return mark.returning(addView(managed, managed->master, isRestricted));
}

JSValue newMemoryView(JSValue object, int flags)
{
    if (isMemoryView(object))
        return as<PyMemoryView>(object)->checkRestricted() ? addView(as<PyMemoryView>(object)->managed, *as<PyMemoryView>(object)) : nullptr;
    if (!hasBuffer(object))
        return typeError("memoryview: a bytes-like object is required, not '%.200s'", object);
    return holdBuffer(object, flags);
}
JSValue holdBuffer(JSValue object, int flags) { return viewOf([&](Buffer& buffer) { return buffer.acquire(object, flags); }); }

JSValue newMemoryView(JSCell* owner, uint8_t* data, ssize size, bool readOnly)
{
    return viewOf([&](Buffer& buffer) {
        buffer.fill({ }, data, size, readOnly, PyBUF_FULL_RO);
        buffer.storage = owner;
        return true;
    });
}

static uint8_t* step(const BufferInfo& view, uint8_t* pointer, int dimension, ssize index)
{
    pointer += view.strides[dimension] * index;
    return view.suboffsets && view.suboffsets[dimension] >= 0 ? *reinterpret_cast<uint8_t**>(pointer) + view.suboffsets[dimension] : pointer;
}

// Goes through two buffers of the same shape for as long as the function returns true.
static bool forEachPair(const BufferInfo& a, uint8_t* p, const BufferInfo& b, uint8_t* q, const auto& function, int dimension = 0)
{
    if (dimension == a.ndim)
        return function(p, q);
    for (ssize i = 0; i < a.shape[dimension]; ++i)
        TRY(forEachPair(a, step(a, p, dimension, i), b, step(b, q, dimension, i), function, dimension + 1));
    return true;
}

bool BufferInfo::copyTo(uint8_t* destination, char order) const
{
    if (isContiguous(order)) {
        memmove(destination, data, length);
        return true;
    }
    FullBuffer source(*this);
    FullBuffer target(*this);
    target.suboffsets = nullptr;
    setStridesFromShape(target, order);
    return forEachPair(target, destination, source, data, [&](uint8_t* p, uint8_t* q) { return memcpy(p, q, itemSize); });
}

void BufferInfo::copyFrom(Bytes bytes, char order)
{
    FullBuffer source(*this);
    source.suboffsets = nullptr;
    setStridesFromShape(source, order == 'A' && !isContiguous('C') && isContiguous('F') ? 'F' : order);
    forEachPair(FullBuffer(*this), data, source, const_cast<uint8_t*>(bytes.data()), [&](uint8_t* p, uint8_t* q) { return memcpy(p, q, std::clamp<ssize>(std::to_address(bytes.end()) - q, 0, itemSize)); });
}

static PyBytes* contents(const BufferInfo& view, char order = 'C')
{
    PyBytes* result = TRY(newBytes(view.length));
    view.copyTo(result->data(), order);
    return result;
}

JSValue newMemoryView(const BufferInfo& info) { return viewOf([&](BufferInfo& buffer) { return buffer = info, retain(info.object), true; }); }
JSValue contiguousMemoryView(JSValue object, int access, char order)
{
    auto* view = as<PyMemoryView>(TRY(newMemoryView(object)));
    if (bool isContiguous = view->isContiguous(order); access == PyBUF_WRITE || isContiguous)
        return access == PyBUF_WRITE && view->readOnly ? bufferError("underlying buffer is not writable") : isContiguous ? view : bufferError("writable contiguous buffer requested for a non-contiguous object.");
    FullBuffer copy(*view);
    PyBytes* format = newBytes(view->format);
    copy.data = as<PyBytes>(copy.object = TRY(contents(*view, order)))->data();
    copy.format = format->chars();
    copy.storage = format;
    copy.readOnly = true;
    copy.suboffsets = nullptr;
    setStridesFromShape(copy, order);
    return view->release(), newMemoryView(copy);
}

static bool haveSameShape(const BufferInfo& a, const BufferInfo& b)
{
    int i = 0;
    while (a.ndim == b.ndim && i < a.ndim && a.shape[i] && a.shape[i] == b.shape[i])
        ++i;
    return a.ndim == b.ndim && (i == a.ndim || a.shape[i] == b.shape[i]);
}

// Items

struct NativeFormat {
    const char* name;
    int size;
};
static const NativeFormat nativeFormats[] = { { "@B", 1 }, { "@b", 1 }, { "@c", 1 }, { "@h", 2 }, { "@H", 2 }, { "@i", 4 }, { "@I", 4 }, { "@l", sizeof(long) }, { "@L", sizeof(long) }, { "@q", 8 }, { "@Q", 8 },
    { "@n", 8 }, { "@N", 8 }, { "@P", 8 }, { "@?", 1 }, { "@f", 4 }, { "@d", 8 }, { "@e", 2 }, { "@Zf", 8 }, { "@Zd", 16 } };
static const char* withoutAt(const char* format) { return format + (*format == '@'); }
static const NativeFormat* nativeFormat(const char* format)
{
    auto* found = std::ranges::find_if(nativeFormats, [&](auto& entry) { return !strcmp(entry.name + 1, withoutAt(format)); });
    return found == std::end(nativeFormats) ? nullptr : found;
}
static bool isByteFormat(const NativeFormat* format) { return format && format < nativeFormats + 3; }

static const char* itemFormat(PyMemoryView* self)
{
    TRY(self->checkReleased());
    const char* format = withoutAt(self->format);
    return strlen(format) == 1 || (strlen(format) == 2 && *format == 'Z') ? format : notImplementedError("memoryview: unsupported format %s", self->format);
}

static JSValue unpackNative(const uint8_t* pointer, const NativeFormat& format)
{
    int half = format.size / 2;
    switch (char code = format.name[1]) {
    case '?':
        return pyBool(!!*pointer);
    case 'c':
        return newBytes(Bytes { pointer, 1 });
    case 'e': case 'f': case 'd':
        return pyFloat(unpackFloat(pointer, format.size, true));
    case 'Z':
        return newComplex({ unpackFloat(pointer, half, true), unpackFloat(pointer + half, half, true) });
    default:
        return intFromByteArray({ pointer, static_cast<size_t>(format.size) }, true, isASCIILower(code));
    }
}

static JSValue unpack(PyMemoryView* self, const uint8_t* pointer, const char* format)
{
    TRY(pointer && format && self->checkReleased());
    if (*format == 'B')
        return jsNumber(*pointer);
    auto* native = nativeFormat(format);
    return native ? unpackNative(pointer, *native) : notImplementedError("memoryview: format %s not supported", format);
}

static bool pack(PyMemoryView* self, uint8_t* pointer, JSValue item, const char* format)
{
    auto* native = nativeFormat(format);
    if (!native)
        return notImplementedError("memoryview: format %s not supported", format);
    alignas(8) uint8_t packed[16];
    auto convert = [&] -> bool {
        switch (*format) {
        case 'c':
            *packed = isBytes(item) ? *as<PyBytes>(item)->data() : 0;
            return isBytes(item) ? as<PyBytes>(item)->size() == 1 || valueError("") : typeError("");
        case 'f':
            return new (packed) float(TRY(toDouble(item)));
        case 'e': case 'd':
            return packFloat(TRY(toDouble(item)), packed, native->size, true);
        case 'Z':
            return format[1] == 'd' ? !!new (packed) Complex(TRY(toComplex(item))) : !!new (packed) std::complex<float>(TRY(toComplex(item)));
        case 'P':
            return isInt(item) ? intToByteArray(item, { packed, 8 }, true, intSign(item) < 0) : typeError("");
        default:
            item = TRY(toIndex(item));
            return intToByteArray(item, { packed, self->isReleased ? 8 : static_cast<size_t>(native->size) }, true, isASCIILower(*format));
        }
    };
    if (*format == '?')
        *packed = TRY(isTrue(item));
    else if (!convert()) {
        if (errorMatches(ty().TypeError))
            return typeError("memoryview: invalid type for format '%s'", format);
        return (errorMatches(ty().OverflowError) || errorMatches(ty().ValueError)) && valueError("memoryview: invalid value for format '%s'", format);
    }
    return self->checkReleased() && memcpy(pointer, packed, native->size);
}

static uint8_t* lookUp(PyMemoryView* self, uint8_t* pointer, int dimension, ssize index)
{
    if (index < 0)
        index += self->shape[dimension];
    return isValidIndex(index, self->shape[dimension]) ? step(*self, pointer, dimension, index) : indexError("index out of bounds on dimension %d", dimension + 1);
}

static uint8_t* lookUp(PyMemoryView* self, Values indices)
{
    if (std::ssize(indices) != self->ndim)
        return std::ssize(indices) < self->ndim ? notImplementedError("sub-views are not implemented") : typeError("cannot index %d-dimension view with %zd-element tuple", self->ndim, indices.size());
    uint8_t* pointer = self->data;
    for (int i = 0; i < self->ndim; ++i)
        pointer = TRY(lookUp(self, pointer, i, TRY(toSize(indices[i], ty().IndexError))));
    return pointer;
}

static bool narrowToSlice(BufferInfo& view, JSValue key)
{
    auto range = TRY(as<PySlice>(key)->unpack());
    view.shape[0] = range.adjust(view.shape[0]);
    view.data += view.strides[0] * range.start;
    view.strides[0] *= static_cast<size_t>(range.step);
    view.length = std::reduce(view.shape, view.shape + view.ndim, view.itemSize, std::multiplies());
    return true;
}

static JSValue toNestedList(PyMemoryView* self, uint8_t* pointer, const char* format, int dimension)
{
    if (dimension == self->ndim)
        return unpack(self, pointer, format);
    PyList* result = TRY(newList(self->shape[dimension]));
    for (ssize i = 0; i < self->shape[dimension]; ++i)
        result->set(i, TRY(toNestedList(self, step(*self, pointer, dimension, i), format, dimension + 1)));
    return result;
}

static Truth areEqual(const BufferInfo& a, const BufferInfo& b)
{
    if (!haveSameShape(a, b))
        return false;
    if (auto* native = nativeFormat(a.format); native && native == nativeFormat(b.format)) {
        if (strchr("?fdeZ", native->name[1]))
            return forEachPair(a, a.data, b, b.data, [&](uint8_t* p, uint8_t* q) { return richCompare(unpackNative(p, *native), unpackNative(q, *native), EQ).isTrue(); });
        if (a.isContiguous('C') && b.isContiguous('C'))
            return textOf(a.span()) == textOf(b.span());
        return forEachPair(a, a.data, b, b.data, [&](uint8_t* p, uint8_t* q) { return !memcmp(p, q, a.itemSize); });
    }
    auto unpackerFor = [](const BufferInfo& view) -> JSValue { return getAttr(TRY(call(TRY(importAttr(ID(struct), ID(Struct))), newBytes(view.format))), ID(unpack_from)); };
    JSValue left = unpackerFor(a);
    JSValue right = left ? unpackerFor(b) : JSValue();
    if (!right) {
        TRY(!errorMatches(ty().ImportError) && !errorMatches(ty().MemoryError));
        clearError();
        return false;
    }
    PyBytes* x = TRY(contents(a));
    PyBytes* y = TRY(contents(b));
    for (ssize i = 0; i * a.itemSize < a.length; ++i) {
        if (!TRY(equals(TRY(call(left, newBytes(x->span().subspan(i * a.itemSize, a.itemSize)))), TRY(call(right, newBytes(y->span().subspan(i * b.itemSize, b.itemSize)))))))
            return false;
    }
    return true;
}

static bool checkIsOneDimensional(PyMemoryView* self) { return self->ndim == 1 || (self->ndim ? notImplementedError("multi-dimensional sub-views are not implemented") : typeError("invalid indexing of 0-dim memory")); }
static bool isTupleOf(JSValue key, bool (*predicate)(JSValue)) { return isTuple(key) && std::ranges::all_of(*asTuple(key), predicate); }
static bool isEmptyTuple(JSValue key) { return isTuple(key) && !asTuple(key)->size(); }
static JSValue ifAlive(PyMemoryView* self, JSValue value) { return self->checkReleased() ? value : JSValue(); }
static JSValue tupleOfSizes(PyMemoryView* self, const ssize* sizes)
{
    PyTuple* result = newTuple(sizes ? self->ndim : 0);
    for (ssize i = 0; i < result->size(); ++i)
        result->set(i, pyInt(sizes[i]));
    return ifAlive(self, result);
}

PY_TYPE(memory_iterator, "memory_iterator", PyIndexIterator, object)
SLOT(memory_iterator, tp_iternext)(PyIndexIterator* self)
{
    auto* view = as<PyMemoryView>(TRY(self->sequence.get()));
    if (self->index >= view->shape[0])
        return self->finish();
    const char* format = TRY(itemFormat(view));
    return unpack(view, step(*view, view->data, 0, self->index++), format);
}

PY_TYPE(memoryview, "memoryview", PyMemoryView, object)
NEW(memoryview)(PyType*, JSValue object) { return newMemoryView(object); }
CLASSMETHOD(memoryview, _from_flags)(PyType*, JSValue object, int flags) { return newMemoryView(object, flags); }
SLOT(memoryview, tp_repr)(PyMemoryView* self) { return format(self->isReleased ? "<released memory at %p>" : "<memory at %p>", self); }
SLOT(memoryview, tp_iter)(PyMemoryView* self) { return self->checkReleased() && checkIsOneDimensional(self) && itemFormat(self) ? PyIndexIterator::create(TYPE(memory_iterator), self) : nullptr; }
SLOT(memoryview, tp_hash)(PyMemoryView* self)
{
    if (self->cachedHash != -1)
        return self->cachedHash;
    TRY(self->checkReleased());
    if (!self->readOnly || !isByteFormat(nativeFormat(self->format)))
        return valueError(self->readOnly ? "memoryview: hashing is restricted to formats 'B', 'b' or 'c'" : "cannot hash writable memoryview object");
    SetForScope exported(self->exports, self->exports + 1);
    TRY(!self->object || hash(self->object));
    return self->cachedHash = hashBytes(self->hasOrder('C') ? self->span() : TRY(contents(*self))->span());
}
SLOT(memoryview, tp_richcompare)(PyMemoryView* self, JSValue other, CompareOp op)
{
    if (op != EQ && op != NE)
        return NotImplemented;
    if (self->isReleased || (isMemoryView(other) && as<PyMemoryView>(other)->isReleased))
        return pyBool((other == self) == (op == EQ));
    Buffer buffer;
    if (isMemoryView(other) || buffer.acquire(other, PyBUF_FULL_RO))
        return pyBool(TRY(buffer ? areEqual(*self, FullBuffer(buffer)) : areEqual(*self, *as<PyMemoryView>(other))) == (op == EQ));
    clearError();
    return NotImplemented;
}
SLOT(memoryview, bf_getbuffer)(PyMemoryView* self, Buffer& buffer, int flags)
{
    TRY(self->checkRestricted());
    auto wants = [&](int flag) { return (flags & flag) == flag; };
    if (const char* problem = wants(PyBUF_WRITABLE) && self->readOnly ? "is not writable" : wants(PyBUF_C_CONTIGUOUS) && !self->hasOrder('C') ? "is not C-contiguous"
        : wants(PyBUF_F_CONTIGUOUS) && !self->hasOrder('F') ? "is not Fortran contiguous" : wants(PyBUF_ANY_CONTIGUOUS) && !self->hasOrder('A') ? "is not contiguous"
        : !wants(PyBUF_INDIRECT) && self->suboffsets ? "requires suboffsets" : !wants(PyBUF_STRIDES) && !self->hasOrder('C') ? "is not C-contiguous" : nullptr)
        return bufferError("memoryview: underlying buffer %s", problem);
    if (!wants(PyBUF_ND) && wants(PyBUF_FORMAT))
        return bufferError("memoryview: cannot cast to unsigned bytes if the format flag is present");
    static_cast<BufferInfo&>(buffer) = *self;
    buffer.object = retained(self);
    buffer.format = wants(PyBUF_FORMAT) ? self->format : nullptr;
    buffer.strides = wants(PyBUF_STRIDES) && self->ndim ? self->strides : nullptr;
    buffer.shape = wants(PyBUF_ND) && self->ndim ? self->shape : nullptr;
    buffer.ndim = wants(PyBUF_ND) ? self->ndim : 1;
    return ++self->exports;
}
SLOT(memoryview, bf_releasebuffer)(PyMemoryView* self, Buffer&) { --self->exports; }
SLOT(memoryview, sq_length)(PyMemoryView* self) { return TRY(self->checkReleased()) && self->ndim ? Size(self->shape[0]) : typeError("0-dim memory has no length"); }
USE_SLOT(memoryview, mp_length, memoryview_sq_length)
SLOT(memoryview, sq_item)(PyMemoryView* self, ssize index)
{
    const char* format = TRY(itemFormat(self));
    TRY(checkIsOneDimensional(self));
    return unpack(self, lookUp(self, self->data, 0, index), format);
}
SLOT(memoryview, mp_subscript)(PyMemoryView* self, JSValue key)
{
    TRY(self->checkReleased());
    if (!self->ndim && !isEmptyTuple(key))
        return key == ellipsis() ? self : typeError("invalid indexing of 0-dim memory");
    if (hasIndex(key))
        return memoryview_sq_item(self, TRY(toSize(key, ty().IndexError)));
    if (isSlice(key)) {
        TRY(self->checkRestricted() && ++self->managed->exports);
        FullBuffer part(*self);
        PyMemoryView* result = narrowToSlice(part, key) ? addView(self->managed, part) : nullptr;
        return self->managed->removeView(), result;
    }
    if (!isTupleOf(key, hasIndex))
        return isTupleOf(key, isSlice) ? notImplementedError("multi-dimensional slicing is not implemented") : typeError("memoryview: invalid slice key");
    const char* format = TRY(itemFormat(self));
    return unpack(self, lookUp(self, asTuple(key)->span()), format);
}
SLOT(memoryview, mp_ass_subscript)(PyMemoryView* self, JSValue key, JSValue value)
{
    const char* format = TRY(itemFormat(self));
    if (self->readOnly || !value)
        return typeError(self->readOnly ? "cannot modify read-only memory" : "cannot delete memory");
    if (!self->ndim)
        return key == ellipsis() || isEmptyTuple(key) ? pack(self, self->data, value, format) : typeError("invalid indexing of 0-dim memory");
    if (hasIndex(key) || isTupleOf(key, hasIndex))
        return pack(self, TRY(lookUp(self, hasIndex(key) ? Values { &key, 1 } : asTuple(key)->span())), value, format);
    if (!isSlice(key) || self->ndim != 1)
        return isSlice(key) || isTupleOf(key, isSlice) ? notImplementedError("memoryview slice assignments are currently restricted to ndim = 1") : typeError("memoryview: invalid slice key");
    Buffer buffer;
    FullBuffer target(*self);
    TRY(buffer.acquire(value, PyBUF_FULL_RO) && narrowToSlice(target, key) && self->checkReleased());
    FullBuffer source(buffer);
    if (strcmp(format, withoutAt(source.format)) || target.itemSize != source.itemSize || !haveSameShape(target, source))
        return valueError("memoryview assignment: lvalue and rvalue have different structures");
    if (target.isContiguous('C') && source.isContiguous('C'))
        return source.copyTo(target.data, 'C');
    PyBytes* copy = TRY(contents(source));
    for (ssize i = 0; i < target.shape[0]; ++i)
        memcpy(step(target, target.data, 0, i), copy->data() + i * target.itemSize, target.itemSize);
    return true;
}
DEF(memoryview, release)(PyMemoryView* self)
{
    if (!holdsWithoutLoans([&] { return !self->userCount(); }))
        return bufferError("memoryview has %zd exported buffer%s", self->userCount(), self->userCount() == 1 ? "" : "s");
    self->release();
    return None;
}
DEF(memoryview, __enter__)(PyMemoryView* self) { return ifAlive(self, self); }
DEF(memoryview, __exit__)(PyMemoryView* self, Values) { return memoryview_release(self); }
DEF(memoryview, tolist)(PyMemoryView* self) { return toNestedList(self, self->data, TRY(itemFormat(self)), 0); }
DEF(memoryview, tobytes, "($self, /, order=None)")(PyMemoryView* self, CString order)
{
    TRY(self->checkReleased());
    return !order || order == "C" || order == "F" || order == "A" ? contents(*self, order ? *order : 'C') : valueError("order must be 'C', 'F' or 'A'");
}
DEF(memoryview, hex)(PyMemoryView* self, JSValue separator, ssize bytesPerGroup)
{
    TRY(self->checkReleased());
    SetForScope exported(self->exports, self->exports + 1);
    return hexWithSeparator(self->hasOrder('C') ? self->span() : TRY(contents(*self))->span(), separator, bytesPerGroup);
}
DEF(memoryview, toreadonly)(PyMemoryView* self)
{
    BufferInfo info = *self;
    return info.readOnly = true, self->checkRestricted() ? addView(self->managed, info) : nullptr;
}
DEF(memoryview, cast)(PyMemoryView* self, StrObject formatString, JSValue shape)
{
    TRY(self->checkRestricted());
    if (!self->hasOrder('C'))
        return typeError("memoryview: casts are restricted to C-contiguous views");
    if ((shape || self->ndim != 1) && std::count(self->shape, self->shape + self->ndim, 0))
        return typeError("memoryview: cannot cast view with zeros in shape or strides");
    if (shape && !givesList(shape) && !isTuple(shape))
        return typeError("shape must be a list or a tuple");
    ssize ndim = shape ? FastSequence(shape).size() : 1;
    if (ndim > maxDimensions)
        return valueError("memoryview: number of dimensions must not exceed 64");
    if (self->ndim != 1 && ndim != 1)
        return typeError("memoryview: cast must be 1D -> ND or ND -> 1D");
    const char* format = TRY(encodeASCII(formatString))->chars();
    auto* native = nativeFormat(format);
    if (!native)
        return valueError("memoryview: destination format must be a native format prefixed with an optional '@'");
    if (!isByteFormat(nativeFormat(self->format)) && !isByteFormat(native))
        return typeError("memoryview: cannot cast between two non-byte formats");
    if (self->length % native->size)
        return typeError("memoryview: length is not a multiple of itemsize");
    ssize sizes[maxDimensions] { self->length / native->size };
    ssize product = shape ? native->size : self->length;
    for (ssize* size = sizes; JSValue item : shape ? FastSequence(shape).span() : Values { }) {
        if (!isInt(item))
            return typeError("memoryview.cast(): elements of shape must be integers");
        if ((*size = TRY(intToSize(item))) <= 0 || *size > ssizeMax / product)
            return valueError(*size <= 0 ? "memoryview.cast(): elements of shape must be integers > 0" : "memoryview.cast(): product(shape) > SSIZE_MAX");
        product *= *size++;
    }
    if (product != self->length)
        return typeError("memoryview: product(shape) * itemsize != buffer size");
    return addView(self->managed, { self->data, self->object, self->length, native->size, self->readOnly, static_cast<int>(ndim), native->name + (*format != '@'), sizes, nullptr, nullptr, self->internal, self->storage });
}
DEF(memoryview, count)(JSValue self, JSValue value) { return pyInt(iterSearch(TRY(iter(self)), value, Search::Count)); }
DEF(memoryview, index)(PyMemoryView* self, JSValue value, SliceIndexNotNone start, SliceIndexNotNone stop)
{
    TRY(self->checkReleased());
    if (self->ndim != 1)
        return self->ndim ? notImplementedError("multi-dimensional lookup is not implemented") : typeError("invalid lookup on 0-dim memory");
    for (adjustIndices(start.value, stop.value, self->shape[0]); start < stop; ++start.value) {
        if (TRY(equals(TRY(memoryview_sq_item(self, start)), value)))
            return pyInt(start.value);
    }
    return valueError("memoryview.index(x): x not found");
}
GETTER(memoryview, obj)(PyMemoryView* self) { return ifAlive(self, orNone(self->object)); }
GETTER(memoryview, nbytes)(PyMemoryView* self) { return ifAlive(self, pyInt(self->length)); }
GETTER(memoryview, readonly)(PyMemoryView* self) { return ifAlive(self, pyBool(!!self->readOnly)); }
GETTER(memoryview, itemsize)(PyMemoryView* self) { return ifAlive(self, pyInt(self->itemSize)); }
GETTER(memoryview, format)(PyMemoryView* self) { return self->checkReleased() ? newStr(self->format) : nullptr; }
GETTER(memoryview, ndim)(PyMemoryView* self) { return ifAlive(self, pyInt(self->ndim)); }
GETTER(memoryview, shape)(PyMemoryView* self) { return tupleOfSizes(self, self->shape); }
GETTER(memoryview, strides)(PyMemoryView* self) { return tupleOfSizes(self, self->strides); }
GETTER(memoryview, suboffsets)(PyMemoryView* self) { return tupleOfSizes(self, self->suboffsets); }
GETTER(memoryview, c_contiguous)(PyMemoryView* self) { return ifAlive(self, pyBool(self->hasOrder('C'))); }
GETTER(memoryview, f_contiguous)(PyMemoryView* self) { return ifAlive(self, pyBool(self->hasOrder('F'))); }
GETTER(memoryview, contiguous)(PyMemoryView* self) { return ifAlive(self, pyBool(self->hasOrder('A'))); }

// __buffer__ and __release_buffer__

struct PyBufferWrapper : PyObject {
    PY_CELL(PyBufferWrapper, PyObject)
    PY_FIELDS(PyMemoryView*, view, JSValue, object)
};
PY_TYPE(buffer_wrapper, "_buffer_wrapper", PyBufferWrapper, object)

JSValue wrapGetBuffer(JSValue self, int flags, void* wrapped) { return viewOf([&](Buffer& buffer) { return std::bit_cast<decltype(Slots::bf_getbuffer)>(wrapped)(self, buffer, flags); }); }

JSValue wrapReleaseBuffer(JSValue self, JSValue argument)
{
    if (!isMemoryView(argument))
        return typeError("expected a memoryview object");
    auto* view = as<PyMemoryView>(argument);
    if (!view->object)
        return None;
    return view->object != self ? valueError("memoryview's buffer is not this object") : view->isReleased ? valueError("memoryview's buffer has already been released") : memoryview_release(view);
}

bool slotGetBuffer(JSValue self, Buffer& buffer, int flags)
{
    JSValue view = TRY(applyRequiredSpecial(self, ID(__buffer__), { pyInt(flags) }));
    if (!isMemoryView(view))
        return typeError("%T.__buffer__() must return a memoryview, not %T", self, view);
    TRY(buffer.acquire(view, flags));
    auto* wrapper = make<PyBufferWrapper>(TYPE(buffer_wrapper));
    wrapper->view.adopt(as<PyMemoryView>(view));
    wrapper->object = self;
    buffer.object = retained(wrapper);
    return true;
}

static void callReleaseBuffer(JSValue self, PyMemoryView* view)
{
    PoolScope poolScope;
    ErrorSaver saver;
    if (!applyRequiredSpecial(self, ID(__release_buffer__), { view }))
        reportUnraisable("Exception ignored in __release_buffer__ of %s", self);
}

void slotReleaseBuffer(JSValue self, Buffer& buffer)
{
    PyMemoryView* view = viewOf([&](BufferInfo& copy) {
        copy = buffer;
        copy.object = { };
        return true;
    }, true);
    callReleaseBuffer(self, view);
    view->release();
    for (JSValue base : typeOf(self)->order()) {
        if (auto slot = asType(base)->bf_releasebuffer; slot && slot != slotReleaseBuffer)
            return slot(self, buffer);
    }
}

SLOT(buffer_wrapper, bf_releasebuffer)(PyBufferWrapper* self, Buffer&)
{
    PyMemoryView* view = TRY_VOID(self->view.take());
    JSValue object = self->object.take();
    --view->exports;
    if (typeOf(object)->bf_releasebuffer == slotReleaseBuffer)
        view->object != object ? callReleaseBuffer(object, view) : view->exports ? void() : view->release();
    forget(view), settle(), ensureStillAliveHere(object);
}

struct PyPickleBuffer : PyObject {
    PY_CELL(PyPickleBuffer, PyObject)
    PY_FIELDS(PyMemoryView*, view)
    bool isHeld() { return (view && view->object) || valueError("operation forbidden on released PickleBuffer object"); }
};
PY_TYPE(pickleBuffer, "pickle.PickleBuffer", PyPickleBuffer, object)
NEW(pickleBuffer, "(buffer, /)")(PyType* type, JSValue exporter)
{
    auto* self = make<PyPickleBuffer>(type);
    return self->view = as<PyMemoryView>(TRY(holdBuffer(exporter, PyBUF_FULL_RO))), self;
}
BufferInfo* viewOfPickleBuffer(JSValue self) { return as<PyPickleBuffer>(self)->isHeld() ? as<PyPickleBuffer>(self)->view.get() : nullptr; }
SLOT(pickleBuffer, bf_getbuffer)(PyPickleBuffer* self, Buffer& view, int flags) { return self->isHeld() && view.acquire(self->view->object, flags); }
SLOT(pickleBuffer, bf_releasebuffer)(PyPickleBuffer*, Buffer&) { }
DEF(pickleBuffer, raw)(PyPickleBuffer* self)
{
    auto* raw = as<PyMemoryView>(TRY(newMemoryView(self)));
    BufferInfo bytes = *raw;
    TRY((!bytes.suboffsets && bytes.isContiguous('A')) || bufferError("cannot extract raw buffer from non-contiguous buffer"));
    bytes.format = "B", bytes.ndim = bytes.itemSize = 1, bytes.shape = bytes.strides = nullptr;
    JSValue result = addView(raw->managed, bytes);
    return raw->release(), result;
}
DEF(pickleBuffer, release)(PyPickleBuffer* self) { return self->view.clear(), None; }

#include "PyMemoryView.inc"

} // namespace JSC::Py
