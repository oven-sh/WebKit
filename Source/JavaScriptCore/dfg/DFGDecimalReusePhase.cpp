/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "DFGDecimalReusePhase.h"

#if ENABLE(DFG_JIT)

#include "DFGAbstractInterpreterInlines.h"
#include "DFGBlockSet.h"
#include "DFGCFAPhase.h"
#include "DFGClobberize.h"
#include "DFGDominators.h"
#include "DFGGraph.h"
#include "DFGInPlaceAbstractState.h"
#include "DFGInsertionSet.h"
#include "DFGLivenessAnalysisPhase.h"
#include "DFGMayExit.h"
#include "DFGNaturalLoops.h"
#include "DFGOSRAvailabilityAnalysisPhase.h"
#include "DFGPhase.h"
#include "DFGPhiChildren.h"
#include "JSCJSValueInlines.h"
#include <wtf/GraphNodeWorklist.h>

namespace JSC { namespace DFG {

// The object is whole after each write. So an exit, an exception and the end of the loop find what they would find otherwise.
class DecimalReusePhase : public Phase {
public:
    DecimalReusePhase(Graph& graph)
        : Phase(graph, "Decimal reuse"_s)
    {
    }

    bool run()
    {
        ASSERT(m_graph.m_form == SSA);
        ASSERT(m_graph.m_fixpointState == FixpointConverged);
        auto& loops = m_graph.ensureSSANaturalLoops();
        Vector<Site> sites;
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (unsigned index = 0; index < block->size(); ++index) {
                Node* node = block->at(index);
                if (node->op() == NewDecimal && !node->child3() && loops.innerMostLoopOf(block))
                    sites.append({ node, block, index });
                else if (node->op() == GetDecimalWord)
                    m_wordsOfObjects.add(node->child1().node(), Vector<Node*, 2>()).iterator->value.append(node);
            }
        }
        bool hasWork = false;
        for (unsigned i = loops.numLoops(); i--;)
            hasWork |= isWorthLookingAt(loops.loop(i), sites);
        if (!hasWork)
            return false;

        performGraphPackingAndLivenessAnalysis(m_graph);
        performCFA(m_graph);
        performOSRAvailabilityAnalysis(m_graph);
        m_phiChildren = PhiChildren(m_graph);
        m_graph.initializeNodeOwners();
        findLoadsOfSomethingElse();

        // An outer loop comes first: the object then outlasts the inner ones.
        for (BasicBlock* block : m_graph.blocksInPreOrder()) {
            if (auto* loop = loops.headerOf(block))
                findGroups(*loop, sites);
        }
        for (const Group& group : m_groups)
            giveSlot(group);
        return !m_groups.isEmpty();
    }

private:
    struct Site {
        Node* node;
        BasicBlock* block;
        unsigned index;
        unsigned indexOfNextExit { 0 };
        // It puts the object where the last one was put, before anything can look there.
        Node* store { nullptr };
        bool overwrites { false };
    };

    // They take turns in one object.
    struct Group {
        const SSANaturalLoop* loop;
        Vector<Site, 1> sites { };
        // What may be an object that they have made since the loop was entered.
        NodeSet names { };
        // From there on something else may have it.
        NodeSet losses { };
        BlockSet mayHaveObjectAtHead { };

        Node* store() const { return sites.first().store; }
        bool hasSite(Node* node) const { return node->op() == NewDecimal && sites.containsIf([&](const Site& site) { return site.node == node; }); }
    };

    bool isIn(const SSANaturalLoop& loop, BasicBlock* block) { return m_graph.m_ssaNaturalLoops->belongsTo(block, loop); }

    static void forNodesIn(const SSANaturalLoop& loop, NOESCAPE const Invocable<void(Node*)> auto& functor)
    {
        for (unsigned i = 0; i < loop.size(); ++i) {
            for (Node* node : *loop[i])
                functor(node);
        }
    }

