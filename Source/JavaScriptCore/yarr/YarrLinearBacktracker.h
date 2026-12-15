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

    // Writes the tags as far as the output has room. ErrorHitLimit: the steps of the table have reached maxSteps. What it has learned stays.
    JSRegExpResult search(StringView subject, unsigned start, std::span<int> output, int64_t maxSteps);

    // Whether the work is about linear so far, or what is remembered is found again. Neither is so where each attempt has a text of its own:
    // the same instructions see the same positions over and over, each time for another text.
    bool isOfUse() const { return m_visitCount <= 2 * m_splitCount * m_subjectLength || m_hitCount >= 2 * m_longTextCount; }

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
    uint64_t m_splitCount { 0 };
    uint64_t m_subjectLength { 0 };
    // Where paths join: how often the outcome was not known, and how often it was.
    uint64_t m_visitCount { 0 };
    uint64_t m_hitCount { 0 };
    // Of more than one character.
    uint64_t m_longTextCount { 0 };

    // For the current search.
    StringView m_subject;
    int64_t m_maxSteps { 0 };
    Vector<int> m_tags;
    Vector<int> m_tagsOfLookaround;
    Vector<Job, 64> m_jobs;
    std::optional<unsigned> m_numberOfCurrentTexts;
    uint64_t m_tagsOfCurrentTexts { 0 };
    bool m_isOutOfMemory { false };
};

} } // namespace JSC::Yarr
