/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "DFGReadsInFront.h"

#if ENABLE(DFG_JIT)

#include "CompileForSize.h"
#include "DFGClobberize.h"
#include "DFGGraph.h"
#include "DFGInsertionSet.h"
#include "DFGNaturalLoops.h"
#include "DFGPhase.h"
#include "DFGSharedHeap.h"
#include "JSCInlines.h"
#include <wtf/GraphNodeWorklist.h>

namespace JSC::DFG {

BEGIN_COMPILE_FOR_SIZE

namespace ReadsInFront {

// Two reads of one element can be merged, so they are only told apart as cells and others.
static SpeculatedType kindOf(Node* node)
{
    SpeculatedType type = node->prediction() ? node->prediction() : SpecFullTop;
    return (type & SpecCell ? SpecCell : SpecNone) | (type & ~SpecCell ? SpecOther : SpecNone);
}

static bool operandMaySteer(Node* node, unsigned index)
{
    switch (node->op()) {
    case GetByVal:
    case PutByVal:
        return index == 1;
    case ArithAbs:
    case ArithAdd:
    case ArithBitAnd:
    case ArithBitLShift:
    case ArithBitNot:
    case ArithBitOr:
    case ArithBitRShift:
    case ArithBitURShift:
    case ArithBitXor:
    case ArithCeil:
    case ArithDiv:
    case ArithFRound:
    case ArithFloor:
    case ArithIMul:
    case ArithMod:
    case ArithMul:
    case ArithNegate:
    case ArithPow:
    case ArithRound:
    case ArithSqrt:
    case ArithSub:
    case ArithTrunc:
    case ArithUnary:
    case Check:
    case CheckNotEmpty:
    case Dec:
    case Flush:
    case GetLocal:
    case Inc:
    case MovHint:
    case Phantom:
    case PhantomLocal:
    case SetLocal:
    case ToNumber:
    case ToNumeric:
    case UInt32ToNumber:
    case ValueAdd:
    case ValueBitAnd:
    case ValueBitLShift:
    case ValueBitNot:
    case ValueBitOr:
    case ValueBitRShift:
    case ValueBitURShift:
    case ValueBitXor:
    case ValueDiv:
    case ValueMod:
    case ValueMul:
    case ValueNegate:
    case ValuePow:
    case ValueSub:
        return false;
    default:
        return true;
    }
}

static SpeculatedType kindsThatSteer(Graph& graph, const CPSNaturalLoop& loop)
{
    GraphNodeWorklist<Node*> worklist;
    HashMap<VariableAccessData*, Vector<Node*>> valuesOfVariables;
    Vector<Node*> storedElements;
    for (unsigned index = loop.size(); index--;) {
        for (Node* node : *loop.at(index).node()) {
            switch (node->op()) {
            // These take their values from the stack.
            case CreateClonedArguments:
            case CreateDirectArguments:
            case CreateRest:
            case CreateScopedArguments:
            case GetArgument:
                return SpecFullTop;
            case SetLocal:
                valuesOfVariables.add(node->variableAccessData(), Vector<Node*>()).iterator->value.append(node->child1().node());
                break;
            case PutByVal:
                storedElements.append(graph.child(node, 2).node());
                break;
            default:
                break;
            }
            for (unsigned operand = graph.numChildren(node); operand--;) {
                if (graph.child(node, operand) && operandMaySteer(node, operand))
                    worklist.push(graph.child(node, operand).node());
            }
        }
    }

    SpeculatedType kinds = SpecNone;
    while (Node* node = worklist.pop()) {
        if (node->op() == GetLocal) {
            worklist.pushAll(valuesOfVariables.take(node->variableAccessData()));
            continue;
        }
        graph.doToChildren(node, [&](Edge edge) { worklist.push(edge.node()); });
        if (node->op() != GetByVal || !(kindOf(node) & ~kinds))
            continue;
        kinds |= kindOf(node);
        for (Node* value : storedElements) {
            if (kindOf(value) & kinds)
                worklist.push(value);
        }
    }
    return kinds;
}

class StripPhase : public Phase {
public:
    using Phase::Phase;

protected:
    bool forEachStrip(const ScopedLambda<bool()>& handle)
    {
        if (m_graph.m_sharedHeap.elementsThatSteerLoops.isEmpty())
            return false;
        m_graph.initializeNodeOwners();
        auto& loops = m_graph.ensureSSANaturalLoops();
        Vector<Vector<Node*>> nodesOfLoops(loops.numLoops());
        for (BasicBlock* block : m_graph.blocksInPreOrder()) {
            if (auto* loop = loops.innerMostLoopOf(block); loop && loop->isInnerMostLoop())
                nodesOfLoops[loop->index()].appendRange(block->begin(), block->end());
        }

        bool changed = false;
        for (unsigned index = 0; index < loops.numLoops(); ++index) {
            m_loop = &loops.loop(index);
            m_nodes = WTF::move(nodesOfLoops[index]);
            size_t hint = m_nodes.findIf([](Node* node) { return node->op() == LoopHint; });
            if (hint == notFound || !m_nodes.containsIf([](Node* node) { return node->op() == StripGoesOn; }))
                continue;
            CodeOrigin origin = m_nodes[hint]->origin.semantic;
            auto kinds = m_graph.m_sharedHeap.elementsThatSteerLoops.getOptional(origin);
            if (!kinds || m_nodes.containsIf([&](Node* node) { return node->op() == LoopHint && node->origin.semantic != origin; }))
                continue;
            m_kindsThatSteer = *kinds;
            changed |= handle();
        }
        return changed;
    }

