#include "config.h"
#include "PyCode.h"

#include "PyLexer.h"

namespace JSC::Py {

// The bit says that the reference counts.
static void setError(JSValue error)
{
    if (error == rt().termination) [[unlikely]]
        return vm().setHasTerminationRequest(), rt().setException(vm().terminationException());
    Exception* exception = Exception::create(vm(), retained(error), Exception::StackCaptureAction::DoNotCaptureStack);
    exception->setPerCellBit(true);
    rt().setException(exception);
}

void clearError()
{
    TRY_VOID(hasError() && !hasStickyError());
    if (isTerminating()) [[unlikely]] // Until code is about to run.
        return rt().clearException(), vm().clearHasTerminationRequest(), vm().notifyNeedTermination();
    if (Exception* exception = vm().exceptionForInspection(); exception->perCellBit())
        release(exception->value());
    rt().clearException();
}

Failure abandonAttempt()
{
    restoreError(exceptionNew(ty().BaseException, { }));
    rt().attempt = Runtime::Attempt::Failed;
    return { };
}

static void setContext(PyException*);
PyException* termination() { return rt().termination ? void() : stopCounting(rt().termination = as<PyException>(exceptionNew(ty().BaseException, { }))), rt().termination; }
PyException* currentError()
{
    Exception* exception = vm().exceptionForInspection();
    if (TRY(exception)->perCellBit()) [[likely]]
        return as<PyException>(exception->value());
    if (vm().isTerminationException(exception))
        return finishInterruptOfJS() ? currentError() : termination();
    PyException* error = exceptionFromThrownValue(exception->value());
    if (error != std::exchange(rt().errorGivenToJS, nullptr) && !error->context)
        setContext(error);
    setError(error);
    if (rt().errorForCaller == error && rt().depthBelowJS <= rt().depthOfCaller)
        rt().errorForCaller.clear();
    return error;
}

PyException* extractError()
{
    PyException* error = TRY(currentError());
    return retain(error), clearError(), error;
}
PyException* takeError() { return as<PyException>(noteOwned(extractError())); }

Failure restoreError(JSValue error)
{
    clearError();
    if (error && !hasError())
        setError(error);
    return { };
}

bool exceptionMatches(JSValue error, JSValue wanted)
{
    if (!error || !wanted)
        return false;
    if (isTuple(wanted)) {
        if (static_cast<uint8_t*>(currentStackPointer()) - 64 * KB < vm().softStackLimit()) {
            ErrorSaver saver;
            raise(ty().RecursionError, "maximum recursion depth exceeded while checking exception tuple");
            reportUnraisable("Exception ignored while checking exception tuple");
            return false;
        }
        return std::ranges::any_of(*asTuple(wanted), [&](JSValue item) { return exceptionMatches(error, item); });
    }
    if (isException(error))
        error = typeOf(error);
    return isExceptionClass(error) && isExceptionClass(wanted) ? asType(error)->isSubtypeOf(asType(wanted)) : error == wanted;
}

bool errorMatches(JSValue wanted) { return !hasStickyError() && !isTerminating() && exceptionMatches(currentError(), wanted); }

bool swallow(PyType* type)
{
    TRY(errorMatches(type));
    return clearError(), settle(), true;
}

static void setContext(PyException* error)
{
    if (auto* handled = asOrNull<PyException>(rt().handledException); handled && handled != error) {
        // Do not make a cycle, and do not hang on one.
        PyException* slow = handled;
        bool advance = false;
        for (PyException* link = handled; PyException* context = link->context; advance = !advance) {
            if (context == error) {
                link->context.clear();
                break;
            }
            link = context;
            if (link == slow)
                break;
            if (advance)
                slow = slow->context;
        }
        error->context = handled;
    }
}
Failure raiseInstance(PyException* error) { return setContext(error), restoreError(error); }

static JSValue createError(JSValue type, JSValue value)
{
    Args args = !value || isNone(value) ? Args { } : isTuple(value) ? Args { asTuple(value)->span() } : Args { &value, 1, nullptr };
    JSValue error = TRY(!isProperType(type) || asType(type)->has(HeapType) ? apply(type, args) : typeCall(type, args));
    return isException(error) ? error : typeError("calling %R should have returned an instance of BaseException, not %s", type, error);
}

void normalizeError(JSValue& type, JSValue& value, JSValue& traceback)
{
    for (; isExceptionClass(type); type = typeOf(value = takeError()), traceback = noted(as<PyException>(value)->traceback) ?: traceback) {
        Truth isInstance = value && isException(value) ? isSubclass(typeOf(value), type) : false;
        if (isInstance && (*isInstance ? type = typeOf(value) : value = createError(type, value)))
            return;
    }
}

Failure restoreError(JSValue type, JSValue value, JSValue traceback)
{
    JSValue error = TRY(value && typeOf(value) == type ? value : createError(type, value));
    if (traceback && !isNone(traceback) && !isExactly(traceback, ty().traceback))
        return typeError("__traceback__ must be a traceback or None");
    if (traceback)
        as<PyException>(error)->traceback = asOrNull<PyTraceback>(traceback);
    return restoreError(error);
}

Failure raiseObject(JSValue type, JSValue value)
{
    if (!isExceptionClass(type))
        return systemError("_PyErr_SetObject: exception %R is not a BaseException subclass", type);
    clearError();
    PoolScope scope;
    if (value && isException(value) && ((typeOf(value) == type && typeOf(type) == ty().type) || TRY(isSubclass(typeOf(value), type))))
        return raiseInstance(as<PyException>(value));
    if (JSValue error = createError(type, value))
        return raiseInstance(as<PyException>(error));
    ErrorSaver saver;
    JSString* text = repr(value);
    clearError();
    addNote(saver.error, format("Normalization failed: type=%s args=%S", asType(type), text ? text : STR("<unknown>")));
    return { };
}

Failure raiseList(JSValue type, const char* text, FormatArguments arguments)
{
    clearError();
    return raiseObject(type, TRY(formatList(text, arguments)));
}

Failure raiseListFromCause(JSValue type, const char* text, FormatArguments arguments)
{
    PoolScope scope;
    PyException* cause = takeError();
    raiseList(type, text, arguments);
    currentError()->setCause(cause);
    currentError()->context = cause;
    return { };
}

static Failure raiseNew(JSValue error) { return raiseInstance(as<PyException>(error)); }
Failure keyError(JSValue key) { return PoolScope(), raiseNew(exceptionNew(ty().KeyError, { key })); }
Failure memoryError() { return PoolScope(), restoreError(exceptionNew(ty().MemoryError, { })); }
Failure badInternalCall() { return systemError("bad argument to internal function"); }
Failure osError(JSValue filename, JSValue filename2) { return raiseFromErrno(ty().OSError, filename, filename2); }

Failure raiseFromErrno(JSValue type, JSValue filename, JSValue filename2)
{
    int number = errno;
    clearError();
    TRY(number != EINTR || checkSignals());
    PoolScope scope;
    JSValue values[] = { pyInt(number), number ? fsDecode(strerror(number)) : STR("Error"), filename, pyInt(0), filename2 };
    JSValue error = TRY(apply(type, { values, !filename ? 2 : filename2 ? 5 : 3, nullptr }));
    return raiseObject(typeOf(error), error);
}

Failure raiseStopIteration(JSValue value) { return PoolScope(), isNone(value) ? raiseNew(exceptionNew(ty().StopIteration, { })) : restoreError(typeCall(ty().StopIteration, { value })); }

JSValue takeStopIterationValue()
{
    if (!hasError())
        return None;
    TRY(errorMatches(ty().StopIteration));
    return TRY(orNone(static_cast<PyStopIteration*>(takeError())->value));
}

Failure raiseImportError(JSValue type, JSString* message, JSValue name, JSValue path, JSValue nameFrom)
{
    PoolScope scope;
    JSValue values[] = { TRY(message), orNone(name), orNone(path), orNone(nameFrom) };
    JSValue error = TRY(apply(type, { values, 1, tupleOf(ID(name), ID(path), ID(name_from)) }));
    return raiseObject(typeOf(error), error);
}

Failure raiseNameError(JSValue type, const char* text, JSValue name)
{
    clearError(), raise(type, text, TRY(utf8(name)).data());
    if (type == ty().NameError && errorMatches(type))
        static_cast<PyNameError*>(currentError())->name = name;
    return { };
}

size_t kilobytesOfStackInUse() { return (static_cast<uint8_t*>(Thread::currentSingleton().stack().origin()) - static_cast<uint8_t*>(currentStackPointer())) / KB; }
bool stackOverflow(const char* where) { return growStackForNativeCode() || raise(ty().RecursionError, "Stack overflow (used %zu kB)%s", kilobytesOfStackInUse(), where); }

JSValue despiteError(const ScopedLambda<JSValue()>& function)
{
    ASSERT(rt().wasCalledWithError);
    SetForScope wasCalledWithError(rt().wasCalledWithError, false);
    PyException* earlier = takeError();
    JSValue result = function();
    return hasError() || restoreError(earlier), result;
}

Failure chainError(PyException* earlier)
{
    if (!hasError())
        return restoreError(earlier);
    if (earlier)
        currentError()->context = earlier;
    return { };
}

Failure noteErrorList(const char* text, FormatArguments arguments)
{
    PyException* error = TRY(takeError());
    addNote(error, formatList(text, arguments));
    return chainError(error);
}

PyType* newExceptionType(const char* name, JSValue base, const char* doc, PyDict* dict)
{
    if (!base)
        base = ty().Exception;
    if (!dict)
        dict = newDict();
    TRY(!doc || dict->set(ID(__doc__), newStr(doc)));
    return newHeapType(name, isTuple(base) ? asTuple(base)->span() : Values { &base, 1 }, dict);
}

const char* stateBeforeRuntime();
void fatalError(const char* message, Runtime* runtime, int exitCode)
{
    if (static std::atomic<bool> isReentrant; !isReentrant.exchange(true)) {
        if (!mainRuntime)
            fprintf(stderr, "Fatal Python error: %s\nPython runtime state: %s\n\n", message, stateBeforeRuntime()), fatalError(message, nullptr, exitCode);
        fprintf(stderr, mainRuntime->isFinalizing ? "Fatal Python error: %s\nPython runtime state: finalizing (tstate=0x%016zx)\n" : mainRuntime->isInitialized ? "Fatal Python error: %s\nPython runtime state: initialized\n"
            : "Fatal Python error: %s\nPython runtime state: core initialized\n", message, std::bit_cast<size_t>(mainRuntime->finalizingThread));
        PyException* error = attachedThread() && rt().sys && unlessNone(rt().sys->get(ID(stderr))) ? takeError() : nullptr;
        if (error)
            displayException(error), flushIgnoringErrors(rt().sys->get(ID(stderr)));
        if (!error || !error->traceback)
            fputc('\n', stderr), dumpTracebacks(*runtime);
        dumpExtensionModules(2, *runtime);
        if (attachedThread() && rt().sys)
            clearError(), flushIgnoringErrors(rt().sys->get(ID(stdout))), flushIgnoringErrors(rt().sys->get(ID(stderr)));
    }
    if (exitCode >= 0)
        _exit(exitCode);
    signal(SIGABRT, SIG_DFL);
    abort();
}

// Syntax errors

JSString* programText(JSValue filename, int line, const char* encoding)
{
    PoolScope poolScope;
    if (!filename || line <= 0)
        return nullptr;
    ErrorSaver saver;
    std::string contents = TRY(readSourceFile(filename));
    CString found = encoding ? CString(encoding) : findSourceEncoding(contents);
    size_t start = contents.starts_with("\xef\xbb\xbf") ? 3 : 0;
    auto endOfLine = [&] { return std::min(contents.find_first_of("\r\n", start), contents.size()); };
    while (--line && start < contents.size()) {
        start = endOfLine();
        start += contents.compare(start, 2, "\r\n") ? 1 : 2;
    }
    if (start >= contents.size())
        return nullptr;
    std::string text = contents.substr(start, endOfLine() - start) + (endOfLine() < contents.size() ? "\n" : "");
    return decode(bytesOf(text).first(std::min<size_t>(text.size(), 999)), found.isNull() ? "utf-8" : found.data(), "replace");
}

Failure raiseSyntaxError(JSString* message, JSValue filename, int line, int column, int endLine, int endColumn)
{
    TRY(message);
    return raiseObject(ty().SyntaxError, tupleOf(message, tupleOf(filename, pyInt(line), pyInt(column), orNone(programText(filename, line, nullptr)), pyInt(endLine), pyInt(endColumn))));
}

bool emitSyntaxWarning(JSString* message, JSValue filename, int line, int column, int endLine, int endColumn, JSValue module)
{
    if (warnExplicit(ty().SyntaxWarning, TRY(message), filename, line, module, { }))
        return true;
    return swallow(ty().SyntaxWarning) && raiseSyntaxError(message, filename, line, column, endLine, endColumn);
}

void setSyntaxErrorMetadata(JSValue error, JSValue metadata) { as<PySyntaxError>(error)->metadata = metadata; }

// Exceptions that cannot be raised

bool writeToFile(JSValue file, JSString* text) { PoolScope poolScope; return text && callMethod(file, ID(write), text); }

PY_STRUCT(UnraisableHookArgs, "UnraisableHookArgs", exc_type, exc_value, exc_traceback, err_msg, object)

static bool writeUnraisableToStderr(JSValue type, JSValue error, JSValue traceback, JSValue message, JSValue object)
{
    JSValue file = rt().sys->get(ID(stderr));
    if (!file || isNone(file))
        return true;
    auto writeOr = [&](JSString* text, JSString* fallback) {
        if (writeToFile(file, text))
            return true;
        clearError();
        return writeToFile(file, fallback);
    };
    if (!isNone(object)) {
        TRY(isNone(message) ? writeToFile(file, STR("Exception ignored in: ")) : writeToFile(file, str(message)) && writeToFile(file, STR(": ")));
        TRY(writeOr(repr(object), STR("<object repr() failed>")) && writeToFile(file, STR("\n")));
    } else if (!isNone(message))
        TRY(writeToFile(file, str(message)) && writeToFile(file, STR(":\n")));
    if (SUCCEEDS(call(importAttr(ID(traceback), ID(_print_exception_bltin)), error, file)))
        return true;
    clearError();
    if (!isNone(traceback) && !printTraceback(traceback, file))
        clearError();
    if (!isType(type))
        return true;
    JSValue module = getAttr(type, ID(__module__));
    if (!module || !isStr(module))
        TRY(writeOr(nullptr, STR("<unknown>")));
    else if (!equalStrings(asStr(module), ID(builtins)) && !equalStrings(asStr(module), ID(__main__)))
        TRY(writeToFile(file, str(module)) && writeToFile(file, STR(".")));
    TRY(writeToFile(file, str(asType(type)->qualnameObject())));
    TRY(isNone(error) || (writeToFile(file, STR(": ")) && writeOr(str(error), STR("<exception str() failed>"))));
    return writeToFile(file, STR("\n")) && callMethod(file, ID(flush));
}

JSValue defaultUnraisableHook(JSValue args)
{
    if (!isExactly(args, TYPE(UnraisableHookArgs)))
        return typeError("sys.unraisablehook argument type must be UnraisableHookArgs");
    PyTuple* items = asTuple(args);
    return noneIf(writeUnraisableToStderr(items->at(0), items->at(1), items->at(2), items->at(3), items->at(4)));
}

void writeUnraisable(JSString* message, JSValue object)
{
    if (mustEnd())
        return clearError();
    PoolMark mark;
    PyException* error = takeError();
    if (PyFrame* frame = error->wholeTraceback() ? nullptr : currentFrame())
        addTraceback(error, frame, frame->lasti());
    auto keepTraceback = makeScopeExit([&, traceback = retained(error->traceback.bits())] { mark.reset(), forget(error), releaseInOrder(traceback), settle(); });
    if (JSValue hook = rt().sys->get(ID(unraisablehook))) {
        PyTuple* args = newStructSequence(TYPE(UnraisableHookArgs), { typeOf(error), error, orNone(error->traceback), orNone(message), orNone(object) });
        if (!AUDIT("sys.unraisablehook", hook, args)) {
            message = STR("Exception ignored in audit hook");
            object = { };
            error = takeError();
        } else if (!isNone(hook)) {
            if (SUCCEEDS(call(hook, args)))
                return;
            message = STR("Exception ignored in sys.unraisablehook");
            object = hook;
            error = takeError();
        }
    }
    writeUnraisableToStderr(typeOf(error), error, noted(orNone(error->traceback)), orNone(message), orNone(object));
    clearError();
}

#include "PyErrors.inc"

} // namespace JSC::Py
