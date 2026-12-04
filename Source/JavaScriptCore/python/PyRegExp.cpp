#include "config.h"
#include "Py.h"

namespace JSC::Py {

namespace SRE {

using Code = uint32_t;
enum : Code {
    FAILURE, SUCCESS, ANY, ANY_ALL, ASSERT_, ASSERT_NOT, AT, BRANCH, CATEGORY, CHARSET, BIGCHARSET, GROUPREF, GROUPREF_EXISTS, IN, INFO, JUMP, LITERAL, MARK, MAX_UNTIL, MIN_UNTIL, NOT_LITERAL, NEGATE, RANGE, REPEAT,
    REPEAT_ONE, SUBPATTERN, MIN_REPEAT_ONE, ATOMIC_GROUP, POSSESSIVE_REPEAT, POSSESSIVE_REPEAT_ONE, GROUPREF_IGNORE, IN_IGNORE, LITERAL_IGNORE, NOT_LITERAL_IGNORE, GROUPREF_LOC_IGNORE, IN_LOC_IGNORE,
    LITERAL_LOC_IGNORE, NOT_LITERAL_LOC_IGNORE, GROUPREF_UNI_IGNORE, IN_UNI_IGNORE, LITERAL_UNI_IGNORE, NOT_LITERAL_UNI_IGNORE, RANGE_UNI_IGNORE,
};
enum : Code { AT_BEGINNING, AT_BEGINNING_LINE, AT_BEGINNING_STRING, AT_BOUNDARY, AT_NON_BOUNDARY, AT_END, AT_END_LINE, AT_END_STRING, AT_LOC_BOUNDARY, AT_LOC_NON_BOUNDARY, AT_UNI_BOUNDARY, AT_UNI_NON_BOUNDARY };
enum : Code { DIGIT, SPACE, WORD, LINEBREAK, LOC_WORD, UNI_DIGIT, UNI_SPACE, UNI_WORD, UNI_LINEBREAK }; // Each is followed by its negation.
enum : Code { INFO_PREFIX = 1, INFO_LITERAL = 2, INFO_CHARSET = 4 };
constexpr Code maxRepeat = UINT32_MAX;
constexpr ssize maxGroups = INT_MAX / 2;

static Code lowerInLocale(Code c) { return c < 256 ? tolower(c) : c; }
static Code upperInLocale(Code c) { return c < 256 ? toupper(c) : c; }
static Code lowerInUnicode(Code c) { return c < 128 ? toASCIILower<char32_t>(c) : Unicode::toLower(c); }
static bool hasKind(Code kind, char32_t c)
{
    switch (kind) {
    case DIGIT: return isASCIIDigit(c);
    case SPACE: return c <= ' ' && isSpaceByte(c);
    case WORD: return isASCIIAlphanumeric(c) || c == '_';
    case LINEBREAK: return c == '\n';
    case LOC_WORD: return c < 256 && (isalnum(c) || c == '_');
    case UNI_DIGIT: return c < 128 ? isASCIIDigit(c) : Unicode::decimalValue(c) >= 0;
    case UNI_SPACE: return Unicode::isSpace(c);
    case UNI_WORD: return c < 128 ? isASCIIAlphanumeric(c) || c == '_' : Unicode::isAlphanumeric(c);
    default: return Unicode::isLineBreak(c);
    }
}

static bool isInSet(const Code* set, auto... c)
{
    for (bool result = true;;) {
        switch (*set++) {
        case FAILURE:
            return !result;
        case LITERAL:
            if (((c == *set) || ...))
                return result;
            ++set;
            break;
        case CATEGORY:
            if (((hasKind(*set / 2, c) != (*set & 1)) || ...))
                return result;
            ++set;
            break;
        case CHARSET:
            if (((c < 256 && (set[c / 32] >> c % 32 & 1)) || ...))
                return result;
            set += 8;
            break;
        case RANGE_UNI_IGNORE:
            if (((Unicode::toUpper(c) >= set[0] && Unicode::toUpper(c) <= set[1]) || ...))
                return result;
            [[fallthrough]];
        case RANGE:
            if (((c >= set[0] && c <= set[1]) || ...))
                return result;
            set += 2;
            break;
        case NEGATE:
            result = !result;
            break;
        default:
            if (((c < 0x10000 && (set[65 + reinterpret_cast<const uint8_t*>(set + 1)[c >> 8] * 8 + c % 256 / 32] >> c % 32 & 1)) || ...))
                return result;
            set += 65 + *set * 8;
        }
    }
}

// The operations that match one character: the test of `c`, and the number of operands.
#define FOR_EACH_SIMPLE_OPERATION(macro) \
    macro(ANY, c != '\n', 0) macro(ANY_ALL, true, 0) macro(LITERAL, c == *code, 1) macro(NOT_LITERAL, c != *code, 1) macro(IN, isInSet(code + 1, c), *code) \
    macro(LITERAL_IGNORE, toASCIILower<char32_t>(c) == *code, 1) macro(NOT_LITERAL_IGNORE, toASCIILower<char32_t>(c) != *code, 1) macro(IN_IGNORE, isInSet(code + 1, toASCIILower<char32_t>(c)), *code) \
    macro(LITERAL_UNI_IGNORE, lowerInUnicode(c) == *code, 1) macro(NOT_LITERAL_UNI_IGNORE, lowerInUnicode(c) != *code, 1) macro(IN_UNI_IGNORE, isInSet(code + 1, lowerInUnicode(c)), *code) \
    macro(LITERAL_LOC_IGNORE, c == *code || lowerInLocale(c) == *code || upperInLocale(c) == *code, 1) macro(NOT_LITERAL_LOC_IGNORE, c != *code && lowerInLocale(c) != *code && upperInLocale(c) != *code, 1) \
    macro(IN_LOC_IGNORE, isInSet(code + 1, lowerInLocale(c), upperInLocale(c)), *code)

struct MatchState {
    bool hasGroup(ssize index) const { return index * 2 < lastMark && marks[index * 2] >= 0 && marks[index * 2 + 1] >= 0; }

