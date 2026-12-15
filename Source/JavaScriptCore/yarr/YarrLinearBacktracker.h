#pragma once

#include "YarrLinearTable.h"
#include <wtf/text/StringHash.h>
#include <wtf/text/WTFString.h>

namespace JSC { namespace Yarr {

// Matches a pattern with backreferences in the subject of a full table. It backtracks, but takes only live branches, and goes on
// from an instruction at a position only once for the same texts of the referenced groups. See LinearEngine.md.
class LinearBacktracker {
    WTF_MAKE_TZONE_ALLOCATED(LinearBacktracker);
    WTF_MAKE_NONCOPYABLE(LinearBacktracker);
public:
    LinearBacktracker(const LinearPattern&, LinearTable&);

    // Writes the tags as far as the output has room. ErrorHitLimit: the steps of the table have reached maxSteps. What it has learned stays.
    JSRegExpResult search(StringView subject, unsigned start, std::span<int> output, int64_t maxSteps);

    // Whether what it remembers has been of use. It is not where each attempt has a text of its own, of which there are few if they are
    // single characters. A search that begins again finds what it remembers of each attempt once, which does not count for much.
    bool isOfUse() const { return m_longTextCount < 8 || m_hitCount >= 2 * m_longTextCount; }

    size_t estimatedSizeInBytes() const;

private:
    struct Job {
        enum class Kind : uint8_t { Visit, RememberOutcome, RestoreTag };

        Kind kind;
        bool isInEmptyIteration;
        // A pc and a position, or a tag and its value.
        unsigned index;
        unsigned value;
    };

    // Of 64 positions.
    struct Outcomes {
        uint64_t known { 0 };
        uint64_t matched { 0 };
    };

    JSRegExpResult run(unsigned part, unsigned position);
    std::optional<unsigned> consumeBackReference(const LinearInstruction&, MatchDirection, unsigned position);
    Outcomes& outcomesOf(unsigned part, const Job&);
    unsigned numberOfTexts();
    int exchangeTag(unsigned tag, int value);
    void push(Job);

    const LinearPattern& m_pattern;
    LinearTable& m_table;
    HashMap<std::pair<uint64_t, uint64_t>, Outcomes> m_outcomes;
    HashMap<String, unsigned> m_numberOfTexts;
    size_t m_sizeOfMaps { 0 };
    uint64_t m_longTextCount { 0 };
    uint64_t m_hitCount { 0 };

    // For the current search.
    StringView m_subject;
    int64_t m_maxSteps { 0 };
    Vector<int> m_tags;
    Vector<Job, 64> m_jobs;
    std::optional<unsigned> m_numberOfCurrentTexts;
    bool m_isOutOfMemory { false };
};

} } // namespace JSC::Yarr
