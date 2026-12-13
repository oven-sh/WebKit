#include "config.h"
#include "PyInterop.h"

#include "ArrayConstructor.h"
#include "BuiltinExecutables.h"
#include "CommonSlowPaths.h"
#include "BigIntObject.h"
#include "BooleanObject.h"
#include "BytecodeStructs.h"
#include "BytecodeUseDef.h"
#include "AsyncFunctionPrototype.h"
#include "AsyncGeneratorFunctionPrototype.h"
#include "AsyncGeneratorPrototype.h"
#include "AsyncIteratorPrototype.h"
#include "ConsoleObject.h"
#include "DatePrototype.h"
#include "DeferTermination.h"
#include "ErrorInstanceInlines.h"
#include "FrameTracers.h"
#include "FunctionPrototype.h"
#include "GeneratorFunctionPrototype.h"
#include "GeneratorPrototype.h"
#include "HeapIterationScope.h"
#include "IntlCollator.h"
#include "IntlDateTimeFormat.h"
#include "IntlNumberFormat.h"
#include "IntlSegments.h"
#include "IteratorOperations.h"
#include "JSCustomGetterFunction.h"
#include "JSCustomSetterFunction.h"
#include "JSFunctionWithFields.h"
#include "JSRemoteFunction.h"
#include "JSAsyncGenerator.h"
#include "JSArrayBufferViewInlines.h"
#include "JSIteratorConstructor.h"
#include "JSIteratorPrototype.h"
#include "JSPromiseConstructor.h"
#include "JSPromisePrototype.h"
#include "JSTypedArrayViewPrototype.h"
#include "JSWeakMapInlines.h"
#include "Lexer.h"
#include "NumberPrototype.h"
#include "ObjectConstructorInlines.h"
#include "OpcodeInlines.h"
#include "OperationsInlines.h"
#include "PyTables.h"
#include "ReflectObjectInlines.h"
#include "SetPrototype.h"
#include "StringConstructor.h"
#include "StringPrototype.h"
#include "JSMapInlines.h"
#include "JSModuleEnvironment.h"
#include "JSModuleLoader.h"
#include "JSModuleNamespaceObject.h"
#include "JSModuleRecord.h"
#include "JSWeakSet.h"
#include "ModuleRegistryEntry.h"
#if ENABLE(AOT)
#include "AOTModuleRecord.h"
#include "AOTRuntimeHooks.h"
#endif
#include "SubspaceInlines.h"
#include "SymbolTableInlines.h"
#include "SyntheticModuleRecord.h"
#include "WeakMapPrototypeInlines.h"
#include <wtf/text/StringToIntegerConversion.h>

// How JavaScript sees the objects of Python.

namespace JSC::Py {

PY_STATIC(support)
PY_STATIC(exported)
JSValue supportAttr(JSString* name) { return asDict(support())->get(name); }
static JSValue stored(JSObject* object, PropertyName key)
{
    unsigned attributes;
    return object->structure()->isQuickPropertyAccessAllowedForEnumeration() ? JSValue() : storedProperty(object, key, attributes);
}
static PropertyName overlayKey() { return &HIDDEN_KEY->uid(); }
JSObject* overlayOf(JSObject* object) { return TRY(stored(object, overlayKey())).getObject(); }

// Exceptions

static PyFrame* newFrameOfJS(const String& name, const String& file, int line) // Without a name, of a module.
{
    PyCode* code = TRY(PyCode::createEmpty(newStr(file.isEmpty() ? "<eval>"_s : file), newStr(name.isNull() ? "<module>"_s : name.isEmpty() ? "<anonymous>"_s : name), line));
    JSValue module = isExactDict(orNone(rt().modules)) ? asDict(rt().modules)->get(ID(js)) : JSValue();
    PyDict* globals = as<PyModule>(module && typeOf(module) == supportAttr(ID(module)) ? module : LAZY(newModule(ID(js))))->dict;
    return globals->setDefault(ID(__builtins__), rt().builtins) ? newDetachedFrame(TRY(PyFunction::create(code, globals)), globals) : nullptr;
}
static PyFrame* newFrameOfJS(CodeBlock* codeBlock, BytecodeIndex index)
{
    LineColumn position = codeBlock->lineColumnForBytecodeIndex(index);
    String file = codeBlock->ownerExecutable()->sourceURL();
    if (auto& remap = vm().computeLineColumnWithSourcemap())
        remap(vm(), codeBlock->source().provider(), position, file);
    return newFrameOfJS(codeBlock->codeType() == FunctionCode ? makeString(as<FunctionExecutable>(codeBlock->ownerExecutable())->ecmaName().string()) : String(), file, position.line);
}
void forEachFrameOfJS(const std::optional<FrameInfo>& inner, const std::optional<FrameInfo>& outer, ssize& toSkip, const ScopedLambda<bool(PyFrame*)>& function)
{
    CallFrame* start = inner ? inner->callFrame : vm().topCallFrame;
    TRY_VOID(rt().seesJavaScript && start && !(outer && (outer->callFrame == start || outer->callFrame == start->callerFrameOrEntryFrame())));
    DeferGC deferGC(vm());
    SetForScope top(vm().topCallFrame, start);
    SetForScope entry(vm().topEntryFrame, inner ? inner->entryFrame : vm().topEntryFrame);
    SetForScope unwatched(rt().watchedKinds, 0);
    ssize before = toSkip;
    bool hasCaller = false;
    auto isShown = [&](auto& frame) { return (frame.codeBlock() ? !frame.codeBlock()->isPython() && !frame.isImplementationVisibilityPrivate() : frame.isCompiledFrame()) && !frame.isBuiltinFunction(); };
    JSC::StackVisitor::visit(start, vm(), [&](auto& visitor) {
        if (outer && visitor->callFrame() == outer->callFrame)
            return IterationStatus::Done;
        if (hasCaller = !visitor->codeBlock() || !visitor->codeBlock()->isPython(); !isShown(*visitor) || toSkip-- > 0)
            return IterationStatus::Continue;
        PyFrame* frame = visitor->codeBlock() ? newFrameOfJS(visitor->codeBlock(), visitor->bytecodeIndex()) : newFrameOfJS(visitor->codeType() == visitor->Function ? visitor->functionName() : String(), visitor->sourceURL(), visitor->computeLineAndColumn().line);
        return frame && function(frame) ? IterationStatus::Continue : IterationStatus::Done;
    });
    if (!outer && hasCaller && toSkip == before && toSkip-- <= 0) // The event loop has called, or what has left its place to the callee.
        function(TRY_VOID(newFrameOfJS({ }, "<js>"_s, 1)));
}

static void addTraceback(PyException* error, PyFrame* frame) { addTraceback(error, frame, TRY_VOID(frame)->savedLasti); }
static void addTraceback(PyException* error, const Vector<StackFrame>& frames, bool onlyCompiled)
{
    PoolScope poolScope;
    for (auto& frame : frames | std::views::filter(&StackFrame::hasLineAndColumnInfo) | std::views::take_while([](auto& frame) { return !frame.codeBlock() || !frame.codeBlock()->isPython(); })) {
        if (!frame.isBuiltinFunction() && !(onlyCompiled && frame.codeBlock()))
            addTraceback(error, frame.codeBlock() ? newFrameOfJS(frame.codeBlock(), frame.bytecodeIndex()) : newFrameOfJS(frame.codeType() == FunctionCode ? frame.functionName(vm()) : String(), frame.sourceURL(vm()), frame.computeLineAndColumn().line));
    }
}

void addCompiledFrames(PyException* error, JSPromise* toReject) // They are unwound without telling.
{
    TRY_VOID(vm().hasCompiledCode() && error->traceback);
    DeferGC deferGC(vm());
    Vector<StackFrame> frames;
    if (auto* awaiters = toReject ? ErrorInstance::create(vm(), global()->errorStructure(), { }, { }) : nullptr)
        awaiters->setStackFrames(vm(), { }), embedder.attachAsyncStack(global(), awaiters, toReject), frames = *awaiters->stackTrace();
    if (frames.isEmpty())
        vm().interpreter.getStackTrace(error, frames, 0, 16);
    addTraceback(error, frames, true);
}
static void addTraceback(PyException* error, StringView stack)
{
    for (StringView line : stack.split('\n')) {
        TRY_OR(continue, line.startsWith("    at "_s));
        size_t open = (line = line.substring(line.startsWith("    at async "_s) ? 13 : 7)).endsWith(')') ? line.find(" ("_s) : notFound;
        StringView place = open == notFound ? line : line.substring(open + 2, line.length() - open - 3), rest = place.left(place.reverseFind(':')), file = rest.left(rest.reverseFind(':'));
        TRY_VOID(!file.endsWith(".py"_s) && !file.startsWith('<'));
        if (auto number = parseInteger<int>(rest.substring(file.length() + 1)); number && !file.startsWith("node:"_s) && !file.startsWith("internal:"_s) && !file.startsWith("bun:"_s) && file != "native"_s)
            addTraceback(error, newFrameOfJS(open == notFound ? String() : line.left(open).toString(), file.toString(), *number));
    }
}

// An error of JavaScript that has the stack of the place where JavaScript got the exception. Its cause tells how far the traceback went.
static Symbol* witnessKey() { return HIDDEN_KEY; }
static JSValue markOf(PyTraceback* traceback) { return jsNumber(static_cast<double>(std::bit_cast<uintptr_t>(traceback))); }
static ErrorInstance* witnessOf(PyException* error, PyTraceback*& earlier)
{
    JSObject* witness = asObject(TRY(hidden(error, witnessKey())));
    PyTraceback* found = error->traceback;
    for (JSValue mark = witness->getDirect(vm(), names().cause); markOf(found) != mark; found = found->next)
        TRY(!!found);
    return earlier = found, as<ErrorInstance>(witness);
}
JSValue captureStack(JSValue value, JSCell* above)
{
    if (PyTraceback* unused; hasJSType(value, ErrorInstanceType) && !isForeign(value) && rt().seesJavaScript && !witnessOf(as<PyException>(value), unused)) {
        auto* error = as<PyException>(value);
        error->putDirect(vm(), &witnessKey()->uid(), ErrorInstance::create(vm(), global()->errorStructure(), { }, markOf(error->traceback), nullptr, TypeNothing, ErrorType::Error, true, above), dontEnum);
        error->owesTraceback = !error->traceback;
    }
    return value;
}
void PyException::takeStack()
{
    owesTraceback = false;
    TRY_VOID(!traceback && rt().seesJavaScript);
    SuspendExceptionScope suspendException(Py::vm());
    DeferGC deferGC(Py::vm());
    SetForScope unwatched(rt().watchedKinds, 0);
    PoolScope poolScope;
    auto* source = isForeign(this) ? this : as<ErrorInstance>(TRY_VOID(hidden(this, witnessKey())));
    source->stackTrace() ? addTraceback(this, *source->stackTrace(), false) : addTraceback(this, source->framesAsString(Py::vm()));
}
static String definedByJS(JSObject* error, PropertyName name)
{
    JSValue found = TRY(overlayOf(error) ? overlayOf(error)->getDirect(vm(), name) : JSValue());
    return found.isString() ? implOf(asStr(found)) : nullptr;
}
String nameOfError(JSObject* error) { return definedByJS(error, names().name).isNull() ? String::fromUTF8(typeOf(error)->shortName()) : definedByJS(error, names().name); }
String messageOfError(JSObject* error) // As far as no code has to run.
{
    unsigned unused;
    JSValue found = storedProperty(error, names().message, unused) ?: as<PyException>(error)->args->size() ? as<PyException>(error)->args->span().back() : None;
    return isStr(found) ? implOf(asStr(found)) : definedByJS(error, names().message);
}
static JSValue stackOf(PyException* error)
{
    JSString* message = TRY(str(getProperty(error, names().message)));
    StringBuilder result;
    result.append(nameOfError(error), message->length() ? ": "_s : ""_s, view(message));
    PyTraceback* earlier = error->traceback;
    ErrorInstance* witness = witnessOf(error, earlier);
    String frames = witness ? witness->framesAsString(vm()) : emptyString();
    auto append = [&](PyTraceback* traceback, PyTraceback* end, StringView known) {
        Vector<PyTraceback*> entries;
        for (; traceback != end; traceback = traceback->next)
            entries.append(traceback);
        for (PyTraceback* entry : entries | std::views::reverse | std::views::take(global()->stackTraceLimit().value_or(0))) {
            PyCode* code = entry->frame->code;
            if (String place = makeString(view(asStr(code->filename)), ':', std::max(entry->line(), 1), ':'); !known.contains(place))
                result.append("\n    at "_s, view(asStr(code->qualname)), " ("_s, place, std::max(code->positionAt(entry->lasti).column, 0) + 1, ')');
        }
    };
    append(earlier, nullptr, { }), result.append(frames), append(error->traceback, earlier, frames);
    return newStr(result.toString());
}
bool onlyPassesCallOn(CallFrame* callFrame, EntryFrame* entryFrame)
{
    JSCell* callee = callFrame->jsCallee();
    if (callee->structure()->typeInfo().isPythonObject())
        return isTypeCell(callee) ? as<PyType>(callee)->has(HeapType) : !callee->inherits<PyBuiltin>();
    CallFrame* caller = TRY_KEEPING(callFrame->callerFrameOrEntryFrame() == entryFrame ? nullptr : callFrame->callerFrameUnlessCompiled(callee->vm(), entryFrame));
    return isPython(caller);
}

void unwindForeignFrame(CallFrame* callFrame)
{
    Exception* exception = vm().exceptionForInspection();
    TRY_VOID(hasJSType(exception->value(), ErrorInstanceType) && as<PyException>(exception->value())->traceback && rt().seesJavaScript);
    SuspendExceptionScope suspendException(vm());
    SetForScope unwindingDepth(rt().unwindingDepth, rt().unwindingDepth + 1);
    SetForScope unwatched(rt().watchedKinds, 0);
    PoolScope poolScope;
    CodeOrigin innermost = callFrame->codeOrigin();
    for (CodeOrigin* origin = &innermost; origin; origin = origin->inlineCallFrame()->getCallerSkippingTailCalls()) {
        CodeBlock* codeBlock = codeBlockAt(callFrame, *origin);
        std::pair<void*, void*> place { exception, callFrame->registers() + origin->stackOffset() };
        if (std::exchange(rt().lastUnwound, place) != place && !codeBlock->unlinkedCodeBlock()->isBuiltinFunction()) // Not again after `finally`.
            addTraceback(as<PyException>(exception->value()), newFrameOfJS(codeBlock, origin->bytecodeIndex()));
        TRY_VOID(origin->inlineCallFrame() && !codeBlock->handlerForBytecodeIndex(origin->bytecodeIndex()));
    }
}

static PyType* typeOfWrapper(JSValue thrown)
{
    SuspendExceptionScope suspendException(vm());
    PyType* type = isForeign(thrown) ? typeForPrototype(unproxied(asObject(thrown))->getPrototypeDirect()) : nullptr;
    PyType* derived = type && type->isSubtypeOf(ty().BaseException) ? variantOf(type, Values { { supportAttr(ID(ThrownLikeError)) } }) : nullptr;
    return clearError(), derived ?: asType(supportAttr(ID(Thrown)));
}

static Symbol* counterpartKey() { return HIDDEN_KEY; } // What the other language throws.
static void link(JSObject* error, PyException* other) { error->putDirect(vm(), &counterpartKey()->uid(), lent(other), dontEnum), other->putDirect(vm(), &counterpartKey()->uid(), error, dontEnum); }
PyException* exceptionFromThrownValue(JSValue value)
{
    auto* error = static_cast<PyException*>(dynamicDowncast<ErrorInstance>(value));
    if (error && !isForeign(error)) [[likely]]
        return error;
    if (error && (error->isStackOverflowError() || error->isOutOfMemoryError())) {
        if (JSValue known = rt().seesJavaScript ? hidden(error, counterpartKey()) : JSValue())
            return as<PyException>(known);
        auto* result = as<PyException>(error->isOutOfMemoryError() ? exceptionNew(ty().MemoryError, { }) : exceptionNew(ty().RecursionError, { rt().seesJavaScript ? STR("Stack overflow") : format("Stack overflow (used %zu kB)", kilobytesOfStackInUse()) }));
        return rt().depthBelowJS ? link(error, result) : void(), result;
    }
    if (JSValue target = identityOf(value); target != value && isException(target))
        return asObject(target)->putDirect(vm(), &counterpartKey()->uid(), value, dontEnum), as<PyException>(target);
    return isException(value) ? error : as<PyException>(exceptionNew(rt().seesJavaScript ? typeOfWrapper(value) : ty().SystemError, { value }));
}
JSValue thrownValueFromException(PyException* error) { return typeOf(error)->isSubtypeOf(asType(supportAttr(ID(Thrown)))) && error->args->size() == 1 ? error->args->at(0) : isForeign(error) ? error : hidden(error, counterpartKey()) ?: error; }

// Around whatever JavaScript makes Python do.
struct EarlierError { // Not all native code stops at once.
    ~EarlierError() { suspended ? clearError() : toThrow && !hasError() ? (vm().isTerminationException(toThrow) ? vm().setHasTerminationRequest() : void(), rt().setException(toThrow)) : void(); }
    Exception* toThrow { nullptr }; // When Python has tidied up.
    std::optional<SuspendExceptionScope> suspended { hasError() && !hasStickyError() ? std::optional<SuspendExceptionScope>(std::in_place, vm()) : std::nullopt };
};
struct FromJS : InOrder, EarlierError, EntryFromOutside {
    ALWAYS_INLINE FromJS(bool isCall = false) { ++rt().entriesFromJS, ++rt().depthBelowJS, noticeChangesOfClasses(isCall, isCall ? topCallFrame : nullptr); }
    ALWAYS_INLINE ~FromJS()
    {
        --rt().depthBelowJS;
        if (hasResumedContext)
            suspendContext();
        vm().topCallFrame = topCallFrame;
        hasError() ? didFail() : void();
    }
    NEVER_INLINE void didFail()
    {
        if (!mustEnd() && !isCutShort() && asynchronousOriginOf(currentError()))
            insistOn(currentError());
        if (mustEnd() || isCutShort())
            return vm().notifyNeedTermination(), clearError(), void(toThrow = vm().ensureTerminationException());
        PyException* error = takeError();
        if (typeOf(error) == ty().RecursionError && !error->traceback && !overlayOf(error))
            link(createStackOverflowError(global()), error);
        JSValue thrown = captureStack(thrownValueFromException(error));
        addCompiledFrames(error);
        rt().errorGivenToJS = error, rt().lastUnwound = { };
        toThrow = Exception::create(vm(), lent(thrown), Exception::StackCaptureAction::DoNotCaptureStack);
    }
    CallFrame* topCallFrame { vm().topCallFrame };
    bool hasResumedContext { rt().hasPublishedContexts && resumeContext() };
};
void catchUpWithJS() { FromJS(); }

// Calling Python

String displayName(JSObject* callee) // In any thread.
{
    if (isTypeCell(callee))
        return String::fromUTF8(as<PyType>(callee)->shortName());
    if (JSValue function = isMethod(callee) ? as<PyMethod>(callee)->function.get() : None; function.isObject() && !isMethod(function))
        return isForeignMember(function) ? displayNameOfMember(function) : getCalculatedDisplayName(callee->vm(), asObject(function));
    if (auto* function = callee->inherits<PyCallee>() ? static_cast<PyCallee*>(callee)->linked.get() : nullptr; function && function->code->qualname->isString())
        return as<JSString>(function->code->qualname)->tryGetValueWithoutGC();
    return callee->inherits<PyBuiltin>() && static_cast<PyBuiltin*>(callee)->def ? String::fromLatin1(static_cast<PyBuiltin*>(callee)->def->name) : emptyString();
}

JSString* sourceText(JSObject* callee)
{
    FromJS scope;
    JSValue name = TRY(getOptionalAttr(callee, ID(__name__)));
    return format(isType(callee) ? "class %S { [native code] }" : "function %S() { [native code] }", name ?: emptyStr());
}

extern TypeSpec partial_spec, Placeholder_spec, lru_cache_spec;
struct Arity {
    Arity(JSValue callee)
    {
        for (int depth = 0; callee && depth < 16; ++depth)
            callee = lookAt(callee) ?: max == ssizeMax ? (bound = boundOfNext, std::exchange(next, { })) : JSValue();
        clearError();
    }
    JSValue lookAt(JSValue callee) // And returns what may tell more.
    {
        PyType* type = typeOf(callee);
        if (isFunction(callee))
            return lookAt(callee, as<PyFunction>(callee)->code(), orNone(as<PyFunction>(callee)->defaults));
        if (const MethodDef* def = isBuiltin(callee) ? as<PyBuiltin>(callee)->def : type == ty().method_descriptor ? --bound, as<PyMethodDescriptor>(callee)->def : nullptr) {
            ssize count = def->convention == MethodDef::Extension ? argumentCountOfExtensionMethod(*def) : def->convention - MethodDef::NoArguments;
            return count >= 0 ? required = max = std::max<ssize>(count - bound, 0), JSValue() : parse(callee, def->convention == MethodDef::Extension);
        }
        if (isMethod(callee))
            return ++bound, as<PyMethod>(callee)->function.get();
        bool isClass = isType(callee), hasNew = isClass && asType(callee)->tp_new == slotNew, hasInit = isClass && asType(callee)->tp_init == slotInit;
        takesAll |= isClass && type->tp_call != slotCall && type->tp_call != typeCall;
        if (ssize before = bound; hasNew || hasInit) {
            behind = callee, next = hasInit ? method(asType(callee), ID(__init__)) : TRY((++bound, getAttr(callee, ID(__new__)))), boundOfNext = std::exchange(bound, before);
            JSValue first = type->tp_call == slotCall ? method(type, ID(__call__)) : hasNew && hasInit ? TRY((++bound, getAttr(callee, ID(__new__)))) : JSValue();
            return takesAll |= first ? !isFunction(first) : type->tp_call == slotCall, first;
        }
        if (type->spec != &lru_cache_spec && type->lookup(ID(__code__)) && type->native) {
            if (JSValue found = TRY(getAttr(callee, ID(__code__))); isCode(found))
                return lookAt(callee, as<PyCode>(found), TRY(getAttr(callee, ID(__defaults__))));
        }
        JSValue wrapped = isClass || isForeign(callee) ? JSValue() : type->lookup(ID(__wrapped__)) ? TRY(getAttr(callee, ID(__wrapped__))) : type->hasDict() ? TRY(instanceAttr(asObject(callee), ID(__wrapped__))) : JSValue();
        if (bool isProxy = !!type->lookup(ID(__wrapped__)); type->tp_call == slotCall || (wrapped && isProxy)) {
            if (wrapped && vm().isSafeToRecurseSoft())
                behind = Arity(wrapped).behind ?: isMethod(wrapped) ? as<PyMethod>(wrapped)->function.get() : wrapped;
            return type->tp_call == slotCall ? method(type, ID(__call__)) : JSValue();
        }
        if (callee == ty().dict)
            return max = takesKeywords = true, JSValue();
        if (isClass && asType(callee)->tp_init == objectInit && asType(callee)->tp_new == objectNew)
            return max = 0, JSValue();
        if (isClass)
            return asType(callee)->slotsFollowDict ? asType(callee)->base : parse(callee, !!asType(callee)->native);
        if (type->isSubtypeOf(TYPE(partial)) && !fixed) {
            JSValue args = TRY(getAttr(callee, ID(args))), keywords = TRY(getAttr(callee, ID(keywords)));
            TRY(isTuple(args) && isDict(keywords));
            return bound += std::ranges::count_if(*asTuple(args), [](JSValue value) { return !isExactly(value, TYPE(Placeholder)); }), fixed = asDict(keywords), getAttr(callee, ID(func));
        }
        return isDoubtful |= type->spec != &lru_cache_spec, wrapped;
    }
    JSValue lookAt(JSValue callee, PyCode* found, JSValue defaults)
    {
        ssize count = (code = found)->argCount;
        for (ssize i = count; fixed && i-- > std::max<ssize>(bound, code->positionalOnlyCount);)
            count = fixed->get(asStr(code->localNames->at(i))) ? i : count;
        required = std::max<ssize>(std::min<ssize>(count, code->argCount - (isTuple(defaults) ? asTuple(defaults)->size() : 0)) - bound, 0);
        takesKeywords = code->keywordOnlyCount || (code->flags & CO_VARKEYWORDS) || count < code->argCount;
        max = (code->flags & CO_VARARGS) && count == code->argCount ? ssizeMax : std::max<ssize>(count - bound, 0);
        if (!takesAll)
            takesAll = max == ssizeMax, requiredAtFirst = required;
        else if (!behind || !isType(behind))
            behind = callee;
        return max == ssizeMax ? TRY(getOptionalAttr(callee, ID(__wrapped__))) : JSValue();
    }
    JSValue method(PyType* type, JSString* name) // As instances call it.
    {
        JSValue found = TRY(type->lookup(name));
        if (isLaidOutAs<PyMethodDecorator>(found))
            return bound += isInstanceOf(found, ty().classmethod), as<PyMethodDecorator>(found)->callable.get();
        return typeOf(found)->has(MethodDescriptor) ? ++bound, found : typeOf(found)->tp_descr_get && !isMethod(found) ? JSValue() : found;
    }
    JSValue parse(JSValue callee, bool isOfExtension)
    {
        JSValue signature = TRY(getAttr(callee, ID(__text_signature__)));
        TRY(isStr(signature));
        ssize count = 0;
        for (StringView part : view(asStr(signature)).substring(1).split(',')) {
            if (part = part.trim([](char16_t c) { return isASCIIWhitespace(c) || c == '['; }); part.startsWith('.') || (part.startsWith('*') && !(takesKeywords = part.length() == 1 || part[1] == '*')))
                return { };
            if ((takesKeywords |= fixed && fixed->get(newStr(part.left(part.find('=')).toString()))))
                break;
            count += !part.isEmpty() && (isASCIIAlpha(part[0]) || part[0] == '_');
        }
        return isDoubtful |= isOfExtension, required = 0, code = nullptr, max = std::max<ssize>(count - bound, 0), JSValue();
    }
    bool accepts(PyDict* keywords, ssize given)
    {
        TRY_OR(return true, code);
        Values parameters = code->localNames->span().first(code->argCount + code->keywordOnlyCount).subspan(std::min<ssize>(std::max<ssize>(bound + given, code->positionalOnlyCount), code->argCount));
        ssize known = std::ranges::count_if(parameters, [&](JSValue name) { return !!keywords->get(asStr(name)); });
        if (takesAll && (known == keywords->size() || given >= max))
            return true;
        return (known == keywords->size() || (code->flags & CO_VARKEYWORDS)) && std::ranges::all_of(parameters.first(std::clamp<ssize>(required - given, 0, parameters.size())), [&](JSValue name) { return !!keywords->get(asStr(name)); });
    }
    PyCode* code { nullptr };
    JSValue next, behind; // What is called after a function that takes all arguments, and in the end.
    PyDict* fixed { nullptr };
    ssize bound { 0 }, boundOfNext { 0 }, required { 0 }, requiredAtFirst { 0 }, max { ssizeMax };
    bool takesKeywords { false }, takesAll { false }, isDoubtful { false };
};

#define STARTED(...) ({ uint64_t firstBirth = rt().birthCount; startIfNewCoroutine(__VA_ARGS__, firstBirth); })
static JSValue startIfNewCoroutine(JSValue result, uint64_t firstBirth) { return result && isCoroutine(result) && (isUnique(result.asCell()) || as<PyGenerator>(result)->birth >= firstBirth) ? promiseFor(result) : result && hasJSType(result, ErrorInstanceType) && !as<PyException>(result)->traceback ? captureStack(lent(result)) : lent(result); }
static JSValue withFittingArguments(JSValue callee, Values given, const auto& function, bool isBound = false)
{
    TRY(checkSignals());
    Arity arity(isBound ? newMethod(callee, None, true) : callee);
    ArgsBuffer buffer;
    ssize count = given.size();
    PyDict* keywords = count && hasKeywords(given.back()) ? TRY(keywordsIn(asObject(given.back()))) : nullptr;
    bool endsWithKeywords = count && (keywords ? isMadeByKw(given.back()) || arity.accepts(keywords, count - 1) : arity.takesKeywords && count - 1 == arity.max && isExactDict(given.back()));
    SetRootForScope behind(rt().behindWrappers, arity.behind ?: rt().behindWrappers.get());
    if (arity.takesAll)
        arity.required = arity.requiredAtFirst, arity.max = ssizeMax;
    if (ArgsBuffer all; arity.isDoubtful && (count - endsWithKeywords > arity.max || (count < arity.required && !endsWithKeywords))) {
        if (JSValue result = all.initialize(given.first(count - endsWithKeywords), endsWithKeywords ? keywords : nullptr) ? function(all.args) : JSValue(); result || !swallow(ty().TypeError))
            return result;
    }
    if (count < arity.required && !endsWithKeywords) {
        for (ssize i = 0; i < arity.required; ++i)
            buffer.values.appendWithCrashOnOverflow(i < count ? given[i] : None);
        return function(spanOf(buffer.values));
    }
    TRY_KEEPING(buffer.initialize(given.first(std::min(count - endsWithKeywords, arity.max)), endsWithKeywords ? keywords ?: asDict(given.back()) : nullptr));
    return function(buffer.args);
}
static Values argumentsOf(CallFrame* callFrame) { return { callFrame->addressOfArgumentsStart(), callFrame->argumentCount() }; }
static bool takesExactly(JSValue callee, Values given, bool isBound) { return isFunction(callee) && as<PyFunction>(callee)->code()->argCount == std::ssize(given) + isBound && (given.empty() || !hasKeywords(given.back())); }
static ALWAYS_INLINE bool fits(PyCode* code, Values given, bool isBound) { return code->argCount == std::ssize(given) + isBound && given.size() < 8 && code->hasSimpleParameters() && !code->isResumable() && (given.empty() || !hasJSType(given.back(), FinalObjectType) || !hasKeywords(given.back())) && !pool.work && mayHaveEffects(); }
static ALWAYS_INLINE JSValue startIfNewCoroutine(Owned result, uint64_t firstBirth) { return isCounting(result.value) ? startIfNewCoroutine(noteOwned(result.value), firstBirth) : result.value; }
static NEVER_INLINE JSValue fitAndCall(JSValue callee, JSValue self, Values given)
{
    if (takesExactly(callee, given, !!self))
        return STARTED(callFunction(as<PyFunction>(callee), self, given));
    return withFittingArguments(callee, given, [&](const Args& args) { return STARTED(self ? applyWithSelf(callee, self, args) : apply(callee, args)); }, !!self);
}
static ALWAYS_INLINE JSValue callWithSelf(JSValue callee, JSValue self, Values given) // First thing after the entry.
{
    if (auto* function = isLaidOutAs<PyFunction>(callee) ? as<PyFunction>(callee) : nullptr; function && fits(function->code(), given, !!self)) [[likely]]
        return STARTED(enterWithLoans(self ? function->methodForm() : static_cast<PyCallee*>(function), orNone(self), given));
    return hasError() ? JSValue() : fitAndCall(callee, self, given);
}

static NEVER_INLINE JSValue classFor(PyMethod* method, JSValue self) // What JavaScript has put in the place of a class method passes the class on.
{
    PyType* type = TRY_OR(return method->self, self.isObject() && isFunction(method->function) && !hasError() && (introduce(properType(self)), isType(self)) ? asType(self) : nullptr);
    JSString* name = asStr(as<PyFunction>(method->function)->code()->name);
    return type->isSubtypeOf(asType(method->self)) && (type == method->self || isStaticMember(orNone(type->lookup(name))) || std::ranges::any_of(type->order(), [&](JSValue base) { return isForeign(base) && peek(asObject(base), atomOf(name)) == method; })) ? self : method->self;
}
JSValue callFromJS()
{
    FromJS scope(true);
    JSValue callee = scope.topCallFrame->jsCallee();
    if (JSValue self = scope.topCallFrame->thisValue(); isTypeCell(callee) && hasPlainLayout(self) && typeOf(self)->isDefinedInJS && isInstanceOf(self, asType(callee))) // Base.call(this)
        return withFittingArguments(callee, argumentsOf(scope.topCallFrame), [&](const Args& args) { return initializeAs(asType(callee), asObject(self), args) ? self : JSValue(); });
    if (JSValue self = scope.topCallFrame->thisValue(); hasJSType(self, ProxyObjectType) && !hasError()) [[unlikely]]
        return fitAndCall(TRY(reboundTo(asObject(self), callee)), { }, argumentsOf(scope.topCallFrame));
    if (JSValue self = scope.topCallFrame->thisValue(); isMethod(callee) && self != as<PyMethod>(callee)->self && isProperType(as<PyMethod>(callee)->self) && self.isCallable()) [[unlikely]]
        return fitAndCall(as<PyMethod>(callee)->function, classFor(as<PyMethod>(callee), self), argumentsOf(scope.topCallFrame));
    return isMethod(callee) ? callWithSelf(as<PyMethod>(callee)->function, as<PyMethod>(callee)->self, argumentsOf(scope.topCallFrame)) : callWithSelf(callee, { }, argumentsOf(scope.topCallFrame));
}

static PyType* initializerFrom(PyType* first, JSObject* object) // As super() finds it.
{
    for (JSValue base : typeOf(object)->order() | std::views::drop_while([&](JSValue base) { return base != firstOf(first); }))
        TRY_OR(return asType(base), !asType(base)->dict()->get(ID(__init__)));
    return first;
}
static JSValue initializerBetween(PyType* firstCaller, PyType* callee, PyType* type) // Constructors come before methods.
{
    for (JSValue base : type->order() | std::views::drop_while([&](JSValue base) { return base != firstCaller; }) | std::views::take_while([&](JSValue base) { return base != firstOf(callee) && (isForeign(base) || !asType(base)->dict()->get(ID(__init__))); })) {
        if (JSValue method = isForeign(base) ? peek(asType(base)->jsPrototype, atomOf(ID(__init__))) : JSValue())
            return memberFor(method);
    }
    return { };
}
bool initializeAs(PyType* type, JSObject* object, const Args& args, PyType* firstCaller)
{
    if (JSValue method = firstCaller ? initializerBetween(firstCaller, type, typeOf(object)) : JSValue())
        return checkInitResult(applyTo(method, object, args));
    if ((type = initializerFrom(type, object))->tp_init != slotInit)
        return type->tp_init == objectInit || type->tp_init(object, args);
    return checkInitResult(applyTo(type->lookup(ID(__init__)), object, args));
}
static JSValue constructAs(PyType* callee, CallFrame* callFrame)
{
    JSObject* existing = takeObjectToConstruct(vm(), asObject(callFrame->newTarget()));
    JSValue prototype = isProperType(callFrame->newTarget()) ? prototypeFor(asType(callFrame->newTarget())) : TRY(checkSignals() ? getProperty(callFrame->newTarget(), names().prototype) : JSValue());
    PyType* type = isProperType(callFrame->newTarget()) ? asType(callFrame->newTarget()) : TRY(typeForPrototype(prototype));
    PyType* firstCaller = existing ? rt().classToConstructIt : type;
    JSValue method = type->isSubtypeOf(callee) ? initializerBetween(firstCaller, callee, type) : JSValue();
    JSValue result = TRY(withFittingArguments(method ?: !existing && type->isSubtypeOf(callee) && isConstructedByPython(type) ? type : existing ? initializerFrom(callee, existing) : callee, argumentsOf(callFrame), [&](const Args& args) -> JSValue {
        if (existing && isInstanceOf(existing, callee))
            return initializeAs(callee, existing, args, firstCaller) ? successorOf(existing) : JSValue();
        if (type == callee || !type->isSubtypeOf(callee))
            return apply(callee, args);
        bool hasAskedMetatype = rt().superCall == std::pair<PyType*, PyType*> { type, nullptr };
        SetForScope superCall(rt().superCall, std::pair { type, callee });
        return hasAskedMetatype ? typeCallThroughSlots(type, args) : type->metatype->tp_call(type, args);
    }, !!method));
    JSObject* object = TRY(isNone(result) ? typeError("%N() returned None", type->isSubtypeOf(callee) ? type : firstOf(callee)) : captureStack(lent(result), asObject(callFrame->newTarget())).toObject(global()));
    return !type->isSubtypeOf(callee) && prototype.isObject() && isExactly(result, callee) && object->setPrototype(vm(), global(), prototype), checked(object);
}
static JSValue constructFromJS(CallFrame* callFrame) { return constructAs(asType(callFrame->jsCallee()), callFrame); }

template<JSValue function(CallFrame*)> static EncodedJSValue JSC_HOST_CALL_ATTRIBUTES host(JSGlobalObject*, CallFrame* callFrame)
{
    FromJS scope(true);
    return JSValue::encode(lent(unlessDeferred(function(callFrame))));
}
bool standsForBase(JSValue value) { return value.isObject() && !isForeign(value) && !isTypeCell(value) && typeOf(value)->tp_call && (typeOf(value)->lookup(ID(__mro_entries__)) || hasInstanceAttr(asObject(value), ID(__mro_entries__))); }
static JSWeakMap* severalBases() { return WEAK_MAP; }
PyTuple* knownBasesBehind(JSValue value) { return value.isObject() ? asOrNull<PyTuple>(severalBases()->get(value.asCell())) : nullptr; }
PyType* baseBehind(JSValue value)
{
    PyTuple* bases = TRY(resolveBases(tupleOf(value)));
    TRY(std::ranges::all_of(*bases, isType) || typeError("bases must be types"));
    if (severalBases()->remove(value.asCell()); bases->size() > 1)
        severalBases()->set(vm(), value.asCell(), lent(properTypes(bases)));
    return bases->size() ? asType(bases->at(0)) : ty().object;
}
static int flagsOfCode(JSValue callee);
static bool refusesNew(JSCell* callee) { return callee->inherits<PyDescriptor>() || (flagsOfCode(callee) & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)); }
static Failure returnedNone(JSValue callee) { return restoreError(exceptionFromThrownValue(createTypeError(global(), TRY(format("%R returned None", callee))->tryGetValue().data))); }
static JSValue constructByCalling(CallFrame* callFrame)
{
    JSValue callee = TRY(hasError() ? nullptr : callFrame->jsCallee());
    if (refusesNew(callee.asCell()))
        return restoreError(exceptionFromThrownValue(checked(createNotAConstructorError(global(), callee))));
    if (callFrame->newTarget() != callee && standsForBase(callee))
        return callJS(TRY(baseBehind(callee)), None, argumentsOf(callFrame), callFrame->newTarget());
    JSValue result = TRY(fitAndCall(callee, { }, argumentsOf(callFrame)));
    return isNone(result) ? returnedNone(callee) : checked(result.toObject(global()));
}
JSValue constructFromJS()
{
    if (!isTypeCell(vm().topCallFrame->jsCallee())) [[unlikely]]
        return JSValue::decode(host<constructByCalling>(global(), vm().topCallFrame));
    FromJS scope(true);
    auto* type = static_cast<PyType*>(scope.topCallFrame->jsCallee());
    if (!type->triedToConstructDirectly)
        type->tryToConstructDirectly();
    if (scope.topCallFrame->newTarget() == type && !type->isHostFunction() && !rt().objectToConstruct.first && fits(type->function->code(), argumentsOf(scope.topCallFrame), true))
        return STARTED(enterWithLoans(type, None, argumentsOf(scope.topCallFrame)));
    return hasError() ? JSValue() : lent(constructFromJS(scope.topCallFrame));
}
std::optional<EncodedJSValue> initializeInstead(VM& vm, CallFrame* callFrame)
{
    auto [object, target] = vm.pythonRuntime->objectToConstruct;
    TRY(object && target == callFrame->newTarget() && isInstanceOf(object, asType(callFrame->jsCallee())));
    return host<constructFromJS>(global(), callFrame);
}
JSValue itemsOfDict(JSValue value) { return isNativeDict(identityOf(value)) && !asObject(value)->hasProperty(global(), names().iteratorSymbol) && !hasError() ? FromJS(), lent(callMethod(value, ID(items))) : value; }
static JSC_DECLARE_HOST_FUNCTION(callFromJSHost);
JSC_DEFINE_HOST_FUNCTION(callFromJSHost, (JSGlobalObject*, CallFrame*))
{
    return JSValue::encode(callFromJS());
}

