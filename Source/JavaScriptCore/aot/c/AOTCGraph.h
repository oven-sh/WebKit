/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTCFunction.h"
#include <wtf/Noncopyable.h>
#include <wtf/Vector.h>

namespace JSC { namespace AOT { namespace C {

inline constexpr uint32_t noIndex = UINT32_MAX;

inline constexpr uint32_t mostBytesCopiedInline = 64;
inline constexpr uint32_t mostBytesFilledInline = 128;

constexpr bool isVector(Type type) { return type >= Type::V128 && type <= Type::V512; }

inline const Pattern& patternOf(const Input& input, const Node& node) { return *std::bit_cast<const Pattern*>(input.patterns + node.a); }

struct BasicBlock {
    uint32_t firstStatement { 0 };
    uint32_t endOfStatements { 0 };
    uint32_t order { noIndex };
    uint32_t dominator { noIndex };
    bool headsLoop { false };
    bool isEnteredFromBehindItsDominator { false };
    bool dominatesLoopWithSeveralEntries { false };
    bool neverReturns { false };
    Vector<uint32_t, 2> successors;
    Vector<uint32_t, 2> predecessors;
    Vector<uint32_t, 2> dominated;
    Vector<uint32_t, 2> frontier;
    Vector<uint32_t, 4> variablesWithPhi;
};

// The blocks of a function, their dominator tree, and where the definitions of a variable meet.
class Graph {
    WTF_MAKE_NONCOPYABLE(Graph);
public:
    explicit Graph(const Input&);

    bool isSupported() const { return m_isSupported; }
    bool holdsVectors() const { return m_holdsVectors; }
    bool calls() const { return m_calls; }
    const Vector<BasicBlock>& blocks() const LIFETIME_BOUND { return m_blocks; }
    uint32_t blockAt(uint32_t label) const;

    // All computed gotos jump to this block, which jumps to what targetOfDispatch holds.
    uint32_t dispatch() const { return m_dispatch; }
    uint32_t targetOfDispatch() const { return m_input.function.endOfVariables; }

    bool isUsed(uint32_t variable) const { return m_isUsed[variable]; }
    bool isValue(uint32_t variable) const;
    Type typeOf(uint32_t variable) const { return variable == targetOfDispatch() ? Type::I64 : m_input.variables[variable].type; }
    bool endsBlock(const Statement&) const;

private:
    struct Mention {
        uint32_t block;
        uint32_t next;
    };
    struct Mentions {
        uint32_t firstUse { noIndex };
        uint32_t firstDefinition { noIndex };
        uint32_t lastBlockWithUse { noIndex };
        uint32_t lastBlockWithDefinition { noIndex };
    };

    void findBlocks();
    void findEdges();
    void findOrder();
    void findDominators();
    uint32_t commonDominator(uint32_t, uint32_t) const;
    void noteUse(uint32_t variable, uint32_t block);
    void noteDefinition(uint32_t variable, uint32_t block);
    void survey(uint32_t node, uint32_t block);
    void surveyBlocks();
    void placePhis();

    const Input& m_input;
    Vector<BasicBlock> m_blocks;
    Vector<uint32_t> m_blockOfLabel;
    Vector<uint32_t> m_order;
    Vector<Mention> m_mentions;
    Vector<Mentions> m_mentionsOf;
    Vector<bool> m_isUsed;
    uint32_t m_dispatch { noIndex };
    bool m_isSupported { true };
    bool m_holdsVectors { false };
    bool m_calls { false };
};

} } } // namespace JSC::AOT::C

#endif // ENABLE(AOT)
