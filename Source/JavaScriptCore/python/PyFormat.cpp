#include "config.h"
#include "Py.h"

#include <clocale>

namespace JSC::Py {

static void appendPadded(StrBuilder& builder, const Str& text, ssize width, ssize precision, char32_t align, char32_t fill = ' ')
{
    ssize length = precision >= 0 ? std::min(precision, text.size()) : text.size();
    ssize margin = width - length;
    ssize left = align == '>' ? margin : align == '^' ? margin / 2 : 0;
    builder.appendRepeated(fill, left);
    builder.append(text, 0, length);
    builder.appendRepeated(fill, margin - left);
}

// format() of the runtime

bool StrBuilder::appendFormatList(const char* text, FormatArguments arguments)
{
    const FormatArgument* next = arguments.begin();
    for (PoolMark mark; const char* percent = strchr(text, '%'); mark.reset()) {
        appendUTF8({ text, percent });
        text = percent + 1;
        if (*text == '%') {
            append(*text++);
            continue;
        }
        char flag = strchr("-0#", *text) ? *text++ : 0;
        ssize width = strtol(text, const_cast<char**>(&text), 10);
        ssize precision = *text == '.' ? strtol(text + 1, const_cast<char**>(&text), 10) : -1;
        text += strspn(text, "lz");
        RELEASE_ASSERT(next != arguments.end());
        const FormatArgument& argument = *next++;
        JSString* piece;
        switch (char code = *text++) {
        case 'c':
            piece = characterStr(argument.integer);
            break;
        case 'p':
            piece = intToStr(argument.kind == FormatArgument::Unsigned ? pyInt(argument.integer) : idOf(argument.object), 16);
            break;
        case 's':
            if (argument.kind != FormatArgument::String) {
                std::string_view value = argument.kind == FormatArgument::Text ? argument.text : (argument.kind == FormatArgument::Type ? asType(argument.object) : typeOf(argument.object))->name();
                piece = decodeUTF8(bytesOf(value.substr(0, precision)), "replace", precision < 0 || std::ssize(value) < precision ? nullptr : &precision);
                break;
            }
            [[fallthrough]];
        case 'U':
            piece = asStr(TRY(argument.object));
            break;
        case 'S':
        case 'R':
        case 'A':
            piece = !argument.object ? STR("<NULL>") : code == 'S' && argument.object.isString() ? asStr(argument.object) : asStr(TRY((code == 'A' ? ascii : !argument.object.isObject() ? typeOf(argument.object)->tp_repr : code == 'S' ? strObject : reprObject)(argument.object)));
            break;
        case 'T':
        case 'N':
            piece = TRY((code == 'T' ? shownTypeOf(argument.object) : asType(argument.object))->fullyQualifiedName(flag == '#' ? ':' : '.'));
            break;
        default: {
            char buffer[32];
            int base = code == 'o' ? 8 : toASCIILower(code) == 'x' ? 16 : 10;
            char* end = (argument.kind == FormatArgument::Signed ? std::to_chars(buffer, std::end(buffer), argument.integer, base) : std::to_chars(buffer, std::end(buffer), static_cast<uint64_t>(argument.integer), base)).ptr;
            if (code == 'X')
                std::transform(buffer, end, buffer, toASCIIUpper<char>);
            bool isNegative = *buffer == '-';
            ssize zeros = std::max<ssize>(std::max(precision + isNegative, flag == '0' && precision < 0 ? width : 0) - (end - buffer), 0);
            appendRepeated(' ', flag == '-' ? 0 : width - zeros - (end - buffer));
            append(std::string_view(buffer, isNegative));
            appendRepeated('0', zeros);
            append(std::string_view(buffer + isNegative, end));
            appendRepeated(' ', flag == '-' ? width - zeros - (end - buffer) : 0);
            continue;
        }
        }
        width || precision >= 0 ? appendPadded(*this, piece, width, precision, flag == '-' ? '<' : '>') : append(piece);
    }
    appendUTF8(text);
    return true;
}

JSString* formatList(const char* text, FormatArguments arguments)
{
    StrBuilder builder;
    TRY(builder.appendFormatList(text, arguments));
    return builder.finish();
}

// The % operator

JSString* percentFormatInt(JSValue value, bool alternate, int precision, char type)
{
    if (precision > INT_MAX - 3)
        return overflowError("precision too large");
    int base = type == 'o' ? 8 : toASCIILower(type) == 'x' ? 16 : 10;
    Str text(TRY(intToStr(value, base, alternate)));
    ssize prefix = (text[0] == '-') + (alternate && base != 10 ? 2 : 0);
    StrBuilder builder;
    builder.append(text, 0, prefix);
    builder.appendRepeated('0', precision - (text.size() - prefix));
    builder.append(text, prefix, text.size());
    JSString* result = TRY(builder.finish());
    return type == 'X' ? newStr(view(result).convertToASCIIUppercase()) : result;
}

static bool checkPrecision(ssize precision) { return precision <= INT_MAX - 1024 || valueError("precision too big"); }

// Bytes are formatted as Latin-1 text.
JSValue percentFormat(JSString* formatString, JSValue arguments, bool forBytes)
{
    Str text(formatString);
    StrBuilder builder;
    if (hasJSType(arguments, ProxyObjectType) && isTuple(unproxied(asObject(arguments))))
        arguments = TRY(toTuple(arguments));
    ssize count = isTuple(arguments) ? asTuple(arguments)->size() : -1;
    ssize index = isTuple(arguments) ? 0 : -2;
    JSValue mapping = isMapping(arguments) && !isTuple(arguments) && !isStr(arguments) && !(forBytes && (isBytes(arguments) || isByteArray(arguments))) ? arguments : JSValue();
    Held<> item, last;
    ssize position = 0;
    for (ssize start, mark = pool.size; (start = text.find('%', position)) >= 0; drainPool(mark)) {
        builder.append(text, position, start);
        position = start + 1;
        auto peek = [&] { return position < text.size() ? text[position] : 0; };
        auto consume = [&](char32_t c) { return peek() == c && ++position; };
        if (consume('%')) {
            builder.append('%');
            continue;
        }
        JSValue key;
        auto fail = [&](PyType* type, const char* message, const auto&... values) -> Failure {
            clearError();
            JSString* detail = TRY(format(message, values...));
            return key ? raise(type, "format argument %R: %U", key, detail) : index >= 0 ? raise(type, "format argument %zd: %U", index, detail) : raise(type, "format argument: %U", detail);
        };
        auto nextArgument = [&](bool allowSingle) -> JSValue {
            if (index >= count || (!allowSingle && count < 0))
                return typeError("not enough arguments for format string (got %zd)", count < 0 ? 1 : count);
            return ++index > 0 ? asTuple(arguments)->at(index - 1) : arguments;
        };
        auto number = [&](ssize otherwise, ssize max, const char* what) -> Size {
            if (consume('*')) {
                if (count < -1)
                    return valueError("* cannot be used with a parenthesised mapping key at position %zd", start);
                JSValue value = TRY(nextArgument(false));
                if (!isInt(value))
                    return fail(ty().TypeError, "* requires int, not %T", value);
                auto result = int64IfFits(value);
                return result && *result <= max && *result >= -max - (max == INT_MAX) ? result : fail(ty().OverflowError, "too big for %s", what);
            }
            for (ssize result = 0; isASCIIDigit(peek()); otherwise = result = result * 10 + (text[position++] - '0')) {
                if (result > (max - (peek() - '0')) / 10)
                    return valueError("%s too big at position %zd", what, start);
            }
            return otherwise;
        };
        if (consume('(')) {
            if (!mapping)
                return typeError("format requires a mapping, not %T", arguments);
            int depth = 1;
            for (; depth && position < text.size(); ++position)
                depth += (peek() == '(') - (peek() == ')');
            if (depth)
                return valueError("stray %% or incomplete format key at position %zd", start);
            key = text.substring(start + 2, position - 1);
            if (forBytes)
                key = encodeLatin1(key);
            item.clear(), arguments = item = TRY(getItem(mapping, key));
            count = -3;
            index = -4;
        } else if (count < -1)
            return valueError("format requires a parenthesised mapping key at position %zd", start);
        bool alignsLeft = false, alwaysSign = false, blankSign = false, alternate = false, zeroFill = false;
        while (bool* flag = consume('-') ? &alignsLeft : consume('+') ? &alwaysSign : consume(' ') ? &blankSign : consume('#') ? &alternate : consume('0') ? &zeroFill : nullptr)
            *flag = true;
        ssize width = TRY(number(0, ssizeMax, "width"));
        alignsLeft |= width < 0;
        width = std::abs(width);
        int precision = consume('.') ? std::max<ssize>(TRY(number(0, INT_MAX, "precision")), 0) : -1;
        consume('h') || consume('l') || consume('L');
        if (position >= text.size())
            return valueError("stray %% at position %zd", start);
        char32_t code = text[position++];
        JSValue value = TRY(nextArgument(true));
        auto keepIfLast = [&](JSValue object) { return last = position == text.size() && builder.isEmpty() ? object : JSValue(), object; };
        JSString* piece;
        switch (forBytes && code == 'b' ? 's' : forBytes && code == 'r' ? 'a' : code) {
        case 's':
            if (!forBytes)
                piece = asStr(keepIfLast(TRY(strObject(value))));
            else if (isBytes(value) || isByteArray(value))
                piece = TRY(decodeLatin1(isBytes(value) ? as<PyBytes>(value)->span() : as<PyByteArray>(value)->span()));
            else if (hasBuffer(value) || typeOf(value)->lookup(ID(__bytes__)))
                piece = asStr(TRY(TIDY(decodeLatin1(asBytesObject(TRY(toBytes(value)))->span()))));
            else
                return fail(ty().TypeError, "%%b requires a bytes-like object, or an object that implements __bytes__, not %T", value);
            appendPadded(builder, piece, width, precision, alignsLeft ? '<' : '>');
            continue;
        case 'r':
        case 'a':
            appendPadded(builder, keepIfLast(TRY(code == 'r' && !forBytes ? reprObject(value) : ascii(value))), width, precision, alignsLeft ? '<' : '>');
            continue;
        case 'c': {
            const char* expected = forBytes ? "an integer in range(256) or a single byte" : "an integer or a unicode character";
            if (forBytes ? isBytes(value) || isByteArray(value) : isStr(value)) {
                piece = !forBytes ? asStr(value) : TRY(decodeLatin1(isBytes(value) ? as<PyBytes>(value)->span() : as<PyByteArray>(value)->span()));
                if (strLength(piece) != 1)
                    return fail(ty().TypeError, "%%c requires %s, not a %s of length %zd", expected, !forBytes ? "string" : isBytes(value) ? "bytes object" : "bytearray object", strLength(piece));
            } else {
                int overflow;
                auto c = toInt64(value, overflow);
                if (!c)
                    return (forBytes ? !hasIndex(value) : errorMatches(ty().TypeError)) ? fail(ty().TypeError, "%%c requires %s, not %T", expected, value) : Failure { };
                if (!isValidIndex(*c, forBytes ? 256 : maxCodePoint + 1))
                    return fail(ty().OverflowError, "%%c argument not in range(%s)", forBytes ? "256" : "0x110000");
                piece = characterStr(*c);
            }
            appendPadded(builder, piece, width, -1, alignsLeft ? '<' : '>');
            continue;
        }
        case 'i': case 'd': case 'u': case 'o': case 'x': case 'X': {
            bool isDecimal = strchr("idu", code);
            JSValue integer = isInt(value) ? value : !isNumber(value) ? JSValue() : isDecimal ? toInt(value) : toIndex(value);
            if (!integer)
                return !hasError() || errorMatches(ty().TypeError) ? fail(ty().TypeError, "%%%c requires %s, not %T", code, isDecimal ? "a real number" : "an integer", value) : Failure { };
            piece = TRY(isDecimal && precision < 0 ? intToStr(integer) : percentFormatInt(integer, alternate, precision, code));
            alternate &= !isDecimal;
            break;
        }
        case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': {
            auto real = toDouble(value);
            if (!real)
                return errorMatches(ty().TypeError) ? fail(ty().TypeError, "%%%c requires a real number, not %T", code, value) : Failure { };
            TRY(checkPrecision(precision));
            piece = TRY(newStr(doubleToString(*real, code, precision < 0 ? 6 : precision, std::exchange(alternate, false) ? AlternateForm : 0)));
            break;
        }
        default:
            if (isASCIIAlpha(code))
                return valueError("unsupported format %%%c at position %zd", code, start);
            return valueError("stray %% at position %zd or unexpected format character %U at position %zd", start,
                format(code == '\'' ? "\"'\"" : isASCIIPrintable(code) ? "'%c'" : forBytes ? "with code 0x%02x" : Unicode::isPrintable(code) ? "'%c' (U+%04X)" : "U+%04X", code, code), position - 1);
        }
        std::string_view digits = asciiView(piece);
        bool addsSign = digits[0] != '-' && (alwaysSign || blankSign);
        ssize prefix = (digits[0] == '-') + 2 * alternate;
        ssize margin = width - digits.size() - addsSign;
        builder.appendRepeated(' ', alignsLeft || zeroFill ? 0 : margin);
        builder.appendRepeated(alwaysSign ? '+' : ' ', addsSign);
        builder.append(digits.substr(0, prefix));
        builder.appendRepeated('0', zeroFill && !alignsLeft ? margin : 0);
        builder.append(digits.substr(prefix));
        builder.appendRepeated(' ', alignsLeft ? margin : 0);
    }
    builder.append(text, position, text.size());
    if (index < count && !mapping)
        return typeError("not all arguments converted during %s formatting (required %zd, got %zd)", forBytes ? "bytes" : "string", count < 0 ? 0 : index, count < 0 ? 1 : count);
    return originalIfSame(builder.finishOrReuse(), last);
}