static CallData nativeCallData(NativeFunction function)
{
    CallData callData;
    callData.type = CallData::Type::Native;
    callData.native.function = toTagged(function);
    callData.native.isBoundFunction = callData.native.isWasm = false;
    return callData;
}
CallData JSView::getCallData(JSCell* cell) { return (cell->type() == PyCallableType && !cell->inherits<PyDescriptor>()) || typeOf(cell)->tp_call ? nativeCallData(callFromJSHost) : CallData(); }
CallData JSView::getConstructData(JSCell* cell) { return getCallData(cell).type == CallData::Type::None || refusesNew(cell) ? CallData() : nativeCallData(host<constructByCalling>); }
CallData PyType::getConstructData(JSCell*) { return nativeCallData(host<constructFromJS>); }

// Descriptors

static Symbol* descriptorKey() { return HIDDEN_KEY; }
static JSValue thisOf(CallFrame* callFrame) { return callFrame->thisValue().toThis(global(), ECMAMode::strict()); }
static JSValue descriptorOf(CallFrame* callFrame) { return callFrame->jsCallee()->getDirect(firstOutOfLineOffset); }
static JSValue callDescriptor(CallFrame* callFrame) { return callWithSelf(descriptorOf(callFrame), thisOf(callFrame), argumentsOf(callFrame)); }
static Request* requestFor(JSCell* object, PropertyName name) { return rt().request && rt().request->target == object && rt().request->name == name ? rt().request : nullptr; }
static Request* requestForNames(JSCell* object) { return requestFor(object, { }); }
static Maybe itemFor(const Request& request, JSString* name)
{
    JSValue key = request.kind == Request::Item ? TRY(existingKey(request.target, name)) : JSValue();
    return key ? asDict(request.target)->find(key) : request.kind == Request::Item ? key : instanceAttr(request.target, name);
}
static JSValue answer(Request& request, JSValue value)
{
    TRY(value || !hasError() || errorMatches(ty().AttributeError));
    return request.error = hasError() ? takeError() : nullptr, request.answer = value ?: rt().dictSymbol, orNone(value);
}
static bool isPrototypeOfClass(JSValue value) { return isForeign(value) && asObject(value)->mayBePrototype() && (ownerOfPrototype(asObject(value)) || peek(asObject(value), names().constructor)) && !hasJSType(value, ProxyObjectType); }
static JSValue appliedTo(JSValue self, JSValue descriptor)
{
    TRY(!hasError());
    introduce(self);
    PyType* owner = isType(self) ? asType(self) : isPrototypeOfClass(self) ? TRY(typeForPrototype(self)) : nullptr;
    auto get = TRY_OR(return descriptor, typeOf(descriptor)->tp_descr_get);
    JSValue result = TRY(get(descriptor, owner ? JSValue() : self, owner ?: typeOf(self)));
    return standsForType(self) ? reboundTo(asObject(self), result) : result;
}
static JSValue callByDescriptor(CallFrame* callFrame) { return fitAndCall(TRY(appliedTo(thisOf(callFrame), descriptorOf(callFrame))), { }, argumentsOf(callFrame)); }
static JSValue getByDescriptor(CallFrame* callFrame)
{
    JSValue descriptor = descriptorOf(callFrame), self = thisOf(callFrame);
    if (Request* request = rt().request; request && self == request->target && !hasError() && typeOf(self)->lookup(strOf(request->name)) == descriptor) [[unlikely]]
        return answer(*request, getFor(*request, self));
    if (JSValue getter = hasJSType(self, PyInstanceType) && isExactly(descriptor, ty().property) ? as<PyProperty>(descriptor)->getter : JSValue(); getter && isLaidOutAs<PyFunction>(getter) && fits(as<PyFunction>(getter)->code(), { }, true))
        return noteOwned(enterWithLoans(as<PyFunction>(getter)->methodForm(), self, { }).value) ?: noneIf(swallow(ty().AttributeError));
    return appliedTo(self, descriptor) ?: noneIf(swallow(ty().AttributeError));
}
static JSValue setByDescriptor(CallFrame* callFrame)
{
    JSValue descriptor = descriptorOf(callFrame);
    return noneIf(!isDataDescriptor(descriptor) || typeOf(descriptor)->tp_descr_set(descriptor, thisOf(callFrame), callFrame->argument(0)));
}
static JSValue shadowDescriptor(CallFrame* callFrame)
{
    JSObject* self = TRY_OR(return None, thisOf(callFrame).getObject());
    JSString* name = asString(descriptorOf(callFrame));
    return noneIf(isForeign(self) || isType(self) || !typeOf(self)->hasDict() ? self->createDataProperty(global(), atomOf(name), callFrame->argument(0), true) : setInstanceAttr(self, name, callFrame->argument(0)));
}
static std::pair<const void*, const void*> nativeCodeOf(JSObject* object)
{
    if (auto* function = dynamicDowncast<InternalFunction>(object))
        return { function->nativeFunctionFor(CodeSpecializationKind::CodeForCall).taggedPtr(), function->nativeFunctionFor(CodeSpecializationKind::CodeForConstruct).taggedPtr() };
    auto* function = TRY_KEEPING(object->type() == JSFunctionType && as<JSFunction>(object)->isHostFunction() ? as<JSFunction>(object) : nullptr);
    return { function->nativeFunction().taggedPtr(), function->nativeConstructor().taggedPtr() };
}
static JSObject* noteNative(JSObject* object) { return nativeCodeOf(object).first ? void(rt().nativesOfLanguages.add(nativeCodeOf(object))) : void(), object; }
template<typename... Types> static bool isOneOf(JSValue value) { return (value.inherits<Types>() || ...); }
static JSObject* functionFor(JSValue descriptor, NativeFunction function, const String& name = { }, unsigned length = 0, Symbol* key = nullptr)
{
    JSObject* result = noteNative(JSFunction::create(vm(), global(), length, name, function, ImplementationVisibility::Private));
    return result->putDirect(vm(), &(key ?: HIDDEN_KEY)->uid(), lent(descriptor), dontEnum), result;
}
static JSWeakMap* forms() { return WEAK_MAP; }
static JSValue nameShadowedBy(JSValue form)
{
    JSObject* setter = as<GetterSetter>(form)->setter();
    return nativeCodeOf(setter).first == toTagged(host<shadowDescriptor>).taggedPtr() ? setter->getDirect(firstOutOfLineOffset) : JSValue();
}
JSValue formOf(JSValue descriptor, JSString* key)
{
    JSWeakMap* known = forms();
    if (JSValue form = known->get(descriptor.asCell()); form.isCell())
        return !key || !form.isGetterSetter() || isDataDescriptor(descriptor) || nameShadowedBy(form) == key ? form : GetterSetter::create(vm(), global(), as<GetterSetter>(form)->getter(), functionFor(key, host<shadowDescriptor>, { }, 1));
    auto create = [&](NativeFunction function, unsigned length, const String& name = { }) { return functionFor(descriptor, function, name, length, descriptorKey()); };
    bool isWritable = isInstanceOf(descriptor, ty().property) ? !!unlessNone(as<PyProperty>(descriptor)->setter) : isDataDescriptor(descriptor);
    JSValue name = typeOf(descriptor)->has(MethodDescriptor) || takesSelf(descriptor) ? getOptionalAttr(descriptor, ID(__name__)).value_or(JSValue()) ?: (clearError(), None) : JSValue();
    JSValue form = name ? create(host<callDescriptor>, std::max<ssize>(Arity(descriptor).required - 1, 0), isStr(name) ? view(asStr(name)).toString() : String())
        : JSValue(GetterSetter::create(vm(), global(), create(host<getByDescriptor>, 0), isWritable ? create(host<setByDescriptor>, 1) : key && !isDataDescriptor(descriptor) ? functionFor(key, host<shadowDescriptor>, { }, 1) : nullptr));
    return known->set(vm(), descriptor.asCell(), form), form;
}
static JSValue callingFormOf(JSValue descriptor, JSString* name, JSValue given) // Calls what it gives for `this`.
{
    JSWeakMap* known = WEAK_MAP;
    if (!known->has(descriptor.asCell()))
        known->set(vm(), descriptor.asCell(), functionFor(descriptor, host<callByDescriptor>, view(name).toString(), std::max<ssize>(Arity(given).required - !isMethod(given), 0), descriptorKey()));
    return known->get(descriptor.asCell());
}
JSValue descriptorOfForm(JSValue form)
{
    JSValue function = form && form.isGetterSetter() ? as<GetterSetter>(form)->getter() : form;
    JSValue descriptor = TRY(function && hasJSType(function, JSFunctionType) && as<JSFunction>(function)->isHostFunction() ? hidden(asObject(function), descriptorKey()) : JSValue());
    JSValue whole = forms()->get(descriptor.asCell());
    if (function == form)
        return whole.isGetterSetter() && (as<GetterSetter>(whole)->getter() == form || as<GetterSetter>(whole)->setter() == form) ? JSValue() : descriptor;
    return whole.isGetterSetter() && as<GetterSetter>(whole)->getter() == function && (as<GetterSetter>(whole)->setter() == as<GetterSetter>(form)->setter() || nameShadowedBy(form)) ? descriptor : JSValue();
}
static bool decoratesLikePython(JSValue value) { return value.isObject() && !isForeign(unproxied(asObject(value))); }
static EncodedJSValue JSC_HOST_CALL_ATTRIBUTES decorate(JSGlobalObject*, CallFrame* callFrame) { return FromJS(), JSValue::encode(lent(call(supportAttr(ID(decorate)), descriptorOf(callFrame), callFrame->argument(0), callFrame->argument(1), callFrame->argument(2)))); } // The class may be incomplete.
static JSValue asDecorator(JSValue value) { return decoratesLikePython(value) && Arity(value).required < 2 ? functionFor(value, decorate) : value; }

// Prototypes

static bool refuse(ASCIILiteral message, bool shouldThrow)
{
    auto scope = DECLARE_THROW_SCOPE(vm());
    return JSC::typeError(global(), scope, shouldThrow, message);
}
static JSValue baseOf(PyType* type) { return type->base && type->base != ty().object ? type->base : type->getPrototypeDirect(); }
bool leadsTo(JSValue first, JSObject* object)
{
    for (unsigned depth = 0; first.isObject() && first != object && depth < JSObject::maximumPrototypeChainDepth; ++depth)
        first = isTypeCell(first) ? baseOf(asType(first)) : asObject(first)->getPrototypeDirect();
    return first == object;
}

struct PyPrototype : JSNonFinalObject {
    PY_CELL(PyPrototype, JSNonFinalObject)
    PY_FIELDS(Unowned<PyType*>, owner, JSObject*, above) // The first that JavaScript has defined.
    PyPrototype(VM& vm, Structure* structure) : Base(vm, structure) { }
    static bool getOwnPropertySlot(JSObject*, JSGlobalObject*, PropertyName, PropertySlot&);
    static bool getOwnPropertySlotByIndex(JSObject*, JSGlobalObject*, unsigned, PropertySlot&);
    static bool put(JSCell*, JSGlobalObject*, PropertyName, JSValue, PutPropertySlot&);
    static bool deleteProperty(JSCell*, JSGlobalObject*, PropertyName, DeletePropertySlot&);
    static bool defineOwnProperty(JSObject*, JSGlobalObject*, PropertyName, const PropertyDescriptor&, bool shouldThrow);
    static void getOwnSpecialPropertyNames(JSObject*, JSGlobalObject*, PropertyNameArrayBuilder&, DontEnumPropertiesMode);
    static bool preventExtensions(JSObject*, JSGlobalObject*);
    static bool setPrototype(JSObject*, JSGlobalObject*, JSValue, bool shouldThrow);
    void setAbove(JSObject*);
    bool hasConstructor() { return (standsFor == ObjectType || standsFor == JSGeneratorType) && !owner->follows; } // Programs call it like the built-in one.
    JSType standsFor { ObjectType };
};
PyType* ownerOfPrototype(JSObject* object) { return object->type() == ObjectType && object->classInfo() == PyPrototype::info() ? as<PyPrototype>(object)->owner.get() : nullptr; }
bool isInfoOfPrototypes(const ClassInfo* info) { return info == PyPrototype::info(); }
bool hasAmongBases(JSObject* object, JSValue other)
{
    PyType *known = knownClass(object), *type = TRY_KEEPING(object == other ? nullptr : known ? known->metatype.get() : ownerOfPrototype(object));
    return (known && other != ty().object && std::ranges::contains(known->order(), other)) || std::ranges::any_of(type->order(), [&](PyType* base) { return base->jsPrototype == other && base != ty().object; }, asType);
}
static PyType* ownerAbove(JSObject* object) { return ownerOfPrototype(TRY(object->getPrototypeDirect().getObject())); }
static PyType* firstOwnerAbove(JSObject* object)
{
    while (!ownerAbove(object))
        object = TRY(object->getPrototypeDirect().getObject());
    return ownerAbove(object);
}

// What `super` means in a class that is not always followed by its parent.
struct PyNextInOrder : JSNonFinalObject {
    PY_CELL(PyNextInOrder, JSNonFinalObject)
    PY_FIELDS(JSObject*, home, Unowned<PyType*>, owner)
    PyNextInOrder(VM& vm, Structure* structure) : Base(vm, structure) { }
    PyType* restFor(PyType* type, bool evenIfParentWillDo = false)
    {
        JSValue above = home->getPrototypeDirect();
        return type && (home != owner->face || (isProperType(above) && owner->isSubtypeOf(asType(above)))) ? restAfter(owner, type, evenIfParentWillDo) : nullptr;
    }
    JSObject* holderFor(JSValue receiver)
    {
        EntryFromOutside entry;
        bool isStatic = home == owner->face;
        PyType* rest = TRY_OR(return home->getPrototypeDirect().getObject(), restFor(!isStatic ? typeOf(identityOf(receiver)) : isType(receiver) ? asType(receiver) : nullptr, isStatic));
        return isStatic ? lent(rest) : prototypeFor(rest);
    }
    static bool find(JSObject* self, JSGlobalObject* global, auto name, PropertySlot& slot)
    {
        bool result = TRY_KEEPING(as<Self>(self)->holderFor(slot.thisValue()))->getPropertySlot(global, name, slot);
        return slot.disableCaching(), result;
    }
    static bool getOwnPropertySlot(JSObject* self, JSGlobalObject* global, PropertyName name, PropertySlot& slot) { return find(self, global, name, slot); }
    static bool getOwnPropertySlotByIndex(JSObject* self, JSGlobalObject* global, unsigned index, PropertySlot& slot) { return find(self, global, index, slot); }
    static bool put(JSCell* self, JSGlobalObject* global, PropertyName name, JSValue value, PutPropertySlot& slot)
    {
        JSObject* holder = TRY_KEEPING_OR(return refuse("There is no superclass"_s, true), as<Self>(self)->holderFor(slot.thisValue()));
        return holder->methodTable()->put(holder, global, name, value, slot);
    }
    static EncodedJSValue JSC_HOST_CALL_ATTRIBUTES construct(JSGlobalObject* global, CallFrame* callFrame)
    {
        auto* self = as<Self>(callFrame->jsCallee());
        JSValue next = self->home->getPrototypeDirect();
        if (FromJS scope(true); PyType* rest = self->restFor(isType(callFrame->newTarget()) ? asType(callFrame->newTarget()) : self->owner.get()) ?: isTypeCell(next) ? asType(next) : nullptr) {
            next = constructorIn(rest->lookup(ID(__init__)));
            if (!rest->follows || !next || !derivesFromPython(next) || peek(self->owner->jsPrototype, atomOf(ID(__init__))))
                return JSValue::encode(lent(unlessDeferred(constructAs(rest, callFrame))));
        }
        return JSValue::encode(JSC::construct(global, next, callFrame->newTarget(), ArgList(callFrame), "The superclass is not a constructor."_s));
    }
    static CallData getConstructData(JSCell*) { return nativeCallData(construct); }
};
static void findNativesOfJS()
{
    DeferGC deferGC(vm());
    SuspendExceptionScope suspended(vm());
    auto* bareRealm = JSGlobalObject::create(vm(), JSGlobalObject::createStructure(vm(), jsNull()));
    ListHashSet<JSObject*> objects { bareRealm, bareRealm->generatorFunctionPrototype(), bareRealm->asyncGeneratorFunctionPrototype(), bareRealm->asyncFunctionPrototype() };
    for (Structure* hidden : { bareRealm->arrayIteratorStructure(), bareRealm->regExpStringIteratorStructure(), bareRealm->iteratorHelperStructure(), bareRealm->wrapForValidIteratorStructure() })
        objects.add(hidden->storedPrototypeObject());
    auto add = [&](JSValue value) { return !value.isObject() || value.inherits<ConsoleObject>() || (objects.add(asObject(value)), true); };
    for (JSObject* object : objects) {
        object->staticPropertiesReified() ? void() : object->reifyAllStaticProperties(bareRealm);
        clearError(), noteNative(object), add(object->getPrototypeDirect());
        object->structure()->forEachProperty(vm(), [&](auto& entry) {
            JSValue value = object->getDirect(entry.offset());
            return value.isGetterSetter() ? add(as<GetterSetter>(value)->getter()) && add(as<GetterSetter>(value)->setter()) : add(value);
        });
    }
}
static bool runsCodeOfEmbedder(CallFrame* callFrame)
{
    JSObject* callee = callFrame->jsCallee();
    auto code = nativeCodeOf(callee);
    TRY_KEEPING(code.first && isForeign(callee) && !isOneOf<JSBoundFunction, JSRemoteFunction, JSFunctionWithFields, JSCustomGetterFunction, JSCustomSetterFunction>(callee) && !isOneOf<IntlCollator, IntlNumberFormat, IntlDateTimeFormat, IntlSegments>(callFrame->thisValue()));
    TRY_KEEPING(callee->type() != JSFunctionType || as<JSFunction>(callee)->intrinsic() == NoIntrinsic); // Compilers do without the frame.
    for (unsigned i = 0; i < numberOfLinkTimeConstants; ++i)
        TRY_KEEPING_OR(return i == std::to_underlying(LinkTimeConstant::importModule) || i == std::to_underlying(LinkTimeConstant::importInRealm), callee->realm()->m_linkTimeConstants[i].getConcurrently() != callee);
    if (!rt().nativesOfLanguages.contains(code) && !std::exchange(rt().knowsNativesOfJS, true))
        findNativesOfJS();
    return !rt().nativesOfLanguages.contains(code);
}
const void* innermostCaller(Callers atLeast)
{
    const void* result = nullptr;
    JSC::StackVisitor::visit(vm().topCallFrame, vm(), [&](auto& visitor) {
        if (visitor->isNativeFrame() ? atLeast == Callers::Native ? runsCodeOfEmbedder(visitor->callFrame()) : visitor->callFrame() == rt().forgottenCaller : !(visitor->codeBlock() && visitor->codeBlock()->isPython()) && (visitor->isAsyncFunction() || visitor->codeType() == visitor->Module))
            result = visitor->callFrame();
        return result ? IterationStatus::Done : IterationStatus::Continue;
    });
    return result;
}
static JSWeakMap* successors() { return WEAK_MAP; }
JSValue baseOfSuper(VM& vm, JSObject* home) { return vm.superFollowsPrototypes.hasBeenInvalidated() && home->structure()->typeInfo().isBelowPython() && successors()->has(home) ? successors()->get(home) : home->getPrototype(home->realm()); }
void followOrder(JSObject* home, PyType* owner)
{
    TRY_VOID(!successors()->has(home));
    constexpr unsigned flags = OverridesGetOwnPropertySlot | OverridesPut | GetOwnPropertySlotIsImpureForPropertyAbsence | ProhibitsPropertyCaching | InterceptsGetOwnPropertySlotByIndexEvenWhenLengthIsNotZero;
    auto* next = makeCell<PyNextInOrder>(as<Structure>(LAZY(Structure::create(vm(), global(), jsNull(), TypeInfo(ObjectType, flags), PyNextInOrder::info()))), sizeof(PyNextInOrder));
    next->owner = owner;
    successors()->set(vm(), next->home = home, next);
    vm().superFollowsPrototypes.fireAll(vm(), "A class has several bases");
#if ENABLE(AOT)
    AOT::RuntimeHooks::didSetPrototypeOfPrototype(vm(), home);
#endif
}

static bool isExactView(JSCell* object) { return isTypedArrayType(object->type()) && !isForeign(object) && typeOf(object)->spec; }
String classNameOf(JSObject* object)
{
    PyType* type = !isForeign(object) ? typeOf(object) : ownerOfPrototype(object) ?: ownerAbove(object);
    return !type ? String() : isNativeDict(object) && isExactAnyDict(object) ? "Object"_s : isExactTuple(object) ? "Array"_s : isExactView(object) ? object->classInfo()->parentClass->className : String::fromUTF8(type->shortName());
}

static bool hasItems(PyType* type) { return type->has(Mapping | DictSubclass) && (type->sq_contains || type->tp_iter); }
static bool isKindOfDict(PyType* type) { return type->has(DictSubclass) || type->isSubtypeOf(ty().frozendict); }
static bool hasElements(PyType* type) { return type->has(ListSubclass | TupleSubclass) || (type->has(Sequence) && (!type->involvesJS || lookUpPastJS(type, ID(__getitem__)))); }
static bool isArray(PyType* type) { return type->has(ListSubclass | TupleSubclass) && !hasSayInItems(type); }
static bool hidesAttributes(PyType* type) { return hasItems(type) || (hasElements(type) && !type->has(ListSubclass | TupleSubclass)); }
static bool isOpaque(PyType* type) { return !worksOnAnyObject(type) && !type->hasDict() && !hasItems(type) && !type->tp_call; }
static bool leadsToNothingBuiltIn(JSObject* prototype)
{
    for (; prototype && !prototype->inherits<ObjectPrototype>(); prototype = prototype->getPrototypeDirect().getObject()) {
        PyType* owner = ownerOfPrototype(prototype);
        TRY(owner ? owner->involvesJS || as<PyPrototype>(prototype)->above->inherits<ObjectPrototype>() : hasPlainLayout(prototype) && watchesMembers(vm(), prototype));
    }
    return true;
}
static JSObject* above(PyType* type)
{
    PyDict* prototypes = asDict(supportAttr(ID(prototypes)));
    if (auto first = std::ranges::find_if(type->order(), &PyType::isDefinedInJS, asType); first != type->order().end()) {
        for (PyType* base : type->order() | std::views::transform(asType))
            TRY_OR(return base->jsPrototype, !base->isDefinedInJS || leadsToNothingBuiltIn(base->jsPrototype));
        for (PyType* base : type->order() | std::views::transform(asType))
            TRY_OR(return above(base), base->involvesJS || standsIn(base) || above(base)->inherits<ObjectPrototype>());
        return asType(*first)->jsPrototype;
    }
    for (JSValue base : tidily(type->order())) {
        JSString* name = asType(base)->fullyQualifiedName() ?: (clearError(), emptyStr());
        if (JSValue found = asType(base)->spec || view(name).contains('.') ? prototypes->get(name) : JSValue())
            return asObject(found);
    }
    for (JSValue base : tidily(type->mro && !hasItems(type) && !hasElements(type) ? type->order() : Values { })) {
        if (JSValue found = asType(base)->registeredAs ? prototypes->get(newStr(asType(base)->registeredAs)) : JSValue())
            return asObject(found);
    }
    JSObject* object = global()->objectPrototype();
    return hasItems(type) ? asObject(prototypes->get(ID(mappingproxy)) ?: object) : hasElements(type) ? global()->arrayPrototype() : type->tp_call ? global()->functionPrototype() : type->am_await ? global()->promisePrototype()
        : type->tp_iternext && type->tp_iternext != nextNotImplemented ? global()->iteratorPrototype() : type->am_anext ? global()->asyncIteratorPrototype() : object;
}
void PyPrototype::setAbove(JSObject* first)
{
    above = first, standsFor = ObjectType;
    TRY_VOID(!owner->mro || std::ranges::none_of(owner->order(), [&](PyType* base) { return base->isDefinedInJS && base->jsPrototype == first; }, asType));
    for (auto [info, type] : { std::pair { ArrayPrototype::info(), DerivedArrayType }, { SetPrototype::info(), JSSetType }, { DatePrototype::info(), JSDateType }, { StringPrototype::info(), DerivedStringObjectType }, { NumberPrototype::info(), NumberObjectType },
        { JSPromisePrototype::info(), JSPromiseType }, { GeneratorPrototype::info(), JSGeneratorType }, { AsyncGeneratorPrototype::info(), JSGeneratorType }, { JSTypedArrayViewPrototype::info(), Uint8ArrayType } }) {
        if (first->inherits(info) || first->getPrototypeDirect().inherits(info))
            standsFor = type;
    }
}
JSType apparentTypeSlow(JSCell* cell)
{
    if (typeOf(cell)->has(ListSubclass | TupleSubclass))
        return DerivedArrayType;
    for (JSObject* above = asObject(cell); (above = above->getPrototypeDirect().getObject());) {
        if (PyType* owner = ownerOfPrototype(above); owner && as<PyPrototype>(above)->standsFor != ObjectType && isInstanceOf(cell, owner))
            return as<PyPrototype>(above)->standsFor;
    }
    return cell->type();
}
static JSObject* prototypeWithoutLoan(PyType*);
JSObject* prototypeFor(PyType* type) { return prototypeWithoutLoan(lent(type)); }
static JSObject* parentFor(PyType* type, JSObject* first)
{
    auto isOnTheWay = [&](PyType* base) { return base && base != ty().object && !base->isDefinedInJS && vm().isSafeToRecurseSoft() && above(base) == first; };
    if (isOnTheWay(type->base))
        return prototypeWithoutLoan(type->base);
    for (JSValue base : type->involvesJS ? type->order() : Values { })
        TRY_OR(return prototypeWithoutLoan(asType(base)), asType(base)->involvesJS || standsIn(asType(base)) || !isOnTheWay(asType(base)));
    return first;
}
static JSObject* prototypeWithoutLoan(PyType* type)
{
    if (type->jsPrototype)
        return type->jsPrototype;
    constexpr unsigned flags = OverridesGetOwnPropertySlot | OverridesPut | OverridesGetOwnSpecialPropertyNames | GetOwnPropertySlotIsImpureForPropertyAbsence | ProhibitsPropertyCaching | InterceptsGetOwnPropertySlotByIndexEvenWhenLengthIsNotZero;
    SuspendExceptionScope suspendException(vm());
    isPrivate(type) ? void() : lendClasses(type);
    JSObject* first = above(type);
    auto* model = as<Structure>(LAZY(Structure::create(vm(), global(), jsNull(), TypeInfo(ObjectType, flags), PyPrototype::info())));
    auto* prototype = makeCell<PyPrototype>(global()->structureCache().emptyStructureForPrototypeFromBaseStructure(global(), parentFor(type, first), model), sizeof(PyPrototype));
    prototype->owner = type->spec ? lent(type) : type; // Not all its instances are counted.
    prototype->setAbove(first);
    if (isOpaque(type) && prototype->standsFor == ObjectType && !canBeFound(prototype->getPrototypeDirect().getObject(), names().toStringTagSymbol))
        prototype->putDirect(vm(), names().toStringTagSymbol, jsString(vm(), String::fromUTF8(type->name())), PropertyAttribute::ReadOnly | PropertyAttribute::DontEnum);
    if (!type->has(ListSubclass | TupleSubclass))
        prototype->notifyPresenceOfIndexedAccessors(vm());
    prototype->didBecomePrototype(vm());
    return type->jsPrototype = prototype;
}
void updatePrototype(PyType* type)
{
    auto* prototype = as<PyPrototype>(type->jsPrototype);
    if (JSObject* parent = ownerOfPrototype(prototype) == type ? (prototype->setAbove(above(type)), parentFor(type, prototype->above)) : nullptr; parent && parent != prototype->getPrototypeDirect())
        prototype->setPrototypeDirect(vm(), leadsTo(parent, prototype) ? prototype->setAbove(global()->objectPrototype()), prototype->above.get() : parent);
}
JSValue prototypeOfInstances(PyType* type, JSType kind, const ClassInfo* layout)
{
    if (layout == PyType::info() || layout == PyMethod::info() || layout == PyBuiltin::info() || type == ty().function)
        return global()->functionPrototype();
    if (kind == PyDictType || kind == PyTupleType || type == ty().frozendict)
        return kind == PyTupleType ? global()->arrayPrototype() : asObject(global()->objectPrototype());
    return !rt().hasPrototypes ? jsNull() : isTypedArrayType(kind) && type->spec ? global()->typedArrayPrototype(typedArrayType(kind)) : prototypeWithoutLoan(type);
}
static void addPrototypes()
{
    DeferGC deferGC(vm());
    Vector<Structure*> structures;
    HeapIterationScope(vm().heap), vm().heap.structureSpace.forEachLiveCell([&](HeapCell* cell, auto) {
        if (auto* structure = static_cast<Structure*>(cell); structure->typeInfo().isPythonObject() && structure->storedPrototype().isNull() && !isDead(PyType::of(structure)))
            structures.append(structure);
    });
    rt().hasPrototypes = true;
    rt().owners.forEach(3, [](JSCell* cell) { isPrivate(cell) ? void() : lendClasses(cell); });
    for (Structure* structure : structures)
        structure->setPrototypeWithoutTransition(vm(), prototypeOfInstances(PyType::of(structure), structure->typeInfo().type(), structure->classInfoForCells()));
    if (std::ranges::count_if(structures, startsToHideItems, PyType::of))
        hideItems();
}
static bool inherits(JSObject* object, PropertyName name)
{
    JSValue prototype = object->getPrototype(global());
    return prototype.isObject() && asObject(prototype)->hasProperty(global(), name);
}

static bool isPartOfCollections(JSValue function)
{
    JSValue module = isFunction(function) ? orNone(as<PyFunction>(function)->module) : None;
    return module.isString() && (equalStrings(asStr(module), "collections") || equalStrings(asStr(module), "collections.abc") || equalStrings(asStr(module), "_weakrefset"));
}
// What a class of Python has under a name, unless JavaScript has the last word on a property: a class that comes first, or the prototype that stands for a native type.
static JSValue definition(PyType* type, JSString* name, PropertyName property, bool* isForeignProperty = nullptr, PyType** owner = nullptr)
{
    JSValue found = TRY(type->lookup(name));
    for (JSValue item : type->involvesJS ? type->order() : Values { }) {
        PyType* base = asType(item);
        if (base->isDefinedInJS && peek(base->jsPrototype, property) && !(property == atomOf(ID(__init__)) && hasConstructor(base)))
            return isForeignProperty ? *isForeignProperty = true, base->jsPrototype : JSValue();
        if (!(found = (base->isDefinedInJS && base->has(HeapType)) || !isMixin(base) ? base->dict()->get(name) : JSValue()) || keyOfTwin(found))
            continue;
        if (owner)
            *owner = base;
        break;
    }
    TRY(!namesakeOf(found) && (found = assignedValueOf(found, false)) && (roleOf(found).isShared || (isStaticMember(found) && std::ranges::any_of(type->order(), [&](PyType* base) { return roleOf(base->dict()->get(name)).isShared; }, asType))) && !(isLaidOutAs<PyMethodDescriptor>(found) && isKindOfDict(type) && !isDunder(view(name)) && ty().dict->lookup(name)));
    if (!(isExactly(found, ty().method_descriptor) && !as<PyDescriptor>(found)->owner->native) && !isExactly(found, ty().wrapper_descriptor) && !isPartOfCollections(found) && !equalStrings(name, "errno"))
        return found;
    JSObject* prototype = prototypeFor(type);
    SlotOfJS slot;
    return prototype->getPropertySlot(global(), property, slot) && !std::ranges::contains(std::initializer_list<JSObject*> { global()->objectPrototype(), global()->promisePrototype(), global()->generatorPrototype(), global()->asyncGeneratorPrototype() }, slot.slotBase()) ? JSValue() : found;
}

// Protocols

