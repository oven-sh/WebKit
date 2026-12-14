#pragma once

#include "YarrLinearAutomaton.h"
#include <wtf/DoublyLinkedList.h>
#include <wtf/text/StringView.h>

namespace JSC { namespace Yarr {

// Bounds the memory of all the matchers of a VM, which subjects decide and the collector does not know of. It does not own them.
class LinearMatcherPool {
    WTF_MAKE_TZONE_ALLOCATED(LinearMatcherPool);
    WTF_MAKE_NONCOPYABLE(LinearMatcherPool);
public:
    LinearMatcherPool() = default;
    ~LinearMatcherPool();

    // May make any other matcher forget what it has built.
    void didUse(LinearMatcher&);
    void remove(LinearMatcher&);

private:
    void evictLeastRecentlyUsed();

    DoublyLinkedList<LinearMatcher> m_matchers;
    size_t m_sizeInBytes { 0 };
};

// The non-backtracking engine for one RegExp. Only the thread of its VM may use it. See LinearEngine.md.
//
// Work costs credit, in steps of backtracking. A match that runs out of it is given up. What was built for it stays.
// Reading the subject is paid for afterwards, which can leave a debt for the next match.
class LinearMatcher : public DoublyLinkedListNode<LinearMatcher> {
    WTF_MAKE_TZONE_ALLOCATED(LinearMatcher);
    WTF_MAKE_NONCOPYABLE(LinearMatcher);
public:
    LinearMatcher(StringView source, OptionSet<Flags>);
    ~LinearMatcher();

    enum class Status : uint8_t { Ready, NeedsCredit, Unsupported };
    Status prepare(StringView source, OptionSet<Flags>, int64_t credit);
    void limitDebtForReading(unsigned maxSteps);
    // Whether a search by backtracking can cost more than in proportion to how far it moves the start.
    bool mayBeatRestarts(StringView source, OptionSet<Flags>);

    // Without an output it finds only the bounds. The start of the result is JSRegExpResult::ErrorHitLimit when out of credit.
    ALWAYS_INLINE MatchResult match(StringView subject, unsigned start, int* output)
    {
        if (start > subject.length()) [[unlikely]]
            return MatchResult::failed();
        if (subject.length() - start > m_maxDistanceFromEnd) {
            start = subject.length() - m_maxDistanceFromEnd;
            if (U16_IS_LEAD(subject[start - 1]))
                --start;
        }
        constexpr unsigned charactersPerStep = 4;
        m_stepsSpentOnReading = 0;
        m_endOfSearch = start;
        MatchResult result = m_needsMoreThanSearch ? matchSlow(subject, start, output) : search(subject, start, output);
        spendOnReading((m_endOfSearch - start) / charactersPerStep);
        return result;
    }

    size_t estimatedSizeInBytes() const;

    // For LinearAutomaton.
    const LinearPattern& pattern() const LIFETIME_BOUND { return *m_pattern; }
    // Where an automaton with Goal::Search leaves how far it has read.
    unsigned& endOfSearch() LIFETIME_BOUND { return m_endOfSearch; }
    JSRegExpResult testLookaround(unsigned index, unsigned position);
    bool spend(uint64_t work)
    {
        m_credit -= work;
        return m_credit >= 0;
    }

private:
    friend class LinearMatcherPool;
    friend class WTF::DoublyLinkedListNode<LinearMatcher>;

    struct Lookaround {
        std::unique_ptr<LinearAutomaton> tester;
        std::unique_ptr<LinearAutomaton> marker;
        std::unique_ptr<LinearAutomaton> capturer;
        // For the current match.
        uint64_t charactersRead { 0 };
        Vector<int> marks;
    };

    static ALWAYS_INLINE MatchResult run(LinearAutomaton& automaton, StringView subject, unsigned start, int* output)
    {
        return subject.is8Bit() ? automaton.run(subject.span8(), start, output) : automaton.run(subject.span16(), start, output);
    }

    ALWAYS_INLINE MatchResult search(StringView subject, unsigned start, int* output)
    {
        if (output && m_capturingSearcher)
            return capture(*m_capturingSearcher, subject, start, output);
        return run(*m_searcher, subject, start, output ? output : m_bounds.data());
    }

    ALWAYS_INLINE MatchResult capture(LinearAutomaton& automaton, StringView subject, unsigned start, int* output)
    {
        if (!automaton.hasTooManyStatesForCaptures()) [[likely]] {
            MatchResult result = run(automaton, subject, start, output);
            if (!automaton.hasTooManyStatesForCaptures()) [[likely]]
                return result;
        }
        return captureByRetracing(automaton, subject, start, output);
    }

    bool spendOnReading(uint64_t steps)
    {
        m_stepsSpentOnReading += steps;
        return spend(steps);
    }

    void payForCompiling(uint64_t instructions);
    void forgetPattern();
    MatchResult captureByRetracing(LinearAutomaton&, StringView, unsigned start, int* output);
    MatchResult matchSlow(StringView, unsigned start, int* output);
    LinearAutomaton& ensureAutomaton(std::unique_ptr<LinearAutomaton>&, unsigned lookaround, LinearAutomaton::Goal);
    bool markPositions(unsigned lookaround);
    bool captureInLookarounds(const LinearProgram&, int* output);

    std::unique_ptr<LinearPattern> m_pattern;
    std::unique_ptr<LinearAutomaton> m_searcher;
    std::unique_ptr<LinearAutomaton> m_capturingSearcher;
    Vector<Lookaround> m_lookarounds;
    LinearMatcherPool* m_pool { nullptr };
    LinearMatcher* m_prev { nullptr };
    LinearMatcher* m_next { nullptr };
    size_t m_sizeInPool { 0 };
    StringView m_subject;
    int64_t m_credit { 0 };
    int64_t m_stepsSpentOnReading { 0 };
    size_t m_patternSizeInBytes { 0 };
    unsigned m_instructionsPaidFor { 0 };
    std::array<int, 2> m_bounds { };
    unsigned m_maxDistanceFromEnd { 0 };
    unsigned m_endOfSearch { 0 };
    std::optional<bool> m_mayBeatRestarts;
    bool m_needsMoreThanSearch { false };
    bool m_isUnsupported { false };
};

} } // namespace JSC::Yarr
