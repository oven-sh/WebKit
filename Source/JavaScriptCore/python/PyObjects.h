#pragma once

#include "JSGenericTypedArrayViewInlines.h"
#include "JSTypedArrays.h"
#include "PyType.h"

template<> const JSC::ClassInfo JSC::JSUint8Array::s_info;

namespace JSC::Py {

// Instances of classes that derive from nothing but object. Laid out like JSFinalObject.
struct PyInstance : PyObjectOn<JSObjectWithButterfly, PyInstanceType> {
    PY_CELL(PyInstance, PyObjectOn)
    PyInstance(VM& vm, Structure* structure) : Base(vm, structure) { }
    static JSObject* allocateDefault(PyType*);
    template<typename Visitor> void visitMore(Visitor& visitor) { visitor.appendValuesHidden(inlineStorageUnsafe(), structureID().decontaminate().decode()->inlineCapacity()); }
};

struct PyNativeObject : PyObject {
    PY_CELL(PyNativeObject, PyObject)
};

// An instance of a subclass of str or int.
struct PyBox : PyObject {
    PY_CELL(PyBox, PyObject)
    PY_FIELDS(JSValue, value)
};

// An instance of a subclass of float, or one of the few floats that JSValue cannot hold.
struct PyFloatBox : PyObject {
    PY_CELL(PyFloatBox, PyObject)
    using Atom = Self;
    double value { 0 };
};

struct PyComplex : PyObject {
    PY_CELL(PyComplex, PyObject)
    using Atom = Self;
    Complex value() const { return { real, imag }; }
    double real { 0 };
    double imag { 0 };
};

// The length and the items are what op_get_internal_field calls fields 0, 1, 2... They also make a butterfly, which takes the tag of the length for its capacity.
struct PyTuple : PyObjectOn<JSArray, PyTupleType> {
    PY_CELL(PyTuple, PyObjectOn)
    PyTuple(VM& vm, Structure* structure) : Base(vm, structure, nullptr) { }
    static constexpr IndexingType initialIndexingType = CopyOnWriteArrayWithContiguous;
    static constexpr unsigned structureFlags = JSView::structureFlags & ~InterceptsGetOwnPropertySlotByIndexEvenWhenLengthIsNotZero;
    using JSObject::getOwnPropertySlotByIndex;
    void expose(); // Before JavaScript can see it.
    static constexpr JSType derivedJSType = PyDerivedTupleType;
    static constexpr ssize maxSize = IndexingHeader::maximumLengthForPython;
    static PyTuple* create(PyType*, ssize size, ssize hiddenItems = 0); // The items are empty.
    static JSObject* allocateDefault(PyType* type) { return create(type, 0); }
    ssize size() const { return static_cast<int32_t>(JSValue::encode(length)); } // Compiled code sets it last.
    JSValue* data() const { return const_cast<JSValue*>(&length + 1); }
    JSValue at(ssize i) const { ASSERT(i >= 0); return data()[i]; }
    inline void set(ssize, JSValue);
    Values span() const { return { data(), static_cast<size_t>(size()) }; }
    const JSValue* begin() const { return data(); }
    const JSValue* end() const { return data() + size(); }
    PyTuple* slice(ssize start, ssize stop);
    ssize& cachedHash() { return *reinterpret_cast<ssize*>(data() + size()); } // Unless items are hidden.
    template<typename Visitor> void visitMore(Visitor& visitor) { visitor.appendValues(reinterpret_cast<WriteBarrier<Unknown>*>(data()), size()); }
    void visitMoreReferences(ReferenceVisitor& visitor) { std::ranges::for_each(span() | std::views::reverse, std::ref(visitor)); }
    JSValue length;
};

// Storage that programs never see. The owner counts the references.
struct ValueArray : JSCell {
    PY_CELL(ValueArray, JSCell)
    ValueArray(VM& vm, Structure* structure, ssize size) : Base(vm, structure), size(size) { std::fill_n(data(), size, JSValue()); }
    static ValueArray* create(ssize size);
    JSValue* data() { return reinterpret_cast<JSValue*>(this + 1); }
    void set(ssize i, JSValue value) { Py::vm().writeBarrier(this, data()[i] = value); }
    template<typename Visitor> void visitMore(Visitor& visitor) { visitor.appendValues(reinterpret_cast<WriteBarrier<Unknown>*>(data()), size); }
    const ssize size;
};

struct PyStructSequence : PyTuple {
    PY_CELL(PyStructSequence, PyTuple)
    static constexpr JSType exactJSType = PyDerivedTupleType;
    static JSObject* allocateDefault(PyType*);
    static ssize visibleCount(PyType* type) { return fieldCount(type) - (type->spec->basicSize - 32) / 8; }
    static ssize fieldCount(PyType*);
    template<typename Visitor> void visitMore(Visitor&);
    void visitMoreReferences(ReferenceVisitor&);
};

// Any JSArray, seen as a list. Only instances of subclasses are allocated as this class.
struct PyList : PyObjectOn<JSArray, DerivedArrayType> {
    PY_CELL(PyList, PyObjectOn)
    PyList(VM& vm, Structure* structure, Butterfly* butterfly, ValueArray* hidden) : Base(vm, structure, butterfly), hidden(hidden) { }
    static constexpr IndexingType initialIndexingType = ArrayWithContiguous;
    static JSObject* allocateDefault(PyType*);
    bool isPlain() const { return (indexingMode() & (IndexingShapeMask | CopyOnWrite)) == ContiguousShape; }
    bool isOpaque() const { return type() == PyObjectType; } // No array. See PyType::hidesItems.
    bool isDense() { return isPlain() || isOpaque() || normalize(); } // Not if JavaScript has frozen it, or left large gaps.
    ssize size() { return isPlain() ? butterfly()->publicLength() : sizeSlow(); }
    JSValue* data() { return isPlain() ? butterfly()->indexingPayload<JSValue>() : dataSlow(); } // May have holes. Null unless dense.
    JSValue at(ssize i) { ASSERT(i >= 0 && i < size()); return isDense() ? orNone(data()[i]) : atSlow(i); }
    inline bool set(ssize, JSValue);
    Items span(); // Linear, and without holes. Valid until code runs.
    inline bool append(JSValue);
    bool resize(ssize); // New items are holes.
    bool resizeWithoutCounting(ssize);
    bool insert(ssize, JSValue);
    bool extend(JSValue iterable);
    bool extend(Values);
    bool replace(ssize start, ssize stop, Values);
    bool sort(JSValue key = { }, bool reverse = false);
    bool reverse();
    PyList* slice(ssize start, ssize stop);
    PyTuple* toTuple();
    bool normalize();
    void visitMoreReferences(ReferenceVisitor&);
    template<typename Visitor> void visitMore(Visitor& visitor)
    {
        if (ValueArray* items = hidden)
            visitor.appendUnbarriered(items), items->visitMore(visitor);
    }
    ValueArray* hidden;
    ssize hiddenCount { 0 };

private:
    ssize sizeSlow();
    JSValue* dataSlow();
    JSValue atSlow(ssize);
    bool setSlow(ssize, JSValue);
};

// The value of a global that compiled code refers to directly.
struct GlobalCell : JSCell {
    PY_CELL(GlobalCell, JSCell)
    PY_FIELDS(JSValue, value, JSValue, lazyImport, Unowned<PyDict*>, owner, Unowned<JSString*>, name, Unowned<JSObject*>, bindings) // Compiled code takes its slow path if the value is empty.
    GlobalCell(VM& vm, Structure* structure) : Base(vm, structure) { lifeOf(this) = Life::newborn; }
    JSValue get() const { return value ? value.get() : lazyImport.get(); }
    void set(JSValue);
    InlineWatchpointSet isConstant { ClearWatchpoint };
    uint8_t kind { 0 }; // For compiled code that expects an AttributeCell.
    bool hidesValue { false };
    InlineWatchpointSet isAbsent { IsWatched }, hasNoBindings { IsWatched }; // In modules of JavaScript.
};

// How a name resolves in a type. That of kind Own vouches for the cache entries with an offset.
struct AttributeCell : JSCell {
    PY_CELL(AttributeCell, JSCell)
    PY_FIELDS(Unowned<JSValue>, value, Unowned<JSValue>, target, JSString*, name, Unowned<PyType*>, after, AttributeCell*, next) // `after`: for super().
    enum Kind : uint8_t { Invalid, Generic, Missing, Own, Value, Accessor, Hook, Descriptor, ClassDescriptor, InDict, NativeGetter, BindsFunction, Shared, Property, Inherited, InheritedGetter };
    enum Flavor : uint8_t { IsMethod = 1, IsPut = 2, OfClass = 4, IsInDict = 8, IsMember = 16, IsProperty = 32 };
    AttributeCell(VM& vm, Structure* structure) : Base(vm, structure) { }
    static AttributeCell* find(PyType*, StringImpl* name, unsigned flavor, PyType* after = nullptr, PropertyOffset = invalidOffset); // On any thread.
    static AttributeCell* ensure(PyType*, JSString* name, unsigned flavor, PyType* after = nullptr, PropertyOffset = invalidOffset);
    static PyType* guarantorOf(Structure*);
    static AttributeCell* ownCellOf(Structure* structure) { return TRY_KEEPING(guarantorOf(structure))->ownCell.get(); }
    JSValue property(JSCell* base) const { return kind == Property ? asObject(base)->getDirect(offset) : target->asCell()->structureID() == structureOfTarget ? asObject(target)->getDirect(offset) : JSValue(); }
    InlineWatchpointSet isValid { IsWatched };
    Kind kind;
    uint8_t flavor { 0 };
    bool isValueOwn { false }; // The type refers to it.
    ssize hash { 0 }; // Of the name.
    PropertyOffset offset { invalidOffset }; // In an object of JavaScript.
    StructureID structureOfTarget;
    void setValue(PyType*, JSValue);
    InlineWatchpointSet isConstant { IsWatched };
};
static_assert(OBJECT_OFFSETOF(GlobalCell, kind) == OBJECT_OFFSETOF(AttributeCell, kind));

struct DictEntry {
    bool hold() { return noted(key), noted(value), true; }
    ssize hash; // -1 if it comes from JavaScript.
    JSValue key; // Empty if deleted.
    JSValue value;
};

struct DictTable {
    uint8_t log2Size;
    uint8_t log2IndexBytes;
    bool hasOnlyStringKeys;
    unsigned usable;
    unsigned entryCount;
    StructureID sharesKeysWith; // The instances of a class, whose attributes die in a fixed order.
    template<typename T> T* indices() { return reinterpret_cast<T*>(this + 1); }
    DictEntry* entries() { return reinterpret_cast<DictEntry*>(indices<uint8_t>() + (1ULL << log2IndexBytes)); }
};
extern DictTable* const emptyDictTable;

// Goes through a plain object, a Map or a Set.
struct ForeignCursor {
    bool start(JSObject*, bool isReversed = false);
    Truth next(JSValue& key, JSValue& value, bool needsValue = true); // The value is empty if the key has gone.
    static bool next(const JSObject*, ssize& position, JSValue& key, JSValue& value);
    JSObject* source { nullptr };
    JSCell* state { nullptr }; // The keys, or where the object has them.
    ssize position { 0 }, count { 0 }; // The position is negative on the way back. The caller counts the steps.
};
ssize sizeOfForeign(const JSObject*);
bool knowsItsSize(const JSObject*);
JSValue deferError(); // Until the operation ends or runs code.

// Or a plain object or a Map, seen as a dict. Those have none of the fields.
struct PyDict : PyObject {
    PY_CELL(PyDict, PyObject)
    PY_FIELDS(PyDict*, absentCells, Unowned<PyType*>, ofClass) // Compiled code leaves a dict with `absentCells` to the runtime.
    static constexpr JSType exactJSType = PyDictType;
    static constexpr JSType derivedJSType = PyDerivedDictType;
    bool isNative() const { return JSTypeRange { PyDictType, PyFrozenDictType }.contains(type()); }
    bool isGuarded() const { return absentCells && !absentCells->table->hasOnlyStringKeys; } // By what JavaScript has defined.
    bool mayRunCode() const { return !isNative() || isGuarded(); } // To tell what it has.
    ssize size() const { return isNative() ? used : sizeOfForeign(this); }
    ssize reportedSize(ssize ofEntry, ssize ofIndex = 0);
    Maybe find(JSValue key);
    Maybe find(JSValue key, ssize hash);
    JSValue get(JSString* key); // Ignores errors, which only the __eq__ of another key can raise.
    Truth contains(JSValue key);
    bool set(JSValue key, JSValue value);
    bool set(JSValue key, ssize hash, JSValue value);
    JSValue setDefault(JSValue key, JSValue value);
    Maybe pop(JSValue key);
    Maybe pop(JSValue key, ssize hash, bool needsValue = true);
    bool remove(JSValue key); // Raises KeyError.
    void clear();
    bool tryClear();
    bool reserve(ssize additional, bool forStrings = true);
    enum class Merge { KeepExisting, Override };
    bool merge(JSValue mapping, Merge = Merge::Override, JSValue* duplicate = nullptr); // Fails without raising if it reports a duplicate key.
    bool mergePairs(JSValue iterable, Merge = Merge::Override);
    bool update(JSValue mappingOrPairs);
    PyDict* copy();
    PyList* keys();
    PyList* values();
    PyList* items();
    GlobalCell* cellFor(JSString* name);
    void reportChanges(); // To watchers.
    void reportChanges(PyType*);
    JSValue storedValueOf(const DictEntry& entry) const { return absentCells && entry.value.isCell() && entry.value.asCell()->type() == CellType ? static_cast<GlobalCell*>(entry.value.asCell())->get() : entry.value; }
    JSValue valueOf(const DictEntry& entry) const // Fails only if guarded.
    {
        if (absentCells) [[unlikely]]
            return storedValueOf(entry).isGetterSetter() ? access(storedValueOf(entry), { }) : storedValueOf(entry);
        return entry.value;
    }
    JSValue access(JSValue accessor, JSValue valueToSet) const;
    // Safe while the dict changes. The entry is borrowed.
    bool next(ssize& position, DictEntry& result) const
    {
        if (!isNative()) [[unlikely]]
            return result.hash = -1, ForeignCursor::next(this, position, result.key, result.value);
        for (DictEntry* entries = table->entries(); position < table->entryCount; ++position) {
            if (DictEntry& entry = entries[position]; entry.key) {
                result = { entry.hash, isGuarded() ? noted(entry.key) : entry.key, valueOf(entry) ?: deferError() };
                ++position;
                return true;
            }
        }
        return false;
    }
    template<bool borrows> struct Iterator {
        bool operator!=(std::nullptr_t) { return borrows ? dict->next(position, entry) : (drainPool(mark), dict->next(position, entry) && entry.hold()); }
        void operator++() { }
        std::pair<JSValue, JSValue> operator*() const { return { entry.key, entry.value }; }
        const PyDict* dict;
        ssize position { 0 };
        DictEntry entry { };
        unsigned mark { pool.size };
        Iterator begin() { return *this; }
        std::nullptr_t end() { return nullptr; }
    };
    Iterator<false> begin() const { return { this }; } // Tidily.
    std::nullptr_t end() const { return nullptr; }
    Iterator<true> borrowed() const { return { this }; }
    template<typename Visitor> void visitMore(Visitor&);
    void visitMoreReferences(ReferenceVisitor& visitor) { std::for_each_n(table->entries(), table->entryCount, [&](auto& entry) { visitor(entry.key), visitor(entry.value); }); }

