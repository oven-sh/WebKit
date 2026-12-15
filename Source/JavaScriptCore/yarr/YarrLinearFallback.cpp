#include "config.h"
#include "YarrLinearFallback.h"

#include "AOTRegExpRecords.h"
#include "AOTRuntimeReporter.h"
#include "JSCInlines.h"
#include "RegExpCache.h"
#include "YarrLinearMatcher.h"
#include "YarrMatchingContextHolder.h"
#include <wtf/Scope.h>
#include <wtf/TZoneMallocInlines.h>

namespace JSC { namespace Yarr {

WTF_MAKE_TZONE_ALLOCATED_IMPL(LinearFallback);

// Where the clock does not tell.
static constexpr Seconds timeOfSlice = 1.5_us;
static constexpr Seconds timeOfStep = 2_ns;
// Of a poll, and of what a turn does before it first reads the clock and after it last does.
static constexpr Seconds timeOfCall = 60_ns;
static constexpr Seconds shortestTurn = 2.5_us;
// The pages of the engine's code and of its memory have never been touched.
static constexpr Seconds shortestFirstTurn = 200_us;

LinearFallback::LinearFallback(RegExpFallbackCounts& counts, LinearMatcher* ownMatcher)
    : m_counts(counts)
    , m_ownMatcher(ownMatcher)
    , m_pool(makeUnique<LinearMatcherPool>())
    , m_shortestTurn(shortestFirstTurn)
{
}

LinearFallback::~LinearFallback() = default;

void LinearFallback::clear()
{
    m_pool->clear();
}

void LinearFallback::forgetDeadSubjects(CollectionScope scope)
{
    m_matcher = nullptr;
    m_pool->forgetDeadSubjects(scope);
}

// Most matches from the start of a subject are the only one in it.
static bool isOneOfMany(const LinearFallback::Match& match)
{
    return match.string && match.start;
}

static bool isAnswer(JSRegExpResult result)
{
    return result == JSRegExpResult::Match || result == JSRegExpResult::NoMatch;
}

static int64_t maxStepsAtOnce()
{
    return Options::regExpStepsPerSliceForTesting() ? Options::regExpStepsPerSliceForTesting() : 1 << 14;
}

static void countAsOverBudget([[maybe_unused]] const LinearFallback::Match& match, RegExpFallbackCounts& counts)
{
    ++counts.overBudget;
#if ENABLE(AOT)
    if (Options::aotCountsPath() && !isCompilationThread()) [[unlikely]]
        AOT::countEvent(match.regExp.vm(), AOT::RuntimeCounterID::RegExpMatchesOverBudget);
#endif
}

ALWAYS_INLINE void LinearFallback::beginMatch()
{
    m_slices = 0;
    m_slicesBetweenPolls = 1;
    m_matcher = nullptr;
}

// The time since the last call.
Seconds LinearFallback::lap(Seconds estimate)
{
    if (!Options::useRegExpLinearEngineClock())
        return estimate;
    MonotonicTime now = MonotonicTime::now();
    return now - std::exchange(m_endOfLap, now);
}

unsigned LinearFallback::poll(const Match& match, bool isFirstPoll, unsigned slicesOverrun)
{
    // To read the clock takes all that a slice earns.
    constexpr unsigned slicesBeforeClock = 3;

    if (!Options::useRegExpLinearFallback())
        return maxSlicesBetweenPolls;
    if (isFirstPoll) {
        countAsOverBudget(match, m_counts);
        beginMatch();
    }
    int64_t slices = static_cast<int64_t>(m_slicesBetweenPolls) + slicesOverrun;
    m_counts.slicesOfBacktracking += slices;
    Seconds time = timeOfSlice * slices;

    auto* matcher = isFirstPoll && !m_ownMatcher ? match.regExp.linearMatcher() : nullptr;
    // Compiled code does not always ask before it begins.
    if (matcher && match.regExp.beginsOnLinearEngine() && goFirst(match, time)) [[unlikely]]
        return 0;

    if (m_slices >= slicesBeforeClock)
        time = lap(time);
    else if (m_slices + slices >= slicesBeforeClock) {
        // Most of a match can come behind its last poll. The next match of the search times that, with whatever has run in between.
        // Any more of that could make giveHeadStart() take the slower engine for the faster.
        Seconds timeSinceLastMatch = lap(time);
        if (std::exchange(m_timedString, match.string) == match.string && isOneOfMany(match))
            time = std::min(timeSinceLastMatch, time * 4);
    }
    m_slices += slices;

    // Short matches earn a turn together. On average each RegExp gets what it has earned.
    Seconds earnings = time * Options::regExpLinearEngineTimeShare();
    m_earnings += Options::useRegExpLinearEngineClock() ? std::max(earnings - timeOfCall, earnings / 4) : earnings;
    bool isExpectedToAnswer = matcher && matcher->hasAnswered() && matcher->credit() > 0_s;
    if ((isExpectedToAnswer || m_earnings >= m_shortestTurn) && takeTurn(match, isExpectedToAnswer))
        return 0;

    // The counter of generated code has no room for more.
    if (!Options::regExpStepsPerSliceForTesting())
        m_slicesBetweenPolls = std::min<uint64_t>({ 2 * m_slices, 8 + m_slices / 8, 255 });
    return m_slicesBetweenPolls;
}

LinearMatcher& LinearFallback::enter(const Match& match)
{
    lap({ });
    auto& matcher = m_ownMatcher ? *m_ownMatcher : match.regExp.ensureLinearMatcher();
    if (std::exchange(m_matcher, &matcher) == &matcher && matcher.isInMatch(match.subject.length(), match.start, match.needsCaptures))
        return matcher;
    bool hasAnswered = matcher.hasAnswered();
    matcher.beginMatch(isOneOfMany(match) ? match.string : nullptr, match.subject.length(), match.start, match.needsCaptures);
    matcher.account().isSuspect |= hasAnswered;
    // Otherwise many matches would save up for one to stall.
    matcher.credit() = std::min(matcher.credit(), timeOfStep * matcher.leastSteps() + shortestTurn);
    return matcher;
}

NEVER_INLINE bool LinearFallback::takeTurn(const Match& match, bool isExpectedToAnswer)
{
    auto& matcher = enter(match);
    double share = Options::regExpLinearEngineTimeShare();
    Seconds earnings = std::exchange(m_earnings, { });
    // Some of it is an estimate.
    if (Options::useRegExpLinearEngineClock())
        earnings = std::min(earnings, (m_endOfLap - m_endOfTurn) * share);
    m_shortestTurn = shortestTurn;

    // Most long searches take linear time, which is a few nanoseconds for a character. But the hard part of a subject can be short.
    auto& account = matcher.account();
    account.earnings += earnings;
    Seconds linearTime = 25_ns * match.subject.length();
    account.isSuspect |= timeOfSlice * m_slices > linearTime || account.earnings > linearTime * share + shortestTurn * 2;
    account.savings += account.isSuspect ? earnings : earnings / 8;
    // The turns of a search get longer. Otherwise each of its matches could be over before it has earned enough.
    if (account.savings >= std::min(account.earnings / 32, 1_ms))
        matcher.credit() += std::exchange(account.savings, { });

    bool hasAnswer = (isExpectedToAnswer || matcher.credit() >= shortestTurn / 2) && spend(matcher, match, matcher.credit());
    m_endOfTurn = m_endOfLap;
    if (hasAnswer) {
        giveHeadStart(matcher, match);
        didAnswer(matcher, match);
    }
    return hasAnswer;
}

bool LinearFallback::spend(LinearMatcher& matcher, const Match& match, Seconds& credit)
{
    constexpr int64_t minStepsAtOnce = 128;

    JSRegExpResult result = JSRegExpResult::ErrorHitLimit;
    while (result == JSRegExpResult::ErrorHitLimit && credit > timeOfStep * matcher.leastSteps()) {
        int64_t steps = std::min<double>(minStepsAtOnce + credit / (timeOfStep * 2), maxStepsAtOnce());
        result = matcher.advance(match.subject, steps, m_answer);
        m_pool->didUse(matcher);
        steps -= matcher.remainingSteps();
        Seconds estimate = timeOfStep * steps;
        Seconds time = lap(estimate);
        m_counts.stepsOfLinearEngine += steps;
        m_counts.timeOfLinearEngine += time;
        // The thread may have been stopped, and a debt leaves the pattern without protection for many times as long.
        credit -= std::min(time, 1_ms + estimate * 16);
    }
    credit -= timeOfCall;
    if (result == JSRegExpResult::ErrorNoMemory)
        credit = std::min(credit, 0_s);
    return isAnswer(result);
}

// A match of /a*b|a/g may have read the whole subject by the time that it polls, so the linear engine has to answer before backtracking
// begins. It gets what is left of its share for that. If backtracking has been four times as slow since the last head start, it also gets
// twice as long as that took, which is less than that has saved.
void LinearFallback::giveHeadStart(LinearMatcher& matcher, const Match& match)
{
    if (!isOneOfMany(match))
        return;
    auto& account = matcher.account();
    Seconds time = std::max(matcher.credit(), 0_s);
    matcher.credit() -= time;
    if (auto& last = account.headStart; last.begin <= last.end && last.end <= match.start) {
        Seconds timeOfLinearEngine = last.spent * (match.start - last.end) / (last.end - last.begin + 1.0);
        if (timeOfLinearEngine * 4 * Options::regExpLinearEngineTimeShare() < account.earnings - last.earningsBefore)
            time += last.spent * 2;
    }
    unsigned end = std::max<int>(m_answer[1], match.start);
    account.headStart = { .remaining = time, .earningsBefore = account.earnings, .begin = end, .end = end };
}

void LinearFallback::didAnswer(LinearMatcher& matcher, const Match& match)
{
    ++m_counts.answeredByLinearEngine;
    if (!isOneOfMany(match) || (m_answer[0] < 0 ? !match.regExp.sticky() : static_cast<unsigned>(m_answer[1]) == match.subject.length())) {
        matcher.endSearch();
        m_pool->didUse(matcher);
    } else if (matcher.account().headStart.remaining > 0_s)
        match.regExp.setBeginsOnLinearEngine(true);
}

bool LinearFallback::goFirst(const Match& match, Seconds timeLost)
{
    auto& matcher = match.regExp.ensureLinearMatcher();
    auto updateState = makeScopeExit([&] {
        match.regExp.setBeginsOnLinearEngine(matcher.hasHeadStart());
    });
    if (!isOneOfMany(match) || match.start > match.subject.length() || !matcher.hasHeadStart(match.string)) {
        matcher.shortenHeadStarts(timeOfCall);
        return false;
    }

    beginMatch();
    auto& account = enter(match).account();
    auto& headStart = account.headStart;
    Seconds rest = headStart.remaining;
    bool hasAnswer = spend(matcher, match, rest);
    m_endOfTurn = m_endOfLap;
    account.savings += std::min(rest, 0_s);
    if (!hasAnswer) {
        // This has saved nothing, so it comes out of the share.
        account.savings -= std::exchange(headStart.remaining, { });
        return false;
    }
    rest -= timeLost;
    headStart.spent += std::exchange(headStart.remaining, rest) - rest;
    headStart.end = std::max<int>(m_answer[1], match.start);
    didAnswer(matcher, match);
    return true;
}

// By steps, so that a match that takes no more gets its answer however slow the machine is.
bool LinearFallback::finish(const Match& match, int64_t maxSteps)
{
    auto& matcher = enter(match);
    if (!matcher.compileAtAnyCost())
        return false;
    int64_t stepsBefore = matcher.stepsOfMatch();
    JSRegExpResult result = JSRegExpResult::ErrorHitLimit;
    // Where test() finds a match, exec() has to find its captures.
    while (result == JSRegExpResult::ErrorHitLimit && (matcher.stepsOfMatch() < maxSteps || matcher.knowsThereIsMatch()))
        result = matcher.advance(match.subject, maxStepsAtOnce(), m_answer);
    int64_t steps = matcher.stepsOfMatch() - stepsBefore;
    m_counts.stepsOfLinearEngine += steps;
    m_counts.timeOfLinearEngine += lap(timeOfStep * steps);
    if (isAnswer(result))
        didAnswer(matcher, match);
    else
        matcher.endSearch();
    m_pool->didUse(matcher);
    return isAnswer(result);
}

void LinearFallback::giveUp(const Match& match, bool isFirstPoll)
{
    if (Options::useRegExpLinearFallback()) {
        if (isFirstPoll) {
            countAsOverBudget(match, m_counts);
            beginMatch();
        }
        // In all but huge subjects, that is within the share of the time that generated code takes to reach matchLimit.
        if (finish(match, (1 << 21) + 4LL * match.subject.length()))
            return;
    }
    ++m_counts.givenUp;
    m_answer.fill(-1, 2);
}

bool LinearFallback::matchAtAnyCost(const Match& match)
{
    beginMatch();
    return match.start <= match.subject.length() && finish(match, std::numeric_limits<int64_t>::max());
}

MatchResult LinearFallback::takeAnswer(int* output)
{
    if (output)
        memcpySpan(unsafeMakeSpan(output, m_answer.size()), m_answer.span());
    return m_answer[0] < 0 ? MatchResult::failed() : MatchResult(m_answer[0], m_answer[1]);
}

struct ConcurrentLinearFallback {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(ConcurrentLinearFallback);