// The format specification mini-language

static Size parseInteger(const Str& text, ssize& position, ssize end) // -1 if there are no digits.
{
    ssize result = -1;
    for (int digit; position < end && (digit = Unicode::decimalValue(text[position])) >= 0; ++position) {
        if (result > (ssizeMax - digit) / 10)
            return valueError("Too many decimal digits in format string");
        result = std::max<ssize>(result, 0) * 10 + digit;
    }
    return result;
}

static bool isOneOf(char32_t c, std::string_view set) { return c < 128 && set.contains(c); }
static JSString* shown(char32_t c, char32_t limit = 128) { return format(c > 32 && c < limit ? "%c" : "\\x%x", c); }

struct FormatSpec {
    bool parse(JSValue object, const Str& text, std::string_view knownTypes)
    {
        ssize position = 0;
        auto peek = [&](ssize ahead = 0) { return position + ahead < text.size() ? text[position + ahead] : maxCodePoint + 1; };
        auto consume = [&](std::string_view set) { return isOneOf(peek(), set) ? text[position++] : 0; };
        auto parseSeparator = [&](char& result) { return !(result = consume(",_")) || peek() != (result == ',' ? '_' : ',') || valueError("Cannot specify both ',' and '_'."); };
        bool hasFill = isOneOf(peek(1), "<>=^");
        if (hasFill)
            fill = text[position++];
        char givenAlign = consume("<>=^");
        sign = consume(" +-");
        flags |= consume("z") ? NoNegativeZero : 0;
        flags |= consume("#") ? AlternateForm : 0;
        if (!hasFill && consume("0")) {
            fill = '0';
            align = align == '>' ? '=' : align;
        }
        align = givenAlign ?: align;
        width = TRY(parseInteger(text, position, text.size()));
        TRY(parseSeparator(separator));
        if (consume(".")) {
            precision = TRY(parseInteger(text, position, text.size()));
            TRY(parseSeparator(fractionSeparator));
            if (precision < 0 && !fractionSeparator)
                return valueError("Format specifier missing precision");
        }
        if (text.size() - position > 1)
            return valueError("Invalid format specifier '%U' for object of type '%.200s'", text, object);
        if (position < text.size())
            type = peek();
        if (separator && type && !isOneOf(type, separator == '_' ? "defgEG%FboxX" : "defgEG%F"))
            return valueError("Cannot specify '%c' with '%U'.", separator, shown(type));
        if (type == 'n' && fractionSeparator)
            return valueError("Cannot specify '%c' with 'n'.", fractionSeparator);
        return isOneOf(type, knownTypes) || valueError("Unknown format code '%U' for object of type '%.200s'", shown(type), object);
    }

