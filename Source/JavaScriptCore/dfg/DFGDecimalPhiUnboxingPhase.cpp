/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "DFGDecimalPhiUnboxingPhase.h"

#if ENABLE(DFG_JIT)

#include "DFGBlockSet.h"
#include "DFGCFAPhase.h"
#include "DFGClobberize.h"
#include "DFGCombinedLiveness.h"
#include "DFGDominators.h"
#include "DFGGraph.h"
#include "DFGInsertionSet.h"
#include "DFGLivenessAnalysisPhase.h"
#include "DFGNaturalLoops.h"
#include "DFGOSRAvailabilityAnalysisPhase.h"
#include "DFGPhase.h"
#include "DecimalObject.h"
#include "JSCJSValueInlines.h"
#include "JSGenerator.h"
#include "JSGlobalObjectFunctions.h"
#include "ObjectConstructorInlines.h"
#include "StructureInlines.h"
#include <wtf/Bag.h>
#include <wtf/HashCountedSet.h>
#include <wtf/IndexMap.h>
#include <wtf/ScopedLambda.h>
#include <wtf/SegmentedVector.h>

namespace JSC { namespace DFG {

#pragma clang attribute push(__attribute__((minsize)), apply_to = function)

static unsigned sizeOfHead(BasicBlock* block)
{
    auto makesNoCode = [](Node* node) {
        return node->op() == Phi || node->op() == MovHint || node->op() == PutHint || node->isConstant() || (node->op() == Check && !node->child1());
    };
    unsigned size = 0;
    while (makesNoCode(block->at(size)) && !block->at(size)->origin.exitOK)
        ++size;
    return size;
}

static bool isUsualJoin(BasicBlock* block)
{
    return block->cfaStructureClobberStateAtHead == StructuresAreWatched && std::ranges::all_of(block->predecessors, [](BasicBlock* predecessor) {
        return predecessor->numSuccessors() == 1 && predecessor->cfaHasVisited && predecessor->cfaDidFinish;
    });
}

static bool turnOn(bool& flag, bool value) { return value && !std::exchange(flag, true); }

// Constant folding cuts a block off behind a check that is sure to fail. An Upsilon ahead of it would outlive its Phi.
static void moveAhead(std::span<Node*> nodes, NOESCAPE const ScopedLambda<bool(Node*)>& goesAhead)
{
    Vector<Node*> others;
    size_t size = 0;
    for (Node* node : nodes) {
        if (goesAhead(node))
            nodes[size++] = node;
        else
            others.append(node);
    }
    memcpySpan(nodes.subspan(size), others.span());
}

static void moveUpsilonsToEnd(BasicBlock* block)
{
    auto end = block->begin() + block->findTerminal().index;
    auto begin = end;
    while (begin != block->begin() && begin[-1]->op() != Phi)
        --begin;
    moveAhead({ begin, end }, [](Node* node) { return node->op() != Upsilon; });
}

// What one caller has passed to reduce() says nothing about the others.
static CodeOrigin siteOfCheckAt(Node* node)
{
    CodeOrigin origin = node->origin.semantic;
    while (origin.inlineCallFrame() && origin.inlineCallFrame()->isLoopAroundCallback)
        origin = origin.inlineCallFrame()->directCaller;
    return origin;
}

class PhiUnboxingPhase : public Phase {
protected:
    using Phase::Phase;
    using Escapes = Vector<std::pair<Node*, BasicBlock*>>;

    void analyze()
    {
        performGraphPackingAndLivenessAnalysis(m_graph);
        performCFA(m_graph);
        performOSRAvailabilityAnalysis(m_graph);
        m_liveness = CombinedLiveness(m_graph);
    }

    void insertCheck(InsertionSet& insertionSet, unsigned index, Node* place, Node* value, RegisteredStructure structure)
    {
        NodeOrigin origin = place->origin.withSemantic(siteOfCheckAt(place));
        insertionSet.insertNode(index, SpecNone, CheckNotEmpty, origin, Edge(value));
        insertionSet.insertNode(index, SpecNone, CheckStructure, origin, OpInfo(m_graph.addStructureSet(structure)), Edge(value, CellUse))->setIsCheckOfDecimalPhi();
    }

    // Allocation sinking turns the check into one that exits with BadCache.
    bool mayInsertCheckAt(Node* place)
    {
        auto hasExitedFor = [&](ExitKind kind) { return m_graph.hasExitSite(siteOfCheckAt(place), kind); };
        return place->origin.exitOK && !hasExitedFor(TDZFailure) && !hasExitedFor(BadDecimalStructure) && !hasExitedFor(BadType) && !hasExitedFor(BadCache);
    }

    // Where a way that has let a value escape meets one that has not, the value is as good as a Phi. With one, the second way hands the object over.
    bool insertPhisBehind(const Escapes& escapesInBlocks)
    {
        auto& dominators = m_graph.ensureSSADominators();
        auto& loops = m_graph.ensureSSANaturalLoops();
        Vector<Node*> values;
        HashMap<Node*, BlockList> escapes;
        for (auto [value, block] : escapesInBlocks) {
            if (!m_liveness.liveAtTail[block].contains(value))
                continue;
            // Allocations are not sunk into loops.
            for (auto* loop = loops.innerMostLoopOf(block); loop && !loops.belongsTo(m_owners.get(value), *loop); loop = loops.innerMostOuterLoop(*loop))
                block = dominators.idom(loop->header());
            auto result = escapes.add(value, BlockList());
            if (result.isNewEntry)
                values.append(value);
            result.iterator->value.append(block);
        }

        IndexMap<BasicBlock*, Vector<Node*>> phisOfBlocks(m_graph.numBlocks());
        IndexMap<BasicBlock*, Vector<Node*>> escapesOfBlocks(m_graph.numBlocks());
        for (Node* value : values) {
            // The phases that follow take longer with them.
            constexpr unsigned mostInsertedPhis = 100;
            unsigned room = mostInsertedPhis - m_valuesOfInsertedPhis.size();
            if (!room)
                break;
            BasicBlock* owner = m_owners.get(value);
            BlockList from;
            for (BasicBlock* block : escapes.find(value)->value) {
                if (std::ranges::any_of(from, [&](BasicBlock* other) { return dominators.dominates(other, block); }))
                    continue;
                from.removeAllMatching([&](BasicBlock* other) { return dominators.dominates(block, other); });
                from.append(block);
                if (from.size() > mostInsertedPhis)
                    break;
            }
            if (from.size() > mostInsertedPhis || from.first() == owner)
                continue;
            BlockList joins;
            dominators.forAllBlocksInPrunedIteratedDominanceFrontierOf(from, [&](BasicBlock* block) {
                if (block == owner || !m_liveness.liveAtHead[block].contains(value) || joins.size() > room)
                    return false;
                joins.append(block);
                return true;
            });
            auto hasNotEscapedBehind = [&](BasicBlock* block) {
                return std::ranges::none_of(from, [&](BasicBlock* escape) { return dominators.dominates(escape, block); });
            };
            auto mayHavePhi = [&](BasicBlock* join) {
                return isUsualJoin(join) && !loops.headerOf(join) && std::ranges::none_of(join->ssa->availabilityAtHead.m_heap, [&](auto& field) {
                    return field.value.hasNode() && field.value.node() == value && field.key.kind() != NamedPropertyPLoc && field.key.kind() != ClosureVarPLoc;
                });
            };
            if (joins.size() > room || !std::ranges::all_of(joins, mayHavePhi)
                || std::ranges::none_of(joins, [&](BasicBlock* join) { return std::ranges::any_of(join->predecessors, hasNotEscapedBehind); }))
                continue;
            for (BasicBlock* join : joins) {
                Node* phi = m_graph.addNode(value->prediction(), Phi, join->at(0)->origin.withInvalidExit());
                phi->setResult(NodeResultJS);
                phisOfBlocks[join].append(phi);
                m_valuesOfInsertedPhis.add(phi, value);
            }
            for (BasicBlock* block : from)
                escapesOfBlocks[block].append(value);
        }
        if (m_valuesOfInsertedPhis.isEmpty())
            return false;

        struct Name {
            Node* value;
            Node* node;
            bool hasEscaped;
            const Name* next;
        };
        SegmentedVector<Name> names;
        IndexMap<BasicBlock*, const Name*> namesAtTail(m_graph.numBlocks());
        InsertionSet insertionSet(m_graph);
        auto insertHints = [&](unsigned index, NodeOrigin origin, BasicBlock* join, Node* value, Node* name) {
            auto& locals = join->ssa->availabilityAtHead.m_locals;
            for (size_t local = 0; local < locals.size(); ++local) {
                if (locals[local].hasNode() && locals[local].node() == value)
                    insertionSet.insertNode(index, SpecNone, MovHint, origin.withInvalidExit(), OpInfo(locals.operandForIndex(local)), name->defaultEdge());
            }
            for (auto& [location, field] : join->ssa->availabilityAtHead.m_heap) {
                if (field.hasNode() && field.node() == value)
                    insertionSet.insert(index, location.createHint(m_graph, origin.withInvalidExit(), name));
            }
            if (origin.exitOK)
                insertionSet.insertNode(index, SpecNone, ExitOK, origin);
        };
        for (BasicBlock* block : m_graph.blocksInPreOrder()) {
            BasicBlock* dominator = dominators.idom(block);
            const Name* first = dominator ? namesAtTail[dominator] : nullptr;
            auto nameOf = [&](Node* value) {
                for (const Name* name = first; name; name = name->next) {
                    if (name->value == value)
                        return *name;
                }
                return Name { value, value, false, nullptr };
            };

            for (Node* phi : phisOfBlocks[block]) {
                Node* value = m_valuesOfInsertedPhis.get(phi);
                first = &names.alloc(Name { value, phi, false, first });
                insertionSet.insert(0, phi);
                insertHints(0, phi == phisOfBlocks[block].last() ? block->at(0)->origin : phi->origin, block, value, phi);
            }
            for (Node* node : *block) {
                if (!first)
                    break;
                m_graph.doToChildren(node, [&](Edge& edge) {
                    if (escapes.contains(edge.node()))
                        edge.setNode(nameOf(edge.node()).node);
                });
            }
            for (Node* value : escapesOfBlocks[block])
                first = &names.alloc(Name { value, nameOf(value).node, true, first });
            namesAtTail[block] = first;

            NodeAndIndex terminal = block->findTerminal();
            for (BasicBlock* join : block->successors()) {
                for (Node* phi : phisOfBlocks[join]) {
                    Name name = nameOf(m_valuesOfInsertedPhis.get(phi));
                    // If all ways had the variable in one node, that would be alive at the join.
                    if (name.hasEscaped)
                        insertHints(terminal.index, terminal.node->origin, join, name.value, insertionSet.insertNode(terminal.index, phi->prediction(), Identity, terminal.node->origin, Edge(name.node)));
                    insertionSet.insertNode(terminal.index, SpecNone, Upsilon, terminal.node->origin, OpInfo(phi), Edge(name.node));
                }
            }
            insertionSet.execute(block);
        }
        return true;
    }

