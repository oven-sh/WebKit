/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "DFGSharedHeap.h"

#if ENABLE(DFG_JIT)

#include "CompileForSize.h"
#include "DFGBasicBlockInlines.h"
#include "DFGBlockInsertionSet.h"
#include "DFGBlockWorklist.h"
#include "DFGClobberize.h"
#include "DFGClobbersExitState.h"
#include "DFGDoesGC.h"
#include "DFGDominators.h"
#include "DFGGraph.h"
#include "DFGInPlaceAbstractState.h"
#include "DFGInsertionSet.h"
#include "DFGMayExit.h"
#include "DFGNaturalLoops.h"
#include "DFGPhase.h"
#include "DFGSharedElements.h"
#include "DFGThreadSupport.h"
#include "JSCInlines.h"
#include "LoopHolds.h"
#include "ProbeContext.h"
#include "PutByStatus.h"
#include "VMGroup.h"

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC::DFG {

namespace SharedHeap {

static NEVER_INLINE void forEachAccess(Graph& graph, Node* node, const ScopedLambda<void(AbstractHeap)>& read, const ScopedLambda<void(AbstractHeap)>& write)
{
    clobberize(graph, node, read, write, NoOpClobberize());
}

static void forEachRead(Graph& graph, Node* node, const ScopedLambda<void(AbstractHeap)>& function)
{
    forEachAccess(graph, node, function, [](AbstractHeap) { });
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

static bool mayConcludeFromHeader(Graph& graph, Node* node)
{
    ASSERT(!concludesNothingFromHeader(node->op()) || node->op() == RetestStructure || clobbersHeap(graph, node) || !readsHeader(graph, node));
    return !concludesNothingFromHeader(node->op()) && readsHeader(graph, node);
}

bool needsRetest(Graph& graph, Node* node, Edge edge)
{
    switch (node->op()) {
    // An access to elements looks at the object itself.
    case CheckArray:
    case CheckArrayOrEmpty:
    case Arrayify:
    case ArrayifyToStructure:
    case GetValidatedButterfly:
        return false;
    case PutById:
    case PutByIdFlush:
    case PutByIdDirect:
    case PutByIdMegamorphic:
    case PutPrivateNameById:
    case MultiPutByOffset:
        return edge.node() == node->child1().node();
    // The folds of a definition go by no structure but that of its descriptor.
    case ObjectDefineProperty:
        return edge.node() == node->child3().node();
    case ObjectDefinePropertyFromFields:
    case DefineDataProperty:
        return false;
    default:
        return !(node->flags() & NodeNeedsNoRetest) && mayConcludeFromHeader(graph, node);
    }
}

bool usesReloads(Graph& graph)
{
    // The exits of code for a loop's entry are never tallied. So it only has reads in front, which end after a few compilations.
    if (graph.m_plan.mode() == JITCompilationMode::FTLForOSREntry && graph.m_sharedHeap.elementsThatSteerLoops.isEmpty())
        return false;
    return !graph.hasGlobalExitSite(CodeOrigin(BytecodeIndex(0)), FailedReload);
}

bool mayCompareWithOlderValue(Graph& graph, Node* node)
{
    if (node->flags() & NodeIsReload)
        return false;
    if (node->flags() & NodeIsInvariantRead)
        return node->origin.exitOK && usesReloads(graph);

    switch (node->op()) {
    case GetByVal:
        if (node->arrayMode().type() != Array::Contiguous || !node->arrayMode().isInBounds())
            return false;
        break;
    case GetByOffset:
    case GetClosureVar:
    case GetGlobalVar:
    case GetGlobalLexicalVariable:
        break;
    default:
        return false;
    }
    if (!node->origin.exitOK || !usesReloads(graph) || graph.m_plan.mode() == JITCompilationMode::FTLForOSREntry)
        return false;
    return node->hasDoubleResult() || (node->hasJSResult() && node->prediction() & SpecCell && isCellOrOtherSpeculation(node->prediction() & ~SpecEmpty));
}

void insertReload(Graph& graph, InsertionSet& insertionSet, unsigned index, NodeOrigin origin, Node* load, Node* olderValue)
{
    Node* reload = graph.cloneAndAdd(*load);
    if (load->flags() & NodeHasVarArgs)
        reload->children = graph.copyVarargChildren(load);
    reload->origin = origin;
    reload->mergeFlags(NodeIsReload);
    insertionSet.insert(index, reload);
    insertionSet.insertNode(index, SpecNone, CheckReload, origin, reload->defaultEdge(), olderValue->defaultEdge());
    // Any later phase can merge the butterflies.
    if (load->prediction() & SpecObject & ~SpecTypedArrayView)
        graph.m_sharedHeap.exitForOtherButterfly = FailedReload;
}

void didReplaceLoad(Graph& graph, Node* load, Node* replacement)
{
    auto& replacedLoads = graph.m_sharedHeap.replacedLoads;
    auto loads = replacedLoads.take(load);
    if (load->hasHeapPrediction() && load->prediction() && !isSubtypeSpeculation(replacement->prediction(), load->prediction()))
        loads.append({ load->origin.semantic, load->prediction() });
    if (!loads.isEmpty())
        replacedLoads.add(replacement, decltype(loads)()).iterator->value.appendVector(loads);
}

CodeOrigin originOfReplacedLoad(Graph& graph, Node* check, Node* operand)
{
    auto& replacedLoads = graph.m_sharedHeap.replacedLoads;
    auto found = check ? replacedLoads.find(operand) : replacedLoads.end();
    if (found == replacedLoads.end())
        return { };

    SpeculatedType expected = SpecFullTop;
    graph.doToChildren(check, [&](Edge edge) {
        if (edge.node() == operand)
            expected &= typeFilterFor(edge.useKind());
    });
    if (isSubtypeSpeculation(operand->prediction(), expected))
        return { };
    for (auto& [origin, prediction] : found->value) {
        if (isSubtypeSpeculation(prediction, expected) && graph.baselineCodeBlockFor(origin)->tryGetValueProfileForBytecodeIndex(origin.bytecodeIndex()))
            return origin;
    }
    return { };
}

Node* createRetest(Graph& graph, NodeOrigin origin, Node* object, const RegisteredStructureSet& structures, UseKind useKind)
{
    return graph.addNode(RetestStructure, origin, OpInfo(graph.addStructureSet(structures)), OpInfo(static_cast<uint32_t>(useKind)), Edge(object));
}

void forgetStructureIfReadAgain(Graph& graph, Node* node, Edge edge, AbstractValue& value)
{
    if (value.m_structure.isTop() && value.m_arrayModes == ALL_ARRAY_MODES)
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

    case MultiPutByOffset:
        if (edge.node() != node->child1().node())
            return;
        break;

    default:
        if (!mayConcludeFromHeader(graph, node))
            return;
        // The back ends assert that an array mode has been checked.
        if (node->hasArrayMode() && node->arrayMode().isSpecific() && node->op() != Arrayify && node->op() != ArrayifyToStructure)
            return;
        break;
    }
    value.m_structure.makeTop();
    value.m_arrayModes = ALL_ARRAY_MODES;
}

bool mayHaveKnownValue(Graph& graph, Node* node)
{
    // The first returns the constants of its cases, and the second goes by the realm of a structure.
    return node->op() == MultiGetByOffset || node->op() == UnwrapGlobalProxy || node->hasConstant() || heapsObservedBy(graph, node).isEmpty() || clobbersHeap(graph, node);
}

void forgetValueIfLoaded(Graph& graph, Node* node, AbstractValue& value)
{
    if (mayHaveKnownValue(graph, node))
        return;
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
        return value.makeHeapTop();
    default:
        return value.makeBytecodeTop();
    }
}

bool hasPlaceOfPoint(OpcodeID opcode)
{
    switch (opcode) {
    case op_catch:
    case op_check_tdz:
    case op_check_traps:
    case op_enter:
    case op_jfalse:
    case op_jmp:
    case op_jtrue:
    case op_loop_hint:
    case op_mov:
    case op_nop:
    case op_ret:
    case op_unreachable:
        return false;
    default:
        return true;
    }
}

bool tryFoldLoad(Graph& graph, InPlaceAbstractState& state, InsertionSet& insertionSet, unsigned index, Node* node)
{
    JSValue value;
    switch (node->op()) {
    case GetByOffset:
    case GetGetterSetterByOffset:
    case GetClosureVar:
    case GetLazyClosureVar: {
        bool isProperty = node->hasStorageAccessData();
        AbstractValue& base = state.forNode(isProperty ? node->child2() : node->child1());
        if (!base.value() || !node->origin.exitOK || (isProperty && !base.m_structure.isFinite()))
            return false;
        graph.setReplacesFoldedLoads(true);
        value = isProperty ? graph.tryGetConstantProperty(base, node->storageAccessData().offset) : graph.tryGetConstantClosureVar(base, node->scopeOffset());
        graph.setReplacesFoldedLoads(false);
        // Only an object with one of these structures fires the watchpoint.
        if (value && isProperty)
            insertionSet.insert(index, createRetest(graph, node->origin, node->child2().node(), base.m_structure.set(), CellUse));
        break;
    }
    case GetPrototypeOf: {
        AbstractValue& object = state.forNode(node->child1());
        RegisteredStructure structure = object.m_structure.onlyStructure();
        if (object.isType(SpecObject) && structure && structure->hasMonoProto() && !structure->typeInfo().overridesGetPrototype())
            value = structure->storedPrototype();
        break;
    }
    default:
        break;
    }
    if (!value || (node->hasDoubleResult() && !value.isNumber()) || value.isGetterSetter() != (node->op() == GetGetterSetterByOffset))
        return false;
    insertionSet.insertCheck(graph, index, node);
    graph.convertToConstant(node, graph.freeze(value));
    return true;
}

// Otherwise only loads that may be of one place keep their order.
static constexpr bool loadsKeepProgramOrder = true;

static constexpr bool isShared(AbstractHeapKind kind)
{
    switch (kind) {
    // Not memory, or the thread's own.
    case InvalidAbstractHeap:
    case Stack:
    case CatchLocals:
    case HeapObjectCount:
    case InternalState:
    case MathDotRandomState:
    case RegExpState:
    case SideState:
    case WallClock:
    case Watchpoint_fire:
    // The program cannot tell that they change.
    case GetterSetter_getter:
    case GetterSetter_setter:
    case JSCell_cellState:
    case JSCell_typeInfoFlags:
    case JSPropertyNameEnumerator_cachedPropertyNames:
    // A butterfly is loaded again or compared for each use.
    case Butterfly_vectorLength:
    case JSCell_indexingType:
    case JSObject_butterfly:
        return false;
    default:
        return true;
    }
}

static void appendSharedHeaps(Heaps& heaps)
{
    static constexpr AbstractHeapKind kinds[] = {
#define KIND(name) name,
        FOR_EACH_ABSTRACT_HEAP_KIND(KIND)
#undef KIND
    };
    for (AbstractHeapKind kind : kinds) {
        if (isShared(kind) && kind != World && kind != Heap)
            heaps.append(kind == MiscFields ? AbstractHeap(MiscFields, static_cast<int64_t>(1)) : AbstractHeap(kind));
    }
}

Heaps heapsObservedBy(Graph& graph, Node* node)
{
    Heaps heaps;
    bool readsElements = false;
    auto visit = [&](AbstractHeap heap) {
        if (heap.kind() >= IndexedInt32Properties && heap.kind() <= IndexedArrayStorageProperties)
            readsElements = true;
        else if (heap.overlaps(JSCell_structureID) || heap == JSCell_indexingType)
            heaps.appendList({ AbstractHeap(JSCell_structureID), AbstractHeap(NamedProperties) });
        else if (isShared(heap.kind()) && heap != fixedMiscFields())
            heaps.append(heap);
    };
    forEachAccess(graph, node, visit, visit);
    if (readsElements) {
        if (node->op() == GetByVal && node->arrayMode().isInBounds())
            heaps.clear();
        // Another thread may have converted the array.
        heaps.appendList({ AbstractHeap(IndexedInt32Properties), AbstractHeap(IndexedDoubleProperties), AbstractHeap(IndexedContiguousProperties), AbstractHeap(IndexedArrayStorageProperties) });
    }
    if (loadsKeepProgramOrder && !heaps.isEmpty()) {
        heaps.clear();
        appendSharedHeaps(heaps);
    }
    return heaps;
}

void describeStore(Graph& graph, StorageAccessData& data, const PutByVariant& variant)
{
    if (!graph.usesThreads())
        return;
    data.structures = graph.addStructureSet(variant.oldStructure());
}

bool meetsBefore(Graph& graph, Node* node)
{
    if (!graph.usesThreads() || !graph.m_vm.groupMember()->wordsOfMeeting)
        return false;
    switch (node->op()) {
    // These look at no cell, so a meeting in front of one is the same as the next.
    case JSConstant:
    case DoubleConstant:
    case Int52Constant:
    case MovHint:
    case ZombieHint:
    case PutHint:
    case ExitOK:
    case KillStack:
    case GetStack:
    case PutStack:
    case GetLocal:
    case SetLocal:
    case SetArgumentDefinitely:
    case Flush:
    case Phantom:
    case PhantomLocal:
    case Phi:
    case Upsilon:
    case Jump:
    case LoopHint:
    case FilterCallLinkStatus:
    case FilterGetByStatus:
    case FilterPutByStatus:
    case FilterInByStatus:
    case FilterDeleteByStatus:
        return false;
    case Check:
        return !!node->child1();
    default:
        return true;
    }
}

uint32_t counterOfExits;

uint32_t limitOfExitBefore(Node* node)
{
    return Options::takeEveryNthExitOfThreads() && node->flags() & NodeIsExitOfThreads ? UINT32_MAX / Options::takeEveryNthExitOfThreads() : 0;
}

static void SYSV_ABI meet(Probe::Context&)
{
    VMGroupMember& member = *VMGroup::currentVM()->groupMember();
    auto* words = member.wordsOfMeeting;
    if (!words || words[0] <= 0 || --words[0])
        return;
    Seconds patience = words[2] ? Seconds::fromMilliseconds(words[2]) : 20_ms;
    words[1] = 1;
    LoopHolds& holds = *VMGroup::currentVM()->ownership().loopHolds;
    // The other thread may have to stop this one.
    for (MonotonicTime start = MonotonicTime::now(), now = start; words[1] == 1 && !holds.isAnyWanted() && now < start + (VMGroup::isAskedToStop(member) ? 1_ms : patience); now = MonotonicTime::now()) {
        if (now > start + 100_us)
            Thread::yield();
    }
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
    case RetestStructure:
    case ExpectAccess:
    case CheckReload:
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
    case GetArrayLength:
        return true;
    case GetByVal:
        return node->arrayMode().usesButterfly();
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
        m_blocksWithPoll = blocksWithPoll(m_graph);
        for (unsigned index = loops.numLoops(); index--;)
            handleLoop(loops, loops.loop(index));
        if (!m_insertionSet.execute())
            return false;
        m_graph.resetReachability();
        return true;
    }

private:
    // Its time does not grow with the size of an operand. One that only has to resolve a rope ends the strip by itself.
    bool isShort(Node* node)
    {
        switch (node->op()) {
        case AllocatePropertyStorage:
        case ArithCeil:
        case ArithClz32:
        case ArithFRound:
        case ArithPow:
        case ArithRandom:
        case ArithRound:
        case ArithSign:
        case ArithTrunc:
        case ArithUnary:
        case CheckArrayOrEmpty:
        case CheckDetached:
        case CheckIdent:
        case ConstantStoragePointer:
        case CreateActivation:
        case DataViewGetFloat:
        case DataViewGetInt:
        case DataViewSet:
        case FilterCheckPrivateBrandStatus:
        case FilterInByStatus:
        case GetButterfly:
        case GetByVal:
        case GetCallee:
        case GetGetter:
        case GetGetterSetterByOffset:
        case GetIndexedPropertyStorage:
        case GetInternalField:
        case GetUndetachedTypeArrayLength:
        case GetValidatedButterfly:
        case IsBoolean:
        case IsCellWithType:
        case IsNumber:
        case IsObject:
        case MakeRope:
        case MatchStructure:
        case NewArray:
        case NewFunction:
        case NewObject:
        case NukeStructureAndSetButterfly:
        case NumberIsInteger:
        case NumberIsNaN:
        case PutByOffset:
        case PutByVal:
        case PutByValDirectResolved:
        case PutClosureVar:
        case PutGlobalVariable:
        case PutInternalField:
        case PutStructure:
        case ResolveRope:
        case StringCharAt:
        case StringCharCodeAt:
        case ToBoolean:
        case TypeOfIsObject:
        case TypeOfIsUndefined:
            return true;
        case AccessSharedElements: {
            using enum SharedElementAccess::Kind;
            auto kind = SharedElementAccess::of(node).kind;
            return kind == Length || kind == Get || kind == Advance || kind == Next;
        }
        // It compares two words.
        case CompareEq:
        case CompareStrictEq:
            return std::ranges::any_of(std::array { node->child1(), node->child2() }, [](Edge edge) {
                return edge.useKind() == StringIdentUse || !(typeFilterFor(edge.useKind()) & (SpecString | SpecBigInt));
            });
        default:
            return isBrief(m_graph, node);
        }
    }

    // The end of a turn is no part of the natural loop if a generator's resumption or the entry of a catch also leads there.
    // And a turn that has left this code can come back through an entry.
    bool followsHeaderWithoutPoll(CPSNaturalLoops& loops, BasicBlock* header, BasicBlock* predecessor)
    {
        BlockWorklist worklist;
        worklist.push(predecessor);
        while (BasicBlock* block = worklist.pop()) {
            if (block == header || (m_graph.isRoot(block) && !m_blocksWithPoll.get(block->index())))
                return true;
            // The header of a loop keeps its poll for sure only if that lies around this one.
            auto* other = loops.headerOf(block);
            if (!m_blocksWithPoll.get(block->index()) || (other && !loops.belongsTo(header, *other)))
                worklist.pushAll(block->predecessors);
        }
        return false;
    }

    void handleLoop(CPSNaturalLoops& loops, const CPSNaturalLoop& loop)
    {
        BasicBlock* header = loop.header().node();
        NodeOrigin origin = header->at(0)->origin;
        Node* poll = nullptr;
        Vector<Node*, 4> pointsOfPolls;
        bool firesWatchpoints = false;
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
                else if (node->op() == InvalidationPoint)
                    pointsOfPolls.append(node);
                else {
                    firesWatchpoints |= writesOverlap(m_graph, node, Watchpoint_fire);
                    turnMayBeLong |= !isShort(node);
                }
            }
        }
        if (!poll || !origin.exitOK)
            return;
        poll->removeWithoutChecks();
        if (!firesWatchpoints) {
            for (Node* point : pointsOfPolls)
                point->removeWithoutChecks();
        }

        float timesEntered = 0;
        BasicBlock* lastLatch = header;
        for (BasicBlock* predecessor : header->predecessors) {
            if (!loops.belongsTo(predecessor, loop))
                timesEntered = std::max(timesEntered, predecessor->executionCount);
            else if (predecessor->index() > lastLatch->index())
                lastLatch = predecessor;
        }
        auto newBlock = [&](BlockIndex indexOfBlock, float executionCount) {
            BasicBlock* block = m_insertionSet.insert(indexOfBlock, executionCount);
            // Threading the graph again would lose variables of unrolled loops.
            for (unsigned index = header->variablesAtHead.size(); index--;) {
                if (Node* node = header->variablesAtHead[index]) {
                    block->phis.append(m_graph.addNode(Phi, node->origin, OpInfo(node->variableAccessData())));
                    block->variablesAtHead[index] = block->variablesAtTail[index] = block->phis.last();
                }
            }
            return block;
        };

        BasicBlock* start = newBlock(header->index(), timesEntered);
        start->appendNode(m_graph, SpecNone, InvalidationPoint, origin)->mergeFlags(NodeIsExitOfThreads);
        start->appendNode(m_graph, SpecNone, BeginStrip, origin);
        start->appendNode(m_graph, SpecNone, Jump, origin, OpInfo(header));

        BasicBlock* pause = newBlock(lastLatch->index() + 1, 0);
        pause->appendNode(m_graph, SpecNone, CheckTraps, origin);
        pause->appendNode(m_graph, SpecNone, ExitOK, origin);
        pause->appendNode(m_graph, SpecNone, Jump, origin, OpInfo(start));

        BasicBlock* latch = header;
        for (unsigned endsAtTrap = 0; endsAtTrap <= turnMayBeLong; ++endsAtTrap) {
            BranchData* targets = m_graph.m_branchData.add();
            targets->taken = BranchTarget(latch);
            targets->taken.count = header->executionCount;
            targets->notTaken = BranchTarget(pause);
            targets->notTaken.count = 0;
            latch = newBlock(lastLatch->index() + 1, header->executionCount);
            Node* goesOn = latch->appendNode(m_graph, SpecBoolean, StripGoesOn, origin, OpInfo(endsAtTrap));
            latch->appendNode(m_graph, SpecNone, Branch, origin, OpInfo(targets), Edge(goesOn, KnownBooleanUse));
        }

        for (BasicBlock* predecessor : header->predecessors) {
            BasicBlock* target = loops.belongsTo(predecessor, loop) ? latch : followsHeaderWithoutPoll(loops, header, predecessor) ? pause : start;
            if (target == pause)
                pause->executionCount = timesEntered;
            for (unsigned index = predecessor->numSuccessors(); index--;) {
                if (predecessor->successor(index) == header)
                    predecessor->successor(index) = target;
            }
        }
    }

    BlockInsertionSet m_insertionSet;
    BitVector m_blocksWithPoll;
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
        case NewArray:
        case NewArrayWithSize:
        case ArraySlice:
        case NewArrayWithButterfly:
        case MaterializeNewArrayWithButterfly:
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
        case RetestStructure:
        case ExpectAccess:
        case CheckReload:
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
        case CheckArray:
        case Arrayify:
        case ArrayifyToStructure:
        case GetValidatedButterfly:
        case CheckButterfly:
        case GetArrayLength:
            return false;
        case GetByVal:
        case PutByVal:
        case PutByValDirect:
        case PutByValDirectResolved:
            return indexOfChild || !node->arrayMode().usesButterfly();
        case AccessSharedElements:
            return indexOfChild || SharedElementAccess::of(node).mayRunJavaScript();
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

