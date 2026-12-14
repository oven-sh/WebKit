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
#include <wtf/HashCountedSet.h>
#include <wtf/IndexMap.h>
#include <wtf/SegmentedVector.h>

namespace JSC { namespace DFG {

// A Decimal has an identity. An object that nothing has seen, and that only the Phi can reach from now on, can as well be made later: the
// Upsilon hands it over. Any other object goes along with its words in a third Phi, which is empty where there is no object yet.
class DecimalPhiUnboxingPhase : public Phase {
public:
    DecimalPhiUnboxingPhase(Graph& graph)
        : Phase(graph, "Decimal Phi unboxing"_s)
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
        Vector<Input, 2> inputs { };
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
        performGraphPackingAndLivenessAnalysis(m_graph);
        performCFA(m_graph);
        performOSRAvailabilityAnalysis(m_graph);
        m_liveness = CombinedLiveness(m_graph);

        m_phis.shrink(0);
        m_candidates.clear();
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

    static unsigned sizeOfHead(BasicBlock* block)
    {
        unsigned size = 0;
        while ((block->at(size)->op() == Phi || block->at(size)->op() == MovHint || block->at(size)->isConstant()) && !block->at(size)->origin.exitOK)
            ++size;
        return size;
    }

    static bool isUsualJoin(BasicBlock* block)
    {
        return block->cfaStructureClobberStateAtHead == StructuresAreWatched && std::ranges::all_of(block->predecessors, [](BasicBlock* predecessor) {
            return predecessor->numSuccessors() == 1 && predecessor->cfaHasVisited && predecessor->cfaDidFinish;
        });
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
                m_candidates.add(phi, Candidate { block, entry.value.isType(SpecCellCheck) });
            }
        }
    }

    Candidate* candidateFor(Node* node)
    {
        auto iterator = m_candidates.find(node);
        return iterator == m_candidates.end() ? nullptr : &iterator->value;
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

    static bool set(bool& flag, bool value) { return value && !std::exchange(flag, true); }

    // Where a way that has let a value escape meets one that has not, the value is as good as a Phi. With one, the second way hands the object over.
    bool insertPhisBehindEscapes()
    {
        if (!m_mayWatchStructure)
            return false;
        findUses();
        forInputsUntilSettled([&](Candidate& candidate, Input& input) {
            Candidate* source = candidateFor(input.value());
            return set(candidate.getsNewObject, source ? source->getsNewObject : m_owners.contains(input.value()));
        });

        auto& dominators = m_graph.ensureSSADominators();
        auto& loops = m_graph.ensureSSANaturalLoops();
        Vector<Node*> values;
        HashMap<Node*, BlockList> escapes;
        for (auto [value, block] : m_escapes) {
            Candidate* candidate = candidateFor(value);
            if ((candidate && !candidate->getsNewObject) || !m_liveness.liveAtTail[block].contains(value))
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
                return isUsualJoin(join) && !loops.headerOf(join) && std::ranges::none_of(join->ssa->availabilityAtHead.m_heap.values(), [&](const Availability& field) {
                    return field.hasNode() && field.node() == value;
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
        auto insertMovHints = [&](unsigned index, NodeOrigin origin, BasicBlock* join, Node* value, Node* name) {
            auto& locals = join->ssa->availabilityAtHead.m_locals;
            for (size_t local = 0; local < locals.size(); ++local) {
                if (locals[local].hasNode() && locals[local].node() == value)
                    insertionSet.insertNode(index, SpecNone, MovHint, origin.withInvalidExit(), OpInfo(locals.operandForIndex(local)), name->defaultEdge());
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
                insertMovHints(0, phi == phisOfBlocks[block].last() ? block->at(0)->origin : phi->origin, block, value, phi);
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
                        insertMovHints(terminal.index, terminal.node->origin, join, name.value, insertionSet.insertNode(terminal.index, phi->prediction(), Identity, terminal.node->origin, Edge(name.node)));
                    insertionSet.insertNode(terminal.index, SpecNone, Upsilon, terminal.node->origin, OpInfo(phi), Edge(name.node));
                }
            }
            insertionSet.execute(block);
        }
        return true;
    }

    void choosePhis()
    {
        forInputsUntilSettled([&](Candidate& candidate, Input& input) {
            if (!input.isHandedOver)
                return false;
            Candidate* source = candidateFor(input.value());
            if (!source)
                return set(candidate.getsNewObject, true);
            bool changed = set(candidate.getsNewObject, source->getsNewObject);
            changed |= set(source->hasWordsRead, candidate.hasWordsRead);
            changed |= set(source->hasKindChecked, candidate.hasKindChecked);
            return changed;
        });
        for (auto [phi, value] : m_valuesOfInsertedPhis) {
            if (Candidate* candidate = candidateFor(phi))
                candidate->hasWordsAtHand = hasWords(value);
        }
        forInputsUntilSettled([&](Candidate& candidate, Input& input) {
            Candidate* source = candidateFor(input.value());
            bool changed = source && set(source->isCheckedInEachTurn, candidate.isCheckedInEachTurn && !candidate.isTested && isInEachTurn(input.block, source->block));
            changed |= set(candidate.mayHaveObject, !input.isHandedOver || (source && source->mayHaveObject));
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
        auto hasExitedFor = [&](ExitKind kind) { return m_graph.hasExitSite(input.upsilon->origin.semantic, kind); };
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
                CodeOrigin origin = input.upsilon->origin.semantic;
                if (isExpectedForItsProfile(candidate, input))
                    m_wrongGuesses.add(origin);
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
            std::stable_partition(block->begin(), block->begin() + size, [](Node* node) { return node->op() == Phi; });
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
                if (needsCheck(*iterator->value)) {
                    insertionSet.insertNode(index + 1, SpecNone, CheckNotEmpty, node->origin, Edge(value));
                    insertionSet.insertNode(index + 1, SpecNone, CheckStructure, node->origin, OpInfo(m_graph.addStructureSet(m_structure)), Edge(value, CellUse))->setIsCheckOfDecimalPhi();
                }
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

    // Constant folding cuts a block off behind a check that is sure to fail. An Upsilon ahead of it would outlive its Phi.
    static void moveUpsilonsToEnd(BasicBlock* block)
    {
        auto end = block->begin() + block->findTerminal().index;
        auto begin = end;
        while (begin != block->begin() && begin[-1]->op() != Phi)
            --begin;
        std::stable_partition(begin, end, [](Node* node) { return node->op() != Upsilon; });
    }

    RegisteredStructure m_structure;
    bool m_mayWatchStructure { false };
    CombinedLiveness m_liveness;
    Vector<Node*> m_checks;
    Vector<Node*> m_phis;
    HashMap<Node*, Candidate> m_candidates;
    HashMap<Node*, BasicBlock*> m_owners;
    Vector<std::pair<Node*, BasicBlock*>> m_escapes;
    HashMap<Node*, Node*> m_valuesOfInsertedPhis;
    NodeSet m_phisWithoutOtherValues;
    HashSet<CodeOrigin> m_wrongGuesses;
    Vector<std::pair<CodeBlock*, BytecodeIndex>, 2> m_wrongGuessesBehindTests;
};

bool performDecimalPhiUnboxing(Graph& graph)
{
    return runPhase<DecimalPhiUnboxingPhase>(graph);
}

} } // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
