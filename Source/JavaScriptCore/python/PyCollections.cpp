#include "config.h"
#include "Py.h"

namespace JSC::Py {

ValueArray* ValueArray::create(ssize size)
{
    Structure* structure = plainCellStructure<ValueArray>();
    void* memory = size < 1LL << 40 ? Py::vm().cellSpace().allocate(Py::vm(), roundUpToMultipleOf<atomSize>(sizeof(ValueArray) + size * sizeof(JSValue)), nullptr, AllocationFailureMode::ReturnNull) : nullptr;
    return memory ? new (NotNull, memory) ValueArray(Py::vm(), structure, size) : memoryError();
}

// deque

struct PyDeque : PyObject {
    PY_CELL(PyDeque, PyObject)
    PY_FIELDS(ValueArray*, ring)
    static PyType* pythonType();
    ssize slot(ssize i) { return (first + i) & (ring->size - 1); }
    JSValue& peek(ssize i) { return ring->data()[slot(i)]; }
    JSValue at(ssize i) { return noted(peek(i)); }
    void set(ssize i, JSValue item) { didReplace(this, peek(i), item), ring->set(slot(i), item); }
    void visitMoreReferences(ReferenceVisitor& visitor)
    {
        for (ssize i = 0; i < size; ++i)
            visitor(peek(i));
    }
    bool reserve(ssize count)
    {
        if (ring && count <= ring->size)
            return true;
        ValueArray* larger = TRY(ValueArray::create(std::bit_ceil<size_t>(std::clamp<ssize>(count, 8, 1LL << 40))));
        for (ssize i = 0; i < size; ++i)
            larger->set(i, peek(i));
        ring ? abandonStorage(ring.get()) : void();
        ring = larger;
        return !(first = 0);
    }
    JSValue take(bool fromLeft)
    {
        JSValue item = std::exchange(peek(fromLeft ? 0 : size - 1), { });
        didReplace(this, noted(item), { });
        first += fromLeft;
        ++state;
        if (!--size && ring->size > 1024)
            ring.clear();
        return item;
    }
    bool push(bool toLeft, JSValue item)
    {
        TRY(reserve(size + 1));
        set(toLeft ? -1 : size, item);
        first -= toLeft;
        ++state;
        return static_cast<size_t>(++size) <= static_cast<size_t>(maxSize) || take(!toLeft);
    }
    bool extend(bool toLeft, JSValue iterable)
    {
        FOR_EACH(item, identityOf(iterable) == this ? TRY(toList(iterable)) : iterable)
            TRY(push(toLeft, item));
        return true;
    }
    void rotate(ssize count)
    {
        if (size <= 1)
            return;
        count %= size;
        count += count > size / 2 ? -size : count < -size / 2 ? size : 0;
        for (++state; count; first -= count < 0 ? -1 : 1, count += count < 0 ? 1 : -1)
            ring->set(slot(count < 0 ? size : -1), std::exchange(peek(count < 0 ? 0 : size - 1), { }));
    }
    void clear()
    {
        for (ssize i = 0; i < size; ++i)
            willRemove(this, { &peek(i), 1 });
        state += !!std::exchange(size, 0);
        ring.clear();
    }
    void remove(ssize index)
    {
        rotate(-index);
        take(true);
        rotate(index);
    }
    Size find(JSValue value, ssize start, ssize stop, PyType* mutationError = ty().RuntimeError)
    {
        for (size_t initialState = state; start < stop; ++start) {
            if (TRY(equals(at(start), value)))
                return start;
            TRY(checkState(initialState, mutationError));
        }
        return -1;
    }
    bool checkState(size_t expected, PyType* error = ty().RuntimeError) { return state == expected || raise(error, "deque mutated during iteration"); }
    ssize first { 0 };
    ssize size { 0 };
    ssize maxSize { -1 };
    size_t state { 0 };
};
struct PyDequeIterator : PyObject {
    PY_CELL(PyDequeIterator, PyObject)
    PY_FIELDS(PyDeque*, deque)
    size_t state;
    ssize remaining;
};
PY_TYPE(deque, "collections.deque", PyDeque, object)
PY_TYPE(deque_iterator, "collections._deque_iterator", PyDequeIterator, object)
PY_TYPE(deque_reverse_iterator, "collections._deque_reverse_iterator", PyDequeIterator, object)
PyType* PyDeque::pythonType() { return TYPE(deque); }


NEW(deque_iterator, "ParseTuple:function(deque, index=0, /)")(PyType* type, PyDeque* deque, ssize index)
{
    auto* self = make<PyDequeIterator>(type);
    self->deque = deque;
    self->state = deque->state;
    self->remaining = deque->size - std::clamp<ssize>(index, 0, deque->size);
    return self;
}
SLOT(deque_iterator, tp_iternext)(PyDequeIterator* self) { return (self->remaining *= self->deque->checkState(self->state)) ? self->deque->at(self->deque->size - self->remaining--) : JSValue(); }
SLOT(deque_reverse_iterator, tp_iternext)(PyDequeIterator* self) { return self->remaining && (self->remaining *= self->deque->checkState(self->state)) ? self->deque->at(--self->remaining) : JSValue(); }
DEF(deque_iterator, __length_hint__)(PyDequeIterator* self) { return pyInt(self->remaining); }
DEF(deque_iterator, __reduce__)(PyDequeIterator* self) { return tupleOf(typeOf(self), tupleOf(self->deque, pyInt(self->deque->size - self->remaining))); }
SHARE(deque_reverse_iterator, deque_iterator, __new__, __length_hint__, __reduce__)

INIT(deque, "(iterable=<unrepresentable>, maxlen=None)")(PyDeque* self, JSValue iterable, JSValue limit)
{
    ssize maxSize = isNone(limit) ? -1 : TRY(intToSize(limit));
    TRY(maxSize >= 0 || isNone(limit) || valueError("maxlen must be non-negative"));
    self->maxSize = maxSize;
    self->clear();
    return !iterable || self->extend(false, iterable);
}
ONLY_WRITES(deque, Tables, append, appendleft, pop, popleft, clear, rotate)
DEF(deque, append)(PyDeque* self, JSValue item) { return noneIf(self->push(false, item)); }
DEF(deque, appendleft)(PyDeque* self, JSValue item) { return noneIf(self->push(true, item)); }
DEF(deque, pop)(PyDeque* self) { return self->size ? self->take(false) : indexError("pop from an empty deque"); }
DEF(deque, popleft)(PyDeque* self) { return self->size ? self->take(true) : indexError("pop from an empty deque"); }
DEF(deque, extend)(PyDeque* self, JSValue iterable) { return noneIf(self->extend(false, iterable)); }
DEF(deque, extendleft)(PyDeque* self, JSValue iterable) { return noneIf(self->extend(true, iterable)); }
DEF(deque, clear)(PyDeque* self) { return self->clear(), None; }
DEF(deque, rotate)(PyDeque* self, ssize count) { return self->rotate(count), None; }
DEF(deque, copy)(PyDeque* self)
{
    JSValue result = TRY(self->maxSize < 0 ? call(typeOf(self), self) : call(typeOf(self), self, pyInt(self->maxSize)));
    return isInstanceOf(result, TYPE(deque)) ? result : typeError("%.200s() must return a deque, not %.200s", self, result);
}
ALIAS(deque, __copy__, deque, copy)
DEF(deque, count)(PyDeque* self, JSValue value)
{
    ssize count = 0;
    for (ssize i = -1, state = self->state; (i = TRY(self->find(value, i + 1, self->size))) >= 0; ++count)
        TRY(self->checkState(state));
    return pyInt(count);
}
DEF(deque, index, "(value, start=0, stop=sys.maxsize, /)")(PyDeque* self, JSValue value, SliceIndexNotNone start, SliceIndexNotNone stop)
{
    adjustIndices(start.value, stop.value, self->size);
    ssize index = TRY(self->find(value, start, stop));
    return index >= 0 ? pyInt(index) : valueError("deque.index(x): x not in deque");
}
DEF(deque, insert)(PyDeque* self, ssize index, JSValue value)
{
    TRY(self->size != self->maxSize || indexError("deque already at its maximum size"));
    index = std::clamp<ssize>(index + (index < 0 ? self->size : 0), 0, self->size);
    self->rotate(-index);
    TRY(self->push(true, value));
    return deque_rotate(self, index);
}
DEF(deque, remove)(PyDeque* self, JSValue value)
{
    size_t state = self->state;
    ssize index = TRY(self->find(value, 0, self->size, ty().IndexError));
    TRY(index >= 0 ? self->checkState(state, ty().IndexError) : valueError("deque.remove(x): x not in deque"));
    return self->remove(index), None;
}
DEF(deque, reverse)(PyDeque* self)
{
    for (ssize i = 0, j = self->size - 1; i < j; ++i, --j) {
        JSValue item = self->at(i);
        self->set(i, self->at(j));
        self->set(j, item);
    }
    return None;
}
DEF(deque, __reduce__)(PyDeque* self)
{
    JSValue state = TRY(objectGetState(self));
    return tupleOf(typeOf(self), self->maxSize < 0 ? emptyTuple() : tupleOf(emptyTuple(), pyInt(self->maxSize)), state, TRY(iter(self)));
}
DEF(deque, __reversed__)(PyDeque* self) { return deque_iterator___new__(TYPE(deque_reverse_iterator), self, 0); }
DEF(deque, __sizeof__)(PyDeque* self) { return pyInt(typeOf(self)->basicSize + (self->size / 64 + 1) * 66 * sizeof(JSValue)); }
GETTER(deque, maxlen)(PyDeque* self) { return self->maxSize < 0 ? None : pyInt(self->maxSize); }
USE_SLOT(deque, tp_hash, hashNotImplemented)
SLOT(deque, tp_iter)(PyDeque* self) { return deque_iterator___new__(TYPE(deque_iterator), self, 0); }
SLOT(deque, tp_repr)(PyDeque* self)
{
    ReprGuard guard(self);
    return guard.isRecursive ? STR("[...]") : format(self->maxSize < 0 ? "%s(%R)" : "%s(%R, maxlen=%zd)", typeOf(self)->shortName(), TRY(toList(self)), self->maxSize);
}
SLOT(deque, tp_richcompare)(PyDeque* self, JSValue other, CompareOp op)
{
    if (!isInstanceOf(other = identityOf(other), TYPE(deque)))
        return NotImplemented;
    if ((op == EQ || op == NE) && (other == self || self->size != as<PyDeque>(other)->size))
        return pyBool((other == self) == (op == EQ));
    for (JSValue left = TRY(iter(self)), right = TRY(iter(other));;) {
        PoolScope scope;
        JSValue a = TRY(next(left)), b = TRY(next(right));
        if (!a || !b || !TRY(equals(a, b)))
            return a && b ? pyBool(compare(a, b, op)) : pyBool(compareWith<int>(op, !!a, !!b));
    }
}
SLOT(deque, sq_length)(PyDeque* self) { return self->size; }
SLOT(deque, sq_item)(PyDeque* self, ssize index) { return isValidIndex(index, self->size) ? self->at(index) : indexError("deque index out of range"); }
SLOT(deque, sq_ass_item)(PyDeque* self, ssize index, JSValue value) { return deque_sq_item(self, index) && (value ? self->set(index, value) : self->remove(index), true); }
SLOT(deque, sq_contains)(PyDeque* self, JSValue value) { return TRY(self->find(value, 0, self->size)) >= 0; }
SLOT(deque, sq_inplace_concat)(PyDeque* self, JSValue other) { return self->extend(false, other) ? self : nullptr; }
SLOT(deque, sq_concat)(PyDeque* self, JSValue other)
{
    return TRY(isInstance(other, TYPE(deque))) ? deque_sq_inplace_concat(as<PyDeque>(TRY(deque_copy(self))), other) : typeError("can only concatenate deque (not \"%.200s\") to deque", other);
}
SLOT(deque, sq_inplace_repeat)(PyDeque* self, ssize count)
{
    ssize size = self->size;
    if (count <= 0 || !size)
        return self->clear(), self;
    TRY(size <= ssizeMax / count || memoryError());
    PyList* items = size > 1 && count > 1 && typeOf(self)->tp_iter != TYPE(deque)->tp_iter ? TRY(toList(self)) : nullptr;
    if (self->maxSize >= 0)
        count = std::min(count, (self->maxSize + size - 1) / size);
    while (items && --count > 0)
        TRY(deque_extend(self, items));
    TRY_OR(return self, !items);
    TRY(self->reserve(size * count));
    for (ssize i = size * (count - 1); i--;)
        self->push(false, self->at(self->size - size));
    return self;
}
SLOT(deque, sq_repeat)(PyDeque* self, ssize count) { return deque_sq_inplace_repeat(as<PyDeque>(TRY(deque_copy(self))), count); }

// defaultdict

struct PyDefaultDict : PyDict {
    PY_CELL(PyDefaultDict, PyDict)
    PY_FIELDS(JSValue, factory)
    static constexpr JSType exactJSType = PyDerivedDictType;
};
PY_TYPE(defaultdict, "collections.defaultdict", PyDefaultDict, dict)
MEMBER(defaultdict, default_factory, factory, Writable)
INIT(defaultdict)(PyDefaultDict* self, const Args& args)
{
    TRY(!unlessNone(args.get(0)) || isCallable(args[0]) || typeError("first argument must be callable or None"));
    JSValue old = self->factory.take();
    self->factory = args.get(0);
    bool result = ty().dict->tp_init(self, args.dropFirst(!!args.size()));
    return ensureStillAliveHere(old), result;
}
DEF(defaultdict, __missing__)(PyDefaultDict* self, JSValue key) { return unlessNone(self->factory) ? self->setDefault(key, TRY(call(self->factory))) : keyError(key); }
DEF(defaultdict, copy)(PyDefaultDict* self) { return call(typeOf(self), orNone(self->factory), self); }
ALIAS(defaultdict, __copy__, defaultdict, copy)
DEF(defaultdict, __reduce__)(PyDefaultDict* self) { return tupleOf(typeOf(self), unlessNone(self->factory) ? tupleOf(self->factory) : emptyTuple(), None, None, TRY(iter(TRY(callMethod(self, ID(items)))))); }
SLOT(defaultdict, tp_repr)(PyDefaultDict* self)
{
    JSValue items = TRY(ty().dict->tp_repr(self));
    ReprGuard guard(orNone(self->factory));
    return format("%s(%U, %U)", typeOf(self)->shortName(), guard.isRecursive ? STR("...") : TRY(repr(guard.object)), items);
}
SLOT(defaultdict, nb_or)(JSValue left, JSValue right)
{
    if (!isAnyDict(left) || !isAnyDict(right))
        return NotImplemented;
    auto* self = as<PyDefaultDict>(isInstanceOf(left, TYPE(defaultdict)) ? left : right);
    JSValue result = TRY(call(typeOf(self), orNone(self->factory), left));
    return (isDict(result) ? asDict(result)->merge(right) : badInternalCall()) ? result : JSValue();
}

// OrderedDict

struct OrderNode : JSCell {
    PY_CELL(OrderNode, JSCell)
    PY_FIELDS(Unowned<JSValue>, key, Unowned<OrderNode*>, previous, Unowned<OrderNode*>, next)
    OrderNode(VM& vm, Structure* structure, JSValue key, ssize hash) : Base(vm, structure), hash(hash) { this->key = key; }
    static OrderNode* create(JSValue key, ssize hash) { return makeCell<OrderNode>(plainCellStructure<OrderNode>(), sizeof(OrderNode), key, hash); }
    OrderNode* neighbor(bool isBefore) { return isBefore ? previous.get() : next.get(); }
    ssize hash;
};
struct PyOrderedDict : PyDict {
    PY_CELL(PyOrderedDict, PyDict)
    PY_FIELDS(PyDict*, nodes, OrderNode*, root)
    static constexpr JSType exactJSType = PyDerivedDictType;
    static JSObject* allocateDefault(PyType* type) { return make<PyOrderedDict>(type)->reset(); }
    void clearBeforeWeakRefs() { }
    PyOrderedDict* reset()
    {
        ++state;
        nodes = newDict();
        root = OrderNode::create({ }, 0);
        root->previous = root->next = root;
        return this;
    }
    void link(OrderNode* node, OrderNode* previous)
    {
        ++state;
        node->previous = previous;
        node->next = previous->next;
        node->next->previous = previous->next = node;
    }
    void unlink(OrderNode* node)
    {
        ++state;
        node->previous->next = node->next;
        node->next->previous = node->previous;
    }
    Maybe popOrdered(JSValue key, ssize hash)
    {
        unlink(as<OrderNode>(TRY_OR(return JSValue(), TRY(nodes->pop(key, hash)))));
        return pop(key, hash);
    }
    bool checkState(size_t expected) { return state == expected || runtimeError("OrderedDict mutated during iteration"); }
    size_t state { 0 };
};
struct PyOrderedIterator : PyObject {
    PY_CELL(PyOrderedIterator, PyObject)
    PY_FIELDS(PyOrderedDict*, dict, JSValue, nextKey, PyTuple*, lent, OrderNode*, node)
    ssize size;
    size_t state;
    int kind;
};
extern TypeSpec dict_keys_spec, dict_values_spec, dict_items_spec;
PY_TYPE(OrderedDict, "collections.OrderedDict", PyOrderedDict, dict)
PY_TYPE(odict_iterator, "odict_iterator", PyOrderedIterator, object)
PY_TYPE(odict_keys, "odict_keys", PyDictView, dict_keys)
PY_TYPE(odict_values, "odict_values", PyDictView, dict_values)
PY_TYPE(odict_items, "odict_items", PyDictView, dict_items)

enum { OfKeys = 1, OfValues = 2, Reversed = 4 };
static PyOrderedIterator* iterate(PyDict* dict, int kind)
{
    auto* iterator = make<PyOrderedIterator>(TYPE(odict_iterator));
    iterator->dict = static_cast<PyOrderedDict*>(dict);
    iterator->node = iterator->dict->root->neighbor(kind & Reversed);
    iterator->nextKey = iterator->node->key;
    iterator->size = dict->size();
    iterator->state = iterator->dict->state;
    iterator->kind = kind;
    return iterator;
}
SLOT(odict_iterator, tp_iternext)(PyOrderedIterator* self)
{
    PyOrderedDict* dict = TRY(self->dict.take());
    JSValue key = TRY(noted(self->node->key));
    TRY(dict->checkState(self->state));
    self->dict = dict;
    if (self->size != dict->size())
        return self->size = -1, runtimeError("OrderedDict changed size during iteration");
    auto check = [&](Maybe found) -> JSValue { return TRY_OR(return (self->dict.clear(), hasError() ? Failure() : raiseObject(ty().KeyError, key)), found.value_or(JSValue())); };
    JSValue value = TRY(check(hash(key).and_then([&](ssize hashOfKey) { return dict->find(key, hashOfKey); })));
    self->node = self->node->neighbor(self->kind & Reversed);
    self->nextKey = self->node->key;
    if (key.isObject() && (self->kind & OfValues))
        value = TRY(check(dict->find(key)));
    return !(self->kind & OfValues) ? key : self->kind & OfKeys ? recyclePair(self->lent, key, value) : value;
}
DEF(odict_iterator, __reduce__)(PyOrderedIterator* self)
{
    PyOrderedDict* dict = (noted(self->dict), self->dict);
    OrderNode* node = (noted(self->node), self->node);
    PyList* rest = toList(self);
    self->dict = dict;
    self->node = node;
    self->nextKey = dict ? node->key.get() : JSValue();
    return tupleOf(TRY(builtin(ID(iter))), tupleOf(TRY(rest)));
}
SLOT(odict_keys, tp_iter)(PyDictView* self) { return iterate(self->dict, OfKeys); }
SLOT(odict_values, tp_iter)(PyDictView* self) { return iterate(self->dict, OfValues); }
SLOT(odict_items, tp_iter)(PyDictView* self) { return iterate(self->dict, OfKeys | OfValues); }
DEF(odict_keys, __reversed__)(PyDictView* self) { return iterate(self->dict, OfKeys | Reversed); }
DEF(odict_values, __reversed__)(PyDictView* self) { return iterate(self->dict, OfValues | Reversed); }
DEF(odict_items, __reversed__)(PyDictView* self) { return iterate(self->dict, OfKeys | OfValues | Reversed); }

static bool addPairs(JSValue self, JSValue pairs)
{
    FOR_EACH(pair, TRY(pairs)) {
        Iteration parts = TRY(Iteration::untilReturn(pair));
        JSValue key = TRY(TRY(parts.next()) ?: valueError("need more than 0 values to unpack"));
        JSValue value = TRY_KEEPING(TRY_KEEPING(parts.next(key)) ?: valueError("need more than 1 value to unpack"));
        TRY(TRY_KEEPING(parts.next(key, value)) ? valueError("too many values to unpack (expected 2)") : setItem(self, key, value));
    }
    return true;
}
static bool updateFrom(JSValue self, JSValue other)
{
    if (isExactAnyDict(other))
        return addPairs(self, asDict(other)->items());
    PoolMark mark;
    if (JSValue keys = TRY(getOptionalAttr(other, ID(keys)))) {
        for (Iteration items = *Iteration::of(mark.returning(TRY(iter(mark.returning(TRY(call(keys)))))), true); JSValue key = TRY(items.next());)
            TRY(setItem(self, key, TRY(getItem(other, key))));
        return true;
    }
    JSValue items = TRY(getOptionalAttr(other, ID(items)));
    return addPairs(self, items ? mark.returning(call(items)) : other);
}
DEF(OrderedDict, update)(JSValue self, const Args& args)
{
    TRY(args.size() > 1 ? typeError("update() takes at most 1 positional argument (%zd given)", args.size()) : !args.size() || updateFrom(self, args[0]));
    return noneIf(!args.keywords || updateFrom(self, TRY(args.keywordsAsDict())));
}
INIT(OrderedDict)(JSValue self, const Args& args) { return args.size() > 1 ? typeError("expected at most 1 argument, got %zd", args.size()) : !!OrderedDict_update(self, args); }
static bool setOrdered(PyOrderedDict* self, JSValue key, ssize keyHash, JSValue value)
{
    TRY(self->set(key, keyHash, value));
    Maybe node = self->nodes->find(key, keyHash);
    if (PyException* error = node ? nullptr : takeError())
        return SUCCEEDS(self->pop(key, keyHash).value_or(None)) || keyError(key), chainError(error);
    if (!*node) {
        self->link(OrderNode::create(key, keyHash), self->root->previous);
        self->nodes->insertNew(key, keyHash, self->root->previous);
    }
    return true;
}
SLOT(OrderedDict, mp_ass_subscript)(PyOrderedDict* self, JSValue key, JSValue value)
{
    ssize keyHash = TRY(hash(key));
    return value ? setOrdered(self, key, keyHash, value) : TRY(self->popOrdered(key, keyHash)) || TRY(self->pop(key, keyHash)) || keyError(key);
}
SLOT(OrderedDict, tp_iter)(PyDict* self) { return iterate(self, OfKeys); }
SLOT(OrderedDict, tp_repr)(PyDict* self)
{
    ReprGuard guard(self);
    return !self->size() ? format("%s()", typeOf(self)->shortName()) : guard.isRecursive ? STR("...") : format("%s(%R)", typeOf(self)->shortName(), TRY(self->copy()));
}
SLOT(OrderedDict, tp_richcompare)(PyOrderedDict* self, JSValue value, CompareOp op)
{
    JSValue result = TRY(ty().dict->tp_richcompare(self, value, op));
    if (result != pyBool(op == EQ) || !isInstanceOf(value = identityOf(value), TYPE(OrderedDict)))
        return result;
    auto* other = as<PyOrderedDict>(value);
    size_t state = self->state, otherState = other->state;
    for (OrderNode *a = self->root->next, *b = other->root->next; a->key || b->key; a = a->next, b = b->next) {
        if (bool areEqual = a->key && b->key && TRY(equals(a->key, b->key)); TRY(self->checkState(state) && other->checkState(otherState)) && !areEqual)
            return pyBool(op == NE);
    }
    return result;
}
SLOT(OrderedDict, nb_inplace_or)(JSValue self, JSValue other) { return updateFrom(self, other) ? self : JSValue(); }
SLOT(OrderedDict, nb_or)(JSValue left, JSValue right)
{
    return isAnyDict(left) && isAnyDict(right) ? OrderedDict_nb_inplace_or(TRY(call(typeOf(isInstanceOf(left, TYPE(OrderedDict)) ? left : right), left)), right) : NotImplemented;
}
CLASSMETHOD(OrderedDict, fromkeys)(PyType* type, JSValue iterable, JSValue value) { return dictFromKeys(type, iterable, value); }
DEF(OrderedDict, __sizeof__)(PyOrderedDict* self) { return pyInt(self->reportedSize(self->table->hasOnlyStringKeys ? 16 : 24, 8) + self->size() * 32); }
DEF(OrderedDict, __reduce__)(JSValue self)
{
    JSValue state = TRY(objectGetState(self));
    return tupleOf(typeOf(self), emptyTuple(), state, None, TRY(iter(TRY(callMethod(self, ID(items))))));
}
DEF(OrderedDict, setdefault)(JSValue self, JSValue key, JSValue value) { return TRY(contains(self, key)) ? getItem(self, key) : setItem(self, key, value) ? value : JSValue(); }
DEF(OrderedDict, pop)(PyOrderedDict* self, JSValue key, JSValue fallback) { return TRY(self->popOrdered(key, TRY(hash(key)))) ?: fallback ?: raiseObject(ty().KeyError, key); }
DEF(OrderedDict, popitem)(PyOrderedDict* self, bool last)
{
    OrderNode* node = self->root->neighbor(last);
    return node->key ? tupleOf(node->key, TRY(TRY(self->popOrdered(node->key, node->hash)) ?: raiseObject(ty().KeyError, node->key))) : raise(ty().KeyError, "dictionary is empty");
}
DEF(OrderedDict, keys)(PyDict* self) { return PyDictView::create(TYPE(odict_keys), self); }
DEF(OrderedDict, values)(PyDict* self) { return PyDictView::create(TYPE(odict_values), self); }
DEF(OrderedDict, items)(PyDict* self) { return PyDictView::create(TYPE(odict_items), self); }
DEF(OrderedDict, clear)(PyOrderedDict* self) { return self->tryClear() ? self->reset(), None : JSValue(); }
DEF(OrderedDict, copy)(PyOrderedDict* self)
{
    JSValue result = TRY(call(typeOf(self)));
    size_t state = self->state;
    PoolMark mark;
    for (OrderNode* node = self->root->next; noted(node->key); node = node->next, mark.reset())
        TRY((typeOf(self)->spec ? setOrdered(as<PyOrderedDict>(result), node->key, node->hash, TRY(getItem(self, node->key))) : setItem(result, node->key, TRY(getItem(self, node->key)))) && self->checkState(state));
    return result;
}
DEF(OrderedDict, __reversed__)(PyDict* self) { return iterate(self, OfKeys | Reversed); }
DEF(OrderedDict, move_to_end)(PyOrderedDict* self, JSValue key, bool last)
{
    auto* node = as<OrderNode>(TRY((self->nodes->size() ? TRY(self->nodes->find(key, TRY(hash(key)))) : JSValue()) ?: raiseObject(ty().KeyError, key)));
    if (node != self->root->neighbor(last)) {
        self->unlink(node);
        self->link(node, last ? self->root->previous.get() : self->root.get());
    }
    return None;
}


PY_TYPE(tuplegetter, "collections._tuplegetter", PyTupleGetter, object)
MEMBER(tuplegetter, __doc__, doc, Writable)
NEW(tuplegetter, "(index, doc, /)")(PyType* type, ssize index, JSValue doc)
{
    auto* self = make<PyTupleGetter>(type);
    self->index = index;
    self->doc = doc;
    return self;
}
SLOT(tuplegetter, tp_descr_get)(PyTupleGetter* self, JSValue object, JSValue)
{
    if (!object || !isTuple(object))
        return unlessNone(object) ? typeError("descriptor for index '%zd' for tuple subclasses doesn't apply to '%s' object", self->index, object) : self;
    return isValidIndex(self->index, asTuple(object)->size()) ? asTuple(object)->at(self->index) : indexError("tuple index out of range");
}
SLOT(tuplegetter, tp_descr_set)(JSValue, JSValue, JSValue value) { return attributeError(value ? "can't set attribute" : "can't delete attribute"); }
SLOT(tuplegetter, tp_repr)(PyTupleGetter* self) { return format("_tuplegetter(%zd, %R)", self->index, self->doc); }
DEF(tuplegetter, __reduce__)(PyTupleGetter* self) { return tupleOf(typeOf(self), tupleOf(pyInt(self->index), orNone(self->doc))); }

PY_MODULE(collections, "_collections")(PyModule* module)
{
    for (PyType* type : { TYPE(deque), TYPE(defaultdict), TYPE(deque_iterator), TYPE(deque_reverse_iterator), TYPE(tuplegetter), TYPE(OrderedDict) })
        module->add(type);
    return true;
}
DEF(collections, _count_elements)(JSValue mapping, JSValue iterable)
{
    Iteration keys = *Iteration::of(iterable = TRY(iter(iterable)), true);
    bool isPlain = isDict(mapping) && typeOf(mapping)->lookup(ID(get)) == ty().dict->lookup(ID(get)) && typeOf(mapping)->lookup(ID(__setitem__)) == ty().dict->lookup(ID(__setitem__));
    JSValue get = isPlain ? None : TRY(getAttr(mapping, ID(get)));
    while (JSValue key = TRY(keys.next())) {
        if (ssize keyHash = isPlain ? TRY(hash(key)) : 0; isPlain)
            TRY(asDict(mapping)->set(key, keyHash, TRY(add(TRY(asDict(mapping)->find(key, keyHash)) ?: pyInt(0), pyInt(1)))));
        else if (JSValue count = TIDY(add(TRY(call(get, key, pyInt(0))), pyInt(1))); !count || !setItem(mapping, key, count))
            return letGoInOrder({ { iterable, key, count, get } }), JSValue();
    }
    return letGoInOrder({ { iterable, get } }), None;
}

// _queue

struct PySimpleQueue : PyDeque {
    PY_CELL(PySimpleQueue, PyDeque)
    void clearBeforeWeakRefs() { clear(); }
    Mutex isEmpty { true };
};
static JSValue emptyError() { return STATE(newExceptionType("_queue.Empty", { }, "Exception raised by Queue.get(block=0)/get_nowait().")); }
PY_TYPE(SimpleQueue, "_queue.SimpleQueue", PySimpleQueue, object)
NEW(SimpleQueue)(PyType* type) { return type->allocate(); }
DEF(SimpleQueue, empty)(PySimpleQueue* self) { return pyBool(!self->size); }
DEF(SimpleQueue, qsize)(PySimpleQueue* self) { return pyInt(self->size); }
DEF(SimpleQueue, __sizeof__)(PySimpleQueue* self) { return pyInt(72 + 8 * (self->ring ? self->ring->size : 8)); }
USE_METHOD(SimpleQueue, __class_getitem__, genericAliasMethod, Classmethod, OneArgument)
DEF(SimpleQueue, put_nowait)(PySimpleQueue* self, JSValue item) { return TRY(self->push(false, item)) && self->size == 1 ? self->isEmpty.unlock(), None : None; }
DEF(SimpleQueue, put)(PySimpleQueue* self, JSValue item, bool, JSValue) { return SimpleQueue_put_nowait(self, item); }
DEF(SimpleQueue, get)(PySimpleQueue* self, bool blocks, JSValue seconds)
{
    Nanoseconds timeout = !blocks || isNone(seconds) ? -blocks : TRY(timeFromSeconds(seconds, Round::Ceiling));
    TRY(timeout < 0 && !isNone(seconds) ? valueError("'timeout' must be a non-negative number") : self->size > 1 || (TRY(self->isEmpty.lock(timeout)) ? self->size == 1 || (self->isEmpty.unlock(), true) : raiseObject(emptyError())));
    return self->take(true);
}
DEF(SimpleQueue, get_nowait)(PySimpleQueue* self) { return SimpleQueue_get(self, false, None); }
PY_MODULE(queue, "_queue")(PyModule* module) { return module->add("Empty", emptyError()) && module->add(TYPE(SimpleQueue)); }

#include "PyCollections.inc"

} // namespace JSC::Py
