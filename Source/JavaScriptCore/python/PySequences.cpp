#include "config.h"
#include "PyCode.h"
#include "PyInterop.h"

#include "HeapIterationScope.h"
#include "MarkedSpaceInlines.h"
#include "PySort.h"

namespace JSC::Py {

// What tuples and lists do alike

template<typename T> static JSValue sequenceRepr(T* self, char open, const char* close)
{
    ReprGuard guard(self);
    if (guard.isRecursive && self->size())
        return open == '(' ? STR("(...)") : STR("[...]");
    StrBuilder builder;
    builder.append(open);
    for (ssize i = 0; i < self->size(); ++i) {
        if (i)
            builder.append(", ");
        TRY(builder.appendRepr(isPrivate(self) ? self->data()[i] : self->at(i)));
    }
    builder.append(close);
    return builder.finish();
}

template<typename T> static Size find(T* self, JSValue value, ssize start = 0, ssize stop = ssizeMax)
{
    ssize size = self->size();
    if (stop < 0)
        stop += size;
    ssize i = start < 0 ? std::max<ssize>(start + size, 0) : start;
    for (JSValue* items = self->data(); items && value.isInt32() && i < stop && i < size && items[i].isInt32() && items[i] != value;)
        ++i;
    for (; i < stop && i < self->size(); ++i) {
        if (TRY(equals(self->at(i), value)))
            return i;
    }
    return -1;
}

template<typename T> static JSValue count(T* self, JSValue value)
{
    ssize result = 0;
    for (ssize i = 0; i < self->size(); ++i)
        result += TRY(equals(self->at(i), value));
    return pyInt(result);
}

template<typename T> static JSValue compareSequences(T* v, T* w, CompareOp op)
{
    ssize i = 0;
    while (i < v->size() && i < w->size() && TRY(equals(v->at(i), w->at(i))))
        ++i;
    if (i >= v->size() || i >= w->size())
        return pyBool(compareWith(op, v->size(), w->size()));
    return op == EQ || op == NE ? pyBool(op == NE) : (noted(w->at(i)), richCompare(noted(v->at(i)), w->at(i), op));
}

template<typename T> static T* makeSized(ssize size)
{
    if constexpr (std::same_as<T, PyTuple>)
        return newTuple(size);
    else
        return newList(size);
}

static Values rawItems(ValueArray* self) { return { self->data(), static_cast<size_t>(self->size) }; }
template<typename T> static Values rawItems(T* self) { return { self->data(), static_cast<size_t>(self->size()) }; }

static Items itemsToCopy(PyTuple* self) { return self->span(); }
static Items itemsToCopy(PyList* self) { return ownsItems(self) ? rawItems(self) : self->span(); }

template<typename T> static JSValue concatenate(T* a, T* b)
{
    T* result = TRY(makeSized<T>(a->size() + b->size()));
    copyValues(result->data(), itemsToCopy(a));
    copyValues(result->data() + a->size(), itemsToCopy(b));
    return retainAll(rawItems(result)), result;
}

template<typename T> static JSValue repeat(T* self, ssize n)
{
    ssize size = self->size();
    if (!size || n <= 0)
        return makeSized<T>(0);
    if (size > ssizeMax / n)
        return memoryError();
    T* result = TRY(makeSized<T>(size * n));
    copyValues(result->data(), itemsToCopy(self));
    repeatInPlace(result->data(), size, size * n);
    return retainAll(rawItems(result)), result;
}

template<typename T> static JSValue subscript(T* self, JSValue key, const char* name)
{
    if (hasIndex(key)) {
        PROFILE_IF_DERIVED(self, __getitem__);
        ssize i = TRY(toSize(key, ty().IndexError));
        if (i < 0)
            i += self->size();
        return isValidIndex(i, self->size()) ? self->at(i) : indexError("%s index out of range", name);
    }
    if (!isSlice(key))
        return TRY(lastResort(self, key)) ?: typeError("%s indices must be integers or slices, not %.200s", name, key);
    auto range = TRY(as<PySlice>(key)->unpack());
    ssize length = range.adjust(self->size());
    if (range.step == 1)
        return self->slice(range.start, range.stop);
    T* result = TRY(makeSized<T>(length));
    Items source = itemsToCopy(self);
    JSValue* destination = result->data();
    for (ssize i = 0; i < length; ++i)
        destination[i] = retained(source[range.start + i * range.step]);
    return result;
}

PyIndexIterator* PyIndexIterator::create(PyType* type, JSValue sequence, ssize index)
{
    auto* iterator = make<PyIndexIterator>(type);
    type->spec ? initialize(iterator->sequence, sequence) : void(iterator->sequence = sequence);
    iterator->index = index;
    return iterator;
}

JSValue PyIndexIterator::reduce(JSString* constructor, JSValue empty)
{
    JSValue function = TRY(builtin(constructor));
    return sequence ? tupleOf(function, tupleOf(sequence), pyInt(+index)) : tupleOf(function, tupleOf(empty));
}

JSValue PyIndexIterator::setState(JSValue state, ssize min, const ScopedLambda<ssize()>& max)
{
    ssize value = TRY(intToSize(state));
    if (sequence)
        index = std::clamp(value, min, max());
    return None;
}

// tuple

PyTuple* PyTuple::create(PyType* type, ssize size, ssize hiddenItems)
{
    VM& vm = Py::vm();
    Structure* structure = type == ty().tuple ? rt().tupleStructure : type->instanceStructure();
    ++hiddenItems; // The hash.
    size_t bytes = roundUpToMultipleOf<16>(sizeof(PyTuple) + (size + hiddenItems) * sizeof(JSValue));
    void* memory = size < maxSize ? vm.cellSpace().allocate(vm, bytes, nullptr, AllocationFailureMode::ReturnNull) : nullptr;
    if (!memory)
        return memoryError();
    auto* tuple = noteNew(new (NotNull, memory) PyTuple(vm, structure));
    tuple->length = jsNumber(static_cast<int32_t>(size));
    std::fill_n(tuple->data(), size + hiddenItems, JSValue());
    vm.mutatorFence();
    return type == ty().tuple ? tuple : didAllocate(type, tuple);
}

void PyTuple::expose()
{
    TRY_VOID(isTupleType(type()));
    if (!butterfly())
        setButterfly(Py::vm(), reinterpret_cast<Butterfly*>(data()));
    butterfly()->setPublicLength(std::min<ssize>(size(), butterfly()->publicLength()));
    butterfly()->setVectorLength(butterfly()->publicLength());
    if (auto* copy = butterfly()->indexingPayload<JSValue>(); copy != data())
        std::copy_n(data(), butterfly()->publicLength(), copy);
}
void exposeTuple(JSCell* tuple) { asTuple(tuple)->expose(); }

PyTuple* newTuple(Values items)
{
    PyTuple* tuple = TRY(newTuple(items.size()));
    std::ranges::copy(items, tuple->data());
    return retainAll(items), tuple;
}

PyTuple* PyTuple::slice(ssize start, ssize stop)
{
    start = std::clamp<ssize>(start, 0, size());
    stop = std::clamp(stop, start, size());
    return stop - start == size() && isExactTuple(this) ? this : newTuple(span().subspan(start, stop - start));
}

PY_TYPE(tuple_iterator, "tuple_iterator", PyIndexIterator, object)
PY_TYPE(tuple, "tuple", PyTuple, object)
NEW(tuple)(PyType* type, JSValue iterable)
{
    PyTuple* items = TRY(toTuple(iterable));
    if (type == ty().tuple)
        return items;
    PyTuple* result = TRY(PyTuple::create(type, items->size()));
    std::ranges::transform(*items, result->data(), retained<JSValue>);
    return result;
}
SLOT(tuple, tp_repr)(PyTuple* self) { return sequenceRepr(self, '(', self->size() == 1 ? ",)" : ")"); }
SLOT(tuple, tp_hash)(PyTuple* self)
{
    ssize& cached = (&self->cachedHash())[isExactTuple(self) || typeOf(self)->layout.classInfo == PyTuple::info() ? 0 : PyStructSequence::fieldCount(typeOf(self)) - self->size()];
    if (cached)
        return cached;
    TRY(checkStack(" while hashing a tuple"));
    HashAccumulator accumulator;
    for (JSValue item : *self)
        accumulator.add(TRY_KEEPING(hash(item)));
    accumulator.value += self->size() ^ (HashAccumulator::prime5 ^ 3527539);
    return cached = accumulator.finish();
}
SLOT(tuple, tp_richcompare)(PyTuple* self, JSValue other, CompareOp op) { return isTuple(other) ? compareSequences(self, asTuple(other), op) : NotImplemented; }
SLOT(tuple, tp_iter)(PyTuple* self) { return PROFILE_IF_DERIVED(self, __iter__), PyIndexIterator::create(TYPE(tuple_iterator), self); }
SLOT(tuple, sq_length)(PyTuple* self) { return PROFILE_IF_DERIVED(self, __len__), self->size(); }
USE_SLOT(tuple, mp_length, tuple_sq_length)
SLOT(tuple, sq_contains)(PyTuple* self, JSValue value) { return TRY(find(self, value)) >= 0; }
SLOT(tuple, sq_item)(PyTuple* self, ssize i) { return isValidIndex(i, self->size()) ? self->at(i) : indexError("tuple index out of range"); }
SLOT(tuple, sq_concat)(PyTuple* self, JSValue other)
{
    if (!isTuple(other))
        return typeError("can only concatenate tuple (not \"%.200s\") to tuple", other);
    if (!self->size() && isExactTuple(other))
        return other;
    return !asTuple(other)->size() && isExactTuple(self) ? self : concatenate(self, asTuple(other));
}
SLOT(tuple, sq_repeat)(PyTuple* self, ssize n) { return n == 1 && isExactTuple(self) ? self : repeat(self, n); }
SLOT(tuple, mp_subscript)(PyTuple* self, JSValue key) { return subscript(self, key, "tuple"); }
DEF(tuple, __getnewargs__)(PyTuple* self) { return tupleOf(TRY(self->slice(0, self->size()))); }
DEF(tuple, count)(PyTuple* self, JSValue value) { return count(self, value); }
DEF(tuple, index)(PyTuple* self, JSValue value, SliceIndexNotNone start, SliceIndexNotNone stop)
{
    ssize i = TRY(find(self, value, start, stop));
    return i >= 0 ? pyInt(i) : valueError("tuple.index(x): x not in tuple");
}

SLOT(tuple_iterator, tp_iternext)(PyIndexIterator* self)
{
    PyTuple* tuple = asTuple(TRY(self->sequence.get()));
    return self->index < tuple->size() ? tuple->at(self->index++) : self->finish();
}
DEF(tuple_iterator, __length_hint__)(PyIndexIterator* self) { return pyInt(self->sequence ? asTuple(self->sequence)->size() - self->index : 0); }
DEF(tuple_iterator, __reduce__)(PyIndexIterator* self) { return self->reduce(ID(iter), emptyTuple()); }
DEF(tuple_iterator, __setstate__)(PyIndexIterator* self, JSValue state) { return self->setState(state, 0, [&] { return asTuple(self->sequence)->size(); }); }

// list

static ssize maxListSize() { return rt().seesJavaScript ? MAX_STORAGE_VECTOR_LENGTH : PyTuple::maxSize; }
static PyList* adopt(JSArray* array) { return lifeOf(array) = Life::newborn, noteNew(static_cast<PyList*>(array)); }
PyList* newList(ssize size)
{
    if (PyList* list = size > MAX_STORAGE_VECTOR_LENGTH ? newList(0) : nullptr) [[unlikely]]
        return list->resize(size) ? list : nullptr;
    JSArray* array = JSArray::tryCreate(vm(), global()->originalArrayStructureForIndexingType(ArrayWithContiguous), size);
    return array ? adopt(array) : memoryError();
}

PyList* newList(Values items)
{
    if (std::ssize(items) >= maxListSize())
        return memoryError();
    unsigned capacity = Butterfly::optimalContiguousVectorLength(0UZ, items.size());
    Butterfly* butterfly = Butterfly::fromBase(TRY(allocateAuxiliary((capacity + 1ULL) * sizeof(JSValue))), 0, 0);
    butterfly->setVectorLength(capacity);
    butterfly->setPublicLength(items.size());
    retainAll(items);
    JSArray* list = JSArray::createWithButterfly(vm(), nullptr, rt().listStructure, butterfly);
    std::fill_n(std::ranges::copy(items, butterfly->indexingPayload<JSValue>()).out, capacity - items.size(), JSValue());
    vm().mutatorFence();
    return adopt(list);
}

static ValueArray* roomFor(ssize count) { return count ? ValueArray::create(count) : as<ValueArray>(LAZY(ValueArray::create(0))); }
JSObject* PyList::allocateDefault(PyType* type)
{
    if (type == ty().list)
        return newList();
    return type->instanceStructure(), type->hidesItems ? make<PyList>(type, nullptr, roomFor(0)) : make<PyList>(type, Butterfly::fromBase(memset(TRY(allocateAuxiliary(2 * sizeof(IndexingHeader))), 0, sizeof(IndexingHeader)), 0, 0), nullptr);
}

bool hasSayInItems(PyType* type)
{
    PyType* origin = TRY(type->spec ? nullptr : type->has(ListSubclass) ? rt().hasPrototypes ? ty().list : nullptr : type->has(TupleSubclass) ? ty().tuple : type->has(BytesSubclass) ? ty().bytes : type->layout.classInfo == PyByteArray::info() ? ty().bytearray : type->involvesJS && type->isSubtypeOf(TYPE(array)) ? TYPE(array) : nullptr);
    return std::ranges::any_of(std::array { ID(__getitem__), ID(__setitem__), ID(__delitem__), ID(__len__), ID(append), ID(insert) }, [&](JSString* name) { return (lookUpPastJS(type, name) ?: origin->lookup(name)) != origin->lookup(name); });
}
bool startsToHideItems(PyType* type) { return type->structureIfMade && !type->hidesItems && hasSayInItems(type) && (type->structureIfMade = nullptr, type->instanceStructure()); }
bool showsItems(JSCell* cell) { return isTypedArrayType(cell->type()) ? !as<JSArrayBufferView>(cell)->isIntercepted() : cell->inherits<JSArray>(); }
void hideItems(JSObject* onlyOf)
{
    DeferGC deferGC(vm());
    Vector<JSObject*> objects;
    auto add = [&](JSCell* cell) { showsItems(cell) && (isForeign(cell) ? cell->structure()->typeInfo().isBelowPython() : !isDead(cell) && typeOf(cell)->hidesItems) ? objects.append(asObject(cell)) : void(); };
    if (onlyOf)
        TRY_VOID((add(onlyOf), !objects.isEmpty()));
    else {
        HeapIterationScope scope(vm().heap);
        vm().heap.objectSpace().forEachLiveCell(scope, [&](HeapCell* cell, HeapCell::Kind kind) { return isJSCellKind(kind) ? add(static_cast<JSCell*>(cell)) : void(), IterationStatus::Continue; });
    }
    vm().heap.forEachCodeBlock([](CodeBlock* codeBlock) { JITCode::isOptimizingJIT(codeBlock->jitType()) ? codeBlock->jettison(Profiler::JettisonDueToUnprofiledWatchpoint) : void(); }); // It takes the kind of a cell for final.
    if (rt().attempt == Runtime::Attempt::Running)
        rt().attempt = Runtime::Attempt::ChangedStructure;
    HashMap<Structure*, Structure*> transitions;
    for (++rt().epochOfPrototypes; JSObject* object : objects) {
        if (isForeign(object) && !(isViewOfClass(object) && hasSayInItems(typeOf(object))))
            continue;
        if (isTypedArrayType(object->type())) {
            as<JSArrayBufferView>(object)->intercept();
            continue;
        }
        ssize size = FastSequence(object).size();
        if (auto* list = static_cast<PyList*>(object); !isTuple(object)) {
            ValueArray* hidden = roomFor(size);
            RELEASE_ASSERT(hidden);
            std::ranges::copy(itemsToCopy(list), hidden->data()), ownsItems(list) ? void() : didAdd(object, rawItems(hidden));
            vm().mutatorFence(), list->hidden = hidden, list->hiddenCount = size;
        }
        Structure* old = object->structure();
        size_t capacity = old->outOfLineCapacity();
        Butterfly* properties = capacity ? Butterfly::createUninitialized(vm(), object, 0, capacity, false, 0) : nullptr;
        capacity ? memcpy(properties->base(0, capacity), object->butterfly()->base(0, capacity), capacity * sizeof(JSValue)) : nullptr;
        DeferredStructureTransitionWatchpointFire deferred(vm(), old);
        auto transition = [&] { return Structure::hideElementsTransition(vm(), old, typeOf(object)->instanceStructure(), deferred); };
        Structure* structure = old->isDictionary() ? transition() : transitions.ensure(old, transition).iterator->value;
        object->nukeStructureAndSetButterfly(vm(), old->id(), properties), object->setStructure(vm(), structure), vm().writeBarrier(object);
        if (!isPrivate(object))
            object->ensureArrayStorage(vm())->setLength(size); // For whoever is going through it.
        if (object->mayBePrototype())
            global()->haveABadTime(vm(), object);
    }
}

// JavaScript may have left the array in any shape. ArrayStorage is used as it is, without holes.
bool PyList::normalize()
{
    if (rt().attempt == Runtime::Attempt::Running)
        rt().attempt = Runtime::Attempt::ChangedStructure;
    VM& vm = Py::vm();
    if (!hasAnyArrayStorage(indexingType()))
        return tryMakeWritableContiguous(vm).data();
    if (ArrayStorage* storage = arrayStorage(); storage->m_sparseMap || !isStructureExtensible() || (storage->length() > storage->vectorLength() && !increaseVectorLength(vm, storage->length())))
        return false;
    ArrayStorage* storage = arrayStorage();
    if (storage->m_numValuesInVector != storage->length()) {
        TRY(ownsItems(this));
        JSValue* items = reinterpret_cast<JSValue*>(storage->m_vector);
        std::replace(items, items + storage->length(), JSValue(), None);
        storage->m_numValuesInVector = storage->length();
    }
    return true;
}

ssize PyList::sizeSlow() { return isOpaque() ? hiddenCount : normalize() ? butterfly()->publicLength() : length() * (length() <= MAX_STORAGE_VECTOR_LENGTH); }

JSValue* PyList::dataSlow()
{
    if (isOpaque())
        return hidden->data();
    TRY(normalize());
    return isPlain() ? data() : reinterpret_cast<JSValue*>(arrayStorage()->m_vector);
}

// These run no code.
JSValue PyList::atSlow(ssize i)
{
    PropertySlot slot(this, PropertySlot::InternalMethodType::VMInquiry, &Py::vm());
    return JSObject::getOwnPropertySlotByIndex(this, global(), i, slot) && slot.isValue() ? slot.getValue(global(), i) : None;
}

bool PyList::setSlow(ssize i, JSValue value)
{
    PropertySlot slot(this, PropertySlot::InternalMethodType::GetOwnProperty);
    if (TRY(willHaveEffects()) && !JSObject::getOwnPropertySlotByIndex(this, global(), i, slot))
        return JSArray::defineOwnProperty(this, global(), Identifier::from(Py::vm(), static_cast<unsigned>(i)), { lent(value), 0 }, true);
    return slot.isValue() ? JSObject::putByIndex(this, global(), i, lent(value), true) : typeError("the array has an accessor");
}

Items PyList::span()
{
    JSValue* items = data();
    if (ownsItems(this))
        std::replace(items, items + size(), JSValue(), None);
    else if (!items || std::ranges::contains(rawItems(this), JSValue())) [[unlikely]] {
        ValueArray* copy = ValueArray::create(size());
        for (ssize i = 0; i < copy->size; ++i)
            copy->set(i, at(i));
        return { rawItems(copy), copy };
    }
    return { rawItems(this), this };
}

static bool changeByCopy(PyList* list, const auto& change)
{
    PyList* copy = TRY(newList(list->span()));
    TRY(change(copy));
    TRY(copy->size() >= list->size() || list->resize(copy->size()));
    for (ssize i = copy->size(), size = list->size(); i--;)
        TRY((i < size && list->at(i) == copy->at(i)) || list->set(i, copy->at(i)));
    return true;
}

bool PyList::resize(ssize newSize)
{
    if (!isDense()) [[unlikely]]
        return newSize >= maxListSize() ? memoryError() : willHaveEffects() && setLength(global(), newSize, true);
    if (newSize < size())
        willRemove(this, rawItems(this).subspan(newSize));
    return resizeWithoutCounting(newSize);
}

bool PyList::resizeWithoutCounting(ssize newSize)
{
    VM& vm = Py::vm();
    RELEASE_ASSERT(isDense());
    ssize oldSize = size();
    if (newSize >= maxListSize())
        return memoryError();
    if (newSize < oldSize)
        std::fill(data() + newSize, data() + oldSize, JSValue());
    if (isOpaque()) [[unlikely]] {
        if (ssize capacity = newSize ? newSize + newSize / 2 + 4 : 0; newSize > hidden->size || capacity * 2 < hidden->size) {
            ValueArray* other = TRY(roomFor(capacity));
            std::copy_n(hidden->data(), std::min(oldSize, newSize), other->data());
            vm.mutatorFence(), hidden = other, vm.writeBarrier(this);
        }
        return hiddenCount = newSize, true;
    }
    if (!isPlain()) [[unlikely]] {
        if (newSize > arrayStorage()->vectorLength() && !increaseVectorLength(vm, newSize))
            return memoryError();
        std::fill_n(data() + oldSize, newSize - oldSize, None);
        arrayStorage()->m_numValuesInVector = newSize;
        arrayStorage()->setLength(newSize);
        return true;
    }
    if (ssize capacity = newSize + newSize / 8; hasLimitOnMemory && newSize > std::max(butterfly()->vectorLength(), 1024U) && capacity < maxListSize()) [[unlikely]]
        return hasRoomFor(vm, capacity * sizeof(JSValue)) && ensureLength(vm, capacity, false) ? butterfly()->setPublicLength(newSize), true : memoryError();
    if (newSize > oldSize)
        return ensureLength(vm, newSize, oldSize) || memoryError();
    if (Butterfly* old = butterfly(); old->vectorLength() > unlessStressed(256) && newSize < old->vectorLength() / 4)
        reallocateAndShrinkButterfly(vm, newSize), structure() == rt().listStructure ? abandonStorage(old->base(0, 0)) : void();
    butterfly()->setPublicLength(newSize);
    return true;
}

bool PyList::replace(ssize start, ssize stop, Values items)
{
    if (!isDense()) [[unlikely]]
        return start >= size() ? std::ranges::all_of(items, [&](JSValue item) { return append(item); }) : changeByCopy(this, [&](PyList* copy) { return copy->replace(start, stop, items); });
    ssize oldSize = size();
    start = std::clamp<ssize>(start, 0, oldSize);
    stop = std::clamp(stop, start, oldSize);
    ssize delta = items.size() - (stop - start);
    TRY(delta <= 0 || resizeWithoutCounting(oldSize + delta));
    didAdd(this, items), willRemove(this, rawItems(this).subspan(start, stop - start));
    if (delta)
        gcSafeMemmove(data() + stop + delta, data() + stop, (oldSize - stop) * sizeof(JSValue));
    copyValues(data() + start, items);
    Py::vm().writeBarrier(this);
    return delta >= 0 || resizeWithoutCounting(oldSize + delta);
}

bool PyList::insert(ssize index, JSValue value)
{
    if (index < 0)
        index += size();
    return replace(index, index, { &value, 1 });
}

bool PyList::extend(Values items) { return replace(size(), size(), items); }

static bool repeatList(PyList* self, ssize n)
{
    ssize size = self->size();
    if (n < 1 || !size)
        return self->resize(0);
    if (size > ssizeMax / n)
        return memoryError();
    if (!self->isDense())
        return changeByCopy(self, [&](PyList* copy) { return repeatList(copy, n); });
    TRY(self->resize(size * n));
    repeatInPlace(self->data(), size, size * n);
    didAdd(self, rawItems(self).subspan(size));
    return true;
}

bool PyList::extend(JSValue iterable)
{
    if (iterable == this || (identityOf(iterable) == this && !isArrayLike(iterable)))
        return repeatList(this, 2);
    if (iteratesByIndex(iterable) && typeOf(iterable)->sq_length == (isTuple(iterable) ? ty().tuple : ty().list)->sq_length)
        return extend(isTuple(iterable) ? asTuple(iterable)->span() : itemsToCopy(asList(iterable)));
    if (!isPrivate(this) && isArrayLike(iterable)) // It may stand for this one.
        return extend(TRY(toList(iterable)));
    PoolMark start;
    JSValue iterator = TRY(iter(iterable));
    auto slot = typeOf(iterator)->tp_iternext;
    if (ssize hint = TRY(lengthHint(iterable, 0)), oldSize = size(); hint && oldSize <= ssizeMax - hint && isPlain()) {
        TRY(resize(oldSize + hint));
        butterfly()->setPublicLength(oldSize);
    }
    for (PoolMark mark; JSValue item = slot(iterator) ?: mark.returning(JSValue()); mark.finish())
        TRY(append(item));
    return (!hasError() || swallow(ty().StopIteration)) && (start.finish(), true);
}

bool PyList::reverse()
{
    if (!isDense())
        return changeByCopy(this, std::mem_fn(&PyList::reverse));
    std::reverse(data(), data() + size());
    return Py::vm().writeBarrier(this), true;
}

PyList* PyList::slice(ssize start, ssize stop)
{
    start = std::clamp<ssize>(start, 0, size());
    stop = std::clamp(stop, start, size());
    if (ownsItems(this)) [[likely]]
        return newList(rawItems(this).subspan(start, stop - start));
    PyList* result = TRY(newList(stop - start));
    for (ssize i = start; i < stop; ++i)
        result->set(i - start, at(i));
    return result;
}

PyTuple* PyList::toTuple() { return newTuple(span()); }

struct KeyAndValue {
    JSValue key;
    JSValue value;
};
static JSValue keyOf(JSValue item) { return item; }
static JSValue keyOf(const KeyAndValue& item) { return item.key; }

template<typename Item> static bool sortItems(std::span<Item> items, bool reverse)
{
    auto all = [&](auto predicate) { return std::ranges::all_of(items, [&](const Item& item) { return predicate(keyOf(item)); }); };
    bool failed = false;
    auto sortWith = [&](auto isLess) { timSort(items, [&](const Item& a, const Item& b) ALWAYS_INLINE_LAMBDA { return isLess(keyOf(a), keyOf(b)); }, [&] { return !std::is_empty_v<decltype(isLess)> && failed; }); };
    if (reverse)
        std::ranges::reverse(items);
    if (all([](JSValue key) { return key.isInt32(); }))
        sortWith([](JSValue a, JSValue b) { return a.asInt32() < b.asInt32(); });
    else if (all([](JSValue key) { return key.isNumber(); }))
        sortWith([](JSValue a, JSValue b) { return a.asNumber() < b.asNumber(); });
    else if (all([](JSValue key) { return key.isString(); }))
        sortWith([](JSValue a, JSValue b) { return compareStrings(as<JSString>(a), as<JSString>(b)) < 0; });
    else {
        bool areTuples = all([](JSValue key) { return isExactTuple(key) && asTuple(key)->size(); });
        auto typeOfKey = [&](JSValue key) { return typeOf(areTuples ? asTuple(key)->at(0) : key); };
        PyType* type = typeOfKey(keyOf(items[0]));
        auto slot = !type->spec && all([&](JSValue key) { return typeOfKey(key) == type; }) ? type->tp_richcompare : decltype(type->tp_richcompare) { };
        auto isLess = [&](JSValue a, JSValue b) -> Truth {
            PoolScope scope;
            JSValue result = slot && typeOf(a)->tp_richcompare == slot ? TRY(slot(a, b, LT)) : NotImplemented;
            return result == NotImplemented ? compare(a, b, LT) : isTrue(result);
        };
        auto isLesserTuple = [&](PyTuple* a, PyTuple* b) -> Truth {
            ssize i = 0, count = std::min(a->size(), b->size());
            while (i < count && TRY(equals(a->at(i), b->at(i))))
                ++i;
            return i == count ? a->size() < b->size() : i || !slot ? compare(a->at(i), b->at(i), LT) : isLess(a->at(0), b->at(0));
        };
        sortWith([&](JSValue a, JSValue b) {
            Truth result = failed ? std::nullopt : areTuples ? isLesserTuple(asTuple(a), asTuple(b)) : isLess(a, b);
            failed = !result;
            return result.value_or(false);
        });
    }
    if (reverse)
        std::ranges::reverse(items);
    return !failed;
}

// A Vector cannot be as large as a list.
template<typename T> struct RoomFor : std::span<T> {
    RoomFor(size_t count) : memory(count * sizeof(T) > sizeof(small) ? MallocSpan<T>::malloc(count * sizeof(T)) : MallocSpan<T>()) { std::span<T>::operator=({ memory.mutableSpan().data() ?: reinterpret_cast<T*>(small), count }); }
    MallocSpan<T> memory;
    EncodedJSValue small[64];
};
bool PyList::sort(JSValue keyFunction, bool reverse)
{
    if (!isDense())
        return changeByCopy(this, [&](PyList* copy) { return copy->sort(keyFunction, reverse); });
    PyTuple* roots = TRY(toTuple());
    RoomFor<JSValue> values(roots->size());
    std::ranges::copy(roots->span(), values.data());
    TRY(resize(0));
    if (isPlain() && butterfly()->vectorLength())
        reallocateAndShrinkButterfly(Py::vm(), 0);
    bool success = [&] -> bool {
        if (!keyFunction)
            return sortItems<JSValue>(values, reverse);
        PoolScope scopeOfKeys;
        PyTuple* keys = TRY(newTuple(values.size()));
        RoomFor<KeyAndValue> items(values.size());
        for (size_t i = 0; i < values.size(); ++i) {
            PoolScope scope;
            keys->set(i, TRY(call(keyFunction, values[i])));
            items[i] = { keys->at(i), values[i] };
        }
        bool result = sortItems<KeyAndValue>(items, reverse);
        std::ranges::transform(items, values.begin(), &KeyAndValue::value);
        reverse ? void(std::ranges::transform(items, keys->data(), &KeyAndValue::key)) : void(std::ranges::transform(items | std::views::reverse, keys->data(), &KeyAndValue::key));
        Py::vm().writeBarrier(keys);
        return result;
    }();
    if (settle(); success && (size() || (isPlain() ? butterfly()->vectorLength() : isOpaque() && hidden->size)))
        success = valueError("list modified during sort");
    success = (isDense() || !hasError()) && replace(0, size(), values) && success;
    ensureStillAliveHere(roots);
    return success;
}

PY_TYPE(list_iterator, "list_iterator", PyIndexIterator, object)
PY_TYPE(list_reverseiterator, "list_reverseiterator", PyIndexIterator, object)
PY_TYPE(list, "list", PyList, object)
USE_SLOT(list, tp_hash, hashNotImplemented)
INIT(list)(PyList* self, JSValue iterable) { return self->resize(0) && (settle(), self->extend(iterable)); }
SLOT(list, tp_repr)(PyList* self) { return sequenceRepr(self, '[', "]"); }
SLOT(list, tp_richcompare)(PyList* self, JSValue other, CompareOp op)
{
    if (!givesList(other))
        return NotImplemented;
    return (op == EQ || op == NE) && self->size() != asList(other)->size() ? pyBool(op == NE) : compareSequences(self, asList(other), op);
}
SLOT(list, tp_iter)(PyList* self) { return PROFILE_IF_DERIVED(self, __iter__), PyIndexIterator::create(TYPE(list_iterator), self); }
SLOT(list, sq_length)(PyList* self) { return PROFILE_IF_DERIVED(self, __len__), self->size(); }
USE_SLOT(list, mp_length, list_sq_length)
SLOT(list, sq_contains)(PyList* self, JSValue value) { return TRY(find(self, value)) >= 0; }
SLOT(list, sq_item)(PyList* self, ssize i) { return isValidIndex(i, self->size()) ? self->at(i) : indexError("list index out of range"); }
SLOT(list, sq_concat)(PyList* self, JSValue other) { return givesList(other) ? concatenate(self, asList(other)) : typeError("can only concatenate list (not \"%.200s\") to list", other); }
SLOT(list, sq_repeat)(PyList* self, ssize n) { return repeat(self, n); }
SLOT(list, sq_inplace_concat)(PyList* self, JSValue other) { return self->extend(other) ? self : nullptr; }
SLOT(list, sq_inplace_repeat)(PyList* self, ssize n) { return repeatList(self, n) ? self : nullptr; }
SLOT(list, sq_ass_item)(PyList* self, ssize i, JSValue value)
{
    if (!isValidIndex(i, self->size()))
        return indexError("list assignment index out of range");
    return value ? self->set(i, value) : self->replace(i, i + 1, { });
}
SLOT(list, mp_subscript)(PyList* self, JSValue key) { return subscript(self, key, "list"); }
SLOT(list, mp_ass_subscript)(PyList* self, JSValue key, JSValue value)
{
    if (hasIndex(key)) {
        PROFILE_IF_DERIVED(self, __setitem__);
        ssize i = TRY(toSize(key, ty().IndexError));
        return list_sq_ass_item(self, i < 0 ? i + self->size() : i, value);
    }
    if (!isSlice(key))
        return typeError("list indices must be integers or slices, not %.200s", key);
    auto range = TRY(as<PySlice>(key)->unpack());
    Items items = TRY(FastSequence::of(!value ? emptyTuple() : value == self ? TRY(self->toTuple()) : value, "must assign iterable to extended slice")).span();
    ssize size = self->size();
    ssize length = range.adjust(size);
    if (range.step == 1)
        return self->replace(range.start, range.stop, items);
    if (value) {
        if (std::ssize(items) != length)
            return valueError("attempt to assign sequence of size %zd to extended slice of size %zd", items.size(), length);
        for (ssize i = 0; i < length; ++i)
            TRY(self->set(range.start + i * range.step, items[i]));
        return true;
    }
    if (!self->isDense())
        return changeByCopy(self, [&](PyList* copy) { return delItem(copy, key); });
    for (ssize i = 0; i < length; ++i)
        willRemove(self, { self->data() + range.start + (range.step < 0 ? length - 1 - i : i) * range.step, 1 });
    removeExtendedSlice(std::span(self->data(), size), range, length);
    vm().writeBarrier(self);
    return self->resizeWithoutCounting(size - length);
}
DEF(list, __getitem__)(PyList* self, JSValue key) { return list_mp_subscript(self, key); }
DEF(list, __reversed__)(PyList* self) { return PyIndexIterator::create(TYPE(list_reverseiterator), self, self->size() - 1); }
DEF(list, __sizeof__)(PyList* self) { return pyInt(typeOf(self)->basicSize + roundUpToMultipleOf<2>(self->size()) * sizeof(JSValue)); }
DEF(list, clear)(PyList* self) { return noneIf(self->resize(0)); }
DEF(list, copy)(PyList* self) { return self->slice(0, self->size()); }
DEF(list, append)(PyList* self, JSValue value) { return noneIf(self->append(value)); }
DEF(list, insert)(PyList* self, ssize index, JSValue value) { return noneIf(self->insert(index, value)); }
DEF(list, extend)(PyList* self, JSValue iterable) { return noneIf(self->extend(iterable)); }
ONLY_WRITES(tuple, Nothing, ALL)
ONLY_WRITES(list, Nothing, index, count, copy, __getitem__, __reversed__)
ONLY_WRITES(list, Lists, append, pop, insert, reverse, clear, remove)
DEF(list, pop)(PyList* self, ssize index)
{
    if (!self->size())
        return indexError("pop from empty list");
    if (index < 0)
        index += self->size();
    if (!isValidIndex(index, self->size()))
        return indexError("pop index out of range");
    JSValue result = self->at(index);
    TRY(index == self->size() - 1 ? self->resize(index) : self->replace(index, index + 1, { }));
    return result;
}
DEF(list, remove)(PyList* self, JSValue value)
{
    ssize i = TRY(find(self, value));
    return i >= 0 ? noneIf(self->replace(i, i + 1, { })) : valueError("list.remove(x): x not in list");
}
DEF(list, index)(PyList* self, JSValue value, SliceIndexNotNone start, SliceIndexNotNone stop)
{
    ssize i = TRY(find(self, value, start, stop));
    return i >= 0 ? pyInt(i) : valueError("list.index(x): x not in list");
}
DEF(list, count)(PyList* self, JSValue value) { return count(self, value); }
DEF(list, reverse)(PyList* self) { return noneIf(self->reverse()); }
DEF(list, sort)(PyList* self, JSValue key, bool reverse) { return noneIf(self->sort(unlessNone(key), reverse)); }

static JSValue advance(PyIndexIterator* self, ssize step)
{
    TRY(self->index >= 0);
    if (PyList* list = as<PyList>(self->sequence); self->index < list->size())
        return list->at(std::exchange(self->index, self->index + step));
    self->index = -1;
    return self->finish();
}

static JSValue reduceListIterator(PyIndexIterator* self, JSString* constructor)
{
    JSValue function = TRY(builtin(constructor));
    return self->index >= 0 ? tupleOf(function, tupleOf(self->sequence), pyInt(+self->index)) : tupleOf(function, tupleOf(newList()));
}

SLOT(list_iterator, tp_iternext)(PyIndexIterator* self) { return advance(self, 1); }
DEF(list_iterator, __length_hint__)(PyIndexIterator* self) { return pyInt(self->index >= 0 ? std::max<ssize>(as<PyList>(self->sequence)->size() - self->index, 0) : 0); }
DEF(list_iterator, __reduce__)(PyIndexIterator* self) { return reduceListIterator(self, ID(iter)); }
DEF(list_iterator, __setstate__)(PyIndexIterator* self, JSValue state) { return self->setState(state, -1, [&] { return as<PyList>(self->sequence)->size(); }); }

SLOT(list_reverseiterator, tp_iternext)(PyIndexIterator* self) { return advance(self, -1); }
DEF(list_reverseiterator, __length_hint__)(PyIndexIterator* self) { return pyInt(self->sequence && as<PyList>(self->sequence)->size() > self->index ? self->index + 1 : 0); }
DEF(list_reverseiterator, __reduce__)(PyIndexIterator* self) { return reduceListIterator(self, ID(reversed)); }
DEF(list_reverseiterator, __setstate__)(PyIndexIterator* self, JSValue state) { return self->setState(state, -1, [&] { return as<PyList>(self->sequence)->size() - 1; }); }

#include "PySequences.inc"

} // namespace JSC::Py