    CombinedLiveness m_liveness;
    HashMap<Node*, BasicBlock*> m_owners;
    Escapes m_escapes;
    HashMap<Node*, Node*> m_valuesOfInsertedPhis;
};

// A Decimal has an identity. An object that nothing has seen, and that only the Phi can reach from now on, can as well be made later: the
// Upsilon hands it over. Any other object goes along with its words in a third Phi, which is empty where there is no object yet.
class DecimalPhiUnboxingPhase : public PhiUnboxingPhase {
public:
    DecimalPhiUnboxingPhase(Graph& graph)
        : PhiUnboxingPhase(graph, "Decimal Phi unboxing"_s)
    {
    }

    bool run()
    {
        ASSERT(m_graph.m_form == SSA);
        m_structure = structureOfNewDecimalThatLeavesItsBlock();
        if (!m_structure)
            return false;
        // What else has an object can then not change its structure.
        m_mayWatchStructure = m_structure->dfgMayWatch();
        bool changed = removePhisBehindTheirOnlyUpsilon();

        findCandidates();
        if (insertPhisBehindEscapes()) {
            changed = true;
            findCandidates();
        }
        do {
            findUses();
            choosePhis();
        } while (removeUnfitPhis());
        m_phis.removeAllMatching([&](Node* phi) { return !candidateFor(phi)->isChosen(); });
        if (m_phis.isEmpty())
            return changed;

        if (m_mayWatchStructure)
            m_graph.watch(m_structure.get());
        removeChecks();
        convertPhis();
        convertUpsilons();
        return true;
    }

private:
    struct Input {
        Node* upsilon;
        BasicBlock* block;
        bool hasPassedTest;
        bool structureIsProved { false };
        bool mayBeDecimal { false };
        bool isHandedOver { false };

        Node* value() const { return upsilon->child1().node(); }
    };

    struct Candidate {
        BasicBlock* block { nullptr };
        bool isCell { false };
        Vector<Input> inputs { };
        bool getsNewObject { false };
        bool hasWordsRead { false };
        bool hasWordsAtHand { false };
        bool hasKindChecked { false };
        bool isCheckedInEachTurn { false };
        bool isTested { false };
        bool mayHaveObject { false };

        bool isChosen() const { return getsNewObject && (hasWordsRead || hasWordsAtHand); }
    };

    void findCandidates()
    {
        analyze();

        m_phis.shrink(0);
        m_candidates.clear();
        m_allCandidates.clear();
        m_owners.clear();
        findPhis();
        findUpsilons();

        m_phisWithoutOtherValues.clear();
        for (Node* phi : m_phis)
            m_phisWithoutOtherValues.add(phi);
        forInputsUntilSettled([&](Candidate& candidate, Input& input) {
            if (speaksForItself(candidate, input))
                return false;
            if ((input.value()->prediction() & SpecObjectOther) && sharesItsProfile(input) && !hasExitedAt(candidate, input))
                return false;
            return m_phisWithoutOtherValues.remove(input.upsilon->phi());
        });
    }

    RegisteredStructure structureOfNewDecimalThatLeavesItsBlock()
    {
        RegisteredStructure result;
        m_graph.initializeNodeOwners();
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (Node* node : *block) {
                if (node->op() == Upsilon && node->child1()->op() == NewDecimal)
                    return node->child1()->structure();
                m_graph.doToChildren(node, [&](Edge edge) {
                    if (edge->op() == NewDecimal && edge->owner != block)
                        result = edge->structure();
                });
            }
        }
        return result;
    }

    // A branch that was found to end in an exit leaves these, once the blocks around it are merged.
    bool removePhisBehindTheirOnlyUpsilon()
    {
        HashCountedSet<Node*> upsilons;
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (Node* node : *block) {
                if (node->op() == Upsilon)
                    upsilons.add(node->phi());
            }
        }

        bool changed = false;
        m_graph.clearReplacements();
        for (BasicBlock* block : m_graph.blocksInPreOrder()) {
            HashMap<Node*, Node*> onlyUpsilons;
            for (Node* node : *block) {
                m_graph.performSubstitution(node);
                if (node->op() == Upsilon && upsilons.count(node->phi()) == 1 && (node->child1()->op() == NewDecimal || node->child1()->op() == Phi))
                    onlyUpsilons.add(node->phi(), node);
                else if (Node* upsilon = node->op() == Phi ? onlyUpsilons.get(node) : nullptr) {
                    node->replaceWith(m_graph, upsilon->child1().node());
                    upsilon->remove(m_graph);
                    changed = true;
                }
            }
        }
        return changed;
    }

