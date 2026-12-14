#include "config.h"
#include "YarrLinearAutomaton.h"

#include "AOTRemovableFeature.h"
#include "Options.h"
#include "YarrLinearMatcher.h"
#include <wtf/Scope.h>
#include <wtf/TZoneMallocInlines.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC { namespace Yarr {

WTF_MAKE_TZONE_ALLOCATED_IMPL(LinearAutomaton);

namespace {

// Where a thread keeps the value of a tag.
namespace TagValue {
constexpr unsigned unset = 0;
constexpr unsigned inOutput = 1;
// The start of the match, while LinearInstruction::distance tells it.
constexpr unsigned implied = 2;
constexpr unsigned firstRegister = 3;
// Plus a distance back from the current position. Never in a state.
constexpr unsigned position = 1U << 31;
}

constexpr unsigned noState = std::numeric_limits<unsigned>::max();

struct Read {
    unsigned symbol;
    unsigned nextPosition;
};

template<MatchDirection direction, typename CharType>
ALWAYS_INLINE Read readSymbol(const LinearPattern& pattern, std::span<const CharType> subject, unsigned position)
{
    if (position == (direction == Forward ? subject.size() : 0)) [[unlikely]]
        return { pattern.alphabet.edgeSymbol(), position };
    char32_t character = subject[direction == Forward ? position++ : --position];
    if (U_IS_SURROGATE(character) && pattern.isUnicode) [[unlikely]] {
        if constexpr (direction == Forward) {
            if (U16_IS_LEAD(character) && position < subject.size() && U16_IS_TRAIL(subject[position]))
                character = U16_GET_SUPPLEMENTARY(character, subject[position++]);
        } else if (U16_IS_TRAIL(character) && position && U16_IS_LEAD(subject[position - 1]))
            character = U16_GET_SUPPLEMENTARY(subject[--position], character);
    }
    return { pattern.alphabet.symbolOf(character), position };
}

} // anonymous namespace

LinearAutomaton::LinearAutomaton(LinearMatcher& matcher, const LinearProgram& program, Goal goal, unsigned firstTag, unsigned endTag, size_t cacheLimit)
    : m_matcher(matcher)
    , m_pattern(matcher.pattern())
    , m_program(program)
    , m_goal(goal)
    , m_firstTag(firstTag)
    , m_tagCount(endTag - firstTag)
    , m_symbolCount(m_pattern.alphabet.size())
    , m_cacheLimit(cacheLimit)
    , m_startRowOfContext(FillWith { }, m_symbolCount, unknownEdge)
    , m_tags(FillWith { }, m_tagCount, TagValue::unset)
    , m_stamps(program.instructions.size())
{
#if ENABLE(YARR_LINEAR_JIT)
    if (Options::useRegExpJIT() && program.direction == Forward && goal != Goal::MarkEnds) {
        m_tierUpInterval = std::max(Options::thresholdForRegExpLinearJIT(), 1U);
        m_timeUntilTierUp = m_tierUpInterval;
    }
#endif
}

LinearAutomaton::~LinearAutomaton() = default;

size_t LinearAutomaton::estimatedSizeInBytes() const
{
    auto capacityOf = [](auto&... vectors) { return (... + (vectors.capacity() * sizeof(vectors[0]))); };
    size_t size = sizeof(*this) + capacityOf(m_transitions, m_states, m_words, m_actions, m_moves, m_startRowOfContext) + m_lastStateOfHash.capacity() * 2 * sizeof(uint64_t);
    size += capacityOf(m_registers, m_answers, m_jobs, m_tags, m_newWords, m_newMoves, m_newRegisterOf, m_stamps);
#if ENABLE(YARR_LINEAR_JIT)
    for (auto& code : m_code)
        size += code.code.size() + code.data.size();
#endif
    return size;
}

size_t LinearAutomaton::cacheSizeInBytes() const
{
    return m_transitions.sizeInBytes() + m_states.sizeInBytes() + m_words.sizeInBytes() + m_actions.sizeInBytes() + m_moves.sizeInBytes() + m_lastStateOfHash.capacity() * 2 * sizeof(uint64_t);
}

