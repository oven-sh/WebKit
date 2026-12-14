#include "config.h"
#include "YarrLinearMatcher.h"

#include "AOTRemovableFeature.h"
#include "Options.h"
#include "YarrBacktrackingBudget.h"
#include "YarrJIT.h"
#include <wtf/DataLog.h>
#include <wtf/TZoneMallocInlines.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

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

// It begins in debt for compiling, so that a RegExp that overruns its budget once by a little is never compiled.
LinearMatcher::LinearMatcher(StringView source, OptionSet<Flags> flags)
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
    m_lookarounds.clear();
    m_capturingSearcher = nullptr;
    m_searcher = nullptr;
    m_pattern = nullptr;
    m_patternSizeInBytes = 0;
    m_credit = std::min<int64_t>(m_credit, 0);
    payForCompiling(m_instructionsPaidFor);
}

void LinearMatcher::payForCompiling(uint64_t instructions)
{
    constexpr unsigned stepsPerInstruction = 64;
    m_instructionsPaidFor = std::min<uint64_t>(instructions, maxLinearInstructions);
    spend(stepsPerInstruction * instructions);
}

void LinearMatcher::limitDebtForReading(unsigned maxSteps)
{
    int64_t debt = std::min(-m_credit, m_stepsSpentOnReading);
    if (debt <= maxSteps)
        return;
    m_credit += debt - maxSteps;
    m_stepsSpentOnReading = maxSteps;
}

bool LinearMatcher::mayBeatRestarts(StringView source, OptionSet<Flags> flags)
{
    if (m_isUnsupported)
        return false;
    if (!m_mayBeatRestarts) {
        ErrorCode error = ErrorCode::NoError;
        YarrPattern pattern(source, flags, error);
        if (hasError(error))
            return false;
        m_mayBeatRestarts = needsBacktrackingBudget(pattern, { .repeatsOnceThroughAlternatives = true });
    }
    return *m_mayBeatRestarts;
}

auto LinearMatcher::prepare(StringView source, OptionSet<Flags> flags, int64_t credit) -> Status
{
    if (m_isUnsupported)
        return Status::Unsupported;

    // Otherwise many cheap matches would save up for one that backtracking does far better.
    constexpr int64_t maxSavings = 1 << 20;
    m_credit = std::min(m_credit, maxSavings) + credit;
    if (m_credit < 0)
        return Status::NeedsCredit;
    if (m_pattern)
        return Status::Ready;

    // Counted repetition is unrolled, so a short source can ask for any number of instructions.
    auto pattern = LinearPattern::compile(source, flags, m_instructionsPaidFor);
    while (!pattern && pattern.error() == LinearCompileFailure::TooLarge && m_instructionsPaidFor < maxLinearInstructions) {
        payForCompiling(4 * m_instructionsPaidFor);
        if (m_credit < 0)
            return Status::NeedsCredit;
        pattern = LinearPattern::compile(source, flags, m_instructionsPaidFor);
    }
    if (!pattern) {
        dataLogLnIf(Options::verboseRegExpLinearEngine(), "Linear engine: unsupported (", pattern.error(), ") /", source, "/");
        m_isUnsupported = pattern.error() != LinearCompileFailure::OutOfStack;
        return Status::Unsupported;
    }
    dataLogLnIf(Options::verboseRegExpLinearEngine(), "Linear engine: compiled /", source, "/");

    m_pattern = WTF::move(*pattern);
    m_patternSizeInBytes = m_pattern->estimatedSizeInBytes();
    m_searcher = makeUnique<LinearAutomaton>(*this, m_pattern->body, LinearAutomaton::Goal::Search, 0, 2, Options::regExpLinearCacheSize());
    if (m_pattern->tagCount > 2)
        m_capturingSearcher = makeUnique<LinearAutomaton>(*this, m_pattern->body, LinearAutomaton::Goal::Search, 0, m_pattern->tagCount, Options::regExpLinearCacheSize());
    m_lookarounds.grow(m_pattern->lookarounds.size());
    m_maxDistanceFromEnd = m_pattern->maxDistanceFromEnd;
    m_needsMoreThanSearch = !m_lookarounds.isEmpty() || !m_pattern->duplicateNamedGroupForSubpatternId.isEmpty();
    return Status::Ready;
}

MatchResult LinearMatcher::matchSlow(StringView subject, unsigned start, int* output)
{
    m_subject = subject;
    MatchResult result = search(subject, start, output);
    if (output && static_cast<int>(result.start) >= 0) {
        if (!captureInLookarounds(m_pattern->body, output))
            result.start = static_cast<size_t>(JSRegExpResult::ErrorHitLimit);

        auto& groups = m_pattern->duplicateNamedGroupForSubpatternId;
        for (unsigned group : groups) {
            if (group)
                output[m_pattern->tagCount + group - 1] = 0;
        }
        for (unsigned id = 1; id < groups.size(); ++id) {
            if (groups[id] && output[2 * id] >= 0)
                output[m_pattern->tagCount + groups[id] - 1] = id;
        }
    }

    for (auto& lookaround : m_lookarounds) {
        lookaround.charactersRead = 0;
        if (!lookaround.marks.isEmpty()) [[unlikely]]
            lookaround.marks.clear();
    }
    m_subject = { };
    return result;
}

