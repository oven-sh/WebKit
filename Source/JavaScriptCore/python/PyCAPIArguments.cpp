#include "config.h"
#include "PyCAPI.h"

namespace JSC::Py {

// Parsing

class ArgumentParser {
public:
    ArgumentParser(const char* format, va_list arguments)
        : m_format(format)
    {
        va_copy(m_arguments, arguments);
        if (const char* end = format + strcspn(format, ":;"); *end)
            (*end == ':' ? m_name : m_message) = end + 1;
    }
    ~ArgumentParser() { va_end(m_arguments); }
    int finish(bool success)
    {
        for (auto [address, cleanUp] : success ? decltype(m_cleanups)() : m_cleanups)
            cleanUp(0, address);
        return success;
    }

    bool parse(JSValue args, bool isSingle)
    {
        if (!isSingle && !isTuple(args))
            return systemError("new style getargs format but argument is not a tuple");
        int min = -1, max = 0, level = 0;
        for (const char* p = m_format; !isEnd(*p); ++p) {
            max += !level && (*p == '(' || (isASCIIAlpha(*p) && *p != 'e'));
            if ((level += (*p == '(') - (*p == ')')) < 0)
                fatalError("excess ')' in getargs format");
            if (*p == '|' && !level)
                min = max;
        }
        if (level)
            fatalError("missing ')' in getargs format");
        min = min < 0 ? max : min;
        if (isSingle && !max)
            return !args || typeError("%.200s takes no arguments", name());
        if (isSingle && (min != 1 || max != 1))
            return systemError("old style getargs format uses new features");
        if (isSingle)
            return !args ? typeError("%.200s takes at least one argument", name()) : convert(args) || report(m_levels.isEmpty() ? 0 : m_levels.takeLast() + 1);
        ssize count = asTuple(args)->size();
        if (int limit = count < min ? min : max; count < min || count > max)
            return m_message ? typeError("%s", m_message) : typeError("%.150s takes %s %d argument%s (%zd given)", name(), min == max ? "exactly" : count < min ? "at least" : "at most", limit, limit == 1 ? "" : "s", count);
        const char* start = m_format;
        for (ssize i = 0; i < count; ++i) {
            m_format += *m_format == '|';
            TRY(convert(asTuple(args)->at(i)) || report(i + 1));
        }
        return isASCIIAlpha(*m_format) || strchr("(|:;", *m_format) || systemError("bad format string: %.200s", start);
    }