static JSValue resultOf(JSValue yielded) { return createIteratorResultObject(global(), lent(yielded ?: TRY(takeStopIterationValue())), !yielded); }
static JSValue next(JSValue self, JSValue sent)
{
    JSValue result;
    SendResult kind = iterSend(TRY(hasJSType(self, PyGeneratorType) && isGenerator(self) ? self : isIterator(self) ? self : typeError("'%T' object is not an iterator", self)), isGenerator(self) && as<PyGenerator>(self)->isSuspended() ? sent : None, result);
    return createIteratorResultObject(global(), lent(TRY(result)), kind == SendResult::Return);
}
static Symbol* placeKey() { return HIDDEN_KEY; }
static JSValue markAsTranslation(JSValue form, JSValue prototype = None) { return (form.isGetterSetter() ? as<GetterSetter>(form)->getter() : asObject(form))->putDirect(vm(), &placeKey()->uid(), prototype, dontEnum), form; }
bool isTranslation(JSValue value)
{
    if (value.isGetterSetter())
        value = as<GetterSetter>(value)->getter();
    return hasJSType(value, JSFunctionType) && as<JSFunction>(value)->isHostFunction() && hidden(asObject(value), placeKey());
}
// What Python has above the classes whose methods have led to the prototype, or past all prototypes.
static JSValue methodOfPython(JSValue self, PropertyName key, JSValue prototype, JSString* name, JSString* otherName = nullptr, bool* isOther = nullptr)
{
    JSValue result;
    bool isOpen = true, hasArrived = false;
    for (PyType* base : typeOf(self)->order() | std::views::transform(asType)) {
        hasArrived |= base->jsPrototype == prototype;
        if (JSValue value = base->isDefinedInJS && (hasArrived || derivesFromPython(base->jsPrototype)) ? peek(base->jsPrototype, key) : JSValue(); value && !isTranslation(value)) {
            TRY_OR(break, !hasArrived);
            isOpen = true, result = { };
        } else if (JSValue found = isOpen ? definedBy(base, name) : JSValue(), other = isOpen && !found && otherName ? definedBy(base, otherName) : JSValue(); found || other)
            result = found ?: other, isOpen = false, isOther && (*isOther = !found);
    }
    return result;
}
static Failure lacks(JSValue self, JSString* name) { return typeError("'%T' object has no method %U() of Python", self, name); }
static JSValue ask(JSValue self, PropertyName key, JSValue prototype, JSString* name, const Args& args = { })
{
    if (!typeOf(self)->involvesJS && key != atomOf(name))
        return applyMethod(self, name, args);
    JSValue method = methodOfPython(self, key, prototype, name) ?: lookUpPastJS(typeOf(self), name);
    return method ? applyTo(method, self, args) : lacks(self, name);
}
bool canSend(PyType* type, bool isAsync) { return std::ranges::all_of(isAsync ? std::array { ID(asend), ID(athrow), ID(aclose) } : std::array { ID(send), ID(throw), ID(close) }, [&](JSString* name) { return !!type->lookup(name); }); }
static JSValue advance(JSValue self, JSValue prototype, JSValue sent, bool isAsync)
{
    JSString *send = isAsync ? ID(asend) : ID(send), *next = isAsync ? ID(__anext__) : ID(__next__);
    if (!canSend(typeOf(self), isAsync))
        return ask(self, names().next, prototype, next);
    if (!isNone(sent) && TRY(getOptionalAttr(self, isAsync ? ID(ag_suspended) : ID(gi_suspended))) == False)
        sent = None;
    bool isNext = false;
    JSValue method = methodOfPython(self, names().next, prototype, send, next, &isNext);
    JSValue steps = supportAttr(ID(steps)), token = TRY(method || lacks(self, next)) && typeOf(self)->involvesJS ? TRY(setContextVar(steps, tupleOf(self, isNext ? next : send, method))) : JSValue();
    JSValue result = !isNext ? applyTo(method, self, { sent }) : isNone(sent) ? applyTo(method, self, { }) : callMethod(self, send, sent);
    return token && !isAsync && (ErrorSaver(), SUCCEEDS(callMethod(steps, ID(reset), token))), result; // The context of a task ends with it.
}
static JSValue iteratorOf(JSValue self, JSValue prototype)
{
    if (JSValue result = typeOf(self)->involvesJS ? JSValue() : TRY(iter(self)))
        return hasJSType(result, PyInstanceType) && (hasInstanceAttr(asObject(result), ID(next)) || !isCallable(typeOf(result)->lookup(ID(next)) ?: ty().type)) && !typeOf(result)->involvesJS ? call(importAttr(ID(itertools), ID(chain)), result) : result;
    return !methodOfPython(self, names().iteratorSymbol, prototype, ID(__iter__)) && lookUpPastJS(typeOf(self), ID(__getitem__)) ? newSequenceIterator(self) : ask(self, names().iteratorSymbol, prototype, ID(__iter__));
}
static JSValue textOf(JSValue self, PropertyName key, JSValue prototype, JSString* name)
{
    JSValue text = TRY(ask(self, key, prototype, name));
    return isStr(text) ? asStr(text) : typeError("%U returned non-string (type %T)", name, text);
}
static Truth holds(JSValue self, JSValue prototype, JSValue item) { return typeOf(self)->involvesJS ? isTrue(TRY(ask(self, names().has, prototype, ID(__contains__), { item }))) : contains(self, item); }
static Size sizeOf(JSValue self, PropertyName key, JSValue prototype) { return typeOf(self)->involvesJS ? toSize(TRY(ask(self, key, prototype, ID(__len__))), ty().OverflowError) : length(self); }
static JSValue lastingPromiseFor(JSValue self, JSValue prototype = None)
{
    JSWeakMap* keys = WEAK_MAP;
    JSCell* place = prototype.isObject() ? prototype.asCell() : keys;
    TRY(self.isObject() || awaitableIterator(self));
    if (!keys->has(place))
        keys->set(vm(), place, Symbol::create(vm(), PrivateSymbolImpl::create(*StringImpl::empty())));
    Symbol* key = asSymbol(keys->get(place));
    if (JSValue known = hidden(asObject(self), key))
        return known;
    bool isPlain = isFuture(self) ? tellsOutcomeAsUsual(self) && isExactly(orNone(methodOfPython(self, names().then, prototype, ID(__await__))), ty().wrapper_descriptor) : !typeOf(self)->involvesJS;
    JSPromise* promise = TRY(promiseFor(isPlain ? self : TRY(call(supportAttr(ID(go_through)), TRY(ask(self, names().then, prototype, ID(__await__)))))));
    return asObject(self)->putDirect(vm(), &key->uid(), promise), promise;
}
static JSValue callKwargs(JSValue self, Values args)
{
    PyDict* keywords = newDict();
    return checkPositional("callKwargs", args.size(), 1, ssizeMax) && keywords->update(args.back()) ? STARTED(apply(self, args.first(args.size() - 1), keywords)) : JSValue();
}
static bool setLength(JSValue self, double wanted, JSValue filler = None)
{
    ssize size = TRY(hasError() ? Size() : length(self));
    TRY((wanted >= 0 && wanted == std::trunc(wanted) && wanted <= size + MAX_STORAGE_VECTOR_LENGTH) || valueError("Invalid array length"));
    for (; size != wanted; size += size < wanted ? 1 : -1)
        TRY(size < wanted ? callMethod(self, ID(append), None) || (swallow(ty().TypeError) && callMethod(self, ID(append), filler)) : delItem(self, pyInt(-1)));
    return true;
}
static bool store(JSObject*, PropertyName, JSValue);
static JSValue shadow(JSValue self, PropertyName name, JSValue value) { return noneIf(!self.isObject() || (isForeign(self) ? asObject(self)->createDataProperty(global(), name, value, true) : store(asObject(self), name, value))); }
#define FUNCTION(name, ...) noteNative(JSFunction::create(vm(), global(), 0, name ""_s, host<[](CallFrame* callFrame) -> JSValue { [[maybe_unused]] JSValue self = thisOf(callFrame), argument = callFrame->argument(0); return __VA_ARGS__; }>, ImplementationVisibility::Private))
static JSValue translation(PyType* owner, JSWeakMap* known, JSValue (*create)())
{
    JSObject* prototype = owner ? prototypeFor(firstOf(owner)) : known;
    if (!known->has(prototype))
        known->set(vm(), prototype, markAsTranslation(create(), owner ? prototype : None));
    return known->get(prototype);
}
#define METHOD(...) translation(owner, WEAK_MAP, [] -> JSValue { return FUNCTION(__VA_ARGS__); })
#define PLACE hidden(callFrame->jsCallee(), placeKey())
#define SUPPORT(name, function, ...) METHOD(name, STARTED(call(supportAttr(ID(function)), self, PLACE __VA_OPT__(,) __VA_ARGS__)))
#define SIZE(name, setter) translation(owner, WEAK_MAP, [] -> JSValue { return GetterSetter::create(vm(), global(), FUNCTION("", self.isObject() && ownerOfPrototype(asObject(self)) ? None : pyInt(sizeOf(self, names().name, PLACE))), setter); })

static PropertyName customInspection() { return &as<Symbol>(supportAttr(ID(custom)))->uid(); }
static JSString* counterpartOf(PyType* type, PropertyName name)
{
    auto nearer = [&](JSString* first, JSString* second) {
        auto found = std::ranges::find_if(type->order(), [&](PyType* base) { return definedBy(base, first) || definedBy(base, second); }, asType);
        return found == type->order().end() || definedBy(asType(*found), first) || isPartOfCollections(definedBy(asType(*found), second)) ? first : second;
    };
    auto isTable = [&] { return type->involvesJS && derivesFromTable(type); };
    if (name == names().next)
        return type->lookup(ID(__next__)) ? canSend(type, false) ? nearer(ID(send), ID(__next__)) : ID(__next__) : canSend(type, true) ? nearer(ID(asend), ID(__anext__)) : ID(__anext__);
    if (name == names().length)
        return !hasItems(type) && (lookUpPastJS(type, ID(__getitem__)) || (type->involvesJS && (type->has(Sequence) || type->bf_getbuffer))) ? ID(__len__) : nullptr;
    if (name == names().iteratorSymbol)
        return !hasItems(type) && !(type->am_await && (type->am_await == type->tp_iter || lookUpPastJS(type, ID(__await__)) == type->lookup(ID(__iter__)))) ? ID(__iter__) : nullptr;
    if (name == names().returnKeyword)
        return !type->lookup(ID(__next__)) ? ID(aclose) : type->lookup(ID(send)) ? ID(close) : nullptr;
    if (name == names().throwKeyword)
        return type->lookup(ID(athrow)) ? ID(athrow) : type->lookup(ID(__next__)) ? ID(throw) : nullptr;
    if (name == names().toString)
        return type->has(BaseExceptionSubclass | TypeSubclass) ? nullptr : ID(__str__);
    if (name == names().valueOf)
        return unlessNone(lookUpPastJS(type, ID(__index__))) ? ID(__index__) : ID(__float__);
    if (name.isSymbol())
        return name == names().asyncIteratorSymbol ? ID(__aiter__) : name == names().disposeSymbol ? ID(__exit__) : name == names().asyncDisposeSymbol ? ID(__aexit__) : name == customInspection() && !type->has(BaseExceptionSubclass) && (type->has(HeapType) || !type->tp_call) ? ID(__repr__) : nullptr;
    if (name == names().size || name == names().has)
        return hasElements(type) || (isKindOfDict(type) && !isTable()) || type->has(UnicodeSubclass) || type->bf_getbuffer ? nullptr : name == names().size ? ID(__len__) : ID(__contains__);
    if (name == names().deleteKeyword && type->lookup(ID(discard)) && !hasItems(type))
        return leadsTo(prototypeFor(type), global()->jsSetPrototype()) ? ID(discard) : nullptr;
    if (name == names().get || name == names().set || name == names().deleteKeyword)
        return (isKindOfDict(type) ? !isTable() : !hasItems(type) && !type->isSubtypeOf(asType(supportAttr(ID(Lookup))))) ? nullptr : name == names().get ? ID(__getitem__) : name == names().set ? ID(__setitem__) : ID(__delitem__);
    return name == names().then ? ID(__await__) : nullptr;
}
JSString* specialFor(PyType* type, PropertyName name)
{
    JSString* special = TRY(counterpartOf(type, name));
    TRY(name == names().length ? !type->has(ListSubclass | TupleSubclass | UnicodeSubclass) : name != names().valueOf || !(type->has(LongSubclass) || type->isSubtypeOf(ty().float_)));
    bool isAttribute = !name.isSymbol() && name != names().throwKeyword && std::ranges::any_of(type->order(), [&](PyType* base) { return base->isDefinedInJS ? !!descriptorOfForm(peek(base->jsPrototype, name)) : base != ty().dict && definedBy(base, strOf(name)); }, asType);
    return isAttribute ? nullptr : special;
}
static JSValue protocolOf(PyType* type, PropertyName name, PyType* owner = nullptr) // Of the prototype that has it for certain.
{
    bool isCertain = owner;
    auto defines = [&](JSString* special) { return special && (isCertain || unlessNone(definition(type, special, name, nullptr, &owner))); };
    auto overrides = [&](JSString* special) { return isCertain || (defines(special) && (owner ?: type)->lookup(special) != ty().object->lookup(special)); };
    if (name == names().toJSON)
        return hasElements(type) && !isArray(type) && defines(ID(__len__)) ? METHOD("toJSON", typeOf(self)->lookup(ID(tolist)) ? callMethod(self, ID(tolist)) : toList(self)) : defines(ID(__index__)) || defines(ID(__float__)) || defines(ID(__fspath__)) ? SUPPORT("toJSON", to_json) : JSValue();
    if (name == names().hasInstanceSymbol)
        return type->has(TypeSubclass) && type->lookup(ID(__instancecheck__)) != ty().type->lookup(ID(__instancecheck__)) ? METHOD("[Symbol.hasInstance]", isType(self) ? (SetForScope(rt().classAskedForInstance, self), checked(pyBool(JSView::customHasInstance(asObject(self), global(), argument)))) : typeError("%R is no class", self)) : JSValue();
    if (name == names().name)
        return type->has(BaseExceptionSubclass) ? type->nameObject() : JSValue();
    JSString* special = counterpartOf(type, name);
    if (name == names().length)
        return defines(special) || (hasElements(type) && !type->involvesJS) ? SIZE(length, FUNCTION("", hasElements(typeOf(self)) ? noneIf(setLength(self, argument.toNumber(global()))) : shadow(self, names().length, argument))) : JSValue();
    if (!special)
        return type->tp_call && WTF::equal(name.uid(), "callKwargs"_s) && !name.isSymbol() ? METHOD("callKwargs", callKwargs(self, argumentsOf(callFrame))) : JSValue();
    if (special == ID(__iter__))
        return !(ownerOfPrototype(prototypeFor(type)) && descriptorOfForm(peek(as<PyPrototype>(type->jsPrototype)->above, name))) && (defines(special) || (!type->tp_iter && type->sq_item && defines(ID(__getitem__))) || (!type->involvesJS && (type->has(Sequence) ? !isArray(type) : type->tp_iter && type->tp_iter != selfIter && type->lookup(ID(__next__))))) ? METHOD("[Symbol.iterator]", iteratorOf(self, PLACE)) : JSValue();
    if (special == ID(__str__))
        return overrides(special) || (defines(ID(__repr__)) && !(owner = nullptr)) ? METHOD("toString", typeOf(self)->involvesJS ? textOf(self, names().toString, PLACE, ID(__str__)) : str(self)) : JSValue();
    if (special == ID(__repr__))
        return overrides(special) ? METHOD("inspect", typeOf(self)->involvesJS ? textOf(self, customInspection(), PLACE, ID(__repr__)) : repr(self)) : JSValue();
    if (name == names().valueOf)
        return defines(ID(__index__)) || defines(ID(__float__)) ? SUPPORT("valueOf", value_at) : JSValue();
    TRY(defines(special));
    if (name == names().next)
        return type->lookup(ID(__next__)) ? METHOD("next", !typeOf(self)->involvesJS && (isNone(argument) || isGenerator(self) || !canSend(typeOf(self), false)) ? next(self, argument) : resultOf(advance(self, PLACE, argument, false))) : SUPPORT("next", async_next, argument);
    if (name == names().returnKeyword)
        return special == ID(aclose) ? SUPPORT("return", async_return, argument) : METHOD("return", createIteratorResultObject(global(), lent(unlessNone(TRY(ask(self, names().returnKeyword, PLACE, ID(close)))) ?: argument), true));
    if (name == names().throwKeyword)
        return special == ID(athrow) ? SUPPORT("throw", async_throw, argument) : METHOD("throw", resultOf(ask(self, names().throwKeyword, PLACE, ID(throw), { exceptionFromThrownValue(argument) })));
    if (name == names().then)
        return METHOD("then", invokeJS(TRY(lastingPromiseFor(self, PLACE)), names().then, argumentsOf(callFrame)));
    if (name == names().asyncIteratorSymbol)
        return METHOD("[Symbol.asyncIterator]", typeOf(self)->involvesJS ? ask(self, names().asyncIteratorSymbol, PLACE, ID(__aiter__)) : aiter(self));
    if (name.isSymbol())
        return name == names().disposeSymbol ? SUPPORT("[Symbol.dispose]", dispose) : SUPPORT("[Symbol.asyncDispose]", async_dispose);
    if (name == names().size)
        return SIZE(size, FUNCTION("", shadow(self, names().size, argument)));
    if (name == names().has)
        return METHOD("has", pyBool(holds(self, PLACE, argument)) ?: typeOf(argument)->tp_hash == hashNotImplemented && swallow(ty().TypeError) ? False : JSValue());
    TRY(!!owner);
    if (name == names().get)
        return METHOD("get", self == rt().objectAskedForKey ? invokeAbove(asObject(self), names().get, asObject(PLACE), { argument }) : ask(self, names().get, PLACE, ID(__getitem__), { argument }) ?: noneIf(swallow(ty().KeyError)));
    if (name == names().set)
        return METHOD("set", ask(self, names().set, PLACE, ID(__setitem__), { argument, callFrame->argument(1) }) ? self : JSValue());
    if (special == ID(discard))
        return METHOD("delete", pyBool(TRY(contains(self, argument)) && TRY(ask(self, names().deleteKeyword, PLACE, ID(discard), { argument }))));
    return METHOD("delete", ask(self, names().deleteKeyword, PLACE, ID(__delitem__), { argument }) ? True : swallow(ty().KeyError) ? False : JSValue());
}
static bool isTwinAbove(PyType* type, PropertyName name, JSString* special) // In the bases that JavaScript has defined.
{
    JSValue above;
    for (PyType* base : type->order() | std::views::transform(asType) | std::views::filter(&PyType::isDefinedInJS))
        above = above ?: base->lookup(special == ID(send) ? ID(__next__) : special == ID(asend) ? ID(__anext__) : special == ID(__index__) ? ID(__float__) : special);
    TRY(above);
    return !keyOfTwin(above) || keyOfTwin(above).toPropertyKey(global()) == name;
}
static JSValue overridingProtocol(PyType* type, PropertyName name)
{
    JSString* special = TRY(specialFor(type, name));
    return isTwinAbove(type, name, special) && (special != ID(__str__) || definition(type, special, name)) ? protocolOf(type, name) : JSValue();
}
static JSValue protocolOverriddenInJS(PyType* type, PropertyName name) // Under the name of Python.
{
    JSString* special = TRY(type->involvesJS ? specialFor(type, name) : nullptr);
    for (PyType* base : type->order() | std::views::transform(asType)) {
        TRY(!base->isDefinedInJS || !peek(base->jsPrototype, name));
        if (JSValue found = base->dict()->get(special))
            return isMethodOfJS(found) && isFoundBeforePython(base->jsPrototype, name) && std::ranges::any_of(base->order(), [&](PyType* above) { return !!keyOfTwin(above->dict()->get(special)); }, asType) ? protocolOf(type, name, base) : JSValue();
    }
    return { };
}
static bool overridesAttribute(PyType* type, PropertyName name) { return name == names().throwKeyword || (name == names().next && !type->involvesJS && isCallable(type->lookup(ID(next))) && (type->lookup(ID(__next__)) || type->am_anext)) || (name == names().name && type->has(BaseExceptionSubclass)); }
JSValue namesakeIn(PyType* type, JSString* name)
{
    JSValue found = TRY(asDict(supportAttr(ID(adapters)))->get(name) ? type->lookup(name) : JSValue());
    if (keyOfTwin(found) || isForeignMember(found))
        return namesakeOf(found);
    return (overridesAttribute(type, atomOf(name)) ? !!protocolOf(type, atomOf(name)) : definition(type, name, atomOf(name)) != found && canBeFound(prototypeFor(type), atomOf(name))) ? found : JSValue();
}

// What JavaScript has defined: attributes by name, the owner of accessors under True, and None if nothing can be added.

static PropertyName rulesKey() { return &HIDDEN_KEY->uid(); }
static PyDict* rulesOfItems(const PyDict* dict) { return dict && dict->isNative() && dict->isGuarded() ? asDict(*dict->absentCells->find(None)) : nullptr; }
static PyDict* rulesOf(JSObject* object) { return !rt().seesJavaScript || isForeign(object) ? nullptr : isAnyDict(object) ? rulesOfItems(asDict(object)) : stored(object, rulesKey()) ? asDict(object->getDirect(vm(), rulesKey())) : rulesOfItems(dictAtHand(object)); }
constexpr unsigned isDeleted = 1 << 24; // For what is there without being stored.
constexpr unsigned isOwnMethod = 1 << 25;
bool isGuarded(JSObject* object) { return rulesOf(object); }
static PyDict* guard(JSObject* object)
{
    if (PyDict* rules = rulesOf(object))
        return rules;
    PyDict* rules = newDict();
    rt().hasGuards = true;
    for (PyDict* dict : { isAnyDict(object) ? asDict(object) : nullptr, typeOf(object)->hasDict() ? instanceDict(object) : nullptr }) {
        if (!dict || !dict->isNative())
            continue;
        if (!dict->absentCells || dict->absentCells == rt().noCells)
            dict->absentCells = newDict();
        dict->absentCells->set(None, rules), dict->reportChanges();
    }
    object->putDirect(vm(), rulesKey(), lent(rules), dontEnum), object->putDirectForPython(vm(), rulesKey(), True, dontEnum);
    return isType(object) ? asType(object)->modified() : void(), rules;
}
JSString* nameOfKey(JSValue key) { return isStr(key) ? asStr(key) : isNone(key) ? ID(null) : !key.isCell() ? key.toString(global()) : isInt(key) ? exactInt(key).toString(global()) : nullptr; }
static unsigned attributesIn(PyDict* rules, JSString* name) { return TRY(rules && name ? rules->get(name) : JSValue()).asInt32(); }
static bool permits(PyDict* rules, JSValue key, Change change)
{
    if (change == Change::Add)
        return !*rules->contains(None) || typeError("the object is not extensible");
    JSString* name = nameOfKey(key);
    if (attributesIn(rules, name) & (change == Change::Replace ? PropertyAttribute::ReadOnly : PropertyAttribute::DontDelete))
        return typeError(change == Change::Replace ? "property %R is read-only" : "property %R cannot be deleted", key);
    return change == Change::Replace || !name || rules->pop(name);
}
JSValue boundIfMethod(JSObject* object, JSValue name, JSValue value) { return attributesIn(rulesOf(object), asStr(name)) & isOwnMethod ? bindOwnMethod(value, object, name) : value; }
static bool hidesMember(PyType* type, JSString* name) { return type->lookup(name) && !isDataDescriptor(type->lookup(name)); }
static bool didStore(JSObject* object, JSString* name, JSValue value)
{
    PyType* type = typeOf(object);
    if (!isType(object))
        noteOverride(value, type, name);
    bool isMethod = value.isCallable() && !isType(object) && type->hasDict() && !hasItems(type) && (type->involvesJS || hidesMember(type, name)) && needsThis(value) && instanceDict(object)->get(name) == value;
    return !isMethod || guard(object)->set(name, pyInt(attributesIn(rulesOf(object), name) | isOwnMethod));
}
bool mayChange(JSObject* object, JSValue name, Change change) { return permits(TRY_OR(return true, rulesOf(object)), name, change); }
bool mayChangeItem(PyDict* dict, JSValue key, Change change) { return !dict->isGuarded() || isDead(dict) || permits(rulesOfItems(dict), key, change); }
JSValue PyDict::access(JSValue accessor, JSValue value) const
{
    auto* functions = as<GetterSetter>(accessor);
    if (value ? functions->isSetterNull() : functions->isGetterNull())
        return value ? typeError("the property has no setter") : None;
    return noted(callJS(value ? functions->setter() : functions->getter(), *rulesOfItems(this)->find(True), { &value, !!value, nullptr }));
}

static JSObject* overlayWith(JSObject* object, JSValue name)
{
    JSObject* overlay = isStr(name) && !isForeign(object) ? overlayOf(object) : nullptr;
    return overlay && peek(overlay, atomOf(asStr(name))) && isGuarded(object) ? overlay : nullptr;
}
Maybe concealedAttr(JSObject* object, JSValue name)
{
    JSObject* overlay = TRY_OR(return JSValue(), overlayWith(object, name));
    PropertySlot slot(lent(object), PropertySlot::InternalMethodType::Get);
    return bindOwnMethod(TRY(willHaveEffects() ? noted(checked(JSValue(overlay).get(global(), atomOf(asStr(name)), slot))) : JSValue()), object, name);
}
static bool putInOverlay(JSObject* object, JSObject* overlay, PropertyName name, JSValue value, bool shouldThrow)
{
    JSValue old = peek(overlay, name);
    PutPropertySlot slot(old && (old.isGetterSetter() || old == overlay) ? object : overlay, shouldThrow);
    return JSObject::put(overlay, global(), name, value, slot);
}
Truth setConcealedAttr(JSObject* object, JSValue name, JSValue value)
{
    JSObject* overlay = TRY_OR(return false, overlayWith(object, name));
    return TRY(value ? putInOverlay(lent(object), overlay, atomOf(asStr(name)), lent(value), true) : setForeignAttr(overlay, name, value)) && (value || !isType(object) || !roleOf(asType(object)->dict()->get(asStr(name))).isInOverlay);
}

// Properties

bool hasInstanceAttr(JSObject* object, JSString* name) { return typeOf(object)->hasDict() && (ErrorSaver(), isGuarded(object) ? overlayWith(object, name) || instanceDict(object)->contains(name) == true : !!instanceAttr(object, name).value_or(JSValue())); }
static Maybe messageOf(JSObject* error) // Unless it has an attribute for that.
{
    bool isForeignProperty = false;
    JSValue found = definition(typeOf(error), ID(message), names().message, &isForeignProperty);
    if (found && found == ty().BaseExceptionGroup->lookup(ID(message)))
        return TRY(getAttr(error, ID(message)));
    return (found && !(isForeignProperty && isErrorPrototype(asObject(found)))) || hasInstanceAttr(error, ID(message)) ? JSValue() : TRY(str(error));
}
static int flagsOfCode(JSValue callee)
{
    JSValue function = isMethod(callee) ? as<PyMethod>(callee)->function.get() : callee;
    return isFunction(function) ? as<PyFunction>(function)->code()->flags : 0;
}
static Maybe notingOrigin(JSValue object, JSString* name, Maybe found);
static bool takesAttributes(JSObject* object) { return isType(object) ? !asType(object)->has(ImmutableType) : typeOf(object)->hasDict(); }
extern TypeSpec tuplegetter_spec;
bool isSurelyForInstances(JSValue member) { return isFunction(member) || isExactly(member, ty().property) || (member.inherits<PyDescriptor>() && !ignoresInstance(member)) || typeOf(member) == TYPE(tuplegetter) || keyOfTwin(member) || (isForeignMember(member) && !isStaticMember(member)); }
static Maybe specialProperty(JSObject* object, PropertyName name, unsigned& attributes, bool mayBeOrdinary = false)
{
    if (PyDict* rules = rulesOf(object); rules && (attributesIn(rules, strOf(name)) & isDeleted))
        return JSValue();
    attributes = PropertyAttribute::DontEnum | PropertyAttribute::ReadOnly | PropertyAttribute::DontDelete;
    if (name == names().length && (isTupleType(object->type()) || isStr(object)))
        return pyInt(isTuple(object) ? asTuple(object)->size() : asStr(object)->length());
    if (name == names().length && apparentType(object) == DerivedArrayType && object->type() != DerivedArrayType)
        return attributes &= object->isStructureExtensible() && !isTuple(object) ? ~PropertyAttribute::ReadOnly : ~0U, pyInt(TRY(length(object)));
    if (name == names().prototype && isType(object))
        return prototypeFor(asType(object));
    if (name == names().prototype && standsForBase(object))
        return prototypeFor(TRY_OR(return swallow(ty().Exception) ? JSValue() : Maybe(), baseBehind(object)));
    if (int flags = name == names().prototype ? flagsOfCode(object) & (CO_GENERATOR | CO_ASYNC_GENERATOR) : 0)
        return prototypeFor(flags == CO_GENERATOR ? ty().generator : ty().async_generator);
    attributes = dontEnum;
    if (auto* error = as<PyException>(object); object->type() == ErrorInstanceType)
        return name == names().message ? TRY(messageOf(object)) : name == names().stack ? TRY(stackOf(error)) : name == names().cause && error->cause ? thrownValueFromException(error->cause) : JSValue();
    attributes |= takesAttributes(object) ? PropertyAttribute::None : PropertyAttribute::ReadOnly;
    if ((name != names().name && name != names().length) || !typeOf(object)->tp_call || (isType(object) && isDataDescriptor(orNone(typeOf(object)->lookup(strOf(name))))))
        return JSValue();
    if (JSValue found = isType(object) ? asType(object)->lookup(strOf(name)) : TRY(getOptionalAttr(object, strOf(name))); found && !(isType(object) && isSurelyForInstances(found))) {
        if (!isType(object) || !typeOf(found)->tp_descr_get || isForeignMember(found))
            return JSValue();
        if (JSValue given = TRY(notingOrigin(object, strOf(name), getOptionalAttr(object, strOf(name)))); given && (given != found || (isDataDescriptor(found) && !isInstanceOf(found, ty().property))))
            return mayBeOrdinary ? given : JSValue();
    }
    return name == names().name ? TRY(getOptionalAttr(object, ID(__name__))) ?: emptyStr() : pyInt(Arity(object).required);
}
static Symbol* windowKey() { return HIDDEN_KEY; }
static JSValue lookThroughWindow(CallFrame* callFrame)
{
    JSString* name = asString(descriptorOf(callFrame));
    JSValue owner = hidden(callFrame->jsCallee(), windowKey()), self = properType(thisOf(callFrame));
    if (introduce(self); isType(owner) && !(isType(self) && asType(self)->isSubtypeOf(asType(owner))))
        self = owner;
    JSValue member = (isType(owner) ? asType(owner) : TRY(typeForPrototype(owner)))->lookup(name);
    if (isType(owner) && assignedValueOf(member, true) != member)
        return assignedValueOf(member, true);
    if (!isType(owner) || (member && member != asType(self)->lookup(name)))
        return appliedTo(self, orNone(member)) ?: noneIf(swallow(ty().AttributeError));
    unsigned attributes;
    SetForScope isAsking(rt().askedByJS, std::pair { self, JSValue(name) });
    return TRY(specialProperty(asObject(self), atomOf(name), attributes, true)) ?: orNone(TRY(notingOrigin(self, name, getOptionalAttr(self, name))));
}
JSValue newWindow(JSObject* holder, JSString* name)
{
    JSObject* getter = functionFor(name, host<lookThroughWindow>);
    return getter->putDirect(vm(), &windowKey()->uid(), holder, dontEnum), GetterSetter::create(vm(), global(), getter, functionFor(name, host<shadowDescriptor>, { }, 1));
}
JSValue holderOfWindow(JSValue value) { return value && value.isGetterSetter() && hasJSType(as<GetterSetter>(value)->getter(), JSFunctionType) ? hidden(as<GetterSetter>(value)->getter(), windowKey()) : JSValue(); }

// Brackets and properties do not lead to methods of JavaScript that may use them.
static JSValue pastTwin(JSValue object, JSString* name) { return keyOfTwin(typeOf(object)->involvesJS ? typeOf(object)->lookup(name) : JSValue()) ? methodOfPython(object, names().emptyIdentifier, None, name) : JSValue(); }
static Truth hasItem(JSValue object, JSValue key) { return isTrue(TRY(applyTo(TRY_OR(return contains(object, key), pastTwin(object, ID(__contains__))), object, { key }))); }
static JSValue itemOf(JSValue object, JSValue key) { return applyTo(TRY_OR(return getItem(object, key), pastTwin(object, ID(__getitem__))), object, { key }); }
static bool putItem(JSValue object, JSValue key, JSValue value) { return SUCCEEDS(applyTo(TRY_OR(return setItem(object, key, value), pastTwin(object, ID(__setitem__))), object, { key, value })); }
static bool removeItem(JSValue object, JSValue key) { return SUCCEEDS(applyTo(TRY_OR(return delItem(object, key), pastTwin(object, ID(__delitem__))), object, { key })); }

static JSValue otherSpellingOf(JSValue key) // The name of the property that an item is, or the key that has such a name.
{
    JSString* name = TRY_OR(return key.isObject() ? nullptr : key.toString(global()), key.isString() ? asString(key) : nullptr);
    JSValue other = equalStrings(name, "null") ? None : equalStrings(name, "true") ? True : equalStrings(name, "false") ? False : jsNumber(purifyNaN(name->toNumber(global())));
    if (other.isDouble() && !equalStrings(other.toString(global()), name))
        other = JSBigInt::stringToBigInt(global(), view(name));
    return other && equalStrings(nameOfKey(other), name) ? other : JSValue();
}
Maybe existingKey(JSObject* mapping, JSValue key)
{
    auto has = [&](JSValue key) -> Truth { return isAnyDict(mapping) ? asDict(mapping)->contains(key) : hasItem(mapping, key).or_else([] { return swallow(ty().TypeError) || swallow(ty().ValueError) || swallow(ty().LookupError) || swallow(ty().AttributeError) ? Truth(false) : Truth(); }); };
    if (TRY(has(key)))
        return key;
    JSValue other = key.isString() && isNativeDict(mapping) && asDict(mapping)->table->hasOnlyStringKeys ? JSValue() : otherSpellingOf(key);
    return other && TRY(has(other)) ? other : JSValue();
}
static JSValue newKey(JSObject* mapping, JSString* name) // Of the kind that it has.
{
    auto index = parseIndex(PropertyName(atomOf(name)));
    JSValue first = index ? TRY(next(TRY(iter(mapping)))) : JSValue();
    return first && isInt(first) ? pyInt(*index) : name;
}
static Maybe accessorIn(PyDict* dict, JSValue key)
{
    ssize index = dict->isNative() && dict->isGuarded() ? dict->indexOf(key, TRY(hash(key))) : -1;
    return TRY(!hasError()) && index >= 0 && dict->storedValueOf(dict->table->entries()[index]).isGetterSetter() ? dict->storedValueOf(dict->table->entries()[index]) : JSValue();
}
bool hasDefinedAttr(JSValue object, JSValue name)
{
    TRY(object.isObject() && name.isString() && isGuarded(asObject(object)) && !(hasJSType(object, ErrorInstanceType) && (equalStrings(asString(name), "name") || equalStrings(asString(name), "message"))));
    return overlayWith(asObject(object), name) || (typeOf(object)->hasDict() && *accessorIn(instanceDict(asObject(object)), name));
}
static bool keepsState(JSObject* mapping) { return typeOf(mapping)->involvesJS && typeOf(mapping)->hasDict() && !isForeign(mapping); } // In properties, which are no items then.
static Maybe item(JSObject* mapping, JSString* name, bool needsValue)
{
    if (keepsState(mapping) && (rt().objectAskedForItem == mapping || isForeignMember(orNone(typeOf(mapping)->lookup(name))) || hasInstanceAttr(mapping, name)))
        return JSValue();
    if (isAnyDict(mapping) && asDict(mapping)->table->hasOnlyStringKeys && !asDict(mapping)->absentCells && typeOf(mapping)->mp_subscript == ty().dict->mp_subscript) [[likely]]
        return asDict(mapping)->get(name);
    SetForScope isAsked(rt().objectAskedForItem, JSValue(mapping));
    JSValue key = TRY(existingKey(mapping, name));
    return !key || !needsValue ? key : TRY((isAnyDict(mapping) ? TRY(accessorIn(asDict(mapping), key)) : JSValue()) ?: itemOf(mapping, key));
}

static bool isSlot(JSValue descriptor) { return descriptor && isExactly(descriptor, ty().member_descriptor) && as<PyMemberDescriptor>(descriptor)->def.kind == MemberDef::Property; }
bool isListed(JSObject* object, JSString* name, JSValue value) { return isType(object) ? !view(name).startsWith('_') && (!typeOf(value)->tp_descr_get || (isStaticMember(value) && roleOf(value).isListed) || (isForeign(value) && !takesSelf(value))) : !isDunder(view(name)) && !hidesAttributes(typeOf(object)); }
// What JavaScript gets from a class and puts back is the member again.
static JSObject* originsOf(PyType* type, JSValue given, bool creates)
{
    auto entry = [&](JSWeakMap* map, JSCell* key, const auto& create) { return creates && !map->has(key) ? map->set(vm(), lent(key), create()) : void(), map->get(key).getObject(); };
    JSObject* ofType = TRY(entry(WEAK_MAP, type, [] { return JSWeakMap::create(vm(), global()->weakMapStructure()); }));
    return entry(as<JSWeakMap>(ofType), given.asCell(), [] { return constructEmptyObject(vm(), global()->nullPrototypeObjectStructure()); });
}
static void noteOrigin(PyType* type, JSString* name, JSValue given, JSValue member) { given && given.isObject() && !parseIndex(PropertyName(atomOf(name))) && originsOf(type, given, true)->putDirect(vm(), atomOf(name), lent(member)); }
static Maybe notingOrigin(JSValue object, JSString* name, Maybe found)
{
    if (JSValue member = found && isType(object) && !asType(object)->has(ImmutableType) ? asType(object)->lookup(name) : JSValue(); member && member != *found && !isLaidOutAs<PyMethodDecorator>(member) && !isForeignMember(member) && !isDataDescriptor(orNone(typeOf(object)->lookup(name))))
        noteOrigin(asType(object), name, *found, member);
    return found;
}
JSValue originOf(PyType* type, JSString* name, JSValue value)
{
    JSValue function = isMethod(value) && isType(as<PyMethod>(value)->self) && type->isSubtypeOf(asType(as<PyMethod>(value)->self)) ? as<PyMethod>(value)->function.get() : None;
    for (JSValue base : type->order()) {
        for (JSValue given : { value, function }) {
            JSObject* origins = given.isObject() ? originsOf(asType(base), given, false) : nullptr;
            JSValue own = orNone(asType(base)->dict()->get(name));
            if (JSValue member = isLaidOutAs<PyMethodDecorator>(own) && as<PyMethodDecorator>(own)->callable == given ? own : origins ? origins->getDirect(vm(), atomOf(name)) : JSValue(); member && isInstanceOf(member, ty().classmethod) == (given == function))
                return member;
        }
    }
    return { };
}