// See "Holds" in docs/ThreadsJIT.md.
class HoldsOfStrips {
public:
    HoldsOfStrips(Graph& graph)
        : m_graph(graph)
    {
        if (graph.m_form != SSA)
            return;
        graph.initializeNodeOwners();
        for (BasicBlock* block : graph.blocksInNaturalOrder()) {
            Node* terminal = block->terminal();
            if (terminal->op() != Branch || terminal->child1()->op() != StripGoesOn)
                continue;
            if (auto* loop = graph.ensureSSANaturalLoops().innerMostLoopOf(block); loop && loop->isInnerMostLoop())
                m_strips.append({ loop, block, { }, { } });
        }
        for (Strip& strip : m_strips) {
            for (unsigned index = strip.loop->size(); index--;) {
                BasicBlock* block = strip.loop->at(index);
                if (std::any_of(block->begin(), block->end(), [&](Node* node) { return needsRelease(node); }))
                    strip.blocksThatRelease.append(block);
            }
        }
    }

    bool tryHoldFor(Node* store)
    {
        auto strip = std::ranges::find_if(m_strips, [&](const Strip& strip) { return contains(strip, store->owner); });
        if (strip == m_strips.end() || !store->arrayMode().isJSArray() || !isLikelyInvariant(*strip, m_graph.child(store, 0).node()))
            return false;
        auto& dominators = m_graph.ensureSSADominators();
        for (BasicBlock* block : strip->blocksThatRelease) {
            if (dominators.dominates(block, strip->latch) || dominators.dominates(block, store->owner))
                return false;
        }

        auto butterflyMayVary = [&](Node* node) { return contains(*strip, butterflyOf(node)->owner); };
        size_t slot = strip->firstAccesses.findIf([&](Node* other) {
            bool areUnrolledCopies = other->origin.semantic == store->origin.semantic && butterflyMayVary(other) && butterflyMayVary(store);
            return other->arrayMode().type() == store->arrayMode().type() && (butterflyOf(other) == butterflyOf(store) || areUnrolledCopies);
        });
        if (slot == notFound) {
            slot = strip->firstAccesses.size();
            if (slot == HeldVector::count)
                return false;
            strip->firstAccesses.append(store);
        }
        m_graph.m_sharedHeap.holdsOfStores.add(store, Hold { static_cast<unsigned>(slot), butterflyMayVary(store) });
        return true;
    }

