#pragma once

#include "MatchResult.h"
#include "YarrLinearAutomaton.h"
#include <wtf/DoublyLinkedList.h>
#include <wtf/ScopedLambda.h>
#include <wtf/text/StringView.h>

namespace JSC {

class JSString;

namespace Yarr {

class LinearTable;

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
    void clear();
    // After a collection. A table can be much larger than its subject.
    void forgetDeadSubjects();

    // Of matches, for embedders to see how often patterns get here. Only slow paths count.
    struct Counts {
        uint64_t overBudget { 0 };
        uint64_t answeredByLinearEngine { 0 };
        // With "no match", right or not.
        uint64_t givenUp { 0 };
    };
    Counts& counts() LIFETIME_BOUND { return m_counts; }

private:
    void evictLeastRecentlyUsed();

    Counts m_counts;
    DoublyLinkedList<LinearMatcher> m_matchers;
    size_t m_sizeInBytes { 0 };
};

// The non-backtracking engine for one RegExp. Only the thread of its VM may use it. See LinearEngine.md.
//
// Work costs credit, in steps of backtracking. A turn that runs out of it is given up. What was built for it stays.
class LinearMatcher : public DoublyLinkedListNode<LinearMatcher> {
    WTF_MAKE_TZONE_ALLOCATED(LinearMatcher);
    WTF_MAKE_NONCOPYABLE(LinearMatcher);
public:
    struct Request {
        StringView subject;
        // Null, or the string that the subject is all of. The matches of one search know each other by it.
        JSString* string;
        unsigned start;
        // The offset vector. Empty if only the bounds are wanted.
        std::span<int> output;
    };

    // Takes an allowance. Over budget, the result is JSRegExpResult::ErrorHitLimit and how far it got.
    // That is offsetNoMatch if no allowance would help: it has reached matchLimit or run out of memory.
    using Backtrack = ScopedLambda<MatchResult(int64_t)>;

    LinearMatcher(StringView source LIFETIME_BOUND, OptionSet<Flags>);
    ~LinearMatcher();

    // Finishes a match that backtracking has begun with its first allowance.
    MatchResult takeTurns(const Request&, unsigned furthestOffset, LinearMatcherPool::Counts&, const Backtrack&);

    // Whether a search is under way whose matches together have overrun the budget of its whole subject.
    bool wantsToGoFirst() const;
    std::optional<MatchResult> tryToGoFirst(const Request&);

    // For forceRegExpLinearEngine.
    bool compileAtAnyCost();
    MatchResult matchAtAnyCost(const Request&);

    bool isCompiled() const { return !!m_pattern; }
    size_t estimatedSizeInBytes() const;
    // Whether there were any.
    bool forgetDeadSubjects();

    // For LinearAutomaton.
    const LinearPattern& pattern() const LIFETIME_BOUND { return *m_pattern; }
    int64_t& credit() LIFETIME_BOUND { return m_credit; }
    JSRegExpResult testLookaround(unsigned index, StringView subject, unsigned position);

private:
    friend class LinearMatcherPool;
    friend class WTF::DoublyLinkedListNode<LinearMatcher>;

    struct Search;
    struct Progress;

    // Of one program.
    struct Automata {
        std::unique_ptr<LinearAutomaton> finder;
        std::unique_ptr<LinearAutomaton> capturer;
    };

    void payForCompiling(uint64_t instructions);
    bool tryCompile();
    void forgetPattern();

    size_t findSearch(const Request&);
    MatchResult continueSearch(const Request&, const Invocable<MatchResult(Progress&)> auto&);
    bool endsSearch(const Request&, MatchResult) const;
    bool isOfUse(const Search&) const;

    void earn(Search&, int64_t credit);
    std::optional<MatchResult> takeTurn(const Request&, Progress&, int64_t credit);
    std::optional<MatchResult> takeLastTurns(const Request&, Progress&, int64_t maxCredit);
    std::optional<MatchResult> matchWithAutomata(const Request&, Progress&);
    std::optional<MatchResult> matchWithTable(const Request&, Search&);
    LinearAutomaton& ensureAutomaton(unsigned program, LinearAutomaton::Goal);
    bool captureInLookarounds(const LinearProgram&, std::span<int> output, const Invocable<bool(unsigned, unsigned)> auto& capture);
    void numberDuplicateGroups(std::span<int> output) const;

    const StringView m_source;
    std::unique_ptr<LinearPattern> m_pattern;
    Vector<Automata> m_automata;
    Vector<Search, 0, CrashOnOverflow, 1> m_searches;
    // While the automata run: what there is of the table of their subject.
    const LinearTable* m_currentTable { nullptr };
    LinearMatcherPool* m_pool { nullptr };
    LinearMatcher* m_prev { nullptr };
    LinearMatcher* m_next { nullptr };
    size_t m_sizeInPool { 0 };
    size_t m_patternSizeInBytes { 0 };
    // For compiling and for the automata.
    int64_t m_credit { 0 };
    unsigned m_instructionsPaidFor { 0 };
    const OptionSet<Flags> m_flags;
    bool m_isUnsupported { false };
};

} } // namespace JSC::Yarr
