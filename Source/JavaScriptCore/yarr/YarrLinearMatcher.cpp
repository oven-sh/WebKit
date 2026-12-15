#include "config.h"
#include "YarrLinearMatcher.h"

#include "AOTRemovableFeature.h"
#include "JSCInlines.h"
#include "Options.h"
#include "RegExpCache.h"
#include "YarrJIT.h"
#include "YarrLinearBacktracker.h"
#include <wtf/DataLog.h>
#include <wtf/Scope.h>
#include <wtf/SetForScope.h>
#include <wtf/TZoneMallocInlines.h>

namespace JSC { namespace Yarr {

WTF_MAKE_TZONE_ALLOCATED_IMPL(LinearMatcher);
WTF_MAKE_TZONE_ALLOCATED_IMPL(LinearMatcherPool);

#if ENABLE(YARR_JIT)
YarrCodeBlock::YarrCodeBlock(RegExp* regExp)
    : m_regExp(regExp)
{
}

YarrCodeBlock::~YarrCodeBlock() = default;
#endif

LinearMatcherPool::~LinearMatcherPool()
{
    clear();
}

void LinearMatcherPool::clear()
{
    while (!m_matchers.isEmpty())
        evictLeastRecentlyUsed();
}

void LinearMatcherPool::didUse(LinearMatcher& matcher)
{
    if (matcher.m_pool)
        remove(matcher);
    if (!matcher.isCompiled())
        return;
    size_t size = matcher.estimatedSizeInBytes();
    while (!m_matchers.isEmpty() && m_sizeInBytes + size > Options::regExpLinearMemoryLimit())
        evictLeastRecentlyUsed();

    matcher.m_pool = this;
    matcher.m_sizeInPool = size;
    m_sizeInBytes += size;
    m_matchers.append(&matcher);
}

void LinearMatcherPool::forgetDeadSubjects()
{
    for (LinearMatcher* matcher = m_matchers.head(); matcher; matcher = matcher->next()) {
        if (!matcher->forgetDeadSubjects())
            continue;
        size_t size = matcher->estimatedSizeInBytes();
        m_sizeInBytes += size - matcher->m_sizeInPool;
        matcher->m_sizeInPool = size;
    }
}

void LinearMatcherPool::remove(LinearMatcher& matcher)
{
    ASSERT(matcher.m_pool == this);
    matcher.m_pool = nullptr;
    m_sizeInBytes -= matcher.m_sizeInPool;
    m_matchers.remove(&matcher);
}

void LinearMatcherPool::evictLeastRecentlyUsed()
{
    LinearMatcher& matcher = *m_matchers.head();
    remove(matcher);
    matcher.forgetPattern();
}

static constexpr unsigned maxLinearInstructions = 1 << 18;
static constexpr int64_t growthOfPreferredBacktracking = 2;
// How often the share of the table or of the automata can be halved. The next match may be one that only they can finish.
static constexpr int maxDistrust = 6;

// What the matches in one subject share.
struct LinearMatcher::Search {
    // Nothing tells that a search was abandoned. Looking for it costs the other matches less than it has cost itself.
    void waitForNextMatch() { otherMatchesToWait = length / 8 + 1; }
    bool hasFullTable() const { return table && table->isFull(); }
    // A single match can spend the budget of the whole subject. Where none has read far, others in other places may stay within theirs.
    bool isOverBudget() const { return (hasReadFar ? 2 * waste : waste / 2) > static_cast<int64_t>(length) << Options::regExpBacktrackingStepsPerCharacterLog2(); }
    // The work for a match that is given up is mostly lost. The next often needs the same, and its own waste would get the table no further.
    bool tableHasCredit() const { return table->steps() + 2 * stepsGivenUp < credit; }
    bool tableGoesFirst() const { return hasFullTable() && isOverBudget() && tableHasCredit(); }
    bool goesFirst() const { return allowanceToGoFirst || tableGoesFirst(); }
    void preferBacktracking(int64_t allowance)
    {
        allowanceToGoFirst = allowance;
        lossesOfBacktracking = 0;
    }
    void distrustBacktracking()
    {
        allowanceToGoFirst = 0;
        matchesToWaitForBacktracking = 2U << std::min(lossesOfBacktracking++, 16U);
    }
    void didFillTable() { trust = std::min(trust + hasReadFar, 3); }
    void didMatchWithTable(bool hasMatched, int64_t steps)
    {
        if (!hasReadFar) {
            // Paths through a counted loop meet after as many matches as its count. It takes many to tell that they never do, as in /(?=(.{300}))/g.
            constexpr int patience = 256;
            lossesOfTable = std::clamp(lossesOfTable + (hasMatched && steps <= wasteOfMatch ? -1 : 1), 0, patience + maxDistrust);
            trust = std::min(patience - lossesOfTable, 0);
            return;
        }
        constexpr int maxTrust = 10;
        // The waste of this match says little if the table has answered early.
        wasteOfHardMatch = std::max(wasteOfMatch, wasteOfHardMatch - wasteOfHardMatch / 16);
        // The first path through a long lookaround is an investment too. Later ones end where they meet it.
        if (hasMatched && steps <= 4 * wasteOfHardMatch)
            trust = std::min(trust + 1, maxTrust);
        else if (std::exchange(hasRetraced, true))
            trust = std::max(std::min(trust, 0) - 1, -maxDistrust);
    }

