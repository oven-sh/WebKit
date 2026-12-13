/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "YarrPattern.h"
#include <expected>
#include <wtf/TZoneMalloc.h>
#include <wtf/Vector.h>

// The immutable half of the non-backtracking engine: a pattern as prioritized NFAs. See LinearEngine.md.

namespace JSC { namespace Yarr {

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

// Characters that no set of the pattern tells apart are one symbol. Latin-1 symbols come first, then wide ones, then the edge.
struct LinearAlphabet {
    static constexpr unsigned pageShift = 8;
    static constexpr unsigned pageSize = 1 << pageShift;

    struct Interval {
        char32_t begin;
        char32_t end;
        unsigned symbol;
    };

    unsigned size() const { return representatives.size(); }
    unsigned edgeSymbol() const { return size() - 1; }

    ALWAYS_INLINE unsigned symbolOf(char32_t character) const
    {
        if (character < pageSize) [[likely]]
            return latin1Symbols[character];
        return pages[(pageIndices[character >> pageShift] << pageShift) + (character & (pageSize - 1))];
    }

    std::array<uint8_t, pageSize> latin1Symbols;
    unsigned firstWideSymbol { 0 };
    Vector<uint16_t> pageIndices;
    Vector<uint16_t> pages;
    Vector<char32_t> representatives;
    Vector<Interval> intervals;
};

// A tag is an index into the offset vector. "Ahead" and "behind" are relative to the direction of the program.
struct LinearInstruction {
    enum class Op : uint8_t {
        Match,
        Consume, // operand: set.
        Split, // Prefers next to operand.
        Save, // operand: tag.
        Clear, // Tags [operand, endTag).
        BeginIteration,
        EndIteration, // Fails if nothing was consumed since the last BeginIteration.
        PeekAhead, // operand: set.
        PeekBehind, // operand: set.
        WordBoundary, // operand: set.
        Lookaround, // operand: index into LinearPattern::lookarounds.
    };

    static constexpr unsigned variableDistance = std::numeric_limits<unsigned>::max();
    static constexpr uint64_t bitOfTag(unsigned tag) { return 1ULL << std::min(tag, 63U); }

    Op op;
    bool invert { false };
    // For a thread that has just consumed a character: it reaches Match whatever follows.
    bool alwaysMatches { false };
    // It may look at the character behind before it consumes another.
    bool needsContext { false };
    unsigned next { 0 };
    unsigned operand { 0 };
    unsigned endTag { 0 };
    // Shared by the copies of an instruction in the optional iterations of a counted repetition. The copy
    // at a higher pc has more iterations left, so it matches whatever one at a lower pc does.
    unsigned family { 0 };
    // Code units since the start of the match, if all paths agree.
    unsigned distance { variableDistance };
    uint64_t tagsSavedOnSomePath { 0 };
};

struct LinearProgram {
    static constexpr unsigned matchPC = 0;

    Vector<LinearInstruction> instructions;
    unsigned start { matchPC };
    MatchDirection direction { Forward };
    // The lowest symbol that the program treats alike when it looks behind.
    Vector<uint16_t> contextOfSymbol;
    // The program saves the position where each of these held in the lookaround's first tag.
    Vector<unsigned> capturingLookarounds;
};

struct LinearLookaround {
    LinearProgram body;
    LinearProgram reversedBody;
    // Sets of the first character: the body cannot match outside the first, and always matches inside the second.
    unsigned possibleSet { 0 };
    unsigned certainSet { 0 };
    unsigned firstTag { 0 };
    unsigned endTag { 0 };
};

enum class LinearCompileFailure : uint8_t { BackReference, TooLarge, OutOfStack };

struct LinearPattern {
    WTF_MAKE_TZONE_ALLOCATED(LinearPattern);
public:
    static std::expected<std::unique_ptr<LinearPattern>, LinearCompileFailure> compile(StringView source, OptionSet<Flags>, unsigned maxInstructions);

    bool setContains(unsigned set, unsigned symbol) const { return sets[set].contains(alphabet.representatives[symbol]); }
    size_t estimatedSizeInBytes() const;

    LinearProgram body;
    Vector<LinearLookaround> lookarounds;
    Vector<LinearSet> sets;
    LinearAlphabet alphabet;
    Vector<unsigned> duplicateNamedGroupForSubpatternId;
    unsigned tagCount { 0 };
    // No match begins further from the end of the subject.
    unsigned maxDistanceFromEnd { std::numeric_limits<unsigned>::max() };
    bool isUnicode { false };
    bool triesOneStart { false };
};

} } // namespace JSC::Yarr
