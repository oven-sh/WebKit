#include "config.h"
#include "YarrLinearMatcher.h"

#include "AOTRemovableFeature.h"
#include "Options.h"
#include <wtf/DataLog.h>
#include <wtf/TZoneMallocInlines.h>

namespace JSC { namespace Yarr {

WTF_MAKE_TZONE_ALLOCATED_IMPL(LinearMatcher);

LinearMatcher::LinearMatcher(StringView source, OptionSet<Flags> flags)
    : m_source(source.toString())
    , m_flags(flags)
{
    int64_t properties = 0;
    int64_t setOperations = 0;
    // A set operation takes a step for each character of its operands.
    int64_t sizeOfOperands = 0;
    unsigned depth = 0;
    for (unsigned i = 0; i + 1 < source.length() && flags.containsAny({ Flags::Unicode, Flags::UnicodeSets }); ++i) {
        char16_t character = source[i];
        char16_t escape = character == '\\' ? source[++i] : u' ';
        properties += isASCIIAlphaCaselessEqual(escape, 'p');
        if (depth && flags.contains(Flags::UnicodeSets)) {
            setOperations += character == '[' || ((character == '-' || character == '&') && source[i + 1] == character);
            if (character == '^' || isASCIIUpper(escape))
                sizeOfOperands = UCHAR_MAX_VALUE;
            else if (!sizeOfOperands && (escape == 'p' || escape == 'u' || !isLatin1(character)))
                sizeOfOperands = UCHAR_MAX_VALUE / 8;
        }
        depth += (character == '[') - (character == ']');
    }

    constexpr int64_t stepsPerProperty = 1 << 15;
    m_stepsToParse = 4096 + 32LL * source.length() + stepsPerProperty * properties + sizeOfOperands * setOperations;
    m_stepsToCompile = 4096 + 48LL * source.length() + stepsPerProperty * properties;

    // The code of an image runs without the tables of Unicode properties. Parsing its source would end the process.
    m_isUnsupported = properties && isFeatureRemoved(RemovableFeature::RegExpUnicodeProperties);
}

LinearMatcher::~LinearMatcher() = default;

int64_t LinearMatcher::stepsOfCompilation() const
{
    if (!isCompiled())
        return m_isUnsupported ? 1 : m_stepsToParse + m_stepsToCompile;
    if (m_stepsUntilUnrolling && *m_stepsUntilUnrolling <= (m_table ? 0 : LinearTable::leastStepsToFill(*m_pattern, m_length)))
        return m_stepsToParse + m_pattern->stepsToUnroll;
    return 0;
}

bool LinearMatcher::compile()
{
    if (isCompiled()) {
        compileUnrolled();
        return true;
    }
    if (m_isUnsupported)
        return false;

    // Rounded up, so that subjects cannot make it compile again and again.
    auto pattern = LinearPattern::compile(m_source, m_flags, LinearPattern::Form::Compact, std::bit_ceil(std::max(m_length, 32u)), m_stepsToCompile);
    if (!pattern && pattern.error() == LinearCompileFailure::OutOfSteps)
        return true;
    if (!pattern) {
        dataLogLnIf(Options::verboseRegExpLinearEngine(), "Linear engine: unsupported (", pattern.error(), ") /", m_source, "/");
        // There can be more stack at another time.
        m_isUnsupported = pattern.error() == LinearCompileFailure::OutOfMemory;
        return false;
    }

    m_automata.clear();
    m_pattern = WTF::move(*pattern);
    m_unrolledPattern = nullptr;
    m_stepsUntilUnrolling = std::nullopt;
    if (m_pattern->stepsToUnroll && m_pattern->needsBacktracker() && Options::useRegExpLinearAutomata())
        m_stepsUntilUnrolling = m_stepsToParse + m_pattern->stepsToUnroll;
    m_patternSizeInBytes = 0;
    didCompile(*m_pattern);
    return true;
}

void LinearMatcher::compileUnrolled()
{
    m_stepsUntilUnrolling = std::nullopt;
    int64_t steps = std::numeric_limits<int64_t>::max();
    auto pattern = LinearPattern::compile(m_source, m_flags, LinearPattern::Form::Unrolled, m_pattern->maxLengthOfSubject, steps);
    if (!pattern || !(*pattern)->suitsAutomata)
        return;
    m_unrolledPattern = WTF::move(*pattern);
    didCompile(*m_unrolledPattern);
}

void LinearMatcher::didCompile(const LinearPattern& pattern)
{
    dataLogLnIf(Options::verboseRegExpLinearEngine(), "Linear engine: compiled /", m_source, "/ to ", pattern.instructionCount, " instructions (", pattern.body.kind, ")");
    m_patternSizeInBytes += pattern.estimatedSizeInBytes();
    if (pattern.suitsAutomata)
        m_automata.grow(pattern.programCount());
}

void LinearMatcher::deleteTable()
{
    m_backtracker = nullptr;
    m_table = nullptr;
}

void LinearMatcher::forgetSubject()
{
    deleteTable();
    m_hasMemoryForTable = true;
    m_stepsOfAutomata = 0;
    m_isInMatch = false;
}

void LinearMatcher::beginMatch(unsigned length, unsigned start, bool needsCaptures)
{
    RELEASE_ASSERT(start <= length && (!m_table || length == m_length));
    m_length = length;
    m_start = start;
    m_isInMatch = true;
    m_needsCaptures = needsCaptures;
    m_leavesCapturesToTable = false;
    m_stepsOfMatch = 0;
    m_attemptOfAutomata.phase = Attempt::Phase::New;
    m_attemptOfTable.phase = Attempt::Phase::New;
}

bool LinearMatcher::knowsThereIsMatch() const
{
    // An exact table has told LinearBacktracker where one begins.
    if (m_attemptOfTable.phase == Attempt::Phase::Searching && m_pattern->body.kind != LinearProgram::Kind::Relaxed)
        return true;
    return m_attemptOfAutomata.phase == Attempt::Phase::Capturing || m_attemptOfTable.phase == Attempt::Phase::Capturing;
}

bool LinearMatcher::canUseAutomata() const
{
    return pattern().suitsAutomata && !m_leavesCapturesToTable && Options::useRegExpLinearAutomata();
}

// The automata read only as far as they must, and serve every subject. The table never has too many states, and serves every match in its subject.
// So it begins when they have taken as many steps as it will at least, and from then on gets as many as they do.
bool LinearMatcher::isTurnOfTable() const
{
    if (m_table && m_table->isFull() && !m_pattern->needsBacktracker())
        return true;
    return m_hasMemoryForTable && m_stepsOfAutomata > LinearTable::leastStepsToFill(*m_pattern, m_length) + (m_table ? m_table->steps() : 0);
}

JSRegExpResult LinearMatcher::advance(StringView subject, int64_t steps, Vector<int>& output)
{
    RELEASE_ASSERT(m_isInMatch && subject.length() == m_length && isCompiled());
    m_remainingSteps = steps;
    bool usesAutomata = canUseAutomata() && !isTurnOfTable();
    JSRegExpResult result = usesAutomata ? advanceAutomata(subject) : advanceTable(subject);

    steps -= m_remainingSteps;
    m_stepsOfMatch += steps;
    if (usesAutomata)
        m_stepsOfAutomata += steps;
    if (m_stepsUntilUnrolling)
        m_stepsUntilUnrolling = m_hasMemoryForTable ? *m_stepsUntilUnrolling - steps : 0;
    if (result != JSRegExpResult::Match && result != JSRegExpResult::NoMatch)
        return canUseAutomata() || m_stepsUntilUnrolling ? JSRegExpResult::ErrorHitLimit : result;

    m_isInMatch = false;
    output.swap((usesAutomata ? m_attemptOfAutomata : m_attemptOfTable).output);
    if (result == JSRegExpResult::NoMatch)
        output.fill(-1);
    else if (m_needsCaptures)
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
    if (index == pattern().indexOfBody())
        automaton = makeUnique<LinearAutomaton>(*this, pattern().body, goal, captures ? 2 : 0, captures ? pattern().tagCount : 2, Options::regExpLinearCacheSize());
    else {
        auto& lookaround = pattern().lookarounds[index];
        automaton = makeUnique<LinearAutomaton>(*this, lookaround.body, goal, lookaround.firstTag, captures ? lookaround.endTag : lookaround.firstTag, Options::regExpLinearCacheSize() / pattern().lookarounds.size());
    }
    return *automaton;
}

JSRegExpResult LinearMatcher::testLookaround(unsigned index, StringView subject, unsigned position, bool hasBegun)
{
    if (m_table && !m_unrolledPattern && m_table->isFull(index)) {
        if (m_remainingSteps <= 0)
            return JSRegExpResult::ErrorHitLimit;
        return m_table->isStart(index, position) ? JSRegExpResult::Match : JSRegExpResult::NoMatch;
    }
    return ensureAutomaton(index, LinearAutomaton::Goal::Test).run(subject, hasBegun ? std::nullopt : std::optional { position }, { });
}

// Nothing if the search has begun.
std::optional<unsigned> LinearMatcher::takeStart(Attempt& attempt) const
{
    if (std::exchange(attempt.phase, Attempt::Phase::Searching) != Attempt::Phase::New)
        return std::nullopt;
    attempt.output.fill(-1, m_needsCaptures ? m_pattern->offsetVectorSize : 2);
    attempt.captures.clear();
    return m_start;
}

JSRegExpResult LinearMatcher::advanceAutomata(StringView subject)
{
    Attempt& attempt = m_attemptOfAutomata;
    auto& output = attempt.output;
    if (attempt.phase != Attempt::Phase::Capturing) {
        auto start = takeStart(attempt);
        if (start && subject.length() - *start > pattern().maxDistanceFromEnd) {
            start = subject.length() - pattern().maxDistanceFromEnd;
            *start -= pattern().splitsPair(subject, *start);
        }
        JSRegExpResult result = ensureAutomaton(pattern().indexOfBody(), LinearAutomaton::Goal::Search).run(subject, start, output.mutableSpan());
        if (result != JSRegExpResult::Match || output.size() == 2)
            return result;
        attempt.phase = Attempt::Phase::Capturing;
        attempt.captures.add(pattern().indexOfBody(), output[0]);
    }

    bool isDone = attempt.captures.find(pattern(), output.span(), [&](unsigned program, std::optional<unsigned> position) {
        JSRegExpResult result = ensureAutomaton(program, LinearAutomaton::Goal::Capture).run(subject, position, output.mutableSpan());
        RELEASE_ASSERT(result != JSRegExpResult::NoMatch);
        return result == JSRegExpResult::Match;
    });
    return isDone ? JSRegExpResult::Match : JSRegExpResult::ErrorHitLimit;
}

JSRegExpResult LinearMatcher::advanceTable(StringView subject)
{
    if (!m_table && m_hasMemoryForTable)
        m_table = LinearTable::tryCreate(*m_pattern, m_length);

    JSRegExpResult result = JSRegExpResult::ErrorNoMemory;
    if (m_table) {
        int64_t maxSteps = m_table->steps() + m_remainingSteps;
        result = m_table->fill(subject, maxSteps) ? matchWithTable(subject, maxSteps) : JSRegExpResult::ErrorHitLimit;
        m_remainingSteps = maxSteps - m_table->steps();
    }
    if (result == JSRegExpResult::ErrorNoMemory) {
        deleteTable();
        m_hasMemoryForTable = false;
    }
    return result;
}

JSRegExpResult LinearMatcher::matchWithTable(StringView subject, int64_t maxSteps)
{
    Attempt& attempt = m_attemptOfTable;
    if (attempt.phase != Attempt::Phase::Capturing) {
        auto start = takeStart(attempt);
        if (m_pattern->needsBacktracker()) {
            if (!m_backtracker)
                m_backtracker = makeUnique<LinearBacktracker>(*m_pattern, *m_table);
            JSRegExpResult result = m_backtracker->search(subject, start, attempt.output.mutableSpan(), maxSteps);
            if (result != JSRegExpResult::Match)
                return result;
            attempt.captures.addLookaroundsOf(*m_pattern, m_pattern->indexOfBody(), attempt.output.span());
        } else {
            start = m_table->findStartOfMatch(*start);
            if (!start)
                return JSRegExpResult::NoMatch;
            attempt.output[0] = *start;
            attempt.captures.add(m_pattern->indexOfBody(), *start);
        }
        attempt.phase = Attempt::Phase::Capturing;
    }
    return m_table->retrace(subject, attempt.captures, attempt.output.mutableSpan(), maxSteps) ? JSRegExpResult::Match : JSRegExpResult::ErrorHitLimit;
}

size_t LinearMatcher::estimatedSizeInBytes() const
{
    auto sizeOf = [](auto& part) -> size_t {
        return part ? part->estimatedSizeInBytes() : 0;
    };
    size_t size = sizeof(*this) + m_patternSizeInBytes + capacityInBytes(m_automata) + sizeOf(m_table) + sizeOf(m_backtracker);
    for (auto& automata : m_automata)
        size += sizeOf(automata.finder) + sizeOf(automata.capturer);
    return size;
}

} } // namespace JSC::Yarr