    template<typename Character> bool isAt(const Character* text, ssize i, Code at)
    {
        switch (at) {
        case AT_BEGINNING: case AT_BEGINNING_STRING: return !i;
        case AT_BEGINNING_LINE: return !i || text[i - 1] == '\n';
        case AT_END: return i == end || (i + 1 == end && text[i] == '\n');
        case AT_END_LINE: return i == end || text[i] == '\n';
        case AT_END_STRING: return i == end;
        }
        Code kind = at < AT_END ? WORD : at < AT_UNI_BOUNDARY ? LOC_WORD : UNI_WORD;
        return ((i && hasKind(kind, text[i - 1])) != (i < end && hasKind(kind, text[i]))) == (at == AT_BOUNDARY || at == AT_LOC_BOUNDARY || at == AT_UNI_BOUNDARY);
    }

    template<typename Character> ssize count(const Character* text, ssize first, const Code* code, Code max)
    {
        ssize i = first, limit = max < end - i && max != maxRepeat ? i + max : end;
        switch (*code++) {
#define CASE(op, test, size) \
        case op: \
            for (; i < limit; ++i) { \
                if ([[maybe_unused]] Code c = text[i]; !(test)) \
                    break; \
            } \
            break;
        FOR_EACH_SIMPLE_OPERATION(CASE)
#undef CASE
        }
        return i - first;
    }

    struct Context {
        const void* continuation;
        const Code* code;
        ssize position;
        ssize count;
        ssize lastPosition;
        int repeat; // The index of the context of a REPEAT.
        int lastMark;
        int lastIndex;
        bool isTopLevel;
    };
    void saveMarks(Context& context, bool withValues)
    {
        context.lastMark = lastMark;
        context.lastIndex = lastIndex;
        if (withValues)
            savedMarks.append(marks.span().first(lastMark + 1));
    }
    void restoreMarks(Context& context, bool withValues)
    {
        lastMark = context.lastMark;
        lastIndex = context.lastIndex;
        if (withValues)
            memcpySpan(marks.mutableSpan(), savedMarks.span().last(lastMark + 1));
    }
    void discardMarks(Context& context, bool withValues)
    {
        if (withValues)
            savedMarks.shrink(savedMarks.size() - context.lastMark - 1);
    }