    void findPhis()
    {
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            if (!isUsualJoin(block))
                continue;

            auto head = block->begin();
            auto endOfHead = head + sizeOfHead(block);
            for (auto& entry : block->ssa->valuesAtHead) {
                Node* phi = entry.node.node();
                if (entry.node.kind() != NodeFlowProjection::Shadow || std::find(head, endOfHead, phi) == endOfHead)
                    continue;
                if (!entry.value.isType(SpecObjectOther) && !(phi->prediction() & SpecObjectOther))
                    continue;
                m_phis.append(phi);
                m_candidates.add(phi, m_allCandidates.add(Candidate { block, entry.value.isType(SpecCellCheck) }));
            }
        }
    }

    Candidate* candidateFor(Node* node)
    {
        return m_candidates.get(node);
    }

    static SpeculatedType typesThatPass(Node* test, bool answer, Node* value)
    {
        if (test == value)
            return answer ? ~SpecOther : SpecFullTop;
        auto isAbout = [&](Edge edge, SpeculatedType ifTrue, SpeculatedType ifFalse) {
            return edge.node() != value ? SpecFullTop : answer ? ifTrue : ifFalse;
        };
        switch (test->op()) {
        case CompareEq:
        case CompareStrictEq:
            if (test->child1()->isUndefinedOrNullConstant())
                return isAbout(test->child2(), SpecFullTop, ~SpecOther);
            if (!test->child2()->isUndefinedOrNullConstant())
                return SpecFullTop;
            [[fallthrough]];
        case IsUndefinedOrNull:
        case TypeOfIsUndefined:
            return isAbout(test->child1(), SpecFullTop, ~SpecOther);
        case IsNumber:
            return isAbout(test->child1(), SpecFullTop, ~SpecFullNumber);
        case IsCellWithType:
            return isAbout(test->child1(), SpecFullTop, ~test->speculatedTypeForQuery().value_or(SpecNone));
        case TypeOfIsObject:
            return isAbout(test->child1(), SpecObject, SpecFullTop);
        default:
            return SpecFullTop;
        }
    }

    // As in start ?? zero, where the profile is also of what went the other way.
    static bool hasPassedTest(Node* value, BasicBlock* block)
    {
        // The call beside those that are inlined has the profile of all who have this function inlined.
        if (value->origin.semantic.inlineCallFrame() && block->predecessors.size() == 1) {
            Node* terminal = block->predecessors[0]->terminal();
            if (terminal->op() == Switch && terminal->switchData()->kind == SwitchCell && terminal->switchData()->fallThrough.block == block && block->isInBlock(value))
                return true;
        }
        SpeculatedType prediction = value->prediction();
        for (; block->predecessors.size() == 1 && block->predecessors[0]->terminal()->op() == Branch; block = block->predecessors[0]) {
            Node* branch = block->predecessors[0]->terminal();
            prediction &= typesThatPass(branch->child1().node(), branch->branchData()->taken.block == block, value);
        }
        return !(prediction & ~SpecObjectOther);
    }

    void findUpsilons()
    {
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (Node* node : *block) {
                if (node->op() == NewDecimal && node->structure() == m_structure)
                    m_owners.add(node, block);
                if (Candidate* candidate = node->op() == Upsilon ? candidateFor(node->phi()) : nullptr)
                    candidate->inputs.append({ node, block, hasPassedTest(node->child1().node(), block) });
            }
            for (auto& entry : block->ssa->valuesAtTail) {
                Candidate* candidate = entry.node.kind() == NodeFlowProjection::Shadow ? candidateFor(entry.node.node()) : nullptr;
                if (!candidate || candidate->inputs.isEmpty() || candidate->inputs.last().block != block)
                    continue;
                candidate->inputs.last().structureIsProved = entry.value.isType(SpecObjectOther) && entry.value.m_structure.onlyStructure() == m_structure;
                candidate->inputs.last().mayBeDecimal = entry.value.couldBeType(SpecObjectOther) && entry.value.m_structure.contains(m_structure);
            }
        }

        m_phis.removeAllMatching([&](Node* phi) {
            Candidate& candidate = *candidateFor(phi);
            bool hasOneForEachPredecessor = candidate.inputs.size() == candidate.block->predecessors.size() && std::ranges::all_of(candidate.block->predecessors, [&](BasicBlock* predecessor) {
                return candidate.inputs.containsIf([&](const Input& input) { return input.block == predecessor; });
            });
            if (hasOneForEachPredecessor && std::ranges::all_of(candidate.inputs, &Input::mayBeDecimal)) {
                m_owners.add(phi, candidate.block);
                return false;
            }
            m_candidates.remove(phi);
            return true;
        });
    }

    bool holdsOfDecimal(Node* check, StructureClobberState state)
    {
        switch (check->op()) {
        case AssertNotEmpty:
        case CheckNotEmpty:
            return true;
        case CheckJSCast:
            return check->classInfo() == DecimalObject::info();
        case CheckStructure:
            return m_mayWatchStructure && state == StructuresAreWatched && check->structureSet().onlyStructure() == m_structure;
        default:
            return false;
        }
    }

    // As in allocation sinking.
    bool letsEscape(Node* node, Edge edge)
    {
        switch (node->op()) {
        case GetDecimalWord:
        case MovHint:
        case PutHint:
        case FilterCallLinkStatus:
        case FilterGetByStatus:
        case FilterPutByStatus:
        case FilterInByStatus:
        case FilterDeleteByStatus:
        case FilterCheckPrivateBrandStatus:
        case FilterSetPrivateBrandStatus:
            return false;
        case Check:
        case CheckVarargs:
            return edge.willHaveCheck() && !alreadyChecked(edge.useKind(), SpecObject);
        default:
            return true;
        }
    }

    Node* asWritten(Node* value)
    {
        Node* original = m_valuesOfInsertedPhis.get(value);
        return original ? original : value;
    }

    bool isInEachTurn(BasicBlock* block, BasicBlock* head)
    {
        if (block == head)
            return true;
        auto& dominators = m_graph.ensureSSADominators();
        bool isLoop = false;
        for (BasicBlock* predecessor : head->predecessors) {
            if (!dominators.dominates(head, predecessor))
                continue;
            if (!dominators.dominates(block, predecessor))
                return false;
            isLoop = true;
        }
        return isLoop;
    }

    void findUses()
    {
        HashMap<Node*, BlockSet> escapedAtTail;
        Vector<std::pair<Node*, BasicBlock*>> worklist;
        auto escape = [&](Node* value, BasicBlock* block) {
            if (escapedAtTail.add(value, BlockSet()).iterator->value.add(block))
                worklist.append({ value, block });
        };

        m_checks.shrink(0);
        for (Node* phi : m_phis) {
            Candidate& candidate = *candidateFor(phi);
            candidate = { candidate.block, candidate.isCell, WTF::move(candidate.inputs) };
        }

        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            NodeSet goesIntoPhi;
            StructureClobberState state = block->cfaStructureClobberStateAtHead;
            for (Node* node : *block) {
                if (Candidate* candidate = holdsOfDecimal(node, state) ? candidateFor(node->child1().node()) : nullptr) {
                    if (node->op() == CheckStructure || node->op() == CheckJSCast) {
                        candidate->hasKindChecked = true;
                        if (Candidate* original = candidateFor(asWritten(node->child1().node())))
                            original->isCheckedInEachTurn |= isInEachTurn(block, original->block);
                    }
                    m_checks.append(node);
                    continue;
                }
                if (node->op() == InvalidationPoint)
                    state = StructuresAreWatched;
                else if (writesOverlap(m_graph, node, Watchpoint_fire))
                    state = StructuresAreClobbered;

                m_graph.doToChildren(node, [&](Edge edge) {
                    Node* value = edge.node();
                    if (!m_owners.contains(value))
                        return;
                    if (node->op() == Upsilon) {
                        if (!goesIntoPhi.add(value).isNewEntry || m_liveness.liveAtTail[block].contains(value))
                            escape(value, block);
                        return;
                    }
                    if (letsEscape(node, edge))
                        escape(value, block);
                    else if (Candidate* candidate = node->op() == GetDecimalWord ? candidateFor(value) : nullptr)
                        candidate->hasWordsRead = true;
                    if (Candidate* original = candidateFor(asWritten(value)))
                        original->isTested |= node->hasBooleanResult() || node->isBranch() || node->isSwitch() || node->op() == TypeOf;
                });
            }
        }

        m_escapes = worklist;
        while (!worklist.isEmpty()) {
            auto [value, block] = worklist.takeLast();
            for (BasicBlock* successor : block->successors()) {
                if (successor != m_owners.get(value) && m_liveness.liveAtHead[successor].contains(value))
                    escape(value, successor);
            }
        }

        for (Node* phi : m_phis) {
            for (Input& input : candidateFor(phi)->inputs) {
                auto iterator = escapedAtTail.find(input.value());
                input.isHandedOver = m_owners.contains(input.value()) && (iterator == escapedAtTail.end() || !iterator->value.contains(input.block));
            }
        }
    }

    // Until it answers false for all.
    void forInputsUntilSettled(NOESCAPE const Invocable<bool(Candidate&, Input&)> auto& functor)
    {
        for (bool changed = true; std::exchange(changed, false);) {
            for (Node* phi : m_phis) {
                Candidate& candidate = *candidateFor(phi);
                for (Input& input : candidate.inputs)
                    changed |= functor(candidate, input);
            }
        }
    }

    bool insertPhisBehindEscapes()
    {
        if (!m_mayWatchStructure)
            return false;
        findUses();
        forInputsUntilSettled([&](Candidate& candidate, Input& input) {
            Candidate* source = candidateFor(input.value());
            return turnOn(candidate.getsNewObject, source ? source->getsNewObject : m_owners.contains(input.value()));
        });
        m_escapes.removeAllMatching([&](auto& escape) {
            Candidate* candidate = candidateFor(escape.first);
            return candidate && !candidate->getsNewObject;
        });
        return insertPhisBehind(m_escapes);
    }

    void choosePhis()
    {
        forInputsUntilSettled([&](Candidate& candidate, Input& input) {
            if (!input.isHandedOver)
                return false;
            Candidate* source = candidateFor(input.value());
            if (!source)
                return turnOn(candidate.getsNewObject, true);
            bool changed = turnOn(candidate.getsNewObject, source->getsNewObject);
            changed |= turnOn(source->hasWordsRead, candidate.hasWordsRead);
            changed |= turnOn(source->hasKindChecked, candidate.hasKindChecked);
            return changed;
        });
        for (auto [phi, value] : m_valuesOfInsertedPhis) {
            if (Candidate* candidate = candidateFor(phi))
                candidate->hasWordsAtHand = hasWords(value);
        }
        forInputsUntilSettled([&](Candidate& candidate, Input& input) {
            Candidate* source = candidateFor(input.value());
            bool changed = source && turnOn(source->isCheckedInEachTurn, candidate.isCheckedInEachTurn && !candidate.isTested && isInEachTurn(input.block, source->block));
            changed |= turnOn(candidate.mayHaveObject, !input.isHandedOver || (source && source->mayHaveObject));
            return changed;
        });
    }

    bool hasWords(Node* value)
    {
        Candidate* candidate = candidateFor(value);
        return candidate ? candidate->isChosen() : m_owners.contains(value);
    }

    bool needsCheck(const Input& input) { return !input.structureIsProved && !hasWords(asWritten(input.value())); }

    bool resumesInlinedFunction(const Input& input)
    {
        InlineCallFrame* frame = input.upsilon->origin.forExit.inlineCallFrame();
        if (!frame || !isGeneratorOrAsyncFunctionBodyParseMode(frame->baselineCodeBlock->unlinkedCodeBlock()->parseMode()))
            return false;
        constexpr unsigned index = static_cast<unsigned>(JSGenerator::Argument::Value);
        if (index >= frame->m_argumentsWithFixup.size())
            return false;
        auto& argument = input.block->ssa->availabilityAtTail.m_locals.operand(virtualRegisterForArgumentIncludingThis(index) + frame->stackOffset);
        return argument.hasNode() && argument.node() == input.value();
    }

    // Its profile is of all that a variable ever holds, or that a function is resumed with.
    bool sharesItsProfile(const Input& input)
    {
        Node* value = input.value();
        if (value->op() == ExtractOSREntryLocal || m_phisWithoutOtherValues.contains(value) || resumesInlinedFunction(input))
            return true;
        UnlinkedCodeBlock* code = m_graph.m_codeBlock->unlinkedCodeBlock();
        return value->op() == GetStack
            && (m_graph.m_plan.mode() == JITCompilationMode::FTLForOSREntry || isGeneratorOrAsyncFunctionBodyParseMode(code->parseMode()) || code->codeType() == ModuleCode);
    }

    bool speaksForItself(const Candidate& candidate, const Input& input)
    {
        return input.structureIsProved || input.value()->prediction() == SpecObjectOther || (input.hasPassedTest && !hasExitedAt(candidate, input));
    }

    bool isExpectedForItsProfile(const Candidate& candidate, const Input& input)
    {
        SpeculatedType prediction = input.value()->prediction();
        if (input.upsilon->phi()->prediction() == SpecObjectOther || prediction == SpecObjectOther)
            return true;
        return (prediction & SpecObjectOther) && sharesItsProfile(input) && candidate.isCheckedInEachTurn && !candidate.isTested;
    }

    bool isExpectedForTests(const Candidate& candidate, const Input& input)
    {
        if (candidate.isTested)
            return false;
        Candidate* join = candidateFor(input.value());
        return input.hasPassedTest || (join && std::ranges::all_of(join->inputs, [&](const Input& inputOfJoin) { return speaksForItself(*join, inputOfJoin); }));
    }

    bool hasExitedAt(const Candidate& candidate, const Input& input)
    {
        auto hasExitedFor = [&](ExitKind kind) { return m_graph.hasExitSite(siteOfCheckAt(input.upsilon), kind); };
        return hasExitedFor(TDZFailure) || hasExitedFor(BadDecimalStructure) || (!candidate.isCell && hasExitedFor(BadType));
    }

    bool removeUnfitPhis()
    {
        // A compilation that leaves at its first wrong guess learns nothing of the next one.
        for (Node* phi : m_phis) {
            Candidate& candidate = *candidateFor(phi);
            for (Input& input : candidate.inputs) {
                if (!candidate.isChosen() || !needsCheck(input) || !hasExitedAt(candidate, input))
                    continue;
                CodeOrigin origin = siteOfCheckAt(input.upsilon);
                if (isExpectedForItsProfile(candidate, input))
                    m_wrongGuesses.appendIfNotContains(origin);
                else if (isExpectedForTests(candidate, input))
                    m_wrongGuessesBehindTests.appendIfNotContains(std::pair { m_graph.baselineCodeBlockFor(origin), origin.bytecodeIndex() });
            }
        }
        auto mayCheck = [&](const Candidate& candidate, const Input& input) {
            if (m_wrongGuesses.size() >= 2 || !input.upsilon->origin.exitOK || input.value()->op() == NewDecimal || hasExitedAt(candidate, input))
                return false;
            return isExpectedForItsProfile(candidate, input) || (m_wrongGuessesBehindTests.size() < 2 && isExpectedForTests(candidate, input));
        };
        auto isFit = [&](Candidate& candidate) {
            if (candidate.mayHaveObject && !m_mayWatchStructure)
                return false;
            return std::ranges::all_of(candidate.inputs, [&](const Input& input) {
                return !needsCheck(input) || (candidate.hasKindChecked && mayCheck(candidate, input));
            });
        };
        return m_phis.removeAllMatching([&](Node* phi) {
            Candidate& candidate = *candidateFor(phi);
            if (!candidate.isChosen() || isFit(candidate))
                return false;
            m_candidates.remove(phi);
            m_owners.remove(phi);
            return true;
        });
    }

    void removeChecks()
    {
        for (Node* check : m_checks) {
            if (candidateFor(check->child1().node())->isChosen())
                check->removeWithoutChecks();
        }
    }

    void convertPhis()
    {
        IndexMap<BasicBlock*, Vector<Node*>> phisOfBlocks(m_graph.numBlocks());
        for (Node* phi : m_phis)
            phisOfBlocks[candidateFor(phi)->block].append(phi);

        InsertionSet insertionSet(m_graph);
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            if (phisOfBlocks[block].isEmpty())
                continue;
            unsigned size = sizeOfHead(block);
            for (Node* phi : phisOfBlocks[block]) {
                auto newPhi = [&](SpeculatedType type, NodeFlags result) {
                    Node* node = insertionSet.insertNode(0, type, Phi, phi->origin);
                    node->setResult(result);
                    return node;
                };
                Node* low = newPhi(SpecOther, NodeResultStorage);
                Node* upper = newPhi(SpecOther, NodeResultStorage);
                phi->convertPhiToNewDecimal(m_structure, low, upper, candidateFor(phi)->mayHaveObject ? newPhi(SpecObjectOther | SpecEmpty, NodeResultJS) : nullptr);
            }
            moveAhead({ block->begin(), size }, [](Node* node) { return node->op() == Phi; });
            insertionSet.execute(block);
        }
    }

    void convertUpsilons()
    {
        HashMap<Node*, const Input*> upsilons;
        for (Node* phi : m_phis) {
            for (Input& input : candidateFor(phi)->inputs)
                upsilons.add(input.upsilon, &input);
        }

        InsertionSet insertionSet(m_graph);
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (unsigned index = 0; index < block->size(); ++index) {
                Node* node = block->at(index);
                auto iterator = upsilons.find(node);
                if (iterator == upsilons.end())
                    continue;

                Node* target = node->phi();
                Node* value = node->child1().node();
                bool isNew = hasWords(value);
                if (needsCheck(*iterator->value))
                    insertCheck(insertionSet, index + 1, node, value, m_structure);
                auto insertUpsilon = [&](Edge phi, Node* incoming) {
                    insertionSet.insertNode(index + 1, SpecNone, Upsilon, node->origin, OpInfo(phi.node()), Edge(incoming, phi.useKind()));
                };
                for (unsigned word = 0; word < 2; ++word)
                    insertUpsilon(target->children.child(word), isNew ? value->children.child(word).node() : insertionSet.insertNode(index + 1, SpecOther, GetDecimalWord, node->origin, OpInfo(word), Edge(value, KnownCellUse)));
                if (target->child3()) {
                    if (isNew && iterator->value->isHandedOver)
                        value = value->child3() ? value->child3().node() : insertionSet.insertConstant(index + 1, node->origin, JSValue());
                    insertUpsilon(target->child3(), value);
                }
                node->remove(m_graph);
            }
            if (insertionSet.execute(block))
                moveUpsilonsToEnd(block);
        }
    }

    RegisteredStructure m_structure;
    bool m_mayWatchStructure { false };
    Vector<Node*> m_checks;
    Vector<Node*> m_phis;
    Bag<Candidate> m_allCandidates;
    HashMap<Node*, Candidate*> m_candidates;
    NodeSet m_phisWithoutOtherValues;
    Vector<CodeOrigin> m_wrongGuesses;
    Vector<std::pair<CodeBlock*, BytecodeIndex>> m_wrongGuessesBehindTests;
};

