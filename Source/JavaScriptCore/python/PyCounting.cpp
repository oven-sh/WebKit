#include "config.h"
#include "PyReferences.h"

#if ENABLE(DFG_JIT)

#include "DFGClobberize.h"
#include "DFGCriticalEdgeBreakingPhase.h"
#include "DFGDominators.h"
#include "DFGInsertionSet.h"
#include "DFGMayExit.h"
#include "DFGPromotedHeapLocation.h"

namespace JSC::Py {

using namespace DFG;
using DFG::Node;
using I = Intrinsic;

static Counting countingOf(Node* node) { return node->pyData().payload; }

std::optional<Vector<PromotedLocationDescriptor>> referencesOf(Graph& graph, Node* allocation, Structure* structure)
{
    auto* type = PyType::of(structure);
    bool isGenerator = structure->typeInfo().type() == PyGeneratorType;
    TRY(isGenerator || (!type->tp_finalize && !type->native && !static_cast<const PyClassInfo*>(structure->classInfoForCells())->willDie));
    Vector<PromotedLocationDescriptor> result;
    if (structure->typeInfo().type() == PyInstanceType) {
        Runtime::PropertyOrder order;
        findOrder(structure, type, order);
        auto entries = structure->getPropertiesConcurrently();
        std::ranges::sort(entries, { }, [&](auto& entry) { return order.count ? std::ranges::find(order.offsets, entry.offset()) - order.offsets : entry.offset(); });
        return entries.map([&](auto& entry) { return PromotedLocationDescriptor(NamedPropertyPLoc, graph.identifiers().ensure(entry.key())); });
    }
    TRY_OR(return result, structure->typeInfo().type() != PyDictType);
    Vector<JSValue, 32> memory(allocation->pyFieldCount() + 2, [](int i) { return jsNumber(i - 2); });
    auto* sample = reinterpret_cast<JSCell*>(memory.begin());
    memory[0] = JSValue::decode(static_cast<uint64_t>(structure->typeInfoBlob()) << 32 | structure->id().bits());
    if (isTuple(sample))
        memory[2] = jsNumber(allocation->pyFieldCount() - 2);
    if (isGenerator)
        as<PyGenerator>(sample)->slotCount = allocation->pyFieldCount() - firstGeneratorSlot;
    if (sample->type() == PyCallableType)
        as<PyFunction>(sample)->methodFormIfMade.leak();
    forEachValueIn(sample, [&](JSValue index) { result.append({ InternalFieldObjectPLoc, index.asUInt32() }); }, true);
    return result;
}
bool hasToBeClosed(Graph& graph, Node* allocation)
{
    TRY(allocation->structure()->typeInfo().type() == PyGeneratorType);
    LinkedCode* linked = LinkedCode::of(graph.baselineCodeBlockFor(allocation->origin.semantic));
    PyBytes* yields = TRY_OR(return true, graph.m_vm.pythonRuntime->monitoringVersion || (linked->code->flags & CO_COROUTINE) ? nullptr : linked->yields.get());
    return std::ranges::any_of(spanReinterpretCast<const LinkedCode::Yield>(yields->span()).subspan(1), [](auto& yield) { return yield.isDelegating || !yield.closesSilently; });
}
bool finishes(Node* state) { return state->isInt32Constant() && state->asInt32() == PyGenerator::Finished; }
bool isAtom(Node* value) { return value->isConstant() ? !isCounting(value->asJSValue()) : !value->hasJSResult() || value->op() == ValueRep; }
void setCount(JSCell* cell, unsigned count) { isCounting(cell) ? void(lifeOf(cell) = CountsReferences | count * Life::one) : void(); }

static Node* insertIntrinsic(InsertionSet& insertionSet, unsigned index, NodeOrigin origin, I kind, uint64_t payload, Edge first = Edge(), Edge second = Edge())
{
    Node* node = insertionSet.insertNode(index, SpecNone, PyIntrinsic, origin, OpInfo(std::bit_cast<uint64_t>(NodeData { kind, payload })), OpInfo(SpecNone), first, second);
    return node->setResult(0), node;
}

static void stressExits(Graph& graph, BasicBlock* block)
{
    InsertionSet insertionSet(graph);
    for (unsigned i = 0; i < block->size(); ++i) {
        if (Node* node = block->at(i); mayExit(graph, node) == Exits && node->op() != InvalidationPoint && node->op() != LoopHint && node->origin.exitOK)
            insertIntrinsic(insertionSet, i, node->origin, I::ExitAtRandom, 0);
    }
    insertionSet.execute(block);
}

// A reference need not be counted before somebody looks. Until then the object does not die: what would release the last reference that it knows of exits, and exits catch up.
struct Sinking {
    using Counts = Vector<uint8_t>;
    struct Block {
        Counts possible, certain; // Releases to come.
        Vector<Node*> head, tail, phis, banned;
        unsigned start { 0 };
        bool isReached { false }, onlyExits { false };
    };

