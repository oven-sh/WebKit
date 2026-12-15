#pragma once

#include "YarrLinearTable.h"
#include <wtf/text/StringHash.h>
#include <wtf/text/WTFString.h>

namespace JSC { namespace Yarr {

// Matches a pattern with backreferences in the subject of a full table. It backtracks, but takes only live branches, and goes on
// from an instruction at a position only once for the same texts of the groups that are referenced later. See LinearEngine.md.
class LinearBacktracker {
    WTF_MAKE_TZONE_ALLOCATED(LinearBacktracker);
    WTF_MAKE_NONCOPYABLE(LinearBacktracker);
public:
    LinearBacktracker(const LinearPattern&, LinearTable&);

    // Writes the tags as far as the output has room. ErrorHitLimit: the steps of the table have reached maxSteps. Without a start it goes
    // on from there. With one, only what it has learned stays.
    JSRegExpResult search(StringView subject, std::optional<unsigned> start, std::span<int> output, int64_t maxSteps);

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

    // Of the body or of a lookaround.
    struct Run {
        size_t firstJob;
        unsigned pc;
        unsigned position;
        bool goesOn { true };
        bool isInEmptyIteration { false };
        bool hasMatched { false };
        // Only behind an instruction where paths join can a thread repeat another. It looks at the next Split, or before it opens a referenced
        // group: in there each attempt has a text of its own.
        bool hasJoined { false };
    };

    // Of 64 positions.
    struct Outcomes {
        uint64_t known { 0 };
        uint64_t matched { 0 };
    };

    JSRegExpResult run(unsigned part, unsigned start);
    std::optional<unsigned> consumeBackReference(unsigned part, const LinearInstruction&, unsigned position);
    bool captureInLookaround(unsigned lookaround, unsigned position);
    Outcomes& outcomesOf(unsigned part, const Job&);
    unsigned numberOfTexts(uint64_t tagsReadLater);
    int exchangeTag(unsigned tag, int value);
    void setTag(unsigned tag, int value);
    void push(Job);

    const LinearPattern& m_pattern;
    LinearTable& m_table;
    HashMap<std::pair<uint64_t, uint64_t>, Outcomes> m_outcomes;
    HashMap<String, unsigned> m_numberOfTexts;
    size_t m_sizeOfMaps { 0 };

    // For the current search.
    StringView m_subject;
    int64_t m_maxSteps { 0 };
    Vector<int> m_tags;
    Vector<int> m_tagsOfLookaround;
    LinearCaptures m_capturesOfLookaround;
    Vector<Job, 64> m_jobs;
    // The innermost first.
    Vector<Run, 1> m_suspendedRuns;
    std::optional<unsigned> m_numberOfCurrentTexts;
    uint64_t m_tagsOfCurrentTexts { 0 };
    bool m_isOutOfMemory { false };
};

} } // namespace JSC::Yarr
