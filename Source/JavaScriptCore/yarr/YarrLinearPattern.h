#pragma once

#include "YarrPattern.h"
#include <expected>
#include <wtf/BitVector.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/Vector.h>

// The immutable half of the non-backtracking engine: a pattern as prioritized NFAs. See LinearEngine.md.

namespace JSC { namespace Yarr {

size_t capacityInBytes(const auto&... vectors)
{
    return (... + (vectors.capacity() * sizeof(vectors[0])));
}

class LinearSet {
public:
    // What is read beyond either end of the subject. It makes ^, $ and one-character lookarounds plain membership tests.
    static constexpr char32_t edge = UCHAR_MAX_VALUE + 1;

    // Call normalize() after the last add().
    void add(char32_t begin, char32_t end) { m_ranges.append({ begin, end }); }
    void add(char32_t character) { add(character, character); }
    void add(const LinearSet& other) { m_ranges.appendVector(other.m_ranges); }
    void normalize();

    LinearSet inverted() const;
    bool contains(char32_t) const;
    bool hasNonBMPCharacters() const { return !m_ranges.isEmpty() && !U_IS_BMP(m_ranges.last().end); }
    const Vector<CharacterRange>& ranges() const LIFETIME_BOUND { return m_ranges; }

    friend bool operator==(const LinearSet&, const LinearSet&) = default;

private:
    Vector<CharacterRange> m_ranges;
};

// Characters that no set of the pattern tells apart are one symbol. Those of Latin-1 come first, and the edge is the last.
struct LinearAlphabet {
    static constexpr unsigned pageShift = 8;
    static constexpr unsigned pageSize = 1 << pageShift;

    unsigned size() const { return representatives.size(); }
    unsigned edgeSymbol() const { return size() - 1; }

    ALWAYS_INLINE unsigned symbolOf(char32_t character) const
    {
        if (character < pageSize) [[likely]]
            return latin1Symbols[character];
        return pages[(pageIndices[character >> pageShift] << pageShift) + (character & (pageSize - 1))];
    }

    std::array<uint8_t, pageSize> latin1Symbols;
    Vector<uint16_t> pageIndices;
    Vector<unsigned> pages;
    Vector<char32_t> representatives;
};

// A tag is an index into the offset vector. "Ahead" and "behind" are relative to the direction of the program.
struct LinearInstruction {
    enum class Op : uint8_t {
        Match,
        Consume, // operand: set.
        Split, // Prefers next to operand.
        Save, // operand: tag.
        Clear, // Tags [operand, secondOperand).
        BeginIteration, // operand: if not 0, its copy that has the most iterations left.
        EndIteration, // Fails if nothing was consumed since the last BeginIteration.
        PeekAhead, // operand: set.
        PeekBehind, // operand: set.
        WordBoundary, // operand: set.
        Lookaround, // operand: index into LinearPattern::lookarounds.
        BackReference, // operand: first tag of the group. secondOperand: the set of what it can consume.

        // For counts that are not unrolled.
        FixedRun, // operand: set. secondOperand: index into LinearProgram::lengthsOfRuns.
        LimitRun, // next: a Split that isRun. operand: its exit. secondOperand: index into LinearProgram::limitsOfRuns.
        BeginCount, // next: the CountIteration. secondOperand: index into LinearProgram::counts, as for the following.
        CountIteration,
        Repeat, // next: the CountIteration. operand: the EndCount.
        EndCount,
    };

    static constexpr unsigned variableDistance = std::numeric_limits<unsigned>::max();
    static constexpr uint64_t bitOfTag(unsigned tag) { return 1ULL << std::min(tag, 63U); }

    unsigned bodyOfRun() const { return std::max(next, operand); }
    unsigned exitOfRun() const { return std::min(next, operand); }

    Op op;
    bool invert : 1 { false };
    bool ignoresCase : 1 { false };
    // The Split of a loop over one Consume, as in .* and .*?.
    bool isRun : 1 { false };
    // A thread of LinearBacktracker looks here whether it repeats another.
    bool isRemembered : 1 { false };
    // For a thread that has just consumed a character: it reaches Match whatever follows.
    bool alwaysMatches { false };
    // It may look at the character behind before it consumes another.
    bool needsContext { false };
    unsigned next { 0 };
    unsigned operand { 0 };
    unsigned secondOperand { 0 };
    // Shared by the copies of an instruction in the optional iterations of a counted repetition. The copy
    // at a higher pc has more iterations left, so it matches whatever one at a lower pc does.
    unsigned family { 0 };
    // Code units since the start of the match, if all paths agree.
    unsigned distance { variableDistance };
    uint64_t tagsSavedOnSomePath { 0 };
};

// A loop that counts its iterations, of which it makes one at least.
struct LinearCount {
    unsigned min;
    unsigned max;
    unsigned endPC;
    unsigned firstTag;
    unsigned endTag;
    bool isGreedy;
    // In another one of the same program.
    bool isNested;
};

struct LinearProgram {
    static constexpr unsigned matchPC = 0;

    // Each takes more than the one before, and a program takes what its lookarounds do.
    enum class Kind : uint8_t {
        Plain,
        // The table knows where it matches, but only LinearBacktracker finds out how.
        HasRuns,
        // With backreferences or counts, the table knows only where it cannot match.
        Relaxed,
    };

    // From the highest to the lowest.
    std::span<const unsigned> predecessorsOf(unsigned pc) const { return predecessors.subspan(firstPredecessor[pc], firstPredecessor[pc + 1] - firstPredecessor[pc]); }

