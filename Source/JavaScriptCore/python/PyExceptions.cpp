#include "config.h"
#include "Py.h"

namespace JSC::Py {

PyException::PyException(VM& vm, Structure* structure)
    : Base(vm, structure, ErrorType::Error)
{
    args = emptyTuple();
    m_errorInfoMaterialized = true;
    owesTraceback = false;
}

JSValue exceptionNew(PyType* type, const Args& args)
{
    auto* self = allocateAs<PyException>(type);
    self->args = OWN(TRY(newTuple(args.positional())));
    return self;
}

static bool setArgs(PyException* self, Values args)
{
    if (!std::ranges::equal(self->args->span(), args))
        self->args = OWN(TRY(newTuple(args))), self->didChange(), settle();
    return true;
}

static JSValue reduceWith(PyException* self, PyTuple* args, PyDict* state) { return state ? tupleOf(typeOf(self), args, state) : tupleOf(typeOf(self), args); }

bool addNote(PyException* self, JSValue note)
{
    TRY(!!note);
    JSValue notes = TRY(getOptionalAttr(self, ID(__notes__)));
    if (!notes)
        TRY_KEEPING(setAttr(self, ID(__notes__), notes = newList()));
    return isList(notes) ? asList(notes)->append(note) : isArrayLike(notes) ? !!callMethod(notes, ID(append), note) : typeError("Cannot add note: __notes__ is not a list");
}

PY_TYPE(BaseException, "BaseException", PyException, object)
MEMBER(BaseException, __suppress_context__, suppressContext, Writable)
INIT(BaseException)(PyException* self, const Args& args) { return noKeywords(typeOf(self)->name(), args) && setArgs(self, args.positional()); }
SLOT(BaseException, tp_str)(PyException* self) { return !self->args->size() ? emptyStr() : strObject(self->args->size() == 1 ? self->args->at(0) : self->args); }
SLOT(BaseException, tp_repr)(PyException* self)
{
    const char* name = typeOf(self)->shortName();
    return self->args->size() == 1 ? format("%s(%R)", name, self->args->at(0)) : format("%s%R", name, self->args);
}
DEF(BaseException, __reduce__)(PyException* self) { return reduceWith(self, self->args, dictIfAny(self)); }
DEF(BaseException, __setstate__)(PyException* self, JSValue state)
{
    if (isNone(state))
        return None;
    if (!isDict(state))
        return typeError("state is not a dictionary");
    for (auto [key, value] : *asDict(state))
        TRY(setAttr(self, key, value));
    return None;
}
DEF(BaseException, add_note)(PyException* self, StrObject note) { return noneIf(addNote(self, note)); }

GETTER(BaseException, args)(PyException* self) { return self->args; }
SETTER(BaseException, args)(PyException* self, JSValue value)
{
    if (!value)
        return typeError("args may not be deleted");
    self->args = OWN(TRY(toTuple(value)));
    return self->didChange(), true;
}
GETTER(BaseException, __traceback__)(PyException* self) { return orNone(self->wholeTraceback()); }
SETTER(BaseException, __traceback__)(PyException* self, JSValue value)
{
    if (!value)
        return typeError("__traceback__ may not be deleted");
    if (!isNone(value) && !isExactly(value, ty().traceback))
        return typeError("__traceback__ must be a traceback or None");
    self->traceback = asOrNull<PyTraceback>(value);
    self->owesTraceback = false;
    return true;
}
DEF(BaseException, with_traceback)(PyException* self, JSValue traceback) { return BaseException_set___traceback__(self, traceback) ? self : nullptr; }

static bool checkLink(JSValue value, const char* name)
{
    if (!value)
        return typeError("__%s__ may not be deleted", name);
    return isNone(value) || isException(value) || typeError("exception %s must be None or derive from BaseException", name);
}
GETTER(BaseException, __context__)(PyException* self) { return orNone(self->context); }
SETTER(BaseException, __context__)(PyException* self, JSValue value)
{
    TRY(checkLink(value, "context"));
    self->context = asOrNull<PyException>(value);
    return true;
}
GETTER(BaseException, __cause__)(PyException* self) { return orNone(self->cause); }
SETTER(BaseException, __cause__)(PyException* self, JSValue value)
{
    TRY(checkLink(value, "cause"));
    self->setCause(asOrNull<PyException>(value));
    return true;
}

PY_TYPE(Exception, "Exception", PyException, BaseException)
PY_TYPE(GeneratorExit, "GeneratorExit", PyException, BaseException)
PY_TYPE(KeyboardInterrupt, "KeyboardInterrupt", PyException, BaseException)
PY_TYPE(ArithmeticError, "ArithmeticError", PyException, Exception)
PY_TYPE(AssertionError, "AssertionError", PyException, Exception)
PY_TYPE(BufferError, "BufferError", PyException, Exception)
PY_TYPE(EOFError, "EOFError", PyException, Exception)
PY_TYPE(LookupError, "LookupError", PyException, Exception)
PY_TYPE(ReferenceError, "ReferenceError", PyException, Exception)
PY_TYPE(RuntimeError, "RuntimeError", PyException, Exception)
PY_TYPE(StopAsyncIteration, "StopAsyncIteration", PyException, Exception)
PY_TYPE(SystemError, "SystemError", PyException, Exception)
PY_TYPE(TypeError, "TypeError", PyException, Exception)
PY_TYPE(ValueError, "ValueError", PyException, Exception)
PY_TYPE(Warning, "Warning", PyException, Exception)
PY_TYPE(FloatingPointError, "FloatingPointError", PyException, ArithmeticError)
PY_TYPE(OverflowError, "OverflowError", PyException, ArithmeticError)
PY_TYPE(ZeroDivisionError, "ZeroDivisionError", PyException, ArithmeticError)
PY_TYPE(BytesWarning, "BytesWarning", PyException, Warning)
PY_TYPE(DeprecationWarning, "DeprecationWarning", PyException, Warning)
PY_TYPE(EncodingWarning, "EncodingWarning", PyException, Warning)
PY_TYPE(FutureWarning, "FutureWarning", PyException, Warning)
PY_TYPE(ImportWarning, "ImportWarning", PyException, Warning)
PY_TYPE(PendingDeprecationWarning, "PendingDeprecationWarning", PyException, Warning)
PY_TYPE(ResourceWarning, "ResourceWarning", PyException, Warning)
PY_TYPE(RuntimeWarning, "RuntimeWarning", PyException, Warning)
PY_TYPE(SyntaxWarning, "SyntaxWarning", PyException, Warning)
PY_TYPE(UnicodeWarning, "UnicodeWarning", PyException, Warning)
PY_TYPE(UserWarning, "UserWarning", PyException, Warning)
PY_TYPE(BlockingIOError, "BlockingIOError", PyOSError, OSError)
PY_TYPE(ChildProcessError, "ChildProcessError", PyOSError, OSError)
PY_TYPE(ConnectionError, "ConnectionError", PyOSError, OSError)
PY_TYPE(FileExistsError, "FileExistsError", PyOSError, OSError)
PY_TYPE(FileNotFoundError, "FileNotFoundError", PyOSError, OSError)
PY_TYPE(InterruptedError, "InterruptedError", PyOSError, OSError)
PY_TYPE(IsADirectoryError, "IsADirectoryError", PyOSError, OSError)
PY_TYPE(NotADirectoryError, "NotADirectoryError", PyOSError, OSError)
PY_TYPE(PermissionError, "PermissionError", PyOSError, OSError)
PY_TYPE(ProcessLookupError, "ProcessLookupError", PyOSError, OSError)
PY_TYPE(TimeoutError, "TimeoutError", PyOSError, OSError)
PY_TYPE(IndentationError, "IndentationError", PySyntaxError, SyntaxError)
PY_TYPE(_IncompleteInputError, "_IncompleteInputError", PySyntaxError, SyntaxError)
PY_TYPE(IndexError, "IndexError", PyException, LookupError)
PY_TYPE(ImportCycleError, "ImportCycleError", PyImportError, ImportError)
PY_TYPE(ModuleNotFoundError, "ModuleNotFoundError", PyImportError, ImportError)
PY_TYPE(NotImplementedError, "NotImplementedError", PyException, RuntimeError)
PY_TYPE(PythonFinalizationError, "PythonFinalizationError", PyException, RuntimeError)
PY_TYPE(RecursionError, "RecursionError", PyException, RuntimeError)
PY_TYPE(UnboundLocalError, "UnboundLocalError", PyNameError, NameError)
PY_TYPE(UnicodeError, "UnicodeError", PyException, ValueError)
PY_TYPE(BrokenPipeError, "BrokenPipeError", PyOSError, ConnectionError)
PY_TYPE(ConnectionAbortedError, "ConnectionAbortedError", PyOSError, ConnectionError)
PY_TYPE(ConnectionRefusedError, "ConnectionRefusedError", PyOSError, ConnectionError)
PY_TYPE(ConnectionResetError, "ConnectionResetError", PyOSError, ConnectionError)
PY_TYPE(TabError, "TabError", PySyntaxError, IndentationError)

PY_TYPE(MemoryError, "MemoryError", PyException, Exception)
NEW(MemoryError)(PyType* type, const Args& args) { return exceptionNew(type, args); }

PY_TYPE(KeyError, "KeyError", PyException, LookupError)
SLOT(KeyError, tp_str)(PyException* self) { return self->args->size() == 1 ? reprObject(self->args->at(0)) : BaseException_tp_str(self); }

PY_TYPE(StopIteration, "StopIteration", PyStopIteration, Exception)
MEMBER(StopIteration, value, value, Writable)
INIT(StopIteration)(PyStopIteration* self, const Args& args)
{
    TRY(BaseException___init__(self, args));
    self->value = orNone(args.get(0));
    return true;
}

PY_TYPE(SystemExit, "SystemExit", PySystemExit, BaseException)
MEMBER(SystemExit, code, code, Writable)
INIT(SystemExit)(PySystemExit* self, const Args& args)
{
    TRY(BaseException___init__(self, args));
    if (args.size())
        self->code = args.size() == 1 ? args[0] : self->args;
    return true;
}

PY_TYPE(BaseExceptionGroup, "BaseExceptionGroup", PyExceptionGroup, BaseException)
MEMBER(BaseExceptionGroup, message, message)
MEMBER(BaseExceptionGroup, exceptions, exceptions)
NEW(BaseExceptionGroup)(PyType* type, const Args& args)
{
    StrObject message;
    JSValue sequence;
    TRY(parseTuple("BaseExceptionGroup.__new__", args.positional(), 2, message, sequence));
    if (!isSequence(sequence))
        return typeError("second argument (exceptions) must be a sequence");
    JSValue text = givesList(sequence) || isTuple(sequence) ? JSValue() : TRY(reprObject(sequence));
    PyTuple* exceptions = TRY(toTuple(sequence));
    if (!exceptions->size())
        return valueError("second argument (exceptions) must be a non-empty sequence");
    bool nestsBaseExceptions = false;
    for (ssize i = 0; i < exceptions->size(); ++i) {
        if (!isException(exceptions->at(i)))
            return valueError("Item %zd of second argument (exceptions) is not an exception", i);
        nestsBaseExceptions |= !TRY(isInstance(exceptions->at(i), ty().Exception));
    }
    if (nestsBaseExceptions && type->isSubtypeOf(ty().Exception))
        return type == ty().ExceptionGroup ? typeError("Cannot nest BaseExceptions in an ExceptionGroup") : typeError("Cannot nest BaseExceptions in '%.200s'", type);
    auto* self = as<PyExceptionGroup>(TRY(exceptionNew(type == ty().BaseExceptionGroup && !nestsBaseExceptions ? ty().ExceptionGroup : type, args)));
    self->message = message.value;
    self->exceptions = exceptions;
    self->exceptionsRepr = text;
    return self;
}
INIT(BaseExceptionGroup)(PyException* self, const Args& args) { return BaseException___init__(self, args); }
SLOT(BaseExceptionGroup, tp_str)(PyExceptionGroup* self) { return self = castSelf<PyExceptionGroup*>(self), format("%S (%zd sub-exception%s)", self->message, self->exceptions->size(), self->exceptions->size() > 1 ? "s" : ""); }
SLOT(BaseExceptionGroup, tp_repr)(PyExceptionGroup* self)
{
    JSValue text = (self = castSelf<PyExceptionGroup*>(self))->exceptionsRepr;
    if (!text)
        text = TRY(repr(self->args->size() == 2 && shownTypeOf(self->args->at(1))->has(ListSubclass) ? JSValue(toList(self->exceptions)) : self->exceptions));
    return format("%s(%R, %U)", typeOf(self)->shortName(), self->message, text);
}
DEF(BaseExceptionGroup, derive)(PyExceptionGroup* self, JSValue exceptions) { return call(ty().BaseExceptionGroup, self->message, exceptions); }

static bool isGroup(JSValue value) { return isInstanceOf(value, ty().BaseExceptionGroup); }

static JSValue subset(PyException* original, PyList* exceptions)
{
    if (!exceptions->size())
        return None;
    JSValue result = TRY(callAttr(original, ID(derive), exceptions));
    if (!isGroup(result))
        return typeError("derive must return an instance of BaseExceptionGroup");
    auto* group = as<PyException>(result);
    if (original->wholeTraceback())
        group->traceback = original->traceback;
    group->context = original->context;
    group->setCause(original->cause);
    if (JSValue notes = TRY(getOptionalAttr(original, ID(__notes__))); notes && isSequence(notes))
        TRY(setAttr(group, ID(__notes__), afterUsing(notes, toList(notes))));
    return group;
}

static bool split(JSValue exception, const ScopedLambda<Truth(JSValue)>& matches, JSValue& match, JSValue* rest)
{
    match = TRY(matches(exception)) ? exception : None;
    if (rest)
        *rest = isNone(match) ? exception : None;
    if (!isNone(match) || !isGroup(exception))
        return true;
    TRY(checkStack(" in exceptiongroup_split_recursive"));
    PyList* matched = newList();
    PyList* others = newList();
    for (JSValue item : tidily(*castSelf<PyExceptionGroup*>(exception)->exceptions)) {
        JSValue itemMatch;
        JSValue itemRest = None;
        TRY_KEEPING(split(item, matches, itemMatch, rest ? &itemRest : nullptr));
        TRY((isNone(itemMatch) || matched->append(itemMatch)) && (isNone(itemRest) || others->append(itemRest)));
    }
    auto letGo = makeScopeExit([&] { forgetOnce(matched), forgetOnce(others); });
    match = TRY(subset(as<PyException>(exception), matched));
    return !rest || (*rest = TRY(subset(as<PyException>(exception), others)));
}

static bool splitBy(JSValue self, JSValue matcher, JSValue& match, JSValue* rest)
{
    bool isPredicate = isCallable(matcher) && !isType(matcher);
    if (!isPredicate && !isExceptionClass(matcher) && !(isExactTuple(matcher) && std::ranges::all_of(*asTuple(matcher), isExceptionClass)))
        return typeError("expected an exception type, a tuple of exception types, or a callable (other than a class)");
    return split(self, [&](JSValue item) { return isPredicate ? satisfies(matcher, item) : exceptionMatches(item, matcher); }, match, rest);
}

DEF(BaseExceptionGroup, split)(JSValue self, JSValue matcher)
{
    JSValue match, rest;
    TRY_KEEPING(splitBy(self, matcher, match, &rest));
    return tupleOf(match, rest);
}
DEF(BaseExceptionGroup, subgroup)(JSValue self, JSValue matcher)
{
    JSValue match;
    TRY_KEEPING(splitBy(self, matcher, match, nullptr));
    return match;
}

static bool collectLeaves(JSValue exception, HashSet<JSCell*>& leaves)
{
    if (!isGroup(exception)) {
        leaves.add(exception.asCell());
        return true;
    }
    TRY(checkStack(" in collect_exception_group_leaf_ids"));
    return std::ranges::all_of(*castSelf<PyExceptionGroup*>(exception)->exceptions, [&](JSValue item) { return collectLeaves(item, leaves); });
}

JSValue prepareReraiseStar(JSValue originalValue, PyList* exceptions)
{
    if (!exceptions->size())
        return None;
    if (!isGroup(originalValue))
        return exceptions->at(0);
    auto* original = as<PyException>(originalValue);
    PyList* raised = newList();
    HashSet<JSCell*> leaves;
    FOR_EACH(item, exceptions) {
        if (auto* e = asOrNull<PyException>(item))
            TRY(e->traceback == original->traceback && e->cause == original->cause && e->context == original->context ? collectLeaves(e, leaves) : raised->append(e));
    }
    JSValue reraised;
    TRY_KEEPING(split(original, [&](JSValue item) { return Truth(leaves.contains(item.asCell())); }, reraised, nullptr));
    if (!raised->size())
        return reraised;
    TRY(isNone(reraised) || raised->append(reraised));
    return raised->size() > 1 ? call(ty().BaseExceptionGroup, emptyStr(), raised) : raised->at(0);
}

// Stores keyword-only arguments in consecutive fields.
template<size_t count> static bool initWithKeywords(PyException* self, const Args& args, const char* name, const char* const (&names)[count], void* firstField, int step = 1)
{
    TRY(setArgs(self, args.positional()));
    JSValue buffer[count];
    TRY(Signature { name, names, count }.bind(args.onlyKeywords(), buffer));
    for (size_t i = 0; i < count; ++i)
        didReplace(self, std::exchange(static_cast<JSValue*>(firstField)[step * static_cast<int>(i)], buffer[i]), buffer[i]), vm().writeBarrier(self), settle();
    return true;
}

static PyDict* stateWith(PyException* self, std::initializer_list<std::pair<JSString*, JSValue>> items)
{
    PyDict* dict = dictIfAny(self);
    dict = dict ? TRY(dict->copy()) : newDict();
    for (auto [name, value] : items)
        TRY(!value || dict->set(name, value));
    return dict;
}

PY_TYPE(ImportError, "ImportError", PyImportError, Exception)
MEMBER(ImportError, msg, message, Writable)
MEMBER(ImportError, name, name, Writable)
MEMBER(ImportError, path, path, Writable)
MEMBER(ImportError, name_from, nameFrom, Writable)
INIT(ImportError)(PyImportError* self, const Args& args)
{
    TRY(initWithKeywords(self, args, "ImportError", { "name", "path", "name_from" }, &self->name));
    self->message = args.size() == 1 ? args[0] : JSValue();
    return true;
}
SLOT(ImportError, tp_str)(PyImportError* self) { return self->message && isExactStr(self->message) ? self->message.get() : BaseException_tp_str(self); }
SLOT(ImportError, tp_repr)(PyImportError* self)
{
    bool needsComma = self->args->size();
    Str base(TRY(BaseException_tp_repr(self)));
    StrBuilder builder;
    builder.append(base, 0, base.size() - 1);
    TRY(!self->name || builder.appendFormat("%sname=%R", std::exchange(needsComma, true) ? ", " : "", self->name));
    TRY(!self->path || builder.appendFormat("%spath=%R", needsComma ? ", " : "", self->path));
    builder.append(')');
    return builder.finish();
}
DEF(ImportError, __reduce__)(PyImportError* self)
{
    if (!self->name && !self->path && !self->nameFrom)
        return BaseException___reduce__(self);
    return reduceWith(self, self->args, TRY(stateWith(self, { { ID(name), self->name }, { ID(path), self->path }, { ID(name_from), self->nameFrom } })));
}

PY_TYPE(NameError, "NameError", PyNameError, Exception)
MEMBER(NameError, name, name, Writable)
INIT(NameError)(PyNameError* self, const Args& args) { return initWithKeywords(self, args, "NameError", { "name" }, &self->name); }

PY_TYPE(AttributeError, "AttributeError", PyAttributeError, Exception)
MEMBER(AttributeError, name, name, Writable)
MEMBER(AttributeError, obj, object, Writable)
INIT(AttributeError)(PyAttributeError* self, const Args& args) { return initWithKeywords(self, args, "AttributeError", { "name", "obj" }, &self->name, -1); }
DEF(AttributeError, __getstate__)(PyAttributeError* self) { return stateWith(self, { { ID(name), self->name }, { ID(args), self->args } }); }
DEF(AttributeError, __reduce__)(PyAttributeError* self) { return tupleOf(typeOf(self), self->args, TRY(AttributeError___getstate__(self))); }

PY_TYPE(OSError, "OSError", PyOSError, Exception)
MEMBER(OSError, errno, errorNumber, Writable)
MEMBER(OSError, strerror, errorString, Writable)
MEMBER(OSError, filename, filename, Writable)
MEMBER(OSError, filename2, filename2, Writable)

static PyType* typeForErrno(int64_t number)
{
    switch (number) {
    case EAGAIN: case EALREADY: case EINPROGRESS: return ty().BlockingIOError;
    case EPIPE: case ESHUTDOWN: return ty().BrokenPipeError;
    case ECHILD: return ty().ChildProcessError;
    case ECONNABORTED: return ty().ConnectionAbortedError;
    case ECONNREFUSED: return ty().ConnectionRefusedError;
    case ECONNRESET: return ty().ConnectionResetError;
    case EEXIST: return ty().FileExistsError;
    case ENOENT: return ty().FileNotFoundError;
    case EISDIR: return ty().IsADirectoryError;
    case ENOTDIR: return ty().NotADirectoryError;
    case EINTR: return ty().InterruptedError;
    case EACCES: case EPERM: return ty().PermissionError;
    case ESRCH: return ty().ProcessLookupError;
    case ETIMEDOUT: return ty().TimeoutError;
    default: return ty().OSError;
    }
}

static PyDict* typesByErrno()
{
    return asDict(LAZY([](PyDict* result) {
        for (int number = 0; number < 256; ++number)
            typeForErrno(number) == ty().OSError || result->set(jsNumber(number), typeForErrno(number));
        return result;
    }(newDict())));
}

static bool usesInit(PyType* type) { return type->tp_init != ty().OSError->tp_init && type->tp_new == ty().OSError->tp_new; }
static Args errnoArgs(const Args& args) { return args.size() >= 2 && args.size() <= 5 ? args : Args { }; }

static bool fillOSError(PyOSError* self, const Args& args)
{
    Args parsed = errnoArgs(args);
    Values kept = args.positional();
    if (JSValue filename = unlessNone(parsed.get(2))) {
        if (isExactly(self, ty().BlockingIOError) && isNumber(filename))
            self->written = TRY(toSize(filename, ty().ValueError));
        else {
            self->filename = filename;
            if (JSValue filename2 = unlessNone(parsed.get(4)))
                self->filename2 = filename2;
            kept = kept.first(2);
        }
    }
    self->errorNumber = parsed.get(0);
    self->errorString = parsed.get(1);
    return setArgs(self, kept);
}

NEW(OSError)(PyType* type, const Args& args)
{
    if (usesInit(type))
        return type->allocate();
    TRY(noKeywords(type->name(), args));
    if (JSValue number = errnoArgs(args).get(0); number && type == ty().OSError && isInt(number))
        type = number.isInt32() ? typeForErrno(number.asInt32()) : asType(TRY(typesByErrno()->find(number)) ?: type);
    auto* self = allocateAs<PyOSError>(type);
    TRY(fillOSError(self, args));
    return self;
}
INIT(OSError)(PyOSError* self, const Args& args) { return !usesInit(typeOf(self)) || (noKeywords(typeOf(self)->name(), args) && fillOSError(castSelf<PyOSError*>(self), args)); }
SLOT(OSError, tp_str)(PyOSError* self)
{
    if ((self = castSelf<PyOSError*>(self))->filename)
        return format(self->filename2 ? "[Errno %S] %S: %R -> %R" : "[Errno %S] %S: %R", orNone(self->errorNumber), orNone(self->errorString), self->filename, self->filename2);
    return self->errorNumber && self->errorString ? format("[Errno %S] %S", self->errorNumber, self->errorString) : BaseException_tp_str(self);
}
DEF(OSError, __reduce__)(PyOSError* self)
{
    PyTuple* args = self->args;
    if (args->size() == 2 && self->filename)
        args = self->filename2 ? tupleOf(args->at(0), args->at(1), self->filename, None, self->filename2) : tupleOf(args->at(0), args->at(1), self->filename);
    return reduceWith(self, args, dictIfAny(self));
}
GETTER(OSError, characters_written)(PyOSError* self) { return self->written == -1 ? attributeError("characters_written") : pyInt(self->written); }
SETTER(OSError, characters_written)(PyOSError* self, JSValue value)
{
    if (!value)
        return std::exchange(self->written, -1) != -1 || attributeError("characters_written");
    self->written = TRY(toSize(value, ty().ValueError));
    return true;
}

PY_TYPE(SyntaxError, "SyntaxError", PySyntaxError, Exception)
MEMBER(SyntaxError, msg, message, Writable)
MEMBER(SyntaxError, filename, filename, Writable)
MEMBER(SyntaxError, lineno, lineno, Writable)
MEMBER(SyntaxError, offset, offset, Writable)
MEMBER(SyntaxError, text, text, Writable)
MEMBER(SyntaxError, end_lineno, endLineno, Writable)
MEMBER(SyntaxError, end_offset, endOffset, Writable)
MEMBER(SyntaxError, print_file_and_line, printFileAndLine, Writable)
MEMBER(SyntaxError, _metadata, metadata, Writable)
INIT(SyntaxError)(PySyntaxError* self, const Args& args)
{
    TRY(BaseException___init__(self, args));
    if (args.size())
        self->message = args[0], settle();
    if (args.size() != 2)
        return true;
    Args info = TRY(toTuple(args[1]))->span();
    TRY(checkParseTuple(nullptr, info, 4, 7));
    auto set = [&, i = 0](auto&... fields) mutable { ((fields = info.get(i++), settle()), ...); };
    set(self->filename, self->lineno, self->offset, self->text, self->endLineno, self->endOffset, self->metadata);
    return !self->endLineno || self->endOffset || typeError("end_offset must be provided when end_lineno is provided");
}
SLOT(SyntaxError, tp_str)(PySyntaxError* self)
{
    JSValue message = noted(orNone(self->message));
    bool hasLine = self->lineno && isExactInt(self->lineno);
    int64_t line = hasLine ? int64IfFits(self->lineno).value_or(-1) : 0;
    if (!self->filename || !isStr(self->filename))
        return hasLine ? format("%S (line %ld)", message, line) : strObject(message);
    Str path(self->filename.get());
    return format(hasLine ? "%S (%U, line %ld)" : "%S (%U)", message, path.substring(path.reverseFind('/') + 1), line);
}

static bool checkObject(PyUnicodeError* self, bool asBytes)
{
    if (!self->object)
        return typeError("UnicodeError 'object' attribute is not set");
    return (asBytes ? isBytes(self->object) : isStr(self->object)) || typeError("UnicodeError 'object' attribute must be a %s", asBytes ? "bytes" : "string");
}

bool PyUnicodeError::range(bool asBytes, ssize& first, ssize& last)
{
    TRY(checkObject(this, asBytes));
    ssize size = asBytes ? asBytesObject(object)->size() : strLength(asStr(object));
    first = std::clamp<ssize>(start, 0, std::max<ssize>(size - 1, 0));
    last = std::min(std::max<ssize>(end, 1), size);
    return true;
}

static bool fillUnicodeError(PyUnicodeError* self, JSValue encoding, JSValue object, ssize start, ssize end, JSValue reason)
{
    if (encoding)
        self->encoding = encoding;
    self->object = object;
    self->start = start;
    self->end = end;
    self->reason = reason;
    return true;
}

static JSValue describe(PyUnicodeError* self, const char* verb)
{
    if (!self->object)
        return emptyStr();
    JSString* reason = TRY(str(self->reason));
    JSString* codec = *verb == 't' ? emptyStr() : TRY(format("'%S' codec ", self->encoding));
    bool isDecoding = *verb == 'd';
    TRY(checkObject(self, isDecoding));
    if (!isValidIndex(self->start, isDecoding ? asBytesObject(self->object)->size() : strLength(asStr(self->object))) || self->end != self->start + 1)
        return format("%Ucan't %s %s in position %zd-%zd: %U", codec, verb, isDecoding ? "bytes" : "characters", self->start, self->end - 1, reason);
    if (isDecoding)
        return format("%Ucan't decode byte 0x%02x in position %zd: %U", codec, asBytesObject(self->object)->data()[self->start], self->start, reason);
    char32_t c = Str(self->object.get())[self->start];
    return format("%Ucan't %s character '\\%U' in position %zd: %U", codec, verb, format(c <= 0xff ? "x%02x" : c <= 0xffff ? "u%04x" : "U%08x", c), self->start, reason);
}

PY_TYPE(UnicodeEncodeError, "UnicodeEncodeError", PyUnicodeError, UnicodeError)
MEMBER(UnicodeEncodeError, encoding, encoding, Writable)
MEMBER(UnicodeEncodeError, object, object, Writable)
MEMBER(UnicodeEncodeError, start, start, Writable)
MEMBER(UnicodeEncodeError, end, end, Writable)
MEMBER(UnicodeEncodeError, reason, reason, Writable)
SLOT(UnicodeEncodeError, tp_str)(PyUnicodeError* self) { return describe(self, "encode"); }

PY_TYPE(UnicodeDecodeError, "UnicodeDecodeError", PyUnicodeError, UnicodeError)
MEMBER(UnicodeDecodeError, encoding, encoding, Writable)
MEMBER(UnicodeDecodeError, object, object, Writable)
MEMBER(UnicodeDecodeError, start, start, Writable)
MEMBER(UnicodeDecodeError, end, end, Writable)
MEMBER(UnicodeDecodeError, reason, reason, Writable)
SLOT(UnicodeDecodeError, tp_str)(PyUnicodeError* self) { return describe(self, "decode"); }

PY_TYPE(UnicodeTranslateError, "UnicodeTranslateError", PyUnicodeError, UnicodeError)
MEMBER(UnicodeTranslateError, encoding, encoding, Writable)
MEMBER(UnicodeTranslateError, object, object, Writable)
MEMBER(UnicodeTranslateError, start, start, Writable)
MEMBER(UnicodeTranslateError, end, end, Writable)
MEMBER(UnicodeTranslateError, reason, reason, Writable)
SLOT(UnicodeTranslateError, tp_str)(PyUnicodeError* self) { return describe(self, "translate"); }

INIT(UnicodeEncodeError)(PyUnicodeError* self, const Args& args)
{
    StrObject encoding, object, reason;
    ssize start, end;
    return BaseException___init__(self, args) && parseTuple(nullptr, args, 5, encoding, object, start, end, reason) && fillUnicodeError(self, encoding, object, start, end, reason);
}
INIT(UnicodeDecodeError)(PyUnicodeError* self, const Args& args)
{
    StrObject encoding, reason;
    JSValue object;
    ssize start, end;
    TRY(BaseException___init__(self, args) && parseTuple(nullptr, args, 5, encoding, object, start, end, reason));
    if (Buffer buffer; !isBytes(object)) {
        TRY(buffer.acquire(object));
        object = TRY(newBytes(buffer.span()));
    }
    return fillUnicodeError(self, encoding, object, start, end, reason);
}
INIT(UnicodeTranslateError)(PyUnicodeError* self, const Args& args)
{
    StrObject object, reason;
    ssize start, end;
    return BaseException___init__(self, args) && parseTuple(nullptr, args, 4, object, start, end, reason) && fillUnicodeError(self, { }, object, start, end, reason);
}

#include "PyExceptions.inc"

} // namespace JSC::Py