    std::string print(double value, int flagsWithoutType) const
    {
        if (!type)
            return doubleToString(value, precision < 0 ? 'r' : 'g', std::max<int>(precision, 0), flags | flagsWithoutType);
        return doubleToString(type == '%' ? value * 100 : value, type == 'n' ? 'g' : type == '%' ? 'f' : type, precision < 0 ? 6 : precision, flags) + (type == '%' ? "%" : "");
    }

    char32_t type { 0 };
    char align { '>' };
    char32_t fill { ' ' };
    char sign { 0 };
    char separator { 0 };
    char fractionSeparator { 0 };
    int flags { 0 };
    ssize width { -1 };
    ssize precision { -1 };
};

// The lengths of the groups of digits, from the decimal point outwards.
static Vector<ssize, 16> groupLengths(ssize remaining, ssize minWidth, const char* grouping, ssize separatorLength)
{
    Vector<ssize, 16> result;
    for (ssize length = 0; remaining > 0 || (!result.isEmpty() && minWidth + separatorLength > 0);) {
        if (*grouping)
            length = *grouping == CHAR_MAX ? 0 : *grouping++;
        result.append(std::min(length > 0 ? length : ssizeMax, std::max<ssize>({ remaining, minWidth, 1 })));
        remaining -= result.last();
        minWidth -= result.last() + separatorLength;
    }
    return result;
}

