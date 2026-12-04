#include "config.h"
#include "PyInterop.h"
#include "FrameTracers.h"
#include "PyRemoteDebugging.h"

namespace JSC::Py {

#define IMPORT(function, module, name) static JSValue function() { return STATE(importAttr(STR(module), ID(name))); }
IMPORT(policyGetter, "asyncio.events", _get_event_loop_policy) IMPORT(futureRepr, "asyncio.base_futures", _future_repr) IMPORT(invalidStateError, "asyncio.exceptions", InvalidStateError) IMPORT(cancelledError, "asyncio.exceptions", CancelledError)
IMPORT(taskRepr, "asyncio.base_tasks", _task_repr) IMPORT(taskGetStack, "asyncio.base_tasks", _task_get_stack) IMPORT(taskPrintStack, "asyncio.base_tasks", _task_print_stack)
IMPORT(coroutineTest, "asyncio.coroutines", iscoroutine) IMPORT(extractStack, "traceback", extract_stack)
extern TypeSpec Context_spec;
static Failure invalidState(const char* text) { return raise(TRY(invalidStateError()), text); }
static bool isCancellation(JSValue error) { return !isInstanceOf(error, ty().Exception) && asDict(rt().modules)->get(STR("asyncio.exceptions")) && exceptionMatches(error, cancelledError()); }
bool isNoFailure(JSValue reason) { return hasJSType(reason, ErrorInstanceType) && !isForeign(reason) && (EntryFromOutside(), ErrorSaver(), isCancellation(reason)); }

// The event loop of the embedder gets an object when a program asks for one.
static JSValue ambient() { return LAZY(immortal(ty().object->allocate())); }
PY_STATIC(ambientObject, &thisFile)
static JSValue keepEventLoopAlive(bool value)
{
    if (TRY(!value || willUseEventLoop()) && std::exchange(rt().keepsEventLoopAlive, value) != value)
        embedder.keepEventLoopAlive(global(), value);
    return isMainThread() ? void() : didCallJS(), None;
}
static JSValue exposed(JSValue loop)
{
    static constexpr MethodDef keepAliveDef { "keep_alive", [](JSValue, const Args&) { return keepEventLoopAlive(true); } };

    if (loop != ambient() || ambientObject())
        return loop == ambient() ? ambientObject() : loop;
    SetRootForScope notRunning(rt().runningLoop, JSValue());
    PyDict* globals = newModule(STR("asyncio.ambient"))->dict;
    TRY(globals->set(ID(keep_alive), newBuiltin(keepAliveDef, None)) && evalCode(as<PyCode>(TRY(libraryCode("_ambient_loop", true))), globals, globals));
    rt().ambientSelector = globals->get(ID(selector)).asInt32();
    return ambientObject() = globals->get(ID(loop));
}
static JSValue internal(JSValue loop) { return loop && loop == ambientObject() ? ambient() : loop; }
static JSValue availableLoop() { return rt().runningLoop ?: (rt().depthBelowJS || rt().runsPromptedStatement) && isMainThread() ? ambient() : JSValue(); }
static JSValue runningLoop() { return availableLoop() ?: runtimeError("no running event loop"); }
static JSValue eventLoop() { return availableLoop() ?: internal(callMethod(call(policyGetter()), ID(get_event_loop))); }
struct InAmbientLoop {
    SetRootForScope<RootOffset> loop { rt().runningLoop, ambient() }, task { rt().runningTask, { } };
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
        loop = isNone(givenLoop) ? TRY(eventLoop()) : internal(givenLoop);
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
        traceback = exception->traceback;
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
    void settlePromise()
    {
        PoolScope poolScope;
        if (rt().futuresWithPromises.remove(this); state == Finished && !exception)
            promise->resolve(global(), Py::vm(), lent(result.get()));
        else
            promise->reject(Py::vm(), lent(exception ? thrownValueFromException(exception) : cancellation.get() ?: newCancellation() ?: takeError()));
        didCallJS();
    }
    void willDie()
    {
        if (PyThread* thread = awaiter ? threadWithSerialNumber(std::exchange(awaiter, 0)) : nullptr)
            --stateOf(thread).awaitedPromises;
    }
    uint64_t awaiter { 0 };
    State state { Pending };
    bool logsTraceback { false };
    bool isBlocking { false };
};

struct PyTask : PyFuture {
    PY_CELL(PyTask, PyFuture)
    PY_FIELDS(JSValue, waiter, JSValue, coroutine, JSValue, name, JSValue, taskContext)
    void visitAllReferences(ReferenceVisitor& visitor) { Base::visitAllReferences(visitor), visitor(coroutine, taskContext, name, waiter); }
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
    bool startEagerly();
    PyTask* next { nullptr };
    PyTask** link { nullptr };
    uint64_t creator { 0 };
    int cancelCount { 0 };
    bool mustCancel { false };
    bool logsDestruction { false };
};
RemoteTask taskAt(Process& process, PyTask* task) { return { process(task->coroutine), process(task->name), process(task->awaitedBy), process(task->next), process(task->creator) }; }
const ClassInfo* classOfTasks() { return PyTask::info(); }
static bool isFuture(JSValue value) { return value.isCell() && value.asCell()->inherits<PyFuture>(); }
static bool isTask(JSValue value) { return value.isCell() && value.asCell()->classInfo() == PyTask::info(); }
static bool isExactFuture(JSValue value) { return isFuture(value) && typeOf(value)->spec; }
static JSValue loopOf(JSValue future)
{
    if (isExactFuture(future))
        return orNone(as<PyFuture>(future)->loop);
    JSValue getter = TRY(getOptionalAttr(future, ID(get_loop)));
    return internal(getter ? callOnce(getter) : getAttr(future, ID(_loop)));
}

bool PyFuture::finish(State newState)
{
    state = newState;
    if (isTask(this))
        static_cast<PyTask*>(this)->unregister();
    willDie();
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
    PyList* others = self->source && self->state == PyFuture::Pending ? futuresHoldingUp(self->source) : nullptr;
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

static bool checkRunning(JSValue loop) { return rt().runningLoop == loop || runtimeError("loop %R is not the running loop", TRY(exposed(loop))); }
static bool enterTask(JSValue loop, JSValue task) { return checkRunning(loop) && (rt().runningTask ? runtimeError("Cannot enter into task %R while another task %R is being executed.", task, rt().runningTask) : !!(rt().runningTask = task)); }
static bool leaveTask(JSValue loop, JSValue task) { return checkRunning(loop) && (rt().runningTask != task ? runtimeError("Invalid attempt to leave task %R while task %R is entered.", task, orNone(rt().runningTask)) : !!rt().runningTask.take()); }
static JSValue swapTask(JSValue loop, JSValue task) { return checkRunning(loop) ? orNone(rt().runningTask.exchange(unlessNone(task))) : JSValue(); }

bool PyTask::advance(JSValue error)
{
    PoolScope poolScope;
    if (state != Pending)
        return raise(TRY(invalidStateError()), "__step(): already done: %R %R", this, orNone(error));
    if (mustCancel && (!error || !isCancellation(error)))
        error = TRY(newCancellation());
    mustCancel = false;
    waiter.clear();
    if (!coroutine)
        return runtimeError("uninitialized Task object");
    JSValue value;
    if (error ? !!(value = callMethod(coroutine, ID(throw), error)) : iterSend(coroutine, None, value) == SendResult::Next)
        return waitFor(value);
    if (value || (error && (value = takeStopIterationValue())))
        return std::exchange(mustCancel, false) ? !!cancel(cancelMessage) : setResult(value);
    TRY(!hasStickyError());
    if (isCancellation(error = takeError()))
        return cancellation = error, !!cancel({ });
    return setException(error) && ((!isInstanceOf(error, ty().KeyboardInterrupt) && !isInstanceOf(error, ty().SystemExit)) || restoreError(error));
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
    mustCancel = mustCancel && !TRY(isTrue(callMethod(yielded, ID(cancel), orNone(cancelMessage))));
    return true;
}

bool PyTask::step(JSValue error)
{
    if (TRY(enterTask(loop, this)) && advance(error))
        return leaveTask(loop, this);
    PyException* failure = takeError();
    leaveTask(loop, this);
    return chainError(failure);
}

bool PyTask::startEagerly()
{
    JSValue previous = TRY(swapTask(loop, this));
    enroll();
    if (!enterContext(taskContext)) {
        logsDestruction = false;
        swapTask(loop, previous);
        return unregister(), false;
    }
    bool success = advance({ });
    success &= SUCCEEDS(swapTask(loop, previous));
    success &= exitContext(taskContext);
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
    if (isEager && SUCCEEDS(TRY(callMethod(exposed(self->loop), ID(is_running))) == True) && (self->loop != ambient() || rt().runningLoop == ambient()))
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
    loop = isNone(loop) ? TRY(runningLoop()) : internal(loop);
    JSValue result = rt().runningLoop == loop ? orNone(rt().runningTask) : JSValue();
    forEachThreadState([&](ThreadState& state) { result = result ?: state.runningLoop == loop ? state.runningTask : JSValue(); });
    return orNone(result);
}
DEF(_asyncio, get_event_loop)() { return exposed(eventLoop()); }
DEF(_asyncio, get_running_loop)() { return exposed(runningLoop()); }
DEF(_asyncio, _get_running_loop)() { return exposed(orNone(rt().runningLoop)); }
DEF(_asyncio, _set_running_loop)(JSValue loop) { return rt().runningLoop = internal(unlessNone(loop)), noneIf(!rt().seesJavaScript || visitRunningLoop()); }
DEF(_asyncio, _register_task)(JSValue task) { return enroll(task, otherTasks()); }
DEF(_asyncio, _register_eager_task)(JSValue task) { return enroll(task, otherEagerTasks()); }
DEF(_asyncio, _unregister_task)(JSValue task) { return unregister(task, otherTasks()); }
DEF(_asyncio, _unregister_eager_task)(JSValue task) { return unregister(task, otherEagerTasks()); }
DEF(_asyncio, _enter_task)(JSValue loop, JSValue task) { return noneIf(enterTask(internal(loop), task)); }
DEF(_asyncio, _leave_task)(JSValue loop, JSValue task) { return noneIf(leaveTask(internal(loop), task)); }
DEF(_asyncio, _swap_current_task)(JSValue loop, JSValue task) { return swapTask(internal(loop), task); }
DEF(_asyncio, all_tasks)(JSValue loop)
{
    loop = isNone(loop) ? TRY(runningLoop()) : internal(loop);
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

PY_STATIC(interruption) // For the code that is running the event loop.
static void didFailInEventLoop()
{
    PoolScope poolScope;
    TRY_VOID(!vm().hasPendingTerminationException());
    if (rt().eventLoopDepth)
        return void(interruption() = takeError());
    printError();
    exitProcess(1);
}

// It belongs to one thread at a time: to the main thread while that comes back to it, otherwise to a thread whose loop has to do with JavaScript.
static bool claimEventLoop()
{
    PyThread*& owner = rt().ownerOfEventLoop;
    if (owner && owner != rt().thread && isMainThread())
        wakeThread(rt().turnsOfEventLoop ? owner : std::exchange(owner, nullptr));
    return !(rt().waitsForEventLoop = (owner = owner ?: rt().thread) != rt().thread);
}
void giveUpEventLoop()
{
    rt().waitsForEventLoop = false;
    TRY_VOID(rt().ownerOfEventLoop == rt().thread && !rt().turnsOfEventLoop && rt().isRunningMain);
    size_t next = rt().threads.findIf([](PyThread* thread) { return stateOf(thread).waitsForEventLoop; });
    next == notFound ? void(rt().ownerOfEventLoop = nullptr) : wakeThread(rt().ownerOfEventLoop = rt().threads[next]);
}
static void askForHelp() { rt().ownerOfEventLoop && stateOf(rt().ownerOfEventLoop).waitsForOtherThreads ? wakeThread(rt().ownerOfEventLoop) : void(); }
static bool isHelpNeeded() { return rt().isWaitingToExit || rt().threads.containsIf([](PyThread* thread) { return thread != rt().thread && stateOf(thread).runningLoop && stateOf(thread).awaitedPromises; }); }

static bool runEventLoopOnce(void (*run)(JSGlobalObject*) = embedder.runEventLoopOnce)
{
    bool isOwner = TRY(willUseEventLoop()) && claimEventLoop();
    SetForScope isWaiting(rt().waitsForOtherThreads, false);
    SetForScope depth(rt().eventLoopDepth, rt().eventLoopDepth + 1);
    SetRootForScope isNotHandling(rt().handledException, JSValue());
    SetForScope entries(rt().entriesBeforeWaiting, rt().entriesFromJS);
    SetForScope topCallFrame(vm().topCallFrame, vm().topCallFrame);
    JSValue asyncContext = exchangeAsyncContext(None);
    rt().turnsOfEventLoop += isOwner, rt().callsBeforeJobs = rt().callsOfJS;
    Departure(), isOwner ? run(global()) : (waitForEvents(-1, -1), handleEvents());
    if (rt().turnsOfEventLoop -= isOwner; !isMainThread() && stateOf(rt().threads[0]).waitsForEventLoop)
        giveUpEventLoop();
    exchangeAsyncContext(asyncContext);
    return !hasError() && (!interruption() || restoreError(interruption().take()));
}

static JSValue timeToWait() { return ambientObject() && isMainThread() ? TRY_OR(return (didFailInEventLoop(), pyInt(0)), callMethod(ambientObject(), ID(_time_to_wait))) : None; }

static void waitUnlessWoken(Vector<pollfd, 4>& files, uint64_t timeout)
{
    bool listens = vm().hasOtherPythonThreads && rt().seesJavaScript;
    files.append({ listens ? openBell() : -1, POLLIN });
    allowingThreads([&] { poll(files.begin(), files.size(), timeout >> 63 ? -1 : std::min<uint64_t>((timeout + 999'999) / 1'000'000, INT_MAX)); });
    files.removeLast(), listens ? closeBell() : void();
}

int waitForEvents(int eventLoop, int64_t timeout)
{
    InOrder inOrder;
    EntryFromOutside entry;
    JSValue seconds = timeToWait();
    uint64_t limit = std::min<uint64_t>(timeout, std::min<uint64_t>(isNone(seconds) || seconds.asNumber() < 0 ? -1 : *timeFromSeconds(seconds), !rt().blockedFiles ? -1 : Deadline::at(rt().blockedUntil).remaining()));
    if (rt().waitOfGuest)
        rt().waitOfGuest->first = eventLoop;
    if (!limit || (isNone(seconds) && rt().keepsEventLoopAlive && isMainThread()) || (rt().eventLoopDepth && rt().entriesBeforeWaiting != rt().entriesFromJS) || rt().hasPendingWork)
        return true;
    TRY(ambientObject() || rt().blockedFiles || rt().waitOfGuest || rt().mayHaveThreads());
    Vector<pollfd, 4> files { { eventLoop, POLLIN }, { isMainThread() ? rt().ambientSelector : -1, POLLIN } };
    if (rt().waitOfGuest)
        return poll(files.begin(), 2, 0) ? 1 : (rt().waitOfGuest->second = limit, -1);
    files.append(rt().blockedFiles.value_or(std::span<const pollfd> { }));
    rt().isEventLoopAsleep |= eventLoop >= 0;
    waitUnlessWoken(files, limit);
    rt().isEventLoopAsleep &= eventLoop < 0;
    return true;
}

void handleEvents()
{
    InOrder inOrder;
    EntryFromOutside entry;
    if (!checkSignals())
        return didFailInEventLoop();
    TRY_VOID(isMainThread());
    if (InAmbientLoop scope; ambientObject() && !SUCCEEDS(callMethod(ambientObject(), ID(_run_once))))
        didFailInEventLoop();
    keepEventLoopAlive(!isNone(timeToWait()));
}

bool willUseEventLoop() { return rt().usesEventLoop || (rt().usesEventLoop = embedder.openEventLoop(global())) || osError(); }
static bool canRunEventLoop() { return isMainThread() && !rt().hasLostEventLoop; }
bool mayRunEventLoopAtPrompt() { return rt().isInREPL && rt().usesEventLoop && !availableLoop() && canRunEventLoop(); }
bool runEventLoopUntilReadable(int file)
{
    auto giveUp = makeScopeExit(giveUpEventLoop);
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
static bool isBetweenTasks() { return rt().runningLoop && !rt().runningTask && !rt().hasLostEventLoop; }
bool runJobsAfterCallback() { return !isBetweenTasks() || !isIn("_run", frameInfoAt()) || !claimEventLoop() || runEventLoopOnce(embedder.runJobs); }
bool mayHelpOtherThreads() { return rt().ownerOfEventLoop == rt().thread && vm().hasOtherPythonThreads && rt().seesJavaScript && !rt().hasLostEventLoop && !rt().isFinalizing; }
static bool runEventLoopOnce(std::span<const pollfd> files, const Deadline& deadline)
{
    SetForScope blockedFiles(rt().blockedFiles, files);
    SetForScope blockedUntil(rt().blockedUntil, deadline.time);
    SetForScope waitOfGuest(rt().waitOfGuest, nullptr);
    return runEventLoopOnce();
}
bool helpOtherThreads(Nanoseconds timeout)
{
    SetForScope isWaiting(rt().waitsForOtherThreads, mayHelpOtherThreads());
    return mayHelpOtherThreads() && isHelpNeeded() ? runEventLoopOnce({ }, timeout) : (parkThread(timeout), true);
}
void waitForLaterScopes()
{
    TRY_VOID(vm().orderedScopeOfThread != vm().orderedScopeCount);
    SuspendExceptionScope suspended(vm());
    SetForScope topCallFrame(vm().topCallFrame, vm().topCallFrame);
    EntryFromOutside entry;
    for (SetForScope isWaiting(rt().waitsForScopes, true); vm().orderedScopeOfThread != vm().orderedScopeCount;)
        helpOtherThreads(-1) ? void() : didFailInEventLoop();
}
void didLeaveOrderedScope() { std::ranges::for_each(rt().threads, [](PyThread* thread) { stateOf(thread).waitsForScopes ? wakeThread(thread) : void(); }); }
std::optional<Nanoseconds> yieldToEventLoop(std::span<const pollfd> files, Nanoseconds timeout)
{
    if (files.size() == 1 && files[0].fd == rt().ambientSelector)
        return 0;
    if (isBetweenTasks() && rt().runningLoop != ambient() && (isMainThread() ? rt().seesJavaScript || ambientObject() : !!rt().callsOfJS) && isCalledByLoop())
        return !TRY(runEventLoopOnce(files, timeout));
    return helpOtherThreads(files, timeout);
}
std::optional<Nanoseconds> helpOtherThreads(std::span<const pollfd> files, Nanoseconds timeout)
{
    if (!timeout || !mayHelpOtherThreads())
        return timeout;
    SetForScope isWaiting(rt().waitsForOtherThreads, true);
    Vector<pollfd, 4> copy(files);
    Deadline deadline(timeout);
    while (deadline.remaining() && mayHelpOtherThreads() && !poll(copy.begin(), copy.size(), 0))
        TRY(isHelpNeeded() ? runEventLoopOnce(files, deadline) : (waitUnlessWoken(copy, deadline.remaining()), checkSignals()));
    return deadline.remaining();
}
void returnEventLoopToEmbedder()
{
    while (!claimEventLoop())
        runEventLoopOnce({ }, -1) ? void() : didFailInEventLoop();
    rt().isRunningMain = false;
}
JSValue runEventLoopAsGuest()
{
    std::pair<int, uint64_t> wait { -1, 0 };
    SetForScope waitOfGuest(rt().waitOfGuest, &wait);
    closeBell();
    int bell = openBell();
    if (!claimEventLoop() && !isMainThread())
        return tupleOf(pyInt(bell), pyFloat(86'400));
    rt().isEventLoopAsleep = false;
    TRY(runEventLoopOnce());
    JSValue seconds = timeToWait();
    rt().isEventLoopAsleep = true;
    return tupleOf(pyInt(wait.first), pyInt(isMainThread() ? rt().ambientSelector : -1), pyInt(bell), pyFloat(std::min<uint64_t>({ wait.second, isNone(seconds) || seconds.asNumber() < 0 ? -1ULL : *timeFromSeconds(seconds), 86'400'000'000'000 }) / 1e9));
}
bool visitRunningLoop()
{
    rt().runningLoop ? askForHelp() : giveUpEventLoop();
    int change = rt().hasLostEventLoop ? 0 : TRY(call(supportAttr(ID(visit)), rt().runningLoop == ambient() ? None : orNone(rt().runningLoop), pyInt(serialNumberOf(rt().thread)))).asInt32();
    change > 0 ? void(openBell()) : change ? closeBell() : void();
    return rt().callsOfJS == rt().callsBeforeJobs || !isBetweenTasks() || !claimEventLoop() || runEventLoopOnce(embedder.runJobs);
}

static PyTask* startTask(JSValue awaitable, JSValue context, JSPromise* promise)
{
    auto* task = allocateAs<PyTask>(TYPE(Task));
    PyThread* thread = promise ? threadOfContext() : nullptr;
    task->loop = thread ? stateOf(thread).runningLoop : rt().runningLoop;
    task->coroutine = OWN(TRY(awaitableIterator(awaitable)));
    task->taskContext = context;
    task->name = pyInt(++rt().taskCount);
    if ((task->promise = promise))
        rt().futuresWithPromises.add(task);
    bool success = thread ? task->enroll(), task->stepSoon({ }, ID(call_soon_threadsafe)) : task->startEagerly();
    task->logsTraceback = false;
    return success ? task : nullptr;
}

JSPromise* promiseFor(JSValue awaitable)
{
    JSPromise* promise = JSPromise::create(vm(), global()->promiseStructure());
    if (auto* future = as<PyFuture>(awaitable); isFuture(awaitable)) {
        future->promise = promise, rt().futuresWithPromises.add(future);
        future->logsTraceback = false;
        if (future->state != PyFuture::Pending)
            future->settlePromise();
        return promise;
    }
    SetRootForScope loop(rt().runningLoop, rt().runningLoop ?: ambient());
    return startTask(awaitable, copyCurrentContext(), promise) ? promise : nullptr;
}

JSValue runUntilComplete(JSValue awaitable)
{
    auto giveUp = makeScopeExit([] { rt().runningLoop ? void() : giveUpEventLoop(); });
    InAmbientLoop scope;
    if (!canRunEventLoop())
        return rt().runningLoop.clear(), call(supportAttr(ID(run_in_new_loop)), awaitable);
    claimEventLoop();
    PyTask* task = TRY(startTask(awaitable, enterableContext(), nullptr));
    rt().runningLoop.clear();
    SetForScope blockedFiles(rt().blockedFiles, std::nullopt);
    SetForScope waitOfGuest(rt().waitOfGuest, nullptr);
    PyException* interrupt = nullptr;
    while (task->state == PyFuture::Pending) {
        if (runEventLoopOnce())
            continue;
        task->logsTraceback = false;
        TRY(!interrupt && task->state == PyFuture::Pending && errorMatches(ty().KeyboardInterrupt));
        interrupt = takeError();
        TRY(!!Task_cancel(task, None));
    }
    return interrupt && task->state == PyFuture::Cancelled ? restoreError(interrupt) : task->outcome();
}

static bool copyOutcome(PyFuture* future, JSPromise* promise)
{
    PoolScope poolScope;
    if (future->state != PyFuture::Pending || future->waitsForAny(PyFuture::Cancelled))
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

PyList* futuresHoldingUp(JSValue promise)
{
    PyList* result = newList();
    DeferGC deferGC(vm());
    for (JSCell* future : rt().futuresWithPromises)
        !isDead(future) && as<PyFuture>(future)->loop == (rt().runningLoop ?: ambient()) && as<PyFuture>(future)->promise->holdsUp([&](JSCell* cell) { return promise == cell; }, true) && result->append(future);
    return result;
}
JSValue awaitPromise(JSPromise* promise)
{
    auto* future = allocateAs<PyFuture>(TYPE(Future));
    future->loop = rt().runningLoop ?: ambient();
    future->source = promise;
    JSValue reaction = LAZY(JSFunction::create(vm(), global(), 2, String(), promiseDidSettle, ImplementationVisibility::Private));
    TRY(promise->status() == JSPromise::Status::Pending || copyOutcome(future, promise));
    if (promise->status() == JSPromise::Status::Pending && future->loop != ambient())
        future->awaiter = serialNumberOf(rt().thread), ++rt().awaitedPromises, ++rt().callsOfJS, askForHelp();
    if (promise->status() != JSPromise::Status::Fulfilled)
        promise->performPromiseThenWithContext(vm(), global(), reaction, reaction, None, lent(tupleOf(future, promise)));
    return Future_tp_iter(future);
}

#include "PyAsyncio.inc"

} // namespace JSC::Py
