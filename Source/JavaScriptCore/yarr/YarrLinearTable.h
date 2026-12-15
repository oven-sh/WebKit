#pragma once

#include "YarrLinearPattern.h"
#include <wtf/HashMap.h>
#include <wtf/text/StringView.h>

namespace JSC { namespace Yarr {

// For one pattern and one subject: whether a thread at an instruction and a position is live, that is, can get to Match.
// A backreference is taken to match any characters of its group. Every call has to be given the same text. See LinearEngine.md.
//
// It has a part for each program, numbered as in LinearPattern::program().
class LinearTable {
    WTF_MAKE_TZONE_ALLOCATED(LinearTable);
    WTF_MAKE_NONCOPYABLE(LinearTable);
public:
    static int64_t leastStepsToFill(const LinearPattern&, unsigned length);
    // Null if it would take too much memory.
    static std::unique_ptr<LinearTable> tryCreate(const LinearPattern&, unsigned length);

    // Goes on until it is full or steps() has reached maxSteps. The functions below need their part full.
    bool fill(StringView subject, int64_t maxSteps);
    bool isFull(unsigned part) const { return m_parts[part].starts.size() == m_blockCount; }
    bool isFull() const { return isFull(m_pattern.indexOfBody()); }

    bool isStart(unsigned part, unsigned position) const;
    std::optional<unsigned> findStartOfMatch(unsigned position);
    bool isLive(StringView subject, unsigned part, unsigned pc, unsigned position)
    {
        unsigned index = indexOf(m_parts[part], position);
        return (wordsOf(subject, m_parts[part], index / blockSize)[pc] >> (index % blockSize)) & 1;
    }

    // Writes the tags of the matches that backtracking would find, as far as the output has room. Not with backreferences.
    // False if steps() has reached maxSteps before that. It can go on with the captures that it was given last.
    bool retrace(StringView subject, LinearCaptures&, std::span<int> output, int64_t maxSteps);

    // All the work that was done on it or with it.
    int64_t steps() const { return m_steps; }
    void addSteps(uint64_t steps) { m_steps += steps; }
    size_t estimatedSizeInBytes() const;

private:
    static constexpr unsigned blockSize = 64;

    struct Tag {
        int value { -1 };
        unsigned indexOfLastWrite { std::numeric_limits<unsigned>::max() };
    };

    // A block has a word for each instruction, and that a bit for each position. Only what it takes to compute a block again is kept for all.
    struct Part {
        const LinearProgram& program;
        Vector<uint64_t> starts { };
        // For each block, the instructions that can consume their way from it to a live thread in the block before.
        Vector<uint64_t> carries { };
        Vector<uint64_t> cache { };
        Vector<unsigned> blockInCache { };
        // Where retrace() has entered a block at an instruction, and the place in `outcomes` of the tags that it ended with.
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
    // Only the edges of blocks at multiples of this power of two count as crossings.
    unsigned m_distanceOfCrossings { blockSize };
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