    static constexpr ssize notFound = -1;
    static constexpr ssize lookupFailed = -3;
    ssize indexOf(JSValue key, ssize hash);
    void removeAt(ssize index);
    bool insertNew(JSValue key, ssize hash, JSValue value);
    bool resizeTable(uint8_t log2Size);
    void releaseBySharedKeys(const ScopedLambda<void(JSValue)>&); // The values that come first.

    DictTable* table { emptyDictTable };
    ssize used { 0 };
};

struct PyFrozenDict : PyDict {
    PY_CELL(PyFrozenDict, PyDict)
    static constexpr JSType exactJSType = PyFrozenDictType;
    static constexpr JSType derivedJSType = PyFrozenDictType;
    ssize cachedHash { -1 };
};

struct PyDictView : PyObject {
    PY_CELL(PyDictView, PyObject)
    PY_FIELDS(PyDict*, dict)
    static PyDictView* create(PyType*, PyDict*);
};

struct SetEntry {
    bool hold() { return noted(key), true; }
    JSValue key; // Empty: unused if the hash is 0, deleted if it is -1.
    ssize hash;
};

// set and frozenset, or a Set.
struct PySet : PyObject {
    PY_CELL(PySet, PyObject)
    static constexpr JSType exactJSType = PySetType;
    static constexpr JSType derivedJSType = PySetType;
    static constexpr ssize minSize = 8;
    bool isNative() const { return type() == PySetType; }
    ssize size() const { return isNative() ? used : sizeOfForeign(this); }
    bool add(JSValue key);
    bool add(JSValue key, ssize hash);
    Truth contains(JSValue key);
    Truth contains(JSValue key, ssize hash);
    Truth discard(JSValue key);
    Truth discard(JSValue key, ssize hash);
    bool update(JSValue iterable);
    void clear();
    JSValue pop();
    bool next(ssize& position, SetEntry& result) const
    {
        if (JSValue unused; !isNative()) [[unlikely]]
            return result.hash = -1, ForeignCursor::next(this, position, result.key, unused);
        for (; position <= mask; ++position) {
            if (table[position].key) {
                result = table[position++];
                return true;
            }
        }
        return false;
    }
    template<typename Visitor> void visitMore(Visitor&);
    void visitMoreReferences(ReferenceVisitor& visitor) { std::for_each_n(table, hasOnlyAtoms && !visitor.wantsAll ? 0 : mask + 1, [&](auto& entry) { visitor(entry.key); }); }
    inline void occupy(SetEntry&, JSValue key, ssize hash);
    bool isFull() { return fill * 5 >= mask * 3; }

