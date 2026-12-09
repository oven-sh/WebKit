/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "DFGSlotSpeculationPhase.h"

#if ENABLE(DFG_JIT)

#include "DFGGraph.h"
#include "DFGPhase.h"
#include "JSCJSValueInlines.h"

namespace JSC::DFG {

class SlotSpeculationPhase : public Phase {
public:
    SlotSpeculationPhase(Graph& graph)
        : Phase(graph, "slot speculation"_s)
    {
    }

    bool run()
    {
        bool changed = false;
        m_graph.initializeNodeOwners();
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (Node* node : *block) {
                m_graph.doToChildren(node, [&](Edge edge) {
                    if (!edge.willHaveCheck() || edge->owner != block || !canSpeculate(edge.node()))
                        return;
                    SpeculatedType type = typeFilterFor(edge.useKind());
                    if (isInt32Speculation(type))
                        edge->mergeFlags(NodeSpeculatesInt32Slot);
                    else if (isSubtypeSpeculation(type, SpecCellCheck))
                        edge->mergeFlags(NodeSpeculatesCellSlot);
                    else if (isBooleanSpeculation(type))
                        edge->mergeFlags(NodeSpeculatesBooleanSlot);
                    else
                        return;
                    changed = true;
                });
            }
        }
        return changed;
    }

private:
    bool canSpeculate(Node* node)
    {
        switch (node->op()) {
        case GetByVal:
            if (node->arrayMode().type() != Array::Contiguous || !node->arrayMode().isInBounds())
                return false;
            break;
        case GetByOffset:
        case GetClosureVar:
            break;
        case MultiGetByOffset:
            if (node->multiGetByOffsetData().hasNumberConstant())
                return false;
            break;
        default:
            return false;
        }
        return node->hasJSResult()
            && !(node->flags() & NodeSlotSpeculationMask)
            && node->origin.exitOK
            && !node->origin.wasHoisted
            && !m_graph.hasExitSite(node, BadType);
    }
};

bool performSlotSpeculation(Graph& graph)
{
    return runPhase<SlotSpeculationPhase>(graph);
}

} // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