    // With the slots that the stores have left. The hold stands for the tests of the butterfly and the length.
    COMPILE_FOR_SIZE void holdForReads()
    {
        for (Strip& strip : m_strips) {
            if (!m_graph.m_sharedHeap.blocksBehindReads.contains(strip.latch) || !strip.blocksThatRelease.isEmpty())
                continue;
            Vector<Node*> nodes;
            for (unsigned index = strip.loop->size(); index--;)
                nodes.appendRange(strip.loop->at(index)->begin(), strip.loop->at(index)->end());
            if (nodes.containsIf([&](Node* node) { return node->op() == BeginWrite || (node->op() == GetByVal && m_graph.hasExitSite(node, LockedElements)); }))
                continue;
            if (m_uses.isEmpty())
                countUses();
            nodes.removeAllMatching([](Node* node) { return node->op() == Check || node->op() == InvalidationPoint; });
            for (size_t index = 3; index < nodes.size(); ++index)
                tryHoldForRead(strip, nodes[index - 3], nodes[index - 2], nodes[index - 1], nodes[index]);
        }
    }

    void insertReleases(InsertionSet& insertionSet)
    {
        for (const Strip& strip : m_strips) {
            if (strip.firstAccesses.isEmpty())
                continue;
            auto releaseAtHead = [&](BasicBlock* block) {
                insertionSet.insertNode(0, SpecNone, ReleaseHolds, block->at(0)->origin, OpInfo(static_cast<unsigned>(strip.firstAccesses.size())));
                insertionSet.execute(block);
            };
            // These have no store with a hold.
            for (BasicBlock* block : strip.blocksThatRelease)
                releaseAtHead(block);
            for (unsigned index = strip.loop->size(); index--;) {
                for (BasicBlock* successor : strip.loop->at(index)->successors()) {
                    if (!contains(strip, successor))
                        releaseAtHead(successor);
                }
            }
        }
    }

private:
    struct Strip {
        const SSANaturalLoop* loop;
        BasicBlock* latch;
        Vector<BasicBlock*> blocksThatRelease;
        // By slot.
        Vector<Node*> firstAccesses;
    };

