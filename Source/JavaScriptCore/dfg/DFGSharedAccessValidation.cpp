/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "DFGSharedAccessValidation.h"

#if ENABLE(DFG_JIT) && ASSERT_ENABLED

#include "DFGClobberize.h"
#include "DFGClobbersExitState.h"
#include "DFGGraph.h"
#include "DFGInsertionSet.h"
#include "DFGPhase.h"
#include "DFGPhiChildren.h"
#include "JSCInlines.h"
#include "JSLexicalEnvironment.h"
#include <wtf/GraphNodeWorklist.h>

namespace JSC::DFG {

// This goes by clobberize() alone, and uses nothing of the phases that it checks.
namespace SharedAccessValidation {

static bool canChange(AbstractHeap heap)
{
    for (auto kind : { CatchLocals, HeapObjectCount, InternalState, MathDotRandomState, RegExpState, WallClock, Watchpoint_fire, GetterSetter_getter, GetterSetter_setter,
        JSCell_cellState, JSCell_typeInfoFlags, JSPropertyNameEnumerator_cachedPropertyNames, JSObject_butterfly, Butterfly_vectorLength }) {
        if (heap.kind() == kind)
            return false;
    }
    return heap.overlaps(Heap) && heap != SharedHeap::fixedMiscFields();
}

struct Access {
    Access(Graph& graph, Node* node)
    {
        auto visit = [&](AbstractHeap heap, bool isRead) {
            if (!canChange(heap))
                return;
            isShared = true;
            if (isRead && heap.overlaps(JSCell_structureID))
                header = heap;
            else if (isRead && heap != JSCell_indexingType && (!contents || contents == Butterfly_publicLength || contents == MiscFields))
                contents = heap;
        };
        clobberize(graph, node, [&](AbstractHeap heap) { visit(heap, true); }, [&](AbstractHeap heap) { visit(heap, false); }, NoOpClobberize());
        if (!isShared || contents.kind() == Absolute || node->op() == PutGlobalVariable)
            return;
        if (node->hasStorageAccessData()) {
            object = node->child2().node();
            return;
        }
        graph.doToChildren(node, [&](Edge edge) {
            if (!object && !edge->isTuple() && edge->hasJSResult() && (!isGeneric() || edge->prediction() & SpecObject))
                object = edge.node();
        });
    }

    bool isGeneric() const { return !!header && header != JSCell_structureID; }

    bool isShared { false };
    AbstractHeap header;
    AbstractHeap contents;
    Node* object { nullptr };
};

static bool isSame(Node* a, Node* b) { return a == b || (a && b && a->hasConstant() && b->hasConstant() && a->constant() == b->constant()); }

// Later on, the receiver's first CheckStructure may have been dropped.
static void validateOrderOfTests(Graph& graph, bool isAsParsed)
{
    for (BasicBlock* block : graph.blocksInNaturalOrder()) {
        Node* testOfCondition = nullptr;
        bool hasOtherTest = false;
        for (Node* node : *block) {
            bool selects = node->op() == MatchStructure || node->op() == MultiGetByOffset || node->op() == MultiPutByOffset;
            if (node->flags() & NodeIsPlaceOfPoint) {
                testOfCondition = nullptr;
                hasOtherTest = false;
            } else if (node->flags() & NodeIsTestOfCondition)
                testOfCondition = node;
            else if (selects || (isAsParsed && node->op() == CheckStructure && !std::exchange(hasOtherTest, true))) {
                if (testOfCondition && testOfCondition->origin == node->origin && !isSame(testOfCondition->child1().node(), node->child1().node()))
                    DFG_CRASH(graph, node, "A prototype is tested before the structure that selects it"_s);
            }
        }
    }
}

class MarkingPhase : public Phase {
public:
    MarkingPhase(Graph& graph)
        : Phase(graph, "shared access marking"_s)
    {
    }