    ssize fill { 0 };
    ssize used { 0 };
    ssize mask { minSize - 1 };
    SetEntry* table { smallTable };
    ssize cachedHash { -1 };
    ssize finger { 0 };
    bool hasOnlyAtoms { true };
    SetEntry smallTable[minSize] { };
};

// The vector is never auxiliary memory, so this skips the visitChildren() of JSUint8Array.
struct PyByteView : PyObjectOn<JSUint8Array, Uint8ArrayType> {
    PyByteView(VM& vm, ConstructionContext&& context) : PyObjectOn(vm, context) { }
    static constexpr const ClassInfo* info() { return &JSUint8Array::s_info; }
    static size_t estimatedSize(JSCell* cell, VM& vm) { return JSCell::estimatedSize(cell, vm); }
    static void visitChildren(JSCell* cell, SlotVisitor& visitor) { JSArrayBufferView::visitChildren(cell, visitor); }
    static void visitChildren(JSCell* cell, AbstractSlotVisitor& visitor) { JSArrayBufferView::visitChildren(cell, visitor); }
    void expose(uint8_t* data, ssize size)
    {
        if (static_cast<size_t>(byteCount = size) > MAX_ARRAY_BUFFER_SIZE || hasArrayBuffer()) [[unlikely]]
            return setOwnMemory(data, size);
        m_vector.setWithoutBarrier(data);
        m_length = size;
    }
    ssize byteCount { 0 };
};

struct PyBytes : PyByteView {
    PY_CELL(PyBytes, PyByteView)
    PyBytes(VM& vm, Structure* structure) : Base(vm, ConstructionContext(structure, 0, nullptr)) { m_mode = static_cast<TypedArrayMode>(isImmutableMode); }
    static PyBytes* create(PyType*, ssize size); // Uninitialized.
    static JSObject* allocateDefault(PyType* type) { return create(type, 0); }
    ssize size() const { return byteCount; }
    uint8_t* data() const { return const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(this + 1)); }
    const char* chars() const { return reinterpret_cast<const char*>(data()); } // NUL terminated.
    Bytes span() const { return { data(), static_cast<size_t>(byteCount) }; }
    PyBytes* shrink(ssize); // For an object that nothing has seen yet.
    ssize cachedHash { -1 };
};

