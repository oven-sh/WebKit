#pragma once

#include "MatchResult.h"
#include "YarrLinearJIT.h"
#include "YarrLinearPattern.h"
#include <wtf/HashMap.h>
#include <wtf/text/StringView.h>

namespace JSC { namespace Yarr {

class LinearMatcher;

// A tagged DFA for one LinearProgram. Its states are built when a subject first needs them. See LinearEngine.md.
class LinearAutomaton {
    WTF_MAKE_TZONE_ALLOCATED(LinearAutomaton);
    WTF_MAKE_NONCOPYABLE(LinearAutomaton);
public:
    enum class Goal : uint8_t {
        // Finds the match that backtracking would, writes its tags to the output, and returns its bounds.
        Search,
        // The same for the body of a lookaround at one position. A start of 0 means a match, and the end is how far it read.
        Capture,
        // As Capture, but stops at any match and has no output.
        Test,
        // Sets a bit of the output for every position where any match ends. Never returns a match.
        MarkEnds,
    };

    // Below firstAction: go on in the state whose row of transitions begins at this index.
    using Edge = uint32_t;
    static constexpr Edge firstAction = 1U << 31;
    static constexpr Edge unknownEdge = std::numeric_limits<Edge>::max();

    struct Transition {
        Edge edge { unknownEdge };
        // The profile for the JIT.
        uint32_t count { 0 };
    };

    struct Move {
        enum class From : uint8_t { Register, Position, Unset };
        friend bool operator==(const Move&, const Move&) = default;

        bool isToOutput;
        From from;
        unsigned destination;
        // A register, or what to subtract from the position.
        unsigned source;
    };

    struct Action {
        enum class Kind : uint8_t { Step, Accept, Reject, Query };

        Kind kind;
        bool marksEnd { false };
        // Step: a row. Query: a lookaround.
        unsigned operand { 0 };
        unsigned firstMove { 0 };
        unsigned moveCount { 0 };
        std::array<Edge, 2> edgeForAnswer { unknownEdge, unknownEdge };
        Edge previousOfState { unknownEdge };
    };

    LinearAutomaton(LinearMatcher&, const LinearProgram&, Goal, unsigned firstTag, unsigned endTag, size_t cacheLimit);
    ~LinearAutomaton();

    // The start of the result is JSRegExpResult::ErrorHitLimit if the matcher ran out of credit.
    template<typename CharType>
    ALWAYS_INLINE MatchResult run(std::span<const CharType> subject, unsigned start, int* output)
    {
#if ENABLE(YARR_LINEAR_JIT)
        if (auto& code = m_code[sizeof(CharType) - 1]) [[likely]] {
            MatchResult result = code.execute(subject, start, output);
            if (result.start != static_cast<size_t>(JSRegExpResult::JITCodeFailure)) [[likely]]
                return result;
        }
#endif
        return interpret(subject, start, output);
    }

    // Whether it tracks captures and has filled its cache. The run that first fills it stops as if out of credit.
    bool hasTooManyStatesForCaptures() const { return m_hasTooManyStatesForCaptures; }

    // Finds the tags of a match that is known to begin at `start` and to end no later than `end`, without states.
    // Returns false when out of credit or memory.
    bool retrace(StringView subject, unsigned start, unsigned end, int* output);

    size_t estimatedSizeInBytes() const;

private:
    friend class LinearGenerator;

    enum class Starts : uint8_t { Never, Once, Always };

    // Its words are its threads, highest priority first: for each a pc, then a value for each tag.
    struct State {
        unsigned firstWord;
        unsigned wordCount;
        unsigned previousWithSameHash;
        Edge lastAction;
        uint16_t context;
        Starts starts;
    };

    struct Answer {
        Edge query;
        bool holds;
    };

    struct Job {
        enum class Kind : uint8_t { Visit, VisitInEmptyIteration, RestoreTag };
        Kind kind;
        unsigned index;
        unsigned value;
    };

    enum class Closure : uint8_t { Complete, CutsOffRest, NeedsAnswer };

    template<typename CharType> MatchResult interpret(std::span<const CharType>, unsigned start, int* output);
    template<MatchDirection, typename CharType> MatchResult interpretInDirection(std::span<const CharType>, unsigned start, int* output);
    template<MatchDirection, typename CharType> bool retraceInDirection(std::span<const CharType>, unsigned start, unsigned end, int* output);
    Edge resolve(unsigned row, unsigned symbol, unsigned position);
    void perform(const Action&, unsigned position, int* output);

    unsigned startRow(unsigned symbolBehind);
    unsigned internState(unsigned context, Starts);
    Edge internAction(unsigned row, Action);
    Edge& edgeBehindAnswers(unsigned row, unsigned symbol);
    Edge buildEdge(unsigned row, unsigned symbol);
    Closure follow(unsigned pc, unsigned context, unsigned symbol);
    std::optional<bool> answerOf(unsigned lookaround, unsigned context, unsigned symbol);
    void appendThread(unsigned pc);
    void appendMove(bool isToOutput, unsigned destination, unsigned value);
    void commitTags();
    void allocateRegisters();
    size_t cacheSizeInBytes() const;
    unsigned clearCacheKeeping(unsigned row);

#if ENABLE(YARR_LINEAR_JIT)
    bool tierUp(CharSize);
    void explore(unsigned row, unsigned symbol);
#endif

    Action& actionOf(Edge edge) { return m_actions[edge - firstAction]; }
    State& stateOf(unsigned row) { return m_states[row / m_symbolCount]; }
    std::span<const Move> movesOf(const Action& action) const { return m_moves.subspan(action.firstMove, action.moveCount); }

#if ENABLE(YARR_LINEAR_JIT)
    std::array<LinearCode, 2> m_code;
    std::array<bool, 2> m_codeIsCurrent { };
    uint64_t m_tierUpInterval { 0 };
#endif
    // In characters interpreted.
    int64_t m_timeUntilTierUp { std::numeric_limits<int64_t>::max() };

    LinearMatcher& m_matcher;
    const LinearPattern& m_pattern;
    const LinearProgram& m_program;
    const Goal m_goal;
    const unsigned m_firstTag;
    const unsigned m_tagCount;
    const unsigned m_symbolCount;
    const size_t m_cacheLimit;

    // The cache.
    Vector<Transition> m_transitions;
    Vector<State> m_states;
    Vector<unsigned> m_words;
    Vector<Action> m_actions;
    Vector<Move> m_moves;
    Vector<Edge> m_startRowOfContext;
    HashMap<uint64_t, unsigned> m_lastStateOfHash;
    bool m_hasTooManyStatesForCaptures { false };

    Vector<int> m_registers;

    // For the edge that is being built.
    Vector<Answer> m_answers;
    Vector<Job> m_jobs;
    Vector<unsigned> m_tags;
    Vector<unsigned> m_newWords;
    Vector<Move> m_newMoves;
    Vector<unsigned> m_newRegisterOf;
    struct Stamps {
        std::array<unsigned, 2> visited { };
        // Of a family.
        unsigned appended { 0 };
        unsigned highestPCAppended { 0 };
    };
    Vector<Stamps> m_stamps;
    unsigned m_stamp { 0 };
    unsigned m_unansweredLookaround { 0 };
    bool m_reachedMatch { false };
    // In units that take about as long as a step of backtracking.
    uint64_t m_work { 0 };
};

} } // namespace JSC::Yarr
