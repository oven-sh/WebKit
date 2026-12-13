#include "config.h"
#include "PyCode.h"

namespace JSC::Py {

PyFunction* PyFunction::create(LinkedCode* linked, PyDict* globals, JSValue builtins)
{
    PyCode* code = linked->code;
    JSValue module = linked->nameCell && !linked->nameCell->hidesValue ? linked->nameCell->get() : globals->get(ID(__name__));
    auto* function = make<PyFunction>(ty().function, linked->executable(Form::Plain));
    initialize(function->ownedCode, code, function->function, function, function->linked, linked, function->globals, globals, function->builtins, builtins, function->name, code->name.bits(), function->qualname, code->qualname.bits(), function->module, module);
    return tellWatchers(WatchedFunctions, 0, function), function;
}

PyFunction* PyFunction::create(PyCode* code, PyDict* globals)
{
    JSValue builtins = TRY(builtinsFromGlobals(globals));
    return create(LinkedCode::link(code, globals, builtins), globals, builtins);
}

PY_TYPE(method_form, "method_form", PyForm, object, DisallowInstantiation | ImmutableType)

PyForm* newCallee(LinkedCode* linked, Form form, PyFunction* function)
{
    auto* callee = make<PyForm>(TYPE(method_form), linked->executable(form));
    vm().pythonFormStructures[0] = callee->structureID();
    if (!function)
        neverCount(callee);
    callee->ownedFunction = form == Form::Body ? function : nullptr;
    callee->closure = function ? function->closure.get() : nullptr;
    callee->function = function;
    callee->linked = linked;
    return callee;
}

PyForm* PyFunction::methodForm() { return methodFormIfMade ? methodFormIfMade : (methodFormIfMade = OWN(newCallee(linked, Form::Method, this)), methodFormIfMade); }

PY_TYPE(function, "function", PyFunction, object)
MEMBER(function, __closure__, closure)
MEMBER(function, __globals__, globals)
MEMBER(function, __builtins__, builtins)

GETTER(function, __doc__)(PyFunction* self) { return self->doc ? self->doc : self->doc = self->code()->flags & CO_HAS_DOCSTRING ? orNone(self->code()->docString()) : None; }

NEW(function)(PyType*, PyCode* code, PyDict* globals, JSValue name, JSValue defaults, JSValue closure, JSValue keywordDefaults)
{
    if (!isNone(name) && !isStr(name))
        return typeError("arg 3 (name) must be None or string");
    if (!isNone(defaults) && !isTuple(defaults))
        return typeError("arg 4 (defaults) must be None or tuple");
    if (!isTuple(closure) && (code->freeCount || !isNone(closure)))
        return typeError(isNone(closure) ? "arg 5 (closure) must be tuple" : "arg 5 (closure) must be None or tuple");
    if (!isNone(keywordDefaults) && !isDict(keywordDefaults))
        return typeError("arg 6 (kwdefaults) must be None or dict");
    PyTuple* cells = isNone(closure) ? emptyTuple() : asTuple(closure);
    if (code->freeCount != cells->size())
        return valueError("%U requires closure of length %d, not %zd", code->name, code->freeCount, cells->size());
    for (JSValue cell : *cells) {
        if (!isExactly(cell, ty().cell))
            return typeError("arg 5 (closure) expected cell, found %s", cell);
    }
    TRY(AUDIT("function.__new__", code));
    PyFunction* function = TRY(PyFunction::create(code, globals));
    if (!isNone(name))
        function->name = name;
    function->defaults = asOrNull<PyTuple>(defaults);
    function->setClosure(asOrNull<PyTuple>(closure));
    function->keywordDefaults = asOrNull<PyDict>(keywordDefaults);
    return function;
}

SLOT(function, tp_repr)(PyFunction* self) { return format("<function %U at %p>", self->qualname, self); }
SLOT(function, tp_call)(PyFunction* self, const Args& args) { return callFunction(self, { }, args); }
SLOT(function, tp_descr_get)(JSValue self, JSValue object, JSValue) { return !object || isNone(object) ? self : newMethod(self, object); }

static JSValue auditedGet(PyFunction* self, JSString* name, JSValue value) { return noted(value), AUDIT("object.__getattr__", self, name) ? orNone(value) : JSValue(); }
static bool auditSet(PyFunction* self, JSString* name, JSValue value) { return value ? AUDIT("object.__setattr__", self, name, value) : AUDIT("object.__delattr__", self, name); }
static bool assign(auto& field, auto value)
{
    field = value;
    return true;
}

GETTER(function, __code__)(PyFunction* self) { return auditedGet(self, ID(__code__), unlessRedirected(self)->code()); }
SETTER(function, __code__)(PyFunction* self, JSValue value)
{
    if (!value || !isCode(value))
        return typeError("__code__ must be set to a code object");
    TRY(auditSet(self, ID(__code__), value));
    auto* code = as<PyCode>(value);
    if (ssize cells = self->closure ? self->closure->size() : 0; cells != code->freeCount)
        return valueError("%U() requires a code object with %zd free vars, not %d", self->name, cells, code->freeCount);
    if ((unlessRedirected(self)->code()->flags ^ code->flags) & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR))
        TRY(deprecationWarning("Assigning a code object of non-matching type is deprecated (e.g., from a generator to a plain function)"));
    return tellWatchers(WatchedFunctions, 2, self, value), replaceCode(unlessRedirected(self), code);
}
bool replaceCode(PyFunction* self, PyCode* code)
{
    SUCCEEDS(function_get___doc__(self));
    LinkedCode* old = self->linked;
    keepWhatIsRunning(old), self->ownedCode = code;
    LinkedCode* linked = LinkedCode::link(code, self->globals, self->builtins);
    PyCallee* form = self->methodFormIfMade;
    linked->executable(Form::Plain), form && linked->executable(Form::Method);
    withoutCompilers([&] { self->setExecutable((self->linked = linked)->executable(Form::Plain)), form ? form->setExecutable((form->linked = linked)->executable(Form::Method)) : void(); });
    if (old->functionDidChange(); old->executables[static_cast<int>(Form::Construct)])
        descriptorWillChange();
    return true;
}

