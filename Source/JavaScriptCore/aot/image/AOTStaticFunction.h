/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTMachine.h"
#include "AOTVector.h"
#include <string_view>

namespace JSC { namespace AOT {

// See AOTStaticCode.h. Each may be reported in place of those before it.
enum class StaticContent : uint8_t { Number, Whole, Any };

// The text of a function of the static tier, with what it takes to replace its variables by phis.
class StaticFunction {
public:
    explicit StaticFunction(std::string_view text);

    enum class Kind : uint8_t { Operation, Block, Parameters, Const, Get, Set, Slot, Frame, Mark, DToI, Call, Invoke, CCall };
    enum class Access : uint8_t { None, Reads, Writes };
    // As an argument, it leaves its register as it is.
    static constexpr uint32_t none = UINT32_MAX;

    // Values are named by the number of their line.
    struct Line {
        Kind kind { Kind::Operation };
        Machine::Opcode opcode { Machine::Nop };
        Machine::TypeKind type { Machine::Void };
        Access access { Access::None };
        // Accesses of different heaps do not alias. The root is all of memory.
        Machine::HeapIndex heap { Machine::rootHeapIndex };
        StaticContent content { StaticContent::Any };
        bool hasHandler { false };
        // The address of its callee is its first operand.
        bool isIndirect { false };
        // See StaticFrameLiveness.
        bool isList { false };
        bool isUsed { false };
        bool isUsedAsPointer { false };
        uint32_t note { 0 };
        // See AOTStaticCode.h. That of a slot is one more than the index of its lifetime, or zero.
        uint32_t moment { 0 };
        uint32_t firstOperand { 0 };
        uint32_t numberOfOperands { 0 };
        // The bits of a constant, a variable, an offset, a size or a callee.
        int64_t number { 0 };
    };
    // The moments at which a slot begins and ceases to be in use, in turn and in ascending order.
    struct Lifetime {
        bool has(uint32_t moment) const { return !moment || (std::ranges::upper_bound(bounds, moment) - bounds.begin()) % 2; }

        Vector<uint32_t> bounds;
    };
    // See AOTStaticCode.h. The note of a Slot is one more than the index of its layout, or zero.
    struct Layout {
        uint64_t wholes { 0 };
        uint64_t numbers { 0 };
    };
    struct Successor {
        uint32_t block;
        Machine::EdgeClass edgeClass;
        int64_t caseValue { 0 };
    };
    struct Block {
        bool dominates(const Block& other) const { return position <= other.position && other.position < position + numberDominated; }

        Vector<uint32_t> lines;
        Vector<Successor, 2> successors;
        Vector<uint32_t, 2> predecessors;
        Vector<uint32_t> variablesWithPhis;
        uint32_t position { none };
        uint32_t dominator { none };
        uint32_t numberDominated { 1 };
    };

    std::span<const uint32_t> operandsOf(const Line& line) const { return m_operands.span().subspan(line.firstOperand, line.numberOfOperands); }
    // What may be written on the way from the dominator of a block to it, through a block that is later in the order.
    Vector<Machine::HeapIndex> heapsWrittenAround(uint32_t head);

    Vector<Line> lines;
    Vector<Layout> layouts;
    Vector<StaticContent, 6> contentsOfParameters;
    Vector<Lifetime> lifetimes;
    Vector<Block> blocks;
    // A walk of the dominator tree in which a block follows its predecessors, other than around a loop.
    Vector<uint32_t> order;
    // The parameters are the first.
    Vector<Machine::TypeKind> variables;
    // Not the root for a variable that lives in the frame.
    Vector<Machine::HeapIndex> heapsOfVariables;
    Machine::HeapTree heaps;
    bool hasHandlers { false };

private:
    class Parser;

    void dropUnusedLines();
    void copyTestsIntoPredecessors();
    void simplifyEdges();
    void findOrder();
    void classifyEdges();
    void placePhis();
    void demoteCrowdedVariables();

    Vector<uint32_t> m_operands;
    Vector<uint32_t> m_headThatVisited;
};

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
