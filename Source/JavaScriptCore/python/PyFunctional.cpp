#include "config.h"
#include "Py.h"

namespace JSC::Py {

// partial and methodcaller; itemgetter and attrgetter have only arguments.
struct PyDeferredCall : PyObject {
    PY_CELL(PyDeferredCall, PyObject)
    PY_FIELDS(JSValue, function, PyTuple*, args, PyDict*, keywords)
    void visitAllReferences(ReferenceVisitor& visitor) { visitor(function), function && isStr(function) ? visitor(keywords, args) : visitor(args, keywords), visitor.properties(this); }
    static PyDeferredCall* create(PyType* type, JSValue function, PyTuple* args, PyDict* keywords = nullptr)
    {
        auto* self = make<PyDeferredCall>(type);
        self->function = function;
        self->args = args;
        self->keywords = keywords ?: newDict();
        return self;
    }
    JSValue describe(JSValue name, JSValue first, JSString* ifRecursive)
    {
        ReprGuard guard(this);
        if (guard.isRecursive)
            return ifRecursive;
        StrBuilder builder;
        PyDict* named = asDict((noted(first), noted(keywords)));
        for (JSValue item : *asTuple(noted(args)))
            TRY(builder.appendFormat(first || !builder.isEmpty() ? ", %R" : "%R", item));
        for (auto [key, value] : *named)
            TRY(builder.appendFormat(", %S=%R", key, value));
        return format("%U(%U%U)", name, first ? TRY(repr(first)) : emptyStr(), TRY(builder.finish()));
    }
    ssize placeholderCount { 0 };
};
static JSValue bindToInstance(JSValue self, JSValue object, JSValue) { return unlessNone(object) ? newMethod(self, object) : self; }

// _functools

PY_TYPE(Placeholder, "functools._PlaceholderType", PyObject, object)
static JSValue placeholder() { return STATE(TYPE(Placeholder)->allocate()); }
NEW(Placeholder)(PyType*, const Args& args) { return args.isEmpty() ? placeholder() : typeError("PlaceholderType takes no arguments"); }
SLOT(Placeholder, tp_repr)(JSValue) { return ID(Placeholder); }
DEF(Placeholder, __reduce__)(JSValue) { return ID(Placeholder); }

PY_TYPE(partial, "functools.partial", PyDeferredCall, object)
MEMBER(partial, func, function)
MEMBER(partial, args, args)
MEMBER(partial, keywords, keywords)
MEMBER(partial, __vectorcalloffset__, placeholderCount)
USE_SLOT(partial, tp_descr_get, bindToInstance)
static void mergeArguments(MarkedArgumentBuffer& result, PyDeferredCall* partial, Values given)
{
    for (JSValue item : *partial->args)
        result.append(partial->placeholderCount && item == placeholder() && !given.empty() ? consume(given) : item);
    for (JSValue item : given)
        result.append(item);
}
static PyDict* mergeKeywords(PyDeferredCall* partial, const Args& args)
{
    PyDict* result = TRY(partial->keywords->copy());
    return !args.keywords || result->merge(TRY(args.keywordsAsDict())) ? result : nullptr;
}
static bool checkLast(Values args) { return args.empty() || args.back() != placeholder() || typeError("trailing Placeholders are not allowed"); }
NEW(partial)(PyType* type, const Args& args)
{
    if (!args.size() || !isCallable(args[0]))
        return typeError(args.size() ? "the first argument must be callable" : "type 'partial' takes at least one argument");
    TRY(checkLast(args.positional()) && (!std::ranges::contains(args.onlyKeywords().all(), placeholder()) || typeError("Placeholder cannot be passed as a keyword argument")));
    auto* self = PyDeferredCall::create(type, args[0], emptyTuple());
    auto* inner = isInstanceOf(args[0], TYPE(partial)) && !dictIfAny(asObject(args[0])) ? as<PyDeferredCall>(args[0]) : self;
    MarkedArgumentBuffer merged;
    mergeArguments(merged, inner, args.positional().subspan(1));
    self->function = inner->function;
    self->args = newTuple(spanOf(merged));
    self->keywords = OWN(TRY(mergeKeywords(inner, args)));
    self->placeholderCount = std::ranges::count(*self->args, placeholder());
    return self;
}
CALL(partial)(PyDeferredCall* self, const Args& args)
{
    if (args.size() < self->placeholderCount)
        return typeError("missing positional arguments in 'partial' call; expected at least %zd, got %zd", self->placeholderCount, args.size());
    JSValue function = (noted(self->keywords), noted(self->args), noted(self->function));
    MarkedArgumentBuffer merged;
    mergeArguments(merged, self, args.all());
    Args all(spanOf(merged).data(), merged.size() - args.keywordCount(), args.keywords);
    TRY(!rt().keywordsMayBeAnything || !isFunction(function) || std::ranges::all_of(self->keywords->keys()->span(), isStr) || typeError("%U() keywords must be strings", getAttr(function, ID(__qualname__))));
    return self->keywords->size() ? apply(function, all.positional(), TRY(mergeKeywords(self, args))) : apply(function, all);
}
SLOT(partial, tp_repr)(PyDeferredCall* self) { return self->describe(TRY(format("%S.%S", TRY(typeOf(self)->moduleName()), typeOf(self)->qualnameObject())), self->function, STR("...")); }
DEF(partial, __reduce__)(PyDeferredCall* self)
{
    return tupleOf(typeOf(self), tupleOf(self->function), tupleOf(self->function, self->args, self->keywords, orNone(dictIfAny(self))));
}
DEF(partial, __setstate__)(PyDeferredCall* self, JSValue state)
{
    Values parts = isTuple(state) ? asTuple(state)->span() : Values { };
    if (parts.size() != 4 || !isCallable(parts[0]) || !isTuple(parts[1]) || !std::ranges::all_of(parts.last(2), [](JSValue part) { return isNone(part) || isDict(part); }))
        return typeError("invalid partial state");
    PyTuple* args = TRY(checkLast(asTuple(parts[1])->span()) ? toTuple(parts[1]) : nullptr);
    self->keywords = isNone(parts[2]) ? newDict() : isExactDict(parts[2]) ? asDict(parts[2]) : TRY(asDict(parts[2])->copy());
    self->function = parts[0];
    self->args = args;
    self->placeholderCount = std::ranges::count(*args, placeholder());
    setInstanceDict(self, asOrNull<PyDict>(parts[3]));
    return None;
}

struct PyKeyWrapper : PyObject {
    PY_CELL(PyKeyWrapper, PyObject)
    PY_FIELDS(JSValue, function, JSValue, object)
};
PY_TYPE(KeyWrapper, "functools.KeyWrapper", PyKeyWrapper, object)
MEMBER(KeyWrapper, obj, object, Writable)
GETTER(KeyWrapper, __text_signature__)(JSValue) { return STR("(obj)"); }
DEF(functools, cmp_to_key)(JSValue function)
{
    auto* result = make<PyKeyWrapper>(TYPE(KeyWrapper));
    result->function = function;
    return result;
}
CALL(KeyWrapper)(PyKeyWrapper* self, const Args& args)
{
    BIND_ARGUMENTS(values, args, "K", 1, "obj");
    JSValue result = functools_cmp_to_key(self->function);
    as<PyKeyWrapper>(result)->object = values[0];
    return result;
}
SLOT(KeyWrapper, tp_richcompare)(PyKeyWrapper* self, JSValue other, CompareOp op)
{
    TRY(isExactly(other, typeOf(self)) ? (self->object && as<PyKeyWrapper>(other)->object) || attributeError("object") : typeError("other argument must be K instance"));
    return richCompare(TRY(call(self->function, self->object, as<PyKeyWrapper>(other)->object)), pyInt(0), op);
}

// The order of the dict is the order of use.
struct PyCache : PyObject {
    PY_CELL(PyCache, PyObject)
    PY_FIELDS(JSValue, function, PyDict*, results, JSValue, infoType)
    void visitAllReferences(ReferenceVisitor& visitor) { maxSize < 0 ? visitor(results, function, infoType), visitor.properties(this) : (visitor(function, infoType), visitor.properties(this), visitor(results)); }
    JSValue keyFor(const Args& args)
    {
        if (!isTyped && !args.keywords)
            return args.size() == 1 && (isExactStr(args[0]) || isExactInt(args[0])) ? args[0] : newTuple(args.positional());
        PyList* key = newList(args.positional());
        for (ssize i = 0; i < args.keywordCount(); ++i)
            key->extend(Values { { STATE(ty().object->allocate()), args.keywords->at(i), args.keywordValue(i) } });
        for (JSValue value : isTyped ? args.all() : Values { })
            key->append(typeOf(value));
        return key->toTuple();
    }
    bool append(const DictEntry& entry)
    {
        oldest *= !!results->table->usable;
        return results->insertNew(entry.key, entry.hash, entry.value);
    }
    ssize maxSize;
    ssize hits { 0 };
    ssize misses { 0 };
    ssize oldest { 0 }; // No entry of the table comes before this one.
    bool isTyped;
};
PY_TYPE(lru_cache, "functools._lru_cache_wrapper", PyCache, object)
USE_SLOT(lru_cache, tp_descr_get, bindToInstance)
NEW(lru_cache)(PyType* type, const Args& args)
{
    BIND_ARGUMENTS(values, args, "lru_cache", 4, "user_function", "maxsize", "typed", "cache_info_type");
    auto* self = make<PyCache>(type);
    self->isTyped = TRY(isTrue(values[2]));
    self->function = TRY(isCallable(values[0]) ? values[0] : typeError("the first argument must be callable"));
    self->maxSize = isNone(values[1]) ? -1 : std::max<ssize>(TRY(hasIndex(values[1]) ? toSize(values[1], ty().OverflowError) : typeError("maxsize should be integer or None")), 0);
    self->results = newDict();
    self->infoType = values[3];
    return self;
}
CALL(lru_cache)(PyCache* self, const Args& args)
{
    if (!self->maxSize)
        return ++self->misses, apply(self->function, args);
    JSValue key = self->keyFor(args);
    ssize keyHash = TRY(hash(key));
    if (ssize index = self->results->indexOf(key, keyHash); TRY(index != PyDict::lookupFailed) && index >= 0) {
        DictEntry entry = self->results->table->entries()[index];
        ++self->hits;
        return self->maxSize < 0 || index + 1 == self->results->table->entryCount || (self->results->removeAt(index), self->append(entry)) ? entry.value : JSValue();
    }
    ++self->misses;
    JSValue result = TRY(apply(self->function, args));
    if (self->maxSize < 0 ? TRY(self->results->set(key, keyHash, result)) : !!TRY(self->results->find(key, keyHash)))
        return result;
    if (DictEntry entry; self->results->size() >= self->maxSize && self->results->next(self->oldest, entry))
        self->results->removeAt(self->oldest - 1);
    return self->append({ keyHash, key, result }) ? result : JSValue();
}
DEF(lru_cache, cache_info)(PyCache* self) { return call(self->infoType, pyInt(self->hits), pyInt(self->misses), self->maxSize < 0 ? None : pyInt(self->maxSize), pyInt(self->results->size())); }
DEF(lru_cache, cache_clear)(PyCache* self)
{
    self->hits = self->misses = 0;
    return self->results->clear(), None;
}
DEF(lru_cache, __reduce__)(JSValue self) { return getAttr(self, ID(__qualname__)); }
DEF(lru_cache, __copy__, "(*args)")(JSValue self, Values) { return self; }
ALIAS(lru_cache, __deepcopy__, lru_cache, __copy__)

PY_MODULE(functools, "_functools")(PyModule* module) { return module->add(TYPE(Placeholder)) && module->add("Placeholder", placeholder()) && module->add(TYPE(partial)) && module->add(TYPE(lru_cache)); }
DEF(functools, reduce)(JSValue function, JSValue iterable, JSValue result = { })
{
    Iteration items = *Iteration::of(TRY_OR(return swallow(ty().TypeError) ? typeError("reduce() arg 2 must support iteration") : Failure(), iter(iterable)), true);
    for (PyTuple* args = newTuple(2); JSValue item = TRY_KEEPING(items.next(result));)
        result = result ? args->set(0, result), args->set(1, item), TRY(apply(function, Args(args->span()))) : item;
    return result ?: typeError("reduce() of empty iterable with no initial value");
}

// _operator

PY_TYPE(itemgetter, "operator.itemgetter", PyDeferredCall, object)
PY_TYPE(attrgetter, "operator.attrgetter", PyDeferredCall, object)
PY_TYPE(methodcaller, "operator.methodcaller", PyDeferredCall, object)
static JSValue getEach(PyTuple* keys, const auto& get)
{
    if (keys->size() == 1)
        return get(keys->at(0));
    PyTuple* result = newTuple(keys->size());
    for (ssize i = 0, mark = pool.size; i < keys->size(); ++i, drainPool(mark))
        result->set(i, TRY(get(keys->at(i))));
    return result;
}
NEW(itemgetter)(PyType* type, const Args& args) { return unpackArgs(type->shortName(), args, 1, args.size() ?: 1) ? PyDeferredCall::create(type, { }, newTuple(args.positional())) : nullptr; }
CALL(itemgetter, "(obj, /)")(PyDeferredCall* self, JSValue object) { return getEach(self->args, std::bind_front(getItem, object)); }
SLOT(itemgetter, tp_repr)(PyDeferredCall* self) { return self->describe(format("%s", self), isExactly(self, TYPE(methodcaller)) ? self->function : JSValue(), format("%s(...)", self)); }
DEF(itemgetter, __reduce__)(PyDeferredCall* self) { return tupleOf(typeOf(self), self->args); }
GETTER(itemgetter, __text_signature__)(JSValue) { return STR("(obj, /)"); }
SHARE(itemgetter, partial, __vectorcalloffset__)
SHARE(attrgetter, itemgetter, tp_repr, __reduce__, __text_signature__, __vectorcalloffset__)
SHARE(methodcaller, itemgetter, tp_repr, __text_signature__, __vectorcalloffset__)
NEW(attrgetter)(PyType* type, const Args& args)
{
    auto* self = as<PyDeferredCall>(TRY(itemgetter___new__(type, args)));
    PyList* paths = newList();
    for (ssize i = 0; i < args.size(); ++i) {
        PyList* parts = TRY(isStr(args[i]) ? split(asStr(args[i]), STR(".")) : typeError("attribute name must be a string"));
        paths->append(parts->size() == 1 ? tupleOf(args[i]) : (self->args->set(i, asStr(args[i])), parts->toTuple()));
    }
    self->function = paths->toTuple();
    return self;
}
CALL(attrgetter, "(obj, /)")(PyDeferredCall* self, JSValue object)
{
    return getEach(asTuple(self->function), [&](JSValue path) { return std::accumulate(asTuple(path)->begin(), asTuple(path)->end(), object, [mark = PoolMark()](JSValue value, JSValue name) mutable { return value ? mark.returning(getAttr(value, name)) : value; }); });
}
NEW(methodcaller)(PyType* type, const Args& args)
{
    if (!args.size() || !isStr(args[0]))
        return typeError(args.size() ? "method name must be a string" : "methodcaller needs at least one argument, the method name");
    return PyDeferredCall::create(type, args[0], newTuple(args.positional().subspan(1)), TRY(args.keywordsAsDict()));
}
CALL(methodcaller, "(obj, /)")(PyDeferredCall* self, JSValue object) { return apply(TRY(getAttr(object, self->function)), self->args->span(), self->keywords); }
DEF(methodcaller, __reduce__)(PyDeferredCall* self)
{
    if (!self->keywords->size())
        return tupleOf(typeOf(self), sequenceConcat(tupleOf(self->function), self->args));
    return tupleOf(TRY(apply(TRY(importAttr(ID(functools), ID(partial))), Values { { typeOf(self), self->function } }, self->keywords)), self->args);
}

JSValue compareDigests(JSValue a, JSValue b)
{
    if (isStr(a) && isStr(b))
        return isASCII(asStr(a)) && isASCII(asStr(b)) ? compareDigests(encodeASCII(a), encodeASCII(b)) : typeError("comparing strings with non-ASCII characters is not supported");
    if (!hasBuffer(a) && !hasBuffer(b))
        return typeError("unsupported operand types(s) or combination of types: '%.100s' and '%.100s'", a, b);
    Buffer right, left;
    TRY(left.acquire(a) && right.acquire(b) && ((left.ndim <= 1 && right.ndim <= 1) || bufferError("Buffer must be single dimension")));
    volatile uint8_t difference = left.length != right.length;
    const uint8_t* other = difference ? right.data : left.data;
    for (uint8_t byte : right.span())
        difference = difference | (byte ^ *other++);
    return pyBool(!difference);
}

PY_MODULE(operator, "_operator")(PyModule* module) { return module->add(TYPE(attrgetter)) && module->add(TYPE(itemgetter)) && module->add(TYPE(methodcaller)); }
DEF(operator, truth)(bool a) { return pyBool(a); }
DEF(operator, not_)(bool a) { return pyBool(!a); }
DEF(operator, is_none)(JSValue a) { return pyBool(isNone(a)); }
DEF(operator, is_not_none)(JSValue a) { return pyBool(!isNone(a)); }
DEF(operator, setitem)(JSValue a, JSValue b, JSValue c) { return noneIf(setItem(a, b, c)); }
DEF(operator, length_hint)(JSValue object, ssize fallback) { return pyInt(lengthHint(object, fallback)); }
DEF(operator, call)(const Args& args) { return checkPositional("call", args.size(), 1, ssizeMax) ? apply(args[0], args.dropFirst()) : JSValue(); }
DEF(operator, index)(JSValue a) { return toIndex(a); }
DEF(operator, neg)(JSValue a) { return negative(a); }
DEF(operator, pos)(JSValue a) { return positive(a); }
DEF(operator, abs)(JSValue a) { return absolute(a); }
DEF(operator, inv)(JSValue a) { return invert(a); }
DEF(operator, invert)(JSValue a) { return invert(a); }
DEF(operator, add)(JSValue a, JSValue b) { return add(a, b); }
DEF(operator, iadd)(JSValue a, JSValue b) { return inPlaceAdd(a, b); }
DEF(operator, sub)(JSValue a, JSValue b) { return subtract(a, b); }
DEF(operator, isub)(JSValue a, JSValue b) { return inPlaceSubtract(a, b); }
DEF(operator, mul)(JSValue a, JSValue b) { return multiply(a, b); }
DEF(operator, imul)(JSValue a, JSValue b) { return inPlaceMultiply(a, b); }
DEF(operator, matmul)(JSValue a, JSValue b) { return matrixMultiply(a, b); }
DEF(operator, imatmul)(JSValue a, JSValue b) { return inPlaceMatrixMultiply(a, b); }
DEF(operator, floordiv)(JSValue a, JSValue b) { return floorDivide(a, b); }
DEF(operator, ifloordiv)(JSValue a, JSValue b) { return inPlaceFloorDivide(a, b); }
DEF(operator, truediv)(JSValue a, JSValue b) { return trueDivide(a, b); }
DEF(operator, itruediv)(JSValue a, JSValue b) { return inPlaceTrueDivide(a, b); }
DEF(operator, mod)(JSValue a, JSValue b) { return remainder(a, b); }
DEF(operator, imod)(JSValue a, JSValue b) { return inPlaceRemainder(a, b); }
DEF(operator, lshift)(JSValue a, JSValue b) { return leftShift(a, b); }
DEF(operator, ilshift)(JSValue a, JSValue b) { return inPlaceLeftShift(a, b); }
DEF(operator, rshift)(JSValue a, JSValue b) { return rightShift(a, b); }
DEF(operator, irshift)(JSValue a, JSValue b) { return inPlaceRightShift(a, b); }
DEF(operator, and_)(JSValue a, JSValue b) { return bitAnd(a, b); }
DEF(operator, iand)(JSValue a, JSValue b) { return inPlaceBitAnd(a, b); }
DEF(operator, xor)(JSValue a, JSValue b) { return bitXor(a, b); }
DEF(operator, ixor)(JSValue a, JSValue b) { return inPlaceBitXor(a, b); }
DEF(operator, or_)(JSValue a, JSValue b) { return bitOr(a, b); }
DEF(operator, ior)(JSValue a, JSValue b) { return inPlaceBitOr(a, b); }
DEF(operator, pow)(JSValue a, JSValue b) { return power(a, b); }
DEF(operator, ipow)(JSValue a, JSValue b) { return inPlacePower(a, b); }
DEF(operator, eq)(JSValue a, JSValue b) { return richCompare(a, b, EQ); }
DEF(operator, ne)(JSValue a, JSValue b) { return richCompare(a, b, NE); }
DEF(operator, lt)(JSValue a, JSValue b) { return richCompare(a, b, LT); }
DEF(operator, le)(JSValue a, JSValue b) { return richCompare(a, b, LE); }
DEF(operator, gt)(JSValue a, JSValue b) { return richCompare(a, b, GT); }
DEF(operator, ge)(JSValue a, JSValue b) { return richCompare(a, b, GE); }
DEF(operator, contains)(JSValue a, JSValue b) { return pyBool(contains(a, b)); }
DEF(operator, indexOf)(JSValue a, JSValue b) { return pyInt(iterSearch(a, b, Search::Index)); }
DEF(operator, countOf)(JSValue a, JSValue b) { return pyInt(iterSearch(a, b, Search::Count)); }
DEF(operator, is_)(JSValue a, JSValue b) { return pyBool(isSame(a, b)); }
DEF(operator, is_not)(JSValue a, JSValue b) { return pyBool(!isSame(a, b)); }
DEF(operator, concat)(JSValue a, JSValue b) { return sequenceConcat(a, b); }
DEF(operator, iconcat)(JSValue a, JSValue b) { return sequenceInPlaceConcat(a, b); }
DEF(operator, getitem)(JSValue a, JSValue b) { return getItem(a, b); }
DEF(operator, delitem)(JSValue a, JSValue b) { return noneIf(delItem(a, b)); }
DEF(operator, _compare_digest)(JSValue a, JSValue b) { return compareDigests(a, b); }

// _bisect

static Size bisect(bool isLeft, JSValue list, JSValue item, ssize low, ssize high, JSValue key)
{
    high = high == -1 ? TRY(sequenceLength(list)) : high;
    auto itemAt = typeOf(list)->sq_item;
    TRY(itemAt || typeError(typeOf(list)->mp_subscript ? "%.200s is not a sequence" : "'%.200s' object does not support indexing", list));
    PyType* type = typeOf(item);
    auto slot = type->spec ? decltype(type->tp_richcompare) { } : type->tp_richcompare;
    auto precedes = [&](JSValue a, JSValue b) -> Truth {
        JSValue result = slot && isExactly(isLeft ? a : b, type) ? TRY(slot(a, b, LT)) : JSValue();
        if (result == NotImplemented)
            slot = { }, result = { };
        return result ? isTrue(result) : compare(a, b, LT);
    };
    for (PoolMark mark; low < high; mark.finish()) {
        ssize middle = std::midpoint(low, high);
        JSValue other = TRY(itemAt(list, middle));
        TRY_KEEPING(isNone(key) || (other = mark.returning(call(key, other))));
        if (bool isLess = TRY(isLeft ? precedes(other, item) : precedes(item, other)); ensureStillAliveHere(other), isLess == isLeft)
            low = middle + 1;
        else
            high = middle;
    }
    return low;
}
static JSValue insort(bool isLeft, JSValue list, JSValue item, ssize low, ssize high, JSValue key)
{
    PoolMark mark;
    ssize index = TRY(bisect(isLeft, list, isNone(key) ? item : TRY(call(key, item)), low, high, key));
    mark.reset(), settle();
    return noneIf(isExactList(list) ? asList(list)->insert(index, item) : !!callAttr(list, ID(insert), pyInt(index), item));
}
ONLY_WRITES(bisect, Nothing, bisect_left, bisect_right)
PY_MODULE(bisect, "_bisect")(PyModule*) { return true; }
DEF(bisect, bisect_right)(JSValue list, JSValue item, NonNegative low, SizeOrNone high /* = -1 */, JSValue key) { return pyInt(bisect(false, list, item, low, high, key)); }
DEF(bisect, bisect_left)(JSValue list, JSValue item, NonNegative low, SizeOrNone high /* = -1 */, JSValue key) { return pyInt(bisect(true, list, item, low, high, key)); }
DEF(bisect, insort_right)(JSValue list, JSValue item, NonNegative low, SizeOrNone high /* = -1 */, JSValue key) { return insort(false, list, item, low, high, key); }
DEF(bisect, insort_left)(JSValue list, JSValue item, NonNegative low, SizeOrNone high /* = -1 */, JSValue key) { return insort(true, list, item, low, high, key); }

// _heapq

struct HeapArgument {
    JSValue returning(JSValue result) { return !isArrayLike(given) || (result ? writeBack() : (ErrorSaver(), writeBack())) ? result : JSValue(); }
    bool writeBack() { return TRY(length(given)) == size ? SUCCEEDS(call(ty().list->lookup(ID(__init__)), given, list)) : runtimeError("list changed size during iteration"); }
    PyList* list;
    JSValue given;
    ssize size;
};
static bool convert(JSValue value, HeapArgument& result, Parameter parameter) { return convert(result.given = value, result.list, parameter) && (result.size = result.list->size(), true); }
struct BinaryHeap {
    Truth precedes(JSValue a, JSValue b) { return isMax ? compare(b, a, LT) : compare(a, b, LT); }
    Truth precedes(ssize i, ssize j)
    {
        ssize size = list->size();
        PoolScope scope;
        bool result = TRY(precedes(list->at(i), list->at(j)));
        return size == list->size() ? Truth(result) : runtimeError("list changed size during iteration");
    }
    bool exchange(ssize& position, ssize other)
    {
        if (JSValue item = list->at(other); !list->isDense()) [[unlikely]]
            return list->set(other, list->at(position)) && list->set(std::exchange(position, other), item);
        std::swap(list->data()[std::exchange(position, other)], list->data()[other]);
        return vm().writeBarrier(list), true;
    }
    bool siftDown(ssize start, ssize position)
    {
        while (position > start && TRY(precedes(position, (position - 1) / 2)))
            TRY(exchange(position, (position - 1) / 2));
        return true;
    }
    bool siftUp(ssize start)
    {
        ssize position = start;
        for (ssize size = list->size(), child; (child = 2 * position + 1) < size;)
            TRY(exchange(position, child + (child + 1 < size && !TRY(precedes(child, child + 1)))));
        return siftDown(start, position);
    }
    JSValue push(JSValue item) { return noneIf(list->append(item) && siftDown(0, list->size() - 1)); }
    JSValue replace(JSValue item)
    {
        JSValue top = TRY(list->size() ? noted(list->at(0)) : indexError("index out of range"));
        return list->set(0, item) && siftUp(0) ? top : JSValue();
    }
    JSValue pop()
    {
        JSValue last = TRY(list->size() ? list->at(list->size() - 1) : indexError("index out of range"));
        return TRY(list->resize(list->size() - 1)) && list->size() ? replace(last) : last;
    }
    JSValue pushAndPop(JSValue item) { return list->size() && TRY(precedes(list->at(0), item)) ? replace(item) : item; }
    bool heapify()
    {
        ssize firstLeaf = list->size() / 2, leftmost = list->size() > 2500 ? std::bit_floor<size_t>(firstLeaf + 1) - 1 : 0;
        for (auto [start, end] : { std::pair { firstLeaf / 2, leftmost }, { leftmost, firstLeaf } }) {
            for (ssize i = end; i-- > start;) {
                for (ssize j = i; TRY(siftUp(j)) && leftmost && (j & 1);)
                    j /= 2;
            }
        }
        return true;
    }
    PyList* list;
    bool isMax;
};
static constexpr char aboutHeaps[] = R"(Heap queues

[explanation by Fran)" "\303\247" R"(ois Pinard]

Heaps are arrays for which a[k] <= a[2*k+1] and a[k] <= a[2*k+2] for
all k, counting elements from 0.  For the sake of comparison,
non-existing elements are considered to be infinite.  The interesting
property of a heap is that a[0] is always its smallest element.

The strange invariant above is meant to be an efficient memory
representation for a tournament.  The numbers below are 'k', not a[k]:

                                   0

                  1                                 2

          3               4                5               6

      7       8       9       10      11      12      13      14

    15 16   17 18   19 20   21 22   23 24   25 26   27 28   29 30


In the tree above, each cell 'k' is topping '2*k+1' and '2*k+2'.  In
a usual binary tournament we see in sports, each cell is the winner
over the two cells it tops, and we can trace the winner down the tree
to see all opponents s/he had.  However, in many computer applications
of such tournaments, we do not need to trace the history of a winner.
To be more memory efficient, when a winner is promoted, we try to
replace it by something else at a lower level, and the rule becomes
that a cell and the two cells it tops contain three different items,
but the top cell "wins" over the two topped cells.

If this heap invariant is protected at all time, index 0 is clearly
the overall winner.  The simplest algorithmic way to remove it and
find the "next" winner is to move some loser (let's say cell 30 in the
diagram above) into the 0 position, and then percolate this new 0 down
the tree, exchanging values, until the invariant is re-established.
This is clearly logarithmic on the total number of items in the tree.
By iterating over all items, you get an O(n ln n) sort.

A nice feature of this sort is that you can efficiently insert new
items while the sort is going on, provided that the inserted items are
not "better" than the last 0'th element you extracted.  This is
especially useful in simulation contexts, where the tree holds all
incoming events, and the "win" condition means the smallest scheduled
time.  When an event schedule other events for execution, they are
scheduled into the future, so they can easily go into the heap.  So, a
heap is a good structure for implementing schedulers (this is what I
used for my MIDI sequencer :-).

Various structures for implementing schedulers have been extensively
studied, and heaps are good for this, as they are reasonably speedy,
the speed is almost constant, and the worst case is not much different
than the average case.  However, there are other representations which
are more efficient overall, yet the worst cases might be terrible.

Heaps are also very useful in big disk sorts.  You most probably all
know that a big sort implies producing "runs" (which are pre-sorted
sequences, which size is usually related to the amount of CPU memory),
followed by a merging passes for these runs, which merging is often
very cleverly organised[1].  It is very important that the initial
sort produces the longest runs possible.  Tournaments are a good way
to that.  If, using all the memory available to hold a tournament, you
replace and percolate items that happen to fit the current run, you'll
produce runs which are twice the size of the memory for random input,
and much better for input fuzzily ordered.

Moreover, if you output the 0'th item on disk and get an input which
may not fit in the current tournament (because the value "wins" over
the last output value), it cannot fit in the heap, so the size of the
heap decreases.  The freed memory could be cleverly reused immediately
for progressively building a second heap, which grows at exactly the
same rate the first heap is melting.  When the first heap completely
vanishes, you switch heaps and start a new run.  Clever and quite
effective!

In a word, heaps are useful memory structures to know.  I use them in
a few applications, and I think it is good to keep a 'heap' module
around. :-)

