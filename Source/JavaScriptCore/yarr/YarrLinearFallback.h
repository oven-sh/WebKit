#pragma once

#include "CollectionScope.h"
#include "MatchResult.h"
#include <wtf/MonotonicTime.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/Vector.h>
#include <wtf/text/StringView.h>

namespace JSC {

class JSString;
class RegExp;
struct RegExpFallbackCounts;

namespace Yarr {

class LinearMatcher;
class LinearMatcherPool;
class MatchingContextHolder;

// What the backtracking engines of one VM know of the non-backtracking one. See LinearEngine.md.
//
// Backtracking counts its steps in slices, and polls after the first. Each engine chooses the steps of a slice so that it takes
// at least about two microseconds. Nothing here collects, throws, runs JavaScript or writes to what backtracking has so far,
// and nothing has to be called when a match ends by itself.
class LinearFallback {
    WTF_MAKE_TZONE_ALLOCATED(LinearFallback);
    WTF_MAKE_NONCOPYABLE(LinearFallback);
public:
    struct Match {
        RegExp& regExp;
        StringView subject;
        // Null, or the string that the subject is all of. The matches of one search know each other by it.
        JSString* string;
        unsigned start;
        bool needsCaptures;
    };

    static constexpr unsigned maxSlicesBetweenPolls = 1 << 12;

    // With a matcher of its own, it leaves the RegExp alone.
    explicit LinearFallback(RegExpFallbackCounts&, LinearMatcher* = nullptr);
    ~LinearFallback();

    // The slices for which backtracking goes on before it polls again, or 0 if the match is over and has an answer to take.
    // A run is counted once it has been read, so backtracking may have gone any number of slices beyond those that it had.
    unsigned poll(const Match&, bool isFirstPoll, unsigned slicesOverrun = 0);
    // Where backtracking would report no match because it has reached matchLimit or run out of memory. There is then an answer to take.
    void giveUp(const Match&, bool isFirstPoll);
    // Before backtracking, while RegExp::beginsOnLinearEngine(). Whether there is an answer to take.
    bool goFirst(const Match&, Seconds timeLost = { });
    // The same for forceRegExpLinearEngine.
    bool matchAtAnyCost(const Match&);
    // Fills the offset vector, unless that is null: all of it if the match needs captures, otherwise its bounds.
    MatchResult takeAnswer(int* output);

    // The same for the match that the context was made for. If it was made for no RegExp, there is no fallback, and the answer is JSRegExpResult::JITCodeFailure.
    static LinearFallback* of(MatchingContextHolder&);
    static unsigned poll(MatchingContextHolder&, StringView subject, unsigned slicesOverrun = 0);
    static void giveUp(MatchingContextHolder&, StringView subject);
    static MatchResult takeAnswer(MatchingContextHolder&, int* output);

    // Of the match that generated code is making, up to its last poll.
    unsigned& turnsOfGeneratedCode() LIFETIME_BOUND { return m_turnsOfGeneratedCode; }

    void clear();
    void forgetDeadSubjects(CollectionScope);

private:
    void beginMatch();
    Seconds lap(Seconds estimate);
    LinearMatcher& enter(const Match&);
    bool takeTurn(const Match&, bool isExpectedToAnswer);
    bool spend(LinearMatcher&, const Match&, Seconds& credit);
    bool finish(const Match&, int64_t maxSteps);
    void giveHeadStart(LinearMatcher&, const Match&);
    void didAnswer(LinearMatcher&, const Match&);

    RegExpFallbackCounts& m_counts;
    LinearMatcher* const m_ownMatcher;
    unsigned m_turnsOfGeneratedCode { 0 };
    const std::unique_ptr<LinearMatcherPool> m_pool;
    Vector<int> m_answer;
    MonotonicTime m_endOfLap;
    MonotonicTime m_endOfTurn;
    // Only compared, and it may be dead.
    const void* m_timedString { nullptr };
    // What backtracking has earned for the linear engine since its last turn, and what it takes for the next.
    Seconds m_earnings;
    Seconds m_shortestTurn;

    // Of the current match.
    uint64_t m_slices { 0 };
    unsigned m_slicesBetweenPolls { 1 };
    const LinearMatcher* m_matcher { nullptr };
};

} } // namespace JSC::Yarr