    template<typename Character> Truth match(const Character* text, const Code* code, bool isTopLevel)
    {
#define RETURN(value) do { result = value; goto leave; } while (false)
#define RECURSE(label, next, nextIsTopLevel) \
        context->code = code; \
        context->position = i; \
        code = next; \
        isTopLevel = nextIsTopLevel; \
        continuation = &&label; \
        goto enter; \
    label:
#define TRY_TAIL(label, next) \
        position = i; \
        RECURSE(label, next, context->isTopLevel) \
        if (result) \
            break; \
        restoreMarks(*context, repeat);
#define LOOP contexts[context->repeat]
        Context* context;
        const void* continuation = &&finish;
        bool result;
        ssize i;
        Code op;
        auto isRejected = [&] { return context->isTopLevel && ((mustMatchAll && i != end) || (mustAdvance && i == start)); };
        lastMark = lastIndex = -1;
        contexts.resize(1);
    enter:
        if (!(++steps & 0xfff) && !checkSignals())
            return { };
        if (!contexts.tryAppend(Context { .continuation = continuation, .isTopLevel = isTopLevel }))
            return memoryError();
        context = &contexts.last();
        i = position;
        while (true) {
            switch (op = *code++) {
#define CASE(op, test, size) \
            case op: \
                if (i >= end) \
                    RETURN(false); \
                if ([[maybe_unused]] Code c = text[i++]; !(test)) \
                    RETURN(false); \
                code += size; \
                break;
            FOR_EACH_SIMPLE_OPERATION(CASE)
#undef CASE
            case MARK:
                if (*code & 1)
                    lastIndex = *code / 2 + 1;
                while (lastMark < static_cast<int>(*code))
                    marks[++lastMark] = -1;
                marks[*code++] = i;
                break;
            case SUCCESS:
                if (isRejected())
                    RETURN(false);
                position = i;
                RETURN(true);
            case AT:
                if (!isAt(text, i, *code++))
                    RETURN(false);
                break;
            case INFO:
                if (code[2] && static_cast<size_t>(end - i) < code[2])
                    RETURN(false);
                [[fallthrough]];
            case JUMP:
                code += *code;
                break;
            case BRANCH:
                saveMarks(*context, repeat);
                for (result = false; *code; code += *code) {
                    if (code[1] == LITERAL ? i >= end || text[i] != code[2] : code[1] == IN && (i >= end || !isInSet(code + 3, Code { text[i] })))
                        continue;
                    TRY_TAIL(afterBranch, code + 1)
                }
                discardMarks(*context, repeat);
                goto leave;
            case REPEAT_ONE: case POSSESSIVE_REPEAT_ONE:
                if (code[1] > end - i || (context->count = count(text, i, code + 3, code[2])) < code[1])
                    RETURN(false);
                i += context->count;
                if (op == POSSESSIVE_REPEAT_ONE || context->count == code[1]) {
                    code += *code;
                    break;
                }
                saveMarks(*context, repeat);
                for (result = false; context->count >= code[1]; --i, --context->count) {
                    if (code[*code] == LITERAL && (i >= end || text[i] != code[*code + 1]))
                        continue;
                    TRY_TAIL(afterRepeatOne, code + *code)
                }
                discardMarks(*context, repeat);
                goto leave;
            case MIN_REPEAT_ONE:
                if (code[1] > end - i || (context->count = count(text, i, code + 3, code[1])) < code[1])
                    RETURN(false);
                i += context->count;
                saveMarks(*context, repeat);
                for (; code[2] == maxRepeat || context->count <= code[2]; ++i, ++context->count) {
                    TRY_TAIL(afterMinRepeatOne, code + *code)
                    if (!count(text, i, code + 3, 1))
                        break;
                }
                discardMarks(*context, repeat);
                goto leave;
            case REPEAT:
                context->count = context->lastPosition = -1;
                context->repeat = std::exchange(repeat, contexts.size() - 1);
                position = i;
                RECURSE(afterRepeat, code + *code, context->isTopLevel)
                repeat = context->repeat;
                goto leave;
            case MAX_UNTIL: case MIN_UNTIL:
                context->repeat = repeat;
                context->count = LOOP.count + 1;
                position = i;
                if (context->count < LOOP.code[1]) {
                    LOOP.count = context->count;
                    RECURSE(afterRequiredIteration, LOOP.code + 3, context->isTopLevel)
                } else if (op == MIN_UNTIL) {
                    repeat = LOOP.repeat;
                    saveMarks(*context, repeat);
                    RECURSE(afterLazyTail, code, context->isTopLevel)
                    if (!result)
                        restoreMarks(*context, repeat);
                    discardMarks(*context, std::exchange(repeat, context->repeat));
                    if (result || (context->count >= LOOP.code[2] && LOOP.code[2] != maxRepeat) || i == LOOP.lastPosition)
                        goto leave;
                    LOOP.count = context->count;
                    context->lastPosition = std::exchange(LOOP.lastPosition, position = i);
                    RECURSE(afterLazyIteration, LOOP.code + 3, context->isTopLevel)
                    LOOP.lastPosition = context->lastPosition;
                } else {
                    if ((context->count < LOOP.code[2] || LOOP.code[2] == maxRepeat) && i != LOOP.lastPosition) {
                        LOOP.count = context->count;
                        saveMarks(*context, true);
                        context->lastPosition = std::exchange(LOOP.lastPosition, i);
                        RECURSE(afterGreedyIteration, LOOP.code + 3, context->isTopLevel)
                        LOOP.lastPosition = context->lastPosition;
                        if (!result)
                            restoreMarks(*context, true);
                        discardMarks(*context, true);
                        if (result)
                            goto leave;
                        LOOP.count = context->count - 1;
                        position = i;
                    }
                    repeat = LOOP.repeat;
                    RECURSE(afterGreedyTail, code, context->isTopLevel)
                    repeat = context->repeat;
                    goto leave;
                }
                if (!result)
                    LOOP.count = context->count - 1;
                goto leave;
            case POSSESSIVE_REPEAT:
                context->repeat = std::exchange(repeat, contexts.size() - 1);
                position = i;
                for (context->count = 0; context->count < code[1]; ++context->count) {
                    RECURSE(afterRequiredPossessive, code + 3, false)
                    if (!result) {
                        repeat = context->repeat;
                        goto leave;
                    }
                }
                for (i = -1; (context->count < code[2] || code[2] == maxRepeat) && position != i; ++context->count) {
                    saveMarks(*context, true);
                    i = position;
                    RECURSE(afterOptionalPossessive, code + 3, false)
                    if (!result) {
                        restoreMarks(*context, true);
                        position = i;
                    }
                    discardMarks(*context, true);
                }
                repeat = context->repeat;
                code += *code + 1;
                i = position;
                break;
            case ATOMIC_GROUP:
                position = i;
                RECURSE(afterAtomicGroup, code + 1, false)
                if (!result)
                    goto leave;
                code += *code;
                i = position;
                break;
            case GROUPREF: case GROUPREF_IGNORE: case GROUPREF_UNI_IGNORE: case GROUPREF_LOC_IGNORE:
                if (!hasGroup(*code) || marks[*code * 2 + 1] < marks[*code * 2])
                    RETURN(false);
                for (ssize j = marks[*code * 2]; j < marks[*code * 2 + 1]; ++i, ++j) {
                    auto fold = [&](Code c) { return op == GROUPREF ? c : op == GROUPREF_IGNORE ? toASCIILower<char32_t>(c) : op == GROUPREF_UNI_IGNORE ? lowerInUnicode(c) : lowerInLocale(c); };
                    if (i >= end || fold(text[i]) != fold(text[j]))
                        RETURN(false);
                }
                ++code;
                break;
            case GROUPREF_EXISTS:
                code += hasGroup(*code) && marks[*code * 2 + 1] >= marks[*code * 2] ? 2 : code[1];
                break;
            case ASSERT_:
                if (i < code[1])
                    RETURN(false);
                position = i - code[1];
                RECURSE(afterAssert, code + 2, false)
                if (!result)
                    goto leave;
                code += *code;
                break;
            case ASSERT_NOT:
                if (i >= code[1]) {
                    position = i - code[1];
                    saveMarks(*context, repeat);
                    RECURSE(afterAssertNot, code + 2, false)
                    if (!result)
                        restoreMarks(*context, repeat);
                    discardMarks(*context, repeat);
                    if (result)
                        RETURN(false);
                }
                code += *code;
                break;
            default:
                RETURN(false);
            }
        }
    leave:
        continuation = context->continuation;
        contexts.removeLast();
        --context;
        code = context->code;
        i = context->position;
        goto* continuation;
    finish:
        return result;
#undef LOOP
#undef TRY_TAIL
#undef RECURSE
#undef RETURN
    }