static Maybe ownAttribute(JSObject* object, JSString* name, unsigned& attributes, JSValue known = { })
{
    if (isSlot(typeOf(object)->lookup(name)))
        return getOptionalAttr(object, name);
    if (!typeOf(object)->hasDict())
        return JSValue();
    JSValue value = (isGuarded(object) ? TRY(accessorIn(instanceDict(object), name)) : JSValue()) ?: isType(object) ? asType(object)->dict()->get(name) : TRY(instanceAttr(object, name));
    if (value && !value.isGetterSetter() && !isListed(object, name, value))
        attributes |= PropertyAttribute::DontEnum;
    if (attributesIn(rulesOf(object), name) & isOwnMethod)
        return instanceDict(object)->find(name);
    return !value || value.isGetterSetter() || isStaticMember(value) ? assignedValueOf(value, true) : known ? known : notingOrigin(object, name, getOptionalAttr(object, name));
}

static bool appliesToProxy(JSValue descriptor, JSObject* proxy)
{
    TRY(descriptor && typeOf(descriptor)->tp_descr_get);
    PyType* owner = TRY_OR(return canBeSelf(proxy), descriptor.inherits<PyDescriptor>() ? as<PyDescriptor>(descriptor)->owner.get() : nullptr);
    return typeOf(descriptor)->has(MethodDescriptor) ? owner == ty().object ? !typeOf(proxy)->shownAs : isInstanceOf(proxy, owner == ty().list ? rt().arrayLike : owner) : as<PyDescriptor>(descriptor)->name == ID(__dict__) && canBeSelf(proxy);
}
JSValue reboundTo(JSObject* proxy, JSValue method)
{
    JSValue descriptor = TRY_OR(return method, descriptorBehind(method, unproxied(asObject(properType(proxy)))));
    if (isMethod(method))
        return !isBuiltin(descriptor) && !descriptor.inherits<PyDescriptor>() && (isType(proxy) || canBeSelf(proxy)) ? newMethod(descriptor, proxy) : method;
    if (JSString* name = as<PyDescriptor>(descriptor)->name; name == ID(__get__) ? takesSelf(proxy) : name == ID(__call__) && !isType(proxy))
        return newMethod(typeOf(proxy)->lookup(name), proxy);
    return appliesToProxy(descriptor, proxy) ? typeOf(descriptor)->tp_descr_get(descriptor, proxy, { }) : method;
}
static Maybe property(JSObject* object, PropertyName name, JSValue receiver, unsigned& attributes, bool mustBeOwn, bool needsValue)
{
    PyType* type = receiver == object ? typeOf(object) : metatypeFor(object, receiver);
    if (receiver != object && wrappedBy(receiver) == object)
        receiver = object;
    if (isExactView(object)) {
        if (mustBeOwn || inherits(object, name) || hasError())
            return hasError() ? Maybe() : JSValue();
        return !name.isSymbol() ? getOptionalAttr(object, strOf(name)) : protocolOf(type, name);
    }
    bool isPlain = type == ty().dict || type == ty().frozendict || type == ty().tuple;
    auto protocol = [&] { return isPlain || mustBeOwn ? JSValue() : type->involvesJS ? protocolOverriddenInJS(type, name) : protocolOf(type, name); };
    if (PropertySlot slot(receiver, PropertySlot::InternalMethodType::Get); name.isSymbol() && isTypeCell(object) && type->involvesJS && !mustBeOwn && std::ranges::none_of(asType(object)->order(), [&](JSValue base) { return isForeign(base) && peek(asObject(base), name); }))
        return prototypeFor(type)->getPropertySlot(global(), name, slot) ? TRY(checked(slot.getValue(global(), name))) : hasError() ? Maybe() : JSValue();
    if (name.isSymbol())
        return type->jsPrototype && type->jsPrototype->getDirect(vm(), name) ? JSValue() : protocol();
    if (Request* request = requestFor(object, name) ?: mustBeOwn ? requestForNames(object) : nullptr; request && (mustBeOwn || request->kind >= Request::Item))
        return attributes = attributesIn(rulesOf(object), strOf(name)) & ~(isDeleted | isOwnMethod), request->kind < Request::Item ? ownAttribute(object, strOf(name), attributes, request->error ? None : request->answer) : itemFor(*request, strOf(name));
    if (JSValue found = (isPlain && hasItems(type)) || (object->type() == PyInstanceType && !(mustBeOwn && (hasElements(type) || type->tp_call))) ? JSValue() : TRY(specialProperty(object, name, attributes, !mustBeOwn && receiver == object)))
        return found;
    JSString* text = strOf(name);
    attributes = mustBeOwn ? attributesIn(rulesOf(object), text) & ~(isDeleted | isOwnMethod) : 0;
    if (JSValue found = hasItems(type) ? TRY(item(object, text, needsValue)) : JSValue(); found || (isPlain && !isDunder(view(text))))
        return attributes |= type->mp_ass_subscript && (isAnyDict(object) || object->isStructureExtensible()) ? 0 : PropertyAttribute::ReadOnly | (!object->isStructureExtensible() || isFrozenDict(object) ? PropertyAttribute::DontDelete : PropertyAttribute::None), found;
    if (mustBeOwn || (isGuarded(object) && type->hasDict() && ((attributesIn(rulesOf(object), text) & isOwnMethod) || TRY(accessorIn(instanceDict(object), text)))))
        return ownAttribute(object, text, attributes);
    if (JSValue found = overridesAttribute(type, name) ? protocolOf(type, name) : JSValue())
        return found;
    JSValue descriptor = type->lookup(text);
    if (descriptor && (!isFunction(descriptor) || isPartOfCollections(descriptor)) && !(isTypeCell(object) && isMethodOfJS(descriptor)) && definition(type, text, name) != descriptor)
        return TRY(ownAttribute(object, text, attributes)) ?: protocolOverriddenInJS(type, name);
    auto isGeneric = [&] { return type->lookup(ID(__getattribute__)) == ty().object->lookup(ID(__getattribute__)); };
    if (descriptor && !needsValue && !isSlot(descriptor) && isGeneric())
        return None;
    if (descriptor && receiver != object && isForeign(receiver) && identityOf(receiver) != object && worksOnAnyObject(type) && isGeneric() && (isFunction(descriptor) ? !TRY(ownAttribute(object, text, attributes)) : isExactly(descriptor, ty().property)))
        return typeOf(descriptor)->tp_descr_get(descriptor, receiver, type) ?: swallow(ty().AttributeError) ? JSValue() : Maybe();
    // __getattr__ is for what is nowhere else.
    if ((type->tp_getattro == slotGetAttrHook || type->tp_getattro == moduleGetAttr) && !descriptor && !(isType(object) ? asType(object)->lookup(text) : TRY(ownAttribute(object, text, attributes)))) {
        if (name == names().then || name == names().toJSON || inherits(object, name) || hasError())
            return hasError() ? Maybe() : JSValue();
    }
    if (JSValue member = isType(object) ? asType(object)->lookup(text) : JSValue(); assignedValueOf(member, true) != member)
        return assignedValueOf(member, true);
    bool isInherited = (receiver = properType(receiver)) != object && isType(object) && (introduce(receiver), isType(receiver)) && asType(receiver)->isSubtypeOf(asType(object));
    JSValue own = isInherited ? asType(object)->lookup(text) : JSValue(), first = isInherited ? asType(receiver)->lookup(text) : JSValue();
    bool isOverridden = isInherited && (isFoundBeforePython(asObject(receiver), name) || (own != first && firstOfPython(receiver) != object));
    if (own && (isOverridden || (own != first && isForeignMember(orNone(first)))))
        return typeOf(own)->tp_descr_get ? TRY(typeOf(own)->tp_descr_get(own, { }, receiver) ?: noneIf(swallow(ty().AttributeError))) : own;
    if (isOverridden && descriptor)
        return typeOf(descriptor)->tp_descr_get ? TRY(typeOf(descriptor)->tp_descr_get(descriptor, receiver, type)) : descriptor;
    isInherited &= !isOverridden;
    SetForScope isAsking(rt().askedByJS, std::pair { isInherited ? receiver : object, JSValue(text) });
    JSValue found = receiver == object || identityOf(receiver) != object ? TRY(notingOrigin(object, text, getOptionalAttr(rt().askedByJS.first, text))) : getFor({ asObject(receiver), object, name, Request::Attribute }, receiver);
    TRY(found || !hasError() || swallow(ty().AttributeError));
    if (JSValue function = found && type->tp_call && isMethod(found) ? as<PyMethod>(found)->function.get() : None; isForeignMember(function) && functionOfForeignMethod(function) == orNone(peek(global()->functionPrototype(), name))) // call() of what it wraps
        return JSValue();
    return found ?: (type->tp_call && object->type() == PyInstanceType ? TRY(specialProperty(object, name, attributes)) : JSValue()) ?: protocol() ?: noneIf((descriptor && isExactly(descriptor, ty().property)) || (needsValue && isType(object) && asType(rt().askedByJS.first)->lookup(text) && !isForeignMember(asType(rt().askedByJS.first)->lookup(text))));
}

// Operators

// If the type of an operand overloads the operator, that is called. Otherwise, or if that declines, it does what it does in JavaScript.

static bool testsAnswers(CodeBlock* codeBlock) { return codeBlock->vm().builtinExecutables()->owns(codeBlock->source()) && !TRY_KEEPING_OR(return true, static_cast<FunctionExecutable*>(codeBlock->ownerExecutable())->tryGetEcmaNameConcurrently())->string().startsWith("performProxy"_s); }
OperatorSite operatorAt(CodeBlock* codeBlock, BytecodeIndex index)
{
    using enum Operator::Kind;
    using enum Operator::Use;
    auto instruction = codeBlock->instructions().at(index);
    bool isBuiltIn = codeBlock->unlinkedCodeBlock()->isBuiltinFunction(); // How those are written does not show, except in assert.equal().
    auto site = [&](OperatorSite site) { return !isBuiltIn ? site : site.isEquality() && site.right.isValid() && !site.left.isConstant() && !site.right.isConstant() ? (site.use = NeedsBoolean, site) : OperatorSite { }; };
    auto binary = [&](Operator::Kind kind, auto bytecode) { return site({ { kind, bytecode.m_operandTypes.isAssignment() ? Assigns : AsItIs }, bytecode.m_lhs, bytecode.m_rhs, bytecode.m_dst }); };
    auto unary = [&](Operator::Kind kind, auto bytecode) { return site({ { kind }, bytecode.m_operand, { }, bytecode.m_dst }); };
    auto comparison = [&](Operator::Kind kind, auto bytecode) { return site({ { kind }, bytecode.m_lhs, bytecode.m_rhs, bytecode.m_dst }); };
    auto test = [&](Operator::Kind kind) { return Operator { kind, !isBuiltIn || testsAnswers(codeBlock) ? NeedsBoolean : IsFlag }; };
    auto jump = [&](Operator::Kind kind, auto bytecode, bool ifTrue) { return site({ { kind, NeedsBoolean }, bytecode.m_lhs, bytecode.m_rhs, { }, bytecode.m_targetLabel, ifTrue }); };
    auto jumpByNull = [&](auto bytecode, bool ifTrue) { return site({ { bytecode.m_comesFromNeq ? NotEqual : Equal, NeedsBoolean }, bytecode.m_value, { }, { }, bytecode.m_targetLabel, ifTrue }); };
    switch (instruction->opcodeID()) {
#define CASE(Op, ...) case Op::opcodeID: { [[maybe_unused]] auto bytecode = instruction->as<Op>(); return __VA_ARGS__; }
#define BINARY(Op, kind) CASE(Op, binary(kind, bytecode))
#define RELATION(Name, name, kind) CASE(Op##Name, comparison(kind, bytecode)) CASE(OpJ##name, jump(kind, bytecode, true)) CASE(OpJn##name, jump(kind, bytecode, false))
    BINARY(OpAdd, Add) BINARY(OpSub, Subtract) BINARY(OpMul, Multiply) BINARY(OpDiv, Divide) BINARY(OpMod, Remainder) BINARY(OpPow, Power)
    BINARY(OpLshift, LeftShift) BINARY(OpRshift, RightShift) BINARY(OpBitand, And) BINARY(OpBitor, Or) BINARY(OpBitxor, Xor)
    RELATION(Less, less, Less) RELATION(Lesseq, lesseq, LessEq) RELATION(Greater, greater, Greater) RELATION(Greatereq, greatereq, GreaterEq)
    CASE(OpEq, comparison(Equal, bytecode)) CASE(OpNeq, comparison(NotEqual, bytecode))
    CASE(OpJeq, jump(bytecode.m_comesFromNeq ? NotEqual : Equal, bytecode, !bytecode.m_comesFromNeq)) CASE(OpJneq, jump(bytecode.m_comesFromNeq ? NotEqual : Equal, bytecode, bytecode.m_comesFromNeq))
    CASE(OpEqNull, unary(Equal, bytecode)) CASE(OpNeqNull, unary(NotEqual, bytecode)) CASE(OpJeqNull, jumpByNull(bytecode, !bytecode.m_comesFromNeq)) CASE(OpJneqNull, jumpByNull(bytecode, bytecode.m_comesFromNeq))
    CASE(OpNegate, unary(Negate, bytecode)) CASE(OpBitnot, unary(Invert, bytecode)) CASE(OpToNumber, unary(Plus, bytecode)) CASE(OpToNumeric, unary(ToNumeric, bytecode))
    CASE(OpInc, site({ { Increment }, bytecode.m_srcDst, { }, bytecode.m_srcDst })) CASE(OpDec, site({ { Decrement }, bytecode.m_srcDst, { }, bytecode.m_srcDst }))
    CASE(OpToPrimitive, site({ { Add } })) CASE(OpStrcat, { { Concatenate } }) CASE(OpToPropertyKeyOrNumber, site({ { ToKey }, bytecode.m_src, bytecode.m_base, bytecode.m_dst }))
    CASE(OpInById, site({ { Contains, NeedsBoolean }, bytecode.m_base, { }, bytecode.m_dst })) CASE(OpInByVal, site({ { Contains, NeedsBoolean }, bytecode.m_base, bytecode.m_property, bytecode.m_dst }))
    CASE(OpEnumeratorInByVal, site({ { Contains, NeedsBoolean }, bytecode.m_base, bytecode.m_propertyName, bytecode.m_dst }))
    CASE(OpJtrue, { test(Test), bytecode.m_condition, { }, { }, bytecode.m_targetLabel, true }) CASE(OpJfalse, { test(Test), bytecode.m_condition, { }, { }, bytecode.m_targetLabel, false })
    CASE(OpNot, { test(Not), bytecode.m_operand, { }, bytecode.m_dst }) CASE(OpIteratorNext, { { Test } })
#undef RELATION
#undef BINARY
    default: return { };
    }
}
Operator subscriptAt(CodeBlock* codeBlock, CodeOrigin origin)
{
    using enum Operator::Kind;
    auto* code = baselineCodeBlockForOriginAndBaselineCodeBlock(origin, codeBlock->baselineAlternative());
    auto instruction = TRY_KEEPING(code->isPython() || code->unlinkedCodeBlock()->isBuiltinFunction() ? nullptr : code)->instructions().at(origin.bytecodeIndex());
    auto byName = [&](Operator::Kind kind, unsigned name) { return Operator { name && code->identifier(name) == code->identifier(name - 1) ? kind : No }; };
    auto byValue = [&](Operator::Kind kind, VirtualRegister key) { return Operator { kind, key.isConstant() && code->constantSourceCodeRepresentation(key) == SourceCodeRepresentation::Other ? Operator::HasName : Operator::AsItIs }; };
    switch (instruction->opcodeID()) {
    CASE(OpGetById, byName(GetItem, bytecode.m_property)) CASE(OpGetByVal, byValue(GetItem, bytecode.m_property)) CASE(OpEnumeratorGetByVal, { GetItem, Operator::HasName })
    CASE(OpPutById, byName(SetItem, bytecode.m_property)) CASE(OpPutByVal, byValue(SetItem, bytecode.m_property)) CASE(OpEnumeratorPutByVal, { SetItem, Operator::HasName })
    CASE(OpDelByVal, { DeleteItem })
#undef CASE
    default: return { };
    }
}
static Operator subscriptOfCaller()
{
    CallFrame* frame = TRY_KEEPING(vm().topJSCallFrame());
    TRY_KEEPING(frame == vm().topCallFrame && (!rt().life.reentry || rt().life.reentry > static_cast<void*>(frame)));
    if (CodeBlock* code = frame->codeBlock())
        return code->isPython() ? Operator { } : subscriptAt(code, frame->codeOrigin());
    auto* callee = TRY_KEEPING(dynamicDowncast<JSFunction>(frame->jsCallee()));
    TRY_KEEPING(callee->isHostFunction() && callee->nativeFunction() == toTagged(overloader));
    return { Operator::from(frame->argument(0).asInt32()).kind, frame->argument(2).isString() ? Operator::HasName : Operator::AsItIs };
}

static PyType* originOf(PyType* type)
{
    while (type->slotsFollowDict)
        type = type->base;
    return type;
}
// What JavaScript has made as an instance or a subclass of a class of Python.
static bool mayBeHeir(JSObject* object) { return object->structure()->typeInfo().isBelowPython() && !ownerOfPrototype(object); }
static bool isHeir(JSObject* object) { return mayBeHeir(object) && derivesFromPython(object) && !peek(object, names().constructor); }
static PyType* typeAtHand(JSObject* object) { return mayBeForeignClass(object) && firstOfPython(object) && !isForeign(firstOfPython(object)) ? metatypeFor(firstOfPython(object), object) : typeIfKnown(object); }
bool isPlainlyFalse(const JSCell* cell)
{
    PyType* type = TRY_KEEPING(!isCompilationThread() && cell->structure()->typeInfo().isPythonObject() ? typeOf(const_cast<JSCell*>(cell)) : nullptr);
    return type->native && std::string_view(type->name()) == "numpy.bool" && isZeroForC(asObject(const_cast<JSCell*>(cell)));
}

static constexpr struct {
    BinarySlot Slots::* plain, Slots::* inPlace;
    JSValue (*ordinary)(JSGlobalObject*, JSValue, JSValue);
} binaryOperators[] = {
#define ENTRY(name, ordinary) { &Slots::nb_##name, &Slots::nb_inplace_##name, ordinary },
    { }, ENTRY(add, jsAdd) ENTRY(subtract, jsSub) ENTRY(multiply, jsMul) ENTRY(true_divide, jsDiv) ENTRY(remainder, jsRemainder) { nullptr, nullptr, jsPow },
    ENTRY(lshift, jsLShift) ENTRY(rshift, jsRShift) ENTRY(and, jsBitwiseAnd) ENTRY(or, jsBitwiseOr) ENTRY(xor, jsBitwiseXor)
#undef ENTRY
};
static std::array<JSString*, 3> namesOf(Operator op)
{
    switch (op.kind) {
    case op.Add: return { ID(__add__), ID(__radd__), ID(__iadd__) };
    case op.Subtract: return { ID(__sub__), ID(__rsub__), ID(__isub__) };
    case op.Multiply: return { ID(__mul__), ID(__rmul__), ID(__imul__) };
    case op.Divide: return { ID(__truediv__), ID(__rtruediv__), ID(__itruediv__) };
    case op.Remainder: return { ID(__mod__), ID(__rmod__), ID(__imod__) };
    case op.Power: return { ID(__pow__), ID(__rpow__), ID(__ipow__) };
    case op.LeftShift: return { ID(__lshift__), ID(__rlshift__), ID(__ilshift__) };
    case op.RightShift: return { ID(__rshift__), ID(__rrshift__), ID(__irshift__) };
    case op.And: return { ID(__and__), ID(__rand__), ID(__iand__) };
    case op.Or: return { ID(__or__), ID(__ror__), ID(__ior__) };
    case op.Xor: return { ID(__xor__), ID(__rxor__), ID(__ixor__) };
    case op.Negate: return { ID(__neg__) };
    case op.Invert: return { ID(__invert__) };
    case op.Plus: return { ID(__pos__) };
    case op.Increment: return { ID(__add__) };
    case op.Decrement: return { ID(__sub__) };
    case op.Test: case op.Not: return { ID(__bool__) };
    case op.GetItem: return { ID(__getitem__) };
    case op.SetItem: return { ID(__setitem__) };
    case op.DeleteItem: return { ID(__delitem__) };
    case op.Contains: return { ID(__contains__) };
    case op.Less: case op.Greater: return { ID(__lt__), ID(__gt__) };
    case op.LessEq: case op.GreaterEq: return { ID(__le__), ID(__ge__) };
    case op.Equal: case op.NotEqual: return { ID(__eq__), ID(__ne__) };
    default: return { ID(__add__), ID(__sub__) };
    }
}
static bool hasSlotFor(Operator op, PyType* type)
{
    switch (op.kind) {
    case op.Add: case op.Increment: return type->nb_add || type->nb_inplace_add || type->sq_concat || type->sq_inplace_concat;
    case op.Multiply: return type->nb_multiply || type->nb_inplace_multiply || type->sq_repeat || type->sq_inplace_repeat;
    case op.Power: return type->nb_power || type->nb_inplace_power;
    case op.Negate: return !!type->nb_negative;
    case op.Invert: return !!type->nb_invert;
    case op.Plus: return !!type->nb_positive;
    case op.Decrement: return !!type->nb_subtract;
    case op.ToNumeric: return type->nb_add || type->sq_concat || type->nb_subtract;
    case op.GetItem: return type->mp_subscript || type->sq_item;
    case op.SetItem: case op.DeleteItem: return type->mp_ass_subscript || type->sq_ass_item;
    case op.Contains: return !!type->sq_contains;
    case op.Test: case op.Not: return !!type->nb_bool;
    default: return op.kind <= op.Xor ? type->*binaryOperators[op.kind].plain || type->*binaryOperators[op.kind].inPlace : type->tp_richcompare && type->tp_richcompare != objectRichCompare;
    }
}
static bool hasMethodFor(Operator op, PyType* type) { return std::ranges::any_of(namesOf(op), [&](JSString* name) { return name && lookUpPastJS(type, name); }); }
static bool overloads(JSValue operand, Operator op)
{
    JSObject* object = TRY_KEEPING(operand.isObject() ? unproxied(asObject(operand)) : nullptr);
    return (!isForeign(object) || isHeir(object)) && (introduce(object), hasSlotFor(op, typeOf(object))) && (!typeOf(object)->involvesJS || hasMethodFor(op, typeOf(object)));
}
bool mayOverload(Operator op, JSValue left, JSValue right) // Makes no types.
{
    if (op.use == op.IsFlag)
        return left.isObject() && isPlainlyFalse(left.asCell());
    if (op.handlesResults())
        return op.kind == op.ToKey ? !left.isString() && !left.isSymbol() && !left.isNumber() && right.isObject() && asObject(right)->structure()->typeInfo().involvesPython() : left.isObject() || right.isObject();
    auto may = [&](JSValue value) -> bool { return value.isObject() && (!isForeign(value = unproxied(asObject(value))) || mayBeHeir(asObject(value))) && hasSlotFor(op, TRY_KEEPING_OR(return true, typeAtHand(asObject(value)))); };
    return op.kind == op.Contains ? !right.isSymbol() && !hasJSType(left, ProxyObjectType) && may(left) : may(left) || may(right);
}
static Truth truthOf(JSValue value) { return overloads(value, { Operator::Test }) ? isTrue(value) : hasError() ? Truth() : value.toBoolean(global()); }
static JSValue answerOfPython(Operator op, JSValue left, JSValue right, bool leftOverloads, bool rightOverloads)
{
    bool isInPlace = op.use == op.Assigns && leftOverloads;
    auto ask = [&](auto inPlace, auto plain, auto askBoth, auto... rest) -> JSValue {
        JSValue result = isInPlace && typeOf(left)->*inPlace ? (typeOf(left)->*inPlace)(left, right, rest...) : NotImplemented;
        if (result != NotImplemented || (leftOverloads && rightOverloads))
            return result == NotImplemented ? askBoth() : result;
        auto [self, other] = leftOverloads ? std::pair { left, right } : std::pair { right, left };
        auto slot = TRY_KEEPING_OR(return result, typeOf(self)->*plain);
        return other.isObject() && typeOf(other)->*plain == slot ? TRY(applySpecial(self, namesOf(op)[rightOverloads], { other })) ?: result : slot(left, right, rest...); // That slot would ask both.
    };
    switch (op.kind) {
    case op.Negate: return negative(left);
    case op.Invert: return invert(left);
    case op.Plus: return positive(left);
    case op.ToNumeric: return left;
    case op.Increment: case op.Decrement: return answerOfPython({ op.kind == op.Increment ? op.Add : op.Subtract }, left, pyInt(1), true, false);
    case op.Power: return ask(&Slots::nb_inplace_power, &Slots::nb_power, [&] { return tryPower(left, right); }, None);
    default:
        if (auto relation = static_cast<CompareOp>(op.kind - op.Less); op.kind >= op.Less)
            return !leftOverloads ? typeOf(right)->tp_richcompare(right, left, swapped(relation)) : rightOverloads ? tryCompare(left, right, relation) : typeOf(left)->tp_richcompare(left, right, relation);
    }
    auto& slots = binaryOperators[op.kind];
    JSValue result = ask(slots.inPlace, slots.plain, [&] { return tryBinary(left, right, slots.plain); });
    if (result != NotImplemented || (op.kind != op.Add && op.kind != op.Multiply))
        return result;
    PyType* type = typeOf(left);
    if (op.kind == op.Add)
        return leftOverloads ? tryConcat(left, right, isInPlace) : result;
    if (auto slot = isInPlace && type->sq_inplace_repeat ? type->sq_inplace_repeat : type->sq_repeat; slot && leftOverloads)
        return repeat(slot, left, right);
    return rightOverloads && typeOf(right)->sq_repeat ? repeat(typeOf(right)->sq_repeat, right, left) : result;
}
static bool isInterceptedView(JSCell* object) { return isTypedArrayType(object->type()) && as<JSArrayBufferView>(object)->isIntercepted(); }
static bool asksClass(Operator::Kind kind, JSValue base) // What derives from an instance keeps what it is given.
{
    TRY_KEEPING_OR(return true, isForeign(base));
    JSObject* object = asObject(base);
    TRY_KEEPING(isHeir(object) && !isJSArray(object) && isTypedArrayType(object->type()) == isInterceptedView(object));
    return (kind == Operator::GetItem || ((isForeign(firstOfPython(object)) || isType(object)) && object->isExtensible(global()))) && (isType(object) || hasMethodFor({ kind }, typeOf(object)));
}
static bool isAnsweredByJS(JSObject* heir, JSValue key, bool mustBeOwn)
{
    TRY_KEEPING(isForeign(heir) && !key.isObject());
    Identifier name = key.toPropertyKey(global());
    if (isTypedArrayType(heir->type()) && isCanonicalNumericIndexString(name.impl()))
        return !key.isNumber() && !parseIndex(name);
    return mustBeOwn ? !belongsToPython(heir) && peek(heir, name) : isFoundBeforePython(heir, name);
}
static bool meansTheSame(Operator::Kind kind, JSObject* base, JSValue key) { return key.isString() ? isExactAnyDict(base) || showsItems(base) : key.isUInt32() && kind != Operator::DeleteItem && showsItems(base); } // As a property.
static bool isRequested(JSValue base, JSValue key) { return rt().request && key.isString() && requestFor(base.asCell(), atomOf(asString(key))); }
static bool maySubscript(Operator::Kind kind, JSValue base, JSValue key)
{
    if (!base.isObject() || !asksClass(kind, base) || meansTheSame(kind, asObject(base), key) || isRequested(base, key) || (kind != Operator::GetItem && !isForeign(base) && !isTuple(base) && !asObject(base)->isStructureExtensible()))
        return false;
    return hasMethodFor({ kind }, typeOf(base)) || (kind == Operator::GetItem && isType(base) && !key.isString() && !key.isSymbol() && (base == ty().type || asType(base)->lookup(ID(__class_getitem__))));
}
static Maybe subscripted(Operator::Kind kind, JSValue base, JSValue key, JSValue value = { }) // These decline by the errors that the data model has for keys.
{
    FromJS scope;
    bool isMapping = TRY(!hasError()) && hasItems(typeOf(base));
    JSValue other = isMapping ? otherSpellingOf(key) : JSValue();
    auto lacksState = [&] { return isForeign(base) && swallow(ty().AttributeError); }; // Nobody has initialized it.
    auto ifDeclined = [&](JSValue answer = { }) { return swallow(ty().LookupError) || swallow(ty().TypeError) || lacksState() ? answer : Maybe(); };
    if (kind == Operator::Contains)
        return pyBool(TRY_OR(return ifDeclined(), hasItem(base, key)) || (other && TRY_OR(return ifDeclined(False), hasItem(base, other))));
    if (other && (key.isString() || isAnyDict(base) || kind == Operator::SetItem))
        key = TRY_OR(return lacksState() ? JSValue() : Maybe(), existingKey(asObject(base), key)) ?: key;
    if (kind == Operator::GetItem)
        return TRY(STARTED(TRY_OR(return !isMapping && !isStr(key) && typeOf(key)->mp_length && errorMatches(ty().LookupError) ? Maybe() : ifDeclined(), itemOf(base, key))));
    if (kind == Operator::DeleteItem)
        return removeItem(base, key) ? True : ifDeclined(!isMapping && key.isUInt32() && errorMatches(ty().LookupError) ? True : JSValue());
    if (putItem(base, key, value))
        return value;
    if (lacksState())
        return JSValue();
    TRY((isMapping || key.isString() || key.isUInt32()) && (errorMatches(ty().TypeError) || errorMatches(ty().IndexError)));
    PyException* error = takeError();
    bool isAboutKey = hasMethodFor({ Operator::GetItem }, typeOf(base)) && !itemOf(base, key) && (errorMatches(ty().TypeError) || errorMatches(ty().IndexError));
    return isTerminating() ? Maybe() : (clearError(), isAboutKey) ? JSValue() : (restoreError(error), Maybe());
}
static JSValue accessProperty(JSGlobalObject* realm, Operator::Kind kind, JSValue base, JSValue key, JSValue value, bool isStrict)
{
    auto index = key.tryGetAsUint32Index();
    Identifier name = index ? Identifier() : key.toPropertyKey(realm);
    TRY_KEEPING(!hasError());
    if (kind == Operator::GetItem)
        return index ? base.get(realm, *index) : base.get(realm, name);
    if (PutPropertySlot slot(base, isStrict); kind == Operator::SetItem)
        return jsBoolean(index ? base.putByIndex(realm, *index, value, isStrict) : base.put(realm, name, value, slot));
    bool isGone = index ? asObject(base)->deleteProperty(realm, *index) : JSCell::deleteProperty(base.asCell(), realm, name);
    if (auto scope = DECLARE_THROW_SCOPE(vm()); !isGone && isStrict && !scope.exception())
        throwTypeError(realm, scope, UnableToDeletePropertyError);
    return jsBoolean(isGone);
}
std::optional<JSValue> subscriptHereSlow(Operator::Kind kind, JSValue base, JSValue& key, JSValue value, bool isStrict)
{
    GoingByResults goingByResults;
    TRY_KEEPING(rt().seesJavaScript);
    bool isUpToPython = maySubscript(kind, base, key) && subscriptOfCaller().kind == kind && !isAnsweredByJS(asObject(base), key, kind == Operator::DeleteItem);
    if (isUpToPython) {
        auto index = key.isString() ? parseIndex(key.toPropertyKey(global())) : key.tryGetAsUint32Index();
        if (Maybe result = subscripted(kind, base, index ? pyInt(*index) : key.isNumber() ? jsNumber(key.asNumber()) : key, value); !result || *result)
            return result.value_or(JSValue());
    }
    TRY_KEEPING(isUpToPython || key.isObject());
    EntryFromOutside isNoSubscript;
    JSGlobalObject* realm = vm().topJSCallFrame() ? vm().topCallFrame->lexicalGlobalObject(vm()) : global();
    key = key.toPropertyKeyValue(realm);
    return hasError() ? JSValue() : isUpToPython ? std::optional(accessProperty(realm, kind, base, key, value, isStrict)) : std::nullopt;
}
// For what arrives as the name of a property.
static JSValue noElement() { return vm().smallStrings.sentinelString(); }
static NEVER_INLINE Maybe subscriptedByCaller(Operator::Kind kind, JSObject* object, PropertyName name, bool isIndex, JSValue value = { })
{
    GoingByResults goingByResults;
    Operator op = name.isSymbol() ? Operator { } : subscriptOfCaller();
    JSObject* overlay = overlayOf(object);
    if (op.kind != kind || name == names().underscoreProto || (overlay && peek(overlay, name)) || (isGuarded(object) && (hasItems(typeOf(object)) || hasInstanceAttr(object, strOf(name)))))
        return JSValue();
    auto index = isForeign(object) || (isIndex && op.use != op.HasName) ? parseIndex(name) : std::nullopt;
    JSValue key = index ? pyInt(*index) : strOf(name);
    if (index && isType(object) && asType(object)->lookup(strOf(name)))
        return JSValue();
    bool isElement = kind == op.GetItem && !key.isString() && !isType(object) && !hasItems(typeOf(object)) && !isStr(object) && !isTypedArrayType(object->type()); // The property asks the same.
    if (!maySubscript(kind, object, key) || (isElement && (isForeign(object) || isList(object) || isTuple(object))))
        return JSValue();
    return TRY_KEEPING(subscripted(kind, object, key, value)) ?: isElement ? noElement() : JSValue();
}