static bool appendNumber(StrBuilder& builder, const FormatSpec& spec, std::string_view text, size_t prefixLength = 0, bool isInteger = false)
{
    if ((!spec.sign || spec.sign == '-') && spec.width < 0 && spec.type != 'n' && !spec.separator && !spec.fractionSeparator) {
        builder.append(text);
        return true;
    }
    if (spec.width > String::MaxLength)
        return memoryError();
    auto take = [&](size_t length) { return std::exchange(text, text.substr(std::min(length, text.size()))).substr(0, length); };
    char sign = text.starts_with('-') ? take(1)[0] : spec.sign == '-' ? 0 : spec.sign;
    std::string_view prefix = take(prefixLength);
    std::string_view digits = take(isInteger ? text.size() : text.find_first_not_of("0123456789"));
    bool hasPoint = take(text.starts_with('.')).size();
    std::string_view fraction = take(text.find_first_not_of("0123456789"));
    Str point = STR(".");
    Str separator = spec.separator ? characterStr(spec.separator) : emptyStr();
    std::string grouping = !spec.separator ? "" : isOneOf(spec.type, "boxX") ? "\4" : "\3";
    if (spec.type == 'n') {
        point = TRY(decodeLocaleNumeric(localeconv()->decimal_point));
        separator = TRY(decodeLocaleNumeric(localeconv()->thousands_sep));
        grouping = localeconv()->grouping;
    }
    ssize margin = spec.width - (!!sign + prefix.size() + hasPoint * point.size() + fraction.size() + (spec.fractionSeparator && fraction.size() ? (fraction.size() - 1) / 3 : 0) + text.size());
    auto groups = groupLengths(digits.size(), spec.fill == '0' && spec.align == '=' ? margin : 0, grouping.c_str(), separator.size());
    ssize zeros = std::reduce(groups.begin(), groups.end()) - digits.size();
    margin -= zeros + digits.size() + (groups.isEmpty() ? 0 : (groups.size() - 1) * separator.size());
    builder.appendRepeated(spec.fill, spec.align == '>' ? margin : spec.align == '^' ? margin / 2 : 0);
    builder.appendRepeated(sign, !!sign);
    builder.append(prefix);
    builder.appendRepeated(spec.fill, spec.align == '=' ? margin : 0);
    for (size_t i = groups.size(); i--;) {
        ssize padding = std::min(zeros, groups[i]);
        zeros -= padding;
        builder.appendRepeated('0', padding);
        builder.append(digits.substr(0, groups[i] - padding));
        digits.remove_prefix(groups[i] - padding);
        if (i)
            builder.append(separator.string());
    }
    if (hasPoint)
        builder.append(point.string());
    for (size_t i = 0; i < fraction.size(); i += 3) {
        builder.appendRepeated(spec.fractionSeparator, i && spec.fractionSeparator);
        builder.append(fraction.substr(i, 3));
    }
    builder.append(text);
    builder.appendRepeated(spec.fill, spec.align == '<' ? margin : spec.align == '^' ? margin - margin / 2 : 0);
    return true;
}