    bool looksAtCounts(Node* node)
    {
        if (node->op() != PyTry && node->op() != PyTryVarargs)
            return clobbersHeap(graph, node) || node->op() == CheckTierUpInLoop || node->op() == CheckTierUpAndOSREnter || node->op() == CheckTierUpAtReturn || (node->isPyIntrinsic(I::IsUnique) && !isSSA);
        using enum Operation;
        return readsAndWritesOf(node).second & ~Identities ? !std::ranges::contains(std::array { listExtend, listAppend, setAdd, dictReplace }, node->pyData().operation())
            : std::ranges::contains(std::array { buildSet, buildMap, buildString, collectKeywords }, node->pyData().operation());
    }
    bool needsAllCounts(Node* release) { return !countingOf(release).exits() || graph.hasExitSite(release, PyLastReference); }
    bool mayOwn(Node* owner, Node* value, unsigned depth = 0) { return depth < 4 && std::ranges::any_of(owners.get(value), [&](Node* next) { return next == owner || mayOwn(owner, next, depth + 1); }); }
    Node* inputOf(BasicBlock* predecessor, BasicBlock* block, Node* value)
    {
        TRY_OR(return value, value->op() == Phi && value->owner == block);
        for (;; predecessor = predecessor->predecessors[0]) {
            if (Node* input = inputs.get({ predecessor, value }))
                return input;
            TRY(predecessor->predecessors.size() == 1);
        }
    }
    unsigned indexOf(Node* value) { return indices.ensure(value, [&] { return values.append(value), values.size() - 1; }).iterator->value; }

    void survey(BasicBlock* block, Node* node)
    {
        auto owns = [&](Node* owner, Node* value) { owners.add(value, Vector<Node*, 2>()).iterator->value.append(owner); };
        switch (node->op()) {
        case Upsilon: return inputs.set({ block, node->phi() }, node->child1().node()), node->phi()->hasJSResult() ? void(indexOf(node->phi()) + indexOf(node->child1().node())) : void();
        case GetByOffset: return owns(node->child2().node(), node);
        case PutByOffset: return owns(node->child2().node(), node->child3().node());
        case MultiGetByOffset: case GetInternalField: case GetByVal: return owns(graph.child(node, 0).node(), node);
        case MultiPutByOffset: case PutInternalField: return owns(node->child1().node(), node->child2().node());
        case PutByVal: return owns(graph.child(node, 0).node(), graph.child(node, 2).node());
        case PyTry: case PyTryVarargs: case NewArray: case MaterializeNewObject: case MaterializeNewInternalFieldObject:
            return graph.doToChildren(node, [&](Edge edge) { node->op() == PyTry && borrowsResult(node) ? owns(edge.node(), node) : owns(node, edge.node()); });
        case ForceOSRExit: return void(blocks[block].onlyExits = true);
        case PyIntrinsic:
            if (node->isPyIntrinsic(I::Retain))
                retained.add(node->child1().node());
            if (node->isPyIntrinsic(I::Retain) || node->isPyIntrinsic(I::Release))
                indexOf(node->child1().node());
            return node->isPyIntrinsic(I::ListAppend) ? owns(node->child1().node(), node->child2().node()) : node->isPyIntrinsic(I::LastValue) ? owns(node->child1().node(), node) : void();
        default: return;
        }
    }
    void findPhis(BasicBlock* block)
    {
        for (unsigned i = 0; mayExit(graph, block->at(i)) == DoesNotExit && block->at(i)->op() != PyIntrinsic && block->at(i)->op() != Upsilon && !block->at(i)->isTerminal(); ++i) {
            if (Node* phi = block->at(i); phi->op() == Phi && phi->hasJSResult() && block->predecessors.size() > 1 && std::ranges::all_of(block->predecessors, [&](auto* predecessor) { return !!inputOf(predecessor, block, phi); }))
                blocks[block].phis.append(phi), blocks[block].start = i + 1;
        }
    }