    Vector<LinearInstruction> instructions;
    Vector<unsigned> predecessors;
    Vector<unsigned> firstPredecessor;
    unsigned start { matchPC };
    MatchDirection direction { Forward };
    Kind kind { Kind::Plain };
    Vector<unsigned> lengthsOfRuns;
    Vector<unsigned> limitsOfRuns;
    Vector<LinearCount> counts;
    // The lowest symbol that the program treats alike when it looks behind.
    Vector<uint16_t> contextOfSymbol;
    // The program saves the position where each of these held in the lookaround's first tag. Those that are not plain are not among
    // them, but pass on what they have themselves.
    Vector<unsigned> capturingLookarounds;
    // For each instruction, the tags of referenced groups whose values matter to a thread there: two bits for each of the first 32 such
    // groups, in order. Empty unless the pattern needsBacktracker().
    Vector<uint64_t> tagsReadLater;
};

struct LinearLookaround {
    LinearProgram body;
    // Sets of the first character: the body cannot match outside the first, and always matches inside the second.
    unsigned possibleSet { 0 };
    unsigned certainSet { 0 };
    unsigned firstTag { 0 };
    unsigned endTag { 0 };
    // No backreference can see its groups, and it is plain. So they can wait until the whole pattern has matched.
    bool canCaptureLast { false };
};

enum class LinearCompileFailure : uint8_t { OutOfSteps, OutOfMemory, OutOfStack };

struct LinearPattern {
    WTF_MAKE_TZONE_ALLOCATED(LinearPattern);
public:
    enum class Form : bool { Compact, Unrolled };

    // Its maxLengthOfSubject is at least the given length. The steps, which are not for parsing, make no difference to what it is.
    // If they are too few, it raises them for the next attempt.
    static std::expected<std::unique_ptr<LinearPattern>, LinearCompileFailure> compile(StringView source, OptionSet<Flags>, Form, unsigned lengthOfSubject, int64_t& steps);

    bool setContains(unsigned set, unsigned symbol) const { return sets[set].contains(alphabet.representatives[symbol]); }
    size_t estimatedSizeInBytes() const;

    // The lookarounds, each before the programs that ask for it, and then the body.
    const LinearProgram& program(unsigned index) const LIFETIME_BOUND { return index == indexOfBody() ? body : lookarounds[index].body; }
    unsigned indexOfBody() const { return lookarounds.size(); }
    unsigned programCount() const { return lookarounds.size() + 1; }
    bool needsBacktracker() const { return body.kind != LinearProgram::Kind::Plain; }

    bool splitsPair(StringView subject, unsigned position) const
    {
        return isUnicode && position && position < subject.length() && U16_IS_TRAIL(subject[position]) && U16_IS_LEAD(subject[position - 1]);
    }

    unsigned advance(MatchDirection direction, StringView subject, unsigned position) const
    {
        int step = direction == Forward ? 1 : -1;
        position += splitsPair(subject, position + step) ? 2 * step : step;
        RELEASE_ASSERT(position <= subject.length());
        return position;
    }

    LinearProgram body;
    Vector<LinearLookaround> lookarounds;
    Vector<LinearSet> sets;
    LinearAlphabet alphabet;
    Vector<unsigned> duplicateNamedGroupForSubpatternId;
    BitVector referencedGroups;
    unsigned tagCount { 0 };
    unsigned offsetVectorSize { 0 };
    unsigned instructionCount { 0 };
    // What becomes of a count depends on it.
    unsigned maxLengthOfSubject { std::numeric_limits<unsigned>::max() };
    // If not 0, Form::Unrolled takes about so many to compile, and may suit the automata.
    int64_t stepsToUnroll { 0 };
    // No match begins further from the end of the subject.
    unsigned maxDistanceFromEnd { std::numeric_limits<unsigned>::max() };
    bool isUnicode { false };
    bool triesOneStart { false };
    bool suitsAutomata { true };
    bool allBackReferencesIgnoreCase { true };
};

// The programs whose tags are still to be found, and the positions at which they match.
class LinearCaptures {
public:
    bool isEmpty() const { return m_pending.isEmpty(); }
    void clear() { m_pending.shrink(0); }
    void add(unsigned program, unsigned position) { m_pending.append({ program, position }); }

    // After a match of the program. Each iteration clears the captures of the one before, so a lookaround's captures are those of the last
    // place where it held.
    void addLookaroundsOf(const LinearPattern& pattern, unsigned program, std::span<const int> output)
    {
        for (unsigned index : pattern.program(program).capturingLookarounds) {
            auto& lookaround = pattern.lookarounds[index];
            // LinearBacktracker runs the body, and could not wait.
            if (pattern.needsBacktracker() && program == pattern.indexOfBody() && !lookaround.canCaptureLast)
                continue;
            if (lookaround.firstTag < output.size() && output[lookaround.firstTag] >= 0)
                add(index, output[lookaround.firstTag]);
        }
    }

    // The functor writes the tags of a program. If it returns false, the next call has it go on, and gives it no position.
    bool find(const LinearPattern& pattern, std::span<const int> output, const Invocable<bool(unsigned, std::optional<unsigned>)> auto& capture)
    {
        while (!isEmpty()) {
            if (!capture(m_pending.last().first, std::exchange(m_pending.last().second, std::nullopt)))
                return false;
            addLookaroundsOf(pattern, m_pending.takeLast().first, output);
        }
        return true;
    }

private:
    Vector<std::pair<unsigned, std::optional<unsigned>>, 1> m_pending;
};

} } // namespace JSC::Yarr