NEVER_INLINE MatchResult LinearMatcher::captureByRetracing(LinearAutomaton& automaton, StringView subject, unsigned start, int* output)
{
    // The body of a lookaround is known to match at the start.
    MatchResult bounds { start, subject.length() };
    if (&automaton == m_capturingSearcher.get()) {
        bounds = run(*m_searcher, subject, start, m_bounds.data());
        if (static_cast<int>(bounds.start) < 0)
            return bounds;
    }

    // Retracing tries every copy of a counted repetition where a state keeps one, so the automaton can still be the faster by far.
    int64_t creditOfAutomaton = m_credit / 2;
    m_credit -= creditOfAutomaton;
    bool didRetrace = automaton.retrace(subject, bounds.start, bounds.end, output);
    m_credit += creditOfAutomaton;
    return didRetrace ? bounds : run(automaton, subject, bounds.start, output);
}

ALWAYS_INLINE LinearAutomaton& LinearMatcher::ensureAutomaton(std::unique_ptr<LinearAutomaton>& automaton, unsigned index, LinearAutomaton::Goal goal)
{
    if (!automaton) [[unlikely]] {
        auto& lookaround = m_pattern->lookarounds[index];
        auto& program = goal == LinearAutomaton::Goal::MarkEnds ? lookaround.reversedBody : lookaround.body;
        unsigned endTag = goal == LinearAutomaton::Goal::Capture ? lookaround.endTag : lookaround.firstTag;
        automaton = makeUnique<LinearAutomaton>(*this, program, goal, lookaround.firstTag, endTag, Options::regExpLinearCacheSize() / m_lookarounds.size());
    }
    return *automaton;
}

// Running the body at each position that asks is quadratic at worst. Once that has cost
// more than a pass over the subject, one pass in the other direction answers for all positions.
JSRegExpResult LinearMatcher::testLookaround(unsigned index, unsigned position)
{
    auto& lookaround = m_lookarounds[index];
    if (lookaround.charactersRead > 2 * static_cast<uint64_t>(m_subject.length())) [[unlikely]] {
        if (!markPositions(index))
            return JSRegExpResult::ErrorHitLimit;
    }
    if (!lookaround.marks.isEmpty())
        return (lookaround.marks[position / 32] >> (position % 32)) & 1 ? JSRegExpResult::Match : JSRegExpResult::NoMatch;

    MatchResult result = run(ensureAutomaton(lookaround.tester, index, LinearAutomaton::Goal::Test), m_subject, position, nullptr);
    if (result.start == static_cast<size_t>(JSRegExpResult::ErrorHitLimit))
        return JSRegExpResult::ErrorHitLimit;
    uint64_t charactersRead = std::abs(static_cast<int64_t>(result.end) - position) + 1;
    lookaround.charactersRead += charactersRead;
    if (!spendOnReading(charactersRead))
        return JSRegExpResult::ErrorHitLimit;
    return result ? JSRegExpResult::Match : JSRegExpResult::NoMatch;
}

NEVER_INLINE bool LinearMatcher::markPositions(unsigned index)
{
    auto& lookaround = m_lookarounds[index];
    lookaround.charactersRead = 0;
    // Without the memory for marks the answers are slower, not different.
    if (!lookaround.marks.tryGrow(m_subject.length() / 32 + 1))
        return true;
    lookaround.marks.fill(0);
    unsigned start = m_pattern->lookarounds[index].reversedBody.direction == Forward ? 0 : m_subject.length();
    MatchResult result = run(ensureAutomaton(lookaround.marker, index, LinearAutomaton::Goal::MarkEnds), m_subject, start, lookaround.marks.mutableSpan().data());
    if (result.start == static_cast<size_t>(JSRegExpResult::ErrorHitLimit)) {
        // captureByRetracing() goes on with more credit.
        lookaround.marks.clear();
        return false;
    }
    return spendOnReading(m_subject.length());
}

// Each iteration clears the captures of the one before, so a lookaround's captures are those of the last place where it held.
bool LinearMatcher::captureInLookarounds(const LinearProgram& program, int* output)
{
    for (unsigned index : program.capturingLookarounds) {
        auto& lookaround = m_pattern->lookarounds[index];
        int position = output[lookaround.firstTag];
        if (position < 0)
            continue;
        RELEASE_ASSERT(static_cast<unsigned>(position) <= m_subject.length());
        MatchResult result = capture(ensureAutomaton(m_lookarounds[index].capturer, index, LinearAutomaton::Goal::Capture), m_subject, position, output);
        RELEASE_ASSERT(result.start != notFound);
        if (result.start == static_cast<size_t>(JSRegExpResult::ErrorHitLimit) || !captureInLookarounds(lookaround.body, output))
            return false;
    }
    return true;
}

size_t LinearMatcher::estimatedSizeInBytes() const
{
    auto sizeOf = [](auto& automaton) -> size_t {
        return automaton ? automaton->estimatedSizeInBytes() : 0;
    };
    size_t size = sizeof(*this) + m_patternSizeInBytes + sizeOf(m_searcher) + sizeOf(m_capturingSearcher);
    for (auto& lookaround : m_lookarounds)
        size += sizeOf(lookaround.tester) + sizeOf(lookaround.marker) + sizeOf(lookaround.capturer);
    return size;
}

} } // namespace JSC::Yarr

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