    bool lookAhead(BasicBlock* block)
    {
        Counts possible(FillWith { }, values.size(), 0), certain;
        auto add = [](uint8_t& count, unsigned more) { count = std::min(count + more, 3U); };
        float usual = 0;
        for (BasicBlock* successor : block->successors())
            usual = blocks[successor].onlyExits ? usual : std::max(usual, successor->executionCount);
        for (BasicBlock* successor : block->successors()) {
            auto translate = [&](const Counts& counts) {
                Counts result = counts;
                for (Node* phi : blocks[successor].phis)
                    result[indexOf(phi)] = 0;
                for (Node* phi : blocks[successor].phis)
                    add(result[indexOf(inputOf(block, successor, phi))], counts[indexOf(phi)]);
                return result;
            };
            if (!isSSA || blocks[successor].onlyExits)
                continue;
            std::ranges::transform(possible, translate(blocks[successor].possible), possible.begin(), std::ranges::max);
            if (auto counts = translate(blocks[successor].certain); successor->executionCount == usual)
                certain.isEmpty() ? void(certain = counts) : void(std::ranges::transform(certain, counts, certain.begin(), std::ranges::min));
        }
        if (certain.isEmpty())
            certain.fill(0, values.size());
        for (unsigned i = block->size(); i-- > blocks[block].start;) {
            Node* node = block->at(i);
            bool releases = node->isPyIntrinsic(I::Release), staysForSure = releases && !retained.contains(node->child1().node()) && node->child1()->op() != Phi;
            if (releases ? staysForSure && needsAllCounts(node) : looksAtCounts(node))
                possible.fill(0), certain.fill(0);
            for (unsigned j = 0; staysForSure && countingOf(node).death == Counting::IsQuiet && j < values.size(); ++j)
                possible[j] && mayOwn(node->child1().node(), values[j]) ? void(possible[j] = certain[j] = 0) : void();
            if (unsigned index = releases || node->isPyIntrinsic(I::Retain) ? indexOf(node->child1().node()) : indices.get(node); releases)
                add(possible[index], 1), add(certain[index], countingOf(node).death == Counting::IsUnexpected && !countingOf(node).bit);
            else if (!node->isPyIntrinsic(I::Retain))
                possible[index] = certain[index] = 0;
            else if (!countingOf(node).bit)
                releasesAfter.set(node, possible[index]), possible[index] -= !!possible[index], certain[index] -= !!certain[index];
        }
        return (std::exchange(blocks[block].possible, possible) != possible) + (std::exchange(blocks[block].certain, certain) != certain);
    }

    bool mayBorrow(BasicBlock* predecessor, BasicBlock* block, Node* value)
    {
        Node* jump = predecessor->terminal();
        return jump->origin.exitOK && jump->origin.semantic == jump->origin.forExit && (!predecessor->executionCount || (blocks[block].certain[indexOf(value)] && !blocks[block].banned.contains(value))) && !graph.hasExitSite(jump, PyLastReference);
    }
    bool merge(BasicBlock* block)
    {
        auto& [possible, certain, head, tail, phis, banned, start, isReached, onlyExits] = blocks[block];
        bool isNew = !std::exchange(isReached, true);
        if (block->predecessors.size() == 1)
            return (std::exchange(head, blocks[block->predecessors[0]].tail) != head) | isNew;
        auto consider = [&](Node* value, ssize count) { std::ranges::count(head, value) < std::min<ssize>(count, possible[indexOf(value)]) && head.size() < maxPendingRetains ? head.append(value) : void(); };
        for (Node* phi : isNew ? phis.span() : phis.span().first(0))
            consider(phi, 1);
        for (BasicBlock* predecessor : block->predecessors) {
            for (Node* value : blocks[predecessor].tail)
                isNew && graph.m_ssaDominators->strictlyDominates(value->owner, block) ? consider(value, std::ranges::count(blocks[predecessor].tail, value)) : void();
        }
        size_t size = head.size();
        for (BasicBlock* predecessor : block->predecessors) {
            if (auto available = blocks[predecessor].tail; blocks[predecessor].isReached && (predecessor != block || !isNew))
                head.removeAllMatching([&](Node* value) { return !isAtom(inputOf(predecessor, block, value)) && !available.removeFirst(inputOf(predecessor, block, value)) && !mayBorrow(predecessor, block, value); });
        }
        return isNew || head.size() != size;
    }
    bool banUselessBorrowing(BasicBlock* block)
    {
        size_t size = blocks[block].banned.size();
        for (Node* value : blocks[block].head) {
            if (std::ranges::none_of(block->predecessors, [&](auto* predecessor) { return blocks[predecessor].tail.contains(inputOf(predecessor, block, value)); }))
                blocks[block].banned.appendIfNotContains(value);
        }
        return blocks[block].banned.size() != size;
    }