// As above. An object that is at hand can be written to, which the Phis of its properties would miss. So it is let out in front of what may.
class DecimalHolderPhiUnboxingPhase : public PhiUnboxingPhase {
public:
    DecimalHolderPhiUnboxingPhase(Graph& graph)
        : PhiUnboxingPhase(graph, "Decimal holder Phi unboxing"_s)
    {
    }

    bool run()
    {
        ASSERT(m_graph.m_form == SSA);
        if (!m_graph.m_learnsFromExitSitesAlone)
            return false;
        findPredictions();
        bool changed = removePhisOfOneObject();
        changed |= writeOutCopies();
        if (!findHolders())
            return changed || m_someAreFilledByLoops;
        findCandidates();
        if (insertPhisBehindEscapes()) {
            changed = true;
            findCandidates();
        }
        do {
            findUses();
            choosePhis();
        } while (removeUnfitPhis());
        if (m_phis.isEmpty())
            return changed || m_someAreFilledByLoops;

        letOutObjectsAtHand();
        convertPhis();
        convertUpsilons();
        return true;
    }

private:
    struct Input {
        Node* upsilon;
        BasicBlock* block;
        AbstractValue valueAtTail { };
        bool isHandedOver { false };
        bool mayBeSeen { false };

        Node* value() const { return upsilon->child1().node(); }
    };

