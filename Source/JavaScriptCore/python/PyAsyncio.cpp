#include "config.h"
#include "PyInterop.h"
#include "FrameTracers.h"
#include "MicrotaskQueue.h"
#include "PyRemoteDebugging.h"

namespace JSC::Py {

#define IMPORT(function, module, name) static JSValue function() { return STATE(importAttr(STR(module), ID(name))); }
IMPORT(policyGetter, "asyncio.events", _get_event_loop_policy) IMPORT(futureRepr, "asyncio.base_futures", _future_repr) IMPORT(invalidStateError, "asyncio.exceptions", InvalidStateError) IMPORT(cancelledError, "asyncio.exceptions", CancelledError)
IMPORT(taskRepr, "asyncio.base_tasks", _task_repr) IMPORT(taskGetStack, "asyncio.base_tasks", _task_get_stack) IMPORT(taskPrintStack, "asyncio.base_tasks", _task_print_stack)
IMPORT(coroutineTest, "asyncio.coroutines", iscoroutine) IMPORT(extractStack, "traceback", extract_stack)
extern TypeSpec Context_spec;
static Failure invalidState(const char* text) { return raise(TRY(invalidStateError()), text); }
static bool isCancellation(JSValue error) { return !isInstanceOf(error, ty().Exception) && asDict(rt().modules)->get(STR("asyncio.exceptions")) && exceptionMatches(error, cancelledError()); }
static bool isRequestToExit(JSValue error) { return isInstanceOf(error, ty().KeyboardInterrupt) || isInstanceOf(error, ty().SystemExit); }
PyException* asynchronousOriginOf(PyException* error)
{
    PyException* result = nullptr;
    for (int i = TRY_KEEPING(isRequestToExit(error)); error && i < 100; ++i, error = error->context)
        result = isRequestToExit(error) && (error->isAsynchronous || (rt().hasHandledInterrupt && isInstanceOf(error, ty().KeyboardInterrupt))) ? error : result;
    return result;
}
bool isNoFailure(JSValue reason) { return hasJSType(reason, ErrorInstanceType) && !isForeign(reason) && (EntryFromOutside(), ErrorSaver(), isCancellation(reason)); }

// The object of the event loop of the embedder is blank until a program asks for it.
PY_STATIC(ambientIfMade, &thisFile)
static JSValue ambient() { return ambientIfMade() ?: (rt().ambientSelector = -1, ambientIfMade() = ty().object->allocate()); }
static JSValue ambientObject() { return rt().ambientSelector < 0 ? JSValue() : ambientIfMade(); }
static bool isOutsideEventLoop() { return isMainThread() && !rt().ownsVM && !rt().isInEventLoop; }
static bool isBelow(Callers callers) { return rt().depthBelowJS && (rt().unseenCallers >= callers || embedder.depthOfCallbacks(global()) > rt().forgottenCallbacks || (innermostCaller(callers) ?: rt().forgottenCaller) != rt().forgottenCaller); }
void forgetCallers() { rt().ownsVM || (rt().unseenCallers = { }, rt().forgottenCallbacks = embedder.depthOfCallbacks(global()), rt().forgottenCaller = vm().isEntered() ? innermostCaller(Callers::Native) : nullptr); }
static bool canRunEventLoop() { return isOutsideEventLoop() && (rt().depthBelowJS <= rt().depthOfLoop || ((!rt().runningLoop || !rt().depthBelowJS || rt().context.get().asCell() == rt().contextOfLoop) && !isBelow(Callers::Native))); }
static JSValue keepEventLoopAlive(bool value)
{
    if (TRY(!value || willUseEventLoop()) && std::exchange(rt().keepsEventLoopAlive, value) != value)
        embedder.keepEventLoopAlive(global(), value);
    return isMainThread() ? void() : didCallJS(), None;
}
PY_STATIC(ambientType, &thisFile)
static JSValue exposed(JSValue loop)
{
    static constexpr MethodDef keepAliveDef { "keep_alive", [](JSValue, const Args&) { return keepEventLoopAlive(true); } };
    static constexpr MethodDef handOverDef { "hand_over", [](JSValue, const Args&) { return ambientObject() && canRunEventLoop() && !rt().runningLoop ? keepEventLoopAlive(false), ambientIfMade().take() : None; } };
    TRY_OR(return loop, loop && loop == ambientIfMade() && !ambientObject());
    SetRootForScope notRunning(rt().runningLoop, JSValue());
    SetForScope notImplied(rt().isInEventLoop, true);
    if (PyDict* globals = ambientType() ? nullptr : newModule(STR("asyncio.ambient"))->dict.get()) {
        TRY(globals->set(ID(__builtins__), rt().builtins) && globals->set(ID(keep_alive), newBuiltin(keepAliveDef, None)) && globals->set(ID(hand_over), newBuiltin(handOverDef, None)) && evalCode(as<PyCode>(TRY(libraryCode("_ambient_loop", true))), globals, globals));
        ambientType() = ambientType() ?: globals->get(ID(AmbientEventLoop));
    }
    setClass(asObject(loop), asType(ambientType()));
    return rt().ambientSelector = TRY(toCInt(TRY(callMethod(loop, ID(_start))))), loop;
}
JSValue currentLoop() { return rt().runningLoop ?: isOutsideEventLoop() && !canRunEventLoop() ? ambient() : JSValue(); }
static JSValue runningLoop() { return rt().runningLoop ?: isOutsideEventLoop() && isBelow(Callers::Async) ? ambient() : runtimeError("no running event loop"); }
static JSValue eventLoop() { return currentLoop() ?: callMethod(call(policyGetter()), ID(get_event_loop)); }
struct InAmbientLoop {
    SetRootForScope<RootOffset> loop { rt().runningLoop, ambient() }, task { rt().runningTask, { } }, imports { rt().runningImports, { } };
    SetForScope<int> depth { rt().depthOfImporter, -1 };
    SetForScope<std::optional<int64_t>> order { rt().firstOrderToWaitFor, std::nullopt };
};

static bool callSoon(JSValue loop, JSValue function, JSValue argument, JSValue context, JSString* method = ID(call_soon))
{
    PoolScope poolScope;
    JSValue values[] = { function, argument ?: context, context };
    return !!applyMethod(exposed(loop), method, { values, 1 + !!argument, asTuple(LAZY(tupleOf(ID(context)))) });
}

struct PyFuture : PyObject {
    PY_CELL(PyFuture, PyObject)
    PY_FIELDS(JSValue, loop, JSValue, callback, JSValue, context, PyList*, moreCallbacks, JSValue, result, PyException*, exception, PyTraceback*, traceback, JSValue, sourceTraceback, JSValue, cancelMessage,
        JSValue, cancellation, JSValue, awaitedBy, JSPromise*, promise, JSPromise*, source, PyList*, toCancelFirst) // The one that it settles, and the one that settles it.
    void visitAllReferences(ReferenceVisitor& visitor)
    {
        bool isExact = typeOf(this)->spec;
        isExact ? void() : visitor.properties(this), visitor(loop, callback, context, moreCallbacks, result, exception, traceback, sourceTraceback, cancelMessage, cancellation, awaitedBy, promise, source, toCancelFirst), isExact ? visitor.properties(this) : void();
    }
    bool needsFinalizing() { return logsTraceback; }
    enum State : uint8_t { Pending, Cancelled, Finished };
    bool checkAlive() { return loop || runtimeError("Future object is not initialized."); }
    bool initialize(JSValue givenLoop)
    {
        if (loop)
            return runtimeError("%T object is already initialized", this);
        loop = isNone(givenLoop) ? TRY(eventLoop()) : givenLoop;
        if (TRY(isTrue(callMethod(exposed(loop), ID(get_debug)))) && !rt().isFinalizing)
            sourceTraceback = OWN(TRY(call(extractStack())));
        return true;
    }
    bool finish(State);
    bool setResult(JSValue value)
    {
        if (TRY(checkAlive()) && state != Pending)
            return invalidState("invalid state");
        result = value;
        return finish(Finished);
    }
    bool setException(JSValue error)
    {
        if (state == Pending && isExceptionClass(error))
            error = TRY(call(error));
        if (state != Pending || !isException(error))
            return state != Pending ? invalidState("invalid state") : typeError("invalid exception object");
        exception = as<PyException>(error);
        if (isInstanceOf(error, ty().StopIteration)) {
            exception = as<PyException>(exceptionNew(ty().RuntimeError, { STR("StopIteration interacts badly with generators and cannot be raised into a Future") }));
            exception->setCause(exception->context = as<PyException>(error));
        }
        traceback = exception->wholeTraceback();
        if ((logsTraceback = !promise))
            watch(this);
        return finish(Finished) || (logsTraceback = false);
    }
    JSValue newCancellation() { return cancellation ? cancellation.take() : unlessNone(cancelMessage) ? call(cancelledError(), cancelMessage) : call(cancelledError()); }
    JSValue outcome(bool raises = true) // Empty without an exception pending: see `exception`.
    {
        if (state != Finished)
            return state == Cancelled ? raiseObject(cancelledError(), TRY(newCancellation())) : invalidState("Result is not set.");
        logsTraceback = false;
        if (!exception)
            return result;
        exception->traceback = traceback.take();
        return raises ? raiseObject(typeOf(exception), exception) : JSValue();
    }
    JSValue outcomeAsItIs() { return outcome(false) ?: hasError() ? Failure() : restoreError(exception); }
    bool addCallback(JSValue function, JSValue itsContext)
    {
        if (!loop || state != Pending)
            return loop ? callSoon(loop, function, this, itsContext) : runtimeError("uninitialized Future object");
        if (!moreCallbacks && !callback) {
            callback = function;
            context = itsContext;
            return true;
        }
        if (!moreCallbacks)
            moreCallbacks = newList();
        return moreCallbacks->append(tupleOf(function, itsContext));
    }
    Truth cancel(JSValue message)
    {
        logsTraceback = false;
        if (state != Pending)
            return false;
        cancelMessage = message;
        return TRY(finish(Cancelled));
    }
    bool waitsForAny(State wanted) { return toCancelFirst && std::ranges::any_of(toCancelFirst->span(), [&](JSValue other) { return as<PyFuture>(other)->state == wanted; }); }
    bool addWaiter(JSValue waiter)
    {
        if (awaitedBy && !isAnySet(awaitedBy))
            awaitedBy = TRY(newSet(tupleOf(awaitedBy)));
        return awaitedBy ? as<PySet>(awaitedBy)->add(waiter) : !!(awaitedBy = waiter);
    }
    bool discardWaiter(JSValue waiter)
    {
        if (awaitedBy == waiter)
            awaitedBy.clear();
        return !awaitedBy || !isAnySet(awaitedBy) || as<PySet>(awaitedBy)->discard(waiter);
    }
    void report(JSValue message, JSString* role)
    {
        PoolScope poolScope;
        ErrorSaver saver;
        PyDict* details = newDict();
        TRY_VOID(details->set(ID(message), message) && (role == ID(task) || details->set(ID(exception), exception)) && details->set(role, this) && (!sourceTraceback || details->set(ID(source_traceback), sourceTraceback)));
        if (JSValue handler = getAttr(exposed(loop), ID(call_exception_handler)); handler && !call(handler, details))
            reportUnraisable("Exception ignored while calling asyncio function %R", handler);
    }
    // JavaScript does not hold on to what it waits for, nor does a loop to its tasks. A promise holds on to those that wait for it.
    void holdUnlessSettledByJS(JSValue future) { setHeld(!isFuture(future) || !as<PyFuture>(future)->source); }
    void setHeld(bool value)
    {
        TRY_VOID(loop && loop->isObject() && std::exchange(isHeld, value) != value);
        Symbol* key = HIDDEN_KEY;
        if (!hidden(asObject(loop), key))
            asObject(loop)->putDirect(Py::vm(), &key->uid(), lent(newCell(newDict())));
        PyDict* held = asDict(as<PyCell>(hidden(asObject(loop), key))->value);
        (value ? held->set(idOf(this), this) : held->remove(idOf(this))) ? void() : clearError();
    }
    void settlePromise()
    {
        PoolScope poolScope;
        setHeld(false);
        if (rt().futuresWithPromises.remove(this); state == Finished && !exception)
            promise->resolve(global(), Py::vm(), lent(result.get()));
        else
            promise->reject(Py::vm(), lent(exception ? addCompiledFrames(exception, promise), thrownValueFromException(exception) : cancellation.get() ?: newCancellation() ?: takeError()));
        didCallJS();
    }
    State state { Pending };
    bool logsTraceback { false };
    bool isBlocking { false };
    bool isHeld { false };
    bool isDoomed { false };
};

struct PyTask : PyFuture {
    PY_CELL(PyTask, PyFuture)
    PY_FIELDS(JSValue, waiter, JSValue, coroutine, JSValue, name, JSValue, taskContext, PyTuple*, importer) // The exception that it handles and the imports around it.
    void visitAllReferences(ReferenceVisitor& visitor) { Base::visitAllReferences(visitor), visitor(coroutine, taskContext, name, waiter, importer); }
    bool needsFinalizing() { return link || logsTraceback || state == Pending; }
    void willDie() { unregister(); }
    void enroll()
    {
        TRY_VOID(!link);
        if (state != Pending)
            watch(this);
        creator = serialNumberOf(rt().thread);
        if ((next = std::exchange(*(link = &rt().firstTask), this)))
            next->link = &next;
    }
    void unregister()
    {
        TRY_VOID(link);
        if ((*link = next))
            next->link = link;
        link = nullptr;
    }
    bool stepSoon(JSValue error, JSString* method = ID(call_soon));
    bool failSoon(const char* text, JSValue yielded) { return stepSoon(exceptionNew(ty().RuntimeError, { TRY(format(text, this, yielded)) })); }
    bool advance(JSValue error);
    bool waitFor(JSValue yielded);
    bool step(JSValue error);
    bool startEagerly(bool isInContext = false);
    PyTask* next { nullptr };
    PyTask** link { nullptr };
    uint64_t creator { 0 };
    int cancelCount { 0 };
    bool mustCancel { false };
    bool logsDestruction { false };
    bool isImporter { false };
    bool isImplied { false }; // By an import, or by a call from JavaScript.
};
RemoteTask taskAt(Process& process, PyTask* task) { return { process(task->coroutine), process(task->name), process(task->awaitedBy), process(task->next), process(task->creator) }; }
const ClassInfo* classOfTasks() { return PyTask::info(); }
bool isFuture(JSValue value) { return value.isCell() && value.asCell()->inherits<PyFuture>(); }
static bool isTask(JSValue value) { return value.isCell() && value.asCell()->classInfo() == PyTask::info(); }
static bool isExactFuture(JSValue value) { return isFuture(value) && typeOf(value)->spec; }
static JSValue loopOf(JSValue future)
{
    if (isExactFuture(future))
        return orNone(as<PyFuture>(future)->loop);
    JSValue getter = TRY(getOptionalAttr(future, ID(get_loop)));
    return getter ? callOnce(getter) : getAttr(future, ID(_loop));
}

bool PyFuture::finish(State newState)
{
    state = newState;
    if (isTask(this))
        static_cast<PyTask*>(this)->unregister();
    if (promise)
        settlePromise();
    if (callback && !SUCCEEDS(callSoon(loop, callback.take(), this, context.take())))
        return moreCallbacks.clear(), false;
    FOR_EACH(pair, moreCallbacks ? JSValue(moreCallbacks.take()) : emptyTuple())
        TRY(callSoon(loop, asTuple(pair)->at(0), this, asTuple(pair)->at(1)));
    return true;
}

struct PyFutureIterator : PyObject {
    PY_CELL(PyFutureIterator, PyObject)
    PY_FIELDS(PyFuture*, future)
};
PY_TYPE(FutureIter, "_asyncio.FutureIter", PyFutureIterator, object)
SendResult futureIteratorSend(JSValue iterator, JSValue& result)
{
    PyFuture* future = as<PyFutureIterator>(iterator)->future;
    if (future && future->state != PyFuture::Pending)
        return (result = future->loop ? future->outcome() : JSValue()) ? SendResult::Return : SendResult::Error;
    result = !future ? raiseStopIteration(None) : std::exchange(future->isBlocking, true) ? runtimeError("await wasn't used with future") : future;
    return result ? SendResult::Next : SendResult::Error;
}
SLOT(FutureIter, tp_iternext)(JSValue self)
{
    JSValue result;
    return futureIteratorSend(self, result) == SendResult::Return ? raiseStopIteration(result) : result;
}
DEF(FutureIter, send)(JSValue self, JSValue) { return FutureIter_tp_iternext(self); }
DEF(FutureIter, throw, "($self, type, value=<unrepresentable>, traceback=None, /)")(PyFutureIterator* self, JSValue type, JSValue value, JSValue traceback)
{
    TRY(!value || deprecationWarning("the (type, exc, tb) signature of throw() is deprecated, use the single-arg signature instead."));
    if (!isNone(traceback) && !isExactly(traceback, ty().traceback))
        return typeError("throw() third argument must be a traceback");
    if (!isExceptionClass(type) && (!isException(type) || unlessNone(value)))
        return typeError(isException(type) ? "instance exception may not have a separate value" : "exceptions must be classes deriving BaseException or instances of such a class");
    self->future.clear();
    isException(type) ? restoreError(type) : raiseObject(type, value);
    if (!isNone(traceback))
        currentError()->traceback = as<PyTraceback>(traceback);
    return { };
}
DEF(FutureIter, close)(PyFutureIterator* self) { return self->future.clear(), None; }

PY_TYPE(Future, "_asyncio.Future", PyFuture, object)
INIT(Future)(PyFuture* self, JSValue loop) { return self->initialize(loop); }
SLOT(Future, tp_repr)(PyFuture* self) { return self->checkAlive() ? call(futureRepr(), self) : JSValue(); }
SLOT(Future, tp_iter)(PyFuture* self)
{
    auto* iterator = make<PyFutureIterator>(TYPE(FutureIter));
    iterator->future = self;
    return self->checkAlive() ? iterator : nullptr;
}
USE_SLOT(Future, am_await, Future_tp_iter)
SLOT(Future, tp_finalize)(PyFuture* self)
{
    if (std::exchange(self->logsTraceback, false))
        self->report(format("%s exception was never retrieved", typeOf(self)->shortName()), ID(future));
}
DEF(Future, result)(PyFuture* self) { return self->loop ? self->outcome() : invalidState("Future object is not initialized."); }
DEF(Future, exception)(PyFuture* self)
{
    if (self->state != PyFuture::Finished)
        return self->state == PyFuture::Cancelled ? self->outcome() : invalidState(self->loop ? "Exception is not set." : "Future object is not initialized.");
    self->logsTraceback = false;
    return orNone(self->exception);
}
DEF(Future, set_result)(PyFuture* self, JSValue result) { return noneIf(self->setResult(result)); }
DEF(Future, set_exception)(PyFuture* self, JSValue error) { return noneIf(self->checkAlive() && self->setException(error)); }
DEF(Future, add_done_callback)(PyFuture* self, JSValue function, JSValue context) { return noneIf(self->addCallback(function, context ?: TRY(copyCurrentContext()))); }
DEF(Future, remove_done_callback)(PyFuture* self, JSValue function)
{
    bool removesFirst = TRY(self->checkAlive()) && self->callback && TRY(equals(self->callback, function));
    if (removesFirst)
        self->callback.clear(), self->context.clear();
    ssize count = self->moreCallbacks ? self->moreCallbacks->size() : 0;
    PyList* kept = newList();
    for (ssize i = 0, mark = pool.size; self->moreCallbacks && i < self->moreCallbacks->size(); ++i, drainPool(mark)) {
        JSValue pair = noted(self->moreCallbacks->at(i));
        TRY(TRY(equals(asTuple(pair)->at(0), function)) || kept->append(pair));
        if (count == 1 && kept->size())
            return pyInt(+removesFirst);
    }
    if (!kept->size() || !self->moreCallbacks)
        return self->moreCallbacks.clear(), pyInt(count + removesFirst);
    count = self->moreCallbacks->size();
    return self->moreCallbacks->replace(0, count, kept->span()) ? pyInt(count - kept->size() + removesFirst) : JSValue();
}
DEF(Future, cancel)(PyFuture* self, JSValue message)
{
    static constexpr MethodDef followDef { "follow", [](JSValue value, const Args&) {
        auto* future = as<PyFuture>(value);
        return noneIf(future->waitsForAny(PyFuture::Pending) || !future->waitsForAny(PyFuture::Cancelled) || future->cancel(future->cancelMessage));
    } };
    PyList* others = self->source && self->state == PyFuture::Pending ? futuresHoldingUp(self->source, self->loop) : nullptr;
    if (others && !others->size() && !vm().defaultMicrotaskQueue().isEmpty() && !std::exchange(self->isDoomed, true)) // It takes a job to wait for what is no promise.
        return self->cancelMessage = message, pyBool(TRY(callSoon(self->loop, TRY(getAttr(self, ID(cancel))), message, copyCurrentContext())));
    self->isDoomed = false;
    if (!others || !others->size())
        return self->checkAlive() ? pyBool(self->cancel(message)) : JSValue();
    self->cancelMessage = message, self->toCancelFirst = others;
    bool isAccepted = false;
    FOR_EACH(other, others)
        isAccepted |= TRY(as<PyFuture>(other)->addCallback(newBuiltin(followDef, self), copyCurrentContext())) && TRY(isTrue(callMethod(other, ID(cancel), message)));
    return pyBool(isAccepted);
}
DEF(Future, cancelled)(PyFuture* self) { return pyBool(self->state == PyFuture::Cancelled); }
DEF(Future, done)(PyFuture* self) { return pyBool(self->state != PyFuture::Pending); }
DEF(Future, get_loop)(PyFuture* self) { return self->checkAlive() ? exposed(self->loop) : JSValue(); }
DEF(Future, _make_cancelled_error)(PyFuture* self) { return self->newCancellation(); }
ONLY_WRITES(Future, Nothing, cancelled, done)
GETTER(Future, _state)(PyFuture* self) { return !self->checkAlive() ? nullptr : self->state == PyFuture::Pending ? ID(PENDING) : self->state == PyFuture::Cancelled ? ID(CANCELLED) : ID(FINISHED); }
GETTER(Future, _asyncio_future_blocking)(PyFuture* self) { return pyBool(self->isBlocking); }
SETTER(Future, _asyncio_future_blocking)(PyFuture* self, Given value) { return self->checkAlive() && (self->isBlocking = TRY(isTrue(value)), true); }
GETTER(Future, _loop)(PyFuture* self) { return exposed(orNone(self->loop)); }
GETTER(Future, _callbacks)(PyFuture* self)
{
    PyList* result = TRY(self->checkAlive()) && self->callback ? listOf(tupleOf(self->callback, self->context)) : newList();
    TRY(!self->moreCallbacks || result->extend(self->moreCallbacks->span()));
    return result->size() ? result : None;
}
GETTER(Future, _result)(PyFuture* self) { return self->checkAlive() ? orNone(self->result) : JSValue(); }
GETTER(Future, _exception)(PyFuture* self) { return self->checkAlive() ? orNone(self->exception) : JSValue(); }
GETTER(Future, _log_traceback)(PyFuture* self) { return self->checkAlive() ? pyBool(self->logsTraceback) : JSValue(); }
SETTER(Future, _log_traceback)(PyFuture* self, Given value) { return (TRY(isTrue(value)) ? valueError("_log_traceback can only be set to False") : !(self->logsTraceback = false)); }
GETTER(Future, _source_traceback)(PyFuture* self) { return orNone(self->sourceTraceback); }
GETTER(Future, _cancel_message)(PyFuture* self) { return orNone(self->cancelMessage); }
SETTER(Future, _cancel_message)(PyFuture* self, Given value) { return self->cancelMessage = value, true; }
GETTER(Future, _asyncio_awaited_by)(PyFuture* self) { return !self->awaitedBy ? None : newFrozenSet(isAnySet(self->awaitedBy) ? self->awaitedBy.get() : tupleOf(self->awaitedBy)); }

struct PyTaskStep : PyObject {
    PY_CELL(PyTaskStep, PyObject)
    PY_FIELDS(PyTask*, task, JSValue, error)
};
PY_TYPE(TaskStepMethWrapper, "_asyncio.TaskStepMethWrapper", PyTaskStep, object, DisallowInstantiation)
SLOT(TaskStepMethWrapper, tp_call)(PyTaskStep* self, const Args& args) { return args.isEmpty() ? noneIf(self->task->step(self->error)) : typeError("function takes no %s arguments", args.keywords ? "keyword" : "positional"); }
MEMBER(TaskStepMethWrapper, __self__, task)

bool PyTask::stepSoon(JSValue error, JSString* method)
{
    auto* wrapper = make<PyTaskStep>(TYPE(TaskStepMethWrapper));
    wrapper->task = this;
    wrapper->error = error;
    return callSoon(loop, wrapper, { }, taskContext, method);
}

static bool checkRunning(JSValue loop) { return (currentLoop() && isSameObject(currentLoop(), loop)) || runtimeError("loop %R is not the running loop", TRY(exposed(loop))); }
static bool enterTask(JSValue loop, JSValue task) { return checkRunning(loop) && (rt().runningTask ? runtimeError("Cannot enter into task %R while another task %R is being executed.", task, rt().runningTask) : !!(rt().runningTask = task)); }
static bool leaveTask(JSValue loop, JSValue task) { return checkRunning(loop) && (rt().runningTask != task ? runtimeError("Invalid attempt to leave task %R while task %R is entered.", task, orNone(rt().runningTask)) : !!rt().runningTask.take()); }
static JSValue swapTask(JSValue loop, JSValue task) { return checkRunning(loop) ? orNone(rt().runningTask.exchange(unlessNone(task))) : JSValue(); }

// What JavaScript calls send() or throw() is something else.
static JSValue stepOfThenable(JSValue thenable, JSString* name)
{
    JSValue found = TRY(isForeign(thenable)) ? typeOf(thenable)->lookup(name) : JSValue();
    return found && isFunction(found) ? found : asType(supportAttr(ID(Coroutine)))->lookup(name);
}
bool PyTask::advance(JSValue error)
{
    PoolScope poolScope;
    if (state != Pending)
        return raise(TRY(invalidStateError()), "__step(): already done: %R %R", this, orNone(error));
    if (mustCancel && (!error || !isCancellation(error)))
        error = TRY(newCancellation());
    bool comesFromCoroutine = error && waiter && isFuture(waiter) && coroutine == as<PyFuture>(waiter)->source;
    mustCancel = false;
    waiter.clear();
    if (!coroutine)
        return runtimeError("uninitialized Task object");
    JSValue value, step = stepOfThenable(coroutine, error ? ID(throw) : ID(send));
    if (comesFromCoroutine ? restoreError(error) : step || error ? !!(value = step ? call(step, coroutine, orNone(error)) : callMethod(coroutine, ID(throw), error)) : iterSend(coroutine, None, value) == SendResult::Next)
        return waitFor(value);
    if (value || ((step || error) && (value = takeStopIterationValue())))
        return std::exchange(mustCancel, false) ? !!cancel(cancelMessage) : setResult(value);
    TRY(!isTerminating());
    if (isCancellation(error = takeError()))
        return cancellation = error, !!cancel({ });
    bool stops = isRequestToExit(error) && (!isImplied || asynchronousOriginOf(as<PyException>(error)));
    as<PyException>(error)->hasStoppedEventLoop |= stops;
    return setException(error) && (!stops || restoreError(error));
}

static JSValue wakeUp(JSValue task, const Args& args)
{
    TRY(!isFuture(args[0]) || as<PyFuture>(args[0])->discardWaiter(task));
    bool hasResult = SUCCEEDS(isExactFuture(args[0]) ? as<PyFuture>(args[0])->outcome(false) : callAttr(args[0], ID(result)));
    return noneIf(as<PyTask>(task)->step(hasResult ? JSValue() : hasError() ? takeError() : noted(as<PyFuture>(args[0])->exception)));
}

bool PyTask::waitFor(JSValue yielded)
{
    static constexpr MethodDef wakeUpDef { "task_wakeup", wakeUp, MethodDef::Def, MethodDef::OneArgument };
    if (yielded == this || isNone(yielded))
        return isNone(yielded) ? stepSoon({ }) : failSoon("Task cannot await on itself: %R", yielded);
    bool isExact = isExactFuture(yielded);
    JSValue blocks = isExact ? pyBool(as<PyFuture>(yielded)->isBlocking) : unlessNone(TRY(getOptionalAttr(yielded, ID(_asyncio_future_blocking))));
    if (!blocks)
        return failSoon(TRY(isInstance(yielded, ty().generator)) ? "yield was used instead of yield from for generator in task %R with %R" : "Task got bad yield: %.0T%R", yielded);
    if (bool isAwaited = TRY(isTrue(blocks)), isOfLoop = (forgetOnce(blocks), SUCCEEDS(loop == TRY(loopOf(yielded)))); !isOfLoop || !isAwaited)
        return failSoon(isOfLoop ? "yield was used instead of yield from in task %R with %R" : "Task %R got Future %R attached to a different loop", yielded);
    TRY(!isFuture(yielded) || as<PyFuture>(yielded)->addWaiter(this));
    JSValue values[] = { newBuiltin(wakeUpDef, this), taskContext };
    TRY(isExact ? as<PyFuture>(yielded)->isBlocking = false, as<PyFuture>(yielded)->addCallback(values[0], values[1])
        : setAttr(yielded, ID(_asyncio_future_blocking), False) && applyMethod(yielded, ID(add_done_callback), { values, 1, tupleOf(ID(context)) }));
    forgetOnce(values[0]), waiter = yielded;
    if (promise)
        holdUnlessSettledByJS(yielded);
    mustCancel = mustCancel && !TRY(isTrue(callMethod(yielded, ID(cancel), orNone(cancelMessage))));
    return true;
}

bool PyTask::step(JSValue error)
{
    if (importer) [[unlikely]] {
        PyTuple* around = importer.take();
        SetRootForScope handled(rt().handledException, unlessNone(around->at(0))), imports(rt().runningImports, unlessNone(around->at(1)));
        bool success = step(error);
        return importer = state == Pending ? around : nullptr, success;
    }
    if (TRY(enterTask(loop, this)) && advance(error))
        return leaveTask(loop, this);
    PyException* failure = takeError();
    leaveTask(loop, this);
    return chainError(failure);
}

bool PyTask::startEagerly(bool isInContext)
{
    JSValue previous = TRY(swapTask(loop, this));
    enroll();
    if (!isInContext && !enterContext(taskContext)) {
        logsDestruction = false;
        swapTask(loop, previous);
        return unregister(), false;
    }
    bool success = advance({ });
    success &= SUCCEEDS(swapTask(loop, previous));
    success &= isInContext || exitContext(taskContext);
    if (state != Pending)
        coroutine.clear();
    return success;
}

PY_TYPE(Task, "_asyncio.Task", PyTask, Future)
SHARE(Task, Future, result, exception, add_done_callback, remove_done_callback, cancelled, done, _make_cancelled_error, tp_iter, am_await)
ONLY_WRITES(Task, Nothing, cancelled, done)
INIT(Task)(PyTask* self, JSValue coroutine, JSValue loop, JSValue name, JSValue context, bool isEager)
{
    if (TRY(self->initialize(loop)) && !isCoroutine(coroutine) && !TRY(isTrue(call(coroutineTest(), coroutine))))
        return typeError("a coroutine was expected, got %R", coroutine);
    if (!isNone(context) && typeOf(context) != TYPE(Context))
        return typeError("a contextvars.Context was expected, got %T", context);
    self->taskContext = isNone(context) ? TRY(copyCurrentContext()) : context;
    self->logsDestruction = true;
    self->coroutine = coroutine;
    self->name = isNone(name) ? pyInt(++rt().taskCount) : TRY(strObject(name));
    if (isEager && SUCCEEDS(TRY(callMethod(exposed(self->loop), ID(is_running))) == True) && (self->loop != ambientObject() || currentLoop() == self->loop))
        return self->startEagerly();
    return self->stepSoon({ }) && (self->enroll(), true);
}
SLOT(Task, tp_repr)(JSValue self) { return call(taskRepr(), self); }
SLOT(Task, tp_finalize)(PyTask* self)
{
    if (self->state == PyFuture::Pending && self->logsDestruction)
        self->report(STR("Task was destroyed but it is pending!"), ID(task));
    Future_tp_finalize(self);
}
DEF(Task, cancel)(PyTask* self, JSValue message)
{
    self->logsTraceback = false;
    if (self->state != PyFuture::Pending)
        return False;
    ++self->cancelCount;
    if (!self->waiter || !TRY(isTrue(callMethod(self->waiter, ID(cancel), message)))) {
        self->mustCancel = true;
        self->cancelMessage = message;
    }
    return True;
}
DEF(Task, cancelling)(PyTask* self) { return pyInt(self->cancelCount); }
DEF(Task, uncancel)(PyTask* self)
{
    if (self->cancelCount > 0 && !--self->cancelCount)
        self->mustCancel = false;
    return pyInt(self->cancelCount);
}
DEF(Task, get_stack)(JSValue self, JSValue limit) { return call(taskGetStack(), self, limit); }
DEF(Task, print_stack)(JSValue self, JSValue limit, JSValue file) { return call(taskPrintStack(), self, limit, file); }
DEF(Task, set_result)(JSValue, JSValue) { return runtimeError("Task does not support set_result operation"); }
DEF(Task, set_exception)(JSValue, JSValue) { return runtimeError("Task does not support set_exception operation"); }
DEF(Task, get_coro)(PyTask* self) { return orNone(self->coroutine); }
DEF(Task, get_context)(PyTask* self) { return orNone(self->taskContext); }
DEF(Task, get_name)(PyTask* self) { return self->name->isNumber() ? self->name = format("Task-%S", self->name) : orNone(self->name); }
DEF(Task, set_name)(PyTask* self, JSValue name) { return self->name = OWN(TRY(strObject(name))), None; }
GETTER(Task, _log_destroy_pending)(PyTask* self) { return pyBool(self->logsDestruction); }
SETTER(Task, _log_destroy_pending)(PyTask* self, Given value) { return (self->logsDestruction = TRY(isTrue(value)), true); }
GETTER(Task, _must_cancel)(PyTask* self) { return pyBool(self->mustCancel); }
GETTER(Task, _coro)(PyTask* self) { return orNone(self->coroutine); }
GETTER(Task, _fut_waiter)(PyTask* self) { return orNone(self->waiter); }

static JSValue otherTasks() { return STATE(call(importAttr(ID(weakref), ID(WeakSet)))); }
static JSValue otherEagerTasks() { return STATE(newSet()); }
static JSValue enroll(JSValue task, JSValue others) { return isTask(task) ? as<PyTask>(task)->enroll(), None : callMethod(others, ID(add), task); }
static JSValue unregister(JSValue task, JSValue others) { return isTask(task) ? as<PyTask>(task)->unregister(), None : callMethod(others, ID(discard), task); }
DEF(_asyncio, current_task)(JSValue loop)
{
    loop = isNone(loop) ? TRY(runningLoop()) : loop;
    JSValue result = currentLoop() == loop ? orNone(rt().runningTask) : JSValue();
    forEachThreadState([&](ThreadState& state) { result = result ?: state.runningLoop == loop ? state.runningTask : JSValue(); });
    return orNone(result);
}
DEF(_asyncio, get_event_loop)() { return exposed(eventLoop()); }
DEF(_asyncio, get_running_loop)() { return exposed(runningLoop()); }
DEF(_asyncio, _get_running_loop)()
{
    for (PyTask* task = canRunEventLoop() && !rt().runningLoop ? rt().firstTask : nullptr; task; task = task->next)
        TRY_OR(return noneIf(!!exposed(task->loop)), task->loop != ambientIfMade()); // For asyncio.run() to take over.
    return exposed(orNone(currentLoop()));
}
DEF(_asyncio, _set_running_loop)(JSValue loop)
{
    if (isNone(loop))
        rt().depthOfLoop = -1, rt().contextOfLoop = nullptr;
    else if (!rt().runningLoop && canRunEventLoop())
        rt().depthOfLoop = rt().depthBelowJS, rt().contextOfLoop = currentContextObject().asCell(), willUseEventLoop() ? void() : clearError();
    return rt().runningLoop = unlessNone(loop), noneIf(!rt().seesJavaScript || visitRunningLoop());
}
DEF(_asyncio, _register_task)(JSValue task) { return enroll(task, otherTasks()); }
DEF(_asyncio, _register_eager_task)(JSValue task) { return enroll(task, otherEagerTasks()); }
DEF(_asyncio, _unregister_task)(JSValue task) { return unregister(task, otherTasks()); }
DEF(_asyncio, _unregister_eager_task)(JSValue task) { return unregister(task, otherEagerTasks()); }
DEF(_asyncio, _enter_task)(JSValue loop, JSValue task) { return noneIf(enterTask(loop, task)); }
DEF(_asyncio, _leave_task)(JSValue loop, JSValue task) { return noneIf(leaveTask(loop, task)); }
DEF(_asyncio, _swap_current_task)(JSValue loop, JSValue task) { return swapTask(loop, task); }
DEF(_asyncio, all_tasks)(JSValue loop)
{
    loop = isNone(loop) ? TRY(runningLoop()) : loop;
    PyList* tasks = TRY(toList(otherEagerTasks()));
    TRY(tasks->extend(TRY(otherTasks())));
    for (PyTask* task = rt().firstTask; task; task = task->next)
        TRY(tasks->append(task));
    PySet* result = newSet();
    FOR_EACH(task, tasks)
        TRY(TRY(callMethod(task, ID(done))) == True || TRY(loopOf(task)) != loop || result->add(task));
    return result;
}
DEF(_asyncio, future_add_to_awaited_by)(JSValue future, JSValue waiter) { return noneIf(!isFuture(future) || !isFuture(waiter) || as<PyFuture>(future)->addWaiter(waiter)); }
DEF(_asyncio, future_discard_from_awaited_by)(JSValue future, JSValue waiter) { return noneIf(!isFuture(future) || !isFuture(waiter) || as<PyFuture>(future)->discardWaiter(waiter)); }
PY_MODULE(_asyncio, "_asyncio")(PyModule* module)
{
    return module->add(TYPE(Future)) && module->add(TYPE(Task)) && importModule(ID(asyncio))
        && policyGetter() && futureRepr() && invalidStateError() && cancelledError() && taskRepr() && taskGetStack() && taskPrintStack() && coroutineTest() && extractStack() && otherTasks();
}

// The event loop

PY_STATIC(unfinishedModules) // By name: a list of these. A waiter is a future and the imports around the code that waits for it.
enum { ItsImport, ItsLoop, ItsModule, ItsTask, FirstWaiter };
PY_STATIC(interruption) // For the code that is running the event loop.
static void exitByError() { exitProcess(takeSystemExit().or_else([] { return printError(), std::optional(1); }).value()); }
static void didFailInEventLoop()
{
    PoolScope poolScope;
    TRY_VOID(!isTerminating());
    rt().runsEventLoop ? void(interruption() = takeError()) : exitByError();
}

void setInEventLoop(bool value) { rt().depthOfLoop = -1, rt().runningLoop = (rt().isInEventLoop = value) ? ambient() : (forgetCallers(), JSValue()); }
static bool runEventLoopOnce(void (*run)(JSGlobalObject*) = embedder.runEventLoopOnce)
{
    TRY(willUseEventLoop());
    SetForScope runs(rt().runsEventLoop, rt().runsEventLoop || !rt().isInEventLoop), isInside(rt().isInEventLoop, true);
    SetForScope depth(rt().depthOfHandles, -1);
    SetForScope<const void*> reentry(rt().reentryOfEventLoop, rt().life.reentry);
    SetForScope frame(rt().frameOfEventLoop, std::bit_cast<uintptr_t>(&reentry));
    SetRootForScope isNotHandling(rt().handledException, JSValue()), loop(rt().runningLoop, rt().runningLoop ?: ambient());
    SetForScope entries(rt().entriesBeforeWaiting, rt().entriesFromJS);
    SetForScope topCallFrame(vm().topCallFrame, vm().topCallFrame);
    JSValue asyncContext = exchangeAsyncContext(None);
    rt().callsBeforeJobs = rt().callsOfJS;
    Departure(), run(global());
    exchangeAsyncContext(asyncContext);
    return !hasError() && (!interruption() || restoreError(interruption().take()));
}

bool isCalledByPython() { return std::bit_cast<uintptr_t>(TRY(frameInfoAt()).callFrame) < rt().frameOfEventLoop; }
void insistOn(PyException* error)
{
    bool mayExit = isMainThread() && !rt().finalizingThread, hasCaller = isCalledByPython() || !(mayExit || rt().runsEventLoop);
    auto& pending = hasCaller ? rt().errorForCaller : interruption();
    error->hasStoppedEventLoop = true;
    if (PyException* origin = asynchronousOriginOf(error); pending ? mayExit && origin && origin != asynchronousOriginOf(as<PyException>(pending)) : !hasCaller && !rt().runsEventLoop)
        return pending.clear(), restoreError(error), exitByError();
    if (!pending)
        pending = error, rt().depthOfCaller = hasCaller ? rt().depthBelowJS : rt().depthOfCaller, rt().requestPendingWork();
}
bool takeRequestToExit(JSValue error)
{
    if (error && error.inherits<Exception>())
        error = as<Exception>(error)->value();
    TRY_KEEPING(error && hasJSType(error = identityOf(error), ErrorInstanceType) && !isForeign(error) && isRequestToExit(error));
    EntryFromOutside entry;
    return as<PyException>(error)->hasStoppedEventLoop && (rt().runsEventLoop || frameInfoAt() || rt().finalizingThread) ? void() : insistOn(as<PyException>(error)), true;
}
static JSValue timeToWait()
{
    auto ask = [] -> JSValue {
        JSValue seconds = TRY(callMethod(ambientObject(), ID(_time_to_wait)));
        return isNone(seconds) ? None : jsNumber(std::fmin(TRY(toDouble(seconds)), 86'400));
    };
    return ambientObject() && isMainThread() ? ask() ?: (didFailInEventLoop(), pyInt(0)) : None;
}

int waitForEvents(int eventLoop, int64_t timeout)
{
    TRY_KEEPING(!rt().isFinalizing);
    InOrder inOrder;
    EntryFromOutside entry;
    JSValue seconds = timeToWait();
    uint64_t limit = std::min<uint64_t>(timeout, std::min<uint64_t>(isNone(seconds) || seconds.asNumber() < 0 ? -1 : *timeFromSeconds(seconds), !rt().blockedFiles ? -1 : Deadline::at(rt().blockedUntil).remaining()));
    if (rt().waitOfGuest)
        rt().waitOfGuest->first = eventLoop;
    if (!limit || (isNone(seconds) && rt().keepsEventLoopAlive && isMainThread()) || (rt().runsEventLoop && (rt().entriesBeforeWaiting != rt().entriesFromJS || interruption())) || rt().hasPendingWork)
        return true;
    TRY(ambientObject() || rt().blockedFiles || rt().waitOfGuest || rt().mayHaveThreads());
    Vector<pollfd, 4> files { { eventLoop, POLLIN }, { isMainThread() && ambientObject() ? rt().ambientSelector : -1, POLLIN } };
    if (rt().waitOfGuest)
        return poll(files.begin(), 2, 0) ? 1 : (rt().waitOfGuest->second = limit, -1);
    files.append(rt().blockedFiles.value_or(std::span<const pollfd> { }));
    return allowingThreads([&] { poll(files.begin(), files.size(), limit >> 63 ? -1 : std::min<uint64_t>((limit + 999'999) / 1'000'000, INT_MAX)); }), true;
}

void handleEvents()
{
    if (rt().isFinalizing)
        return;
    InOrder inOrder;
    EntryFromOutside entry;
    if (!checkSignals())
        return didFailInEventLoop();
    TRY_VOID(isMainThread() && !interruption());
    if (!rt().isInEventLoop && !vm().isEntered())
        setInEventLoop(true);
    SetForScope depth(rt().depthOfHandles, rt().depthBelowJS);
    SetForScope looks(rt().looksForHandles, true);
    if (InAmbientLoop scope; ambientObject() && !SUCCEEDS(callMethod(ambientObject(), ID(_run_once))))
        didFailInEventLoop();
    keepEventLoopAlive(!isNone(timeToWait()));
}

bool willUseEventLoop() { return rt().usesEventLoop || (rt().usesEventLoop = embedder.openEventLoop(global())) || osError(); }
void renewEventLoop()
{
    TRY_VOID(!rt().ownsVM);
    for (unfinishedModules().clear(); rt().firstTask;)
        rt().firstTask->unregister();
    embedder.didFork(global());
    for (PreciseAllocation* allocation : vm().heap.objectSpace().preciseAllocations()) {
        if (auto* cell = static_cast<JSCell*>(allocation->cell()); isJSCellKind(allocation->attributes().cellKind) && allocation->isLive() && cell->type() == GlobalObjectType)
            static_cast<JSGlobalObject*>(cell)->weakRandom().setSeed(cryptographicallyRandomNumber<uint32_t>());
    }
    global()->weakRandom().setSeed(cryptographicallyRandomNumber<uint32_t>());
    rt().keepsEventLoopAlive = rt().mustWakeEventLoop = rt().isEventLoopGuest = rt().isWaitingToExit = false;
    rt().seesJavaScript ? watchForInterrupts() : void();
    if ((std::exchange(rt().usesEventLoop, false) && !willUseEventLoop()) || (ambientObject() && !SUCCEEDS(callMethod(ambientObject(), ID(_renew)))) || (rt().seesJavaScript && !SUCCEEDS(call(supportAttr(ID(forget_guest))))))
        printError(), fatalError("cannot renew the event loop");
}
bool mayRunEventLoopAtPrompt() { return rt().isInREPL && rt().usesEventLoop && !rt().runningLoop && canRunEventLoop(); }
bool runEventLoopUntilReadable(int file)
{
    pollfd input { file, POLLIN };
    SetForScope blockedFiles(rt().blockedFiles, std::span { &input, 1 });
    SetForScope blockedUntil(rt().blockedUntil, -1);
    for (unsigned count = rt().handledSignalCount; count == rt().handledSignalCount && !poll(&input, 1, 0);)
        TRY(runEventLoopOnce());
    return true;
}
static bool isIn(const char* name, const std::optional<FrameInfo>& frame) { return frame && equalStrings(asStr(frame->code->name), name); }
static bool isCalledByLoop()
{
    auto frame = frameInfoAt();
    while (frame && !isIn("_run", frame) && !isIn("_run_once", frame))
        frame = frame->caller();
    return isIn("_run_once", frame);
}
static bool isBetweenTasks() { return rt().runningLoop && !rt().runningTask && !isTerminationRequested(); }
static bool runJobs() { return !isBetweenTasks() || !(canRunEventLoop() || (rt().depthOfHandles == rt().depthBelowJS && rt().runningLoop == ambient())) || runEventLoopOnce(embedder.runJobs); }
bool runJobsAfterCallback() { return !isIn("_run", frameInfoAt()) || runJobs(); }
static bool runEventLoopOnce(std::span<const pollfd> files, const Deadline& deadline)
{
    SetForScope blockedFiles(rt().blockedFiles, files);
    SetForScope blockedUntil(rt().blockedUntil, deadline.time);
    return runEventLoopOnce();
}
bool runEventLoopAtExitUntil(const bool& isDone, const Deadline& deadline)
{
    while (rt().isWaitingToExit && canRunEventLoop() && !rt().runningLoop && !isDone && deadline.remaining())
        TRY((rt().seesJavaScript || ambientObject()) && !isTerminationRequested() ? runEventLoopOnce({ }, deadline) : (parkThread(deadline.remaining()), checkSignals()));
    return true;
}
void waitForLaterScopes()
{
    TRY_VOID(vm().orderedScopeOfThread != vm().orderedScopeCount);
    SuspendExceptionScope suspended(vm());
    SetForScope topCallFrame(vm().topCallFrame, vm().topCallFrame);
    EntryFromOutside entry;
    for (SetForScope isWaiting(rt().waitsForScopes, true); vm().orderedScopeOfThread != vm().orderedScopeCount;)
        parkThread(-1);
}
void didLeaveOrderedScope() { std::ranges::for_each(rt().threads, [](PyThread* thread) { stateOf(thread).waitsForScopes ? wakeThread(thread) : void(); }); }
std::optional<Nanoseconds> yieldToEventLoop(std::span<const pollfd> files, Nanoseconds timeout)
{
    if (std::exchange(rt().looksForHandles, false))
        return 0;
    return isBetweenTasks() && (rt().seesJavaScript || ambientObject()) && canRunEventLoop() && isCalledByLoop() ? !TRY(runEventLoopOnce(files, timeout)) : timeout;
}
JSValue runEventLoopAsGuest()
{
    std::pair<int, uint64_t> wait { -1, 0 };
    SetForScope waitOfGuest(rt().waitOfGuest, &wait);
    rt().mustWakeEventLoop = false;
    TRY(!canRunEventLoop() || runEventLoopOnce());
    JSValue seconds = timeToWait();
    rt().mustWakeEventLoop = true;
    return tupleOf(pyInt(wait.first), pyInt(ambientObject() ? rt().ambientSelector : -1), pyFloat(std::min<uint64_t>({ wait.second, isNone(seconds) || seconds.asNumber() < 0 ? -1ULL : *timeFromSeconds(seconds), 86'400'000'000'000 }) / 1e9));
}
bool visitRunningLoop()
{
    TRY_OR(return true, canRunEventLoop());
    rt().isEventLoopGuest = TRY(isTrue(call(supportAttr(ID(visit)), rt().runningLoop == ambient() ? None : orNone(rt().runningLoop))));
    return rt().callsOfJS == rt().callsBeforeJobs || runJobs();
}
bool visitLoopOfMainThread()
{
    static constexpr MethodDef visitDef { "visit", [](JSValue, const Args&) { return noneIf(visitRunningLoop()); } };
    if (isMainThread() || rt().ownsVM)
        return visitRunningLoop();
    JSValue loop = (wakeMainThread(rt()), stateOf(rt().threads[0]).runningLoop);
    return !loop || loop == ambient() || callMethod(loop, ID(call_soon_threadsafe), newBuiltin(visitDef, None));
}

static JSValue importsAround() { return orNone(rt().runningImports ?: importsOf(rt().context)); } // The innermost, which is a tuple of the next.
static PyTask* startTask(JSValue awaitable, JSPromise* promise = nullptr)
{
    bool isInContext = !promise && isEntered(currentContextObject()); // Which may not be left by the next step.
    JSValue context = promise || isInContext ? copyCurrentContext() : rt().context;
    auto* task = allocateAs<PyTask>(TYPE(Task));
    PyThread* thread = promise ? threadOfContext() : nullptr;
    task->loop = thread ? stateOf(thread).runningLoop : rt().runningLoop;
    task->coroutine = OWN(TRY(isCoroutine(awaitable) ? awaitable : call(supportAttr(ID(outcome_of)), awaitable)));
    task->taskContext = context, task->isImplied = true;
    task->name = promise ? pyInt(++rt().taskCount) : STR("<module>");
    if ((task->promise = promise))
        rt().futuresWithPromises.add(task);
    else
        task->importer = tupleOf(orNone(rt().handledException), importsAround()), task->isImporter = true;
    bool success = thread ? task->enroll(), task->stepSoon({ }, ID(call_soon_threadsafe)) : task->startEagerly(isInContext);
    if (isInContext)
        copyCurrentContextTo(context);
    task->logsTraceback = false;
    return success ? task : nullptr;
}

JSPromise* promiseFor(JSValue awaitable)
{
    JSPromise* promise = JSPromise::create(vm(), global()->promiseStructure());
    if (auto* future = as<PyFuture>(awaitable); isFuture(awaitable)) {
        TRY_OR(return future->promise, !future->promise);
        future->promise = promise, rt().futuresWithPromises.add(future);
        future->logsTraceback = false;
        future->state != PyFuture::Pending ? future->settlePromise() : future->holdUnlessSettledByJS(isTask(future) ? orNone(as<PyTask>(future)->waiter) : future);
        return promise;
    }
    SetRootForScope loop(rt().runningLoop, rt().runningLoop ?: ambient());
    return startTask(awaitable, promise) ? promise : nullptr;
}

static bool enlist(JSValue name, PyList* waiters) { return asDict(unfinishedModules() ?: (unfinishedModules() = newDict()))->set(name, waiters); }
static JSValue waitersFor(JSValue name) { return unfinishedModules() ? asDict(unfinishedModules())->get(asStr(name)) : JSValue(); }
static bool wake(JSValue name, PyList* waiters)
{
    if (waitersFor(name) == waiters)
        asDict(unfinishedModules())->remove(name);
    PyException* error = nullptr;
    for (JSValue waiter : waiters->toTuple()->span().subspan(FirstWaiter))
        as<PyFuture>(asTuple(waiter)->at(0))->state != PyFuture::Pending || as<PyFuture>(asTuple(waiter)->at(0))->setResult(None) || swallow(ty().RuntimeError) || (error = takeError());
    return !error || restoreError(error);
}
struct RunningBody {
    ~RunningBody() { waiters && (ErrorSaver(), wake(name, waiters)); }
    JSValue waitIn(JSValue loop)
    {
        JSValue around = outer ? outer->waitIn(loop) : None;
        if (JSValue spec = waiters || isNone(loop) ? JSValue() : globals->get(ID(__spec__))) {
            JSValue found = getAttr(spec, ID(name)), module = found && isStr(found) && !waitersFor(found) ? getItem(rt().modules, found) : JSValue();
            clearError(), module && isModule(module) && as<PyModule>(module)->dict == globals && enlist(name = found, waiters = listOf(tupleOf(around), None, False, None));
        }
        return waiters ? waiters->set(ItsLoop, loop), waiters->at(ItsImport) : around;
    }
    PyDict* globals;
    JSValue task { rt().runningTask };
    Held<JSValue> name { };
    Held<PyList*> waiters { };
    RunningBody* outer { rt().runningBody };
    SetForScope<RunningBody*> current { rt().runningBody, this };
};
// The modules below the event loop, while it runs for an import.
struct WaitingBodies {
    ~WaitingBodies() { rt().runningBody && rt().runningBody->waitIn(None); }
    JSValue imports { rt().runningBody ? rt().runningBody->waitIn(ambient()) : None };
};
JSValue runUntilComplete(JSValue awaitable)
{
    if (JSValue values[2] { awaitable }; rt().runningLoop || !canRunEventLoop())
        return values[1] = TRY(importAttr(ID(asyncio), ID(EventLoop))), apply(importAttr(ID(asyncio), ID(run)), { values, 1, tupleOf(ID(loop_factory)) });
    InAmbientLoop scope;
    WaitingBodies bodies;
    PyTask* task = TRY((SetRootForScope(rt().runningImports, bodies.imports), startTask(awaitable)));
    PyException* interrupt = nullptr;
    while (task->state == PyFuture::Pending) {
        if (runEventLoopOnce())
            continue;
        task->logsTraceback = false;
        TRY(!interrupt && task->state == PyFuture::Pending && isRequestToExit(currentError()));
        interrupt = takeError();
        TRY(!!Task_cancel(task, None));
    }
    return interrupt && (task->state == PyFuture::Cancelled || isInstanceOf(interrupt, ty().SystemExit)) ? restoreError(interrupt) : task->outcomeAsItIs();
}

// Modules that await

struct PyUnfinishedImport : PyObject {
    PY_CELL(PyUnfinishedImport, PyObject)
    PY_FIELDS(JSValue, awaited, JSValue, yielded, JSValue, name, JSValue, imports, PyList*, waiters, JSValue, spec, JSValue, module, JSValue, lock, JSValue, siblings) // Only the first importer has the lock.
    bool needsFinalizing() { return !isFinished; }
    bool finish();
    bool isFinished { false };
};
PY_TYPE(UnfinishedImport, "unfinished_import", PyUnfinishedImport, object, HaveGC | DisallowInstantiation)
static PyUnfinishedImport* leaveToImporter(JSValue name, JSValue awaited, JSValue yielded, PyList* waiters)
{
    auto* self = make<PyUnfinishedImport>(TYPE(UnfinishedImport));
    return initialize(self->awaited, awaited, self->yielded, yielded, self->name, name, self->imports, importsAround(), self->waiters, waiters), rt().unfinishedImport = self, self;
}
static SendResult throwTo(JSValue awaited, JSValue error, JSValue& value)
{
    if (isInstanceOf(error, ty().GeneratorExit))
        return value = { }, callMethod(awaited, ID(close)) && restoreError(error), SendResult::Error;
    return (value = callMethod(awaited, ID(throw), error)) ? SendResult::Next : !isTerminating() && !currentError()->traceback && (value = takeStopIterationValue()) ? SendResult::Return : SendResult::Error;
}
static std::pair<JSValue, JSValue> packageAndChild(JSValue name)
{
    ssize dot = Str(name).reverseFind('.');
    JSValue package = dot > 0 ? getItem(rt().modules, Str(name).substring(0, dot)) : JSValue();
    return clearError(), std::pair { package, Str(name).substring(dot + 1) };
}
// The name under which importlib is loading a module for an importer that is able to wait.
static JSValue nameForImporter(PyDict* globals, JSValue spec)
{
    auto frame = spec ? frameInfoAt() : std::nullopt;
    while (frame && !isIn("_load_unlocked", frame) && frame->code->instructionAt(frame->lasti / 2).op != Op::IMPORT_NAME)
        frame = frame->caller();
    TRY(isIn("_load_unlocked", frame) && frame->function->globals == as<PyModule>(rt().importlib)->dict && frame->code->slotCount() > 1 && frame->slot(0) == spec && frame->caller() && frame->caller()->code->slotCount());
    JSValue module = TRY(frame->slot(1)), wanted = TRY(noted(frame->caller()->slot(0))), name = TRY(isModule(module) && as<PyModule>(module)->dict == globals ? getAttr(spec, ID(name)) : JSValue());
    return isStr(name) && (wanted == spec || (isStr(wanted) && equalStrings(asStr(wanted), asStr(name)))) ? name : JSValue();
}
bool runModuleBody(PyDict* globals, PyCode* code, bool isAwaited, const ScopedLambda<JSValue()>& start)
{
    JSValue spec = rt().depthOfImporter == rt().depthBelowJS ? noted(globals->get(ID(__spec__))) : JSValue(), name = nameForImporter(globals, spec), value;
    TRY(!hasError() || swallow(ty().Exception));
    RunningBody running { globals };
    SetRootForScope importer(rt().statedImporter, JSValue());
    SetForScope depth(rt().depthOfImporter, -1);
    SetForScope mayWait(rt().codeThatMayWait, name ? code : nullptr);
    SetRootForScope imports(rt().runningImports, name ? tupleOf(importsAround()) : rt().runningImports.get());
    SetForScope order(rt().firstOrderToWaitFor, code ? std::nullopt : std::optional(name || !currentLoop() ? 0 : vm().incrementModuleAsyncEvaluationCount() + 1));
    JSValue body = TRY(start()), inner = TRY_OR(return true, isCoroutine(body)) ? as<PyGenerator>(body)->unfinishedImport() : JSValue();
    if (!inner && (!isAwaited || !currentLoop()))
        return !isAwaited || runUntilComplete(body);
    SendResult status = inner ? value = yieldedByImport(inner), SendResult::Next : iterSend(body, None, value);
    for (PoolMark mark; status == SendResult::Next && !name; mark.reset()) {
        if (isFuture(value))
            as<PyFuture>(value)->isBlocking = false;
        checkSignals() && runtimeError("cannot wait for %R while the event loop is running: it is loaded asynchronously, as with top-level await, and has to be imported by an import statement at the top level of a module or in an async function", orNone(globals->get(ID(__name__))));
        status = throwTo(body, TRY(takeError()), value);
    }
    if (status != SendResult::Next)
        return status == SendResult::Return;
    JSValue lock = TRY(callMethod(rt().importlib, ID(_get_module_lock), name));
    TRY(!!callMethod(lock, ID(acquire)));
    auto* self = leaveToImporter(name, body, value, listOf(rt().runningImports, orNone(rt().runningLoop), None, orNone(rt().runningTask)));
    self->lock = lock, self->spec = spec;
    return !!(self->module = callMethod(rt().modules, ID(pop), name, lock)); // That is where importlib gives up.
}
bool beginToWait(JSValue value)
{
    auto* self = as<PyUnfinishedImport>(value);
    if (TRY(!hasError() || swallow(ty().KeyError)) && !self->lock)
        return monitorWait(self->yielded);
    JSValue module = self->module.take();
    TRY(setAttr(self->spec, ID(_initializing), True) && (module == self->lock || setItem(rt().modules, self->name, module)));
    if (JSValue package = packageAndChild(self->name).first)
        self->siblings = getAttr(getAttr(package, ID(__spec__)), ID(_uninitialized_submodules));
    return (!hasError() || swallow(ty().Exception)) && enlist(self->name, self->waiters) && monitorWait(self->yielded);
}
static JSString* nameOfAbandoned(JSValue waiters) { return format("<%p>", waiters.asCell()); }
bool abandonImport(JSString* name)
{
    JSValue waiters = TRY(waitersFor(name)), module = TRY(isNone(asList(waiters)->at(ItsModule)) ? getItem(rt().modules, name) : JSValue());
    return asList(waiters)->set(ItsModule, module), enlist(nameOfAbandoned(waiters), asList(waiters)) && asDict(unfinishedModules())->remove(name);
}
// What importlib has left undone.
bool PyUnfinishedImport::finish()
{
    PoolScope poolScope;
    PyException* error = takeError();
    auto keepError = [&](bool success) { success ? void() : error ? clearError() : void(error = takeError()); };
    isFinished = true;
    auto conclude = [&] { return rt().finishedImport = !error && rt().watchedImports != WatchedImports::None && waiters->at(ItsModule).isCell() ? tupleOf(name, waiters->at(ItsModule)) : nullptr, !error || restoreError(error); };
    if (ssize index = std::find(waiters->data(), waiters->data() + waiters->size(), module.get()) - waiters->data(); !lock)
        return waiters->replace(index, index + 1, { }), conclude();
    bool isAbandoned = !isNone(waiters->at(ItsModule));
    JSValue result = isAbandoned ? noted(waiters->at(ItsModule)) : callMethod(rt().modules, ID(pop), name);
    keepError(result && (error || isAbandoned || setItem(rt().modules, name, result))), keepError(setAttr(spec, ID(_initializing), False));
    auto [package, child] = packageAndChild(name);
    keepError(error || isAbandoned || !package || setAttr(package, child, result) || (swallow(ty().AttributeError) && warn(ty().ImportWarning, format("Cannot set an attribute on %R for child module %R", Str(name).substring(0, Str(name).reverseFind('.')), child))));
    keepError(error || didLoadModule(result, name) || swallow(ty().Exception));
    keepError(setAttr(lock, ID(owner), pyInt(currentThreadIdent())) && callMethod(lock, ID(release)));
    waiters->set(ItsModule, error ? None : result), keepError(wake(isAbandoned ? nameOfAbandoned(waiters.get()) : name.get(), waiters));
    return conclude();
}
SLOT(UnfinishedImport, tp_finalize)(PyUnfinishedImport* self)
{
    TRY_VOID(!self->isFinished);
    ErrorSaver saver;
    if (JSValue value; throwTo(self->awaited, exceptionNew(ty().GeneratorExit, { }), value), self->finish(), !swallow(ty().GeneratorExit))
        reportUnraisable("Exception ignored while giving up the import of %R", self->name);
}
JSValue yieldedByImport(JSValue self) { return as<PyUnfinishedImport>(self)->yielded.take(); }
JSValue awaitedByImport(JSValue self) { return as<PyUnfinishedImport>(self)->awaited; }
JSValue resumeImport(JSValue value, JSValue sent, PyGenerator* importer)
{
    auto* self = as<PyUnfinishedImport>(value);
    JSValue error = sent ? JSValue() : importer->thrown.take();
    error = !error || isException(error) ? error : isNone(error) ? exceptionNew(ty().GeneratorExit, { }) : as<PyCell>(error)->value;
    TRY(monitorWait({ }) && (!self->isFinished || runtimeError("cannot reuse already awaited coroutine")));
    if (self->lock)
        self->waiters->set(ItsTask, orNone(rt().runningTask));
    TRY(!self->siblings || callMethod(self->siblings, ID(append), packageAndChild(self->name).second));
    SendResult status = (SetRootForScope(rt().runningImports, self->imports), error ? throwTo(self->awaited, error, value) : iterSend(self->awaited, sent, value));
    if (TRY_KEEPING(!isTerminating()) && self->siblings)
        ErrorSaver(), callMethod(self->siblings, ID(pop));
    return status == SendResult::Next ? (monitorWait(value) ? value : JSValue()) : self->finish() ? rt().dictSymbol : JSValue();
}
// Goes from promises, futures and imports to what waits for them. An import may wait for the tasks that it has started.
static bool holdUp(Vector<JSValue>&& held, JSValue wanted, int64_t itsOrder = -1)
{
    DeferGC deferGC(vm());
    bool isFound = false;
    PyList* modules = unfinishedModules() ? asDict(unfinishedModules())->values() : newList();
    auto add = [&](auto... values) { ((JSValue(values) && held.appendIfNotContains(values)), ...); };
    auto isWanted = [&](JSValue toWaitFor) {
        forEachImportByJS([&](JSValue other, JSValue callPromise, JSValue referrerOrder) { other == toWaitFor && (add(callPromise), isFound |= itsOrder >= 0 && referrerOrder == jsNumber(itsOrder)); });
        for (PyTask* task = rt().firstTask; task; task = task->next)
            (task->coroutine == toWaitFor || (isFuture(orNone(task->waiter)) && toWaitFor == as<PyFuture>(task->waiter)->source)) && (add(JSValue(task)), true);
        return isFound |= toWaitFor == wanted;
    };
    for (size_t i = 0; i < held.size() && !(isFound |= held[i] == wanted); ++i) {
        JSValue value = held[i];
        if (value == True)
            isWanted(jsUndefined());
        if (value.inherits<JSPromise>())
            as<JSPromise>(value)->holdsUp([&](JSCell* cell) { return isWanted(cell); }, JSPromise::AlsoFollow::ImportCalls);
        if (auto* future = isFuture(value) ? as<PyFuture>(value) : nullptr)
            add(JSValue(future->promise)), std::ranges::for_each(toTuple(isAnySet(orNone(future->awaitedBy)) ? future->awaitedBy.get() : tupleOf(orNone(future->awaitedBy)))->span(), add);
        if (auto* task = isTask(value) ? as<PyTask>(value) : nullptr)
            add(!task->isImporter ? importsOf(task->taskContext) : task->importer ? task->importer->at(1) : None);
        if (isTuple(value))
            std::ranges::for_each(asTuple(value)->span(), add);
        for (JSValue waiters : modules->span()) {
            if (value == asList(waiters)->at(ItsImport) || (isTask(value) && value == asList(waiters)->at(ItsTask)))
                add(asList(waiters)->at(ItsImport)), std::ranges::for_each(asList(waiters)->span().subspan(ItsTask), add);
        }
    }
    return isFound;
}
bool callerHoldsUp(JSValue wanted, int64_t itsOrder, JSValue importPromise)
{
    Vector<JSValue> held { orNone(rt().runningTask), isCalledByPython() ? importsAround() : None, orNone(importPromise), True }; // The last stands for the running imports by JavaScript.
    for (RunningBody* body = rt().runningBody; body; body = body->outer)
        held.append(orNone(body->task));
    return holdUp(WTF::move(held), wanted, itsOrder);
}
// JavaScript below may be about to wait for the importer, which tries again then.
static bool checkAgainSoon(PyFuture* future, JSValue awaited)
{
    static constexpr MethodDef checkDef { "check", [](JSValue future, const Args& args) { return noneIf(as<PyFuture>(future)->state != PyFuture::Pending || !holdUp({ future }, args[0]) || as<PyFuture>(future)->setResult(None)); } };
    return !rt().depthBelowJS || callSoon(future->loop, newBuiltin(checkDef, future), awaited, None);
}
// Code that cannot wait takes the module as it is, as in a circular import. Threads wait for the lock.
bool hasUnfinishedModules() { return unfinishedModules() && asDict(unfinishedModules())->size(); }
bool waitForModule(JSValue name, bool orPackages)
{
    bool mayWait = rt().depthOfImporter == rt().depthBelowJS;
    TRY_OR(return !mayWait || !rt().unfinishedImport || keyError(name), unfinishedModules() && !rt().unfinishedImport);
    for (ssize dot = 0; orPackages && (dot = Str(name).find('.', dot + 1)) > 0;)
        TRY(waitForModule(Str(name).substring(0, dot), false));
    JSValue waiters = TRY_OR(return true, waitersFor(name)), value;
    auto* future = allocateAs<PyFuture>(TYPE(Future));
    future->loop = asList(waiters)->at(ItsLoop);
    if (!rt().runningLoop && canRunEventLoop() && future->loop == ambientIfMade()) {
        WaitingBodies bodies;
        TRY_OR(return !hasError(), !holdUp({ bodies.imports }, asList(waiters)->at(ItsImport)) && asList(waiters)->append(tupleOf(future, bodies.imports)));
        while (future->state == PyFuture::Pending)
            TRY(runEventLoopOnce());
        return waitForModule(name, false);
    }
    TRY_OR(return !hasError(), mayWait && future->loop == rt().runningLoop && !callerHoldsUp(asList(waiters)->at(ItsImport)) && checkAgainSoon(future, asList(waiters)->at(ItsImport)));
    JSValue iterator = Future_tp_iter(future);
    futureIteratorSend(iterator, value);
    return asList(waiters)->append(leaveToImporter(name, iterator, value, asList(waiters))->module = tupleOf(future, importsAround())) && keyError(name);
}
bool importInTask(JSValue coroutine, JSPromise*& toWaitFor)
{
    SetRootForScope loop(rt().runningLoop, currentLoop()), imports(rt().runningImports, isCalledByPython() ? rt().runningImports.get() : tupleOf(None)); // It shows what waits for JavaScript.
    PyTask* task = TRY(startTask(coroutine));
    return task->state == PyFuture::Pending ? !!(toWaitFor = promiseFor(task)) : !!task->outcomeAsItIs();
}

static bool copyOutcome(PyFuture* future, JSPromise* promise)
{
    PoolScope poolScope;
    if (future->state != PyFuture::Pending || future->isDoomed || future->waitsForAny(PyFuture::Cancelled))
        return !!future->cancel(future->cancelMessage);
    return promise->status() == JSPromise::Status::Fulfilled ? future->setResult(promise->result()) : future->setException(exceptionFromThrownValue(promise->result()));
}

static bool didSettle(PyFuture* future, JSPromise* promise)
{
    PoolScope poolScope;
    static constexpr MethodDef copyDef { "copy_outcome", [](JSValue future, const Args& args) { return noneIf(copyOutcome(as<PyFuture>(future), as<JSPromise>(args[0]))); } };
    if (future->loop != ambient())
        return future->loop == rt().runningLoop ? copyOutcome(future, promise) : callMethod(future->loop, ID(call_soon_threadsafe), newBuiltin(copyDef, future), promise) || swallow(ty().RuntimeError);
    InAmbientLoop scope;
    JSValue context = noted(future->context);
    if (!context || !enterContext(context))
        return clearError(), copyOutcome(future, promise);
    JSValue callback = future->callback.take();
    bool success = copyOutcome(future, promise) && SUCCEEDS(call(callback, future));
    return exitContext(context) && success;
}

static JSC_DECLARE_HOST_FUNCTION(promiseDidSettle);
JSC_DEFINE_HOST_FUNCTION(promiseDidSettle, (JSGlobalObject*, CallFrame* callFrame))
{
    ++rt().entriesFromJS;
    InOrder inOrder;
    EntryFromOutside entry;
    auto* pair = asTuple(callFrame->argument(1));
    if (!didSettle(as<PyFuture>(pair->at(0)), as<JSPromise>(pair->at(1))))
        didFailInEventLoop();
    pair->set(0, None);
    return JSValue::encode(None);
}

bool tellsOutcomeAsUsual(JSValue future) { return std::ranges::all_of(std::array { ID(add_done_callback), ID(result) }, [&](JSString* name) { return isExactly(orNone(typeOf(future)->lookup(name)), ty().method_descriptor); }); }
PyList* futuresHoldingUp(JSValue promise, JSValue loop)
{
    PyList* result = newList();
    DeferGC deferGC(vm());
    for (JSCell* future : rt().futuresWithPromises)
        !isDead(future) && as<PyFuture>(future)->loop == (loop ?: rt().runningLoop ?: ambient()) && as<PyFuture>(future)->promise->holdsUp([&](JSCell* cell) { return promise == cell; }, JSPromise::AlsoFollow::Races) && result->append(future);
    return result;
}
static PyFuture* futureFor(JSPromise* promise)
{
    auto* future = allocateAs<PyFuture>(TYPE(Future));
    future->loop = rt().runningLoop ?: ambient();
    future->source = promise;
    JSValue reaction = LAZY(JSFunction::create(vm(), global(), 2, String(), promiseDidSettle, ImplementationVisibility::Private));
    TRY(promise->status() == JSPromise::Status::Pending || copyOutcome(future, promise));
    if (promise->status() != JSPromise::Status::Fulfilled)
        promise->performPromiseThenWithContext(vm(), global(), reaction, reaction, None, lent(tupleOf(future, promise)));
    return future;
}
JSValue awaitPromise(JSPromise* promise) { return Future_tp_iter(TRY(futureFor(promise))); }
JSValue futureForModule(JSPromise* promise)
{
    PyFuture* future = TRY(futureFor(promise));
    return checkAgainSoon(future, promise) ? future : nullptr;
}

#include "PyAsyncio.inc"

} // namespace JSC::Py