bool formatStr(StrBuilder& builder, JSValue value, const Str& text)
{
    if (!text.size())
        return builder.appendStr(value);
    FormatSpec spec { 's', '<' };
    TRY(spec.parse(value, text, "s"));
    if (spec.sign || spec.flags || spec.align == '=')
        return valueError("%s not allowed in string format specifier", spec.sign == ' ' ? "Space" : spec.sign ? "Sign" : spec.flags & NoNegativeZero ? "Negative zero coercion (z)" : spec.flags ? "Alternate form (#)" : "'=' alignment");
    appendPadded(builder, value, spec.width, spec.precision, spec.align, spec.fill);
    return true;
}

bool formatInt(StrBuilder& builder, JSValue value, const Str& text)
{
    if (!text.size())
        return builder.appendStr(value);
    FormatSpec spec { 'd' };
    TRY(spec.parse(value, text, "bcdoxXneEfFgG%"));
    if (isOneOf(spec.type, "eEfFgG%"))
        return formatFloat(builder, TRY(toFloat(value)), text);
    if (spec.precision >= 0 || (spec.flags & NoNegativeZero))
        return valueError("%s not allowed in integer format specifier", spec.precision >= 0 ? "Precision" : "Negative zero coercion (z)");
    if (spec.type == 'c') {
        if (spec.sign || spec.flags)
            return valueError("%s not allowed with integer format specifier 'c'", spec.sign ? "Sign" : "Alternate form (#)");
        if (!isValidIndex(TRY(toInt64(value)), maxCodePoint + 1))
            return overflowError("%%c arg not in range(0x110000)");
        appendPadded(builder, characterStr(clampToInt64(value)), spec.width, -1, spec.align == '=' ? '>' : spec.align, spec.fill);
        return true;
    }
    int base = spec.type == 'b' ? 2 : spec.type == 'o' ? 8 : spec.type == 'x' ? 16 : 10;
    Str digits = TRY(spec.type == 'X' ? percentFormatInt(value, spec.flags, -1, 'X') : intToStr(value, base, spec.flags));
    return appendNumber(builder, spec, asciiView(digits), spec.flags && isOneOf(spec.type, "boxX") ? 2 : 0, true);
}