    struct Candidate {
        BasicBlock* block { nullptr };
        Vector<Input> inputs { };
        RegisteredStructure structure { };
        bool getsNewObject { false };
        bool hasPropertiesRead { false };
        bool hasStructureChecked { false };
        bool mayHaveObject { false };
        bool mayBeSeen { false };
        bool isNotAlwaysMade { false };
        Vector<Node*> phisOfProperties { };
    };

    static Node* baseOf(Node* access) { return access->op() == PutStructure ? access->child1().node() : access->child2().node(); }

    static bool isNewObject(Node* node) { return node->op() == NewObject && !node->mayBeObjectAtHand(); }

    JSGlobalObject* realmOfCopy(Node* node)
    {
        if (node->op() != Call && node->op() != DirectCall)
            return nullptr;
        JSFunction* function = m_graph.varArgChild(node, 0)->dynamicCastConstant<JSFunction*>();
        return function && function->isHostFunction() && function->nativeFunction() == toTagged(globalFuncCloneObject) ? function->realm() : nullptr;
    }

    void findPredictions()
    {
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (Node* node : *block) {
                if (node->op() == GetByOffset)
                    m_typesRead.add(node->storageAccessData().identifierNumber, SpecNone).iterator->value |= node->prediction();
            }
        }
    }

    Node* insertRead(InsertionSet& insertionSet, unsigned index, NodeOrigin origin, Node* object, StorageAccessData* property)
    {
        return insertionSet.insertNode(index, predictionFor(property), GetByOffset, origin, OpInfo(property), OpInfo(predictionFor(property)), Edge(object, KnownStorageUse), Edge(object, KnownCellUse));
    }

    static void insertWrite(InsertionSet& insertionSet, unsigned index, NodeOrigin origin, Node* object, StorageAccessData* property, Node* value)
    {
        insertionSet.insertNode(index, SpecNone, PutByOffset, origin, OpInfo(property), Edge(object, KnownStorageUse), Edge(object, KnownCellUse), Edge(value));
    }

    SpeculatedType predictionFor(StorageAccessData* property)
    {
        SpeculatedType types = m_typesRead.get(property->identifierNumber);
        return types ? types : SpecHeapTop;
    }

    // As the record that reduce() hands on.
    bool removePhisOfOneObject()
    {
        Vector<Node*> upsilons;
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (Node* node : *block) {
                if (node->op() == Upsilon)
                    upsilons.append(node);
            }
        }
        // The Phi itself where it gets several.
        HashMap<Node*, Node*> values;
        for (bool changed = true; std::exchange(changed, false);) {
            for (Node* upsilon : upsilons) {
                Node* value = upsilon->child1()->op() == Phi ? values.get(upsilon->child1().node()) : upsilon->child1().node();
                if (!value)
                    continue;
                auto result = values.add(upsilon->phi(), value);
                changed |= result.isNewEntry || (result.iterator->value != value && std::exchange(result.iterator->value, upsilon->phi()) != upsilon->phi());
            }
        }
        values.removeIf([&](auto& entry) { return !isNewObject(entry.value) && !realmOfCopy(entry.value); });
        if (values.isEmpty())
            return false;

        m_graph.clearReplacements();
        for (Node* upsilon : upsilons) {
            if (values.contains(upsilon->phi()))
                upsilon->remove(m_graph);
        }
        for (auto [phi, value] : values)
            phi->replaceWith(m_graph, value);
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (Node* node : *block)
                m_graph.performSubstitution(node);
        }
        return true;
    }

    // { ...totals, net: totals.net.add(price) }, where tryCreateObjectViaCloning() would succeed.
    bool writeOutCopies()
    {
        HashMap<Node*, RegisteredStructure> structures;
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (Node* node : *block) {
                JSGlobalObject* realm = node->op() == CheckStructure ? realmOfCopy(node->child1().node()) : nullptr;
                RegisteredStructure structure = realm ? node->structureSet().onlyStructure() : RegisteredStructure();
                if (structure && !propertiesOf(structure).isEmpty() && structure->canPerformFastPropertyEnumerationCommon() && checkStructureForClone(structure.get())
                    && structure->didTransition() && structure->realm() == realm && structure->storedPrototype() == realm->objectPrototype())
                    structures.add(node->child1().node(), structure);
            }
        }
        if (structures.isEmpty())
            return false;

        m_graph.clearReplacements();
        InsertionSet insertionSet(m_graph);
        bool changed = false;
        for (BasicBlock* block : m_graph.blocksInPreOrder()) {
            for (unsigned index = 0; index < block->size(); ++index) {
                Node* node = block->at(index);
                m_graph.performSubstitution(node);
                RegisteredStructure structure = structures.get(node);
                if (!structure || !mayInsertCheckAt(node))
                    continue;
                Node* source = m_graph.varArgChild(node, 1).node();
                if (source->prediction() != SpecFinalObject)
                    continue;
                insertCheck(insertionSet, index, node, source, structure);
                auto& properties = propertiesOf(structure);
                auto values = properties.map([&](StorageAccessData* property) { return insertRead(insertionSet, index, node->origin, source, property); });
                Node* copy = insertionSet.insertNode(index, SpecFinalObject, NewObject, node->origin, OpInfo(structure));
                node->origin.exitOK = false;
                for (size_t place = 0; place < properties.size(); ++place)
                    insertWrite(insertionSet, index, node->origin, copy, properties[place], values[place]);
                node->replaceWithWithoutChecks(copy);
            }
            changed |= insertionSet.execute(block);
        }
        return changed;
    }

    // What is put into a new object: a new Decimal, or such an object.
    bool findHolders()
    {
        Vector<Node*> upsilons;
        Vector<std::pair<Node*, BasicBlock*>> puts;
        Vector<std::pair<Node*, BasicBlock*>> putsToScopes;
        HashMap<Node*, Vector<Transition*>> transitions;
        NodeSet holdsOrIsNewDecimal;
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (Node* node : *block) {
                if (node->op() == NewDecimal)
                    holdsOrIsNewDecimal.add(node);
                else if (isNewObject(node))
                    m_owners.add(node, block);
                else if (node->op() == Upsilon)
                    upsilons.append(node);
                else if (node->op() == PutByOffset)
                    puts.append({ node, block });
                else if (node->op() == PutClosureVar && node->child1()->op() == CreateActivation)
                    putsToScopes.append({ node, block });
                else if (node->op() == PutStructure)
                    transitions.add(baseOf(node), Vector<Transition*>()).iterator->value.append(node->transition());
            }
        }
        if (holdsOrIsNewDecimal.isEmpty() || (m_owners.isEmpty() && putsToScopes.isEmpty()))
            return false;

        for (bool changed = true; std::exchange(changed, false);) {
            for (Node* upsilon : upsilons)
                changed |= holdsOrIsNewDecimal.contains(upsilon->child1().node()) && holdsOrIsNewDecimal.add(upsilon->phi()).isNewEntry;
            for (auto [put, block] : puts)
                changed |= holdsOrIsNewDecimal.contains(put->child3().node()) && (m_owners.contains(baseOf(put)) || baseOf(put)->op() == Phi) && holdsOrIsNewDecimal.add(baseOf(put)).isNewEntry;
        }
        m_holders = WTF::move(holdsOrIsNewDecimal);
        m_holders.removeIf([](Node* node) { return node->op() == NewDecimal; });

        auto& loops = m_graph.ensureSSANaturalLoops();
        auto noteWhetherLoopFills = [&](BasicBlock* owner, BasicBlock* block, Node* value) {
            auto* loop = owner && (value->op() == NewDecimal || (value->op() == NewObject && m_holders.contains(value))) ? loops.innerMostLoopOf(block) : nullptr;
            m_someAreFilledByLoops |= loop && !loops.belongsTo(owner, *loop);
        };
        for (auto [put, block] : puts)
            noteWhetherLoopFills(m_owners.get(baseOf(put)), block, put->child3().node());
        m_graph.initializeNodeOwners();
        for (auto [put, block] : putsToScopes)
            noteWhetherLoopFills(put->child1()->owner, block, put->child2().node());

        for (Node* object : m_owners.keys()) {
            RegisteredStructure structure = object->structure();
            auto steps = transitions.get(object);
            while (!steps.isEmpty()) {
                size_t index = steps.findIf([&](Transition* step) { return step->previous == structure; });
                if (index == notFound)
                    break;
                structure = steps[index]->next;
                steps.removeAt(index);
            }
            if (steps.isEmpty())
                m_lastStructures.add(object, structure);
        }
        return !m_holders.isEmpty() && !m_owners.isEmpty();
    }

    Candidate* candidateFor(Node* node)
    {
        return m_candidates.get(node);
    }

    const Vector<StorageAccessData*>& propertiesOf(RegisteredStructure structure)
    {
        return m_properties.ensure(structure.get(), [&] {
            constexpr size_t mostProperties = 8;
            Vector<StorageAccessData*> properties;
            if (structure->classInfoForCells() != JSFinalObject::info() || structure->isDictionary() || structure->hasPolyProto() || structure->outOfLineCapacity() || hasIndexedProperties(structure->indexingType()) || structure->hasAnyKindOfGetterSetterProperties())
                return properties;
            for (const PropertyTableEntry& entry : structure->getPropertiesConcurrently()) {
                StorageAccessData* data = m_graph.m_storageAccessData.add();
                data->offset = entry.offset();
                data->identifierNumber = m_graph.identifiers().ensure(entry.key());
                properties.append(data);
            }
            if (properties.size() > mostProperties)
                properties.clear();
            return properties;
        }).iterator->value;
    }

    void findCandidates()
    {
        analyze();
        for (Node* phi : m_phis)
            m_owners.remove(phi);
        m_phis.shrink(0);
        m_candidates.clear();
        m_allCandidates.clear();

        // Each is asked about at each node.
        constexpr size_t mostPhis = 48;
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            if (!isUsualJoin(block))
                continue;
            for (unsigned index = sizeOfHead(block); index-- && m_phis.size() < mostPhis;) {
                Node* phi = block->at(index);
                if (phi->op() != Phi || !m_holders.contains(phi) || !phi->hasJSResult())
                    continue;
                m_phis.append(phi);
                m_candidates.add(phi, m_allCandidates.add(Candidate { block }));
            }
        }
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            // The properties are read there.
            for (unsigned index = block->size(); index-- && !writesOverlap(m_graph, block->at(index), NamedProperties) && !writesOverlap(m_graph, block->at(index), JSCell_structureID);) {
                Node* node = block->at(index);
                if (Candidate* candidate = node->op() == Upsilon ? candidateFor(node->phi()) : nullptr)
                    candidate->inputs.append({ node, block });
            }
            for (auto& entry : block->ssa->valuesAtTail) {
                Candidate* candidate = entry.node.kind() == NodeFlowProjection::Shadow ? candidateFor(entry.node.node()) : nullptr;
                if (candidate && !candidate->inputs.isEmpty() && candidate->inputs.last().block == block)
                    candidate->inputs.last().valueAtTail = entry.value;
            }
        }

        for (bool goesByHoldersAlone : { true, false }) {
            forInputsUntilSettled([&](Candidate& candidate, Input& input) {
                if (candidate.structure || (goesByHoldersAlone && !m_holders.contains(input.value())))
                    return false;
                Candidate* source = candidateFor(input.value());
                candidate.structure = source ? source->structure : m_lastStructures.get(input.value());
                return !!candidate.structure;
            });
        }
        m_phis.removeAllMatching([&](Node* phi) {
            Candidate& candidate = *candidateFor(phi);
            bool hasOneForEachPredecessor = candidate.inputs.size() == candidate.block->predecessors.size() && std::ranges::all_of(candidate.block->predecessors, [&](BasicBlock* predecessor) {
                return candidate.inputs.containsIf([&](const Input& input) { return input.block == predecessor; });
            });
            if (hasOneForEachPredecessor && candidate.structure && !propertiesOf(candidate.structure).isEmpty() && std::ranges::all_of(candidate.inputs, [&](const Input& input) { return mayFit(candidate, input); })) {
                m_owners.add(phi, candidate.block);
                return false;
            }
            m_candidates.remove(phi);
            return true;
        });
    }

    bool mayFit(const Candidate& candidate, const Input& input)
    {
        if (Candidate* source = candidateFor(input.value()); source && source->structure != candidate.structure)
            return false;
        return input.valueAtTail.couldBeType(SpecFinalObject) && input.valueAtTail.m_structure.contains(candidate.structure);
    }

    // As in allocation sinking, or more often.
    bool letsEscape(Node* node, Edge edge)
    {
        switch (node->op()) {
        case GetByOffset:
        case MovHint:
        case PutHint:
        case AssertNotEmpty:
        case CheckNotEmpty:
        case FilterCallLinkStatus:
        case FilterGetByStatus:
        case FilterPutByStatus:
        case FilterInByStatus:
        case FilterDeleteByStatus:
        case FilterCheckPrivateBrandStatus:
        case FilterSetPrivateBrandStatus:
            return false;
        case CheckStructure:
        case CheckStructureOrEmpty: {
            Candidate* candidate = candidateFor(edge.node());
            return candidate && !node->structureSet().contains(candidate->structure);
        }
        case PutByOffset:
            if (node->child3() == edge.node())
                return true;
            [[fallthrough]];
        case PutStructure: {
            Candidate* candidate = candidateFor(edge.node());
            return candidate && (candidate->mayHaveObject || node->op() == PutStructure);
        }
        case Check:
        case CheckVarargs:
            return edge.willHaveCheck() && !alreadyChecked(edge.useKind(), SpecFinalObject);
        default:
            return true;
        }
    }

    bool mayWriteTo(Node* phi, Node* node)
    {
        return writesOverlap(m_graph, node, JSCell_structureID) || std::ranges::any_of(propertiesOf(candidateFor(phi)->structure), [&](StorageAccessData* property) {
            return writesOverlap(m_graph, node, AbstractHeap(NamedProperties, property->identifierNumber));
        });
    }

    void findUses()
    {
        for (Node* phi : m_phis) {
            Candidate& candidate = *candidateFor(phi);
            candidate = { candidate.block, WTF::move(candidate.inputs), candidate.structure };
        }
        m_writes.clear();
        do {
            m_hasNewFacts = false;
            findEscapes();
            forInputsUntilSettled([&](Candidate& candidate, Input& input) {
                Candidate* source = candidateFor(input.value());
                bool changed = turnOn(candidate.mayHaveObject, !input.isHandedOver || (source && source->mayHaveObject));
                changed |= turnOn(candidate.mayBeSeen, input.mayBeSeen || (source && source->mayBeSeen));
                m_hasNewFacts |= changed;
                return changed;
            });
            findWrites();
        } while (m_hasNewFacts);
    }

    void findEscapes()
    {
        HashMap<Node*, BlockSet> escapedAtTail;
        Vector<std::pair<Node*, BasicBlock*>> worklist;
        auto escape = [&](Node* value, BasicBlock* block) {
            if (escapedAtTail.add(value, BlockSet()).iterator->value.add(block))
                worklist.append({ value, block });
        };

        m_checks.shrink(0);
        m_escapesAtNodes.clear();
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            NodeSet goesIntoPhi;
            for (Node* node : *block) {
                for (Node* phi : m_writes.get(node))
                    escape(phi, block);
                m_graph.doToChildren(node, [&](Edge edge) {
                    Node* value = edge.node();
                    if (!m_owners.contains(value))
                        return;
                    if (node->op() == Upsilon) {
                        // As the argument of reduce() that the fold begins with.
                        bool isLeftToExits = !candidateFor(value) && !block->ssa->liveAtTail.contains(NodeFlowProjection(value));
                        if (!goesIntoPhi.add(value).isNewEntry || (!isLeftToExits && m_liveness.liveAtTail[block].contains(value)) || !candidateFor(node->phi()))
                            escape(value, block);
                        return;
                    }
                    if (letsEscape(node, edge)) {
                        escape(value, block);
                        m_escapesAtNodes.add(node, Vector<Node*>()).iterator->value.appendIfNotContains(value);
                        return;
                    }
                    Candidate* candidate = candidateFor(value);
                    if (!candidate)
                        return;
                    if (node->op() == AssertNotEmpty || node->op() == CheckNotEmpty)
                        m_checks.append(node);
                    candidate->hasPropertiesRead |= node->op() == GetByOffset;
                    candidate->hasStructureChecked |= node->op() == CheckStructure && node->structureSet().size() == 1;
                });
            }
        }

        m_escapes = worklist;
        m_escapedAtHead.clear();
        while (!worklist.isEmpty()) {
            auto [value, block] = worklist.takeLast();
            for (BasicBlock* successor : block->successors()) {
                if (successor == m_owners.get(value) || !m_liveness.liveAtHead[successor].contains(value))
                    continue;
                m_escapedAtHead.add(value, BlockSet()).iterator->value.add(successor);
                escape(value, successor);
            }
        }

        for (Node* phi : m_phis) {
            for (Input& input : candidateFor(phi)->inputs) {
                auto iterator = escapedAtTail.find(input.value());
                bool fits = candidateFor(input.value()) || m_lastStructures.get(input.value()) == candidateFor(phi)->structure;
                input.mayBeSeen = !m_owners.contains(input.value()) || (iterator != escapedAtTail.end() && iterator->value.contains(input.block));
                input.isHandedOver = fits && !input.mayBeSeen && !m_liveness.liveAtTail[input.block].contains(input.value());
            }
        }

        auto& loops = m_graph.ensureSSANaturalLoops();
        for (Node* phi : m_phis) {
            Candidate& candidate = *candidateFor(phi);
            auto* loop = loops.innerMostLoopOf(candidate.block);
            auto escaped = escapedAtTail.find(phi);
            candidate.isNotAlwaysMade = false;
            for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
                if ((block != candidate.block && !m_liveness.liveAtHead[block].contains(phi)) || (loop && !loops.belongsTo(block, *loop)) || (escaped != escapedAtTail.end() && escaped->value.contains(block)))
                    continue;
                candidate.isNotAlwaysMade |= block->cfaDidFinish && (block->numSuccessors() ? !m_liveness.liveAtTail[block].contains(phi) : block->terminal()->op() == Return);
            }
        }
    }

    void findWrites()
    {
        Vector<Node*> phisWithObjects;
        for (Node* phi : m_phis) {
            if (candidateFor(phi)->mayBeSeen)
                phisWithObjects.append(phi);
        }
        if (phisWithObjects.isEmpty())
            return;

        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            NodeSet writesToNewObjects;
            NodeSet escapedHere;
            for (Node* node : *block) {
                escapedHere.addAll(m_escapesAtNodes.get(node));
                escapedHere.addAll(m_writes.get(node));
                if (node->op() != PutByOffset && node->op() != PutStructure)
                    continue;
                Node* base = baseOf(node);
                auto atHead = m_escapedAtHead.find(base);
                if (m_owners.contains(base) && !escapedHere.contains(base) && (atHead == m_escapedAtHead.end() || !atHead->value.contains(block)))
                    writesToNewObjects.add(node);
            }

            NodeSet alive;
            for (NodeFlowProjection live : block->ssa->liveAtTail) {
                if (live.kind() == NodeFlowProjection::Primary && phisWithObjects.contains(live.node()))
                    alive.add(live.node());
            }
            for (unsigned index = block->size(); index--;) {
                Node* node = block->at(index);
                if (node->op() != MovHint && node->op() != PutHint) {
                    m_graph.doToChildren(node, [&](Edge edge) {
                        if (phisWithObjects.contains(edge.node()))
                            alive.add(edge.node());
                    });
                }
                if (writesToNewObjects.contains(node))
                    continue;
                for (Node* phi : phisWithObjects) {
                    if (alive.contains(phi) && mayWriteTo(phi, node))
                        m_hasNewFacts |= m_writes.add(node, Vector<Node*>()).iterator->value.appendIfNotContains(phi);
                }
            }
        }
    }

    void forInputsUntilSettled(NOESCAPE const Invocable<bool(Candidate&, Input&)> auto& functor)
    {
        for (bool changed = true; std::exchange(changed, false);) {
            for (Node* phi : m_phis) {
                Candidate& candidate = *candidateFor(phi);
                for (Input& input : candidate.inputs)
                    changed |= functor(candidate, input);
            }
        }
    }

    bool insertPhisBehindEscapes()
    {
        findUses();
        m_escapes.removeAllMatching([&](auto& escape) {
            if (candidateFor(escape.first))
                return false;
            RegisteredStructure structure = m_holders.contains(escape.first) ? m_lastStructures.get(escape.first) : RegisteredStructure();
            return !structure || propertiesOf(structure).isEmpty();
        });
        if (!insertPhisBehind(m_escapes))
            return false;
        m_holders.addAll(m_valuesOfInsertedPhis.keys());
        return true;
    }

    void choosePhis()
    {
        forInputsUntilSettled([&](Candidate& candidate, Input& input) {
            if (!input.isHandedOver)
                return false;
            Candidate* source = candidateFor(input.value());
            if (!source)
                return turnOn(candidate.getsNewObject, true);
            bool changed = turnOn(candidate.getsNewObject, source->getsNewObject);
            changed |= turnOn(source->hasPropertiesRead, candidate.hasPropertiesRead);
            changed |= turnOn(source->hasStructureChecked, candidate.hasStructureChecked);
            return changed;
        });
    }

    bool needsCheck(const Candidate& candidate, const Input& input)
    {
        if (candidateFor(input.value()) && input.isHandedOver)
            return false;
        return !input.valueAtTail.isType(SpecFinalObject) || input.valueAtTail.m_structure.onlyStructure() != candidate.structure;
    }

    bool removeUnfitPhis()
    {
        auto mayCheck = [&](Node* phi, const Candidate& candidate, const Input& input) {
            if (!mayInsertCheckAt(input.upsilon))
                return false;
            return input.value()->op() == NewObject || (candidate.hasStructureChecked && (phi->prediction() == SpecFinalObject || input.value()->prediction() == SpecFinalObject));
        };
        return m_phis.removeAllMatching([&](Node* phi) {
            Candidate& candidate = *candidateFor(phi);
            if (candidate.getsNewObject && candidate.hasPropertiesRead && candidate.isNotAlwaysMade && std::ranges::all_of(candidate.inputs, [&](const Input& input) { return !needsCheck(candidate, input) || mayCheck(phi, candidate, input); }))
                return false;
            m_candidates.remove(phi);
            m_owners.remove(phi);
            return true;
        });
    }

    // The collector misses the value of a new property until the object has the structure, so nothing may be allocated in between.
    static unsigned indexAheadOfTransition(BasicBlock* block, unsigned index)
    {
        if (block->at(index)->op() != NukeStructureAndSetButterfly && block->at(index)->op() != PutStructure)
            return index;
        for (unsigned ahead = index; ahead && !block->at(ahead)->origin.exitOK;) {
            if (block->at(--ahead)->op() == PutByOffset)
                return ahead;
        }
        return index;
    }

    // Allocation sinking would follow some through the objects that they are put into.
    void letOutObjectsAtHand()
    {
        for (Node* check : m_checks)
            check->removeWithoutChecks();

        InsertionSet insertionSet(m_graph);
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (unsigned index = 0; index < block->size(); ++index) {
                Node* node = block->at(index);
                unsigned ahead = indexAheadOfTransition(block, index);
                auto letOut = [&](Node* value) {
                    if (Candidate* candidate = candidateFor(value); candidate && candidate->mayHaveObject)
                        insertionSet.insertNode(ahead, value->prediction(), Identity, block->at(ahead)->origin, Edge(value));
                };
                std::ranges::for_each(m_writes.get(node), letOut);
                std::ranges::for_each(m_escapesAtNodes.get(node), letOut);
            }
            insertionSet.execute(block);
        }
    }

    void convertPhis()
    {
        InsertionSet insertionSet(m_graph);
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            unsigned size = sizeOfHead(block);
            Vector<Node*> phis;
            for (unsigned index = 0; index < size; ++index) {
                if (candidateFor(block->at(index)))
                    phis.append(block->at(index));
            }
            if (phis.isEmpty())
                continue;
            moveAhead({ block->begin(), size }, [&](Node* node) { return node->op() == Phi && !phis.contains(node); });

            for (unsigned index = 0; index < size; ++index) {
                Node* phi = block->at(index);
                if (!phis.contains(phi))
                    continue;
                Candidate& candidate = *candidateFor(phi);
                auto newPhi = [&](SpeculatedType type) {
                    Node* node = insertionSet.insertNode(0, type, Phi, phi->origin);
                    node->setResult(NodeResultJS);
                    return node;
                };
                phi->convertPhiToNewObject(candidate.structure, candidate.mayHaveObject ? newPhi(SpecFinalObject | SpecEmpty) : insertionSet.insertConstant(index, phi->origin, JSValue()));
                for (StorageAccessData* property : propertiesOf(candidate.structure)) {
                    candidate.phisOfProperties.append(newPhi(predictionFor(property)));
                    insertWrite(insertionSet, index + 1, phi->origin, phi, property, candidate.phisOfProperties.last());
                }
            }
            insertionSet.execute(block);
        }
    }

    void convertUpsilons()
    {
        HashMap<Node*, const Input*> upsilons;
        for (Node* phi : m_phis) {
            for (Input& input : candidateFor(phi)->inputs)
                upsilons.add(input.upsilon, &input);
        }

        InsertionSet insertionSet(m_graph);
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (unsigned index = 0; index < block->size(); ++index) {
                Node* node = block->at(index);
                const Input* input = upsilons.get(node);
                if (!input)
                    continue;

                Node* target = node->phi();
                Candidate& candidate = *candidateFor(target);
                Node* value = input->value();
                if (needsCheck(candidate, *input))
                    insertCheck(insertionSet, index + 1, node, value, candidate.structure);
                auto insertUpsilon = [&](Node* phi, Node* incoming) {
                    insertionSet.insertNode(index + 1, SpecNone, Upsilon, node->origin, OpInfo(phi), Edge(incoming));
                };
                auto& properties = propertiesOf(candidate.structure);
                for (size_t place = 0; place < properties.size(); ++place)
                    insertUpsilon(candidate.phisOfProperties[place], insertRead(insertionSet, index + 1, node->origin, value, properties[place]));
                if (candidate.mayHaveObject) {
                    if (input->isHandedOver)
                        value = value->isObjectMadeOfPhi() ? value->child1().node() : insertionSet.insertConstant(index + 1, node->origin, JSValue());
                    insertUpsilon(target->child1().node(), value);
                }
                node->remove(m_graph);
            }
            if (insertionSet.execute(block))
                moveUpsilonsToEnd(block);
        }
    }

    HashMap<unsigned, SpeculatedType, IntHash<unsigned>, WTF::UnsignedWithZeroKeyHashTraits<unsigned>> m_typesRead;
    NodeSet m_holders;
    bool m_someAreFilledByLoops { false };
    HashMap<Node*, RegisteredStructure> m_lastStructures;
    HashMap<Structure*, Vector<StorageAccessData*>> m_properties;
    Vector<Node*> m_checks;
    Vector<Node*> m_phis;
    Bag<Candidate> m_allCandidates;
    HashMap<Node*, Candidate*> m_candidates;
    HashMap<Node*, Vector<Node*>> m_escapesAtNodes;
    HashMap<Node*, BlockSet> m_escapedAtHead;
    // From a node to the Phis whose objects it may write to.
    HashMap<Node*, Vector<Node*>> m_writes;
    bool m_hasNewFacts { false };
};

bool performDecimalPhiUnboxing(Graph& graph)
{
    return runPhase<DecimalPhiUnboxingPhase>(graph);
}

bool performDecimalHolderPhiUnboxing(Graph& graph)
{
    return runPhase<DecimalHolderPhiUnboxingPhase>(graph);
}

#pragma clang attribute pop

} } // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