// Or any Uint8Array. What JavaScript sees tracks the length of a resizable buffer.
struct PyByteArray : PyByteView {
    PY_CELL(PyByteArray, PyByteView)
    PY_FIELDS(PyBytes*, storage)
    static constexpr bool isResizableOrGrowableSharedTypedArray = true;
    PyByteArray(VM&, Structure*);
    bool isNative() const { return reinterpret_cast<const uint8_t*>(this)[typeInfoFlagsOffset()] & MayOverrideGetCallData; }
    ssize size() const { return isNative() ? byteCount : length(); }
    uint8_t* data() const { return static_cast<uint8_t*>(vector() ?: const_cast<char*>("")); }
    std::span<uint8_t> span() const { return { data(), static_cast<size_t>(size()) }; }
    bool canWrite();
    bool canResize() { return (isNative() && !exports && !hasArrayBuffer()) || canResizeSlow(); }
    bool canResizeSlow();
    bool canSkip(ssize count, ssize rest);
    bool resize(ssize);
    bool resizeWithZeros(ssize);
    bool replace(ssize start, ssize stop, Bytes);
    void setSize(ssize size) { expose(data(), size), data()[size] = 0; }
    void adopt(PyBytes* unshared, ssize size) { expose((storage = unshared)->data(), size), data()[size] = 0; }
    ssize exports { 0 };
};

