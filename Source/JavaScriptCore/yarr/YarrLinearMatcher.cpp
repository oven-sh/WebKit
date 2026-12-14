#include "config.h"
#include "YarrLinearMatcher.h"

#include "AOTRemovableFeature.h"
#include "JSCInlines.h"
#include "Options.h"
#include "YarrJIT.h"
#include "YarrLinearBacktracker.h"
#include <wtf/DataLog.h>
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

// What the matches in one subject share.
struct LinearMatcher::Search {
    // Nothing tells that a search was abandoned. Looking for it costs the other matches less than it has cost itself.
    void waitForNextMatch() { otherMatchesToWait = length / 8 + 1; }
    bool hasFullTable() const { return table && table->isFull(); }
    // A single match can spend the budget of the whole subject.
    bool isOverBudget() const { return credit > 2 * (static_cast<int64_t>(length) << Options::regExpBacktrackingStepsPerCharacterLog2()); }
    bool goesFirst() const { return hasFullTable() && isOverBudget() && table->steps() < credit; }

    unsigned length;
    unsigned otherMatchesToWait { 0 };
    Weak<JSString> string { };
    // All that backtracking has wasted in the subject. The steps of the table may reach it.
    int64_t credit { 0 };
    std::unique_ptr<LinearTable> table { };
    std::unique_ptr<LinearBacktracker> backtracker { };
    bool isOutOfMemory { false };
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

void LinearMatcher::payForCompiling(uint64_t instructions)
{
    constexpr unsigned stepsPerInstruction = 64;
    m_instructionsPaidFor = std::min<uint64_t>(instructions, maxLinearInstructions);
    m_credit -= stepsPerInstruction * instructions;
}

void LinearMatcher::earn(Search& search, int64_t credit)
{
    // Otherwise many cheap matches would save up for one that backtracking does far better.
    constexpr int64_t maxSavings = 1 << 20;
    m_credit = std::min(m_credit, maxSavings) + credit;
    search.credit = std::min(search.credit + credit, ampleSteps);
}

bool LinearMatcher::compileAtAnyCost()
{
    m_credit = ampleSteps;
    return tryCompile();
}

bool LinearMatcher::tryCompile()
{
    while (!m_pattern && !m_isUnsupported && m_credit >= 0) {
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

size_t LinearMatcher::findSearch(const Request& request)
{
    m_searches.removeAllMatching([](const Search& search) { return !search.string; });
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
    else if (m_searches.size() == maxSearches)
        m_searches.removeAt(std::ranges::min_element(m_searches, { }, &Search::length) - m_searches.begin());
    m_searches.append(WTF::move(search));
    return result;
}

// With backreferences the work need not be linear either. Where it turns out not to be, more turns would only multiply it.
bool LinearMatcher::isOfUse(const Search& search) const
{
    if (m_pattern && m_pattern->hasBackReferences)
        return !search.isOutOfMemory && search.credit < (1 << 24) + 512LL * search.length;
    return !m_isUnsupported;
}

// Either engine can be the slower one by any factor, so they take turns. This one gets as many steps as
// backtracking has just wasted, and backtracking then gets a multiple of that.
MatchResult LinearMatcher::takeTurns(const Request& request, unsigned furthestOffset, const Backtrack& backtrack)
{
    constexpr int64_t growth = 4;

    return continueSearch(request, [&](Progress& progress) {
        int64_t allowance = std::max(Options::regExpBacktrackingAllowance(), 1);
        // Most likely it has only read beyond its end (overdraftOfMatch()), and backtracking finds it again sooner than anything else.
        bool passes = isOneOfMany(request) && !progress.search.isOverBudget();
        while (furthestOffset != offsetNoMatch) {
            int64_t credit = allowance + (static_cast<int64_t>(furthestOffset - request.start) << Options::regExpBacktrackingStepsPerCharacterLog2());
            if (std::exchange(passes, false))
                earn(progress.search, credit);
            else if (isOfUse(progress.search)) {
                if (auto result = takeTurn(request, progress, credit))
                    return *result;
            }
            allowance = isOfUse(progress.search) ? std::min(growth * credit, ampleSteps) : ampleSteps;
            MatchResult result = backtrack(allowance);
            if (result.start != static_cast<size_t>(JSRegExpResult::ErrorHitLimit))
                return result;
            furthestOffset = result.end;
        }

        // Backtracking alone reports no match here. Going on without end could take minutes for a pattern with a huge NFA.
        MatchResult result = takeLastTurns(request, progress, matchLimit + 64LL * request.subject.length());
        earn(progress.search, matchLimit);
        return result;
    });
}

MatchResult LinearMatcher::takeLastTurns(const Request& request, Progress& progress, int64_t maxCredit)
{
    for (int64_t credit = 4096 + static_cast<int64_t>(request.subject.length()); credit < ampleSteps; credit *= 2) {
        if (auto result = takeTurn(request, progress, credit))
            return *result;
        // test() would find these bounds, so exec() has to find the captures.
        if (credit >= maxCredit && !progress.bounds)
            break;
    }
    return MatchResult::failed();
}

MatchResult LinearMatcher::matchAtAnyCost(const Request& request)
{
    return continueSearch(request, [&](Progress& progress) { return takeLastTurns(request, progress, ampleSteps); });
}

bool LinearMatcher::wantsToGoFirst() const
{
    return std::ranges::any_of(m_searches, &Search::goesFirst);
}

std::optional<MatchResult> LinearMatcher::tryToGoFirst(const Request& request)
{
    m_searches.removeAllMatching([](Search& search) { return !search.otherMatchesToWait--; });
    size_t index = findSearch(request);
    if (index == notFound || request.start > request.subject.length() || !m_searches[index].goesFirst())
        return std::nullopt;

    auto result = matchWithTable(request, m_searches[index]);
    if (result && endsSearch(request, *result))
        m_searches.removeAt(index);
    else if (result)
        m_searches[index].waitForNextMatch();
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
    if (auto result = prefersTable ? matchWithTable(request, search) : matchWithAutomata(request, progress))
        return result;
    return prefersTable ? matchWithAutomata(request, progress) : matchWithTable(request, search);
}

// Each iteration clears the captures of the one before, so a lookaround's captures are those of the last place where it held.
bool LinearMatcher::captureInLookarounds(const LinearProgram& program, std::span<int> output, const Invocable<bool(unsigned, unsigned)> auto& capture)
{
    for (unsigned index : program.capturingLookarounds) {
        auto& lookaround = m_pattern->lookarounds[index];
        int position = output[lookaround.firstTag];
        if (position >= 0 && !(capture(index, position) && captureInLookarounds(lookaround.body, output, capture)))
            return false;
    }
    return true;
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
        if (m_pattern->hasTooManyTagsForAutomata || !capture(m_pattern->indexOfBody(), progress.bounds.start) || !captureInLookarounds(m_pattern->body, request.output, capture))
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
    if (!search.table || !search.table->fill(request.subject, search.credit))
        return std::nullopt;

    std::array<int, 2> bounds;
    std::span<int> output = request.output.empty() ? bounds : request.output;
    if (m_pattern->hasBackReferences) {
        if (!search.backtracker)
            search.backtracker = makeUnique<LinearBacktracker>(*m_pattern, *search.table);
        JSRegExpResult result = search.backtracker->search(request.subject, request.start, output, search.credit);
        if (result == JSRegExpResult::ErrorNoMemory) {
            search.backtracker = nullptr;
            search.table = nullptr;
            search.isOutOfMemory = true;
        }
        if (result != JSRegExpResult::Match)
            return result == JSRegExpResult::NoMatch ? std::optional { MatchResult::failed() } : std::nullopt;
    } else {
        auto start = search.table->findStartOfMatch(request.start);
        if (!start)
            return MatchResult::failed();
        auto capture = [&](unsigned program, unsigned position) {
            RELEASE_ASSERT(search.table->isStart(program, position));
            search.table->retrace(request.subject, program, position, output);
            return true;
        };
        output[0] = *start;
        capture(m_pattern->indexOfBody(), *start);
        if (!request.output.empty())
            captureInLookarounds(m_pattern->body, output, capture);
    }
    if (!request.output.empty())
        numberDuplicateGroups(output);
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
