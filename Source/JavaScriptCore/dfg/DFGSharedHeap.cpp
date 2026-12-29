/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "DFGSharedHeap.h"

#if ENABLE(DFG_JIT)

#include "DFGBasicBlockInlines.h"
#include "DFGBlockInsertionSet.h"
#include "DFGClobberize.h"
#include "DFGDoesGC.h"
#include "DFGGraph.h"
#include "DFGInsertionSet.h"
#include "DFGNaturalLoops.h"
#include "DFGPhase.h"
#include "GetByStatus.h"
#include "InByStatus.h"
#include "JSCInlines.h"
#include "ProbeContext.h"
#include "PutByStatus.h"
#include "StableSlots.h"
#include "VMGroup.h"

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC::DFG {

namespace SharedHeap {

static NEVER_INLINE void forEachRead(Graph& graph, Node* node, const ScopedLambda<void(AbstractHeap)>& function)
{
    clobberize(graph, node, function, NoOpClobberize(), NoOpClobberize());
}

static bool reads(Graph& graph, Node* node, AbstractHeap heap)
{
    bool result = false;
    forEachRead(graph, node, [&](AbstractHeap read) { result |= read.overlaps(heap); });
    return result;
}

static bool readsHeader(Graph& graph, Node* node)
{
    bool result = false;
    forEachRead(graph, node, [&](AbstractHeap heap) {
        result |= heap.kind() == World || heap.kind() == Heap || heap.kind() == JSCell_structureID || heap.kind() == JSCell_indexingType;
    });
    return result;
}

void forgetStructureIfReadAgain(Graph& graph, Node* node, Edge edge, AbstractValue& value)
{
    if (value.m_structure.isTop() && (value.m_arrayModes & ALL_ARRAY_ARRAY_MODES) == ALL_ARRAY_ARRAY_MODES)
        return;

    switch (node->op()) {
    // A test that the proof passes adds nothing to it. Any other replaces it: two facts of different times have no intersection.
    case CheckStructure:
    case CheckStructureOrEmpty:
        if (value.m_structure.isSubsetOf(node->structureSet()))
            return;
        break;
    case CheckArray:
    case CheckArrayOrEmpty:
        if (node->arrayMode().alreadyChecked(graph, node, value))
            return;
        break;

    // These are common, and conclude nothing.
    case MovHint:
    case SetLocal:
    case PutStack:
    case Upsilon:
    case Check:
    case GetByOffset:
    case PutByOffset:
    case PutStructure:
    case Call:
    case DirectCall:
    case Construct:
    case DirectConstruct:
    case TailCallInlinedCaller:
    case DirectTailCallInlinedCaller:
        return;

    // Constant folding drops the cases that the proof rules out.
    case MultiGetByOffset:
    case MultiPutByOffset:
    case MatchStructure:
        if (graph.m_sharedHeap.mayConclude || edge.node() != node->child1().node())
            return;
        break;

    default:
        if (!readsHeader(graph, node))
            return;
        if (graph.m_sharedHeap.mayConclude) {
            graph.m_sharedHeap.didConclude = true;
            return;
        }
        // The back ends assert that an array mode has been checked.
        if (node->hasArrayMode() && node->arrayMode().isSpecific() && node->op() != Arrayify && node->op() != ArrayifyToStructure)
            return;
        break;
    }
    value.m_structure.makeTop();
    value.m_arrayModes = ALL_ARRAY_MODES;
}

void forgetValueIfLoaded(Graph& graph, Node* node, AbstractValue& value)
{
    if (node->hasConstant() || (heapsObservedBy(graph, node).isEmpty() && !reads(graph, node, NamedProperties)))
        return;
    if (graph.m_sharedHeap.mayConclude) {
        graph.m_sharedHeap.didConclude = true;
        return;
    }
    switch (node->result()) {
    case NodeResultBoolean:
        return value.setNonCellType(SpecBoolean);
    case NodeResultInt32:
        return value.setNonCellType(SpecInt32Only);
    case NodeResultInt52:
        return value.setNonCellType(SpecInt52Any);
    case NodeResultDouble:
        return value.setNonCellType(SpecBytecodeDouble);
    default:
        break;
    }
    switch (node->op()) {
    case GetGetterSetterByOffset:
        return value.set(graph, graph.m_vm.getterSetterStructure.get());
    case GetByOffset:
    case GetByVal:
    case GetClosureVar:
    case GetLazyClosureVar:
        return value.makeHeapTop();
    default:
        return;
    }
}

// Otherwise only loads that may be of one place keep their order.
static constexpr bool loadsKeepProgramOrder = true;

#define FOR_EACH_SHARED_HEAP(macro) \
    macro(NamedProperties) \
    macro(IndexedInt32Properties) \
    macro(IndexedDoubleProperties) \
    macro(IndexedContiguousProperties) \
    macro(IndexedArrayStorageProperties) \
    macro(Butterfly_publicLength) \
    macro(DirectArgumentsProperties) \
    macro(ScopeProperties) \
    macro(Absolute) \
    macro(RegExpObject_lastIndex) \
    macro(JSDateFields) \
    macro(JSMapFields) \
    macro(JSSetFields) \
    macro(JSMapIteratorFields) \
    macro(JSSetIteratorFields) \
    macro(JSWeakMapFields) \
    macro(JSWeakSetFields) \
    macro(JSInternalFields) \
    macro(DOMState)

static bool isShared(AbstractHeapKind kind)
{
    switch (kind) {
#define CASE(name) case name:
    FOR_EACH_SHARED_HEAP(CASE)
#undef CASE
    case IndexedProperties:
        return true;
    default:
        return false;
    }
}

Heaps heapsObservedBy(Graph& graph, Node* node)
{
    Heaps heaps;
    if (!node->hasResult() && !node->isTuple())
        return heaps;
    bool readsElements = false;
    forEachRead(graph, node, [&](AbstractHeap heap) {
        if (heap.kind() >= IndexedInt32Properties && heap.kind() <= IndexedArrayStorageProperties)
            readsElements = true;
        else if (isShared(heap.kind()))
            heaps.append(heap);
    });
    if (readsElements) {
        if (node->op() == GetByVal && node->arrayMode().isInBounds())
            heaps.clear();
        // Another thread may have converted the array.
        heaps.appendList({ AbstractHeap(IndexedInt32Properties), AbstractHeap(IndexedDoubleProperties), AbstractHeap(IndexedContiguousProperties), AbstractHeap(IndexedArrayStorageProperties) });
    }
    if (loadsKeepProgramOrder && !heaps.isEmpty()) {
        heaps.clear();
#define APPEND(name) heaps.append(name);
        FOR_EACH_SHARED_HEAP(APPEND)
#undef APPEND
    }
    return heaps;
}

bool tryFoldProperty(Graph& graph, Structure* structure, PropertyOffset offset)
{
    UniquedStringImpl* name = nullptr;
    structure->forEachPropertyConcurrently([&](const PropertyTableEntry& entry) {
        if (entry.offset() == offset)
            name = entry.key();
        return !name;
    });
    if (!name || !PlainStores::tryRuleOut(graph.m_vm, structure, name, offset))
        return false;
    graph.m_sharedHeap.foldedNames.add(name);
    return true;
}

void describeStore(Graph& graph, StorageAccessData& data, const PutByVariant& variant)
{
    if (!graph.usesThreads())
        return;
    data.structures = graph.addStructureSet(variant.oldStructure());
    data.overwrites = variant.kind() == PutByVariant::Replace;
}

bool meetsBetweenNodes(Graph& graph)
{
    return graph.usesThreads() && graph.m_vm.groupMember()->wordsOfMeeting;
}

static void SYSV_ABI meet(Probe::Context&)
{
    auto* words = VMGroup::currentVM()->groupMember()->wordsOfMeeting;
    if (!words || words[0] <= 0 || --words[0])
        return;
    words[1] = 1;
    // The other thread may have to stop this one.
    for (MonotonicTime deadline = MonotonicTime::now() + 20_ms; words[1] == 1 && MonotonicTime::now() < deadline;)
        Thread::yield();
}

void emitMeeting(MacroAssembler& jit)
{
    jit.probe(tagCFunction<JITProbePtrTag>(meet), nullptr);
}

// It takes a moment, and neither calls, locks nor allocates.
static bool isBrief(Graph& graph, Node* node)
{
    auto hasNoCell = [&] {
        bool mayHaveCell = false;
        graph.doToChildren(node, [&](Edge edge) {
            mayHaveCell |= !!(typeFilterFor(edge.useKind()) & SpecCell & ~SpecObject);
        });
        return !mayHaveCell;
    };
    switch (node->op()) {
    case JSConstant:
    case DoubleConstant:
    case Int52Constant:
    case Identity:
    case GetLocal:
    case SetLocal:
    case Flush:
    case PhantomLocal:
    case GetStack:
    case PutStack:
    case KillStack:
    case MovHint:
    case ZombieHint:
    case PutHint:
    case ExitOK:
    case Phantom:
    case Check:
    case CheckVarargs:
    case Upsilon:
    case Phi:
    case LoopHint:
    case Jump:
    case Branch:
    case LogicalNot:
    case ForceOSRExit:
    case FilterCallLinkStatus:
    case FilterGetByStatus:
    case FilterPutByStatus:
    case ValueRep:
    case DoubleRep:
    case Int52Rep:
    case PurifyNaN:
    case DoubleAsInt32:
    case UInt32ToNumber:
    case ValueToInt32:
    case BooleanToNumber:
    case CheckStructure:
    case CheckStructureOrEmpty:
    case CheckArray:
    case CheckInBounds:
    case AssertInBounds:
    case CheckIsConstant:
    case CheckNotEmpty:
    case AssertNotEmpty:
    case CompareEqPtr:
    case IsEmpty:
    case IsUndefinedOrNull:
    case GetScope:
    case SkipScope:
    case GetExecutable:
    case GetByOffset:
    case MultiGetByOffset:
    case GetClosureVar:
    case GetGlobalVar:
    case GetGlobalLexicalVariable:
        return true;
    case ArithAdd:
    case ArithSub:
    case ArithMul:
    case ArithDiv:
    case ArithMod:
    case ArithNegate:
    case ArithAbs:
    case ArithMin:
    case ArithMax:
    case ArithSqrt:
    case ArithFloor:
    case ArithBitNot:
    case ArithBitAnd:
    case ArithBitOr:
    case ArithBitXor:
    case ArithBitLShift:
    case ArithBitRShift:
    case ArithBitURShift:
    case CompareLess:
    case CompareLessEq:
    case CompareGreater:
    case CompareGreaterEq:
    case CompareBelow:
    case CompareBelowEq:
    case CompareEq:
    case CompareStrictEq:
    case Switch:
        return hasNoCell();
    default:
        return false;
    }
}

class StripMiningPhase : public Phase {
public:
    StripMiningPhase(Graph& graph)
        : Phase(graph, "strip mining"_s)
        , m_insertionSet(graph)
    {
    }

    bool run()
    {
        auto& loops = m_graph.ensureCPSNaturalLoops();
        for (unsigned index = loops.numLoops(); index--;)
            handleLoop(loops, loops.loop(index));
        if (!m_insertionSet.execute())
            return false;
        m_graph.resetReachability();
        return true;
    }

private:
    static bool isAccess(Node* node)
    {
        switch (node->op()) {
        case InvalidationPoint:
        case GetButterfly:
        case GetValidatedButterfly:
        case AccessSharedElements:
        case GetIndexedPropertyStorage:
        case GetArrayLength:
        case GetUndetachedTypeArrayLength:
        case GetByVal:
        case PutByVal:
        case PutByValDirectResolved:
        case PutByOffset:
        case PutStructure:
        case PutClosureVar:
        case PutGlobalVariable:
        case StringCharCodeAt:
            return true;
        default:
            return false;
        }
    }

    void handleLoop(CPSNaturalLoops& loops, const CPSNaturalLoop& loop)
    {
        BasicBlock* header = loop.header().node();
        NodeOrigin origin = header->at(0)->origin;
        Node* poll = nullptr;
        bool turnMayBeLong = false;
        for (unsigned index = loop.size(); index--;) {
            BasicBlock* block = loop.at(index).node();
            if (loops.innerMostLoopOf(block) != &loop)
                return;
            for (Node* node : *block) {
                if (node->op() == CheckTraps && block == header && !poll)
                    poll = node;
                else if (clobbersHeap(m_graph, node))
                    return;
                else
                    turnMayBeLong |= !isBrief(m_graph, node) && !isAccess(node);
            }
        }
        if (!poll || !origin.exitOK)
            return;
        poll->removeWithoutChecks();

        float timesEntered = 0;
        BasicBlock* lastLatch = header;
        for (BasicBlock* predecessor : header->predecessors) {
            if (!loops.belongsTo(predecessor, loop))
                timesEntered = std::max(timesEntered, predecessor->executionCount);
            else if (predecessor->index() > lastLatch->index())
                lastLatch = predecessor;
        }
        BasicBlock* start = m_insertionSet.insertBefore(header, timesEntered);
        BasicBlock* latch = m_insertionSet.insert(lastLatch->index() + 1, header->executionCount);
        BasicBlock* pause = m_insertionSet.insert(lastLatch->index() + 1, 0);
        for (BasicBlock* predecessor : header->predecessors) {
            for (unsigned index = predecessor->numSuccessors(); index--;) {
                if (predecessor->successor(index) == header)
                    predecessor->successor(index) = loops.belongsTo(predecessor, loop) ? latch : start;
            }
        }

        // Threading the graph again would lose variables of unrolled loops.
        for (BasicBlock* block : { start, latch, pause }) {
            for (unsigned index = header->variablesAtHead.size(); index--;) {
                if (Node* node = header->variablesAtHead[index]) {
                    block->phis.append(m_graph.addNode(Phi, node->origin, OpInfo(node->variableAccessData())));
                    block->variablesAtHead[index] = block->variablesAtTail[index] = block->phis.last();
                }
            }
        }

        start->appendNode(m_graph, SpecNone, InvalidationPoint, origin);
        start->appendNode(m_graph, SpecNone, BeginStrip, origin);
        start->appendNode(m_graph, SpecNone, Jump, origin, OpInfo(header));

        BranchData* targets = m_graph.m_branchData.add();
        targets->taken = BranchTarget(header);
        targets->taken.count = header->executionCount;
        targets->notTaken = BranchTarget(pause);
        targets->notTaken.count = 0;
        Node* goesOn = latch->appendNode(m_graph, SpecBoolean, StripGoesOn, origin, OpInfo(turnMayBeLong));
        latch->appendNode(m_graph, SpecNone, Branch, origin, OpInfo(targets), Edge(goesOn, KnownBooleanUse));

        pause->appendNode(m_graph, SpecNone, CheckTraps, origin);
        pause->appendNode(m_graph, SpecNone, ExitOK, origin);
        pause->appendNode(m_graph, SpecNone, Jump, origin, OpInfo(start));
    }

    BlockInsertionSet m_insertionSet;
};

// The objects that no other thread can have yet.
class NewObjects {
public:
    bool contains(Node* node) const { return find(node) != notFound; }

    // True if it has changed.
    bool meet(const NewObjects& other)
    {
        bool changed = false;
        changed |= !!m_entries.removeAllMatching([&](Entry& entry) {
            size_t index = other.find(entry.node);
            if (index != notFound && other.m_entries[index].isOnStack)
                changed |= !std::exchange(entry.isOnStack, true);
            return index == notFound;
        });
        return changed;
    }

    void execute(Graph& graph, Node* node)
    {
        if (!m_entries.isEmpty()) {
            unsigned indexOfChild = 0;
            graph.doToAllChildren(node, [&](Edge edge) {
                if (size_t index = find(edge.node()); index != notFound) {
                    if (node->op() == SetLocal || node->op() == PutStack)
                        m_entries[index].isOnStack = true;
                    else if (publishes(node, indexOfChild))
                        m_entries.removeAt(index);
                }
                ++indexOfChild;
            });
            if (mayLoadObjectFromStack(graph, node))
                m_entries.removeAllMatching([](const Entry& entry) { return entry.isOnStack; });
        }
        switch (node->op()) {
        case NewObject:
        case MaterializeNewObject:
        case CreateThis:
        case ObjectCreate:
            m_entries.append({ node, false });
            break;
        default:
            break;
        }
    }

private:
    struct Entry {
        Node* node;
        bool isOnStack;
    };

    size_t find(Node* node) const { return m_entries.findIf([&](const Entry& entry) { return entry.node == node; }); }

    static bool mayLoadObjectFromStack(Graph& graph, Node* node)
    {
        switch (node->op()) {
        case Flush:
        case GetCallee:
        case GetArgumentCountIncludingThis:
            return false;
        case GetLocal:
            // The sets do not cross blocks in this form.
            return node->child1() && node->child1()->op() == SetLocal;
        default:
            return reads(graph, node, Stack);
        }
    }

    static bool publishes(Node* node, unsigned indexOfChild)
    {
        switch (node->op()) {
        case MovHint:
        case PutHint:
        case Phantom:
        case Check:
        case CheckVarargs:
        case CheckNotEmpty:
        case AssertNotEmpty:
        case CheckStructure:
        case CheckStructureOrEmpty:
        case CheckPrivateBrand:
        case MatchStructure:
        case FilterGetByStatus:
        case FilterPutByStatus:
        case FilterInByStatus:
        case FilterSetPrivateBrandStatus:
        case FilterCheckPrivateBrandStatus:
        case GetButterfly:
        case GetByOffset:
        case MultiGetByOffset:
        case AllocatePropertyStorage:
        case ReallocatePropertyStorage:
        case NukeStructureAndSetButterfly:
        case PutStructure:
            return false;
        case PutByOffset:
            return indexOfChild == 2;
        case MultiPutByOffset:
            return indexOfChild == 1;
        default:
            return true;
        }
    }

    Vector<Entry> m_entries;
};

class LoweringPhase : public Phase {
public:
    LoweringPhase(Graph& graph)
        : Phase(graph, "shared access lowering"_s)
        , m_insertionSet(graph)
        , m_newObjectsAtHead(graph.numBlocks())
    {
    }

    bool run()
    {
        if (m_graph.m_form == SSA)
            findNewObjects();
        findStructuresOfSites();

        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            m_block = block;
            m_newObjects = m_newObjectsAtHead[block->index()].value_or(NewObjects());
            m_indexBehindLastWrite = 0;
            for (m_index = 0; m_index < block->size(); ++m_index) {
                m_node = block->at(m_index);
                handleNode();
                m_newObjects.execute(m_graph, m_node);
            }
            endWrite();
            m_insertionSet.execute(block);
        }
        return !m_hasFailed;
    }

private:
    void findNewObjects()
    {
        Vector<BasicBlock*> worklist { m_graph.block(0) };
        m_newObjectsAtHead[0].emplace();
        while (!worklist.isEmpty()) {
            BasicBlock* block = worklist.takeLast();
            NewObjects objects = *m_newObjectsAtHead[block->index()];
            for (Node* node : *block)
                objects.execute(m_graph, node);
            for (BasicBlock* successor : block->successors()) {
                auto& atHead = m_newObjectsAtHead[successor->index()];
                if (!atHead)
                    atHead = objects;
                else if (!atHead->meet(objects))
                    continue;
                worklist.append(successor);
            }
        }
    }

    // The name is null if the objects have the property themselves.
    static void forEachCaseOfSite(Node* node, const ScopedLambda<void(Structure*, UniquedStringImpl* absentName)>& function)
    {
        auto visit = [&](const StructureSet& structures, const ObjectPropertyConditionSet& conditions, PropertyOffset offset, CacheableIdentifier identifier) {
            UniquedStringImpl* absentName = !conditions.isEmpty() ? conditions.begin()->uid() : !isValidOffset(offset) && identifier ? identifier.uid() : nullptr;
            for (Structure* structure : structures)
                function(structure, absentName);
        };
        if (node->op() == FilterGetByStatus && !node->getByStatus()->viaGlobalProxy()) {
            for (auto& variant : node->getByStatus()->variants())
                visit(variant.structureSet(), variant.conditionSet(), variant.offset(), variant.identifier());
        } else if (node->op() == FilterInByStatus) {
            for (auto& variant : node->inByStatus()->variants())
                visit(variant.structureSet(), variant.conditionSet(), variant.offset(), variant.identifier());
        } else if (node->op() == FilterPutByStatus && !node->putByStatus()->viaGlobalProxy()) {
            for (auto& variant : node->putByStatus()->variants())
                visit(variant.oldStructure(), { }, 0, { });
        }
    }

    void findStructuresOfSites()
    {
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (Node* node : *block) {
                forEachCaseOfSite(node, [&](Structure* structure, UniquedStringImpl*) { m_structuresOfSites.add(structure); });
                if (node->op() == PutStructure)
                    m_structuresOfSites.add(node->transition()->next.get());
            }
        }
    }

    static bool mayBeLaterAndDisagree(Structure* earlier, Structure* later, UniquedStringImpl* absentName)
    {
        if (later->classInfoForCells() != earlier->classInfoForCells() || later->inlineCapacity() != earlier->inlineCapacity() || later->maxOffset() < earlier->maxOffset())
            return false;
        if (earlier->seenProperties().bits() & ~later->seenProperties().bits())
            return false;
        if (!absentName)
            return !later->isQuickPropertyAccessAllowedForEnumeration();
        if (later->hasMonoProto() && earlier->hasMonoProto() && later->storedPrototype() != earlier->storedPrototype()) {
            Structure* first = later;
            while (Structure* previous = first->previousID())
                first = previous;
            return first->didTransition();
        }
        return isValidOffset(later->getConcurrently(absentName));
    }

    // By an alias, the code may have seen the object with a later structure than the one that it has kept.
    void testAgainIfAliasMayDisagree()
    {
        Node* base = m_node->child1().node();
        if (m_newObjects.contains(base) || !m_node->origin.exitOK)
            return;
        for (unsigned index = m_index + 1; index < m_block->size() && m_block->at(index)->origin.semantic == m_node->origin.semantic; ++index) {
            Node* node = m_block->at(index);
            if (!(node->flags() & NodeHasVarArgs) && node->child1().node() == base && (node->op() == PutStructure || readsHeader(m_graph, node)))
                return;
        }
        StructureSet structures;
        forEachCaseOfSite(m_node, [&](Structure* structure, UniquedStringImpl*) { structures.add(structure); });
        bool mayDisagree = false;
        forEachCaseOfSite(m_node, [&](Structure* earlier, UniquedStringImpl* absentName) {
            if (earlier->transitionWatchpointSetIsStillValid() || !earlier->isObject())
                return;
            for (Structure* later : m_structuresOfSites)
                mayDisagree = mayDisagree || (!structures.contains(later) && mayBeLaterAndDisagree(earlier, later, absentName));
        });
        if (mayDisagree)
            m_insertionSet.insertNode(m_index, SpecNone, CheckStructure, m_node->origin, OpInfo(m_graph.addStructureSet(structures)), Edge(base, CellUse));
    }

    void handleNode()
    {
        switch (m_node->op()) {
        case FilterGetByStatus:
        case FilterInByStatus:
        case FilterPutByStatus:
            return testAgainIfAliasMayDisagree();

        case MultiGetByOffset:
            if (mustPrecedeFolds(m_node->multiGetByOffsetData().identifierNumber) && std::ranges::any_of(m_node->multiGetByOffsetData().cases, [](auto& getCase) { return getCase.method().kind() != GetByOffsetMethod::Constant; }))
                invalidateBehindLoad();
            return;
        case GetByOffset:
        case GetGetterSetterByOffset:
            if (mustPrecedeFolds(m_node->storageAccessData().identifierNumber))
                invalidateBehindLoad();
            if (!isInlineOffset(m_node->storageAccessData().offset))
                loadButterflyAgain(m_node->child1(), m_node->child2());
            return;
        case GetClosureVar:
            if (loadsKeepProgramOrder || (!m_node->child1()->hasConstant() && m_graph.m_sharedHeap.foldedScopeOffsets.get(m_node->scopeOffset().offset())))
                invalidateBehindLoad();
            return;
        case GetGlobalVar:
        case GetGlobalLexicalVariable:
            if (loadsKeepProgramOrder)
                invalidateBehindLoad();
            return;
        case GetButterfly:
            return;

        case ReallocatePropertyStorage:
            endWrite();
            loadButterflyAgain(m_node->child2(), m_node->child1());
            [[fallthrough]];
        case AllocatePropertyStorage:
            endWrite();
            m_unpublishedStorage = m_node;
            if (m_node->transition()->previous->couldHaveIndexingHeader() && !m_newObjects.contains(m_node->child1().node()))
                fail();
            return;

        case PutByOffset: {
            StorageAccessData& data = m_node->storageAccessData();
            Node* base = m_node->child2().node();
            if (base != m_objectOfWrite)
                endWrite();
            if ((m_newObjects.contains(base) && base != m_node->child3().node()) || data.initializes)
                return;
            if (!data.structures)
                return fail();
            if (!m_objectOfWrite && data.overwrites && tryAllowPlainStore(data.structures->toStructureSet(), data.identifierNumber, data.offset))
                return;
            ensureWrite(base, data.structures);
            if (!isInlineOffset(data.offset) && m_node->child1().node() != m_unpublishedStorage)
                loadButterflyAgain(m_node->child1(), m_node->child2());
            return;
        }
        case NukeStructureAndSetButterfly:
            m_unpublishedStorage = nullptr;
            if (m_node->child1().node() != m_objectOfWrite && !m_newObjects.contains(m_node->child1().node()))
                fail();
            return;
        case PutStructure: {
            Node* base = m_node->child1().node();
            if (base != m_objectOfWrite) {
                endWrite();
                if (m_newObjects.contains(m_node->child1().node()))
                    return;
            }
            // Otherwise it completes a PutByOffset.
            if (!m_objectOfWrite || m_node->origin.exitOK)
                ensureWrite(base, m_graph.addStructureSet(m_node->transition()->previous.get()));
            m_structuresInWrite = m_graph.addStructureSet(m_node->transition()->next.get());
            m_indexBehindLastWrite = m_index + 1;
            return;
        }
        case MultiPutByOffset: {
            MultiPutByOffsetData& data = m_node->multiPutByOffsetData();
            endWrite();
            auto isPlain = [&](const PutByVariant& variant) {
                return variant.kind() == PutByVariant::Replace && tryAllowPlainStore(variant.oldStructure(), data.identifierNumber, variant.offset());
            };
            if (m_newObjects.contains(m_node->child1().node()) || data.initializes || (!data.writesStructures() && std::ranges::all_of(data.variants, isPlain)))
                return;
            if (std::ranges::any_of(data.variants, &PutByVariant::mayCopyElements))
                return fail();
            ensureWrite(m_node->child1().node(), nullptr);
            return;
        }

        default:
            if (m_objectOfWrite && !isBrief(m_graph, m_node))
                endWrite();
            return;
        }
    }

    void fail()
    {
        dataLogLnIf(Options::logDFGRefusalsForThreads(), "Refused for threads: ", Graph::opName(m_node->op()), " to an object that may be shared, in ", m_graph.m_codeBlock->inferredNameWithHash(), " at ", m_node->origin.semantic);
        m_hasFailed = true;
    }

    bool tryAllowPlainStore(const StructureSet& structures, unsigned identifierNumber, PropertyOffset offset)
    {
        for (Structure* structure : structures) {
            WatchpointSet* set = PlainStores::tryAllow(vm(), structure, m_graph.identifiers()[identifierNumber], offset);
            if (!set)
                return false;
            m_graph.watchpoints().addLazily(*set);
        }
        return true;
    }

    // One from before the structure was tested may be too small, and the collector does not visit one that has been replaced.
    void loadButterflyAgain(Edge& storage, Edge base)
    {
        if (!m_newObjects.contains(base.node()))
            storage.setNode(m_insertionSet.insertNode(m_index, SpecNone, GetButterfly, m_node->origin, Edge(base.node(), KnownCellUse)));
    }

    // A fold counts as read at the last invalidation point.
    bool mustPrecedeFolds(unsigned identifierNumber) { return loadsKeepProgramOrder || m_graph.m_sharedHeap.foldedNames.contains(m_graph.identifiers()[identifierNumber]); }

    void invalidateBehindLoad()
    {
        endWrite();
        unsigned index = m_index + 1;
        while (index < m_block->size() && !m_block->at(index)->origin.exitOK)
            ++index;
        if (index < m_block->size())
            m_insertionSet.insertNode(index, SpecNone, InvalidationPoint, m_block->at(index)->origin);
    }

    void ensureWrite(Node* base, RegisteredStructureSet* structures)
    {
        if (!m_objectOfWrite) {
            // The store's own test can be the one in the write.
            unsigned index = m_index;
            m_structuresInWrite = nullptr;
            for (unsigned earlier = m_index; structures && earlier-- > m_indexBehindLastWrite;) {
                Node* node = m_block->at(earlier);
                if (node->op() == CheckStructure && node->child1().node() == base && isCell(node->child1().useKind())) {
                    index = earlier;
                    m_structuresInWrite = &node->structureSet();
                    break;
                }
                if (node->op() != GetButterfly && node->op() != ValueRep && node->op() != Check)
                    break;
            }
            NodeOrigin origin = m_block->at(index)->origin;
            if (!origin.exitOK)
                return fail();
            m_insertionSet.insertNode(index, SpecNone, BeginWrite, origin, Edge(base, CellUse));
            m_objectOfWrite = base;
        }
        if (structures && !(m_structuresInWrite && m_structuresInWrite->isSubsetOf(*structures))) {
            if (!m_node->origin.exitOK)
                return fail();
            m_insertionSet.insertNode(m_index, SpecNone, CheckStructure, m_node->origin, OpInfo(structures), Edge(base, KnownCellUse));
            m_structuresInWrite = structures;
        }
        m_indexBehindLastWrite = m_index + 1;
    }

    void endWrite()
    {
        if (std::exchange(m_objectOfWrite, nullptr))
            m_insertionSet.insertNode(m_indexBehindLastWrite, SpecNone, EndWrite, m_block->at(m_indexBehindLastWrite - 1)->origin.withInvalidExit());
    }

    InsertionSet m_insertionSet;
    Vector<std::optional<NewObjects>> m_newObjectsAtHead;
    NewObjects m_newObjects;
    HashSet<Structure*> m_structuresOfSites;
    BasicBlock* m_block { nullptr };
    unsigned m_index { 0 };
    Node* m_node { nullptr };
    Node* m_objectOfWrite { nullptr };
    const RegisteredStructureSet* m_structuresInWrite { nullptr };
    unsigned m_indexBehindLastWrite { 0 };
    Node* m_unpublishedStorage { nullptr };
    bool m_hasFailed { false };
};

} // namespace SharedHeap

bool performStripMining(Graph& graph)
{
    return runPhase<SharedHeap::StripMiningPhase>(graph);
}

bool tryLowerSharedAccesses(Graph& graph)
{
    return runPhase<SharedHeap::LoweringPhase>(graph);
}

} // namespace JSC::DFG

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

#endif // ENABLE(DFG_JIT)