bool formatFloat(StrBuilder& builder, JSValue value, const Str& text)
{
    if (!text.size())
        return builder.appendStr(value);
    FormatSpec spec;
    return spec.parse(value, text, { "eEfFgGn%", 9 }) && checkPrecision(spec.precision) && appendNumber(builder, spec, spec.print(floatValue(value), AddDotZero));
}

bool formatComplex(StrBuilder& builder, JSValue value, const Str& text)
{
    if (!text.size())
        return builder.appendStr(value);
    FormatSpec spec;
    TRY(spec.parse(value, text, { "eEfFgGn", 8 }) && checkPrecision(spec.precision));
    if (spec.fill == '0' || spec.align == '=')
        return valueError("%s is not allowed in complex format specifier", spec.fill == '0' ? "Zero padding" : "'=' alignment flag");
    Complex z = as<PyComplex>(value)->value();
    bool showsReal = spec.type || z.real() || std::signbit(z.real());
    ssize width = std::exchange(spec.width, -1);
    StrBuilder body;
    body.appendRepeated('(', showsReal && !spec.type);
    if (showsReal) {
        TRY(appendNumber(body, spec, spec.print(z.real(), 0)));
        spec.sign = '+';
    }
    TRY(appendNumber(body, spec, spec.print(z.imag(), 0)));
    body.append(showsReal && !spec.type ? "j)" : "j");
    appendPadded(builder, TRY(body.finish()), width, -1, spec.align, spec.fill);
    return true;
}