    Node* butterflyOf(Node* access) { return m_graph.child(access, access->op() == GetByVal ? 2 : 3).node(); }
    bool contains(const Strip& strip, BasicBlock* block) { return m_graph.m_ssaNaturalLoops->innerMostLoopOf(block) == strip.loop; }

    COMPILE_FOR_SIZE void countUses()
    {
        m_graph.initializeNodeOwners();
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (Node* node : *block)
                m_graph.doToChildren(node, [&](Edge edge) { ++m_uses.add(edge.node(), 0).iterator->value; });
        }
    }

    COMPILE_FOR_SIZE void tryHoldForRead(Strip& strip, Node* test, Node* length, Node* bound, Node* read)
    {
        if (read->op() != GetByVal || bound->op() != CheckInBounds || length->op() != GetArrayLength || test->op() != CheckButterfly)
            return;
        ArrayMode mode = read->arrayMode();
        if (!mode.usesButterfly() || !mode.isJSArray() || mode.arrayClass() == Array::OriginalCopyOnWriteArray || contains(strip, butterflyOf(read)->owner) || test->child2() != butterflyOf(read))
            return;
        if (read->numChildren() != 4 || m_graph.child(read, 3) != bound || bound->child1() != m_graph.child(read, 1).node() || bound->child2() != length || m_uses.get(bound) != 1 || m_uses.get(length) != 1)
            return;

        size_t slot = strip.firstAccesses.findIf([&](Node* other) { return other->arrayMode().type() == mode.type() && butterflyOf(other) == butterflyOf(read); });
        if (slot == notFound) {
            slot = strip.firstAccesses.size();
            if (slot == HeldVector::count)
                return;
            strip.firstAccesses.append(read);
        }
        m_graph.m_sharedHeap.slotsOfHeldReads.add(read, slot);
        read->children.setNumChildren(3);
        bound->remove(m_graph);
        length->removeWithoutChecks();
        test->removeWithoutChecks();
    }

    // Loads stay in their loop for the sake of their order.
    bool isLikelyInvariant(const Strip& strip, Node* node, unsigned depth = 0)
    {
        if (node->hasConstant() || !contains(strip, node->owner))
            return true;
        auto childIs = [&](unsigned index) { return depth < 4 && isLikelyInvariant(strip, m_graph.child(node, index).node(), depth + 1); };
        switch (node->op()) {
        case GetStack:
        case GetGlobalVar:
        case GetGlobalLexicalVariable:
        case GetClosureVar:
            return true;
        case MultiGetByOffset:
            return childIs(0);
        case GetByOffset:
            return childIs(1);
        case GetByVal:
            return childIs(0) && childIs(1);
        default:
            return false;
        }
    }

    // It may wait for another thread, take long, or change the shape, the butterfly or the length of an array.
    bool needsRelease(Node* node)
    {
        switch (node->op()) {
        // Their operations release the holds.
        case GetValidatedButterfly:
        case CheckButterfly:
        case AccessSharedElements:
        case PutByOffset:
        case PutStructure:

        case StripGoesOn:
        case InvalidationPoint:
        case GetButterfly:
        case GetIndexedPropertyStorage:
        case GetUndetachedTypeArrayLength:
        case GetInternalField:
        case DataViewGetInt:
        case DataViewGetFloat:
        case DataViewSet:
        case StringCharCodeAt:
        case ArithUnary:
        case ArithPow:
        case ArithRound:
        case ArithCeil:
        case ArithTrunc:
        case ArithFRound:
        case ArithClz32:
        case ToBoolean:
            return doesGC(m_graph, node);
        case LoopHint:
            return Options::returnEarlyFromInfiniteLoopsForFuzzing();
        case PutClosureVar:
        case PutGlobalVariable:
            return doesGC(m_graph, node) || writesOverlap(m_graph, node, Watchpoint_fire);
        case GetByVal:
        case PutByVal:
        case PutByValDirect:
        case PutByValDirectResolved:
            return !node->arrayMode().isInBounds() || doesGC(m_graph, node) || clobbersHeap(m_graph, node);
        default:
            return !isBrief(m_graph, node) && !node->isPhantomAllocation();
        }
    }

    Graph& m_graph;
    Vector<Strip> m_strips;
    HashMap<Node*, unsigned> m_uses;
};