template<typename CharType>
MatchResult LinearAutomaton::interpret(std::span<const CharType> subject, unsigned start, int* output)
{
    if (m_program.direction == Backward)
        return interpretInDirection<Backward>(subject, start, output);

    while (true) {
        MatchResult result = interpretInDirection<Forward>(subject, start, output);
#if ENABLE(YARR_LINEAR_JIT)
        // Each tier starts over. That adds a constant factor, since the interval between compilations grows geometrically.
        if (result.start == static_cast<size_t>(JSRegExpResult::JITCodeFailure))
            result = m_code[sizeof(CharType) - 1].execute(subject, start, output);
#endif
        if (result.start != static_cast<size_t>(JSRegExpResult::JITCodeFailure))
            return result;
    }
}

template MatchResult LinearAutomaton::interpret(std::span<const Latin1Character>, unsigned, int*);
template MatchResult LinearAutomaton::interpret(std::span<const char16_t>, unsigned, int*);

ALWAYS_INLINE void LinearAutomaton::perform(const Action& action, unsigned position, int* output)
{
    if (action.marksEnd)
        output[position / 32] |= 1U << (position % 32);
    for (auto& move : movesOf(action)) {
        int value = -1;
        if (move.from == Move::From::Position)
            value = position - move.source;
        else if (move.from == Move::From::Register)
            value = m_registers[move.source];
        (move.isToOutput ? output[move.destination] : m_registers[move.destination]) = value;
    }
}

// Returns JSRegExpResult::JITCodeFailure when it has compiled new code to start over with.
template<MatchDirection direction, typename CharType>
MatchResult LinearAutomaton::interpretInDirection(std::span<const CharType> subject, unsigned position, int* output)
{
    constexpr unsigned timeOfCall = 8;
    constexpr unsigned maxMovesWithoutCharge = 8;
    constexpr auto outOfCredit = static_cast<size_t>(JSRegExpResult::ErrorHitLimit);

    const LinearPattern& pattern = m_pattern;
    unsigned row = startRow(readSymbol<direction == Forward ? Backward : Forward>(pattern, subject, position).symbol);
    auto transitions = m_transitions.mutableSpan();
    int64_t timeUntilTierUp = m_timeUntilTierUp - timeOfCall;
    auto saveProgress = makeScopeExit([&] {
        m_timeUntilTierUp = timeUntilTierUp;
        if (m_goal == Goal::Search)
            m_matcher.endOfSearch() = position;
    });

    while (true) {
#if ENABLE(YARR_LINEAR_JIT)
        if (direction == Forward && --timeUntilTierUp < 0) [[unlikely]] {
            bool hasNewCode = tierUp(sizeof(CharType) == 1 ? CharSize::Char8 : CharSize::Char16);
            timeUntilTierUp = m_tierUpInterval;
            if (hasNewCode)
                return { static_cast<size_t>(JSRegExpResult::JITCodeFailure), 0 };
            transitions = m_transitions.mutableSpan();
        }
#endif
        auto [symbol, nextPosition] = readSymbol<direction>(pattern, subject, position);
        Transition& transition = transitions[row + symbol];
        ++transition.count;
        Edge edge = transition.edge;

        if (edge >= firstAction) [[unlikely]] {
            if (edge == unknownEdge || actionOf(edge).kind == Action::Kind::Query) {
                edge = resolve(row, symbol, position);
                if (edge == unknownEdge)
                    return { outOfCredit, position };
                transitions = m_transitions.mutableSpan();
            }
            if (edge >= firstAction) {
                const Action& action = actionOf(edge);
                perform(action, position, output);
                if (action.kind == Action::Kind::Accept)
                    return m_goal == Goal::Search ? MatchResult(output[0], output[1]) : MatchResult(0, position);
                if (action.kind == Action::Kind::Reject)
                    return m_goal == Goal::Search ? MatchResult::failed() : MatchResult(notFound, position);
                if (action.moveCount > maxMovesWithoutCharge && !m_matcher.spend(action.moveCount))
                    return { outOfCredit, position };
                edge = action.operand;
            }
        }
        row = edge;
        position = nextPosition;
    }
}

