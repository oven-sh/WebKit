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
#include "FunctionAllowlist.h"
#include "JSCInlines.h"

namespace JSC::DFG {

bool usesWhatIsExposed(CodeBlock* codeBlock)
{
    if (!simulates(ExposureSimulation::OrdinaryHeap))
        return true;
    static NeverDestroyed<FunctionAllowlist> functions(Options::functionsWithExposure());
    return Options::functionsWithExposure() && functions->contains(codeBlock);
}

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
                auto test = [&](Node* value, UseKind useKind) {
                    if (value && node->origin.exitOK && known.add(value).isNewEntry)
                        insertionSet.insertNode(index, SpecNone, CheckNotExposed, node->origin, Edge(value, useKind));
                };
                if (m_graph.mayRace()) {
                    for (unsigned child = firstStoredChild(node); child < m_graph.numChildren(node); ++child) {
                        Edge value = m_graph.child(node, child);
                        if (value && value->result() == NodeResultJS && !value->hasConstant() && value->prediction() & SpecObject)
                            test(value.node(), UntypedUse);
                    }
                } else if (!clobbersHeap(m_graph, node))
                    test(objectToTest(node), CellUse);
                else if (!simulates(ExposureSimulation::TestsOwner))
                    known.clear();
                if (allocates(node))
                    known.add(node);
            }
            insertionSet.execute(block);
        }
        return true;
    }

private:
    static unsigned firstStoredChild(Node* node)
    {
        switch (node->op()) {
        case NewArray:
        case PutGlobalVariable:
            return 0;
        case MaterializeNewObject:
        case MaterializeCreateActivation:
        case MultiPutByOffset:
        case PutClosureVar:
        case AccessSharedElements:
            return 1;
        case PutByOffset:
        case PutByVal:
        case PutByValDirect:
            return 2;
        default:
            return UINT_MAX;
        }
    }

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