class LoweringPhase : public Phase {
public:
    LoweringPhase(Graph& graph)
        : Phase(graph, "shared access lowering"_s)
        , m_insertionSet(graph)
        , m_newObjectsAtHead(graph.numBlocks())
        , m_holds(graph)
    {
    }

    bool run()
    {
        if (m_graph.m_form == SSA)
            findNewObjects();
        insertPointsOfFolds();
        m_graph.watchpoints().didInsertPoints();

        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            m_block = block;
            m_newObjects = m_newObjectsAtHead[block->index()].value_or(NewObjects());
            m_indexBehindLastWrite = 0;
            m_lastTest = nullptr;
            m_hasPoint = false;
            for (m_index = 0; m_index < block->size(); ++m_index) {
                m_node = block->at(m_index);
                handleTests();
                handleNode();
                m_newObjects.execute(m_graph, m_node);
            }
            endWrite();
            m_insertionSet.execute(block);
        }
        m_holds.holdForReads();
        m_holds.insertReleases(m_insertionSet);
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

    bool isSharedAccess(Node* node)
    {
        switch (node->op()) {
        case GetByOffset:
        case PutByOffset:
            return !m_newObjects.contains(node->child2().node());
        case RetestStructure:
        case PutStructure:
        case NukeStructureAndSetButterfly:
            return !m_newObjects.contains(node->child1().node());
        default:
            return !heapsObservedBy(m_graph, node).isEmpty();
        }
    }