GETTER(function, __name__)(PyFunction* self) { return self->name; }
SETTER(function, __name__)(PyFunction* self, JSValue value) { return value && isStr(value) ? assign(self->name, value) : typeError("__name__ must be set to a string object"); }
GETTER(function, __qualname__)(PyFunction* self) { return self->qualname; }
SETTER(function, __qualname__)(PyFunction* self, JSValue value) { return value && isStr(value) ? tellWatchers(WatchedFunctions, 5, self, value), assign(self->qualname, value) : typeError("__qualname__ must be set to a string object"); }
SETTER(function, __doc__)(PyFunction* self, JSValue value) { return assign(self->doc, orNone(value)); }
GETTER(function, __module__)(PyFunction* self) { return orNone(self->module); }
SETTER(function, __module__)(PyFunction* self, JSValue value) { return assign(self->module, value); }

GETTER(function, __defaults__)(PyFunction* self) { return auditedGet(self, ID(__defaults__), self->defaults); }
SETTER(function, __defaults__)(PyFunction* self, JSValue value)
{
    value = unlessNone(value);
    if (value && !isTuple(value))
        return typeError("__defaults__ must be set to a tuple object");
    TRY(auditSet(self, ID(__defaults__), value) && (tellWatchers(WatchedFunctions, 3, self, value), assign(self->defaults, asOrNull<PyTuple>(value))));
    self->linked->functionDidChange();
    return true;
}

GETTER(function, __kwdefaults__)(PyFunction* self) { return auditedGet(self, ID(__kwdefaults__), self->keywordDefaults); }
SETTER(function, __kwdefaults__)(PyFunction* self, JSValue value)
{
    value = unlessNone(value);
    if (value && !isDict(value))
        return typeError("__kwdefaults__ must be set to a dict object");
    return auditSet(self, ID(__kwdefaults__), value) && (tellWatchers(WatchedFunctions, 4, self, value), assign(self->keywordDefaults, asOrNull<PyDict>(value)));
}

GETTER(function, __annotate__)(PyFunction* self) { return orNone(self->annotate); }
SETTER(function, __annotate__)(PyFunction* self, JSValue value)
{
    if (!value)
        return typeError("__annotate__ cannot be deleted");
    if (!isNone(value) && !isCallable(value))
        return typeError("__annotate__ must be callable or None");
    if (!isNone(value))
        self->annotations.clear();
    return assign(self->annotate, value);
}

GETTER(function, __annotations__)(PyFunction* self)
{
    if (!self->annotations) {
        JSValue annotations = TRY(isCallable(self->annotate) ? call(self->annotate, pyInt(1)) : newDict());
        if (!isDict(annotations))
            return typeError("__annotate__() must return a dict, not %T", annotations);
        self->annotations = annotations;
    } else if (isExactTuple(self->annotations)) {
        PyTuple* pairs = asTuple(self->annotations);
        PyDict* annotations = newDict();
        for (ssize i = 0; i + 1 < pairs->size(); i += 2)
            TRY(annotations->set(pairs->at(i), pairs->at(i + 1)));
        self->annotations = annotations;
    }
    return self->annotations;
}
SETTER(function, __annotations__)(PyFunction* self, JSValue value)
{
    value = unlessNone(value);
    if (value && !isDict(value))
        return typeError("__annotations__ must be set to a dict object");
    self->annotate.clear();
    return assign(self->annotations, value);
}

GETTER(function, __type_params__)(PyFunction* self) { return self->typeParams ? self->typeParams.get() : emptyTuple(); }
SETTER(function, __type_params__)(PyFunction* self, JSValue value) { return value && isTuple(value) ? assign(self->typeParams, asTuple(value)) : typeError("__type_params__ must be set to a tuple"); }

PyCell* newCell(JSValue value)
{
    auto* cell = make<PyCell>(ty().cell);
    return initialize(cell->value, value), cell;
}

PY_TYPE(cell, "cell", PyCell, object)
NEW(cell)(PyType*, const Args& args) { return unpackArgs("cell", args, 0, 1) ? newCell(args.get(0)) : nullptr; }
SLOT(cell, tp_repr)(PyCell* self) { return self->value ? format("<cell at %p: %.80s object at %p>", self, self->value, self->value) : format("<cell at %p: empty>", self); }
SLOT(cell, tp_richcompare)(PyCell* self, JSValue other, CompareOp op)
{
    if (!isExactly(other, ty().cell))
        return NotImplemented;
    JSValue a = noted(self->value);
    JSValue b = noted(as<PyCell>(other)->value);
    return a && b ? richCompare(a, b, op) : pyBool(compareWith(op, !b, !a));
}
GETTER(cell, cell_contents)(PyCell* self) { return self->value ? self->value.get() : valueError("Cell is empty"); }
SETTER(cell, cell_contents)(PyCell* self, JSValue value) { return assign(self->value, value); }

#include "PyFunction.inc"

} // namespace JSC::Py