// The terms of a concatenation are primitives. From the first one that overloads, they hold the sum.
JSValue sumIn(JSValue term) { return hasJSType(term, InternalFieldTupleType) ? as<InternalFieldTuple>(term)->getInternalField(0) : JSValue(); }
static JSValue sumOf(std::span<const JSValue> terms)
{
    if (terms[0].isObject() && as<InternalFieldTuple>(terms[0])->getInternalField(1).isTrue())
        return sumIn(terms[0]);
    if (auto last = std::ranges::find_if(terms | std::views::reverse, &JSValue::isObject); last != terms.rend())
        return sumIn(*last);
    JSValue text = emptyStr();
    for (JSValue term : terms)
        text = TRY_KEEPING(jsAdd(vm().topCallFrame->lexicalGlobalObject(vm()), text, term));
    return text;
}
static unsigned placeOf(unsigned term) { return Term::earlier(term) + (term == Term::AfterEmptyString); }
static bool joinsSum(std::span<const JSValue> terms, unsigned term) { return mayOverload({ Operator::Add }, terms[placeOf(term)], None) || std::ranges::count_if(terms, &JSValue::isObject) > terms[placeOf(term)].isObject(); }
static JSValue convertedTerm(std::span<const JSValue> terms, unsigned term)
{
    unsigned place = placeOf(term);
    if (!joinsSum(terms, term))
        return terms[place].toPrimitive(vm().topCallFrame->lexicalGlobalObject(vm()));
    bool isAssignedTo = Term::isAssignedTo(term);
    JSValue sum = isAssignedTo ? operate({ Operator::Add, Operator::Assigns }, terms[0], TRY_KEEPING(sumOf(terms.subspan(1)))) : place ? sumOf(terms.first(place)) : terms[place++];
    while (!isAssignedTo && place < terms.size() && !hasError())
        sum = operate({ Operator::Add }, sum, terms[place++]);
    return hasError() ? nullptr : InternalFieldTuple::create(vm(), global()->internalFieldTupleStructure(), sum, jsBoolean(isAssignedTo));
}
static std::span<const JSValue> valuesIn(const MarkedArgumentBuffer& buffer) { return { std::bit_cast<const JSValue*>(buffer.data()), buffer.size() }; }
static Maybe overloaded(Operator op, JSValue left, JSValue right)
{
    if (op.kind == op.ToTerm || op.kind == op.Concatenate) {
        MarkedArgumentBuffer terms;
        for (unsigned i = 0; i < asArray(left)->length(); ++i)
            terms.appendWithCrashOnOverflow(asArray(left)->getDirectIndex(global(), i));
        return TRY_KEEPING(op.kind == op.ToTerm ? convertedTerm(valuesIn(terms), right.asUInt32()) : sumOf(valuesIn(terms)));
    }
    if (op.use == op.IsFlag)
        return pyBool(op.kind == op.Not);
    FromJS scope;
    if (op.kind == op.ToKey)
        return maySubscript(op.GetItem, right, left) ? left : JSValue();
    if (TRY(!hasError()) && op.kind >= op.Test)
        return pyBool(TRY(truthOf(left)) == (op.kind == op.Test));
    bool leftOverloads = overloads(left, op), rightOverloads = op.kind != op.Contains && overloads(right, op);
    if (TRY(!hasError()) && !leftOverloads && !rightOverloads)
        return JSValue();
    if (op.kind == op.Contains)
        return isRequested(left, right) ? JSValue() : subscripted(op.kind, left, right);
    if (JSValue& other = leftOverloads ? right : left; op.isEquality() && other.isUndefined())
        other = jsNull(); // Compilers write one for the other.
    uint64_t firstBirth = rt().birthCount;
    JSValue result = TRY(unlessDeferred(answerOfPython(op, left, right, leftOverloads, rightOverloads)));
    if (result == NotImplemented && !rightOverloads && overloads(right, op))
        result = TRY(unlessDeferred(answerOfPython(op, left, right, false, true)));
    return result == NotImplemented ? JSValue() : op.use == op.NeedsBoolean ? pyBool(TRY(truthOf(result))) : TRY(startIfNewCoroutine(result, firstBirth));
}
static void didMeetOverload() { DFG::ExitProfile::add(vm().topCallFrame->codeBlock(), DFG::FrequentExitSite(vm().topCallFrame->bytecodeIndex(), PyOverload, ExitFromDFG, ExitFromNotInlined)); }
std::optional<JSValue> overloadedHereSlow(JSValue left, JSValue right)
{
    CodeBlock* codeBlock = vm().topCallFrame->codeBlock();
    TRY_KEEPING(rt().seesJavaScript && !JITCode::isOptimizingJIT(codeBlock->jitType())); // That has checked.
    BytecodeIndex index = vm().topCallFrame->bytecodeIndex();
    Operator op = operatorAt(codeBlock, index);
    TRY_KEEPING(op.kind && mayOverload(op, left, right));
    didMeetOverload();
    Maybe result = codeBlock->instructions().at(index)->is<OpIteratorNext>() ? pyBool(left.toBoolean(global())) : overloaded(op, left, right);
    return !result ? JSValue() : *result ? result : std::nullopt;
}
std::optional<JSValue> overloadedHereSlow(JSValue base, UniquedStringImpl* key) { return !key->isSymbol() && mayOverload({ Operator::Contains }, base, None) ? overloadedHereSlow(base, strOf(key)) : std::nullopt; }
std::optional<JSValue> termHere(const OpToPrimitive& bytecode)
{
    GoingByResults goingByResults;
    CallFrame* frame = vm().topCallFrame;
    TRY_KEEPING(rt().seesJavaScript && !frame->codeBlock()->unlinkedCodeBlock()->isBuiltinFunction());
    MarkedArgumentBuffer terms;
    forEachTerm(bytecode, [&](VirtualRegister term) { terms.appendWithCrashOnOverflow(term.isValid() ? frame->r(term).jsValue() : emptyStr()); });
    return TRY_KEEPING(joinsSum(valuesIn(terms), bytecode.m_term)), didMeetOverload(), convertedTerm(valuesIn(terms), bytecode.m_term);
}
std::optional<JSValue> sumHere(Register* first, int count)
{
    GoingByResults goingByResults;
    Register* last = std::find_if(first - count + 1, first, [](Register& term) { return term.jsValue().isObject(); });
    return TRY_KEEPING(last->jsValue().isObject()), didMeetOverload(), sumOf(std::array { first->jsValue(), last->jsValue() });
}
JSValue operate(Operator op, JSValue left, JSValue right)
{
    if (JSValue result = rt().seesJavaScript && mayOverload(op, left, right) ? TRY_KEEPING(overloaded(op, left, right)) : JSValue())
        return result;
    JSGlobalObject* realm = op.kind >= op.Test ? global() : vm().topCallFrame->lexicalGlobalObject(vm());
    switch (op.kind) {
    case op.Negate: return jsNegate(realm, left);
    case op.Invert: return jsBitwiseNot(realm, left);
    case op.Increment: return jsInc(realm, left);
    case op.Decrement: return jsDec(realm, left);
    case op.ToNumeric: return left.toNumeric(realm);
    case op.Plus: return jsNumber(left.toNumber(realm));
    case op.Contains: return jsBoolean(CommonSlowPaths::opInByVal(realm, left, right));
    case op.ToKey: return left.isNumber() ? left : left.toPropertyKeyValue(realm);
    case op.Less: return jsBoolean(jsLess<true>(realm, left, right));
    case op.LessEq: return jsBoolean(jsLessEq<true>(realm, left, right));
    case op.Greater: return jsBoolean(jsLess<false>(realm, right, left));
    case op.GreaterEq: return jsBoolean(jsLessEq<false>(realm, right, left));
    case op.Equal: case op.NotEqual: return jsBoolean(JSValue::equal(realm, left, right) == (op.kind == op.Equal));
    case op.Test: case op.Not: return jsBoolean(left.toBoolean(realm) == (op.kind == op.Test));
    default: return binaryOperators[op.kind].ordinary(realm, left, right);
    }
}
bool isUpToOverloader(Operator op, JSValue left, JSValue right)
{
    TRY_KEEPING(rt().seesJavaScript);
    if (!op.kind) // A decorator, or the end of a class.
        return op.use ? decoratesLikePython(left) : derivesFromPython(left);
    if (op.kind < op.ToKey || op.kind > op.DeleteItem)
        return mayOverload(op, left, right);
    JSObject* base = TRY_KEEPING(left.isObject() && !right.isSymbol() ? unproxied(asObject(left)) : nullptr);
    if (isForeign(base) || op.kind == op.ToKey)
        return !isForeign(base) ? mayOverload(op, right, left) : mayBeHeir(base);
    return !meansTheSame(op.kind, base, right) && (hasSlotFor(op, typeOf(base)) || (op.kind == op.GetItem && isTypeCell(base)));
}
static JSValue subscript(JSGlobalObject* realm, Operator::Kind kind, JSValue base, JSValue key, JSValue value, bool isStrict)
{
    auto result = kind == Operator::DeleteItem ? deleteHere(vm(), base, key, isStrict) : key.tryGetAsUint32Index() ? std::nullopt : subscriptHere(vm(), kind, base, key, value, isStrict);
    return result ? *result : accessProperty(realm, kind, base, key, value, isStrict);
}
JSC_DEFINE_HOST_FUNCTION(overloader, (JSGlobalObject* realm, CallFrame* frame))
{
    int bits = frame->argument(0).asInt32();
    Operator op = Operator::from(bits);
    JSValue left = frame->argument(1), right = frame->argument(2);
    if (!op.kind)
        return FromJS(), JSValue::encode(op.use ? lent(asDecorator(left)) : noneIf(didDefineClass(asObject(left))));
    return JSValue::encode(op.kind == op.ToKey ? operate(op, right, left) : op.kind < op.GetItem || op.kind > op.DeleteItem ? operate(op, left, right) : subscript(realm, op.kind, left, right, frame->argument(3), bits >> 16));
}

// What the structure tells

using Sight = decltype(Runtime::foreign)::Sight;
static Maybe inherited(PyPrototype*, PropertyName, JSValue receiver, bool mustBeOwn, bool needsValue);
static Sight lookAbove(JSObject* object, PropertyName name)
{
    bool isHidden = false;
    for (JSObject* above = object; (above = above->getPrototypeDirect().getObject());) {
        isHidden |= !!peek(above, name);
        PyType* owner = TRY_OR(continue, ownerOfPrototype(above));
        TRY(name.isSymbol() || !definition(owner, strOf(name), name));
        if (JSValue found = *inherited(as<PyPrototype>(above), name, object, false, true))
            return { .kind = isHidden ? Sight::Unknown : Sight::Constant, .value = found };
    }
    return { .kind = Sight::Nothing };
}
static Sight lookAtClass(PyType* type, PropertyName name)
{
    TRY(type->metatype == ty().type && !type->involvesJS && std::ranges::none_of(type->order(), [](PyType* base) { return overlayOf(base) || isGuarded(base); }, asType));
    if (name.isSymbol() || name == names().prototype)
        return { .kind = name.isSymbol() ? protocolOf(ty().type, name) ? Sight::Unknown : Sight::Nothing : Sight::Constant, .value = prototypeFor(type) };
    JSValue found = TRY(name != names().name && name != names().length && !overridesAttribute(ty().type, name) && !ty().type->lookup(strOf(name)) ? type->lookup(strOf(name)) : JSValue());
    TRY(!typeOf(found)->tp_descr_get || isFunction(found) || isExactly(found, ty().staticmethod));
    return { .kind = Sight::Constant, .value = isExactly(found, ty().staticmethod) ? as<PyMethodDecorator>(found)->callable : found };
}
static Sight lookAt(JSObject* object, PropertyName name)
{
    PyType* type = typeOf(object);
    TRY(!type->involvesJS && !isGuarded(object) && !isTypedArrayType(object->type()) && object->type() != ErrorInstanceType && watchForJS(object, name));
    if (isTypeCell(object))
        return lookAtClass(asType(object), name);
    TRY(object->getPrototypeDirect() == prototypeOfInstances(type, object->type(), object->classInfo()));
    JSString* text = name.isSymbol() ? nullptr : strOf(name);
    JSValue descriptor = text ? type->lookup(text) : JSValue();
    if (text) {
        bool isSpecial = (object->type() != PyInstanceType || type->tp_call) && (name == names().length || name == names().name || name == names().prototype);
        bool hasHook = type->tp_getattro == slotGetAttrHook && type->lookup(ID(__getattribute__)) == ty().object->lookup(ID(__getattribute__));
        TRY(!isSpecial && !hasItems(type) && (hasHook || type->tp_getattro == genericGetAttr) && !overridesAttribute(type, name) && !(type->hasDict() && hasMaterializedDict(object)));
        unsigned attributes;
        if (PropertyOffset offset = object->structure()->get(vm(), name, attributes); isValidOffset(offset)) {
            TRY(attributes ? isSlot(descriptor) && as<PyMemberDescriptor>(descriptor)->key() == name && isInstanceOf(object, as<PyDescriptor>(descriptor)->owner) : !descriptor || !isDataDescriptor(descriptor));
            return { .kind = Sight::Own, .offset = offset };
        }
        if (type == ty().tuple && !isDunder(view(text)))
            return { .kind = Sight::Nothing };
        if (descriptor && (!isFunction(descriptor) || isPartOfCollections(descriptor)) && definition(type, text, name) != descriptor)
            return lookAbove(object, name);
        TRY(!hasHook || (descriptor && !isDataDescriptor(descriptor)));
    }
    if (unsigned attributes; !descriptor) {
        JSValue protocol = *property(object, name, object, attributes, false, true);
        return protocol ? Sight { .kind = Sight::Constant, .value = protocol } : lookAbove(object, name);
    }
    PyType* kind = typeOf(descriptor);
    if (!kind->tp_descr_get || kind == ty().staticmethod)
        return { .kind = Sight::Constant, .value = kind->tp_descr_get ? as<PyMethodDecorator>(descriptor)->callable : descriptor };
    if (kind == ty().function || (kind == ty().method_descriptor && isInstanceOf(object, as<PyDescriptor>(descriptor)->owner)))
        return { .kind = Sight::Method, .value = descriptor };
    return { .kind = kind == ty().property && !protocolOf(type, name) ? Sight::Getter : Sight::Unknown, .value = descriptor };
}
static ALWAYS_INLINE Sight& placeOfSight(JSCell* object, PropertyName name) { return rt().foreign.sights[((object->structureID().bits() ^ std::bit_cast<uintptr_t>(name.uid())) >> 4) % std::size(rt().foreign.sights)]; }
static ALWAYS_INLINE Sight* knownSight(JSCell* object, PropertyName name)
{
    Sight& sight = placeOfSight(object, name);
    return sight.structureID == object->structureID() && sight.name == name.uid() ? &sight : nullptr;
}
static Sight& sightOf(JSObject* object, PropertyName name)
{
    if (Sight* known = knownSight(object, name))
        return *known;
    DeferGCForAWhile deferGC(vm());
    PoolScope scope;
    Sight sight = overlayOf(object) || name.isPrivateName() || isCanonicalNumericIndexString(name.uid()) || hasError() ? Sight { } : lookAt(object, name);
    if (sight.kind && !rt().guarantorOfBoundary->ownCell) // Looking has made lazy properties.
        return sightOf(object, name);
    sight.structureID = object->structureID(), sight.name = name.uid();
    identifierToJSValue(vm(), Identifier::fromUid(vm(), name.uid())); // Keeps the name until the next collection.
    return placeOfSight(object, name) = sight;
}

PY_STATIC(holders)
void forgetSights() { std::ranges::fill(rt().foreign.sights, Sight { }), holders() = JSValue(); }
static CachedAccess cachedAccess(JSObject* holder, PropertyOffset offset, unsigned attributes) { return { holder, offset, attributes, rt().guarantorOfBoundary->ownCell->isValid.inflate() }; }
static CachedAccess holdForCache(JSObject* object, PropertyName name, JSValue value)
{
    auto* all = as<JSWeakMap>(holders() ?: holders() = JSWeakMap::create(vm(), global()->weakMapStructure()));
    JSObject* type = isTypeCell(object) ? prototypeFor(asType(object)) : typeOf(object);
    if (!all->has(type))
        all->set(vm(), type, constructEmptyObject(vm(), global()->nullPrototypeObjectStructure()));
    unsigned attributes = value.isGetterSetter() * static_cast<unsigned>(PropertyAttribute::Accessor);
    JSValue holder = asObject(all->get(type))->getDirect(vm(), name);
    if (!holder) {
        asObject(all->get(type))->putDirect(vm(), name, holder = constructEmptyObject(vm(), JSFinalObject::createStructure(vm(), global(), jsNull(), 1)));
        attributes ? asObject(holder)->putDirectNonIndexAccessorWithoutTransition(vm(), name, as<GetterSetter>(value), attributes) : asObject(holder)->putDirectWithoutTransition(vm(), name, lent(value));
    }
    ASSERT(asObject(holder)->getDirect(0) == value || value.isString());
    return cachedAccess(asObject(holder), 0, attributes);
}
static ALWAYS_INLINE DictTable* tableOfNames(JSObject* object) { return object->structure() == rt().dictStructure && !as<PyDict>(object)->absentCells && as<PyDict>(object)->table->hasOnlyStringKeys && rt().hashSeed ? as<PyDict>(object)->table : nullptr; }
JSC_DEFINE_CUSTOM_GETTER(getFromDict, (JSGlobalObject* global, EncodedJSValue thisValue, PropertyName name))
{
    JSObject* object = asObject(JSValue::decode(thisValue));
    DictTable* table = tableOfNames(object);
    DictEntry* entry = table ? entryOfName(table, name.uid()) : nullptr;
    return JSValue::encode(entry ? lent(entry->value) : object->get(global, name));
}
static bool isAbsentForGood(JSObject* object, PropertyName name, JSObject* upTo = nullptr)
{
    while ((object = object->getPrototypeDirect().getObject()) != upTo)
        TRY(object && !peek(object, name) && (ownerOfPrototype(object) || object->structure()->propertyAccessesAreCacheableForAbsence()));
    return true;
}
static bool isOnlyCalled(CodeBlock* codeBlock, BytecodeIndex index)
{
    auto instruction = codeBlock->instructions().at(index);
    TRY(instruction->is<OpGetById>());
    auto get = instruction->as<OpGetById>();
    for (bool isInvolved = false; !isInvolved;) {
        instruction = instruction.next();
        TRY(instruction.offset() < codeBlock->instructions().size());
        for (Checkpoint i = 0; i < instruction->numberOfCheckpoints(); ++i) {
            auto notice = [&](VirtualRegister reg) { isInvolved |= reg == get.m_dst || reg == get.m_base; };
            computeUsesForBytecodeIndex(codeBlock, instruction.ptr(), i, notice), computeDefsForBytecodeIndex(codeBlock, instruction.ptr(), i, notice);
        }
    }
    auto fits = [&]<typename Call> { return instruction->is<Call>() && instruction->as<Call>().m_callee == get.m_dst && virtualRegisterForArgumentIncludingThis(0, -instruction->as<Call>().m_argv) == get.m_base; };
    return fits.operator()<OpCall>() || fits.operator()<OpCallIgnoreResult>() || fits.operator()<OpTailCall>();
}
std::optional<CachedAccess> planToCacheGet(CodeBlock* codeBlock, CodeOrigin origin, JSObject* object, PropertyName name, const PropertySlot& slot)
{
    DeferGCForAWhile deferGC(vm());
    PoolScope scope;
    if (tableOfNames(object) && !name.isSymbol()) {
        auto result = (TRY(watchForJS(object, name)), holdForCache(object, name, intern(strOf(name))));
        return result.isInDict = true, result;
    }
    TRY(!hasSlotFor({ Operator::GetItem }, typeOf(object)) || !subscriptAt(codeBlock, origin).kind || name.isSymbol() || !maySubscript(Operator::GetItem, object, emptyStr()));
    switch (Sight sight = sightOf(object, name); sight.kind) {
    case Sight::Own: return cachedAccess(nullptr, sight.offset, 0);
    case Sight::Constant: return holdForCache(object, name, sight.value);
    case Sight::Method: return TRY(isOnlyCalled(baselineCodeBlockForOriginAndBaselineCodeBlock(origin, codeBlock->baselineAlternative()), origin.bytecodeIndex())), holdForCache(object, name, formOf(sight.value));
    case Sight::Getter: return holdForCache(object, name, formOf(sight.value));
    case Sight::Nothing:
        if (slot.isUnset())
            return TRY(isAbsentForGood(object, name)), holdForCache(object, name, None);
        if (unsigned attributes; isForeign(slot.slotBase()) && isAbsentForGood(object, name, slot.slotBase())) {
            Structure* structure = slot.slotBase()->structure();
            PropertyOffset offset = structure->get(vm(), name, attributes);
            TRY(isValidOffset(offset) && !structure->isDictionary() && structure->propertyAccessesAreCacheable() && !structure->typeInfo().getOwnPropertySlotIsImpure() && !(attributes & PropertyAttribute::CustomAccessorOrValue));
            return cachedAccess(slot.slotBase(), offset, attributes);
        }
        [[fallthrough]];
    default: return { };
    }
}
std::optional<CachedAccess> planToCachePut(JSObject* object, PropertyName name)
{
    Sight* sight = TRY(knownSight(object, name));
    return TRY(sight->isReplaceable), cachedAccess(nullptr, sight->offset, 0);
}

static bool fill(PropertySlot& slot, JSObject* object, Maybe value, unsigned attributes = 0)
{
    slot.disableCaching();
    slot.setIsTaintedByOpaqueObject();
    TRY(value && *value);
    value->isGetterSetter() ? slot.setGetterSlot(object, (attributes & ~PropertyAttribute::ReadOnly) | PropertyAttribute::Accessor, as<GetterSetter>(*value)) : slot.setValue(object, attributes, lent(*value));
    return true;
}
static bool isOwn(PropertySlot& slot) { return slot.internalMethodType() == PropertySlot::InternalMethodType::GetOwnProperty; }
static bool needsValue(PropertySlot& slot) { return slot.internalMethodType() != PropertySlot::InternalMethodType::HasProperty; }
static bool isIndexed(JSCell* object) { return isList(object) || isTuple(object) || (!hasItems(typeOf(object)) && (typeOf(object)->mp_subscript || typeOf(object)->sq_item) && (!typeOf(object)->involvesJS || definition(typeOf(object), ID(__getitem__), names().emptyIdentifier))); }
static Maybe distantIndex(JSObject* object, PropertyName name) // Beyond those of arrays.
{
    double index = isCanonicalNumericIndexString(name.uid()) && hasElements(typeOf(object)) && isIndexed(object) ? jsToNumber(name.uid()) : 0;
    return index > MAX_ARRAY_INDEX && isSafeInteger(index) && index < TRY(length(object)) ? pyInt(static_cast<ssize>(index)) : JSValue();
}
static JSValue targetOf(JSValue receiver) { return receiver.isObject() && receiver != rt().objectAskedByPython ? unproxied(asObject(receiver)) : receiver; }
static JSObject* heirOf(JSObject* holder, JSValue receiver) { return receiver.isObject() && mayBeHeir(asObject(receiver)) && receiver != rt().objectAskedByPython && firstOfPython(receiver) == holder ? asObject(receiver) : nullptr; }
static const MethodTable* nativeMethods(JSCell* object, PropertyName name)
{
    if (object->type() == DerivedArrayType)
        return name == names().length || parseIndex(name) ? &JSArray::info()->methodTable : nullptr;
    return isTypedArrayType(object->type()) && isCanonicalNumericIndexString(name.uid()) ? &object->classInfo()->parentClass->methodTable : nullptr;
}
#define FORWARD_IF_ARRAY(method, ...) \
    if (object->type() == DerivedArrayType || isTypedArrayType(object->type())) \
        return (object->type() == DerivedArrayType ? JSArray::info() : object->classInfo()->parentClass)->methodTable.method(object, global, __VA_ARGS__);
#define FORWARD_IF_NATIVE(method, ...) \
    if (auto* methods = nativeMethods(object, name)) \
        return methods->method(object, global, name, __VA_ARGS__);

bool meansAttribute(JSObject* object, JSString* text, bool isStore)
{
    PyType* type = typeOf(object);
    PropertyName name = atomOf(text);
    TRY(!isCanonicalNumericIndexString(name.uid()) && name != names().underscoreProto && !overridesAttribute(type, name) && !(name == names().length && (hasElements(type) || isStr(object))) && !(name == names().prototype && type->tp_call));
    if (isStore || hasInstanceAttr(object, text))
        return true;
    if (JSValue descriptor = type->lookup(text))
        return type == ty().tuple ? isDunder(view(text)) : (isFunction(descriptor) && !isPartOfCollections(descriptor)) || isForeignMember(descriptor) || definition(type, text, name) == descriptor;
    JSObject* prototype = object->getPrototypeDirect().getObject();
    return type->involvesJS || (name != names().constructor && !protocolOf(type, name) && !(prototype && canBeFound(prototype, name)));
}
JSValue getFor(const Request& request, JSValue receiver)
{
    SetForScope isTaken(rt().request, nullptr);
    JSObject* object = request.target;
    JSString* name = intern(strOf(request.name));
    if (request.kind >= Request::Item)
        return TRY(itemFor(request, name));
    PyType* type = typeOf(object);
    JSValue descriptor = noted(type->lookup(name));
    bool hasHook = request.kind == Request::Attribute && type->tp_getattro != genericGetAttr;
    if (hasHook && (receiver == object || type->lookup(ID(__getattribute__)) != ty().object->lookup(ID(__getattribute__)) || !canBeSelf(asObject(receiver))))
        return getAttr(object, name);
    bool applies = receiver != object && appliesToProxy(descriptor, asObject(receiver)) && (request.kind == Request::SpecialMethod || isDataDescriptor(descriptor) || !hasInstanceAttr(object, name));
    JSValue result = applies ? typeOf(descriptor)->tp_descr_get(descriptor, receiver, type) : request.kind == Request::SpecialMethod ? TRY(lookupSpecial(object, name)) : genericGetAttrWithDict(object, name, nullptr, true);
    JSValue hook = !result && hasHook ? type->lookup(ID(__getattr__)) : JSValue();
    return hook && (!hasError() || swallow(ty().AttributeError)) ? applyTo(hook, receiver, { name }) : result;
}
bool setFor(Request& request, JSValue receiver, JSValue value)
{
    SetForScope isTaken(rt().request, nullptr);
    JSObject* object = request.target;
    JSString* name = intern(strOf(request.name));
    request.answer = { }, request.error.clear();
    if (JSValue key = request.kind == Request::Item ? TRY(existingKey(object, name)) ?: request.newKey ?: name : JSValue())
        return value ? asDict(object)->set(key, value) : asDict(object)->remove(key);
    if (request.kind == Request::ItemOfInstanceDict)
        return setInstanceAttr(object, name, value);
    if (request.kind == Request::Attribute && typeOf(object)->tp_setattro != genericSetAttr)
        return setAttr(object, name, value);
    JSValue descriptor = noted(orNone(typeOf(object)->lookup(name)));
    return receiver != object && isDataDescriptor(descriptor) && !descriptor.inherits<PyDescriptor>() && canBeSelf(asObject(receiver)) ? typeOf(descriptor)->tp_descr_set(descriptor, receiver, value) : genericSetAttr(object, name, value);
}
static Request* requestFor(JSObject* object, PropertyName name, JSValue receiver) { return rt().request && receiver.isObject() && unproxied(asObject(receiver)) == object ? requestFor(object, name) : nullptr; }

static bool getNamed(JSObject* object, JSGlobalObject* global, PropertyName name, PropertySlot& slot)
{
    if (JSObject* overlay = overlayOf(object); overlay && JSObject::getOwnPropertySlot(overlay, global, name, slot))
        return slot.disableCaching(), true;
    if (slot.isVMInquiry() || name.isPrivateName())
        return fill(slot, object, { });
    FromJS scope;
    if (JSValue index = TRY(distantIndex(object, name)))
        return fill(slot, object, getItem(object, index));
    if (!isOwn(slot) && slot.thisValue() == object)
        sightOf(object, name);
    unsigned attributes = 0;
    Maybe value = property(object, name, slot.thisValue(), attributes, isOwn(slot) || object->getPrototypeDirect() != prototypeOfInstances(typeOf(object), object->type(), object->classInfo()), needsValue(slot));
    return fill(slot, object, value, attributes);
}
static ALWAYS_INLINE std::optional<bool> getItemForCaller(JSObject* holder, auto name, PropertySlot& slot)
{
    JSObject* object = slot.thisValue() == holder ? holder : TRY_KEEPING(heirOf(holder, slot.thisValue()));
    constexpr bool isIndex = std::is_same_v<decltype(name), unsigned>;
    constexpr auto kind = Operator::GetItem;
    TRY_KEEPING(slot.internalMethodType() == PropertySlot::InternalMethodType::Get && ((isIndex && isTypeCell(holder)) || hasSlotFor({ kind }, isTypeCell(holder) ? metatypeFor(holder, object) : typeOf(object))));
    Maybe result;
    if constexpr (isIndex)
        result = subscriptedByCaller(kind, object, Identifier::from(vm(), name), !slot.indexWasName());
    else
        result = subscriptedByCaller(kind, object, name, false);
    return result && !*result ? std::nullopt : std::optional(fill(slot, holder, result == noElement() ? JSValue() : result));
}
std::optional<bool> getElementOfHeir(JSObject* view, unsigned index, PropertySlot& slot) { return isForeign(view) ? getItemForCaller(view, index, slot) : std::nullopt; }
std::optional<bool> putElementOfHeir(JSObject* view, unsigned index, JSValue value)
{
    Maybe result = isForeign(view) ? subscriptedByCaller(Operator::SetItem, view, Identifier::from(vm(), index), true, value) : JSValue();
    return result && !*result ? std::nullopt : std::optional(!!result);
}
bool JSView::getOwnPropertySlot(JSObject* object, JSGlobalObject* global, PropertyName name, PropertySlot& slot)
{
    if (DictTable* table = name.isSymbol() || slot.isVMInquiry() ? nullptr : tableOfNames(object)) {
        if (DictEntry* entry = entryOfName(table, name.uid()); entry || !isDunder(*name.uid()))
            return fill(slot, object, entry ? entry->value : JSValue());
    }
    if (Request* request = requestFor(object, name, slot.thisValue()); request && slot.internalMethodType() == PropertySlot::InternalMethodType::Get) [[unlikely]]
        return FromJS(), fill(slot, object, answer(*request, getFor(*request, slot.thisValue())));
    if (slot.thisValue() != object && name == names().builtinNames().derivedConstructorPrivateName())
        return FromJS(), fill(slot, object, noneIf(didDefineClass(asObject(slot.thisValue()))));
    if (auto isFound = getItemForCaller(object, name, slot))
        return *isFound;
    if (Sight* sight = knownSight(object, name); sight && sight->kind >= Sight::Nothing && sight->kind <= Sight::Constant && slot.internalMethodType() <= PropertySlot::InternalMethodType::HasProperty && slot.thisValue() == object)
        return fill(slot, object, sight->kind == Sight::Own ? object->getDirect(sight->offset) : sight->kind == Sight::Constant ? sight->value : JSValue());
    FORWARD_IF_NATIVE(getOwnPropertySlot, slot)
    auto index = parseIndex(name);
    return index ? getOwnPropertySlotByIndex(object, global, *index, slot) : getNamed(object, global, name, slot);
}
bool JSView::getOwnPropertySlotByIndex(JSObject* object, JSGlobalObject* global, unsigned index, PropertySlot& slot)
{
    if (auto isFound = (isTypedArrayType(object->type()) ? isInterceptedView(object) : !object->inherits<JSArray>()) ? getItemForCaller(object, index, slot) : std::nullopt)
        return *isFound;
    FORWARD_IF_ARRAY(getOwnPropertySlotByIndex, index, slot)
    constexpr unsigned fixed = PropertyAttribute::ReadOnly | PropertyAttribute::DontDelete;
    if (isTupleType(object->type()))
        return fill(slot, object, index < asTuple(object)->size() ? asTuple(object)->at(index) : JSValue(), fixed);
    if (isStr(object))
        return fill(slot, object, index < asStr(object)->length() ? asStr(object)->getIndex(global, index) : nullptr, fixed);
    if (slot.isVMInquiry() || !(EntryFromOutside(), isIndexed(object)))
        return getNamed(object, global, Identifier::from(vm(), index), slot);
    FromJS scope;
    if (!needsValue(slot) && hasElements(typeOf(object)))
        return fill(slot, object, index < TRY(length(object)) ? None : JSValue());
    JSValue result = getItem(object, pyInt(index));
    if (!result && (isList(object) || isTuple(object)) && (swallow(ty().KeyError) || swallow(ty().TypeError)))
        result = originOf(typeOf(object))->sq_item(object, index);
    return fill(slot, object, result, object->isStructureExtensible() && !(isTuple(object) && !typeOf(object)->mp_ass_subscript) ? 0 : fixed) || (swallow(ty().LookupError) || swallow(ty().TypeError), false);
}

static bool unlessRefused(bool success, bool shouldThrow) { return success || (!shouldThrow && (swallow(ty().AttributeError) || (hasError() && !currentError()->wholeTraceback() && (swallow(ty().TypeError) || swallow(ty().IndexError)))), false); }
static bool isAttribute(JSObject* mapping, JSString* name)
{
    JSValue member = TRY(!isExactAnyDict(mapping)) ? typeOf(mapping)->lookup(name) : JSValue();
    return (member && (isDataDescriptor(member) || !typeOf(member)->tp_descr_get)) || hasInstanceAttr(mapping, name);
}
static bool isState(JSObject* mapping, JSString* name)
{
    TRY(keepsState(mapping) && !parseIndex(PropertyName(atomOf(name))));
    auto isUpToJS = [&](JSString* special) {
        JSValue method = pastTwin(mapping, special) ?: orNone(typeOf(mapping)->lookup(special));
        return isForeignMember(method) || keyOfTwin(method);
    };
    return isAttribute(mapping, name) || (!isAnyDict(mapping) && (isUpToJS(ID(__contains__)) || isUpToJS(ID(__getitem__)))) || existingKey(mapping, name) == JSValue();
}
bool ignoresInstance(JSValue member) { return isLaidOutAs<PyMethodDecorator>(member) || isExactly(member, ty().classmethod_descriptor) || isStaticMember(member) || (isCallable(member) && (isForeign(member) ? !isPlainFunction(member) : !typeOf(member)->tp_descr_get || isMethod(member))); }
bool isForInstances(PyType* type, JSString* name)
{
    JSValue old = TRY_OR(return isDunder(view(name)), type->lookup(name));
    return !ignoresInstance(old) && !equalStrings(name, "__new__") && (isDunder(view(name)) || (isForeign(old) ? takesSelf(old) : typeOf(old)->tp_descr_get && !isDataDescriptor(old)));
}
// It takes the part of what it replaces.
static JSValue memberFrom(JSValue value, PyType* type, JSString* name, bool isForPrototype, std::optional<bool> isEnumerable = { })
{
    JSValue old = type->lookup(name);
    if (old && isLaidOutAs<PyMethodDecorator>(old))
        noteOrigin(type, name, as<PyMethodDecorator>(old)->callable, old);
    if (JSValue member = value && value.isObject() ? originOf(type, name, value) : value; member || !value)
        return member;
    noteOverride(value, type, name);
    if (isForPrototype ? !roleOf(old).isShared || !ignoresInstance(old) || isStaticField(old) || descriptorOfForm(value) : isForInstances(type, name))
        return isForPrototype ? memberFor(value) : value;
    return staticMemberFor(value, { .isListed = isEnumerable.value_or(old && old == type->dict()->get(name) ? isListed(type, name, old) : !isForPrototype), .isShared = roleOf(old).isShared, .prefersInstance = isForPrototype });
}
static bool isMember(JSObject* object, JSString* name) { return isType(object) && !isDataDescriptor(orNone(typeOf(object)->lookup(name))); }
bool changeClass(JSObject* constructor, PropertyName name, JSValue value, bool shouldThrow)
{
    FromJS scope;
    JSString* text = intern(strOf(name));
    if (JSValue member = value && isMember(constructor, text) ? memberFrom(value, asType(constructor), text, false) : JSValue())
        value = isStaticMember(member) || (member == value && !isGivenByPython(constructor, name)) ? TRY(asStaticMember(value)) : member;
    SetForScope isGiven(rt().memberGivenByJS, value);
    return unlessRefused(setAttr(constructor, text, value), shouldThrow);
}
std::optional<bool> defineInClass(JSObject* constructor, PropertyName name, const PropertyDescriptor& descriptor, bool shouldThrow)
{
    if ((name == names().name || name == names().length) && descriptor.value() && !descriptor.writablePresent() && (isGivenByPython(constructor, name) || standsForMember(constructor, name, { }))) // How functions are named.
        return name != names().name || !descriptor.value().isString() || (FromJS(), setAttr(constructor, ID(__name__), descriptor.value()));
    TRY_KEEPING(descriptor.value() && isUpToMetaclass(constructor, name, descriptor.value()) && standsForMember(constructor, name, descriptor.value()));
    bool isChanged = changeClass(constructor, name, descriptor.value(), shouldThrow);
    return isChanged && peek(constructor, name) == descriptor.value() ? std::nullopt : std::optional(isChanged);
}
JSC_DEFINE_CUSTOM_GETTER(getFromClass, (JSGlobalObject* global, EncodedJSValue constructor, PropertyName name)) { return JSValue::encode(JSValue::decode(constructor).get(global, name)); }
bool describeAccessorOfClass(JSObject* constructor, PropertyName name, PropertySlot& slot) // Like classes of Python do.
{
    if (isOwn(slot) && slot.thisValue() == constructor && !rt().classChangedByPython && standsForMember(constructor, name, { }))
        slot.disableCaching(), slot.setCustom(constructor, (slot.attributes() & ~PropertyAttribute::Accessor) | PropertyAttribute::CustomValue, getFromClass);
    return true;
}
static bool store(JSObject* object, PropertyName name, JSValue value)
{
    JSString* text = strOf(name);
    if (auto index = parseIndex(name); index && isIndexed(object)) {
        bool isSequence = hasElements(typeOf(object));
        if (value)
            return isSequence && typeOf(object)->lookup(ID(append)) && *index >= TRY(length(object)) ? setLength(object, *index, value) && callMethod(object, ID(append), value) : setItem(object, pyInt(*index), value);
        return (isSequence && setItem(object, pyInt(*index), None)) || ((!isSequence || swallow(ty().TypeError)) && delItem(object, pyInt(*index))) || swallow(ty().LookupError);
    }
    if (JSValue index = value ? TRY(distantIndex(object, name)) : JSValue())
        return setItem(object, index, value);
    bool mayBeItem = hasItems(typeOf(object)) && !(value ? isState(object, text) : keepsState(object) && isAttribute(object, text));
    JSValue key = mayBeItem && !hasError() ? TRY(existingKey(object, text)) : JSValue();
    if (!key && (!mayBeItem || hasError() || isAttribute(object, text) || (value && !typeOf(object)->mp_ass_subscript && typeOf(object)->hasDict())))
        return !hasError() && setAttr(object, intern(text), isMember(object, text) ? memberFrom(value, asType(object), text, false) : value);
    return value ? putItem(object, key ?: TRY(newKey(object, text)), value) : !key || removeItem(object, key);
}
static bool belongsInOverlay(JSObject* object, PropertyName name, JSValue value)
{
    PyType* type = typeOf(object);
    if (name.isSymbol() || (object->type() == ErrorInstanceType && (name == names().name || name == names().stack)))
        return true;
    if (!type->hasDict() && type->tp_setattro == genericSetAttr && !hasItems(type) && isPlainFunction(value) && hidesMember(type, strOf(name)))
        return true;
    return type->spec && (isType(object) ? asType(object)->has(ImmutableType) : !type->hasDict()) && !hasItems(type) && type->tp_setattro == (isType(object) ? ty().type : ty().object)->tp_setattro && !isDataDescriptor(orNone(type->lookup(strOf(name)))) && !(parseIndex(name) && isIndexed(object));
}