    template<typename Character> Truth search(const Character* text, const Code* code)
    {
        const Code* info = *code == INFO ? std::exchange(code, code + 1 + code[1]) : nullptr;
        Code flags = info ? info[2] : 0;
        if (start > end || (info && end - start < info[3]))
            return false;
        if (ssize length = flags & INFO_PREFIX ? info[5] : 0) {
            const Code* prefix = info + 7;
            mustAdvance = false;
            lastMark = lastIndex = -1;
            for (ssize i = start, matched = 0; i < end; ++i) {
                if (!matched && (i = std::find(text + i, text + end, prefix[0]) - text) == end)
                    break;
                while (matched && text[i] != prefix[matched])
                    matched = prefix[length - 1 + matched];
                if (text[i] != prefix[matched] || ++matched < length)
                    continue;
                position = (start = i + 1 - length) + info[6];
                if ((flags & INFO_LITERAL) || TRY(match(text, code + 2 * info[6], false)))
                    return true;
                matched = prefix[length - 1 + matched];
            }
            return false;
        }
        if (flags & INFO_CHARSET) {
            for (mustAdvance = false; start < end; ++start) {
                if (isInSet(info + 5, Code { text[position = start] }) && TRY(match(text, code, false)))
                    return true;
            }
            return false;
        }
        ssize last = code[0] == AT && (code[1] == AT_BEGINNING || code[1] == AT_BEGINNING_STRING) ? start : info ? end - info[3] : end;
        for (; (position = start) <= last; ++start, mustAdvance = false) {
            if (TRY(match(text, code, true)))
                return true;
        }
        return false;
    }

