#include "config.h"
#include "Py.h"

#include "AsyncContextSwapScope.h"

namespace JSC::Py {

struct PyContextVar : PyObject {
    PY_CELL(PyContextVar, PyObject)
    PY_FIELDS(JSValue, name, JSValue, defaultValue)
    uint64_t number { rt().contextVarCount++ };
};

// A node of a trie has a bit for each digit of a number that it knows, followed by pairs of a variable and its value, or of None and a node.
struct Place {
    Place(PyTuple* node, JSValue variable, unsigned shift) : bits(node->at(0).asInt32()), bit(1 << (as<PyContextVar>(variable)->number >> shift & 15)) { }
    unsigned bits, bit, index { 1 + 2U * std::popcount(bits & (bit - 1)) };
};
static PyTuple* emptyNode() { return asTuple(LAZY(tupleOf(jsNumber(0)))); }
static JSValue valueIn(PyTuple* node, JSValue variable)
{
    for (unsigned shift = 0;; shift += 4) {
        Place place { node, variable, shift };
        if (!(place.bits & place.bit) || !isNone(node->at(place.index)))
            return (place.bits & place.bit) && node->at(place.index) == variable ? node->at(place.index + 1) : JSValue();
        node = asTuple(node->at(place.index + 1));
    }
}
// Without a value, the variable is removed. It has to be there.
static PyTuple* with(PyTuple* node, JSValue variable, JSValue value, unsigned shift = 0, bool mayChange = true)
{
    auto [bits, bit, index] = Place { node, variable, shift };
    mayChange &= isUnique(node);
    if (JSValue other = bits & bit ? node->at(index) : variable; other != variable) {
        PyTuple* child = with(isNone(other) ? asTuple(node->at(index + 1)) : with(emptyNode(), other, node->at(index + 1), shift + 4, false), std::exchange(variable, None), value, shift + 4, mayChange);
        value = child->size() > 1 ? child : JSValue();
    }
    if (mayChange && value && (bits & bit))
        return node->set(index, variable), node->set(index + 1, value), node;
    Vector<JSValue, 33> items { jsNumber(value ? bits | bit : bits ^ bit) };
    items.append(node->span().subspan(1, index - 1)), value ? items.appendList({ variable, value }) : void(), items.append(node->span().subspan(index + !!(bits & bit) * 2));
    return newTuple(items);
}
static PyList* collect(PyTuple* node, PyList* result = newList())
{
    for (ssize i = 1; i < node->size(); i += 2)
        isNone(node->at(i)) ? !!collect(asTuple(node->at(i + 1)), result) : result->append(node->at(i)) && result->append(node->at(i + 1));
    return result;
}

struct PyContext : PyObject {
    PY_CELL(PyContext, PyObject)
    PY_FIELDS(PyTuple*, variables, JSValue, previous, JSValue, imports, JSValue, behindWrappers, Unowned<JSValue>, asyncContext) // Its own, or the previous one while it is entered.
    void set(JSValue variable, JSValue value, JSValue old) { count += !old - !value, variables = with(variables, variable, value); }
    ssize count { 0 };
    uint64_t thread { 0 };
    bool isEntered { false }, isPublished { false }, isResumed { false }, keepsThread { false }, hasLoop { false };
};
struct PyContextToken : PyObject {
    PY_CELL(PyContextToken, PyObject)
    PY_FIELDS(PyContext*, context, JSValue, variable, JSValue, oldValue)
    bool wasUsed { false };
};
PY_TYPE(Context, "_contextvars.Context", PyContext, object)
PY_TYPE(ContextVar, "_contextvars.ContextVar", PyContextVar, object)
PY_TYPE(Token, "_contextvars.Token", PyContextToken, object)
PY_TYPE(TokenMissing, "Token.MISSING", PyObject, object)
PY_TYPE(context_keys, "keys", PyIndexIterator, object)
PY_TYPE(context_values, "values", PyIndexIterator, object)
PY_TYPE(context_items, "items", PyIndexIterator, object)

static JSValue asyncContext() { return AsyncContextSwapScope::current(vm(), global()); }
JSValue exchangeAsyncContext(JSValue value)
{
    JSValue old = asyncContext();
    return old == orNone(value) ? void() : global()->m_asyncContextData->putInternalField(vm(), 0, orNone(value)), old;
}
static PyContext* newContext(PyContext* original = nullptr)
{
    PyTuple* variables = original ? original->variables.get() : emptyNode();
    auto* self = make<PyContext>(TYPE(Context));
    initialize(self->variables, variables), self->count = original ? original->count : 0;
    if (JSValue imports = original ? rt().runningImports.get() ?: original->imports : JSValue()) [[unlikely]]
        self->imports = imports;
    if (JSValue wrapped = original ? rt().behindWrappers.get() ?: original->behindWrappers : JSValue()) [[unlikely]]
        self->behindWrappers = wrapped;
    if (original && vm().isAsyncContextTrackingEnabled()) [[unlikely]]
        self->asyncContext = embedder.withContext(global(), original->isEntered || original == rt().context ? asyncContext() : orNone(original->asyncContext), nullptr);
    return self;
}
static PyContext* currentContext() { return as<PyContext>(rt().context ?: (rt().context = newContext())); }
JSValue currentContextObject() { return currentContext()->isEntered ? currentContext() : (currentContext()->asyncContext = asyncContext(), currentContext()); }
JSValue copyCurrentContext() { return newContext(currentContext()); }
void copyCurrentContextTo(JSValue context) { as<PyContext>(context)->variables = currentContext()->variables.get(), as<PyContext>(context)->count = currentContext()->count; }
JSValue importsOf(JSValue context) { return context ? as<PyContext>(context)->imports : JSValue(); }
JSValue behindWrappers() { return rt().behindWrappers.get() ?: rt().context ? as<PyContext>(rt().context)->behindWrappers : JSValue(); }
bool isEntered(JSValue context) { return as<PyContext>(context)->isEntered; }

bool enterContext(JSValue value)
{
    if (!isExactly(value, TYPE(Context)))
        return typeError("an instance of Context was expected");
    if (std::exchange(as<PyContext>(value)->isEntered, true))
        return runtimeError("cannot enter context: %R is already entered", value);
    as<PyContext>(value)->previous = rt().context.exchange(value);
    as<PyContext>(value)->asyncContext = exchangeAsyncContext(as<PyContext>(value)->asyncContext);
    return tellWatchers(WatchedContexts, 1, value), true;
}

bool exitContext(JSValue value)
{
    if (rt().context != value)
        return runtimeError(as<PyContext>(value)->isEntered ? "cannot exit context: thread state references a different context object" : "cannot exit context: %R has not been entered", value);
    rt().context = as<PyContext>(value)->previous.take();
    as<PyContext>(value)->isEntered = false;
    as<PyContext>(value)->asyncContext = exchangeAsyncContext(as<PyContext>(value)->asyncContext);
    return tellWatchers(WatchedContexts, 1, orNone(rt().context)), true;
}

void publishContext()
{
    if (auto* self = as<PyContext>(rt().context); self->isEntered && self->previous != self && !rt().ownsVM && !std::exchange(self->isPublished, true))
        self->keepsThread || (self->thread = serialNumberOf(rt().thread), self->hasLoop = !!rt().runningLoop), rt().hasPublishedContexts = true, exchangeAsyncContext(embedder.withContext(global(), asyncContext(), lent(self)));
}
bool resumeContext()
{
    auto* self = as<PyContext>(TRY(embedder.contextIn(global(), asyncContext())));
    TRY(self != rt().context);
    if (auto* copy = self->isEntered || self->thread != serialNumberOf(rt().thread) ? newContext(self) : nullptr)
        return copy->thread = self->thread, copy->hasLoop = self->hasLoop, copy->keepsThread = true, enterContext(copy);
    return enterContext(self), self->asyncContext = exchangeAsyncContext(self->asyncContext), self->isResumed = true;
}
PyThread* threadOfContext()
{
    PyThread* thread = TRY(vm().hasOtherPythonThreads && rt().context && as<PyContext>(rt().context)->hasLoop ? threadWithSerialNumber(as<PyContext>(rt().context)->thread) : nullptr);
    return thread != rt().thread && stateOf(thread).runningLoop ? thread : nullptr;
}
void suspendContext()
{
    auto* self = as<PyContext>(noted(rt().context.get()));
    if (std::exchange(self->isResumed, false))
        self->asyncContext = exchangeAsyncContext(self->asyncContext);
    exitContext(self);
}

static Maybe findIn(PyContext* self, JSValue key) { return isExactly(key, TYPE(ContextVar)) ? Maybe(valueIn(self->variables, key)) : typeError("a ContextVar key was expected, got %R", key); }
NEW(Context)(PyType*, const Args& args) { return args.isEmpty() ? newContext() : typeError("Context() does not accept any arguments"); }
static Truth haveSameValues(PyTuple* a, PyTuple* b)
{
    FOR_EACH(variable, a == b ? emptyTuple() : JSValue(PyIndexIterator::create(TYPE(context_keys), collect(a)))) {
        if (JSValue value = valueIn(b, variable); !value || !TRY(equals(valueIn(a, variable), value)))
            return false;
    }
    return true;
}
USE_SLOT(Context, tp_hash, hashNotImplemented)
SLOT(Context, tp_richcompare)(PyContext* self, JSValue other, CompareOp op)
{
    if (!isExactly(other, TYPE(Context)) || (op != EQ && op != NE))
        return NotImplemented;
    return pyBool((self->count == as<PyContext>(other)->count && TRY(haveSameValues(asTuple(noted(self->variables)), asTuple(noted(as<PyContext>(other)->variables))))) == (op == EQ));
}
SLOT(Context, mp_length)(PyContext* self) { return self->count; }
SLOT(Context, mp_subscript)(PyContext* self, JSValue key) { return TRY(findIn(self, key)) ?: keyError(key); }
SLOT(Context, sq_contains)(PyContext* self, JSValue key) { return !!TRY(findIn(self, key)); }
DEF(Context, get)(PyContext* self, JSValue key, JSValue defaultValue) { return TRY(findIn(self, key)) ?: defaultValue; }
DEF(Context, items)(PyContext* self) { return PyIndexIterator::create(TYPE(context_items), collect(self->variables)); }
DEF(Context, keys)(PyContext* self) { return PyIndexIterator::create(TYPE(context_keys), collect(self->variables)); }
DEF(Context, values)(PyContext* self) { return PyIndexIterator::create(TYPE(context_values), collect(self->variables)); }
USE_SLOT(Context, tp_iter, Context_keys)
DEF(Context, copy)(PyContext* self) { return newContext(self); }
DEF(Context, run)(PyContext* self, const Args& args)
{
    TRY(args.size() ? enterContext(self) : typeError("run() missing 1 required positional argument"));
    JSValue result = apply(args[0], args.dropFirst());
    return exitContext(self) && result && (rt().callsOfJS == rt().callsBeforeJobs || runJobsAfterCallback()) ? result : JSValue();
}
SLOT(context_keys, tp_iternext)(PyIndexIterator* self)
{
    TRY(self->index < asList(self->sequence)->size() || raiseObject(ty().StopIteration));
    Values pair(asList(self->sequence)->data() + std::exchange(self->index, self->index + 2), 2);
    return isExactly(self, TYPE(context_items)) ? newTuple(pair) : pair[isExactly(self, TYPE(context_values))];
}
SLOT(context_keys, mp_length)(PyIndexIterator* self) { return asList(self->sequence)->size() / 2; }
SHARE(context_values, context_keys, ALL_SLOTS)
SHARE(context_items, context_keys, ALL_SLOTS)

NEW(ContextVar, "ParseKeywords:(name, /, *, default=<unrepresentable>)")(PyType* type, JSValue name, JSValue defaultValue)
{
    TRY(isStr(name) ? hash(name) : typeError("context variable name must be a str"));
    auto* self = make<PyContextVar>(type);
    self->name = name;
    self->defaultValue = defaultValue;
    return self;
}
JSValue newContextVar(JSString* name, JSValue defaultValue) { return ContextVar___new__(TYPE(ContextVar), name, defaultValue); }
JSValue contextVarValue(JSValue variable) { return rt().context ? valueIn(as<PyContext>(rt().context)->variables, variable) : JSValue(); }
JSValue setContextVar(JSValue variable, JSValue value)
{
    auto* token = make<PyContextToken>(TYPE(Token));
    token->context = currentContext();
    token->variable = variable;
    token->oldValue = contextVarValue(variable);
    return token->context->set(variable, value, token->oldValue), token;
}
SLOT(ContextVar, tp_repr)(PyContextVar* self) { return self->defaultValue ? format("<ContextVar name=%R default=%R at %p>", self->name, self->defaultValue, self) : format("<ContextVar name=%R at %p>", self->name, self); }
SLOT(ContextVar, tp_hash)(PyContextVar* self) { return hashPointer(self); }
JSValue contextVarValueOr(JSValue variable, JSValue fallback) { return contextVarValue(variable) ?: fallback ?: as<PyContextVar>(variable)->defaultValue.get(); }
DEF(ContextVar, get)(JSValue self, JSValue defaultValue) { return contextVarValueOr(self, defaultValue) ?: raiseObject(ty().LookupError, self); }
DEF(ContextVar, set)(JSValue self, JSValue value) { return setContextVar(self, value); }
DEF(ContextVar, reset)(JSValue self, JSValue value)
{
    if (!isExactly(value, TYPE(Token)))
        return typeError("expected an instance of Token, got %R", value);
    auto* token = as<PyContextToken>(value);
    if (token->wasUsed)
        return runtimeError("%R has already been used once", token);
    if (token->variable != self || token->context != currentContext())
        return valueError(token->variable != self ? "%R was created by a different ContextVar" : "%R was created in a different Context", token);
    token->wasUsed = true;
    JSValue current = contextVarValue(self);
    return current || token->oldValue ? token->context->set(self, token->oldValue, current), None : raiseObject(ty().LookupError, self);
}
MEMBER(ContextVar, name, name)

static JSValue missing() { return LAZY(TYPE(TokenMissing)->allocate()); }
SLOT(TokenMissing, tp_repr)(JSValue) { return STR("<Token.MISSING>"); }
NEW(Token)(PyType*, const Args&) { return runtimeError("Tokens can only be created by ContextVars"); }
SLOT(Token, tp_repr)(PyContextToken* self) { return format("<Token%s var=%R at %p>", self->wasUsed ? " used" : "", self->variable, self); }
USE_SLOT(Token, tp_hash, hashNotImplemented)
DEF(Token, __enter__)(JSValue self) { return self; }
DEF(Token, __exit__)(PyContextToken* self, JSValue, JSValue, JSValue) { return ContextVar_reset(self->variable, self); }
GETTER(Token, var)(PyContextToken* self) { return self->variable; }
GETTER(Token, old_value)(PyContextToken* self) { return self->oldValue.get() ?: missing(); }
CONSTANT(Token, MISSING, missing())

PY_MODULE(contextvars, "_contextvars")(PyModule* module) { return module->add(TYPE(Context)) && module->add(TYPE(ContextVar)) && module->add(TYPE(Token)); }
DEF(contextvars, copy_context)() { return copyCurrentContext(); }

#include "PyContext.inc"

} // namespace JSC::Py