--------------------
[1] The disk balancing algorithms which are current, nowadays, are
more annoying than clever, and this is a consequence of the seeking
capabilities of the disks.  On devices which cannot seek, like big
tape drives, the story was quite different, and one had to be very
clever to ensure (far in advance) that each tape movement will be the
most effective possible (that is, will best participate at
"progressing" the merge).  Some tapes were even able to read
backwards, and this was also used to avoid the rewinding time.
Believe me, real good tape sorts were quite spectacular to watch!
From all times, sorting has always been a Great Art! :-)
)";
PY_MODULE(heapq, "_heapq")(PyModule* module) { return module->add("__about__", aboutHeaps); }
DEF(heapq, heappush)(HeapArgument heap, JSValue item) { return heap.returning(BinaryHeap { heap.list, false }.push(item)); }
DEF(heapq, heappushpop)(HeapArgument heap, JSValue item) { return heap.returning(BinaryHeap { heap.list, false }.pushAndPop(item)); }
DEF(heapq, heappop)(HeapArgument heap) { return heap.returning(BinaryHeap { heap.list, false }.pop()); }
DEF(heapq, heapreplace)(HeapArgument heap, JSValue item) { return heap.returning(BinaryHeap { heap.list, false }.replace(item)); }
DEF(heapq, heapify)(HeapArgument heap) { return heap.returning(noneIf(BinaryHeap { heap.list, false }.heapify())); }
DEF(heapq, heappush_max)(HeapArgument heap, JSValue item) { return heap.returning(BinaryHeap { heap.list, true }.push(item)); }
DEF(heapq, heappushpop_max)(HeapArgument heap, JSValue item) { return heap.returning(BinaryHeap { heap.list, true }.pushAndPop(item)); }
DEF(heapq, heappop_max)(HeapArgument heap) { return heap.returning(BinaryHeap { heap.list, true }.pop()); }
DEF(heapq, heapreplace_max)(HeapArgument heap, JSValue item) { return heap.returning(BinaryHeap { heap.list, true }.replace(item)); }
DEF(heapq, heapify_max)(HeapArgument heap) { return heap.returning(noneIf(BinaryHeap { heap.list, true }.heapify())); }

#include "PyFunctional.inc"

} // namespace JSC::Py