    // Their watchpoints fire before an object leaves one, so the point that lies in front is as good as the test.
    bool dropRetestIfWatched(Node* retest)
    {
        for (RegisteredStructure structure : retest->structureSet()) {
            if (!m_graph.tryWatch(structure.get()))
                return false;
        }
        if (ASSERT_ENABLED)
            m_graph.m_sharedHeap.watchedRetests.add(retest, std::pair { retest->child1().node(), &retest->structureSet() });
        retest->removeWithoutChecks();
        return true;
    }

    // It exits if it finds something else, and changes nothing. So the code can exit right behind it too.
    bool isTest(Node* node)
    {
        return node->origin.exitOK && !node->isTerminal() && (node->hasArrayMode() || readsHeader(m_graph, node)) && !clobbersExitState(m_graph, node) && mayExit(m_graph, node) == Exits;
    }

    // A fold counts as read at the last point. Its bytecode has one where the parser has left a place, and one behind each test, which may select the fold.
    // One is left out if no shared access lies in front of it, or if the next comes before any effect.
    void insertPointsOfFolds()
    {
        auto& watchpoints = m_graph.watchpoints();
        dataLogLnIf(Options::logDFGRefusalsForThreads() && watchpoints.hasFoldAnywhere(), "A fold has no origin in ", m_graph.m_codeBlock->inferredNameWithHash());
        BitVector hasPointAtTail;
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            // The back ends ask for this.
            for (Node* node : *block) {
                if (node->op() == GetByVal && node->arrayMode().type() == Array::String && node->arrayMode().isOutOfBounds())
                    m_graph.isWatchingStringPrototypeChainIsSaneWatchpoint(node);
            }

            // There one point in each turn is enough, but it does not count behind the loop.
            auto isBehindReads = [&](BasicBlock* block) { return m_graph.m_sharedHeap.blocksBehindReads.contains(block); };
            bool keepsOrder = !isBehindReads(block);
            bool hasPoint = std::ranges::all_of(block->predecessors, [&](BasicBlock* predecessor) { return hasPointAtTail.get(predecessor->index()) && !(keepsOrder && isBehindReads(predecessor)); });
            Node* lastPoint = nullptr;
            m_newObjects = m_newObjectsAtHead[block->index()].value_or(NewObjects());
            for (unsigned index = 0; index < block->size(); ++index) {
                Node* node = block->at(index);
                if (hasPoint && node->op() == RetestStructure && isSharedAccess(node) && dropRetestIfWatched(node))
                    lastPoint = nullptr;
                bool isPlace = node->flags() & NodeIsPlaceOfPoint;
                bool isAccess = keepsOrder && isSharedAccess(node);
                m_newObjects.execute(m_graph, node);
                hasPoint = node->op() == InvalidationPoint || (hasPoint && !isAccess);
                if (isPlace || clobbersExitState(m_graph, node))
                    lastPoint = nullptr;

                if (!hasPoint && (isPlace || (isAccess && isTest(node))) && watchpoints.hasFoldAt(node->origin.semantic)) {
                    if (lastPoint && lastPoint->origin == node->origin)
                        lastPoint->removeWithoutChecks();
                    lastPoint = m_insertionSet.insertNode(index + 1, SpecNone, InvalidationPoint, node->origin);
                    lastPoint->mergeFlags(NodeIsExitOfThreads);
                    lastPoint->owner = block;
                    hasPoint = true;
                }
            }
            hasPointAtTail.set(block->index(), hasPoint);
            m_insertionSet.execute(block);
        }

