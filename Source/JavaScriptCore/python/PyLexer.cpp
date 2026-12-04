#include "config.h"
#include "PyLexer.h"

#include "PyInlines.h"

#undef TRY_OR
#define TRY_OR TRY_KEEPING_OR

namespace JSC::Py {

static bool isIdentifierStartByte(int c) { return c >= 128 || (c >= 0 && (isASCIIAlpha(c) || c == '_')); }
static bool isIdentifierByte(int c) { return c >= 128 || (c >= 0 && (isASCIIAlphanumeric(c) || c == '_')); }
static bool isDigit(int c) { return c >= '0' && c <= '9'; }

ssize characterOffset(std::span<const char> line, ssize byteOffset)
{
    ssize size = line.size();
    ssize result = byteOffset > size;
    for (char c : line.first(std::min(byteOffset, size)))
        result += (c & 0xc0) != 0x80;
    return result;
}

void convertSourceDecodingError(JSValue filename)
{
    if (!errorMatches(ty().LookupError) && !errorMatches(ty().SyntaxError) && !errorMatches(ty().ValueError))
        return;
    JSValue error = takeError();
    if (isInstanceOf(error, ty().SyntaxError)) {
        if (setAttr(error, ID(filename), filename))
            restoreError(error);
        return;
    }
    if (JSString* message = str(error))
        raiseObject(ty().SyntaxError, tupleOf(message, tupleOf(filename, jsNumber(0), jsNumber(-1), None)));
}

void Lexer::translateNewlines(std::span<const char> text, bool execInput)
{
    Vector<char> result;
    result.reserveInitialCapacity(text.size() + 2);
    if (text.empty() || !memchr(text.data(), '\r', text.size()))
        result.append(text);
    else {
        for (size_t i = 0; i < text.size(); ++i) {
            result.append(text[i] == '\r' ? '\n' : text[i]);
            if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n')
                ++i;
        }
    }
    if (execInput && !result.isEmpty() && result.last() != '\n')
        result.append('\n');
    result.append('\0');
    input = WTF::move(result);
    source = buf = cur = inp = input.begin();
    sourceEnd = input.end() - 1;
}

void Lexer::setUTF8Source(std::span<const char> text, bool execInput)
{
    translateNewlines(text, execInput);
    encoding = "utf-8";
}

void Lexer::setReadline(JSValue function, const char* encodingOrNull)
{
    readline = function;
    encoding = encodingOrNull;
    input.reserveCapacity(1024);
    buf = cur = inp = input.begin();
}

void Lexer::restart()
{
    buf = cur = inp = source;
    start = lineStart = multiLineStart = nullptr;
    done = OK;
    atLineStart = true;
    decodingErred = false;
    indent = pendingIndents = lineno = firstLineno = level = 0;
    startingColumn = column = -1;
    modes.shrink(1);
    modes[0] = { };
    warningsToSkip = std::exchange(warningsIssued, 0);
}

static CString normalizedCoding(std::span<const char> name)
{
    std::string lowered;
    for (char c : name.first(std::min<size_t>(name.size(), 12)))
        lowered += c == '_' ? '-' : toASCIILower(c);
    if (lowered == "utf-8" || lowered.starts_with("utf-8-"))
        return "utf-8";
    for (std::string alias : { "latin-1", "iso-8859-1", "iso-latin-1" }) {
        if (lowered == alias || lowered.starts_with(alias + '-'))
            return "iso-8859-1";
    }
    return name;
}

static CString codingSpec(const char* s, ssize size)
{
    ssize i = 0;
    for (; i < size - 6 && s[i] != '#'; ++i) {
        if (s[i] != ' ' && s[i] != '\t' && s[i] != '\014')
            return { };
    }
    for (; i < size - 6; ++i) {
        const char* t = s + i;
        if (memcmp(t, "coding", 6) || (t[6] != ':' && t[6] != '='))
            continue;
        for (t += 7; *t == ' ' || *t == '\t';)
            ++t;
        const char* begin = t;
        while (isASCIIAlphanumeric(*t) || *t == '-' || *t == '_' || *t == '.')
            ++t;
        if (begin < t)
            return normalizedCoding({ begin, t });
    }
    return { };
}

CString findSourceEncoding(std::string_view source)
{
    std::string text(source.substr(0, 1024));
    size_t first = std::min(text.find('\n'), text.size());
    CString result = codingSpec(text.data(), first);
    if (size_t start = text.find_first_not_of(" \t\014"); result.isNull() && first < text.size() && strchr("#\r\n", text[start]))
        result = codingSpec(text.data() + first + 1, std::min(text.find('\n', first + 1), text.size()) - first - 1);
    return result;
}

bool Lexer::checkCodingSpec(const char* line, ssize size, bool& keepLooking, bool& needsDecoding)
{
    CString spec = codingSpec(line, size);
    if (spec.isNull()) {
        for (ssize i = 0; i < size && line[i] != '#' && line[i] != '\n' && line[i] != '\r'; ++i) {
            if (line[i] != ' ' && line[i] != '\t' && line[i] != '\014') {
                keepLooking = false;
                break;
            }
        }
        return true;
    }
    keepLooking = false;
    if (encoding.isNull()) {
        needsDecoding = strcmp(spec.data(), "utf-8");
        encoding = spec;
        return true;
    }
    if (encoding == spec)
        return true;
    lineStart = cur = line;
    syntaxErrorInRange(0, size, format("encoding problem: %s with BOM", spec.data()));
    return false;
}

bool Lexer::setEncodedSource(std::span<const char> text, bool execInput)
{
    translateNewlines(text, execInput);
    if (!strncmp(source, "\xEF\xBB\xBF", 3)) {
        source = buf = cur = inp = source + 3;
        encoding = "utf-8";
    }
    bool keepLooking = true;
    bool needsDecoding = false;
    if (const char* first = strchr(source, '\n')) {
        lineno = 1;
        TRY(checkCodingSpec(source, first - source, keepLooking, needsDecoding));
        lastLineForCoding = 1 + keepLooking;
        if (const char* second = strchr(first + 1, '\n'); second && keepLooking) {
            lineno = 2;
            TRY(checkCodingSpec(first + 1, second - first, keepLooking, needsDecoding));
        }
    }
    lineno = 0;
    if (!needsDecoding)
        return charactersAreAllASCII(byteCast<Latin1Character>(std::span { source, sourceEnd })) || (checksLines = isFile) || ensureUTF8(source, sourceEnd, 1);
    JSString* decoded = TRY(decode(asBytes(std::span { source, sourceEnd }), encoding.data(), nullptr));
    CString text8 = TRY(utf8(decoded));
    translateNewlines(text8.span(), execInput);
    return true;
}

static int validUTF8Length(const uint8_t* s)
{
    int expected;
    if (*s < 0x80)
        return 1;
    if (*s < 0xc2)
        return 0;
    if (*s < 0xe0)
        expected = 1;
    else if (*s < 0xf0) {
        if ((*s == 0xe0 && s[1] < 0xa0) || (*s == 0xed && s[1] >= 0xa0))
            return 0;
        expected = 2;
    } else if (*s < 0xf5) {
        if (s[1] < 0x90 ? *s == 0xf0 : *s == 0xf4)
            return 0;
        expected = 3;
    } else
        return 0;
    for (int i = 1; i <= expected; ++i) {
        if ((s[i] & 0xc0) != 0x80)
            return 0;
    }
    return expected + 1;
}

bool Lexer::ensureUTF8(const char* text, const char* end, int line)
{
    const char* begin = text;
    for (const char* c = text; c < end && *c;) {
        int length = validUTF8Length(reinterpret_cast<const uint8_t*>(c));
        if (!length) {
            lineno = line;
            lineStart = begin;
            cur = c;
            int offset = c - begin + 1;
            bool named = !!filename;
            syntaxErrorInRange(offset, offset, format("Non-UTF-8 code starting with '\\x%.2x'%s%S on line %i, but no encoding declared; see https://peps.python.org/pep-0263/ for details",
                static_cast<uint8_t>(*c), named ? " in file " : "", named ? filename : JSValue(emptyStr()), line));
            return false;
        }
        if (*c == '\n') {
            ++line;
            begin = c + 1;
        }
        c += length;
    }
    return true;
}

void Lexer::failDecoding()
{
    decodingErred = true;
    start = nullptr;
    done = Decode;
}

bool Lexer::underflowString()
{
    if (inp == sourceEnd) {
        if (isFile && !start && !insideFormatString() && lineno >= lastLineForCoding)
            buf = lineStart = cur;
        done = EndOfFile;
        return false;
    }
    const char* end = static_cast<const char*>(memchr(inp, '\n', sourceEnd - inp));
    if (!start)
        buf = cur;
    ++lineno;
    column = 0;
    inp = end ? end + 1 : sourceEnd;
    if (const char* first = lineno <= 2 ? source : cur; checksLines && lineno >= lastLineForCoding) [[unlikely]]
        return (encoding ? !!decodeUTF8(bytesOf({ first, strnlen(first, inp - first) })) : ensureUTF8(first, inp, lineno <= 2 ? 1 : lineno)) || (failDecoding(), false);
    return true;
}

void Lexer::rebase(const char* oldBase)
{
    auto rebase = [&](const char*& pointer) { pointer = pointer ? input.begin() + (pointer - oldBase) : nullptr; };
    for (auto* pointer : { &buf, &cur, &inp, &start, &lineStart, &multiLineStart })
        rebase(*pointer);
    for (auto& mode : modes) {
        for (auto* pointer : { &mode.start, &mode.multiLineStart, &mode.lastExpressionStart })
            rebase(*pointer);
    }
}

bool Lexer::underflowPrompting()
{
    if (inp != sourceEnd)
        return underflowString();
    if (stopsPrompting)
        return done = PromptingStopped;
    auto line = (*prompter)(!lineno);
    if (!line && errorMatches(ty().UnicodeError))
        return done = Decode, false;
    if (!line || line->empty())
        return done = line ? EndOfFile : Error, writeToStderr(STR("\n")), false;
    for (size_t i = 0; (i = line->find('\r', i)) != std::string::npos;)
        line->replace(i, 1 + !line->compare(i, 2, "\r\n"), "\n");
    if (size_t needed = input.size() + line->size(); needed > input.capacity()) {
        formerInputs.append(std::exchange(input, { }));
        input.reserveCapacity(needed * 2);
        input.appendVector(formerInputs.last());
        rebase(std::exchange(source, input.begin()));
    }
    input.insertSpan(input.size() - 1, std::span(line->c_str(), strlen(line->c_str())));
    sourceEnd = input.end() - 1;
    return underflowString();
}

bool Lexer::underflowReadline()
{
    if (!start && !insideFormatString())
        cur = inp = buf;
    auto readLine = [&] -> std::optional<CString> {
        JSValue line = call(readline);
        if (!line) {
            TRY(swallow(ty().StopIteration));
            return CString();
        }
        if (encoding.isNull())
            return isStr(line) ? utf8(line) : typeError("readline() returned a non-string object");
        if (!isBytes(line))
            return typeError("readline() returned a non-bytes object");
        return utf8(TRY(decode(asBytesObject(line)->span(), encoding.data(), "replace")));
    };
    auto line = readLine();
    if (!line) {
        failDecoding();
        return false;
    }
    if (!line->isNull())
        lineStart = cur;
    if (!line->length()) {
        done = EndOfFile;
        return false;
    }
    const char* oldBase = buf;
    input.shrink(inp - buf);
    input.append(line->span());
    implicitNewline = input.last() != '\n';
    if (implicitNewline)
        input.append('\n');
    input.append('\0');
    rebase(oldBase);
    inp = input.end() - 1;
    ++lineno;
    column = 0;
    return true;
}

int Lexer::nextCharSlow()
{
    if (done != OK)
        return EOF;
    if (!(readline ? underflowReadline() : prompter ? underflowPrompting() : underflowString())) {
        cur = inp;
        return EOF;
    }
    lineStart = cur;
    if (memchr(cur, 0, inp - cur)) {
        syntaxError("source code cannot contain null bytes");
        cur = inp;
        return EOF;
    }
    if (inp - cur >= std::numeric_limits<int>::max()) {
        done = ColumnOverflow;
        cur = inp;
        return EOF;
    }
    return nextChar();
}

T Lexer::syntaxErrorInRange(int first, int last, JSString* message)
{
    if (done == Error)
        return T::ERRORTOKEN;
    done = Error;
    if (!message)
        return T::ERRORTOKEN;
    auto convert = [&](int byteColumn) { return static_cast<int>(1 + characterOffset({ lineStart, static_cast<size_t>(byteColumn - 1) }, byteColumn - 1)); };
    if (first == -1)
        first = characterOffset({ lineStart, cur }, cur - lineStart);
    else if (first > 0)
        first = convert(first);
    if (last == -1)
        last = first;
    else if (last > 0)
        last = convert(last);
    if (JSString* text = decodeUTF8(asBytes(std::span { lineStart, strcspn(lineStart, "\n") }), "replace"))
        raiseObject(ty().SyntaxError, tupleOf(message, tupleOf(orNone(filename), jsNumber(lineno), jsNumber(first), text, jsNumber(lineno), jsNumber(last))));
    return T::ERRORTOKEN;
}

bool Lexer::warn(PyType* category, JSString* message, int line)
{
    if (warningsToSkip) {
        --warningsToSkip;
        return true;
    }
    if (std::exchange(warningIsError, false))
        return raiseObject(category, message);
    TRY_OR(return (warningIsError = errorMatches(category), false), warnExplicit(category, message, filename, line, module, { }));
    ++warningsIssued;
    return true;
}

T Lexer::make(RawToken& token, T type, const char* tokenStart, const char* tokenEnd)
{
    token.level = level;
    token.lineno = isStringLiteral(type) ? firstLineno : lineno;
    token.end_lineno = lineno;
    token.start = tokenStart;
    token.end = tokenEnd;
    token.col_offset = tokenStart ? startingColumn : -1;
    token.end_col_offset = tokenStart ? column : -1;
    return type;
}

T Lexer::fail(RawToken& token, Status status)
{
    done = status;
    cur = inp;
    return make(token, T::ERRORTOKEN);
}

bool Lexer::recordExpressionText(RawToken& token)
{
    Mode& mode = modes.last();
    if (!(mode.inDebug || mode.isTemplate) || token.metadata)
        return true;
    Vector<uint8_t, 64> text;
    char quote = 0;
    for (const char* c = mode.lastExpressionStart; c < start; ++c) {
        if (*c == '#' && !quote) {
            while (c < start && *c != '\n')
                ++c;
            if (c == start)
                break;
        } else if (*c == '\\' && c + 1 < start)
            text.append(*c++);
        else if (*c == '"' || *c == '\'')
            quote = !quote ? *c : quote == *c ? 0 : quote;
        text.append(*c);
    }
    token.metadata = decodeUTF8(text.span());
    return token.metadata;
}

bool Lexer::lookahead(const char* test)
{
    size_t length = strlen(test);
    return !strncmp(cur, test, length) && !isIdentifierByte(static_cast<uint8_t>(cur[length]));
}

bool Lexer::verifyEndOfNumber(int c, const char* kind)
{
    if (extraTokens || c >= 128 || !isIdentifierByte(c))
        return true;
    bool keywordFollows = (c == 'a' && lookahead("nd")) || (c == 'e' && lookahead("lse")) || (c == 'f' && lookahead("or"))
        || (c == 'i' && (*cur == 'f' || *cur == 'n' || *cur == 's')) || (c == 'o' && lookahead("r")) || (c == 'n' && lookahead("ot"));
    backUp(c);
    if (keywordFollows) {
        if (warn(ty().SyntaxWarning, format("invalid %s literal", kind), lineno)) {
            nextChar();
            return true;
        }
        if (!swallow(ty().SyntaxWarning)) {
            done = Error;
            return false;
        }
    }
    syntaxError("invalid %s literal", kind);
    return false;
}

bool Lexer::verifyIdentifier()
{
    if (extraTokens)
        return true;
    if (decodingErred)
        return false;
    for (const char* c = start; c < cur;) {
        auto* bytes = reinterpret_cast<const uint8_t*>(c);
        int length = validUTF8Length(bytes);
        if (!length) {
            decodeUTF8(asBytes(std::span { start, cur }));
            done = Decode;
            return false;
        }
        char32_t character = length == 1 ? bytes[0] : bytes[0] & (0xff >> (length + 1));
        for (int i = 1; i < length; ++i)
            character = character << 6 | (bytes[i] & 0x3f);
        bool valid = c == start ? character == '_' || Unicode::isXIDStart(character) : Unicode::isXIDContinue(character);
        c += length;
        if (valid)
            continue;
        cur = c;
        if (Unicode::isPrintable(character))
            syntaxError("invalid character '%c' (U+%04X)", character, character);
        else
            syntaxError("invalid non-printable character U+%04X", character);
        return false;
    }
    return true;
}

int Lexer::decimalTail()
{
    while (true) {
        int c;
        do {
            c = nextChar();
        } while (isDigit(c));
        if (c != '_')
            return c;
        c = nextChar();
        if (!isDigit(c)) {
            backUp(c);
            syntaxError("invalid decimal literal");
            return 0;
        }
    }
}

bool Lexer::continuationLine()
{
    int c = nextChar();
    if (c == '\r')
        c = nextChar();
    if (c != '\n') {
        done = LineContinuation;
        return false;
    }
    c = nextChar();
    if (c == EOF) {
        done = EndOfFile;
        cur = inp;
        return false;
    }
    backUp(c);
    return true;
}

// c is the first digit, or '.' when a digit has been consumed after it.
T Lexer::number(RawToken& token, int c)
{
    auto error = [&] { return make(token, T::ERRORTOKEN); };
    auto finish = [&](const char* kind) {
        if (!verifyEndOfNumber(c, kind))
            return error();
        backUp(c);
        return makeCurrent(token, T::NUMBER);
    };
    auto radix = [&](const char* kind, auto isValid) {
        c = nextChar();
        do {
            if (c == '_')
                c = nextChar();
            if (!isValid(c)) {
                if (isDigit(c))
                    break;
                backUp(c);
                return make(token, syntaxError("invalid %s literal", kind));
            }
            do {
                c = nextChar();
            } while (isValid(c));
        } while (c == '_');
        if (isDigit(c))
            return make(token, syntaxError("invalid digit '%c' in %s literal", c, kind));
        return finish(kind);
    };

    if (c == '.')
        backUp('0');
    else if (c == '0') {
        c = nextChar();
        if (c == 'x' || c == 'X')
            return radix("hexadecimal", [](int c) { return c >= 0 && isASCIIHexDigit(c); });
        if (c == 'o' || c == 'O')
            return radix("octal", [](int c) { return c >= '0' && c < '8'; });
        if (c == 'b' || c == 'B')
            return radix("binary", [](int c) { return c == '0' || c == '1'; });
        while (true) {
            if (c == '_') {
                c = nextChar();
                if (!isDigit(c)) {
                    backUp(c);
                    return make(token, syntaxError("invalid decimal literal"));
                }
            }
            if (c != '0')
                break;
            c = nextChar();
        }
        const char* zerosEnd = cur;
        if (isDigit(c)) {
            if (!(c = decimalTail()))
                return error();
            if (c != '.' && c != 'e' && c != 'E' && c != 'j' && c != 'J' && !extraTokens) {
                backUp(c);
                return make(token, syntaxErrorInRange(start + 1 - lineStart, zerosEnd - lineStart, format("leading zeros in decimal integer literals are not permitted; use an 0o prefix for octal integers")));
            }
        }
    } else if (!(c = decimalTail()))
        return error();

    if (c == '.') {
        c = nextChar();
        if (isDigit(c) && !(c = decimalTail()))
            return error();
    }
    if (c == 'e' || c == 'E') {
        int e = c;
        c = nextChar();
        if (c == '+' || c == '-') {
            c = nextChar();
            if (!isDigit(c)) {
                backUp(c);
                return make(token, syntaxError("invalid decimal literal"));
            }
        } else if (!isDigit(c)) {
            backUp(c);
            c = e;
            return finish("decimal");
        }
        if (!(c = decimalTail()))
            return error();
    }
    if (c == 'j' || c == 'J') {
        c = nextChar();
        return finish("imaginary");
    }
    return finish("decimal");
}

T Lexer::formatStringStart(RawToken& token, int quote)
{
    firstLineno = lineno;
    multiLineStart = lineStart;
    int quoteSize = 1;
    int second = nextChar();
    if (second == quote) {
        int third = nextChar();
        if (third == quote)
            quoteSize = 3;
        else
            backUp(third);
    }
    if (quoteSize == 1)
        backUp(second);
    if (modes.size() >= maxStringNesting)
        return makeCurrent(token, syntaxError("too many nested f-strings or t-strings"));
    char a = toASCIILower(start[0]);
    char b = toASCIILower(start[1]);
    modes.append(Mode { .inString = true, .isTemplate = a == 't' || b == 't', .raw = a == 'r' || b == 'r', .quote = static_cast<char>(quote), .quoteSize = quoteSize,
        .expressionStartDepth = -1, .firstLine = lineno, .start = start, .multiLineStart = lineStart });
    return makeCurrent(token, modes.last().isTemplate ? T::TSTRING_START : T::FSTRING_START);
}

T Lexer::string(RawToken& token, int quote)
{
    int quoteSize = 1;
    int endQuoteSize = 0;
    bool hasEscapedQuote = false;
    firstLineno = lineno;
    multiLineStart = lineStart;
    int c = nextChar();
    if (c == quote) {
        c = nextChar();
        if (c == quote)
            quoteSize = 3;
        else
            endQuoteSize = 1;
    }
    if (c != quote)
        backUp(c);
    while (endQuoteSize != quoteSize) {
        c = nextChar();
        if (c == EOF || (quoteSize == 1 && c == '\n')) {
            if (done == Error || done == Decode)
                return make(token, T::ERRORTOKEN);
            cur = start + 1;
            lineStart = multiLineStart;
            int detected = std::exchange(lineno, firstLineno);
            if (Mode& mode = modes.last(); insideFormatString() && mode.quote == quote && mode.quoteSize == quoteSize) {
                int openedAt = parenLineStack[level - mode.curlyDepth + mode.expressionStartDepth];
                if (openedAt != lineno)
                    return make(token, syntaxError("%c-string: expecting '}' to close '{' on line %d", stringPrefix(), openedAt));
                return make(token, syntaxError("%c-string: expecting '}'", stringPrefix()));
            }
            syntaxError(quoteSize == 3 ? "unterminated triple-quoted string literal (detected at line %d)"
                : hasEscapedQuote ? "unterminated string literal (detected at line %d); perhaps you escaped the end quote?"
                : "unterminated string literal (detected at line %d)", detected);
            if (c != '\n')
                done = quoteSize == 3 ? EndInTripleQuote : EndInSingleQuote;
            return make(token, T::ERRORTOKEN);
        }
        if (c == quote) {
            ++endQuoteSize;
            continue;
        }
        endQuoteSize = 0;
        if (c == '\\') {
            c = nextChar();
            hasEscapedQuote |= c == quote;
            if (c == '\r')
                nextChar();
        }
    }
    return makeCurrent(token, T::STRING);
}

T Lexer::normalMode(RawToken& token)
{
    int c;
    bool blankLine;
nextLine:
    start = nullptr;
    startingColumn = -1;
    blankLine = false;
    if (atLineStart) {
        atLineStart = false;
        int width = 0;
        int altWidth = 0;
        int continuedWidth = 0;
        while (true) {
            c = nextChar();
            if (c == ' ') {
                ++width;
                ++altWidth;
            } else if (c == '\t') {
                width = (width / 8 + 1) * 8;
                ++altWidth;
            } else if (c == '\014')
                width = altWidth = 0;
            else if (c == '\\') {
                continuedWidth = continuedWidth ? continuedWidth : width;
                if (!continuationLine())
                    return make(token, T::ERRORTOKEN);
            } else if (c == EOF && hasError())
                return make(token, T::ERRORTOKEN);
            else
                break;
        }
        backUp(c);
        blankLine = c == '#' || c == '\n' || c == '\r';
        if (blankLine && prompter && (lineno == 1 || (!width && c == '\n')))
            width = altWidth = blankLine = false;
        if (!blankLine && !level) {
            if (continuedWidth)
                width = altWidth = continuedWidth;
            if (width > indentStack[indent]) {
                if (indent + 1 >= maxIndent)
                    return fail(token, TooDeep);
                if (altWidth <= altIndentStack[indent])
                    return fail(token, TabSpace);
                ++pendingIndents;
                indentStack[++indent] = width;
                altIndentStack[indent] = altWidth;
            } else {
                for (; indent > 0 && width < indentStack[indent]; --indent)
                    --pendingIndents;
                if (width != indentStack[indent])
                    return fail(token, Dedent);
                if (altWidth != altIndentStack[indent])
                    return fail(token, TabSpace);
            }
        }
    }
    start = cur;
    startingColumn = column;
    if (pendingIndents < 0) {
        ++pendingIndents;
        return extraTokens ? make(token, T::DEDENT, cur, cur) : make(token, T::DEDENT);
    }
    if (pendingIndents > 0) {
        --pendingIndents;
        return extraTokens ? make(token, T::INDENT, buf, cur) : make(token, T::INDENT);
    }
    backUp(nextChar());

again:
    start = nullptr;
    do {
        c = nextChar();
    } while (c == ' ' || c == '\t' || c == '\014');
    start = cur - 1;
    startingColumn = column - 1;

    if (c == '#') {
        while (c != EOF && c != '\n' && c != '\r')
            c = nextChar();
        if (typeComments) {
            const char* p = start;
            const char* prefix = "# type: ";
            for (; *prefix && p < cur; ++prefix) {
                if (*prefix == ' ')
                    p += strspn(p, " \t");
                else if (*prefix == *p)
                    ++p;
                else
                    break;
            }
            if (!*prefix) {
                backUp(c);
                const char* ignoreEnd = p + 6;
                bool isIgnore = cur >= ignoreEnd && !memcmp(p, "ignore", 6) && !(cur > ignoreEnd && (!isASCII(*ignoreEnd) || isASCIIAlphanumeric(*ignoreEnd)));
                if (isIgnore) {
                    p = ignoreEnd;
                    if (blankLine) {
                        nextChar();
                        atLineStart = true;
                    }
                }
                startingColumn += p - start;
                return make(token, isIgnore ? T::TYPE_IGNORE : T::TYPE_COMMENT, p, cur);
            }
        }
        if (extraTokens) {
            backUp(c);
            commentNewline = blankLine;
            return makeCurrent(token, T::COMMENT);
        }
    }

    if (c == EOF)
        return make(token, (!level && done == EndOfFile) || done == PromptingStopped ? T::ENDMARKER : T::ERRORTOKEN);

    if (isIdentifierStartByte(c)) {
        static constexpr char prefixes[] = "ubrft";
        unsigned seen = 0;
        while (c > 0 && c < 128) {
            const char* found = strchr(prefixes, toASCIILower(c));
            if (!found || seen & (1 << (found - prefixes)))
                break;
            seen |= 1 << (found - prefixes);
            c = nextChar();
            if (c != '"' && c != '\'')
                continue;
            for (const char* pair : { "ub", "ur", "uf", "ut", "bf", "bt", "ft" }) {
                if (seen & (1 << (strchr(prefixes, pair[0]) - prefixes)) && seen & (1 << (strchr(prefixes, pair[1]) - prefixes)))
                    return make(token, syntaxErrorInRange(start + 1 - lineStart, cur - lineStart, format("'%c' and '%c' prefixes are incompatible", pair[0], pair[1])));
            }
            return seen & 0b11000 ? formatStringStart(token, c) : string(token, c);
        }
        int bits = 0;
        for (; isIdentifierByte(c); c = nextChar())
            bits |= c;
        backUp(c);
        if (bits >= 128 && !verifyIdentifier())
            return make(token, T::ERRORTOKEN);
        return makeCurrent(token, T::NAME);
    }

    if (c == '\r')
        c = nextChar();
    if (c == '\n') {
        atLineStart = true;
        if (extraTokens && (blankLine || level > 0 || commentNewline)) {
            commentNewline = false;
            return makeCurrent(token, T::NL);
        }
        if (blankLine || level > 0)
            goto nextLine;
        return make(token, T::NEWLINE, start, cur - 1);
    }

    if (c == '.') {
        c = nextChar();
        if (isDigit(c))
            return number(token, '.');
        if (c == '.') {
            c = nextChar();
            if (c == '.')
                return makeCurrent(token, T::ELLIPSIS);
            backUp(c);
            c = '.';
        }
        backUp(c);
        return makeCurrent(token, T::DOT);
    }
    if (isDigit(c))
        return number(token, c);
    if (c == '\'' || c == '"')
        return string(token, c);
    if (c == '\\') {
        if (!continuationLine())
            return make(token, T::ERRORTOKEN);
        goto again;
    }

    Mode& mode = modes.last();
    if ((c == ':' || c == '}' || c == '!') && insideFormatString() && mode.expressionStartDepth >= 0) {
        int cursor = mode.curlyDepth - 1;
        if ((!cursor || (cursor == 1 && (mode.inDebug || mode.inFormatSpec))) && !recordExpressionText(token))
            return make(token, T::ERRORTOKEN);
        if (c == ':' && cursor == mode.expressionStartDepth) {
            mode.inString = true;
            mode.inFormatSpec = true;
            return makeCurrent(token, T::COLON);
        }
    }

    int c2 = nextChar();
    if (T type = twoCharToken(c, c2); type != T::OP && (barryAsBDFL || c != '<' || c2 != '>')) {
        int c3 = nextChar();
        if (T longer = threeCharToken(c, c2, c3); longer != T::OP)
            return makeCurrent(token, longer);
        backUp(c3);
        return makeCurrent(token, type);
    }
    backUp(c2);

    switch (c) {
    case '(':
    case '[':
    case '{':
        if (level >= maxLevel)
            return make(token, syntaxError("too many nested parentheses"));
        parenStack[level] = c;
        parenLineStack[level] = lineno;
        parenColumnStack[level] = start - lineStart;
        ++level;
        if (insideFormatString())
            ++mode.curlyDepth;
        break;
    case ')':
    case ']':
    case '}':
        if (insideFormatString() && !mode.curlyDepth && c == '}')
            return make(token, syntaxError("%c-string: single '}' is not allowed", stringPrefix()));
        if (!extraTokens && !level)
            return make(token, syntaxError("unmatched '%c'", c));
        if (level > 0) {
            char opening = parenStack[--level];
            if (opening != (c == ')' ? '(' : c == ']' ? '[' : '{')) {
                if (insideFormatString() && opening == '{' && mode.curlyDepth - 1 == mode.expressionStartDepth)
                    return make(token, syntaxError("%c-string: unmatched '%c'", stringPrefix(), c));
                if (!extraTokens) {
                    if (parenLineStack[level] != lineno)
                        return make(token, syntaxError("closing parenthesis '%c' does not match opening parenthesis '%c' on line %d", c, opening, parenLineStack[level]));
                    return make(token, syntaxError("closing parenthesis '%c' does not match opening parenthesis '%c'", c, opening));
                }
            }
        }
        if (insideFormatString()) {
            if (--mode.curlyDepth < 0)
                return make(token, syntaxError("%c-string: unmatched '%c'", stringPrefix(), c));
            if (c == '}' && mode.curlyDepth == mode.expressionStartDepth) {
                --mode.expressionStartDepth;
                mode.inString = true;
                mode.inFormatSpec = false;
                mode.inDebug = false;
            }
        }
        break;
    case '=':
        if (mode.curlyDepth - mode.expressionStartDepth == 1)
            mode.inDebug = true;
        break;
    }
    if (!Unicode::isPrintable(c))
        return make(token, syntaxError("invalid non-printable character U+%04X", c));
    return makeCurrent(token, oneCharToken(c));
}

// The cursor is just past the '{', and ends up before it.
bool Lexer::enterExpression()
{
    Mode& mode = modes.last();
    mode.lastExpressionStart = cur;
    backUp('{');
    if (++mode.expressionStartDepth >= maxExpressionNesting) {
        syntaxError("%c-string: expressions nested too deeply", stringPrefix());
        return false;
    }
    mode.inString = false;
    return true;
}

T Lexer::formatStringMode(RawToken& token)
{
    Mode& mode = modes.last();
    T middle = mode.isTemplate ? T::TSTRING_MIDDLE : T::FSTRING_MIDDLE;
    start = cur;
    firstLineno = lineno;
    startingColumn = column;
    int first = nextChar();
    if (first == '{') {
        int peek = nextChar();
        backUp(peek);
        if (peek != '{')
            return enterExpression() ? normalMode(token) : make(token, T::ERRORTOKEN);
    }
    backUp(first);

    int quotes = 0;
    for (; quotes < mode.quoteSize; ++quotes) {
        int c = nextChar();
        if (c != mode.quote) {
            backUp(c);
            break;
        }
    }
    if (quotes == mode.quoteSize) {
        T end = mode.isTemplate ? T::TSTRING_END : T::FSTRING_END;
        modes.removeLast();
        return makeCurrent(token, end);
    }

    multiLineStart = lineStart;
    bool unicodeEscape = false;
    for (int endQuoteSize = 0; endQuoteSize != mode.quoteSize;) {
        int c = nextChar();
        if (done == Error || done == Decode)
            return make(token, T::ERRORTOKEN);
        bool inFormatSpec = mode.inFormatSpec && mode.expressionStartDepth >= 0;
        if (c == EOF || (mode.quoteSize == 1 && c == '\n')) {
            if (inFormatSpec && c == '\n')
                return make(token, syntaxError("%c-string: newlines are not allowed in format specifiers for single quoted %c-strings", stringPrefix(), stringPrefix()));
            cur = mode.start + 1;
            lineStart = mode.multiLineStart;
            int detected = std::exchange(lineno, mode.firstLine);
            if (mode.quoteSize == 1)
                return make(token, syntaxError("unterminated %c-string literal (detected at line %d)", stringPrefix(), detected));
            syntaxError("unterminated triple-quoted %c-string literal (detected at line %d)", stringPrefix(), detected);
            done = EndInTripleQuote;
            return make(token, T::ERRORTOKEN);
        }
        if (c == mode.quote) {
            ++endQuoteSize;
            continue;
        }
        endQuoteSize = 0;
        if (c == '{') {
            int peek = nextChar();
            if (peek == '{' && !inFormatSpec)
                return make(token, middle, start, cur - 1);
            backUp(peek);
            if (!enterExpression())
                return make(token, T::ERRORTOKEN);
            mode.inFormatSpec = false;
            return makeCurrent(token, middle);
        }
        if (c == '}') {
            if (unicodeEscape)
                return makeCurrent(token, middle);
            int peek = nextChar();
            if (peek == '}' && !inFormatSpec && !mode.curlyDepth)
                return make(token, middle, start, cur - 1);
            backUp(peek);
            backUp(c);
            mode.inString = false;
            mode.inFormatSpec = false;
            return makeCurrent(token, middle);
        }
        if (c != '\\')
            continue;
        int peek = nextChar();
        if (peek == '\r')
            peek = nextChar();
        if (peek == '{' || peek == '}') {
            if (!mode.raw && !warn(ty().SyntaxWarning, format("\"\\%c\" is an invalid escape sequence. Such sequences will not work in the future. Did you mean \"\\\\%c\"? A raw string is also an option.", peek, peek), lineno)) {
                if (swallow(ty().SyntaxWarning))
                    syntaxError("\"\\%c\" is an invalid escape sequence. Did you mean \"\\\\%c\"? A raw string is also an option.", peek, peek);
                return make(token, T::ERRORTOKEN);
            }
            backUp(peek);
        } else if (!mode.raw && peek == 'N') {
            peek = nextChar();
            if (peek == '{')
                unicodeEscape = true;
            else
                backUp(peek);
        }
    }
    for (int i = 0; i < mode.quoteSize; ++i)
        backUp(mode.quote);
    return makeCurrent(token, middle);
}

T Lexer::next(RawToken& token)
{
    T result = modes.last().inString ? formatStringMode(token) : normalMode(token);
    if (decodingErred) [[unlikely]] {
        done = Decode;
        return T::ERRORTOKEN;
    }
    return result;
}

} // namespace JSC::Py