static bool isIntercepted(JSObject* object, PropertyName name) // By what JavaScript has defined.
{
    for (JSValue above = object; above.isObject(); above = asObject(above)->getPrototype(global())) {
        JSObject* holder = asObject(above);
        if (JSObject* owner = ownerOfPrototype(holder) ?: holder; owner->structure()->typeInfo().isPythonObject()) {
            TRY_OR(return true, !isGuarded(owner) && (holder == object ? holder->isStructureExtensible() : isTypeCell(owner)));
            if (owner == holder)
                continue;
        }
        if (Structure* structure = holder->structure(); !structure->hasReadOnlyOrGetterSetterPropertiesExcludingProto() && (ownerOfPrototype(holder) ? !holder->indexingType() : !structure->typeInfo().overridesPut() && !structure->mayInterceptIndexedAccesses()))
            continue;
        SlotOfJS slot;
        if (bool isFound = holder->methodTable()->getOwnPropertySlot(holder, global(), name, slot); isFound || slot.isTaintedByOpaqueObject() || isTypedArrayType(holder->type()))
            return !isFound || ((slot.attributes() & PropertyAttribute::ReadOnlyOrAccessorOrCustomAccessor) && holder != global()->functionPrototype() && !(isTypeCell(object) && holder != object && (name == names().name || name == names().length)) && !(slot.isAccessor() && (descriptorOfForm(slot.getterSetter()) || holderOfWindow(slot.getterSetter()))));
    }
    return false;
}

static ALWAYS_INLINE JSValue* placeOf(JSObject* object, PropertyName name)
{
    if (DictTable* table = name.isSymbol() || name == names().underscoreProto || global()->objectPrototype()->structure()->hasReadOnlyOrGetterSetterPropertiesExcludingProto() ? nullptr : tableOfNames(object))
        return &TRY(entryOfName(table, name.uid()))->value;
    Sight* sight = TRY(knownSight(object, name));
    return sight->isReplaceable ? object->locationForOffset(sight->offset)->slot() : nullptr;
}
static Truth putForHeir(JSObject* holder, PropertyName name, JSValue value, PutPropertySlot& slot)
{
    JSObject* heir = TRY_KEEPING_OR(return false, heirOf(holder, slot.thisValue()));
    if (!hasSlotFor({ Operator::SetItem }, typeOf(isTypeCell(holder) ? holder : heir)) || isIntercepted(holder, name))
        return false;
    if (bool isStored = !!TRY_KEEPING(subscriptedByCaller(Operator::SetItem, heir, name, true, value)); isStored || !parseIndex(name))
        return isStored;
    FromJS scope;
    return asksClass(Operator::SetItem, heir) && isIndexed(heir) && (store(heir, name, value) || (!swallow(ty().AttributeError) && TRY(unlessRefused(false, slot.isStrictMode()))));
}
static bool putNamed(JSObject* object, JSGlobalObject* global, PropertyName name, JSValue value, PutPropertySlot& slot, bool isIndex)
{
    slot.disableCaching();
    if (Request* request = requestFor(object, name, slot.thisValue())) [[unlikely]] {
        if (slot.thisValue() != object && !isGuarded(object) && (request->kind >= Request::Item || !isDataDescriptor(orNone(typeOf(object)->lookup(strOf(name))))) && object->isStructureExtensible())
            return ordinarySetWithOwnDescriptor(global, object, name, value, slot.thisValue(), PropertyDescriptor(None, 0), slot.isStrictMode());
        return FromJS(), setFor(*request, slot.thisValue(), value);
    }
    if (JSValue* place = slot.thisValue() == object && isCounting(object) ? placeOf(object, name) : nullptr; place && (!isCounting(*place) || lifeOf(place->asCell()) >= 2 * Life::one))
        return release(std::exchange(*place, retained(value))), vm().writeBarrier(object, value), true;
    if (isInterceptedView(object) && slot.thisValue() == object && TRY_KEEPING(subscriptedByCaller(Operator::SetItem, object, name, isIndex, value)))
        return true;
    FORWARD_IF_NATIVE(put, value, slot)
    slot.setIsTaintedByOpaqueObject();
    if (slot.thisValue() != object && wrappedBy(slot.thisValue()) != object && !(identityOf(slot.thisValue()) == object && typeOf(object)->tp_setattro != genericSetAttr && !name.isSymbol() && isDataDescriptor(orNone(typeOf(object)->lookup(strOf(name))))))
        return TRY_KEEPING(putForHeir(object, name, value, slot)) || ordinarySetSlow(global, object, name, value, slot.thisValue(), slot.isStrictMode());
    if (hasSlotFor({ Operator::SetItem }, typeOf(object)) && (isIndex || !isExactDict(object)) && !isInterceptedView(object) && object->isStructureExtensible() && !isIntercepted(object, name) && TRY_KEEPING(subscriptedByCaller(Operator::SetItem, object, name, isIndex, value)))
        return true;
    if (JSObject* overlay = overlayOf(object); overlay && peek(overlay, name))
        return putInOverlay(object, overlay, name, value, slot.isStrictMode());
    {
        FromJS scope;
        bool isSpecial = name == names().underscoreProto || name == names().length || (object->type() == ErrorInstanceType ? name == names().message || name == names().cause : name == names().name || name == names().prototype);
        if (unsigned attributes; !belongsInOverlay(object, name, value) && !isIntercepted(object, name) && !(isSpecial && (name == names().underscoreProto || name == names().cause || (name == names().length && hasElements(typeOf(object))) || (TRY(specialProperty(object, name, attributes)) && (object->type() == ErrorInstanceType || (attributes & PropertyAttribute::ReadOnly)))))) {
            if (Sight& sight = sightOf(object, name); sight.kind == Sight::Own && !sight.isReplaceable && !isSpecial && typeOf(object)->tp_setattro == genericSetAttr && !hasSlotFor({ Operator::SetItem }, typeOf(object)) && !hidesMember(typeOf(object), strOf(name)))
                object->structure()->didCachePropertyReplacement(vm(), sight.offset), sight.isReplaceable = true;
            return unlessRefused(store(object, name, value) && didStore(object, strOf(name), value), slot.isStrictMode());
        }
    }
    return ordinarySetSlow(global, object, name, value, object, slot.isStrictMode());
}
bool JSView::put(JSCell* object, JSGlobalObject* global, PropertyName name, JSValue value, PutPropertySlot& slot) { return putNamed(asObject(object), global, name, value, slot, false); }
bool JSView::putByIndex(JSCell* object, JSGlobalObject* global, unsigned index, JSValue value, bool shouldThrow)
{
    if (!isInterceptedView(object)) {
        if (value.isAnyInt() && (object->type() == BigInt64ArrayType || object->type() == BigUint64ArrayType))
            value = TRY_KEEPING((GoingByResults(), JSBigInt::createFrom(global, value.asAnyInt())));
        FORWARD_IF_ARRAY(putByIndex, index, value, shouldThrow)
    }
    PutPropertySlot slot(object, shouldThrow);
    return putNamed(asObject(object), global, Identifier::from(vm(), index), value, slot, true);
}

static bool deleteNamed(JSObject* object, JSGlobalObject* global, PropertyName name, DeletePropertySlot& slot, bool isIndex)
{
    slot.disableCaching();
    if (Request* request = requestFor(object, name)) [[unlikely]]
        return FromJS(), setFor(*request, request->proxy, { });
    if (hasSlotFor({ Operator::DeleteItem }, typeOf(object)) && TRY_KEEPING(subscriptedByCaller(Operator::DeleteItem, object, name, isIndex)))
        return true;
    if (auto index = parseIndex(name)) {
        FORWARD_IF_ARRAY(deletePropertyByIndex, *index)
    }
    FORWARD_IF_NATIVE(deleteProperty, slot)
    if (JSObject* overlay = overlayOf(object); overlay && peek(overlay, name))
        TRY(JSCell::deleteProperty(overlay, global, name));
    PropertySlot own(object, PropertySlot::InternalMethodType::GetOwnProperty);
    bool exists = JSView::getOwnPropertySlot(object, global, name, own);
    if (name.isSymbol() || hasError() || (exists && (own.attributes() & PropertyAttribute::DontDelete)))
        return name.isSymbol();
    FromJS scope;
    if (unsigned attributes; exists && TRY(specialProperty(object, name, attributes)))
        return name == names().cause ? setAttr(object, ID(__cause__), None) : guard(object)->set(strOf(name), pyInt(isDeleted));
    return unlessRefused(store(object, name, { }), false) || (!exists && !hasError());
}
bool JSView::deleteProperty(JSCell* object, JSGlobalObject* global, PropertyName name, DeletePropertySlot& slot) { return deleteNamed(asObject(object), global, name, slot, false); }
bool JSView::deletePropertyByIndex(JSCell* object, JSGlobalObject* global, unsigned index)
{
    DeletePropertySlot slot;
    return deleteNamed(asObject(object), global, Identifier::from(vm(), index), slot, true);
}

static bool tellError(PyException* error, PropertyName name, JSValue value) // Whether that is all.
{
    if (name == names().cause)
        return error->setCause(isNone(value) ? nullptr : exceptionFromThrownValue(value)), !isNone(value);
    if (name == names().message && value.isString() && error->args->size() <= 1 && typeOf(error)->tp_str == ty().BaseException->tp_str)
        error->args = tupleOf(value);
    return false;
}
static bool define(JSObject* object, PropertyName name, JSValue value, unsigned attributes, bool exists, bool keepsValue)
{
    unsigned unused;
    JSObject* overlay = overlayOf(object);
    JSString* text = name.isSymbol() ? nullptr : strOf(name);
    bool isSpecial = text && TRY(specialProperty(object, name, unused)), isInOverlay = overlay && peek(overlay, name);
    if (object->type() == ErrorInstanceType && !value.isGetterSetter() && tellError(as<PyException>(object), name, value))
        return true;
    PyType* type = text && !isSpecial && isMember(object, text) && !asType(object)->has(ImmutableType) ? asType(object) : nullptr;
    JSValue old = type ? type->lookup(text) : JSValue(), member = type && !(isForeign(value) && isDataDescriptor(orNone(old))) ? memberFrom(value, type, text, false, !(attributes & PropertyAttribute::DontEnum)) : value;
    bool isUnlisted = text && !value.isGetterSetter() && (!hasItems(typeOf(object)) || (exists && !isInOverlay && isAttribute(object, text))) && !isListed(object, text, isType(object) && isForeign(member) && !isForInstances(asType(object), text) ? None : member);
    PyDict* dict = !text || isSlot(typeOf(object)->lookup(text)) ? nullptr : isDict(object) && !isState(object, text) && (isInOverlay || !isAttribute(object, text)) ? asDict(object) : typeOf(object)->hasDict() && !isType(object) && value.isGetterSetter() ? instanceDict(object) : nullptr;
    PyDict* rules = text ? rulesOf(object) : nullptr;
    bool isGivenByJS = !keepsValue || (attributesIn(rules, text) & isOwnMethod);
    auto closeAgain = makeScopeExit([&, wasClosed = rules && exists && *rules->pop(None)] { wasClosed && rules->set(None, None); });
    if (rules)
        rules->pop(text);
    if (isSpecial || belongsInOverlay(object, name, value) || ((attributes & PropertyAttribute::DontEnum) && !isUnlisted) || (value.isGetterSetter() && (!dict || !dict->isNative()))) {
        bool keepsMember = isSpecial || isInOverlay || (text && isType(object) && (!type || isForInstances(type, text) || isDataDescriptor(orNone(old))));
        TRY(keepsMember || ((!exists || store(object, name, { })) && (!type || ty().type->tp_setattro(type, text, staticMemberFor(object->holderOfPrivateNames(true), { .isListed = false, .isShared = roleOf(old).isShared, .isInOverlay = true }, text)))));
        PropertyDescriptor descriptor;
        descriptor.setDescriptor(value, attributes);
        overlay = (text && !isSpecial && guard(object), object->holderOfPrivateNames(true));
        return JSObject::defineOwnProperty(overlay, global(), name, descriptor, true);
    }
    TRY(!isInOverlay || JSCell::deleteProperty(overlay, global(), name));
    PyDict* holder = dict ?: isGuarded(object) && typeOf(object)->hasDict() ? instanceDict(object) : nullptr;
    if (JSValue key = !holder ? JSValue() : holder == object ? TRY(existingKey(object, text)) ?: text : text; key && (value.isGetterSetter() || TRY(accessorIn(holder, key)))) {
        guard(object)->setDefault(True, object);
        if (ssize index = holder->indexOf(key, TRY(hash(key))); index >= 0 && !hasJSType(holder->table->entries()[index].value, CellType))
            didReplace(holder, std::exchange(holder->table->entries()[index].value, None), { });
        else if (index >= 0)
            SetForScope(rt().keepsBindings, true), as<GlobalCell>(holder->table->entries()[index].value)->set(None);
        TRY(!hasError() && holder->set(key, value));
    } else if (!keepsValue || isInOverlay || isStaticMember(member))
        TRY(!isType(object) && typeOf(object)->hasDict() && isForeignMember(orNone(typeOf(object)->lookup(text))) ? setInstanceAttr(object, intern(text), value) : store(object, name, member));
    attributes &= PropertyAttribute::ReadOnly | PropertyAttribute::DontDelete;
    return (!attributes || guard(object)->set(text, pyInt(attributes))) && (!isGivenByJS || didStore(object, text, value));
}
static bool canBeGuarded(JSObject* object) { return isAnyDict(object) || object->inherits<JSArray>() || isStr(object) || isTypedArrayType(object->type()) || !(hasItems(typeOf(object)) || hasElements(typeOf(object))); }
bool JSView::defineOwnProperty(JSObject* object, JSGlobalObject* global, PropertyName name, const PropertyDescriptor& descriptor, bool shouldThrow)
{
    GoingByResults goingByResults;
    if (Request* request = requestFor(object, name); request && descriptor.value() && !descriptor.attributesOverridingCurrent(PropertyDescriptor(None, 0))) [[unlikely]]
        return FromJS(), setFor(*request, object, descriptor.value());
    if (object->type() == DerivedArrayType && descriptor.isAccessorDescriptor() && parseIndex(name))
        return refuse("The items of a list cannot be accessors"_s, shouldThrow);
    FORWARD_IF_NATIVE(defineOwnProperty, descriptor, shouldThrow)
    if (isTupleType(object->type()) && name == names().length)
        return JSArray::defineOwnProperty(objectConstructorFreeze(global, TRY(constructEmptyArray(global, nullptr, asTuple(object)->size()))), global, name, descriptor, shouldThrow);
    PropertyDescriptor current;
    bool isNoItem = typeOf(object)->involvesJS && hasItems(typeOf(object)) && !name.isSymbol() && (FromJS(), isState(object, strOf(name)));
    bool exists = !hasError() && (SetForScope(rt().objectAskedForItem, isNoItem ? object : rt().objectAskedForItem), object->getOwnPropertyDescriptor(global, name, current));
    TRY(!hasError() && validateAndApplyPropertyDescriptor(global, nullptr, name, object->isStructureExtensible(), descriptor, exists, current, shouldThrow));
    if (exists && !current.configurable() && (current.isAccessorDescriptor() || !current.writable()))
        return true;
    FromJS scope;
    unsigned attributes = (exists ? descriptor.attributesOverridingCurrent(current) : descriptor.attributes()) & ~PropertyAttribute::CustomAccessorOrValue;
    JSValue value = descriptor.value() ?: exists && current.isDataDescriptor() ? current.value() : None;
    if (bool wasAccessor = exists && current.isAccessorDescriptor(); descriptor.isAccessorDescriptor() || (wasAccessor && !descriptor.isDataDescriptor())) {
        value = GetterSetter::create(vm(), global, descriptor.getterPresent() ? descriptor.getter() : wasAccessor ? current.getter() : None, descriptor.setterPresent() ? descriptor.setter() : wasAccessor ? current.setter() : None);
        attributes = (attributes | PropertyAttribute::Accessor) & ~PropertyAttribute::ReadOnly;
    } else
        attributes &= ~PropertyAttribute::Accessor;
    if (!canBeGuarded(object) && exists && name == names().length && !hasItems(typeOf(object)))
        return unlessRefused(setLength(object, value.toNumber(global)), shouldThrow) && (!(attributes & PropertyAttribute::ReadOnly) || preventExtensions(object, global));
    bool isForItem = !canBeGuarded(object) && !isNoItem && !name.isSymbol() && (hasItems(typeOf(object)) ? !(attributes & PropertyAttribute::DontEnum) : !!parseIndex(name));
    return unlessRefused(isForItem && attributes ? typeError("the items of a '%T' object have no attributes", object) : define(object, name, value, attributes, exists, exists && !descriptor.value()), shouldThrow);
}

bool JSView::preventExtensions(JSObject* object, JSGlobalObject* global)
{
    FromJS scope;
    if (!object->isStructureExtensible() || object->classInfo()->isResizableOrGrowableSharedTypedArray)
        return !object->isStructureExtensible();
    return (!canBeGuarded(object) || guard(object)->set(None, None)) && JSObject::preventExtensions(object, global);
}

void resizeView(JSArrayBufferView* view, size_t size) { FromJS(), isByteArray(view) ? as<PyByteArray>(view)->resizeWithZeros(size) : resizeArray(view, size); }

JSValue pathOf(JSObject* object) { return typeOf(object)->lookup(ID(__fspath__)) ? (FromJS(), lent(fsPath(object))) : object; }
JSObject* toCloneable(JSObject* object)
{
    FromJS scope;
    return isAnyDict(object) && asDict(object)->table->hasOnlyStringKeys ? object : lent(unlessNone(call(supportAttr(ID(cloneable)), object)) ?: jsNull()).getObject();
}

JSValue genuine(JSValue value)
{
    JSType type = TRY_OR(return value, value.isCell()) ? apparentType(value.asCell()) : CellType;
    return type == value.asCell()->type() || type == JSGeneratorType ? value : type == JSPromiseType ? FromJS(), lastingPromiseFor(value) : toCloneable(asObject(value)) ?: value;
}
EncodedJSValue retryWithGenuineThis(JSGlobalObject* global, CallFrame* callFrame, JSType type, ASCIILiteral complaint)
{
    auto scope = DECLARE_THROW_SCOPE(global->vm());
    JSValue self = callFrame->thisValue(), other = genuineIf(type, self);
    RETURN_IF_EXCEPTION(scope, { });
    if (other == self || !isForeign(other))
        return throwVMTypeError(global, scope, complaint);
    RELEASE_AND_RETURN(scope, JSValue::encode(JSC::call(global, callFrame->jsCallee(), other, ArgList(callFrame), complaint)));
}
static JSValue ownerOfState(JSValue self) { return worksOnAnyObject(typeOf(identityOf(self))) && !typeOf(self)->shownAs ? self : identityOf(self); }
EncodedJSValue perform(SetOperation operation, CallFrame* callFrame)
{
    FromJS scope(true);
    JSValue self = ownerOfState(callFrame->thisValue()), argument = callFrame->argument(0);
    auto change = [&](PropertyName key, JSString* name, const Args& args) -> JSValue { return typeOf(self)->involvesJS || namesakeOf(typeOf(self)->lookup(name)) ? ask(self, key, None, name, args) : applyWithSelf(TRY(getAttr(typeOf(self), name)), self, args); };
    switch (TRY(!hasError()), operation) {
    case SetOperation::Add: return JSValue::encode(change(names().add, ID(add), { argument }) ? callFrame->thisValue() : JSValue());
    case SetOperation::Clear: return JSValue::encode(noneIf(!!change(names().clear, ID(clear), { })));
    case SetOperation::Size: return JSValue::encode(pyInt(sizeOf(self, names().size, None)));
    default: return JSValue::encode(pyBool((holds(self, None, argument) == true || (swallow(ty().TypeError), false)) && (operation == SetOperation::Has || change(names().deleteKeyword, ID(discard), { argument }))));
    }
}

std::optional<JSValue> splicedSlow(JSObject* object, uint64_t start, uint64_t count, const ArgList& items)
{
    PyType* type = typeOf(object);
    TRY_KEEPING(hasElements(type) && isIndexed(object) && object->isStructureExtensible() && std::ranges::all_of(std::array { ID(__delitem__), ID(insert), ID(append) }, [&](JSString* name) { return !!type->lookup(name); }));
    return [&] -> JSValue {
        FromJS scope;
        uint64_t replaced = std::min<uint64_t>(count, items.size());
        for (uint64_t i = 0; i < replaced; ++i)
            TRY(store(object, Identifier::from(vm(), start + i), items.at(i)));
        if (count - replaced > 1 && delItem(object, newSlice(pyInt(start + replaced), pyInt(start + count), None)))
            count = replaced;
        for (TRY(!hasError() || swallow(ty().TypeError)); count-- > replaced;)
            TRY(delItem(object, pyInt(start + count)) || swallow(ty().IndexError));
        bool appends = replaced < items.size() && start + replaced >= static_cast<uint64_t>(TRY(length(object)));
        for (uint64_t i = replaced; i < items.size(); ++i)
            TRY(appends ? callMethod(object, ID(append), items.at(i)) : callMethod(object, ID(insert), pyInt(start + i), items.at(i)));
        return pyInt(length(object));
    }();
}

TriState areEqual(JSValue& a, JSValue& b)
{
    auto isUpToPython = [](JSValue value) { return hasJSType(value, PyCallableType, PyLazyImportType) && !isExactAnyDict(value); };
    if (isUpToPython(a) && isUpToPython(b) && typeOf(a)->lookup(ID(__eq__)) != ty().object->lookup(ID(__eq__))) {
        FromJS scope;
        if (Truth result = equals(a, b); result || !swallow(ty().ValueError))
            return triState(result == true);
        if (typeOf(a)->lookup(ID(equals))) // Arrays and tables compare by element.
            return triState(isTrue(callMethod(a, ID(equals), b)) == true);
    }
    for (JSValue* value : { &a, &b }) {
        if (isUpToPython(*value) && !(*value = toCloneable(asObject(*value))))
            return TriState::False;
    }
    return TriState::Indeterminate;
}

static bool addNames(JSObject* object, PropertyNameArrayBuilder& result, bool includesAll)
{
    if (Request* request = requestForNames(object)) [[unlikely]] {
        for (JSValue key : TRY((request->kind == Request::Item ? asDict(object) : instanceDict(object))->keys())->span())
            (request->kind == Request::Item ? !!nameOfKey(key) : key.isString() && meansAttribute(object, asStr(key), true)) ? result.add(Identifier::fromUid(vm(), atomOf(nameOfKey(key)))) : void();
        return true;
    }
    PyType* type = typeOf(object);
    auto add = [&](JSValue name, JSValue value) { isStr(name) && !isDunder(view(asStr(name))) && (includesAll || value.isGetterSetter() || isListed(object, asStr(name), value)) ? result.add(Identifier::fromUid(vm(), atomOf(asStr(name)))) : void(); };
    for (ssize i = 0, size = isStr(object) ? asStr(object)->length() : hasElements(type) && object->type() < FirstArrayType ? TRY(length(object)) : 0; i < size; ++i)
        result.add(Identifier::from(vm(), static_cast<uint64_t>(i)));
    for (unsigned unused; auto* name : { &names().length, &names().name, &names().prototype, &names().stack, &names().message, &names().cause }) {
        if (includesAll && ((isList(object) && name == &names().length) || TRY(specialProperty(object, *name, unused))))
            result.add(*name);
    }
    FOR_EACH(key, hasItems(type) ? JSValue(object) : emptyTuple()) {
        if (JSString* name = nameOfKey(key))
            result.add(Identifier::fromUid(vm(), atomOf(name)));
    }
    if (PyDict* dict = type->hasDict() && (isType(object) || isModule(object) || hasMaterializedDict(object)) ? instanceDict(object) : nullptr) {
        FOR_EACH(key, TRY(dict->keys()))
            add(key, isType(object) ? orNone(TRY(dict->find(key))) : None);
    }
    object->structure()->forEachProperty(vm(), [&](const PropertyTableEntry& entry) {
        if (object->getDirect(entry.offset()) && !entry.key()->isSymbol() && !isDunder(entry.key()) && (includesAll || !hidesAttributes(type)))
            result.add(Identifier::fromUid(vm(), entry.key()));
        return true;
    });
    return true;
}
void JSView::getOwnPropertyNames(JSObject* object, JSGlobalObject* global, PropertyNameArrayBuilder& result, DontEnumPropertiesMode mode) { (isTypedArrayType(object->type()) ? object->classInfo()->parentClass : JSObject::info())->methodTable.getOwnPropertyNames(object, global, result, mode); }
void addNamesBesidesElements(JSObject* object, PropertyNameArrayBuilder& result, DontEnumPropertiesMode mode)
{
    if (DictTable* table = tableOfNames(object)) {
        for (auto& entry : std::span(table->entries(), table->entryCount * result.includeStringProperties()))
            entry.key ? result.add(Identifier::fromUid(vm(), atomOf(asString(entry.key)))) : void();
        return;
    }
    FromJS scope;
    TRY_VOID(!result.includeStringProperties() || addNames(object, result, mode == DontEnumPropertiesMode::Include));
    if (JSObject* overlay = overlayOf(object))
        JSObject::getOwnPropertyNames(overlay, global(), result, mode);
}

bool JSView::customHasInstance(JSObject* object, JSGlobalObject* global, JSValue value)
{
    if (typeOf(object)->tp_call && !typeOf(object)->lookup(ID(__instancecheck__)))
        return value.isObject() && JSObject::defaultHasInstance(global, value, object->get(global, names().prototype));
    if (isExactAnyDict(object) || isTuple(object) || isList(object) || isExactView(object))
        return refuse("The right side of instanceof is not callable"_s, true);
    FromJS scope;
    return TRY(isInstance(value, object)) || (isType(object) && isForeign(value) && JSObject::defaultHasInstance(global, value, prototypeFor(asType(object))));
}
static bool setBase(PyType* type, PyType* base, bool shouldThrow) { return unlessRefused(base && setAttr(type, ID(__bases__), tupleOf(base)), shouldThrow); }
bool PyPrototype::setPrototype(JSObject* object, JSGlobalObject* global, JSValue prototype, bool shouldThrow)
{
    bool affectsClass = prototype != object->getPrototypeDirect() && object->isStructureExtensible() && !leadsTo(prototype, object);
    return (!affectsClass || (FromJS(), setBase(as<Self>(object)->owner, typeForPrototype(prototype), shouldThrow))) && Base::setPrototype(object, global, prototype, shouldThrow);
}
bool JSView::setPrototype(JSObject* object, JSGlobalObject* global, JSValue prototype, bool shouldThrow)
{
    if (prototype == getPrototype(object, global))
        return true;
    if ((isType(object) && (FromJS(), introduce(prototype), !isProperType(prototype))) || prototype == object->getPrototypeDirect() || !object->isStructureExtensible())
        return refuse(ReadonlyPropertyWriteError, shouldThrow);
    if (isType(object))
        return FromJS(), setBase(asType(object), asType(prototype), shouldThrow);
    if (FromJS scope; !leadsTo(prototype, object)) {
        PyType* type = TRY(typeForPrototype(prototype));
        TRY(unlessRefused(type == typeOf(object) || setAttr(object, ID(__class__), type) || swallow(ty().TypeError), shouldThrow));
    }
    return JSObject::setPrototype(object, global, prototype, shouldThrow);
}
// Callables share their structures.
JSValue JSView::getPrototype(JSObject* object, JSGlobalObject*)
{
    JSValue stored = object->getPrototypeDirect();
    if (isTypeCell(object))
        return leadsTo(baseOf(asType(object)), object) ? stored : lent(baseOf(asType(object)));
    int flags = stored == global()->functionPrototype() ? flagsOfCode(object) : 0;
    return flags & CO_COROUTINE ? global()->asyncFunctionPrototype() : flags & CO_ASYNC_GENERATOR ? global()->asyncGeneratorFunctionPrototype() : flags & CO_GENERATOR ? global()->generatorFunctionPrototype() : stored;
}

static bool inheritsFromInstance(JSValue);
static bool isFoundInJS(PyType* type, PyType* below, PropertyName name) { return std::ranges::any_of(type->order(), [&](PyType* base) { return base->isDefinedInJS && !below->isSubtypeOf(base) && peek(base->jsPrototype, name); }, asType); }
static Maybe inherited(PyPrototype* self, PropertyName name, JSValue receiver, bool mustBeOwn, bool needsValue)
{
    PyType* owner = self->owner;
    if (name == names().constructor)
        return self->hasConstructor() ? owner : JSValue();
    bool isForeignProperty = false, isInstance = !mustBeOwn && !isPrototypeOfClass(receiver) && (rt().changedClasses.isEmpty() ? void() : introduce(receiver), isInstanceOf(receiver, owner));
    auto find = [&](PyType* type) {
        JSValue found = name.isSymbol() || (overridesAttribute(type, name) && protocolOf(type, name)) ? JSValue() : definition(type, strOf(name), name, &isForeignProperty);
        JSValue protocol = !found ? protocolOf(type, name) : isForeignProperty ? overridingProtocol(type, name) : JSValue();
        for (PyType* base : (found || protocol || !type->involvesJS ? Values { } : type->order()) | std::views::transform(asType)) {
            TRY_OR(break, name.isSymbol() || base->involvesJS || !base->dict()->get(strOf(name)));
            if (base->isDefinedInJS && peek(base->jsPrototype, name))
                return isForeignProperty = true, JSValue(base->jsPrototype);
        }
        return isForeignProperty &= !protocol, protocol ?: found;
    };
    JSValue found = find(owner);
    if (JSValue own = isInstance && !name.isSymbol() && typeOf(receiver)->involvesJS ? owner->lookup(strOf(name)) : JSValue(); own && ((receiver == rt().receiverOfNamesake && own == rt().namesakeToCall) || ((isDunder(*name.uid()) ? !found || keyOfTwin(own) : !found && isKindOfDict(owner)) && isFoundInJS(typeOf(receiver), owner, name)))) // For what overrides it.
        found = own, isForeignProperty = false;
    if (PyType* type = (!found || isForeignProperty) && isInstance && typeOf(receiver)->involvesJS ? typeOf(receiver) : nullptr) {
        auto converts = [](PyType* base) { return base->isDefinedInJS && !base->jsPrototype->inherits<ObjectPrototype>() && (peek(base->jsPrototype, names().toString) || peek(base->jsPrototype, names().valueOf)); };
        bool isTranslatedAbove = isTranslation(orNone(peek(self->above, name)));
        if (name == names().toPrimitiveSymbol && isTranslatedAbove && std::ranges::any_of(type->order(), converts, asType))
            return None;
        if (JSString* special = isTranslatedAbove ? nullptr : specialFor(type, name); special && isMethodOfJS(orNone(methodOfPython(receiver, name, prototypeFor(firstOf(owner)), special))) && (!found || isTwinAbove(owner, name, special)))
            return protocolOf(type, name, owner);
    }
    if (isForeignProperty)
        return leadsTo(self, asObject(found)) ? JSValue() : peek(asObject(found), name);
    if (PyType* parent = mustBeOwn && found ? firstOwnerAbove(self) : nullptr; parent && find(parent) == found)
        return JSValue();
    if (!found && isInstance && isForeign(receiver) && owner == typeOf(receiver) && owner->tp_getattro == slotGetAttrHook && !name.isSymbol() && name != names().then && name != names().toJSON && !self->above->hasProperty(global(), name))
        return hasError() ? Maybe() : getOptionalAttr(receiver, strOf(name));
    auto get = found && found.isObject() && (!isForeign(found) || (takesSelf(found) && !name.isSymbol() && owner->lookup(strOf(name)) == found)) ? typeOf(found)->tp_descr_get : nullptr;
    if (get && (isSlot(found) ? inheritsFromInstance(receiver) : !needsValue))
        return noneIf(!isSlot(found));
    isInstance &= !isForeign(receiver) || !asObject(receiver)->mayBePrototype();
    if (!get || (!isInstance && !isStaticMember(found) && (isDataDescriptor(found) || typeOf(found)->has(MethodDescriptor) || isForeign(found))))
        return get ? formOf(found) : found;
    JSValue result = get(found, isInstance ? receiver : JSValue(), isInstance ? typeOf(receiver) : owner);
    if (result && !isInstance && !name.isSymbol() && !isMethod(found) && !isInstanceOf(found, ty().staticmethod))
        return isCallable(result) && !isType(result) ? callingFormOf(found, strOf(name), result) : result == found ? formOf(found, intern(strOf(name))) : notingOrigin(owner, strOf(name), result);
    return result || swallow(ty().AttributeError) ? result : Maybe();
}
static bool inheritsFromInstance(JSValue value)
{
    JSObject* first = TRY_KEEPING(isForeign(value) ? firstOfPython(value) : nullptr);
    return !isForeign(first) && !isTypeCell(first);
}
bool PyPrototype::getOwnPropertySlot(JSObject* object, JSGlobalObject* global, PropertyName name, PropertySlot& slot)
{
    if (bool isFound = Base::getOwnPropertySlot(object, global, name, slot); isFound || name.isPrivateName() || (rt().objectAskedByPython == slot.thisValue() && slot.thisValue() != object && name != names().constructor && !inheritsFromInstance(slot.thisValue())))
        return isFound;
    if (slot.isVMInquiry())
        return !isNone(slot.thisValue()) && fill(slot, object, { });
    if (Sight* sight = slot.thisValue().isCell() ? knownSight(slot.thisValue().asCell(), name) : nullptr; sight && sight->kind == Sight::Nothing && leadsTo(slot.thisValue(), object))
        return fill(slot, object, { });
    if (auto isFound = slot.thisValue() == object ? std::nullopt : getItemForCaller(object, name, slot))
        return *isFound;
    FromJS scope;
    PyDict* rules = rulesOf(as<Self>(object)->owner);
    return fill(slot, object, inherited(as<Self>(object), name, slot.thisValue(), isOwn(slot), needsValue(slot)), dontEnum | (rules && !name.isSymbol() ? attributesIn(rules, strOf(name)) & ~(isDeleted | isOwnMethod) : 0));
}

bool PyPrototype::getOwnPropertySlotByIndex(JSObject* object, JSGlobalObject* global, unsigned index, PropertySlot& slot)
{
    JSObject* heir = heirOf(object, targetOf(slot.thisValue()));
    if (bool isFound = Base::getOwnPropertySlotByIndex(object, global, index, slot); isFound || !heir || isOwn(slot))
        return isFound;
    if (auto isFound = slot.isVMInquiry() ? fill(slot, object, { }) : getItemForCaller(object, index, slot))
        return *isFound;
    FromJS scope;
    TRY(asksClass(Operator::GetItem, heir) && isIndexed(heir));
    return fill(slot, object, needsValue(slot) || !hasElements(typeOf(heir)) ? getItem(heir, pyInt(index)) : noneIf(index < length(heir).value_or(0))) || (swallow(ty().LookupError) || swallow(ty().TypeError) || swallow(ty().AttributeError), false);
}

