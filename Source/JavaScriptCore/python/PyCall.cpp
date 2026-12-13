#include "config.h"
#include "PyStaticCode.h"

#include "FunctionCodeBlock.h"
#include "LLIntThunks.h"
#include "ProtoCallFrameInlines.h"
#include "VMEntryScopeInlines.h"
#include "VMTrapsInlines.h"

namespace JSC::Py {

JSValue Args::keyword(JSString* name) const
{
    for (ssize i = 0; i < keywordCount(); ++i) {
        if (equalStrings(keywordName(i), name))
            return keywordValue(i);
    }
    return { };
}

PyDict* Args::keywordsAsDict() const
{
    if (auto* call = rt().life.callWithOddKeywords; call && keywords && call->args.keywords == keywords)
        return call->keywords->copy();
    PyDict* dict = newDict();
    for (ssize i = 0; i < keywordCount(); ++i)
        TRY(dict->set(keywords->at(i), keywordValue(i)));
    return dict;
}

bool ArgsBuffer::initialize(Values positional, PyDict* keywordsOrNull)
{
    args = positional, keywords = keywordsOrNull && keywordsOrNull->mayRunCode() ? TRY(keywordsOrNull->copy()) : keywordsOrNull;
    if (!keywords || !keywords->size())
        return !keywords || (hasOddKeywords.emplace(rt().life.callWithOddKeywords, this), true);
    PyTuple* names = TRY(newTuple(keywords->size()));
    for (JSValue value : positional)
        values.appendWithCrashOnOverflow(value);
    for (ssize i = 0; auto [name, value] : keywords->borrowed()) {
        if (!isStr(name) && !hasOddKeywords)
            rt().keywordsMayBeAnything = true, hasOddKeywords.emplace(rt().life.callWithOddKeywords, this);
        names->set(i++, name);
        values.appendWithCrashOnOverflow(noted(value));
    }
    args = { spanOf(values).data(), static_cast<ssize>(positional.size()), names };
    return true;
}

PyTuple* argumentsAsTuple(JSValue value) { return typeOf(value)->tp_iter || isSequence(value) ? toTuple(value) : typeError("Value after * must be an iterable, not %.200s", value); }

// Suggestions

size_t editDistance(std::string_view a, std::string_view b, size_t maxCost)
{
    constexpr size_t moveCost = 2;
    constexpr size_t maxSize = 40;
    for (; a.size() && b.size() && a[0] == b[0]; b.remove_prefix(1))
        a.remove_prefix(1);
    for (; a.size() && b.size() && a.back() == b.back(); b.remove_suffix(1))
        a.remove_suffix(1);
    if (a.empty() || b.empty())
        return (a.size() + b.size()) * moveCost;
    if (b.size() < a.size())
        std::swap(a, b);
    if (b.size() > maxSize || (b.size() - a.size()) * moveCost > maxCost)
        return maxCost + 1;
    size_t row[maxSize];
    for (size_t i = 0; i < a.size(); ++i)
        row[i] = (i + 1) * moveCost;
    size_t result = 0;
    for (size_t j = 0; j < b.size(); ++j) {
        size_t distance = result = j * moveCost;
        for (size_t i = 0; i < a.size(); ++i) {
            size_t substitute = distance + (a[i] == b[j] ? 0 : toASCIILower(a[i]) == toASCIILower(b[j]) ? 1 : moveCost);
            distance = row[i];
            row[i] = result = std::min(std::min(result, distance) + moveCost, substitute);
        }
        if (*std::min_element(row, row + a.size()) > maxCost)
            return maxCost + 1;
    }
    return result;
}

JSValue calculateSuggestion(Values candidates, JSValue name)
{
    if (candidates.size() >= 750)
        return { };
    CString nameText = TRY(utf8(name));
    JSValue suggestion;
    ssize best = ssizeMax;
    for (JSValue candidate : candidates) {
        CString text = TRY(utf8(candidate));
        if (text == nameText)
            continue;
        ssize maxDistance = std::min<ssize>((nameText.length() + text.length() + 3) * 2 / 6, best - 1);
        if (ssize distance = editDistance(nameText.view(), text.view(), maxDistance); distance <= maxDistance) {
            suggestion = candidate;
            best = distance;
        }
    }
    return suggestion;
}

static Failure unexpectedKeyword(JSValue function, Values candidates, JSValue keyword)
{
    JSValue suggestion = calculateSuggestion(candidates, keyword);
    return typeError(suggestion ? "%U got an unexpected keyword argument '%S'. Did you mean '%S'?" : "%U got an unexpected keyword argument '%S'", function ? format("%U()", function) : STR("this function"), keyword, suggestion);
}

// The arguments of native functions

static const char* plural(ssize count) { return count == 1 ? "" : "s"; }

bool noKeywords(const char* name, const Args& args) { return !args.keywords || typeError("%.200s() takes no keyword arguments", name); }
bool noPositional(const char* name, const Args& args) { return !args.size() || typeError("%.200s() takes no positional arguments", name); }

bool checkPositional(const char* name, ssize count, ssize min, ssize max)
{
    if (count >= min && count <= max)
        return true;
    ssize limit = count < min ? min : max;
    const char* qualifier = min == max ? "" : count < min ? "at least " : "at most ";
    if (!name)
        return typeError("unpacked tuple should have %s%zd element%s, but has %zd", qualifier, limit, plural(limit), count);
    return typeError("%.200s expected %s%zd argument%s, got %zd", name, qualifier, limit, plural(limit), count);
}

bool checkParseTuple(const char* name, const Args& args, ssize min, ssize max)
{
    TRY(noKeywords(name ? name : "function", args));
    ssize count = args.size();
    if (count >= min && count <= max)
        return true;
    ssize limit = count < min ? min : max;
    return typeError("%.150s%s takes %s %d argument%s (%zd given)", name ? name : "function", name ? "()" : "", min == max ? "exactly" : count < min ? "at least" : "at most", limit, plural(limit), count);
}

const JSValue* Signature::bindSlow(const Args& args, JSValue* buffer) const
{
    ssize given = args.size();
    ssize keywordsLeft = args.keywordCount();
    auto shown = [&] { return name ? name + std::string("()") : "function"; };
    auto postponed = [&](Failure) { return style == MethodDef::ParseKeywords ? buffer[count] = takeError(), buffer : nullptr; };
    if (style == MethodDef::ParseTuple)
        TRY(varargs || checkParseTuple(name, args.positional(), minPositional, count));
    else if (positionalOnly == count && (style == MethodDef::Usual || style == MethodDef::UnpackTuple || varkeywords)) {
        TRY((count || varargs || noPositional(name, args)) && (varkeywords || noKeywords(name, args)) && checkPositional(name, given, minPositional, varargs ? ssizeMax : count));
    } else {
        int minPositionalOnly = std::min(positionalOnly, minPositional);
        bool parsesKeywordsApart = varargs && style == MethodDef::ParseKeywords;
        if (given *= !parsesKeywordsApart; (!varargs || parsesKeywordsApart) && !varkeywords && given + keywordsLeft > count)
            return typeError("%s takes at most %d %sargument%s (%zd given)", shown(), count, given ? "" : "keyword ", plural(count), given + keywordsLeft);
        if (!varargs && given > maxPositional) {
            bool isRange = minPositional < maxPositional || (style == MethodDef::ParseKeywords && !requiredKeywords);
            return typeError(maxPositional ? "%s takes %s %d positional argument%s (%zd given)" : "%s takes no positional arguments", shown(), isRange ? "at most" : "exactly", maxPositional, plural(maxPositional), given);
        }
        if (given < minPositionalOnly)
            return typeError("%s takes %s %d positional argument%s (%zd given)", shown(), varargs || minPositionalOnly < maxPositional ? "at least" : "exactly", minPositionalOnly, plural(minPositionalOnly), given);
    }
    given = std::min<ssize>(given, maxPositional);
    std::copy_n(args.values, given, buffer);
    auto find = [&](int i) {
        for (ssize k = 0; k < args.keywordCount(); ++k) {
            if (equalStrings(args.keywordName(k), names[i]))
                return args.keywordValue(k);
        }
        return JSValue();
    };
    for (int i = std::max<int>(given, positionalOnly); i < count; ++i) {
        if (keywordsLeft && (buffer[i] = find(i)))
            --keywordsLeft;
        else if (i < minPositional || (i >= maxPositional && i < maxPositional + requiredKeywords))
            return postponed(typeError("%s missing required argument '%s' (pos %d)", shown(), names[i], i + 1));
    }
    if (!keywordsLeft || varkeywords || style == MethodDef::ParseTuple)
        return buffer;
    PyTuple* candidates = newTuple(count - positionalOnly);
    for (int i = positionalOnly; i < count; ++i) {
        if (i < given && find(i))
            return postponed(typeError("argument for %s given by name ('%s') and position (%d)", shown(), names[i], i + 1));
        candidates->set(i - positionalOnly, intern(names[i]));
    }
    for (JSValue keyword : *args.keywords) {
        if (!isStr(keyword) || !TRY(contains(candidates, keyword)))
            return postponed(!isStr(keyword) ? typeError("keywords must be strings") : unexpectedKeyword(name ? newStr(name) : nullptr, candidates->span(), keyword));
    }
    return typeError("invalid keyword argument for %.200s()", name);
}

static std::string displayName(const Parameter& parameter)
{
    if (parameter.index >= parameter.signature.positionalOnly && parameter.signature.style != MethodDef::ParseKeywords)
        return std::string("argument '") + parameter.signature.names[parameter.index] + "'";
    return parameter.signature.style == MethodDef::Usual && parameter.signature.count == 1 && parameter.signature.minPositional == 1 && !parameter.signature.varargs ? "argument" : "argument " + std::to_string(parameter.index + 1);
}

Failure Parameter::wrongType(const char* expected, JSValue value) const
{
    return typeError("%.200s%s%.200s must be %.50s, not %.50s", signature.name, signature.name ? "() " : "", displayName(*this), expected, nameOfTypeOrNone(value));
}

bool checkParameterType(JSValue& value, PyType* type, Parameter parameter) { return isInstanceOf(value, type) || (type == ty().list && givesList(value)) || (hasJSType(value, ProxyObjectType) && isInstanceOf(value = selfForNativeCode(value), type)) || parameter.wrongType(type->name(), value); }

template<typename T> static bool store(T& result, const auto& value)
{
    result = TRY(value);
    return true;
}

template<typename T> static bool convertInRange(JSValue value, T& result, const char* name)
{
    int64_t number = TRY(toInt64(value));
    if (!std::in_range<T>(number))
        return overflowError("%s integer is %s", name, number < 0 ? "less than minimum" : "greater than maximum");
    result = number;
    return true;
}

template<typename T> static bool convertUnsigned(JSValue value, T& result, const char* name)
{
    uint64_t number = TRY(toUnsignedArgument(value, name));
    if (!std::in_range<T>(number))
        return overflowError("Python int too large for C %s", name);
    result = number;
    return true;
}

bool convert(JSValue value, bool& result, Parameter) { return store(result, isTrue(value)); }
bool convert(JSValue value, int& result, Parameter parameter) { return parameter.signature.names && parameter.signature.style < MethodDef::ParseTuple ? store(result, toCInt(value)) : convertInRange(value, result, "signed"); }
bool convert(JSValue value, unsigned& result, Parameter) { return convertUnsigned(value, result, "unsigned int"); }
bool convert(JSValue value, short& result, Parameter) { return convertInRange(value, result, "signed short"); }
bool convert(JSValue value, unsigned short& result, Parameter) { return convertUnsigned(value, result, "unsigned short"); }
bool convert(JSValue value, uint8_t& result, Parameter) { return convertInRange(value, result, "unsigned byte"); }
bool convert(JSValue value, double& result, Parameter) { return store(result, toDouble(value)); }
bool convert(JSValue value, float& result, Parameter) { return store(result, toDouble(value)); }
bool convert(JSValue value, Complex& result, Parameter) { return store(result, toComplex(value)); }
bool convert(JSValue value, JSString*& result, Parameter parameter) { return isStr(value) ? store(result, asStr(value)) : parameter.wrongType("str", value); }
bool convert(JSValue value, JSString*& result, Parameter parameter, AcceptNoneTag) { return isNone(value) || (isStr(value) ? store(result, asStr(value)) : parameter.wrongType("str or None", value)); }
bool convert(JSValue value, Str& result, Parameter parameter) { return isStr(value) ? store(result, asStr(value)) : parameter.wrongType("str", value); }
bool convert(JSValue value, StrObject& result, Parameter parameter) { return isStr(value) ? store(result.value, value) : parameter.wrongType("str", value); }
bool convert(JSValue value, CString& result, Parameter parameter) { return isStr(value) ? store(result, utf8WithoutNulls(value)) : parameter.wrongType("str", value); }
bool convert(JSValue value, CString& result, Parameter parameter, AcceptNoneTag) { return isNone(value) || (isStr(value) ? convert(value, result, parameter) : parameter.wrongType("str or None", value)); }
bool convert(JSValue value, SliceIndex& result, Parameter) { return toSliceIndex(value, result.value); }
bool convert(JSValue value, SliceIndexNotNone& result, Parameter) { return hasIndex(value) ? toSliceIndex(value, result.value) : typeError("slice indices must be integers or have an __index__ method"); }
bool convert(JSValue value, Buffer& result, Parameter) { return result.acquire(value); }
bool convert(JSValue value, WritableBuffer& result, Parameter parameter) { return result.acquire(value, PyBUF_WRITABLE) || parameter.wrongType("read-write bytes-like object", value); }
bool convert(JSValue value, TextOrBuffer& result, Parameter) { return result.acquire(isStr(value) ? TRY(encodeUTF8(value)) : value); }
bool convert(JSValue value, ReadOnlyText& result, Parameter parameter) { return typeOf(value)->bf_releasebuffer ? parameter.wrongType("read-only bytes-like object", value) : convert(value, static_cast<TextOrBuffer&>(result), parameter); }
bool convert(JSValue value, FileDescriptor& result, Parameter) { return store(result.value, toFileDescriptor(value)); }

bool convert(JSValue value, SizeOrNone& result, Parameter)
{
    if (isNone(value))
        return true;
    return hasIndex(value) ? store(result.value, toSize(value, ty().OverflowError)) : typeError("argument should be integer or None, not '%.200s'", value);
}

bool convert(JSValue value, char& result, Parameter parameter)
{
    if (!isBytes(value) && !isByteArray(value))
        return parameter.wrongType("a byte string of length 1", value);
    Bytes bytes = isBytes(value) ? asBytesObject(value)->span() : as<PyByteArray>(value)->span();
    if (bytes.size() != 1)
        return typeError("%s(): %s must be a byte string of length 1, not a %s object of length %zd", parameter.signature.name, displayName(parameter), isBytes(value) ? "bytes" : "bytearray", bytes.size());
    result = bytes[0];
    return true;
}

bool convert(JSValue value, char32_t& result, Parameter parameter)
{
    if (!isStr(value))
        return parameter.wrongType("a unicode character", value);
    Str text(value);
    if (text.size() != 1)
        return typeError("%s(): %s must be a unicode character, not a string of length %zd", parameter.signature.name, displayName(parameter), text.size());
    result = text[0];
    return true;
}

std::optional<int> toFileDescriptor(JSValue object)
{
    JSValue number = object;
    if (object.isBoolean())
        TRY(warn(ty().RuntimeWarning, STR("bool is used as a file descriptor")));
    if (!isInt(object)) {
        JSValue method = TRY(getOptionalAttr(object, ID(fileno)));
        if (!method)
            return typeError("argument must be an int, or have a fileno() method.");
        number = TRY(callOnce(method));
        if (!isInt(number))
            return typeError("%T.fileno() must return an int, not %T", object, number);
    }
    int fd = TRY(toCInt(number));
    if (fd < 0)
        return valueError("file descriptor cannot be a negative integer (%i)", fd);
    return fd;
}

// The arguments of Python functions

static Failure missingArguments(PyFunction* function, const JSValue* bound, ssize start, ssize end, const char* kind)
{
    ssize count = std::count(bound + start, bound + end, JSValue());
    StrBuilder names;
    for (ssize i = start, seen = 0; i < end; ++i) {
        if (bound[i])
            continue;
        if (seen++)
            names.append(count == 2 ? " and " : seen == count ? ", and " : ", ");
        TRY(names.appendRepr(function->code()->localNames->at(i)));
    }
    return typeError("%U() missing %zd required %s argument%s: %U", function->qualname, count, kind, plural(count), names.finish());
}

static Failure tooManyPositional(PyFunction* function, const JSValue* bound, ssize given)
{
    PyCode* code = function->code();
    ssize keywordOnly = code->keywordOnlyCount - std::count(bound + code->argCount, bound + code->argCount + code->keywordOnlyCount, JSValue());
    ssize defaults = function->defaults ? function->defaults->size() : 0;
    return typeError("%U() takes %U positional argument%s but %zd%U %s given", function->qualname,
        defaults ? format("from %zd to %zd", code->argCount - defaults, code->argCount) : format("%zd", code->argCount), defaults ? "s" : plural(code->argCount), given,
        keywordOnly ? format(" positional argument%s (and %zd keyword-only argument%s)", plural(given), keywordOnly, plural(keywordOnly)) : emptyStr(), given == 1 && !keywordOnly ? "was" : "were");
}

static Failure unknownKeyword(PyFunction* function, const Args& args, JSValue keyword)
{
    PyCode* code = function->code();
    PyList* conflicts = newList();
    for (JSValue name : code->localNames->span().first(code->positionalOnlyCount)) {
        for (JSValue other : *args.keywords) {
            if (TRY(equals(name, other)))
                TRY(conflicts->append(other));
        }
    }
    if (conflicts->size())
        return typeError("%U() got some positional-only arguments passed as keyword arguments: '%U'", function->qualname, TRY(join(STR(", "), conflicts)));
    return unexpectedKeyword(function->qualname, code->localNames->span().first(code->argCount + code->keywordOnlyCount).subspan(code->positionalOnlyCount), keyword);
}

// By what has taken all that JavaScript gave, and does not care for the error.
static NEVER_INLINE bool isCalledForJS(PyFunction* function, JSValue first)
{
    JSValue wanted = TRY(behindWrappers());
    JSString* name = asStr(function->code()->name);
    TRY(wanted == function || (isType(wanted) && first && (equalStrings(name, "__init__") ? asType(wanted)->lookup(ID(__init__)) == function || isInstanceOf(first, asType(wanted)) : equalStrings(name, "__new__") && isType(first) && asType(first)->isSubtypeOf(asType(wanted)))));
    auto caller = frameInfoAt();
    return !caller || !std::ranges::contains(*caller->code->names, ID(TypeError));
}

// `bound` has an empty value for each parameter.
static bool bind(PyFunction* function, PyCode* code, JSValue self, const Args& args, JSValue* bound)
{
    TRY(args.checkKeywords());
    ssize total = code->argCount + code->keywordOnlyCount;
    ssize shift = !!self;
    ssize given = args.size() + shift;
    ssize direct = std::min<ssize>(given, code->argCount);
    auto argument = [&](ssize i) { return i < shift ? self : args.values[i - shift]; };
    for (ssize i = 0; i < direct; ++i)
        bound[i] = argument(i);
    PyDict* extraKeywords = code->flags & CO_VARKEYWORDS ? newDict() : nullptr;
    if (extraKeywords)
        bound[code->parameterCount() - 1] = extraKeywords;
    if (code->flags & CO_VARARGS) {
        PyTuple* rest = TRY(newTuple(given - direct));
        for (ssize i = direct; i < given; ++i)
            rest->data()[i - direct] = retained(argument(i));
        bound[total] = rest;
    }
    const JSValue* names = code->localNames->data();
    for (ssize i = 0; i < args.keywordCount(); ++i) {
        JSValue keyword = args.keywords->at(i);
        ssize j = std::find(names + code->positionalOnlyCount, names + total, keyword) - names;
        if (j == total) {
            for (j = code->positionalOnlyCount; j < total && !TRY(equals(keyword, names[j]));)
                ++j;
        }
        if (j == total) {
            if (!extraKeywords)
                return unknownKeyword(function, args, keyword);
            TRY(extraKeywords->set(keyword, args.keywordValue(i)));
        } else if (bound[j])
            return typeError("%U() got multiple values for argument '%S'", function->qualname, keyword);
        else
            bound[j] = args.keywordValue(i);
    }
    if (given > code->argCount && !(code->flags & CO_VARARGS) && !isCalledForJS(function, bound[0]))
        return tooManyPositional(function, bound, given);
    ssize required = code->argCount - (function->defaults ? function->defaults->size() : 0);
    for (ssize i = given; i < code->argCount; ++i) {
        if (bound[i])
            continue;
        if (i < required && (args.keywords || !isCalledForJS(function, bound[0])))
            return missingArguments(function, bound, 0, required, "positional");
        bound[i] = i < required ? None : function->defaults->at(i - required);
    }
    bool isMissing = false;
    for (ssize i = code->argCount; i < total; ++i) {
        if (!bound[i] && function->keywordDefaults)
            bound[i] = TRY(function->keywordDefaults->find(names[i]));
        isMissing |= !bound[i];
    }
    return !isMissing || missingArguments(function, bound, code->argCount, total, "keyword-only");
}

// Room for the parameters and the two empty values that say they are bound.
struct BoundArguments {
    BoundArguments(PyCode* code)
    {
        if (ssize size = code->parameterCount() + 2; PyTuple* room = size > std::ssize(inlineValues) ? neverCount(newTuple(size)) : nullptr)
            lifeOf(room) = Life::dead, values = room->data();
        else
            std::fill_n(values, size, JSValue());
    }
    // The tuple may have grown old, and bind() uses no barriers.
    std::optional<DeferGC> deferGCIfLarge() { return values == reinterpret_cast<JSValue*>(inlineValues) ? std::nullopt : std::optional<DeferGC>(std::in_place, vm()); }
    EncodedJSValue inlineValues[24];
    JSValue* values { reinterpret_cast<JSValue*>(inlineValues) };
};

// The arguments that have found no parameter die first, in their order.
static bool didNotBind(CallFrame* callFrame, PyCode* code, const BoundArguments& bound)
{
    TRY(rt().attempt == Runtime::Attempt::None);
    Values parameters(bound.values, code->parameterCount());
    Ownership owned = ownershipOf(callFrame);
    retainAll(parameters), drainPool();
    for (ssize i = 0; JSValue value : argsOf(callFrame).all())
        owned.hasArgument(i++) ? releaseInOrder(value) : void();
    std::ranges::for_each(parameters | std::views::reverse, releaseInOrder);
    callFrame->setArgument(0, jsNumber(owned.bits & Ownership::upToArgument(0)));
    return { };
}
bool bindArguments(CallFrame* callFrame)
{
    JSValue* slots = callFrame->addressOfArgumentsStart() + 1;
    if (ssize count = callFrame->argumentCount() - 1; count >= 2 && !slots[count - 1] && !slots[count - 2])
        return true;
    auto* callee = static_cast<PyCallee*>(callFrame->jsCallee());
    LinkedCode* linked = LinkedCode::of(callFrame->codeBlock());
    Form form = linked->formOf(callFrame->codeBlock()->ownerExecutable());
    if (form == Form::Resume)
        return true;
    PyFunction* function = callee->function;
    PyCode* code = linked->code;
    JSValue self = form == Form::Method || form == Form::Construct ? callFrame->thisValue() : JSValue();
    Args args = argsOf(callFrame);
    Ownership owned = ownershipOf(callFrame);
    if (ssize missing = code->argCount - !!self - args.count; !args.keywords && missing >= 0 && code->hasSimpleParameters() && (!missing || (function->defaults && missing <= function->defaults->size() && args.count <= Ownership::numberOfArgumentBits))) {
        TRY_OR(return true, missing);
        std::transform(function->defaults->end() - missing, function->defaults->end(), slots + args.count, retained<JSValue>);
        return callFrame->setArgument(0, jsNumber(owned.bits | (Ownership::upToArgument(args.count + missing) ^ Ownership::upToArgument(args.count)))), true;
    }

    BoundArguments bound(code);
    auto deferGC = bound.deferGCIfLarge();
    TRY_KEEPING(bind(function, code, self, args, bound.values) || (form != Form::Construct && didNotBind(callFrame, code, bound)));
    Values parameters(bound.values + (self && code->argCount), bound.values + code->parameterCount());
    ssize unmoved = std::min<ssize>({ args.count, code->argCount - (self && code->argCount), Ownership::numberOfArgumentBits });
    int32_t result = owned.bits & Ownership::upToArgument(unmoved);
    for (ssize i = unmoved; i < std::ssize(parameters); ++i) {
        ssize source = std::find(args.values + args.count, args.values + args.all().size(), parameters[i]) - args.values;
        if (i >= Ownership::numberOfArgumentBits || source == std::ssize(args.all()) || owned.hasArgument(source))
            retain(parameters[i]), result |= Ownership::bitOfArgument(i);
    }
    for (ssize i = unmoved; i < std::ssize(args.all()); ++i)
        owned.hasArgument(i) ? release(args.values[i]) : void();
    if (self && !code->argCount && (result & Ownership::This))
        release(self), result ^= Ownership::This;
    std::ranges::copy(parameters, slots);
    return callFrame->setArgument(0, jsNumber(result)), true;
}

static ALWAYS_INLINE JSValue run(JSFunction* callee, FunctionExecutable* executable, JSValue thisValue, JSValue first, Values args)
{
    VM& vm = Py::vm();
    CodeBlock* codeBlock = executable->codeBlockForCall();
    if (void* entry = executable->generatedJITCodeWithArityCheckForCall().taggedPtr(); entry && vm.entryScope && args.size() <= 2) [[likely]] {
        JSValue result = JSValue::decode(args.size() == 1 ? vmEntryToJavaScriptWith2Arguments(entry, &vm, codeBlock, callee, thisValue, callee, first, args[0])
            : args.empty() ? vmEntryToJavaScriptWith1Arguments(entry, &vm, codeBlock, callee, thisValue, callee, first) : vmEntryToJavaScriptWith3Arguments(entry, &vm, codeBlock, callee, thisValue, callee, first, args[0], args[1]));
        vm.didEnterVM = true;
        return hasError() ? JSValue() : result;
    }
    VMEntryScope entryScope(vm, global());
    if (!executable->hasJITCodeForCall()) [[unlikely]] {
        DeferTraps deferTraps(vm);
        executable->prepareForExecution<FunctionExecutable>(vm, callee, global(), CodeSpecializationKind::CodeForCall, codeBlock);
        TRY(!hasError());
    }
    executable->entrypointFor(CodeSpecializationKind::CodeForCall, ArityCheckMode::MustCheckArity); // For py_method_call_trampoline.
    Vector<JSValue, 16> all { first };
    all.append(args);
    ProtoCallFrame protoCallFrame;
    protoCallFrame.init(codeBlock, global(), callee, thisValue, callee, all.size() + 1, reinterpret_cast<EncodedJSValue*>(all.begin()));
    JSValue result = JSValue::decode(vmEntryToJavaScript(codeBlock->jitCode()->addressForCall(), &vm, &protoCallFrame));
    vm.didEnterVM = true;
    return hasError() ? JSValue() : result;
}

static CallFrame* nativeFrame() { return !vm().topJSCallFrame() || vm().topCallFrame->codeBlock() ? nullptr : vm().topCallFrame; }
static NEVER_INLINE JSValue settleAndRun(JSFunction* callee, JSValue thisValue, Values args)
{
    MarkedArgumentBuffer copy;
    for (JSValue value : args)
        copy.appendWithCrashOnOverflow(value);
    FunctionExecutable* executable = callee->jsExecutable();
    noted(static_cast<PyCallee*>(callee)->linked->code), noted(static_cast<PyCallee*>(callee)->function);
    return Reentry(), run(callee, executable, thisValue, jsNumber(Ownership::upToArgument(args.size())), spanOf(copy));
}
static ALWAYS_INLINE bool hasRoomFor(size_t count) { return isSpared() && (static_cast<JSValue*>(currentStackPointer()) - count - 256 > vm().softStackLimit() || stackOverflow("")); }
JSValue enter(JSFunction* callee, JSValue thisValue, Values args, bool steals, unsigned poolSizeBeforeBinding)
{
    TRY(willHaveEffects() && hasRoomFor(args.size()));
    ASSERT(!Departure::current() && !rt().isFindingType);
    UNLESS_FAILED(enter(callee, thisValue, args, false));
    if (ASSERT_ENABLED && Options::stressPythonLoans())
        stressLoans(thisValue, args);
    if (ASSERT_ENABLED && Options::verifyPythonLifetimes() && !(++rt().entryCount % Options::verifyPythonLifetimes()))
        verifyLifetimes();
    retain(callee), retain(thisValue), retainAll(args), drainPool(poolSizeBeforeBinding);
    if (steals)
        drainPool(), nativeFrame() ? releaseArguments(nativeFrame()) : void();
    JSValue result = hasWork() ? settleAndRun(callee, thisValue, args) : (Reentry(), run(callee, callee->jsExecutable(), thisValue, jsNumber(Ownership::upToArgument(args.size())), args));
    if (steals && !result)
        rt().comesFromCallee = rt().comesFromRunningCode;
    return noteOwned(result);
}
Owned enterWithLoans(JSFunction* callee, JSValue thisValue, Values args) { return { hasRoomFor(args.size()) ? run(as<JSFunction>(retained(callee)), callee->jsExecutable(), thisValue, jsNumber(Ownership::Callee), args) : JSValue() }; }
JSValue resume(PyGenerator* generator, JSValue sent)
{
    TRY(willHaveEffects() && hasRoomFor(1));
    UNLESS_FAILED(resume(generator, sent));
    retain(generator), retain(sent);
    JSValue result = (Reentry(), run(generator->resumeFunction, generator->resumeFunction->jsExecutable(), generator, sent, { }));
    return release(generator), noteOwned(result);
}
Owned enterInPlaceOf(CallFrame* callFrame, JSFunction* callee)
{
    TRY_OR(return (releaseArguments(callFrame), Owned { }), hasRoomFor(callFrame->argumentCount()));
    JSValue first = callFrame->uncheckedArgument(0);
    callFrame->setArgument(0, jsNumber(0));
    return { (Reentry(), run(callee, callee->jsExecutable(), callFrame->thisValue(), first, { callFrame->addressOfArgumentsStart() + 1, callFrame->argumentCount() - 1 })) };
}

static NEVER_INLINE JSValue settleAndCall(PyFunction* function, JSValue self, const Args& args, PyCallee* callee)
{
    TRY(willHaveEffects());
    PoolMark mark;
    MarkedArgumentBuffer copy;
    for (JSValue value : args.all())
        copy.appendWithCrashOnOverflow(noted(value));
    noted(function), noted(self), noted(callee), noted(args.keywords), settle();
    Args same { spanOf(copy).data(), args.size(), args.keywords };
    return mark.returning(callee ? apply(callee, same) : callFunction(function, self, same));
}
JSValue callFunction(PyFunction* function, JSValue self, const Args& args, PyCallee* callee, bool steals)
{
    if (hasWork() && !steals && !rt().isOnlyLooking) [[unlikely]]
        return settleAndCall(function, self, args, callee);
    if (!self && args.size() && function->methodFormIfMade)
        return callFunction(function, args[0], args.dropFirst(), nullptr, steals);
    PyCode* code = function->code();
    callee = callee ?: self ? function->methodForm() : static_cast<PyCallee*>(function);
    ExecutableBase* executable = callee->executable();
    if (!args.keywords && args.size() + !!self == code->argCount && code->hasSimpleParameters())
        return enter(callee, orNone(self), args.positional(), steals);
    BoundArguments bound(code);
    unsigned mark = pool.size;
    {
        auto deferGC = bound.deferGCIfLarge();
        TRY_KEEPING(bind(function, code, self, args, bound.values) || (isTypeCell(callee) ? asType(callee)->tp_finalize && (ErrorSaver(), !asType(callee)->allocate()) : steals && nativeFrame() && didNotBind(nativeFrame(), code, bound)));
    }
    if (executable != callee->executable()) [[unlikely]]
        return isTypeCell(callee) ? apply(callee, args) : callFunction(function, self, args);
    return enter(callee, orNone(self), Values(bound.values + (self && code->argCount), bound.values + code->parameterCount() + (code->hasSimpleParameters() && code->argCount ? 0 : 2)), steals, mark);
}

// Calling anything

static bool checkKeywords(const MethodDef& def, JSValue callable, const Args& args) { return (def.style >= MethodDef::UnpackTuple && isBuiltin(callable)) || args.checkKeywords(); }
static NEVER_INLINE Failure wrongArguments(const MethodDef& def, JSValue callable, const Args& args)
{
    if (CallFrame* frame = nativeFrame(); frame && methodOfForm(frame->jsCallee()) == callable && bindsMethod(openerOfCall(frameInfoAt()->code, frameInfoAt()->lasti / 2), frame->thisValue()))
        callable = newBuiltin(def, frame->thisValue());
    TRY(checkKeywords(def, callable, args));
    if (JSValue buffer[2]; def.style == MethodDef::DefiningClass && def.convention >= MethodDef::NoArguments)
        return def.convention == MethodDef::NoArguments ? typeError("%s() takes no arguments", def.name) : (Signature { def.name, nullptr, 1, 1, 1, 1, 0, false, false, def.style }.bindSlow(args, buffer), Failure());
    JSString* name = def.style >= MethodDef::UnpackTuple && isBuiltin(callable) ? format("%s()", def.name) : TRY(functionStr(callable));
    if (args.keywords)
        return typeError("%U takes no keyword arguments", name);
    return typeError(def.convention == MethodDef::NoArguments ? "%U takes no arguments (%zd given)" : "%U takes exactly one argument (%zd given)", name, args.size());
}

JSValue callNative(const MethodDef& def, JSValue callable, JSValue self, const Args& args)
{
    if (def.convention != MethodDef::Generic && (args.keywords || (def.convention != MethodDef::Positional && args.size() != def.convention - MethodDef::NoArguments))) [[unlikely]]
        return def.convention == MethodDef::Extension ? callExtensionMethod(def, callable, self, args) : wrongArguments(def, callable, args);
    TRY((!def.writes || mayHaveEffects()) && (!args.keywords || checkKeywords(def, callable, args)));
    JSValue result = unlessDeferred(def.function(self, args));
    ASSERT(!result == hasError() || hasStickyError() || rt().wasCalledWithError);
    return result;
}

Failure notCallable(JSValue object)
{
    if (isExactly(object, ty().module)) {
        JSValue name = as<PyModule>(object)->dict->get(ID(__name__));
        if (name && isStr(name) && checkStack("") && isCallable(getOptionalAttr(object, name).value_or(JSValue())))
            return typeError("'%.200s' object is not callable. Did you mean: '%U.%U(...)'?", object, name, name);
    }
    return typeError("'%.200s' object is not callable", object);
}

JSValue apply(JSValue callable, const Args& args)
{
    PyType* type = typeOf(TRY(callable));
    UNLESS_FAILED(apply(callable, args));
    showWhatCWrote();
    TRY(type == ty().builtin_function_or_method || mayHaveEffects());
    if (type == ty().function)
        return callFunction(as<PyFunction>(callable), { }, args);
    if (!type->tp_call)
        return notCallable(callable);
    if (mayBeForeignClass(callable) || (hasJSType(callable, ProxyObjectType) && callable.isCallable())) [[unlikely]]
        return callForeign(callable, None, args);
    TRY(checkStack(" while calling a Python object") && (!args.keywords || !type->has(HaveVectorcall) || type->native || isTypeCell(callable) || isBuiltin(callable) || args.checkKeywords()));
    JSValue result = unlessDeferred(type->tp_call(callable, args));
    return settle(), result;
}

JSValue apply(JSValue callable, Values positional, PyDict* keywords)
{
    ArgsBuffer buffer;
    return TRY(buffer.initialize(positional, keywords) ? apply(callable, buffer.args) : JSValue());
}

JSValue applyWithSelf(JSValue callable, JSValue self, const Args& args)
{
    PyType* type = typeOf(callable);
    if (showWhatCWrote(); type == ty().function)
        return callFunction(as<PyFunction>(callable), self, args);
    if (type == ty().method_descriptor && isInstanceOf(self, as<PyDescriptor>(callable)->owner)) {
        TRY(checkStack(" while calling a Python object"));
        return TIDY(callNative(*as<PyMethodDescriptor>(callable)->def, callable, self, args));
    }
    MarkedArgumentBuffer values;
    values.append(self);
    for (JSValue value : args.all())
        values.appendWithCrashOnOverflow(value);
    Args all { spanOf(values).data(), args.size() + 1, args.keywords };
    return type->involvesJS && isForeign(callable) && callable.isCallable() ? callForeign(callable, self, all) : apply(callable, all);
}

static bool checkAttribute(JSValue value) { return isCallable(value) || typeError("attribute of type '%.200s' is not callable", value); }
JSValue callableAttr(JSValue object, JSValue name)
{
    JSValue result = TRY(getAttr(object, name));
    return checkAttribute(result) ? result : JSValue();
}

JSValue applyMethod(JSValue object, JSValue name, const Args& args, bool blamesAttribute)
{
    bool isUnbound;
    PoolMark mark;
    noted(object);
    JSValue method = TRY(getMethod(TRY(object), name, isUnbound));
    return mark.returning(isUnbound ? applyWithSelf(method, object, args) : !blamesAttribute || checkAttribute(method) ? apply(method, args) : JSValue());
}

JSC_DEFINE_HOST_FUNCTION(callThroughSlot, (JSGlobalObject*, CallFrame* callFrame))
{
    auto* callee = static_cast<PyMethod*>(callFrame->jsCallee());
    return returnFromNative(callFrame, isMethod(callee) && isFunction(callee->function) ? callFunction(as<PyFunction>(callee->function), callee->self, argsOf(callFrame), nullptr, true) : apply(callee, argsOf(callFrame)));
}

JSC_DEFINE_HOST_FUNCTION(callBuiltin, (JSGlobalObject*, CallFrame* callFrame))
{
    auto* callee = static_cast<PyBuiltin*>(callFrame->jsCallee());
    return returnFromNative(callFrame, callNative(*callee->def, callee, callee->self, argsOf(callFrame)));
}

// The method form of a descriptor is a PyBuiltin whose `self` is the descriptor.
static JSC_DECLARE_HOST_FUNCTION(callNativeMethodForm);
static JSC_DECLARE_HOST_FUNCTION(callWrapperMethodForm);

JSC_DEFINE_HOST_FUNCTION(callNativeMethodForm, (JSGlobalObject*, CallFrame* callFrame))
{
    auto* callee = static_cast<PyBuiltin*>(callFrame->jsCallee());
    return returnFromNative(callFrame, callNative(*callee->def, callee->self, callFrame->thisValue(), argsOf(callFrame)));
}

JSC_DEFINE_HOST_FUNCTION(callWrapperMethodForm, (JSGlobalObject*, CallFrame* callFrame))
{
    auto* descriptor = as<PyWrapperDescriptor>(static_cast<PyBuiltin*>(callFrame->jsCallee())->self);
    return returnFromNative(callFrame, descriptor->def->call(descriptor->wrapped, callFrame->thisValue(), argsOf(callFrame)));
}

static JSC_DECLARE_HOST_FUNCTION(callWithThis);
JSC_DEFINE_HOST_FUNCTION(callWithThis, (JSGlobalObject*, CallFrame* callFrame))
{
    return returnFromNative(callFrame, applyWithSelf(static_cast<PyBuiltin*>(callFrame->jsCallee())->self, callFrame->thisValue(), argsOf(callFrame)));
}

static PyBuiltin* newNativeForm(NativeFunction function, JSValue method)
{
    PyType* type = ty().builtin_function_or_method;
    auto* structure = as<Structure>(LAZY(type->newStructure(type->instanceStructure()->typeInfo(), PyBuiltin::info())));
    vm().pythonFormStructures[1] = structure->id();
    auto* form = makeWith<PyBuiltin>(type, structure, vm().getHostFunction(function, ImplementationVisibility::Public, callHostFunctionAsConstructor, 0, String()));
    return form->self = method, form;
}

JSObject* methodFormOf(JSValue method, PyType* typeOfSelf)
{
    PyType* type = typeOf(method);
    if (type->native && type->has(MethodDescriptor))
        return newNativeForm(callWithThis, method);
    if (type == ty().function)
        return as<PyFunction>(method)->methodForm();
    bool isWrapper = type == ty().wrapper_descriptor;
    if (!isWrapper && type != ty().method_descriptor)
        return functionOfForeignMethod(method);
    if (!typeOfSelf->isSubtypeOf(as<PyDescriptor>(method)->owner))
        return nullptr;
    auto* descriptor = as<PyDescriptor>(method);
    if (!descriptor->methodForm) {
        auto* form = uncounted(newNativeForm(isWrapper ? callWrapperMethodForm : callNativeMethodForm, method));
        form->def = isWrapper ? nullptr : as<PyMethodDescriptor>(method)->def;
        descriptor->methodForm = form;
        if (form->def)
            noteIfKnown(form);
    }
    return descriptor->methodForm;
}

bool takesThis(JSValue callee) { return callee.isCell() && (std::ranges::contains(callee.asCell()->vm().pythonFormStructures, callee.asCell()->structureID()) || isForeign(callee)); }

JSValue methodOfForm(JSValue form)
{
    if (isBuiltin(form))
        return takesThis(form) ? as<PyBuiltin>(form)->self : JSValue();
    return form.isCell() && form.asCell()->classInfo() == PyForm::info() ? as<PyCallee>(form)->function : JSValue();
}

} // namespace JSC::Py
