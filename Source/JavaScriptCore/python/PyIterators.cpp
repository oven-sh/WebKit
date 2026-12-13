#include "config.h"
#include "PyCode.h"

namespace JSC::Py {

PY_TYPE(ellipsis, "ellipsis", PyStandIn, object)
NEW(ellipsis)(PyType*, const Args& args) { return args.isEmpty() ? ellipsis() : typeError("EllipsisType takes no arguments"); }
SLOT(ellipsis, tp_repr)(JSValue) { return ID(Ellipsis); }
DEF(ellipsis, __reduce__)(JSValue) { return ID(Ellipsis); }

// slice

PySlice* newSlice(JSValue start, JSValue stop, JSValue step)
{
    auto* slice = make<PySlice>(ty().slice);
    initialize(slice->start, orNone(start), slice->stop, orNone(stop), slice->step, orNone(step));
    return slice->start->isCell() || slice->stop->isCell() || slice->step->isCell() ? slice : neverCount(slice);
}

std::optional<PySlice::Range> PySlice::unpack()
{
    ssize stride = 1;
    TRY(toSliceIndex(step, stride));
    if (!stride)
        return valueError("slice step cannot be zero");
    Range range { stride < 0 ? ssizeMax : 0, stride < 0 ? ssizeMin : ssizeMax, std::max(stride, -ssizeMax) };
    TRY(toSliceIndex(start, range.start) && toSliceIndex(stop, range.stop));
    return range;
}

ssize PySlice::Range::adjust(ssize length)
{
    for (ssize* index : { &start, &stop })
        *index = *index < 0 ? std::max<ssize>(*index + length, -(step < 0)) : std::min(*index, length - (step < 0));
    ssize distance = step < 0 ? start - stop : stop - start;
    return distance <= 0 ? 0 : std::abs(step) == 1 ? distance : (distance - 1) / std::abs(step) + 1;
}

static JSValue clampInt(JSValue value, JSValue min, JSValue max) { return compareInts(value, min) < 0 ? min : compareInts(value, max) > 0 ? max : value; }

bool PySlice::indices(JSValue length, JSValue& first, JSValue& last, JSValue& stride)
{
    auto evaluate = [](JSValue index) { return hasIndex(index) ? toIndex(index) : typeError("slice indices must be integers or None or have an __index__ method"); };
    if (!intSign(stride = isNone(step) ? jsNumber(1) : TRY(evaluate(step))))
        return valueError("slice step cannot be zero");
    bool isBackward = intSign(stride) < 0;
    JSValue lower = jsNumber(-isBackward);
    JSValue upper = TRY(add(length, lower));
    auto clip = [&](JSValue index, bool defaultsToUpper) -> JSValue {
        if (isNone(index))
            return defaultsToUpper ? upper : lower;
        index = TRY(evaluate(index));
        return clampInt(intSign(index) < 0 ? TRY(add(index, length)) : index, lower, upper);
    };
    return (first = clip(start, isBackward)) && (last = clip(stop, !isBackward));
}

static PyTuple* partsOf(auto* self) { return tupleOf(self->start, self->stop, self->step); }

PY_TYPE(slice, "slice", PySlice, object)
MEMBER(slice, start, start)
MEMBER(slice, stop, stop)
MEMBER(slice, step, step)
NEW(slice)(PyType*, const Args& args) { return !unpackArgs("slice", args, 1, 3) ? nullptr : args.size() == 1 ? newSlice(None, args[0]) : newSlice(args[0], args[1], args.get(2)); }
SLOT(slice, tp_repr)(PySlice* self) { return format("slice(%R, %R, %R)", self->start, self->stop, self->step); }
SLOT(slice, tp_richcompare)(PySlice* self, JSValue other, CompareOp op) { return isSlice(other) ? richCompare(partsOf(self), partsOf(as<PySlice>(other)), op) : NotImplemented; }
SLOT(slice, tp_hash)(PySlice* self)
{
    TRY(checkStack(" while hashing a slice"));
    HashAccumulator accumulator;
    for (JSValue part : *partsOf(self))
        accumulator.add(TRY(hash(part)));
    return accumulator.finish();
}
DEF(slice, __reduce__)(PySlice* self) { return tupleOf(typeOf(self), partsOf(self)); }
DEF(slice, indices, "($self, length, /)")(PySlice* self, JSValue length)
{
    if (intSign(length = TRY(toIndex(length))) < 0)
        return valueError("length should not be negative");
    JSValue start, stop, step;
    TRY_KEEPING(self->indices(length, start, stop, step));
    return tupleOf(start, stop, step);
}

// range

JSValue newRange(JSValue start, JSValue stop, JSValue step)
{
    auto* range = make<PyRange>(ty().range);
    range->start = TRY(start);
    range->stop = TRY(stop);
    range->step = TRY(step);
    if (compareInts(stop, start) != intSign(step))
        range->length = jsNumber(0);
    else if (start.isInt32() && stop.isInt32() && step.isInt32())
        range->length = pyInt((static_cast<int64_t>(stop.asInt32()) - start.asInt32() - intSign(step)) / step.asInt32() + 1);
    else
        range->length = TRY(negative(TRY(floorDivide(TRY(subtract(start, stop)), step))));
    if (int64_t end; start.isInt32() && step.isInt32() && range->length->isInt32() && std::in_range<int32_t>(end = start.asInt32() + static_cast<int64_t>(step.asInt32()) * range->length->asInt32()))
        range->end = pyInt(end);
    return range;
}

static JSValue itemOf(PyRange* self, JSValue index) { return add(self->start, TRY(multiply(index, self->step))); }
static bool isPlainInt(JSValue value) { return isExactInt(value) || value.isBoolean(); }
static PyTuple* essenceOf(PyRange* self) { return tupleOf(self->length, self->length == jsNumber(0) ? None : self->start.get(), compareInts(self->length, jsNumber(1)) <= 0 ? None : self->step.get()); }

static Truth containsInt(PyRange* self, JSValue value)
{
    int sign = intSign(self->step);
    return compareInts(self->start, value) != sign && compareInts(self->stop, value) == sign && !intSign(TRY(remainder(TRY(subtract(value, self->start)), self->step)));
}

// The iterators leave `stop` alone.
PY_TYPE(range_iterator, "range_iterator", PyRangeIterator, object)
PY_TYPE(longrange_iterator, "longrange_iterator", PyRangeIterator, object)

static JSValue newRangeIterator(PyRange* range, JSValue start, JSValue step, JSValue limit)
{
    bool isShort = std::ranges::all_of(std::array<JSValue, 6> { range->start, range->stop, range->step, range->length, step, limit }, [](JSValue value) { return value.isInt32() || int64IfFits(value); });
    auto* iterator = make<PyRangeIterator>(isShort ? TYPE(range_iterator) : TYPE(longrange_iterator));
    iterator->start = start;
    iterator->step = step;
    iterator->length = range->length;
    return iterator;
}

static JSValue skip(PyRange* self, JSValue count)
{
    JSValue result = self->start;
    self->start = TRY(itemOf(self, count));
    self->length = TRY(subtract(self->length, count));
    return result;
}

SLOT(range_iterator, tp_iternext)(PyRange* self)
{
    JSValue result = self->start;
    if (self->length == jsNumber(0) || !result.isInt32() || !self->step->isInt32() || !self->length->isInt32())
        return self->length == jsNumber(0) ? JSValue() : skip(self, jsNumber(1));
    self->start = pyInt(static_cast<int64_t>(result.asInt32()) + self->step->asInt32());
    self->length = jsNumber(self->length->asInt32() - 1);
    return result;
}
DEF(range_iterator, __length_hint__)(PyRange* self) { return self->length; }
DEF(range_iterator, __reduce__)(PyRange* self) { return tupleOf(TRY(builtin(ID(iter))), tupleOf(TRY(newRange(self->start, itemOf(self, self->length), self->step))), None); }
DEF(range_iterator, __setstate__)(PyRange* self, JSValue state) { return noneIf(!!skip(self, clampInt(pyInt(TRY(toInt64(state))), jsNumber(0), self->length))); }
SHARE(longrange_iterator, range_iterator, tp_iternext, __length_hint__, __reduce__)
DEF(longrange_iterator, __setstate__)(PyRange* self, JSValue state) { return isExactInt(state) ? noneIf(!!skip(self, clampInt(state, jsNumber(0), self->length))) : typeError("state must be an int, not %T", state); }

PY_TYPE(range, "range", PyRange, object)
MEMBER(range, start, start)
MEMBER(range, stop, stop)
MEMBER(range, step, step)
NEW(range)(PyType*, const Args& args)
{
    TRY(unpackArgs("range", args, 1, 3));
    JSValue first = TRY(toIndex(args[0]));
    if (args.size() == 1)
        return newRange(jsNumber(0), first, jsNumber(1));
    JSValue stop = TRY(toIndex(args[1]));
    JSValue step = args.size() == 3 ? TRY(toIndex(args[2])) : jsNumber(1);
    return intSign(step) ? newRange(first, stop, step) : valueError("range() arg 3 must not be zero");
}
USE_SLOT(range, tp_vectorcall, range___new__)
SLOT(range, tp_repr)(PyRange* self) { return format(self->step == jsNumber(1) ? "range(%R, %R)" : "range(%R, %R, %R)", self->start, self->stop, self->step); }
SLOT(range, tp_hash)(PyRange* self) { return hash(essenceOf(self)); }
SLOT(range, tp_richcompare)(PyRange* self, JSValue other, CompareOp op) { return isExactly(other, ty().range) && (op == EQ || op == NE) ? richCompare(essenceOf(self), essenceOf(as<PyRange>(other)), op) : NotImplemented; }
SLOT(range, tp_iter)(PyRange* self) { return newRangeIterator(self, self->start, self->step, intSign(self->length) ? TRY(add(self->stop, TRY(subtract(self->step, jsNumber(intSign(self->step)))))) : self->stop); }
SLOT(range, nb_bool)(PyRange* self) { return !!intSign(self->length); }
SLOT(range, sq_length)(PyRange* self) { return intToSize(self->length); }
USE_SLOT(range, mp_length, range_sq_length)
SLOT(range, sq_contains)(PyRange* self, JSValue value) { return isPlainInt(value) ? containsInt(self, value) : !!TRY(iterSearch(self, value, Search::Contains)); }
SLOT(range, mp_subscript)(PyRange* self, JSValue key)
{
    if (isSlice(key)) {
        JSValue start, stop, step;
        TRY_KEEPING(as<PySlice>(key)->indices(self->length, start, stop, step));
        return newRange(itemOf(self, start), itemOf(self, stop), multiply(self->step, step));
    }
    if (!hasIndex(key))
        return typeError("range indices must be integers or slices, not %.200s", key);
    if (intSign(key = TRY(toIndex(key))) < 0)
        key = TRY(add(self->length, key));
    return intSign(key) >= 0 && compareInts(key, self->length) < 0 ? itemOf(self, key) : indexError("range object index out of range");
}
SLOT(range, sq_item)(PyRange* self, ssize i) { return range_mp_subscript(self, pyInt(i)); }
DEF(range, __reversed__)(PyRange* self) { return newRangeIterator(self, TRY(itemOf(self, TRY(subtract(self->length, jsNumber(1))))), TRY(negative(self->step)), TRY(subtract(self->start, self->step))); }
DEF(range, __reduce__)(PyRange* self) { return tupleOf(typeOf(self), partsOf(self)); }
DEF(range, count)(PyRange* self, JSValue value) { return isPlainInt(value) ? pyInt(TRY(containsInt(self, value))) : pyInt(iterSearch(self, value, Search::Count)); }
DEF(range, index)(PyRange* self, JSValue value)
{
    if (!isPlainInt(value))
        return pyInt(iterSearch(self, value, Search::Index));
    return TRY(containsInt(self, value)) ? floorDivide(TRY(subtract(value, self->start)), self->step) : valueError("range.index(x): x not in range");
}

// Iterators

PY_TYPE(iterator, "iterator", PyIndexIterator, object)
JSValue newSequenceIterator(JSValue sequence) { return PyIndexIterator::create(TYPE(iterator), sequence); }
SLOT(iterator, tp_iternext)(PyIndexIterator* self)
{
    TRY(!!self->sequence.get());
    if (self->index == ssizeMax)
        return overflowError("iter index too large");
    JSValue result = sequenceItem(self->sequence, self->index);
    self->index += !!result;
    return !result && (swallow(ty().IndexError) || swallow(ty().StopIteration)) ? self->finish() : result;
}
DEF(iterator, __length_hint__)(PyIndexIterator* self)
{
    if (self->sequence && !typeOf(self->sequence)->sq_length && !typeOf(self->sequence)->mp_length)
        return NotImplemented;
    return pyInt(self->sequence ? std::max<ssize>(TRY(sequenceLength(self->sequence)) - self->index, 0) : 0);
}
DEF(iterator, __reduce__)(PyIndexIterator* self) { return self->reduce(ID(iter), emptyTuple()); }
DEF(iterator, __setstate__)(PyIndexIterator* self, JSValue state) { return self->setState(state, 0, [] { return ssizeMax; }); }

struct PyPair : PyObject {
    PY_CELL(PyPair, PyObject)
    PY_FIELDS(JSValue, first, JSValue, second)
    static JSValue create(PyType* type, JSValue first, JSValue second)
    {
        auto* result = make<PyPair>(type);
        result->first = first;
        result->second = second;
        return result;
    }
};

PY_TYPE(callable_iterator, "callable_iterator", PyPair, object)
JSValue newCallIterator(JSValue callable, JSValue sentinel) { return PyPair::create(TYPE(callable_iterator), callable, sentinel); }
SLOT(callable_iterator, tp_iternext)(PyPair* self)
{
    JSValue result = call(TRY(self->first.get()));
    if (result ? self->second && !TRY(equals(self->second, result)) : !swallow(ty().StopIteration))
        return result;
    self->first.clear();
    self->second.clear();
    return { };
}
DEF(callable_iterator, __reduce__)(PyPair* self)
{
    JSValue function = TRY(builtin(ID(iter)));
    return tupleOf(function, self->first ? tupleOf(self->first, self->second) : tupleOf(emptyTuple()));
}

PY_TYPE(anext_awaitable, "anext_awaitable", PyPair, object)
JSValue newAnextAwaitable(JSValue awaitable, JSValue defaultValue) { return PyPair::create(TYPE(anext_awaitable), awaitable, defaultValue); }
static JSValue forward(PyPair* self, JSString* method, const Args& args)
{
    JSValue iterator = TRY(awaitableIterator(self->first));
    if (!typeOf(iterator)->tp_iternext)
        iterator = TRY(typeOf(iterator)->am_await(iterator));
    JSValue result = method ? applyMethod(iterator, method, args, true) : rawNext(iterator);
    return !result && swallow(ty().StopAsyncIteration) ? restoreError(call(ty().StopIteration, self->second)) : result;
}
USE_SLOT(anext_awaitable, am_await, selfIter)
SLOT(anext_awaitable, tp_iternext)(PyPair* self) { return forward(self, nullptr, { }); }
DEF(anext_awaitable, send)(PyPair* self, JSValue value) { return forward(self, ID(send), isTuple(value) ? asTuple(value)->span() : Values { &value, 1 }); }
DEF(anext_awaitable, throw, "($self, /, *args)")(PyPair* self, Values args) { return forward(self, ID(throw), args); }
DEF(anext_awaitable, close)(PyPair* self) { return forward(self, ID(close), { }); }

PY_TYPE(enumerate, "enumerate", PyEnumerate, object)
NEW(enumerate)(PyType* type, JSValue iterable, JSValue start)
{
    auto* self = make<PyEnumerate>(type);
    self->count = TRY(toIndex(start));
    self->position = isPlainSequence(iterable) ? jsNumber(0) : JSValue();
    self->source = self->position ? iterable : TRY(iter(iterable));
    self->lent = newTupleToLend(2);
    return self;
}
SLOT(enumerate, tp_vectorcall)(PyType* type, const Args& args)
{
    ssize total = args.size() + args.keywordCount();
    if (total != 1 && total != 2)
        return args.size() ? typeError("enumerate() takes at most 2 arguments (%zd given)", total) : typeError("enumerate() missing required argument 'iterable'");
    bool isSwapped = args.keywordCount() == 2 && equalStrings(args.keywordName(0), "start");
    for (ssize i = 0; i < args.keywordCount(); ++i) {
        if (!equalStrings(args.keywordName(i), args.size() + i == isSwapped ? "iterable" : "start"))
            return typeError("'%S' is an invalid keyword argument for enumerate()", args.keywordName(i));
    }
    return enumerate___new__(type, args.values[isSwapped], total == 2 ? args.values[!isSwapped] : jsNumber(0));
}
SLOT(enumerate, tp_iternext)(PyEnumerate* self)
{
    JSValue item = self->position ? itemOfPlainSequence(self->source, self->position->asInt32()) : rawNext(TRY(self->source.get()));
    if (!item && self->position)
        self->position = jsNumber(self->position->asInt32() | INT32_MIN), self->source = spent(self->source);
    if (TRY(item) && self->position)
        self->position = jsNumber(self->position->asInt32() + 1);
    JSValue count = self->count;
    self->count = TRY(add(count, jsNumber(1)));
    return recyclePair(self->lent, count, item);
}
DEF(enumerate, __reduce__)(PyEnumerate* self)
{
    if (JSValue position = self->position.take())
        self->source = iteratorOfPlainSequence(self->source, position.asInt32());
    return tupleOf(typeOf(self), tupleOf(self->source, self->count));
}

extern TypeSpec list_iterator_spec, tuple_iterator_spec, list_reverseiterator_spec, dict_keyiterator_spec, dict_valueiterator_spec, dict_itemiterator_spec, zip_spec, set_iterator_spec, str_iterator_spec,
    str_ascii_iterator_spec, bytes_iterator_spec, bytearray_iterator_spec, arrayiterator_spec;
Shape shapeOf(JSValue value)
{
    using enum Shape;
    switch (value.isCell() ? value.asCell()->type() : CellType) {
    case ArrayType: return isExactList(value) ? List : Other;
    case PyTupleType: return Tuple;
    case StringType: return Shape::Str;
    case PyRangeType: return as<PyRange>(value)->end ? Range : Other;
    case PyObjectType: break;
    default: return Other;
    }
    static constexpr const TypeSpec* specs[] = { &list_iterator_spec, &tuple_iterator_spec, &list_reverseiterator_spec, &range_iterator_spec, &dict_keyiterator_spec, &dict_valueiterator_spec, &dict_itemiterator_spec,
        &enumerate_spec, &zip_spec, &set_iterator_spec, &str_iterator_spec, &str_ascii_iterator_spec, &bytes_iterator_spec, &bytearray_iterator_spec, &arrayiterator_spec };
    size_t index = std::ranges::find(specs, typeOf(value)->spec) - specs;
    Shape result = index == std::size(specs) || typeOf(value)->slotsFollowDict ? Other : std::min(static_cast<Shape>(index + static_cast<int>(ListIterator)), Atomic);
    if (result != Enumerate && result != Zip)
        return result;
    if (JSValue position = as<PyEnumerate>(value)->position)
        return result == Zip && position.asInt32() < 0 ? Other : result;
    return result == Enumerate && shapeOf(as<PyEnumerate>(value)->source) != Other ? Atomic : Other;
}

JSValue itemOfPlainSequence(JSValue sequence, int position)
{
    TRY(position >= 0);
    if (sequence.isString()) {
        Str text(sequence);
        return position < text.size() ? characterStr(text[position]) : nullptr;
    }
    if (auto* range = as<PyRange>(sequence); range->type() == PyRangeType)
        return position < range->length->asInt32() ? pyInt(range->start->asInt32() + static_cast<int64_t>(position) * range->step->asInt32()) : JSValue();
    return position < FastSequence(sequence).size() ? FastSequence(sequence)[position] : JSValue();
}

JSValue iteratorOfPlainSequence(JSValue sequence, int position)
{
    JSValue iterator = iter(sequence);
    SUCCEEDS(callMethod(iterator, ID(__setstate__), jsNumber(position & INT32_MAX)));
    if (position < 0)
        rawNext(iterator);
    return iterator;
}

PY_TYPE(reversed, "reversed", PyIndexIterator, object)
NEW(reversed)(PyType* type, JSValue sequence)
{
    if (isExactList(sequence) || hasJSType(sequence, PyRangeType))
        return isList(sequence) ? PyIndexIterator::create(TYPE(list_reverseiterator), sequence, asList(sequence)->size() - 1) : range___reversed__(as<PyRange>(sequence));
    JSValue method = TRY(lookupSpecial(sequence, ID(__reversed__)));
    if (method ? isNone(method) : !isSequence(sequence))
        return typeError("'%.200s' object is not reversible", sequence);
    return method ? call(method) : PyIndexIterator::create(type, sequence, TRY(sequenceLength(sequence)) - 1);
}
SLOT(reversed, tp_iternext)(PyIndexIterator* self)
{
    ssize index = self->index;
    JSValue item = index >= 0 ? sequenceItem(noted(self->sequence), index) : JSValue();
    self->index = item && self->sequence ? index - 1 : -1;
    if (item)
        return item;
    swallow(ty().IndexError) || swallow(ty().StopIteration);
    return self->finish();
}
DEF(reversed, __length_hint__)(PyIndexIterator* self) { return pyInt(self->index >= 0 && TRY(sequenceLength(self->sequence)) > self->index ? self->index + 1 : 0); }
DEF(reversed, __reduce__)(PyIndexIterator* self) { return self->index >= 0 ? tupleOf(typeOf(self), tupleOf(self->sequence), pyInt(+self->index)) : tupleOf(typeOf(self), tupleOf(emptyTuple())); }
DEF(reversed, __setstate__)(PyIndexIterator* self, JSValue state)
{
    ssize index = TRY(intToSize(state));
    if (self->index >= 0)
        self->index = std::clamp<ssize>(index, -1, TRY(sequenceLength(self->sequence)) - 1);
    return None;
}

// SimpleNamespace

static bool updateFromKeywords(JSValue object, const Args& args) { return !args.keywords || instanceDict(asObject(object))->merge(TRY(args.keywordsAsDict())); }

PY_TYPE(SimpleNamespace, "types.SimpleNamespace", PyObject, object)
USE_GETSET(SimpleNamespace, __dict__, genericGetDict, nullptr)
INIT(SimpleNamespace)(PyObject* self, const Args& args)
{
    TRY(checkPositional(typeOf(self)->shortName(), args.size(), 0, 1));
    if (PoolScope scope; args.size()) {
        PyDict* dict = asDict(isExactDict(args[0]) ? args[0] : TRY(call(ty().dict, args[0])));
        TRY(std::ranges::all_of(TRY(dict->keys())->span(), isStr) ? instanceDict(self)->merge(dict) : typeError("keywords must be strings"));
    }
    return args.checkKeywords() && updateFromKeywords(self, args);
}
SLOT(SimpleNamespace, tp_repr)(PyObject* self)
{
    const char* name = isExactly(self, TYPE(SimpleNamespace)) ? "namespace" : typeOf(self)->name();
    ReprGuard guard(self);
    if (guard.isRecursive)
        return format("%s(...)", name);
    StrBuilder builder;
    FOR_EACH(key, TRY(instanceDict(self)->keys())) {
        if (JSValue value = isStr(key) && asStr(key)->length() ? TRY(instanceDict(self)->find(key)) : JSValue())
            TRY(builder.appendFormat(builder.isEmpty() ? "%U=%R" : ", %U=%R", key, value));
    }
    return format("%s(%U)", name, builder.finish());
}
SLOT(SimpleNamespace, tp_richcompare)(PyObject* self, JSValue other, CompareOp op)
{
    return (op == EQ || op == NE) && isInstanceOf(other, TYPE(SimpleNamespace)) ? richCompare(instanceDict(self), instanceDict(asObject(other)), op) : NotImplemented;
}
DEF(SimpleNamespace, __reduce__)(PyObject* self) { return tupleOf(typeOf(self), emptyTuple(), instanceDict(self)); }
DEF(SimpleNamespace, __replace__)(PyObject* self, const Args& args)
{
    TRY(noPositional("__replace__", args));
    JSValue result = TRY(call(typeOf(self)));
    if (!isInstanceOf(result, TYPE(SimpleNamespace)))
        return typeError("expect %N type, but %T() returned '%T' object", TYPE(SimpleNamespace), self, result);
    TRY(instanceDict(asObject(result))->merge(instanceDict(self)) && updateFromKeywords(result, args));
    return result;
}

JSObject* newNamespace(PyDict* dict)
{
    JSObject* result = TYPE(SimpleNamespace)->allocate();
    setInstanceDict(result, dict ? dict : newDict());
    return result;
}

// Struct sequences

static std::span<const MemberDef> namedFields(PyType* type)
{
    const MemberDef* end = type->spec->members;
    while (end->name)
        ++end;
    return { type->spec->members, end };
}
static ssize indexOf(const MemberDef& field) { return (field.offset - sizeof(PyTuple)) / sizeof(JSValue); }
ssize PyStructSequence::fieldCount(PyType* type) { return namedFields(type).end()->offset ? indexOf(*namedFields(type).end()) : indexOf(namedFields(type).back()) + 1; }
JSObject* PyStructSequence::allocateDefault(PyType* type) { return create(type, visibleCount(type), fieldCount(type) - visibleCount(type)); }
template<typename Visitor> void PyStructSequence::visitMore(Visitor& visitor) { visitor.appendValues(reinterpret_cast<WriteBarrier<Unknown>*>(data()), fieldCount(typeOf(this))); }
void PyStructSequence::visitMoreReferences(ReferenceVisitor& visitor) { std::for_each(data() + size(), data() + fieldCount(typeOf(this)), std::ref(visitor)); }
template void PyStructSequence::visitMore(SlotVisitor&);
template void PyStructSequence::visitMore(AbstractSlotVisitor&);

static PyTuple* newStructSequence(PyType* type, Values items)
{
    auto* result = allocateAs<PyTuple>(type);
    didAdd(result, items);
    std::fill(std::ranges::copy(items, result->data()).out, result->data() + PyStructSequence::fieldCount(type), None);
    return result;
}
PyTuple* newStructSequence(PyType* type, std::initializer_list<JSValue> items) { return std::ranges::count(items, JSValue()) ? nullptr : newStructSequence(type, Values(items)); }

void describeStructSequence(PyType* type, PyDict* dict)
{
    PyList* names = newList();
    for (auto& field : namedFields(type)) {
        if (indexOf(field) < PyStructSequence::visibleCount(type))
            names->append(intern(field.name));
    }
    dict->set(ID(n_sequence_fields), pyInt(PyStructSequence::visibleCount(type)));
    dict->set(ID(n_fields), pyInt(PyStructSequence::fieldCount(type)));
    dict->set(ID(n_unnamed_fields), pyInt(PyStructSequence::fieldCount(type) - namedFields(type).size()));
    dict->set(ID(__match_args__), names->toTuple());
}

// Returns what is left over.
static PyDict* fillFrom(PyTuple* result, PyDict* values, ssize first)
{
    for (auto& field : tidily(namedFields(typeOf(result)))) {
        if (JSValue value = indexOf(field) >= first ? TRY(values->pop(intern(field.name))) : JSValue())
            result->set(indexOf(field), value);
    }
    return values;
}

JSValue structSequenceNew(PyType* type, const Args& args)
{
    BIND_ARGUMENTS(values, args, "structseq", 1, "sequence", "dict");
    FastSequence items = TRY(FastSequence::of(values[0], "constructor requires a sequence"));
    if (values[1] && !isDict(values[1]))
        return typeError("%.500s() takes a dict as second arg, if any", type);
    ssize min = PyStructSequence::visibleCount(type);
    ssize max = PyStructSequence::fieldCount(type);
    ssize size = items.size();
    if (size < min || size > max)
        return typeError("%.500s() takes %s %zd-sequence (%zd-sequence given)", type, min == max ? "a" : size < min ? "an at least" : "an at most", size < min ? min : max, size);
    PyTuple* result = newStructSequence(type, items.span());
    return values[1] && TRY(fillFrom(result, TRY(asDict(values[1])->copy()), size))->size() ? typeError("%.500s() got duplicate or unexpected field name(s)", type) : result;
}

JSValue structSequenceRepr(JSValue self)
{
    StrBuilder builder;
    for (const MemberDef* field = typeOf(self)->spec->members; JSValue item : *asTuple(self))
        TRY(builder.appendFormat(builder.isEmpty() ? "%s=%R" : ", %s=%R", field++->name, item));
    return format("%s(%U)", self, builder.finish());
}

JSValue structSequenceReduce(JSValue self, const Args&)
{
    PyDict* hidden = newDict();
    for (auto& field : namedFields(typeOf(self)))
        TRY(indexOf(field) < asTuple(self)->size() || hidden->set(intern(field.name), asTuple(self)->at(indexOf(field))));
    return tupleOf(typeOf(self), tupleOf(newTuple(asTuple(self)->span()), hidden));
}

JSValue structSequenceReplace(JSValue self, const Args& args)
{
    TRY(noPositional("__replace__", args));
    size_t count = PyStructSequence::fieldCount(typeOf(self));
    if (count != namedFields(typeOf(self)).size())
        return typeError("__replace__() is not supported for %.500s because it has unnamed field(s)", self);
    PyTuple* result = newStructSequence(typeOf(self), Values { asTuple(self)->data(), count });
    PyDict* rest = args.keywords ? TRY(fillFrom(result, TRY(args.keywordsAsDict()), 0)) : nullptr;
    return rest && rest->size() ? typeError("Got unexpected field name(s): %R", rest->keys()) : result;
}

#include "PyIterators.inc"

} // namespace JSC::Py
