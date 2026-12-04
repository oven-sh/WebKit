#pragma once

#include "PyAST.h"
#include "PyTokens.h"

namespace JSC::Py {

struct RawToken : AST::Location {
    const char* start { nullptr };
    const char* end { nullptr };
    JSString* metadata { nullptr };
    int level { 0 };
    std::string_view text() const { return { start, static_cast<size_t>(end - start) }; }
};

inline bool isStringLiteral(T type) { return type == T::STRING || type == T::FSTRING_MIDDLE || type == T::TSTRING_MIDDLE; }

// Works on NUL-terminated UTF-8. The owner keeps filename, module and readline alive.
struct Lexer {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Lexer);
    enum Status : uint8_t { OK, EndOfFile, Error, TabSpace, TooDeep, Dedent, Decode, EndInTripleQuote, EndInSingleQuote, LineContinuation, ColumnOverflow, PromptingStopped };
    static constexpr int maxIndent = 100;
    static constexpr int maxLevel = 200;
    static constexpr unsigned maxStringNesting = 150;
    static constexpr int maxExpressionNesting = 3;

    struct Mode {
        bool inString { false };
        bool isTemplate { false };
        bool raw { false };
        bool inDebug { false };
        bool inFormatSpec { false };
        char quote { 0 };
        int quoteSize { 0 };
        int curlyDepth { 0 };
        int expressionStartDepth { 0 };
        int firstLine { 0 };
        const char* start { nullptr };
        const char* multiLineStart { nullptr };
        const char* lastExpressionStart { nullptr };
    };

    Lexer() { modes.append(Mode { }); }
    void setUTF8Source(std::span<const char>, bool execInput);
    bool setEncodedSource(std::span<const char>, bool execInput);
    void setReadline(JSValue, const char* encodingOrNull);
    void restart();

    T next(RawToken&);

    bool insideFormatString() const { return modes.size() > 1; }
    char stringPrefix() const { return modes.last().isTemplate ? 't' : 'f'; }

    Vector<char> input;
    const char* source { nullptr };
    const char* sourceEnd { nullptr };
    const char* buf { nullptr };
    const char* cur { nullptr };
    const char* inp { nullptr };
    const char* start { nullptr };
    const char* lineStart { nullptr };
    const char* multiLineStart { nullptr };
    Status done { OK };
    bool atLineStart { true };
    bool decodingErred { false };
    bool typeComments { false };
    bool extraTokens { false };
    bool commentNewline { false };
    bool implicitNewline { false };
    bool barryAsBDFL { false };
    bool isFile { false };
    bool isStandardInput { false };
    bool stopsPrompting { false };
    bool hasNothingToRun { false };
    bool checksLines { false }; // For what is not UTF-8.
    int lastLineForCoding { 2 };
    int indent { 0 };
    int pendingIndents { 0 };
    int lineno { 0 };
    int firstLineno { 0 };
    int startingColumn { -1 };
    int column { -1 };
    int level { 0 };
    unsigned warningsIssued { 0 };
    unsigned warningsToSkip { 0 };
    bool warningIsError { false }; // The one after those.
    int indentStack[maxIndent] { };
    int altIndentStack[maxIndent] { };
    char parenStack[maxLevel];
    int parenLineStack[maxLevel];
    int parenColumnStack[maxLevel];
    Vector<Mode, 4> modes;
    CString encoding;
    JSValue filename;
    JSValue module;
    JSValue readline;
    const ScopedLambda<std::optional<std::string>(bool isFirst)>* prompter { nullptr };
    Vector<Vector<char>> formerInputs; // Tokens point into them.

    bool warn(PyType* category, JSString* message, int line);

private:
    int nextChar()
    {
        if (cur != inp) [[likely]] {
            ++column;
            return static_cast<uint8_t>(*cur++);
        }
        return nextCharSlow();
    }
    void backUp(int c)
    {
        if (c != EOF) {
            --cur;
            --column;
        }
    }
    int nextCharSlow();
    bool underflowString();
    bool underflowReadline();
    bool underflowPrompting();
    void rebase(const char* oldBase);
    void failDecoding();
    bool ensureUTF8(const char*, const char* end, int line);
    void translateNewlines(std::span<const char>, bool execInput);
    bool checkCodingSpec(const char* line, ssize size, bool& keepLooking, bool& needsDecoding);

    T normalMode(RawToken&);
    T formatStringMode(RawToken&);
    T number(RawToken&, int c);
    T string(RawToken&, int quote);
    T formatStringStart(RawToken&, int quote);
    T make(RawToken&, T, const char* tokenStart = nullptr, const char* tokenEnd = nullptr);
    T makeCurrent(RawToken& token, T type) { return make(token, type, start, cur); }
    T fail(RawToken&, Status);
    T syntaxErrorInRange(int column, int endColumn, JSString* message);
    template<typename... Arguments> T syntaxError(const char* text, const Arguments&... arguments) { return syntaxErrorInRange(-1, -1, format(text, arguments...)); }
    bool recordExpressionText(RawToken&);
    bool lookahead(const char*);
    bool verifyEndOfNumber(int c, const char* kind);
    bool verifyIdentifier();
    int decimalTail();
    bool continuationLine();
    bool enterExpression();
};

ssize characterOffset(std::span<const char> utf8Line, ssize byteOffset);
void convertSourceDecodingError(JSValue filename);

} // namespace JSC::Py