    bool parse(JSValue argsObject, JSValue keywordsObject, const char* const* names)
    {
        if (!argsObject || !isTuple(argsObject) || (keywordsObject && !isDict(keywordsObject)) || !names)
            return badInternalCall();
        if (const char* colon = strchr(m_format, ':'))
            m_name = colon + 1, m_message = nullptr;
        PyDict* keywords = asOrNull<PyDict>(keywordsObject);
        int min = INT_MAX, max = INT_MAX, unnamed = 0, total, i;
        while (names[unnamed] && !*names[unnamed])
            ++unnamed;
        for (total = unnamed; names[total]; ++total)
            TRY(*names[total] || systemError("Empty keyword parameter name"));
        ssize count = asTuple(argsObject)->size(), keywordCount = keywords ? keywords->size() : 0;
        if (count + keywordCount > total)
            return typeError("%.200s takes at most %d %sargument%s (%zd given)", name(), total, count ? "" : "keyword ", total == 1 ? "" : "s", count + keywordCount);
        constexpr const char* wrongCount = "%.200s takes %s %d positional argument%s (%zd given)";
        bool isMissing = false;
        for (i = 0; i < total; ++i) {
            if (take('|') && (std::exchange(min, i) != INT_MAX || max != INT_MAX))
                return systemError(max == INT_MAX ? "Invalid format string (| specified twice)" : "Invalid format string ($ before |)");
            if (take('$')) {
                if (bool isRepeated = std::exchange(max, i) != INT_MAX; isRepeated || max < unnamed)
                    return systemError(isRepeated ? "Invalid format string ($ specified twice)" : "Empty parameter name after $");
                if (isMissing)
                    break;
                if (max < count)
                    return max ? typeError(wrongCount, name(), min != INT_MAX ? "at most" : "exactly", max, max == 1 ? "" : "s", count) : typeError("%.200s takes no positional arguments", name());
            }
            if (isEnd(*m_format))
                return systemError("More keyword list entries (%d) than format specifiers (%d)", total, i);
            if (!isMissing) {
                if (JSValue value = i < count ? asTuple(argsObject)->at(i) : keywordCount && i >= unnamed ? TRY(keywords->find(TRY(strFromC(names[i])))) : JSValue()) {
                    keywordCount -= i >= count;
                    TRY(convert(value) || report(i + 1));
                    continue;
                }
                if (i < min && !(isMissing = i < unnamed))
                    return typeError("%.200s missing required argument '%s' (pos %d)", name(), names[i], i + 1);
                if (!keywordCount && !isMissing)
                    return true;
            }
            if (const char* start = m_format, * message = skip(); message)
                return systemError("%s: '%s'", message, start);
        }
        if (int limit = std::min(unnamed, min); isMissing)
            return typeError(wrongCount, name(), limit < i ? "at least" : "exactly", limit, limit == 1 ? "" : "s", count);
        if (!strchr(":;|$", *m_format))
            return systemError("more argument specifiers than keyword list entries (remaining format:'%s')", m_format);
        if (keywordCount <= 0)
            return true;
        PyList* known = newList();
        for (i = unnamed; i < total; ++i) {
            if (i < count && TRY(keywords->find(TRY(strFromC(names[i])))))
                return typeError("argument for %.200s given by name ('%s') and position (%d)", name(), names[i], i + 1);
            known->append(TRY(strFromC(names[i])));
        }
        for (auto [key, value] : *keywords) {
            if (!isStr(key))
                return typeError("keywords must be strings");
            if (std::ranges::none_of(known->span(), [&](JSValue name) { return equalStrings(asStr(name), asStr(key)); })) {
                JSValue suggestion = calculateSuggestion(known->span(), key);
                return typeError(suggestion ? "%.200s got an unexpected keyword argument '%S'. Did you mean '%S'?" : "%.200s got an unexpected keyword argument '%S'", name("this function"), key, suggestion);
            }
        }
        return typeError("invalid keyword argument for %.200s", name("this function"));
    }

private:
    using CleanUp = int (*)(uintptr_t, void*);
    static bool isEnd(char c) { return !c || c == ':' || c == ';'; }
    static const char* nameOf(JSValue value) { return nameOfTypeOrNone(value); }
    std::string name(const char* otherwise = "function") { return m_name ? std::string(m_name) + "()" : otherwise; }
    bool take(char c) { return *m_format == c && ++m_format; }
    template<typename T> T* next() { return va_arg(m_arguments, T*); }
    bool complain(const char* text, const auto&... arguments) { return m_complaint = format(text, arguments...), false; }
    bool expected(const char* what, JSValue value) { return complain("must be %.50s, not %.50s", what, nameOf(value)); }
    bool report(ssize position)
    {
        TRY(!hasError());
        StrBuilder builder;
        builder.appendFormat(position ? "%.200s%sargument %zd" : "%.200s%sargument", name(""), m_name ? " " : "", position);
        for (int level : m_levels | std::views::reverse)
            builder.appendFormat(", item %d", level);
        builder.appendFormat(" %.256U", m_complaint);
        return raiseObject(view(m_complaint)[0] == '(' ? ty().SystemError : ty().TypeError, m_message ? newStr(m_message) : builder.finish());
    }

