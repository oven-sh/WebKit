#include "config.h"
#include "PyStaticCode.h"
#include "PyTables.h"

namespace JSC::Py {

constexpr const char* nameErrorMessage = "name '%.200s' is not defined";

bool raiseNotCallable(JSValue value, CallFrame* calleeFrame)
{
    notCallable(value);
    releaseArguments(calleeFrame);
    calleeFrame->setCallee(global()->zombieFrameCallee());
    return false;
}

static Failure raiseUnbound(PyCode* code, int slot)
{
    if (slot < code->slotCount() - code->freeCount)
        return raiseNameError(ty().UnboundLocalError, "cannot access local variable '%s' where it is not associated with a value", code->localNames->at(slot));
    return raiseNameError(ty().NameError, "cannot access free variable '%s' where it is not associated with a value in enclosing scope", code->localNames->at(slot));
}
void raiseUnbound(CodeBlock* codeBlock, int slot) { raiseUnbound(LinkedCode::of(codeBlock)->code, slot); }

static JSValue calleeFor(JSValue method, JSValue self, bool isUnbound)
{
    if (!method || !isUnbound)
        return method;
    JSObject* form = methodFormOf(method, typeOf(self));
    return form ? form : newMethod(method, self);
}

JSValue loadMethod(JSValue object, JSValue name)
{
    bool isUnbound;
    JSValue method = getMethod(object, name, isUnbound, true);
    return calleeFor(method, object, isUnbound);
}

// `type` may be a cell with what something else named `super` returned.
JSValue superAttribute(JSValue type, JSValue self, JSValue name) { return isType(type) ? superLookup(asType(type), self, name) : getAttr(as<PyCell>(type)->value, name); }
JSValue superMethod(JSValue type, JSValue self, JSValue name)
{
    if (!isType(type) || typeOf(self)->tp_getattro != genericGetAttr)
        return superAttribute(type, self, name);
    bool isUnbound = false;
    JSValue method = superLookup(asType(type), self, name, &isUnbound);
    return calleeFor(method, self, isUnbound);
}

extern TypeSpec enumerate_spec, zip_spec, dict_itemiterator_spec;

namespace Operations {

using Py::add, Py::bitAnd, Py::floorDivide, Py::leftShift, Py::matrixMultiply, Py::multiply, Py::remainder, Py::bitOr, Py::rightShift, Py::subtract, Py::trueDivide, Py::bitXor;
static JSValue power(JSValue a, JSValue b) { return Py::power(a, b); }
static JSValue inPlacePower(JSValue a, JSValue b) { return Py::inPlacePower(a, b); }
template<CompareOp op> static Truth test(JSValue a, JSValue b) { return isTrue(compareWithSlots(a, b, op)); }
#define DEFINE(op) \
    static JSValue compare##op(JSValue a, JSValue b) { return compareWithSlots(a, b, op); } \
    constexpr auto test##op = test<op>;
DEFINE(LT) DEFINE(LE) DEFINE(EQ) DEFINE(NE) DEFINE(GT) DEFINE(GE)
#undef DEFINE
static Truth toBool(JSValue value) { return isTrue(value); }
static Truth is(JSValue a, JSValue b) { return isSame(a, b); }
static Truth isNot(JSValue a, JSValue b) { return !isSame(a, b); }
using Py::contains;
static Truth doesNotContain(JSValue container, JSValue item) { return !TRY(contains(container, item)); }
static JSValue length(JSValue value) { return pyInt(Py::length(value)); }
static JSValue tracebackOf(PyException* error) { return orNone(error->traceback); }
static JSValue valuesOf(PyDict* keywords) { return keywords->size() ? keywords->values() : None; }
static JSValue getSlice(JSValue container, JSValue start, JSValue stop)
{
    if (!container.isString() && !isExactTuple(container) && !isExactList(container))
        return getItem(container, newSlice(start, stop));
    PySlice::Range range { 0, ssizeMax, 1 };
    TRY(toSliceIndex(start, range.start) && toSliceIndex(stop, range.stop));
    if (!container.isString()) {
        range.adjust(FastSequence(container).size());
        return isTuple(container) ? JSValue(asTuple(container)->slice(range.start, range.stop)) : asList(container)->slice(range.start, range.stop);
    }
    Str string(container);
    ssize count = range.adjust(string.size());
    return string.substring(range.start, range.start + count);
}
static Owned enter() { return { enterFrame() ? std::bit_cast<JSValue>(staticEntry(vm().topCallFrame, 0)) ?: None : JSValue() }; }
static bool putField(JSCell* owner, int index, JSValue value)
{
    didReplace(owner, std::exchange(reinterpret_cast<JSValue*>(static_cast<PyObject*>(owner) + 1)[index], value), value);
    return vm().writeBarrier(owner, value), release(value), true;
}
static bool retain(JSCell* cell) { return retainSlow(cell), true; }
static bool letGo(JSValue value) { return releaseNow(value), true; }
static bool settle(JSValue result) { return settleSlow(), ensureStillAliveHere(result), true; }
static Owned createThis(JSObject* callee) { return { Py::createThis(callee) }; }
static EncodedJSValue callFunctionOfJS() { return Py::callFunctionOfJS(vm().topCallFrame); }
static EncodedJSValue constructFromJS() { return JSValue::encode(Py::constructFromJS()); }
static EncodedJSValue operateForJS(JSValue left, JSValue right, int bits) { return JSValue::encode(operate(Operator::from(bits), left, right)); }
static constexpr auto& testForJS = operateForJS;
static EncodedJSValue callFromJS() { return JSValue::encode(Py::callFromJS()); }
static Owned didCallInstance(JSValue result) { return releaseArguments(vm().topCallFrame), Owned { result }; }
constexpr auto poll = pollInterrupts;
static bool isIterable(JSValue value) { return typeOf(value)->tp_iter || isSequence(value); }

static std::optional<Iteration> unpackFirst(JSValue value, PyTuple*& result, int size, int count, const char* message, int expected)
{
    JSValue source = isExactTuple(value) || isExactList(value) ? value : TRY_OR(return errorMatches(ty().TypeError) && !isIterable(value) ? typeError("cannot unpack non-iterable %.200s object", value) : Failure(), iter(value));
    result = newTuple(size);
    Iteration iteration = *Iteration::of(source, !isExactTuple(value) && !isExactList(value));
    for (int i = 0; i < count; ++i) {
        JSValue item = TRY(iteration.next());
        result->set(i, TRY(item ? item : valueError(message, expected, i)));
    }
    return iteration;
}

static PyTuple* unpack(JSValue value, int count)
{
    if (isExactTuple(value) && asTuple(value)->size() == count)
        return asTuple(value);
    if (isExactList(value) && asList(value)->size() == count)
        return asList(value)->toTuple();
    PyTuple* result;
    if (!TRY_KEEPING(TRY(unpackFirst(value, result, count, count, "not enough values to unpack (expected %d, got %d)", count)).next()))
        return result;
    ssize size = isExactList(value) || isExactTuple(value) || isExactDict(value) || isExactly(value, rt().arrayLike) ? TRY(Py::length(value)) : 0;
    return valueError(size > count ? "too many values to unpack (expected %d, got %zd)" : "too many values to unpack (expected %d)", count, size);
}

static PyTuple* unpackStarred(JSValue value, int counts)
{
    constexpr const char* message = "not enough values to unpack (expected at least %d, got %zd)";
    int before = counts & 0xff;
    int after = counts >> 8;
    PyTuple* result;
    Iteration iteration = TRY(unpackFirst(value, result, before + 1 + after, before, message, before + after));
    PyList* rest = TRY(isExactTuple(value) || isExactList(value) ? newList(FastSequence(value).span().subspan(before)) : toList(iteration.object()));
    if (rest->size() < after)
        return valueError(message, before + after, before + rest->size());
    for (int i = before; JSValue item : rest->span().last(after))
        result->set(++i, item);
    rest->resize(rest->size() - after);
    result->set(before, rest);
    return result;
}

// Iteration

static JSValue firstIndex(JSValue value)
{
    if (isExactTuple(value) || isExactList(value) || value.isString())
        return jsNumber(0);
    if (hasJSType(value, PyRangeType) && as<PyRange>(value)->end)
        return as<PyRange>(value)->start;
    return isGenerator(value) ? as<PyGenerator>(value)->resumeFunction : None;
}
static JSValue getIter(JSValue value) { return isNone(firstIndex(value)) && typeOf(value)->tp_iter != selfIter ? iter(value) : value; }
static JSValue forIter(JSValue iterator, JSValue index)
{
    profileSite(iterator, nullptr);
    if (index.isInt32())
        return itemOfPlainSequence(iterator, index.asInt32());
    JSValue item = typeOf(iterator)->tp_iternext(iterator);
    if (!item && hasError() && errorMatches(ty().StopIteration)) {
        if (hasEverMonitored())
            monitorError(Events::RAISE, *frameInfoAt());
        clearError();
    }
    return item;
}

static JSValue forIterOfAny(JSValue iterator, JSValue index)
{
    return !index.isInt32() || !hasJSType(iterator, PyRangeType) ? forIter(iterator, index) : as<PyRange>(iterator)->end == index ? JSValue() : index;
}
static JSValue nextIndex(JSValue iterator, JSValue index) { return index.isInt32() ? jsNumber(index.asInt32() + (hasJSType(iterator, PyRangeType) ? as<PyRange>(iterator)->step->asInt32() : 1)) : index; }
static JSValue newRange(JSValue start, JSValue stop, JSValue step) { return ty().range->tp_vectorcall(ty().range, { start, stop, step }); }

static bool delegatesByIndex(JSValue value) { return isExactTuple(value) || isExactList(value) || value.isString() || isExactBytes(value); }
static JSValue getDelegate(JSValue value, int mode)
{
    return !isCoroutine(value) ? delegatesByIndex(value) ? value : iter(value) : mode == 3 ? typeError("cannot 'yield from' a coroutine object in a non-coroutine generator") : value;
}
static JSValue delegateIterator(JSValue value) { return delegatesByIndex(value) ? iter(value) : None; }
static JSValue send(JSValue receiver, JSValue iterator, JSValue value)
{
    if (iterSend(iterator && !isNone(iterator) && isNone(value) ? iterator : receiver, value, value) != SendResult::Return)
        return value;
    rt().returnValue = value;
    return rt().dictSymbol;
}
static JSValue takeReturnValue() { return rt().returnValue.take(); }

static JSValue getAsyncIter(JSValue object)
{
    if (!typeOf(object)->am_aiter)
        return typeError("'async for' requires an object with __aiter__ method, got %.100s", object);
    JSValue iterator = TRY(typeOf(object)->am_aiter(object));
    return typeOf(iterator)->am_anext ? iterator : typeError("'async for' received an object from __aiter__ that does not implement __anext__: %.100s", iterator);
}

static JSValue getAsyncNext(JSValue iterator)
{
    if (!typeOf(iterator)->am_anext)
        return typeError("'async for' requires an iterator with __anext__ method, got %.100s", iterator);
    JSValue next = TRY(typeOf(iterator)->am_anext(iterator));
    if (isAsyncGenerator(iterator))
        return next;
    JSValue awaitable = awaitableIterator(next);
    return awaitable ? awaitable : raiseFromCause(ty().TypeError, "'async for' received an invalid object from __anext__: %.100s", next);
}

static JSValue getAwaitable(JSValue object, int source)
{
    JSValue iterator = awaitableIterator(object);
    if (!iterator && source && !typeOf(object)->am_await)
        return typeError("'async with' received an object from %s that does not implement __await__: %.100s", source == 1 ? "__aenter__" : "__aexit__", object);
    if (isCoroutine(TRY(iterator)) && as<PyGenerator>(iterator)->delegate())
        return runtimeError("coroutine is being awaited already");
    return iterator;
}

static bool finishGenerator(PyGenerator* generator, int lasti)
{
    TRY(!generator->frame || mayHaveEffects());
    generator->finish(lasti);
    return true;
}

// Exceptions

static Failure reraise(JSValue error, int lasti)
{
    rt().reraiseLasti = lasti;
    return restoreError(error);
}
static bool seemToBeAt(int lasti) { return rt().reraiseLasti = lasti, true; }
static JSValue cleanupThrow(JSValue error) { return isInstanceOf(error, ty().StopIteration) ? orNone(as<PyStopIteration>(error)->value) : reraise(error, -1); }
static bool endAsyncFor(JSValue error) { return isInstanceOf(error, ty().StopAsyncIteration) || reraise(error, -1); }
static Owned swapHandledException(JSValue error)
{
    JSValue old = rt().handledException.leak();
    return rt().handledException.adopt(error), Owned { orNone(old) };
}
static JSValue caughtAt() { return jsNumber(rt().caughtLasti); }

static PyException* instantiate(JSValue error, const char* message)
{
    if (!isExceptionClass(error))
        return isException(error) || (error.isObject() && isException(unproxied(asObject(error)))) ? exceptionFromThrownValue(error) : typeError(message);
    JSValue instance = TRY(call(error));
    return isException(instance) ? exceptionFromThrownValue(instance) : typeError("calling %R should have returned an instance of BaseException, not %R", error, typeOf(instance));
}

static Failure raiseFrom(JSValue error, JSValue cause)
{
    if (!error)
        return unlessNone(rt().handledException) ? reraise(handledException(), -1) : runtimeError("No active exception to reraise");
    PyException* instance = TRY(instantiate(error, "exceptions must derive from BaseException"));
    if (cause)
        instance->setCause(isNone(cause) ? nullptr : TRY(instantiate(cause, "exception causes must derive from BaseException")));
    return isType(error) ? raiseObject(error, instance) : raiseInstance(instance);
}

static Values alternatives(const JSValue& types) { return isTuple(types) ? asTuple(types)->span() : Values { &types, 1 }; }
static bool checkCatchable(JSValue types) { return std::ranges::all_of(alternatives(types), isExceptionClass) || typeError("catching classes that do not inherit from BaseException is not allowed"); }
static Truth matchException(JSValue error, JSValue types) { return checkCatchable(types) ? Truth(exceptionMatches(error, types)) : std::nullopt; }

static JSValue splitGroup(JSValue error, JSValue types)
{
    bool isGroup = isInstanceOf(error, ty().BaseExceptionGroup);
    if (isNone(error) || (isGroup && exceptionMatches(error, types)))
        return tupleOf(error, None);
    if (exceptionMatches(error, types)) {
        JSValue group = TRY(call(ty().BaseExceptionGroup, emptyStr(), tupleOf(error)));
        addTraceback(as<PyException>(group), currentFrame(), frameInfoAt()->lasti);
        return tupleOf(group, None);
    }
    return isGroup ? callAttr(error, ID(split), types) : tupleOf(None, error);
}

static JSValue matchExceptionGroup(JSValue error, JSValue types)
{
    TRY(checkCatchable(types));
    for (JSValue type : alternatives(types))
        TRY(!TRY(isSubclass(type, ty().BaseExceptionGroup)) || typeError("catching ExceptionGroup with except* is not allowed. Use except instead."));
    JSValue pair = TRY(splitGroup(error, types));
    if (!isExactTuple(pair))
        return typeError("%.200s.split must return a tuple, not %.200s", error, pair);
    if (asTuple(pair)->size() < 2)
        return typeError("%.200s.split must return a 2-tuple, got tuple of size %zd", error, asTuple(pair)->size());
    for (JSValue part : asTuple(pair)->span().first(2))
        TRY(isNone(part) || isException(part) || typeError("%.200s.split must return exceptions or None, not %.200s", error, part));
    if (!isNone(asTuple(pair)->at(0)))
        rt().handledException = asTuple(pair)->at(0);
    return pair;
}

static JSValue stopIterationError(PyException* error)
{
    bool isAsync = isInstanceOf(error, ty().StopAsyncIteration);
    if (!isAsync && !isInstanceOf(error, ty().StopIteration))
        return error;
    int flags = frameInfoAt()->code->flags;
    if (isAsync && !(flags & CO_ASYNC_GENERATOR))
        return error;
    auto* result = as<PyException>(TRY(call(ty().RuntimeError, format("%s raised Stop%sIteration", flags & CO_ASYNC_GENERATOR ? "async generator" : flags & CO_COROUTINE ? "coroutine" : "generator", isAsync ? "Async" : ""))));
    result->setCause(error);
    result->context = error;
    return result;
}

static Failure unknownOpcode(int opcode) { return systemError("%U:%d: unknown opcode %d", currentFrame()->code->filename, currentFrame()->line(), opcode); }

static Failure invalidBytecode(JSValue code) { return systemError("invalid bytecode in %R", code); }

// Displays

static PyTuple* buildTuple(Values items) { return newTuple(items); }
static PyList* buildList(Values items) { return newList(items); }
static JSValue buildString(Values items) { return items.size() > 1 && items[0].isString() && asStr(items[0])->length() >= lengthWorthSharing ? concat(asStr(items[0]), asStr(TRY(join(emptyStr(), items.subspan(1))))) : join(emptyStr(), items); }
static PySet* buildSet(Values items)
{
    PySet* set = newSet();
    auto add = [&](JSValue& item) {
        ssize size = set->size();
        return TIDY(set->add(item)) && (set->size() > size || !isCounting(item) || (mayHaveEffects() && letGo(std::exchange(item, None))));
    };
    auto rest = spanConstCast<JSValue>(Values(std::to_address(std::ranges::find_if_not(spanConstCast<JSValue>(items), add)), std::to_address(items.end())));
    return rest.empty() ? set : (rt().attempt == Runtime::Attempt::None ? void(std::ranges::reverse(rest)) : void(), nullptr);
}
static PyDict* buildMap(Values items)
{
    PyDict* dict = newDict();
    TRY(dict->reserve(items.size() / 2, std::ranges::all_of(items.first(items.size() > 10 ? items.size() : !items.empty()) | std::views::stride(2), &JSValue::isString)));
    for (size_t i = 0; i < items.size(); i += 2)
        TRY(dict->set(items[i], items[i + 1]));
    return dict;
}
static JSValue newInterpolation(Values items) { return Py::newInterpolation(items[0], items[1], items.back().asInt32(), items.size() == 4 ? items[2] : emptyStr()); }
static PyTuple* listToTuple(PyList* list) { return list->toTuple(); }
static bool listAppend(PyList* list, JSValue item) { return list->append(item); }
static bool listExtend(PyList* list, JSValue items) { return list->extend(items) || (errorMatches(ty().TypeError) && !isIterable(items) && argumentsAsTuple(items)); }
static bool setAdd(JSValue set, JSValue item) { return isExactSet(set) ? as<PySet>(set)->add(item) : typeError("'%T' object is not a set", set); }
static bool setUpdate(PySet* set, JSValue items) { return set->update(items); }
static bool hasNoCells(JSValue dict) { return (isNativeDict(dict) && !as<PyDict>(dict)->absentCells) || mayHaveEffects(); }
static bool mapAdd(PyDict* dict, JSValue key, JSValue value) { return isDict(dict) ? hasNoCells(dict) && dict->set(key, value) : typeError("frozendict object does not support item assignment"); }
static Failure notAMapping(JSValue value, const char* message)
{
    TRY(errorMatches(ty().AttributeError));
    PyException* error = takeError();
    return hasAttr(value, ID(keys)) == false ? typeError(message, value) : chainError(error);
}
static bool dictUpdate(PyDict* dict, JSValue other) { return dict->merge(other) || notAMapping(other, "'%T' object is not a mapping"); }
static bool dictMerge(PyDict* dict, JSValue other, JSValue callable)
{
    JSValue duplicate;
    if (dict->merge(other, PyDict::Merge::KeepExisting, &duplicate))
        return true;
    if (!duplicate)
        return notAMapping(other, "Value after ** must be a mapping, not %T");
    JSString* name = functionStr(callable);
    return typeError("%U got multiple values for keyword argument '%S'", name ? name : STR("function"), duplicate);
}

// Names

static Maybe findIn(JSValue mapping, JSValue name)
{
    JSValue value = TRY(getOptionalItem(mapping, name));
    return isLazyImport(value) ? TRY(reifyLazyImport(value, name, mapping)) : value;
}
static JSValue loadBuiltin(JSValue builtins, JSValue name)
{
    JSValue value = TRY(findIn(builtins, name));
    return value ? value : raiseNameError(ty().NameError, nameErrorMessage, name);
}
static JSValue loadGlobal(PyFunction* function, JSValue name)
{
    JSValue value = TRY(findIn(function->globals, name));
    return value ? value : loadBuiltin(function->builtins, name);
}
static JSValue getGlobalCell(GlobalCell* cell) { return loadGlobal(frameInfoAt()->function, cell->name); }
static bool putGlobalCell(GlobalCell* cell, JSValue value) { return cell->owner->set(cell->name, value); }
static bool deleteGlobal(PyDict* globals, JSValue name) { return isDict(globals) ? TRY(globals->pop(name)) || raiseNameError(ty().NameError, nameErrorMessage, name) : typeError("frozendict object does not support item deletion"); }
static JSValue loadLocals(JSValue locals) { return locals ? locals : systemError("no locals found"); }
static JSValue loadName(JSValue locals, PyFunction* function, JSValue name)
{
    if (JSValue value = TRY(findIn(TRY(loadLocals(locals)), name)))
        return value;
    JSValue value = TRY(function->globals->find(name));
    return !value ? loadBuiltin(function->builtins, name) : isLazyImport(value) ? reifyLazyImport(value, name, function->globals) : value;
}
static bool storeName(JSValue locals, JSValue name, JSValue value) { return locals ? setItem(locals, name, value) : systemError("no locals found when storing %R", name); }
static bool deleteName(JSValue locals, JSValue name) { return locals ? delItem(locals, name) || raiseNameError(ty().NameError, nameErrorMessage, name) : systemError("no locals when deleting %R", name); }
static JSValue loadFromDictOrGlobals(JSValue dict, PyFunction* function, JSValue name)
{
    JSValue value = TRY(findIn(dict, name));
    return value ? value : loadGlobal(function, name);
}
static JSValue loadFromDictOrCell(JSValue dict, PyCell* cell, int slot)
{
    PyCode* code = frameInfoAt()->code;
    JSValue value = TRY(findIn(dict, code->localNames->at(slot)));
    return value ? value : cell->value ? cell->value.get() : raiseUnbound(code, slot);
}
static JSValue loadBuildClass(PyFunction* function)
{
    JSValue value = TRY(getOptionalItem(function->builtins, ID(__build_class__)));
    return value ? value : raise(ty().NameError, "__build_class__ not found");
}
static bool setUpAnnotations(JSValue locals)
{
    return locals ? SUCCEEDS(TRY(getOptionalItem(locals, ID(__annotations__)))) || setItem(locals, ID(__annotations__), newDict()) : systemError("no locals found when setting up annotations");
}
static JSValue importIn(const FrameInfo& frame, bool mayWait, JSValue level, JSValue fromList, int oparg)
{
    SetForScope depth(rt().depthOfImporter, mayWait ? rt().depthBelowJS : -1);
    JSValue name = frame.code->names->at(oparg >> 2);
    if (oparg & 2)
        return Py::importName(frame.function->builtins, frame.function->globals, frame.locals(), name, fromList, level);
    return lazyImportName(frame.function->builtins, frame.function->globals, frame.locals(), name, fromList, level, oparg & 1);
}
static JSValue importName(JSValue level, JSValue fromList, int oparg) { return importIn(*frameInfoAt(), false, level, fromList, oparg); }
static JSValue importOrWait(JSValue level, JSValue fromList, int oparg)
{
    FrameInfo frame = *frameInfoAt();
    SetRootForScope outer(rt().unfinishedImport, JSValue()), retried(rt().retriedImport, rt().finishedImport.take());
    JSValue result = importIn(frame, rt().runningLoop && (frame.generator || frame.code == rt().codeThatMayWait), level, fromList, oparg);
    if (JSValue unfinished = rt().unfinishedImport.take(); unfinished) [[unlikely]]
        return TRY(beginToWait(unfinished)), rt().returnValue = unfinished, rt().dictSymbol;
    return result;
}
static bool importStar(JSValue module) { return Py::importStar(TRY(currentFrame()->localsObject()), module); }
static JSValue printExpression(JSValue value) { return call(sysAttr(ID(displayhook)), value); }

// Functions and calls

static PyFunction* makeFunction(JSValue code, PyFunction* parent)
{
    if (auto* linked = as<LinkedCode>(code); linked->type() == CellType && linked->builtinsCell && linked->hasBuiltinsIn(linked->builtinsCell->value))
        return PyFunction::create(linked, parent->globals, linked->builtins);
    JSValue builtins = TRY(builtinsFromGlobals(parent->globals));
    if (isCode(code))
        return PyFunction::create(LinkedCode::link(as<PyCode>(code), parent->globals, builtins), parent->globals, builtins);
    auto* linked = as<LinkedCode>(code);
    return PyFunction::create(!linked->globals || linked->builtins == builtins ? linked : LinkedCode::link(linked->code, parent->globals, builtins), parent->globals, builtins);
}
static JSValue setFunctionTypeParams(PyFunction* function, PyTuple* parameters)
{
    function->typeParams = parameters;
    return function;
}
static JSValue makeTypeVar(JSValue name) { return Py::makeTypeVar(name, { }, { }); }
static JSValue makeTypeVarWithBound(JSValue name, JSValue bound) { return Py::makeTypeVar(name, bound, { }); }
static JSValue makeTypeVarWithConstraints(JSValue name, JSValue constraints) { return Py::makeTypeVar(name, { }, constraints); }

static JSValue loadSpecial(JSValue object, int index)
{
    JSString* names[] = { ID(__enter__), ID(__exit__), ID(__aenter__), ID(__aexit__) };
    bool isUnbound;
    profileSite(object, names[index]);
    if (JSValue method = TRY(lookupSpecialMethod(object, names[index], isUnbound)))
        return calleeFor(method, object, isUnbound);
    auto has = [&](int other) {
        JSValue descriptor = typeOf(object)->lookup(names[other]);
        return descriptor && typeOf(descriptor)->tp_descr_get;
    };
    return typeError("'%T' object does not support the %scontext manager protocol (missed %U method)%s", object, index & 2 ? "asynchronous " : "", names[index], !has(index ^ 2) || !has(index ^ 3) ? ""
        : index & 2 ? " but it supports the context manager protocol. Did you mean to use 'with'?" : " but it supports the asynchronous context manager protocol. Did you mean to use 'async with'?");
}

static Failure wrongInitResult(JSValue result) { return typeError("__init__() should return None, not '%.200s'", result); }
static JSValue implicitSuper(JSValue super, JSValue type) { return super == ty().super && isProperType(type) ? type : newCell(TRY(call(super))); }
static JSValue explicitSuper(JSValue super, JSValue type, JSValue self) { return super == ty().super && isProperType(type) && !isNone(self) ? type : newCell(TRY(call(super, type, self))); }


static Owned keywordCallee(JSValue callee) { return { !callee.isObject() || isCounting(callee) || asObject(callee)->structure()->typeInfo().isPythonObject() ? callee : adaptToKeywords(asObject(callee)) }; }
static JSValue callWithUnpacking(JSValue callee, JSValue positional, PyDict* keywords)
{
    EnsureStillAliveScope operands[] { noteOwned(callee), noteOwned(positional), noteOwned(keywords) };
    ArgsBuffer buffer;
    PyTuple* tuple = TRY(argumentsAsTuple(positional));
    if (tuple != positional)
        Py::settle(), forgetOnce(positional), Py::settle();
    PoolMark mark;
    TRY_KEEPING(buffer.initialize(tuple->span(), keywords));
    rt().unpackedArguments = tuple;
    if (isFunction(callee) && buffer.hasOddKeywords && !buffer.args.checkKeywords())
        return mark.reset(), letGoInOrder({ { callee, tuple, keywords } }), JSValue();
    if (isFunction(callee))
        return callFunction(as<PyFunction>(callee), { }, buffer.args, nullptr, true);
    JSValue result = mark.returning(apply(callee, buffer.args));
    buffer.values.clear(), forgetOnce(keywords), forgetOnce(tuple);
    return noteOwned(afterPendingWork({ (extractFromPool(result), Py::settle(), result) }));
}

// Patterns

static Truth hasTypeFlag(JSValue value, int flag) { return typeOf(value)->has(flag); }

static JSValue matchKeys(JSValue mapping, PyTuple* keys)
{
    if (!keys->size())
        return keys;
    JSValue get = TRY(getAttr(mapping, ID(get)));
    PySet* seen = newSet();
    JSValue missing = ty().object->allocate();
    PyTuple* values = newTuple(keys->size());
    for (ssize i = 0; JSValue key : tidily(*keys)) {
        TRY(TRY(seen->contains(key)) ? valueError("mapping pattern checks duplicate key (%R)", key) : seen->add(key));
        values->set(i, TRY(call(get, key, missing)));
        if (values->at(i++) == missing)
            return None;
    }
    return values;
}

static JSValue matchClass(Values operands)
{
    JSValue subject = operands[0];
    if (!isType(operands[1]))
        return typeError("class pattern must refer to a class");
    PyType* type = asType(operands[1]);
    PyTuple* keywords = asTuple(operands[2]);
    ssize count = operands[3].asInt32();
    if (!TRY(isInstance(subject, operands[1])))
        return None;
    PyTuple* result = newTuple(count + keywords->size());
    JSValue names = count ? TRY(getOptionalAttr(operands[1], ID(__match_args__))) : JSValue();
    if (names && !isExactTuple(names))
        return typeError("%s.__match_args__ must be a tuple (got %s)", type, names);
    if (ssize allowed = names ? asTuple(names)->size() : type->has(MatchSelf); allowed < count)
        return typeError("%s() accepts %zd positional sub-pattern%s (%zd given)", type, allowed, allowed == 1 ? "" : "s", count);
    PySet* seen = count && result->size() > 1 ? newSet() : nullptr;
    for (ssize i = 0, mark = pool.size; i < result->size(); ++i, drainPool(mark)) {
        JSValue name = i >= count ? keywords->at(i - count) : names ? asTuple(names)->at(i) : JSValue();
        if (name && !isExactStr(name))
            return typeError("__match_args__ elements must be strings (got %s)", name);
        if (name && seen)
            TRY(TRY(seen->contains(name)) ? typeError("%s() got multiple sub-patterns for attribute %R", type, name) : seen->add(name));
        result->set(i, TRY_OR(return None, name ? TRY(getOptionalAttr(subject, name)) : subject));
    }
    return result;
}

// For optimized code

static PyTuple* toTuple(JSValue value) { return Py::toTuple(value); }
// The values start with `self` and the names of the keywords.
static Args argsIn(Values values) { return { values.data() + 2, std::ssize(values) - 2 - (values[1] ? asTuple(values[1])->size() : 0), std::bit_cast<PyTuple*>(values[1]) }; }
static JSValue callNative(Values values, int, const MethodDef* def)
{
    TRY(def->writes != Tables || !isDict(values[0]) || hasNoCells(values[0]));
    JSValue result = def->function(values[0], argsIn(values));
    return def->writes == Everything && (rt().hasPendingWork.load(std::memory_order_relaxed) & Runtime::Events) ? noteOwned(afterPendingWork({ extractFromPool(result) })) : result;
}
static JSValue initialize(Values values, int, PyType* type) { return initializeInstance(type, noteOwned(values[0]), argsIn(values)); }
static bool needsNoInitialization(JSValue object) { return typeOf(object)->tp_init == objectInit && typeOf(object)->tp_new != objectNew; }
static JSValue newDerivedTuple(PyType* type, JSValue items) { return ty().tuple->tp_new(type, { items }); }
struct Borrowed : Owned { };
static Borrowed dictGet(PyDict* dict, JSValue key, JSValue otherwise) { return { hasNoCells(dict) ? TRY(dict->find(key)) ?: otherwise : JSValue() }; }
static Borrowed dictGetItem(PyDict* dict, JSValue key) { return dictGet(dict, key, { }); }
// These two leave it to the caller to count.
static Borrowed dictReplace(PyDict* dict, JSValue key, JSValue value)
{
    JSValue old = retained(TRY(dictGet(dict, key, None).value));
    return { dict->set(key, value) ? release(value), old : (release(old), JSValue()) };
}
static bool moveToList(PyList* list, JSValue item) { return list->append(item) && (ownsItems(list) ? release(item) : void(), true); }
static PyDict* collectKeywords(Values items) { return buildMap(items) ?: (fatalError("out of memory"), nullptr); }
static Truth dictContains(PyDict* dict, JSValue key) { return dict->contains(key); }
static Truth setContains(PySet* set, JSValue key) { return typeOf(set)->sq_contains(set, key); }
static bool setNativeItem(JSValue object, JSValue key, JSValue value)
{
    auto slot = typeOf(object)->mp_ass_subscript;
    return (slot == ty().dict->mp_ass_subscript ? hasNoCells(object) : slot == ty().list->mp_ass_subscript || (slot && typeOf(object)->bf_getbuffer)) && slot(object, key, value);
}

static Owned callSlowly(CallFrame* callee)
{
    if (JSFunction* notYetCompiled = functionOrNull(callee->jsCallee())) {
        Owned result = enterInPlaceOf(callee, notYetCompiled);
        rt().comesFromCallee = !result.value && rt().comesFromRunningCode;
        return result.value || callee->callerFrame()->codeBlock() ? void() : releaseArguments(callee->callerFrame()), result;
    }
    prepareToCallInstances(callee->jsCallee());
    return { JSValue::decode(callIndirectly(callee)) };
}
static void takeOver(int first, std::initializer_list<JSValue> operands)
{
    Ownership owned { static_cast<int32_t>(vm().pythonWords[static_cast<int>(Word::OwnedOperands)]) };
    for (int i = 0; i < std::ssize(operands); ++i)
        (first + i < 0 ? owned.bits & owned.This : owned.hasArgument(first + i)) && noteOwned(operands.begin()[i]);
}
static JSValue callDictGet(PyDict* dict, JSValue key, JSValue otherwise) { return takeOver(-1, { dict, key, otherwise }), TRY(dict->find(key)) ?: otherwise; }
static Truth callIsInstance(JSValue object, JSValue types) { return takeOver(0, { object, types }), isInstance(object, types); }
static PyType* callType(JSValue object) { return takeOver(0, { object }), shownTypeOf(object); }
static JSValue callRange(JSValue a, JSValue b, JSValue c) { return takeOver(0, { a, b, c }), ty().range->tp_vectorcall(ty().range, { std::data({ a, b, c }), 1 + !!b + !!c, nullptr }); }
static bool unbind(JSValue* object, JSValue callee) { return takesThis(callee) || letGo(std::exchange(*object, None)); }
static AttributeCell* cellOfFunction(JSValue instance, JSString* name) { return isFunction(orNone(typeOf(instance)->lookup(name))) && typeOf(instance)->version ? AttributeCell::ensure(typeOf(instance), name, AttributeCell::IsMethod) : nullptr; }
static JSValue getItemAndRemember(JSValue object, JSValue key)
{
    if (hasJSType(object, PyInstanceType))
        typeOf(object)->getItemCell = cellOfFunction(object, ID(__getitem__));
    return getItem(object, key);
}
static bool setItemAndRemember(JSValue object, JSValue key, JSValue value)
{
    if (hasJSType(object, PyInstanceType))
        typeOf(object)->setItemCell = cellOfFunction(object, ID(__setitem__));
    return setItem(object, key, value);
}
static Borrowed borrowType(JSValue object) { return { shownTypeOf(object) }; }
static JSValue orEnd(JSValue item) { return item || hasError() ? item : rt().dictSymbol; }
static JSValue step(JSValue iterator) { return shapeOf(iterator) > Shape::Range ? orEnd(rawNext(iterator)) : JSValue(); }
static Borrowed nextKey(PyDictIterator* iterator) { return { !iterator->dict || hasNoCells(iterator->dict) ? orEnd(TYPE(dict_keyiterator)->tp_iternext(iterator)) : JSValue() }; }
static JSValue newEnumerate(JSValue iterable, JSValue start) { return TYPE(enumerate)->tp_vectorcall(TYPE(enumerate), { iterable, start }); }
static JSValue newZip(JSValue a, JSValue b, JSValue c) { return TYPE(zip)->tp_new(TYPE(zip), { std::data({ a, b, c }), 2 + !!c, nullptr }); }
static JSValue newReversed(JSValue sequence) { return TYPE(reversed)->tp_new(TYPE(reversed), { sequence }); }
static JSValue conclude(Values values, int, int bits) { return unlessDeferred(Py::conclude(static_cast<Operation>(bits >> 1), bits & 1, { values[0] }, values[1], values[2])); }
static bool goesFirst(JSValue self, JSValue other) { return typeOf(self) == typeOf(other) || !typeOf(other)->isSubtypeOf(shownTypeOf(self)); }

template<typename T> static T decode(EncodedJSValue bits, EncodedJSValue next)
{
    if constexpr (std::same_as<T, Values>)
        return { std::bit_cast<const JSValue*>(bits), static_cast<size_t>(next) };
    else if constexpr (std::same_as<T, int>)
        return static_cast<int>(bits);
    else
        return std::bit_cast<T>(bits);
}
static ALWAYS_INLINE JSValue encode(JSValue value) { return extractFromPool(value); }
static ALWAYS_INLINE JSValue encode(JSCell* value) { return extractFromPool(value); }
static ALWAYS_INLINE JSValue encode(PyType* value) { return extractFromPool(value); }
static ALWAYS_INLINE JSValue encode(Owned result) { return drainPool(), result.value; }
static ALWAYS_INLINE JSValue encode(EncodedJSValue result) { return JSValue::decode(result); } // The pool belongs to whatever has called JavaScript.
static ALWAYS_INLINE JSValue encode(Failure) { return drainPool(), JSValue(); }
static ALWAYS_INLINE JSValue encode(bool success) { return drainPool(), noneIf(success); }
static ALWAYS_INLINE JSValue encode(Truth value) { return drainPool(), pyBool(value); }

template<bool mayDefer, typename T> static ALWAYS_INLINE T finish(T result)
{
    if constexpr (mayDefer && std::convertible_to<Failure, T>)
        return unlessDeferred(result);
    return result;
}
template<auto function, bool mayDefer = false> static ALWAYS_INLINE EncodedJSValue run(EncodedJSValue a, EncodedJSValue b, EncodedJSValue c)
{
    return [&]<typename Result, typename... Parameters>(Result (*)(Parameters...)) ALWAYS_INLINE_LAMBDA {
        JSValue result = [&]<size_t... i>(std::index_sequence<i...>) ALWAYS_INLINE_LAMBDA { return encode(finish<mayDefer>(function(decode<Parameters>(!i ? a : i == 1 ? b : c, b)...))); }(std::index_sequence_for<Parameters...>());
        if constexpr (std::same_as<void(Parameters...), void(Values)>)
            result || rt().attempt == Runtime::Attempt::None ? void(std::ranges::for_each(decode<Values>(a, b) | std::views::reverse, releaseInOrder)) : void();
        return Py::settle(), JSValue::encode(result);
    }(function);
}
template<auto function, bool mayDefer> static NEVER_INLINE SYSV_ABI EncodedJSValue adapt(EncodedJSValue a, EncodedJSValue b, EncodedJSValue c) { return run<function, mayDefer>(a, b, c); }

// Of the instruction, in place of the optimized code.
template<auto function> JSValue doTheRest(JSValue result, JSValue, JSValue, JSValue) { return result; }
template<> JSValue doTheRest<dictReplace>(JSValue old, JSValue, JSValue, JSValue value) { return Py::retain(value), releaseLater(old), None; }
template<> JSValue doTheRest<moveToList>(JSValue, JSValue list, JSValue item, JSValue) { return ownsItems(list.asCell()) ? Py::retain(item) : void(), None; }
template<> JSValue doTheRest<listExtend>(JSValue, JSValue, JSValue, JSValue result) { return retained(result); }

template<auto function> constexpr bool isUsedByJS = false;
template<> constexpr bool isUsedByJS<dictGet> = true;
template<auto function, unsigned writes> static NEVER_INLINE SYSV_ABI EncodedJSValue attempt(EncodedJSValue a, EncodedJSValue b, EncodedJSValue c)
{
    TRY_KEEPING(c || !isUsedByJS<function>);
    Runtime& runtime = rt();
    ASSERT(!vm().pythonHasToSettle);
    runtime.attempt = Runtime::Attempt::Running;
    bool hasEffects = writes & ~Identities;
    if constexpr (std::same_as<decltype(function), JSValue (*)(Values, int, const MethodDef*)>)
        hasEffects = std::bit_cast<const MethodDef*>(c)->writes;
    EncodedJSValue result = run<function>(a, b, c);
    auto outcome = std::exchange(runtime.attempt, Runtime::Attempt::None);
    if (outcome == Runtime::Attempt::Running && result && !vm().pythonHasToSettle) [[likely]]
        return result;
    constexpr bool hasConsumedOperands = std::invocable<decltype(function), Values>;
    ASSERT(!result || outcome != Runtime::Attempt::Failed || !(hasEffects || hasConsumedOperands));
    if (result && (hasEffects || hasConsumedOperands))
        return vm().pythonHasToSettle = true, runtime.completedResult = doTheRest<function>(JSValue::decode(result), JSValue::decode(a), JSValue::decode(b), JSValue::decode(c)), EncodedJSValue();
    if constexpr (!std::same_as<typename FunctionTraits<std::remove_const_t<decltype(function)>>::ResultType, Borrowed>)
        release(JSValue::decode(result));
    clearError(), settleQuietly();
    return { };
}

// What leaves nothing to clean up. The result is empty if it takes more.
static ALWAYS_INLINE JSValue valueIn(JSValue dict, JSValue key, JSValue otherwise = { })
{
    ssize index = indexOfQuickly(as<PyDict>(dict), key);
    return index >= 0 ? as<PyDict>(dict)->table->entries()[index].value : index == PyDict::notFound ? otherwise : JSValue();
}
static ALWAYS_INLINE JSValue isInDict(JSValue dict, JSValue key)
{
    ssize index = indexOfQuickly(as<PyDict>(dict), key);
    return index == undecided ? JSValue() : pyBool(index >= 0);
}
static ALWAYS_INLINE JSValue isInSet(JSValue set, JSValue key)
{
    ssize hash = hashQuickly(key);
    return hash == -1 ? JSValue() : pyBool(!!TRY(entryQuickly(as<PySet>(set), key, hash))->key);
}
static ALWAYS_INLINE Values itemsIfPlain(JSValue sequence) { return isExactTuple(sequence) ? asTuple(sequence)->span() : hasJSType(sequence, ArrayType) && ownsItems(sequence.asCell()) ? Values(asList(sequence)->data(), asList(sequence)->size()) : Values(); }
static ALWAYS_INLINE JSValue isIn(JSValue container, JSValue item)
{
    if (hasJSType(container, PyDictType))
        return isInDict(container, item);
    if (hasJSType(container, PySetType))
        return typeOf(container)->spec ? isInSet(container, item) : JSValue();
    Values items = itemsIfPlain(container);
    for (JSValue candidate : items) {
        if (candidate == item || (!(candidate.isInt32() && item.isInt32()) && TRY_KEEPING(compareQuickly(TRY_KEEPING(candidate), item, EQ))))
            return True;
    }
    return items.data() ? False : JSValue();
}
template<bool counts> static ALWAYS_INLINE JSValue putInDict(JSValue object, JSValue key, JSValue value)
{
    auto* dict = as<PyDict>(object);
    ssize hash = hashQuickly(key), index = hash == -1 || dict->absentCells || !countsAndLives(dict) ? undecided : indexOfQuickly(dict, key, hash);
    if (index < 0)
        return noneIf(index == PyDict::notFound && dict->table->usable && dict->insertNew(key, hash, value) && (counts || (release(value), true)));
    JSValue old = dict->table->entries()[index].value;
    TRY_KEEPING(!counts || !isCounting(old) || lifeOf(old.asCell()) >= 2 * Life::one);
    vm().writeBarrier(dict, dict->table->entries()[index].value = value);
    return counts ? Py::retain(value), release(old), None : old;
}
static ALWAYS_INLINE JSValue attributeInDict(JSCell* object, AttributeCell* cell)
{
    if (JSValue value = cell->kind == cell->Property || cell->kind == cell->Inherited ? TRY_KEEPING(cell->property(object)) : JSValue()) [[unlikely]]
        return (cell->flavor & cell->IsMethod ? hasJSType(value, JSFunctionType) : !mayNeedBinding(value)) ? value : JSValue();
    PyDict* dict = TRY_KEEPING(cell->kind == AttributeCell::InDict ? dictAtHand(object) : nullptr);
    DictEntry* entry = TRY_KEEPING(!dict->absentCells && dict->table->hasOnlyStringKeys) ? entryOfName(dict->table, cell->name, cell->hash) : nullptr;
    return entry ? entry->value : as<AttributeCell>(cell->target)->value.get();
}
static ALWAYS_INLINE JSValue sharedAttribute(JSCell* object, JSValue name, unsigned flavor)
{
    auto& entry = *TRY_KEEPING(sharedEntryFor(object, name, flavor));
    return entry.offset ? entry.offset & 1 ? JSValue() : slotAt(object, entry.offset) : static_cast<AttributeCell*>(entry.cell)->value.get() ?: attributeInDict(object, static_cast<AttributeCell*>(entry.cell));
}
static ALWAYS_INLINE JSValue attributeAtSite(JSValue object, AttributeCell* cell, unsigned flavor)
{
    return retained(TRY_KEEPING(cell)->kind == AttributeCell::Shared ? sharedAttribute(object.asCell(), cell->name, flavor) : attributeInDict(object.asCell(), cell));
}
static ALWAYS_INLINE JSValue putByEntry(JSCell* object, const PyAttributeCache::Entry* entry, JSValue value)
{
    JSCell* owner = object;
    JSValue* slot = &slotAt(object, TRY_KEEPING(entry)->offset);
    if (auto* cell = static_cast<AttributeCell*>(entry->cell); !entry->offset) {
        PyDict* dict = TRY_KEEPING(cell->kind == AttributeCell::InDict ? dictAtHand(object) : nullptr);
        DictEntry* found = TRY_KEEPING(!dict->absentCells && dict->table->hasOnlyStringKeys) ? entryOfName(dict->table, cell->name, cell->hash) : nullptr;
        if (!found)
            return noneIf(dict->table->usable && countsAndLives(dict) && dict->insertNew(cell->name, cell->hash, value));
        owner = dict, slot = &found->value;
    }
    TRY_KEEPING(!(entry->offset & 1) && countsAndLives(owner) && (!isCounting(*slot) || lifeOf(slot->asCell()) >= 2 * Life::one));
    Py::retain(value), release(std::exchange(*slot, value));
    if (entry->offset && entry->newStructureID)
        object->setStructure(vm(), entry->newStructureID.decode());
    return vm().writeBarrier(owner, value), None;
}
template<auto function> constexpr bool quickly = false;
#define QUICKLY(function) template<> constexpr auto quickly<function> = []([[maybe_unused]] JSValue a, [[maybe_unused]] JSValue b, [[maybe_unused]] JSValue c) ALWAYS_INLINE_LAMBDA -> JSValue
#define DEFINE(op) QUICKLY(compare##op) { return pyBool(compareQuickly(a, b, op)); }; QUICKLY(test##op) { return pyBool(compareQuickly(a, b, op)); };
DEFINE(LT) DEFINE(LE) DEFINE(EQ) DEFINE(NE) DEFINE(GT) DEFINE(GE)
#undef DEFINE
QUICKLY(dictGet) { return valueIn(a, b, c); };
QUICKLY(dictGetItem) { return valueIn(a, b); };
QUICKLY(dictContains) { return isInDict(a, b); };
QUICKLY(setContains) { return isInSet(a, b); };
QUICKLY(firstIndex) { return hasJSType(a, ArrayType) && !typeIfKnown(a) ? JSValue() : firstIndex(a); };
QUICKLY(addsAsInts) { return addsAsInts(a, b); };
QUICKLY(errorOfSum) { return b.isNumber() ? errorOfSum(a, b, c) : JSValue(); };
QUICKLY(compensate) { return compensate(a, b); };
QUICKLY(contains) { return isIn(a, b); };
QUICKLY(doesNotContain) { return pyBool(TRY_KEEPING(isIn(a, b)).isFalse()); };
QUICKLY(getItem) {
    if (hasJSType(a, PyDictType))
        return retained(valueIn(a, b));
    Values items = itemsIfPlain(a);
    size_t index = TRY_KEEPING(b.isInt32()) * b.asInt32() + (b.asInt32() < 0) * items.size();
    return index < items.size() ? retained(items[index]) : JSValue();
};
QUICKLY(dictReplace) { return putInDict<false>(a, b, c); };
QUICKLY(mapAdd) { return hasJSType(a, PyDictType) ? putInDict<true>(a, b, c) : JSValue(); };
QUICKLY(setItem) { return hasJSType(a, PyDictType) ? putInDict<true>(a, b, c) : JSValue(); };
QUICKLY(setAdd) {
    ssize hash = hashQuickly(b);
    SetEntry* entry = TRY(hash != -1 && hasJSType(a, PySetType) && isExactSet(a) && (as<PySet>(a)->fill + 1) * 5 < as<PySet>(a)->mask * 3 ? entryQuickly(as<PySet>(a), b, hash) : nullptr);
    return entry->key ? void() : as<PySet>(a)->occupy(*entry, b, hash), None;
};
QUICKLY(getAttrAtSite) { return attributeAtSite(a, std::bit_cast<AttributeCell*>(b), 0); };
QUICKLY(getMethodAtSite) { return attributeAtSite(a, std::bit_cast<AttributeCell*>(b), AttributeCell::IsMethod); };
QUICKLY(cachedGetAttr) { return a.isCell() ? retained(sharedAttribute(a.asCell(), b, 0)) : JSValue(); };
QUICKLY(cachedLoadMethod) { return a.isCell() ? retained(sharedAttribute(a.asCell(), b, AttributeCell::IsMethod)) : JSValue(); };
QUICKLY(putAttrAtSite) {
    auto* entry = TRY_KEEPING(std::bit_cast<const PyAttributeCache::Entry*>(c));
    return putByEntry(a.asCell(), entry->structureID ? entry : sharedEntryFor(a.asCell(), static_cast<AttributeCell*>(entry->cell)->name, AttributeCell::IsPut), b);
};
QUICKLY(cachedSetAttr) { return a.isCell() ? putByEntry(a.asCell(), sharedEntryFor(a.asCell(), b, AttributeCell::IsPut), c) : JSValue(); };
QUICKLY(poll) { return clearStackBelow(), JSValue(); };
QUICKLY(borrowType) { return shown(TRY_KEEPING(typeIfKnown(a))); };
QUICKLY(isInstance) { return isInstanceOfAny(rt(), TRY_KEEPING(typeIfKnown(a)), b); };
template<auto function, auto otherwise> static SYSV_ABI EncodedJSValue tryQuickly(EncodedJSValue a, EncodedJSValue b, EncodedJSValue c) { return JSValue::encode(quickly<function>(JSValue::decode(a), JSValue::decode(b), JSValue::decode(c))) ?: otherwise(a, b, c); }
template<auto function, auto otherwise> constexpr auto entryOf = otherwise;
template<auto function, auto otherwise> requires(std::is_class_v<decltype(quickly<function>)>) constexpr auto entryOf<function, otherwise> = tryQuickly<function, otherwise>;

constexpr bool looksIntoContainers(Operation op)
{
    using enum Operation;
    return op < enter || (op >= toBool && op <= getAwaitable) || (op >= listExtend && op <= dictMerge) || op == matchKeys || op == matchClass || op == forIterOfAny || (op >= toList && op <= isInstance) || (op >= newEnumerate && op <= newDerivedTuple) || op == getItemAndRemember || op == setItemAndRemember;
}
#define ENTRY(name) reinterpret_cast<const void*>(entryOf<name, adapt<name, looksIntoContainers(Operation::name)>>),
static const void* const table[] = { FOR_EACH_PY_OPERATION(ENTRY) };
#define CASE(name, reads, writes) case Operation::name: return reinterpret_cast<const void*>(entryOf<name, attempt<name, writes>>);
static const void* attemptOf(Operation operation)
{
    switch (operation) {
    FOR_EACH_PY_ATTEMPT(CASE)
    default: return nullptr;
    }
}

} // namespace Operations

const void* const* operationTable() { return Operations::table; }
const void* attemptOf(Operation operation) { return Operations::attemptOf(operation); }

} // namespace JSC::Py