// Keeps memory of JavaScript where it is.
struct PinnedMemory {
    PinnedMemory(ArrayBuffer* orNull) : buffer(orNull) { buffer ? pin() : void(); }
    ~PinnedMemory() { buffer ? unpin() : void(); }
    void pin();
    void unpin();
    ArrayBuffer* buffer;
    BufferMemoryHandle* handle;
};

// A typed array, if there is one that fits.
struct PyMaybeView : PyObjectOn<JSArrayBufferView, PyObjectType> {
    PyMaybeView(VM& vm, Structure* structure) : PyMaybeView(vm, ConstructionContext(structure, 0, nullptr)) { }
    PyMaybeView(VM& vm, ConstructionContext&& context) : PyObjectOn(vm, context) { }
    static constexpr const ClassInfo* info() { return JSArrayBufferView::Base::info(); }
    static void visitChildren(JSCell* cell, auto& visitor) { cell->type() == PyObjectType ? JSNonFinalObject::visitChildren(cell, visitor) : JSArrayBufferView::visitChildren(cell, visitor); }
    bool isPinned() { return hasArrayBuffer() && existingBufferInButterfly()->isPinned(); }
};

struct PyArrayFields : PyMaybeView {
    PY_CELL(PyArrayFields, PyMaybeView)
    PY_FIELDS(PyBytes*, storage)
    static constexpr bool isResizableOrGrowableSharedTypedArray = true;
    void expose() { setOwnMemory(storage->data(), size * elementSize(JSCell::type())); }
    ssize size;
    char code;
};