    bool convertTuple(JSValue value)
    {
        int count = 0, level = 0;
        bool borrows = false;
        for (const char* p = m_format; !isEnd(*p) && (*p != ')' || level); ++p) {
            count += !level && (*p == '(' || isASCIIAlpha(*p));
            level += (*p == '(') - (*p == ')');
            borrows |= strchr("SYU", *p) || (strchr("ysz", *p) && p[1] != '*') || (*p == 'O' && p[1] != '&');
            p += *p == 'e' && (p[1] == 's' || p[1] == 't');
        }
        if (!isTuple(value)) {
            if (!isSequence(value) || isStr(value) || isBytes(value) || isByteArray(value))
                return complain("must be %d-item tuple, not %.50s", count, nameOf(value));
            TRY(!borrows || deprecationWarning("argument must be %d-item tuple, not %T", count, value));
            if (ssize size = TRY(sequenceLength(value)); size != count)
                return complain("must be %s of length %d, not %zd", borrows ? "tuple" : "sequence", count, size);
            value = TRY(toTuple(value));
        }
        if (asTuple(value)->size() != count)
            return complain("must be tuple of length %d, not %zd", count, asTuple(value)->size());
        for (int i = 0; i < count; ++i)
            TRY_OR(return (m_levels.append(i), false), convert(asTuple(value)->at(i)));
        return ++m_format;
    }
    template<typename T> bool convertInRange(JSValue value, const char* what)
    {
        int64_t number = TRY(toInt64(value));
        return std::in_range<T>(number) ? *next<T>() = number, true : overflowError("%s is %s", what, number < 0 ? "less than minimum" : "greater than maximum");
    }
    bool convertBits(JSValue value, ssize size) { return TRY(toNativeBytes(value, next<uint8_t>(), size, 3 | 4 | 16)) <= size || deprecationWarning("integer value out of range"); }
    bool keep(CBuffer* view) { return m_cleanups.append({ view, [](uintptr_t, void* view) { return releaseBuffer(static_cast<CBuffer*>(view)), 0; } }), true; }
    bool convertBuffer(JSValue value, CBuffer* view) { return getBuffer(value, view, PyBUF_SIMPLE) && keep(view); }
    Size borrowBytes(JSValue value, const char*& result)
    {
        Buffer buffer;
        TRY(typeOf(value)->bf_releasebuffer ? expected("read-only bytes-like object", value) : buffer.acquire(value));
        result = buffer.chars();
        return buffer.length;
    }
    bool convertText(JSValue value, char code)
    {
        bool isNull = code == 'z' && isNone(value), isText = code != 'y' && isStr(value);
        ssize size = 0;
        const char* text = isText ? TRY(utf8ForC(value, &size)) : nullptr;
        if (take('*')) {
            auto* view = next<CBuffer>();
            return isNull || isText ? fillBuffer(view, { unlessNone(value) }, const_cast<char*>(text), size, true, 0) && keep(view) : convertBuffer(value, view);
        }
        bool hasSize = take('#');
        if (!isNull && !isText)
            size = TRY(hasSize || code == 'y' ? borrowBytes(value, text) : (expected(code == 'z' ? "str or None" : "str", value), Size()));
        if (!hasSize && text && static_cast<ssize>(strlen(text)) != size)
            return valueError(isText ? "embedded null character" : "embedded null byte");
        *next<const char*>() = text;
        return !hasSize || (*next<ssize>() = size, true);
    }
    bool convertEncoded(JSValue original)
    {
        JSValue value = original;
        const char* encoding = next<const char>();
        bool takesBytes = take('t');
        if (!takesBytes && !take('s'))
            return complain("(unknown parser marker combination)");
        char** buffer = TRY_OR(return complain("(buffer is NULL)"), next<char*>());
        if (!takesBytes || !(isBytes(value) || isByteArray(value)))
            value = TRY(isStr(value) ? encode(value, encoding, nullptr) : (expected(takesBytes ? "str, bytes or bytearray" : "str", value), nullptr));
        Bytes bytes = isBytes(value) ? as<PyBytes>(value)->span() : as<PyByteArray>(value)->span();
        ssize* size = take('#') ? TRY_OR(return complain("(buffer_len is NULL)"), next<ssize>()) : nullptr;
        if (!size && std::ranges::count(bytes, 0))
            return expected("encoded string without null bytes", original);
        if (size && *buffer && std::ssize(bytes) >= *size)
            return valueError("encoded string too long (%zd, maximum length %zd)", bytes.size(), *size - 1);
        if (!size || !*buffer) {
            *buffer = static_cast<char*>(TRY(allocateForC(bytes.size() + 1) ?: memoryError()));
            m_cleanups.append({ buffer, [](uintptr_t, void* buffer) { return freeForC(std::exchange(*static_cast<char**>(buffer), nullptr)), 0; } });
        }
        *std::ranges::copy(bytes, *buffer).out = 0;
        return !size || (*size = bytes.size(), true);
    }
    bool convertInstance(JSValue value, PyType* type) { return typeForC(value)->isSubtypeOf(type) || typeForC(value = selfForNativeCode(value))->isSubtypeOf(type) ? *next<Object>() = value, true : expected(type->name(), value); }
    bool convert(JSValue value)
    {
        switch (char code = *m_format++) {
        case '(': return convertTuple(value);
        case 'b': return convertInRange<uint8_t>(value, "unsigned byte integer");
        case 'h': return convertInRange<short>(value, "signed short integer");
        case 'i': return convertInRange<int>(value, "signed integer");
        case 'B': return convertBits(value, 1);
        case 'H': return convertBits(value, 2);
        case 'I': return convertBits(value, 4);
        case 'k': case 'K': return hasIndex(value) ? convertBits(value, 8) : expected("int", value);
        case 'n': return *next<ssize>() = TRY(intToSize(TRY(toIndex(value)))), true;
        case 'l': case 'L': return *next<int64_t>() = TRY(toInt64(value, code == 'l' ? "long" : "long long")), true;
        case 'f': return *next<float>() = TRY(toDouble(value)), true;
        case 'd': return *next<double>() = TRY(toDouble(value)), true;
        case 'D': return *next<Complex>() = TRY(toComplex(value)), true;
        case 'p': return *next<int>() = TRY(isTrue(value)), true;
        case 'c': {
            if (!isBytes(value) && !isByteArray(value))
                return expected("a byte string of length 1", value);
            Bytes bytes = isBytes(value) ? as<PyBytes>(value)->span() : as<PyByteArray>(value)->span();
            return bytes.size() == 1 ? *next<char>() = bytes[0], true : complain("must be a byte string of length 1, not a %s object of length %zd", isBytes(value) ? "bytes" : "bytearray", bytes.size());
        }
        case 'C':
            if (!isStr(value))
                return expected("a unicode character", value);
            return Str(value).size() == 1 ? *next<int>() = Str(value)[0], true : complain("must be a unicode character, not a string of length %zd", Str(value).size());
        case 'y': case 's': case 'z': return convertText(value, code);
        case 'e': return convertEncoded(value);
        case 'S': return convertInstance(value, ty().bytes);
        case 'Y': return convertInstance(value, ty().bytearray);
        case 'U': return convertInstance(value, ty().str);
        case 'O':
            if (take('&')) {
                auto converter = va_arg(m_arguments, CleanUp);
                void* address = next<void>();
                if (TRY_OR(return hasError() ? false : complain("(unspecified)"), converter(toC(value), address)) == 0x20000)
                    m_cleanups.append({ address, converter });
                return true;
            }
            return take('!') ? convertInstance(value, asType(fromC(va_arg(m_arguments, uintptr_t)))) : (*next<Object>() = value, true);
        case 'w': {
            auto* view = next<CBuffer>();
            return !take('*') ? complain("(invalid use of 'w' format character)") : getBuffer(value, view, PyBUF_WRITABLE) ? keep(view) : (clearError(), expected("read-write bytes-like object", value));
        }
        default: return complain("(impossible<bad format char>)");
        }
    }
    const char* skip()
    {
        char code = *m_format++;
        if (code == '(') {
            while (!take(')')) {
                if (const char* message = isEnd(*m_format) ? "Unmatched left paren in format string" : skip())
                    return message;
            }
            return nullptr;
        }
        if (code == ')')
            return "Unmatched right paren in format string";
        if (!strchr("bBhHiIlkLKfdDcCpSYUnesyzwO", code) || (code == 'e' && !take('s') && !take('t')) || (code == 'w' && *m_format != '*'))
            return "impossible<bad format char>";
        for (int count = 1 + (code == 'e') + (code == 'O' ? take('!') || take('&') : strchr("esyzw", code) && (code == 'e' || !take('*')) && take('#')); count--;)
            next<void>();
        return nullptr;
    }