bool LinearAutomaton::retrace(StringView subject, unsigned start, unsigned end, int* output)
{
    auto retraceIn = [&](auto characters) {
        return m_program.direction == Forward ? retraceInDirection<Forward>(characters, start, end, output) : retraceInDirection<Backward>(characters, start, end, output);
    };
    return subject.is8Bit() ? retraceIn(subject.span8()) : retraceIn(subject.span16());
}

// Backtracks, but as in follow() only the first thread to get to a Split at a position goes on. The value of a job that visits is its position.
template<MatchDirection direction, typename CharType>
bool LinearAutomaton::retraceInDirection(std::span<const CharType> subject, unsigned start, unsigned end, int* output)
{
    using Op = LinearInstruction::Op;

    const size_t maxBytesPerVector = Options::maxRegExpStackSize() / 2;
    Vector<uint64_t, 32> visited;
    Vector<Job, 32> jobs { Job { Job::Kind::Visit, m_program.start, start } };
    auto tryPush = [&](Job job) {
        return jobs.sizeInBytes() < maxBytesPerVector && jobs.tryAppend(job);
    };
    auto trySetTags = [&](unsigned beginTag, unsigned endTag, int value) {
        m_matcher.spend(endTag - beginTag);
        for (unsigned tag = std::max(beginTag, m_firstTag); tag < std::min(endTag, m_firstTag + m_tagCount); ++tag) {
            int previous = std::exchange(output[tag], value);
            if (previous != value && !tryPush({ Job::Kind::RestoreTag, tag, static_cast<unsigned>(previous) }))
                return false;
        }
        return true;
    };

    std::fill_n(output + m_firstTag, m_tagCount, -1);
    if (m_goal == Goal::Search)
        output[0] = start;

    while (!jobs.isEmpty()) {
        Job job = jobs.takeLast();
        if (job.kind == Job::Kind::RestoreTag) {
            output[job.index] = job.value;
            continue;
        }

        unsigned position = job.value;
        auto isAhead = [&](unsigned set) { return m_pattern.setContains(set, readSymbol<direction>(m_pattern, subject, position).symbol); };
        auto isBehind = [&](unsigned set) { return m_pattern.setContains(set, readSymbol<direction == Forward ? Backward : Forward>(m_pattern, subject, position).symbol); };

        bool isInEmptyIteration = job.kind == Job::Kind::VisitInEmptyIteration;
        bool goesOn = true;
        for (unsigned pc = job.index; goesOn;) {
            if (!m_matcher.spend(1))
                return false;
            auto& instruction = m_program.instructions[pc];
            switch (instruction.op) {
            case Op::Match:
                return true;
            case Op::Consume: {
                auto [symbol, nextPosition] = readSymbol<direction>(m_pattern, subject, position);
                goesOn = nextPosition <= end && m_pattern.setContains(instruction.operand, symbol);
                position = nextPosition;
                isInEmptyIteration = false;
                break;
            }
            case Op::Split: {
                uint64_t distance = direction == Forward ? position - start : start - position;
                uint64_t bit = 2 * (distance * m_program.splitCount + instruction.splitNumber) + isInEmptyIteration;
                if (size_t oldSize = visited.size(); bit / 64 >= oldSize) {
                    if (bit / 8 >= maxBytesPerVector || !visited.tryGrow(bit / 64 + 1))
                        return false;
                    zeroSpan(visited.mutableSpan().subspan(oldSize));
                    m_matcher.spend(visited.size() - oldSize);
                }
                uint64_t mask = 1ULL << (bit % 64);
                goesOn = !(visited[bit / 64] & mask);
                visited[bit / 64] |= mask;
                if (goesOn && !tryPush({ isInEmptyIteration ? Job::Kind::VisitInEmptyIteration : Job::Kind::Visit, instruction.operand, position }))
                    return false;
                break;
            }
            case Op::Save:
                if (!trySetTags(instruction.operand, instruction.operand + 1, position))
                    return false;
                break;
            case Op::Clear:
                if (!trySetTags(instruction.operand, instruction.endTag, -1))
                    return false;
                break;
            case Op::BeginIteration:
                isInEmptyIteration = true;
                break;
            case Op::EndIteration:
                goesOn = !isInEmptyIteration;
                break;
            case Op::PeekAhead:
                goesOn = isAhead(instruction.operand) != instruction.invert;
                break;
            case Op::PeekBehind:
                goesOn = isBehind(instruction.operand) != instruction.invert;
                break;
            case Op::WordBoundary:
                goesOn = (isBehind(instruction.operand) != isAhead(instruction.operand)) != instruction.invert;
                break;
            case Op::Lookaround: {
                JSRegExpResult answer = m_matcher.testLookaround(instruction.operand, position);
                if (answer == JSRegExpResult::ErrorHitLimit)
                    return false;
                goesOn = (answer == JSRegExpResult::Match) != instruction.invert;
                break;
            }
            }
            pc = instruction.next;
        }
    }
    RELEASE_ASSERT_NOT_REACHED();
}

