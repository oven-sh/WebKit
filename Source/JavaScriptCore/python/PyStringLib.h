#pragma once

#include "Py.h"

// What str, bytes and bytearray do alike. A Text has size(), operator[], visit(), substring(), a Builder and finish().
namespace JSC::Py::StringLib {

template<typename T> const T* findCharacter(const T* begin, const T* end, T c)
{
    if constexpr (sizeof(T) == 1)
        return static_cast<const T*>(memchr(begin, c, end - begin));
    else if constexpr (sizeof(T) == 2)
        return reinterpret_cast<const T*>(WTF::find16(reinterpret_cast<const uint16_t*>(begin), c, end - begin));
    else
        return reinterpret_cast<const T*>(WTF::find32(reinterpret_cast<const uint32_t*>(begin), c, end - begin));
}

// What to look for, in the width of the text.
template<typename T>
class Needle {
public:
    Needle(std::span<const T> text, const auto& needle)
        : m_text(text.data())
    {
        needle.visit([&](auto source) {
            if constexpr (sizeof(source[0]) == sizeof(T))
                m_needle = source;
            else {
                m_isImpossible = std::ranges::any_of(source, [](char32_t c) { return static_cast<T>(c) != c; });
                m_storage.appendContainerWithMapping(source, [](char32_t c) { return static_cast<T>(c); });
                m_needle = m_storage.span();
            }
        });
    }
    ssize size() const { return m_needle.size(); }
    bool isAt(ssize position) const { return !m_isImpossible && !memcmp(m_text + position, m_needle.data(), m_needle.size_bytes()); }

    ssize find(ssize start, ssize end) const
    {
        if (end - start < size() || m_isImpossible)
            return -1;
        if (!size())
            return start;
        const T* last = m_text + end - size() + 1;
        ssize budget = 4 * (end - start) + 256;
        for (const T* p = m_text + start; (p = findCharacter(p, last, m_needle[0])); ++p) {
            if (p[size() - 1] != m_needle.back())
                continue;
            if (isAt(p - m_text))
                return p - m_text;
            if ((budget -= size()) < 0)
                return findInLinearTime(p - m_text, end);
        }
        return -1;
    }

    ssize reverseFind(ssize start, ssize end) const
    {
        for (ssize i = end - size(); i >= start; --i) {
            if (!size() || (m_text[i] == m_needle[0] && isAt(i)))
                return i;
        }
        return -1;
    }

    ssize count(ssize start, ssize end, ssize max = ssizeMax) const
    {
        if (!size())
            return std::clamp<ssize>(end - start + 1, 0, max);
        if (size() == 1 && start < end && !m_isImpossible && max >= end - start)
            return std::count(m_text + start, m_text + end, m_needle[0]);
        ssize result = 0;
        for (; result < max && (start = find(start, end)) >= 0; start += size())
            ++result;
        return result;
    }

private:
    NEVER_INLINE ssize findInLinearTime(ssize start, ssize end) const
    {
        Vector<ssize> borders(size() + 1);
        auto advance = [&](ssize matched, T c) {
            while (matched >= 0 && m_needle[matched] != c)
                matched = borders[matched];
            return matched + 1;
        };
        borders[0] = -1;
        for (ssize i = 0; i < size(); ++i)
            borders[i + 1] = advance(borders[i], m_needle[i]);
        for (ssize matched = 0; start < end;) {
            if ((matched = advance(matched, m_text[start++])) == size())
                return start - size();
        }
        return -1;
    }

