#pragma once

#include "PyAPI.h"
#include <deque>
#include <sys/uio.h>

namespace JSC::Py {

template<typename T> ALWAYS_INLINE T* as(JSValue value) { return static_cast<T*>(value.asCell()); }
template<typename T> ALWAYS_INLINE T* asOrNull(JSValue value) { return value && !isNone(value) ? as<T>(value) : nullptr; }
ALWAYS_INLINE bool hasJSType(JSValue value, JSType type) { return value.isCell() && value.asCell()->type() == type; }
ALWAYS_INLINE bool hasJSType(JSValue value, JSType first, JSType last) { return value.isCell() && JSTypeRange { first, last }.contains(value.asCell()->type()); }

// Numbers
constexpr int64_t maxInt52 = (1LL << 51) - 1;
constexpr int64_t minInt52 = -(1LL << 51);
ALWAYS_INLINE double rawDouble(JSValue value) { return std::bit_cast<double>(JSValue::encode(value) - JSValue::DoubleEncodeOffset); }
ALWAYS_INLINE JSValue fromRawDouble(uint64_t bits) { return JSValue::decode(bits + JSValue::DoubleEncodeOffset); }
ALWAYS_INLINE bool isInt52(double number) { return number >= minInt52 && number <= maxInt52 && static_cast<double>(static_cast<int64_t>(number)) == number; }
ALWAYS_INLINE bool isSmallInt(JSValue value) { return value.isInt32() || (value.isNumber() && isInt52(rawDouble(value))); }
ALWAYS_INLINE int64_t smallIntValue(JSValue value) { return value.isInt32() ? value.asInt32() : static_cast<int64_t>(rawDouble(value)); }
ALWAYS_INLINE bool isUnboxedFloat(JSValue value) { return value.isDouble() && !isInt52(rawDouble(value)); }
ALWAYS_INLINE JSValue pyBool(bool value) { return jsBoolean(value); }
ALWAYS_INLINE JSValue pyBool(Truth value) { return value ? jsBoolean(*value) : JSValue(); }
template<std::integral T> ALWAYS_INLINE JSValue pyInt(T value)
{
    if (std::in_range<int32_t>(+value)) [[likely]]
        return jsNumber(static_cast<int32_t>(value));
    return pyIntSlow(value);
}
ALWAYS_INLINE JSValue pyInt(Size value) { return value ? pyInt(*value) : JSValue(); }
ALWAYS_INLINE JSValue pyFloat(double value)
{
    double magnitude = std::abs(value);
    uint64_t bits = std::bit_cast<uint64_t>(value);
    if (!(magnitude < maxInt52)) [[unlikely]]
        return pyFloatSlow(value);
    int64_t integer = static_cast<int64_t>(magnitude);
    return fromRawDouble(static_cast<double>(integer) == magnitude ? (bits & (1ULL << 63)) | (JSValue::IntegralFloatBase + integer) : bits);
}
ALWAYS_INLINE double floatValue(JSValue value) { return value.isCell() ? as<PyFloatBox>(value)->value : value.asDouble(); }
ALWAYS_INLINE JSValue noneIf(bool success) { return success ? None : JSValue(); }

__attribute__((preserve_all)) PyType* typeOfOther(JSCell*);
__attribute__((preserve_all)) PyType* typeOfOther(EncodedJSValue);
ALWAYS_INLINE PyType* typeOf(JSCell* cell)
{
    JSType type = cell->type();
    return JSTypeRange { PyStandInType, LastPythonType }.contains(type) ? PyType::of(cell->structure()) : type == StringType ? ty().str : typeOfOther(cell);
}
ALWAYS_INLINE PyType* typeOf(JSValue value)
{
    ASSERT(value);
    return value.isCell() ? typeOf(value.asCell()) : value.isInt32() ? ty().int_ : typeOfOther(JSValue::encode(value));
}
ALWAYS_INLINE PyType* typeIfKnown(JSValue value) { return rt().seesJavaScript && isForeign(value) ? knownTypeOf(value.asCell()) : typeOf(value); } // Changes nothing.
template<typename T> ALWAYS_INLINE bool isLaidOutAs(JSValue value) { return hasJSType(value, T::exactJSType) && value.asCell()->classInfo() == T::info(); }
template<typename T, typename Offset> PyType* typeOf(const Field<T, Offset>& field) { return typeOf(field.bits()); }
ALWAYS_INLINE bool isInstanceOf(JSValue value, PyType* type) { return typeOf(value)->isSubtypeOf(type); }
ALWAYS_INLINE bool isExactly(JSValue value, PyType* type) { return typeOf(value) == type; }
ALWAYS_INLINE bool cellHasFlag(JSValue value, unsigned long flag) { return value.isCell() && typeOf(value.asCell())->has(flag); }

inline bool isExactStr(JSValue value) { return value.isString(); }
inline bool isStr(JSValue value) { return value.isString() || (hasJSType(value, PyObjectType) && cellHasFlag(value, UnicodeSubclass)) || hasJSType(value, StringObjectType, DerivedStringObjectType) || (hasJSType(value, ProxyObjectType) && isProxyOfStr(asObject(value))); }
inline JSString* asStr(JSValue value)
{
    while (!value.asCell()->isString())
        value = as<PyBox>(value)->value.get(); // Or the target of a proxy.
    return as<JSString>(value);
}
inline JSValue identityOf(JSValue value) { return hasJSType(value, ProxyObjectType) && standsForPythonObject(asObject(value)) ? unproxied(asObject(value)) : value; }
inline bool isExactInt(JSValue value) { return isSmallInt(value) || value.isHeapBigInt(); }
inline bool isInt(JSValue value) { return value.isInt32() || typeOf(value)->has(LongSubclass); }
inline bool isExactFloat(JSValue value) { return value.isCell() ? hasJSType(value, PyObjectType) && isExactly(value, ty().float_) : isUnboxedFloat(value); }
inline bool isFloat(JSValue value) { return value.isCell() ? isLaidOutAs<PyFloatBox>(value) && isInstanceOf(value, ty().float_) : isUnboxedFloat(value); }
inline bool isComplex(JSValue value) { return isLaidOutAs<PyComplex>(value) && isInstanceOf(value, ty().complex); }
inline bool isExactTuple(JSValue value) { return hasJSType(value, PyTupleType); }
inline bool isTuple(JSValue value) { return hasJSType(value, PyTupleType, PyDerivedTupleType) || (hasJSType(value, PyObjectType) && cellHasFlag(value, TupleSubclass)); }
inline bool isExactList(JSValue value) { return hasJSType(value, ArrayType) && (isPrivate(value.asCell()) || isExactly(value, ty().list)); }
inline bool isList(JSValue value) { return (hasJSType(value, ArrayType, DerivedArrayType) || hasJSType(value, PyObjectType)) && cellHasFlag(value, ListSubclass); }
ALWAYS_INLINE void showWhatCWrote(std::span<const uintptr_t> to = { }) { rt().life.debts.copied ? showWhatCWroteSlow(to) : void(); }
inline bool isArrayLike(JSValue value) { return rt().arrayLike && isInstanceOf(value, rt().arrayLike); }
inline bool givesList(JSValue& value) { return isList(value) || (isArrayLike(value) && isList(value = elementsOf(value) ?: (deferError(), None))); } // To be read.
inline PyType* shown(PyType* type) { return type->shownAs ?: type; }
inline PyType* shownTypeOf(JSValue value) { return shown(typeOf(value)); }
inline PyType* typeForC(JSValue value) { return hasJSType(value, ProxyObjectType) ? isArrayLike(value) ? shownTypeOf(value) : typeOf(value) : typeOf(value)->tp_call ? typeOf(value) : shownTypeOf(value); }
inline bool mayBeForeignDict(JSValue value)
{
    JSType type = value.isCell() ? value.asCell()->type() : CellType;
    return type == ObjectType || type == FinalObjectType || type == ModuleNamespaceObjectType || type == ProxyObjectType || type == JSMapType || type == CompiledObjectType;
}
inline bool isNativeDict(JSValue value) { return hasJSType(value, PyDictType, PyFrozenDictType); }
inline bool isExactDict(JSValue value) { return hasJSType(value, PyDictType) || (mayBeForeignDict(value) && isExactly(value, ty().dict)); }
inline bool isDict(JSValue value) { return hasJSType(value, PyDictType, PyDerivedDictType) || (mayBeForeignDict(value) && cellHasFlag(value, DictSubclass)); }
inline bool isFrozenDict(JSValue value) { return hasJSType(value, PyFrozenDictType); }
inline bool isAnyDict(JSValue value) { return isNativeDict(value) || (mayBeForeignDict(value) && cellHasFlag(value, DictSubclass)); }
inline bool isExactAnyDict(JSValue value) { return isExactDict(value) || (isFrozenDict(value) && isExactly(value, ty().frozendict)); }
inline bool isAnySet(JSValue value) { return hasJSType(value, PySetType) || ((hasJSType(value, JSSetType) || hasJSType(value, ProxyObjectType)) && isInstanceOf(value, ty().set)); }
inline bool isSet(JSValue value) { return isAnySet(value) && isInstanceOf(value, ty().set); }
inline bool isFrozenSet(JSValue value) { return isAnySet(value) && isInstanceOf(value, ty().frozenset); }
inline bool isExactSet(JSValue value) { return isAnySet(value) && isExactly(value, ty().set); }
inline bool isExactFrozenSet(JSValue value) { return isAnySet(value) && isExactly(value, ty().frozenset); }
inline bool isExactAnySet(JSValue value) { return isExactSet(value) || isExactFrozenSet(value); }
inline bool isBytes(JSValue value) { return hasJSType(value, Uint8ArrayType) && cellHasFlag(value, BytesSubclass); }
inline bool isExactBytes(JSValue value) { return hasJSType(value, Uint8ArrayType) && isExactly(value, ty().bytes); }
inline bool isByteArray(JSValue value) { return hasJSType(value, Uint8ArrayType) && isInstanceOf(value, ty().bytearray); }
inline bool isSlice(JSValue value) { return isLaidOutAs<PySlice>(value); }
inline bool isTypeCell(JSValue value) { return isLaidOutAs<PyType>(value); }
inline bool mayBeForeignClass(JSValue value) { return hasJSType(value, JSFunctionType, InternalFunctionType) || hasJSType(value, SlimClosureWithPropertiesType); }
inline bool isType(JSValue value) { return isTypeCell(value) || ((mayBeForeignClass(value) || hasJSType(value, ProxyObjectType)) && typeBehind(value.asCell())); }
inline bool standsForType(JSValue value) { return !isTypeCell(value) && isType(value) && typeBehind(value.asCell())->face != value.asCell(); } // A proxy, or a function that has its prototype.
inline bool isProperType(JSValue value) { return isType(value) && !standsForType(value); }
inline PyType* asType(JSValue value) { ASSERT(isType(value)); return value.asCell()->type() == PyCallableType ? as<PyType>(value) : typeBehind(value.asCell()); }
inline JSValue properType(JSValue value) { return standsForType(value) ? asType(value) : value; }
inline JSValue faceOf(JSValue value) { return isTypeCell(value) ? as<PyType>(value) : value; }
inline bool isFunction(JSValue value) { return hasJSType(value, PyCallableType) && PyType::of(value.asCell()->structure()) == ty().function; }
inline bool isMethod(JSValue value) { return isLaidOutAs<PyMethod>(value); }
inline bool isBuiltin(JSValue value) { return isLaidOutAs<PyBuiltin>(value); }
inline bool isModule(JSValue value) { return isLaidOutAs<PyModule>(value) && isInstanceOf(value, ty().module); }
inline bool isCode(JSValue value) { return hasJSType(value, PyObjectType) && isExactly(value, ty().code); }
inline const char* nameOfTypeOrNone(JSValue value) { return isNone(value) ? "None" : typeOf(value)->name(); }
inline bool isLazyImport(JSValue value) { return value && hasJSType(value, PyLazyImportType); }
inline bool isException(JSValue value) { return value.isObject() && cellHasFlag(value, BaseExceptionSubclass); }
inline bool isExceptionClass(JSValue value) { return isType(value) && asType(value)->has(BaseExceptionSubclass); }
inline bool hasIndex(JSValue value) { return value.isInt32() || typeOf(value)->nb_index; }
inline bool isDataDescriptor(JSValue value) { return !!typeOf(value)->tp_descr_set; }
inline PyTuple* asTuple(JSValue value) { ASSERT(isTuple(value)); return as<PyTuple>(value); }
inline PyList* asList(JSValue value) { ASSERT(hasJSType(value, ArrayType, DerivedArrayType) || isList(value)); return as<PyList>(value); }
inline PyDict* asDict(JSValue value) { ASSERT(isNativeDict(value) || mayBeForeignDict(value)); return as<PyDict>(value); }
inline PyBytes* asBytesObject(JSValue value) { ASSERT(isBytes(value)); return as<PyBytes>(value); }
inline PyTuple* properTypes(PyTuple* types) { return std::ranges::any_of(*types, standsForType) ? newTuple(WTF::map(types->span(), properType).span()) : types; }
inline JSValue canonical(JSValue value) { return isExactInt(value) ? exactInt(value) : value.isNull() ? None : value; }

// The type that a native function means by a parameter of a C++ class.
template<typename T> PyType* typeFor() { return T::pythonType(); }
#define DEFINE(Class, name) template<> inline PyType* typeFor<Class>() { return ty().name; }
DEFINE(PyTuple, tuple) DEFINE(PyList, list) DEFINE(PyDict, dict) DEFINE(PyType, type) DEFINE(PyBytes, bytes) DEFINE(PyByteArray, bytearray) DEFINE(PyCode, code) DEFINE(PyFunction, function)
DEFINE(PyFrame, frame) DEFINE(PyModule, module) DEFINE(PySet, set) DEFINE(PyTraceback, traceback) DEFINE(PySlice, slice) DEFINE(PyCell, cell) DEFINE(PyMethod, method)
#undef DEFINE

// Allocation
template<typename T, typename... Arguments> ALWAYS_INLINE T* makeCell(Structure* structure, size_t size, Arguments&&... arguments)
{
    VM& vm = Py::vm();
    void* memory = subspaceFor<T>(vm)->allocate(vm, roundUpToMultipleOf<T::atomSize>(size), nullptr, AllocationFailureMode::Assert);
    T* cell = new (NotNull, memory) T(vm, structure, std::forward<Arguments>(arguments)...);
    vm.mutatorFence();
    return noteNew(cell);
}
ALWAYS_INLINE bool needsFinalizing(JSCell* cell)
{
    if (JSType type = cell->type(); (lifeOf(cell) & 3) != 3) {
        if (type == PyTupleType || type == ArrayType || type == PyDictType)
            return false;
        auto* info = static_cast<const PyClassInfo*>(cell->structure()->classInfoForCells());
        if (type == PyGeneratorType && isCounting(cell))
            return info->needsFinalizing(cell);
        if (PyType* owner = PyType::of(cell->structure()); (hasJSType(cell, PyCallableType, LastPythonType) || (isTypedArrayType(type) && isCounting(cell))) && owner && !owner->tp_finalize && !owner->native && (type == PyInstanceType || !info->willDie))
            return false;
    }
    return needsFinalizingSlow(cell);
}
template<typename T> ALWAYS_INLINE T* didAllocate(PyType* type, T* object)
{
    if ((willDieOf<T> || type->tp_finalize || type->native) && (std::same_as<T, PyType> || needsFinalizing(object))) [[unlikely]]
        watchNew(object), type->native ? countInstances(type, 1) : void();
    return object;
}
template<typename T, typename... Arguments> ALWAYS_INLINE T* makeWith(PyType* type, Structure* structure, Arguments&&... arguments)
{
    ASSERT(type->layout.classInfo == T::info());
    VM& vm = Py::vm();
    void* memory = type->native ? allocateNative(type, !std::is_trivially_destructible_v<T>) : subspaceFor<T>(vm)->allocate(vm, roundUpToMultipleOf<T::atomSize>(sizeof(T)), nullptr, AllocationFailureMode::Assert);
    T* cell = new (NotNull, memory) T(vm, structure, std::forward<Arguments>(arguments)...);
    vm.mutatorFence();
    if (requires { typename T::Atom; } && type->spec)
        return neverCount(cell), cell;
    return didAllocate(type, noteNew(cell));
}
template<typename T, typename... Arguments> ALWAYS_INLINE T* make(PyType* type, Arguments&&... arguments) { return makeWith<T>(type, type->instanceStructure(), std::forward<Arguments>(arguments)...); }
template<typename T> T* allocateAs(PyType* type) { return static_cast<T*>(type->allocate()); } // The type may lay out more fields.
template<typename T> Structure* plainCellStructure() { return as<Structure>(LAZY(Structure::create(vm(), nullptr, jsNull(), TypeInfo(CellType, ProhibitsPropertyCaching), T::info()))); }
template<typename T, typename View> Structure* structureLike(PyType* type)
{
    static constinit const PyClassInfo info = { { T::cellName, &View::s_info, nullptr, nullptr, CREATE_METHOD_TABLE(T) }, visitReferences<T>, willDieOf<T>, clearBeforeWeakRefsOf<T>, needsFinalizingOf<T>, false };
    return as<Structure>(LAZY(type->newStructure(TypeInfo(typeForTypedArrayType(View::TypedArrayStorageType), JSView::structureFlags), &info)));
}
template<typename T> Structure* structureOfView(PyType* type, const char* format, ssize itemSize)
{
    switch (type->spec && *format && !format[1] ? (strchr("BHILQNP", *format) ? 'u' : strchr("bhilqn", *format) ? 'i' : strchr("efd", *format) ? 'f' : 0) + itemSize * 256 : 0) {
#define CASE(kind, View) case kind + View::elementSize * 256: return structureLike<T, View>(type);
    CASE('u', JSUint8Array) CASE('u', JSUint16Array) CASE('u', JSUint32Array) CASE('u', JSBigUint64Array) CASE('i', JSInt8Array) CASE('i', JSInt16Array) CASE('i', JSInt32Array) CASE('i', JSBigInt64Array)
    CASE('f', JSFloat16Array) CASE('f', JSFloat32Array) CASE('f', JSFloat64Array)
#undef CASE
    default: return type->instanceStructure();
    }
}
inline JSValue boxUnless(bool isExact, PyType* type, JSValue value)
{
    if (isExact)
        return value;
    auto* box = make<PyBox>(type);
    box->value = value;
    return box;
}
template<typename T> JSString* newUninitializedStr(size_t atLeastTwo, std::span<T>& characters)
{
    RefPtr impl = atLeastTwo < (hasLimitOnMemory ? 64 * KB : hugeSize) || hasRoomFor(vm(), atLeastTwo * sizeof(T)) ? StringImpl::tryCreateUninitialized(atLeastTwo, characters) : nullptr;
    return impl ? jsNontrivialString(vm(), String(impl.releaseNonNull())) : memoryError();
}
inline void* allocateAuxiliary(size_t size)
{
    void* result = size < (1ULL << 46) ? vm().auxiliarySpace().allocate(vm(), size, nullptr, AllocationFailureMode::ReturnNull) : nullptr;
    return result ? result : memoryError();
}
inline PyCallable::PyCallable(VM& vm, Structure* structure) : PyCallable(vm, structure, rt().callSlotExecutable) { }
inline PyBuiltin::PyBuiltin(VM& vm, Structure* structure) : Base(vm, structure, rt().builtinExecutable) { }
inline PyDict* newDict() { return makeCell<PyDict>(rt().dictStructure, sizeof(PyDict)); }
inline PyTuple* newTuple(ssize size) { return size ? PyTuple::create(ty().tuple, size) : emptyTuple(); }
template<typename... Items> PyTuple* tupleOf(const Items&... items) { return newTuple(Values { std::initializer_list<JSValue> { JSValue(items)... } }); }
template<typename... Items> PyList* listOf(const Items&... items) { return newList(Values { std::initializer_list<JSValue> { JSValue(items)... } }); }
inline Values spanOf(const MarkedArgumentBuffer& buffer) { return { reinterpret_cast<const JSValue*>(const_cast<MarkedArgumentBuffer&>(buffer).data()), buffer.size() }; }
inline void copyValues(JSValue* destination, Values source) { gcSafeMemcpy(destination, source.data(), source.size_bytes()); }

ALWAYS_INLINE void didReplace(PyList* list, JSValue old, JSValue item) { ownsItems(list) ? didReplace(asObject(list), old, item) : isDead(list) ? void() : void(lent(item)); }
ALWAYS_INLINE void didAdd(PyList* list, Values items) { ownsItems(list) ? didAdd(asObject(list), items) : isDead(list) ? void() : forEachCounting(items, lent<JSCell*>); }
ALWAYS_INLINE void willRemove(PyList* list, Values items) { ownsItems(list) ? willRemove(asObject(list), items) : void(); }
inline void PyTuple::set(ssize i, JSValue value)
{
    didReplace(this, std::exchange(data()[i], value), value);
    Py::vm().writeBarrier(this, value);
    if (isLent(this)) [[unlikely]]
        lent(value), expose();
}
inline bool PyList::set(ssize i, JSValue value)
{
    if (!isDense()) [[unlikely]]
        return setSlow(i, value);
    ASSERT(i >= 0 && i < size());
    didReplace(this, std::exchange(data()[i], value), value);
    return Py::vm().writeBarrier(this, value), true;
}
inline bool PyList::append(JSValue value)
{
    ssize oldSize = size();
    if (isPlain() && oldSize < butterfly()->vectorLength()) [[likely]]
        butterfly()->setPublicLength(oldSize + 1);
    else
        TRY(!isDense() || resize(oldSize + 1));
    return set(oldSize, value);
}
inline PropertyName PyMemberDescriptor::key() { return propertyKey->isString() ? static_cast<UniquedStringImpl*>(atomOf(name)) : &as<Symbol>(propertyKey)->uid(); }
inline ssize Args::keywordCount() const { return keywords ? keywords->size() : 0; }
inline JSString* Args::keywordName(ssize i) const { return isStr(keywords->at(i)) ? asStr(keywords->at(i)) : STR("*"); }
inline bool Args::checkKeywords() const { return !keywords || !rt().keywordsMayBeAnything || std::ranges::all_of(*keywords, isStr) || typeError("keywords must be strings"); }
inline Args argsOf(CallFrame* callFrame)
{
    const JSValue* values = callFrame->addressOfArgumentsStart() + 1;
    ssize count = callFrame->argumentCount() - 1;
    if (!count || values[count - 1]) [[likely]]
        return { values, count, nullptr };
    PyTuple* names = as<PyTuple>(values[count - 2]);
    return { values, count - 2 - names->size(), names };
}
template<std::integral T> bool PyModule::add(const char* name, T value) { return add(name, pyInt(value)); }

inline JSValue PyType::lookup(JSValue name)
{
    if (name.asCell()->isString() && !as<JSString>(name)->isRope()) [[likely]] {
        StringImpl* impl = as<JSString>(name)->getValueImpl();
        auto& entry = rt().methodCache[(version ^ (std::bit_cast<uintptr_t>(impl) >> 4)) % Runtime::methodCacheSize];
        if (entry.version == version && entry.name == impl)
            return entry.value;
    }
    return lookupSlow(name);
}

// For the next result of an iterator.
inline PyTuple* newTupleToLend(ssize size)
{
    PyTuple* result = TRY(newTuple(size));
    return std::fill_n(result->data(), size, None), result;
}
inline PyTuple* recycle(auto& lent, ssize size)
{
    if (lent && isUnique(lent))
        return lent->cachedHash() = 0, noteNew(retained(lent.get()));
    return lent ? newTuple(size) : (lent = newTupleToLend(size)).get();
}
inline PyTuple* recyclePair(auto& lent, JSValue first, JSValue second)
{
    PyTuple* result = TRY(recycle(lent, 2));
    return result->set(0, first), result->set(1, second), result;
}
inline PyTuple* recycleFor(auto& lent, ssize size, const auto& next)
{
    PyTuple* result = TRY(recycle(lent, size));
    for (ssize i = 0; i < size; ++i, settle())
        result->set(i, TRY(next(i)));
    return result;
}

// The `is` operator.
ALWAYS_INLINE bool isSame(JSValue a, JSValue b)
{
    if (a == b)
        return true;
    if ((a.isCell() && b.isCell()) || !a || !b)
        return false;
    return isSameSlow(a, b);
}
ALWAYS_INLINE Truth isTrue(JSValue value) { return value.isBoolean() ? Truth(value.isTrue()) : isTrueSlow(value); }
inline Truth satisfies(JSValue predicate, JSValue item) { return isNone(predicate) ? isTrue(item) : TIDY(isTrue(call(predicate, item))); }
ALWAYS_INLINE Truth compare(JSValue a, JSValue b, CompareOp op) // PyObject_RichCompareBool
{
    if (a.isInt32() && b.isInt32())
        return compareWith(op, a.asInt32(), b.asInt32());
    return compareSlow(a, b, op);
}
ALWAYS_INLINE Truth equals(JSValue a, JSValue b) { return a == b ? Truth(true) : compare(a, b, EQ); }
constexpr uint64_t hashMultiplier = 0x9e3779b97f4a7c15ULL;
ALWAYS_INLINE ssize mixHash(uint64_t hash)
{
    hash = (hash ^ rt().hashSeed) * hashMultiplier;
    hash ^= hash >> 32;
    return hash == ~0ULL ? -2 : hash;
}
ALWAYS_INLINE ssize hashStr(JSString* string) { return !rt().hashSeed ? reproducibleHash(string) : string->length() ? mixHash(implOf(string)->hash()) : 0; }
inline bool isSameObject(JSValue a, JSValue b) { return isSame(identityOf(a), identityOf(b)); }
ALWAYS_INLINE ssize hashPointer(const void* pointer) { return std::rotr(std::bit_cast<uintptr_t>(pointer), 4); }
ALWAYS_INLINE Size hash(JSValue value)
{
    if (value.isInt32())
        return value.asInt32() == -1 ? -2 : value.asInt32();
    return value.isString() ? hashStr(as<JSString>(value)) : hashSlow(value);
}
// PyNumber_AsSsize_t: clamps if there is no type to raise.
ALWAYS_INLINE Size toSize(JSValue value, PyType* overflowErrorOrNull) { return value.isInt32() ? Size(value.asInt32()) : toSizeSlow(value, overflowErrorOrNull); }
ALWAYS_INLINE bool isValidIndex(ssize index, ssize size) { return static_cast<size_t>(index) < static_cast<size_t>(size); }
ALWAYS_INLINE void adjustIndices(ssize& start, ssize& end, ssize size)
{
    end = end > size ? size : end < 0 ? std::max<ssize>(end + size, 0) : end;
    if (start < 0)
        start = std::max<ssize>(start + size, 0);
}

// The xxHash of tuples and slices.
struct HashAccumulator {
    static constexpr uint64_t prime5 = 2870177450012600261ULL;
    void add(uint64_t lane) { value = std::rotl<uint64_t>(value + lane * 14029467366897019727ULL, 31) * 11400714785074694791ULL; }
    ssize finish() const { return value == ~0ULL ? 1546275796 : value; }
    uint64_t value { prime5 };
};

struct UnorderedHashAccumulator {
    void add(uint64_t hash) { value ^= ((hash ^ 89869747) ^ (hash << 16)) * 3644798167; }
    ssize finish(ssize count)
    {
        value ^= (count + 1ULL) * 1927868237;
        value ^= (value >> 11) ^ (value >> 25);
        value = value * 69069 + 907133923;
        return value == ~0ULL ? 590923713 : value;
    }
    uint64_t value { 0 };
};

template<typename T> void repeatInPlace(T* items, ssize unit, ssize total)
{
    if (unit == 1)
        return std::fill(items + 1, items + total, items[0]);
    for (ssize copied = unit; copied < total; copied *= 2) {
        if constexpr (std::same_as<T, JSValue>)
            copyValues(items + copied, { items, static_cast<size_t>(std::min(copied, total - copied)) });
        else
            memcpy(items + copied, items, std::min(copied, total - copied) * sizeof(T));
    }
}

template<typename T> void removeExtendedSlice(std::span<T> items, PySlice::Range range, ssize length)
{
    ssize first = range.step < 0 ? range.start + range.step * (length - 1) : range.start;
    for (ssize from = first, removed = 0; length && from < std::ssize(items); ++from) {
        if (removed < length && from == first + removed * std::abs(range.step))
            ++removed;
        else
            items[from - removed] = items[from];
    }
}

inline JSValue spent(JSValue sequence) { return isExactList(sequence) ? rt().spentList : isExactTuple(sequence) ? emptyTuple() : sequence; }
inline JSValue rawNext(JSValue iterator) // At the end StopIteration may be pending.
{
    JSValue item = typeOf(iterator.asCell())->tp_iternext(iterator);
    return settle(), item;
}
inline Maybe next(JSValue iterator)
{
    JSValue item = rawNext(iterator);
    return item || !hasError() || swallow(ty().StopIteration) ? Maybe(item) : std::nullopt;
}

inline bool iteratesByIndex(JSValue value) { return isExactTuple(value) || isExactList(value) || (isList(value) ? typeOf(value)->tp_iter == ty().list->tp_iter : isTuple(value) && typeOf(value)->tp_iter == ty().tuple->tp_iter); }
// Goes through lists and tuples without making an iterator. What has been noted during a step has to be noted again to outlive the next.
class Iteration {
public:
    static std::optional<Iteration> of(JSValue iterable, bool isIterator = false)
    {
        if (isIterator)
            return Iteration { iterable, -1 };
        if (iteratesByIndex(iterable))
            return Iteration { iterable, 0 };
        JSValue iterator = TRY(iter(iterable));
        return Iteration { iterator, iterator == iterable ? -1 : ownsIterator };
    }
    static std::optional<Iteration> untilReturn(JSValue iterable) { return iteratesByIndex(iterable) ? of(iterable) : of(TRY(iter(iterable)), true); } // The iterator outlasts its last item.
    JSValue object() const { return m_object; }
    JSValue adopt(JSValue value) { return m_mark = { }, noteOwned(value); }
    Maybe next(auto... kept)
    {
        (retain(kept), ...);
        m_mark.resetFromStart();
        m_mark = { };
        (noteOwned(kept), ...);
        if (settle(); m_index < 0) {
            Maybe item = Py::next(m_object);
            return m_index == ownsIterator && !item.value_or(JSValue()) ? forget(m_object), item : item;
        }
        if (isTuple(m_object))
            return m_index < as<PyTuple>(m_object)->size() ? as<PyTuple>(m_object)->at(m_index++) : JSValue();
        return m_index < as<PyList>(m_object)->size() ? noted(as<PyList>(m_object)->at(m_index++)) : JSValue();
    }

private:
    Iteration(JSValue object, ssize index) : m_object(object), m_index(index) { }
    JSValue m_object;
    ssize m_index;
    PoolMark m_mark { UINT_MAX };
    static constexpr ssize ownsIterator = -2;
};
inline JSValue originalIfSame(JSValue text, JSValue original) { return original && text == asStr(original) && asStr(original)->length() ? noted(original) : text; } // Which can be of a subclass.
// With a function that has been got for this.
inline JSValue afterUsing(JSValue used, JSValue result) { return forgetOnce(used), result; }
JSValue callOnce(JSValue function, auto... arguments) { return afterUsing(function, call(function, arguments...)); }
inline JSValue applyOnce(JSValue function, const Args& args) { return afterUsing(function, apply(function, args)); }
inline JSValue applyOnce(JSValue function, Values positional, PyDict* keywords) { return afterUsing(function, apply(function, positional, keywords)); }
inline void letGoInOrder(Values values)
{
    for (JSValue value : values)
        forget(value), settle();
}
#define FOR_EACH(item, ...) for (Iteration item##Iteration = TRY(TIDY(Iteration::of(__VA_ARGS__))); JSValue item = TRY_KEEPING(item##Iteration.next()); ensureStillAliveHere(item))
#define FOR_EACH_ENTRY(Type, entry, container) for (auto [entry, position, mark] = std::tuple { Type { }, ssize { }, pool.size }; (container)->next(position, entry) && entry.hold(); drainPool(mark))

// Of a slow function of the C library that overwrites it the next time.
inline RecursiveLock staticResultLock;
template<typename Function> struct StaticResult {
    StaticResult(const Function& function) : value(allowingThreads([&] WTF_IGNORES_THREAD_SAFETY_ANALYSIS { return staticResultLock.lock(), function(); })) { }
    ~StaticResult() WTF_IGNORES_THREAD_SAFETY_ANALYSIS { staticResultLock.unlock(); }
    operator auto() { return value; }
    auto operator->() { return value; }
    std::invoke_result_t<Function> value;
};

struct BufferList {
    bool append(JSValue object, int flags)
    {
        Buffer& buffer = buffers.emplace_back();
        TRY(buffer.acquire(object, flags));
        roots.append(buffer.object);
        roots.append(buffer.storage);
        vectors.append({ buffer.data, static_cast<size_t>(buffer.length) });
        return true;
    }
    MarkedArgumentBuffer roots;
    std::deque<Buffer> buffers;
    Vector<iovec> vectors;
};

// PySequence_Fast. A list can change whenever code runs.
class FastSequence {
public:
    static std::optional<FastSequence> of(JSValue, const char* messageIfNotIterable);
    explicit FastSequence(JSValue listOrTuple) : m_object(listOrTuple) { }
    ssize size() const { return isTuple(m_object) ? as<PyTuple>(m_object)->size() : as<PyList>(m_object)->size(); }
    JSValue operator[](ssize i) const { return isTuple(m_object) ? as<PyTuple>(m_object)->at(i) : noted(as<PyList>(m_object)->at(i)); }
    Items span() const { return isTuple(m_object) ? Items(as<PyTuple>(m_object)->span()) : as<PyList>(m_object)->span(); }
    JSValue object() const { return m_object; }

private:
    JSValue m_object;
};

} // namespace JSC::Py