auto LinearAutomaton::edgeBehindAnswers(unsigned row, unsigned symbol) -> Edge&
{
    if (m_answers.isEmpty())
        return m_transitions[row + symbol].edge;
    return actionOf(m_answers.last().query).edgeForAnswer[m_answers.last().holds];
}

// Answers the queries of a transition and builds what is missing of it. May clear the cache. Returns unknownEdge when out of credit.
NEVER_INLINE auto LinearAutomaton::resolve(unsigned row, unsigned symbol, unsigned position) -> Edge
{
    if (cacheSizeInBytes() > m_cacheLimit) [[unlikely]] {
        bool tracksCaptures = m_goal == Goal::Capture || m_tagCount > 2;
        if (tracksCaptures && !std::exchange(m_hasTooManyStatesForCaptures, true))
            return unknownEdge;
        row = clearCacheKeeping(row);
    }

    m_answers.shrink(0);
    while (true) {
        Edge edge = edgeBehindAnswers(row, symbol);
        if (edge == unknownEdge) {
            edge = buildEdge(row, symbol);
            edgeBehindAnswers(row, symbol) = edge;
            if (!m_matcher.spend(std::exchange(m_work, 0)))
                return unknownEdge;
        }
        if (edge < firstAction || actionOf(edge).kind != Action::Kind::Query)
            return edge;
        JSRegExpResult answer = m_matcher.testLookaround(actionOf(edge).operand, position);
        if (answer == JSRegExpResult::ErrorHitLimit)
            return unknownEdge;
        m_answers.append({ edge, answer == JSRegExpResult::Match });
    }
}

unsigned LinearAutomaton::clearCacheKeeping(unsigned row)
{
    State state = stateOf(row);
    m_newWords.shrink(0);
    m_newWords.append(m_words.subspan(state.firstWord, state.wordCount));

    m_transitions.shrink(0);
    m_states.shrink(0);
    m_words.shrink(0);
    m_actions.shrink(0);
    m_moves.shrink(0);
    m_startRowOfContext.fill(unknownEdge);
    m_lastStateOfHash.clear();
    return internState(state.context, state.starts);
}

unsigned LinearAutomaton::startRow(unsigned symbolBehind)
{
    unsigned context = m_program.contextOfSymbol[symbolBehind];
    if (m_startRowOfContext[context] == unknownEdge) [[unlikely]] {
        bool triesEveryStart = m_goal == Goal::MarkEnds || (m_goal == Goal::Search && !m_pattern.triesOneStart);
        m_newWords.shrink(0);
        m_startRowOfContext[context] = internState(context, triesEveryStart ? Starts::Always : Starts::Once);
    }
    return m_startRowOfContext[context];
}