struct PySlice : PyObject {
    PY_CELL(PySlice, PyObject)
    PY_FIELDS(JSValue, start, JSValue, stop, JSValue, step)
    void visitAllReferences(ReferenceVisitor& visitor) { visitor(step, start, stop); }
    struct Range {
        ssize adjust(ssize length); // Clips to the length and returns the number of items.
        ssize start;
        ssize stop;
        ssize step;
    };
    std::optional<Range> unpack();
    bool indices(JSValue length, JSValue& start, JSValue& stop, JSValue& step);
};

struct PyRange : PyObject {
    PY_CELL(PyRange, PyObject)
    PY_FIELDS(Unowned<JSValue>, start, Unowned<JSValue>, stop, Unowned<JSValue>, step, Unowned<JSValue>, length, Unowned<JSValue>, end) // `end` follows the last item. Empty unless a loop can count in int32.
    static constexpr JSType exactJSType = PyRangeType;
};

struct PyRangeIterator : PyRange {
    PY_CELL(PyRangeIterator, PyRange)
    static constexpr JSType exactJSType = PyObjectType;
};

// Looks like a JSValue if it fits in int32. Not below that range.
struct BoxedIndex {
    BoxedIndex(ssize value) : bits(value > INT32_MAX ? value : JSValue::encode(jsNumber(static_cast<int32_t>(value)))) { }
    operator ssize() const { return bits < 0 ? static_cast<int32_t>(bits) : bits; }
    ssize operator+() const { return *this; }
    ssize operator++(int) { return std::exchange(*this, *this + 1); }
    void operator+=(ssize count) { *this = *this + count; }
    int64_t bits;
};

// The iterators of the built-in sequences.
struct PyIndexIterator : PyObject {
    PY_CELL(PyIndexIterator, PyObject)
    PY_FIELDS(JSValue, sequence) // Empty when exhausted.
    static PyIndexIterator* create(PyType*, JSValue sequence, ssize index = 0);
    JSValue finish()
    {
        sequence.clear();
        return { };
    }
    JSValue reduce(JSString* constructor, JSValue empty);
    JSValue setState(JSValue state, ssize min, const ScopedLambda<ssize()>& max);
    BoxedIndex index { 0 };
};

// These two go through plain sequences without iterators, as long as they have a position. Its sign is set when one has ended.
struct PyEnumerate : PyObject {
    PY_CELL(PyEnumerate, PyObject)
    PY_FIELDS(Unowned<JSValue>, position, JSValue, source, Unowned<JSValue>, count, PyTuple*, lent)
};
struct PyFunctionIterator : PyObject { // filter, map and zip
    PY_CELL(PyFunctionIterator, PyObject)
    PY_FIELDS(Unowned<JSValue>, position, PyTuple*, sources, JSValue, predicate, PyTuple*, lent, JSValue, function)
    void visitAllReferences(ReferenceVisitor& visitor) { visitor.properties(this), visitor(predicate, sources, lent, function); }
    bool isStrict { false };
};

struct PyDictIterator : PyObject {
    PY_CELL(PyDictIterator, PyObject)
    PY_FIELDS(PyDict*, dict, PyTuple*, lent, JSObject*, source, Unowned<JSCell*>, state) // Those of a ForeignCursor.
    ssize used { 0 };
    ssize position { 0 };
    ssize remaining { 0 };
};

struct PyCell : PyObject {
    PY_CELL(PyCell, PyObject)
    PY_FIELDS(JSValue, value)
};