    bool isInLoop(Node* node) { return m_graph.m_ssaNaturalLoops->innerMostLoopOf(node->owner) == m_loop; }
    bool isShared(Node* node) { return !SharedHeap::heapsObservedBy(m_graph, node).isEmpty(); }

    static bool readsField(Node* node) { return node->op() == GetByOffset || node->op() == GetClosureVar || node->op() == GetGlobalVar || node->op() == GetGlobalLexicalVariable; }
    static bool accessesElement(Node* node) { return node->op() == GetByVal || node->op() == PutByVal || node->op() == PutByValDirectResolved; }
    static bool readsRow(Node* node) { return node->op() == GetByVal && node->arrayMode().type() == Array::Contiguous && node->arrayMode().speculation() == Array::InBounds && kindOf(node) == SpecCell; }

    // An array of integers keeps its butterfly when it gets a cell.
    static bool mayAccessPlaceOfRow(Node* node) { return accessesElement(node) && (node->arrayMode().type() == Array::Contiguous || node->arrayMode().type() == Array::Int32); }

    // These have no named properties.
    static bool testsForPlainArray(Node* node)
    {
        for (RegisteredStructure structure : node->structureSet()) {
            JSGlobalObject* realm = structure->realm();
            if (!realm || !(realm->isOriginalArrayStructure(structure.get()) || realm->isOriginalTypedArrayStructure(structure.get(), false)))
                return false;
        }
        return true;
    }

    // It steers nothing, and tells nothing about a field, a variable or a fold.
    bool mayStayInLoop(Node* node)
    {
        if (accessesElement(node)) {
            ArrayMode mode = node->arrayMode();
            bool isPlain = mode.isSomeTypedArrayView() ? !mode.mayBeResizableOrGrowableSharedTypedArray() : mode.type() == Array::Double || mayAccessPlaceOfRow(node);
            return isPlain && mode.speculation() == Array::InBounds && (node->op() != GetByVal || !(kindOf(node) & m_kindsThatSteer));
        }
        switch (node->op()) {
        case CheckStructure:
            return testsForPlainArray(node);
        case GetArrayLength:
            return node->arrayMode().usesButterfly();
        case CheckArray:
        case GetValidatedButterfly:
        case RetestStructure:
            return true;
        default:
            return false;
        }
    }

