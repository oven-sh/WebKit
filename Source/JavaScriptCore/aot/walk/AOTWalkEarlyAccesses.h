/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTSharingGraph.h"
#include "AOTWalk.h"

namespace JSC { namespace AOT { namespace Typed {

// An access in front of a loop may be one that the program never makes, so no answer for an operation of the loop holds for it.
// This judges it by its object, which it traces to the values that the program has at hand when it comes to the loop.
class EarlyAccesses {
    WTF_MAKE_NONCOPYABLE(EarlyAccesses);
public:
    using Risk = SharingAnalysis::Risk;

    // For the loop that is being entered. The function gives the operation that a frame is at, if that is known.
    EarlyAccesses(Walker&, BlockID inputHead, NOESCAPE const ScopedLambda<ValueID(size_t frame)>&);

    FunctionID function() const { return m_function; }
    BlockID head() const { return m_head; }
    Risk riskOf(Walker&, const Draft&, const Effects&) const;

private:
    using Graph = SharingAnalysis::Graph;
    using Key = SharingAnalysis::Key;
    using Side = SharingAnalysis::Side;
    // Nothing if the value may be anything.
    using Estimate = std::optional<Graph::Referents>;

    // A value of the input that has been computed.
    struct Witness {
        const Graph::OfValue* value;
        const BodyIndex* body;
        LoopID loop;
        ValueID call;
    };

    // Where a cell is known to be, or to have been, when the program comes to the loop.
    struct Home {
        ValueID holder;
        Key key;
        VariableID variable { };
    };

    enum class Subject : uint8_t { Cell, PromotedScope, PromotedCapture };

    Key keyOf(const Walker&, FieldReference) const;
    void noteHome(Walker&, Reference value, const Home&, unsigned depth);
    void noteParts(Walker&, ValueID holder, unsigned depth);
    Estimate witnessed(Subject, uint32_t which, Side) const;
    Estimate load(const Estimate& holders, Key, Side, bool asksPrototypes = false) const;
    Estimate moduleVariable(VariableID) const;
    Estimate contentsOf(Walker&, VariableID, Side) const;
    Estimate estimateOfJoin(Walker&, ValueID parameter, Side, unsigned& stepsLeft) const;
    Estimate estimateOfHolder(Walker&, ValueID record, Side, unsigned& stepsLeft) const;
    Estimate estimateOfLoad(Walker&, const Operation&, Side, unsigned& stepsLeft) const;
    Estimate estimateByHome(Walker&, ValueID cell, Side, unsigned& stepsLeft) const;
    Estimate estimate(Walker&, ValueID record, Side, unsigned& stepsLeft) const;
    bool isForLibraryAlone(const Walker&) const;
    Key keyReadBy(Walker&, const Draft&, AbstractHeapSet reads) const;
    Risk riskOf(Walker&, const Draft&, const Effects&, Side) const;

    const Graph& m_graph;
    FunctionID m_function;
    BlockID m_head;
    size_t m_frame;
    uint32_t m_firstRecord;
    Graph::BySide<bool> m_runsOn { true, true };
    SharingAnalysis::MapOfWords<Vector<Witness, 1>> m_witnesses;
    SharingAnalysis::MapOfWords<Home> m_homes; // By cell.
};

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