    void sink(BasicBlock* block, InsertionSet* insertionSet = nullptr)
    {
        std::array<Node*, maxPendingRetains> pending { };
        unsigned index = blocks[block].start;
        auto origin = [&] { return block->at(index)->op() == ExitOK ? block->at(index)->origin.withInvalidExit() : block->at(index)->origin; };
        Node* nothing = insertionSet ? insertionSet->insertConstant(index, origin(), None) : nullptr;
        auto hint = [&](Node*& slot, Node* value, unsigned at, bool exitOK = false) {
            if (slot = value; insertionSet)
                insertionSet->insertNode(at, SpecNone, value ? MovHint : ZombieHint, origin().takeValidExit(exitOK), OpInfo(Operand::tmp(&slot - pending.data())), Edge(value ?: nothing));
        };
        auto count = [&](I kind, Node* value, Node*& slot) {
            Counting counting = 0;
            if (counting.mayBeEmpty = true; insertionSet)
                insertIntrinsic(*insertionSet, index, origin(), kind, counting, Edge(value));
            if (hint(slot, kind == I::Borrow ? value : nullptr, index); insertionSet && origin().exitOK)
                insertionSet->insertNode(index, SpecNone, ExitOK, origin());
        };
        auto retainIf = [&](const auto& predicate) {
            for (Node*& slot : pending)
                slot && predicate(slot) ? count(I::Retain, slot, slot) : void();
        };
        for (Node* value : blocks[block].head)
            hint(*std::ranges::find(pending, nullptr), value, index, true);
        retainIf([&](Node* value) { return !blocks[block].onlyExits && std::ranges::count(pending, value) > blocks[block].possible[indexOf(value)]; });
        for (; !block->at(index)->isTerminal(); ++index) {
            Node* node = block->at(index);
            if (node->isPyIntrinsic(I::Retain)) {
                if (auto slot = std::ranges::find(pending, nullptr); slot != pending.end() && std::ranges::count(pending, node->child1().node()) < releasesAfter.get(node))
                    hint(*slot, node->child1().node(), index + 1), insertionSet ? node->remove(graph) : void();
            } else if (!node->isPyIntrinsic(I::Release))
                retainIf([&](Node*) { return looksAtCounts(node); });
            else if (auto slot = std::ranges::find(pending, node->child1().node()); slot == pending.end())
                retainIf([&](Node* value) { return needsAllCounts(node) || (countingOf(node).death == Counting::IsQuiet && mayOwn(node->child1().node(), value)); });
            else if (hint(*slot, nullptr, index + 1); insertionSet)
                cancelled.add(node);
        }
        blocks[block].tail = WTF::compactMap(pending, [](Node* value) { return value ? std::optional(value) : std::nullopt; });
        BasicBlock* next = block->numSuccessors() ? block->successor(0) : nullptr;
        TRY_VOID(insertionSet && (next ? next->predecessors.size() > 1 || !isSSA : !blocks[block].onlyExits));
        auto expected = (next ? blocks[next].head : Vector<Node*>()).map([&](Node* value) { return inputOf(block, next, value); });
        retainIf([&](Node* value) { return !expected.removeFirst(value); });
        for (Node* value : expected)
            isAtom(value) ? void() : count(I::Borrow, value, *std::ranges::find(pending, nullptr));
    }

