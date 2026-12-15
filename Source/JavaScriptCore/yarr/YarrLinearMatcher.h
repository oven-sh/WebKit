#pragma once

#include "CollectionScope.h"
#include "YarrLinearAutomaton.h"
#include <wtf/DoublyLinkedList.h>
#include <wtf/Seconds.h>
#include <wtf/text/StringView.h>

namespace JSC {

class JSString;

namespace Yarr {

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
    void forgetDeadSubjects(CollectionScope);

private:
    void evictLeastRecentlyUsed();

    DoublyLinkedList<LinearMatcher> m_matchers;
    size_t m_sizeInBytes { 0 };
    size_t m_usesSinceCollection { 0 };
};

// The non-backtracking engine for one RegExp. It works on one match at a time, for as many steps as it is given. See LinearEngine.md.
class LinearMatcher : public DoublyLinkedListNode<LinearMatcher> {
    WTF_MAKE_TZONE_ALLOCATED(LinearMatcher);
    WTF_MAKE_NONCOPYABLE(LinearMatcher);
public:
    // A time for which this engine answers without asking backtracking.
    struct HeadStart {
        Seconds remaining { };
        // On its answers. What matches in other subjects use up has saved nothing.
        Seconds spent { };
        Seconds earningsBefore { };
        // The text that it has covered.
        unsigned begin { 0 };
        unsigned end { 0 };
    };

    // What LinearFallback knows of the matches in one subject.
    struct Account {
        // The share of the time that backtracking has taken, and what of it is not credit yet.
        Seconds earnings;
        Seconds savings;
        HeadStart headStart;
        bool isSuspect { false };
    };

    LinearMatcher(StringView source LIFETIME_BOUND, OptionSet<Flags>);
    ~LinearMatcher();

    // Matches that are given the same string share a table and an account. The match before need not have ended.
    void beginMatch(JSString*, unsigned length, unsigned start, bool needsCaptures);
    bool isInMatch(unsigned length, unsigned start, bool needsCaptures) const;
    // ErrorHitLimit: it needs more steps. ErrorNoMemory: no number would help. Otherwise the match has ended, and the output is its offset vector.
    JSRegExpResult advance(StringView subject, int64_t steps, Vector<int>& output);
    // What advance() takes however few it is given. Compiling cannot be interrupted.
    int64_t leastSteps() const { return m_pattern ? 0 : m_stepsToCompile; }
    bool knowsThereIsMatch() const;
    bool hasAnswered() const { return m_pattern && m_attempt.phase == Attempt::Phase::Over; }
    void endSearch();

    // Of the current match.
    Account& account() LIFETIME_BOUND;
    int64_t stepsOfMatch() const { return m_stepsOfMatch; }

    // The time that LinearFallback owes it.
    Seconds& credit() LIFETIME_BOUND { return m_credit; }
    // Without a string, in any subject.
    bool hasHeadStart(JSString* = nullptr) const;
    void shortenHeadStarts(Seconds);

    bool compileAtAnyCost();
    bool isCompiled() const { return !!m_pattern; }
    size_t estimatedSizeInBytes() const;
    // Whether there were any.
    bool forgetDeadSubjects();

    // Of the last advance(), which may have overdrawn them.
    int64_t& remainingSteps() LIFETIME_BOUND { return m_remainingSteps; }

    // For LinearAutomaton.
    const LinearPattern& pattern() const LIFETIME_BOUND { return *m_pattern; }
    JSRegExpResult testLookaround(unsigned index, StringView subject, unsigned position, bool hasBegun);
    void leaveCapturesToTable() { m_leavesCapturesToTable = true; }

private:
    friend class LinearMatcherPool;
    friend class WTF::DoublyLinkedListNode<LinearMatcher>;

    struct Search;

    // How far the automata or a table have got with a match.
    struct Attempt {
        enum class Phase : uint8_t { New, Searching, Capturing, Over };

        Phase phase { Phase::Over };
        bool needsCaptures { false };
        unsigned start { 0 };
        Vector<int> output;
        LinearCaptures captures;
    };

    // Of one program.
    struct Automata {
        std::unique_ptr<LinearAutomaton> finder;
        std::unique_ptr<LinearAutomaton> capturer;
    };

    unsigned lengthToCompileFor() const;
    bool isUnsupported() const { return lengthToCompileFor() >= m_shortestUnsupportedLength; }
    bool compile(uint64_t maxInstructions);
    void forgetPattern();
    void makeRoomForSearch();

    bool canUseAutomata() const;
    bool servesCurrentMatch(const Attempt&) const;
    std::optional<unsigned> takeStart(Attempt&) const;
    JSRegExpResult advanceAutomata(StringView subject);
    JSRegExpResult advanceTable(StringView subject, Search&);
    JSRegExpResult matchWithTable(StringView subject, Search&, int64_t maxSteps);
    LinearAutomaton& ensureAutomaton(unsigned program, LinearAutomaton::Goal);
    void numberDuplicateGroups(std::span<int> output) const;

    const StringView m_source;
    std::unique_ptr<LinearPattern> m_pattern;
    Vector<Automata> m_automata;
    // That of the current match is the last.
    Vector<Search, 0, CrashOnOverflow, 1> m_searches;
    // The current match, and what the automata have of it.
    Attempt m_attempt;
    LinearMatcherPool* m_pool { nullptr };
    LinearMatcher* m_prev { nullptr };
    LinearMatcher* m_next { nullptr };
    size_t m_sizeInPool { 0 };
    size_t m_patternSizeInBytes { 0 };
    Seconds m_credit;
    int64_t m_remainingSteps { 0 };
    int64_t m_stepsOfMatch { 0 };
    int64_t m_stepsToCompile;
    unsigned m_shortestUnsupportedLength { std::numeric_limits<unsigned>::max() };
    const OptionSet<Flags> m_flags;
    bool m_leavesCapturesToTable { false };
};

} } // namespace JSC::Yarr