    explicit ConcurrentLinearFallback(const RegExp& regExp)
        : matcher(regExp.pattern(), regExp.flags())
    {
    }

    RegExpFallbackCounts counts;
    LinearMatcher matcher;
    LinearFallback fallback { counts, &matcher };
};

ConcurrentMatchingContextHolder::ConcurrentMatchingContextHolder(VM& vm, RegExp* regExp, MatchFrom matchFrom, JSString*, unsigned start, bool needsCaptures)
    : MatchingContextHolder(vm, regExp, matchFrom, nullptr, start, needsCaptures)
    , regExp(*regExp)
{
    m_isConcurrent = true;
}

ConcurrentMatchingContextHolder::~ConcurrentMatchingContextHolder() = default;

static NEVER_INLINE LinearFallback& ensureConcurrentFallback(ConcurrentMatchingContextHolder& context)
{
    if (!context.fallback)
        context.fallback = makeUnique<ConcurrentLinearFallback>(context.regExp);
    return context.fallback->fallback;
}

LinearFallback* LinearFallback::of(MatchingContextHolder& context)
{
    if (context.vm()) [[likely]]
        return &context.vm()->regExpCache()->ensureLinearFallback();
    return context.isConcurrent() ? &ensureConcurrentFallback(static_cast<ConcurrentMatchingContextHolder&>(context)) : nullptr;
}

static LinearFallback::Match matchOf(MatchingContextHolder& context, StringView subject)
{
#if ENABLE(AOT)
    if (context.isOfStub())
        return { AOT::regExpOfStub(context), subject, context.string(), context.start(), true };
#endif
    RegExp& regExp = context.vm() ? *context.vm()->m_executingRegExp : static_cast<ConcurrentMatchingContextHolder&>(context).regExp;
    return { regExp, subject, context.string(), context.start(), context.needsCaptures() };
}

unsigned LinearFallback::poll(MatchingContextHolder& context, StringView subject, unsigned slicesOverrun)
{
    auto* fallback = of(context);
    if (!fallback)
        return context.takeIsFirstPoll() ? maxSlicesBetweenPolls : 0;
    return fallback->poll(matchOf(context, subject), context.takeIsFirstPoll(), slicesOverrun);
}

void LinearFallback::giveUp(MatchingContextHolder& context, StringView subject)
{
    if (auto* fallback = of(context))
        fallback->giveUp(matchOf(context, subject), context.takeIsFirstPoll());
}

MatchResult LinearFallback::takeAnswer(MatchingContextHolder& context, int* output)
{
    auto* fallback = of(context);
    if (!fallback)
        return { static_cast<size_t>(JSRegExpResult::JITCodeFailure), 0 };
    return fallback->takeAnswer(output);
}

} } // namespace JSC::Yarr