    ssize start;
    ssize end;
    ssize position;
    bool mustAdvance { false };
    bool mustMatchAll { false };
    int lastMark;
    int lastIndex;
    int repeat { 0 };
    unsigned steps { 0 };
    Vector<ssize, 16, UnsafeVectorOverflow> marks;
    Vector<ssize, 32, UnsafeVectorOverflow> savedMarks;
    Vector<Context, 16, UnsafeVectorOverflow> contexts;
};

struct Validator {
    std::optional<Code> next() { return code < end ? std::optional(*code++) : std::nullopt; }
    bool skip(size_t count) { return count <= static_cast<size_t>(end - code) && (code += count); }
    const Code* target(int adjustment = 0) { return code < end && *code - adjustment <= end - code && ++code ? code + code[-1] - 1 - adjustment : nullptr; }
    bool set(const Code* setEnd)
    {
        for (SetForScope scope(end, TRY(setEnd) - 1); code < end;) {
            Code op = *code++;
            if (op == BIGCHARSET)
                TRY(skip(65) && std::ranges::max(asBytes(std::span(code - 64, code))) < code[-65] && skip(code[-65] * 8ULL));
            else
                TRY(op == NEGATE || (op == CATEGORY ? TRY(next()) < 18 : skip(op == LITERAL ? 1 : op == CHARSET ? 8 : op == RANGE || op == RANGE_UNI_IGNORE ? 2 : SIZE_MAX)));
        }
        return code + 1 == setEnd && *code++ == FAILURE;
    }
    bool sequence(const Code* sequenceEnd, bool mayEndWithJump = false)
    {
        TRY(code <= sequenceEnd && vm().isSafeToRecurseSoft());
        for (SetForScope scope(end, sequenceEnd); code < end;) {
            switch (Code op = *code++) {
            case SUCCESS: case FAILURE: case ANY: case ANY_ALL: break;
            case MARK: TRY(TRY(next()) < 2 * groups); break;
            case AT: TRY(TRY(next()) <= AT_UNI_NON_BOUNDARY); break;
            case LITERAL: case NOT_LITERAL: case LITERAL_IGNORE: case NOT_LITERAL_IGNORE: case LITERAL_UNI_IGNORE: case NOT_LITERAL_UNI_IGNORE: case LITERAL_LOC_IGNORE: case NOT_LITERAL_LOC_IGNORE: TRY(next()); break;
            case IN: case IN_IGNORE: case IN_UNI_IGNORE: case IN_LOC_IGNORE: TRY(set(target())); break;
            case GROUPREF: case GROUPREF_IGNORE: case GROUPREF_UNI_IGNORE: case GROUPREF_LOC_IGNORE: TRY(TRY(next()) < groups); break;
            case JUMP: return mayEndWithJump && code + 1 == end;
            case INFO: {
                const Code* after = TRY(target());
                Code flags = TRY(next());
                TRY(flags <= INFO_CHARSET && flags != INFO_LITERAL && skip(2));
                if (flags & INFO_PREFIX) {
                    Code length = TRY(next());
                    TRY(TRY(next()) <= std::min<ssize>(length, flags & INFO_LITERAL ? length : (end - after) / 2) && skip(length * 2ULL) && std::all_of(code - length, code, [&](Code overlap) { return overlap < length; }));
                }
                TRY(flags & INFO_CHARSET ? set(after) : code == after);
                break;
            }
            case BRANCH: {
                const Code* common = nullptr;
                for (const Code* after; (after = TRY(target())) >= code;) {
                    TRY(sequence(after - 2) && next() == JUMP && (after = target()) && (!common || common == after));
                    common = after;
                }
                TRY(code == common);
                break;
            }
            case REPEAT_ONE: case MIN_REPEAT_ONE: case POSSESSIVE_REPEAT_ONE: case REPEAT: case POSSESSIVE_REPEAT: case ATOMIC_GROUP: case ASSERT_: case ASSERT_NOT: {
                const Code* after = TRY(target());
                TRY(op == ATOMIC_GROUP || (op <= ASSERT_NOT ? skip(1) : skip(2) && code[-2] <= code[-1]));
                TRY(sequence(after - (op != REPEAT && op != POSSESSIVE_REPEAT)) && next() && (op == REPEAT ? code[-1] == MAX_UNTIL || code[-1] == MIN_UNTIL : code[-1] == SUCCESS));
                break;
            }
            case GROUPREF_EXISTS: {
                const Code* after = TRY(TRY(next()) < groups ? target(1) : nullptr);
                TRY(sequence(after, true) && (code == after || sequence(TRY(target()))));
                break;
            }
            default:
                return false;
            }
        }
        return true;
    }
    const Code* code;
    const Code* end;
    ssize groups;
};

} // namespace SRE

struct PyPattern : PyObject {
    PY_CELL(PyPattern, PyObject)
    PY_FIELDS(JSValue, pattern, PyDict*, groupIndex, PyTuple*, groupNames, PyBytes*, code)
    ssize groups;
    int flags;
};
struct PyMatch : PyObject {
    PY_CELL(PyMatch, PyObject)
    PY_FIELDS(JSValue, string, PyPattern*, pattern, PyTuple*, spans)
    ssize* marks() { return reinterpret_cast<ssize*>(this + 1); }
    JSValue group(ssize index, JSValue fallback = None);
    Size indexOf(JSValue group)
    {
        if (!hasIndex(group))
            group = pattern->groupIndex ? TRY(pattern->groupIndex->find(group)) : JSValue();
        ssize index = group && hasIndex(group) ? TRY(toSize(group, nullptr)) : -1;
        return isValidIndex(index, pattern->groups + 1) ? Size(index) : indexError("no such group");
    }
    ssize start;
    ssize end;
    int lastIndex;
};
struct PyRegExpScanner : PyObject {
    PY_CELL(PyRegExpScanner, PyObject)
    PY_FIELDS(Untraversed<JSValue>, string, PyPattern*, pattern, Untraversed<JSValue>, export_)
    ssize start;
    ssize end;
    ssize position;
    bool mustAdvance { false };
    bool isExecuting { false };
};
struct PyRegExpTemplate : PyObject {
    PY_CELL(PyRegExpTemplate, PyObject)
    PY_FIELDS(PyTuple*, parts) // Literals alternate with group numbers.
};
PY_TYPE(Pattern, "re.Pattern", PyPattern, object)
PY_TYPE(Match, "re.Match", PyMatch, object)
ONLY_WRITES(Match, Nothing, ALL)
ONLY_WRITES(Pattern, Nothing, ALL)
PY_TYPE(SRE_Scanner, "_sre.SRE_Scanner", PyRegExpScanner, object)
PY_TYPE(SRE_Template, "_sre.SRE_Template", PyRegExpTemplate, object)

struct Subject {
    bool acquire(JSValue value)
    {
        if (isStr(object = value))
            return !!(text = value);
        return bytes.acquire(value) || (clearError(), typeError("expected string or bytes-like object, got '%.200s'", value));
    }
    ssize size() const { return text ? text.size() : bytes.length; }
    JSValue slice(ssize start, ssize end) { return text ? text.substring(start, end) : end - start == bytes.length && isExactBytes(object) ? object : newBytes(bytes.span().subspan(start, end - start)); }
    JSValue object;
    Str text;
    Buffer bytes;
};

JSValue PyMatch::group(ssize index, JSValue fallback)
{
    Subject subject;
    return marks()[index * 2] < 0 ? fallback : subject.acquire(string) ? subject.slice(std::min(marks()[index * 2], subject.size()), std::min(marks()[index * 2 + 1], subject.size())) : JSValue();
}

struct Matcher : SRE::MatchState, Subject {
    bool initialize(PyPattern* givenPattern, JSValue string, ssize first = 0, ssize last = ssizeMax)
    {
        TRY(acquire(string));
        if (!isNone(givenPattern->pattern) && isStr(givenPattern->pattern) == !text)
            return typeError(text ? "cannot use a bytes pattern on a string-like object" : "cannot use a string pattern on a bytes-like object");
        pattern = givenPattern;
        marks.grow(pattern->groups * 2);
        position = start = initialStart = std::clamp<ssize>(first, 0, size());
        end = std::clamp<ssize>(last, 0, size());
        return true;
    }
    Truth run(bool searches)
    {
        auto* code = reinterpret_cast<const SRE::Code*>(pattern->code->data());
        auto with = [&](auto characters) { return searches ? search(characters.data(), code) : match(characters.data(), code, true); };
        bool result = TRY(text ? text.visit(with) : with(byteCast<Latin1Character>(bytes.span())));
        for (int i = 0; result && i < lastMark; i += 2)
            TRY(marks[i] <= marks[i + 1] || marks[i + 1] < 0 || systemError("The span of capturing group is wrong, please report a bug for the re module."));
        return result;
    }
    void advance() { mustAdvance = std::exchange(start, position) == position; }
    JSValue group(ssize index) { return hasGroup(index) ? slice(marks[index * 2], marks[index * 2 + 1]) : slice(0, 0); }
    PyMatch* newMatch()
    {
        auto* match = makeCell<PyMatch>(TYPE(Match)->instanceStructure(), sizeof(PyMatch) + (marks.size() + 2) * sizeof(ssize));
        match->string = object;
        match->pattern = pattern;
        match->start = initialStart;
        match->end = end;
        match->lastIndex = lastIndex;
        match->marks()[0] = start;
        match->marks()[1] = position;
        for (size_t i = 0; i < marks.size(); ++i)
            match->marks()[i + 2] = hasGroup(i / 2) ? marks[i] : -1;
        return match;
    }
    PyPattern* pattern;
    ssize initialStart;
};

static JSValue matchOnce(PyPattern* pattern, JSValue string, ssize start, ssize end, bool searches, bool mustMatchAll)
{
    Matcher matcher;
    matcher.mustMatchAll = mustMatchAll;
    TRY(matcher.initialize(pattern, string, start, end));
    return TRY(matcher.run(searches)) ? matcher.newMatch() : None;
}
DEF(Pattern, prefixmatch, "prefixmatch(string, pos=0, endpos=sys.maxsize)")(PyPattern* self, JSValue string, ssize start, ssize end) { return matchOnce(self, string, start, end, false, false); }
ALIAS(Pattern, match, Pattern, prefixmatch)
DEF(Pattern, fullmatch)(PyPattern* self, JSValue string, ssize start, ssize end) { return matchOnce(self, string, start, end, false, true); }
DEF(Pattern, search)(PyPattern* self, JSValue string, ssize start, ssize end) { return matchOnce(self, string, start, end, true, false); }
DEF(Pattern, findall)(PyPattern* self, JSValue string, ssize start, ssize end)
{
    Matcher matcher;
    PyList* result = newList();
    TRY(matcher.initialize(self, string, start, end));
    for (PoolMark mark; TRY(matcher.run(true)); matcher.advance(), mark.reset()) {
        PyTuple* groups = newTuple(self->groups > 1 ? self->groups : 0);
        for (ssize i = 0; i < groups->size(); ++i)
            groups->set(i, matcher.group(i));
        TRY(result->append(groups->size() ? groups : self->groups ? matcher.group(0) : matcher.slice(matcher.start, matcher.position)));
    }
    return result;
}
DEF(Pattern, scanner)(PyPattern* self, JSValue string, ssize start, ssize end)
{
    Matcher matcher;
    JSValue held = isStr(string) || isExactBytes(string) ? string : TRY_OR(return (clearError(), typeError("expected string or bytes-like object, got '%.200s'", string)), holdBuffer(string));
    TRY(matcher.initialize(self, held, start, end));
    auto* scanner = make<PyRegExpScanner>(TYPE(SRE_Scanner));
    scanner->string = string;
    scanner->pattern = self;
    scanner->export_ = held;
    scanner->position = scanner->start = matcher.start;
    scanner->end = matcher.end;
    return scanner;
}
DEF(Pattern, finditer)(PyPattern* self, JSValue string, ssize start, ssize end) { return newCallIterator(TRY(getAttr(TRY(Pattern_scanner(self, string, start, end)), ID(search))), None); }
DEF(Pattern, split)(PyPattern* self, JSValue string, ssize limit)
{
    Matcher matcher;
    PyList* result = newList();
    ssize last = 0, count = 0;
    for (TRY(matcher.initialize(self, string)); (!limit || count++ < limit) && TRY(matcher.run(true)); matcher.advance()) {
        TRY(result->append(matcher.slice(std::exchange(last, matcher.position), matcher.start)));
        for (ssize i = 0; i < self->groups; ++i)
            TRY(result->append(matcher.hasGroup(i) ? matcher.group(i) : None));
    }
    return result->append(matcher.slice(last, matcher.end)) ? result : nullptr;
}

static PyTuple* compileTemplate(PyPattern* pattern, JSValue source)
{
    JSValue function = TRY(STATE(importAttr(ID(re), ID(_compile_template))));
    JSValue result = call(function, pattern, source);
    if (!result && (isStr(source) ? !isExactStr(source) : hasBuffer(source) && !isExactBytes(source)) && swallow(ty().TypeError))
        result = call(function, pattern, isStr(source) ? JSValue(asStr(source)) : TRY(bytesFromObject(source)));
    return isExactly(TRY(result), TYPE(SRE_Template)) ? as<PyRegExpTemplate>(result)->parts.get() : runtimeError("the result of compiling a replacement string is %.200s", result);
}
static JSValue concatenate(PyList* pieces, bool areText) { return areText ? join(emptyStr(), pieces->span()) : callMethod(emptyBytes(), ID(join), pieces); }
static JSValue expand(PyTuple* parts, PyMatch* match)
{
    PyList* pieces = newList();
    for (ssize i = 0, mark = pool.size; i < parts->size(); ++i, drainPool(mark)) {
        if (JSValue piece = i & 1 ? TRY(match->group(TRY(match->indexOf(parts->at(i))))) : parts->at(i); !(i & 1) || !isNone(piece))
            pieces->append(piece);
    }
    return parts->size() == 1 ? parts->at(0) : concatenate(pieces, isStr(parts->at(0)));
}
static JSValue substitute(PyPattern* pattern, JSValue replacement, JSValue string, ssize limit, ssize& count)
{
    bool isFunction = isCallable(replacement);
    PyTuple* parts = nullptr;
    if (Subject literal; !isFunction && (!literal.acquire(replacement) || (literal.text ? literal.text.find('\\') >= 0 : textOf(literal.bytes.span()).contains('\\')))) {
        clearError();
        if ((parts = TRY(compileTemplate(pattern, replacement)))->size() == 1)
            replacement = std::exchange(parts, nullptr)->at(0);
    }
    Matcher matcher;
    PyList* pieces = newList();
    ssize last = 0;
    TRY(matcher.initialize(pattern, string));
    for (PoolMark mark; (!limit || count < limit) && TRY(matcher.run(true)); matcher.advance(), ++count, mark.reset()) {
        TRY(last >= matcher.start || pieces->append(matcher.slice(last, matcher.start)));
        JSValue piece = TRY(parts ? expand(parts, matcher.newMatch()) : isFunction ? call(replacement, matcher.newMatch()) : replacement);
        TRY(isNone(piece) || pieces->append(piece));
        last = matcher.position;
    }
    TRY(last >= matcher.end || pieces->append(matcher.slice(last, matcher.end)));
    return concatenate(pieces, !!matcher.text);
}
DEF(Pattern, sub)(PyPattern* self, JSValue replacement, JSValue string, ssize limit)
{
    ssize count = 0;
    return substitute(self, replacement, string, limit, count);
}
DEF(Pattern, subn)(PyPattern* self, JSValue replacement, JSValue string, ssize limit)
{
    ssize count = 0;
    JSValue result = TRY(substitute(self, replacement, string, limit, count));
    return tupleOf(result, pyInt(count));
}
DEF(Pattern, __copy__)(JSValue self) { return self; }
DEF(Pattern, __deepcopy__)(JSValue self, JSValue) { return self; }
SLOT(Pattern, tp_repr)(PyPattern* self)
{
    int flags = self->flags & ~(isStr(self->pattern) && !(self->flags & (4 | 256)) ? 32 : 0);
    StrBuilder names;
    for (int flag = 1; const char* name : { "IGNORECASE", "LOCALE", "MULTILINE", "DOTALL", "UNICODE", "VERBOSE", "DEBUG", "ASCII" }) {
        if (flags & (flag *= 2))
            names.appendFormat("%sre.%s", names.isEmpty() ? ", " : "|", name);
    }
    if (unsigned rest = flags & ~0x1fe)
        names.appendFormat("%s0x%x", names.isEmpty() ? ", " : "|", rest);
    return format("re.compile(%.200R%U)", self->pattern, names.finish());
}
SLOT(Pattern, tp_hash)(PyPattern* self) { return hash(tupleOf(self->pattern, self->code, pyInt(self->flags))); }
SLOT(Pattern, tp_richcompare)(PyPattern* self, JSValue value, CompareOp op)
{
    if ((op != EQ && op != NE) || !isExactly(value, TYPE(Pattern)))
        return NotImplemented;
    auto* other = as<PyPattern>(value);
    return pyBool((self->flags == other->flags && isStr(self->pattern) == isStr(other->pattern) && equalSpans(self->code->span(), other->code->span()) && TRY(equals(self->pattern, other->pattern))) == (op == EQ));
}
GETTER(Pattern, groupindex)(PyPattern* self) { return self->groupIndex ? newMappingProxy(self->groupIndex) : newDict(); }
MEMBER(Pattern, pattern, pattern)
MEMBER(Pattern, flags, flags)
MEMBER(Pattern, groups, groups)

SLOT(Match, mp_subscript)(PyMatch* self, JSValue group) { return self->group(TRY(self->indexOf(group))); }
DEF(Match, group, "(*groups)")(PyMatch* self, Values groups)
{
    if (groups.size() < 2)
        return groups.empty() ? self->group(0) : Match_mp_subscript(self, groups[0]);
    PyTuple* result = newTuple(groups.size());
    for (ssize i = 0; i < result->size(); ++i)
        result->set(i, TRY(Match_mp_subscript(self, groups[i])));
    return result;
}
DEF(Match, start)(PyMatch* self, JSValue group) { return pyInt(self->marks()[TRY(self->indexOf(group)) * 2]); }
DEF(Match, end)(PyMatch* self, JSValue group) { return pyInt(self->marks()[TRY(self->indexOf(group)) * 2 + 1]); }
DEF(Match, span)(PyMatch* self, JSValue group)
{
    ssize* marks = self->marks() + TRY(self->indexOf(group)) * 2;
    return tupleOf(pyInt(marks[0]), pyInt(marks[1]));
}
DEF(Match, groups)(PyMatch* self, JSValue fallback)
{
    PyTuple* result = newTuple(self->pattern->groups);
    for (ssize i = 0; i < result->size(); ++i)
        result->set(i, TRY(self->group(i + 1, fallback)));
    return result;
}
DEF(Match, groupdict)(PyMatch* self, JSValue fallback)
{
    PyDict* result = newDict();
    for (auto [name, index] : *(self->pattern->groupIndex.get() ?: result))
        TRY(result->set(name, TRY(self->group(TRY(self->indexOf(name)), fallback))));
    return result;
}
DEF(Match, expand)(PyMatch* self, JSValue source) { return expand(TRY(compileTemplate(self->pattern, source)), self); }
SHARE(Match, Pattern, __copy__, __deepcopy__)
GETTER(Match, lastindex)(PyMatch* self) { return self->lastIndex >= 0 ? pyInt(self->lastIndex) : None; }
GETTER(Match, lastgroup)(PyMatch* self) { return isValidIndex(self->lastIndex, self->pattern->groupNames->size()) ? self->pattern->groupNames->at(self->lastIndex) : None; }
GETTER(Match, regs)(PyMatch* self)
{
    if (self->spans)
        return self->spans;
    self->spans = newTuple(self->pattern->groups + 1);
    for (ssize i = 0; i < self->spans->size(); ++i)
        self->spans->set(i, Match_span(self, pyInt(i)));
    return self->spans;
}
SLOT(Match, tp_repr)(PyMatch* self) { return format("<re.Match object; span=(%zd, %zd), match=%.50R>", self->marks()[0], self->marks()[1], TRY(self->group(0))); }
MEMBER(Match, string, string)
MEMBER(Match, re, pattern)
MEMBER(Match, pos, start)
MEMBER(Match, endpos, end)

static JSValue scan(PyRegExpScanner* self, bool searches)
{
    if (self->isExecuting || self->position < 0)
        return self->isExecuting ? valueError("regular expression scanner already executing") : None;
    SetForScope executing(self->isExecuting, true);
    Matcher matcher;
    TRY(matcher.initialize(self->pattern, self->export_, self->position, self->end));
    matcher.object = self->string;
    matcher.initialStart = self->start;
    matcher.mustAdvance = self->mustAdvance;
    self->position = TRY(matcher.run(searches)) ? matcher.position : -1;
    self->mustAdvance = matcher.position == matcher.start;
    return self->position < 0 ? None : matcher.newMatch();
}
DEF(SRE_Scanner, prefixmatch, "()")(PyRegExpScanner* self) { return scan(self, false); }
ALIAS(SRE_Scanner, match, SRE_Scanner, prefixmatch)
DEF(SRE_Scanner, search)(PyRegExpScanner* self) { return scan(self, true); }
MEMBER(SRE_Scanner, pattern, pattern)

PY_MODULE(sre, "_sre")(PyModule* module)
{
    return addConstants(module, "MAGIC,CODESIZE,MAXREPEAT,MAXGROUPS", { 20230612, sizeof(SRE::Code), SRE::maxRepeat, SRE::maxGroups }) && module->add("copyright", " SRE 2.2.2 Copyright (c) 1997-2002 by Secret Labs AB ");
}
DEF(sre, compile)(JSValue pattern, int flags, PyList* list, ssize groups, PyDict* groupIndex, PyTuple* groupNames)
{
    auto* self = make<PyPattern>(TYPE(Pattern));
    self->code = newBytes(list->size() * sizeof(SRE::Code));
    auto* code = reinterpret_cast<SRE::Code*>(self->code->data());
    auto* end = code;
    for (JSValue item : list->span()) {
        uint64_t value = TRY(toUInt64(item));
        TRY((*end++ = value) == value || overflowError("regular expression code size limit exceeded"));
    }
    TRY(isNone(pattern) || Subject().acquire(pattern));
    self->pattern = pattern;
    self->flags = flags;
    self->groups = groups;
    self->groupIndex = groupIndex->size() ? groupIndex : nullptr;
    self->groupNames = groupIndex->size() ? groupNames : emptyTuple();
    return isValidIndex(groups, SRE::maxGroups + 1) && code < end && end[-1] == SRE::SUCCESS && SRE::Validator { code, end, groups }.sequence(end - 1) ? self : runtimeError("invalid SRE code");
}
DEF(sre, template)(JSValue, PyList* parts)
{
    bool isValid = parts->size() & 1;
    for (ssize i = 1; isValid && i < parts->size(); i += 2)
        isValid = TRY(intToSize(parts->at(i))) >= 0;
    auto* self = make<PyRegExpTemplate>(TYPE(SRE_Template));
    self->parts = parts->toTuple();
    return isValid ? self : typeError("invalid template");
}
DEF(sre, getcodesize)() { return pyInt(sizeof(SRE::Code)); }
DEF(sre, ascii_iscased)(int c) { return pyBool(isASCIIAlpha<char32_t>(c)); }
DEF(sre, unicode_iscased)(int c) { return pyBool(static_cast<int>(Unicode::toLower(c)) != c || static_cast<int>(Unicode::toUpper(c)) != c); }
DEF(sre, ascii_tolower)(int c) { return pyInt(static_cast<int>(toASCIILower<char32_t>(c))); }
DEF(sre, unicode_tolower)(int c) { return pyInt(static_cast<int>(Unicode::toLower(c))); }

#include "PyRegExp.inc"

} // namespace JSC::Py
