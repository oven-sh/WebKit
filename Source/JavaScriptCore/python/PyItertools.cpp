#include "config.h"
#include "Py.h"

namespace JSC::Py {

struct PyTool : PyObject {
    PY_CELL(PyTool, PyObject)
    PY_FIELDS(JSValue, function, JSValue, value, JSValue, iterator, JSValue, rest, PyTuple*, lent)
    static PyTool* create(PyType* type, JSValue iterable, JSValue function = { }, JSValue value = { }, ssize count = 0)
    {
        iterable = iterable ? TRY(iter(iterable)) : iterable;
        auto* self = allocateAs<PyTool>(type);
        self->iterator = iterable;
        self->function = function;
        self->value = value;
        self->count = count;
        return self;
    }
    JSValue finish()
    {
        iterator.clear();
        return { };
    }
    ssize count;
};

PY_TYPE(accumulate, "itertools.accumulate", PyTool, object)
NEW(accumulate)(PyType* type, JSValue iterable, JSValue function, JSValue initial) { return PyTool::create(type, iterable, unlessNone(function), unlessNone(initial), !isNone(initial)); }
SLOT(accumulate, tp_iternext)(PyTool* self)
{
    if (std::exchange(self->count, 0))
        return self->value;
    JSValue total = noted(self->value);
    PoolMark mark;
    JSValue item = TRY(rawNext(self->iterator));
    JSValue result = TRY(!total ? item : self->function ? call(self->function, total, item) : add(total, item));
    return self->value = mark.returning(result);
}

PY_TYPE(batched, "itertools.batched", PyTool, object)
NEW(batched)(PyType* type, JSValue iterable, ssize size, bool isStrict) { return size < 1 ? valueError("n must be at least one") : PyTool::create(type, iterable, { }, pyBool(isStrict), size); }
SLOT(batched, tp_iternext)(PyTool* self)
{
    JSValue iterator = TRY(noted(self->iterator));
    PyTuple* result = TRY(newTuple(self->count));
    for (ssize i = 0, mark = pool.size; i < result->size(); ++i, drainPool(mark)) {
        if (JSValue item = TRY_OR(return self->finish(), next(iterator)))
            result->set(i, item);
        else
            return i && (self->value == False || valueError("batched(): incomplete batch")) ? result->slice(0, i) : self->finish();
    }
    return result;
}

PY_TYPE(chain, "itertools.chain", PyTool, object)
NEW(chain)(PyType* type, Values iterables) { return PyTool::create(type, newTuple(iterables)); }
CLASSMETHOD(chain, from_iterable)(PyType* type, JSValue iterable) { return PyTool::create(type, iterable); }
SLOT(chain, tp_iternext)(PyTool* self)
{
    for (PoolMark mark; self->iterator; self->value.clear(), mark.finish()) {
        if (!self->value)
            self->value = OWN(TRY_OR(return self->finish(), TIDY(iter(TRY_OR(return self->finish(), rawNext(noted(self->iterator)))))));
        if (JSValue item = TRY(next(noted(self->value))))
            return item;
    }
    return { };
}

PY_TYPE(compress, "itertools.compress", PyTool, object)
NEW(compress)(PyType* type, JSValue data, JSValue selectors) { return PyTool::create(type, selectors, { }, TRY(iter(data))); }
SLOT(compress, tp_iternext)(PyTool* self)
{
    for (PoolMark mark;; mark.finish()) {
        if (JSValue item = TRY(rawNext(self->value)); TRY(isTrue(rawNext(self->iterator))))
            return item;
    }
}

// The number is in `function`, the step in `value`.
PY_TYPE(count, "itertools.count", PyTool, object)
static bool isOne(JSValue step) { return isInt(step) && exactInt(step) == pyInt(1); }
NEW(count)(PyType* type, JSValue start, JSValue step)
{
    TRY((isNumber(start) && isNumber(step)) || typeError("a number is required"));
    bool isPlain = isOne(step) && isInt(start) && int64IfFits(start);
    return PyTool::create(type, { }, isPlain ? exactInt(start) : start, step, isPlain);
}
SLOT(count, tp_iternext)(PyTool* self)
{
    TRY(checkTermination());
    JSValue result = noted(self->function);
    self->function = OWN(TRY(add(result, self->count ? pyInt(1) : self->value)));
    return result;
}
SLOT(count, tp_repr)(PyTool* self) { return format(isOne(self->value) ? "%s(%R)" : "%s(%R, %R)", typeOf(self)->shortName(), self->function, self->value); }

PY_TYPE(cycle, "itertools.cycle", PyTool, object)
NEW(cycle)(PyType* type, JSValue iterable) {
    PyTool* self = TRY(PyTool::create(type, iterable));
    return self->rest = newList(), self;
}
SLOT(cycle, tp_iternext)(PyTool* self)
{
    TRY(checkTermination());
    PyList* saved = asList(self->rest);
    if (JSValue item = self->iterator ? TRY(next(noted(self->iterator))) : JSValue())
        return saved->append(item) ? item : JSValue();
    self->finish();
    return saved->at(self->count++ % TRY(saved->size()));
}

PY_TYPE(dropwhile, "itertools.dropwhile", PyTool, object)
NEW(dropwhile)(PyType* type, JSValue function, JSValue iterable) { return PyTool::create(type, iterable, function); }
SLOT(dropwhile, tp_iternext)(PyTool* self)
{
    for (PoolMark mark;; mark.finish()) {
        if (JSValue item = TRY(rawNext(self->iterator)); self->count || (self->count = !TRY(isTrue(call(self->function, item)))))
            return item;
    }
}

PY_TYPE(takewhile, "itertools.takewhile", PyTool, object)
SHARE(takewhile, dropwhile, __new__)
SLOT(takewhile, tp_iternext)(PyTool* self)
{
    JSValue item = TRY(self->count ? JSValue() : rawNext(self->iterator));
    return (self->count = !TRY(isTrue(call(self->function, item)))) ? JSValue() : item;
}

PY_TYPE(filterfalse, "itertools.filterfalse", PyTool, object)
SHARE(filterfalse, dropwhile, __new__)
SLOT(filterfalse, tp_iternext)(PyTool* self)
{
    for (PoolMark mark;; mark.finish()) {
        if (JSValue item = TRY(rawNext(self->iterator)); !TRY(satisfies(self->function, item)))
            return item;
    }
}

PY_TYPE(starmap, "itertools.starmap", PyTool, object)
SHARE(starmap, dropwhile, __new__)
SLOT(starmap, tp_iternext)(PyTool* self)
{
    PoolMark mark;
    JSValue item = TRY(rawNext(self->iterator)), arguments = TRY(toTuple(item));
    return ensureStillAliveHere(item), apply(self->function, asTuple(mark.returning(arguments))->span(), nullptr);
}

PY_TYPE(pairwise, "itertools.pairwise", PyTool, object)
NEW(pairwise)(PyType* type, JSValue iterable) { return PyTool::create(type, iterable); }
SLOT(pairwise, tp_iternext)(PyTool* self)
{
    if (self->iterator && !self->rest && !SUCCEEDS(self->rest = rawNext(noted(self->iterator))))
        return self->finish();
    JSValue iterator = TRY_OR(return (self->rest.clear(), JSValue()), self->iterator.get()), first = noted(self->rest), second = TIDY(rawNext(noted(iterator)));
    JSValue result = recyclePair(self->lent, first, TRY_OR(return (self->finish(), settle(), self->rest.clear(), forget(first), settle(), second), second));
    return self->rest = second, result;
}

PY_TYPE(repeat, "itertools.repeat", PyTool, object)
NEW(repeat, "(object, times=<unrepresentable>)")(PyType* type, JSValue object, Opt<ssize> times) { return PyTool::create(type, { }, { }, object, times ? std::max<ssize>(*times, 0) : -1); }
SLOT(repeat, tp_iternext)(PyTool* self)
{
    TRY(checkTermination());
    self->count -= TRY(self->count) > 0;
    return self->value;
}
SLOT(repeat, tp_repr)(PyTool* self) { return format(self->count < 0 ? "%s(%R)" : "%s(%R, %zd)", typeOf(self)->shortName(), self->value, self->count); }
DEF(repeat, __length_hint__)(PyTool* self) { return self->count < 0 ? typeError("len() of unsized object") : pyInt(self->count); }

PY_TYPE(zip_longest, "itertools.zip_longest", PyTool, object)
NEW(zip_longest)(PyType* type, const Args& args)
{
    JSValue filler = args.keyword(ID(fillvalue));
    TRY(args.keywordCount() == !!filler || typeError("zip_longest() got an unexpected keyword argument"));
    PyTuple* iterators = newTuple(args.size());
    for (ssize i = 0; i < args.size(); ++i)
        iterators->set(i, TRY(iter(args[i])));
    return PyTool::create(type, { }, iterators, orNone(filler), args.size());
}
SLOT(zip_longest, tp_iternext)(PyTool* self)
{
    TRY(self->count);
    PyTuple* iterators = asTuple(self->function);
    return recycleFor(self->lent, iterators->size(), [&](ssize i) -> JSValue {
        JSValue item = iterators->at(i) ? TIDY(next(noted(iterators->at(i)))).value_or(JSValue()) : self->value;
        if (!item) {
            TRY(self->count = hasError() ? 0 : self->count - 1);
            iterators->set(i, { }), settle();
        }
        return item ?: self->value;
    });
}

struct PyISlice : PyTool {
    PY_CELL(PyISlice, PyTool)
    ssize next;
    ssize stop;
    ssize step;
};
PY_TYPE(islice, "itertools.islice", PyISlice, object)
NEW(islice, "(iterable, start, stop=<unrepresentable>, step=None, /)")(PyType* type, JSValue iterable, JSValue startValue, JSValue stopValue, JSValue stepValue)
{
    auto number = [](JSValue value, ssize fallback) -> ssize { return isNone(value) ? fallback : TRY_OR(return (clearError(), -1), toSize(value, ty().OverflowError)); };
    ssize start = stopValue ? number(startValue, 0) : 0, stop = number(stopValue = stopValue ?: startValue, -1);
    if (stop == -1 && !isNone(stopValue))
        return valueError("Stop argument for islice() must be None or an integer: 0 <= x <= sys.maxsize.");
    if (start < 0 || stop < -1)
        return valueError("Indices for islice() must be None or an integer: 0 <= x <= sys.maxsize.");
    ssize step = number(stepValue, 1);
    auto* self = static_cast<PyISlice*>(TRY(step < 1 ? valueError("Step for islice() must be a positive integer or None.") : PyTool::create(type, iterable)));
    self->next = start;
    self->stop = stop;
    self->step = step;
    return self;
}
SLOT(islice, tp_iternext)(PyISlice* self)
{
    JSValue iterator = TRY(noted(self->iterator));
    for (PoolMark mark; self->count < self->next; ++self->count, mark.finish())
        TRY_OR(return self->finish(), !!rawNext(iterator));
    JSValue item = TRY_OR(return self->finish(), self->stop != -1 && self->count >= self->stop ? JSValue() : rawNext(iterator));
    ++self->count;
    if (__builtin_add_overflow(self->next, self->step, &self->next) || (self->stop != -1 && self->next > self->stop))
        self->next = self->stop;
    return item;
}

struct PyGroupBy : PyTool {
    PY_CELL(PyGroupBy, PyTool)
    PY_FIELDS(JSValue, key, JSValue, targetKey, Unowned<PyTool*>, grouper)
    void visitAllReferences(ReferenceVisitor& visitor) { visitor.properties(this), visitor(iterator, function, targetKey, key, value); }
    static PyType* pythonType();
    bool step()
    {
        PoolScope scope;
        JSValue item = TRY(rawNext(iterator));
        key = isNone(function) ? item : TRY(call(function, item));
        return !!(value = item);
    }
};
PY_TYPE(groupby, "itertools.groupby", PyGroupBy, object)
PY_TYPE(_grouper, "itertools._grouper", PyTool, object)
PyType* PyGroupBy::pythonType() { return TYPE(groupby); }
NEW(_grouper, "(parent, tgtkey, /)")(PyType* type, PyGroupBy* parent, JSValue key) { return parent->grouper = PyTool::create(type, { }, parent, key); }
SLOT(_grouper, tp_iternext)(PyTool* self)
{
    auto* parent = as<PyGroupBy>(self->function);
    TRY(parent->grouper == self && (parent->value || parent->step()) && TRY(equals(self->value, parent->key)));
    parent->key.clear();
    return parent->value.take();
}
NEW(groupby)(PyType* type, JSValue iterable, JSValue key) { return PyTool::create(type, iterable, key); }
SLOT(groupby, tp_iternext)(PyGroupBy* self)
{
    self->grouper.clear();
    while (!self->key || (self->targetKey && TRY(equals(self->targetKey, self->key))))
        TRY(self->step());
    return tupleOf(self->targetKey = TRY(self->key.get()), _grouper___new__(TYPE(_grouper), self, self->key));
}

// The values that have been read are in `value`, from the end, the iterator is in `function`, the next link in `rest`, and `count` is negative while reading.
PY_TYPE(_tee_dataobject, "itertools._tee_dataobject", PyTool, object)
constexpr ssize valuesPerLink = 57;
NEW(_tee_dataobject, "(iterable, values, next, /)")(PyType* type, JSValue iterator, PyList* values, JSValue next)
{
    TRY((values->size() <= valuesPerLink && (isNone(next) || (values->size() == valuesPerLink && isExactly(next, type)))) || valueError("Invalid arguments"));
    PyTuple* items = newTuple(valuesPerLink);
    std::ranges::reverse_copy(values->span(), items->data() + valuesPerLink - values->size());
    retainAll(items->span());
    PyTool* self = PyTool::create(type, { }, iterator, items, values->size());
    return self->rest = unlessNone(next), self;
}
static JSValue newLink(JSValue iterator) { return _tee_dataobject___new__(TYPE(_tee_dataobject), iterator, newList(), None); }
PY_TYPE(_tee, "itertools._tee", PyTool, object)
DEF(_tee, __copy__)(PyTool* self) { return PyTool::create(typeOf(self), { }, { }, self->value, self->count); }
NEW(_tee)(PyType* type, JSValue iterable) { return isExactly(iterable = TRY(iter(iterable)), type) ? _tee___copy__(as<PyTool>(iterable)) : PyTool::create(type, { }, { }, newLink(iterable)); }
SLOT(_tee, tp_iternext)(PyTool* self)
{
    if (auto* full = as<PyTool>(self->value); self->count == valuesPerLink)
        self->count = !SUCCEEDS(self->value = full->rest = full->rest.get() ?: newLink(full->function));
    auto* link = as<PyTool>(noted(self->value));
    TRY(self->count != ~link->count || runtimeError("cannot re-enter the tee iterator"));
    if (self->count == link->count)
        asTuple(link->value)->set(valuesPerLink - 1 - self->count, TRY((SetForScope(link->count, ~link->count), next(link->function).value_or(JSValue())))), ++link->count;
    return asTuple(link->value)->at(valuesPerLink - ++self->count);
}

struct PySelection : PyObject {
    PY_CELL(PySelection, PyObject)
    PY_FIELDS(PyTuple*, pool, PyTuple*, last, PyBytes*, storage)
    static PySelection* create(PyType* type, PyTuple* pool, ssize size, ssize indexCount, bool isEmpty, const auto& initialIndex)
    {
        auto* self = make<PySelection>(type);
        self->pool = pool;
        self->storage = TRY(indexCount < ssizeMax / 8 ? newBytes(indexCount * 8) : memoryError());
        for (ssize i = 0; i < indexCount; ++i)
            self->indices()[i] = initialIndex(i);
        self->size = size;
        self->isFinished = isEmpty;
        return self;
    }
    ssize* indices() { return reinterpret_cast<ssize*>(storage->data()); }
    // `advance` is tried at each position from the last.
    JSValue next(bool hasManyPools, const auto& advance)
    {
        ssize position = size - 1;
        while (hasStarted && !isFinished && position >= 0 && !advance(indices(), position, pool->size()))
            --position;
        TRY(!isFinished && (!(isFinished = std::exchange(hasStarted, true) && position < 0) || hasManyPools));
        PyTuple* result = TRY(recycle(last, size));
        for (ssize i = 0; i < size; ++i)
            result->set(i, (hasManyPools ? asTuple(pool->at(i)) : pool.get())->at(indices()[i]));
        return last = result, isFinished ? nullptr : result;
    }
    ssize size;
    bool isFinished;
    bool hasStarted { false };
};

PY_TYPE(product, "itertools.product", PySelection, object)
NEW(product, "ParseKeywords:(*iterables, repeat=1)")(PyType* type, Values iterables, ssize times)
{
    if (times < 0 || (times && std::ssize(iterables) > ssizeMax / 8 / times))
        return times < 0 ? valueError("repeat argument cannot be negative") : overflowError("repeat argument too large");
    PyTuple* pools = TRY(newTuple(iterables.size() * times));
    for (ssize i = 0; i < pools->size(); ++i)
        pools->set(i, i < std::ssize(iterables) ? TRY(toTuple(iterables[i])) : pools->at(i - iterables.size()));
    return PySelection::create(type, pools, pools->size(), pools->size(), std::ranges::contains(*pools, JSValue(emptyTuple())), [](ssize) { return 0; });
}
SLOT(product, tp_iternext)(PySelection* self) { return self->next(true, [&](ssize* indices, ssize i, ssize) { return ++indices[i] %= asTuple(self->pool->at(i))->size(); }); }
DEF(product, __sizeof__)(PySelection* self) { return pyInt(typeOf(self)->basicSize + self->storage->size()); }

PY_TYPE(combinations, "itertools.combinations", PySelection, object)
SHARE(combinations, product, __sizeof__)
NEW(combinations)(PyType* type, JSValue iterable, NonNegative size)
{
    PyTuple* pool = TRY(toTuple(iterable));
    return PySelection::create(type, pool, size, size, size > pool->size(), std::identity());
}
SLOT(combinations, tp_iternext)(PySelection* self)
{
    return self->next(false, [&](ssize* indices, ssize i, ssize n) { return indices[i] != i + n - self->size && (std::iota(indices + i, indices + self->size, indices[i] + 1), true); });
}

PY_TYPE(combinations_with_replacement, "itertools.combinations_with_replacement", PySelection, object)
SHARE(combinations_with_replacement, product, __sizeof__)
NEW(combinations_with_replacement)(PyType* type, JSValue iterable, NonNegative size)
{
    PyTuple* pool = TRY(toTuple(iterable));
    return PySelection::create(type, pool, size, size, size && !pool->size(), [](ssize) { return 0; });
}
SLOT(combinations_with_replacement, tp_iternext)(PySelection* self)
{
    return self->next(false, [&](ssize* indices, ssize i, ssize n) { return indices[i] != n - 1 && (std::fill(indices + i, indices + self->size, indices[i] + 1), true); });
}

PY_TYPE(permutations, "itertools.permutations", PySelection, object)
SHARE(permutations, product, __sizeof__)
NEW(permutations)(PyType* type, JSValue iterable, JSValue length)
{
    PyTuple* pool = TRY(toTuple(iterable));
    ssize n = pool->size(), size = isNone(length) ? n : TRY(isInt(length) ? intToSize(length) : typeError("Expected int as r"));
    return size < 0 ? valueError("r must be non-negative") : PySelection::create(type, pool, size, n + std::min(size, ssizeMax / 2), size > n, [&](ssize i) { return i < n ? i : 2 * n - i; });
}
SLOT(permutations, tp_iternext)(PySelection* self)
{
    return self->next(false, [&](ssize* indices, ssize i, ssize n) {
        if (ssize cycle = --indices[n + i])
            return std::swap(indices[i], indices[n - cycle]), true;
        std::rotate(indices + i, indices + i + 1, indices + n);
        return !(indices[n + i] = n - i);
    });
}

PY_MODULE(itertools, "itertools")(PyModule* module)
{
    for (PyType* type : { TYPE(accumulate), TYPE(batched), TYPE(chain), TYPE(combinations), TYPE(compress), TYPE(count), TYPE(combinations_with_replacement), TYPE(cycle), TYPE(dropwhile), TYPE(filterfalse), TYPE(groupby),
        TYPE(_grouper), TYPE(islice), TYPE(pairwise), TYPE(permutations), TYPE(product), TYPE(repeat), TYPE(starmap), TYPE(takewhile), TYPE(_tee), TYPE(_tee_dataobject), TYPE(zip_longest) })
        module->add(type);
    return true;
}
DEF(itertools, tee)(JSValue iterable, NonNegative count)
{
    PyTuple* result = TRY(newTuple(count));
    for (ssize i = 0; i < count; ++i)
        result->set(i, iterable = TRY(_tee___new__(TYPE(_tee), TRY(iter(iterable)))));
    return result;
}

#include "PyItertools.inc"

} // namespace JSC::Py
