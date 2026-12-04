#include "config.h"
#include "PyCode.h"

namespace JSC::Py {

PY_STATIC(lastFilters, &endings[EndOfWarnings])
PY_STATIC(lastOnceRegistry, &endings[EndOfWarnings])
PY_STATIC(lastDefaultAction, &endings[EndOfWarnings])
static JSValue contextVariable() { return LAZY(newContextVar(ID(_warnings_context))); }

static void initializeState()
{
    if (lastFilters())
        return;
    auto filter = [](PyType* category, JSValue action = ID(ignore), JSValue module = None) { return tupleOf(action, None, category, module, pyInt(0)); };
    lastFilters() = listOf(filter(ty().DeprecationWarning, ID(default), ID(__main__)), filter(ty().DeprecationWarning), filter(ty().PendingDeprecationWarning), filter(ty().ImportWarning), filter(ty().ResourceWarning));
    lastOnceRegistry() = newDict();
    lastDefaultAction() = ID(default);
}

static Maybe warningsAttr(JSString* name, bool mayImport = false)
{
    JSValue module = mayImport && !rt().isFinalizing ? importModule(ID(warnings)) : TRY(loadedModule(ID(warnings)));
    return module ? getOptionalAttr(module, name) : !hasError() || swallow(ty().ImportError) ? Maybe(JSValue()) : std::nullopt;
}

static JSValue setting(Root<JSValue>& last, JSString* name, bool (*isValid)(JSValue), PyType* error, const char* message)
{
    JSValue value = TRY(warningsAttr(name)) ?: last;
    return isValid(value) ? (last = value).get() : raise(error, message, value);
}

static Truth matches(JSValue pattern, JSValue text, JSValue filename = { })
{
    if (isNone(pattern) || isExactStr(pattern))
        return isNone(pattern) || (text && TRY(isStr(text) || typeError("Can't compare %.100s and %.100s", pattern, text)) && equalStrings(asStr(pattern), asStr(text)));
    return TIDY(isTrue(TRY(text ? callMethod(pattern, ID(match), text) : call(importAttr(ID(_py_warnings), ID(_match_filename)), pattern, filename))));
}

static JSValue actionFor(JSValue category, JSValue text, int line, JSValue module, JSValue filename, JSValue& item)
{
    JSValue context = unlessNone(contextVarValue(contextVariable()));
    JSValue filters = TRY(context ? getAttr(context, ID(_filters)) : setting(lastFilters(), ID(filters), isList, ty().ValueError, "_warnings.filters must be a list"));
    if (!isList(filters))
        return valueError("_filters of warnings._warnings_context must be a list");
    for (ssize i = 0, mark = pool.size; i < asList(filters)->size(); ++i, drainPool(mark)) {
        item = noted(asList(filters)->at(i));
        if (!isTuple(item) || asTuple(item)->size() != 5)
            return valueError("warnings.%s item %zd isn't a 5-tuple", context ? "_warnings_context _filters" : "filters", i);
        Values filter = asTuple(item)->span();
        if (!isStr(filter[0]))
            return typeError("action must be a string, not '%.200s'", filter[0]);
        bool isMatch = TRY(matches(filter[1], text));
        isMatch &= TRY(matches(filter[3], module, filename));
        isMatch &= TRY(isSubclass(category, filter[2]));
        if (ssize wanted = TRY(intToSize(filter[4])); isMatch && (!wanted || wanted == line))
            return filter[0];
    }
    item = None;
    return setting(lastDefaultAction(), ID(defaultaction), isStr, ty().TypeError, "_warnings.defaultaction must be a string, not '%.200s'");
}

static Truth wasWarned(PyDict* registry, JSValue key, bool shouldRecord)
{
    if (!isSame(TRY(registry->find(ID(version))), pyInt(rt().filtersVersion))) {
        registry->clear();
        TRY(registry->set(ID(version), pyInt(rt().filtersVersion)));
    } else if (TRY(isTrue(TRY(registry->find(key)) ?: False)))
        return true;
    return !TRY(!shouldRecord || registry->set(key, True));
}

static bool showWithoutModule(JSValue filename, int line, JSValue text, JSValue category, JSValue sourceLine)
{
    JSValue file = TRY_OR(return fputs("lost sys.stderr\n", stderr), rt().sys->get(ID(stderr)));
    TRY(writeToFile(file, TRY(format("%S:%d: %S: %S\n", filename, line, TRY(getAttr(category, ID(__name__))), text))));
    return sourceLine ? writeToFile(file, TRY(format("%S\n", sourceLine))) : displaySourceLine(file, filename, line, 2) || !hasError();
}

static bool issue(JSValue category, JSValue message, JSValue filename, int line, JSValue module, JSValue registryOrNone, JSValue sourceLine, JSValue source)
{
    rt().warningsLock->lock(-1, Mutex::IgnoreSignals);
    auto unlock = makeScopeExit([] { rt().warningsLock->tryUnlock(); });
    initializeState();
    if (isNone(module))
        return true;
    if (unlessNone(registryOrNone) && !isDict(registryOrNone))
        return typeError("'registry' must be a dict or None");
    PyDict* registry = asOrNull<PyDict>(registryOrNone);
    JSValue text = message;
    if (isInstanceOf(message, ty().Warning)) {
        text = TRY(strObject(message));
        category = typeOf(message);
    } else
        message = TRY(call(category, message));
    PyTuple* key = tupleOf(text, category, pyInt(line));
    if (registry && TRY(wasWarned(registry, key, false)))
        return true;
    JSValue item;
    JSValue action = TRY_KEEPING(actionFor(category, text, line, module, filename, item));
    auto is = [&](const char* name) { return equalStrings(asStr(action), name); };
    if (is("error") || is("ignore"))
        return is("ignore") || raiseObject(category, message);
    if (!is("always") && !is("all")) {
        TRY(!registry || registry->set(key, True));
        if (!is("once") && !is("module") && !is("default"))
            return runtimeError("Unrecognized action (%R) in warnings.filters:\n %R", action, item);
        if (is("once") && !registry)
            registry = asDict(TRY(setting(lastOnceRegistry(), ID(onceregistry), isDict, ty().TypeError, "_warnings.onceregistry must be a dict, not '%.200s'")));
        if (!is("default") && registry && TRY(wasWarned(registry, tupleOf(text, category), true)))
            return true;
    }
    JSValue show = TRY(warningsAttr(ID(_showwarnmsg), true));
    if (!show) {
        showWithoutModule(filename, line, text, category, sourceLine);
        clearError();
        return true;
    }
    if (!isCallable(show))
        return typeError("warnings._showwarnmsg() must be set to a callable");
    JSValue messageClass = TRY(TRY(warningsAttr(ID(WarningMessage))) ?: runtimeError("unable to get warnings.WarningMessage"));
    JSValue args[] = { message, category, filename, pyInt(line), None, orNone(sourceLine), orNone(source), module };
    return !!call(show, TRY(apply(messageClass, Args(args, 7 + !!module, nullptr))));
}

static bool warnSkipping(JSValue category, JSValue message, ssize level, JSValue source, Values prefixes)
{
    for (JSValue prefix : prefixes)
        TRY(isStr(prefix) || typeError("Found non-str '%s' in skip_file_prefixes.", prefix));
    auto filenameOf = [](auto& frame) { return view(asStr(frame->code->filename)); };
    auto isInternal = [&](auto& frame) { return filenameOf(frame).contains("importlib"_s) && filenameOf(frame).contains("_bootstrap"_s); };
    auto frame = frameInfoAt();
    for (bool skips = frame && !isInternal(frame); --level > 0 && frame;) {
        do
            frame = frame->caller();
        while (skips && frame && (isInternal(frame) || std::ranges::any_of(prefixes, [&](JSValue prefix) { return filenameOf(frame).startsWith(view(asStr(prefix))); })));
    }
    PyDict* globals = frame ? frame->function->globals.get() : rt().sys;
    JSValue registry = TRY(TRY(globals->find(ID(__warningregistry__))) ?: isDict(globals) ? globals->setDefault(ID(__warningregistry__), newDict()) : typeError("frozendict object does not support item assignment"));
    JSValue module = TRY(globals->find(ID(__name__)));
    return issue(category, message, frame ? frame->code->filename.get() : STR("<sys>"), frame ? frame->code->lineAt(frame->lasti) : 0, module && (isNone(module) || isStr(module)) ? module : STR("<string>"), registry, { }, source);
}

bool warn(JSValue category, JSString* message, ssize level, JSValue source) { return TRY(message && mayHaveEffects() && warnSkipping(category, message, level, source, { })); }
bool warnExplicit(JSValue category, JSValue message, JSValue filename, int line, JSValue module, JSValue registry) { return TRY(issue(category, message, filename, line, module, registry, { }, { })); }

void warnUnawaited(PyGenerator* generator, JSString* method)
{
    ErrorSaver saver;
    if (method) {
        if (!warn(ty().RuntimeWarning, format("coroutine method %R of %R was never awaited", method, generator->qualname), 1, generator))
            reportUnraisable("Exception ignored while finalizing async generator %R", generator);
        return;
    }
    JSValue function = warningsAttr(ID(_warn_unawaited_coroutine), true).value_or(JSValue());
    bool didWarn = function && (SUCCEEDS(callOnce(function, generator)) || errorMatches(ty().RuntimeWarning));
    if (hasError())
        reportUnraisable("Exception ignored while finalizing coroutine %R", generator);
    if (!didWarn && !warn(ty().RuntimeWarning, format("coroutine '%S' was never awaited", generator->qualname), 1, generator))
        reportUnraisable("Exception ignored while finalizing coroutine %R", generator);
}

static JSValue sourceLineFromLoader(PyDict* globals, int line)
{
    JSValue loader = TRY(callAttr(getAttr(rt().importlib, ID(_bootstrap_external)), ID(_bless_my_loader), globals));
    JSValue name = TRY(unlessNone(TRY(getOptionalAttr(orNone(TRY(globals->find(ID(__spec__)))), ID(name)))) ?: TRY(globals->find(ID(__name__))));
    JSValue source = callOnce(afterUsing(loader, TRY(TRY(getOptionalAttr(loader, ID(get_source))))), name);
    swallow(ty().ImportError);
    TRY(isStr(TRY(unlessNone(source))) || typeError("must be str, not %.100s", source));
    PyList* lines = asList(callMethod(asStr(source), ID(splitlines)));
    return isValidIndex(line - 1, lines->size()) ? lines->at(line - 1) : JSValue();
}

PY_MODULE(warnings, "_warnings")(PyModule* module)
{
    initializeState();
    return module->add("filters", lastFilters()) && module->add("_onceregistry", lastOnceRegistry()) && module->add("_defaultaction", lastDefaultAction()) && module->add("_warnings_context", contextVariable());
}
DEF(warnings, warn)(JSValue message, JSValue category, ssize level, JSValue source, PyTuple* prefixes)
{
    category = isInstanceOf(message, ty().Warning) ? typeOf(message) : unlessNone(category) ?: ty().UserWarning;
    if (!isType(category) || !asType(category)->isSubtypeOf(ty().Warning))
        return typeError(isType(category) ? "category must be a Warning subclass, not class '%N'" : "category must be a Warning subclass, not '%T'", category);
    return noneIf(warnSkipping(category, message, prefixes->size() ? std::max<ssize>(level, 2) : level, source, prefixes->span()));
}
DEF(warnings, warn_explicit)(JSValue message, JSValue category, StrObject filename, int line, JSValue module, JSValue registry, JSValue globals, JSValue source)
{
    if (!isNone(globals) && !isAnyDict(globals))
        return typeError("module_globals must be a dict or a frozendict, not %T", globals);
    JSValue sourceLine = isNone(globals) ? JSValue() : TIDY(sourceLineFromLoader(asDict(globals), line));
    return noneIf(!hasError() && issue(category, message, filename, line, module, registry, sourceLine, source));
}
DEF(warnings, _filters_mutated_lock_held)() { return rt().warningsLock->mutex.isLocked ? noneIf(++rt().filtersVersion) : runtimeError("warnings lock is not held"); }
DEF(warnings, _acquire_lock)() { return noneIf(!!rt().warningsLock->lock(-1, Mutex::IgnoreSignals)); }
DEF(warnings, _release_lock)() { return rt().warningsLock->tryUnlock() ? None : runtimeError("cannot release un-acquired lock"); }

#include "PyWarnings.inc"

} // namespace JSC::Py
