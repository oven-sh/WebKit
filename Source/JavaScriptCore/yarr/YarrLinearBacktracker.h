#pragma once

#include "YarrLinearTable.h"

namespace JSC { namespace Yarr {

// Entries with keys of a few words, numbered in the order in which they were added. No key may begin with another.
class LinearMemo {
public:
    struct Outcomes {
        uint64_t failed { 0 };
        uint64_t matched { 0 };
    };

    LinearMemo();

    std::optional<unsigned> find(std::span<const unsigned> key) const;
    // There is always memory for the first.
    std::optional<unsigned> tryAdd(std::span<const unsigned> key, std::span<const unsigned> moreWords);
    // Returns the new number of each entry that stays.
    Vector<unsigned> keepOnly(const BitVector& entries);

    Outcomes& operator[](unsigned entry) LIFETIME_BOUND { return m_entries[entry].outcomes; }
    // The key, and the words that were added behind it.
    std::span<const unsigned> wordsOf(unsigned entry) const LIFETIME_BOUND { return m_words.subspan(m_entries[entry].firstWord, m_entries[entry].wordCount); }
    unsigned size() const { return m_entries.size(); }
    size_t sizeInBytes() const { return m_entries.sizeInBytes() + m_words.sizeInBytes() + m_lastEntryOfBucket.sizeInBytes(); }
    size_t estimatedSizeInBytes() const { return capacityInBytes(m_entries, m_words, m_lastEntryOfBucket); }

private:
    struct Entry {
        Outcomes outcomes;
        unsigned firstWord;
        unsigned wordCount;
        unsigned hash;
        unsigned previousInBucket;
    };

    void link(unsigned entry);
    void rehash(size_t buckets);

    Vector<Entry> m_entries;
    Vector<unsigned> m_words;
    Vector<unsigned> m_lastEntryOfBucket;
};

// Matches a pattern that is not plain in the subject of a full table. It backtracks, but takes only live branches, and goes on from an
// instruction at a position only once for the same count and the same texts of the groups that are referenced later. See LinearEngine.md.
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
    struct Thread {
        unsigned pc { 0 };
        unsigned position { 0 };
        // The iterations that it has begun of the LinearCount that it is in.
        unsigned count { 0 };
        bool isInEmptyIteration { false };
    };

    struct Job {
        enum class Kind : unsigned {
            RestoreTag, // index: a tag. value: what it was.
            Visit, // index: a position. value: a count.
            CallForAllEnds, // The same.
            ContinueRun, // The same, and above the count the characters that the run may still take.
            // The index of the following is an entry of the memo.
            TakeEndOfRun, // value: positions.
            TakeResult, // value: a count, and above it where the result is in the words of the entry.
            RememberPositions, // value: positions.
            RememberRank, // value: see beginRankedIteration().
        };

        bool hasEntry() const { return kind >= Kind::TakeEndOfRun; }

        Kind kind : 3;
        unsigned isInEmptyIteration : 1 { false };
        unsigned pc : 28 { 0 };
        unsigned index;
        uint64_t value;
    };

    enum class Results : uint8_t { None, First, All };

    // Of the body, of a lookaround, of a trial by beginRankedIteration(), or of a count in a count. That finds its ends before its caller
    // goes on, and they serve for any counts around it. To tell those apart would take time exponential in how deep they are.
    struct Call {
        const LinearProgram* program { nullptr };
        unsigned part { 0 };
        // Not 0 for a count. What has failed there has only no more ends to add to those of this call.
        unsigned number { 0 };
        unsigned firstJob { 0 };
        unsigned firstResult { 0 };
        Thread caller { };
        Results results { Results::First };
        bool hasMatched { false };
    };

    struct ReferencedGroup {
        unsigned firstTag;
        std::array<int, 2> bounds { -1, -1 };
        // Where the text of those bounds was met first.
        std::array<int, 2> firstBounds { -1, -1 };
    };

    enum class KeyKind : uint8_t { Positions, PositionsInEmptyIteration, Rank, Results, Text };

    JSRegExpResult run();
    bool execute();
    bool resume();
    bool isNewThread();
    bool beginRankedIteration(unsigned rank, const Thread& highest, unsigned countAround);
    bool repeat(const LinearInstruction&);
    void scanRun(unsigned pc, unsigned limit);
    bool consumeBackReference(const LinearInstruction&);
    bool hasSameText(unsigned first, unsigned second, unsigned length, bool ignoresCase);
    bool captureInLookaround(unsigned lookaround);

    bool call(const LinearInstruction&, Results);
    void enter(unsigned part, unsigned number, Results, const Thread&);
    bool returnFromCall();
    std::pair<unsigned, unsigned> tagsOfResults(const LinearInstruction&, const LinearProgram&) const;
    std::span<const unsigned> keyOfResults(const LinearInstruction&, Results);
    void addResult();
    bool takeResult(unsigned entry, unsigned offset);

    void forEachTagReadLater(unsigned part, unsigned pc, const Invocable<void(unsigned tag, int value)> auto&);
    void findFirstBounds(ReferencedGroup&);
    unsigned entryOfText(unsigned begin, unsigned length);
    std::span<const unsigned> makeKey(KeyKind, unsigned part, unsigned pc, unsigned place, unsigned count, unsigned call);
    unsigned addEntry(std::span<const unsigned> key, std::span<const unsigned> moreWords = { });
    unsigned ensureEntry(std::span<const unsigned> key);
    unsigned ensureEntry(KeyKind, unsigned pc, unsigned place, unsigned count);
    void makeRoom();

    ALWAYS_INLINE bool isLive(unsigned pc, unsigned position) { return m_table.isLive(m_subject, m_call.part, pc, position); }
    void setTag(unsigned tag, int value);
    void push(Job);
    void push(const Thread&);

    const LinearPattern& m_pattern;
    LinearTable& m_table;
    LinearMemo m_memo;
    size_t m_maxSizeOfMemo;
    Vector<ReferencedGroup, 2> m_referencedGroups;
    Vector<unsigned, 16> m_key;
    int m_startWhenRoomWasMade { 0 };
    unsigned m_numberOfLastCall { 0 };
    bool m_lastTrialHasFailed { false };
    bool m_needsRoom { false };
    bool m_isOutOfMemory { false };

    // For the current search.
    StringView m_subject;
    int64_t m_maxSteps { 0 };
    Thread m_thread;
    bool m_goesOn { false };
    Call m_call;
    Vector<Call> m_outerCalls;
    // Of the calls that have not returned. Each is a position and some tags.
    Vector<unsigned> m_results;
    Vector<int> m_tags;
    Vector<int> m_tagsOfLookaround;
    LinearCaptures m_capturesOfLookaround;
    Vector<Job, 64> m_jobs;
};

} } // namespace JSC::Yarr