    // Each site can take a walk over the loop.
    bool isWorthLookingAt(const SSANaturalLoop& loop, const Vector<Site>& sites)
    {
        uint64_t numberOfSites = std::ranges::count_if(sites, [&](const Site& site) { return isIn(loop, site.block); });
        uint64_t numberOfNodes = 0;
        for (unsigned i = 0; numberOfSites && i < loop.size(); ++i)
            numberOfNodes += loop[i]->size();
        return numberOfSites && numberOfSites * numberOfNodes <= 200000;
    }

    void findGroups(const SSANaturalLoop& loop, Vector<Site>& sites)
    {
        if (!isWorthLookingAt(loop, sites))
            return;
        m_loads.shrink(0);
        m_phisOfValues.clear();
        forNodesIn(loop, [&](Node* node) {
            if (node->op() == Upsilon && node->phi()->hasJSResult())
                m_phisOfValues.add(node->child1().node(), Vector<Node*, 1>()).iterator->value.append(node->phi());
            else if (isLoad(node) && !m_loadsOfSomethingElse.contains(node))
                m_loads.append(node);
        });

        Vector<Group> groups;
        for (Site site : sites) {
            if (!isIn(loop, site.block))
                continue;
            findStore(loop, site);
            NodeSet names = namesOf(site);
            size_t index = groups.findIf([&](const Group& group) {
                if (group.sites.first().node->structure() != site.node->structure() || !group.store() != !site.store)
                    return false;
                return site.store ? heapOf(site.store) == heapOf(group.store()) && baseOf(site.store) == baseOf(group.store()) : std::ranges::any_of(names, [&](Node* name) { return group.names.contains(name); });
            });
            if (index == notFound) {
                index = groups.size();
                groups.append({ &loop });
            }
            groups[index].sites.append(site);
            groups[index].names.addAll(names);
        }

        for (Group& group : groups) {
            findLosses(group);
            if (!findWhatOverwrites(group))
                continue;
            sites.removeAllMatching([&](const Site& site) { return group.hasSite(site.node); });
            m_groups.append(WTF::move(group));
        }
    }

    static bool isLoad(Node* node)
    {
        switch (node->op()) {
        case GetByOffset:
        case MultiGetByOffset:
        case GetClosureVar:
        case GetGlobalVar:
        case GetGlobalLexicalVariable:
            return true;
        default:
            return false;
        }
    }

    static Node* valueOfStore(Node* node)
    {
        switch (node->op()) {
        case PutByOffset:
            return node->child3().node();
        case PutClosureVar:
        case PutGlobalVariable:
            return node->child2().node();
        default:
            return nullptr;
        }
    }

    static Node* baseOf(Node* access) { return access->hasStorageAccessData() ? access->child2().node() : access->child1().node(); }

    static AbstractHeap heapOf(Node* store)
    {
        if (store->op() == PutByOffset)
            return AbstractHeap(NamedProperties, store->storageAccessData().identifierNumber);
        if (store->op() == PutClosureVar)
            return AbstractHeap(ScopeProperties, store->scopeOffset().offset());
        return AbstractHeap(Absolute, store->variablePointer());
    }

    bool reads(Node* node, AbstractHeap heap)
    {
        // Nothing else goes wrong if an embedder leaves out what these read.
        if (node->op() == CallDOM || node->op() == CallDOMGetter)
            return true;
        AbstractHeapOverlaps overlaps(heap);
        clobberize(m_graph, node, overlaps, NoOpClobberize(), NoOpClobberize());
        return overlaps.result();
    }