// str.format()

struct Cursor {
    bool atEnd() const { return position >= end; }
    char32_t next() { return text[position++]; }
    Cursor takeUntil(std::string_view stops)
    {
        ssize start = position;
        while (!atEnd() && !isOneOf(text[position], stops))
            ++position;
        return { text, start, position };
    }
    JSString* string() const { return text.substring(position, end); }
    JSValue indexOrString() const
    {
        ssize stop = position;
        ssize index = TRY(parseInteger(text, stop, end));
        return index >= 0 && stop == end ? pyInt(index) : string();
    }
    const Str& text;
    ssize position;
    ssize end;
};

struct Markup {
    bool parse(Cursor& input)
    {
        literalStart = input.position;
        literalEnd = input.takeUntil("{}").end;
        if (input.atEnd())
            return true;
        char32_t c = input.next();
        if (!input.atEnd() && input.text[input.position] == c) {
            literalEnd = input.position++;
            return true;
        }
        if (c == '}' || input.atEnd())
            return valueError("Single '%c' encountered in format string", c);
        hasField = true;
        nameStart = input.position;
        while (!input.atEnd() && !isOneOf(c = input.next(), "}:!")) {
            if (c == '{')
                return valueError("unexpected '{' in field name");
            if (c == '[')
                input.takeUntil("]");
        }
        nameEnd = input.position - 1;
        if (c != '!' && c != ':')
            return c == '}' || valueError("expected '}' before end of string");
        if (c == '!') {
            if (input.atEnd())
                return valueError("end of string while looking for conversion specifier");
            conversion = input.next();
            if (!input.atEnd() && (c = input.next()) != ':')
                return c == '}' || valueError("expected ':' after conversion specifier");
        }
        specStart = input.position;
        for (int depth = 1; depth; depth += (c == '{') - (c == '}')) {
            if (input.atEnd())
                return valueError("unmatched '{' in format spec");
            specHasFields |= (c = input.next()) == '{';
        }
        specEnd = input.position - 1;
        return true;
    }
    ssize literalStart, literalEnd, nameStart, nameEnd, specStart { 0 }, specEnd { 0 };
    char32_t conversion { 0 };
    bool hasField { false };
    bool specHasFields { false };
};

static JSValue nextAccessor(Cursor& input, bool& isAttribute)
{
    char32_t c = input.next();
    if (c != '.' && c != '[')
        return valueError("Only '.' or '[' may follow ']' in format field specifier");
    Cursor name = input.takeUntil((isAttribute = c == '.') ? "[." : "]");
    if (!isAttribute && input.atEnd())
        return valueError("Missing ']' in format string");
    input.position += !isAttribute;
    return name.atEnd() ? valueError("Empty attribute in format string") : isAttribute ? name.string() : name.indexOrString();
}

struct Formatter {
    JSValue field(Cursor name)
    {
        PoolMark mark;
        Cursor first = name.takeUntil("[.");
        JSValue key = first.atEnd() ? pyInt(nextIndex++) : TRY(first.indexOrString());
        JSValue object;
        if (key.isString())
            object = TRY(keywords ? getItem(keywords, key) : keyError(key));
        else {
            if (usesAutomaticNumbers.value_or(first.atEnd()) != first.atEnd())
                return valueError(first.atEnd() ? "cannot switch from manual field specification to automatic field numbering" : "cannot switch from automatic field numbering to manual field specification");
            usesAutomaticNumbers = first.atEnd();
            if (!args)
                return valueError("Format string contains positional fields");
            if (!(object = args->get(clampToInt64(key))))
                return indexError("Replacement index %S out of range for positional args tuple", key);
        }
        for (bool isAttribute; !name.atEnd();) {
            key = TRY(nextAccessor(name, isAttribute));
            object = mark.returning(TRY(isAttribute ? getAttr(object, key) : !key.isString() && isSequence(object) ? sequenceItem(object, clampToInt64(key)) : getItem(object, key)));
        }
        return object;
    }

