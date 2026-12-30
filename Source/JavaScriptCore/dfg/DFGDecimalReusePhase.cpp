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
#include "DFGClobberSet.h"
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
#include <ranges>
#include <wtf/GraphNodeWorklist.h>

namespace JSC { namespace DFG {

#pragma clang attribute push(__attribute__((minsize)), apply_to = function)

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
                if (((node->op() == NewDecimal && !node->child3()) || holdsNewDecimals(node)) && loops.innerMostLoopOf(block))
                    sites.append({ node, block, index });
                else if (node->op() == GetDecimalWord)
                    m_wordsOfObjects.add(node->child1().node(), Vector<Node*>()).iterator->value.append(node);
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
        // It puts the object where the last one was put, before anything can look there: a store, or another site that holds the object.
        Node* store { nullptr };
        AbstractHeap heap { };
        // Behind a write to one of them the store may go elsewhere.
        Vector<AbstractHeap> heapsThatLeadToBase { };
        bool overwrites { false };

        bool isHeld() const { return store && store->op() == MaterializeNewObject; }
    };

    // They take turns in one object.
    struct Group {
        const SSANaturalLoop* loop;
        Vector<Site> sites { };
        // What may be an object that they have made since the loop was entered.
        NodeSet names { };
        // From there on something else may have it.
        NodeSet losses { };
        BlockSet mayHaveObjectAtHead { };
        // What finds the holder finds the object.
        size_t groupOfHolders { notFound };
        NodeSet namesOfHolders { };
        NodeSet namesThatLeadToObject { };
        bool isWorthIt { false };

        Node* store() const { return sites.first().store; }
        AbstractHeap heap() const { return sites.first().heap; }
        bool hasSite(Node* node) const { return mayBeSite(node) && sites.containsIf([&](const Site& site) { return site.node == node; }); }
    };

    static bool mayBeSite(Node* node) { return node->op() == NewDecimal || node->op() == MaterializeNewObject; }
    static RegisteredStructure structureOf(Node* site) { return site->op() == NewDecimal ? site->structure() : site->structureSet()[0]; }

    void forEachProperty(Node* holder, NOESCAPE const Invocable<void(AbstractHeap, Node*)> auto& functor)
    {
        auto& properties = holder->objectMaterializationData().m_properties;
        for (unsigned i = 0; i < properties.size(); ++i)
            functor(AbstractHeap(NamedProperties, properties[i].info()), m_graph.varArgChild(holder, i + 1).node());
    }

