#pragma once

#include "YarrFlags.h"
#include <wtf/OptionSet.h>
#include <wtf/Vector.h>
#include <wtf/text/StringView.h>
#include <wtf/text/WTFString.h>

namespace JSC {

class Heap;
class RegExp;

namespace Yarr {

// All that the answer to a match depends on.
struct MatchRequest {
    static MatchRequest create(const RegExp&, StringView subject, unsigned start, bool needsCaptures);

    // These compare the addresses of texts, so those need not be there any more.
    static bool isSame(StringView a, StringView b) { return a.rawCharacters() == b.rawCharacters() && a.length() == b.length() && a.is8Bit() == b.is8Bit(); }
    bool hasOperandsOf(const MatchRequest& other) const { return isSame(subject, other.subject) && isSame(source, other.source) && flags == other.flags; }

    // Neither is the view of a String: to check its lifetime takes a lock.
    StringView source;
    OptionSet<Flags> flags;
    StringView subject;
    unsigned start { 0 };
    bool needsCaptures { false };
};

// The answers for some starts in one subject. An answer is an offset vector or only the bounds, and begins with -1 if there is no match.
class MatchList {
public:
    size_t size() const { return m_starts.size(); }
    size_t sizeInBytes() const { return m_starts.sizeInBytes() + m_answers.sizeInBytes(); }

    void clear()
    {
        m_starts.shrink(0);
        m_answers.shrink(0);
        m_cursor = 0;
    }

    // In the order of the starts.
    void append(unsigned firstStart, unsigned lastStart, std::span<const int> answer)
    {
        m_starts.append({ firstStart, lastStart });
        m_answers.append(answer);
        m_sizeOfAnswer = answer.size();
    }

    // Empty if it is not known, or if a later one has been asked for.
    std::span<const int> find(unsigned start) LIFETIME_BOUND
    {
        while (!isUsedUp() && m_starts[m_cursor].last < start)
            ++m_cursor;
        if (isUsedUp() || start < m_starts[m_cursor].first)
            return { };
        return m_answers.subspan(m_cursor * m_sizeOfAnswer, m_sizeOfAnswer);
    }

    unsigned lastStart() const { return m_starts.last().last; }
    // Where a search is when it has had them all.
    unsigned end() const
    {
        auto answer = m_answers.span().last(m_sizeOfAnswer);
        return answer[0] < 0 ? lastStart() : answer[1];
    }

    bool isAtLast() const { return m_cursor + 1 >= size(); }
    bool isUsedUp() const { return m_cursor >= size(); }

private:
    struct Starts {
        unsigned first;
        unsigned last;
    };

    Vector<Starts> m_starts;
    Vector<int> m_answers;
    size_t m_sizeOfAnswer { 0 };
    size_t m_cursor { 0 };
};

// This can be the last reference to an external string. Its embedder is called as if by the sweeper, or it might run JavaScript in the middle of a match.
struct KeptStringDeleter {
    void operator()(StringImpl*) const;

    Heap* heap;
};
using KeptString = std::unique_ptr<StringImpl, KeptStringDeleter>;

// The next matches of the slow searches of one VM, which LinearRacer has found ahead of them.
class KnownMatches {
public:
    struct Search {
        MatchRequest operands;
        // These keep other texts from coming to the same addresses.
        KeptString source;
        KeptString ownerOfSubject;
        MatchList matches;
        size_t remainingMisses;
        bool isUsedSinceCollection { true };
    };

    size_t numberOfSearches() const { return m_searches.size(); }

    void add(Search&& search)
    {
        // Searches nest where a replacer makes one, and a lexer makes them in turn.
        constexpr size_t maxSearches = 8;
        m_searches.removeAllMatching([&](auto& other) {
            return !other.remainingMisses || other.operands.hasOperandsOf(search.operands);
        });
        if (m_searches.size() == maxSearches)
            m_searches.removeLast();
        m_searches.insert(0, WTF::move(search));
    }

    // Empty if it is not known, and nothing if it is no use to ask for this pattern.
    ALWAYS_INLINE std::optional<std::span<const int>> find(const MatchRequest& request) LIFETIME_BOUND
    {
        Search* payer = nullptr;
        for (auto& search : m_searches) {
            if (!search.remainingMisses || !MatchRequest::isSame(search.operands.source, request.source))
                continue;
            payer = &search;
            if (!search.operands.hasOperandsOf(request) || (request.needsCaptures && !search.operands.needsCaptures))
                continue;
            auto answer = search.matches.find(request.start);
            if (answer.empty())
                break;
            search.isUsedSinceCollection = true;
            return answer;
        }
        if (!payer)
            return std::nullopt;
        payer->remainingMisses = payer->matches.isAtLast() ? 0 : payer->remainingMisses - 1;
        return std::span<const int> { };
    }

    void didCollectGarbage()
    {
        m_searches.removeAllMatching([](auto& search) {
            return !search.remainingMisses || search.matches.isAtLast() || !std::exchange(search.isUsedSinceCollection, false);
        });
    }

private:
    Vector<Search> m_searches;
};

} } // namespace JSC::Yarr
