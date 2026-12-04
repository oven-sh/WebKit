#include "config.h"
#include "PyParser.h"

#include "PyInlines.h"
#include "PyLexer.h"
#include <wtf/SetForScope.h>

#undef TRY_OR
#define TRY_OR TRY_KEEPING_OR

namespace JSC::Py::AST {
namespace {

using enum Context;
using enum BoolOperator;
using enum Operator;
using enum UnaryOperator;
using enum CompareOperator;

using expr_ty = Expr*;
using alias_ty = Alias*;
using stmt_ty = Stmt*;
using arg_ty = Arg*;
using arguments_ty = Arguments*;
using pattern_ty = Pattern*;
using keyword_ty = Keyword*;
using comprehension_ty = Comprehension*;
using excepthandler_ty = Handler*;
using type_param_ty = TypeParam*;

struct Memo {
    Memo* next;
    void* node;
    unsigned mark;
    uint8_t rule;
};

struct Token : RawToken {
    T type;
    uint32_t memoized { 0 };
    Memo* memo { nullptr };
    Expr* node { nullptr }; // Of a NAME or a NUMBER.
};

struct TokenSet {
    uint64_t low;
    uint64_t high;
    ALWAYS_INLINE constexpr bool contains(T type) const
    {
        unsigned bit = static_cast<unsigned>(type);
        return ((bit < 64 ? low : high) >> (bit & 63)) & 1;
    }
};

struct Any {
    Any() = default;
    explicit Any(void* pointer) : pointer(pointer) { }
    explicit operator bool() const { return pointer; }
    template<typename U> operator U*() const { return static_cast<U*>(pointer); }
    template<typename U> operator Seq<U>() const { return static_cast<SeqData*>(pointer); }
    void* pointer;
};

struct CmpopExprPair { CompareOperator op; Expr* expr; };
struct KeyValuePair { Expr* key; Expr* value; };
struct KeyPatternPair { Expr* key; Pattern* pattern; };
struct NameDefaultPair { Arg* arg; Expr* value; };
struct SlashWithDefault { SeqData* plainNames; SeqData* namesWithDefaults; };
struct StarEtc { Arg* vararg; SeqData* kwonlyargs; Arg* kwarg; };
struct AugOperator { Operator kind; };
struct KeywordOrStarred { void* element; bool isKeyword; };
struct ResultTokenWithMetadata { Expr* result; JSString* metadata; };

constexpr int currentPosition = -5;

struct Parser {
    Parser(Arena& arena, Lexer& lexer, StartRule startRule, int flags, int featureVersion)
        : arena(arena)
        , lexer(lexer)
        , startRule(startRule)
        , flags(flags)
        , featureVersion(featureVersion)
        , stackLimit(std::max(static_cast<uint8_t*>(vm().softStackLimit()), static_cast<uint8_t*>(currentStackPointer()) - maxStackUsage))
    {
    }

    static constexpr size_t maxStackUsage = (ASAN_ENABLED ? 4 : 1) * MB;

    Arena& arena;
    Lexer& lexer;
    StartRule startRule;
    int flags;
    int featureVersion;
    uint8_t* stackLimit;
    Vector<T> types;
    Vector<Token*> tokens;
    Vector<TypeIgnoreBase*> typeIgnores;
    unsigned mark { 0 };
    bool failed { false };
    bool callInvalidRules { false };
    bool useFastRules { false };
    bool parsingStarted { false };
    Token* knownErrorToken { nullptr };
    Location lastStatement { };
    Name dummyName { };
    std::array<JSString*, 512> recentIdentifiers { };

    bool hasError() { return Py::hasError(); }
    std::nullptr_t fail()
    {
        failed = true;
        return nullptr;
    }

    bool fillToken();
    ALWAYS_INLINE bool ensureNextToken() { return mark != types.size() || fillToken(); }
    ALWAYS_INLINE bool nextIsIn(TokenSet set) { return ensureNextToken() && set.contains(types[mark]); }
    ALWAYS_INLINE bool nextIs(T type) { return ensureNextToken() && types[mark] == type; }
    ALWAYS_INLINE Token* expect(T type) { return nextIs(type) ? tokens[mark++] : nullptr; }
    Token* expectForced(T, const char*);
    Expr* expectSoftKeyword(std::string_view word) { return nextIs(T::NAME) && tokens[mark]->text() == word ? nameToken() : nullptr; }
    Expr* softKeywordToken();
    Expr* nameToken();
    Expr* numberToken();
    JSString* identifier(std::string_view);

    Location locationFrom(unsigned start)
    {
        unsigned last = mark - 1;
        while (last && (types[last] == T::ENDMARKER || (types[last] >= T::NEWLINE && types[last] <= T::DEDENT)))
            --last;
        return { tokens[start]->lineno, tokens[start]->col_offset, tokens[last]->end_lineno, tokens[last]->end_col_offset };
    }

    bool isMemoized(uint8_t rule, void*& result)
    {
        if (!ensureNextToken())
            return true;
        Token* token = tokens[mark];
        if (!(token->memoized & (1u << rule)))
            return false;
        Memo* memo = token->memo;
        while (memo->rule != rule)
            memo = memo->next;
        mark = memo->mark;
        result = memo->node;
        return true;
    }
    Memo* insertMemo(unsigned at, uint8_t rule, void* node)
    {
        Token* token = tokens[at];
        token->memoized |= 1u << rule;
        return token->memo = arena.make(Memo { token->memo, node, mark, rule });
    }
    void* growLeftRecursion(uint8_t rule, void* (*raw)(Parser*))
    {
        void* result = nullptr;
        if (isMemoized(rule, result))
            return result;
        unsigned start = mark;
        Memo* memo = insertMemo(start, rule, nullptr);
        while (true) {
            mark = start;
            void* longer = raw(this);
            if (failed)
                return nullptr;
            if (!longer || mark <= memo->mark)
                break;
            memo->node = longer;
            memo->mark = mark;
        }
        mark = memo->mark;
        return memo->node;
    }