// Returns the row of the state that has the threads in m_newWords.
unsigned LinearAutomaton::internState(unsigned context, Starts starts)
{
    bool needsContext = starts != Starts::Never && m_program.instructions[m_program.start].needsContext;
    for (size_t i = 0; i < m_newWords.size() && !needsContext; i += m_tagCount + 1)
        needsContext = m_program.instructions[m_newWords[i]].needsContext;
    if (!needsContext)
        context = 0;

    uint64_t hash = context << 2 | static_cast<unsigned>(starts);
    for (unsigned word : m_newWords)
        hash = std::rotl(hash * 0x9e3779b97f4a7c15ULL, 29) + word;
    unsigned& lastState = m_lastStateOfHash.add((hash & (std::numeric_limits<uint64_t>::max() >> 1)) + 1, noState).iterator->value;
    for (unsigned index = lastState; index != noState; index = m_states[index].previousWithSameHash) {
        auto& state = m_states[index];
        if (state.context == context && state.starts == starts && equalSpans(m_words.subspan(state.firstWord, state.wordCount), m_newWords.span()))
            return index * m_symbolCount;
    }

    m_states.append({ static_cast<unsigned>(m_words.size()), static_cast<unsigned>(m_newWords.size()), lastState, unknownEdge, static_cast<uint16_t>(context), starts });
    lastState = m_states.size() - 1;
    m_words.appendVector(m_newWords);
    unsigned row = m_transitions.size();
    m_transitions.grow(row + m_symbolCount);
    m_work += m_symbolCount / 2;
    return row;
}

// Gives the action the moves in m_newMoves.
auto LinearAutomaton::internAction(unsigned row, Action action) -> Edge
{
    for (Edge edge = stateOf(row).lastAction; edge != unknownEdge; edge = actionOf(edge).previousOfState) {
        ++m_work;
        auto& other = actionOf(edge);
        if (other.kind == action.kind && other.marksEnd == action.marksEnd && other.operand == action.operand && std::ranges::equal(movesOf(other), m_newMoves))
            return edge;
    }

    Edge edge = firstAction + m_actions.size();
    action.firstMove = m_moves.size();
    action.moveCount = m_newMoves.size();
    action.previousOfState = std::exchange(stateOf(row).lastAction, edge);
    m_moves.appendVector(m_newMoves);
    m_actions.append(action);
    return edge;
}

// One step of a Pike VM, made on the places where tags are kept rather than on their values.
auto LinearAutomaton::buildEdge(unsigned row, unsigned symbol) -> Edge
{
#if ENABLE(YARR_LINEAR_JIT)
    m_codeIsCurrent = { };
#endif
    if (!++m_stamp) [[unlikely]] {
        m_stamps.fill({ });
        m_stamp = 1;
    }
    m_newWords.shrink(0);
    m_newMoves.shrink(0);
    m_reachedMatch = false;

    const State state = stateOf(row);
    Closure closure = Closure::Complete;
    for (unsigned i = 0; i < state.wordCount && closure == Closure::Complete; i += m_tagCount + 1) {
        unsigned pc = m_words[state.firstWord + i];
        memcpySpan(m_tags.mutableSpan(), m_words.subspan(state.firstWord + i + 1, m_tagCount));
        if (m_goal == Goal::Search && m_tags[0] == TagValue::implied)
            m_tags[0] = TagValue::position + m_program.instructions[pc].distance;
        closure = follow(pc, state.context, symbol);
    }
    if (closure == Closure::Complete && state.starts != Starts::Never) {
        m_tags.fill(TagValue::unset);
        if (m_goal == Goal::Search)
            m_tags[0] = TagValue::position;
        closure = follow(m_program.start, state.context, symbol);
    }
    m_work += 64 + state.wordCount + 4 * m_newWords.size();

    if (closure == Closure::NeedsAnswer) {
        m_actions.append(Action { .kind = Action::Kind::Query, .operand = m_unansweredLookaround });
        return firstAction + m_actions.size() - 1;
    }

    if (closure == Closure::CutsOffRest && (m_goal == Goal::Test || m_newWords[0] == LinearProgram::matchPC)) {
        for (unsigned tag = 0; tag < m_tagCount; ++tag) {
            if (m_newWords[tag + 1] != TagValue::inOutput)
                appendMove(true, m_firstTag + tag, m_newWords[tag + 1]);
        }
        return internAction(row, { .kind = Action::Kind::Accept });
    }

    Starts starts = closure == Closure::Complete && state.starts == Starts::Always ? Starts::Always : Starts::Never;
    if (symbol == m_pattern.alphabet.edgeSymbol() || (m_newWords.isEmpty() && starts == Starts::Never))
        return internAction(row, { .kind = Action::Kind::Reject, .marksEnd = m_reachedMatch });

    if (m_tagCount) {
        commitTags();
        allocateRegisters();
    } else
        std::ranges::sort(m_newWords);

    unsigned nextRow = internState(m_program.contextOfSymbol[symbol], starts);
    if (m_newMoves.isEmpty() && !m_reachedMatch)
        return nextRow;
    return internAction(row, { .kind = Action::Kind::Step, .marksEnd = m_reachedMatch, .operand = nextRow });
}