    bool run()
    {
        InsertionSet insertionSet(m_graph);
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (unsigned index = 0; index < block->size(); ++index) {
                Node* node = block->at(index);
                Access access(m_graph, node);
                if (node->op() == MovHint && node->origin.exitOK && hasFoldedResult(node))
                    access.contents = Watchpoint_fire;
                else if ((!access.header && !access.contents) || (!!access.header && !access.object) || mayBeAnsweredByType(node))
                    continue;
                Node* object = access.object ? access.object : insertionSet.insertConstant(index, node->origin, jsUndefined());
                insertionSet.insertNode(index, SpecNone, ExpectAccess, node->origin, OpInfo(std::bit_cast<uint64_t>(access.header)), OpInfo(std::bit_cast<uint64_t>(access.contents)), Edge(object));
            }
            insertionSet.execute(block);
        }
        return true;
    }

private:
    static bool mayBeAnsweredByType(Node* node)
    {
        switch (node->op()) {
        case CompareEq:
        case CompareGreater:
        case CompareGreaterEq:
        case CompareLess:
        case CompareLessEq:
        case CallNumberConstructor:
        case CallObjectConstructor:
        case CallStringConstructor:
        case ParseInt:
        case ToNumber:
        case ToNumeric:
        case ToObject:
        case ToPrimitive:
        case ToPropertyKey:
        case ToPropertyKeyOrNumber:
        case ToString:
        case UnwrapGlobalProxy:
        case ValueBitAnd:
        case ValueBitLShift:
        case ValueBitNot:
        case ValueBitOr:
        case ValueBitRShift:
        case ValueBitURShift:
        case ValueBitXor:
        // These read the copy that a Spread has made.
        case LoadVarargsWithSpread:
        case NewArrayWithSpread:
        case VarargsLengthWithSpread:
        // The access has a butterfly of that shape, which is checked.
        case CheckArray:
        case CheckArrayOrEmpty:
        case Arrayify:
        case ArrayifyToStructure:
        case GetValidatedButterfly:
            return true;
        case CheckStructure:
        case CheckStructureOrEmpty:
            if (node->flags() & NodeNeedsNoRetest && isTypedArrayType(node->structureSet().at(0)->typeInfo().type()))
                return true;
            return node->structureSet().isEmpty() || !node->structureSet().at(0)->isObject();
        default:
            return false;
        }
    }

    // What the parser has folded, as far as that shows without asking for its watchpoints.
    bool hasFoldedResult(Node* hint)
    {
        Node* value = hint->child1().node();
        CodeOrigin origin = hint->origin.semantic;
        if (value->origin.semantic != origin)
            return false;
        switch (m_graph.baselineCodeBlockFor(origin)->instructions().at(origin.bytecodeIndex())->opcodeID()) {
        case op_get_by_id:
            if (value->op() == MultiGetByOffset)
                return value->multiGetByOffsetData().cases.containsIf([](auto& getCase) { return getCase.method().kind() == GetByOffsetMethod::Constant && !getCase.method().constant()->value().isUndefined(); });
            return false;
        case op_create_this:
        case op_create_generator:
        case op_create_async_generator:
            return value->op() == NewObject || value->op() == NewInternalFieldObject;
        default:
            return false;
        }
    }
};

class ValidationPhase : public Phase {
public:
    ValidationPhase(Graph& graph)
        : Phase(graph, "shared access validation"_s)
    {
    }

    bool run()
    {
        validatePolls();
        validateOrderOfTests(m_graph, false);
        if (m_graph.m_form == SSA) {
            findPublishedArrays();
            findGuesses();
            validateReadsInFront();
        }

        Vector<std::optional<State>> atHead(m_graph.numBlocks());
        Vector<BasicBlock*> worklist;
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            if (block->predecessors.isEmpty()) {
                atHead[block->index()].emplace();
                worklist.append(block);
            }
        }
        while (!worklist.isEmpty()) {
            BasicBlock* block = worklist.takeLast();
            m_state = *atHead[block->index()];
            m_block = block;
            for (Node* node : *block)
                execute(node);
            for (BasicBlock* successor : block->successors()) {
                auto& state = atHead[successor->index()];
                State passed = m_state;
                if (frontOf(block) && !frontOf(successor)) {
                    passed.loadsBehindPoint = passed.hasPoint ? bytecodeOf(block->terminal()) : CodeOrigin();
                    passed.hasPoint = false;
                }
                if (State met = passed.meet(state.value_or(passed)); state != met) {
                    state = met;
                    worklist.append(successor);
                }
            }
        }

        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            if (atHead[block->index()]) {
                m_state = *atHead[block->index()];
                m_block = block;
                validateBlock(block);
            }
        }
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (Node* node : *block) {
                if (node->op() == ExpectAccess)
                    node->removeWithoutChecks();
            }
        }
        return true;
    }

