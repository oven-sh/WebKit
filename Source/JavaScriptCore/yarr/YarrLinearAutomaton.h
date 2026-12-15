#pragma once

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
        // Writes the bounds of the match that backtracking would find.
        Search,
        // Writes the tags of the match that backtracking would find at one position.
        Capture,
        // Stops at any match at one position, and has no output.
        Test,
    };

    LinearAutomaton(LinearMatcher&, const LinearProgram&, Goal, unsigned firstTag, unsigned endTag, size_t cacheLimit);
    ~LinearAutomaton();

    // ErrorHitLimit: the matcher is out of steps. Without a start it goes on from there, and has to be given the same text and output.
    JSRegExpResult run(StringView subject, std::optional<unsigned> start, std::span<int> output);

    size_t estimatedSizeInBytes() const;

private:
    // Below firstAction: go on in the state whose row of transitions begins at this index.
    using Edge = uint32_t;
    static constexpr Edge firstAction = 1U << 31;
    static constexpr Edge unknownEdge = std::numeric_limits<Edge>::max();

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
        // Step: a row. Query: a lookaround.
        unsigned operand { 0 };
        unsigned firstMove { 0 };
        unsigned moveCount { 0 };
        std::array<Edge, 2> edgeForAnswer { unknownEdge, unknownEdge };
        Edge previousOfState { unknownEdge };
    };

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

    enum class Closure : uint8_t { Complete, CutsOffRest, NeedsAnswer, TooLarge };

    template<MatchDirection, typename CharType> JSRegExpResult runInDirection(std::span<const CharType>, std::span<int> output);
    Edge resolve(unsigned symbol, StringView subject);
    void perform(const Action&, unsigned position, std::span<int> output);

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

    Action& actionOf(Edge edge) { return m_actions[edge - firstAction]; }
    State& stateOf(unsigned row) { return m_states[row / m_symbolCount]; }
    std::span<const Move> movesOf(const Action& action) const { return m_moves.subspan(action.firstMove, action.moveCount); }

    LinearMatcher& m_matcher;
    const LinearPattern& m_pattern;
    const LinearProgram& m_program;
    const Goal m_goal;
    const unsigned m_firstTag;
    const unsigned m_tagCount;
    const unsigned m_symbolCount;
    const size_t m_cacheLimit;

    // The cache.
    Vector<Edge> m_transitions;
    Vector<State> m_states;
    Vector<unsigned> m_words;
    Vector<Action> m_actions;
    Vector<Move> m_moves;
    Vector<Edge> m_startRowOfContext;
    HashMap<uint64_t, unsigned> m_lastStateOfHash;

    // Of the current run.
    Vector<int> m_registers;
    unsigned m_position { 0 };
    Edge m_row { unknownEdge };
    bool m_isInQuery { false };

    // For the edge that is being built.
    Vector<Answer> m_answers;
    Vector<Job> m_jobs;
    Vector<unsigned> m_tags;
    Vector<unsigned> m_newWords;
    size_t m_maxNewWords { 0 };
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
    uint64_t m_work { 0 };
};

} } // namespace JSC::Yarr