void LinearAutomaton::appendThread(unsigned pc)
{
    auto& family = m_stamps[m_program.instructions[pc].family];
    if (std::exchange(family.appended, m_stamp) == m_stamp && family.highestPCAppended >= pc)
        return;
    family.highestPCAppended = pc;
    m_newWords.append(pc);
    m_newWords.appendVector(m_tags);
    if (m_goal == Goal::Search && m_program.instructions[pc].distance != LinearInstruction::variableDistance)
        m_newWords[m_newWords.size() - m_tagCount] = TagValue::implied;
}

std::optional<bool> LinearAutomaton::answerOf(unsigned index, unsigned context, unsigned symbol)
{
    auto& lookaround = m_pattern.lookarounds[index];
    unsigned firstSymbol = lookaround.body.direction == m_program.direction ? symbol : context;
    if (!m_pattern.setContains(lookaround.possibleSet, firstSymbol))
        return false;
    if (m_pattern.setContains(lookaround.certainSet, firstSymbol))
        return true;
    m_work += m_answers.size();
    for (auto& answer : m_answers) {
        if (actionOf(answer.query).operand == index)
            return answer.holds;
    }
    return std::nullopt;
}

// Appends the threads that the one at `startPC` with m_tags turns into by consuming `symbol`, in the order backtracking would try them.
auto LinearAutomaton::follow(unsigned startPC, unsigned context, unsigned symbol) -> Closure
{
    using Op = LinearInstruction::Op;

    auto setTags = [&](unsigned begin, unsigned end, unsigned value) {
        for (unsigned tag = std::max(begin, m_firstTag); tag < std::min(end, m_firstTag + m_tagCount); ++tag) {
            ++m_work;
            unsigned previous = std::exchange(m_tags[tag - m_firstTag], value);
            if (previous != value)
                m_jobs.append({ Job::Kind::RestoreTag, tag - m_firstTag, previous });
        }
    };

    m_jobs.shrink(0);
    m_jobs.append({ Job::Kind::Visit, startPC, 0 });
    while (!m_jobs.isEmpty()) {
        Job job = m_jobs.takeLast();
        if (job.kind == Job::Kind::RestoreTag) {
            m_tags[job.index] = job.value;
            continue;
        }

        // What can follow depends on nothing but the pc and this bit, so only the first thread to get here with it can win.
        bool isInEmptyIteration = job.kind == Job::Kind::VisitInEmptyIteration;
        bool goesOn = true;
        for (unsigned pc = job.index; goesOn && std::exchange(m_stamps[pc].visited[isInEmptyIteration], m_stamp) != m_stamp;) {
            m_work += 4;
            auto& instruction = m_program.instructions[pc];
            switch (instruction.op) {
            case Op::Match:
                if (m_goal != Goal::MarkEnds) {
                    appendThread(pc);
                    return Closure::CutsOffRest;
                }
                m_reachedMatch = true;
                goesOn = false;
                break;
            case Op::Consume:
                if (m_pattern.setContains(instruction.operand, symbol)) {
                    appendThread(instruction.next);
                    if (m_goal != Goal::MarkEnds && m_program.instructions[instruction.next].alwaysMatches)
                        return Closure::CutsOffRest;
                }
                goesOn = false;
                break;
            case Op::Split:
                m_jobs.append({ isInEmptyIteration ? Job::Kind::VisitInEmptyIteration : Job::Kind::Visit, instruction.operand, 0 });
                break;
            case Op::Save:
                setTags(instruction.operand, instruction.operand + 1, TagValue::position);
                break;
            case Op::Clear:
                setTags(instruction.operand, instruction.endTag, TagValue::unset);
                break;
            case Op::BeginIteration:
                isInEmptyIteration = true;
                break;
            case Op::EndIteration:
                goesOn = !isInEmptyIteration;
                break;
            case Op::PeekAhead:
                goesOn = m_pattern.setContains(instruction.operand, symbol) != instruction.invert;
                break;
            case Op::PeekBehind:
                goesOn = m_pattern.setContains(instruction.operand, context) != instruction.invert;
                break;
            case Op::WordBoundary:
                goesOn = (m_pattern.setContains(instruction.operand, context) != m_pattern.setContains(instruction.operand, symbol)) != instruction.invert;
                break;
            case Op::Lookaround: {
                auto& next = m_program.instructions[instruction.next];
                if (next.op == Op::Consume && !m_pattern.setContains(next.operand, symbol)) {
                    goesOn = false;
                    break;
                }
                auto holds = answerOf(instruction.operand, context, symbol);
                if (!holds) {
                    m_unansweredLookaround = instruction.operand;
                    return Closure::NeedsAnswer;
                }
                goesOn = *holds != instruction.invert;
                break;
            }
            }
            pc = instruction.next;
        }
    }
    return Closure::Complete;
}