        for (const CodeOrigin& origin : watchpoints.originsOfFolds()) {
            if (!hasPlaceOfPoint(m_graph.baselineCodeBlockFor(origin)->instructions().at(origin.bytecodeIndex())->opcodeID())) {
                dataLogLnIf(Options::logDFGRefusalsForThreads(), "Refused for threads: a fold with no place for its point, in ", m_graph.m_codeBlock->inferredNameWithHash(), " at ", origin);
                m_hasFailed = true;
            }
        }
    }

    void handleTests()
    {
        if (m_node->op() == ArraySlice || (m_node->op() == AccessSharedElements && SharedElementAccess::of(m_node).kind == SharedElementAccess::Kind::Advance))
            m_node->mergeFlags(NodeIsExitOfThreads);
        if (m_node->op() == RetestStructure)
            lowerRetest();
        if (isSharedAccess(m_node)) {
            m_lastTest = m_node->op() == CheckStructure ? m_node : nullptr;
            m_accessHasPoint = std::exchange(m_hasPoint, false);
        } else if (m_node->op() == InvalidationPoint && std::exchange(m_hasPoint, true) && m_node->flags() & NodeIsExitOfThreads)
            m_node->removeWithoutChecks(); // Its retest has been dropped.
    }

    void lowerRetest()
    {
        Node* object = m_node->child1().node();
        const RegisteredStructureSet& structures = m_node->structureSet();
        if (m_newObjects.contains(object)
            || (object == m_objectOfWrite && !m_writeIsShared && m_structuresInWrite && m_structuresInWrite->isSubsetOf(structures))
            || (m_lastTest && m_lastTest->child1().node() == object && m_lastTest->structureSet().isSubsetOf(structures))) {
            m_node->removeWithoutChecks();
            // The write has to reach this far.
            if (object == m_objectOfWrite)
                m_indexBehindLastWrite = m_index + 1;
            return;
        }
        m_node->convertRetestToCheckStructure();
    }

    void handleCheckOfButterfly()
    {
        Node* object = m_node->child1().node();
        if (object == m_objectOfWrite)
            m_indexBehindLastWrite = m_index + 1;
        else if (!m_newObjects.contains(object)) {
            m_node->setIfHeld(Node::IfHeld::Wait);
            bool hasExited = false;
            m_node->origin.semantic.walkUpInlineStack([&](CodeOrigin origin) { hasExited |= m_graph.hasGlobalExitSite(origin, LockedElements); });
            // The exits of code for a loop's entry are never tallied.
            if (hasExited || m_graph.m_plan.mode() == JITCompilationMode::FTLForOSREntry)
                endWrite();
            if (m_objectOfWrite)
                m_indicesOfWaits.append(m_index);
        }
    }

    void handleNode()
    {
        if (overwritesElement(m_graph, m_node))
            return handleStoreOfElement();
        if (m_node->op() == CheckButterfly)
            return handleCheckOfButterfly();
        if (m_writeIsShared && !isBrief(m_graph, m_node))
            endWrite();
        if (m_node->op() == GetByVal && m_newObjects.contains(m_graph.child(m_node, 0).node()))
            m_graph.m_sharedHeap.readsOfNewArrays.add(m_node);

        switch (m_node->op()) {
        case GetByOffset:
        case GetGetterSetterByOffset:
            if (!isInlineOffset(m_node->storageAccessData().offset))
                loadButterflyAgain(m_node->child1(), m_node->child2());
            return;
        case GetButterfly:
        case InvalidationPoint:
            return;

        case AccessSharedElements: {
            endWrite();
            auto access = SharedElementAccess::of(m_node);
            access.isPrivate = m_newObjects.contains(m_node->child1().node());
            m_node->convertToAccessSharedElements(access.asWord(), m_node->child1(), m_node->child2(), m_node->child3());
            return;
        }
        case ArrayIndexOf:
        case ArrayIncludes:
            return handleSearch();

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
            if (m_newObjects.contains(m_node->child1().node()) || data.initializes)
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

    void handleSearch()
    {
        endWrite();
        Edge array(m_graph.child(m_node, 0).node(), KnownCellUse);
        if (!m_newObjects.contains(array.node())) {
            m_insertionSet.insertNode(m_index, SpecNone, BeginWrite, m_node->origin, OpInfo(true), array);
            m_insertionSet.insertNode(m_index, SpecNone, CheckStructure, m_node->origin, OpInfo(m_graph.addStructureSet(originalStructuresOf(m_graph.globalObjectFor(m_node->origin.semantic), m_node->arrayMode()))), array)->mergeFlags(NodeIsExitOfThreads);
            loadButterflyAgain(m_graph.child(m_node, m_node->numChildren() - 1), array);
            m_insertionSet.insertNode(m_index + 1, SpecNone, EndWrite, m_node->origin);
        }
        // A hole is a read of the prototypes, which has been folded.
        m_insertionSet.insertNode(m_index + 1, SpecNone, InvalidationPoint, m_node->origin)->mergeFlags(NodeIsExitOfThreads);
        m_indexBehindLastWrite = m_index + 1;
    }

    // In a write, the store tests the shape and the butterfly again.
    void handleStoreOfElement()
    {
        Node* base = m_graph.child(m_node, 0).node();
        if (base != m_objectOfWrite || !m_writeIsShared) {
            endWrite();
            if (m_newObjects.contains(base) || m_holds.tryHoldFor(m_node))
                return;
            m_insertionSet.insertNode(m_index, SpecNone, BeginWrite, m_node->origin, OpInfo(true), Edge(base, KnownCellUse));
            m_objectOfWrite = base;
            m_writeIsShared = true;
        }
        m_indexBehindLastWrite = m_index + 1;
    }

    void fail()
    {
        dataLogLnIf(Options::logDFGRefusalsForThreads(), "Refused for threads: ", Graph::opName(m_node->op()), " to an object that may be shared, in ", m_graph.m_codeBlock->inferredNameWithHash(), " at ", m_node->origin.semantic);
        m_hasFailed = true;
    }

    // One from before the structure was tested may be too small, and the collector does not visit one that has been replaced.
    void loadButterflyAgain(Edge& storage, Edge base)
    {
        if (!m_newObjects.contains(base.node()))
            storage.setNode(m_insertionSet.insertNode(m_index, SpecNone, GetButterfly, m_node->origin, Edge(base.node(), KnownCellUse)));
    }

    void ensureWrite(Node* base, RegisteredStructureSet* structures)
    {
        bool hasPoint = m_objectOfWrite && m_accessHasPoint;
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
                if (node->op() == InvalidationPoint)
                    hasPoint = true;
                else if (node->op() != GetButterfly && node->op() != ValueRep && node->op() != Check)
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
            m_insertionSet.insertNode(m_index, SpecNone, CheckStructure, m_node->origin, OpInfo(structures), Edge(base, KnownCellUse))->mergeFlags(NodeIsExitOfThreads);
            m_structuresInWrite = structures;
            hasPoint = false;
        }
        // The structure says which prototypes have been taken to have no setter, and only in the write is it sure to stay.
        if (!hasPoint && m_graph.watchpoints().hasFoldAt(m_node->origin.semantic)) {
            if (!m_node->origin.exitOK)
                return fail();
            m_insertionSet.insertNode(m_index, SpecNone, InvalidationPoint, m_node->origin)->mergeFlags(NodeIsExitOfThreads);
        }
        m_indexBehindLastWrite = m_index + 1;
    }

    void endWrite()
    {
        m_writeIsShared = false;
        if (!std::exchange(m_objectOfWrite, nullptr))
            return;
        // A write must not wait.
        for (unsigned index : std::exchange(m_indicesOfWaits, { })) {
            if (index < m_indexBehindLastWrite)
                m_block->at(index)->setIfHeld(Node::IfHeld::Exit);
        }
        // It is a store, a test of the butterfly, or what is left of a retest.
        Node* last = m_block->at(m_indexBehindLastWrite - 1);
        m_insertionSet.insertNode(m_indexBehindLastWrite, SpecNone, EndWrite, last->op() == Check || last->op() == CheckButterfly ? last->origin : last->origin.withInvalidExit());
    }

    InsertionSet m_insertionSet;
    Vector<std::optional<NewObjects>> m_newObjectsAtHead;
    HoldsOfStrips m_holds;
    NewObjects m_newObjects;
    // Null if it is not the last shared access.
    Node* m_lastTest { nullptr };
    bool m_hasPoint { false };
    bool m_accessHasPoint { false };
    BasicBlock* m_block { nullptr };
    unsigned m_index { 0 };
    Node* m_node { nullptr };
    Node* m_objectOfWrite { nullptr };
    const RegisteredStructureSet* m_structuresInWrite { nullptr };
    unsigned m_indexBehindLastWrite { 0 };
    // The tests of other arrays' butterflies since the write has begun.
    Vector<unsigned> m_indicesOfWaits;
    Node* m_unpublishedStorage { nullptr };
    bool m_writeIsShared { false };
    bool m_hasFailed { false };
};

} // namespace SharedHeap