static bool isForClass(JSCell* prototype, PropertyName name) { return !name.isSymbol() && name != names().constructor && name != names().underscoreProto && !as<PyPrototype>(prototype)->owner->has(ImmutableType) && !parseIndex(name); }
bool PyPrototype::put(JSCell* cell, JSGlobalObject* global, PropertyName name, JSValue value, PutPropertySlot& slot)
{
    if (slot.disableCaching(); TRY_KEEPING(putForHeir(asObject(cell), name, value, slot)))
        return true;
    if (JSValue self = slot.thisValue(); self != cell && self != rt().objectAskedByPython && isForeign(self) && !name.isSymbol() && as<Self>(cell)->owner->tp_setattro != genericSetAttr && isInstanceOf(self, as<Self>(cell)->owner))
        return FromJS(), unlessRefused(setAttr(self, intern(strOf(name)), value), slot.isStrictMode());
    if (slot.thisValue() != cell || !isForClass(cell, name) || isIntercepted(asObject(cell), name) || (FromJS(), namesakeIn(as<Self>(cell)->owner, strOf(name))))
        return ordinarySetSlow(global, asObject(cell), name, value, slot.thisValue(), slot.isStrictMode());
    FromJS scope;
    return unlessRefused(setAttr(as<Self>(cell)->owner, intern(strOf(name)), memberFrom(value, as<Self>(cell)->owner, strOf(name), true)), slot.isStrictMode());
}
bool PyPrototype::deleteProperty(JSCell* cell, JSGlobalObject* global, PropertyName name, DeletePropertySlot& slot)
{
    if (slot.disableCaching(); !isForClass(cell, name))
        return Base::deleteProperty(cell, global, name, slot);
    FromJS scope;
    if (PyType* owner = as<Self>(cell)->owner; namesakeIn(owner, strOf(name))) {
        JSValue namesake = noted(namesakeOf(owner->dict()->get(strOf(name))));
        return Base::deleteProperty(cell, global, name, slot) && (!namesake || (ty().type->tp_setattro(owner, strOf(name), { }) && (namesakeIn(owner, strOf(name)) == namesake || ty().type->tp_setattro(owner, intern(strOf(name)), namesake))));
    }
    return unlessRefused(setAttr(as<Self>(cell)->owner, strOf(name), memberFrom({ }, as<Self>(cell)->owner, strOf(name), true)) || swallow(ty().AttributeError), false);
}
bool PyPrototype::defineOwnProperty(JSObject* object, JSGlobalObject* global, PropertyName name, const PropertyDescriptor& descriptor, bool shouldThrow)
{
    GoingByResults goingByResults;
    if (!isForClass(object, name))
        return Base::defineOwnProperty(object, global, name, descriptor, shouldThrow);
    if (FromJS scope; JSValue namesake = namesakeIn(as<Self>(object)->owner, strOf(name)))
        return Base::defineOwnProperty(object, global, name, descriptor, shouldThrow) && ty().type->tp_setattro(as<Self>(object)->owner, intern(strOf(name)), twinOfNamesake(strOf(name), namesake));
    PropertyDescriptor current;
    bool exists = object->getOwnPropertyDescriptor(global, name, current);
    TRY(!hasError() && validateAndApplyPropertyDescriptor(global, nullptr, name, object->isStructureExtensible(), descriptor, exists, current, shouldThrow));
    FromJS scope;
    PyType* owner = as<Self>(object)->owner;
    JSString* text = intern(strOf(name));
    bool wasAccessor = exists && current.isAccessorDescriptor();
    JSValue getter = descriptor.getterPresent() ? descriptor.getter() : wasAccessor ? current.getter() : None, setter = descriptor.setterPresent() ? descriptor.setter() : wasAccessor ? current.setter() : None;
    JSValue value = memberFrom(descriptor.isAccessorDescriptor() ? GetterSetter::create(Py::vm(), global, getter, setter) : descriptor.value(), owner, text, true) ?: exists ? JSValue() : None;
    if (JSValue accessor = value; descriptor.isAccessorDescriptor() && !(value = descriptorOfForm(accessor)))
        forms()->set(Py::vm(), lent(value = TRY(call(supportAttr(ID(property_of)), getter, setter))).asCell(), accessor);
    unsigned attributes = (exists ? descriptor.attributesOverridingCurrent(current) : descriptor.attributes()) & (PropertyAttribute::ReadOnly | PropertyAttribute::DontDelete);
    if (PyDict* rules = rulesOf(owner))
        rules->pop(text);
    return unlessRefused(!value || setAttr(owner, text, value), shouldThrow) && (!attributes || guard(owner)->set(text, pyInt(attributes)));
}
bool PyPrototype::preventExtensions(JSObject* object, JSGlobalObject* global) { return JSView::preventExtensions(as<Self>(object)->owner, global) && Base::preventExtensions(object, global); }

void PyPrototype::getOwnSpecialPropertyNames(JSObject* object, JSGlobalObject*, PropertyNameArrayBuilder& result, DontEnumPropertiesMode mode)
{
    TRY_VOID(mode == DontEnumPropertiesMode::Include);
    FromJS scope;
    if (as<Self>(object)->hasConstructor())
        result.add(names().constructor);
    PyType* parent = firstOwnerAbove(object);
    for (JSValue base : as<Self>(object)->owner->order()) {
        for (auto [key, value] : *(parent && parent->isSubtypeOf(asType(base)) ? newDict() : asType(base)->dict())) {
            if (isStr(key) && !isDunder(view(asStr(key))) && definition(as<Self>(object)->owner, asStr(key), atomOf(asStr(key))) == assignedValueOf(value, false))
                result.add(Identifier::fromUid(Py::vm(), atomOf(asStr(key))));
        }
    }
}

// Imports

bool seeJavaScript() { return rt().seesJavaScript || (importModule(ID(_js)) && (rt().seesJavaScript || raise(ty().ImportError, "_js has been replaced"))); }
static constexpr auto bundledPrefix = "python:bundled:"_s;
static String nameIn(const String& key) { return embedder.pathOfBundled(key.substring(key.startsWith(bundledPrefix) ? bundledPrefix.length() + (key[bundledPrefix.length()] == '@') * lengthOfVersion : key.startsWith("python:/"_s) ? 7 : 0)); }
JSValue importFromJS(VM& vm, const String& key, JSPromise** toWaitFor)
{
    GoingByResults goingByResults(vm);
    TRY_KEEPING(embedder.mountBundles(vm) && ensureRuntime(embedder.mainRealm(vm)));
    FromJS scope;
    rt().loadsAgain |= key.contains('?');
    JSString* pathOrName = TRY(seeJavaScript() && addMountedPackages() ? jsString(vm, nameIn(key)) : nullptr);
    if (PyList* result = toWaitFor && currentLoop() ? newList() : nullptr)
        return TRY(importInTask(TRY(call(supportAttr(ID(await_python)), pathOrName, result)), *toWaitFor)) && result->size() ? lent(result->at(0)) : lent(result);
    return lent(call(supportAttr(ID(import_from_js)), pathOrName));
}

static std::atomic<unsigned> mounts;
static Vector<String> placesOfBundles(const Vector<String>& more = { })
{
    static Lock lock;
    static NeverDestroyed<Vector<String>> all;
    Locker locker { lock };
    return std::ranges::for_each(more, [](auto& path) { all->appendIfNotContains(path.isolatedCopy()); }), crossThreadCopy(all.get());
}
void didMountPackages(const Vector<String>& places) { placesOfBundles(places), ++mounts; }
bool addMountedPackages()
{
    bool isFirst = !rt().knownMounts;
    TRY_OR(return true, std::exchange(rt().knownMounts, mounts.load()) != rt().knownMounts);
    for (JSString* name : { STR("importlib.resources._common"), STR("importlib_resources._common") })
        TRY(!isFirst || adaptPackagingTool(name, orNone(TRY(getOptionalItem(rt().modules, name)))));
    PyList* hosts = newList();
    for (String place : placesOfBundles()) {
        if (place == "/.venv/"_s) { // An executable that leaves packages outside.
            JSString* environment = fsDecode(TRY_OR(continue, impliedEnvironment(rt().config)));
            place = makeString('+', view(TRY(setItem(TRY(importAttr(ID(os), ID(environ))), STR("VIRTUAL_ENV"), environment) ? environment : nullptr)), "/lib/python3.15/site-packages/"_s);
        }
        bool comesLast = place.startsWith('+'), isSite = place.endsWith("/site-packages/"_s);
        JSString* path = TRY_OR(continue, place.endsWith('/') || !TRY(hosts->append(newStr(place))) ? newStr(place.substring(comesLast, place.length() - comesLast - 1)) : nullptr);
        Values entries = TRY(toTuple(TRY(sysAttr(ID(path)))))->span();
        ssize index = comesLast ? entries.size() : !isSite ? 0 : std::ranges::find_if(entries, [](JSValue entry) { return isStr(entry) && view(asStr(entry)).endsWith("/site-packages"_s); }) - entries.begin();
        TRY((isSite && !rt().config.importsSite) || ((TRY(contains(sysAttr(ID(path)), path)) || callMethod(sysAttr(ID(path)), ID(insert), pyInt(index), path)) && (!isSite || call(importAttr(ID(site), ID(addsitedir)), path))));
    }
    return (!hosts->size() || setItem(TRY(importAttr(ID(os), ID(environ))), STR("BUN_PYTHON_PRELOAD"), TRY(join(STR("\n"), hosts)))) && callMethod(importAttr(ID(_frozen_importlib_external), ID(PathFinder)), ID(invalidate_caches));
}
bool prepareForBundles() { return checked(jsBoolean([] { return Departure(), embedder.mountBundles(vm()); }())) && addMountedPackages() && (!embedder.bundledModules(global())->getDirect(vm(), PropertyName(atomOf(STR("\2")))) || (seeJavaScript() && call(supportAttr(ID(add_finder))))); }

void forgetProgram(VM& vm, JSValue files)
{
    TRY_VOID(vm.pythonRuntime);
    FromJS scope;
    rt().loadsAgain = true;
    seeJavaScript() && (files ? call(supportAttr(ID(forget_files)), TRY_VOID(call(ty().set, files))) : call(supportAttr(ID(forget_program))));
}

static bool watchImports(WatchedImports);
void forgetModule(VM& vm, const String& pathOrName)
{
    TRY_VOID(vm.pythonRuntime);
    FromJS scope;
    rt().loadsAgain = true;
    bool mayBePackage = pathOrName.endsWith("/__init__.py"_s) || pathOrName.startsWith("python:"_s);
    seeJavaScript() && (!mayBePackage || watchImports(WatchedImports::First)) && call(supportAttr(ID(forget_module)), jsString(vm, nameIn(pathOrName)));
}

bool isModuleObject(JSValue value) { return isLaidOutAs<PyModule>(value); }
bool isClassObject(JSValue value) { return isTypeCell(value); }
bool isRoutine(JSValue value) { return isFunction(value) || isMethod(value) || isBuiltin(value) || (value.inherits<PyDescriptor>() && isCallable(value)) || isExactly(value, ty().method_wrapper); }

// A record has a Map with the bindings by name, and these. There may be no runtime yet.
enum PartOfRecord { Module, IsPartial, Evaluation, Sources };
static JSMap* partsOf(JSCell* record) { return as<JSMap>(as<AbstractModuleRecord>(record)->pythonParts()); }
static JSValue partOf(AbstractModuleRecord* record, JSValue key) { return GoingByResults(record->vm()), partsOf(record)->has(record->realm(), key) ? partsOf(record)->get(record->realm(), key) : JSValue(); }
static JSString* nameOf(AbstractModuleRecord* record) { return jsString(vm(), nameIn(record->moduleKey().string())); }
JSModuleRecord* createModuleRecord(JSGlobalObject* realm, JSModuleLoader* loader, const Identifier& key)
{
    VM& vm = realm->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    JSObject* bundled = key.string().startsWith(bundledPrefix) ? embedder.bundledModules(realm) : nullptr;
    if (JSValue known = bundled ? bundled->getDirect(vm, key) : JSValue())
        return as<JSModuleRecord>(known);
    auto* record = JSModuleRecord::create(realm, vm, realm->moduleRecordStructure(), loader, key, SourceCode(SyntheticSourceProvider::createForPython(key.string())), NoFeatures);
    if (bundled) // The code of the bundle says when it runs.
        record->setStatus(CyclicModuleRecord::Status::Evaluated), record->setCycleRoot(vm, record), bundled->putDirect(vm, key, record);
    SymbolTable* table = SymbolTable::create(vm);
    for (auto* name : { vm.propertyNames->starNamespacePrivateName.impl(), vm.propertyNames->builtinNames().moduleLoaderPrivateName().impl() })
        table->add(NoLockingNecessary, name, SymbolTableEntry(VarOffset(table->takeNextScopeOffset(NoLockingNecessary))));
    record->setModuleEnvironment(realm, JSModuleEnvironment::create(vm, realm, nullptr, table, jsTDZValue(), record));
    RETURN_IF_EXCEPTION(scope, nullptr);
    return record->setPythonParts(vm, JSMap::create(vm, realm->mapStructure())), record;
}
JSValue bundledNamespace(JSGlobalObject* realm, JSValue names)
{
    VM& vm = realm->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    auto recordFor = [&](JSValue name, ASCIILiteral mark) -> JSModuleRecord* {
        String text = name.toWTFString(realm);
        RETURN_IF_EXCEPTION(scope, nullptr);
        return createModuleRecord(realm, realm->moduleLoader(), Identifier::fromString(vm, makeString(bundledPrefix, mark, text)));
    };
    auto* record = recordFor(names, names.isString() ? ""_s : "*"_s);
    RETURN_IF_EXCEPTION(scope, { });
    if (MarkedArgumentBuffer sources; !names.isString()) {
        forEachInIterable(realm, names, [&](VM&, JSGlobalObject*, JSValue name) { sources.append(recordFor(name, ""_s)); });
        RETURN_IF_EXCEPTION(scope, { });
        partsOf(record)->set(realm, jsNumber(Sources), JSCellButterfly::tryCreateFromArgList(vm, sources));
        RETURN_IF_EXCEPTION(scope, { });
    }
    RELEASE_AND_RETURN(scope, record->getModuleNamespace(realm));
}
void willImportBundledAgain(JSGlobalObject* realm, const String& name, bool keepsRecord)
{
    auto key = Identifier::fromString(realm->vm(), makeString(bundledPrefix, name));
    if (JSValue record = embedder.bundledModules(realm)->getDirect(realm->vm(), key))
        keepsRecord ? partsOf(record.asCell())->remove(realm, jsNumber(IsPartial)) : JSCell::deleteProperty(embedder.bundledModules(realm), realm, key);
}

// An import by JavaScript is an array of these.
enum PartOfImport { Record, CallPromise, ReferrerOrder, Names, AreOptional, ToWaitFor, Outcome };
static JSArray* newImport(JSGlobalObject* realm, AbstractModuleRecord* record, JSValue callPromise, int64_t referrerOrder, JSValue names = jsUndefined(), bool areOptional = false)
{
    JSValue parts[] { record, callPromise, jsNumber(referrerOrder), names, jsBoolean(areOptional), jsUndefined(), jsUndefined() };
    return constructArray(realm, realm->originalArrayStructureForIndexingType(ArrayWithContiguous), parts, std::size(parts));
}
static AbstractModuleRecord* recordOf(JSObject* import) { return as<AbstractModuleRecord>(import->getIndexQuickly(Record)); }
static JSWeakSet* importsByJS() { return as<JSWeakSet>(LAZY(JSWeakSet::create(vm(), global()->weakSetStructure()))); }
static bool anyUnfinishedImport(const ScopedLambda<bool(JSObject*, JSValue toWaitFor)>& matches)
{
    MarkedArgumentBuffer imports;
    importsByJS()->takeSnapshot(imports);
    return std::ranges::any_of(spanOf(imports), [&](JSValue import) {
        JSValue toWaitFor = asObject(import)->getIndexQuickly(ToWaitFor);
        return !hasError() && (!toWaitFor.isCell() || as<JSPromise>(toWaitFor)->status() != JSPromise::Status::Rejected) && matches(asObject(import), toWaitFor);
    });
}
void forEachImportByJS(const ScopedLambda<void(JSValue, JSValue, JSValue)>& visit) { rt().seesJavaScript && anyUnfinishedImport([&](JSObject* import, JSValue toWaitFor) { return visit(toWaitFor, import->getIndexQuickly(CallPromise), import->getIndexQuickly(ReferrerOrder)), false; }); }
static Maybe moduleOf(AbstractModuleRecord* record) // As far as it has got.
{
    if (JSValue module = partOf(record, jsNumber(Module)); module || !anyUnfinishedImport([&](JSObject* import, JSValue) { return recordOf(import) == record; }))
        return module;
    return TRY(call(supportAttr(ID(find_python)), nameOf(record)));
}
static bool isGlobalOf(JSValue module, JSString* name) { return isModule(module) && typeOf(module)->lookup(ID(__getattribute__)) == ty().module->lookup(ID(__getattribute__)) && !isDataDescriptor(orNone(typeOf(module)->lookup(name))); }
static Truth exportsToStar(JSValue module, JSString* name) { return isTrue(TRY(call(supportAttr(ID(exports_to_star)), module, name))); }

// A record with one export. It has an array of the bindings of the global that it follows, whether it is for `export *`, and the records that may have the name.
struct Binding {
    Binding(JSCell* cell) : record(as<AbstractModuleRecord>(cell)) { }
    auto candidates() { return std::views::iota(2U, parts->getArrayLength()) | std::views::transform([&](unsigned i) { return parts->getIndexQuickly(i); }); }
    JSValue value() { return record->moduleEnvironment()->variableAt(offset).get(); }
    void set(JSValue value, bool isDone = false) { symbolTablePutTouchWatchpointSet(record->moduleEnvironment(), record->realm(), name, lent(value), false, true, isDone); }
    Maybe module(bool* mayCome = nullptr)
    {
        for (JSValue candidate : candidates()) {
            JSValue module = TRY(moduleOf(as<AbstractModuleRecord>(candidate)));
            if (mayCome && (!module || TRY(isTrue(TRY(call(supportAttr(ID(is_running)), module))))))
                *mayCome = true;
            if (!module || parts->getIndexQuickly(1).isFalse() || TRY(exportsToStar(module, strOf(name))))
                return module;
        }
        return JSValue();
    }
    void follow(JSValue module)
    {
        GlobalCell* cell = isGlobalOf(module, strOf(name)) && name != names().defaultKeyword ? as<PyModule>(module)->dict->cellFor(intern(strOf(name))) : nullptr;
        if (JSValue old = parts->getIndexQuickly(0); old.isCell())
            as<JSWeakSet>(old)->remove(record);
        if (!cell)
            return name == names().defaultKeyword ? set(module) : void();
        if (!cell->bindings)
            cell->bindings = JSWeakSet::create(vm(), global()->weakSetStructure()), cell->hasNoBindings.fireAll(vm(), "JavaScript has imported a global");
        as<JSWeakSet>(cell->bindings)->add(vm(), record), parts->setIndexQuickly(vm(), 0, cell->bindings.get());
        cell->owner->absentCells->get(cell->name) ? void() : publish(cell, cell->get());
    }
    bool fill(bool startsAgain = false)
    {
        JSValue module = startsAgain || isNone(orNone(value())) ? TRY(this->module()) : JSValue();
        if (!module)
            return !value() && name == names().defaultKeyword && record->moduleKey().string().startsWith(bundledPrefix) ? set(None) : void(), true; // Of a program.
        follow(module);
        JSValue found = name == names().defaultKeyword ? JSValue() : TRY(getOptionalAttr(module, strOf(name))) ?: unlessNone(TRY(call(supportAttr(ID(submodule)), module, strOf(name))));
        return found && found != value() ? set(found) : void(), true;
    }
    ScopeOffset offset { 2 };
    AbstractModuleRecord* record;
    JSObject* parts { record->pythonParts() };
    const Identifier& name { record->exportEntries().begin()->value.localName };
};
void publish(GlobalCell* cell, JSValue value)
{
    TRY_VOID(!rt().isFinalizing && !rt().keepsBindings && !(value && (value.isGetterSetter() || isLazyImport(value))));
    SuspendExceptionScope suspendException(vm());
    MarkedArgumentBuffer bindings;
    as<JSWeakSet>(cell->bindings)->takeSnapshot(bindings);
    for (JSValue record : spanOf(bindings)) {
        if (Binding binding(record.asCell()); value ? value != binding.value() : !!binding.value())
            binding.set(orNone(value));
    }
}
AbstractModuleRecord* bindingFor(std::span<AbstractModuleRecord* const> candidates, const Identifier& name, bool isForStar)
{
    JSGlobalObject* realm = candidates[0]->realm();
    VM& vm = realm->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    StringBuilder text;
    MarkedArgumentBuffer values;
    text.append(name.string()), values.append(jsUndefined()), values.append(jsBoolean(isForStar));
    for (auto* candidate : candidates)
        values.append(candidate), isForStar ? text.append('\0', std::bit_cast<uintptr_t>(candidate)) : void();
    JSString* key = jsString(vm, text.toString());
    JSValue known = partsOf(candidates[0])->get(realm, key);
    RETURN_IF_EXCEPTION(scope, nullptr);
    if (known.isCell())
        return as<AbstractModuleRecord>(known);
    JSArray* parts = constructArray(realm, realm->originalArrayStructureForIndexingType(ArrayWithContiguous), values);
    RETURN_IF_EXCEPTION(scope, nullptr);
    EncodedJSValue nothing = JSValue::encode({ });
    auto* result = SyntheticModuleRecord::tryCreateWithExportNamesAndValues(realm, candidates[0]->moduleLoader(), candidates[0]->moduleKey(), { name }, ArgList(&nothing, 1), parts);
    RETURN_IF_EXCEPTION(scope, nullptr);
    result->setPythonParts(vm, parts);
    result->moduleEnvironment()->symbolTable()->find(NoLockingNecessary, name.impl())->value.prepareToWatch();
    for (auto* candidate : candidates) {
        partsOf(candidate)->set(realm, key, result);
        RETURN_IF_EXCEPTION(scope, nullptr);
    }
    scope.release();
    if (vm.pythonRuntime && !isForStar) {
        FromJS scope;
        if (JSValue module = partOf(candidates[0], jsNumber(Module)))
            Binding(result).follow(module);
    }
    return result;
}
void fillBinding(AbstractModuleRecord* binding) { binding->vm().pythonRuntime && (FromJS(), Binding(binding).fill()); }
bool replaceExport(AbstractModuleRecord* record, JSValue value)
{
    TRY_KEEPING(record->vm().pythonRuntime);
    FromJS scope;
    Binding binding(record);
    TRY(binding.fill() && binding.value() && (binding.name == names().defaultKeyword || setAttr(orNone(TRY(binding.module())), intern(strOf(binding.name)), value)));
    return binding.set(value), true;
}
static bool check(const AbstractModuleRecord::Resolution& resolution, bool isOptional)
{
    TRY_OR(return !hasError(), !hasError() && resolution.moduleRecord && resolution.moduleRecord->isPythonBinding());
    Binding binding(resolution.moduleRecord);
    return TRY(binding.fill()) && (binding.value() || (TRY(!!binding.module(&isOptional)) && isOptional) || restoreError(exceptionFromThrownValue(createExportNotFoundError(binding.record->realm(), binding.name.string(), nameIn(binding.record->moduleKey().string())))));
}
static bool check(AbstractModuleRecord* exporter, const Identifier& name, bool isOptional)
{
    if (name != "*"_s)
        return check(exporter->resolveExport(global(), name), isOptional);
    JSValue module = exporter->isPythonModule() ? TRY(moduleOf(exporter)) : JSValue();
    return !module || call(supportAttr(ID(submodule)), module, strOf(name));
}
void checkImport(AbstractModuleRecord* exporter, const Identifier& name, bool isOptional) { exporter->vm().pythonRuntime && (FromJS(), check(exporter, name, isOptional)); }
void checkImports(JSModuleRecord* importer)
{
    TRY_VOID(importer->vm().pythonRuntime);
    FromJS scope;
    for (auto& star : importer->starExportEntries())
        TRY_VOID(check(importer->hostResolveImportedModule(importer->realm(), Identifier::fromUid(vm(), star.first.get()), star.second), Identifier::fromString(vm(), "*"_s), false) || (importer->hasLiveExports() && swallow(ty().Exception)));
    for (auto& entry : importer->importEntries().values())
        TRY_VOID(entry.type == AbstractModuleRecord::ImportEntryType::Namespace || check(importer->resolveImport(importer->realm(), entry.localName), entry.type == AbstractModuleRecord::ImportEntryType::SingleTypeScript));
    for (auto& entry : importer->exportEntries().values())
        TRY_VOID(entry.type != AbstractModuleRecord::ExportEntry::Type::Indirect || check(importer->resolveExport(importer->realm(), entry.exportName), importer->m_isTypeScript));
}

bool isPartial(AbstractModuleRecord* record) { return partOf(record, jsNumber(IsPartial)) == jsBoolean(true) && partOf(record, jsNumber(Evaluation)); }
static bool takeModule(AbstractModuleRecord* record, JSValue module)
{
    partsOf(record)->set(record->realm(), jsNumber(Module), lent(module)), partsOf(record)->set(record->realm(), jsNumber(IsPartial), TRY(call(supportAttr(ID(is_initializing)), module)));
    JSValue key, part;
    for (auto* parts = JSMapIterator::create(vm(), global()->mapIteratorStructure(), partsOf(record), JSC::IterationKind::Entries); parts->nextKeyValue(global(), key, part);)
        TRY(!key.isString() || Binding(part.asCell()).fill(true) || swallow(ty().Exception)); // Whoever imports the name hears of it.
    return true;
}
static void endImport(JSObject* import, JSValue module)
{
    AbstractModuleRecord* record = recordOf(import);
    importsByJS()->remove(import);
    if (!module) {
        if (auto* entry = record->moduleLoader()->registryEntry(record->moduleKey()); entry && entry->record() == record)
            record->moduleLoader()->removeEntry(record->moduleKey()); // The next import tries again.
        return;
    }
    FromJS scope;
    JSValue names = TRY_VOID(takeModule(record, module) ? import->getIndexQuickly(Names) : JSValue());
    for (JSValue name : TRY_VOID(toTuple(names.isCell() ? names : tupleOf()))->span())
        TRY_VOID(check(record, Identifier::fromUid(vm(), atomOf(TRY_VOID(str(name)))), import->getIndexQuickly(AreOptional).isTrue()));
}
static void endImport(JSObject* import) { endImport(import, asObject(import->getIndexQuickly(Outcome))->getIndexQuickly(0)); }
static JSPromise* startImport(JSObject* import, bool mayWait)
{
    GoingByResults goingByResults(import->vm());
    bool isMain = embedder.startIfMain(recordOf(import));
    TRY_KEEPING(embedder.mountBundles(import->vm()) && ensureRuntime(embedder.mainRealm(import->vm())));
    JSPromise* toWaitFor = nullptr;
    EntryFromOutside(), importsByJS()->add(vm(), import);
    JSValue result = importFromJS(vm(), isMain ? "python:__main__"_s : recordOf(import)->moduleKey().string(), mayWait && !rt().firstOrderToWaitFor.value_or(0) ? &toWaitFor : nullptr);
    return toWaitFor ? (import->setIndexQuickly(vm(), ToWaitFor, toWaitFor), import->setIndexQuickly(vm(), Outcome, result)) : endImport(import, result), toWaitFor;
}
void willEvaluateModule(AbstractModuleRecord* record, JSPromise* importPromise, int64_t referrerOrder) { partsOf(record)->set(record->realm(), jsNumber(Evaluation), newImport(record->realm(), record, orNone(importPromise), referrerOrder)); }
JSValue evaluateModule(JSModuleRecord* record) { return orNone(startImport(asObject(partOf(record, jsNumber(Evaluation))), true)); }
static JSPromise* then(JSPromise* promise, NativeFunction function, JSObject* import)
{
    JSPromise* result = JSPromise::create(vm(), import->realm()->promiseStructure());
    promise->performPromiseThenWithContext(vm(), import->realm(), JSFunction::create(vm(), import->realm(), 2, String(), function, ImplementationVisibility::Private), jsUndefined(), result, import);
    return result;
}
void didEvaluateModule(AbstractModuleRecord* record, bool hasFailed) { hasFailed ? endImport(asObject(partOf(record, jsNumber(Evaluation))), { }) : endImport(asObject(partOf(record, jsNumber(Evaluation)))); }
static JSC_DECLARE_HOST_FUNCTION(didImportBundled);
JSC_DEFINE_HOST_FUNCTION(didImportBundled, (JSGlobalObject*, CallFrame* callFrame)) { return endImport(asObject(callFrame->argument(1))), encodedJSUndefined(); }
JSValue importBundled(JSModuleNamespaceObject* object, bool mayWait, JSValue importPromise, JSValue names, bool areOptional)
{
    AbstractModuleRecord* record = object->moduleRecord();
    bool isComplete = !record->isPythonModule() || partOf(record, jsNumber(IsPartial)) == jsBoolean(false);
    if (!record->isPythonModule() || (isComplete && !names.isCell()))
        return jsUndefined();
    JSArray* import = newImport(record->realm(), record, importPromise.inherits<JSPromise>() ? importPromise : jsUndefined(), -1, names, areOptional);
    if (isComplete)
        return EntryFromOutside(), endImport(import, partOf(record, jsNumber(Module))), jsUndefined();
    return then(TRY_KEEPING_OR(return jsUndefined(), startImport(import, mayWait)), didImportBundled, import);
}

static bool isWaiting(CyclicModuleRecord* record) { return record->asyncEvaluationOrder().hasOrder() && !record->evaluationError(); }
// The main module has no order, for Python does not wait for it. What is running has no promise.
static bool takes(JSObject* recordOrPromise, int64_t order, JSValue importPromise)
{
    TRY(!recordOrPromise || order < rt().firstOrderToWaitFor || callerHoldsUp(recordOrPromise, order, importPromise));
    return rt().hasTakenPartialModule |= order >= 0, true;
}
static bool takes(CyclicModuleRecord* record, JSValue importPromise = { }) { return takes(isWaiting(record) ? record : nullptr, embedder.isMain(record) ? -1 : isWaiting(record) ? record->asyncEvaluationOrder().order() : 0, importPromise); }
bool isTakenAsItIs(CyclicModuleRecord* record, JSPromise* importPromise) { return record->vm().pythonRuntime && (FromJS(), takes(record, importPromise)); }
bool isTakenAsItIs(VM& vm, JSPromise* promise, int64_t order, JSValue importPromise)
{
    if (vm.pythonRuntime)
        return FromJS(), takes(promise, order, importPromise.inherits<JSPromise>() ? importPromise : JSValue());
    return importPromise.inherits<JSPromise>() && as<JSPromise>(importPromise)->holdsUp([&](JSCell* cell) { return cell == promise; }, JSPromise::AlsoFollow::ImportCalls);
}
bool waitsForMemberOfCycle(CyclicModuleRecord* record, JSPromise* importPromise) { return record->vm().pythonRuntime && isWaiting(record) && record->cycleRoot() != record && (FromJS(), rt().firstOrderToWaitFor == 0 && !takes(record, importPromise)); }
static JSC_DECLARE_HOST_FUNCTION(evaluateNow);
JSC_DEFINE_HOST_FUNCTION(evaluateNow, (JSGlobalObject* realm, CallFrame* callFrame))
{
    JSObject* import = asObject(callFrame->argument(1));
    SetForScope hasPutOff(rt().hasPutOffImport, true);
    return JSValue::encode(recordOf(import)->evaluate(realm, import->getIndexQuickly(ReferrerOrder).asAnyInt(), as<JSPromise>(import->getIndexQuickly(CallPromise))));
}
JSPromise* substituteForEvaluation(CyclicModuleRecord* record, CyclicModuleRecord* root, JSPromise* importPromise, int64_t referrerOrder)
{
    FromJS scope;
    bool hasBegun = root->status() != CyclicModuleRecord::Status::Linked;
    // Below require(), import() goes on at once. That is only of use if a module has to finish now.
    if (!std::exchange(rt().hasPutOffImport, false) && vm().synchronousModuleQueue() && !vm().synchronousModuleQueue()->isForImportCall && isCalledByPython() && (hasBegun || rt().firstOrderToWaitFor == 0 || !importPromise->holdsUp([](JSCell* cell) { return cell->inherits<AbstractModuleRecord>(); })))
        return then(JSPromise::resolvedPromise(global(), jsUndefined()), evaluateNow, newImport(global(), record, importPromise, referrerOrder));
    TRY((isWaiting(root) || (hasBegun && root->isPythonModule())) && takes(root, importPromise));
    return isWaiting(record) && !takes(record, importPromise) ? record->completion(global()) : JSPromise::resolvedPromise(global(), jsUndefined());
}

static Vector<AbstractModuleRecord*> recordsOfPython(AbstractModuleRecord* root) // Which `export *` leads to.
{
    Vector<AbstractModuleRecord*> result, seen, pending { root };
    while (!pending.isEmpty()) {
        AbstractModuleRecord* record = pending.takeLast();
        if (!seen.appendIfNotContains(record))
            continue;
        JSValue sources = record->isPythonModule() ? partOf(record, jsNumber(Sources)) : JSValue();
        for (unsigned i = 0; sources && i < as<JSCellButterfly>(sources)->length(); ++i)
            result.append(as<AbstractModuleRecord>(as<JSCellButterfly>(sources)->get(i)));
        if (record->isPythonModule() && !sources)
            result.append(record);
#if ENABLE(AOT)
        if (AOT::StarExportTargets targets; auto* compiled = AOT::compiledModule(vm(), record))
            compiled->appendDynamicStarTargets(targets), targets.reverse(), pending.appendVector(targets);
#endif
        for (auto star = record->starExportEntries().rbegin(); star != record->starExportEntries().rend(); ++star)
            pending.append(record->hostResolveImportedModule(record->realm(), Identifier::fromUid(vm(), star->first.get()), star->second));
    }
    return result;
}
bool getExport(JSObject* object, AbstractModuleRecord* root, PropertyName name, PropertySlot& slot)
{
    TRY_KEEPING(object->vm().pythonRuntime && !slot.isVMInquiry());
    FromJS scope;
    constexpr unsigned attributes = static_cast<unsigned>(PropertyAttribute::DontDelete);
    for (JSString* text = strOf(name); auto* record : recordsOfPython(root)) {
        JSValue module = TRY_OR(continue, TRY(moduleOf(record)));
        if (record != root && (name == names().defaultKeyword || !TRY(exportsToStar(module, text))))
            continue;
        if (name == names().defaultKeyword || (isGlobalOf(module, text) && !isGuarded(asObject(module)) && as<PyModule>(module)->dict->get(text))) {
            Binding binding(TRY(bindingFor({ &record, 1 }, Identifier::fromUid(vm(), name.uid()), false)));
            return binding.fill() && binding.value() && (slot.setValueModuleNamespace(object, attributes, binding.value(), binding.record->moduleEnvironment(), binding.offset), true);
        }
        JSValue value = TRY(equalStrings(text, "module.exports") ? module : name == names().then || name == names().toJSON || ty().module->lookup(text) ? JSValue() : TRY(getOptionalAttr(module, text)));
        return slot.setValue(object, attributes, lent(value)), true;
    }
    return false;
}
void addExportedNames(AbstractModuleRecord* root, Vector<Identifier>& result)
{
    TRY_VOID(root->vm().pythonRuntime);
    FromJS scope;
    for (auto* record : recordsOfPython(root)) {
        JSValue module = TRY_OR(continue, TRY_VOID(moduleOf(record)));
        for (JSValue name : asList(TRY_VOID(call(supportAttr(ID(exported_names)), module, pyBool(record != root))))->span())
            result.append(Identifier::fromUid(vm(), atomOf(asStr(name))));
    }
}

enum Place { Project, Package, Library };
static Place placeOf(JSValue path) { return !isStr(path) ? Library : view(asStr(path)).contains("/site-packages"_s) ? Package : view(asStr(path)).startsWith("<frozen "_s) || view(asStr(path)).startsWith(StringView::fromLatin1(embeddedPrefix)) || view(asStr(path)).startsWith(view(asStr(rt().initialSys->get(ID(_stdlib_dir))))) ? Library : Project; }
static bool isInLibrary(JSValue path) { return placeOf(path) != Project; }
PY_STATIC(registry)
PY_TYPE(JavaScriptFinder, "js.JavaScriptFinder", PyInstance, object, DisallowInstantiation)
STATICMETHOD(JavaScriptFinder, find_spec, "(fullname, path=None, target=None)")(JSString* name, JSValue path, JSValue target)
{
    TRY_OR(return None, !rt().ownsVM || equalStrings(name, "js"));
    auto bundled = [](JSString* key) { JSValue found = embedder.bundledModules(global())->getDirect(vm(), PropertyName(atomOf(key))); return found && found.isString() ? found : JSValue(); };
    JSValue specifier = equalStrings(name, "js") || equalStrings(name, "node") || equalStrings(name, "bun") ? name : isNone(path) ? bundled(name) : JSValue();
    auto importer = frameInfoAt();
    while (importer && view(asStr(importer->code->filename)).contains("importlib"_s) && (!isPartOfSupport(importer->function) || importer->function->globals == registry()))
        importer = importer->caller();
    // Libraries try to import what may not be there. They also import what they are told to.
    bool isLazy = isDict(orNone(rt().statedImporter)), isProbe = isLazy && isInLibrary(asDict(rt().statedImporter)->get(ID(__file__)) ?: emptyStr()), isBelowPackage = false;
    for (; target != True && !isLazy && importer && isInLibrary(importer->code->filename) && !isPartOfSupport(importer->function); importer = importer->caller()) {
        isBelowPackage |= placeOf(importer->code->filename) == Package;
        isProbe |= importer->code->instructionAt(importer->lasti / 2).op == Op::IMPORT_NAME || std::ranges::any_of(importer->code->constants->span(), [&](JSValue text) { return text.isString() && view(asStr(text)).left(view(asStr(text)).find('.')) == view(name); });
    }
    if (!specifier && isNone(path) && (isProbe || TRY(contains(rt().initialSys->get(ID(stdlib_module_names)), name))))
        return None;
    JSString* tail = Str(name).substring(Str(name).reverseFind('.') + 1);
    FOR_EACH(entry, isNone(path) ? TRY(sysAttr(ID(path))) : path) {
        if (!specifier && !isNone(path) && isStr(entry))
            specifier = bundled(format("%U/%U", entry, tail));
        if (!specifier && Str(tail).find('/') < 0 && Str(tail).find(':') < 0 && Str(tail).find('\0') < 0 && !isInLibrary(entry))
            specifier = embedder.resolve(global(), asStr(entry), tail, isNone(path));
        if (specifier && specifier != name && isBelowPackage && isNone(path) && view(asStr(specifier)).contains("/node_modules/"_s))
            return None;
    }
    return specifier ? call(importAttr(ID(_js), ID(make_spec)), name, specifier) : None;
}
JSValue javaScriptFinder() { return TYPE(JavaScriptFinder); }
// A directory is found before the module that has its name.
JSValue executorOfNamespaces()
{
    static constexpr MethodDef execute { "exec_module", [](JSValue, const Args& args) -> JSValue {
        JSValue spec = TRY(checkPositional("exec_module", args.size(), 1, 1) ? getAttr(args[0], ID(__spec__)) : JSValue()), name = isNone(spec) ? None : TRY(getAttr(spec, ID(name)));
        TRY_OR(return None, name.isString());
        ssize dot = Str(asStr(name)).reverseFind('.');
        JSValue parent = dot > 0 ? TRY(getOptionalItem(rt().modules, Str(asStr(name)).substring(0, dot))) : JSValue();
        JSValue other = TRY(JavaScriptFinder_find_spec(asStr(name), parent ? TRY(getAttr(parent, ID(__path__))) : None, None));
        return isNone(other) ? None : call(supportAttr(ID(fill_namespace)), args[0], other);
    } };
    return newBuiltin(execute, None);
}

