#include "config.h"
#include "PyCode.h"

#include "PyParser.h"
#include "PySymbolTable.h"
#include <unistd.h>

namespace JSC::Py {

extern TypeSpec enumerate_spec, reversed_spec, sentinel_spec;

JSValue builtin(JSString* name)
{
    JSValue value = TRY(getOptionalItem(currentBuiltins(), name));
    return value ? value : raiseObject(ty().AttributeError, name);
}

bool writeObject(JSValue file, JSValue value, JSValue (*convert)(JSValue))
{
    PoolScope poolScope;
    bool isUnbound;
    JSValue write = TRY(getMethod(file, ID(write), isUnbound));
    JSValue text = TRY(convert(value));
    return !!(isUnbound ? applyWithSelf(write, file, { text }) : call(write, text));
}

// filter, map, zip

static JSValue newFunctionIterator(PyType* type, JSValue function, Values iterables, bool isStrict)
{
    bool arePlain = !isStrict && !iterables.empty() && std::ranges::all_of(iterables, isPlainSequence);
    PyTuple* sources = TRY(newTuple(iterables));
    for (ssize i = 0, mark = pool.size; !arePlain && i < sources->size(); ++i, drainPool(mark))
        sources->set(i, TRY(iter(sources->at(i))));
    auto* self = make<PyFunctionIterator>(type);
    self->position = arePlain ? jsNumber(0) : JSValue();
    self->sources = sources;
    self->function = function;
    self->isStrict = isStrict;
    return self;
}

static PyTuple* iteratorsOf(PyFunctionIterator* self)
{
    if (JSValue state = self->position.take()) {
        int position = state.asInt32() & INT32_MAX, isBeforeEnd = state.asInt32() < 0;
        self->sources = newTuple(self->sources->span());
        for (ssize i = 0; i < self->sources->size(); ++i) {
            JSValue source = self->sources->at(i);
            bool hasEnded = isBeforeEnd && source == spent(source) && !itemOfPlainSequence(source, position);
            self->sources->set(i, iteratorOfPlainSequence(source, hasEnded ? state.asInt32() : position + isBeforeEnd));
            isBeforeEnd &= !hasEnded;
        }
    }
    return self->sources;
}

static JSValue nextOf(PyFunctionIterator* self, ssize i)
{
    if (!self->position || self->position->asInt32() < 0)
        return rawNext(iteratorsOf(self)->at(i));
    JSValue item = itemOfPlainSequence(self->sources->at(i), self->position->asInt32());
    self->position = jsNumber(item ? self->position->asInt32() + (i + 1 == self->sources->size()) : self->position->asInt32() | INT32_MIN);
    if (!item)
        self->sources->set(i, spent(self->sources->at(i)));
    return item;
}

static Failure checkLengths(PyFunctionIterator* self, const char* name, ssize i)
{
    TRY(self->isStrict && (!hasError() || swallow(ty().StopIteration)));
    bool isShorter = i;
    while (!isShorter && ++i < self->sources->size() && !TRY(next(self->sources->at(i)))) { }
    return i < self->sources->size() ? valueError("%s() argument %zd is %s than argument%s%zd", name, i + 1, isShorter ? "shorter" : "longer", i == 1 ? " " : "s 1-", i) : Failure();
}

static PyTuple* nextOfEach(PyFunctionIterator* self, const char* name)
{
    PyTuple* items = newTuple(self->sources->size());
    for (ssize i = 0; i < items->size(); ++i)
        items->set(i, TRY_OR(return checkLengths(self, name, i), nextOf(self, i)));
    return items;
}

static JSValue reduce(PyFunctionIterator* self, JSValue args) { return self->isStrict ? tupleOf(typeOf(self), args, True) : tupleOf(typeOf(self), args); }

static JSValue applyToItems(JSValue function, PyTuple* items)
{
    PoolMark mark;
    JSValue result = apply(function, Args(items->span()));
    mark.returning(result), ensureStillAliveHere(items);
    return std::ranges::reverse(items->data(), items->data() + items->size()), result;
}

PY_TYPE(map, "map", PyFunctionIterator, object)
NEW(map, "ParseKeywords:(*args, strict=False)")(PyType* type, Values args, bool isStrict) { return args.size() < 2 ? typeError("map() must have at least two arguments.") : newFunctionIterator(type, args[0], args.subspan(1), isStrict); }
SLOT(map, tp_iternext)(PyFunctionIterator* self) { return self->sources->size() == 1 ? call(self->function, TRY(nextOf(self, 0))) : applyToItems(self->function, TRY(nextOfEach(self, "map"))); }
DEF(map, __reduce__)(PyFunctionIterator* self) { return reduce(self, add(tupleOf(self->function.get() ?: self->predicate), iteratorsOf(self))); }
DEF(map, __setstate__)(PyFunctionIterator* self, bool isStrict)
{
    iteratorsOf(self);
    self->isStrict = isStrict;
    return None;
}

PY_TYPE(zip, "zip", PyFunctionIterator, object)
NEW(zip, "ParseKeywords:(*iterables, strict=False)")(PyType* type, Values iterables, bool isStrict)
{
    auto* self = as<PyFunctionIterator>(TRY(newFunctionIterator(type, { }, iterables, isStrict)));
    return self->lent = newTupleToLend(iterables.size()), self;
}
SLOT(zip, tp_iternext)(PyFunctionIterator* self)
{
    return recycleFor(self->lent, TRY(self->sources->size()), [&](ssize i) { return nextOf(self, i) ?: checkLengths(self, "zip", i); });
}
DEF(zip, __reduce__)(PyFunctionIterator* self) { return reduce(self, iteratorsOf(self)); }
SHARE(zip, map, __setstate__)

PY_TYPE(filter, "filter", PyFunctionIterator, object)
NEW(filter)(PyType* type, JSValue function, JSValue iterable) {
    auto* self = as<PyFunctionIterator>(TRY(newFunctionIterator(type, { }, { &iterable, 1 }, false)));
    return self->predicate = function, self;
}
SLOT(filter, tp_iternext)(PyFunctionIterator* self)
{
    for (PoolMark mark; JSValue item = nextOf(self, 0); mark.finish()) {
        if (TRY(satisfies(self->predicate, item)))
            return item;
    }
    return { };
}
SHARE(filter, map, __reduce__)

// Compiling

static JSValue finishCompiling(AST::Root* root, AST::Arena& arena, JSValue filename, int flags, int optimize, JSValue module)
{
    optimize = optimize < 0 ? rt().config.optimize : optimize;
    if (!(flags & PyCF_ONLY_AST))
        return AST::compile(root, arena, filename, flags, optimize, module);
    auto future = TRY(futureFeatures(root, filename));
    TRY_KEEPING(AST::preprocess(root, arena, filename, optimize, future.flags | flags, (flags & PyCF_OPTIMIZED_AST) == PyCF_ONLY_AST, false, module));
    return AST::toObject(root);
}

JSValue compileSource(std::string_view source, JSValue filename, char mode, int flags, int optimize, JSValue module, int featureVersion)
{
    TRY(AUDIT("compile", flags & PyCF_SOURCE_IS_FILE ? None : newBytes(source), filename));
    AST::Arena arena;
    StartRule rule = mode == 'x' ? StartRule::File : mode == 'v' ? StartRule::Eval : mode == 'i' ? StartRule::Single : StartRule::FunctionType;
    PoolMark mark;
    AST::Root* root = parse(arena, source, rule, filename, flags, featureVersion < 0 ? 15 : featureVersion, module);
    return mark.returning(root ? finishCompiling(root, arena, filename, flags, optimize, module) : JSValue());
}

JSValue compileInteractively(const LineReader& reader, JSValue filename, int flags, JSString*& source)
{
    TRY(AUDIT("compile", None, filename));
    AST::Arena arena;
    AST::Root* root = TRY(parseInteractively(arena, reader, filename, flags, source));
    Str name(filename);
    bool isBracketed = name.size() >= 2 && name[0] == '<' && name[name.size() - 1] == '>';
    return finishCompiling(root, arena, format(isBracketed ? "%U-%d>" : "%U-%d", name.substring(0, name.size() - isBracketed), rt().interactiveSourceCount++), flags, -1, ID(__main__));
}

PyBytes* sourceAsBytes(JSValue source, const char* function, const char* what, int& flags)
{
    Buffer buffer;
    if (isStr(source))
        flags |= PyCF_IGNORE_COOKIE;
    else if (!(buffer.acquire(isExactBytes(source) ? source : isBytes(source) ? TRY(newBytes(as<PyBytes>(source)->span())) : isByteArray(source) ? TRY(newBytes(as<PyByteArray>(source)->span())) : source)))
        return typeError("%s() arg 1 must be a %s object", function, what);
    PyBytes* result = TRY(buffer ? newBytes(buffer.span()) : encodeUTF8(source));
    return textOf(result->span()).contains('\0') ? raise(ty().SyntaxError, "source code string cannot contain null bytes") : result;
}

static JSValue runningMainGlobals() { return rt().threadRunningMain == rt().thread || (!rt().threadRunningMain && isMainThread()) ? namespaceOfMain() : None; }
JSValue localsToList() { return shownGlobals() ? currentLocals() : unlessNone(TRY(runningMainGlobals())) ?: currentLocals(); }

static bool findNamespaces(JSValue& globals, JSValue& locals)
{
    bool isFromFrame = isNone(globals) && shownGlobals();
    if (isNone(globals))
        globals = isFromFrame ? shownGlobals() : TRY(runningMainGlobals());
    if (isNone(locals))
        locals = isFromFrame ? TRY(currentLocals()) : globals;
    return true;
}

static bool ensureBuiltins(PyDict* globals)
{
    return TRY(globals->contains(ID(__builtins__))) || (isDict(globals) ? globals->set(ID(__builtins__), currentBuiltins()) : typeError("cannot assign __builtins__ to frozendict globals"));
}

static JSValue runSource(JSValue source, const char* function, PyDict* globals, JSValue locals)
{
    int flags = PyCF_SOURCE_IS_UTF8 | inheritedCompilerFlags();
    std::string_view text = textOf(TRY(sourceAsBytes(source, function, "string, bytes or code", flags))->span());
    if (function[1] == 'v')
        text.remove_prefix(std::min(text.find_first_not_of(" \t"), text.size()));
    JSValue module = TRY(globals->find(ID(__name__)));
    JSValue code = TRY(compileSource(text, STR("<string>"), function[1], flags, -1, module && isStr(module) ? module : JSValue()));
    TRY(AUDIT("exec", code));
    return evalCode(as<PyCode>(code), globals, locals);
}

PyTuple* resolveBases(PyTuple* bases)
{
    Held<PyList*> result;
    for (ssize i = 0, mark = pool.size; i < bases->size(); ++i, drainPool(mark)) {
        JSValue method = isType(bases->at(i)) ? JSValue() : TRY(getOptionalAttr(bases->at(i), ID(__mro_entries__)));
        if (!method) {
            TRY(!result || result->append(bases->at(i)));
            continue;
        }
        JSValue entries = TRY(callOnce(method, bases));
        TRY(isTuple(entries) ? (result = result.get() ?: newList(bases->span().first(i)))->extend(TRY(FastSequence::of(entries, "can only assign an iterable")).span()) : typeError("__mro_entries__ must return a tuple"));
    }
    return properTypes(result ? result->toTuple() : bases);
}

Failure raiseNoItems(JSValue function) { return valueError("%U() iterable argument is empty", function); }
static JSValue extreme(const char* name, CompareOp op, const Args& all)
{
    static constexpr const char* names[] = { "key", "default" };
    JSValue options[2];
    TRY(checkPositional(name, all.size(), 1, ssizeMax) && (!all.keywords || Signature { name, names, 2, 0, 0, 2 }.bind(all.onlyKeywords(), options)));
    Values args = all.positional();
    JSValue key = orNone(options[0]), defaultValue = options[1];
    if (args.size() > 1 && defaultValue)
        return typeError("Cannot specify a default for %s() with multiple positional arguments", name);
    JSValue best, bestKey;
    auto consider = [&](JSValue item) -> bool {
        JSValue itemKey = isNone(key) ? item : TRY(call(key, item));
        if (!best || TRY(compare(itemKey, bestKey, op)))
            std::swap(best, item), std::swap(bestKey, itemKey), std::swap(item, itemKey);
        if (item != best && item != bestKey && item != itemKey)
            letGoInOrder({ &item, 1 }), ensureStillAliveHere(itemKey);
        return true;
    };
    if (args.size() > 1)
        return std::ranges::all_of(args, consider) ? best : JSValue();
    Iteration items = TRY(Iteration::untilReturn(args[0]));
    while (JSValue item = TRY_KEEPING(items.next(best, bestKey)))
        TRY_KEEPING(consider(item));
    return best ?: defaultValue ?: raiseNoItems(newStr(name));
}

struct CompensatedSum {
    void add(double x)
    {
        double sum = high + x;
        low += std::abs(high) >= std::abs(x) ? (high - sum) + x : (x - sum) + high;
        high = sum;
    }
    double value() const { return low && std::isfinite(low) ? high + low : high; }
    double high;
    double low { 0 };
};
JSValue errorOfSum(JSValue total, JSValue item, JSValue error)
{
    TRY_OR(return None, isExactFloat(total) && (isExactFloat(item) || isInt(item)));
    CompensatedSum sum { floatValue(total), floatValue(error) };
    return sum.add(isInt(item) ? TRY(intToDouble(item)) : floatValue(item)), pyFloat(sum.low);
}
JSValue compensate(JSValue total, JSValue error) { return pyFloat(CompensatedSum { floatValue(total), floatValue(error) }.value()); }
static std::optional<int64_t> sumAsInt(int64_t total, JSValue item)
{
    auto number = item.isInt32() ? item.asInt32() : isExactInt(item) || item.isBoolean() ? int64IfFits(item) : std::nullopt;
    return number && !__builtin_add_overflow(total, *number, &total) ? std::optional(total) : std::nullopt;
}
JSValue addsAsInts(JSValue total, JSValue item) { return pyBool(!!sumAsInt(*int64IfFits(total), item)); }
static JSValue addTheRest(Iteration& items, JSValue total)
{
    JSValue item;
    if (isExactly(total, ty().complex)) {
        CompensatedSum real { as<PyComplex>(total)->real };
        CompensatedSum imag { as<PyComplex>(total)->imag };
        while ((item = TRY(items.next())) && (isExactly(item, ty().complex) || isFloat(item) || isInt(item))) {
            real.add(isInt(item) ? TRY(intToDouble(item)) : isFloat(item) ? floatValue(item) : as<PyComplex>(item)->real);
            if (isComplex(item))
                imag.add(as<PyComplex>(item)->imag);
        }
        total = newComplex({ real.value(), imag.value() });
        total = TRY(add(total, TRY_OR(return total, item)));
    }
    while ((item = TRY_KEEPING(items.next(total))))
        total = TRY(add(total, item));
    return total;
}
JSValue finishSum(JSValue generator, JSValue total)
{
    Iteration items = *Iteration::of(generator);
    return addTheRest(items, items.adopt(total));
}

static JSValue standardStream(JSString* name)
{
    JSValue stream = TRY(sysAttr(name));
    return isNone(stream) ? runtimeError("lost sys.%U", name) : stream;
}

void flushIgnoringErrors(JSValue file)
{
    PoolScope poolScope;
    if (file && !callMethod(file, ID(flush)))
        clearError();
}

static Truth isTerminal(JSValue stream, int fd)
{
    JSValue number = TRY_OR(return (clearError(), false), callMethod(stream, ID(fileno)));
    return TRY(toInt64(number)) == fd && isatty(fd);
}

static std::optional<CString> textAttribute(JSValue object, JSString* name)
{
    JSValue value = TRY(getAttr(object, name));
    return isStr(value) ? utf8(value) : std::nullopt;
}

static Maybe inputFromTerminal(JSValue input, JSValue output, JSValue prompt)
{
    std::optional<CString> settings[4];
    for (int i = 0; i < (prompt ? 4 : 2); ++i)
        settings[i] = TRY_OR(return (clearError(), JSValue()), textAttribute(i < 2 ? input : output, i & 1 ? ID(errors) : ID(encoding)));
    flushIgnoringErrors(output);
    PyBytes* encoded = prompt ? TRY(encode(TRY(str(prompt)), *settings[2], *settings[3])) : emptyBytes();
    if (textOf(encoded->span()).contains('\0'))
        return valueError("input: prompt string cannot contain null characters");
    std::string line = TRY(readLine(stdin, stdout, encoded->chars()));
    if (line.empty())
        return raiseObject(ty().EOFError);
    line.pop_back();
    JSString* result = TRY(decode(bytesOf(line).first(line.size() - line.ends_with('\r')), *settings[0], *settings[1]));
    TRY(AUDIT("builtins.input/result", result));
    return result;
}

PY_MODULE(builtins, "builtins")(PyModule* module)
{
    rt().builtins = module->dict;
    rt().importFunction = module->dict->get(ID(__import__));
    rt().lazyImportFunction = module->dict->get(ID(__lazy_import__));
    for (auto [name, value] : { std::pair { "None", None }, { "Ellipsis", ellipsis() }, { "NotImplemented", NotImplemented }, { "False", False }, { "True", True } })
        module->add(name, value);
    for (PyType* type : { ty().bool_, ty().memoryview, ty().bytearray, ty().bytes, ty().classmethod, ty().complex, ty().dict, TYPE(enumerate), TYPE(filter), ty().float_, ty().frozendict, ty().frozenset, ty().property,
        ty().int_, ty().list, TYPE(map), ty().object, ty().range, TYPE(reversed), TYPE(sentinel), ty().set, ty().slice, ty().staticmethod, ty().str, ty().super, ty().tuple, ty().type, TYPE(zip) })
        module->add(type);
    module->add("__debug__", pyBool(!rt().config.optimize));
#define ADD(name) module->add(ty().name);
    FOR_EACH_PY_EXCEPTION(ADD)
    ADD(ExceptionGroup)
#undef ADD
    return module->add("EnvironmentError", ty().OSError) && module->add("IOError", ty().OSError) && (rt().initialBuiltins = module->dict->copy());
}

DEF(builtins, __build_class__)(const Args& args)
{
    JSValue function = TRY(args.size() < 2 ? typeError("__build_class__: not enough arguments") : isFunction(args[0]) ? args[0] : selfForNativeCode(args[0]));
    if (!isFunction(function) || !isStr(args[1]))
        return typeError("__build_class__: %s", !isFunction(function) ? "func must be a function" : "name is not a string");
    auto* body = as<PyFunction>(function);
    JSValue name = args[1];
    PyTuple* originalBases = newTuple(args.positional().subspan(2));
    PyTuple* bases = TRY(resolveBases(originalBases));
    PyDict* keywords = args.keywords ? TRY(args.keywordsAsDict()) : nullptr;
    JSValue meta = keywords ? TRY(keywords->pop(ID(metaclass))) : JSValue();
    if (!meta)
        meta = bases->size() ? shownTypeOf(bases->at(0)) : ty().type;
    if (isType(meta))
        meta = TRY(calculateMetaclass(asType(meta), bases));
    JSValue prepare = meta == ty().type ? JSValue() : TRY(getOptionalAttr(meta, ID(__prepare__)));
    JSValue space = prepare ? TRY(applyOnce(prepare, { { name, bases } }, keywords)) : newDict();
    if (!isMapping(space))
        return typeError("%.200s.__prepare__() must return a mapping, not %.200s", isType(meta) ? asType(meta)->name() : "<metaclass>", space);
    JSValue cell = TRY(enter(newCallee(body->linked, Form::Body, body), space, { }));
    TRY(bases == originalBases || std::ranges::all_of(*originalBases, isType) || setItem(space, ID(__orig_bases__), originalBases));
    JSValue result = TRY(apply(meta, { { name, bases, space } }, keywords));
    if (!isType(result) || !isExactly(cell, ty().cell) || as<PyCell>(cell)->value == result)
        return result;
    if (!as<PyCell>(cell)->value)
        return runtimeError("__class__ not set defining %.200R as %.200R. Was __classcell__ propagated to type.__new__?", name, result);
    return typeError("__class__ set to %.200R defining %.200R as %.200R", as<PyCell>(cell)->value, name, result);
}
DEF(builtins, __import__)(JSValue name, JSValue globals = { }, JSValue locals = { }, JSValue fromList = { }, int level = 0) { return importModuleLevel(name, globals, locals, fromList, level); }
DEF(builtins, __lazy_import__)(JSValue name, JSValue globals = { }, JSValue locals = { }, JSValue fromList = { }, int level = 0)
{
    if (!globals && !(globals = currentGlobals()))
        return typeError("__lazy_import__() missing globals when called without a frame");
    if (!isDict(globals))
        return typeError("expect dict for globals, got %T", globals);
    if (!TRY(asDict(globals)->contains(ID(__builtins__))))
        return valueError("unable to get builtins for lazy import");
    return lazyImportModuleLevel(name, TRY(builtinsFromGlobals(asDict(globals))), globals, locals ?: globals, fromList, level);
}
ONLY_WRITES(builtins, Nothing, abs, all, any, ascii, bin, callable, chr, divmod, format, getattr, hasattr, hash, hex, id, isinstance, issubclass, len, max, min, oct, ord, pow, repr, round, sorted, sum)
DEF(builtins, abs)(JSValue value) { return absolute(value); }
DEF(builtins, all)(JSValue iterable)
{
    FOR_EACH(item, iterable) {
        if (!TRY(isTrue(item)))
            return False;
    }
    return True;
}
DEF(builtins, any)(JSValue iterable)
{
    FOR_EACH(item, iterable) {
        if (TRY(isTrue(item)))
            return True;
    }
    return False;
}
DEF(builtins, ascii)(JSValue value) { return ascii(value); }
DEF(builtins, bin)(JSValue value) { return intToStr(TRY(toIndex(value)), 2); }
DEF(builtins, oct)(JSValue value) { return intToStr(TRY(toIndex(value)), 8); }
DEF(builtins, hex)(JSValue value) { return intToStr(TRY(toIndex(value)), 16); }
DEF(builtins, breakpoint)(const Args& args)
{
    JSValue hook = TRY(sysAttr(ID(breakpointhook)));
    TRY(AUDIT("builtins.breakpoint", hook));
    return apply(hook, args);
}
DEF(builtins, callable)(JSValue value) { return pyBool(isCallable(value)); }
DEF(builtins, chr)(JSValue value)
{
    ssize c = TRY(toSize(value, nullptr));
    return isValidIndex(c, maxCodePoint + 1) ? characterStr(c) : valueError("chr() arg not in range(0x110000)");
}
static bool isRunningModule()
{
    JSValue name = TRY(TRY(currentGlobals())->get(ID(__name__)));
    return isStr(name) && (equalStrings(asStr(name), "importlib._bootstrap") || equalStrings(asStr(name), "_frozen_importlib") || equalStrings(asStr(name), "runpy") || equalStrings(asStr(name), "zipimport"));
}
DEF(builtins, compile)(JSValue source, DecodedPath filename, const CString& mode, int givenFlags, bool dontInherit, int optimize, JSValue module, int featureVersion)
{
    if (givenFlags & ~(PyCF_MASK | CO_NESTED | PyCF_COMPILE_MASK))
        return valueError("compile(): unrecognised flags");
    if (optimize < -1 || optimize > 2)
        return valueError("compile(): invalid optimize value");
    if ((module = unlessNone(module)) && !isStr(module))
        return typeError("compile() argument 'module' must be str or None, not %T", module);
    int flags = givenFlags | PyCF_SOURCE_IS_UTF8 | (dontInherit ? 0 : inheritedCompilerFlags()) | (isRunningModule() || view(asStr(filename)).endsWith(".py"_s)) * PyCF_ALLOW_TOP_LEVEL_AWAIT;
    int modeNumber = mode == "exec" ? 0 : mode == "eval" ? 1 : mode == "single" ? 2 : mode == "func_type" ? 3 : -1;
    if (modeNumber == 3 && !(flags & PyCF_ONLY_AST))
        return valueError("compile() mode 'func_type' requires flag PyCF_ONLY_AST");
    if (modeNumber < 0)
        return valueError(flags & PyCF_ONLY_AST ? "compile() mode must be 'exec', 'eval', 'single' or 'func_type'" : "compile() mode must be 'exec', 'eval' or 'single'");
    if (isStr(source) || isBytes(source) || !TRY(AST::isNode(source))) {
        PyBytes* text = TRY(sourceAsBytes(source, "compile", "string, bytes or AST", flags));
        return compileSource(textOf(text->span()), filename, mode.data()[1], flags, optimize, module, flags & PyCF_ONLY_AST ? featureVersion : -1);
    }
    AST::Arena arena;
    AST::Root* root = TRY(AST::fromObject(source, arena, mode.data()[1]));
    TRY(AST::validate(root));
    return finishCompiling(root, arena, filename, flags, optimize, module);
}
DEF(builtins, delattr)(JSValue object, JSValue name) { return noneIf(delAttr(object, name)); }
DEF(builtins, dir, "($module, object=<unrepresentable>, /)")(JSValue object) { return dir(object); }
DEF(builtins, divmod)(JSValue a, JSValue b) { return divmod(a, b); }
DEF(builtins, eval)(JSValue source, JSValue globals, JSValue locals)
{
    if (!isNone(locals) && !isMapping(locals))
        return typeError("locals must be a mapping");
    if (!isNone(globals) && !isAnyDict(globals))
        return typeError(isMapping(globals) ? "globals must be a real dict or a frozendict; try eval(expr, {}, mapping)" : "globals must be a dict or a frozendict");
    TRY_KEEPING(findNamespaces(globals, locals));
    TRY(isNone(globals) ? typeError("eval must be given globals and locals when called without a frame") : ensureBuiltins(asDict(globals)));
    if (!isCode(source))
        return runSource(source, "eval", asDict(globals), locals);
    TRY(AUDIT("exec", source));
    return as<PyCode>(source)->freeCount ? typeError("code object passed to eval() may not contain free variables") : evalCode(as<PyCode>(source), asDict(globals), locals);
}
DEF(builtins, exec)(JSValue source, JSValue globals, JSValue locals, JSValue closure)
{
    TRY_KEEPING(findNamespaces(globals, locals));
    if (!isAnyDict(globals))
        return isNone(globals) ? systemError("globals and locals cannot be NULL") : typeError("exec() globals must be a dict or a frozendict, not %T", globals);
    if (!isMapping(locals))
        return typeError("locals must be a mapping or None, not %.100s", locals);
    TRY(ensureBuiltins(asDict(globals)));
    if (SetForScope depth(rt().depthOfImporter, -1); !isCode(source))
        return isNone(closure) ? noneIf(!!runSource(source, "exec", asDict(globals), locals)) : typeError("closure can only be used when source is a code object");
    int freeCount = as<PyCode>(source)->freeCount;
    if (!freeCount && !isNone(closure))
        return typeError("cannot use a closure with this code object");
    if (freeCount && (!isExactTuple(closure) || asTuple(closure)->size() != freeCount || !std::ranges::all_of(*asTuple(closure), [](JSValue cell) { return isExactly(cell, ty().cell); })))
        return typeError("code object requires a closure of exactly length %d", freeCount);
    TRY(AUDIT("exec", source));
    return noneIf(runModuleBody(asDict(globals), as<PyCode>(source), (as<PyCode>(source)->flags & (CO_COROUTINE | CO_OPTIMIZED)) == CO_COROUTINE, [&] { return evalCode(as<PyCode>(source), asDict(globals), locals, asOrNull<PyTuple>(closure)); }));
}
DEF(builtins, format)(JSValue value, StrObject spec = { }) { return formatObject(value, spec); }
DEF(builtins, getattr, "($module, object, name, default=<unrepresentable>, /)")(JSValue object, JSValue name, JSValue defaultValue) { return defaultValue ? TRY(getOptionalAttr(object, name)) ?: defaultValue : getAttr(object, name); }
DEF(builtins, globals)() { return shownGlobals() ?: runningMainGlobals(); }
DEF(builtins, hasattr)(JSValue object, JSValue name) { return pyBool(hasAttr(object, name)); }
DEF(builtins, hash)(JSValue value) { return pyInt(hash(value)); }
DEF(builtins, id)(JSValue value) { return AUDIT("builtins.id", idOf(value)) ? idOf(value) : JSValue(); }
DEF(builtins, input)(JSValue prompt = { })
{
    JSValue input = TRY(standardStream(ID(stdin)));
    JSValue output = TRY(standardStream(ID(stdout)));
    JSValue errors = TRY(standardStream(ID(stderr)));
    TRY(AUDIT("builtins.input", orNone(prompt)));
    flushIgnoringErrors(errors);
    if (JSValue line = TRY(isTerminal(input, 0)) && TRY(isTerminal(output, 1)) ? TRY(inputFromTerminal(input, output, prompt)) : JSValue())
        return line;
    TRY(!prompt || writeObject(output, prompt));
    flushIgnoringErrors(output);
    JSValue line = TRY(callMethod(input, ID(readline)));
    if (!isStr(line) && !isBytes(line))
        return typeError("%T.readline() must return a str, not %T", input, line);
    ssize size = isStr(line) ? Str(line).size() : asBytesObject(line)->size();
    if (!size)
        return raise(ty().EOFError, "EOF when reading a line");
    if (isStr(line))
        return Str(line)[size - 1] == '\n' ? Str(line).substring(0, size - 1) : line;
    return newBytes(asBytesObject(line)->span().first(size - (asBytesObject(line)->span().back() == '\n')));
}
DEF(builtins, isinstance)(JSValue object, JSValue classInfo) { return pyBool(isInstance(object, classInfo)); }
DEF(builtins, issubclass)(JSValue type, JSValue classInfo) { return pyBool(isSubclass(type, classInfo)); }
DEF(builtins, iter, "($module, object, sentinel=<unrepresentable>, /)")(JSValue object, JSValue sentinel) { return !sentinel ? iter(object) : isCallable(object) ? newCallIterator(object, sentinel) : typeError("iter(v, w): v must be callable"); }
DEF(builtins, aiter)(JSValue object) { return aiter(object); }
DEF(builtins, len)(JSValue object) { return pyInt(length(object)); }
DEF(builtins, locals)() { return shownGlobals() ? currentLocals() : runningMainGlobals(); }
DEF(builtins, max)(const Args& args) { return extreme("max", GT, args); }
DEF(builtins, min)(const Args& args) { return extreme("min", LT, args); }
DEF(builtins, next, "($module, iterator, default=<unrepresentable>, /)")(JSValue iterator, JSValue defaultValue)
{
    if (!isIterator(iterator))
        return typeError("'%.200s' object is not an iterator", iterator);
    if (defaultValue)
        return TRY(next(iterator)) ?: defaultValue;
    JSValue item = rawNext(iterator);
    return item || hasError() ? item : raiseStopIteration(None);
}
DEF(builtins, anext)(JSValue iterator, JSValue defaultValue)
{
    JSValue awaitable = TRY(typeOf(iterator)->am_anext ? typeOf(iterator)->am_anext(iterator) : typeError("'%.200s' object is not an async iterator", iterator));
    return defaultValue ? newAnextAwaitable(awaitable, defaultValue) : awaitable;
}
DEF(builtins, ord)(JSValue value)
{
    if (!isStr(value) && !isBytes(value) && !isByteArray(value))
        return typeError("ord() expected string of length 1, but %.200s found", value);
    Str text = isStr(value) ? asStr(value) : decodeLatin1(isBytes(value) ? asBytesObject(value)->span() : as<PyByteArray>(value)->span());
    return text.size() == 1 ? jsNumber(static_cast<int>(text[0])) : typeError("ord() expected a character, but string of length %zd found", text.size());
}
DEF(builtins, pow)(JSValue base, JSValue exponent, JSValue modulus) { return power(base, exponent, modulus); }
DEF(builtins, print)(Values objects, JSValue separator, JSValue end, JSValue file, bool flush)
{
    if (isNone(file) && isNone(file = TRY(sysAttr(ID(stdout)))))
        return None;
    if (!isStr(separator = unlessNone(separator) ?: STR(" ")))
        return typeError("sep must be None or a string, not %.200s", separator);
    if (!isStr(end = unlessNone(end) ?: STR("\n")))
        return typeError("end must be None or a string, not %.200s", end);
    for (size_t i = 0; i < objects.size(); ++i)
        TRY((!i || writeObject(file, separator)) && writeObject(file, objects[i]));
    return noneIf(writeObject(file, end) && (!flush || callMethod(file, ID(flush))));
}
DEF(builtins, repr)(JSValue value) { return reprObject(value); }
DEF(builtins, round)(JSValue number, JSValue digits) { return TRY(applySpecial(number, ID(__round__), { &digits, !isNone(digits), nullptr })) ?: typeError("type %.100s doesn't define __round__ method", number); }
DEF(builtins, setattr)(JSValue object, JSValue name, JSValue value) { return noneIf(setAttr(object, name, value)); }
DEF(builtins, sorted)(const Args& args)
{
    TRY(checkPositional("sorted", args.size(), 1, 1));
    PyList* list = TRY(toList(args[0]));
    TRY(!!applyMethod(list, ID(sort), args.dropFirst()));
    return list;
}
DEF(builtins, sum)(JSValue iterable, JSValue total)
{
    Iteration items = TRY(Iteration::of(iterable));
    if (isStr(total) || isBytes(total) || isByteArray(total))
        return typeError("sum() can't sum %s [use %s''.join(seq) instead]", isStr(total) ? "strings" : isBytes(total) ? "bytes" : "bytearray", isStr(total) ? "" : "b");
    JSValue item;
    if (auto sum = isExactInt(total) ? int64IfFits(total) : std::nullopt) {
        while ((item = TRY(items.next())))
            sum = TRY_OR(break, sumAsInt(*sum, item));
        total = TRY(add(pyInt(*sum), TRY_OR(return pyInt(*sum), item)));
    }
    if (isExactFloat(total)) {
        CompensatedSum sum { floatValue(total) };
        while ((item = TRY(items.next())) && (isExactFloat(item) || isInt(item)))
            sum.add(isInt(item) ? TRY(intToDouble(item)) : floatValue(item));
        total = TRY(add(pyFloat(sum.value()), TRY_OR(return pyFloat(sum.value()), item)));
    }
    return addTheRest(items, total);
}
DEF(builtins, vars, "($module, object=<unrepresentable>, /)")(JSValue object) { return object ? TRY(getOptionalAttr(object, ID(__dict__))) ?: typeError("vars() argument must have __dict__ attribute") : localsToList(); }

#include "PyBuiltins.inc"

} // namespace JSC::Py
