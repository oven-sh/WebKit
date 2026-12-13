/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "YarrLinearAutomaton.h"
#include <wtf/text/StringView.h>

namespace JSC { namespace Yarr {

// The non-backtracking engine for one RegExp. Only the thread of its VM may use it. See LinearEngine.md.
//
// Everything but following built transitions through the subject costs credit, in steps of backtracking.
// A match that runs out of it is given up. What was built for it stays.
class LinearMatcher {
    WTF_MAKE_TZONE_ALLOCATED(LinearMatcher);
    WTF_MAKE_NONCOPYABLE(LinearMatcher);
public:
    explicit LinearMatcher(unsigned sourceLength);
    ~LinearMatcher();

    enum class Status : uint8_t { Ready, NeedsCredit, Unsupported };
    Status prepare(StringView source, OptionSet<Flags>, int64_t credit);

    // Without an output it finds only the bounds. The start of the result is JSRegExpResult::ErrorHitLimit when out of credit.
    ALWAYS_INLINE MatchResult match(StringView subject, unsigned start, int* output)
    {
        if (start > subject.length()) [[unlikely]]
            return MatchResult::failed();
        if (subject.length() - start > m_maxDistanceFromEnd) {
            start = subject.length() - m_maxDistanceFromEnd;
            if (U16_IS_LEAD(subject[start - 1]))
                --start;
        }
        if (m_needsMoreThanSearch) [[unlikely]]
            return matchSlow(subject, start, output);
        return search(subject, start, output);
    }

    size_t estimatedSizeInBytes() const;

    // For LinearAutomaton.
    const LinearPattern& pattern() const LIFETIME_BOUND { return *m_pattern; }
    JSRegExpResult testLookaround(unsigned index, unsigned position);
    bool spend(uint64_t work)
    {
        m_credit -= work;
        return m_credit >= 0;
    }

private:
    struct Lookaround {
        std::unique_ptr<LinearAutomaton> tester;
        std::unique_ptr<LinearAutomaton> marker;
        std::unique_ptr<LinearAutomaton> capturer;
        // For the current match.
        uint64_t charactersRead { 0 };
        Vector<int> marks;
    };

    static ALWAYS_INLINE MatchResult run(LinearAutomaton& automaton, StringView subject, unsigned start, int* output)
    {
        return subject.is8Bit() ? automaton.run(subject.span8(), start, output) : automaton.run(subject.span16(), start, output);
    }

    ALWAYS_INLINE MatchResult search(StringView subject, unsigned start, int* output)
    {
        return run(output && m_capturingSearcher ? *m_capturingSearcher : *m_searcher, subject, start, output ? output : m_bounds.data());
    }

    void payForCompiling(uint64_t instructions);
    MatchResult matchSlow(StringView, unsigned start, int* output);
    LinearAutomaton& ensureAutomaton(std::unique_ptr<LinearAutomaton>&, unsigned lookaround, LinearAutomaton::Goal);
    bool markPositions(unsigned lookaround);
    bool captureInLookarounds(const LinearProgram&, int* output);

    std::unique_ptr<LinearPattern> m_pattern;
    std::unique_ptr<LinearAutomaton> m_searcher;
    std::unique_ptr<LinearAutomaton> m_capturingSearcher;
    Vector<Lookaround> m_lookarounds;
    StringView m_subject;
    int64_t m_credit { 0 };
    size_t m_patternSizeInBytes { 0 };
    unsigned m_instructionsPaidFor { 0 };
    std::array<int, 2> m_bounds { };
    unsigned m_maxDistanceFromEnd { 0 };
    bool m_needsMoreThanSearch { false };
    bool m_isUnsupported { false };
};

} } // namespace JSC::Yarr