private:
    // The last shared access, and what has been looked at behind it.
    struct State {
        State meet(State other) const
        {
            if (other.lastAccess != lastAccess)
                other.lastAccess = nullptr;
            if (!hasPoint && other.loadsBehindPoint != loadsBehindPoint)
                other.loadsBehindPoint = other.hasPoint ? loadsBehindPoint : CodeOrigin();
            other.hasPoint &= hasPoint;
            other.begun.removeAllMatching([&](auto& origin) { return !begun.contains(origin); });
            for (auto& origin : withEffect)
                other.withEffect.appendIfNotContains(origin);
            other.butterflies.removeAllMatching([&](Node* butterfly) { return !butterflies.contains(butterfly); });
            return other;
        }
        friend bool operator==(const State&, const State&) = default;

        Node* lastAccess { nullptr };
        bool hasPoint { true };
        // The bytecode whose plain loads are all that lies behind the point. They select no fold.
        CodeOrigin loadsBehindPoint;
        Vector<Node*> butterflies;
        // The current bytecode and the calls that it is inlined into, if they have changed anything, or something that the program can see.
        Vector<CodeOrigin> begun;
        Vector<CodeOrigin> withEffect;
    };

    // Without the blocks that poll, or that count towards a poll, the graph has no cycle.
    void validatePolls()
    {
        Vector<BasicBlock*> blocks;
        BitVector isLeft;
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            if (std::ranges::none_of(*block, [](Node* node) { return node->op() == CheckTraps || node->op() == StripGoesOn || node->flags() & NodeEndsOneOfFewTurns; })) {
                blocks.append(block);
                isLeft.set(block->index());
            }
        }
        while (blocks.removeAllMatching([&](BasicBlock* block) {
            return !block->predecessors.containsIf([&](BasicBlock* predecessor) { return isLeft.get(predecessor->index()); }) && isLeft.clear(block->index());
        })) { }
        if (!blocks.isEmpty())
            DFG_CRASH(m_graph, blocks[0]->terminal(), "A cycle has no poll"_s);
    }

    // Those have been hoisted. The program's own read is the reload.
    void findGuesses()
    {
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (Node* node : *block) {
                if (node->op() == CheckReload && node->child2()->origin.semantic == node->origin.semantic && node->child2()->origin.forExit != node->origin.forExit)
                    m_guesses.add(node->child2().node());
            }
        }
    }

    BasicBlock* frontOf(BasicBlock* block) { return m_graph.m_sharedHeap.blocksBehindReads.get(block); }

    void validateReadsInFront()
    {
        m_graph.initializeNodeOwners();
        for (auto& entry : m_graph.m_sharedHeap.blocksBehindReads) {
            Vector<Node*> arraysOfRows;
            auto mayHaveRowInFront = [&](Node* array) { return arraysOfRows.contains(array) || (!arraysOfRows.isEmpty() && frontOf(array->owner) == entry.value); };
            for (Node* node : *entry.value) {
                m_guesses.add(node);
                if (node->op() == GetByVal && node->flags() & NodeIsReload)
                    arraysOfRows.append(m_graph.child(node, 0).node());
            }

            GraphNodeWorklist<Node*> steering;
            for (Node* node : *entry.key) {
                if (accessesOverlap(m_graph, node, NamedProperties) || accessesOverlap(m_graph, node, ScopeProperties) || accessesOverlap(m_graph, node, Absolute) || (accessesOverlap(m_graph, node, IndexedContiguousProperties) && mayHaveRowInFront(m_graph.child(node, 0).node())))
                    DFG_CRASH(m_graph, node, "A place that is read in front of a strip may be accessed in it"_s);
                if (node->isTerminal() || node->op() == ArithMin || node->op() == ArithMax)
                    m_graph.doToChildren(node, [&](Edge edge) { steering.push(edge.node()); });
                else if (node->op() == GetByVal || node->op() == PutByVal || node->op() == PutByValDirectResolved)
                    steering.push(m_graph.child(node, 1).node());
            }
            while (Node* node = steering.pop()) {
                if (frontOf(node->owner) != entry.value)
                    continue;
                if (Access(m_graph, node).isShared)
                    DFG_CRASH(m_graph, node, "A load steers a strip that has reads in front"_s);
                if (node->op() == Phi)
                    m_phiChildren->forAllIncomingValues(node, [&](Node* value) { steering.push(value); });
                m_graph.doToChildren(node, [&](Edge edge) { steering.push(edge.node()); });
            }
        }
    }

    void findPublishedArrays()
    {
        m_phiChildren.emplace(m_graph);
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (Node* node : *block) {
                if (node->op() == PutHint || node->op() == Check || node->op() == CheckVarargs)
                    continue;
                bool onlyUses = node->op() != PutStack && !writesOverlap(m_graph, node, HeapObjectCount);
                m_graph.doToChildren(node, [&](Edge edge) {
                    if (!std::exchange(onlyUses, false))
                        m_phiChildren->forAllTransitiveIncomingValues(edge.node(), [&](Node* value) { m_published.add(value); });
                });
            }
        }
    }

    // Whether it has escaped is only checked for a Phi.
    bool isAllocation(Node* node)
    {
        if (!node || node->op() == GetLazyClosureVar || node->op() == ToThis)
            return false;
        // One array literal that has been sunk into several branches.
        if (node->op() == Phi) {
            bool isSunk = true;
            m_phiChildren->forAllTransitiveIncomingValues(node, [&](Node* value) { isSunk &= value->op() == MaterializeNewArrayWithButterfly && !m_published.contains(value); });
            return isSunk;
        }
        return node->op() == CreateThis || node->op() == ObjectCreate || node->op() == Spread || (writesOverlap(m_graph, node, HeapObjectCount) && !clobbersHeap(m_graph, node));
    }

    Node* butterflyOf(Node* node)
    {
        Node* result = nullptr;
        if (node->hasArrayMode() && node->arrayMode().usesButterfly()) {
            m_graph.doToChildren(node, [&](Edge edge) {
                if (edge->hasStorageResult())
                    result = edge.node();
            });
        }
        return result;
    }

    static CodeOrigin bytecodeOf(Node* node) { return CodeOrigin(BytecodeIndex(node->origin.semantic.bytecodeIndex().offset()), node->origin.semantic.inlineCallFrame()); }
    bool hasPointFor(Node* node) { return m_state.hasPoint || m_state.loadsBehindPoint == bytecodeOf(node); }

    bool changesSomething(Node* node)
    {
        if (node->op() == (m_graph.m_form == SSA ? KillStack : MovHint))
            return !node->unlinkedOperand().isTmp();
        if (node->origin.semantic != node->origin.forExit && !clobbersHeap(m_graph, node) && isAllocation(Access(m_graph, node).object))
            return false;
        return writesOverlap(m_graph, node, Heap) && clobbersExitState(m_graph, node);
    }

    bool hasVisibleEffect(Node* node)
    {
        if (node->op() == CheckTraps || node->op() == GetLazyClosureVar || !clobbersExitState(m_graph, node))
            return false;
        // The load of a length that can grow counts as a write of MiscFields.
        bool writes = false;
        clobberize(m_graph, node, NoOpClobberize(), [&](AbstractHeap heap) { writes |= canChange(heap) && heap != MiscFields; }, NoOpClobberize());
        return writes && (clobbersHeap(m_graph, node) || !isAllocation(Access(m_graph, node).object));
    }

    void execute(Node* node)
    {
        if (node->flags() & NodeIsPlaceOfPoint || node->op() == LoopHint || node->op() == StripGoesOn)
            m_state.loadsBehindPoint = { };
        // As behind the hint for the callee of a polymorphic call.
        if (node->op() == ExitOK && !m_state.withEffect.contains(node->origin.semantic) && !m_state.begun.containsIf([&](auto& origin) { return origin.inlineDepth() > node->origin.semantic.inlineDepth(); }))
            m_state.begun.removeAll(node->origin.semantic);
        if (changesSomething(node) || node->op() == LoopHint || node->op() == StripGoesOn) {
            m_state.begun = node->origin.semantic.inlineStack();
            for (const CodeOrigin& origin : node->origin.semantic.inlineStack()) {
                for (unsigned checkpoint = origin.bytecodeIndex().checkpoint(); checkpoint--;)
                    m_state.begun.append(CodeOrigin(BytecodeIndex(origin.bytecodeIndex().offset(), checkpoint), origin.inlineCallFrame()));
            }
            m_state.withEffect.removeAllMatching([&](auto& origin) { return !m_state.begun.contains(origin); });
            if (hasVisibleEffect(node))
                m_state.withEffect = m_state.begun;
        }
        if (Access access(m_graph, node); access.isShared && (access.isGeneric() || !isAllocation(access.object))) {
            bool isPlainLoad = !access.header && (!node->hasArrayMode() || node->op() == GetArrayLength || writesOverlap(m_graph, node, MiscFields)) && !hasVisibleEffect(node);
            m_state.loadsBehindPoint = isPlainLoad && hasPointFor(node) ? bytecodeOf(node) : CodeOrigin();
            m_state.lastAccess = node;
            m_state.hasPoint &= !!frontOf(m_block);
            m_state.butterflies.clear();
            if (Node* butterfly = butterflyOf(node); butterfly && node->op() != GetByVal && node->op() != GetArrayLength)
                m_state.butterflies.append(butterfly);
        }
        if (node->op() == InvalidationPoint)
            m_state.hasPoint = true;
        else if (node->op() == GetValidatedButterfly || node->op() == CheckButterfly)
            m_state.butterflies.append(node->op() == CheckButterfly ? node->child2().node() : node);
    }

    bool accesses(Node* node, Node* object, AbstractHeap heap)
    {
        if (!node || !heap || !accessesOverlap(m_graph, node, heap))
            return false;
        Access access(m_graph, node);
        return access.isShared && (!access.object || object->isUndefinedOrNullConstant() || access.isGeneric() || isSame(access.object, object));
    }

    static std::pair<AbstractHeap, AbstractHeap> heapsOf(Node* mark)
    {
        auto [header, contents] = mark->expectedHeaps();
        return { std::bit_cast<AbstractHeap>(header), std::bit_cast<AbstractHeap>(contents) };
    }

    bool answers(Node* node, Node* mark)
    {
        auto [header, contents] = heapsOf(mark);
        return accesses(node, mark->child1().node(), !header ? header : AbstractHeap(JSCell_structureID)) || accesses(node, mark->child1().node(), contents);
    }

    bool isFolded(Node* mark)
    {
        auto [header, contents] = heapsOf(mark);
        if (auto* scope = mark->child1()->dynamicCastConstant<JSLexicalEnvironment*>(); scope && contents.kind() == ScopeProperties) {
            ConcurrentJSLocker locker(scope->symbolTable()->m_lock);
            auto* entry = scope->symbolTable()->entryFor(locker, ScopeOffset(contents.payload().value32()));
            if (!entry || entry->isReadOnly())
                return true;
        }
        if (!!header && mark->child1()->hasConstant() && !mark->child1()->asJSValue().isObject())
            return true;
        return hasPointFor(mark) && header != JSCell_structureID && (mark->child1()->hasConstant() || m_graph.watchpoints().hasFoldAt(mark->origin.semantic));
    }

    void validateBlock(BasicBlock* block)
    {
        Vector<Node*> marks;
        // The end of a write is as good as a test.
        Node* objectOfWrite = nullptr;
        bool isInWrite = false;
        bool writeIsShared = false;
        Node* watchedObject = nullptr;
        bool hasPointInWrite = false;
        for (Node* node : *block) {
            if (node->op() == ForceOSRExit || node->op() == Unreachable)
                return;
            auto require = [&](bool condition, Node* culprit, ASCIILiteral message) {
                if (!condition)
                    DFG_CRASH(m_graph, culprit, message);
            };
            auto hasTest = [&](Node* object) {
                return isAllocation(object) || isSame(object, objectOfWrite) || (m_state.hasPoint && isSame(object, watchedObject)) || (m_state.lastAccess && !clobbersHeap(m_graph, m_state.lastAccess) && accesses(m_state.lastAccess, object, JSCell_structureID));
            };

            if (auto [object, structures] = m_graph.m_sharedHeap.watchedRetests.get(node); object) {
                for (RegisteredStructure structure : *structures)
                    require(m_state.hasPoint && m_graph.isWatched(structure.get()), node, "A structure is neither tested nor watched"_s);
                watchedObject = object;
                marks.removeAllMatching([&](Node* mark) { return !!heapsOf(mark).first && isSame(mark->child1().node(), object); });
            }

            bool isEffect = node->isTerminal() || clobbersExitState(m_graph, node);
            marks.removeAllMatching([&](Node* mark) {
                bool isLate = node->origin.forExit != mark->origin.forExit;
                if ((!isLate && answers(node, mark)) || ((isEffect || isLate) && isFolded(mark)))
                    return true;
                require(!isLate && !node->isTerminal(), mark, "A read is answered from before the last shared access"_s);
                return false;
            });

            bool usesFold = changesSomething(node) || node->op() == Branch;
            if (usesFold && !m_state.begun.contains(node->origin.semantic) && m_graph.watchpoints().hasFoldAt(node->origin.semantic))
                require(hasPointFor(node), node, "A fold has no invalidation point behind the last shared access"_s);

            if (node->flags() & NodeIsExitOfThreads)
                require(node->origin.exitOK && !m_state.withEffect.contains(node->origin.forExit), node, "A new exit would repeat an effect"_s);

            switch (node->op()) {
            case ExpectAccess: {
                Node* last = m_state.lastAccess;
                // The test in a write can fold a polymorphic read.
                if (isInWrite && !writeIsShared && heapsOf(node).first == JSCell_structureID && isSame(node->child1().node(), objectOfWrite) && m_graph.watchpoints().hasFoldAt(node->origin.semantic))
                    break;
                if (!isAllocation(node->child1().node()) && !(!heapsOf(node).second && hasTest(node->child1().node())) && !(last && !clobbersHeap(m_graph, last) && answers(last, node)))
                    marks.append(node);
                break;
            }
            // It has its test in it, of a structure that has stayed since the write began.
            case MultiPutByOffset:
                if (node->multiPutByOffsetData().writesStructures() && !isAllocation(node->child1().node()) && m_graph.watchpoints().hasFoldAt(node->origin.semantic))
                    require(hasPointInWrite, node, "A store selects a fold behind its invalidation point"_s);
                break;
            case InvalidationPoint:
                hasPointInWrite = isInWrite;
                break;
            case BeginWrite:
                objectOfWrite = node->child1().node();
                isInWrite = true;
                writeIsShared = node->writeIsShared();
                break;
            case EndWrite:
                isInWrite = false;
                hasPointInWrite = false;
                break;
            case CheckButterfly:
                if (node->ifHeld() == Node::IfHeld::Wait)
                    require(!isInWrite, node, "A write waits for another"_s);
                else if (node->ifHeld() == Node::IfHeld::GoOn)
                    require(isAllocation(node->child1().node()) || (isInWrite && objectOfWrite == node->child1().node()), node, "A read does not wait for a change that is under way"_s);
                break;
            case GetByOffset:
            case GetGetterSetterByOffset:
            case PutByOffset:
                require(m_guesses.contains(node) || hasTest(node->child2().node()) || (node->child2()->hasConstant() && m_graph.watchpoints().hasFoldAt(node->origin.semantic)), node, "A structure is used behind another shared access"_s);
                break;
            case GetByVal:
            case GetArrayLength:
                if (Node* butterfly = butterflyOf(node); butterfly && !isAllocation(m_graph.child(node, 0).node()) && !m_graph.m_sharedHeap.slotsOfHeldReads.contains(node)) {
                    Node* last = m_state.lastAccess;
                    bool isBehindLength = node->op() == GetByVal && last && last->op() == GetArrayLength && butterflyOf(last) == butterfly;
                    require(m_state.butterflies.contains(butterfly) || (isBehindLength && last->origin.semantic == node->origin.semantic), node, "A butterfly is used behind another shared access"_s);
                    if (node->op() == GetByVal && m_graph.m_form == SSA && node->arrayMode().permitsBoundsCheckLowering())
                        require(isBehindLength || (m_guesses.contains(node) && !(node->flags() & NodeIsReload)), node, "A length is used behind another shared access"_s);
                }
                break;
            default:
                break;
            }
            execute(node);
            if (!isInWrite && m_state.lastAccess == node)
                objectOfWrite = nullptr;
        }
    }

    State m_state;
    BasicBlock* m_block { nullptr };
    std::optional<PhiChildren> m_phiChildren;
    HashSet<Node*> m_published;
    HashSet<Node*> m_guesses;
};

} // namespace SharedAccessValidation

void validateThatProofIsForgotten(Graph& graph, const AbstractValue& value)
{
    if (!graph.usesThreads() || !Options::validateSharedAccesses() || !(value.m_type & SpecObject))
        return;
    ArrayModes modesOfType = value.m_type & SpecCell & ~SpecArray ? ALL_ARRAY_MODES : ALL_ARRAY_ARRAY_MODES;
    if (!value.m_structure.isTop() || modesOfType & ~value.m_arrayModes)
        DFG_CRASH(graph, nullptr, "Two facts of different times are intersected"_s);
}

void validateOrderOfParsedTests(Graph& graph)
{
    SharedAccessValidation::validateOrderOfTests(graph, true);
}

bool performSharedAccessMarking(Graph& graph)
{
    return runPhase<SharedAccessValidation::MarkingPhase>(graph);
}

bool performSharedAccessValidation(Graph& graph)
{
    return runPhase<SharedAccessValidation::ValidationPhase>(graph);
}

} // namespace JSC::DFG

#endif // ENABLE(DFG_JIT) && ASSERT_ENABLED