    const char* m_format;
    const char* m_name { nullptr };
    const char* m_message { nullptr };
    JSString* m_complaint { nullptr };
    va_list m_arguments;
    Vector<int, 4> m_levels; // Innermost first.
    Vector<std::pair<void*, CleanUp>, 4> m_cleanups;
};

static int parse(const char* format, va_list arguments, auto... what)
{
    ArgumentParser parser(format, arguments);
    return parser.finish(parser.parse(what...));
}
#define DEFINE(prefix, suffix) \
    PY_EXPORT int prefix##Arg_Parse##suffix(Object args, const char* format, ...) { return CallFromC(), WITH_ARGUMENTS(format, parse(format, arguments, *args, true)); } \
    PY_EXPORT int prefix##Arg_ParseTuple##suffix(Object args, const char* format, ...) { return CallFromC(), WITH_ARGUMENTS(format, parse(format, arguments, *args, false)); } \
    PY_EXPORT int prefix##Arg_VaParse##suffix(Object args, const char* format, va_list arguments) { return CallFromC(), parse(format, arguments, *args, false); } \
    PY_EXPORT int prefix##Arg_ParseTupleAndKeywords##suffix(Object args, Object keywords, const char* format, char** names, ...) { return CallFromC(), WITH_ARGUMENTS(names, parse(format, arguments, *args, *keywords, names)); } \
    PY_EXPORT int prefix##Arg_VaParseTupleAndKeywords##suffix(Object args, Object keywords, const char* format, char** names, va_list arguments) { return CallFromC(), parse(format, arguments, *args, *keywords, names); } \
    PY_EXPORT New prefix##_BuildValue##suffix(const char* format, ...) { return CallFromC(), WITH_ARGUMENTS(format, buildValue(format, arguments)); } \
    PY_EXPORT New prefix##_VaBuildValue##suffix(const char* format, va_list arguments) { return CallFromC(), buildValue(format, arguments); } \
    PY_EXPORT New prefix##Object_CallFunction##suffix(Object callable, const char* format, ...) { return CallFromC(), WITH_ARGUMENTS(format, callWithFormat(*callable, format, arguments)); } \
    PY_EXPORT New prefix##Object_CallMethod##suffix(Object object, const char* name, const char* format, ...) { return CallFromC(), WITH_ARGUMENTS(format, callWithFormat(methodOf(*object, name), format, arguments)); }
static JSValue callWithFormat(JSValue callable, const char* format, va_list arguments) { return callable ? Py::apply(callable, TRY(buildArguments(format, arguments))->span()) : nullArgument(); }
static JSValue methodOf(JSValue object, const char* name) { return object && name ? callableAttr(object, TRY(strFromC(name))) : JSValue(); }
DEFINE(Py, )
DEFINE(_Py, _SizeT)
#undef DEFINE

PY_EXPORT New PyEval_CallFunction(Object callable, const char* format, ...) { return CallFromC(), WITH_ARGUMENTS(format, callWithFormat(*callable, format, arguments)); }
PY_EXPORT New PyEval_CallMethod(Object object, const char* name, const char* format, ...) { return CallFromC(), WITH_ARGUMENTS(format, callWithFormat(methodOf(*object, name), format, arguments)); }
PY_EXPORT New _PyObject_CallMethod(Object object, Object name, const char* format, ...) { return CallFromC(), WITH_ARGUMENTS(format, callWithFormat(callableAttr(*object, *name), format, arguments)); }
#define DEFINE(name) PY_EXPORT int name(Object* args, size_t count, const char* format, ...) { return CallFromC(), WITH_ARGUMENTS(format, parse(format, arguments, JSValue(newTuple({ Translated<JSValue>(std::span(args, count)).items, count })), false)); }
DEFINE(PyArg_ParseArray) DEFINE(_PyArg_ParseStack)
#undef DEFINE
static int parseArray(Object* args, ssize count, Object keywords, const char* format, char** names, va_list arguments)
{
    TRY(((args || !count) && (!*keywords || isTuple(*keywords))) || badInternalCall());
    Translated<JSValue> values(std::span(args, count + (*keywords ? asTuple(*keywords)->size() : 0)));
    Args all { values.items, count, asOrNull<PyTuple>(*keywords) };
    return parse(format, arguments, JSValue(newTuple(all.positional())), JSValue(TRY(all.keywordsAsDict())), names);
}
PY_EXPORT int PyArg_ParseArrayAndKeywords(Object* args, ssize count, Object keywords, const char* format, char** names, ...) { return CallFromC(), WITH_ARGUMENTS(names, parseArray(args, count, keywords, format, names, arguments)); }
PY_EXPORT int _PyArg_ParseStackAndKeywords(Object* args, ssize count, Object keywords, std::pair<const char*, char**>* parser, ...) { return CallFromC(), WITH_ARGUMENTS(parser, parseArray(args, count, keywords, parser->first, parser->second, arguments)); }
PY_EXPORT int _PyArg_ParseTupleAndKeywordsFast(Object args, Object keywords, std::pair<const char*, char**>* parser, ...) { return CallFromC(), WITH_ARGUMENTS(parser, parse(parser->first, arguments, *args, *keywords, parser->second)); }

API(_PyArg_CheckPositional)(const char* name, ssize count, ssize min, ssize max) -> int
{
    ssize limit = count < min ? min : max;
    return name ? checkPositional(name, count, min, max) : count == std::clamp(count, min, max)
        || typeError("unpacked tuple should have %s%zd element%s, but has %zd", min == max ? "" : count < min ? "at least " : "at most ", limit, limit == 1 ? "" : "s", count);
}
PY_EXPORT int PyArg_UnpackTuple(Object args, const char* name, ssize min, ssize max, ...)
{
    TRY(isTuple(*args) ? !!_PyArg_CheckPositional_(name, asTuple(*args)->size(), min, max) : systemError("PyArg_UnpackTuple() argument list is not a tuple"));
    return WITH_ARGUMENTS(max, std::ranges::for_each(*asTuple(*args), [&](JSValue item) { *va_arg(arguments, Object*) = item; })), 1;
}
API(PyArg_ValidateKeywordArguments)(PyDict* keywords) -> int { return std::ranges::all_of(keywords->keys()->span(), isStr) || typeError("keywords must be strings"); }

static PyList* listUntilNull(va_list arguments, ssize count = ssizeMax)
{
    PyList* result = newList();
    for (uintptr_t item; count-- && (item = va_arg(arguments, uintptr_t));)
        result->append(fromC(item));
    return result;
}
PY_EXPORT New PyObject_CallFunctionObjArgs(Object callable, ...) { return CallFromC(), *callable ? Py::apply(*callable, WITH_ARGUMENTS(callable, listUntilNull(arguments))->span()) : nullArgument(); }
PY_EXPORT New PyObject_CallMethodObjArgs(Object object, Object name, ...) { return CallFromC(), *object && *name ? applyMethod(*object, *name, WITH_ARGUMENTS(name, listUntilNull(arguments))->span()) : nullArgument(); }
PY_EXPORT New PyTuple_Pack(ssize count, ...) { return CallFromC(), count < 0 ? badInternalCall() : count > PyTuple::maxSize ? memoryError() : WITH_ARGUMENTS(count, listUntilNull(arguments, count))->toTuple(); }

// Building

class ValueBuilder {
public:
    ValueBuilder(const char* format, va_list arguments) : m_format(format) { va_copy(m_arguments, arguments); }
    ~ValueBuilder() { va_end(m_arguments); }
    // Goes on after an error, for the references that it has to steal.
    PyTuple* items(char end)
    {
        MarkedArgumentBuffer result;
        PyException* error = nullptr;
        while (*(m_format += strspn(m_format, ":, \t")) != end) {
            if (strchr(")]}", *m_format))
                return m_format = "", systemError("unmatched paren in format");
            if (JSValue value = item())
                result.append(value);
            else if (PyException* latest = takeError(); !error)
                error = latest;
            if (error && !*m_format)
                break;
        }
        m_format += !!*m_format;
        return error ? restoreError(error) : newTuple(spanOf(result));
    }

private:
    template<typename T> T next() { return va_arg(m_arguments, T); }
    JSValue item()
    {
        switch (char code = *m_format++) {
        case '(': return items(')');
        case '[': return newList(TRY(items(']'))->span());
        case '{': {
            PyTuple* pairs = TRY(items('}'));
            PyDict* dict = TRY(pairs->size() % 2 ? systemError("Bad dict format") : newDict());
            for (ssize i = 0; i < pairs->size(); i += 2)
                TRY(dict->set(pairs->at(i), pairs->at(i + 1)));
            return dict;
        }
        case 'b': case 'B': case 'h': case 'i': return pyInt(next<int>());
        case 'H': case 'I': return pyInt(next<unsigned>());
        case 'n': case 'l': case 'L': return pyInt(next<int64_t>());
        case 'k': case 'K': return pyInt(next<uint64_t>());
        case 'f': case 'd': return pyFloat(next<double>());
        case 'D': return newComplex(*next<Complex*>());
        case 'c': return newBytes(std::array<uint8_t, 1> { static_cast<uint8_t>(next<int>()) });
        case 'C': return call(rt().initialBuiltins->get(ID(chr)), pyInt(next<int>()));
        case 'p': return pyBool(next<int>());
        case 'u': case 's': case 'z': case 'U': case 'y': {
            auto* text = next<const char*>();
            ssize size = *m_format == '#' ? ++m_format, next<ssize>() : -1;
            if (!text || code == 'u')
                return text ? JSValue(strFromWide(reinterpret_cast<const wchar_t*>(text), std::max<ssize>(size, -1))) : None;
            Bytes bytes = bytesOf({ text, size < 0 ? strlen(text) : size });
            return code == 'y' ? JSValue(newBytes(bytes)) : decodeUTF8(bytes);
        }
        case 'N': case 'S': case 'O': {
            auto object = next<uintptr_t>();
            if (*m_format == '&')
                return ++m_format, decRef(callC(std::bit_cast<void*>(object), next<void*>()));
            return object ? code == 'N' ? decRef(object, Surrender::Stolen) : fromC(object) : m_pendingError ? restoreError(m_pendingError) : systemError("NULL object passed to Py_BuildValue");
        }
        default: return m_format = "", systemError("bad format char passed to Py_BuildValue");
        }
    }
    const char* m_format;
    va_list m_arguments;
    PyException* m_pendingError { currentError() };
};

JSValue buildValue(const char* format, va_list arguments)
{
    PyTuple* items = TRY(ValueBuilder(format, arguments).items(0));
    return items->size() > 1 ? items : items->size() ? items->at(0) : None;
}
PyTuple* buildArguments(const char* format, va_list arguments)
{
    PyTuple* items = TRY(ValueBuilder(format ?: "", arguments).items(0));
    return items->size() == 1 && isTuple(items->at(0)) ? asTuple(items->at(0)) : items;
}

// Formatting

JSString* formatFromC(const char* text, va_list arguments)
{
    StrBuilder builder;
    while (*text) {
        const char* start = text;
        if (size_t length = strcspn(text, "%")) {
            if (const char* other = std::find_if(start, text += length, [](char c) { return c & 0x80; }); other != text)
                return valueError("PyUnicode_FromFormatV() expects an ASCII-encoded format string, got a non-ASCII byte: 0x%02x", static_cast<uint8_t>(*other));
            builder.append(std::string_view(start, length));
            continue;
        }
        if (*++text == '%') {
            builder.append(*text++);
            continue;
        }
        std::string_view flags(text, strspn(text, "-0#"));
        text += flags.size();
        auto number = [&](const char* what) -> Size {
            if (*text == '*')
                return ++text, va_arg(arguments, int);
            ssize result = strtoll(text, const_cast<char**>(&text), 10);
            return result == ssizeMax ? valueError("%s too big", what) : Size(result);
        };
        bool hasWidth = *text == '*' || isASCIIDigit(*text);
        ssize width = hasWidth ? TRY(number("width")) : 0;
        bool padsRight = flags.contains('-') || width < 0, hasPrecision = *text == '.' && (*++text == '*' || isASCIIDigit(*text));
        ssize precision = hasPrecision ? TRY(number("precision")) : -1;
        char size = text[0] == 'l' && text[1] == 'l' ? text += 2, 'q' : *text && strchr("lztj", *text) ? *text++ : 0;
        char code = *text++;
        bool isInteger = code && strchr("diouxX", code);
        if (!code || (!isInteger && (!strchr("cpsVUSRATN", code) || (size && (size != 'l' || !strchr("sV", code))) || ((hasWidth || precision >= 0) && strchr("cp", code)))))
            return systemError("invalid format string: %s", start);
        JSString* piece = nullptr;
        if (isInteger || code == 'p') {
            bool isSigned = code == 'd' || code == 'i';
            long long value = size || code == 'p' ? va_arg(arguments, int64_t) : isSigned ? static_cast<int64_t>(va_arg(arguments, int)) : va_arg(arguments, unsigned);
            char digits[32];
            ssize length = snprintf(digits, sizeof(digits), code == 'p' ? "0x%llx" : std::string("%ll").append(1, code).c_str(), value), isNegative = *digits == '-';
            ssize zeros = std::max<ssize>((flags.contains('0') && !padsRight ? std::max(width - isNegative, precision) : precision) - (length - isNegative), 0);
            piece = newStr(std::string(digits).insert(isNegative, zeros, '0'));
            precision = -1;
        } else if (code == 'c') {
            unsigned character = va_arg(arguments, int);
            piece = TRY(character > maxCodePoint ? overflowError("character argument not in range(0x110000)") : characterStr(character));
        } else {
            JSValue object = code == 's' ? JSValue() : fromC(va_arg(arguments, uintptr_t));
            auto* characters = code == 's' || code == 'V' ? va_arg(arguments, const char*) : nullptr;
            if (code == 'N' && !isType(object))
                return typeError("%%N argument must be a type");
            if (ssize consumed; !object && characters) {
                auto* wide = reinterpret_cast<const wchar_t*>(characters);
                piece = TRY(size ? strFromWide(wide, wcsnlen(wide, precision)) : decodeUTF8(bytesOf({ characters, strnlen(characters, precision) }), "replace", precision >= 0 && !memchr(characters, 0, precision) ? &consumed : nullptr));
            } else
                piece = TRY(format(std::string(flags.contains('#') ? "%#" : "%").append(1, code == 'V' ? 'U' : code).c_str(), object));
        }
        ssize length = std::min<size_t>(strLength(piece), precision);
        builder.appendRepeated(' ', padsRight ? 0 : width - length);
        builder.append(Str(piece), 0, length);
        builder.appendRepeated(' ', padsRight ? std::abs(width) - length : 0);
    }
    return builder.finish();
}
PY_EXPORT New PyUnicode_FromFormatV(const char* format, va_list arguments) { return CallFromC(), formatFromC(format, arguments); }
PY_EXPORT New PyUnicode_FromFormat(const char* format, ...) { return CallFromC(), WITH_ARGUMENTS(format, formatFromC(format, arguments)); }

PY_EXPORT New PyBytes_FromFormatV(const char* text, va_list arguments)
{
    CallFromC scope;
    BytesBuilder builder;
    while (const char* start = strchr(text, '%')) {
        builder.append(std::string_view(text, start));
        text = start + 1 + strspn(start + 1, "0123456789");
        size_t precision = *text == '.' ? strtoul(text + 1, const_cast<char**>(&text), 10) : 0;
        while (*text && *text != '%' && !isASCIIAlpha(*text))
            ++text;
        bool isWide = (*text == 'l' || *text == 'z') && (text[1] == 'd' || text[1] == 'u');
        char digits[32];
        switch (char code = (text += isWide + 1)[-1]) {
        case 'c': {
            unsigned byte = va_arg(arguments, int);
            TRY(byte < 256 || overflowError("PyBytes_FromFormatV(): %%c format expects an integer in range [0; 255]"));
            builder.append(byte);
            break;
        }
        case 'd': case 'i': case 'u': case 'x': case 'p': {
            long long value = isWide || code == 'p' ? va_arg(arguments, int64_t) : code == 'd' || code == 'i' ? static_cast<int64_t>(va_arg(arguments, int)) : va_arg(arguments, unsigned);
            builder.append(std::string_view(digits, snprintf(digits, sizeof(digits), code == 'p' ? "0x%llx" : std::string("%ll").append(1, code).c_str(), value)));
            break;
        }
        case 's': {
            auto* characters = va_arg(arguments, const char*);
            builder.append(std::string_view(characters, strnlen(characters, precision ?: SIZE_MAX)));
            break;
        }
        case '%':
            builder.append('%');
            break;
        default:
            builder.append(std::string_view(start));
            text = "";
        }
    }
    builder.append(std::string_view(text));
    return builder.finish();
}
PY_EXPORT New PyBytes_FromFormat(const char* format, ...) { return CallFromC(), WITH_ARGUMENTS(format, PyBytes_FromFormatV(format, arguments)); }

#include "PyCAPIArguments.inc"

} // namespace JSC::Py
