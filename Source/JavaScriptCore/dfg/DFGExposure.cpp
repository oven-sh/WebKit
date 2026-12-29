/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "DFGExposure.h"

#if ENABLE(DFG_JIT)

#include "BytecodeStructs.h"
#include "DFGClobberize.h"
#include "DFGClobbersExitState.h"
#include "DFGGraph.h"
#include "DFGInsertionSet.h"
#include "DFGPhase.h"
#include "Exposure.h"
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

bool makesLocalObject(Node* node)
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

class LocalitySpeculationPhase : public Phase {
public:
    LocalitySpeculationPhase(Graph& graph)
        : Phase(graph, "locality speculation"_s)
    {
    }

    bool run()
    {
        if (!simulates(m_graph.m_form == SSA ? ExposureSimulation::NothingIsLocalInFTL : ExposureSimulation::NothingIsLocalInDFG))
            predict();

        InsertionSet insertionSet(m_graph);
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            HashSet<Node*> known;
            for (unsigned index = 0; index < block->size(); ++index) {
                Node* node = block->at(index);
                Node* object = objectOf(node);
                if (object && node->origin.exitOK && m_uses.get(object).shouldSpeculate() && known.add(object).isNewEntry)
                    insertionSet.insertNode(index, SpecNone, CheckLocal, node->origin, Edge(object, CellUse));

                bool mayPublish = clobbersHeap(m_graph, node);
                if (object && known.contains(object)) {
                    if (node->op() == RetestStructure)
                        node->removeWithoutChecks();
                    else if (!mayPublish)
                        node->mergeFlags(NodeIsLocal);
                } else if (auto [base, value] = storeOf(node); base) {
                    if (value && value->result() == NodeResultJS && typeFilterFor(value.useKind()) & SpecCell & ~SpecString && (!value->hasConstant() || value->isCellConstant())) {
                        insertionSet.insertNode(index, SpecNone, Publish, node->origin, Edge(base.node()), Edge(value.node()));
                        mayPublish = true;
                    }
                } else if (!mayPublish && !object && m_graph.numChildren(node) > 1 && clobbersExitState(m_graph, node) && !SharedHeap::heapsObservedBy(m_graph, node).isEmpty()) {
                    // Its operation may publish.
                    insertionSet.insertNode(index, SpecNone, Publish, node->origin);
                    mayPublish = true;
                }
                if (mayPublish)
                    known.clear();
                if (makesLocalObject(node))
                    known.add(node);
            }
            insertionSet.execute(block);
        }
        return true;
    }

private:
    struct Uses {
        bool shouldSpeculate() const { return wasLocal && !wasExposed && mayGain; }

        Node* first { nullptr };
        bool wasLocal { false };
        bool wasExposed { false };
        bool mayGain { false };
    };

    void predict()
    {
        m_graph.initializeNodeOwners();
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (Node* node : *block) {
                Node* object = objectOf(node);
                if (!object)
                    continue;
                CodeOrigin origin = node->origin.semantic;
                Uses& uses = m_uses.add(object, Uses { node }).iterator->value;
                uses.mayGain |= uses.first->origin.semantic != origin || object->owner != block || node->op() == RetestStructure || storeOf(node).first || (node->hasArrayMode() && node->arrayMode().usesButterfly())
                    || simulates(ExposureSimulation::TestsSingleReads);
                // An object that is loaded from a local one may be the same as an earlier one.
                uses.mayGain |= m_graph.m_form == SSA && objectOf(object);
                uses.wasExposed |= m_graph.hasExitSite(origin, ExposedObject);
                if (object->hasConstant()) {
                    (object->isCellConstant() && !object->asCell()->isExposed() ? uses.wasLocal : uses.wasExposed) = true;
                    continue;
                }
                const JSInstruction* instruction = m_graph.baselineCodeBlockFor(origin)->instructions().at(origin.bytecodeIndex()).ptr();
                switch (instruction->opcodeID()) {
#define CASE(Op, operand) case Op::opcodeID:
                FOR_EACH_OPCODE_WITH_EXPOSURE(CASE, CASE)
#undef CASE
                    (Exposure::profileOf(instruction) ? uses.wasExposed : uses.wasLocal) = true;
                    break;
                default:
                    break;
                }
            }
        }
    }

    // The only object that the node reads or writes in line. A local view can have the buffer of an exposed one.
    Node* objectOf(Node* node)
    {
        switch (node->op()) {
        case GetByOffset:
        case PutByOffset:
            return node->child2().node();
        case RetestStructure:
            return node->useKindOfRetest() == CellUse ? node->child1().node() : nullptr;
        case MultiGetByOffset:
            for (auto& getCase : node->multiGetByOffsetData().cases) {
                if (getCase.method().kind() == GetByOffsetMethod::LoadFromPrototype)
                    return nullptr;
            }
            [[fallthrough]];
        case CheckStructure:
        case MatchStructure:
            return isCell(node->child1().useKind()) ? node->child1().node() : nullptr;
        case AccessSharedElements:
        case AllocatePropertyStorage:
        case GetButterfly:
        case GetClosureVar:
        case GetInternalField:
        case GetValidatedButterfly:
        case MultiPutByOffset:
        case NukeStructureAndSetButterfly:
        case PutClosureVar:
        case PutInternalField:
        case PutStructure:
        case ReallocatePropertyStorage:
            return node->child1().node();
        case Arrayify:
        case ArrayifyToStructure:
        case CheckArray:
        case GetArrayLength:
        case GetByVal:
        case PutByVal:
        case PutByValDirect:
            return node->arrayMode().usesButterfly() ? m_graph.child(node, 0).node() : nullptr;
        default:
            return nullptr;
        }
    }

    std::pair<Edge, Edge> storeOf(Node* node)
    {
        auto children = [&](unsigned base, unsigned value) { return std::pair { m_graph.child(node, base), m_graph.child(node, value) }; };
        switch (node->op()) {
        case AccessSharedElements: {
            using enum SharedElementAccess::Kind;
            auto kind = SharedElementAccess::of(node).kind;
            return kind == Put || kind == PutDirect ? children(0, 2) : kind == Push ? children(0, 1) : std::pair<Edge, Edge>();
        }
        case AtomicsCompareExchange:
        case AtomicsExchange:
        case AtomicsStore:
            return children(0, 1 + numExtraAtomicsArgs(node->op()));
        case MultiPutByOffset:
        case PutById:
        case PutByIdDirect:
        case PutByIdFlush:
        case PutClosureVar:
        case PutGlobalVariable:
        case PutInternalField:
        case PutPrivateNameById:
        case PutToArguments:
        case SetRegExpObjectLastIndex:
            return children(0, 1);
        case PutByOffset:
            return children(1, 2);
        case MultiPutByVal:
        case PutByVal:
        case PutByValDirect:
        case PutPrivateName:
            return children(0, 2);
        case DataViewSet:
        case PutByValDirectResolved:
            return { m_graph.child(node, 0), Edge() };
        default:
            return { Edge(), Edge() };
        }
    }

    HashMap<Node*, Uses> m_uses;
};

bool performLocalitySpeculation(Graph& graph)
{
    return runPhase<LocalitySpeculationPhase>(graph);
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
                if (makesLocalObject(node))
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