    // The length that the index is compared with.
    Node* boundOf(Node* access)
    {
        Edge check = m_graph.child(access, m_graph.numChildren(access) - 1);
        return check && check->op() == CheckInBounds ? check->child2().node() : nullptr;
    }

    const SSANaturalLoop* m_loop { nullptr };
    Vector<Node*> m_nodes;
    SpeculatedType m_kindsThatSteer { SpecNone };
};

class MarkingPhase : public StripPhase {
public:
    MarkingPhase(Graph& graph)
        : StripPhase(graph, "invariant read marking"_s)
    {
    }

    bool run()
    {
        return forEachStrip([&] { return tryMark(true) || tryMark(false); });
    }

private:
    bool tryMark(bool withRows)
    {
        HashSet<Node*> invariants;
        Vector<Node*> reads;
        for (Node* node : m_nodes) {
            bool isInvariant = node->op() != Phi && !doesWrites(m_graph, node) && !accessesOverlap(m_graph, node, Stack);
            auto staysSame = [&](Edge edge) { return !isInLoop(edge.node()) || invariants.contains(edge.node()); };
            m_graph.doToChildren(node, [&](Edge edge) { isInvariant &= staysSame(edge); });
            if (!isShared(node) || (isInvariant && (node->op() == CheckStructure || node->op() == GetValidatedButterfly))) {
                if (isInvariant)
                    invariants.add(node);
            } else if (isInvariant && (readsField(node) || (withRows && readsRow(node)) || (node->op() == GetArrayLength && mayStayInLoop(node)))) {
                invariants.add(node);
                reads.append(node);
            } else if (!mayStayInLoop(node) || (withRows && mayAccessPlaceOfRow(node) && !staysSame(m_graph.child(node, 0))))
                return false;
            else if (accessesElement(node))
                reads.removeLast(boundOf(node));
        }
        for (Node* read : reads)
            read->mergeFlags(NodeIsInvariantRead);
        return true;
    }
};

class HoistingPhase : public StripPhase {
public:
    HoistingPhase(Graph& graph)
        : StripPhase(graph, "reload hoisting"_s)
        , m_insertionSet(graph)
    {
    }