    bool holdsNewDecimals(Node* node, unsigned depthLeft = 1)
    {
        if (node->op() != MaterializeNewObject || node->structureSet().size() != 1 || node->mayBeObjectAtHand() || structureOf(node)->outOfLineCapacity() || hasIndexedProperties(structureOf(node)->indexingType()))
            return false;
        bool result = false;
        forEachProperty(node, [&](AbstractHeap, Node* value) { result |= value->op() == NewDecimal || (depthLeft && holdsNewDecimals(value, depthLeft - 1)); });
        return result;
    }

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
                m_phisOfValues.add(node->child1().node(), Vector<Node*>()).iterator->value.append(node->phi());
            else if (isLoad(node))
                m_loads.append(node);
        });

        // A holder comes ahead of what it holds.
        Vector<Group> groups;
        for (Site site : sites | std::views::reverse) {
            if (!isIn(loop, site.block))
                continue;
            findStore(loop, site, groups);
            if (!site.store && site.node->op() != NewDecimal)
                continue;
            NodeSet names = namesOf(site);
            size_t groupOfHolders = site.isHeld() ? groups.findIf([&](const Group& group) { return group.hasSite(site.store); }) : notFound;
            size_t index = groups.findIf([&](const Group& group) {
                if (structureOf(group.sites.first().node) != structureOf(site.node) || !group.store() != !site.store || group.groupOfHolders != groupOfHolders)
                    return false;
                return site.store ? site.heap == group.heap() && (site.isHeld() || baseOf(site.store) == baseOf(group.store())) : std::ranges::any_of(names, [&](Node* name) { return group.names.contains(name); });
            });
            if (index == notFound) {
                index = groups.size();
                groups.append({ &loop });
                groups.last().groupOfHolders = groupOfHolders;
            }
            groups[index].sites.append(site);
            groups[index].names.addAll(names);
        }

        for (Group& group : groups) {
            const Group* holders = group.groupOfHolders == notFound ? nullptr : &groups[group.groupOfHolders];
            group.namesThatLeadToObject = group.names;
            if (holders) {
                group.namesOfHolders = holders->names;
                group.namesThatLeadToObject.addAll(holders->namesThatLeadToObject);
                group.losses = holders->losses;
            }
            findLosses(group, holders);
            group.isWorthIt = findWhatOverwrites(group);
        }
        for (Group& group : groups) {
            if (!group.isWorthIt)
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

    static AbstractHeap heapOf(Node* access)
    {
        if (access->hasStorageAccessData())
            return AbstractHeap(NamedProperties, access->storageAccessData().identifierNumber);
        if (access->hasMultiGetByOffsetData())
            return AbstractHeap(NamedProperties, access->multiGetByOffsetData().identifierNumber);
        if (access->hasScopeOffset())
            return AbstractHeap(ScopeProperties, access->scopeOffset().offset());
        return AbstractHeap(Absolute, access->variablePointer());
    }

    bool reads(Node* node, AbstractHeap heap)
    {
        // Nothing else goes wrong if an embedder leaves out what these read.
        if (node->op() == CallDOM || node->op() == CallDOMGetter)
            return true;
        if (std::exchange(m_heapAskedAbout, heap) != heap) {
            m_setOfHeapAskedAbout = ClobberSet();
            m_setOfHeapAskedAbout.add(heap);
        }
        return readsOverlap(m_graph, node, m_setOfHeapAskedAbout);
    }

    bool mayBeOutOfDateAt(Node* load, BasicBlock* block, unsigned index)
    {
        BlockSet seen;
        Vector<std::pair<BasicBlock*, unsigned>> worklist { { block, index } };
        while (!worklist.isEmpty()) {
            auto [reached, end] = worklist.takeLast();
            for (; end && reached->at(end - 1) != load; --end) {
                if (writesOverlap(m_graph, reached->at(end - 1), heapOf(load)))
                    return true;
            }
            for (BasicBlock* predecessor : reached->predecessors) {
                if (!end && seen.add(predecessor))
                    worklist.append({ predecessor, predecessor->size() });
            }
        }
        return false;
    }

    bool hasInvariantBase(const SSANaturalLoop& loop, BasicBlock* block, unsigned index, Vector<AbstractHeap>& heapsRead)
    {
        // Nothing is hoisted out of a closure that is inlined.
        Node* node = baseOf(block->at(index));
        for (;; node = baseOf(node)) {
            if (!isIn(loop, node->owner))
                return true;
            if (node->op() == GetScope || node->op() == SkipScope)
                continue;
            if (!isLoad(node))
                break;
            if (heapsRead.size() == 4 || mayBeOutOfDateAt(node, block, index))
                return false;
            heapsRead.append(heapOf(node));
            if (!node->child1())
                return true;
        }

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

    void findStore(const SSANaturalLoop& loop, Site& site, const Vector<Group>& groups)
    {
        auto isReadOrLeftAheadOf = [&](unsigned index, AbstractHeap heap, const Vector<AbstractHeap>& heapsThatLeadToBase) {
            return std::any_of(site.block->begin() + site.index + 1, site.block->begin() + index, [&](Node* between) {
                return reads(between, heap) || heapsThatLeadToBase.containsIf([&](AbstractHeap other) { return writesOverlap(m_graph, between, other); });
            });
        };
        unsigned index = site.index + 1;
        for (; index < site.block->size(); ++index) {
            Node* node = site.block->at(index);
            // It throws nothing.
            if (node->op() != MaterializeNewObject && mayExit(m_graph, node) != DoesNotExit)
                break;
            if (Vector<AbstractHeap> heaps; valueOfStore(node) == site.node && hasInvariantBase(loop, site.block, index, heaps) && !isReadOrLeftAheadOf(index, heapOf(node), heaps)) {
                site.store = node;
                site.heap = heapOf(node);
                site.heapsThatLeadToBase = WTF::move(heaps);
            }
            size_t holders = groups.findIf([&](const Group& group) { return group.hasSite(node); });
            if (node->op() != MaterializeNewObject || holders == notFound)
                continue;
            while (holders != notFound && !isReadOrLeftAheadOf(index, groups[holders].heap(), groups[holders].sites.first().heapsThatLeadToBase))
                holders = groups[holders].groupOfHolders;
            forEachProperty(node, [&](AbstractHeap heap, Node* value) {
                if (value == site.node && holders == notFound) {
                    site.store = node;
                    site.heap = heap;
                }
            });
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
            Vector<Node*> loads;
            for (unsigned index = 0; index < block->size(); ++index) {
                Node* node = block->at(index);
                interpreter.startExecuting();
                interpreter.executeEdges(node);
                for (Node* load : loads) {
                    if (!state.forNode(load).couldBeType(SpecObjectOther))
                        m_loadsOfNoDecimal.add(load);
                    if (!state.forNode(load).couldBeType(SpecFinalObject))
                        m_loadsOfNoHolder.add(load);
                }
                if (mayBeSite(node) || loads.size() == 16)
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
            if (site.store && reads(load, site.heap) && !(site.node->op() == NewDecimal ? m_loadsOfNoDecimal : m_loadsOfNoHolder).contains(load))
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
        case CheckStructureOrEmpty:
        case GetByOffset:
        case MultiGetByOffset:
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
        case FilterInByStatus:
        case FilterCheckPrivateBrandStatus:
            return false;
        case CompareEq:
            return clobbersHeap(m_graph, node);
        default:
            return true;
        }
    }

    void findLosses(Group& group, const Group* holders)
    {
        forNodesIn(*group.loop, [&](Node* node) {
            bool isLoss = group.store() && !isLoad(node) && reads(node, group.heap());
            for (AbstractHeap heap : group.sites.first().heapsThatLeadToBase)
                isLoss |= writesOverlap(m_graph, node, heap);
            if (holders && holders->hasSite(node))
                forEachProperty(node, [&](AbstractHeap heap, Node* value) { isLoss |= heap != group.heap() && group.names.contains(value); });
            else if (mayKeepChildren(node) && !group.sites.containsIf([&](const Site& site) { return site.store == node; }))
                m_graph.doToChildren(node, [&](Edge edge) { isLoss |= group.names.contains(edge.node()); });
            if (isLoss)
                group.losses.add(node);
        });
    }

    bool findWhatOverwrites(Group& group)
    {
        auto mayHaveObjectAt = [&](BasicBlock* block, unsigned index) {
            while (index--) {
                // A site that keeps the last object has a new one.
                if (group.hasSite(block->at(index)))
                    return true;
                if (group.losses.contains(block->at(index)))
                    return false;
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
        auto isOlder = [&](Node* node) { return group.namesThatLeadToObject.contains(node) && !newer.contains(node); };

        LocalOSRAvailabilityCalculator calculator(m_graph);
        calculator.beginBlock(site.block);
        // An exit finds an older one in them, or in what it makes for them, if they are alive in the bytecode.
        Vector<Operand> variables;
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
            return group.namesThatLeadToObject.contains(live.node()) && !assignedPhis.contains(live.node());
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
                if (mayHaveObject && group.losses.contains(node)) {
                    forget(block, index);
                    mayHaveObject = false;
                }
                if (group.hasSite(node)) {
                    node->setSlotOfReusedDecimal(slot);
                    mayHaveObject = true;
                }
                if (!mayHaveObject)
                    continue;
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
        if (!group.names.contains(value))
            return false;
        return !isLoad(value) || !value->child1() || (group.sites.first().isHeld() ? group.namesOfHolders.contains(baseOf(value)) : baseOf(value) == baseOf(group.store()));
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
    AbstractHeap m_heapAskedAbout;
    ClobberSet m_setOfHeapAskedAbout;
    HashMap<Node*, Vector<Node*>> m_wordsOfObjects;
    Vector<Group> m_groups;
    NodeSet m_loadsOfNoDecimal;
    NodeSet m_loadsOfNoHolder;
    // Of the loop that is being looked at.
    Vector<Node*> m_loads;
    HashMap<Node*, Vector<Node*>> m_phisOfValues;
};

bool performDecimalReuse(Graph& graph)
{
    return runPhase<DecimalReusePhase>(graph);
}

#pragma clang attribute pop

} } // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