struct PyCapsule : PyObject {
    PY_CELL(PyCapsule, PyObject)
    PY_FIELDS(JSValue, owner) // Of what is pointed to.
    bool needsFinalizing() { return destructor; }
    void willDie();
    void* pointer { nullptr };
    const char* name { nullptr };
    void* context { nullptr };
    void* destructor { nullptr };
    void (*willBeUsed)(PyCapsule*) { nullptr };
};

struct PyModule : PyObject {
    PY_CELL(PyModule, PyObject)
    PY_FIELDS(PyDict*, dict, JSValue, name)
    static JSObject* allocateDefault(PyType*);
    bool add(const char* name, JSValue);
    bool add(const char* name, const char* value);
    template<std::integral T> bool add(const char* name, T);
    bool add(PyType*);
    bool needsFinalizing();
    void willDie();
    const ModuleSpec* spec { nullptr };
    NativeModule* native { nullptr };
    const char* file { nullptr }; // If it is built in.
};

struct PyTraceback : PyObject {
    PY_CELL(PyTraceback, PyObject)
    PY_FIELDS(PyTraceback*, next, PyFrame*, frame)
    int line();
    int lasti { 0 };
    int lineno { -1 };
};

struct PyException : PyObjectOn<ErrorInstance, ErrorInstanceType> {
    PY_CELL(PyException, PyObjectOn)

    PyException(VM&, Structure*);
    void setCause(PyException* value)
    {
        cause = value;
        suppressContext = true;
        didChange();
    }
    void didChange() { structure()->typeInfo().isPythonObject() ? void() : updateProperties(); }
    void updateProperties();
    PyTraceback* wholeTraceback() { return owesTraceback ? takeStack() : void(), traceback; }
    void takeStack();
    PyException* fields() { return structure()->typeInfo().isPythonObject() ? this : twin(); } // An error of JavaScript has no room for those of subclasses.
    PyException* twin();
    static constexpr bool visitsProperties = true;
    void visitMoreReferences(ReferenceVisitor& visitor) { visitor.properties(this), visitor(args), visitor(traceback), visitor(cause), visitor(context); }
};
struct PyStopIteration : PyException { PY_CELL(PyStopIteration, PyException) PY_FIELDS(JSValue, value) };
struct PySystemExit : PyException { PY_CELL(PySystemExit, PyException) PY_FIELDS(JSValue, code) };
struct PyExceptionGroup : PyException { PY_CELL(PyExceptionGroup, PyException) PY_FIELDS(JSValue, message, PyTuple*, exceptions, JSValue, exceptionsRepr) };
struct PyImportError : PyException { PY_CELL(PyImportError, PyException) PY_FIELDS(JSValue, message, JSValue, name, JSValue, path, JSValue, nameFrom) };
struct PyNameError : PyException { PY_CELL(PyNameError, PyException) PY_FIELDS(JSValue, name) };
struct PyAttributeError : PyException { PY_CELL(PyAttributeError, PyException) PY_FIELDS(JSValue, object, JSValue, name) };
struct PyOSError : PyException {
    PY_CELL(PyOSError, PyException)
    PY_FIELDS(JSValue, errorNumber, JSValue, errorString, JSValue, filename, JSValue, filename2)
    ssize written { -1 };
};
struct PySyntaxError : PyException {
    PY_CELL(PySyntaxError, PyException)
    PY_FIELDS(JSValue, message, JSValue, filename, JSValue, lineno, JSValue, offset, JSValue, endLineno, JSValue, endOffset, JSValue, text, JSValue, printFileAndLine, JSValue, metadata)
};
struct PyUnicodeError : PyException {
    PY_CELL(PyUnicodeError, PyException)
    PY_FIELDS(JSValue, encoding, JSValue, object, JSValue, reason)
    bool range(bool objectIsBytes, ssize& start, ssize& end); // Clipped to the object.
    ssize start { 0 };
    ssize end { 0 };
};

struct PyBuiltin : PyCallable {
    PY_CELL(PyBuiltin, PyCallable)
    PY_FIELDS(JSValue, self, JSValue, module)
    inline PyBuiltin(VM&, Structure*);
    const MethodDef* def { nullptr };
    const void* defForC { nullptr };
};

struct PyMethod : PyCallable {
    PY_CELL(PyMethod, PyCallable)
    PY_FIELDS(Unowned<JSValue>, function, JSValue, self, Unowned<PyCallee*>, form)
    void visitAllReferences(ReferenceVisitor& visitor) { visitor(form && !visitor.isForPrograms ? form : function.get()), visitor(self); }
};