    bool run()
    {
        return forEachStrip([&] { return tryHoist(); });
    }

private:
    bool tryHoist()
    {
        auto entries = m_loop->header()->predecessors;
        entries.removeAllMatching([&](BasicBlock* block) { return m_graph.m_ssaNaturalLoops->belongsTo(block, *m_loop); });
        if (entries.size() != 1 || entries[0]->terminal()->op() != Jump || !entries[0]->terminal()->origin.exitOK)
            return false;
        m_preHeader = entries[0];

        // For each reload of a value that was loaded in front.
        HashMap<Node*, Node*> comparisons;
        for (Node* node : m_nodes) {
            if (node->op() == CheckReload && node->child2()->owner == m_preHeader && isInLoop(node->child1().node()) && node->child1()->flags() & NodeIsReload)
                comparisons.add(node->child1().node(), node);
        }

        // Rows only leave the loop if it can be tested in front that it accesses none of their arrays.
        m_arraysInLoop.clear();
        for (Node* node : m_nodes) {
            if (mayAccessPlaceOfRow(node) && !(readsRow(node) && comparisons.contains(node)))
                m_arraysInLoop.appendIfNotContains(m_graph.child(node, 0).node());
        }
        bool rowsStay = m_arraysInLoop.size() > 8 || m_arraysInLoop.containsIf([&](Node* array) { return isInLoop(array); })
            || m_nodes.containsIf([&](Node* node) { return readsRow(node) && comparisons.contains(node) && m_arraysInLoop.contains(m_graph.child(node, 0).node()); });

        Vector<Node*> goners;
        HashSet<Node*> guesses;
        Node* lastAccess = nullptr;
        for (Node* node : m_nodes) {
            // A length that is not compared with its guess may only be a bound.
            bool usesLength = false;
            m_graph.doToChildren(node, [&](Edge edge) { usesLength |= edge->op() == GetArrayLength && isInLoop(edge.node()) && isShared(edge.node()) && !comparisons.contains(edge.node()); });
            if (usesLength && node->op() != CheckInBounds)
                return false;
            if (!isShared(node))
                continue;
            Node* previous = std::exchange(lastAccess, node);
            Node* comparison = comparisons.get(node);
            if (!comparison) {
                if (!mayStayInLoop(node))
                    return false;
                continue;
            }
            if (!readsField(node) && (rowsStay || !readsRow(node)))
                continue;
            guesses.add(comparison->child2().node());
            goners.appendList({ comparison, node });
            if (Node* bound = readsRow(node) && previous ? comparisons.get(previous) : nullptr; bound && bound->child2() == boundOf(node) && previous->origin.semantic == node->origin.semantic)
                goners.appendList({ bound, previous });
        }

        Vector<Node*> reads;
        for (Node* node : *m_preHeader) {
            if (guesses.contains(node))
                reads.append(node);
        }
        if (reads.size() > 16 || reads.containsIf([&](Node* read) { return !readsField(read) && !(readsRow(read) && boundOf(read)); }) || isAnyUsedBehindLoop(guesses))
            return false;
        for (Node* a : reads) {
            if (reads.containsIf([&](Node* b) { return mayReadSamePlace(a, b) && a->result() != b->result(); }))
                return false;
        }

        readAgainInFront(reads);
        moveRetestsInFront();
        m_insertionSet.execute(m_preHeader);
        for (Node* node : *m_preHeader)
            node->owner = m_preHeader;
        for (Node* node : goners)
            node->removeWithoutChecks();
        for (unsigned index = m_loop->size(); index--;)
            m_graph.m_sharedHeap.blocksBehindReads.add(m_loop->at(index), m_preHeader);
        return true;
    }

    // That may be a read of its own that has been merged with the last of the loop.
    bool isAnyUsedBehindLoop(const HashSet<Node*>& values)
    {
        bool isUsed = false;
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            if (values.isEmpty() || block == m_preHeader || !m_graph.ensureSSADominators().dominates(m_preHeader, block) || m_graph.m_ssaNaturalLoops->belongsTo(block, *m_loop))
                continue;
            for (Node* node : *block)
                m_graph.doToChildren(node, [&](Edge edge) { isUsed |= values.contains(edge.node()); });
        }
        return isUsed;
    }

    static bool mayReadSamePlace(Node* a, Node* b)
    {
        if (a->op() != b->op())
            return false;
        switch (a->op()) {
        case GetByOffset:
            return a->storageAccessData().identifierNumber == b->storageAccessData().identifierNumber;
        case GetClosureVar:
            return a->scopeOffset() == b->scopeOffset();
        case GetByVal:
            return true;
        default:
            return a->variablePointer() == b->variablePointer();
        }
    }

    NodeOrigin originInFront(Node* node) { return m_preHeader->terminal()->origin.withSemantic(node->origin.semantic); }
    unsigned endOfPreHeader() { return m_preHeader->findTerminal().index; }

