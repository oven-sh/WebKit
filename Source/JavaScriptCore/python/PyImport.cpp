#include "config.h"
#include "PyCAPI.h"

#include <unistd.h>

namespace JSC::Py {

static PyDict* dictOf(JSValue module) { return as<PyModule>(module)->dict; }
static bool isPresent(JSValue value) { return value && !isNone(value); }

static Truth isAttributeTrue(JSValue object, JSString* name)
{
    JSValue value = object ? TRY(getOptionalAttr(object, name)) : JSValue();
    return value ? isTrue(value) : false;
}
static Truth isSpecInitializing(JSValue spec) { return isAttributeTrue(spec, ID(_initializing)); }
static Truth isInitializing(JSValue module) { PoolScope poolScope; return module ? isSpecInitializing(TRY(getOptionalAttr(module, ID(__spec__)))) : false; }
static Maybe moduleNamed(JSValue name) { return isPresent(rt().modules) ? getOptionalItem(rt().modules, name) : runtimeError("unable to get sys.modules"); }

static Failure removeImportlibFrames()
{
    PyException* error = currentError();
    if (!error || rt().config.verbose)
        return { };
    bool alwaysTrims = isInstanceOf(error, ty().ImportError);
    PyTraceback* lastOutside = nullptr;
    for (PyTraceback* traceback = error->traceback; traceback; traceback = traceback->next) {
        PyCode* code = traceback->frame->code;
        if (!equalStrings(asStr(code->filename), "<frozen importlib._bootstrap>") && !equalStrings(asStr(code->filename), "<frozen importlib._bootstrap_external>"))
            lastOutside = traceback;
        else if (alwaysTrims || equalStrings(asStr(code->name), "_call_with_frames_removed"))
            lastOutside ? void(lastOutside->next = traceback->next) : void(error->traceback = traceback->next);
    }
    return { };
}

// Empty unless it is in sys.modules, and still is after waiting for another thread to finish importing it.
static Maybe readyModule(JSValue name, bool& wasInitializing)
{
    JSValue module = TRY(moduleNamed(name));
    if (!isPresent(module))
        return module;
    if ((wasInitializing = TRY(isInitializing(module))))
        TRY(!!callMethod(rt().importlib, ID(_lock_unlock_module), name));
    return TRY(moduleNamed(name)) == module ? module : JSValue();
}

Maybe loadedModule(JSValue name)
{
    bool wasInitializing;
    Maybe result = readyModule(name, wasInitializing);
    return result ? result : removeImportlibFrames();
}

JSValue addModule(JSValue name)
{
    JSValue module = TRY(moduleNamed(name));
    TRY_KEEPING((module && isModule(module)) || setItem(rt().modules, name, module = newModule(name)));
    return module;
}

static JSValue absoluteName(JSValue name, JSValue globalsValue, int level)
{
    if (level <= 0)
        return asStr(name)->length() ? name : valueError("Empty module name");
    if (!globalsValue)
        return raise(ty().KeyError, "'__name__' not in globals");
    if (!isAnyDict(globalsValue))
        return typeError("globals must be a dict or a frozendict");
    PyDict* globals = asDict(globalsValue);
    JSValue package = TRY(globals->find(ID(__package__)));
    JSValue spec = TRY(globals->find(ID(__spec__)));
    if (isPresent(package)) {
        if (!isStr(package))
            return typeError("package must be a string");
        TRY(!isPresent(spec) || TRY(equals(package, TRY(getAttr(spec, ID(parent))))) || deprecationWarning("__package__ != __spec__.parent"));
    } else if (isPresent(spec)) {
        if (!isStr(package = TRY(getAttr(spec, ID(parent)))))
            return typeError("__spec__.parent must be a string");
    } else {
        TRY(warn(ty().ImportWarning, STR("can't resolve package from __spec__ or __package__, falling back on __name__ and __path__")));
        if (!(package = TRY(globals->find(ID(__name__)))) || !isStr(package))
            return package ? typeError("__name__ must be a string") : raise(ty().KeyError, "'__name__' not in globals");
        if (!TRY(globals->contains(ID(__path__))))
            package = Str(package).substring(0, Str(package).reverseFind('.'));
    }
    Str base(package);
    if (!base.size())
        return raise(ty().ImportError, "attempted relative import with no known parent package");
    for (; level > 1; --level) {
        if (base.reverseFind('.') < 0)
            return raise(ty().ImportError, "attempted relative import beyond top-level package");
        base = base.substring(0, base.reverseFind('.'));
    }
    return asStr(name)->length() ? format("%U.%U", base, name) : base.string();
}

bool adaptPackagingTool(JSValue name, JSValue module)
{
    PoolScope poolScope;
    if (view(asStr(name)).endsWith("packaging.tags"_s) && isModule(module) && as<PyModule>(module)->dict->get(ID(generic_tags)))
        return !!call(TRY(importAttr(ID(_packaging_support), ID(accept_stable_abi))), module);
    if (std::ranges::any_of(std::array { "setuptools", "mesonpy", "scikit_build_core", "maturin", "skbuild", "py_build_cmake" }, [&](const char* tool) { return equalStrings(asStr(name), tool); }))
        return !!call(TRY(importAttr(ID(_packaging_support), ID(wrap_compilers))));
    static constexpr MethodDef real { "real_file", [](JSValue, const Args& args) -> JSValue { return fsDecode(TRY(realFile(fsConvert(orNone(args.get(0)))))->chars()); } };
    if (rt().knownMounts && view(asStr(name)).endsWith("resources._common"_s) && isModule(module) && as<PyModule>(module)->dict->get(ID(as_file)))
        return !!call(TRY(importAttr(ID(_packaging_support), ID(give_real_files))), module, newBuiltin(real, None));
    return true;
}

static void printImportTime(JSValue name, Nanoseconds own, Nanoseconds total)
{
    ErrorSaver saver;
    if (!rt().importDepth && (rt().importDepth = 1))
        fputs("import time: self [us] | cumulative | imported package\n", stderr);
    const char* text = TRY_VOID(name ? encodeUTF8(name, "backslashreplace") : nullptr)->chars();
    total ? fprintf(stderr, "import time: %9ld | %10ld | %*s%s\n", long(own / 1000 + 1), long(total / 1000 + 1), rt().importDepth * 2 - 2, "", text) : fprintf(stderr, "import time: cached    | cached     | %*s\n", rt().importDepth * 2 - 2, text);
}

static JSValue findAndLoad(JSValue name, JSString* method)
{
    if (!rt().config.importTime) [[likely]]
        return callMethod(rt().importlib, method, name, rt().importFunction);
    printImportTime({ }, 0, 0);
    Nanoseconds before = std::exchange(rt().nestedImportTime, 0), total = -monotonicTime();
    JSValue module = (SetForScope(rt().importDepth, rt().importDepth + 1), callMethod(rt().importlib, method, name, rt().importFunction));
    total += monotonicTime();
    printImportTime(name, total - std::exchange(rt().nestedImportTime, before + total), total);
    return module;
}
static bool clearLazySubmodule(JSValue name, bool shouldBind);
PY_STATIC(hasLazySubmodules)

static JSValue importWithAllFrames(JSValue name, JSValue globals, JSValue fromList, int level);
static JSValue importUnwatched(JSValue fullName, JSValue fromList)
{
    bool wasInitializing = false;
    JSValue module = TRY(readyModule(fullName, wasInitializing));
    if (bool mayChange = hasUnfinishedModules(); (!isPresent(module) || wasInitializing) && TRY(waitForModule(fullName, !isPresent(module))) && mayChange)
        module = TRY(readyModule(fullName, wasInitializing));
    if (rt().config.importTime == 2 && isPresent(module))
        printImportTime(fullName, 0, 0);
    if (!isPresent(module))
        TRY_KEEPING((module = findAndLoad(fullName, ID(_find_and_load))) && waitForModule(fullName, false));
    else if (!wasInitializing && partialModules() && asDict(partialModules())->get(asStr(fullName)) == module && asDict(partialModules())->remove(fullName))
        TRY_KEEPING((module = callMethod(rt().importlib, ID(_load), TRY(getAttr(module, ID(__spec__))))) && waitForModule(fullName, false));
    else if (!wasInitializing && hasLazySubmodules())
        TRY(clearLazySubmodule(fullName, true));
    for (JSValue child : fromList && isTuple(fromList) && partialModules() && asDict(partialModules())->size() ? asTuple(fromList)->span() : Values()) {
        if (JSString* path = TRY(format("%U.%S", fullName, child)); asDict(partialModules())->get(path))
            TRY_KEEPING(importWithAllFrames(path, { }, { }, 0));
    }
    return fromList && TRY(hasAttr(module, ID(__path__))) ? callMethod(rt().importlib, ID(_handle_fromlist), module, fromList, rt().importFunction) : module;
}
JSValue importPlainly(JSValue name, JSValue fromList) { return importUnwatched(name, fromList) ?: removeImportlibFrames(); }

static JSValue importWithAllFrames(JSValue name, JSValue globals, JSValue fromList, int level)
{
    if (!isStr(name))
        return typeError("module name must be a string");
    if (level < 0)
        return valueError("level must be >= 0");
    JSValue fullName = TRY(absoluteName(name, globals, level));
    bool isUsual = !fromList || isNone(fromList) || isExactly(fromList, ty().tuple) || isExactly(fromList, ty().list), hasNames = isUsual && fromList && TRY(isTrue(fromList));
    if (rt().watchedImports != WatchedImports::None && isUsual && (hasNames || !level)) [[unlikely]] {
        if (JSValue module = TRY(importWatched(fullName, orNone(fromList))))
            return module;
    }
    JSValue module = TRY_KEEPING(importUnwatched(fullName, hasNames ? fromList : JSValue()));
    if (hasNames || (!isUsual && TRY(isTrue(fromList))))
        return hasNames || !TRY(hasAttr(module, ID(__path__))) ? module : callMethod(rt().importlib, ID(_handle_fromlist), module, fromList, rt().importFunction);
    ssize dot = Str(name).find('.');
    if (dot < 0 || !level)
        return dot < 0 ? module : importWithAllFrames(Str(name).substring(0, dot), { }, { }, 0);
    JSString* top = Str(fullName).substring(0, Str(fullName).size() - Str(name).size() + dot);
    module = TRY(moduleNamed(top));
    return module ? module : raise(ty().KeyError, "%R not in sys.modules as expected", top);
}

JSValue importModuleLevel(JSValue name, JSValue globals, JSValue, JSValue fromList, int level)
{
    JSValue result = importWithAllFrames(name, globals, fromList, level);
    return result ? result : removeImportlibFrames();
}

static JSValue importWith(JSValue function, JSValue globals, JSValue locals, JSValue name, JSValue fromList, JSValue level)
{
    return function == rt().importFunction ? importModuleLevel(name, globals, locals, fromList, TRY(toCInt(level))) : call(function, name, globals, orNone(locals), fromList, level);
}

static JSValue importFunctionIn(JSValue builtins, JSString* name)
{
    JSValue function = TRY(getOptionalItem(builtins, name));
    return function ? function : raise(ty().ImportError, "%U not found", name);
}

JSValue importName(JSValue builtins, JSValue globals, JSValue locals, JSValue name, JSValue fromList, JSValue level) { return importWith(TRY(importFunctionIn(builtins, ID(__import__))), globals, locals, name, fromList, level); }

JSValue importModule(JSValue name)
{
    SetRootForScope importer(rt().statedImporter, None);
    PyDict* globals = currentGlobals();
    JSValue builtins = globals ? TRY(getItem(globals, ID(__builtins__))) : TRY(importModuleLevel(ID(builtins), { }, { }, { }, 0));
    if (!globals)
        (globals = newDict())->set(ID(__builtins__), builtins);
    TRY(!!importWith(TRY(isDict(builtins) ? getItem(builtins, ID(__import__)) : getAttr(builtins, ID(__import__))), globals, globals, name, newList(), jsNumber(0)));
    JSValue module = TRY(moduleNamed(name));
    return module ? module : keyError(name);
}

JSValue importAttr(JSString* module, JSString* name) { return getAttr(importModule(newStr(view(module).span8())), name); }

// Why a module may lack an attribute.
struct Diagnosis {
    bool examine(JSValue spec, JSValue moduleName)
    {
        if (TRY(isAttributeTrue(spec, ID(has_location))) && (origin = TRY(getOptionalAttr(spec, ID(origin)))) && !isStr(origin))
            origin = { };
        if (origin && !rt().config.safePath && rt().config.sysPath0) {
            std::string_view root = textOf(TRY(fsConvert(origin))->span());
            root.remove_suffix(root.ends_with("/__init__.py") ? 12 : 0);
            char directory[PATH_MAX];
            const char* first = *rt().config.sysPath0 ? rt().config.sysPath0.data() : getcwd(directory, sizeof(directory));
            mayShadow = first && root.contains('/') && root.substr(0, root.rfind('/')) == first;
        }
        if (JSValue names = mayShadow ? rt().sys->get(ID(stdlib_module_names)) : JSValue(); names && isAnySet(names))
            mayShadowStandardModule = TRY(as<PySet>(names)->contains(moduleName));
        isCircular = !mayShadowStandardModule && TRY(isSpecInitializing(spec));
        return true;
    }
    JSValue origin;
    bool mayShadow { false };
    bool mayShadowStandardModule { false };
    bool isCircular { false };
};

static JSValue lazyImportFrom(JSValue, JSValue name);

JSValue importFrom(JSValue module, JSValue name)
{
    if (isLazyImport(module))
        return lazyImportFrom(module, name);
    if (JSValue result = TRY(getOptionalAttr(module, name)))
        return result;
    JSValue moduleName = TRY(getOptionalAttr(module, ID(__name__)));
    if (!moduleName || !isStr(moduleName))
        moduleName = { };
    else if (JSValue submodule = TRY(loadedModule(TRY(format("%U.%U", moduleName, name)))))
        return submodule;
    JSValue shownName = moduleName ? moduleName : STR("<unknown module name>");
    Diagnosis diagnosis;
    if (JSValue spec = TRY(getOptionalAttr(module, ID(__spec__)))) {
        TRY_KEEPING(diagnosis.examine(spec, shownName));
        if (JSValue file = !diagnosis.origin && isModule(module) ? TRY(dictOf(module)->find(ID(__file__))) : JSValue(); file && isStr(file))
            diagnosis.origin = file;
    }
    const char* message = diagnosis.mayShadowStandardModule
        ? "cannot import name %R from %R (consider renaming %R since it has the same name as the standard library module named %R and prevents importing that standard library module)"
        : !diagnosis.isCircular ? (diagnosis.origin ? "cannot import name %R from %R (%S)" : "cannot import name %R from %R (unknown location)")
        : diagnosis.mayShadow ? "cannot import name %R from %R (consider renaming %R if it has the same name as a library you intended to import)"
        : diagnosis.origin ? "cannot import name %R from partially initialized module %R (most likely due to a circular import) (%S)"
        : "cannot import name %R from partially initialized module %R (most likely due to a circular import)";
    return raiseImportError(ty().ImportError, TRY(format(message, name, shownName, diagnosis.origin, shownName)), moduleName, diagnosis.origin, name);
}

bool importStar(JSValue locals, JSValue module)
{
    JSValue names = TRY(getOptionalAttr(module, ID(__all__)));
    bool hasAll = !!names;
    if (!hasAll) {
        JSValue dict = TRY(getOptionalAttr(module, ID(__dict__)));
        names = TRY(dict ? afterUsing(dict, mappingKeys(dict)) : raise(ty().ImportError, "from-import-* object has no __dict__ and no __all__"));
    }
    for (ssize i = 0, mark = pool.size; JSValue name = sequenceItem(names, i); ++i, drainPool(mark)) {
        if (!isStr(name)) {
            JSValue moduleName = TRY(getAttr(module, ID(__name__)));
            if (!isStr(moduleName))
                return typeError("module __name__ must be a string, not %.100s", moduleName);
            return typeError("%s in %U.%s must be str, not %.100s", hasAll ? "Item" : "Key", moduleName, hasAll ? "__all__" : "__dict__", name);
        }
        TRY((!hasAll && view(asStr(name)).startsWith('_')) || setItem(locals, name, getAttr(module, name)));
    }
    return swallow(ty().IndexError);
}

// Lazy imports

struct PyLazyImport : PyObject {
    PY_CELL(PyLazyImport, PyObject)
    static constexpr JSType exactJSType = PyLazyImportType;
    PY_FIELDS(JSValue, builtins, JSValue, from, JSValue, attribute, PyCode*, code)
    PyLazyImport* parent() { return isLazyImport(from) ? as<PyLazyImport>(from) : nullptr; }
    bool hasNames() { return attribute && (!isTuple(attribute) || asTuple(attribute)->size()); }
    bool hasFromList() { return hasNames() && isTuple(attribute); }
    bool isResolving() { return resolvingThreads.contains(&Thread::currentSingleton()); }
    JSValue path()
    {
        TRY(checkStack(" while getting the name of a lazy import"));
        return parent() ? format("%U.%U", parent()->path(), attribute) : hasNames() || Str(from.get()).find('.') < 0 ? from.get() : Str(from.get()).substring(0, Str(from.get()).find('.'));
    }
    JSValue name() { return parent() ? path() : hasNames() ? format("%U...", from) : from.get(); }
    int lasti { -1 };
    bool isActive { false };
    Vector<Thread*, 1> resolvingThreads;
};

PySet* lazyModules() { return as<PySet>(UNTIL(EndOfModules, newSet())); }
static PyDict* pendingSubmodules() { return asDict(UNTIL(EndOfModules, newDict())); }
PY_STATIC(filterSlot, &endings[EndOfImports])
Root<JSValue>& lazyImportsFilter() { return filterSlot(); }

static PyLazyImport* newLazyImport(JSValue builtins, JSValue from, JSValue attribute)
{
    if (isPresent(attribute) && !isStr(attribute) && !isTuple(attribute))
        return typeError("lazy_import: fromlist must be None, a string, or a tuple");
    auto* result = make<PyLazyImport>(ty().lazy_import);
    result->builtins = builtins;
    result->from = from;
    result->attribute = unlessNone(attribute);
    if (auto frame = frameInfoAt()) {
        result->code = frame->code;
        result->lasti = frame->lasti;
    }
    return result;
}

static Maybe loadedAttribute(JSValue moduleName, JSValue name)
{
    Maybe result = [&] -> Maybe {
        JSValue module = TRY(moduleNamed(moduleName));
        JSValue value = module && isModule(module) && !TRY(isInitializing(module)) && TRY(moduleNamed(moduleName)) == module ? TRY(dictOf(module)->find(name)) : JSValue();
        return isLazyImport(value) ? JSValue() : value;
    }();
    return result || !swallow(ty().Exception) ? result : JSValue();
}

static JSValue lazyImportFrom(JSValue module, JSValue name)
{
    JSValue loaded = as<PyLazyImport>(module)->hasFromList() ? TRY(loadedAttribute(as<PyLazyImport>(module)->from, name)) : JSValue();
    return loaded ? loaded : newLazyImport({ }, module, name);
}

static bool clearLazySubmodule(JSValue name, bool shouldBind)
{
    ssize dot = pendingSubmodules()->size() ? Str(name).reverseFind('.') : -1;
    JSString* parent = Str(name).substring(0, dot);
    JSString* child = Str(name).substring(dot + 1);
    auto* pending = dot < 0 ? nullptr : asOrNull<PyDict>(pendingSubmodules()->get(parent));
    if (!pending || !pending->get(child))
        return true;
    if (Truth isLoading = isInitializing(TRY(moduleNamed(name))); isLoading != false)
        return isLoading || swallow(ty().Exception);
    JSValue module = TRY(moduleNamed(parent));
    if (TRY(isInitializing(module)))
        return pending->set(child, None);
    if (JSValue value = shouldBind && module && isExactly(module, ty().module) && pending->get(child) ? TRY(moduleNamed(name)) : JSValue(); isPresent(value))
        TRY(!!dictOf(module)->setDefault(child, value));
    return !!pending->pop(child);
}

static JSValue resolved(JSValue value) { return isLazyImport(value) ? resolveLazyImport(value) : value; }

static JSValue replay(JSValue module, PyLazyImport* self)
{
    TRY(checkStack(" while resolving a lazy import"));
    return self->parent() ? resolved(importFrom(TRY(replay(module, self->parent())), self->attribute)) : module;
}

static bool explainFailure(PyLazyImport* self)
{
    PoolScope poolScope;
    ErrorSaver saver;
    PyException* error = saver.error;
    JSValue name = TRY(self->name());
    int line = self->code->lineAt(self->lasti);
    if (error->cause || error->context || error->suppressContext) {
        JSString* note = TRY(format("lazy import of '%U' declared in %U at %U:%d", name, self->code->name, self->code->filename, line));
        JSValue notes = TRY(getOptionalAttr(error, ID(__notes__)));
        return (notes && TRY(contains(notes, note))) || addNote(error, note);
    }
    error->setCause(as<PyException>(TRY(call(ty().ImportError, TRY(format("lazy import of '%U' raised an exception during resolution", name))))));
    addTraceback(error->cause, self->code->name, self->code->filename, line);
    return true;
}

// `lazy import a.b.c` imports only `a` at first.
static JSValue nameToImportFirst(JSValue name)
{
    Str text(name);
    bool isRegular = true;
    bool isComplete = true;
    for (ssize dot = text.find('.'), mark = pool.size; dot >= 0 && isRegular && isComplete; dot = text.find('.', dot + 1), drainPool(mark)) {
        JSString* prefix = text.substring(0, dot);
        JSValue cached = TRY(loadedAttribute(prefix, ID(__name__)));
        if ((isComplete = !!cached))
            isRegular = TRY(loadedAttribute(prefix, ID(__path__))) && isStr(cached) && equalStrings(asStr(cached), prefix);
    }
    return text.find('.') >= 0 && (!TRY(loadedAttribute(name, ID(__name__))) || !isComplete) && isRegular ? text.substring(0, text.find('.')) : name;
}

static JSValue resolve(PyLazyImport* self, JSValue& importedModule)
{
    PyLazyImport* root = self;
    PyLazyImport* first = nullptr;
    while (root->parent())
        first = std::exchange(root, root->parent());
    if (self->isResolving())
        return raiseImportError(ty().ImportCycleError, TRY(format("cannot import name %R (most likely due to a circular import)", TRY(self->name()))), root->from, { });
    TRY(checkStack(" while resolving a lazy import"));
    self->resolvingThreads.append(&Thread::currentSingleton());
    JSValue result = [&] -> JSValue {
        JSValue fromList = first && root->hasFromList() ? tupleOf(first->attribute) : orNone(root->attribute);
        JSValue globals = orNone(currentGlobals());
        JSValue function = TRY(importFunctionIn(root->builtins, ID(__import__)));
        bool isDefault = function == rt().importFunction;
        JSValue name = !first && !root->hasNames() && isDefault && root->builtins == rt().builtins ? TRY(nameToImportFirst(root->from)) : root->from.get();
        JSValue module = TRY(importWith(function, globals, globals, name, fromList, jsNumber(0)));
        if (root->from != name) {
            root->isActive = true;
            hasLazySubmodules() = True;
            if (!isExactly(module, ty().module) || !TRY(dictOf(module)->contains(ID(__path__))))
                module = TRY(importWith(function, globals, globals, root->from, fromList, jsNumber(0)));
        } else if (isDefault)
            TRY(clearLazySubmodule(name, false));
        if (isModule(module = TRY(resolved(module))) && isDefault)
            importedModule = module;
        return replay(module, self);
    }();
    if (!result && self->code)
        explainFailure(self);
    self->resolvingThreads.removeFirst(&Thread::currentSingleton());
    TRY(result && lazyModules()->discard(TRY(self->path())));
    return result;
}

JSValue resolveLazyImport(JSValue self)
{
    JSValue importedModule;
    return resolve(as<PyLazyImport>(self), importedModule);
}

JSValue reifyLazyImport(JSValue placeholder, JSValue name, JSValue mapping)
{
    TRY(mayHaveEffects());
    auto* root = as<PyLazyImport>(placeholder);
    JSValue importedModule;
    JSValue value = TRY_KEEPING((SetRootForScope(rt().statedImporter, isDict(mapping) ? mapping : JSValue()), resolve(root, importedModule)));
    if (!typeOf(mapping)->mp_ass_subscript)
        return value;
    JSValue current = TRY(getOptionalItem(mapping, name));
    bool shouldReplace = current == placeholder;
    if (current && current == importedModule && root->parent()) {
        // `lazy from .a import a` in a package: the import has bound the submodule to the name.
        while (root->parent())
            root = root->parent();
        Str from(root->from.get());
        ssize dot = from.reverseFind('.');
        JSValue parent = dot >= 0 && equalStrings(from.substring(dot + 1), asStr(name)) ? TRY(moduleNamed(from.substring(0, dot))) : JSValue();
        shouldReplace = parent && isModule(parent) && mapping == dictOf(parent);
    }
    TRY(!shouldReplace || setItem(mapping, name, value));
    return value;
}

static JSValue loadChild(PyLazyImport* source, JSValue name)
{
    PyLazyImport* child = newLazyImport(source->builtins, name, { });
    for (JSValue part : TRY(split(asStr(name), STR(".")))->span().subspan(1))
        child = newLazyImport({ }, child, part);
    child->code = source->code;
    child->lasti = source->lasti;
    JSValue result = TRY(resolveLazyImport(child));
    return isModule(result) && !equalStrings(asStr(source->from), asStr(name)) && !dictOf(result)->get(ID(__path__)) ? loadChild(source, source->from) : result;
}

static Maybe loadLazySubmodule(PyModule* parent, JSValue name, bool suppress, bool& shouldLookAgain)
{
    JSValue parentName = pendingSubmodules()->size() ? TRY(parent->dict->find(ID(__name__))) : JSValue();
    auto* pending = parentName && isStr(parentName) ? asOrNull<PyDict>(TRY(pendingSubmodules()->find(parentName))) : nullptr;
    JSValue source = (shouldLookAgain = pending) ? TRY(pending->find(name)) : JSValue();
    if (!source)
        return source;
    JSString* fullName = TRY(format("%U.%U", parentName, name));
    JSValue module;
    if (!isNone(source) && !suppress && (as<PyLazyImport>(source)->isActive || !parent->dict->get(ID(__getattr__))))
        module = loadChild(as<PyLazyImport>(source), fullName);
    else if (Maybe loaded = loadedModule(fullName))
        module = isPresent(*loaded) ? *loaded : findAndLoad(fullName, ID(_find_and_load_lazy_submodule));
    if (!module) {
        removeImportlibFrames();
        ErrorSaver saver;
        if (JSValue loaded = TRY(moduleNamed(fullName)); isPresent(loaded))
            TRY((TRY(parent->dict->find(name)) != loaded || parent->dict->remove(name)) && pending->setDefault(name, source));
        return { };
    }
    if (isNone(module))
        return JSValue();
    Truth isLoading = isInitializing(module);
    TRY((isLoading || swallow(ty().Exception)) && (isLoading == true || (parent->dict->set(name, module) && pending->pop(name))));
    return module;
}

static Maybe addToLazyModules(JSValue name)
{
    JSValue module = TRY(moduleNamed(name));
    bool isLoaded = isPresent(module);
    if (JSValue spec = isLoaded && isModule(module) ? TRY(dictOf(module)->find(ID(__spec__))) : JSValue(); isPresent(spec))
        isLoaded = typeOf(spec)->has(InlineValues) && (TRY(instanceAttr(asObject(spec), ID(_initializing))) ?: False).isFalse();
    TRY(isLoaded || lazyModules()->add(name));
    return module;
}

static bool registerOnParents(Str name, JSValue source)
{
    for (ssize dot, mark = pool.size; (dot = name.reverseFind('.')) >= 0; name = name.substring(0, dot), drainPool(mark)) {
        PyDict* submodules = asDict(TRY(pendingSubmodules()->setDefault(name.substring(0, dot), newDict())));
        TRY(isNone(source) ? !!submodules->setDefault(name.substring(dot + 1), None) : submodules->set(name.substring(dot + 1), isPresent(TRY(moduleNamed(name))) ? None : source));
    }
    return true;
}
bool importOnAccess(JSString* submodule) { return registerOnParents(submodule, None); }

static bool isAtModuleLevel()
{
    auto frame = frameInfoAt();
    return frame && !(frame->code->flags & CO_OPTIMIZED) && frame->locals() == currentGlobals();
}

JSValue lazyImportModuleLevel(JSValue name, JSValue builtins, JSValue globals, JSValue locals, JSValue fromList, int level)
{
    if (!isStr(name))
        return typeError("module name must be a string, got %T", name);
    if (level < 0)
        return valueError("level must be >= 0");
    JSValue fullName = TRY(absoluteName(name, globals, level));
    if (!isAtModuleLevel())
        return raise(ty().SyntaxError, "'lazy import' is only allowed at module level");
    fromList = fromList && isStr(fromList) ? tupleOf(fromList) : orNone(fromList);
    if (lazyImportsFilter() && !TRY(isTrue(TRY(call(lazyImportsFilter(), orNone(TRY(asDict(globals)->find(ID(__name__)))), fullName, fromList)))))
        return importModuleLevel(name, globals, locals, fromList, level);
    Values items = isTuple(fromList) ? asTuple(fromList)->span() : Values { };
    if (auto item = std::ranges::find_if_not(items, isStr); item != items.end())
        return typeError("Item in ``from list'' must be str, not %.200s", *item);
    PyLazyImport* result = TRY(newLazyImport(builtins, fullName, fromList));
    JSValue existing = TRY(addToLazyModules(fullName));
    for (JSValue item : items) {
        JSString* itemName = TRY(format("%U.%U", fullName, item));
        TRY((existing && isModule(existing) && TRY(dictOf(existing)->contains(item))) || (SUCCEEDS(addToLazyModules(itemName)) && registerOnParents(itemName, None)));
    }
    TRY(!items.empty() || registerOnParents(fullName, result));
    return result;
}

JSValue lazyImportName(JSValue builtins, JSValue globals, JSValue locals, JSValue name, JSValue fromList, JSValue level, bool isLazy)
{
    if (!isLazy && globals == locals && !(isLazy = rt().config.lazyImports)) {
        if (JSValue names = TRY(getOptionalItem(globals, ID(__lazy_modules__))))
            isLazy = TRY(contains(names, TRY(absoluteName(name, globals, TRY(toCInt(level))))));
    }
    if (!isLazy)
        return importName(builtins, globals, locals, name, fromList, level);
    JSValue function = TRY(importFunctionIn(builtins, ID(__lazy_import__)));
    return function == rt().lazyImportFunction ? lazyImportModuleLevel(name, builtins, globals, locals, fromList, TRY(toCInt(level))) : call(function, name, globals, orNone(locals), fromList, level);
}

PY_TYPE(lazy_import, "lazy_import", PyLazyImport, object)
SLOT(lazy_import, tp_repr)(PyLazyImport* self) { return format("<%T '%U'>", self, self->name()); }
SLOT(lazy_import, tp_getattro)(PyLazyImport* self, JSValue name)
{
    JSValue value = genericGetAttrWithDict(self, name, nullptr, true);
    return value || hasError() ? value : attributeError("cannot access attribute %R on unresolved lazy import %R", name, TRY(self->name()));
}
DEF(lazy_import, resolve)(JSValue self) { return resolveLazyImport(self); }

// module

// Each has a structure of its own, for the inline caches.
JSObject* PyModule::allocateDefault(PyType* type)
{
    auto* module = makeWith<PyModule>(type, type->newStructure(type->instanceStructure()->typeInfo(), info()));
    setInstanceDict(module, module->dict = newDict());
    return module;
}

bool PyModule::add(const char* key, JSValue value) { return dict->set(intern(key), value); }
bool PyModule::add(const char* key, const char* value) { return add(key, newStr(value)); }
bool PyModule::add(PyType* type) { return type && add(type->shortName(), type); }

static Maybe resolvedItem(PyDict* dict, JSString* name)
{
    JSValue value = TRY(dict->find(name));
    return !isLazyImport(value) ? value : as<PyLazyImport>(value)->isResolving() ? JSValue() : TRY(reifyLazyImport(value, name, dict));
}

JSValue moduleFindAttr(PyModule* self, JSValue name, bool suppress)
{
    JSValue value = genericGetAttrWithDict(self, name, nullptr, true);
    if (!value) {
        TRY(!hasError() || swallow(ty().AttributeError));
        bool shouldLookAgain;
        if ((value = TRY(loadLazySubmodule(self, name, suppress, shouldLookAgain))))
            return value;
        if (JSValue descriptor; shouldLookAgain && (isExactly(self, ty().module) || !(descriptor = typeOf(self)->lookup(name)) || !typeOf(descriptor)->tp_descr_get))
            value = TRY(self->dict->find(name));
    }
    if (value)
        return !isLazyImport(value) ? value : suppress && as<PyLazyImport>(value)->isResolving() ? JSValue() : reifyLazyImport(value, name, self->dict);
    if (JSValue hook = TRY(resolvedItem(self->dict, ID(__getattr__))))
        return call(hook, name);
    TRY(!suppress);
    JSValue moduleName = TRY(self->dict->find(ID(__name__)));
    if (!moduleName || !isStr(moduleName))
        return attributeError("module has no attribute '%U'", name);
    JSValue spec = TRY(self->dict->find(ID(__spec__)));
    Diagnosis diagnosis;
    TRY_KEEPING(diagnosis.examine(spec, moduleName));
    if (diagnosis.mayShadowStandardModule) {
        return attributeError("module '%U' has no attribute '%U' (consider renaming '%U' since it has the same name as the standard library module named '%U' and prevents importing that standard library module)",
            moduleName, name, diagnosis.origin, moduleName);
    }
    if (diagnosis.isCircular && diagnosis.mayShadow)
        return attributeError("module '%U' has no attribute '%U' (consider renaming '%U' if it has the same name as a library you intended to import)", moduleName, name, diagnosis.origin);
    if (diagnosis.isCircular)
        return attributeError("partially initialized module '%U'%U has no attribute '%U' (most likely due to a circular import)", moduleName, format(diagnosis.origin ? " from '%U'" : "", diagnosis.origin), name);
    if (JSValue names = spec ? TRY(getOptionalAttr(spec, ID(_uninitialized_submodules))) : JSValue(); names && TRY(contains(names, name)))
        return attributeError("cannot access submodule '%U' of module '%U' (most likely due to a circular import)", name, moduleName);
    return attributeError("module '%U' has no attribute '%U'", moduleName, name);
}

JSValue moduleGetAttr(JSValue self, JSValue name) { return moduleFindAttr(as<PyModule>(self), name, false); }

static PyDict* visibleDict(PyModule* self)
{
    JSValue dict = TRY(getAttr(self, ID(__dict__)));
    return isDict(dict) ? asDict(dict) : typeError("<module>.__dict__ is not a dictionary");
}

PY_TYPE(module, "module", PyModule, object)
MEMBER(module, __dict__, dict)
USE_SLOT(module, tp_getattro, moduleGetAttr)
INIT(module)(PyModule* self, StrObject name, JSValue doc)
{
    if (name.value.isString())
        self->name = name;
    return self->dict->set(ID(__name__), name) && self->dict->set(ID(__doc__), doc) && self->dict->set(ID(__package__), None) && self->dict->set(ID(__loader__), None) && self->dict->set(ID(__spec__), None);
}
SLOT(module, tp_repr)(JSValue self) { return callAttr(rt().importlib, ID(_module_repr), self); }
DEF(module, __dir__)(PyModule* self)
{
    PyDict* dict = TRY(visibleDict(self));
    JSValue function = TRY(resolvedItem(dict, ID(__dir__)));
    return function ? call(function) : dict->keys();
}
GETTER(module, __annotate__)(PyModule* self) { return TRY(visibleDict(self))->setDefault(ID(__annotate__), None); }
SETTER(module, __annotate__)(PyModule* self, JSValue value)
{
    if (!value)
        return typeError("cannot delete __annotate__ attribute");
    PyDict* dict = TRY(visibleDict(self));
    if (!isNone(value) && !isCallable(value))
        return typeError("__annotate__ must be callable or None");
    return dict->set(ID(__annotate__), value) && (isNone(value) || dict->pop(ID(__annotations__)));
}
GETTER(module, __annotations__)(PyModule* self)
{
    PyDict* dict = TRY(visibleDict(self));
    if (JSValue existing = TRY(dict->find(ID(__annotations__))))
        return existing;
    bool isIncomplete = TRY(isSpecInitializing(TRY(self->dict->find(ID(__spec__)))));
    JSValue annotate = TRY(dict->find(ID(__annotate__)));
    JSValue result = isCallable(annotate) ? TRY(callOnce(annotate, jsNumber(1))) : newDict();
    if (!isDict(result))
        return typeError("__annotate__() must return a dict, not %T", result);
    TRY(isIncomplete || dict->set(ID(__annotations__), result));
    return result;
}
SETTER(module, __annotations__)(PyModule* self, JSValue value)
{
    PyDict* dict = TRY(visibleDict(self));
    return (value ? dict->set(ID(__annotations__), value) : TRY(dict->pop(ID(__annotations__))) || attributeError("__annotations__")) && dict->pop(ID(__annotate__));
}

PyModule* newModule(JSValue name)
{
    auto* module = allocateAs<PyModule>(ty().module);
    module___init__(module, { name }, None);
    return module;
}

// Built-in and frozen modules

#define PY_BUILTIN_MODULE(name) extern const ModuleSpec name##_moduleSpec;
#include "PyBuiltinModules.inc"
#undef PY_BUILTIN_MODULE
#define PY_BUILTIN_MODULE(name) &name##_moduleSpec,
static const ModuleSpec* const builtinModules[] = {
#include "PyBuiltinModules.inc"
};

static const ModuleSpec* builtinSpec(JSString* name)
{
    auto* found = std::ranges::find_if(builtinModules, [&](auto* spec) { return equalStrings(name, spec->name); });
    return found == std::end(builtinModules) ? nullptr : *found;
}

static PyModule* createUnexecuted(const ModuleSpec& spec, JSString* name)
{
    PyModule* module = newModule(name);
    module->spec = &spec;
    module->file = spec.file;
    module->dict->set(ID(__doc__), newStrOrNone(spec.doc));
    for (const MethodDef* def = spec.methods; def->name; ++def)
        module->add(def->name, newBuiltin(*def, module, name));
    return module;
}

static bool execute(PyModule* module) { PoolScope poolScope; return !module->spec || std::exchange(module->spec, nullptr)->exec(module); }

PyModule* createBuiltinModule(JSString* name)
{
    PyModule* module = createUnexecuted(*TRY(builtinSpec(name)), name);
    TRY(setItem(rt().modules, intern(view(name)), module) && execute(module));
    return module;
}

bool addConstants(PyModule* module, std::string_view names, std::initializer_list<int64_t> values)
{
    for (auto [name, value] : std::views::zip(names | std::views::split(','), values))
        module->add(CString(trimSpaces(std::string_view(name))), value);
    return true;
}

PyModule* createModule(const ModuleSpec& spec)
{
    PyModule* module = createUnexecuted(spec, intern(spec.name));
    return execute(module) ? module : nullptr;
}

static BuiltinEntry usualEntries[std::size(builtinModules) + 1];
VARIABLE(BuiltinEntry*, PyImport_Inittab, usualEntries)
static std::span<const BuiltinEntry> entriesOfC()
{
    size_t count = 0;
    while (PyImport_Inittab[count].name)
        ++count;
    return { PyImport_Inittab, count };
}
// The table is read once.
static PyDict* addedModules()
{
    return asDict(LAZY([] {
        PyDict* result = newDict();
        for (auto [name, hook] : entriesOfC())
            std::ranges::contains(usualEntries, hook, &BuiltinEntry::hook) || result->setDefault(intern(name), pyInt(std::bit_cast<int64_t>(hook)));
        return result;
    }()));
}
void addBuiltinModules(std::span<const BuiltinEntry> more, const char* function)
{
    if (mainRuntime)
        fatalError((function + std::string(": ") + function + "() may not be called after Py_Initialize()").c_str());
    auto* all = new BuiltinEntry[entriesOfC().size() + more.size() + 1] { };
    std::ranges::copy(more, std::ranges::copy(entriesOfC(), all).out);
    static BuiltinEntry* former;
    delete[] std::exchange(former, PyImport_Inittab = all);
}
void forgetAddedModules() { PyImport_Inittab = usualEntries; }
API(PyImport_AppendInittab)(const char* name, void* hook) { return addBuiltinModules({ { { name, hook } } }, "PyImport_AppendInittab"), true; }
API(PyImport_ExtendInittab)(BuiltinEntry* more) { return addBuiltinModules({ more, std::ranges::find(more, std::unreachable_sentinel, nullptr, &BuiltinEntry::name) }, "PyImport_ExtendInittab"), true; }

PyTuple* builtinModuleNames()
{
    PyList* names = newList();
    for (auto* spec : builtinModules)
        names->append(intern(spec->name));
    for (auto [name, hook] : *addedModules())
        names->append(name);
    names->sort();
    return names->toTuple();
}

struct FrozenEntry {
    const char* name;
    const uint8_t* code;
    int size, isPackage;
};
struct FrozenModule {
    const char* name;
    const char* originalName { name };
    bool isPackage { false };
    const char* file { originalName };
    const FrozenEntry* entry { nullptr };
};
static const FrozenModule frozenModules[] = { { "_frozen_importlib", "importlib._bootstrap" }, { "_frozen_importlib_external", "importlib._bootstrap_external" }, { "zipimport" },
    { "abc" }, { "codecs" }, { "io" }, { "_collections_abc" }, { "_sitebuiltins" }, { "genericpath" }, { "ntpath" }, { "posixpath" }, { "os" }, { "site" }, { "stat" }, { "linecache" },
    { "importlib.util" }, { "importlib.machinery" }, { "runpy" }, { "__hello__" }, { "__hello_alias__", "__hello__" }, { "__phello_alias__", "__hello__", true, "__hello__" },
    { "__phello_alias__.spam", "__hello__" }, { "__phello__", "__phello__", true, "__phello__.__init__" }, { "__phello__.__init__", "<__phello__", false, "__phello__.__init__" },
    { "__phello__.ham", "__phello__.ham", true, "__phello__.ham.__init__" }, { "__phello__.ham.__init__", "<__phello__.ham", false, "__phello__.ham.__init__" }, { "__phello__.ham.eggs" },
    { "__phello__.spam" }, { "__hello_only__", "" } };
constexpr size_t bootstrapModuleCount = 3, firstTestModule = 18;
static FrozenEntry frozenEntries[std::size(frozenModules) + 3];
VARIABLE(FrozenEntry*, PyImport_FrozenModules, nullptr) VARIABLE(FrozenEntry*, _PyImport_FrozenBootstrap, frozenEntries) VARIABLE(FrozenEntry*, _PyImport_FrozenStdlib, frozenEntries + bootstrapModuleCount + 1)
VARIABLE(FrozenEntry*, _PyImport_FrozenTest, frozenEntries + firstTestModule + 2)
static std::span<const FrozenEntry> addedFrozenModules() { return { TRY(PyImport_FrozenModules), std::ranges::find(PyImport_FrozenModules, std::unreachable_sentinel, nullptr, &FrozenEntry::name) }; }
void describeBuiltinModules()
{
    [&]<size_t... i>(std::index_sequence<i...>) {
        for (size_t next = 0; auto* hook : { +[] -> New { return createModule(*builtinModules[i]); }... }) {
            std::string_view name = builtinModules[next]->name;
            usualEntries[next++] = { name.data(), name == "sys" || name == "builtins" ? nullptr : std::bit_cast<void*>(hook) };
        }
    }(std::make_index_sequence<std::size(builtinModules)>());
    for (size_t i = 0; i < std::size(frozenModules); ++i)
        frozenEntries[i + (i >= bootstrapModuleCount) + (i >= firstTestModule)] = { frozenModules[i].name, nullptr, 0, frozenModules[i].isPackage };
}
PY_STATIC(frozenOverride)

static std::span<const FrozenModule> enabledFrozenModules() { return std::span(frozenModules).first((frozenOverride() ? frozenOverride()->isTrue() : rt().config.useFrozenModules) ? std::size(frozenModules) : bootstrapModuleCount); }

static std::optional<FrozenModule> findFrozen(JSValue name)
{
    auto hasName = [&](auto& module) { return equalStrings(asStr(name), module.name); };
    size_t usual = std::ranges::find_if(frozenModules, hasName) - frozenModules;
    if (auto added = std::ranges::find_if(addedFrozenModules(), hasName); usual >= bootstrapModuleCount && added != addedFrozenModules().end())
        return FrozenModule { added->name, usual < std::size(frozenModules) ? frozenModules[usual].originalName : added->name, added->isPackage || added->size < 0, nullptr, &*added };
    return usual < enabledFrozenModules().size() ? std::optional(frozenModules[usual]) : std::nullopt;
}

static Failure frozenError(const char* message, JSValue name) { return raiseImportError(ty().ImportError, TRY_OR(return typeError("expected a message argument"), format(message, name)), name, { }); }
static std::optional<FrozenModule> requireFrozen(JSValue name) { return findFrozen(name) ?: frozenError("No such frozen object named %R", name); }
static const char* defectOf(const FrozenModule& module) { return !TRY(module.entry)->code ? "Excluded frozen object named %R" : !*module.entry->code || !module.entry->size ? "Frozen object named %R is invalid" : nullptr; }
static JSValue unmarshalFrozen(Bytes data, JSValue name)
{
    JSValue code = TRY_OR(return (clearError(), frozenError("Frozen object named %R is invalid", name)), unmarshal(data));
    return isCode(code) ? code : typeError("frozen object %R is not a code object", name);
}

void replaceFilename(PyCode* code, JSValue old, JSValue filename)
{
    if (!equalStrings(asStr(code->filename), asStr(old)))
        return;
    code->filename = filename;
    TRY_VOID(!code->unread);
    for (JSValue constant : *code->constants) {
        if (isCode(constant))
            replaceFilename(as<PyCode>(constant), old, filename);
    }
}

static JSValue frozenCode(const FrozenModule& module)
{
    if (module.entry)
        return defectOf(module) ? frozenError(defectOf(module), newStr(module.name)) : unmarshalFrozen(Bytes(module.entry->code, std::abs(module.entry->size)), newStr(module.name));
    if (!*module.file)
        return compileSource("initialized = True\nprint(\"Hello world!\")\n", STR("<frozen frozen_only>"), 'x', 0);
    std::string path = module.file;
    std::ranges::replace(path, '.', '/');
    std::string_view shownName = module.file;
    shownName.remove_suffix(shownName.ends_with(".__init__") ? 9 : 0);
    auto* code = as<PyCode>(TRY(libraryCode(path)));
    replaceFilename(code, code->filename, format("<frozen %s>", shownName));
    return code;
}

static JSValue importFrozen(const FrozenModule& frozen)
{
    JSString* name = intern(frozen.name);
    JSValue code = TRY(frozenCode(frozen));
    PyDict* dict = dictOf(TRY(addModule(name)));
    TRY(!frozen.isPackage || dict->set(ID(__path__), newList()));
    TRY(dict->setDefault(ID(__builtins__), currentBuiltins()) && dict->set(ID(__origname__), *frozen.originalName ? newStr(frozen.originalName) : None));
    if (SUCCEEDS(evalCode(as<PyCode>(code), dict, dict)))
        return addModule(name);
    ErrorSaver saver;
    delItem(rt().modules, name);
    return { };
}

JSValue pathImporter(JSValue path) { return callMethod(getAttr(getAttr(rt().importlib, ID(_bootstrap_external)), ID(PathFinder)), ID(_path_importer_cache), path); }

bool installImportlib() { return (rt().importlib = importFrozen(frozenModules[0])) && callMethod(rt().importlib, ID(_install), TRY(addModule(ID(sys))), TRY(createBuiltinModule(ID(_imp)))); }
bool installImporters()
{
    TRY(!!callMethod(rt().importlib, ID(_install_external_importers)));
    return asList(sysAttr(ID(meta_path)))->append(javaScriptFinder()) && setAttr(TRY(importAttr(ID(_frozen_importlib_external), ID(NamespaceLoader))), ID(exec_module), executorOfNamespaces()) && asList(sysAttr(ID(path_hooks)))->insert(0, TRY(importAttr(ID(zipimport), ID(zipimporter))));
}

static uint64_t sipHash13(uint64_t key, Bytes input)
{
    uint64_t v[] = { key ^ 0x736f6d6570736575ULL, 0x646f72616e646f6dULL, key ^ 0x6c7967656e657261ULL, 0x7465646279746573ULL };
    auto halfRound = [](uint64_t& a, uint64_t& b, uint64_t& c, uint64_t& d, int s, int t) {
        b = std::rotl(b, s) ^ (a += b);
        d = std::rotl(d, t) ^ (c += d);
        a = std::rotl(a, 32);
    };
    auto round = [&](uint64_t word) {
        halfRound(v[0], v[1], v[2], v[3] ^= word, 13, 16);
        halfRound(v[2], v[1], v[0], v[3], 17, 21);
        v[0] ^= word;
    };
    for (size_t i = 0; i <= input.size(); i += 8) {
        uint64_t word = static_cast<uint64_t>(input.size()) << 56;
        memcpy(&word, input.data() + i, std::min<size_t>(input.size() - i, 8));
        round(word);
    }
    v[2] ^= 0xff;
    for (int i = 0; i < 3; ++i)
        round(0);
    return v[0] ^ v[1] ^ v[2] ^ v[3];
}


PY_MODULE(imp, "_imp")(PyModule* module) { return module->add("check_hash_based_pycs", rt().config.checkHashBasedPycs.data()) && module->add("pyc_magic_number_token", pycMagicNumberToken); }
DEF(imp, lock_held)() { return pyBool(rt().importLock->mutex.isLocked); }
DEF(imp, acquire_lock)() { return noneIf(!!rt().importLock->lock(-1, Mutex::IgnoreSignals)); }
DEF(imp, release_lock)() { return rt().importLock->tryUnlock() ? None : runtimeError("not holding the import lock"); }
DEF(imp, _fix_co_filename)(PyCode* code, StrObject path)
{
    didUseSource(path);
    if (!equalStrings(asStr(code->filename), asStr(path)))
        replaceFilename(code, code->filename, path);
    return None;
}
DEF(imp, is_builtin)(JSString* name) { return jsNumber(equalStrings(name, "sys") || equalStrings(name, "builtins") ? -1 : builtinSpec(name) ? hasLibrariesFor(name) : !!addedModules()->get(name)); }
DEF(imp, create_builtin)(JSValue spec)
{
    JSValue name = TRY(getAttr(spec, ID(name)));
    if (!isStr(name) || !asStr(name)->length())
        return isStr(name) ? valueError("name must not be empty") : typeError("name must be string, not %.200s", name);
    if (JSValue hook = addedModules()->get(asStr(name)))
        return createModuleWith(std::bit_cast<void*>(*toInt64(hook)), spec);
    int kind = imp_is_builtin(asStr(name)).asInt32();
    for (const char* legacy : { "_curses", "_curses_panel", "_tkinter", "readline", rt().isInWorker ? "" : "_tracemalloc", rt().config.ownsLock && !rt().isInWorker ? "faulthandler" : "" })
        TRY(isMainInterpreter() || !equalStrings(asStr(name), legacy) || checkLegacyExtensionIsAllowed(name));
    if (kind >= 0)
        return kind ? createUnexecuted(*builtinSpec(asStr(name)), asStr(name)) : raiseImportError(ty().ModuleNotFoundError, format("no built-in module named %R", name), name, None);
    JSValue module = TRY(addModule(name));
    PyDict* initial = TRY((equalStrings(asStr(name), "sys") ? rt().initialSys : rt().initialBuiltins)->copy());
    for (auto [key, value] : *TRY(initial->copy()))
        TRY(!equalStrings(asStr(name), "sys") || (view(asStr(key)).startsWith("__"_s) ? isNone(value) || isStr(value) : isBuiltin(value)) || initial->remove(key));
    TRY(dictOf(module)->merge(initial));
    return module;
}
DEF(imp, exec_builtin)(JSValue module) { return !isModule(module) || (execute(as<PyModule>(module)) && executeExtensionModule(module)) ? jsNumber(0) : JSValue(); }
DEF(imp, extension_suffixes)() { return listOf(format(".%s-315-" PY_MULTIARCH ".so", rt().config.implementationName), STR(".abi3t-" PY_MULTIARCH ".so"), STR(".abi3t.so"), STR(".so")); }
DEF(imp, create_dynamic)(JSValue spec, JSValue) { return SetForScope(rt().depthOfImporter, -1), createExtensionModule(spec); }
DEF(imp, exec_dynamic)(JSValue module) { return SetForScope(rt().depthOfImporter, -1), executeExtensionModule(module) ? jsNumber(0) : JSValue(); }
DEF(imp, init_frozen)(JSString* name) { return findFrozen(name) ? importFrozen(*findFrozen(name)) : None; }
DEF(imp, is_frozen)(JSString* name) { return pyBool(findFrozen(name) && !defectOf(*findFrozen(name))); }
DEF(imp, is_frozen_package)(StrObject name) { return pyBool(TRY(requireFrozen(name)).isPackage); }
DEF(imp, find_frozen)(StrObject name, bool withData)
{
    auto module = TRY_OR(return None, findFrozen(name));
    TRY(!defectOf(module) || frozenError(defectOf(module), name));
    return tupleOf(withData ? TRY(newMemoryView(TRY(marshal(TRY(frozenCode(module)))))) : None, pyBool(module.isPackage), *module.originalName ? newStr(module.originalName) : None);
}
DEF(imp, get_frozen_object)(StrObject name, JSValue data)
{
    if (!hasBuffer(data))
        return isNone(data) ? frozenCode(TRY(requireFrozen(name))) : typeError("get_frozen_object() argument 2 must be bytes, not %.50s", data);
    Buffer buffer;
    return buffer.acquire(data) ? unmarshalFrozen(buffer.span(), name) : JSValue();
}
DEF(imp, _frozen_module_names)()
{
    PyList* names = newList();
    for (auto& module : enabledFrozenModules())
        names->append(newStr(module.name));
    for (auto& module : addedFrozenModules())
        *contains(names, newStr(module.name)) || names->append(newStr(module.name));
    return names;
}
DEF(imp, _override_frozen_modules_for_tests)(int value)
{
    frozenOverride() = value ? pyBool(value > 0) : JSValue();
    return None;
}
DEF(imp, _override_multi_interp_extensions_check)(int value)
{
    return !rt().isSubinterpreter ? runtimeError("_imp._override_multi_interp_extensions_check() cannot be used in the main interpreter") : pyInt(std::exchange(rt().extensionCheckOverride, value));
}
DEF(imp, source_hash)(long key, Buffer& source) { return newBytes(asByteSpan(sipHash13(key, source.span()))); }
bool didLoadModule(JSValue module, JSValue name) { return adaptPackagingTool(name, module) && lazyModules()->discard(name) && clearLazySubmodule(name, false); }
DEF(imp, _set_lazy_attributes)(JSValue module, StrObject name) { return noneIf(didLoadModule(module, name)); }

#include "PyImport.inc"

} // namespace JSC::Py