    void run()
    {
        auto order = graph.blocksInPostOrder();
        auto untilStable = [&](auto&& all, const auto& function) {
            for (bool changed = true; std::exchange(changed, false);)
                std::ranges::for_each(all, [&](BasicBlock* block) { changed |= function(block); });
        };
        graph.initializeNodeOwners();
        for (BasicBlock* block : order)
            std::ranges::for_each(*block, [&](Node* node) { survey(block, node); });
        for (BasicBlock* block : order)
            findPhis(block), blocks[block].possible.fill(0, values.size()), blocks[block].certain.fill(0, values.size());
        untilStable(order, [&](BasicBlock* block) { return lookAhead(block) && isSSA; });
        for (bool changed = isSSA; std::exchange(changed, false);) {
            for (BasicBlock* block : order)
                blocks[block].head.clear(), blocks[block].tail.clear(), blocks[block].isReached = false;
            untilStable(order | std::views::reverse, [&](BasicBlock* block) { return merge(block) && (sink(block), true); });
            std::ranges::for_each(order, [&](BasicBlock* block) { changed |= banUselessBorrowing(block); });
        }
        InsertionSet insertionSet(graph);
        for (BasicBlock* block : order)
            sink(block, &insertionSet), insertionSet.execute(block);
    }

    Graph& graph;
    NodeSet& cancelled;
    bool isSSA { graph.m_form == SSA };
    IndexMap<BasicBlock*, Block> blocks { graph.numBlocks() };
    Vector<Node*> values { nullptr };
    NodeSet retained { };
    UncheckedKeyHashMap<Node*, unsigned> indices { }, releasesAfter { };
    UncheckedKeyHashMap<Node*, Vector<Node*, 2>> owners { };
    UncheckedKeyHashMap<std::pair<BasicBlock*, Node*>, Node*> inputs { };
};

static void announceReleases(Graph& graph, BasicBlock* block, const NodeSet& cancelled)
{
    InsertionSet insertionSet(graph);
    for (unsigned first = 0; first < block->size(); ++first) {
        if (Node* node = block->at(first); !node->isPyIntrinsic(I::Release) || !countingOf(node).exits() || cancelled.contains(node))
            continue;
        NodeOrigin origin = block->at(first)->origin;
        Edge nothing(insertionSet.insertConstant(first, origin, None));
        unsigned tmp = maxPendingRetains, index = first;
        for (; !block->at(index)->origin.exitOK; ++index) {
            Node* node = block->at(index);
            bool includesItself = node->isPyIntrinsic(I::Release) && countingOf(node).death == Counting::IsUnexpected;
            if (!node->isPyIntrinsic(I::Release) || (index == first && !includesItself))
                continue;
            auto announce = [&](Node* value) {
                insertionSet.insertNode(first, SpecNone, MovHint, origin, OpInfo(Operand::tmp(tmp)), Edge(value));
                insertionSet.insertNode(index + includesItself, SpecNone, ZombieHint, origin, OpInfo(Operand::tmp(tmp++)), nothing);
            };
            if (int32_t bit = countingOf(node).bit) {
                Node* condition = insertionSet.insertConstant(first, origin, jsNumber(bit));
                if (graph.m_form != SSA)
                    insertionSet.insertNode(index + includesItself, SpecNone, Phantom, origin, Edge(condition));
                announce(condition);
            }
            announce(node->child1().node());
        }
        RELEASE_ASSERT(tmp <= numberOfAdjustments);
        first = index;
    }
    insertionSet.execute(block);
}

bool placeCounting(Graph& graph)
{
    TRY(graph.isPython());
    NodeSet cancelled;
    if (graph.m_form == SSA)
        performCriticalEdgeBreaking(graph), graph.ensureSSADominators();
    if (Options::usePythonRetainSinking())
        Sinking { graph, cancelled }.run();
    for (BasicBlock* block : graph.blocksInNaturalOrder())
        announceReleases(graph, block, cancelled), Options::stressPythonExits() ? stressExits(graph, block) : void();
    for (Node* node : cancelled)
        countingOf(node).bit ? node->setOpInfo(OpInfo(std::bit_cast<uint64_t>(NodeData { I::Retain, countingOf(node) }))) : graph.m_form == SSA ? node->removeWithoutChecks() : node->setOpAndDefaultFlags(Phantom);
    return true;
}

} // namespace JSC::Py

#endif // ENABLE(DFG_JIT)
