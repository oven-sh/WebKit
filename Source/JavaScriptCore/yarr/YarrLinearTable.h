#pragma once

#include "YarrLinearPattern.h"
#include <wtf/HashMap.h>
#include <wtf/text/StringView.h>

namespace JSC { namespace Yarr {

// For one pattern and one subject: whether a thread at an instruction and a position is live, that is, can get to Match.
// A backreference is taken to match any characters of its group, and a LinearCount to make any number of iterations.
// Every call has to be given the same text. See LinearEngine.md.
//
// It has a part for each program, numbered as in LinearPattern::program().
class LinearTable {
    WTF_MAKE_TZONE_ALLOCATED(LinearTable);
    WTF_MAKE_NONCOPYABLE(LinearTable);
public:
    static constexpr unsigned blockSize = 64;

    static int64_t leastStepsToFill(const LinearPattern&, unsigned length);
    // Null if it would take too much memory.
    static std::unique_ptr<LinearTable> tryCreate(const LinearPattern&, unsigned length);

    // Goes on until it is full or steps() has reached maxSteps. The functions below need their part full.
    bool fill(StringView subject, int64_t maxSteps);
    bool isFull(unsigned part) const { return m_parts[part].starts.size() == m_blockCount; }
    bool isFull() const { return isFull(m_pattern.indexOfBody()); }

    bool isStart(unsigned part, unsigned position) const;
    std::optional<unsigned> findStartOfMatch(unsigned position);
    ALWAYS_INLINE bool isLive(StringView subject, unsigned part, unsigned pc, unsigned position)
    {
        unsigned index = indexOf(m_parts[part], position);
        return (wordsOf(subject, m_parts[part], index / blockSize)[pc] >> (index % blockSize)) & 1;
    }

    // The index of a position tells its block, and its bit in the word of each instruction. The words last until another block is asked for.
    unsigned indexOf(unsigned part, unsigned position) const { return indexOf(m_parts[part], position); }
    std::span<const uint64_t> wordsOf(StringView subject, unsigned part, unsigned block) { return wordsOf(subject, m_parts[part], block); }
    // Where a live FixedRun ends.
    unsigned advance(StringView subject, unsigned part, unsigned position, unsigned characters);

    // Writes the tags of the matches that backtracking would find, as far as the output has room. Only for plain programs.
    // False if steps() has reached maxSteps before that. It can go on with the captures that it was given last.
    bool retrace(StringView subject, LinearCaptures&, std::span<int> output, int64_t maxSteps);

    // All the work that was done on it or with it.
    int64_t steps() const { return m_steps; }
    void addSteps(uint64_t steps) { m_steps += steps; }
    size_t estimatedSizeInBytes() const;

private:
    struct Tag {
        int value { -1 };
        unsigned indexOfLastWrite { std::numeric_limits<unsigned>::max() };
    };

    // A block has a word for each instruction, and that a bit for each position. Only what it takes to compute a block again is kept for all.
    struct Part {
        // With how many elements each has for a block.
        void forEachVectorOfCarries(const auto& functor);

        const LinearProgram& program;
        Vector<uint64_t> starts { };
        // For each block, the instructions that can consume their way from it to a live thread in the block before.
        Vector<uint64_t> carries { };
        // For each block and LimitRun, how many of the positions from there on are near enough to a live exit in the blocks before.
        Vector<unsigned> reachesOfRuns { };
        // For each block and FixedRun, how many characters of its set there are in a row in the blocks before, as far as that matters.
        Vector<unsigned> membersOfRuns { };
        // For each 64 boundaries and FixedRun, at which of them the next instruction is live. The first 64 are not of the subject.
        Vector<uint64_t> endsOfRuns { };
        // For each block, if there is a FixedRun.
        Vector<unsigned> boundariesBefore { };
        Vector<uint64_t> cache { };
        Vector<unsigned> blockInCache { };
        // Where retrace() has made a crossing at an instruction, and the place in `outcomes` of the tags that it ended with.
        HashMap<uint64_t, size_t> outcomeOfCrossing { };
        Vector<Tag> outcomes { };
    };

    struct Choice {
        unsigned pc;
        unsigned writeCount;
        bool isInEmptyIteration;
    };

    LinearTable(const LinearPattern&, unsigned length);

    // Counts against the direction of the program, so that a bit depends only on lower ones. It is its own inverse.
    unsigned indexOf(const Part& part, unsigned position) const { return part.program.direction == Forward ? m_blockCount * blockSize - 1 - position : position; }

    ALWAYS_INLINE std::span<const uint64_t> wordsOf(StringView subject, Part& part, unsigned block)
    {
        size_t slot = block & (part.blockInCache.size() - 1);
        size_t size = part.program.instructions.size();
        auto words = part.cache.mutableSpan().subspan(slot * size, size);
        if (std::exchange(part.blockInCache[slot], block) != block) [[unlikely]]
            computeBlock(subject, part, block, words);
        return words;
    }

    void computeBlock(StringView subject, Part&, unsigned block, std::span<uint64_t> words);
    template<typename CharType> void readBlock(std::span<const CharType>, const Part&, unsigned block);
    uint64_t positionsWithinLimit(Part&, unsigned block, unsigned run, uint64_t ends);
    uint64_t positionsOfFixedRun(Part&, unsigned block, unsigned run, uint64_t ends, uint64_t members);
    uint64_t positionsBefore(unsigned set);
    uint64_t positionsBehind(unsigned set);
    uint64_t positionsOfLookaround(const Part&, unsigned lookaround, unsigned block) const;
    unsigned follow(const LinearProgram&, unsigned pc, std::span<const uint64_t> words, unsigned bit);
    void makeRoomForCrossings();
    bool retrace(StringView subject, unsigned part, std::optional<unsigned> start, std::span<int> output, int64_t maxSteps);

    const LinearPattern& m_pattern;
    const unsigned m_blockCount;
    Vector<Part> m_parts;
    int64_t m_steps { 0 };
    size_t m_sizeOfCrossings { 0 };
    // A path makes a crossing where its index goes below a multiple of this power of two.
    unsigned m_distanceOfCrossings { 16 };
    uint64_t m_stamp { 0 };

    // Of the block that was read last. A boundary is a position of the subject that is not inside a surrogate pair.
    uint64_t m_boundaries { 0 };
    unsigned m_symbolBehindBlock { 0 };
    Vector<unsigned, blockSize> m_symbolsInBlock;
    Vector<uint64_t> m_positionsBeforeSymbol;
    Vector<std::pair<uint64_t, uint64_t>> m_stampAndPositionsOfSet;
    Vector<uint64_t, 4> m_pendingInstructions;

    // For retrace().
    struct {
        unsigned pc { 0 };
        unsigned position { 0 };
        unsigned firstIndex { 0 };
        Vector<Tag, 16> tags;
        Vector<uint64_t, 16> newCrossings;
    } m_path;

    // For follow().
    Vector<uint64_t> m_stampOfInstruction;
    Vector<Choice, 16> m_choices;
    Vector<unsigned, 16> m_writes;
};

} } // namespace JSC::Yarr