    bool alreadyRaised() { return failed && hasError(); }
    std::nullptr_t raiseAt(PyType*, int line, int column, int endLine, int endColumn, JSString* message);
    std::nullptr_t raiseAtToken(PyType*, bool useMark, JSString* message);
    NEVER_INLINE std::nullptr_t stackOverflow()
    {
        raise(ty().MemoryError, "Parser stack overflowed - Python source too complex to parse");
        return fail();
    }
    void raiseUnclosedParenthesis();
    void raiseLexerError();
    void raiseDecodeError(Expr* = nullptr);
    void lexRestLookingForErrors();
    void raiseGenericSyntaxError(Token* last);
    Root* run();
};

template<typename... Arguments>
NEVER_INLINE std::nullptr_t RAISE_ERROR_KNOWN_LOCATION(Parser* p, PyType* type, int line, int column, int endLine, int endColumn, const char* text, const Arguments&... arguments)
{
    if (p->alreadyRaised())
        return nullptr;
    clearError();
    return p->raiseAt(type, line, column + 1, endLine, endColumn == currentPosition ? endColumn : endColumn + 1, format(text, arguments...));
}

template<typename... Arguments>
NEVER_INLINE std::nullptr_t raiseError(Parser* p, PyType* type, bool useMark, const char* text, const Arguments&... arguments)
{
    if (p->alreadyRaised())
        return nullptr;
    clearError();
    return p->raiseAtToken(type, useMark, format(text, arguments...));
}

#define PyExc_SyntaxError ty().SyntaxError
#define PyErr_Occurred hasError
#define Py_None None
#define Py_True True
#define Py_False False
#define Py_Ellipsis ellipsis()
#define RAISE_SYNTAX_ERROR(...) raiseError(p, ty().SyntaxError, false, __VA_ARGS__)
#define RAISE_INDENTATION_ERROR(...) raiseError(p, ty().IndentationError, false, __VA_ARGS__)
#define RAISE_SYNTAX_ERROR_ON_NEXT_TOKEN(...) raiseError(p, ty().SyntaxError, true, __VA_ARGS__)
#define RAISE_SYNTAX_ERROR_KNOWN_RANGE(a, b, ...) RAISE_ERROR_KNOWN_LOCATION(p, ty().SyntaxError, (a)->lineno, (a)->col_offset, (b)->end_lineno, (b)->end_col_offset, __VA_ARGS__)
#define RAISE_SYNTAX_ERROR_KNOWN_LOCATION(a, ...) RAISE_SYNTAX_ERROR_KNOWN_RANGE(a, a, __VA_ARGS__)
#define RAISE_SYNTAX_ERROR_STARTING_FROM(a, ...) RAISE_ERROR_KNOWN_LOCATION(p, ty().SyntaxError, (a)->lineno, (a)->col_offset, currentPosition, currentPosition, __VA_ARGS__)
#define RAISE_SYNTAX_ERROR_INVALID_TARGET(type, e) raiseInvalidTarget(p, type, e)
#define CHECK(type, result) ((type)(result))
#define CHECK_NULL_ALLOWED(type, result) ((type)(result))
#define CHECK_VERSION(type, version, message, node) ((type)checkVersion(p, version, message, erase(node)))
#define EXTRA location, p->arena
#define PyPegen_first_item(seq, type) ((type)static_cast<SeqData*>(seq)->span().front())
#define PyPegen_last_item(seq, type) ((type)static_cast<SeqData*>(seq)->span().back())
#define asdl_seq_LEN(seq) (seq)->size
#define asdl_seq_GET(seq, i) (seq)->items()[i]
#define COLD_RULE [[gnu::cold]] NEVER_INLINE
#define LOOKAHEAD(expression) ({ unsigned saved = p->mark; bool matched = expression; p->mark = saved; matched; })
#define ENTER_RULE() do { \
        if (p->failed) [[unlikely]] \
            return nullptr; \
        if (static_cast<uint8_t*>(__builtin_frame_address(0)) < p->stackLimit) [[unlikely]] \
            return p->stackOverflow(); \
    } while (false)

inline void* erase(void* pointer) { return pointer; }


std::nullptr_t Parser::raiseAt(PyType* type, int line, int column, int endLine, int endColumn, JSString* message)
{
    failed = true;
    TRY(message);
    if (endLine == currentPosition)
        endLine = lexer.lineno;
    if (endColumn == currentPosition)
        endColumn = lexer.cur - lexer.lineStart;
    JSString* text = startRule == StartRule::File && !lexer.isStandardInput ? programText(lexer.filename, line, lexer.encoding.data()) : nullptr;
    if (!text && lexer.lineno <= line && lexer.inp > lexer.buf && !lexer.isStandardInput)
        text = TRY(decodeUTF8(bytesOf({ lexer.lineStart, lexer.inp }), "replace"));
    if (!text) {
        const char* begin = lexer.source;
        for (int i = 1; i < line; ++i) {
            const char* newline = strchr(begin, '\n');
            if (!newline || newline + 1 > lexer.inp)
                break;
            begin = newline + 1;
        }
        text = TRY(decodeUTF8(bytesOf({ begin, strcspn(begin, "\n") }), "replace"));
    }
    CString text8 = TRY(utf8(text));
    column = characterOffset(text8.span(), column);
    if (endColumn > 0)
        endColumn = characterOffset(text8.span(), endColumn);
    raiseObject(type, tupleOf(message, tupleOf(lexer.filename, jsNumber(line), jsNumber(column), text, jsNumber(endLine), jsNumber(endColumn))));
    return nullptr;
}

std::nullptr_t Parser::raiseAtToken(PyType* type, bool useMark, JSString* message)
{
    if (tokens.isEmpty())
        return raiseAt(type, 0, 0, 0, -1, message);
    if (useMark && !ensureNextToken())
        return nullptr;
    Token* token = knownErrorToken ? knownErrorToken : useMark ? tokens[mark] : tokens.last();
    int column = token->col_offset != -1 ? token->col_offset + 1 : lexer.cur == lexer.buf ? 0 : lexer.cur - lexer.lineStart;
    return raiseAt(type, token->lineno, column, token->end_lineno, token->end_col_offset == -1 ? -1 : token->end_col_offset + 1, message);
}

void Parser::raiseUnclosedParenthesis()
{
    int index = lexer.level - 1;
    RAISE_ERROR_KNOWN_LOCATION(this, ty().SyntaxError, lexer.parenLineStack[index], lexer.parenColumnStack[index], lexer.parenLineStack[index], -1, "'%c' was never closed", lexer.parenStack[index]);
}

void Parser::raiseLexerError()
{
    if (hasError())
        return;
    auto raiseOnLine = [&](PyType* type, int column, const char* message) { RAISE_ERROR_KNOWN_LOCATION(this, type, lexer.lineno, column, lexer.lineno, -1, message); };
    switch (lexer.done) {
    case Lexer::EndOfFile:
        if (lexer.level)
            return raiseUnclosedParenthesis();
        raiseError(this, ty().SyntaxError, false, "unexpected EOF while parsing");
        return;
    case Lexer::Dedent:
        raiseError(this, ty().IndentationError, false, "unindent does not match any outer indentation level");
        return;
    case Lexer::TabSpace:
        return raiseOnLine(ty().TabError, 0, "inconsistent use of tabs and spaces in indentation");
    case Lexer::TooDeep:
        return raiseOnLine(ty().IndentationError, 0, "too many levels of indentation");
    case Lexer::LineContinuation:
        return raiseOnLine(ty().SyntaxError, std::max<int>(lexer.cur - lexer.buf - 1, 0), "unexpected character after line continuation character");
    case Lexer::ColumnOverflow:
        overflowError("Parser column offset overflow - source line is too big");
        return;
    default:
        return raiseOnLine(ty().SyntaxError, 0, "unknown parsing error");
    }
}

void Parser::raiseDecodeError(Expr* at)
{
    const char* kind = errorMatches(ty().UnicodeError) ? "unicode error" : errorMatches(ty().ValueError) ? "value error" : nullptr;
    if (!kind)
        return;
    JSValue error = takeError();
    Parser* p = this;
    if (at)
        RAISE_SYNTAX_ERROR_KNOWN_LOCATION(at, "(%s) %S", kind, error);
    else
        RAISE_SYNTAX_ERROR("(%s) %S", kind, error);
}

void Parser::lexRestLookingForErrors()
{
    TRY_VOID(!lexer.prompter);
    JSValue original = takeError();
    int errorLine = (knownErrorToken ? knownErrorToken : tokens.last())->lineno;
    RawToken token;
    T type;
    do {
        type = lexer.next(token);
    } while (type != T::ERRORTOKEN && type != T::ENDMARKER);
    if (type == T::ERRORTOKEN && !hasError() && lexer.level && errorLine > lexer.parenLineStack[lexer.level - 1])
        raiseUnclosedParenthesis();
    if (!hasError() || lexer.insideFormatString()) {
        clearError();
        restoreError(original);
    }
}

void Parser::raiseGenericSyntaxError(Token* last)
{
    Parser* p = this;
    if (hasError()) {
        if (lexer.done == Lexer::OK && errorMatches(ty().SyntaxError))
            lexRestLookingForErrors();
    } else if (last->type == T::ERRORTOKEN && lexer.done == Lexer::EndOfFile)
        raiseLexerError();
    else if (last->type == T::INDENT || last->type == T::DEDENT)
        RAISE_INDENTATION_ERROR(last->type == T::INDENT ? "unexpected indent" : "unexpected unindent");
    else {
        RAISE_SYNTAX_ERROR_KNOWN_LOCATION(last, "invalid syntax");
        lexRestLookingForErrors();
    }
}

constexpr uint64_t packWord(std::string_view word)
{
    uint64_t result = 0;
    for (char c : word)
        result = result << 8 | static_cast<uint8_t>(c);
    return result;
}

T keywordOrName(std::string_view word)
{
    if (word.size() > 8 || word.size() < 2)
        return T::NAME;
    switch (packWord(word)) {
#define CASE(spelling, token) case packWord(spelling): return T::token;
    FOR_EACH_PY_KEYWORD(CASE)
#undef CASE
    }
    return T::NAME;
}

bool Parser::fillToken()
{
    Token* token = arena.make(Token { });
    T type = lexer.next(*token);
    for (; type == T::TYPE_IGNORE; type = lexer.next(*token))
        typeIgnores.append(makeTypeIgnore(lexer.lineno, arena.keep(decodeUTF8(bytesOf(token->text()), "replace")), arena));
    if (startRule == StartRule::Single && type == T::ENDMARKER && parsingStarted) {
        type = T::NEWLINE;
        parsingStarted = false;
        if (lexer.indent && !(flags & PyCF_DONT_IMPLY_DEDENT))
            lexer.pendingIndents = -std::exchange(lexer.indent, 0);
    } else
        parsingStarted = true;
    token->type = type == T::NAME ? keywordOrName(token->text()) : type;
    arena.keep(token->metadata);
    tokens.append(token);
    types.append(token->type);
    if (type != T::ERRORTOKEN) [[likely]]
        return true;
    if (lexer.done == Lexer::Decode)
        raiseDecodeError();
    else
        raiseLexerError();
    failed = true;
    return false;
}

Token* Parser::expectForced(T type, const char* spelling)
{
    if (failed || !ensureNextToken())
        return nullptr;
    Parser* p = this;
    if (types[mark] != type)
        return RAISE_SYNTAX_ERROR_KNOWN_LOCATION(tokens[mark], "expected '%s'", spelling);
    return tokens[mark++];
}

JSString* Parser::identifier(std::string_view text)
{
    auto characters = byteCast<Latin1Character>(std::span { text });
    unsigned hash = text.size();
    uint8_t bits = 0;
    for (uint8_t c : text) {
        hash = hash * 31 + c;
        bits |= c;
    }
    if (bits < 128) [[likely]] {
        JSString*& recent = recentIdentifiers[hash % recentIdentifiers.size()];
        if (!recent || !WTF::equal(recent->getValueImpl(), characters))
            recent = arena.keep(intern(characters));
        return recent;
    }
    JSString* result = intern(TRY(normalizeIdentifier(TRY(decodeUTF8(bytesOf(text))))));
    if (result == ID(None) || result == ID(True) || result == ID(False))
        return valueError("identifier field can't represent '%U' constant", result);
    return arena.keep(result);
}

Expr* Parser::nameToken()
{
    Token* token = expect(T::NAME);
    if (!token)
        return nullptr;
    if (!token->node) {
        JSString* name = identifier(token->text());
        if (!name)
            return fail();
        token->node = makeName(name, Load, *token, arena);
    }
    return token->node;
}

Expr* Parser::softKeywordToken()
{
#define TRY_KEYWORD(spelling) if (Expr* result = expectSoftKeyword(spelling)) return result;
    FOR_EACH_PY_SOFT_KEYWORD(TRY_KEYWORD)
#undef TRY_KEYWORD
    return nullptr;
}

JSValue parseNumber(std::string_view text)
{
    if (text.size() < 10 && std::ranges::all_of(text, isASCIIDigit<char>)) {
        int result = 0;
        for (char c : text)
            result = result * 10 + c - '0';
        return jsNumber(result);
    }
    std::string digits;
    std::ranges::remove_copy(text, std::back_inserter(digits), '_');
    bool hasRadix = digits.size() > 1 && digits[0] == '0' && strchr("xXoObB", digits[1]);
    if (hasRadix || digits.find_first_of(".eEjJ") == std::string::npos)
        return digits.find_first_not_of('0') == std::string::npos ? jsNumber(0) : intFromString(digits, 0);
    size_t parsed;
    double value = parseDouble(byteCast<Latin1Character>(std::span { digits }), parsed);
    if (toASCIILower(digits.back()) == 'j')
        return newComplex({ 0, value });
    return pyFloat(value);
}

Expr* Parser::numberToken()
{
    Token* token = expect(T::NUMBER);
    if (!token)
        return nullptr;
    if (token->node)
        return token->node;
    if (featureVersion < 6 && token->text().contains('_'))
        return raiseError(this, ty().SyntaxError, false, "Underscores in numeric literals are only supported in Python 3.6 and greater");
    JSValue value = parseNumber(token->text());
    if (!value) {
        if (errorMatches(ty().ValueError))
            RAISE_ERROR_KNOWN_LOCATION(this, ty().SyntaxError, token->lineno, -1, token->end_lineno, -1, "%S - Consider hexadecimal for huge integer literals to avoid decimal conversion limits.", takeError());
        return fail();
    }
    return token->node = makeConstant(arena.keep(value), nullptr, *token, arena);
}

// String literals.

bool warnInvalidEscape(Parser* p, const char* buffer, const char* escape, const char* end, Token* token)
{
    if (p->callInvalidRules)
        return true;
    char c = *escape;
    if (token->type != T::STRING && (c == '{' || c == '}'))
        return true;
    bool octal = c >= '4' && c <= '7';
    std::string_view sequence { escape, static_cast<size_t>(std::min<ssize>(octal ? 3 : 1, end - escape)) };
    const char* kind = octal ? "octal " : "";
    PyType* category = p->featureVersion >= 12 ? ty().SyntaxWarning : ty().DeprecationWarning;
    int line = token->lineno;
    int column = token->col_offset;
    for (; buffer < escape; ++buffer) {
        line += *buffer == '\n';
        column = *buffer == '\n' ? 0 : column + 1;
    }
    if (line == token->lineno) {
        for (char quote : token->text()) {
            if (quote != '\'' && quote != '"')
                break;
            column += quote == *token->start;
        }
    }
    if (p->lexer.warn(category, format("\"\\%s\" is an invalid %sescape sequence. Such sequences will not work in the future. Did you mean \"\\\\%s\"? A raw string is also an option.", sequence, kind, sequence), line))
        return true;
    if (swallow(category)) {
        p->knownErrorToken = token;
        RAISE_ERROR_KNOWN_LOCATION(p, ty().SyntaxError, line, column - 1, line, column + 1, "\"\\%s\" is an invalid %sescape sequence. Did you mean \"\\\\%s\"? A raw string is also an option.", sequence, kind, sequence);
    }
    return false;
}

JSString* decodeString(Parser* p, bool raw, std::string_view text, Token* token)
{
    if (raw || !text.contains('\\'))
        return decodeUTF8(bytesOf(text));
    std::string escaped;
    if (!charactersAreAllASCII(byteCast<Latin1Character>(std::span { text }))) {
        // Positions in error messages refer to this form.
        for (size_t i = 0; i < text.size();) {
            if (text[i] == '\\') {
                escaped += text[i++];
                if (i == text.size())
                    break;
                if (!isASCII(text[i]))
                    escaped += "u005c";
            }
            if (isASCII(text[i])) {
                escaped += text[i++];
                continue;
            }
            size_t begin = i;
            while (i < text.size() && !isASCII(text[i]))
                ++i;
            for (char32_t c : Str(TRY(decodeUTF8(bytesOf(text.substr(begin, i - begin)))))) {
                char buffer[11];
                snprintf(buffer, sizeof(buffer), "\\U%08x", static_cast<unsigned>(c));
                escaped += buffer;
            }
        }
        text = escaped;
    }
    size_t lastOther = text.find_last_not_of('\\');
    if ((text.size() - (lastOther + 1)) % 2) {
        escaped = std::string(text) + "u005c";
        text = escaped;
    }
    ssize invalid = -1;
    JSString* result = TRY(decodeUnicodeEscape(bytesOf(text), nullptr, nullptr, invalid));
    if (invalid >= 0)
        TRY(warnInvalidEscape(p, text.data(), text.data() + invalid, text.data() + text.size(), token));
    return result;
}

JSValue parseString(Parser* p, Token* token)
{
    std::string_view text = token->text();
    size_t prefixLength = text.find_first_of("'\"");
    bool raw = text.find_first_of("rR") < prefixLength;
    bool bytes = text.find_first_of("bB") < prefixLength;
    char quote = text[prefixLength];
    text = text.substr(prefixLength + 1, text.size() - prefixLength - 2);
    if (text.size() >= 4 && text[0] == quote && text[1] == quote)
        text = text.substr(2, text.size() - 4);
    if (!bytes)
        return decodeString(p, raw, text, token);
    if (!charactersAreAllASCII(byteCast<Latin1Character>(std::span { text }))) {
        RAISE_SYNTAX_ERROR_KNOWN_LOCATION(token, "bytes can only contain ASCII literal characters");
        return { };
    }
    if (raw || !text.contains('\\'))
        return newBytes(bytesOf(text));
    ssize invalid = -1;
    JSValue result = TRY(decodeBytesEscape(bytesOf(text), nullptr, invalid));
    if (invalid >= 0)
        TRY(warnInvalidEscape(p, text.data(), text.data() + invalid, text.data() + text.size(), token));
    return result;
}

// What the grammar's actions call.

Location span(const Location& first, const Location& last) { return { first.lineno, first.col_offset, last.end_lineno, last.end_col_offset }; }

template<typename Element> SeqData* mapSeq(Parser* p, SeqData* items, auto function)
{
    Seq<Element*> from = items;
    SeqData* result = p->arena.sequence(from.size());
    for (ssize i = 0; i < from.size(); ++i)
        result->items()[i] = std::bit_cast<void*>(function(from[i]));
    return result;
}

template<typename Pair, typename Field> SeqData* project(Parser* p, SeqData* pairs, Field Pair::* field)
{
    return mapSeq<Pair>(p, pairs, [&](Pair* pair) { return pair->*field; });
}

template<typename NodeType> NodeType* copyOf(Parser* p, Node* node) { return p->arena.make(NodeType(node->as<NodeType>())); }

template<typename... Ignored> Expr* dummyName(Parser* p, Ignored...) { return &p->dummyName; }
void* interactiveExit(Parser* p) { return p->lexer.hasNothingToRun = true, nullptr; }
bool tokensAreAdjacent(Token* a, Token* b) { return a->end_lineno == b->lineno && a->end_col_offset == b->col_offset; }
SeqData* singletonSeq(Parser* p, void* item) { return p->arena.sequence(std::span { &item, 1 }); }

SeqData* joinSequences(Parser* p, Seq<void*> a, Seq<void*> b)
{
    SeqData* result = p->arena.sequence(a.size() + b.size());
    std::ranges::copy(b, std::ranges::copy(a, result->items()).out);
    return result;
}

SeqData* seqInsertInFront(Parser* p, void* item, SeqData* rest) { return joinSequences(p, singletonSeq(p, item), rest); }
SeqData* seqAppendToEnd(Parser* p, SeqData* rest, void* item) { return joinSequences(p, rest, singletonSeq(p, item)); }

SeqData* seqFlatten(Parser* p, Seq<SeqData*> sequences)
{
    if (sequences.size() == 1)
        return sequences[0];
    Vector<void*, 32> items;
    for (SeqData* inner : sequences)
        items.append(inner->span());
    return p->arena.sequence(items.span());
}

void* checkVersion(Parser* p, int version, const char* feature, void* node)
{
    if (!node)
        return p->fail();
    if (p->featureVersion < version)
        return RAISE_SYNTAX_ERROR("%s only supported in Python 3.%i and greater", feature, version);
    return node;
}

JSCell* NEW_TYPE_COMMENT(Parser* p, Token* token) { return p->arena.keep(TRY_OR(return (p->failed = true, nullptr), decodeUTF8(bytesOf(TRY(token)->text())))); }
Arg* addTypeCommentToArg(Parser* p, Arg* arg, Token* comment) { return comment ? makeArg(arg->arg, arg->annotation, NEW_TYPE_COMMENT(p, comment), *arg, p->arena) : arg; }

Expr* joinNamesWithDot(Parser* p, Expr* a, Expr* b)
{
    return makeName(p->arena.keep(intern(TRY(format("%U.%U", a->as<Name>().id, b->as<Name>().id)))), Load, span(*a, *b), p->arena);
}

int seqCountDots(Seq<Token*> dots)
{
    int result = 0;
    for (Token* token : dots)
        result += token->type == T::ELLIPSIS ? 3 : 1;
    return result;
}

Alias* aliasForStar(Parser* p, const Location& location, Arena& arena) { return makeAlias(p->identifier("*"), nullptr, location, arena); }
SeqData* mapNamesToIds(Parser* p, SeqData* names) { return project(p, names, &Name::id); }
CmpopExprPair* cmpopExprPair(Parser* p, CompareOperator op, Expr* expr) { return p->arena.make(CmpopExprPair { op, expr }); }
SeqData* getCmpops(Parser* p, SeqData* pairs) { return project(p, pairs, &CmpopExprPair::op); }
SeqData* getExprs(Parser* p, SeqData* pairs) { return project(p, pairs, &CmpopExprPair::expr); }
KeyValuePair* keyValuePair(Parser* p, Expr* key, Expr* value) { return p->arena.make(KeyValuePair { key, value }); }
SeqData* getKeys(Parser* p, SeqData* pairs) { return project(p, pairs, &KeyValuePair::key); }
SeqData* getValues(Parser* p, SeqData* pairs) { return project(p, pairs, &KeyValuePair::value); }
KeyPatternPair* keyPatternPair(Parser* p, Expr* key, Pattern* pattern) { return p->arena.make(KeyPatternPair { key, pattern }); }
SeqData* getPatternKeys(Parser* p, SeqData* pairs) { return project(p, pairs, &KeyPatternPair::key); }
SeqData* getPatterns(Parser* p, SeqData* pairs) { return project(p, pairs, &KeyPatternPair::pattern); }
NameDefaultPair* nameDefaultPair(Parser* p, Arg* arg, Expr* value, Token* comment) { return p->arena.make(NameDefaultPair { addTypeCommentToArg(p, arg, comment), value }); }
SlashWithDefault* slashWithDefault(Parser* p, SeqData* plain, SeqData* withDefaults) { return p->arena.make(SlashWithDefault { plain, withDefaults }); }
StarEtc* starEtc(Parser* p, Arg* vararg, SeqData* kwonlyargs, Arg* kwarg) { return p->arena.make(StarEtc { vararg, kwonlyargs, kwarg }); }
AugOperator* augoperator(Parser* p, Operator kind) { return p->arena.make(AugOperator { kind }); }
KeywordOrStarred* keywordOrStarred(Parser* p, void* element, bool isKeyword) { return p->arena.make(KeywordOrStarred { element, isKeyword }); }
Root* makeModule(Parser* p, SeqData* body) { return makeModule(body, p->arena.sequence(p->typeIgnores.span()), p->arena); }
Arguments* emptyArguments(Parser* p) { return makeArguments(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, p->arena); }
Expr* getLastComprehensionItem(Comprehension* comprehension) { return comprehension->ifs.isEmpty() ? comprehension->iter : comprehension->ifs.last(); }

Expr* setExprContext(Parser* p, Expr* e, Context context)
{
    auto all = [&](Seq<Expr*> items) { return mapSeq<Expr>(p, items.data(), [&](Expr* item) { return setExprContext(p, item, context); }); };
    switch (e->kind) {
    case Kind::Name:
        return makeName(e->as<Name>().id, context, *e, p->arena);
    case Kind::Tuple:
        return makeTuple(all(e->as<Tuple>().elts), context, *e, p->arena);
    case Kind::List:
        return makeList(all(e->as<List>().elts), context, *e, p->arena);
    case Kind::Subscript:
        return makeSubscript(e->as<Subscript>().value, e->as<Subscript>().slice, context, *e, p->arena);
    case Kind::Attribute:
        return makeAttribute(e->as<Attribute>().value, e->as<Attribute>().attr, context, *e, p->arena);
    case Kind::Starred:
        return makeStarred(setExprContext(p, e->as<Starred>().value, context), context, *e, p->arena);
    default:
        return e;
    }
}

Arguments* makeArguments(Parser* p, SeqData* slashWithoutDefault, SlashWithDefault* slash, SeqData* plain, SeqData* withDefault, StarEtc* star)
{
    auto names = [&](SeqData* pairs) { return project(p, pairs, &NameDefaultPair::arg); };
    auto defaults = [&](SeqData* pairs) { return project(p, pairs, &NameDefaultPair::value); };
    StarEtc rest = star ? *star : StarEtc { };
    return makeArguments(slash ? joinSequences(p, slash->plainNames, names(slash->namesWithDefaults)) : slashWithoutDefault,
        joinSequences(p, plain, names(withDefault)), rest.vararg, names(rest.kwonlyargs), defaults(rest.kwonlyargs), rest.kwarg,
        slash ? joinSequences(p, defaults(slash->namesWithDefaults), defaults(withDefault)) : defaults(withDefault), p->arena);
}

template<typename Definition> Stmt* withDecorators(Parser* p, SeqData* decorators, Stmt* definition)
{
    TRY_OR(return definition, definition->is<Definition>()); // Rules for errors return a dummy.
    auto* result = copyOf<Definition>(p, definition);
    result->decorator_list = decorators;
    return result;
}

Stmt* classDefDecorators(Parser* p, SeqData* decorators, Stmt* definition) { return withDecorators<ClassDef>(p, decorators, definition); }
Stmt* functionDefDecorators(Parser* p, SeqData* decorators, Stmt* definition)
{
    return definition->is<FunctionDef>() ? withDecorators<FunctionDef>(p, decorators, definition) : withDecorators<AsyncFunctionDef>(p, decorators, definition);
}

SeqData* selectArguments(Parser* p, Seq<KeywordOrStarred*> arguments, bool keywords)
{
    Vector<void*, 8> selected;
    for (auto* argument : arguments) {
        if (argument->isKeyword == keywords)
            selected.append(argument->element);
    }
    return p->arena.sequence(selected.span());
}

SeqData* seqExtractStarredExprs(Parser* p, SeqData* arguments) { return selectArguments(p, arguments, false); }
SeqData* seqDeleteStarredExprs(Parser* p, SeqData* arguments) { return selectArguments(p, arguments, true); }

Expr* collectCallSeqs(Parser* p, SeqData* positional, SeqData* rest, const Location& location, Arena& arena)
{
    if (!rest)
        return makeCall(dummyName(p), positional, nullptr, location, arena);
    return makeCall(dummyName(p), joinSequences(p, positional, seqExtractStarredExprs(p, rest)), seqDeleteStarredExprs(p, rest), location, arena);
}

Expr* ensureImaginary(Parser* p, Expr* e)
{
    if (!e->is<Constant>() || !isComplex(e->as<Constant>().value))
        return RAISE_SYNTAX_ERROR_KNOWN_LOCATION(e, "imaginary number required in complex literal");
    return e;
}

Expr* ensureReal(Parser* p, Expr* e)
{
    if (!e->is<Constant>() || isComplex(e->as<Constant>().value))
        return RAISE_SYNTAX_ERROR_KNOWN_LOCATION(e, "real number required in complex literal");
    return e;
}

bool checkBarryAsFlufl(Parser* p, Token* token)
{
    if (!p->lexer.barryAsBDFL || token->text() == "<>")
        return false;
    RAISE_SYNTAX_ERROR("with Barry as BDFL, use '<>' instead of '!='");
    return true;
}

bool checkLegacyStmt(Parser*, Expr* e) { return e->is<Name>() && (e->as<Name>().id == ID(print) || e->as<Name>().id == ID(exec)); }

void* raiseErrorForMissingComma(Parser* p, Expr* a, Expr* b)
{
    if (checkLegacyStmt(p, a) || !p->tokens[p->mark - 1]->level)
        return nullptr;
    if (a->end_lineno > a->lineno)
        b = a;
    return RAISE_ERROR_KNOWN_LOCATION(p, ty().SyntaxError, a->end_lineno, a->col_offset, b->end_lineno, b->end_col_offset, "invalid syntax. Perhaps you forgot a comma?");
}

const char* getExprName(Expr* e)
{
    switch (e->kind) {
    case Kind::Attribute: return "attribute";
    case Kind::Subscript: return "subscript";
    case Kind::Starred: return "starred";
    case Kind::Name: return "name";
    case Kind::List: return "list";
    case Kind::Tuple: return "tuple";
    case Kind::Lambda: return "lambda";
    case Kind::Call: return "function call";
    case Kind::GeneratorExp: return "generator expression";
    case Kind::Yield:
    case Kind::YieldFrom: return "yield expression";
    case Kind::Await: return "await expression";
    case Kind::ListComp: return "list comprehension";
    case Kind::SetComp: return "set comprehension";
    case Kind::DictComp: return "dict comprehension";
    case Kind::Dict: return "dict literal";
    case Kind::Set: return "set display";
    case Kind::JoinedStr:
    case Kind::FormattedValue: return "f-string expression";
    case Kind::TemplateStr:
    case Kind::Interpolation: return "t-string expression";
    case Kind::Compare: return "comparison";
    case Kind::IfExp: return "conditional expression";
    case Kind::NamedExpr: return "named expression";
    case Kind::Constant: {
        JSValue value = e->as<Constant>().value;
        return value == None ? "None" : value == False ? "False" : value == True ? "True" : value == ellipsis() ? "ellipsis" : "literal";
    }
    default:
        return "expression";
    }
}

enum TargetsType { STAR_TARGETS, DEL_TARGETS, FOR_TARGETS };

Expr* invalidTarget(Expr* e, TargetsType type)
{
    if (!e)
        return nullptr;
    switch (e->kind) {
    case Kind::List:
    case Kind::Tuple:
        for (Expr* item : e->is<List>() ? e->as<List>().elts : e->as<Tuple>().elts) {
            if (Expr* result = invalidTarget(item, type))
                return result;
        }
        return nullptr;
    case Kind::Starred:
        return type == DEL_TARGETS ? e : invalidTarget(e->as<Starred>().value, type);
    case Kind::Compare:
        if (type != FOR_TARGETS)
            return e;
        return e->as<Compare>().ops[0] == In ? invalidTarget(e->as<Compare>().left, type) : nullptr;
    case Kind::Name:
    case Kind::Subscript:
    case Kind::Attribute:
        return nullptr;
    default:
        return e;
    }
}

void* raiseInvalidTarget(Parser* p, TargetsType type, Expr* e)
{
    Expr* target = invalidTarget(e, type);
    return target ? RAISE_SYNTAX_ERROR_KNOWN_LOCATION(target, type == DEL_TARGETS ? "cannot delete %s" : "cannot assign to %s", getExprName(target)) : nullptr;
}

void* argumentsParsingError(Parser* p, Expr* e)
{
    bool unpacks = std::ranges::any_of(e->as<Call>().keywords, [](Keyword* keyword) { return !keyword->arg; });
    return RAISE_SYNTAX_ERROR(unpacks ? "positional argument follows keyword argument unpacking" : "positional argument follows keyword argument");
}

void* nonparenGenexpInCall(Parser* p, Expr* call, Seq<Comprehension*> comprehensions)
{
    if (call->as<Call>().args.size() <= 1)
        return nullptr;
    return RAISE_SYNTAX_ERROR_KNOWN_RANGE(call->as<Call>().args.last(), getLastComprehensionItem(comprehensions.last()), "Generator expression must be parenthesized");
}

bool isEmptyString(Expr* e) { return e->is<Constant>() && e->as<Constant>().value.isString() && !asString(e->as<Constant>().value)->length(); }

Expr* concatenateConstants(Parser* p, std::span<Expr* const> parts, const Location& location)
{
    JSValue result;
    if (parts[0]->as<Constant>().value.isString()) {
        StrBuilder builder;
        for (Expr* part : parts)
            builder.append(asString(part->as<Constant>().value));
        result = TRY(builder.finish());
    } else {
        Vector<uint8_t> bytes;
        for (Expr* part : parts)
            bytes.append(asBytesObject(part->as<Constant>().value)->span());
        result = TRY(newBytes(bytes.span()));
    }
    return makeConstant(p->arena.keep(result), parts[0]->as<Constant>().prefix, location, p->arena);
}

SeqData* concatenateParts(Parser* p, Seq<Expr*> strings)
{
    Vector<Expr*, 16> flattened;
    for (Expr* e : strings) {
        if (e->is<JoinedStr>() || e->is<TemplateStr>()) {
            for (Expr* value : e->is<JoinedStr>() ? e->as<JoinedStr>().values : e->as<TemplateStr>().values)
                flattened.append(value);
        } else
            flattened.append(e);
    }
    Vector<Expr*, 16> values;
    for (size_t i = 0; i < flattened.size();) {
        Expr* e = flattened[i];
        size_t end = i + 1;
        while (e->is<Constant>() && end < flattened.size() && flattened[end]->is<Constant>())
            ++end;
        if (end - i > 1)
            e = TRY(concatenateConstants(p, flattened.subspan(i, end - i), span(*e, *flattened[end - 1])));
        if (!isEmptyString(e))
            values.append(e);
        i = end;
    }
    return p->arena.sequence(values.span());
}

Expr* concatenateTstrings(Parser* p, SeqData* strings, const Location& location, Arena& arena) { return makeTemplateStr(TRY(concatenateParts(p, strings)), location, arena); }

Expr* concatenateStrings(Parser* p, Seq<Expr*> strings, const Location& location, Arena& arena)
{
    bool formatted = false;
    bool text = false;
    bool bytes = false;
    for (Expr* e : strings)
        (!e->is<Constant>() ? formatted : e->as<Constant>().value.isString() ? text : bytes) = true;
    if ((text || formatted) && bytes)
        return RAISE_SYNTAX_ERROR("cannot mix bytes and nonbytes literals");
    if (formatted)
        return makeJoinedStr(TRY(concatenateParts(p, strings)), location, arena);
    return strings.size() == 1 ? strings[0] : concatenateConstants(p, { strings.begin(), strings.end() }, location);
}

ResultTokenWithMetadata* checkFstringConversion(Parser* p, Token* bang, Expr* conversion)
{
    if (bang->lineno != conversion->lineno || bang->end_col_offset != conversion->col_offset)
        return RAISE_SYNTAX_ERROR_KNOWN_RANGE(bang, conversion, "%c-string: conversion type must come right after the exclamation mark", p->lexer.stringPrefix());
    JSString* name = conversion->as<Name>().id;
    if (name != ID(s) && name != ID(r) && name != ID(a))
        return RAISE_SYNTAX_ERROR_KNOWN_LOCATION(conversion, "%c-string: invalid conversion character %R: expected 's', 'r', or 'a'", p->lexer.stringPrefix(), name);
    return p->arena.make(ResultTokenWithMetadata { conversion, bang->metadata });
}

ResultTokenWithMetadata* setupFullFormatSpec(Parser* p, Token* colon, Seq<Expr*> parts, const Location& location, Arena& arena)
{
    Vector<Expr*, 8> kept;
    for (Expr* part : parts) {
        if (!isEmptyString(part))
            kept.append(part);
    }
    SeqData* spec = arena.sequence(kept.span());
    bool isSimple = kept.isEmpty() || (kept.size() == 1 && kept[0]->is<Constant>());
    Expr* result = TRY(isSimple ? makeJoinedStr(spec, location, arena) : concatenateStrings(p, spec, location, arena));
    return arena.make(ResultTokenWithMetadata { result, colon->metadata });
}

SeqData* decodeFormatStringParts(Parser* p, Token* start, Seq<Expr*> parts, Token* end)
{
    bool raw = start->text().find_first_of("rR") != std::string_view::npos;
    Vector<Expr*, 16> values;
    for (Expr* part : parts) {
        if (auto* debug = part->tryAs<JoinedStr>()) {
            values.appendList({ debug->values[0], debug->values[1] });
            continue;
        }
        if (auto* constant = part->tryAs<Constant>(); constant && !raw && asString(constant->value)->getValueImpl()->find('\\') != notFound) {
            CString text = TRY(utf8(asString(constant->value)));
            JSString* decoded = decodeString(p, raw, { text.data(), text.length() }, end);
            if (!decoded) {
                p->raiseDecodeError(part);
                return nullptr;
            }
            part = makeConstant(p->arena.keep(decoded), nullptr, *part, p->arena);
        }
        if (!isEmptyString(part))
            values.append(part);
    }
    return p->arena.sequence(values.span());
}

Expr* templateStr(Parser* p, Token* a, SeqData* parts, Token* b) { return makeTemplateStr(TRY(decodeFormatStringParts(p, a, parts, b)), span(*a, *b), p->arena); }
Expr* joinedStr(Parser* p, Token* a, SeqData* parts, Token* b) { return makeJoinedStr(TRY(decodeFormatStringParts(p, a, parts, b)), span(*a, *b), p->arena); }
Expr* constantFromToken(Parser* p, Token* token) { return makeConstant(p->arena.keep(TRY(decodeUTF8(bytesOf(token->text())))), nullptr, *token, p->arena); }

Expr* decodedConstantFromToken(Parser* p, Token* token)
{
    return makeConstant(p->arena.keep(TRY(decodeString(p, p->lexer.modes.last().raw, token->text(), token))), nullptr, *token, p->arena);
}

Expr* constantFromString(Parser* p, Token* token)
{
    JSValue value = parseString(p, token);
    if (!value) {
        p->raiseDecodeError();
        return nullptr;
    }
    return makeConstant(p->arena.keep(value), *token->start == 'u' ? ID(u) : nullptr, *token, p->arena);
}

JSString* stripDebugSuffix(JSString* text)
{
    Str characters(text);
    ssize length = characters.size();
    while (length > 0) {
        bool hasNewline = false;
        for (; length > 0 && Unicode::isSpace(characters[length - 1]); --length)
            hasNewline |= characters[length - 1] == '\r' || characters[length - 1] == '\n';
        if (!hasNewline || !length || characters[length - 1] != '\\')
            break;
        --length;
    }
    return length && characters[length - 1] == '=' ? characters.substring(0, length - 1) : text;
}

Expr* replacementField(bool isTemplate, Expr* value, Token* debug, ResultTokenWithMetadata* conversion, ResultTokenWithMetadata* spec, Token* closingBrace, const Location& location, Arena& arena)
{
    int conversionCode = conversion ? Str(conversion->result->as<Name>().id)[0] : debug && !spec ? 'r' : -1;
    auto* next = conversion ? conversion : spec;
    JSString* text = next ? next->metadata : closingBrace->metadata;
    Expr* specNode = spec ? spec->result : nullptr;
    Expr* field = isTemplate ? makeInterpolation(value, arena.keep(debug ? stripDebugSuffix(text) : text), conversionCode, specNode, location, arena)
        : makeFormattedValue(value, conversionCode, specNode, location, arena);
    if (!debug)
        return field;
    int endLine = next ? next->result->lineno : location.end_lineno;
    int endColumn = next ? next->result->col_offset + !conversion : location.end_col_offset;
    if (!text)
        return valueError("field 'value' is required for Constant");
    std::array values { makeConstant(text, nullptr, { location.lineno, location.col_offset + 1, endLine, endColumn - 1 }, arena), field };
    return makeJoinedStr(arena.sequence(std::span<Expr*> { values }), { location.lineno, location.col_offset, endLine, endColumn }, arena);
}

#define interpolation(p, ...) replacementField(true, __VA_ARGS__)
#define formattedValue(p, ...) replacementField(false, __VA_ARGS__)

Stmt* checkedFromImport(Parser* p, Seq<Token*> dots, Expr* moduleName, Seq<Alias*> names, Expr* lazy, const Location& location, Arena& arena)
{
    JSString* module = moduleName->as<Name>().id;
    int level = seqCountDots(dots);
    if (!level && module == ID(__future__)) {
        if (lazy)
            return RAISE_SYNTAX_ERROR_KNOWN_LOCATION(lazy, "lazy from __future__ import is not allowed");
        for (Alias* alias : names)
            p->lexer.barryAsBDFL |= alias->name == ID(barry_as_FLUFL);
    } else if (level && !lazy && module == ID(lazy) && !p->callInvalidRules
        && (dots.last()->end_lineno != moduleName->lineno || dots.last()->end_col_offset != moduleName->col_offset)) {
        std::string prefix(level, '.');
        JSString* message = TRY(format("'from %s lazy import' is the same as 'from %slazy import'; did you mean 'lazy from %s import'?", prefix, prefix, prefix));
        if (!p->lexer.warn(ty().SyntaxWarning, message, moduleName->lineno)) {
            if (swallow(ty().SyntaxWarning))
                raiseSyntaxError(message, p->lexer.filename, moduleName->lineno, moduleName->col_offset + 1, moduleName->end_lineno, moduleName->end_col_offset + 1);
            return nullptr;
        }
    }
    return makeImportFrom(module, names, level, !!lazy, location, arena);
}

SeqData* registerStmts(Parser* p, Seq<Stmt*> statements)
{
    if (p->callInvalidRules && !statements.isEmpty() && p->lastStatement.lineno <= statements.last()->lineno)
        p->lastStatement = *statements.last();
    return statements.data();
}

#include "PyGrammarRules.h"

Root* Parser::run()
{
    auto* rule = startRule == StartRule::File ? file_rule : startRule == StartRule::Single ? interactive_rule : startRule == StartRule::Eval ? eval_rule : func_type_rule;
    if (void* result = rule(this)) {
        if (hasError())
            return nullptr;
        if (startRule == StartRule::Single) {
            const char* rest = lexer.cur;
            while (*(rest += strspn(rest, " \t\n\014")) == '#')
                rest += strcspn(rest, "\n");
            if (*rest)
                return raiseError(this, ty().SyntaxError, false, "multiple statements found while compiling a single statement");
        }
        return static_cast<Root*>(result);
    }
    if (useFastRules)
        return nullptr;
    if (flags & PyCF_ALLOW_INCOMPLETE_INPUT && (lexer.done == Lexer::EndOfFile || lexer.done == Lexer::EndInTripleQuote || lexer.done == Lexer::EndInSingleQuote)) {
        clearError();
        return raiseError(this, ty()._IncompleteInputError, false, "incomplete input");
    }
    if (hasError() && !errorMatches(ty().SyntaxError))
        return nullptr;
    Token* last = tokens.last();
    for (Token* token : tokens) {
        token->memo = nullptr;
        token->memoized = 0;
    }
    mark = 0;
    callInvalidRules = lexer.stopsPrompting = true;
    rule(this);
    raiseGenericSyntaxError(last);
    if (errorMatches(ty().SyntaxError)) {
        JSValue error = takeError();
        JSString* source = lexer.isFile && !lexer.isStandardInput ? nullptr : decode(bytesOf(lexer.source), lexer.encoding.data(), nullptr);
        clearError();
        setSyntaxErrorMetadata(error, tupleOf(jsNumber(lastStatement.lineno), jsNumber(lastStatement.col_offset), orNone(source)));
        restoreError(error);
    }
    return nullptr;
}

} // namespace
} // namespace JSC::Py::AST