    bool isInvariant(const SSANaturalLoop& loop, Node* node)
    {
        while (node->op() == GetScope || node->op() == SkipScope)
            node = node->child1().node();
        if (!isIn(loop, node->owner))
            return true;

        // As the record that reduce() hands on: Phis that get nothing but each other, and one of them what the loop starts with.
        unsigned numberOfStarts = 0;
        GraphNodeWorklist<Node*> worklist;
        worklist.push(node);
        while (Node* phi = worklist.pop()) {
            if (phi->op() != Phi || !isIn(loop, phi->owner))
                return false;
            bool isStart = false;
            for (Node* upsilon : m_phiChildren.upsilonsOf(phi)) {
                if (isIn(loop, upsilon->owner))
                    worklist.push(upsilon->child1().node());
                else
                    isStart = true;
            }
            numberOfStarts += isStart;
        }
        return numberOfStarts == 1;
    }

    void findStore(const SSANaturalLoop& loop, Site& site)
    {
        unsigned index = site.index + 1;
        for (; index < site.block->size() && mayExit(m_graph, site.block->at(index)) == DoesNotExit; ++index) {
            Node* node = site.block->at(index);
            if (valueOfStore(node) != site.node || !isInvariant(loop, baseOf(node)))
                continue;
            if (std::none_of(site.block->begin() + site.index + 1, site.block->begin() + index, [&](Node* between) { return reads(between, heapOf(node)); }))
                site.store = node;
        }
        site.indexOfNextExit = index;
    }

    // Variables of other scopes have the same offsets. The code leaves if such a load answers a Decimal, before that can matter.
    void findLoadsOfSomethingElse()
    {
        InPlaceAbstractState state(m_graph);
        AbstractInterpreter<InPlaceAbstractState> interpreter(m_graph, state);
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            if (!block->cfaHasVisited || !m_graph.m_ssaNaturalLoops->innerMostLoopOf(block))
                continue;
            state.beginBasicBlock(block);
            Vector<Node*, 16> loads;
            for (unsigned index = 0; index < block->size(); ++index) {
                Node* node = block->at(index);
                interpreter.startExecuting();
                interpreter.executeEdges(node);
                loads.removeAllMatching([&](Node* load) { return !state.forNode(load).couldBeType(SpecObjectOther) && m_loadsOfSomethingElse.add(load).isNewEntry; });
                if (node->op() == NewDecimal || loads.size() == 16)
                    loads.shrink(0);
                if (!interpreter.executeEffects(index, node))
                    break;
                if (isLoad(node))
                    loads.append(node);
            }
            state.reset();
        }
    }

    NodeSet namesOf(const Site& site)
    {
        NodeSet names;
        Vector<Node*> worklist;
        auto add = [&](Node* name) {
            if (names.add(name).isNewEntry)
                worklist.append(name);
        };
        add(site.node);
        for (Node* load : m_loads) {
            if (site.store && reads(load, heapOf(site.store)))
                add(load);
        }
        while (!worklist.isEmpty()) {
            for (Node* phi : m_phisOfValues.get(worklist.takeLast()))
                add(phi);
        }
        return names;
    }

    bool mayKeepChildren(Node* node)
    {
        switch (node->op()) {
        case GetDecimalWord:
        case Upsilon:
        case MovHint:
        case ExitOK:
        case PutHint:
        case Check:
        case CheckVarargs:
        case AssertNotEmpty:
        case CheckNotEmpty:
        case CheckIsConstant:
        case CheckArray:
        case CheckJSCast:
        case CheckStructure:
        case Branch:
        case LogicalNot:
        case ToBoolean:
        case IsUndefinedOrNull:
        case IsObject:
        case TypeOf:
        case TypeOfIsObject:
        case TypeOfIsUndefined:
        case CompareEqPtr:
        case CompareStrictEq:
        case FilterCallLinkStatus:
        case FilterPutByStatus:
        case FilterGetByStatus:
            return false;
        case CompareEq:
            return clobbersHeap(m_graph, node);
        default:
            return true;
        }
    }