    // Then each value has been there behind all the others, of which any may be a flag. And two reads of one place agree.
    void readAgainInFront(const Vector<Node*>& reads)
    {
        for (unsigned index = 0; index < reads.size(); ++index) {
            Node* read = reads[index];
            NodeOrigin origin = originInFront(read);
            if (readsRow(read) && boundOf(read)->op() == GetArrayLength)
                SharedHeap::insertReload(m_graph, m_insertionSet, endOfPreHeader(), origin, boundOf(read), boundOf(read));
            SharedHeap::insertReload(m_graph, m_insertionSet, endOfPreHeader(), origin, read, read);

            auto insert = [&](SpeculatedType type, NodeType op, Edge a, Edge b = Edge(), Edge c = Edge()) COMPILE_FOR_SIZE { return m_insertionSet.insertNode(endOfPreHeader(), type, op, origin, a, b, c); };
            auto hasOperand = [&](unsigned operand, Node* value, UseKind useKind) {
                Node* boolean = insert(SpecBoolean, CompareStrictEq, Edge(m_graph.child(read, operand).node(), useKind), Edge(value, useKind));
                return Edge(insert(SpecInt32Only, ValueToInt32, Edge(boolean, NotCellNorBigIntUse)), Int32Use);
            };
            for (Node* other : reads.span().first(index)) {
                if (!mayReadSamePlace(read, other))
                    continue;
                unsigned holder = read->op() == GetByOffset;
                Edge isSamePlace = read->hasRegisterPointer() ? Edge() : hasOperand(holder, m_graph.child(other, holder).node(), ObjectUse);
                if (readsRow(read))
                    isSamePlace = Edge(insert(SpecInt32Only, ArithBitAnd, isSamePlace, hasOperand(1, m_graph.child(other, 1).node(), Int32Use)), Int32Use);
                insert(SpecNone, CheckReload, read->defaultEdge(), other->defaultEdge(), isSamePlace);
            }
            if (!readsRow(read))
                continue;
            for (Node* array : m_arraysInLoop) {
                Node* isSame = insert(SpecBoolean, CompareStrictEq, Edge(m_graph.child(read, 0).node(), ObjectUse), Edge(array));
                insert(SpecNone, CheckReload, Edge(isSame), Edge(m_insertionSet.insertConstant(endOfPreHeader(), origin, jsBoolean(false))));
            }
        }
    }

    // Only those of the header are sure to be reached.
    void moveRetestsInFront()
    {
        Vector<Node*> moved;
        for (Node* node : m_nodes) {
            if (node->op() == ExpectAccess)
                node->removeWithoutChecks();
            if (node->op() != RetestStructure || isInLoop(node->child1().node()))
                continue;
            if (!moved.containsIf([&](Node* other) { return other->child1().node() == node->child1().node() && other->structureSet().isSubsetOf(node->structureSet()); })) {
                if (node->owner != m_loop->header() || m_graph.hasExitSite(node, BadCache) || m_graph.hasExitSite(node, BadConstantCache))
                    continue;
                moved.append(m_insertionSet.insert(endOfPreHeader(), m_graph.cloneAndAdd(*node)));
                moved.last()->origin = originInFront(node);
            }
            node->removeWithoutChecks();
        }
    }

    InsertionSet m_insertionSet;
    BasicBlock* m_preHeader { nullptr };
    Vector<Node*> m_arraysInLoop;
};

} // namespace ReadsInFront

void findElementsThatSteerLoops(Graph& graph)
{
    // The exits of code for a loop's entry are never tallied.
    if (graph.m_plan.mode() == JITCompilationMode::FTLForOSREntry && graph.m_profiledBlock->reoptimizationRetryCounter() > 3)
        return;

    auto& loops = graph.ensureCPSNaturalLoops();
    for (unsigned index = loops.numLoops(); index--;) {
        const CPSNaturalLoop& loop = loops.loop(index);
        for (Node* node : *loop.header().node()) {
            if (node->op() != LoopHint || !loop.isInnerMostLoop())
                continue;
            // A part that only a resumption keeps out of the loop can still join it.
            CodeOrigin origin = node->origin.semantic;
            if (!origin.inlineCallFrame() || !isGeneratorOrAsyncFunctionBodyParseMode(graph.baselineCodeBlockFor(origin)->unlinkedCodeBlock()->parseMode()))
                graph.m_sharedHeap.elementsThatSteerLoops.add(origin, ReadsInFront::kindsThatSteer(graph, loop));
        }
    }
}

bool performInvariantReadMarking(Graph& graph)
{
    return runPhase<ReadsInFront::MarkingPhase>(graph);
}

bool performReloadHoisting(Graph& graph)
{
    return runPhase<ReadsInFront::HoistingPhase>(graph);
}

END_COMPILE_FOR_SIZE

} // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
