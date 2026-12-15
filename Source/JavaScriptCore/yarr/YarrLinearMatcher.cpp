#include "config.h"
#include "YarrLinearMatcher.h"

#include "AOTRemovableFeature.h"
#include "JSCInlines.h"
#include "Options.h"
#include "YarrJIT.h"
#include "YarrLinearBacktracker.h"
#include <wtf/DataLog.h>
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
    ++m_usesSinceCollection;
}

void LinearMatcherPool::forgetDeadSubjects(CollectionScope scope)
{
    // There can be thousands, and only those used last have young subjects.
    size_t uses = std::exchange(m_usesSinceCollection, 0);
    for (LinearMatcher* matcher = m_matchers.tail(); matcher && (scope == CollectionScope::Full || uses--); matcher = matcher->prev()) {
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
// Searches nest where a replacer uses the same pattern.
static constexpr size_t maxSearches = 4;

// What the matches in one subject share.
struct LinearMatcher::Search {
    unsigned length;
    Weak<JSString> string;
    Account account { };
    // The earnings of the searches that have had to leave since it came.
    Seconds displaced { };
    int64_t stepsOfAutomata { 0 };
    int64_t stepsOfTableBeforeMatch { 0 };
    std::unique_ptr<LinearTable> table { };
    std::unique_ptr<LinearBacktracker> backtracker { };
    Attempt attempt { };
    bool isOutOfMemory { false };
};

// Unless counted repetition makes the pattern much larger than its source.
static int64_t stepsToCompile(StringView source, OptionSet<Flags> flags)
{
    constexpr int64_t stepsPerProperty = 1 << 17;
    constexpr int64_t stepsPerSetOperation = 1 << 21;

    int64_t steps = 8192 + 128LL * source.length();
    unsigned depth = 0;
    for (unsigned i = 0; i + 1 < source.length() && flags.containsAny({ Flags::Unicode, Flags::UnicodeSets }); ++i) {
        char16_t character = source[i];
        bool isSetOperation = depth && (character == '[' || ((character == '-' || character == '&') && source[i + 1] == character));
        if (isSetOperation && flags.contains(Flags::UnicodeSets))
            steps += stepsPerSetOperation;
        else if (character == '\\' && isASCIIAlphaCaselessEqual(source[++i], 'p'))
            steps += stepsPerProperty;
        depth += (character == '[') - (character == ']');
    }
    return steps;
}

LinearMatcher::LinearMatcher(StringView source, OptionSet<Flags> flags)
    : m_source(source)
    , m_stepsToCompile(stepsToCompile(source, flags))
    , m_flags(flags)
{
    // The code of an image runs without the tables of Unicode properties. Parsing its source would end the process.
    if (isFeatureRemoved(RemovableFeature::RegExpUnicodeProperties) && flags.containsAny({ Flags::Unicode, Flags::UnicodeSets }) && source.containsIgnoringASCIICase("\\p{"_s))
        m_shortestUnsupportedLength = 0;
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
}

bool LinearMatcher::compileAtAnyCost()
{
    return m_pattern || compile(maxLinearInstructions);
}

// Rounded up, so that subjects cannot make it compile again and again.
unsigned LinearMatcher::lengthToCompileFor() const
{
    return std::bit_ceil(std::max(m_searches.isEmpty() ? 0 : m_searches.last().length, 32u));
}

// True if it has compiled, or may with more instructions.
bool LinearMatcher::compile(uint64_t maxInstructions)
{
    if (isUnsupported())
        return false;
    auto pattern = LinearPattern::compile(m_source, m_flags, lengthToCompileFor(), std::min<uint64_t>(maxInstructions, maxLinearInstructions));
    if (pattern) {
        dataLogLnIf(Options::verboseRegExpLinearEngine(), "Linear engine: compiled /", m_source, "/");
        m_pattern = WTF::move(*pattern);
        m_patternSizeInBytes = m_pattern->estimatedSizeInBytes();
        m_automata.grow(m_pattern->programCount());
        return true;
    }
    if (pattern.error() == LinearCompileFailure::TooLarge && maxInstructions < maxLinearInstructions) {
        // Counted repetition is unrolled, so a short source can ask for any number of instructions.
        m_stepsToCompile *= 2;
        return true;
    }
    dataLogLnIf(Options::verboseRegExpLinearEngine(), "Linear engine: unsupported (", pattern.error(), ") /", m_source, "/");
    if (pattern.error() == LinearCompileFailure::TooLarge) {
        m_shortestUnsupportedLength = lengthToCompileFor();
        m_stepsToCompile = stepsToCompile(m_source, m_flags);
    } else if (pattern.error() == LinearCompileFailure::TooComplex)
        m_shortestUnsupportedLength = 0;
    return false;
}

bool LinearMatcher::forgetDeadSubjects()
{
    return m_searches.removeAllMatching([](const Search& search) { return !search.string; });
}

// Nothing tells that a search is over. One keeps its place until those that it has kept out have earned as much as it has.
void LinearMatcher::makeRoomForSearch()
{
    auto claimOf = [](const Search& search) { return search.account.earnings - search.displaced; };
    auto sizeOf = [](const Search& search) { return search.table ? search.table->estimatedSizeInBytes() : 0; };
    auto isFull = [&] {
        size_t largeTables = std::ranges::count_if(m_searches, [&](auto& search) { return sizeOf(search) > Options::regExpLinearMemoryLimit() / maxSearches; });
        return m_searches.size() == maxSearches || largeTables > 1;
    };
    while (isFull()) {
        auto weakest = std::ranges::min_element(m_searches, { }, claimOf);
        Seconds claim = claimOf(*weakest);
        m_searches.removeAt(weakest - m_searches.begin());
        for (auto& search : m_searches)
            search.displaced += claim;
    }
}

void LinearMatcher::beginMatch(JSString* string, unsigned length, unsigned start, bool needsCaptures)
{
    RELEASE_ASSERT(start <= length);
    if (m_pattern && length > m_pattern->maxLengthOfSubject)
        forgetPattern();
    forgetDeadSubjects();
    size_t index = m_searches.findIf([&](const Search& search) { return search.string.get() == string && search.length == length; });
    if (index == notFound) {
        if (string)
            makeRoomForSearch();
        m_searches.append(Search { length, Weak<JSString>(string) });
    } else if (index != m_searches.size() - 1)
        std::swap(m_searches[index], m_searches.last());
    Search& search = m_searches.last();
    search.stepsOfTableBeforeMatch = search.table ? search.table->steps() : 0;

    m_stepsOfMatch = 0;
    m_leavesCapturesToTable = false;
    m_attempt.phase = Attempt::Phase::New;
    m_attempt.start = start;
    m_attempt.needsCaptures = needsCaptures;
}

bool LinearMatcher::isInMatch(unsigned length, unsigned start, bool needsCaptures) const
{
    return m_attempt.phase != Attempt::Phase::Over && m_attempt.start == start && m_attempt.needsCaptures == needsCaptures && !m_searches.isEmpty() && m_searches.last().length == length;
}

void LinearMatcher::endSearch()
{
    m_searches.removeLast();
}

auto LinearMatcher::account() -> Account&
{
    return m_searches.last().account;
}

bool LinearMatcher::hasHeadStart(JSString* string) const
{
    return m_searches.containsIf([&](const Search& search) { return search.account.headStart.remaining > 0_s && (!string || search.string.get() == string); });
}

void LinearMatcher::shortenHeadStarts(Seconds time)
{
    for (auto& search : m_searches)
        search.account.headStart.remaining -= time;
}

// For one that has searched. Backtracking begins anew behind each match that it finds inside a surrogate pair, and the answer stays the same.
bool LinearMatcher::servesCurrentMatch(const Attempt& attempt) const
{
    unsigned lastStart = m_pattern->triesOneStart ? attempt.start : static_cast<unsigned>(attempt.output[0]);
    return attempt.start <= m_attempt.start && m_attempt.start <= lastStart && attempt.needsCaptures == m_attempt.needsCaptures;
}

bool LinearMatcher::knowsThereIsMatch() const
{
    auto& attemptOfTable = m_searches.last().attempt;
    return m_attempt.phase == Attempt::Phase::Capturing || (attemptOfTable.phase == Attempt::Phase::Capturing && servesCurrentMatch(attemptOfTable));
}

bool LinearMatcher::canUseAutomata() const
{
    return !m_pattern->hasBackReferences && !m_leavesCapturesToTable && Options::useRegExpLinearAutomata();
}

// The automata read only as far as they must, and serve every subject. The table never has too many states, and serves every match in its subject.
// So it begins when they have taken as many steps as it will at least, and from then on gets as many as they do.
JSRegExpResult LinearMatcher::advance(StringView subject, int64_t steps, Vector<int>& output)
{
    Search& search = m_searches.last();
    RELEASE_ASSERT(subject.length() == search.length && m_attempt.phase != Attempt::Phase::Over);
    m_remainingSteps = steps;
    if (!m_pattern) {
        constexpr int64_t stepsPerInstruction = 64;
        m_remainingSteps -= isUnsupported() ? 0 : m_stepsToCompile;
        return compile(m_stepsToCompile / stepsPerInstruction) ? JSRegExpResult::ErrorHitLimit : JSRegExpResult::ErrorNoMemory;
    }

    auto isTurnOfTable = [&] {
        if (search.table && search.table->isFull())
            return true;
        return search.stepsOfAutomata > LinearTable::leastStepsToFill(*m_pattern, search.length) + (search.table ? search.table->steps() : 0);
    };
    bool usesAutomata = canUseAutomata() && (search.isOutOfMemory || !isTurnOfTable());
    JSRegExpResult result = usesAutomata ? advanceAutomata(subject) : advanceTable(subject, search);
    m_stepsOfMatch += steps - m_remainingSteps;
    if (usesAutomata)
        search.stepsOfAutomata += steps - m_remainingSteps;
    if (result != JSRegExpResult::Match && result != JSRegExpResult::NoMatch)
        return canUseAutomata() ? JSRegExpResult::ErrorHitLimit : result;

    m_attempt.phase = Attempt::Phase::Over;
    output.swap((usesAutomata ? m_attempt : search.attempt).output);
    if (result == JSRegExpResult::NoMatch)
        output.fill(-1);
    else if (m_attempt.needsCaptures)
        numberDuplicateGroups(output.mutableSpan());
    return result;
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

JSRegExpResult LinearMatcher::testLookaround(unsigned index, StringView subject, unsigned position, bool hasBegun)
{
    if (auto& table = m_searches.last().table; table && table->isFull(index)) {
        if (m_remainingSteps <= 0)
            return JSRegExpResult::ErrorHitLimit;
        return table->isStart(index, position) ? JSRegExpResult::Match : JSRegExpResult::NoMatch;
    }
    return ensureAutomaton(index, LinearAutomaton::Goal::Test).run(subject, hasBegun ? std::nullopt : std::optional { position }, { });
}

// Nothing if the search has begun.
std::optional<unsigned> LinearMatcher::takeStart(Attempt& attempt) const
{
    if (std::exchange(attempt.phase, Attempt::Phase::Searching) != Attempt::Phase::New)
        return std::nullopt;
    attempt.output.fill(-1, attempt.needsCaptures ? m_pattern->offsetVectorSize : 2);
    attempt.captures.clear();
    return attempt.start;
}

JSRegExpResult LinearMatcher::advanceAutomata(StringView subject)
{
    auto& output = m_attempt.output;
    if (m_attempt.phase != Attempt::Phase::Capturing) {
        auto start = takeStart(m_attempt);
        if (start && subject.length() - *start > m_pattern->maxDistanceFromEnd) {
            start = subject.length() - m_pattern->maxDistanceFromEnd;
            *start -= m_pattern->splitsPair(subject, *start);
        }
        JSRegExpResult result = ensureAutomaton(m_pattern->indexOfBody(), LinearAutomaton::Goal::Search).run(subject, start, output.mutableSpan());
        if (result != JSRegExpResult::Match || output.size() == 2)
            return result;
        m_attempt.phase = Attempt::Phase::Capturing;
        m_attempt.captures.add(m_pattern->indexOfBody(), output[0]);
    }

    bool isDone = m_attempt.captures.find(*m_pattern, output.span(), [&](unsigned program, std::optional<unsigned> position) {
        JSRegExpResult result = ensureAutomaton(program, LinearAutomaton::Goal::Capture).run(subject, position, output.mutableSpan());
        RELEASE_ASSERT(result != JSRegExpResult::NoMatch);
        return result == JSRegExpResult::Match;
    });
    return isDone ? JSRegExpResult::Match : JSRegExpResult::ErrorHitLimit;
}

JSRegExpResult LinearMatcher::advanceTable(StringView subject, Search& search)
{
    if (!search.table && !search.isOutOfMemory)
        search.table = LinearTable::tryCreate(*m_pattern, search.length);

    JSRegExpResult result = JSRegExpResult::ErrorNoMemory;
    if (search.table) {
        int64_t maxSteps = search.table->steps() + m_remainingSteps;
        result = search.table->fill(subject, maxSteps) ? matchWithTable(subject, search, maxSteps) : JSRegExpResult::ErrorHitLimit;
        m_remainingSteps = maxSteps - search.table->steps();
    }
    if (result == JSRegExpResult::ErrorHitLimit)
        return result;

    search.attempt.phase = Attempt::Phase::Over;
    if (result != JSRegExpResult::ErrorNoMemory)
        return servesCurrentMatch(search.attempt) ? result : JSRegExpResult::ErrorHitLimit;
    search.backtracker = nullptr;
    search.table = nullptr;
    search.isOutOfMemory = true;
    return result;
}

// It finishes a match even if backtracking has ended it. Only then has it learned where its paths lead, and the next matches often need
// the same ones. But the current match does not wait for longer than the table has taken for all before it.
JSRegExpResult LinearMatcher::matchWithTable(StringView subject, Search& search, int64_t maxSteps)
{
    Attempt& attempt = search.attempt;
    bool isCurrent = attempt.start == m_attempt.start && attempt.needsCaptures == m_attempt.needsCaptures;
    if (attempt.phase == Attempt::Phase::Over || (!isCurrent && search.table->steps() > 2 * search.stepsOfTableBeforeMatch)) {
        attempt.phase = Attempt::Phase::New;
        attempt.start = m_attempt.start;
        attempt.needsCaptures = m_attempt.needsCaptures;
    }

    if (attempt.phase != Attempt::Phase::Capturing) {
        auto start = takeStart(attempt);
        if (m_pattern->hasBackReferences) {
            if (!search.backtracker)
                search.backtracker = makeUnique<LinearBacktracker>(*m_pattern, *search.table);
            JSRegExpResult result = search.backtracker->search(subject, start, attempt.output.mutableSpan(), maxSteps);
            if (result != JSRegExpResult::Match)
                return result;
            attempt.captures.addLookaroundsOf(*m_pattern, m_pattern->indexOfBody(), attempt.output.span());
        } else {
            start = search.table->findStartOfMatch(*start);
            if (!start)
                return JSRegExpResult::NoMatch;
            attempt.output[0] = *start;
            attempt.captures.add(m_pattern->indexOfBody(), *start);
        }
        attempt.phase = Attempt::Phase::Capturing;
    }
    return search.table->retrace(subject, attempt.captures, attempt.output.mutableSpan(), maxSteps) ? JSRegExpResult::Match : JSRegExpResult::ErrorHitLimit;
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