    unsigned length;
    unsigned otherMatchesToWait { 0 };
    Weak<JSString> string { };
    // All the steps that backtracking has wasted in the subject.
    int64_t waste { 0 };
    // Each waste times 2^trust. The steps of the table may reach it.
    int64_t credit { 0 };
    // What was wasted is only a first guess at what the table may cost: a step can take very different times. It counts for more
    // with each turn while the table is filled, and while it answers with less work than backtracking, and for less when it does not.
    int trust { 0 };
    bool hasRetraced { false };
    int64_t wasteOfMatch { 0 };
    bool hasReadFar { false };
    int64_t wasteOfHardMatch { 0 };
    int64_t stepsToFillTable { 0 };
    // Of the last match that the table began, or 0 if it has answered that.
    int64_t stepsGivenUp { 0 };
    // Where each match reads far, but does not repeat itself, backtracking is the fastest. This is what it needed, or 0 if it is not.
    int64_t allowanceToGoFirst { 0 };
    unsigned lossesOfBacktracking { 0 };
    unsigned matchesToWaitForBacktracking { 0 };
    // In a row. What automata have built is kept, so it takes a few to tell that they are not worth it.
    unsigned lossesOfAutomata { 0 };
    // Less its wins. They count only until a match has read far.
    int lossesOfTable { 0 };
    std::unique_ptr<LinearTable> table { };
    std::unique_ptr<LinearBacktracker> backtracker { };
    bool isOutOfMemory { false };
    // Backtracking has given up, so nothing is gained by giving up a path.
    bool isAlone { false };
};

// What the turns of one match share.
struct LinearMatcher::Progress {
    Search search;
    MatchResult bounds { MatchResult::failed() };
};

// It begins in debt for compiling, so that a RegExp that overruns its budget once by a little is never compiled.
LinearMatcher::LinearMatcher(StringView source, OptionSet<Flags> flags)
    : m_source(source)
    , m_flags(flags)
{
    payForCompiling(64 + 2 * static_cast<uint64_t>(source.length()));

    // The code of an image runs without the tables of Unicode properties. Parsing its source would end the process.
    if (isFeatureRemoved(RemovableFeature::RegExpUnicodeProperties) && flags.containsAny({ Flags::Unicode, Flags::UnicodeSets }))
        m_isUnsupported = source.containsIgnoringASCIICase("\\p{"_s);
}

LinearMatcher::~LinearMatcher()
{
    if (m_pool)
        m_pool->remove(*this);
}

void LinearMatcher::forgetPattern()
{
    m_searches.clear();
    m_automata.clear();
    m_pattern = nullptr;
    m_patternSizeInBytes = 0;
    m_credit = std::min<int64_t>(m_credit, 0);
    payForCompiling(m_instructionsPaidFor);
}

static constexpr uint64_t stepsToCompileInstruction = 64;

void LinearMatcher::payForCompiling(uint64_t instructions)
{
    m_instructionsPaidFor = std::min<uint64_t>(instructions, maxLinearInstructions);
    m_credit -= stepsToCompileInstruction * m_instructionsPaidFor;
}

void LinearMatcher::earn(Search& search, int64_t waste)
{
    int64_t creditForTable = search.trust < 0 ? waste >> -search.trust : std::min(waste, ampleSteps >> search.trust) << search.trust;
    search.waste = std::min(search.waste + waste, ampleSteps);
    search.wasteOfMatch = std::min(search.wasteOfMatch + waste, ampleSteps / 4);
    if (4 * search.wasteOfMatch >= search.length && !std::exchange(search.hasReadFar, true))
        search.trust = 0;
    // Otherwise many cheap matches would save up for one that backtracking does far better.
    constexpr int64_t maxSavings = 1 << 20;
    m_credit = std::min(m_credit, maxSavings) + (waste >> std::min<unsigned>(search.lossesOfAutomata / 8, maxDistrust));
    search.credit = std::min(search.credit + creditForTable, ampleSteps);
}

bool LinearMatcher::compileAtAnyCost()
{
    m_credit = ampleSteps;
    return tryCompile();
}

bool LinearMatcher::tryCompile()
{
    while (!m_pattern && !m_isUnsupported && m_credit >= 0) {
        m_stepCount += stepsToCompileInstruction * m_instructionsPaidFor;
        auto pattern = LinearPattern::compile(m_source, m_flags, m_instructionsPaidFor);
        if (pattern) {
            dataLogLnIf(Options::verboseRegExpLinearEngine(), "Linear engine: compiled /", m_source, "/");
            m_pattern = WTF::move(*pattern);
            m_patternSizeInBytes = m_pattern->estimatedSizeInBytes();
            m_automata.grow(m_pattern->programCount());
        } else if (pattern.error() == LinearCompileFailure::TooLarge && m_instructionsPaidFor < maxLinearInstructions) {
            // Counted repetition is unrolled, so a short source can ask for any number of instructions.
            payForCompiling(4 * m_instructionsPaidFor);
        } else {
            dataLogLnIf(Options::verboseRegExpLinearEngine(), "Linear engine: unsupported (", pattern.error(), ") /", m_source, "/");
            m_isUnsupported = pattern.error() != LinearCompileFailure::OutOfStack;
            forgetPattern();
        }
    }
    return isCompiled();
}

bool LinearMatcher::forgetDeadSubjects()
{
    return m_searches.removeAllMatching([](const Search& search) { return !search.string; });
}

size_t LinearMatcher::findSearch(const Request& request)
{
    forgetDeadSubjects();
    if (!request.string)
        return notFound;
    return m_searches.findIf([&](const Search& search) { return search.string.get() == request.string && search.length == request.subject.length(); });
}

// Most matches from the start of a subject are the only one in it.
static bool isOneOfMany(const LinearMatcher::Request& request)
{
    return request.string && request.start;
}

bool LinearMatcher::endsSearch(const Request& request, MatchResult result) const
{
    return result ? result.end == request.subject.length() : !m_flags.contains(Flags::Sticky);
}

MatchResult LinearMatcher::continueSearch(const Request& request, const Invocable<MatchResult(Progress&)> auto& match)
{
    // Searches nest where a replacer uses the same pattern.
    constexpr size_t maxSearches = 4;

    if (request.start > request.subject.length())
        return MatchResult::failed();

    Progress progress { { request.subject.length() } };
    Search& search = progress.search;
    if (size_t index = findSearch(request); index != notFound) {
        search = WTF::move(m_searches[index]);
        m_searches.removeAt(index);
        search.wasteOfMatch = 0;
        search.matchesToWaitForBacktracking -= !!search.matchesToWaitForBacktracking;
    }

    MatchResult result = match(progress);

    if (m_isUnsupported || !isOneOfMany(request) || endsSearch(request, result))
        return result;
    ASSERT(request.string->length() == search.length);
    if (!search.string)
        search.string = Weak<JSString>(request.string);
    search.waitForNextMatch();
    if (search.table && search.table->estimatedSizeInBytes() > Options::regExpLinearMemoryLimit() / maxSearches)
        m_searches.clear();
    else if (m_searches.size() == maxSearches) {
        size_t shortest = std::ranges::min_element(m_searches, { }, &Search::length) - m_searches.begin();
        // Its loss counts as many other matches, or long searches that are over would keep their places. One that has wasted little is no loss.
        int64_t charactersWasted = m_searches[shortest].waste >> Options::regExpBacktrackingStepsPerCharacterLog2();
        unsigned matches = std::min<int64_t>(m_searches[shortest].length, charactersWasted) / 64 + 1;
        m_searches.removeAt(shortest);
        m_searches.removeAllMatching([&](Search& other) { return !(other.otherMatchesToWait -= std::min(matches, other.otherMatchesToWait)); });
    }
    m_searches.append(WTF::move(search));
    return result;
}

// With backreferences the work need not be linear either. Where it turns out not to be, more turns would only multiply it.
bool LinearMatcher::isOfUse(const Search& search) const
{
    if (!m_pattern || !m_pattern->hasBackReferences)
        return !m_isUnsupported;
    if (search.isOutOfMemory)
        return false;
    // Each of a few texts takes a pass over the subject, and until all have had theirs it looks as if they were many.
    if (!m_pattern->backtrackerIsLinear && search.backtracker && !search.backtracker->isOfUse())
        return search.waste < (1 << 16) + 16LL * search.length;
    // What the table is saving up has not had its chance yet.
    int64_t spent = search.stepsGivenUp ? search.table->steps() : search.waste;
    return spent < (1 << 24) + (m_pattern->backtrackerIsLinear ? 4096LL : 512LL) * search.length;
}

// While the table has a chance, it is the better choice: it can be the only one that makes all the matches linear together.
bool LinearMatcher::mayPreferBacktracking(const Search& search) const
{
    if (!isCompiled() || !search.isOverBudget())
        return false;
    return m_pattern->hasBackReferences ? !isOfUse(search) : search.trust < 0 || search.isOutOfMemory;
}

// Either engine can be the slower one by any factor, so they take turns. This one gets as many steps as
// backtracking has just wasted, and backtracking then gets a multiple of that.
MatchResult LinearMatcher::takeTurns(const Request& request, unsigned furthestOffset, RegExpFallbackCounts& counts, const Backtrack& backtrack)
{
    constexpr int64_t growth = 4;
    ++counts.overBudget;

    return continueSearch(request, [&](Progress& progress) {
        int64_t allowance = std::max(Options::regExpBacktrackingAllowance(), 1);
        // Most likely it has only read beyond its end (overdraftOfMatch()), and backtracking finds it again sooner than anything else.
        bool passes = isOneOfMany(request) && !progress.search.isOverBudget();
        while (furthestOffset != offsetNoMatch) {
            int64_t credit = allowance + (static_cast<int64_t>(furthestOffset - request.start) << Options::regExpBacktrackingStepsPerCharacterLog2());
            bool prefersBacktracking = false;
            if (std::exchange(passes, false))
                earn(progress.search, credit);
            else if (isOneOfMany(request) && mayPreferBacktracking(progress.search) && !progress.search.matchesToWaitForBacktracking) {
                prefersBacktracking = true;
                earn(progress.search, credit);
            } else if (isOfUse(progress.search)) {
                if (auto result = takeTurn(request, progress, credit)) {
                    ++counts.answeredByLinearEngine;
                    return *result;
                }
            }
            allowance = isOfUse(progress.search) ? std::min((prefersBacktracking ? growthOfPreferredBacktracking : growth) * credit, ampleSteps) : ampleSteps;
            MatchResult result = backtrack(allowance);
            bool hasAnswered = result.start != static_cast<size_t>(JSRegExpResult::ErrorHitLimit);
            if (prefersBacktracking) {
                if (hasAnswered)
                    progress.search.preferBacktracking(allowance);
                else
                    progress.search.distrustBacktracking();
            }
            if (hasAnswered)
                return result;
            furthestOffset = result.end;
        }

        // Backtracking alone reports no match here. Going on without end could take minutes for a pattern with a huge NFA.
        auto result = takeLastTurns(request, progress, matchLimit + 64LL * request.subject.length());
        earn(progress.search, matchLimit);
        ++(result ? counts.answeredByLinearEngine : counts.givenUp);
        return result.value_or(MatchResult::failed());
    });
}

std::optional<MatchResult> LinearMatcher::takeLastTurns(const Request& request, Progress& progress, int64_t maxCredit)
{
    SetForScope isAlone(progress.search.isAlone, true);
    for (int64_t credit = 4096 + static_cast<int64_t>(request.subject.length()); credit < ampleSteps; credit *= 2) {
        progress.search.trust = 0;
        progress.search.lossesOfAutomata = 0;
        if (auto result = takeTurn(request, progress, credit))
            return result;
        // test() would find these bounds, so exec() has to find the captures.
        if (credit >= maxCredit && !progress.bounds)
            break;
    }
    return std::nullopt;
}

MatchResult LinearMatcher::matchAtAnyCost(const Request& request, RegExpFallbackCounts& counts, const Backtrack& backtrack)
{
    return continueSearch(request, [&](Progress& progress) {
        auto result = takeLastTurns(request, progress, ampleSteps);
        counts.answeredByLinearEngine += !!result;
        return result ? *result : backtrack(unlimitedSteps);
    });
}

bool LinearMatcher::wantsToGoFirst() const
{
    return std::ranges::any_of(m_searches, &Search::goesFirst);
}

std::optional<MatchResult> LinearMatcher::tryToGoFirst(const Request& request, RegExpFallbackCounts& counts, const Backtrack& backtrack)
{
    m_searches.removeAllMatching([](Search& search) { return !search.otherMatchesToWait--; });
    size_t index = findSearch(request);
    if (index == notFound || request.start > request.subject.length() || !m_searches[index].goesFirst())
        return std::nullopt;

    Search& search = m_searches[index];
    std::optional<MatchResult> result;
    if (int64_t allowance = search.allowanceToGoFirst) {
        // It has none where this engine is of no use.
        bool hasBudget = allowance < ampleSteps;
        if (hasBudget) {
            // The table may do better further on, and still gets its share.
            search.wasteOfMatch = 0;
            earn(search, allowance / growthOfPreferredBacktracking);
            if (search.tableGoesFirst())
                result = takeTurnOfTable(request, search);
            counts.answeredByLinearEngine += !!result;
            if (search.trust >= 0)
                search.allowanceToGoFirst = 0;
        }
        if (!result) {
            result = backtrack(allowance);
            if (result->start == static_cast<size_t>(JSRegExpResult::ErrorHitLimit)) {
                search.distrustBacktracking();
                return takeTurns(request, result->end, counts, backtrack);
            }
        }
        counts.overBudget += hasBudget;
    } else {
        result = matchWithTable(request, search);
        counts.answeredByLinearEngine += !!result;
    }
    if (result && endsSearch(request, *result))
        m_searches.removeAt(index);
    else if (result)
        m_searches[index].waitForNextMatch();
    return result;
}

std::optional<MatchResult> LinearMatcher::takeTurnOfTable(const Request& request, Search& search)
{
    int64_t steps = search.table ? search.table->steps() : 0;
    bool wasFull = search.hasFullTable();
    auto result = matchWithTable(request, search);
    // Work with backreferences need not be linear, so it never gets more than its share.
    if (!m_pattern->hasBackReferences) {
        if (!wasFull)
            search.didFillTable();
        else if (search.table->steps() > steps)
            search.didMatchWithTable(!!result, search.table->steps() - steps);
    }
    return result;
}

// The automata read only as far as they must, and serve every subject. The table never has too many states, and serves every match in its subject.
std::optional<MatchResult> LinearMatcher::takeTurn(const Request& request, Progress& progress, int64_t credit)
{
    Search& search = progress.search;
    bool prefersTable = search.hasFullTable() || (isOneOfMany(request) && search.isOverBudget());
    earn(search, credit);
    if (!tryCompile())
        return std::nullopt;
    auto tryTable = [&] {
        return takeTurnOfTable(request, search);
    };
    auto tryAutomata = [&] {
        auto result = matchWithAutomata(request, progress);
        // While little is wasted, what they build may soon be complete, and it serves other subjects too.
        search.lossesOfAutomata = result || !(search.hasReadFar || search.isOverBudget()) ? 0 : search.lossesOfAutomata + 1;
        return result;
    };
    if (auto result = prefersTable ? tryTable() : tryAutomata())
        return result;
    return prefersTable ? tryAutomata() : tryTable();
}

void LinearMatcher::numberDuplicateGroups(std::span<int> output) const
{
    auto& groups = m_pattern->duplicateNamedGroupForSubpatternId;
    zeroSpan(output.subspan(m_pattern->tagCount));
    for (unsigned id = 1; id < groups.size(); ++id) {
        if (groups[id] && output[2 * id] >= 0)
            output[m_pattern->tagCount + groups[id] - 1] = id;
    }
}

ALWAYS_INLINE LinearAutomaton& LinearMatcher::ensureAutomaton(unsigned index, LinearAutomaton::Goal goal)
{
    bool captures = goal == LinearAutomaton::Goal::Capture;
    auto& automaton = captures ? m_automata[index].capturer : m_automata[index].finder;
    if (automaton) [[likely]]
        return *automaton;
    if (index == m_pattern->indexOfBody())
        automaton = makeUnique<LinearAutomaton>(*this, m_pattern->body, goal, captures ? 2 : 0, captures ? m_pattern->tagCount : 2, Options::regExpLinearCacheSize());
    else {
        auto& lookaround = m_pattern->lookarounds[index];
        automaton = makeUnique<LinearAutomaton>(*this, lookaround.body, goal, lookaround.firstTag, captures ? lookaround.endTag : lookaround.firstTag, Options::regExpLinearCacheSize() / m_pattern->lookarounds.size());
    }
    return *automaton;
}

JSRegExpResult LinearMatcher::testLookaround(unsigned index, StringView subject, unsigned position)
{
    constexpr unsigned stepsPerQuery = 8;
    m_credit -= stepsPerQuery;
    if (m_credit < 0)
        return JSRegExpResult::ErrorHitLimit;
    if (m_currentTable && m_currentTable->isFull(index))
        return m_currentTable->isStart(index, position) ? JSRegExpResult::Match : JSRegExpResult::NoMatch;
    return ensureAutomaton(index, LinearAutomaton::Goal::Test).run(subject, position, { });
}

std::optional<MatchResult> LinearMatcher::matchWithAutomata(const Request& request, Progress& progress)
{
    if (m_pattern->hasBackReferences || !Options::useRegExpLinearAutomata())
        return std::nullopt;

    SetForScope tableScope(m_currentTable, progress.search.table.get());
    auto countSteps = makeScopeExit([this, credit = m_credit] { m_stepCount += credit - m_credit; });
    StringView subject = request.subject;
    if (!progress.bounds) {
        unsigned start = request.start;
        if (subject.length() - start > m_pattern->maxDistanceFromEnd) {
            start = subject.length() - m_pattern->maxDistanceFromEnd;
            start -= m_pattern->splitsPair(subject, start);
        }
        std::array<int, 2> bounds;
        JSRegExpResult result = ensureAutomaton(m_pattern->indexOfBody(), LinearAutomaton::Goal::Search).run(subject, start, bounds);
        if (result != JSRegExpResult::Match)
            return result == JSRegExpResult::NoMatch ? std::optional { MatchResult::failed() } : std::nullopt;
        progress.bounds = MatchResult(bounds[0], bounds[1]);
    }
    if (request.output.empty())
        return progress.bounds;

    auto capture = [&](unsigned program, unsigned position) {
        RELEASE_ASSERT(position <= subject.length());
        JSRegExpResult result = ensureAutomaton(program, LinearAutomaton::Goal::Capture).run(subject, position, request.output);
        RELEASE_ASSERT(result != JSRegExpResult::NoMatch);
        return result == JSRegExpResult::Match;
    };
    if (m_pattern->tagCount > 2) {
        if (m_pattern->hasTooManyTagsForAutomata || !capture(m_pattern->indexOfBody(), progress.bounds.start) || !m_pattern->captureInLookarounds(m_pattern->body, request.output, capture))
            return std::nullopt;
        numberDuplicateGroups(request.output);
    }
    request.output[0] = progress.bounds.start;
    request.output[1] = progress.bounds.end;
    return progress.bounds;
}

std::optional<MatchResult> LinearMatcher::matchWithTable(const Request& request, Search& search)
{
    if (!search.table && !search.isOutOfMemory && search.credit >= LinearTable::leastStepsToFill(*m_pattern, search.length)) {
        search.table = LinearTable::tryCreate(*m_pattern, search.length);
        search.isOutOfMemory = !search.table;
    }
    int64_t stepsBefore = search.table ? search.table->steps() : 0;
    auto countSteps = [&] { m_stepCount += search.table ? search.table->steps() - stepsBefore : 0; };
    auto countStepsAtExit = makeScopeExit(countSteps);
    bool wasFull = search.hasFullTable();
    if (!search.table || !search.table->fill(request.subject, search.credit))
        return std::nullopt;
    if (!wasFull)
        search.stepsToFillTable = search.table->steps();
    if (!search.tableHasCredit() && (search.hasReadFar || search.stepsGivenUp || search.trust < 0) && !search.isAlone)
        return std::nullopt;
    search.stepsGivenUp = 0;
    auto giveUp = [&search, steps = search.table->steps()] {
        search.stepsGivenUp = search.table->steps() - steps;
        return std::nullopt;
    };

    std::array<int, 2> bounds;
    std::span<int> output = request.output.empty() ? bounds : request.output;
    // A path that is given up would have to begin again, so it may run into debt, by about what it took to fill the table. Where no
    // match reads far, the table only finishes matches that are over budget.
    auto maxStepsForPath = [&] {
        int64_t maxDebt = search.hasReadFar ? 2 * search.stepsToFillTable + 64LL * search.length : 16 * search.wasteOfMatch;
        return search.isAlone ? std::numeric_limits<int64_t>::max() : std::max(search.credit, search.table->steps() + maxDebt);
    };
    int64_t maxSteps = maxStepsForPath();
    auto capture = [&](unsigned program, unsigned position) {
        RELEASE_ASSERT(search.table->isStart(program, position));
        return search.table->retrace(request.subject, program, position, output, maxSteps);
    };
    if (m_pattern->hasBackReferences) {
        if (!search.backtracker)
            search.backtracker = makeUnique<LinearBacktracker>(*m_pattern, *search.table);
        JSRegExpResult result = search.backtracker->search(request.subject, request.start, output, search.credit);
        if (result == JSRegExpResult::ErrorNoMemory) {
            countSteps();
            search.backtracker = nullptr;
            search.table = nullptr;
            search.isOutOfMemory = true;
            return std::nullopt;
        }
        if (result != JSRegExpResult::Match)
            return result == JSRegExpResult::NoMatch ? std::optional { MatchResult::failed() } : giveUp();
        maxSteps = maxStepsForPath();
    } else {
        auto start = search.table->findStartOfMatch(request.start);
        if (!start)
            return MatchResult::failed();
        output[0] = *start;
        if (!capture(m_pattern->indexOfBody(), *start))
            return giveUp();
    }
    if (!request.output.empty()) {
        if (!m_pattern->captureInLookarounds(m_pattern->body, output, capture))
            return giveUp();
        numberDuplicateGroups(output);
    }
    return MatchResult(output[0], output[1]);
}

size_t LinearMatcher::estimatedSizeInBytes() const
{
    auto sizeOf = [](auto& part) -> size_t {
        return part ? part->estimatedSizeInBytes() : 0;
    };
    size_t size = sizeof(*this) + m_patternSizeInBytes + capacityInBytes(m_automata, m_searches);
    for (auto& automata : m_automata)
        size += sizeOf(automata.finder) + sizeOf(automata.capturer);
    for (auto& search : m_searches)
        size += sizeOf(search.table) + sizeOf(search.backtracker);
    return size;
}

} } // namespace JSC::Yarr
