#include "config.h"
#include "Py.h"

namespace JSC::Py {

// _csv

enum Quoting { QUOTE_MINIMAL, QUOTE_ALL, QUOTE_NONNUMERIC, QUOTE_NONE, QUOTE_STRINGS, QUOTE_NOTNULL };
constexpr char32_t notSet = -1, endOfLine = -2;
PY_TYPE(csvError, "_csv.Error", PyException, Exception)
template<typename... Arguments> static Failure csvError(const char* text, const Arguments&... arguments) { return raise(TYPE(csvError), text, arguments...); }
static PyDict* dialects() { return asDict(STATE(newDict())); }
PY_STATIC(fieldLimit)

struct PyDialect : PyObject {
    PY_CELL(PyDialect, PyObject)
    PY_FIELDS(JSValue, lineTerminator)
    bool tellsNoneFromEmpty() { return quoting == QUOTE_STRINGS || quoting == QUOTE_NOTNULL; }
    char32_t delimiter { ',' };
    char32_t escape { notSet };
    char32_t quote { '"' };
    int quoting { QUOTE_MINIMAL };
    bool doublesQuotes { true };
    bool skipsInitialSpace { false };
    bool isStrict { false };
};
PY_TYPE(Dialect, "_csv.Dialect", PyDialect, object)
DEF(csv, get_dialect)(JSValue name) { return TRY(dialects()->find(name)) ?: csvError("unknown dialect"); }
NEW(Dialect)(PyType* type, const Args& args)
{
    BIND_ARGUMENTS(given, args, nullptr, 0, "dialect", "delimiter", "doublequote", "escapechar", "lineterminator", "quotechar", "quoting", "skipinitialspace", "strict");
    JSValue dialect = given[0] && isStr(given[0]) ? TRY(csv_get_dialect(given[0])) : given[0];
    if (dialect && isInstanceOf(dialect, TYPE(Dialect)) && args.all().size() == 1)
        return dialect;
    JSValue values[9];
    auto letGo = makeScopeExit([&] { letGoInOrder(values); });
    for (int i = 1; i < 9; ++i)
        values[i] = given[i] || !dialect ? given[i] : TRY(getOptionalAttr(dialect, intern(givenNames[i])));
    auto* self = make<PyDialect>(type);
    auto setCharacter = [&](int i, char32_t& target, const char* orNone) -> bool {
        if (!values[i] || (*orNone && isNone(values[i])))
            return target = values[i] ? notSet : target;
        TRY(!isStr(values[i]) ? typeError("\"%s\" must be a unicode character%s, not %T", givenNames[i], orNone, values[i])
            : Str(values[i]).size() == 1 || typeError("\"%s\" must be a unicode character%s, not a string of length %zd", givenNames[i], orNone, Str(values[i]).size()));
        return target = Str(values[i])[0], true;
    };
    auto setBool = [&](int i, bool& target) -> bool { return !values[i] || (target = TRY(isTrue(values[i])), true); };
    TRY(setCharacter(1, self->delimiter, "") && setBool(2, self->doublesQuotes) && setCharacter(3, self->escape, " or None"));
    self->lineTerminator = TRY(!values[4] ? STR("\r\n") : isStr(values[4]) ? values[4] : typeError("\"lineterminator\" must be a string, not %T", values[4]));
    TRY(setCharacter(5, self->quote, " or None"));
    self->quoting = TRY(!values[6] ? (self->quote == notSet) * QUOTE_NONE : isExactInt(values[6]) ? toCInt(values[6]) : typeError("\"quoting\" must be an integer, not %T", values[6]));
    TRY(setBool(7, self->skipsInitialSpace) && setBool(8, self->isStrict) && (isValidIndex(self->quoting, QUOTE_NOTNULL + 1) || typeError("bad \"quoting\" value")));
    TRY(self->quoting == QUOTE_NONE || self->quote != notSet || typeError("quotechar must be set if quoting enabled"));
    char32_t* special = &self->delimiter;
    for (int i : { 0, 1, 2 }) {
        TRY(special[i] == '\r' || special[i] == '\n' || (special[i] == ' ' && i && self->skipsInitialSpace) ? valueError("bad %s value", givenNames[i * 2 + 1])
            : Str(self->lineTerminator).find(special[i]) < 0 || valueError("bad %s or lineterminator value", givenNames[i * 2 + 1]));
    }
    for (auto [a, b] : { std::pair { 0, 1 }, { 0, 2 }, { 1, 2 } })
        TRY(special[a] != special[b] || special[a] == notSet || valueError("bad %s or %s value", givenNames[a * 2 + 1], givenNames[b * 2 + 1]));
    return self;
}
DEF(Dialect, __reduce__, "(*args)")(JSValue self, Values) { return typeError("cannot pickle '%.100s' instances", typeOf(self)->shortName()); }
ALIAS(Dialect, __reduce_ex__, Dialect, __reduce__)
MEMBER(Dialect, skipinitialspace, skipsInitialSpace)
MEMBER(Dialect, doublequote, doublesQuotes)
MEMBER(Dialect, strict, isStrict)
GETTER(Dialect, delimiter)(PyDialect* self) { return characterStr(self->delimiter); }
GETTER(Dialect, escapechar)(PyDialect* self) { return self->escape == notSet ? None : characterStr(self->escape); }
GETTER(Dialect, lineterminator)(PyDialect* self) { return self->lineTerminator; }
GETTER(Dialect, quotechar)(PyDialect* self) { return self->quote == notSet ? None : characterStr(self->quote); }
GETTER(Dialect, quoting)(PyDialect* self) { return pyInt(self->quoting); }

struct PyCSVFile : PyObject {
    PY_CELL(PyCSVFile, PyObject)
    PY_FIELDS(JSValue, stream, PyDialect*, dialect)
    static JSValue create(PyType* type, JSValue stream, const Args& args)
    {
        auto* self = make<PyCSVFile>(type);
        self->stream = TRY(stream);
        return (self->dialect = asOrNull<PyDialect>(apply(TYPE(Dialect), args.dropFirst()))) ? self : nullptr;
    }
    uint64_t lineCount { 0 };
    bool hasFinishedRecord { false };
};
PY_TYPE(reader, "_csv.reader", PyCSVFile, object)
USE_SLOT(reader, tp_iter, selfIter)
MEMBER(reader, dialect, dialect)
MEMBER(reader, line_num, lineCount)
SLOT(reader, tp_iternext)(PyCSVFile* self)
{
    enum State { StartRecord, StartField, Escaped, InField, InQuoted, EscapedInQuoted, QuoteInQuoted, EatNewline, AfterEscapedNewline } state = StartRecord;
    PyDialect& dialect = *self->dialect;
    PyList* fields = newList();
    Vector<char32_t, 128> field;
    bool isUnquoted = false;
    ssize limit = clampToInt64(fieldLimit());
    auto save = [&](State next) -> bool {
        JSValue value = isUnquoted && field.isEmpty() && dialect.tellsNoneFromEmpty() ? None : newStr(field.span());
        bool isNumber = isUnquoted && !field.isEmpty() && (dialect.quoting == QUOTE_NONNUMERIC || dialect.quoting == QUOTE_STRINGS);
        field.shrink(0);
        state = next;
        return fields->append(isNumber ? TRY(toFloat(value)) : value);
    };
    auto add = [&](char32_t c, State next) -> bool {
        field.append(c == endOfLine ? '\n' : c);
        state = next;
        return std::ssize(field) <= limit || csvError("field larger than field limit (%zd)", limit);
    };
    auto process = [&](char32_t c) -> bool {
        bool isNewline = c == '\n' || c == '\r', isQuote = c == dialect.quote && dialect.quoting != QUOTE_NONE;
        switch (state) {
        case EatNewline:
            state = isNewline ? EatNewline : StartRecord;
            return isNewline || c == endOfLine || csvError("new-line character seen in unquoted field - do you need to open the file with newline=''?");
        case Escaped: return add(c, isNewline ? AfterEscapedNewline : InField);
        case EscapedInQuoted: return add(c, InQuoted);
        case InQuoted: return c == endOfLine || (c == dialect.escape ? state = EscapedInQuoted : isQuote ? state = dialect.doublesQuotes ? QuoteInQuoted : InField : add(c, InQuoted));
        case StartRecord:
            if (isNewline || c == endOfLine)
                return state = isNewline ? EatNewline : StartRecord, true;
            [[fallthrough]];
        case StartField:
            state = (isUnquoted = !isQuote) ? StartField : InQuoted;
            if (isQuote || (c == ' ' && dialect.skipsInitialSpace))
                return true;
            break;
        default:
            if (state == AfterEscapedNewline && c == endOfLine)
                return true;
        }
        if (isNewline || c == endOfLine || c == dialect.delimiter)
            return save(isNewline ? EatNewline : c == endOfLine ? StartRecord : StartField);
        if (state == QuoteInQuoted)
            return isQuote || !dialect.isStrict ? add(c, isQuote ? InQuoted : InField) : csvError("'%c' expected after '%c'", dialect.delimiter, dialect.quote);
        return c == dialect.escape ? state = Escaped : add(c, state == StartField ? InField : state);
    };
    self->hasFinishedRecord = false;
    do {
        PoolScope scope;
        JSValue line = TRY(next(self->stream));
        if (!line) {
            TRY((!field.isEmpty() || state == InQuoted) && (dialect.isStrict ? csvError("unexpected end of data") : save(StartRecord)));
            break;
        }
        TRY(!isStr(line) ? csvError("iterator should return strings, not %.200s (the file should be opened in text mode)", line) : !self->hasFinishedRecord || csvError("iterator has already advanced the reader"));
        ++self->lineCount;
        TRY(Str(line).visit([&](auto characters) { return std::ranges::all_of(characters, process); }) && process(endOfLine));
    } while (state != StartRecord);
    self->hasFinishedRecord = true;
    return fields;
}

PY_TYPE(writer, "_csv.writer", PyCSVFile, object)
MEMBER(writer, dialect, dialect)
DEF(writer, writerow)(PyCSVFile* self, JSValue row)
{
    PyDialect& dialect = *self->dialect;
    Vector<char32_t, 256> record;
    Str terminator(dialect.lineTerminator);
    JSValue last;
    for (Iteration items = TRY_OR(return errorMatches(ty().TypeError) ? csvError("iterable expected, not %.200s", row) : Failure(), Iteration::of(row)); JSValue item = TRY(items.next()); last = item) {
        bool isQuoted = dialect.quoting == QUOTE_NONNUMERIC ? !isNumber(item) : dialect.quoting == QUOTE_STRINGS ? isStr(item) : dialect.quoting == QUOTE_NOTNULL ? !isNone(item) : dialect.quoting == QUOTE_ALL;
        Str field = isStr(item) ? asStr(item) : isNone(item) ? emptyStr() : asStr(TRY(strObject(item)));
        if (!field.size() && dialect.delimiter == ' ' && dialect.skipsInitialSpace)
            isQuoted = TRY((dialect.quoting != QUOTE_NONE && !(isNone(item) && dialect.tellsNoneFromEmpty())) || csvError("empty field must be quoted if delimiter is a space and skipinitialspace is true"));
        if (last)
            record.append(dialect.delimiter);
        size_t start = record.size();
        for (char32_t c : field) {
            if (c == dialect.delimiter || c == dialect.escape || c == dialect.quote || c == '\n' || c == '\r' || terminator.find(c) >= 0) {
                bool isEscaped = dialect.quoting == QUOTE_NONE || (c == dialect.quote ? !dialect.doublesQuotes : c == dialect.escape);
                TRY(!isEscaped || dialect.escape != notSet || csvError("need to escape, but no escapechar set"));
                if (isQuoted |= !isEscaped; isEscaped || c == dialect.quote)
                    record.append(isEscaped ? dialect.escape : c);
            }
            record.append(c);
        }
        if (isQuoted)
            record.insert(start, dialect.quote), record.append(dialect.quote);
    }
    if (last && record.isEmpty() && TRY((dialect.quoting != QUOTE_NONE && !(isNone(last) && dialect.tellsNoneFromEmpty())) || csvError("single empty field record must be quoted")))
        record.fill(dialect.quote, 2);
    terminator.visit([&](auto characters) { record.append(characters); });
    return call(self->stream, newStr(record.span()));
}
DEF(writer, writerows)(PyCSVFile* self, JSValue rows)
{
    FOR_EACH(row, rows)
        TRY(writer_writerow(self, row));
    return None;
}

PY_MODULE(csv, "_csv")(PyModule* module)
{
    fieldLimit() = pyInt(128 * 1024);
    return module->add(TYPE(Dialect)) && module->add("Reader", TYPE(reader)) && module->add("Writer", TYPE(writer)) && module->add("_dialects", dialects())
        && ADD_CONSTANTS(module, QUOTE_MINIMAL, QUOTE_ALL, QUOTE_NONNUMERIC, QUOTE_NONE, QUOTE_STRINGS, QUOTE_NOTNULL) && module->add(TYPE(csvError));
}
DEF(csv, reader)(const Args& args) { return checkPositional("reader", args.size(), 1, 2) ? PyCSVFile::create(TYPE(reader), iter(args[0]), args) : JSValue(); }
DEF(csv, writer)(const Args& args)
{
    JSValue write = TRY(checkPositional("writer", args.size(), 1, 2) ? getOptionalAttr(args[0], ID(write)) : std::nullopt);
    return write && isCallable(write) ? PyCSVFile::create(TYPE(writer), write, args) : typeError("argument 1 must have a \"write\" method");
}
DEF(csv, register_dialect)(const Args& args)
{
    TRY(checkPositional("register_dialect", args.size(), 1, 2) && (isStr(args[0]) || typeError("dialect name must be a string")));
    return noneIf(dialects()->set(args[0], TRY(apply(TYPE(Dialect), args.dropFirst()))));
}
DEF(csv, list_dialects)() { return dialects()->keys(); }
DEF(csv, unregister_dialect)(JSValue name) { return TRY(dialects()->pop(name)) ? None : csvError("unknown dialect"); }
DEF(csv, field_size_limit)(JSValue limit) { return !limit ? fieldLimit() : isExactInt(limit) ? fieldLimit().exchange(TRY(pyInt(intToSize(limit)))) : typeError("limit must be an integer"); }

// _json

struct PyScanner : PyObject {
    PY_CELL(PyScanner, PyObject)
    PY_FIELDS(JSValue, objectHook, JSValue, pairsHook, JSValue, arrayHook, JSValue, parseFloat, JSValue, parseInt, JSValue, parseConstant)
    bool isStrict;
};

template<typename Character> struct JSONParser {
    char32_t at(ssize i) { return i < std::ssize(characters) ? +characters[i] : notSet; }
    char32_t skipSpaces()
    {
        while (at(index) <= ' ' && (0x100002600ULL >> at(index) & 1))
            ++index;
        return at(index);
    }
    bool consume(std::string_view word) { return std::ranges::equal(characters.subspan(index, std::min(word.size(), characters.size() - index)), bytesOf(word), std::equal_to<char32_t>()) && (index += word.size()); }
    Failure fail(const char* message, ssize position)
    {
        JSValue type = TRY(importAttr(STR("json.decoder"), ID(JSONDecodeError)));
        return raiseObject(type, TRY(call(type, newStr(message), original, pyInt(position))));
    }
    std::optional<char32_t> hexAt(ssize start)
    {
        char32_t result = 0;
        for (ssize i = start; i < start + 4; ++i)
            result = result << 4 | toASCIIHexValue(TRY_OR(return fail("Invalid \\uXXXX escape", start - 1), isASCIIHexDigit(at(i)) * at(i)));
        return result;
    }
    JSString* string(bool isKey = false)
    {
        StrBuilder builder;
        for (ssize begin = index, start = index;; start = index) {
            for (; at(index) != '"' && at(index) != '\\'; ++index)
                TRY(at(index) == notSet ? fail("Unterminated string starting at", begin - 1) : at(index) > 0x1f || !isStrict || fail("Invalid control character at", index));
            if (auto whole = characters.subspan(start, index - start); start == begin && at(index) == '"') {
                if constexpr (sizeof(Character) < 4)
                    return ++index, isKey ? intern(StringView(whole)) : newStr(whole);
            }
            builder.append(characters.subspan(start, index - start));
            if (at(index++) == '"')
                return builder.finish();
            char32_t c = at(index++);
            if (c != 'u') {
                size_t found = std::u32string_view(U"\"\\/bfnrt").find(c);
                TRY(c == notSet ? fail("Unterminated string starting at", begin - 1) : found < 8 || fail("Invalid \\escape", index - 2));
                builder.append("\"\\/\b\f\n\r\t"[found]);
                continue;
            }
            c = TRY(hexAt(std::exchange(index, index + 4)));
            if (char32_t low = U16_IS_LEAD(c) && at(index + 6) != notSet && at(index) == '\\' && at(index + 1) == 'u' ? TRY(hexAt(index + 2)) : 0; U16_IS_TRAIL(low))
                c = U16_GET_SUPPLEMENTARY(c, low), index += 6;
            builder.append(c);
        }
    }
    bool items(char32_t closer, const char* trailingComma, const auto& parseItem)
    {
        for (char32_t c = skipSpaces(); c != closer;) {
            TRY(parseItem() && ((c = skipSpaces()) == closer || c == ',' || fail("Expecting ',' delimiter", index)));
            if (ssize comma = index; c == ',' && ++index && skipSpaces() == closer)
                return fail(trailingComma, comma);
        }
        return ++index;
    }
    JSValue object()
    {
        bool usesPairs = !isNone(scanner->pairsHook);
        JSValue result = usesPairs ? JSValue(newList()) : newDict();
        TRY(checkStack(" while decoding a JSON object from a unicode string") && items('}', "Illegal trailing comma before end of object", [&] -> bool {
            JSString* key = TRY(at(index++) == '"' ? string(true) : fail("Expecting property name enclosed in double quotes", index - 1));
            JSValue item = TRY(skipSpaces() == ':' ? (++index, skipSpaces(), value()) : fail("Expecting ':' delimiter", index));
            return usesPairs ? as<PyList>(result)->append(tupleOf(key, item)) : as<PyDict>(result)->set(key, item);
        }));
        return usesPairs || !isNone(scanner->objectHook) ? call(usesPairs ? scanner->pairsHook.get() : scanner->objectHook, result) : result;
    }
    JSValue array()
    {
        PyList* result = newList();
        TRY(checkStack(" while decoding a JSON array from a unicode string") && items(']', "Illegal trailing comma before end of array", [&] -> bool { return result->append(TRY(value())); }));
        return isNone(scanner->arrayHook) ? result : call(scanner->arrayHook, result);
    }
    JSValue number()
    {
        auto afterDigits = [&](ssize i) { return std::find_if_not(characters.begin() + i, characters.end(), isASCIIDigit<Character>) - characters.begin(); };
        ssize start = index, digits = index + (at(index) == '-');
        ssize integerEnd = index = TRY_OR(return raiseObject(ty().StopIteration, pyInt(start)), isASCIIDigit(at(digits))) && at(digits) == '0' ? digits + 1 : afterDigits(digits);
        if (at(index) == '.' && isASCIIDigit(at(index + 1)))
            index = afterDigits(index + 1);
        if (ssize exponent = index + 1 + (at(index + 1) == '-' || at(index + 1) == '+'); (at(index) | 32) == 'e' && isASCIIDigit(at(exponent)))
            index = afterDigits(exponent);
        std::string text(characters.begin() + start, characters.begin() + index);
        if (size_t length; index != integerEnd)
            return scanner->parseFloat == ty().float_ ? pyFloat(parseDouble(text, length)) : call(scanner->parseFloat, newStr(text));
        return scanner->parseInt == ty().int_ ? intFromString(text, 10) : call(scanner->parseInt, newStr(text));
    }
    JSValue value()
    {
        switch (at(index)) {
        case '"': return ++index, string();
        case '{': return ++index, object();
        case '[': return ++index, array();
        case 'n': return consume("null") ? None : number();
        case 't': return consume("true") ? True : number();
        case 'f': return consume("false") ? False : number();
        case 'N': return consume("NaN") ? call(scanner->parseConstant, ID(NaN)) : number();
        case 'I': return consume("Infinity") ? call(scanner->parseConstant, ID(Infinity)) : number();
        case '-': return consume("-Infinity") ? call(scanner->parseConstant, STR("-Infinity")) : number();
        default: return number();
        }
    }
    std::span<const Character> characters;
    JSValue original;
    ssize index;
    bool isStrict;
    PyScanner* scanner;
};
static JSValue parseJSON(JSValue text, ssize index, bool isStrict, PyScanner* scannerOrNull)
{
    return Str(text).visit([&](auto characters) -> JSValue {
        JSONParser parser { characters, text, index, isStrict, scannerOrNull };
        JSValue result = TRY(scannerOrNull ? parser.value() : parser.string());
        return tupleOf(result, pyInt(parser.index));
    });
}

PY_TYPE(Scanner, "_json.Scanner", PyScanner, object)
NEW(Scanner, "make_scanner(context)")(PyType* type, JSValue context)
{
    auto* self = make<PyScanner>(type);
    self->isStrict = TRY(isTrue(TRY(getAttr(context, ID(strict)))));
    TRY((self->objectHook = getAttr(context, ID(object_hook))) && (self->pairsHook = getAttr(context, ID(object_pairs_hook))) && (self->arrayHook = getAttr(context, ID(array_hook))));
    TRY((self->parseFloat = getAttr(context, ID(parse_float))) && (self->parseInt = getAttr(context, ID(parse_int))) && (self->parseConstant = getAttr(context, ID(parse_constant))));
    return self;
}
CALL(Scanner, "scan_once(string, idx)")(PyScanner* self, JSValue text, ssize index)
{
    return !isStr(text) ? typeError("first argument must be a string, not %.80s", text) : index < 0 ? valueError("idx cannot be negative") : parseJSON(text, index, self->isStrict, self);
}
MEMBER(Scanner, strict, isStrict)
MEMBER(Scanner, object_hook, objectHook)
MEMBER(Scanner, object_pairs_hook, pairsHook)
MEMBER(Scanner, array_hook, arrayHook)
MEMBER(Scanner, parse_float, parseFloat)
MEMBER(Scanner, parse_int, parseInt)
MEMBER(Scanner, parse_constant, parseConstant)
DEF(json, scanstring)(StrObject text, ssize index, bool isStrict) { return isValidIndex(index, strLength(asStr(text)) + 1) ? parseJSON(text, index, isStrict, nullptr) : valueError("end is out of bounds"); }

static void appendQuoted(StrBuilder& builder, const Str& text, char32_t maxPlain)
{
    builder.append('"');
    text.visit([&](auto rest) {
        while (true) {
            builder.append(consumeSpan(rest, std::ranges::find_if(rest, [&](char32_t c) { return c < ' ' || c > maxPlain || c == '"' || c == '\\'; }) - rest.begin()));
            if (rest.empty())
                return builder.append('"');
            char32_t c = consume(rest);
            if (size_t found = std::u32string_view(U"\"\\\b\f\n\r\t").find(c); found < 7)
                builder.append(std::string_view("\\\"\\\\\\b\\f\\n\\r\\t").substr(found * 2, 2));
            else
                builder.appendFormat(c > 0xffff ? "\\u%04x\\u%04x" : "\\u%04x", c > 0xffff ? U16_LEAD(c) : c, U16_TRAIL(c));
        }
    });
}
static JSValue quoted(const Str& text, char32_t maxPlain)
{
    StrBuilder builder;
    appendQuoted(builder, text, maxPlain);
    return builder.finish();
}
DEF(json, encode_basestring_ascii)(const Str& text) { return quoted(text, '~'); }
DEF(json, encode_basestring)(const Str& text) { return quoted(text, maxCodePoint); }

struct PyEncoder : PyObject {
    PY_CELL(PyEncoder, PyObject)
    PY_FIELDS(JSValue, markers, JSValue, defaultFunction, JSValue, encoder, JSValue, indent, JSValue, keySeparator, JSValue, itemSeparator)
    Maybe scalar(JSValue value)
    {
        if (!isFloat(value))
            return isNone(value) ? ID(null) : value.isBoolean() ? (value.isTrue() ? ID(true) : ID(false)) : isInt(value) ? TRY(intToStr(value)) : nullptr;
        if (double number = floatValue(value); !std::isfinite(number))
            return allowsNaN ? Maybe(number > 0 ? ID(Infinity) : number < 0 ? STR("-Infinity") : ID(NaN)) : valueError("Out of range float values are not JSON compliant: %R", value);
        return ty().float_->tp_repr(value);
    }
    bool writeString(StrBuilder& builder, JSValue text)
    {
        if (maxPlain)
            return appendQuoted(builder, text, maxPlain), true;
        JSValue encoded = TRY(Py::call(encoder, text));
        return isStr(encoded) ? builder.appendStr(encoded) : typeError("encoder() must return a string, not %.80s", encoded);
    }
    bool writeItems(StrBuilder& builder, JSValue container, JSValue newline)
    {
        JSValue inner = isNone(indent) ? newline : TRY(ty().str->sq_concat(newline, indent));
        bool isFirst = true;
        auto separate = [&] { return (std::exchange(isFirst, false) || builder.appendStr(itemSeparator)) && builder.appendStr(inner); };
        auto writePair = [&](JSValue key, JSValue value) -> bool {
            JSValue name = TRY_OR(return !hasError() && (skipsKeys || typeError("keys must be str, int, float, bool or None, not %.100s", key)), isStr(key) ? key : scalar(key).value_or(JSValue()));
            return separate() && writeString(builder, name) && builder.appendStr(keySeparator) && (write(builder, value, inner) || noteError("when serializing %T item %R", container, key));
        };
        if (isList(container) || isTuple(container)) {
            for (ssize i = 0; i < FastSequence(container).size(); ++i)
                TRY(separate() && (write(builder, (PoolScope(), noted(FastSequence(container)[i])), inner) || noteError("when serializing %T item %zd", container, i)));
        } else if (sortsKeys || !isExactAnyDict(container)) {
            PyList* items = TRY(mappingItems(container));
            TRY(!sortsKeys || items->sort());
            FOR_EACH(item, items)
                TRY(isTuple(item) && asTuple(item)->size() == 2 ? writePair(asTuple(item)->at(0), asTuple(item)->at(1)) : valueError("items must return 2-tuples"));
        } else {
            for (auto [key, value] : *asDict(container))
                TRY(writePair(key, value));
        }
        return isFirst || builder.appendStr(newline);
    }
    bool write(StrBuilder& builder, JSValue value, JSValue newline)
    {
        if (value.isInt32())
            return builder.appendNumber(value.asInt32()), true;
        if (isStr(value))
            return writeString(builder, value);
        if (hasJSType(value, NumberObjectType) || hasJSType(value, BooleanObjectType))
            return write(builder, as<JSWrapperObject>(value)->internalValue(), newline);
        if (JSValue target = hasJSType(value, ProxyObjectType) && !isArrayLike(value) && !isAnyDict(value) ? selfForNativeCode(value) : value; target != value && (typeOf(target)->has(ListSubclass | TupleSubclass | DictSubclass | LongSubclass) || isFloat(target)))
            return write(builder, target, newline);
        const char* brackets = isList(value) || isTuple(value) ? "[]" : isAnyDict(value) ? "{}" : isArrayLike(value) ? "[]" : nullptr;
        if (JSValue text = brackets ? JSValue() : TRY(scalar(value)))
            return builder.appendStr(text);
        JSValue container = brackets && *brackets == '[' ? TRY(FastSequence::of(value, "encoder_listencode_list needs a sequence")).object() : value;
        if (TRY(checkStack(" while encoding a JSON object")) && brackets && !(isAnyDict(value) ? asDict(value)->size() : FastSequence(container).size()))
            return builder.append(brackets), true;
        JSValue marker = isNone(markers) ? JSValue() : idOf(value);
        TRY(!marker || (TRY(asDict(markers)->contains(marker)) ? valueError("Circular reference detected") : asDict(markers)->set(marker, value)));
        if (brackets) {
            builder.append(brackets[0]);
            TRY(writeItems(builder, container, newline));
            builder.append(brackets[1]);
        } else
            TRY(write(builder, TRY(Py::call(defaultFunction, value)), newline) || noteError("when serializing %T object", value));
        return !marker || asDict(markers)->remove(marker);
    }
    bool sortsKeys;
    bool skipsKeys;
    bool allowsNaN;
    char32_t maxPlain;
};
static JSValue json_encode_basestring_native(JSValue, const Args&);
static JSValue json_encode_basestring_ascii_native(JSValue, const Args&);
PY_TYPE(Encoder, "_json.Encoder", PyEncoder, object)
NEW(Encoder, "ParseKeywords:make_encoder(markers, default, encoder, indent, key_separator, item_separator, sort_keys, skipkeys, allow_nan)")(PyType* type, JSValue markers, JSValue defaultFunction, JSValue encoder, JSValue indent,
    StrObject keySeparator, StrObject itemSeparator, bool sortsKeys, bool skipsKeys, bool allowsNaN)
{
    auto* self = TRY(isNone(markers) || isDict(markers) ? make<PyEncoder>(type) : typeError("make_encoder() argument 1 must be dict or None, not %.200s", markers));
    std::tie(self->markers, self->defaultFunction, self->encoder, self->indent, self->keySeparator, self->itemSeparator) = std::tie(markers, defaultFunction, encoder, indent, keySeparator.value, itemSeparator.value);
    std::tie(self->sortsKeys, self->skipsKeys, self->allowsNaN) = std::tie(sortsKeys, skipsKeys, allowsNaN);
    NativeMethod function = isBuiltin(encoder) ? as<PyBuiltin>(encoder)->def->function : nullptr;
    self->maxPlain = function == json_encode_basestring_native ? maxCodePoint : function == json_encode_basestring_ascii_native ? '~' : 0;
    return self;
}
CALL(Encoder, "_iterencode(obj, _current_indent_level)")(PyEncoder* self, JSValue value, ssize level)
{
    StrBuilder builder;
    TRY(self->write(builder, value, isNone(self->indent) ? emptyStr() : level ? TRY(ty().str->sq_concat(STR("\n"), TRY(sequenceRepeat(self->indent, level)))) : STR("\n")));
    return tupleOf(TRY(builder.finish()));
}
MEMBER(Encoder, markers, markers)
MEMBER(Encoder, default, defaultFunction)
MEMBER(Encoder, encoder, encoder)
MEMBER(Encoder, indent, indent)
MEMBER(Encoder, key_separator, keySeparator)
MEMBER(Encoder, item_separator, itemSeparator)
MEMBER(Encoder, sort_keys, sortsKeys)
MEMBER(Encoder, skipkeys, skipsKeys)
PY_MODULE(json, "_json")(PyModule* module) { return module->add("make_scanner", TYPE(Scanner)) && module->add("make_encoder", TYPE(Encoder)); }

#include "PyTextFormats.inc"

} // namespace JSC::Py