struct PyDescriptor : PyCallable {
    PY_CELL(PyDescriptor, PyCallable)
    PY_FIELDS(PyType*, owner, JSString*, name, JSValue, qualname, JSObject*, methodForm)
    const void* ownerForC { nullptr };
    const void* defForC[2] { };
};
struct PyMethodDescriptor : PyDescriptor {
    PY_CELL(PyMethodDescriptor, PyDescriptor)
    const MethodDef* def { nullptr };
};

struct PyWrapperDescriptor : PyDescriptor {
    PY_CELL(PyWrapperDescriptor, PyDescriptor)
    const SlotDef* def { nullptr };
    void* wrapped { nullptr };
};
struct PyMemberDescriptor : PyDescriptor {
    PY_CELL(PyMemberDescriptor, PyDescriptor)
    PY_FIELDS(JSCell*, propertyKey) // For __slots__: the name, or a private symbol if a base has a slot of that name.
    inline PropertyName key();
    MemberDef def { };
};
struct PyTupleGetter : PyObject {
    PY_CELL(PyTupleGetter, PyObject)
    PY_FIELDS(JSValue, doc)
    ssize index;
};
struct PyGetSetDescriptor : PyDescriptor {
    PY_CELL(PyGetSetDescriptor, PyDescriptor)
    const GetSetDef* def { nullptr };
};

struct PyProperty : PyObject {
    PY_CELL(PyProperty, PyObject)
    PY_FIELDS(JSValue, getter, JSValue, setter, JSValue, deleter, JSValue, doc, JSValue, name)
    bool usesGetterDoc { false };
};
struct PyMethodDecorator : PyObject { // classmethod and staticmethod
    PY_CELL(PyMethodDecorator, PyObject)
    PY_FIELDS(JSValue, callable)
    void visitAllReferences(ReferenceVisitor& visitor) { visitor(callable), visitor.properties(this); }
};

enum BufferFlag : int {
    PyBUF_SIMPLE = 0, PyBUF_WRITABLE = 1, PyBUF_FORMAT = 4, PyBUF_ND = 8, PyBUF_STRIDES = 0x10 | PyBUF_ND, PyBUF_C_CONTIGUOUS = 0x20 | PyBUF_STRIDES, PyBUF_F_CONTIGUOUS = 0x40 | PyBUF_STRIDES,
    PyBUF_ANY_CONTIGUOUS = 0x80 | PyBUF_STRIDES, PyBUF_INDIRECT = 0x100 | PyBUF_STRIDES, PyBUF_CONTIG = PyBUF_ND | PyBUF_WRITABLE, PyBUF_CONTIG_RO = PyBUF_ND,
    PyBUF_RECORDS_RO = PyBUF_STRIDES | PyBUF_FORMAT, PyBUF_FULL = PyBUF_INDIRECT | PyBUF_WRITABLE | PyBUF_FORMAT, PyBUF_FULL_RO = PyBUF_INDIRECT | PyBUF_FORMAT, PyBUF_READ = 0x100, PyBUF_WRITE = 0x200,
};

// Py_buffer
struct BufferInfo {
    Bytes span() const { return { data, static_cast<size_t>(length) }; }
    std::span<uint8_t> mutableSpan() const { return { data, static_cast<size_t>(length) }; }
    const char* chars() const { return reinterpret_cast<const char*>(data); }
    bool isContiguous(char order) const;
    uint8_t* pointer(const ssize* indices) const;
    bool copyTo(uint8_t* destination, char order) const;
    void copyFrom(Bytes, char order);
    uint8_t* data { nullptr };
    JSValue object;
    ssize length { 0 };
    ssize itemSize { 1 };
    int readOnly { 1 };
    int ndim { 1 };
    const char* format { nullptr };
    ssize* shape { nullptr };
    ssize* strides { nullptr };
    ssize* suboffsets { nullptr };
    void* internal { nullptr };
    JSCell* storage { nullptr }; // Owns the data, if the object can let go of it.
};

struct Buffer : BufferInfo {
    Buffer() = default;
    Buffer(const Buffer&) = delete;
    ~Buffer() { release(); }
    explicit operator bool() const { return !!object; }
    bool acquire(JSValue, int flags = PyBUF_SIMPLE);
    bool fill(JSValue object, const void* data, ssize length, bool readOnly, int flags);
    void release() { object ? releaseInOrder(giveBack()) : void(); }
    JSValue giveBack(); // All but the reference.
};

} // namespace JSC::Py