DEF(_js, resolve, "($module, specifier, directory, /)")(JSString* specifier, JSString* directory) { return rt().ownsVM ? None : orNone(embedder.resolveSpecifier(global(), specifier, directory)); }
static CyclicModuleRecord* recordOf(JSString* origin) { return dynamicDowncast<CyclicModuleRecord>(TRY(rt().ownsVM ? nullptr : embedder.recordOf(global(), origin))); }
static JSValue load(JSString* specifier, JSString* referrer, bool isAsync)
{
    if (auto* record = isAsync ? nullptr : recordOf(specifier); record && (isWaiting(record) || record->status() == CyclicModuleRecord::Status::Evaluating) && takes(record))
        return checked(record->moduleNamespaceObject(global()));
    TRY(!hasError());
    SetForScope callers(rt().unseenCallers, Callers::Async);
    return rt().ownsVM ? raise(ty().ImportError, "module %U does not support loading in subinterpreters", specifier) : checked((Departure(), embedder.require(global(), specifier, referrer, isAsync, rt().firstOrderToWaitFor.value_or(0) && isMainThread())));
}
DEF(_js, require, "($module, specifier, referrer, /)")(JSString* specifier, JSString* referrer) { return load(specifier, referrer, false); }
PY_STATIC(partial)
Root<JSValue>& partialModules() { return partial(); }
DEF(_js, future_for_module, "($module, promise, /)")(JSValue promise) { return promise.inherits<JSPromise>() ? futureForModule(as<JSPromise>(promise)) : promise; }
DEF(_js, load_module, "($module, module, name, origin, /)")(JSValue module, JSString* name, JSString* origin) // Returns what to wait for.
{
    SetForScope order(rt().firstOrderToWaitFor, rt().firstOrderToWaitFor.value_or(0));
    SetForScope isPartial(rt().hasTakenPartialModule, false);
    auto* record = recordOf(origin);
    auto* root = record && record->cycleRoot() ? record->cycleRoot() : record;
    if (root != record && root->evaluationError())
        return restoreError(exceptionFromThrownValue(root->evaluationError()));
    for (auto* awaited : { root, record }) {
        if (awaited && isWaiting(awaited) && !takes(awaited) && TRY(!hasError()))
            return awaited->completion(global());
    }
    JSValue exports = load(origin, STR("/"), false);
    if (!exports && (record = recordOf(origin)) && isWaiting(record) && swallow(ty().TypeError))
        return record->completion(global());
    return noneIf(exports && setAttr(module, ID(__js__), exports) && (!rt().hasTakenPartialModule || view(name).startsWith('<') || asDict(partialModules() ?: (partialModules() = newDict()))->set(name, module)));
}

// What the loader has of a module is a pair: what holds it, and the modules that Python has got from that by name.
static AbstractModuleRecord* recordIn(JSValue held) { return isTuple(held) && asTuple(held)->size() == 2 && asTuple(held)->at(0).isCell() ? dynamicDowncast<AbstractModuleRecord>(asTuple(held)->at(0)) : nullptr; }
static CyclicModuleRecord* recordOfPythonIn(JSValue held) { return recordIn(held) && recordIn(held)->isPythonModule() ? as<CyclicModuleRecord>(recordIn(held)) : nullptr; }
static bool isBelowImportlib(const std::optional<FrameInfo>& frame) { return frame && frame->function->globals == as<PyModule>(rt().importlib)->dict && equalStrings(asStr(frame->code->name), "_call_with_frames_removed"); }
DEF(_js_registry, entries, "($module, key, creates=0, /)")(JSString* key, int creates)
{
    JSObject* holder = (Departure(), embedder.holderOf(global(), key, creates));
    JSWeakMap* pairs = TRY_OR(return checked(None), holder ? WEAK_MAP : nullptr);
    if (!pairs->has(holder))
        pairs->set(vm(), holder, lent(tupleOf(holder, newDict())));
    return pairs->get(holder);
}
DEF(_js_registry, is_loaded, "($module, held, /)")(JSValue held)
{
    auto* cyclic = recordIn(held) ? dynamicDowncast<CyclicModuleRecord>(recordIn(held)) : nullptr;
    return pyBool(recordOfPythonIn(held) ? partOf(cyclic, jsNumber(IsPartial)) == jsBoolean(false) : cyclic ? cyclic->isSCCEvaluated() && !cyclic->evaluationError() : recordIn(held) ? !!recordIn(held)->moduleEnvironmentMayBeNull() : !isNone(held));
}
DEF(_js_registry, did_load, "($module, held, module, /)")(JSValue held, JSValue module)
{
    auto* record = TRY_OR(return None, recordOfPythonIn(held));
    if (record->status() == CyclicModuleRecord::Status::Unlinked || record->status() == CyclicModuleRecord::Status::Linked)
        record->setStatus(CyclicModuleRecord::Status::Evaluated), record->setCycleRoot(vm(), record);
    return record->status() == CyclicModuleRecord::Status::Evaluated && partOf(record, jsNumber(IsPartial)) != jsBoolean(false) ? noneIf(takeModule(record, module)) : None;
}
DEF(_js_registry, add_import, "($module, held, key, /)")(JSValue held, JSString* key) { return TRY_OR(return None, recordOfPythonIn(held))->resolvedRequests().add({ atomOf(key), ScriptFetchParameters::Type::JavaScript }, atomOf(key)), None; }
DEF(_js_registry, module_of, "($module, held, /)")(JSValue held) { return orNone(partOf(TRY_OR(return None, recordOfPythonIn(held)), jsNumber(Module))); }
DEF(_js_registry, key_of, "($module, held, /)")(JSValue held) { return newStr(TRY_OR(return None, recordIn(held))->moduleKey().string()); }
DEF(_js_registry, is_namespace, "($module, value, /)")(JSValue value) { return pyBool(hasJSType(value, ModuleNamespaceObjectType)); }
DEF(_js_registry, is_python, "($module, value, /)")(JSValue value) { return pyBool(hasJSType(value, ModuleNamespaceObjectType) && as<JSModuleNamespaceObject>(value)->moduleRecord()->isPythonModule()); }
DEF(_js_registry, is_native, "($module, cls, /)")(PyType* type) { return pyBool(!type->slotsFollowDict || type->has(ImmutableType)); }
DEF(_js_registry, is_routine, "($module, value, /)")(JSValue value) { return pyBool(isRoutine(value)); }
DEF(_js_registry, extends_python, "($module, value, /)")(JSValue value) { return pyBool(isProperType(value) && derivesFromPython(value)); }
DEF(_js_registry, replacement, "($module, key=None, /)")(JSValue key) { return pyInt(static_cast<int>(embedder.replacementOf(global(), isStr(key) ? asStr(key) : nullptr))); }
DEF(_js_registry, redirect, "($module, key, importer, /)")(JSString* key, JSString* importer) { return checked((Departure(), embedder.redirect(global(), key, importer))); }
DEF(_js_registry, exports_before_patch, "($module, key, /)")(JSString* key) { return checked((Departure(), embedder.exportsBeforePatch(global(), key))); }
DEF(_js_registry, key_of_file, "($module, path, /)")(JSString* path) { return embedder.keyOfFile(global(), path); }
DEF(_js_registry, spy_on, "($module, key, name, /)")(JSValue key, JSString* name) { return key.isString() ? orNone(embedder.spyOn(global(), asStr(key), atomOf(name))) : None; }
DEF(_js_registry, place_of, "($module, path, /)")(JSValue path) { return pyInt(placeOf(path)); }
DEF(_js_registry, retried, "($module, /)")() { return orNone(rt().retriedImport); }
DEF(_js_registry, is_leaving, "($module, /)")() { return pyBool(!!rt().unfinishedImport); }
DEF(_js, import_on_access, "($module, name, /)")(JSString* name) { return noneIf(importOnAccess(name)); }
DEF(_js, abandon_import, "($module, name, /)")(JSString* name) { return abandonImport(name) ? True : hasError() ? JSValue() : False; }
DEF(_js_registry, import_plainly, "($module, name, names=None, /)")(JSString* name, JSValue names) { return importPlainly(name, unlessNone(names)); }
DEF(_js_registry, running_modules, "($module, /)")()
{
    PyList* result = newList();
    for (auto frame = frameInfoAt(); frame; frame = frame->caller())
        TRY(!equalStrings(asStr(frame->code->name), "<module>") || result->append(frame->function->globals));
    return result;
}
DEF(_js_registry, find_importer, "($module, is_by_call, /)")(bool isByCall) // Its globals, or the key that JavaScript imports.
{
    for (auto frame = rt().statedImporter ? std::nullopt : frameInfoAt(); frame; frame = frame->caller()) {
        if (frame->function == supportAttr(ID(import_from_js)))
            return orNone(frame->slot(0));
        if (placeOf(frame->code->filename) == Library && (frame->code->instructionAt(frame->lasti / 2).op == Op::IMPORT_NAME || equalStrings(asStr(frame->code->name), "<module>")))
            return None;
        JSValue file = view(asStr(frame->code->filename)).startsWith("<frozen importlib"_s) ? JSValue() : frame->function->globals->get(ID(__file__));
        if (file && isStr(file) && !(isByCall && placeOf(file) == Library))
            return frame->function->globals.get();
    }
    return rt().statedImporter ?: False;
}
DEF(_js_registry, needs_watching, "($module, name, is_by_call=False, /)")(JSValue name, bool isByCall)
{
    auto frame = frameInfoAt();
    while (frame && frame->function->globals == registry())
        frame = frame->caller();
    if (isBelowImportlib(frame) && !(frame->caller() && equalStrings(asStr(frame->caller()->code->name), "_handle_fromlist")))
        return False;
    if (bool isNew = TRY(contains(supportAttr(ID(orphans)), name)) || !TRY(getOptionalItem(rt().modules, name)); isNew || rt().watchedImports == WatchedImports::First)
        return pyBool(isNew);
    return pyBool(isByCall || embedder.replacementOf(global(), nullptr) != Replacement::None || !(rt().statedImporter == None || (frame && isInLibrary(frame->code->filename) && !isBelowImportlib(frame))) || asDict(supportAttr(ID(tainted)))->size() || TRY(asDict(supportAttr(ID(current)))->contains(name)));
}
Maybe importWatched(JSValue name, JSValue fromList) { return TRY(_js_registry_needs_watching(name, false)) == True ? TRY(call(supportAttr(ID(watched_import)), name, isBelowImportlib(frameInfoAt()) ? True : fromList, _js_registry_find_importer(false))) : JSValue(); }
PY_MODULE(_js_registry, "_js.registry")(PyModule*) { return true; }
extern const ModuleSpec _js_registry_moduleSpec;
struct InOneStep {
    InOneStep() { vm().recountPythonFrames(); }
    DeferTerminationForAWhile deferTermination { vm() };
    SetForScope<bool> isUnobserved { rt().isUnobserved, true }, hasMemory { rt().asksForMemory, false };
    SetForScope<int> isNotTraced { rt().tracingDepth, 1 }, hasRoom { rt().recursionLimit, saturatingSum<int>(rt().recursionLimit, 50) };
};
static bool watchImports(WatchedImports which)
{
    if (which <= rt().watchedImports || rt().ownsVM || registry())
        return rt().watchedImports = std::max(rt().watchedImports, registry() ? which : WatchedImports::None), true;
    auto* code = as<PyCode>(TRY(hasStackToStart(vm()) || stackOverflow("") ? libraryCode("_js_registry", true) : JSValue()));
    JSValue loaderOfExtensions = TRY(importAttr(ID(_frozen_importlib_external), ID(ExtensionFileLoader)));
    if (InOneStep inOneStep; !registry()) {
        PyDict* globals = asDict(registry() = asDict(support())->copy());
        replaceFilename(code, code->filename, STR("<frozen importlib._bootstrap>"));
        globals->merge(as<PyModule>(createModule(_js_registry_moduleSpec))->dict, PyDict::Merge::Override), globals->set(ID(__name__), ID(js)), globals->set(ID(current), newDict()), globals->set(ID(tainted), newDict()), globals->set(ID(orphans), newSet());
        globals->set(STR("bootstrap"), rt().importlib), globals->set(STR("JavaScriptFinder"), javaScriptFinder()), globals->set(ID(ExtensionFileLoader), loaderOfExtensions);
        if (hasError() || !SUCCEEDS(evalCode(code, globals, globals)))
            printError(), fatalError("cannot import _js");
        for (JSString* name : { ID(import_module), ID(import_python), ID(import_copy), ID(spy_on), ID(import_from_js) })
            asDict(exported())->set(name, globals->get(name));
        asDict(support())->merge(globals), rt().watchedImports = which;
    }
    return vm().recountPythonFrames(), !!call(supportAttr(ID(begin_to_watch)));
}
JSValue callRegistry(VM& vm, ASCIILiteral function, std::initializer_list<JSValue> arguments)
{
    TRY_KEEPING(vm.pythonRuntime);
    FromJS scope;
    TRY(!rt().isFinalizing && !rt().ownsVM && seeJavaScript() && watchImports(std::max(embedder.importsToWatch(global()), WatchedImports::First)));
    rt().loadsAgain |= function == "sweep"_s;
    return lent(apply(supportAttr(intern(function.characters())), Args(Values(arguments.begin(), arguments.size()))));
}

DEF(_js, peek, "($module, origin, /)")(JSString* origin) { return SetForScope(rt().firstOrderToWaitFor, INT64_MAX), load(origin, STR("/"), false); }
DEF(_js, import_, "($module, specifier, referrer, /)")(JSString* specifier, JSString* referrer) { return load(specifier, referrer, true); }
#if ENABLE(AOT)
DEF(_js, machine_code, "($module, program, /)")(PyList* program) { return compileProgram(program); }
#endif
DEF(_js, wait_for_module, "($module, name, /)")(StrObject name) { return noneIf(waitForModule(name, false)); }
DEF(_js, run_module, "($module, start, globals, /)")(JSValue start, PyDict* globals) { return noneIf(runModuleBody(globals, nullptr, true, [&] { return call(start); })); }
DEF(_js, futures_holding_up, "($module, promise, /)")(JSValue promise) { return futuresHoldingUp(promise); }
DEF(_js, run_as_guest, "($module, /)")() { return runEventLoopAsGuest(); }
DEF(_js, typeof, "($module, value, /)")(JSValue value) { return jsTypeStringForValue(global(), value); }
DEF(_js, unwrap, "($module, result, /)")(JSValue result) { return valueOfResult(result) ?: hasError() ? JSValue() : raiseStopIteration(None); }
DEF(_js, as_exception, "($module, value, /)")(JSValue value) { return exceptionFromThrownValue(value); }
DEF(_js, as_thrown, "($module, /, *args)")(Values args)
{
    TRY(checkPositional("throw", args.size(), 1, 3) && (args.size() == 1 || warn(ty().DeprecationWarning, STR("the (type, exc, tb) signature of throw() is deprecated, use the single-arg signature instead."), 2)));
    return args.size() == 1 && !isExceptionClass(args[0]) && !isException(args[0]) ? args[0] : raiseArguments(args) ? thrownValueFromException(takeError()) : JSValue();
}
DEF(_js, text_of, "($module, key, /)")(JSString* key) // True under no key, if there are any.
{
    auto find = [](JSValue key) { return rt().ownsVM ? JSValue() : embedder.bundledModules(global())->getDirect(vm(), PropertyName(atomOf(format("\2%U", key)))); };
    return orNone(find(key) ?: find(emptyStr()) && view(key).startsWith('/') ? find(embedder.keyOfFile(global(), key)) : JSValue());
}
JSValue loaderOfText(JSString* name, JSString* file) { return TRY(isTrue(_js_text_of(file))) && seeJavaScript() ? call(supportAttr(ID(TextLoader)), name, file) : JSValue(); }
DEF(_js, path_of_script, "($module, path, /)")(JSString* path) { return jsString(vm(), embedder.respell(view(path).toString(), true)); }
DEF(_js, is_bundled, "($module, origin, /)")(JSString* origin) { return pyBool(!!embedder.bundledModules(global())->getDirect(vm(), Identifier::fromString(vm(), makeString('/', '\0', view(origin))))); }
DEF(_js, model_of, "($module, function, /)")(JSValue value) { return unlessNone(modelOf(value)) ?: value; }
DEF(_js, descriptor_of, "($module, function, /)")(JSValue value) { return orNone(descriptorOfForm(value)); }
DEF(_js, is_foreign, "($module, value, /)")(JSValue value) { return pyBool(isForeign(value)); }
template<typename T> static JSValue parametersIn(const String& text)
{
    ParserArena arena;
    Lexer<T> lexer(vm(), JSParserBuiltinMode::NotBuiltin, JSParserScriptMode::Classic);
    SourceCode source = makeSource(text, { }, SourceTaintedOrigin::Untainted);
    lexer.setCode(source, &arena);
    PyList* result = nullptr;
    Vector<JSTokenType, 16> open;
    bool isClass = false, isInside = false, mayStart = true, startsMember = false;
    JSToken token, last;
    auto textOf = [&](auto& token) { return StringView(text).substring(token.m_startPosition.offset, token.m_endPosition.offset - token.m_startPosition.offset); };
    auto endsOperand = [&] { return (last.m_type >= INTEGER && last.m_type <= REGEXP && (last.m_type != TEMPLATE || last.m_data.isTail)) || last.m_type == CLOSEPAREN || last.m_type == CLOSEBRACKET || last.m_type == THISTOKEN || isUpdateOp(last.m_type); };
    for (auto& type = token.m_type; last = token, (type = lexer.lex(&token, last.m_type == DOT ? OptionSet { LexerFlags::IgnoreReservedWords } : OptionSet<LexerFlags> { }, false)) != EOFTOK;) {
        if ((type == DIVIDE || type == DIVEQUAL) && !endsOperand())
            type = lexer.scanRegExp(&token, type == DIVIDE ? 0 : '=');
        if (type == BACKQUOTE || ((type == CLOSEBRACE || type == CLOSEPAREN || type == CLOSEBRACKET) && !open.isEmpty() && open.takeLast() == TEMPLATE))
            type = lexer.scanTemplateString(&token, Lexer<T>::RawStringsBuildMode::BuildRawStrings);
        TRY_OR(return None, !(type & CanBeErrorTokenFlag));
        isClass |= open.isEmpty() && last.m_type == CLASSTOKEN && type != OPENPAREN;
        if (open.isEmpty() && type == ARROWFUNCTION)
            return listOf(tupleOf(pyInt(0), newStr(textOf(last).toString())));
        if (open.isEmpty() && type == OPENBRACE)
            result = nullptr;
        if (isInside && !(isInside = open.size() > isClass) && !isClass)
            return result;
        if (isInside)
            TRY(result->append(tupleOf(pyInt(open.size() - isClass - 1), newStr(textOf(token).toString()))));
        else if (type == OPENPAREN && open.size() == isClass && mayStart)
            isInside = result = newList();
        mayStart = !isClass || ((startsMember || (lexer.hasLineTerminatorBeforeToken() && endsOperand())) && (type == IDENT || type == STRING) && *token.m_data.ident == names().constructor);
        startsMember = type == OPENBRACE || type == CLOSEBRACE || type == SEMICOLON;
        if (type == OPENBRACE || type == OPENPAREN || type == OPENBRACKET || (type == TEMPLATE && !token.m_data.isTail))
            open.append(type);
    }
    return orNone(result);
}
DEF(_js, parameters_of, "($module, function, /)")(JSValue function) // Tokens with their depth, the number of bound arguments, and whether `arguments` is used.
{
    ssize bound = 0;
    for (function = function.isObject() ? unproxied(asObject(function)) : function; function.inherits<JSBoundFunction>(); function = unproxied(as<JSBoundFunction>(function)->targetFunction()))
        bound += as<JSBoundFunction>(function)->boundArgsLength();
    String text = function.inherits<JSFunction>() ? view(TRY(as<JSFunction>(function)->toString(global()))).toString() : String();
#if ENABLE(AOT)
    if (function.isCell() && isCompiledCalleeType(function.asCell()->type()))
        text = view(asStr(TRY(AOT::CompiledCallee::sourceText(global(), asObject(function))))).toString();
#endif
    size_t native = text.reverseFind("[native code]"_s);
    return tupleOf(text.isEmpty() || (native != notFound && native + 16 > text.length()) ? None : TRY(text.is8Bit() ? parametersIn<Latin1Character>(text) : parametersIn<char16_t>(text)), pyInt(bound), pyBool(text.contains("arguments"_s)));
}
DEF(_js, overridden_by, "($module, function, /)")(JSValue function) { return orNone(overriddenBy(function)); }
DEF(_js, owner_of, "($module, function, /)")(JSValue function) { return ownerOfMethod(function); }
DEF(_js, new_proxy, "($module, handler, /)")(JSValue handler) { return checked(ProxyObject::create(global(), constructEmptyObject(global()), lent(handler))); }
DEF(_js, origin_of, "($module, function, /)")(JSValue value)
{
    LineColumn position { 1, 1 };
    String file = "<js>"_s;
    if (auto* executable = hasJSType(value, JSFunctionType) && !as<JSFunction>(value)->isHostOrBuiltinFunction() ? as<JSFunction>(value)->jsExecutable() : nullptr) {
        position = { static_cast<unsigned>(executable->firstLine()), executable->startColumn() }, file = executable->sourceURL();
        if (auto& remap = vm().computeLineColumnWithSourcemap())
            remap(vm(), executable->source().provider(), position, file);
    }
#if ENABLE(AOT)
    if (value.isCell() && isCompiledCalleeType(value.asCell()->type()))
        std::tie(file, position) = AOT::placeOfDefinition(value.asCell());
#endif
    return tupleOf(newStr(file.isEmpty() ? "<eval>"_s : file), pyInt(position.line));
}
DEF(_js, define, "($module, object, key, descriptor, /)")(JSValue object, JSValue key, JSValue value)
{
    if (!hasJSType(object, FinalObjectType) || !(key.isSymbol() || (key.isString() && isIdentifier(asStr(key)))))
        return typeError("define() takes a plain object and a name");
    JSValue form = typeOf(value)->tp_descr_get && !isForeign(value) ? markAsTranslation(formOf(value)) : lent(value);
    Identifier name = key.toPropertyKey(global());
    return form.isGetterSetter() ? asObject(object)->putDirectAccessor(global(), name, as<GetterSetter>(form), PropertyAttribute::DontEnum | PropertyAttribute::Accessor) : asObject(object)->putDirect(vm(), name, form, dontEnum), None;
}
DEF(_js, method_of, "($module, function, is_static, /)")(JSValue function, bool isStatic) { return methodToDecorate(function, isStatic); }
DEF(_js, property_for, "($module, member, /)")(JSValue member)
{
    JSValue form = member.isObject() && (!isForeign(member) || takesSelf(member)) ? formOf(member) : member;
    if (form != member && form.isObject())
        asObject(form)->setPrototypeDirect(vm(), member);
    PropertyDescriptor property;
    property.setDescriptor(form, dontEnum | (form.isGetterSetter() ? PropertyAttribute::Accessor : PropertyAttribute::None));
    return constructObjectFromPropertyDescriptor(global(), property);
}
DEF(_js, with_this, "($module, function, name, /)")(JSValue function, JSString* name) { return functionFor(function, host<callDescriptor>, view(name).toString()); }

DEF(_js, adopt_methods, "($module, cls, abstract, names, /)")(PyType* type, JSValue abstract, PyList* methods)
{
    TRY_OR(return type, isType(abstract));
    for (JSValue name : *methods->toTuple()) {
        if (JSValue method = isStr(name) ? asType(abstract)->lookup(name) : JSValue())
            TRY(setAttr(type, name, method));
    }
    return addToRegistry(abstract, asType(abstract)->lookup(ID(_abc_impl)), type) || !hasError() ? type : JSValue();
}
DEF(_js, create, "($module, prototype, /)")(JSValue prototype) { return isForeign(prototype) && prototype.isObject() ? asObject(prototype)->didBecomePrototype(vm()), constructEmptyObject(global(), asObject(prototype)) : typeError("create() takes an object"); }
DEF(_js, symbol_for, "($module, name, /)")(JSString* name) { return Symbol::create(vm(), vm().symbolRegistry().symbolForKey(view(name).toString())); }
DEF(_js, state_of, "($module, value, /)")(JSValue value)
{
    TRY_OR(return None, hasJSType(value, JSGeneratorType) || hasJSType(value, JSAsyncGeneratorType) || hasJSType(value, JSPromiseType));
    int state = hasJSType(value, JSGeneratorType) ? as<JSGenerator>(value)->state() : hasJSType(value, JSAsyncGeneratorType) ? as<JSAsyncGenerator>(value)->state() : as<JSPromise>(value)->status() == JSPromise::Status::Pending ? 1 : -1;
    return intern(state > 0 ? "SUSPENDED" : !state ? "CREATED" : state == -2 ? "RUNNING" : "CLOSED");
}
DEF(_js, weak_map, "($module, /)")() { return JSWeakMap::create(vm(), JSWeakMap::createStructure(vm(), global(), WeakMapPrototype::create(vm(), global(), WeakMapPrototype::createStructure(vm(), global(), jsNull())))); }
DEF(_js, go_on_awaiting, "($module, thenable, /)")(JSValue value) { return value.isObject() ? goOnAwaiting(asObject(value)) : typeError("an object is required"); }
DEF(_js, advance, "($module, iterator, place, value, /)")(JSValue iterator, JSValue place, JSValue value) { return advance(iterator, place, value, true); }
DEF(_js, own, "($module, object, key, name, place=None, /)")(JSValue object, JSValue key, JSString* name, JSValue place)
{
    JSValue method = typeOf(object = ownerOfState(object))->involvesJS && (key.isString() || key.isSymbol()) ? methodOfPython(object, key.toPropertyKey(global()), orNone(place), name) : namesakeOf(typeOf(object)->lookup(name)) ?: typeOf(object)->lookup(name);
    return !method ? lacks(object, name) : typeOf(method)->tp_descr_get ? typeOf(method)->tp_descr_get(method, object, typeOf(object)) : method;
}
DEF(_js, unboxed, "($module, object, /)")(JSValue object)
{
    JSValue box = object.isObject() ? unproxied(asObject(successorOf(object))) : object;
    return box.inherits<NumberObject>() || box.inherits<BooleanObject>() || box.inherits<BigIntObject>() ? as<JSWrapperObject>(box)->internalValue() : typeError("'%T' object has no value", object);
}
DEF(_js, resolved, "($module, value, /)")(JSValue value) { return Departure(), JSPromise::resolvedPromise(global(), lent(value)); }
DEF(_js, rejected, "($module, value, /)")(JSValue value) { return Departure(), JSPromise::rejectedPromise(global(), lent(value)); }

// Whatever programs have done to the global object.
static PyDict* originals()
{
    JSGlobalObject* realm = global();
    PyDict* result = newDict();
    auto nameOf = [](JSObject* function) { return function->type() == JSFunctionType ? as<JSFunction>(function)->name(vm()) : as<InternalFunction>(function)->name(); };
    for (JSObject* constructor : std::initializer_list<JSObject*> { realm->objectConstructor(), realm->promiseConstructor(), realm->arrayConstructor(), realm->setConstructor(), realm->mapConstructor(), realm->iteratorConstructor(), realm->m_stringConstructor.get(), realm->numberObjectConstructor(), realm->dateConstructor(), realm->typedArrayConstructor(TypeUint8),
        realm->errorConstructor(), realm->m_typeErrorStructure.constructor(realm), realm->m_syntaxErrorStructure.constructor(realm), realm->m_referenceErrorStructure.constructor(realm), realm->m_rangeErrorStructure.constructor(realm), realm->m_aggregateErrorStructure.constructor(realm) })
        result->set(intern(newStr(nameOf(constructor))), constructor), result->set(newStr(makeString(nameOf(constructor), ".prototype"_s)), constructor->getDirect(vm(), names().prototype));
    for (JSObject* holder : std::initializer_list<JSObject*> { ReflectObject::create(vm(), realm, ReflectObject::createStructure(vm(), realm, jsNull())), ObjectConstructor::create(vm(), realm, ObjectConstructor::createStructure(vm(), realm, jsNull()), realm->objectPrototype()) }) {
        for (ASCIILiteral name : { "get"_s, "set"_s, "has"_s, "apply"_s, "ownKeys"_s, "assign"_s, "defineProperty"_s, "deleteProperty"_s, "hasOwn"_s, "isExtensible"_s, "keys"_s, "getOwnPropertyNames"_s }) {
            if (JSValue function = holder->get(realm, Identifier::fromString(vm(), name)); function.isObject())
                result->set(intern(newStr(name.characters())), function);
        }
    }
    return result->set(STR("values"), realm->arrayProtoValuesFunction()), result->set(STR("generator"), realm->generatorPrototype()), result->set(STR("async_generator"), realm->asyncGeneratorPrototype()), result;
}

bool hasStackToStart(VM& vm) { return static_cast<char*>(currentStackPointer()) - (ASAN_ENABLED ? 1024 : 192) * KB > vm.softStackLimit(); }
static void start(PyModule*, PyCode*);
PY_MODULE(_js, "_js")(PyModule* module)
{
    if (exported())
        return module->dict->merge(asDict(exported()), PyDict::Merge::KeepExisting);
    for (auto [from, imported] : { std::pair { "_collections_abc", "MutableMapping MutableSequence Sequence KeysView"_s }, { "_contextvars", "ContextVar"_s }, { "_frozen_importlib", "ModuleSpec _call_with_frames_removed _find_spec _gcd_import _handle_fromlist _init_module_attrs _load _lock_unlock_module _module_locks sys"_s }, { "_frozen_importlib_external", "PathFinder SourceFileLoader spec_from_file_location _path_isdir _path_isfile _path_split _os"_s } }) {
        for (StringView name : StringView(imported).split(' '))
            TRY(module->dict->set(intern(newStr(name.toString())), TRY(importAttr(newStr(from), intern(newStr(name.toString()))))));
    }
    auto bufferLines = [](JSValue yes) -> JSValue { return apply(TRY(getAttr(TRY(sysAttr(ID(__stdout__))), ID(reconfigure))), Args(&yes, 0, tupleOf(ID(line_buffering)))); };
    TRY(SUCCEEDS(bufferLines(True)) || swallow(ty().Exception));
    auto* code = as<PyCode>(TRY(libraryCode("_js_support", true)));
    TRY(willUseEventLoop() && (hasStackToStart(vm()) || stackOverflow("")));
    if (settle(), exported())
        return module->dict->merge(asDict(exported()), PyDict::Merge::KeepExisting);
    return start(module, code), vm().recountPythonFrames(), shareVariables() && visitLoopOfMainThread() && (rt().ownsVM || watchImports(embedder.importsToWatch(global())));
}
bool isPartOfSupport(PyFunction* function) { return rt().seesJavaScript && equalStrings(asStr(function->code()->filename), "<frozen importlib._bootstrap>") && function->globals->get(ID(__name__)) == ID(js); }
extern TypeSpec array_spec, datetime_spec;
static void start(PyModule* module, PyCode* code)
{
    InOneStep inOneStep;
    addForeignTypes(module) && module->add("mixins", newDict()) && module->add("twins", newDict()) && module->add("custom", _js_symbol_for(STR("nodejs.util.inspect.custom"))) && module->add("builtins", newDict()) && module->add("prototypes", newDict()) && module->add("keywords", newSet()) && module->add("globalThis", global()->globalThis()) && module->add("null", jsNull());
    PyDict* globals = module->dict->copy();
    globals->set(ID(__builtins__), rt().initialBuiltins->copy()), globals->set(STR("originals"), originals()), globals->set(STR("ModuleType"), ty().module), globals->set(STR("Namespace"), typeOf(newNamespace()));
    for (PyType* type : { TYPE(array), TYPE(datetime), ty().function, ty().generator, ty().coroutine, ty().async_generator })
        globals->set(type->nameObject(), type);
    globals->set(STR("UTC"), utcZone());
    support() = exported() = globals;
    RELEASE_ASSERT(!Options::useLOLJIT());
    vm().javaScriptSeesNoPythonValues.fireAll(vm(), "Python values are shared");
    rt().seesJavaScript = vm().heap.isSharedWithJavaScript = true;
    watchForInterrupts();
    replaceFilename(code, code->filename, STR("<frozen importlib._bootstrap>"));
    if (hasError() || !SUCCEEDS(evalCode(code, globals, globals)))
        printError(), fatalError("cannot import _js");
    // Programs can get at the globals.
    PyDict* own = globals->copy();
    for (JSString* name : { ID(mixins), ID(adapters), ID(twins), ID(builtins), ID(prototypes), ID(keywords) })
        own->set(name, callMethod(own->get(name), ID(copy)));
    for (PyList* classes : { own->values(), asDict(own->get(ID(builtins)))->values() }) {
        for (JSValue value : classes->span())
            isTypeCell(value) && isMixin(asType(value)) && (asType(value)->dict()->pop(ID(__firstlineno__)), asType(value)->dict()->pop(ID(__static_attributes__)), asType(value)->modified(), asType(value)->flags |= ImmutableType);
    }
    (rt().arrayLike = asType(own->get(ID(ArrayLike))))->involvesJS = true, rt().arrayLike->shownAs = ty().list, rt().arrayLike->sq_item = rt().arrayLike->base->sq_item, rt().arrayLike->sq_ass_item = rt().arrayLike->base->sq_ass_item;
    rt().arrayLike->dict()->pop(ID(__module__)), rt().arrayLike->modified();
    support() = own, addPrototypes(), module->dict->merge(globals);
    global()->putDirect(vm(), &asSymbol(_js_symbol_for(STR("python.decorator")))->uid(), FUNCTION("", asDecorator(argument)), dontEnum);
}

JSCell* lentUnlessDead(JSCell* cell) { return isDead(cell) ? nullptr : lent(cell); }

#include "PyInterop.inc"

} // namespace JSC::Py

namespace JSC {

void JSObject::putDirectForPython(VM& vm, PropertyName name, JSValue value, unsigned attributes)
{
    PutPropertySlot slot(this);
    putDirectInternal<PutModeDefineOwnPropertyWithoutHooks>(vm, name, value, attributes, slot);
}

JSObject* JSObject::overlayOfPythonObject(bool createsIt)
{
    JSObject* overlay = Py::overlayOf(this);
    if (!overlay && createsIt && Py::isTypeCell(this))
        Py::invalidateAttributeCaches(Py::asType(this), { });
    if (!overlay && createsIt)
        putDirectForPython(vm(), Py::overlayKey(), overlay = constructEmptyObject(vm(), Py::global()->nullPrototypeObjectStructure()), static_cast<unsigned>(PropertyAttribute::DontEnum));
    return overlay ?: this;
}

// These run no code.
JSValue JSObject::getDirectFromPythonObject(PropertyName name, unsigned* attributesOrNull) const
{
    unsigned ignored, &attributes = attributesOrNull ? *attributesOrNull : ignored;
    auto* self = const_cast<JSObject*>(this);
    if (JSValue value = Py::overlayOf(self) ? Py::overlayOf(self)->getDirect(vm(), name, attributes) : JSValue(); value || name.isSymbol())
        return value;
    Py::PyDict* dict = Py::isAnyDict(self) ? Py::asDict(self) : Py::dictAtHand(self);
    if (!dict)
        return Py::lent(Py::storedProperty(self, name, attributes));
    JSString* key = Py::strOf(name);
    Py::ssize index = dict->isNative() ? Py::indexOfCollidingKey(dict, key, Py::hashStr(key)) : -1;
    JSValue value = index >= 0 ? dict->storedValueOf(dict->table->entries()[index]) : JSValue();
    return attributes = value && value.isGetterSetter() ? static_cast<unsigned>(PropertyAttribute::Accessor) : 0, Py::lent(value);
}

ASCIILiteral JSObject::putDirectToPythonObject(PropertyName name, JSValue value, unsigned attributes)
{
    JSObject* overlay = overlayOfPythonObject(true);
    bool success = value.isGetterSetter() ? overlay->putDirectNonIndexAccessor(vm(), name, Py::as<GetterSetter>(value), attributes) : value.isCustomGetterSetter() ? overlay->putDirectCustomAccessor(vm(), name, value, attributes) : overlay->putDirect(vm(), name, value, attributes);
    return success ? ASCIILiteral() : ReadonlyPropertyChangeError;
}

} // namespace JSC