    void findLosses(Group& group)
    {
        forNodesIn(*group.loop, [&](Node* node) {
            if (group.sites.containsIf([&](const Site& site) { return site.store == node; }))
                return;
            bool isLoss = group.store() && !isLoad(node) && reads(node, heapOf(group.store()));
            if (mayKeepChildren(node))
                m_graph.doToChildren(node, [&](Edge edge) { isLoss |= group.names.contains(edge.node()); });
            if (isLoss)
                group.losses.add(node);
        });
    }

    bool findWhatOverwrites(Group& group)
    {
        auto mayHaveObjectAt = [&](BasicBlock* block, unsigned index) {
            while (index--) {
                if (group.losses.contains(block->at(index)))
                    return false;
                if (group.hasSite(block->at(index)))
                    return true;
            }
            return group.mayHaveObjectAtHead.contains(block);
        };
        Vector<BasicBlock*> worklist = group.sites.map([](const Site& site) { return site.block; });
        while (!worklist.isEmpty()) {
            BasicBlock* block = worklist.takeLast();
            if (!mayHaveObjectAt(block, block->size()))
                continue;
            for (BasicBlock* successor : block->successors()) {
                if (isIn(*group.loop, successor) && group.mayHaveObjectAtHead.add(successor))
                    worklist.append(successor);
            }
        }

        for (Site& site : group.sites) {
            site.overwrites = mayHaveObjectAt(site.block, site.index) && !hasOlderNameBehind(group, site);
            // It may have better luck in its own loop.
            if (!site.overwrites && m_graph.m_ssaNaturalLoops->innerMostLoopOf(site.block) != group.loop)
                return false;
        }
        return group.sites.containsIf([](const Site& site) { return site.overwrites; });
    }

    bool hasOlderNameBehind(const Group& group, const Site& site)
    {
        NodeSet newer;
        NodeSet assignedPhis;
        auto isOlder = [&](Node* node) { return group.names.contains(node) && !newer.contains(node); };

        LocalOSRAvailabilityCalculator calculator(m_graph);
        calculator.beginBlock(site.block);
        // An exit finds an older one in them, or in what it makes for them, if they are alive in the bytecode.
        Vector<Operand, 4> variables;
        NodeSet holders;
        bool variablesAreKnown = false;
        auto findVariables = [&] {
            holders.clear();
            auto leadsToOlder = [&](Availability value) { return value.hasNode() && (isOlder(value.node()) || holders.contains(value.node())); };
            for (bool changed = true; std::exchange(changed, false);) {
                for (auto& [location, value] : calculator.m_availability.m_heap)
                    changed |= leadsToOlder(value) && holders.add(location.base()).isNewEntry;
            }
            variables.shrink(0);
            auto& locals = calculator.m_availability.m_locals;
            for (size_t local = 0; local < locals.size(); ++local) {
                if (leadsToOlder(locals[local]))
                    variables.append(locals.operandForIndex(local));
            }
        };

        for (unsigned index = 0; index < site.block->size(); ++index) {
            Node* node = site.block->at(index);
            if (index >= site.indexOfNextExit && (!variablesAreKnown || !variables.isEmpty()) && mayExit(m_graph, node) != DoesNotExit) {
                if (!std::exchange(variablesAreKnown, true))
                    findVariables();
                if (variables.containsIf([&](Operand variable) { return m_graph.isLiveInBytecode(variable, node->origin.forExit); }))
                    return true;
            }
            calculator.executeNode(node);
            if (index < site.index)
                continue;
            // The phantoms of arguments take what is in variables.
            if (node->containsMovHint() ? variables.contains(node->unlinkedOperand()) : node->isPhantomAllocation() && !variables.isEmpty())
                variablesAreKnown = false;

            bool usesOlder = node->op() == Phi && isOlder(node) && !assignedPhis.contains(node);
            m_graph.doToChildren(node, [&](Edge edge) {
                usesOlder |= isOlder(edge.node());
                variablesAreKnown &= !holders.contains(edge.node());
            });
            if (usesOlder)
                return true;
            newer.add(node);
            if (node->op() == Upsilon)
                assignedPhis.add(node->phi());
        }

        bool isNeededByExit = false;
        for (BasicBlock* successor : site.block->successors())
            successor->ssa->availabilityAtHead.forEachAvailability([&](Availability availability) { isNeededByExit |= availability.hasNode() && isOlder(availability.node()); });
        return isNeededByExit || std::ranges::any_of(site.block->ssa->liveAtTail, [&](NodeFlowProjection live) {
            if (live.kind() == NodeFlowProjection::Primary)
                return isOlder(live.node());
            return group.names.contains(live.node()) && !assignedPhis.contains(live.node());
        });
    }

