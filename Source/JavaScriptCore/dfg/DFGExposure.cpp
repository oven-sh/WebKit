/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "DFGExposure.h"

#if ENABLE(DFG_JIT)

#include "DFGClobberize.h"
#include "DFGGraph.h"
#include "DFGInsertionSet.h"
#include "DFGPhase.h"
#include "JSCInlines.h"

namespace JSC::DFG {

class ExposureCheckInsertionPhase : public Phase {
public:
    ExposureCheckInsertionPhase(Graph& graph)
        : Phase(graph, "exposure check insertion"_s)
    {
    }

    bool run()
    {
        InsertionSet insertionSet(m_graph);
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            HashSet<Node*> known;
            for (unsigned index = 0; index < block->size(); ++index) {
                Node* node = block->at(index);
                if (clobbersHeap(m_graph, node))
                    known.clear();
                else if (Node* object = objectToTest(node); object && node->origin.exitOK && known.add(object).isNewEntry)
                    insertionSet.insertNode(index, SpecNone, CheckNotExposed, node->origin, Edge(object, CellUse));
                if (allocates(node))
                    known.add(node);
            }
            insertionSet.execute(block);
        }
        return true;
    }

private:
    static bool allocates(Node* node)
    {
        switch (node->op()) {
        case NewObject:
        case MaterializeNewObject:
        case CreateThis:
        case NewArray:
        case NewArrayWithSize:
        case NewArrayWithButterfly:
        case MaterializeNewArrayWithButterfly:
        case CreateActivation:
        case MaterializeCreateActivation:
        case NewInternalFieldObject:
            return true;
        default:
            return false;
        }
    }

    Node* objectToTest(Node* node)
    {
        using enum ExposureSimulation;
        auto child = [&](ExposureSimulation bit, unsigned index) -> Node* {
            Node* object = m_graph.child(node, index).node();
            return simulates(bit) && !object->hasConstant() ? object : nullptr;
        };
        switch (node->op()) {
        case PutByOffset:
        case ArrayPush:
            return child(TestsStores, 1);
        case MultiPutByOffset:
        case PutByVal:
        case PutByValDirect:
        case PutByValDirectResolved:
        case MultiPutByVal:
        case ArrayPop:
        case PutClosureVar:
        case PutInternalField:
            return child(TestsStores, 0);
        case GetByVal:
        case GetArrayLength:
            return node->arrayMode().usesButterfly() || node->arrayMode().isSomeTypedArrayView() ? child(TestsReadsOfElements, 0) : nullptr;
        case MultiGetByVal:
            return child(TestsReadsOfElements, 0);
        case GetByOffset:
            return child(TestsNamedReads, 1);
        case MultiGetByOffset:
        case GetClosureVar:
            return child(TestsNamedReads, 0);
        default:
            return nullptr;
        }
    }
};

bool performExposureCheckInsertion(Graph& graph)
{
    return runPhase<ExposureCheckInsertionPhase>(graph);
}

} // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