void LinearAutomaton::appendMove(bool isToOutput, unsigned destination, unsigned value)
{
    ASSERT(value != TagValue::inOutput && value != TagValue::implied);
    if (value == TagValue::unset)
        m_newMoves.append({ isToOutput, Move::From::Unset, destination, 0 });
    else if (value >= TagValue::position)
        m_newMoves.append({ isToOutput, Move::From::Position, destination, value - TagValue::position });
    else
        m_newMoves.append({ isToOutput, Move::From::Register, destination, value - TagValue::firstRegister });
}

// Gives each slot of the output that no thread is using to the first thread that has a use for it. Without this,
// states would differ by which of the earlier groups were empty or skipped, which is exponential in their number.
void LinearAutomaton::commitTags()
{
    size_t stride = m_tagCount + 1;
    for (unsigned tag = 0; tag < m_tagCount; ++tag) {
        bool isInUse = false;
        for (size_t i = 0; i < m_newWords.size() && !isInUse; i += stride)
            isInUse = m_newWords[i + 1 + tag] == TagValue::inOutput;
        if (isInUse)
            continue;

        std::optional<unsigned> committed;
        for (size_t i = 0; i < m_newWords.size(); i += stride) {
            unsigned& value = m_newWords[i + 1 + tag];
            if (value == TagValue::implied)
                continue;
            if (value == TagValue::unset && !(m_program.instructions[m_newWords[i]].tagsSavedOnSomePath & LinearInstruction::bitOfTag(m_firstTag + tag)))
                continue;
            if (!committed) {
                committed = value;
                appendMove(true, m_firstTag + tag, value);
            }
            if (value == *committed)
                value = TagValue::inOutput;
        }
    }
}