static BitVector blocksWith(Graph& graph, NodeType op, NodeFlags orFlags = 0)
{
    BitVector blocks;
    for (BasicBlock* block : graph.blocksInNaturalOrder())
        blocks.set(block->index(), std::ranges::any_of(*block, [&](Node* node) { return node->op() == op || node->flags() & orFlags; }));
    return blocks;
}

BitVector blocksWithPoll(Graph& graph)
{
    BitVector blocks = blocksWith(graph, CheckTraps);
    if (graph.pollsInPrologue())
        blocks.set(0);
    return blocks;
}

bool pollsOnEveryPath(Graph& graph)
{
    auto refuse = [&](ASCIILiteral what, BasicBlock* block) {
        dataLogLnIf(Options::logDFGRefusalsForThreads(), "Refused for threads: ", what, " without a poll, in ", graph.m_codeBlock->inferredNameWithHash(), " at ", block->at(0)->origin.semantic);
        DFG_ASSERT(graph, block->terminal(), !ASSERT_ENABLED || !Options::validateSharedAccesses());
        return false;
    };

    BitVector endsPath = blocksWithPoll(graph);
    BitVector beginsStrip = blocksWith(graph, BeginStrip);
    BlockWorklist worklist;
    worklist.pushAll(graph.m_roots);
    while (BasicBlock* block = worklist.pop()) {
        if (beginsStrip.get(block->index()))
            return refuse("an entry"_s, block);
        if (endsPath.get(block->index()))
            continue;
        for (BasicBlock* successor : block->successors())
            worklist.push(successor);
    }

    // Takes away each block that no edge leads to any more. What stays lies in or behind a cycle.
    endsPath.merge(blocksWith(graph, StripGoesOn, NodeEndsOneOfFewTurns));
    Vector<unsigned> edgesTo(FillWith { }, graph.numBlocks(), 0);
    for (BasicBlock* block : graph.blocksInNaturalOrder()) {
        for (BasicBlock* successor : block->successors())
            edgesTo[successor->index()] += !endsPath.get(block->index());
    }
    Vector<BasicBlock*> unreached;
    for (BasicBlock* block : graph.blocksInNaturalOrder()) {
        if (!edgesTo[block->index()])
            unreached.append(block);
    }
    while (!unreached.isEmpty()) {
        BasicBlock* block = unreached.takeLast();
        for (BasicBlock* successor : block->successors()) {
            if (!endsPath.get(block->index()) && !--edgesTo[successor->index()])
                unreached.append(successor);
        }
    }
    size_t index = edgesTo.findIf([](unsigned edges) { return !!edges; });
    return index == notFound || refuse("a cycle"_s, graph.block(index));
}

bool performStripMining(Graph& graph)
{
    return runPhase<SharedHeap::StripMiningPhase>(graph);
}

bool tryLowerSharedAccesses(Graph& graph)
{
    return runPhase<SharedHeap::LoweringPhase>(graph) && !isRefusedForThreads(graph);
}

} // namespace JSC::DFG

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

#endif // ENABLE(DFG_JIT)