namespace JSC::Py {

AST::Root* parse(AST::Arena& arena, std::span<const char> source, StartRule startRule, JSValue filename, int flags, int featureVersion, JSValue module)
{
    auto lexer = makeUnique<Lexer>();
    lexer->isFile = flags & PyCF_SOURCE_IS_FILE;
    lexer->isStandardInput = lexer->isFile && equalStrings(asStr(filename), "<stdin>");
    if (flags & PyCF_IGNORE_COOKIE)
        lexer->setUTF8Source(source, startRule == StartRule::File);
    else if (!lexer->setEncodedSource(source, startRule == StartRule::File)) {
        convertSourceDecodingError(filename);
        return nullptr;
    }
    lexer->filename = arena.keep(filename);
    lexer->module = arena.keep(module);
    lexer->typeComments = flags & PyCF_TYPE_COMMENTS;
    for (bool fast : { true, false }) {
        lexer->barryAsBDFL = flags & CO_FUTURE_BARRY_AS_BDFL;
        AST::Parser parser(arena, *lexer, startRule, flags, featureVersion);
        parser.useFastRules = fast;
        AST::Root* result = parser.run();
        if (result || !fast || (hasError() && !errorMatches(ty().SyntaxError)))
            return result;
        clearError();
        lexer->restart();
    }
    RELEASE_ASSERT_NOT_REACHED();
}

AST::Root* parseInteractively(AST::Arena& arena, const ScopedLambda<std::optional<std::string>(bool)>& readLine, JSValue filename, int flags, JSString*& source)
{
    auto lexer = makeUnique<Lexer>();
    lexer->setUTF8Source({ }, false);
    lexer->prompter = &readLine;
    lexer->isStandardInput = true;
    lexer->filename = filename;
    lexer->module = ID(__main__);
    lexer->barryAsBDFL = flags & CO_FUTURE_BARRY_AS_BDFL;
    AST::Root* result = AST::Parser(arena, *lexer, StartRule::Single, flags, 15).run();
    if (lexer->hasNothingToRun)
        clearError();
    return result && (source = decodeUTF8(bytesOf(lexer->source))) ? result : nullptr;
}

} // namespace JSC::Py