    JSValue build(Cursor input, int depth)
    {
        if (depth <= 0)
            return valueError("Max string recursion exceeded");
        StrBuilder builder;
        Held<> last;
        for (PoolMark mark; !input.atEnd(); mark.finish()) {
            Markup markup;
            TRY(markup.parse(input));
            builder.append(input.text, markup.literalStart, markup.literalEnd);
            if (!markup.hasField)
                continue;
            JSValue object = TRY(field({ input.text, markup.nameStart, markup.nameEnd }));
            if (char32_t c = markup.conversion)
                object = mark.returning(TRY(c == 'r' ? reprObject(object) : c == 's' ? strObject(object) : c == 'a' ? ascii(object) : valueError("Unknown conversion specifier %U", shown(c, 127))));
            Cursor spec { input.text, markup.specStart, markup.specEnd };
            JSValue piece = TRY(formatObject(object, TRY(markup.specHasFields ? asStr(TRY(build(spec, depth - 1))) : spec.string())));
            last = input.atEnd() && builder.isEmpty() ? piece : JSValue(), builder.append(asStr(piece));
        }
        return originalIfSame(builder.finishOrReuse(), last);
    }

    const Args* args;
    JSValue keywords;
    std::optional<bool> usesAutomaticNumbers { };
    ssize nextIndex { 0 };
};

JSValue formatMethod(JSValue self, const Args* args, JSValue keywords)
{
    Str text(self);
    JSValue result = Formatter { args, keywords }.build({ text, 0, text.size() }, 2);
    return text.find('{') < 0 ? originalIfSame(result, self) : result;
}

static JSValue advance(PyIndexIterator* self, const auto& function)
{
    Str text(self->sequence.get());
    Cursor input { text, self->index, text.size() };
    JSValue result = input.atEnd() ? JSValue() : function(input);
    self->index = input.position;
    return result;
}

PY_TYPE(formatteriterator, "formatteriterator", PyIndexIterator, object)
SLOT(formatteriterator, tp_iternext)(PyIndexIterator* self)
{
    return advance(self, [](Cursor& input) -> JSValue {
        Markup markup;
        TRY(markup.parse(input));
        JSString* literal = input.text.substring(markup.literalStart, markup.literalEnd);
        if (!markup.hasField)
            return tupleOf(literal, None, None, None);
        return tupleOf(literal, input.text.substring(markup.nameStart, markup.nameEnd), input.text.substring(markup.specStart, markup.specEnd), markup.conversion ? characterStr(markup.conversion) : None);
    });
}

PY_TYPE(fieldnameiterator, "fieldnameiterator", PyIndexIterator, object)
SLOT(fieldnameiterator, tp_iternext)(PyIndexIterator* self)
{
    return advance(self, [](Cursor& input) -> JSValue {
        bool isAttribute;
        JSValue key = TRY(nextAccessor(input, isAttribute));
        return tupleOf(pyBool(isAttribute), key);
    });
}

PY_MODULE(string, "_string")(PyModule*) { return true; }
DEF(string, formatter_parser)(JSValue text) { return isStr(text) ? PyIndexIterator::create(TYPE(formatteriterator), text) : typeError("expected str, got %s", text); }
DEF(string, formatter_field_name_split)(JSValue value)
{
    if (!isStr(value))
        return typeError("expected str, got %s", value);
    Str text(value);
    Cursor first = Cursor { text, 0, text.size() }.takeUntil("[.");
    return tupleOf(TRY(first.indexOrString()), PyIndexIterator::create(TYPE(fieldnameiterator), value, first.end));
}

#include "PyFormat.inc"

} // namespace JSC::Py