// Numbers registers from the oldest. A value only ever moves down, so the moves can be made in order.
void LinearAutomaton::allocateRegisters()
{
    auto forEachValue = [&](const auto& functor) {
        for (size_t i = 0; i < m_newWords.size(); i += m_tagCount + 1) {
            for (unsigned& value : m_newWords.mutableSpan().subspan(i + 1, m_tagCount)) {
                if (value >= TagValue::firstRegister)
                    functor(value);
            }
        }
    };

    Vector<unsigned, 8> positions;
    m_newRegisterOf.shrink(0);
    forEachValue([&](unsigned value) {
        if (value >= TagValue::position) {
            positions.append(value);
            return;
        }
        while (m_newRegisterOf.size() <= value)
            m_newRegisterOf.append(TagValue::unset);
        m_newRegisterOf[value] = value;
    });
    std::ranges::sort(positions, std::greater { });
    removeRepeatedElements(positions);

    unsigned count = 0;
    for (unsigned& value : m_newRegisterOf) {
        if (value == TagValue::unset)
            continue;
        if (value != TagValue::firstRegister + count)
            appendMove(false, count, value);
        value = TagValue::firstRegister + count++;
    }
    unsigned firstNewRegister = TagValue::firstRegister + count;
    for (unsigned value : positions)
        appendMove(false, count++, value);
    if (m_registers.size() < count)
        m_registers.grow(count);

    forEachValue([&](unsigned& value) {
        if (value >= TagValue::position)
            value = firstNewRegister + (std::ranges::lower_bound(positions, value, std::greater { }) - positions.begin());
        else
            value = m_newRegisterOf[value];
    });
}

#if ENABLE(YARR_LINEAR_JIT)

void LinearAutomaton::explore(unsigned row, unsigned symbol)
{
    constexpr unsigned maxAnswersExplored = 4;

    Edge edge = edgeBehindAnswers(row, symbol);
    if (edge == unknownEdge) {
        edge = buildEdge(row, symbol);
        edgeBehindAnswers(row, symbol) = edge;
    }
    if (edge < firstAction || actionOf(edge).kind != Action::Kind::Query || m_answers.size() == maxAnswersExplored)
        return;
    for (bool holds : { false, true }) {
        m_answers.append({ edge, holds });
        explore(row, symbol);
        m_answers.removeLast();
    }
}

NEVER_INLINE bool LinearAutomaton::tierUp(CharSize charSize)
{
    constexpr size_t maxStatesCompiled = 2048;
    constexpr uint64_t maxInterval = 1ULL << 40;

    unsigned index = charSize == CharSize::Char16;
    if (m_codeIsCurrent[index])
        return false;
    uint64_t maxWork = 16 * std::exchange(m_tierUpInterval, std::min(4 * m_tierUpInterval, maxInterval));
    m_code[index] = { };

    // Compiled code gives up at an edge that was not built, so build the ones that no subject has taken yet too.
    auto hasRoom = [&] {
        return m_states.size() < maxStatesCompiled && cacheSizeInBytes() < m_cacheLimit / 2;
    };
    for (unsigned symbol = 0; symbol < m_symbolCount && hasRoom(); ++symbol)
        startRow(symbol);
    size_t maxStatesExplored = std::min(2 * m_states.size() + 128, maxStatesCompiled / 2);
    m_answers.shrink(0);
    for (unsigned i = 0; i < m_transitions.size() && m_work < maxWork && m_states.size() < maxStatesExplored && hasRoom(); ++i)
        explore(i - i % m_symbolCount, i % m_symbolCount);
    m_work = 0;

    if (m_states.size() <= maxStatesCompiled)
        callRemovable<RemovableFeature::JIT, RemovedFeatureStub::Abort, &jitCompileLinear>(*this, charSize, m_code[index]);
    m_codeIsCurrent[index] = true;
    return !!m_code[index];
}

#endif // ENABLE(YARR_LINEAR_JIT)

} } // namespace JSC::Yarr

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