    const T* m_text;
    std::span<const T> m_needle;
    Vector<T, sizeof(T) == 1 ? 0 : 16> m_storage;
    bool m_isImpossible { false };
};

ALWAYS_INLINE auto search(const auto& text, const auto& needle, const auto& function) { return text.visit([&](auto span) ALWAYS_INLINE_LAMBDA { return function(Needle(span, needle)); }); }

enum Direction : bool { Forward, Backward };

ssize find(const auto& text, const auto& needle, ssize start, ssize end, Direction direction = Forward)
{
    adjustIndices(start, end, text.size());
    return search(text, needle, [&](const auto& needle) { return direction ? needle.reverseFind(start, end) : needle.find(start, end); });
}

ssize count(const auto& text, const auto& needle, ssize start, ssize end)
{
    adjustIndices(start, end, text.size());
    return search(text, needle, [&](const auto& needle) { return needle.count(start, end); });
}

bool matchesAtEdge(const auto& text, const auto& needle, ssize start, ssize end, Direction direction)
{
    adjustIndices(start, end, text.size());
    return end - needle.size() >= start && search(text, needle, [&](const auto& needle) { return needle.isAt(direction ? end - needle.size() : start); });
}

JSValue removeEdge(const auto& text, const auto& affix, Direction direction)
{
    ssize removed = matchesAtEdge(text, affix, 0, text.size(), direction) ? affix.size() : 0;
    return text.substring(direction ? 0 : removed, text.size() - (direction ? removed : 0));
}

PyList* split(const auto& text, const auto& separator, size_t maxSplits, Direction direction)
{
    if (!separator.size())
        return valueError("empty separator");
    return search(text, separator, [&](const auto& needle) -> PyList* {
        PyList* result = newList();
        ssize start = 0;
        ssize end = text.size();
        for (ssize i; maxSplits-- && (i = direction ? needle.reverseFind(start, end) : needle.find(start, end)) >= 0;)
            TRY(result->append(TRY(direction ? text.substring(i + needle.size(), std::exchange(end, i)) : text.substring(std::exchange(start, i + needle.size()), i))));
        TRY(result->append(TRY(text.substring(start, end))));
        if (direction)
            result->reverse();
        return result;
    });
}

PyList* splitWhitespace(const auto& text, size_t maxSplits, Direction direction)
{
    return text.visit([&](auto span) -> PyList* {
        PyList* result = newList();
        ssize size = span.size();
        auto skip = [&](ssize i, bool spaces) {
            while (i < size && text.isSpace(span[direction ? size - 1 - i : i]) == spaces)
                ++i;
            return i;
        };
        for (ssize start, end = 0; (start = skip(end, true)) < size;) {
            end = maxSplits-- ? skip(start, false) : size;
            TRY(result->append(TRY(direction ? text.substring(size - end, size - start) : text.substring(start, end))));
        }
        if (direction)
            result->reverse();
        return result;
    });
}

PyList* splitLines(const auto& text, bool keepEnds)
{
    return text.visit([&](auto span) -> PyList* {
        PyList* result = newList();
        for (ssize start = 0, i = 0, size = span.size(); i < size; start = i) {
            while (i < size && !text.isLineBreak(span[i]))
                ++i;
            ssize end = i;
            if (i < size)
                i += 1 + (span[i] == '\r' && i + 1 < size && span[i + 1] == '\n');
            TRY(result->append(TRY(text.substring(start, keepEnds ? i : end))));
        }
        return result;
    });
}

JSValue partition(const auto& text, JSValue whole, const auto& separator, JSValue separatorObject, Direction direction)
{
    if (!separator.size())
        return valueError("empty separator");
    if (ssize i = find(text, separator, 0, text.size(), direction); i >= 0)
        return tupleOf(TRY(text.substring(0, i)), separatorObject, TRY(text.substring(i + separator.size(), text.size())));
    return direction ? tupleOf(text.substring(0, 0), text.substring(0, 0), whole) : tupleOf(whole, text.substring(0, 0), text.substring(0, 0));
}

enum Sides { Left = 1, Right = 2, Both = 3 };
JSValue strip(const auto& text, Sides sides, const auto& shouldStrip)
{
    ssize start = 0;
    ssize end = text.size();
    while ((sides & Left) && start < end && shouldStrip(text[start]))
        ++start;
    while ((sides & Right) && start < end && shouldStrip(text[end - 1]))
        --end;
    return text.substring(start, end);
}

void append(auto& builder, const auto& text, ssize start, ssize end) { text.visit([&](auto span) { builder.append(span.subspan(start, end - start)); }); }

template<typename Text> JSValue replace(const Text& text, const auto& old, const auto& replacement, ssize max)
{
    return search(text, old, [&](const auto& needle) -> JSValue {
        ssize count = needle.count(0, text.size(), max < 0 ? ssizeMax : max);
        if (!count)
            return text.substring(0, text.size());
        typename Text::Builder builder;
        builder.reserve(text.size() + count * (replacement.size() - needle.size()));
        ssize start = 0;
        for (ssize n = 0; n < count && !builder.hasOverflowed(); ++n) {
            ssize i = needle.size() ? needle.find(start, text.size()) : n;
            append(builder, text, std::exchange(start, i + needle.size()), i);
            append(builder, replacement, 0, replacement.size());
        }
        append(builder, text, start, text.size());
        return text.finish(builder);
    });
}

template<typename Text> JSValue pad(const Text& text, ssize width, Sides sides, char32_t fill, ssize prefix = 0)
{
    if (width <= text.size())
        return text.substring(0, text.size());
    ssize margin = width - text.size();
    ssize left = sides == Left ? margin : sides == Right ? 0 : margin / 2 + (margin & width & 1);
    typename Text::Builder builder;
    builder.reserve(width);
    append(builder, text, 0, prefix);
    builder.appendRepeated(fill, left);
    append(builder, text, prefix, text.size());
    builder.appendRepeated(fill, margin - left);
    return text.finish(builder);
}

JSValue zeroFill(const auto& text, ssize width) { return pad(text, width, Left, '0', text.size() && (text[0] == '+' || text[0] == '-')); }

template<typename Text> JSValue expandTabs(const Text& text, int tabSize)
{
    typename Text::Builder builder;
    for (ssize i = 0, column = 0; i < text.size(); ++i) {
        if (auto c = text[i]; c != '\t') {
            builder.append(c);
            column = c == '\n' || c == '\r' ? 0 : column + 1;
        } else if (tabSize > 0)
            builder.appendRepeated(' ', tabSize - std::exchange(column, 0) % tabSize);
    }
    return text.finish(builder);
}

template<typename Text> JSValue slice(const Text& text, PySlice::Range range)
{
    ssize length = range.adjust(text.size());
    if (range.step == 1)
        return text.substring(range.start, range.start + length);
    typename Text::Builder builder;
    builder.reserve(length);
    for (ssize i = 0; i < length; ++i)
        builder.append(text[range.start + i * range.step]);
    return text.finish(builder);
}

JSValue all(const auto& text, const auto& predicate) { return pyBool(text.size() && text.visit([&](auto span) { return std::ranges::all_of(span, predicate); })); }

JSValue hasOnlyCase(const auto& text, const auto& isWanted, const auto& isOther)
{
    return pyBool(text.visit([&](auto span) { return std::ranges::any_of(span, isWanted) && std::ranges::none_of(span, isOther); }));
}

JSValue isTitle(const auto& text, const auto& isCapital, const auto& isLower)
{
    bool hasCased = false;
    bool previousIsCased = false;
    for (ssize i = 0; i < text.size(); ++i) {
        if (previousIsCased ? isCapital(text[i]) : isLower(text[i]))
            return False;
        hasCased |= previousIsCased = isCapital(text[i]) || isLower(text[i]);
    }
    return pyBool(hasCased);
}

} // namespace JSC::Py::StringLib
