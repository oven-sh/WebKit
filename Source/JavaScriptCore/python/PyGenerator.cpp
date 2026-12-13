#include "config.h"
#include "PyRemoteDebugging.h"

#include "BytecodeStructs.h"
#include "InlineCallFrame.h"
#include "UnlinkedFunctionCodeBlock.h"

namespace JSC::Py {

static const char* kindOf(PyGenerator* self) { return isCoroutine(self) ? "coroutine" : isAsyncGenerator(self) ? "async generator" : "generator"; }
static bool isFinished(PyGenerator* self) { return self->stateValue() == PyGenerator::Finished; }
static bool isRunning(PyGenerator* self) { return self->stateValue() == PyGenerator::Running; }
static bool isCreated(PyGenerator* self) { return self->stateValue() == PyGenerator::Created; }
static bool isResumableDelegate(JSValue value) { return isGenerator(value) || isCoroutine(value); }

PyTuple* coroutineOrigin(int depth)
{
    PyList* origin = newList();
    forEachShownFrame(0, [&](PyFunction*, PyCode* code, int lasti) { return depth-- > 0 && origin->append(tupleOf(code->filename, jsNumber(code->lineAt(lasti)), code->name)); });
    return origin->toTuple();
}

static bool closesSilently(PyGenerator* self) { return !self->delegate() && self->currentYield().closesSilently && !isUnwindingMonitored(self->code); }
bool PyGenerator::needsFinalizing()
{
    return !isFinished(this) && (frame || hooksInitialized || (isSuspended() ? !closesSilently(this) : code->flags & CO_COROUTINE));
}

PyGenerator* newGenerator(PyCallee* callee, JSValue locals)
{
    TRY(!rt().coroutineOriginTrackingDepth || mayHaveEffects());
    LinkedCode* linked = callee->linked;
    PyCode* code = linked->code;
    if (!linked->resumeFunction)
        linked->resumeFunction = newCallee(linked, Form::Resume, nullptr);
    PyType* type = typeOfGenerators(rt(), code);
    unsigned slotCount = code->slotCount() + code->stackSize;
    auto* self = makeCell<PyGenerator>(type->instanceStructure(), sizeof(PyGenerator) + slotCount * sizeof(JSValue));
    std::fill_n(self->slots(), slotCount, JSValue());
    vm().mutatorFence();
    self->slotCount = slotCount;
    initialize(self->state, jsNumber(PyGenerator::Created), self->resumeFunction, linked->resumeFunction.get(), self->function, callee->function.get(), self->code, code, self->name, callee->function->name.get(),
        self->qualname, callee->function->qualname.get(), self->locals, locals);
    if (rt().coroutineOriginTrackingDepth && type == ty().coroutine)
        self->originOrFinalizer = coroutineOrigin(rt().coroutineOriginTrackingDepth);
    return self;
}

PyGenerator* suspendModule(PyCallee* callee, int unit)
{
    LinkedCode* linked = callee->linked;
    PyGenerator* self = TRY(newGenerator(callee, callee->function->globals));
    linked->keepTranslation(Form::Resume, monitoringIfInstrumented(linked->code), TRY_KEEPING(translate(self->resumeFunction.get())));
    auto yields = spanReinterpretCast<const LinkedCode::Yield>(linked->yields->span());
    return moveCurrentFrameTo(self), self->state = jsNumber(std::ranges::find(yields, unit - 1, &LinkedCode::Yield::unit) - yields.begin()), self;
}

JSValue PyGenerator::delegate() { return isSuspended() && currentYield().isDelegating ? slots()[code->slotCount() + currentYield().depth - 2] : JSValue(); }

JSValue PyGenerator::unfinishedImport() { return isSuspended() && code->instructionAt(currentYield().unit + 1).op == Op::IMPORT_NAME ? slots()[code->slotCount() + currentYield().depth - 1] : JSValue(); }
static JSValue awaited(PyGenerator* self) { return orNone(self->unfinishedImport() ? awaitedByImport(self->unfinishedImport()) : self->delegate()); }

int PyGenerator::lasti()
{
    int unit = isSuspended() ? currentYield().unit : 0;
    while (!isSuspended() && code->isResumable() && code->instructionAt(unit).op != Op::RETURN_GENERATOR)
        unit = code->instructionAt(unit).next;
    return (unit + 1) * 2;
}

void PyGenerator::finish(int lasti)
{
    if (int position = isSuspended() ? currentYield().positionOfHandledException : -1; position >= 0)
        thrown.adopt(std::exchange(slots()[code->slotCount() + position], { }));
    if (frame) {
        frame->savedLasti = lasti < code->firstTraceable * 2 ? code->firstTraceable * 2 + 2 : lasti;
        if (!isUnique(frame))
            frame->saveSlots(), rt().owners.rejuvenate(frame);
        else
            frame->function.clear(), frame->locals.clear();
        frame->generator.clear();
        frame.clear();
    }
    state = jsNumber(Finished);
    willRemove(this, { slots(), slotCount });
    std::fill_n(slots(), slotCount, JSValue());
    willRemove(this, { { thrown.leak(), function.leak(), locals.leak() } });
}

JSValue cannotResume(PyGenerator* self) { return isRunning(self) ? valueError("%s already executing", kindOf(self)) : isCoroutine(self) ? runtimeError("cannot reuse already awaited coroutine") : None; }

SendResult generatorSend(PyGenerator* self, JSValue argument, JSValue& result)
{
    if (isCreated(self) && argument && !isNone(argument))
        result = typeError("can't send non-None value to a just-started %s", kindOf(self));
    else
        result = self->stateValue() < 0 ? cannotResume(self) : resume(self, argument);
    return !result ? SendResult::Error : isFinished(self) ? SendResult::Return : SendResult::Next;
}

static JSValue send(PyGenerator* self, JSValue argument)
{
    JSValue result;
    if (generatorSend(self, argument, result) != SendResult::Return)
        return result;
    return isAsyncGenerator(self) ? raiseObject(ty().StopAsyncIteration) : raiseStopIteration(result);
}

static JSValue advance(PyGenerator* self)
{
    JSValue result;
    return generatorSend(self, None, result) != SendResult::Return ? result : isNone(result) ? JSValue() : raiseStopIteration(result);
}

static auto asIfRunning(PyGenerator* self, const auto& function)
{
    if (self->frame)
        self->frame->savedLasti = self->lasti();
    JSValue state = self->state;
    self->state = jsNumber(PyGenerator::Running);
    auto result = function();
    self->state = state;
    return result;
}

void checkSignalsOnResumption(PyGenerator* self, CallFrame* callFrame)
{
    if (self->stateValue() < 0 || self->delegate() || !callFrame->uncheckedArgument(0))
        return rt().hasPendingWork ? vm().interruptPython() : void();
    TRY_VOID(!asIfRunning(self, checkSignals));
    JSValue sent = callFrame->uncheckedArgument(0);
    self->thrown = newCell(takeError());
    callFrame->setArgument(0, { });
    release(sent);
}

static JSValue close(PyGenerator*);
static void settleBeforeResuming(PyGenerator* self, PoolMark& mark) { asIfRunning(self, [&] { return mark.reset(), settle(), true; }); }

static bool closeDelegate(PyGenerator* self, JSValue delegate)
{
    PoolScope poolScope;
    return asIfRunning(self, [&] {
        if (isResumableDelegate(delegate))
            return !!close(as<PyGenerator>(delegate));
        Maybe method = getOptionalAttr(delegate, ID(close));
        if (!method)
            reportUnraisable("Exception ignored while closing generator %R", delegate);
        return !method || !*method || call(*method);
    });
}

static JSValue close(PyGenerator* self)
{
    if (self->stateValue() < 0)
        return isRunning(self) ? cannotResume(self) : None;
    TRY(checkStack(" while closing a generator"));
    JSValue delegate = self->delegate();
    if (isCreated(self) || closesSilently(self)) {
        self->finish(self->frame ? self->lasti() : 0);
        return None;
    }
    PoolMark mark;
    bool isPlain = !delegate || closeDelegate(self, delegate);
    if (isPlain && unlessNone(rt().handledException))
        raiseObject(ty().GeneratorExit);
    self->thrown = hasError() ? takeError() : None;
    settleBeforeResuming(self, mark);
    JSValue result;
    if (generatorSend(self, { }, result) == SendResult::Next)
        return mark.reset(), settle(), runtimeError("%s ignored GeneratorExit", kindOf(self));
    return result ? result : noneIf(swallow(ty().GeneratorExit));
}

bool raiseArguments(const Args& args)
{
    JSValue error = args[0];
    JSValue traceback = unlessNone(args.get(2));
    if (traceback && !isExactly(traceback, ty().traceback))
        return typeError("throw() third argument must be a traceback object");
    if (JSValue value = args.get(1); isExceptionClass(error))
        return normalizeError(error, value, traceback), !restoreError(error, value, traceback);
    if (!isException(error))
        return typeError("exceptions must be classes or instances deriving from BaseException, not %s", error);
    if (unlessNone(args.get(1)))
        return typeError("instance exception may not have a separate value");
    if (restoreError(exceptionFromThrownValue(error)); traceback)
        currentError()->traceback = as<PyTraceback>(traceback);
    return true;
}

static JSValue throwIn(PyGenerator* self, bool closesOnExit, Values args)
{
    if (self->stateValue() < 0) {
        cannotResume(self) && raiseArguments(args);
        return { };
    }
    PoolMark mark;
    JSValue target = self->delegate(), mode = pyBool(closesOnExit);
    if (target && closesOnExit && exceptionMatches(args[0], ty().GeneratorExit))
        closeDelegate(self, std::exchange(target, { }));
    else if (target && !isResumableDelegate(target))
        mode = None, target = TRY(asIfRunning(self, [&] { return getOptionalAttr(target, ID(throw)); }));
    TRY(target || hasError() || asIfRunning(self, [&] { return raiseArguments(args); }));
    self->thrown = target ? tupleOf(target, mode, newTuple(args)) : JSValue(takeError());
    return settleBeforeResuming(self, mark), send(self, { });
}

// Returns what the delegate yields, if it handles the exception.
JSValue throwInto(PyGenerator* self, JSValue isHandlingException)
{
    JSValue thrown = self->thrown.take();
    if (isExactly(thrown, ty().cell))
        return raiseInstance(as<PyException>(as<PyCell>(thrown)->value));
    if (isNone(thrown))
        thrown = exceptionNew(ty().GeneratorExit, { });
    if (isTuple(thrown)) {
        JSValue target = asTuple(thrown)->at(0);
        Values args = asTuple(asTuple(thrown)->at(2))->span();
        if (JSValue result = !isNone(asTuple(thrown)->at(1)) ? throwIn(as<PyGenerator>(target), asTuple(thrown)->at(1).isTrue(), args) : apply(target, Args(args)))
            return result;
        thrown = takeError();
    }
    isHandlingException.isTrue() ? raiseInstance(as<PyException>(thrown)) : restoreError(thrown);
    if (hasEverMonitored())
        monitorError(Events::PY_THROW, *frameInfoAt()), rt().comesFromCallee = true;
    return { };
}

static JSValue throwMethod(PyGenerator* self, Values args)
{
    TRY(checkPositional("throw", args.size(), 1, 3));
    TRY(args.size() == 1 || deprecationWarning("the (type, exc, tb) signature of throw() is deprecated, use the single-arg signature instead."));
    return throwIn(self, true, args);
}

bool clearGeneratorFrame(PyGenerator* self)
{
    if (!isCreated(self))
        return isFinished(self) || runtimeError(isRunning(self) ? "cannot clear an executing frame" : "cannot clear an suspended frame");
    self->finish(self->frame ? self->lasti() : 0);
    if (self->code->flags & CO_COROUTINE)
        warnUnawaited(self);
    return true;
}

static JSValue audited(PyGenerator* self, JSString* name, JSValue value) { return noted(value), AUDIT("object.__getattr__", self, name) ? value : JSValue(); }
static JSValue frameOrNone(PyGenerator* self) { return isFinished(self) ? None : frameOf(self); }
static JSValue stateName(PyGenerator* self, const char* prefix) { return intern(format("%s_%s", prefix, isCreated(self) ? "CREATED" : isRunning(self) ? "RUNNING" : isFinished(self) ? "CLOSED" : "SUSPENDED")); }

PY_TYPE(generator, "generator", PyGenerator, object)
SLOT(generator, tp_repr)(PyGenerator* self) { return format("<%s object %S at %p>", self, self->qualname, self); }
USE_SLOT(generator, tp_iternext, advance)
SLOT(generator, tp_finalize)(PyGenerator* self)
{
    if (isFinished(self))
        return;
    ErrorSaver saver;
    if (isAsyncGenerator(self) && self->originOrFinalizer && !self->isClosed) {
        if (!call(self->originOrFinalizer, self))
            reportUnraisable("Exception ignored while finalizing generator %R", self);
    } else if ((self->code->flags & CO_COROUTINE) && isCreated(self))
        warnUnawaited(self);
    else if (!close(self))
        reportUnraisable("Exception ignored while closing generator %R", self);
}
DEF(generator, send)(PyGenerator* self, JSValue value) { return send(self, value); }
DEF(generator, throw, "($self, /, *args)")(PyGenerator* self, Values args) { return throwMethod(self, args); }
DEF(generator, close)(PyGenerator* self) { return close(self); }
DEF(generator, __sizeof__)(PyGenerator* self) { return pyInt(typeOf(self)->basicSize + 8 * self->slotCount); }
GETTER(generator, __name__)(PyGenerator* self) { return self->name; }
SETTER(generator, __name__)(PyGenerator* self, JSValue value) { return value && isStr(value) ? !!(self->name = value) : typeError("__name__ must be set to a string object"); }
GETTER(generator, __qualname__)(PyGenerator* self) { return self->qualname; }
SETTER(generator, __qualname__)(PyGenerator* self, JSValue value) { return value && isStr(value) ? !!(self->qualname = value) : typeError("__qualname__ must be set to a string object"); }
GETTER(generator, gi_yieldfrom)(PyGenerator* self) { return orNone(self->delegate()); }
GETTER(generator, gi_running)(PyGenerator* self) { return pyBool(isRunning(self)); }
GETTER(generator, gi_frame)(PyGenerator* self) { return audited(self, ID(gi_frame), frameOrNone(self)); }
GETTER(generator, gi_suspended)(PyGenerator* self) { return pyBool(self->isSuspended()); }
GETTER(generator, gi_code)(PyGenerator* self) { return audited(self, ID(gi_code), self->code); }
GETTER(generator, gi_state)(PyGenerator* self) { return stateName(self, "GEN"); }

// Coroutines

static bool isAwaitableItself(JSValue value) { return isCoroutine(value) || (isGenerator(value) && (as<PyGenerator>(value)->code->flags & CO_ITERABLE_COROUTINE)); }

JSValue awaitableIterator(JSValue object)
{
    if (isAwaitableItself(object))
        return object;
    if (!typeOf(object)->am_await)
        return TRY(awaitIfThenable(object)) ?: typeError("'%.100s' object can't be awaited", object);
    JSValue result = TRY(typeOf(object)->am_await(object));
    if (isAwaitableItself(result))
        return typeError("%T.__await__() must return an iterator, not coroutine", object);
    return isIterator(result) ? result : typeError("%T.__await__() must return an iterator, not %T", object, result);
}

struct PyAwaitable : PyObject {
    PY_CELL(PyAwaitable, PyObject)
    PY_FIELDS(PyGenerator*, generator, JSValue, value)
    static JSValue create(PyType* type, PyGenerator* generator, JSValue value)
    {
        auto* self = makeCell<PyAwaitable>(type->instanceStructure(), sizeof(PyAwaitable));
        return initialize(self->generator, generator, self->value, value), type->tp_finalize ? watch(self) : void(), self;
    }
    bool needsFinalizing() { return state == Initial; }
    bool checkCanStart(const char* method)
    {
        if (state != Initial || !generator->isRunningAsync)
            return true;
        state = Closed;
        return runtimeError("%s(): asynchronous generator is already running", method);
    }
    void start()
    {
        state = Started;
        generator->isRunningAsync = true;
    }
    JSValue closeUnless(JSValue result)
    {
        if (!result) {
            state = Closed;
            generator->isRunningAsync = false;
        }
        return result;
    }
    enum { Initial, Started, Closed } state { Initial };
};

PY_TYPE(coroutine_wrapper, "coroutine_wrapper", PyAwaitable, object)
SLOT(coroutine_wrapper, tp_iternext)(PyAwaitable* self) { return advance(self->generator); }
DEF(coroutine_wrapper, send)(PyAwaitable* self, JSValue value) { return send(self->generator, value); }
DEF(coroutine_wrapper, throw, "($self, /, *args)")(PyAwaitable* self, Values args) { return throwMethod(self->generator, args); }
DEF(coroutine_wrapper, close)(PyAwaitable* self) { return close(self->generator); }

PY_TYPE(coroutine, "coroutine", PyGenerator, object)
SHARE(coroutine, generator, tp_repr, tp_finalize, send, throw, close, __sizeof__, __name__, __qualname__)
SLOT(coroutine, am_await)(PyGenerator* self) { return PyAwaitable::create(TYPE(coroutine_wrapper), self, { }); }
MEMBER(coroutine, cr_origin, originOrFinalizer)
GETTER(coroutine, cr_await)(PyGenerator* self) { return awaited(self); }
GETTER(coroutine, cr_running)(PyGenerator* self) { return pyBool(isRunning(self)); }
GETTER(coroutine, cr_frame)(PyGenerator* self) { return audited(self, ID(cr_frame), frameOrNone(self)); }
GETTER(coroutine, cr_code)(PyGenerator* self) { return audited(self, ID(cr_code), self->code); }
GETTER(coroutine, cr_suspended)(PyGenerator* self) { return pyBool(self->isSuspended()); }
GETTER(coroutine, cr_state)(PyGenerator* self) { return stateName(self, "CORO"); }

// Asynchronous generators

PY_TYPE(wrapped_value, "async_generator_wrapped_value", PyAwaitable, object, DisallowInstantiation | ImmutableType)
JSValue wrapAsyncValue(JSValue value) { return PyAwaitable::create(TYPE(wrapped_value), nullptr, value); }
static bool isWrapped(JSValue value) { return value && isExactly(value, TYPE(wrapped_value)); }
static bool hasStopped() { return errorMatches(ty().StopAsyncIteration) || errorMatches(ty().GeneratorExit); }

static JSValue unwrapValue(PyGenerator* generator, JSValue result)
{
    if (result && !isWrapped(result))
        return result;
    generator->isClosed |= hasStopped();
    generator->isRunningAsync = false;
    return result ? restoreError(call(ty().StopIteration, as<PyAwaitable>(result)->value)) : Failure();
}

static JSValue closeAwaitable(PyAwaitable* self, JSValue (*throwFunction)(PyAwaitable*, Values))
{
    if (JSValue type = ty().GeneratorExit; self->state != PyAwaitable::Closed && throwFunction(self, { &type, 1 }))
        return runtimeError("coroutine ignored GeneratorExit");
    return noneIf(!hasError() || swallow(ty().StopIteration) || swallow(ty().StopAsyncIteration) || swallow(ty().GeneratorExit));
}

PyGenerator* generatorOfAwaitable(Process& process, JSCell* cell) { return process(static_cast<PyAwaitable*>(cell)->generator); }
const ClassInfo* classOfAwaitables() { return PyAwaitable::info(); }
PY_TYPE(asend, "async_generator_asend", PyAwaitable, object)
static bool checkSend(PyAwaitable* self) { return self->state == PyAwaitable::Closed ? runtimeError("cannot reuse already awaited __anext__()/asend()") : self->checkCanStart("anext"); }
static JSValue sendWithoutUnwrapping(PyAwaitable* self, JSValue value)
{
    if (self->state == PyAwaitable::Initial && isNone(value))
        value = self->value;
    self->start();
    return send(self->generator, value);
}
DEF(asend, send)(PyAwaitable* self, JSValue value) { return checkSend(self) ? self->closeUnless(unwrapValue(self->generator, sendWithoutUnwrapping(self, value))) : JSValue(); }
SendResult asyncGeneratorSend(JSValue awaitable, JSValue argument, JSValue& result)
{
    auto* self = as<PyAwaitable>(awaitable);
    result = { };
    TRY(checkSend(self));
    if (!isWrapped(result = sendWithoutUnwrapping(self, argument)))
        return self->closeUnless(unwrapValue(self->generator, result)) ? SendResult::Next : SendResult::Error;
    self->closeUnless({ });
    result = as<PyAwaitable>(result)->value;
    return SendResult::Return;
}
DEF(asend, throw, "($self, /, *args)")(PyAwaitable* self, Values args)
{
    TRY(checkSend(self));
    if (self->state == PyAwaitable::Initial)
        self->start();
    return self->closeUnless(unwrapValue(self->generator, throwMethod(self->generator, args)));
}
DEF(asend, close)(PyAwaitable* self) { return closeAwaitable(self, asend_throw); }
USE_SLOT(asend, am_await, selfIter)
SLOT(asend, tp_iternext)(PyAwaitable* self) { return asend_send(self, None); }
SLOT(asend, tp_finalize)(PyAwaitable* self)
{
    if (self->state == PyAwaitable::Initial)
        warnUnawaited(self->generator, ID(asend));
}

// The value is the arguments of athrow() with the first at the end, or empty for aclose().
PY_TYPE(athrow, "async_generator_athrow", PyAwaitable, object)
static bool checkNotClosed(PyAwaitable* self) { return self->state != PyAwaitable::Closed || runtimeError("cannot reuse already awaited aclose()/athrow()"); }
static JSValue finishStep(PyAwaitable* self, JSValue result)
{
    if (self->value)
        return self->closeUnless(unwrapValue(self->generator, result));
    return self->closeUnless(isWrapped(result) ? runtimeError("async generator ignored GeneratorExit") : hasStopped() ? raiseObject(ty().StopIteration) : result);
}
DEF(athrow, send)(PyAwaitable* self, JSValue value)
{
    TRY(checkNotClosed(self));
    PyGenerator* generator = self->generator;
    if (!isFinished(generator) && self->state == PyAwaitable::Started)
        return self->value ? unwrapValue(generator, send(generator, value)) : finishStep(self, send(generator, value));
    TRY(isFinished(generator) || self->checkCanStart(self->value ? "athrow" : "aclose"));
    if (isFinished(generator) || generator->isClosed) {
        self->state = PyAwaitable::Closed;
        return raiseObject(isFinished(generator) ? ty().StopIteration : ty().StopAsyncIteration);
    }
    if (!isNone(value))
        return runtimeError("can't send non-None value to a just-started coroutine");
    self->start();
    generator->isClosed = !self->value;
    PyTuple* args = newTuple((self->value ? asTuple(self->value) : tupleOf(ty().GeneratorExit))->span());
    std::rotate(args->data(), args->data() + args->size() - 1, args->data() + args->size());
    return finishStep(self, throwIn(generator, false, args->span()));
}
DEF(athrow, throw, "($self, /, *args)")(PyAwaitable* self, Values args)
{
    TRY(checkNotClosed(self) && self->checkCanStart(self->value ? "athrow" : "aclose"));
    if (self->state == PyAwaitable::Initial)
        self->start();
    return finishStep(self, throwMethod(self->generator, args));
}
DEF(athrow, close)(PyAwaitable* self) { return closeAwaitable(self, athrow_throw); }
USE_SLOT(athrow, am_await, selfIter)
SLOT(athrow, tp_iternext)(PyAwaitable* self) { return athrow_send(self, None); }
SLOT(athrow, tp_finalize)(PyAwaitable* self)
{
    if (self->state == PyAwaitable::Initial)
        warnUnawaited(self->generator, self->value ? ID(athrow) : ID(aclose));
}

static bool runHooks(PyGenerator* self)
{
    if (self->hooksInitialized)
        return true;
    self->hooksInitialized = true;
    watch(self);
    self->originOrFinalizer = rt().asyncGeneratorFinalizer;
    return !rt().asyncGeneratorFirstIteration || call(rt().asyncGeneratorFirstIteration, self);
}

PY_TYPE(async_generator, "async_generator", PyGenerator, object)
SHARE(async_generator, generator, tp_repr, tp_finalize, __sizeof__, __name__, __qualname__)
DEF(async_generator, asend)(PyGenerator* self, JSValue value) { return runHooks(self) ? PyAwaitable::create(TYPE(asend), self, value) : JSValue(); }
DEF(async_generator, athrow, "($self, /, *args)")(PyGenerator* self, Values args)
{
    TRY(args.size() <= 1 || deprecationWarning("the (type, exc, tb) signature of athrow() is deprecated, use the single-arg signature instead."));
    TRY(runHooks(self) && checkPositional("athrow", args.size(), 1, 3));
    PyTuple* value = newTuple(args);
    std::rotate(value->data(), value->data() + 1, value->data() + value->size());
    return PyAwaitable::create(TYPE(athrow), self, value);
}
DEF(async_generator, aclose)(PyGenerator* self) { return runHooks(self) ? PyAwaitable::create(TYPE(athrow), self, { }) : JSValue(); }
USE_SLOT(async_generator, am_aiter, selfIter)
SLOT(async_generator, am_anext)(PyGenerator* self) { return async_generator_asend(self, None); }
GETTER(async_generator, ag_running)(PyGenerator* self) { return pyBool(self->isRunningAsync); }
GETTER(async_generator, ag_await)(PyGenerator* self) { return awaited(self); }
GETTER(async_generator, ag_frame)(PyGenerator* self) { return audited(self, ID(ag_frame), frameOrNone(self)); }
GETTER(async_generator, ag_code)(PyGenerator* self) { return audited(self, ID(ag_code), self->code); }
GETTER(async_generator, ag_suspended)(PyGenerator* self) { return pyBool(self->isSuspended()); }
GETTER(async_generator, ag_state)(PyGenerator* self) { return stateName(self, "AGEN"); }

#include "PyGenerator.inc"

} // namespace JSC::Py
