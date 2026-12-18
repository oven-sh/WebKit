#pragma once

#include "YarrLinearAutomaton.h"
#include "YarrLinearBacktracker.h"
#include <wtf/text/StringView.h>
#include <wtf/text/WTFString.h>

namespace JSC { namespace Yarr {

// The non-backtracking engine for one pattern. It works on one match at a time, for as many steps as it is given. It knows of no VM, and can be
// handed from thread to thread. See LinearEngine.md.
class LinearMatcher {
    WTF_MAKE_TZONE_ALLOCATED(LinearMatcher);
    WTF_MAKE_NONCOPYABLE(LinearMatcher);
public:
    LinearMatcher(StringView source, OptionSet<Flags>);
    ~LinearMatcher();

    bool isFor(StringView source, OptionSet<Flags> flags) const { return flags == m_flags && source == m_source; }

    // The match before need not have ended. Until forgetSubject() all have to be in the same text, wherever that is kept, and share a table.
    void beginMatch(unsigned length, unsigned start, bool needsCaptures);
    void forgetSubject();

    // Unless it is 0, the match needs compile() instead of advance(). That cannot be interrupted, and takes about so many.
    int64_t stepsOfCompilation() const;
    // False if there is not enough memory or stack for the pattern.
    bool compile();

    // ErrorHitLimit: it needs more steps. ErrorNoMemory: no number would help. Otherwise the match has ended, and the output is its offset vector.
    JSRegExpResult advance(StringView subject, int64_t steps, Vector<int>& output);
    bool knowsThereIsMatch() const;
    int64_t stepsOfMatch() const { return m_stepsOfMatch; }

    size_t estimatedSizeInBytes() const;

    // For LinearAutomaton.
    const LinearPattern& pattern() const LIFETIME_BOUND { return m_unrolledPattern ? *m_unrolledPattern : *m_pattern; }
    int64_t& remainingSteps() LIFETIME_BOUND { return m_remainingSteps; }
    JSRegExpResult testLookaround(unsigned index, StringView subject, unsigned position, bool hasBegun);
    void leaveCapturesToTable() { m_leavesCapturesToTable = true; }

private:
    // How far the automata or the table have got with the match.
    struct Attempt {
        enum class Phase : uint8_t { New, Searching, Capturing };

        Phase phase { Phase::New };
        Vector<int> output;
        LinearCaptures captures;
    };

    // Of one program.
    struct Automata {
        std::unique_ptr<LinearAutomaton> finder;
        std::unique_ptr<LinearAutomaton> capturer;
    };

    bool isCompiled() const { return m_pattern && m_length <= m_pattern->maxLengthOfSubject; }
    void compileUnrolled();
    void didCompile(const LinearPattern&);
    void deleteTable();
    bool canUseAutomata() const;
    bool isTurnOfTable() const;
    std::optional<unsigned> takeStart(Attempt&) const;
    JSRegExpResult advanceAutomata(StringView subject);
    JSRegExpResult advanceTable(StringView subject);
    JSRegExpResult matchWithTable(StringView subject, int64_t maxSteps);
    LinearAutomaton& ensureAutomaton(unsigned program, LinearAutomaton::Goal);
    void numberDuplicateGroups(std::span<int> output) const;

    const String m_source;
    const OptionSet<Flags> m_flags;
    bool m_isUnsupported { false };
    int64_t m_stepsToParse { 0 };
    int64_t m_stepsToCompile { 0 };
    std::unique_ptr<LinearPattern> m_pattern;
    // For the automata, if they cannot use the other. It is compiled when tables take as long as that does.
    std::unique_ptr<LinearPattern> m_unrolledPattern;
    std::optional<int64_t> m_stepsUntilUnrolling;
    size_t m_patternSizeInBytes { 0 };
    Vector<Automata> m_automata;

    // Of the subject.
    unsigned m_length { 0 };
    bool m_hasMemoryForTable { true };
    int64_t m_stepsOfAutomata { 0 };
    std::unique_ptr<LinearTable> m_table;
    std::unique_ptr<LinearBacktracker> m_backtracker;

    // Of the match.
    unsigned m_start { 0 };
    bool m_isInMatch { false };
    bool m_needsCaptures { false };
    bool m_leavesCapturesToTable { false };
    int64_t m_remainingSteps { 0 };
    int64_t m_stepsOfMatch { 0 };
    Attempt m_attemptOfAutomata;
    Attempt m_attemptOfTable;
};

} } // namespace JSC::Yarr