    // In registers, three sums in a loop would be slower than they are without this.
    void giveSlot(const Group& group)
    {
        unsigned slot = ++m_graph.m_numberOfReusedDecimals;
        InsertionSet insertionSet(m_graph);
        auto forget = [&](BasicBlock* block, unsigned index) {
            insertionSet.insertNode(index, SpecNone, ForgetReusedDecimal, block->at(index)->origin)->setSlotOfReusedDecimal(slot);
        };
        BlockSet exits;
        for (unsigned i = 0; i < group.loop->size(); ++i) {
            BasicBlock* block = group.loop->at(i);
            bool mayHaveObject = group.mayHaveObjectAtHead.contains(block);
            for (unsigned index = 0; index < block->size(); ++index) {
                Node* node = block->at(index);
                if (group.hasSite(node)) {
                    node->setSlotOfReusedDecimal(slot);
                    mayHaveObject = true;
                }
                if (!mayHaveObject)
                    continue;
                if (group.losses.contains(node)) {
                    forget(block, index);
                    mayHaveObject = false;
                }
                // The words are kept too, so that the next turn does not wait until they have lost their trailing zeros. Both come from one place.
                if (Node* low = index ? block->at(index - 1) : nullptr; low && isWordOf(group, low, 0) && isWordOf(group, node, 1) && areOnlyWordsAround(low, node)) {
                    low->setSlotOfReusedDecimal(slot);
                    node->setSlotOfReusedDecimal(slot);
                    node->child2() = Edge(low, KnownStorageUse);
                }
            }
            insertionSet.execute(block);

            for (BasicBlock* successor : block->successors()) {
                if (isIn(*group.loop, successor) || !exits.add(successor))
                    continue;
                forget(successor, 0);
                insertionSet.execute(successor);
            }
        }

        for (const Site& site : group.sites) {
            if (site.overwrites)
                site.node->setOverwritesReusedDecimal();
        }
    }

    static bool isWordOf(const Group& group, Node* node, unsigned word)
    {
        if (node->op() != GetDecimalWord || node->decimalWordIndex() != word)
            return false;
        Node* value = node->child1().node();
        return group.names.contains(value) && (!isLoad(value) || !value->child1() || baseOf(value) == baseOf(group.store()));
    }

    // Otherwise something could read one word with the trailing zeros and one without.
    bool areOnlyWordsAround(Node* low, Node* upper)
    {
        auto& dominators = m_graph.ensureSSADominators();
        return low->child1() == upper->child1().node() && std::ranges::none_of(m_wordsOfObjects.get(low->child1().node()), [&](Node* word) {
            return word != low && word != upper && (dominators.dominates(word->owner, low->owner) || dominators.dominates(low->owner, word->owner));
        });
    }

    PhiChildren m_phiChildren;
    HashMap<Node*, Vector<Node*, 2>> m_wordsOfObjects;
    Vector<Group> m_groups;
    NodeSet m_loadsOfSomethingElse;
    // Of the loop that is being looked at.
    Vector<Node*> m_loads;
    HashMap<Node*, Vector<Node*, 1>> m_phisOfValues;
};

bool performDecimalReuse(Graph& graph)
{
    return runPhase<DecimalReusePhase>(graph);
}

} } // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
