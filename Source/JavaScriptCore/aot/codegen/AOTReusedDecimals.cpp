/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTReusedDecimals.h"

#if ENABLE(AOT)

#include "AOTArrayStorageForms.h"
#include "AOTOpcodeSets.h"
#include "AOTPlan.h"
#include "AOTSchemaInlineBuiltins.h"
#include "AOTSweep.h"
#include <ranges>
#include <wtf/HashMap.h>

namespace JSC { namespace AOT { namespace Typed {

namespace {

class FinderOfReusedDecimals {
public:
    struct Candidate {
        ValueID value;
        BlockID home;
        // 0 for a parameter.
        uint32_t position;
        uint32_t group;
        BitVector isAliveAtHead { };
        BitVector isAliveAtEnd { };
        Vector<std::pair<BlockID, uint32_t>> reads { };
        BitVector blocksThatLetGo { };
        BitVector edgesThatLetGo { };
        BitVector viewsThatLeadToGroup { };
        bool isRefused { false };
        // Of what was there before: it needs no turn.
        bool isOtherName { false };
        bool waitsForStore { false };
        bool loses { false };
        bool isInStoredHolder { false };
        // From 1.
        uint32_t place { 0 };
        uint32_t groupWithoutPlace { 0 };
        // The first of the births that are alike.
        ValueID kindOfHolder { };
        // What a holder is another name of.
        uint32_t root { 0 };

        bool isResult() const { return position && !isOtherName; }
    };

    struct Place {
        Vector<ValueID> stores;
        ValueID kindHeld;
        // From a result that is stored there to the next one.
        BitVector blocksBetween { };
        Vector<ValueID> operationsThatFind { };
        BitVector headsThatFind { };
        BitVector endsThatFind { };
        bool hasObject { false };
    };

    struct AccessToContents {
        ValueID access;
        ValueID holder;
        PropertyKeyID key;
        ValueID value;

        bool laysValue() const { return access != value; }
    };
    using FieldOfAccess = std::pair<ValueID, PropertyKeyID>;

    explicit FinderOfReusedDecimals(const ReusedDecimals::Inputs& inputs)
        : m_program(inputs.program)
        , m_plan(inputs.plan)
        , m_types(inputs.types)
        , m_code(inputs.code)
        , m_runs(inputs.runs)
        , m_order(inputs.order)
        , m_effectsOf(inputs.effectsOf)
    {
    }

    void findStores(const BitVector& storesLeftAlone)
    {
        for (BlockID id : m_order) {
            std::span<const ValueID> values = m_code.valuesOf(id);
            for (uint32_t index = 0; m_code.at(id).isInLoop && index < values.size(); ++index) {
                ValueID store = values[index];
                if (storesLeftAlone.get(store.index()) || !mayStoreToPlace(m_code.at(store)))
                    continue;
                uint32_t place = std::min(m_places.findIf([&](const Place& place) { return isSamePlace(store, place.stores[0]); }), m_places.size()) + 1;
                ValueID value = m_code.at(store).valueOperand();
                ValueID kind = kindOf(value);
                if (place > mostPlaces || (place <= m_places.size() && m_places[place - 1].kindHeld != kind))
                    continue;
                ValueID made = kind ? underlyingCellOf(m_code, value) : value;
                BitVector parametersMet;
                if ((kind ? m_code.at(made).opcode == Opcode::NewObject : m_runs.makesDecimal(made)) && !findStored(made) && m_code.blockOf(made) == id && !findLastThatSees(store, made))
                    m_storedValues.append({ made, place, false });
                else if (!findWhatWaitsIn(value, place, parametersMet))
                    continue;
                if (place > m_places.size())
                    m_places.append({ { }, kind });
                m_places[place - 1].stores.append(store);
                m_stores.set(store.index());
                m_readersThatLeaveObject.set(store.index());
            }
        }

        for (size_t place = 0; place < m_places.size(); ++place) {
            BitVector behind;
            BitVector ahead;
            Vector<BlockID> pendingBehind;
            for (const StoredValue& stored : m_storedValues) {
                if (stored.place == place + 1)
                    pendingBehind.append(m_code.blockOf(stored.value));
            }
            Vector<BlockID> pendingAhead = pendingBehind;
            while (!pendingBehind.isEmpty()) {
                if (BlockID block = pendingBehind.takeLast(); !behind.set(block.index()))
                    m_code.forEachEdgeOf(block, [&](EdgeID, const Edge& edge) { pendingBehind.append(edge.to); });
            }
            while (!pendingAhead.isEmpty()) {
                BlockID block = pendingAhead.takeLast();
                if (ahead.set(block.index()))
                    continue;
                for (auto [predecessor, way] : m_waysIn[block.index()])
                    pendingAhead.append(predecessor);
            }
            behind.filter(ahead);
            m_places[place].blocksBetween = WTF::move(behind);
        }
    }

    void findHolders(BitVector& birthsLeftAlone, std::span<const FieldOfAccess> fieldsLeftAlone, const BitVector& storesLeftAlone)
    {
        Vector<ValueID> storesOfHolders;
        m_fieldsLeftAlone = fieldsLeftAlone;
        // The field is a place for the loop inside.
        for (BlockID id : m_order) {
            for (ValueID value : m_code.valuesOf(id)) {
                const Operation& store = m_code.at(value);
                ValueID holder = m_code.at(id).isInLoop && onlyWritesField(store) && isOrHoldsDecimal(store.valueOperand()) ? underlyingCellOf(m_code, holderOf(store)) : ValueID();
                if (holder && !m_code.isConstant(holder) && m_innermostLoops[m_code.blockOf(holder).index()] < m_innermostLoops[id.index()])
                    birthsLeftAlone.set(holder.index());
            }
        }
        // What is not found in time is no name: it gets the object for good.
        constexpr unsigned numberOfRounds = 4;
        for (unsigned round = 0; round < numberOfRounds && (!round || !m_kinds.isEmpty()); ++round) {
            for (BlockID id : m_order) {
                const Block& block = m_code.at(id);
                auto note = [&](ValueID value, ValueID kind) {
                    if (kind && !m_runs.isLikelyDecimal(value))
                        m_kindsOfHolders.add(value.index(), kind);
                };
                auto noteWhatIsLaid = [&](ValueID access, ValueID birth) {
                    if (m_code.at(birth).opcode == Opcode::NewObject && !birthsLeftAlone.get(birth.index()) && mayBeMadeInOlderCell(m_code.at(birth)))
                        note(birth, noteContentsOf(birth, access));
                };
                for (ValueID parameter : block.parameters()) {
                    if (block.isEntry || block.isHandlerBlock() || !m_code.isNeeded(parameter))
                        continue;
                    forEachArgumentFor(parameter, [&](ValueID argument) {
                        note(parameter, kindOf(argument));
                        if (m_decimalsReadFromHolders.get(argument.index()) && m_code.at(parameter).representation == Representation::JSValue)
                            m_decimalsReadFromHolders.set(parameter.index());
                    });
                }
                for (ValueID value : m_code.valuesOf(id)) {
                    const Operation& operation = m_code.at(value);
                    if (cellPreservingOpcodes.contains(operation.opcode))
                        note(value, kindOf(operation.operand(0)));
                    else if (const Contents* contents = readsOfFields.contains(operation.opcode) ? findContents(kindOf(operation.objectOperand()), operation.key()) : nullptr) {
                        note(value, contents->kindHeld);
                        m_decimalsReadFromHolders.set(value.index(), !contents->kindHeld);
                    } else if (operation.opcode == Opcode::NewObject)
                        noteWhatIsLaid(value, value);
                    else if (!stores.contains(operation.opcode)) {
                        if (size_t store = storesOfHolders.findIf([&](ValueID store) { return isSamePlace(value, store); }); store != notFound)
                            note(value, kindOf(m_code.at(storesOfHolders[store]).valueOperand()));
                    } else {
                        if (onlyWritesField(operation))
                            noteWhatIsLaid(value, underlyingCellOf(m_code, operation.objectOperand()));
                        if (block.isInLoop && kindOf(operation.valueOperand()) && mayStoreToPlace(operation) && !storesLeftAlone.get(value.index()) && storesOfHolders.size() < mostPlaces)
                            storesOfHolders.appendIfNotContains(value);
                    }
                }
            }
        }
    }

    bool findCandidates()
    {
        // They are compared with one another.
        constexpr size_t mostCandidates = 256;
        bool someAreMadeInLoops = false;
        for (BlockID id : m_order) {
            const Block& block = m_code.at(id);
            auto add = [&](ValueID value, uint32_t position) -> Candidate& {
                m_indices.add(value.index(), m_candidates.size());
                m_candidates.append({ value, id, position, static_cast<uint32_t>(m_candidates.size()) });
                m_candidates.last().kindOfHolder = kindOf(value);
                m_candidates.last().root = m_candidates.last().group;
                if (const StoredValue* stored = findStored(value)) {
                    m_candidates.last().place = stored->place;
                    m_candidates.last().waitsForStore = stored->waitsForStore;
                }
                return m_candidates.last();
            };
            for (ValueID parameter : block.parameters()) {
                if (block.isEntry || block.isHandlerBlock() || !m_code.isNeeded(parameter) || !(m_runs.isLikelyDecimal(parameter) || kindOf(parameter) || m_decimalsReadFromHolders.get(parameter.index())))
                    continue;
                if (Candidate& candidate = add(parameter, 0); !candidate.kindOfHolder && !candidate.place && !block.isLoopHead && !m_places.isEmpty())
                    joinNamesIn(candidate);
            }
            std::span<const ValueID> values = m_code.valuesOf(id);
            for (uint32_t index = 0; index < values.size() && m_candidates.size() <= mostCandidates; ++index) {
                ValueID value = values[index];
                const Operation& operation = m_code.at(value);
                if (m_runs.makesDecimal(value)) {
                    add(value, index + 1);
                    someAreMadeInLoops |= block.isInLoop;
                } else if (kindOf(value) && operation.opcode == Opcode::NewObject) {
                    noteWhatIsLaidBy(value, add(value, index + 1).value);
                } else if (uint32_t place = placeReadBy(id, value)) {
                    Candidate& read = add(value, index + 1);
                    read.isOtherName = true;
                    read.place = place;
                } else if (Candidate* holder = operation.operands().empty() ? nullptr : find(operation.operand(0)); holder && holder->kindOfHolder) {
                    if (onlyWritesField(operation) && m_storesIntoHolders.size() < mostCandidates) {
                        m_storesIntoHolders.append({ value, holder->value });
                        if (const Candidate& root = m_candidates[holder->root]; root.isResult() && !mayHaveLeft(root, id, index))
                            noteWhatIsLaidBy(value, holder->value);
                        continue;
                    }
                    bool readsField = findsFieldOf(*holder, id, index);
                    const Contents* contents = readsField ? findContents(holder->kindOfHolder, operation.key()) : nullptr;
                    if (cellPreservingOpcodes.contains(operation.opcode)) {
                        if (kindOf(value) != holder->kindOfHolder)
                            continue;
                        auto [group, root, place] = std::tuple { holder->group, holder->root, holder->place };
                        Candidate& name = add(value, index + 1);
                        name.isOtherName = true;
                        name.group = group;
                        name.root = root;
                        name.place = place;
                    } else if (contents) {
                        if (kindOf(value) != contents->kindHeld || (!contents->kindHeld && operation.representation != Representation::JSValue))
                            continue;
                        add(value, index + 1).isOtherName = true;
                        m_accessesToContents.append({ value, operation.objectOperand(), contents->key, value });
                    } else if (!tests.contains(operation.opcode) && !testsOfHolders.contains(operation.opcode) && !readsField)
                        continue;
                    m_readersThatLeaveObject.set(value.index());
                } else if (Candidate* named = tests.contains(operation.opcode) || otherNames.contains(operation.opcode) ? find(operation.valueOperand()) : nullptr) {
                    if (otherNames.contains(operation.opcode)) {
                        if (operation.representation != Representation::JSValue)
                            continue;
                        auto [group, place] = std::pair { named->group, named->place };
                        Candidate& name = add(value, index + 1);
                        name.isOtherName = true;
                        name.group = group;
                        name.place = place;
                    }
                    m_readersThatLeaveObject.set(value.index());
                }
            }
        }
        return someAreMadeInLoops && m_candidates.size() <= mostCandidates;
    }

    void findWaysIn()
    {
        m_waysIn.grow(m_code.numberOfBlocks());
        for (BlockID id : m_order) {
            m_code.forEachEdgeOf(id, [&](EdgeID way, const Edge& edge) {
                m_waysIn[edge.to.index()].append({ id, way });
            });
        }
    }

    void findLoops(const ScopedLambda<bool(BlockID, BlockID)>& dominates)
    {
        // An inner loop comes behind those around it.
        m_innermostLoops.fill(notFound, m_code.numberOfBlocks());
        for (BlockID head : m_order) {
            if (!m_code.at(head).isLoopHead)
                continue;
            BitVector loop;
            loop.set(head.index());
            Vector<BlockID> pending { head };
            while (!pending.isEmpty()) {
                BlockID block = pending.takeLast();
                m_innermostLoops[block.index()] = m_loops.size();
                for (auto [predecessor, way] : m_waysIn[block.index()]) {
                    if ((block != head || dominates(head, predecessor)) && !loop.set(predecessor.index()))
                        pending.append(predecessor);
                }
            }
            m_loops.append(WTF::move(loop));
        }
    }

    void findReads()
    {
        for (BlockID id : m_order) {
            const Block& block = m_code.at(id);
            std::span<const ValueID> values = m_code.valuesOf(id);
            for (uint32_t index = 0; index < values.size(); ++index) {
                m_code.at(values[index]).forEachChild([&](ValueID operand) {
                    Candidate* candidate = find(operand);
                    if (!candidate)
                        return;
                    noteRead(*candidate, id, index + 1);
                    noteReadOfContents(*candidate, id, index + 1, values[index]);
                    if ((candidate->kindOfHolder || !m_runs.onlyReadsWordsOf(values[index], operand)) && !leavesObjectOf(operand, values[index]))
                        candidate->blocksThatLetGo.set(id.index());
                    if (isLaidBy(values[index], operand) || m_stores.get(values[index].index()))
                        requireFieldsOf(*candidate, id, index);
                    if (!candidate->waitsForStore)
                        return;
                    if (m_stores.get(values[index].index()) || standsInForStoreOf(operand, values[index]))
                        m_endsOfWaits.append({ values[index], index + 1 });
                    else
                        candidate->isRefused = true;
                });
            }
            block.terminator.forEachChild([&](ValueID operand) {
                if (Candidate* candidate = find(operand)) {
                    noteRead(*candidate, id, behindAllValues);
                    noteReadOfContents(*candidate, id, behindAllValues);
                    candidate->blocksThatLetGo.set(id.index());
                    candidate->isRefused |= candidate->waitsForStore;
                }
            });
            m_code.forEachEdgeOf(id, [&](EdgeID way, const Edge& edge) {
                for (size_t index = 0; index < edge.arguments().size(); ++index) {
                    Candidate* candidate = find(edge.arguments()[index]);
                    if (!candidate || (candidate->kindOfHolder && !m_code.isNeeded(m_code.at(edge.to).parameters()[index])))
                        continue;
                    noteRead(*candidate, id, lastPositionThatTakes(id, way));
                    noteReadOfContents(*candidate, id, lastPositionThatTakes(id, way));
                    if (!m_code.at(edge.to).isHandlerBlock())
                        requireFieldsOf(*candidate, id, values.size());
                }
            });
            if (Candidate* candidate = find(block.subject))
                candidate->isRefused = true;
        }
    }

    void findGroups()
    {
        Vector<std::tuple<Candidate*, Candidate*, EdgeID>> waysOutOfLoops;
        for (BlockID id : m_order) {
            m_code.forEachEdgeOf(id, [&](EdgeID way, const Edge& edge) {
                std::span<const ValueID> arguments = edge.arguments();
                std::span<const ValueID> parameters = m_code.at(edge.to).parameters();
                for (size_t index = 0; index < arguments.size(); ++index) {
                    Candidate* argument = find(arguments[index]);
                    if (!argument || (!argument->waitsForStore && !m_code.isNeeded(parameters[index])))
                        continue;
                    Candidate* parameter = find(parameters[index]);
                    bool isOfSamePlace = parameter && parameter->place == argument->place && parameter->kindOfHolder == argument->kindOfHolder;
                    if (isOfSamePlace && parameter->isOtherName && !argument->waitsForStore)
                        m_namesPassedToJoins.append({ argument, parameter });
                    else if (isOfSamePlace && !parameter->isOtherName && !argument->isAliveAtHead.get(edge.to.index()) && std::ranges::count(arguments, argument->value) == 1) {
                        size_t loop = m_innermostLoops[m_code.blockOf(m_runs.originOf(argument->value)).index()];
                        if (!argument->place && loop != notFound && !m_loops[loop].get(edge.to.index()))
                            waysOutOfLoops.append({ argument, parameter, way });
                        else
                            groupOf(*argument).group = groupOf(*parameter).group;
                    } else {
                        argument->edgesThatLetGo.set(way.index());
                        argument->isRefused |= argument->waitsForStore;
                    }
                }
            });
        }
        // Two totals of a loop may meet behind it.
        for (auto [argument, parameter, way] : waysOutOfLoops) {
            Vector<Candidate*> both;
            for (Candidate& candidate : m_candidates) {
                if (&groupOf(candidate) == &groupOf(*argument) || &groupOf(candidate) == &groupOf(*parameter))
                    both.append(&candidate);
            }
            if (takeTurns(both.span()))
                groupOf(*argument).group = groupOf(*parameter).group;
            else
                argument->edgesThatLetGo.set(way.index());
        }
    }

    void findGroupsOfContents()
    {
        for (bool hasChanged = true; std::exchange(hasChanged, false);) {
            for (const AccessToContents& one : m_accessesToContents) {
                for (const AccessToContents& other : m_accessesToContents) {
                    if (one.key != other.key || &groupOf(one.holder) != &groupOf(other.holder) || &groupOf(one.value) == &groupOf(other.value))
                        continue;
                    groupOf(one.value).group = groupOf(other.value).group;
                    hasChanged = true;
                }
            }
        }
        for (const AccessToContents& laid : m_accessesToContents) {
            if (laid.laysValue())
                noteHoldersAround(groupOf(laid.value), laid);
        }
        // A result is only laid in one field.
        for (const AccessToContents& one : m_accessesToContents) {
            Candidate& group = groupOf(one.value);
            group.isRefused |= group.isInStoredHolder && std::ranges::any_of(m_accessesToContents, [&](const AccessToContents& other) {
                return &groupOf(other.value) == &group && (one.key != other.key || &groupOf(one.holder) != &groupOf(other.holder));
            });
        }
        for (Candidate& candidate : m_candidates) {
            if (!candidate.isResult() || !groupOf(candidate).isInStoredHolder)
                continue;
            ValueID store = findStoreThatShows(candidate);
            ValueID last = store ? findLastThatSees(store, candidate.value) : ValueID();
            candidate.isRefused |= !store || (last && candidate.kindOfHolder);
            if (last)
                m_lastThatSeeBehindResults.append({ candidate.value, findLastThatSeesThroughNames(candidate, last, store) });
        }
    }

    Vector<std::pair<ValueID, ValueID>> takeLastThatSeeBehindResults() { return WTF::move(m_lastThatSeeBehindResults); }
    bool isStored(Candidate& candidate) { return candidate.place || groupOf(candidate).isInStoredHolder; }

    bool leaveAloneHoldersWithoutObject(const BitVector& reusedValues, BitVector& birthsLeftAlone, Vector<FieldOfAccess>& fieldsLeftAlone)
    {
        bool hasFoundSome = false;
        for (const AccessToContents& laid : m_accessesToContents) {
            if (!laid.laysValue() || (reusedValues.get(laid.holder.index()) && reusedValues.get(laid.value.index())))
                continue;
            hasFoundSome = true;
            if (reusedValues.get(laid.holder.index()))
                fieldsLeftAlone.append({ laid.access, laid.key });
            else
                birthsLeftAlone.set(m_candidates[find(laid.holder)->root].value.index());
        }
        return hasFoundSome;
    }

    bool hasHolders() const { return !m_kinds.isEmpty(); }
    std::span<const AccessToContents> accessesToContents() const LIFETIME_BOUND { return m_accessesToContents.span(); }
    std::span<const std::pair<ValueID, ValueID>> storesIntoHolders() const LIFETIME_BOUND { return m_storesIntoHolders.span(); }

    // What is read from a place and is alive behind a result leaves the group. The read finds the object.
    void findGroupsOfPlaces()
    {
        for (Candidate& candidate : m_candidates) {
            if (!candidate.place || !candidate.isOtherName)
                continue;
            groupOf(candidate).isRefused |= candidate.isRefused || std::ranges::any_of(m_candidates, [&](const Candidate& other) {
                return other.place == candidate.place && !other.isOtherName && isAliveBehind(candidate, other.home, other.position);
            });
        }
        for (auto [argument, parameter] : m_namesPassedToJoins) {
            if (parameter->isRefused)
                argument->blocksThatLetGo.set(parameter->home.index());
        }
        for (Candidate& candidate : m_candidates)
            candidate.groupWithoutPlace = groupOf(candidate).group;
        Vector<Candidate*> firsts(m_places.size(), [](size_t) { return nullptr; });
        for (Candidate& candidate : m_candidates) {
            if (!candidate.place || &m_candidates[candidate.group] != &candidate || (candidate.isOtherName && candidate.isRefused))
                continue;
            if (Candidate*& first = firsts[candidate.place - 1])
                candidate.group = first->group;
            else
                first = &candidate;
        }
        for (Candidate& candidate : m_candidates) {
            if (candidate.waitsForStore)
                findWaysThatDrop(candidate);
        }
        for (uint32_t place = 1; place <= m_places.size(); ++place)
            findWhatFinds(place, *firsts[place - 1]);

        for (auto [end, position] : m_endsOfWaits) {
            Candidate& candidate = *find(m_code.at(end).valueOperand());
            candidate.isRefused |= isAliveBehind(candidate, m_code.blockOf(end), position);
        }
        for (Candidate& candidate : m_candidates)
            candidate.isRefused |= candidate.waitsForStore && !waitsUnseen(candidate);
    }

    Place& placeOf(const Candidate& candidate) LIFETIME_BOUND { return m_places[candidate.place - 1]; }
    BitVector takeReadersThatLeaveObject() { return WTF::move(m_readersThatLeaveObject); }

    // Those that stand in the way of the others, or else all.
    enum class Blame : bool { All, Some };
    bool leaveAloneStoresWithoutObject(BitVector& storesLeftAlone, Blame blame)
    {
        BitVector groupsInTheWay;
        for (const Candidate& candidate : m_candidates) {
            if (blame == Blame::Some && (candidate.isRefused || candidate.loses))
                groupsInTheWay.set(candidate.groupWithoutPlace);
        }
        auto isInTheWay = [&](ValueID store) {
            const Candidate* stored = find(m_code.at(store).valueOperand());
            return stored && groupsInTheWay.get(stored->groupWithoutPlace);
        };
        bool hasFoundSome = false;
        for (const Place& place : m_places) {
            if (place.hasObject)
                continue;
            hasFoundSome = true;
            bool leavesAll = std::ranges::none_of(place.stores, isInTheWay);
            for (ValueID store : place.stores) {
                if (leavesAll || isInTheWay(store))
                    storesLeftAlone.set(store.index());
            }
        }
        return hasFoundSome;
    }

    BitVector endsOfWaits() const
    {
        BitVector ends;
        for (auto [end, position] : m_endsOfWaits)
            ends.set(end.index());
        return ends;
    }

    Vector<std::pair<ValueID, ValueID>> findTotals(const BitVector& reusedValues)
    {
        Vector<std::pair<Candidate*, Candidate*>> operandsOfSums;
        for (Candidate& sum : m_candidates) {
            std::optional<DecimalCall> call = sum.isResult() ? m_runs.callAt(sum.value) : std::nullopt;
            if (!call || call->operation > DecimalOperation::Subtract)
                continue;
            for (ValueID value : { call->receiver, call->otherDecimal }) {
                if (Candidate* operand = find(value); operand && (operand->isResult() || reusedValues.get(value.index())))
                    operandsOfSums.append({ operand, &sum });
            }
        }
        Vector<Vector<Candidate*>> sumsOfGroups(m_candidates.size());
        for (auto [operand, sum] : operandsOfSums)
            sumsOfGroups[groupOf(*operand).group].append(sum);

        Vector<std::pair<ValueID, ValueID>> totals;
        for (auto [operand, sum] : operandsOfSums) {
            BitVector groupsReached;
            for (Vector<Candidate*> pending { sum }; !pending.isEmpty();) {
                if (uint32_t group = groupOf(*pending.takeLast()).group; !groupsReached.set(group))
                    pending.appendVector(sumsOfGroups[group]);
            }
            if (groupsReached.get(groupOf(*operand).group))
                totals.append({ operand->value, sum->value });
        }
        return totals;
    }

    void forEachGroupWorthIt(NOESCAPE const Invocable<void(std::span<Candidate* const>)> auto& functor)
    {
        Vector<Vector<Candidate*>> groups(m_candidates.size());
        for (Candidate& candidate : m_candidates)
            groups[groupOf(candidate).group].append(&candidate);
        for (auto& group : groups) {
            if (!group.isEmpty() && isWorthIt(group.span()) && takeTurns(group.span()))
                functor(group.span());
        }
    }

private:
    static constexpr uint32_t behindAllValues = std::numeric_limits<uint32_t>::max();
    // Each operation is asked about each.
    static constexpr size_t mostPlaces = 16;
    static constexpr OpcodeSet tests { Opcode::TypeTest, Opcode::ToBoolean, Opcode::TypeOf };
    static constexpr OpcodeSet otherNames { Opcode::Narrowed, Opcode::CheckInitialized, Opcode::RequireObjectCoercible };
    static constexpr OpcodeSet accessesToSlots { Opcode::GetSlot, Opcode::GetSlotOrUndefined, Opcode::PutSlot, Opcode::PutSlotOrAdd };
    static constexpr OpcodeSet accessesToEnvironments { Opcode::GetEnvironmentField, Opcode::PutEnvironmentField };
    static constexpr OpcodeSet accessesToVariables { Opcode::GetModuleVariable, Opcode::PutModuleVariable, Opcode::GetStaticFieldOrAbsent, Opcode::PutStaticField };
    static constexpr OpcodeSet stores { Opcode::PutSlot, Opcode::PutSlotOrAdd, Opcode::PutEnvironmentField, Opcode::PutModuleVariable, Opcode::PutStaticField };
    static constexpr OpcodeSet testsOfHolders { Opcode::ShapeTest, Opcode::IsSlotFilled, Opcode::HasLayoutPrototype, Opcode::HasKeyOrder, Opcode::HasNoExtraProperties, Opcode::CheckProof, Opcode::FinishBirth, Opcode::TryFinishBirth };
    static constexpr OpcodeSet readsOfFields { Opcode::GetSlot, Opcode::GetSlotOrUndefined, Opcode::PropGet };

    struct Contents {
        ValueID kindOfHolder;
        PropertyKeyID key;
        // None for Decimals.
        ValueID kindHeld;
    };

    // It is alive where a holder may yet show what it has under the key.
    struct View {
        uint32_t root;
        PropertyKeyID key;
        Candidate liveness;
    };

    ValueID kindOf(ValueID value) const { return value ? m_kindsOfHolders.get(value.index()) : ValueID(); }

    bool isOrHoldsDecimal(ValueID value) const
    {
        const Operation& made = m_code.at(underlyingCellOf(m_code, value));
        return m_runs.isLikelyDecimal(value) || (made.opcode == Opcode::NewObject && std::ranges::any_of(made.valuesOperands(), [&](ValueID held) { return held && m_runs.isLikelyDecimal(held); }));
    }

    static bool onlyWritesField(const Operation& store)
    {
        return (store.opcode == Opcode::PutSlot || store.opcode == Opcode::PutSlotOrAdd) && store.level() == KnowledgeLevel::Proven && !store.traits().mayRunOtherCode();
    }

    void forEachValueLaidBy(ValueID access, NOESCAPE const ScopedLambda<void(PropertyKeyID, ValueID)>& functor) const
    {
        const Operation& operation = m_code.at(access);
        if (operation.opcode != Opcode::NewObject)
            return functor(operation.key(), operation.valueOperand());
        for (size_t place = 0; place < operation.fields().size(); ++place)
            functor(m_plan.slots().keyOf(m_program, { operation.layout(), operation.fields()[place] }), operation.valuesOperands()[place]);
    }

    bool lays(ValueID access, PropertyKeyID key) const
    {
        bool result = false;
        forEachValueLaidBy(access, [&](PropertyKeyID laid, ValueID value) {
            result |= laid == key && !(m_types.at(m_code.at(value).type).primitives & Primitive::Absent);
        });
        return result;
    }

    bool mayBeMadeInOlderCell(const Operation& birth) const
    {
        LayoutKind kind = m_program.at(birth.layout()).kind;
        const PlannedLayout& layout = m_plan.layout(birth.layout());
        const Block& home = m_code.at(birth.block());
        bool hasOnePrototype = !birth.prototypeOperand() && (kind == LayoutKind::Record || (kind == LayoutKind::Instance && m_plan.slots().hasDirectInstances(birth.layout())));
        if (!home.isInLoop || home.frequency != BlockFrequency::Normal || !hasOnePrototype || birth.storage() != AllocationStorage::Heap || std::ranges::contains(birth.valuesOperands(), ValueID()))
            return false;
        // A read of these hands the object on.
        return !layout.environmentOfDeferredClosures && std::ranges::none_of(layout.slots, &PlacedSlot::holdsAccessor);
    }

    ValueID noteContentsOf(ValueID birth, ValueID access)
    {
        const Operation& made = m_code.at(birth);
        auto alike = std::ranges::find_if(m_kinds, [&](ValueID kind) {
            return m_code.at(kind).layout() == made.layout() && std::ranges::equal(m_code.at(kind).fields(), made.fields());
        });
        ValueID kind = alike == m_kinds.end() ? ValueID() : *alike;
        // They are searched one by one.
        constexpr size_t mostOfEach = 32;
        forEachValueLaidBy(access, [&](PropertyKeyID key, ValueID value) {
            if (std::max(m_kinds.size(), m_contents.size()) == mostOfEach || (!kindOf(value) && !m_runs.isLikelyDecimal(value)))
                return;
            if (!kind)
                m_kinds.append(kind = birth);
            bool mayHaveObject = kindOf(value) || m_runs.makesDecimal(m_runs.originOf(value)) || m_code.at(m_runs.originOf(value)).opcode == Opcode::Parameter;
            if (mayHaveObject && !findContents(kind, key) && !std::ranges::contains(m_fieldsLeftAlone, FieldOfAccess { access, key }))
                m_contents.append({ kind, key, kindOf(value) });
        });
        return kind;
    }

    void noteWhatIsLaidBy(ValueID access, ValueID holder)
    {
        Vector<ValueID> valuesLetGo { holder };
        forEachValueLaidBy(access, [&](PropertyKeyID key, ValueID value) {
            const Candidate* laid = find(value);
            const Contents* contents = findContents(kindOf(holder), key);
            // The collector may know the holder, and find a later cell there while the program runs. Nor does one lead back to itself.
            bool isNoEarlierCell = laid && laid->kindOfHolder && laid->root >= find(holder)->root;
            if (!laid || laid->place || isNoEarlierCell || !contents || contents->kindHeld != laid->kindOfHolder || std::ranges::contains(m_fieldsLeftAlone, FieldOfAccess { access, key }))
                valuesLetGo.append(value);
        });
        forEachValueLaidBy(access, [&](PropertyKeyID key, ValueID value) {
            if (!valuesLetGo.contains(value))
                m_accessesToContents.append({ access, holder, key, value });
        });
    }

    bool isLaidBy(ValueID access, ValueID value) const
    {
        return std::ranges::any_of(m_accessesToContents, [&](const AccessToContents& laid) { return laid.access == access && laid.value == value; });
    }

    bool leavesObjectOf(ValueID operand, ValueID reader) const
    {
        if (m_readersThatLeaveObject.get(reader.index()) || isLaidBy(reader, operand))
            return true;
        return m_storesIntoHolders.contains(std::pair { reader, operand }) && m_code.at(reader).valueOperand() != operand;
    }

    const Contents* findContents(ValueID kind, PropertyKeyID key) const LIFETIME_BOUND
    {
        auto found = std::ranges::find_if(m_contents, [&](const Contents& contents) { return contents.kindOfHolder == kind && contents.key == key; });
        return found == m_contents.end() ? nullptr : &*found;
    }

    bool isNameOf(const Candidate& root, ValueID value)
    {
        const Candidate* name = find(value);
        return name && name->root == root.root;
    }

    bool letsGoOf(const Candidate& root, ValueID reader)
    {
        bool result = m_code.at(reader).traits().maySuspend();
        m_code.at(reader).forEachChild([&](ValueID operand) {
            result |= isNameOf(root, operand) && !leavesObjectOf(operand, reader);
        });
        return result;
    }

    struct Found {
        bool onSome { false };
        bool onAll { true };
    };

    // The test is asked about no value where the end of a block lets the object go.
    Found findOnWaysFrom(const Candidate& birth, BlockID block, size_t numberAhead, NOESCAPE const ScopedLambda<bool(ValueID)>& test)
    {
        constexpr Found unknown { .onSome = true, .onAll = false };
        if (!m_searchesLeft)
            return unknown;
        --m_searchesLeft;
        Found found;
        BitVector isPending;
        Vector<std::pair<BlockID, size_t>> pending { { block, numberAhead } };
        while (!pending.isEmpty()) {
            auto [reached, end] = pending.takeLast();
            size_t begin = reached == birth.home ? birth.position : 0;
            if (std::ranges::any_of(m_code.valuesOf(reached).first(end).subspan(begin), std::cref(test))) {
                found.onSome = true;
                continue;
            }
            if (reached == birth.home) {
                found.onAll = false;
                continue;
            }
            // What comes round has not been looked at yet.
            if (m_code.at(reached).isLoopHead)
                return unknown;
            for (auto [predecessor, way] : m_waysIn[reached.index()]) {
                bool letsGo = std::ranges::any_of(m_code.at(way).arguments(), [&](ValueID argument) { return isNameOf(birth, argument); });
                m_code.at(predecessor).terminator.forEachChild([&](ValueID operand) { letsGo |= isNameOf(birth, operand); });
                // It may be left anywhere.
                found.onAll &= way != m_code.handlerOf(predecessor);
                if (letsGo && test(ValueID()))
                    found.onSome = true;
                else if (!isPending.set(predecessor.index()))
                    pending.append({ predecessor, m_code.valuesOf(predecessor).size() });
            }
        }
        return found;
    }

    // What is laid in another holder leaves with that one.
    bool mayHaveLeft(const Candidate& birth, BlockID block, size_t numberAhead)
    {
        return findOnWaysFrom(birth, block, numberAhead, [&](ValueID ahead) {
            return !ahead || letsGoOf(birth, ahead) || (m_stores.get(ahead.index()) && isNameOf(birth, m_code.at(ahead).valueOperand())) || std::ranges::any_of(m_accessesToContents, [&](const AccessToContents& laid) { return laid.access == ahead && isNameOf(birth, laid.value); });
        }).onSome;
    }

    bool hasFieldOrIsLetGo(const Candidate& birth, PropertyKeyID key, BlockID block, size_t numberAhead)
    {
        return lays(birth.value, key) || findOnWaysFrom(birth, block, numberAhead, [&](ValueID ahead) {
            return ahead && (letsGoOf(birth, ahead) || (onlyWritesField(m_code.at(ahead)) && isNameOf(birth, m_code.at(ahead).objectOperand()) && lays(ahead, key)));
        }).onAll;
    }

    // Else it may go on to a getter.
    bool findsFieldOf(const Candidate& holder, BlockID block, size_t place)
    {
        const Operation& read = m_code.at(m_code.valuesOf(block)[place]);
        if (!readsOfFields.contains(read.opcode) || (read.opcode == Opcode::PropGet && read.isFreeName()))
            return false;
        bool staysInObject = read.opcode == Opcode::GetSlot || (read.opcode == Opcode::GetSlotOrUndefined && !read.looksAboveEmptySlot());
        if (staysInObject && read.level() == KnowledgeLevel::Proven && !read.traits().mayRunOtherCode())
            return true;
        if (const Candidate& root = m_candidates[holder.root]; root.isResult())
            return hasFieldOrIsLetGo(root, read.key(), block, place);
        if (!m_plan.slots().findField(m_program, m_code.at(holder.kindOfHolder).layout(), read.key()))
            return false;
        m_fieldsCountedOn.appendIfNotContains(FieldOfAccess { holder.kindOfHolder, read.key() });
        return true;
    }

    void requireFieldsOf(Candidate& holder, BlockID block, size_t numberAhead)
    {
        const Candidate& root = m_candidates[holder.root];
        for (auto [kind, key] : m_fieldsCountedOn)
            holder.isRefused |= kind == holder.kindOfHolder && root.isResult() && !hasFieldOrIsLetGo(root, key, block, numberAhead);
    }

    void noteReadOfContents(const Candidate& holder, BlockID block, uint32_t position, ValueID reader = { })
    {
        bool leavesHolder = reader && leavesObjectOf(holder.value, reader) && !isLaidBy(reader, holder.value);
        if (!holder.kindOfHolder || (leavesHolder && !readsOfFields.contains(m_code.at(reader).opcode)))
            return;
        for (const Contents& contents : m_contents) {
            if (contents.kindOfHolder != holder.kindOfHolder || (leavesHolder && m_code.at(reader).key() != contents.key))
                continue;
            size_t place = m_views.findIf([&](const View& view) { return view.root == holder.root && view.key == contents.key; });
            if (place == notFound) {
                const Candidate& root = m_candidates[holder.root];
                place = m_views.size();
                m_views.append({ holder.root, contents.key, { root.value, root.home, root.position, 0 } });
            }
            noteRead(m_views[place].liveness, block, position);
        }
    }

    bool mayShowSomethingAt(const View& view, const Candidate& result)
    {
        const Candidate& root = m_candidates[view.root];
        return !root.isResult() || lays(root.value, view.key) || findOnWaysFrom(root, result.home, result.position - 1, [&](ValueID ahead) {
            return ahead && onlyWritesField(m_code.at(ahead)) && m_code.at(ahead).key() == view.key;
        }).onSome;
    }

    void noteHoldersAround(Candidate& group, const AccessToContents& laid, unsigned depthLeft = 2)
    {
        Candidate& holders = groupOf(laid.holder);
        group.isRefused |= &holders == &group || !depthLeft;
        group.isInStoredHolder |= !!holders.place;
        if (group.isRefused)
            return;
        auto leadsToGroup = [&](const View& view) {
            return view.key == laid.key && &groupOf(m_candidates[view.root]) == &holders;
        };
        for (size_t view = 0; view < m_views.size(); ++view) {
            if (leadsToGroup(m_views[view]))
                group.viewsThatLeadToGroup.set(view);
        }
        for (Candidate& candidate : m_candidates) {
            if (&groupOf(candidate) == &holders) {
                group.blocksThatLetGo.merge(candidate.blocksThatLetGo);
                group.edgesThatLetGo.merge(candidate.edgesThatLetGo);
            }
            group.isRefused |= candidate.isResult() && &groupOf(candidate) == &group && std::ranges::any_of(m_views, [&](const View& view) {
                return leadsToGroup(view) && isAliveBehind(view.liveness, candidate.home, candidate.position) && mayShowSomethingAt(view, candidate);
            });
        }
        for (const AccessToContents& around : m_accessesToContents) {
            if (around.laysValue() && &groupOf(around.value) == &holders)
                noteHoldersAround(group, around, depthLeft - 1);
        }
    }

    // In the block of the result, through the objects in which it is laid.
    ValueID findStoreThatShows(const Candidate& result)
    {
        for (const AccessToContents& laid : m_accessesToContents) {
            const Candidate& holder = m_candidates[find(laid.holder)->root];
            bool isLaid = laid.laysValue() && (result.kindOfHolder ? isNameOf(result, laid.value) : m_runs.originOf(laid.value) == result.value);
            if (!isLaid || holder.home != result.home)
                continue;
            if (!holder.place)
                return findStoreThatShows(holder);
            auto& storesOfPlace = placeOf(holder).stores;
            return storesOfPlace[storesOfPlace.findIf([&](ValueID store) { return isNameOf(holder, m_code.at(store).valueOperand()); })];
        }
        return { };
    }

    struct StoredValue {
        ValueID value;
        uint32_t place;
        bool waitsForStore;
    };

    const StoredValue* findStored(ValueID value) const LIFETIME_BOUND
    {
        auto found = std::ranges::find(m_storedValues, value, &StoredValue::value);
        return found == m_storedValues.end() ? nullptr : &*found;
    }

    bool mayStoreToPlace(const Operation& operation) const
    {
        if (!stores.contains(operation.opcode) || (accessesToSlots.contains(operation.opcode) && (operation.level() != KnowledgeLevel::Proven || kindOf(operation.objectOperand()))))
            return false;
        // Built-in functions look under the other names.
        return !hasName(operation) || (!liesInThread(operation.key()) && m_program.nameClassOf(operation.key()) == NameClass::Ordinary);
    }

    static bool hasName(const Operation& store) { return accessesToSlots.contains(store.opcode) || store.opcode == Opcode::PutStaticField; }

    // Where the tests in front of the store have failed. It gets another object.
    bool standsInForStoreOf(ValueID value, ValueID reader) const
    {
        const Operation& operation = m_code.at(reader);
        return operation.opcode == Opcode::PropSet && operation.objectOperand() != value && m_code.at(operation.block()).frequency != BlockFrequency::Normal;
    }

    ValueID holderOf(const Operation& access) const
    {
        if (accessesToVariables.contains(access.opcode))
            return { };
        return onlyValueNamedBy(accessesToSlots.contains(access.opcode) ? access.objectOperand() : access.environmentOperand());
    }

    // An accumulator that is handed back as it came.
    ValueID onlyValueNamedBy(ValueID name, unsigned depthLeft = 3) const
    {
        ValueID parameter = m_runs.originOf(name);
        if (!depthLeft || m_code.at(parameter).opcode != Opcode::Parameter)
            return parameter;
        ValueID only;
        ValueID last;
        size_t numberOfWays = 0;
        bool isAlone = true;
        forEachArgumentFor(parameter, [&](ValueID argument) {
            ++numberOfWays;
            if (!isAlone || m_runs.originOf(argument) == parameter || std::exchange(last, argument) == argument)
                return;
            if (ValueID named = onlyValueNamedBy(argument, depthLeft - 1); named != parameter)
                isAlone = named == (only ? only : only = named);
        });
        BlockID block = m_code.blockOf(parameter);
        return isAlone && only && numberOfWays == m_waysIn[block.index()].size() && !m_code.at(block).isEntry ? only : parameter;
    }

    bool isSamePlace(ValueID access, ValueID store) const
    {
        const Operation& one = m_code.at(access);
        const Operation& other = m_code.at(store);
        if (accessesToVariables.contains(other.opcode))
            return accessesToVariables.contains(one.opcode) && one.variable() == other.variable();
        if (accessesToSlots.contains(other.opcode))
            return accessesToSlots.contains(one.opcode) && one.key() == other.key() && holderOf(one) == holderOf(other);
        return accessesToEnvironments.contains(one.opcode) && one.layout() == other.layout() && one.field() == other.field() && holderOf(one) == holderOf(other);
    }

    bool maySeeWhatIsStoredBy(ValueID store, ValueID value) const
    {
        static constexpr AbstractHeapSet heapsOfPlaces { AbstractHeap::ObjectFields, AbstractHeap::EnvironmentFields, AbstractHeap::ModuleVariables };
        EffectTraits traits = m_code.at(value).traits();
        if (traits.mayRunOtherCode() || !traits.mayTouchMemory())
            return traits.mayRunOtherCode();
        if (m_runs.isLiteral(value))
            return false;
        // The namespace of a module answers with its variables.
        Effects effects = m_effectsOf(value);
        return effects.reads.contains(AbstractHeap::NamedProperties) || effects.reads.overlapsWithin(heapsOfPlaces, m_effectsOf(store).writes);
    }

    bool keepsNothingThatItSees(ValueID value) const
    {
        const Operation& operation = m_code.at(value);
        if (operation.traits().mayRunOtherCode() || operation.traits().mayWriteObservableState())
            return false;
        if (!m_code.useCountOf(value))
            return true;
        if (const Type& type = m_types.at(operation.type); operation.representation != Representation::Void && type.isJavaScriptValue() && !type.hasObjects())
            return true;
        ValueID user = m_code.useCountOf(value) == 1 ? m_code.onlyUserOf(value) : ValueID();
        return user && tests.contains(m_code.at(user).opcode);
    }

    // No site answers with a variable. It may answer for a getter with the field that it returns.
    bool mayReadByNameWhatIsStoredBy(ValueID store, const Operation& read) const
    {
        const Operation& operation = m_code.at(store);
        if (!hasName(operation))
            return false;
        return read.key() == operation.key() || (m_plan.fieldsReadByGetters().maskUnder(m_program, read.key()) & maskOf(m_program, MemoryLocation::objectField(operation.key())));
    }

    static bool readsNoProperty(InlineBuiltin builtin)
    {
        switch (familyOf(builtin)) {
        case InlineBuiltinFamily::ArrayBuiltin:
        case InlineBuiltinFamily::ArrayStorageBuiltin:
        case InlineBuiltinFamily::HashTableBuiltin:
        case InlineBuiltinFamily::MapSetBuiltin:
        case InlineBuiltinFamily::MathBuiltin:
        case InlineBuiltinFamily::DateBuiltin:
        case InlineBuiltinFamily::StringBuiltin:
            return true;
        default:
            return false;
        }
    }

    // As a rule it calls nothing that runs other code.
    bool findsByOtherCodeAlone(ValueID store, ValueID value) const
    {
        const Operation& operation = m_code.at(value);
        // Else what it is known to call is among its own effects.
        bool mayRunOtherCode = operation.traits().mayRunOtherCode();
        switch (operation.opcode) {
        case Opcode::Call:
        case Opcode::Construct:
        case Opcode::CallBuiltin:
            return mayRunOtherCode && m_runs.isLikelyInRun(value);
        case Opcode::GetArrayElement:
        case Opcode::PutArrayElement:
            return (mayRunOtherCode || operation.level() == KnowledgeLevel::Proven) && isProvenToBeList(m_types, m_code.at(operation.arrayOperand()).type);
        case Opcode::GetTypedArrayElement:
        case Opcode::PutTypedArrayElement:
        case Opcode::GetGlobalBinding:
            return true;
        case Opcode::PutSlot:
        case Opcode::PutSlotOrAdd:
            return mayRunOtherCode || operation.level() == KnowledgeLevel::Proven;
        case Opcode::CallInline:
            return !mayRunOtherCode && readsNoProperty(operation.inlineBuiltin());
        case Opcode::PropGet:
            // That of a table is a getter.
            if (operation.isFreeName() || operation.key() == m_program.keyOf(BuiltinNames::size))
                return false;
            [[fallthrough]];
        case Opcode::GetSlot:
        case Opcode::GetSlotOrUndefined:
            if (!mayRunOtherCode && (operation.opcode == Opcode::PropGet || operation.level() != KnowledgeLevel::Proven))
                return false;
            [[fallthrough]];
        case Opcode::GetStaticFieldOrAbsent:
        case Opcode::GetValueAtSiteOrAbsent:
            return !mayReadByNameWhatIsStoredBy(store, operation);
        default:
            return mayRunOtherCode && effectRuleOf(operation.opcode) == EffectRule::Operator;
        }
    }

    // Between a value and the store that follows in its block.
    ValueID findLastThatSees(ValueID store, ValueID made) const
    {
        std::span<const ValueID> values = m_code.valuesOf(m_code.blockOf(store));
        for (size_t index = std::ranges::find(values, store) - values.begin(); values[--index] != made;) {
            if (m_code.at(values[index]).traits().mayExitSideways() || maySeeWhatIsStoredBy(store, values[index]))
                return values[index];
        }
        return { };
    }

    // What is read from the place ahead of the store leads to the older value for as long as it is alive.
    ValueID findLastThatSeesThroughNames(Candidate& result, ValueID lastThatSeesPlace, ValueID store)
    {
        Candidate& group = groupOf(result);
        Vector<const Candidate*> names;
        for (Candidate& name : m_candidates) {
            if (name.isOtherName && &groupOf(name) == &group)
                names.append(&name);
        }
        for (size_t view : group.viewsThatLeadToGroup) {
            if (!m_candidates[m_views[view].root].isResult())
                names.append(&m_views[view].liveness);
        }
        std::span<const ValueID> values = m_code.valuesOf(result.home);
        size_t index = std::ranges::find(values, store) - values.begin();
        while (values[index] != lastThatSeesPlace && std::ranges::none_of(names, [&](const Candidate* name) { return isAliveBehind(*name, result.home, index); }))
            --index;
        return values[index];
    }

    void forEachArgumentFor(ValueID parameter, NOESCAPE const ScopedLambda<void(ValueID)>& functor) const
    {
        BlockID block = m_code.blockOf(parameter);
        std::span<const ValueID> parameters = m_code.at(block).parameters();
        size_t index = std::ranges::find(parameters, parameter) - parameters.begin();
        for (auto [predecessor, way] : m_waysIn[block.index()]) {
            if (std::span<const ValueID> arguments = m_code.at(way).arguments(); index < arguments.size() && arguments[index])
                functor(arguments[index]);
        }
    }

    bool findWhatWaitsIn(ValueID value, uint32_t place, BitVector& parametersMet)
    {
        if (const StoredValue* known = findStored(value))
            return known->place == place;
        if (!m_runs.isLikelyDecimal(value))
            return false;
        if (!m_runs.makesDecimal(value)) {
            if (m_code.at(value).opcode != Opcode::Parameter || parametersMet.set(value.index()) || (m_types.at(m_code.at(value).type).primitives & Primitive::Absent))
                return false;
            if (const Block& block = m_code.at(m_code.blockOf(value)); block.isEntry || block.isHandlerBlock() || block.isLoopHead)
                return false;
            bool someWait = false;
            forEachArgumentFor(value, [&](ValueID argument) {
                someWait |= findWhatWaitsIn(argument, place, parametersMet);
            });
            if (!someWait)
                return false;
        }
        m_storedValues.append({ value, place, true });
        return true;
    }

    void joinNamesIn(Candidate& parameter)
    {
        bool takesOthers = false;
        forEachArgumentFor(parameter.value, [&](ValueID value) {
            if (Candidate* argument = find(value)) {
                takesOthers |= !argument->place;
                parameter.place = argument->place;
            }
        });
        // Elsewhere nothing is forgotten.
        if (takesOthers || (parameter.place && !placeOf(parameter).blocksBetween.get(parameter.home.index())))
            parameter.place = 0;
        parameter.isOtherName = parameter.place;
    }

    uint32_t placeReadBy(BlockID block, ValueID value) const
    {
        const Operation& read = m_code.at(value);
        if (stores.contains(read.opcode) || (read.representation != Representation::JSValue && !kindOf(value)))
            return 0;
        uint32_t place = m_places.findIf([&](const Place& place) { return place.blocksBetween.get(block.index()) && place.kindHeld == kindOf(value) && isSamePlace(value, place.stores[0]); }) + 1;
        return place && !keepsNothingThatItSees(value) ? place : 0;
    }

    void findWhatFinds(uint32_t number, Candidate& first)
    {
        Place& place = m_places[number - 1];
        auto noteThatItIsFoundAt = [&](BlockID block, uint32_t position, ValueID finder) {
            for (const StoredValue& stored : m_storedValues) {
                if (Candidate& candidate = *find(stored.value); stored.place == number && stored.waitsForStore && stored.value != finder)
                    candidate.isRefused |= isAliveBehind(candidate, block, position);
            }
        };
        ValueID store = place.stores[0];
        // Another one is another place.
        ValueID holder = holderOf(m_code.at(store));
        for (BlockID id : m_order) {
            if (!place.blocksBetween.get(id.index()))
                continue;
            const Block& block = m_code.at(id);
            std::span<const ValueID> values = m_code.valuesOf(id);
            if (block.isHandlerBlock() || (holder && std::ranges::contains(block.parameters(), holder)) || place.headsThatFind.get(id.index())) {
                place.headsThatFind.set(id.index());
                first.blocksThatLetGo.set(id.index());
                noteThatItIsFoundAt(id, 0, { });
            }
            if (block.terminator.kind == TerminatorKind::TryCallInline) {
                noteThatItIsFoundAt(id, values.size(), { });
                if (!readsNoProperty(block.terminator.inlineBuiltin())) {
                    place.endsThatFind.set(id.index());
                    first.blocksThatLetGo.set(id.index());
                }
            }
            for (uint32_t index = 0; index < values.size(); ++index) {
                ValueID value = values[index];
                Candidate* candidate = find(value);
                bool isOfGroup = candidate && candidate->isOtherName && &groupOf(*candidate) == &first;
                if (value != holder && (isOfGroup || !maySeeWhatIsStoredBy(store, value) || keepsNothingThatItSees(value)))
                    continue;
                bool isLeftToCalls = value != holder && findsByOtherCodeAlone(store, value);
                if (isLeftToCalls && !m_code.at(value).traits().mayRunOtherCode())
                    continue;
                noteThatItIsFoundAt(id, index + 1, value);
                if (isLeftToCalls)
                    continue;
                place.operationsThatFind.append(value);
                first.blocksThatLetGo.set(id.index());
            }
        }
    }

    // They leave the words in the frame ahead of the object. A value that is often dropped does better with an object by itself.
    void findWaysThatDrop(Candidate& candidate)
    {
        Place& place = placeOf(candidate);
        auto lookAtWaysOutOf = [&](BlockID block) {
            if (!isAliveBehind(candidate, block, m_code.valuesOf(block).size()))
                return;
            m_code.forEachEdgeOf(block, [&](EdgeID, const Edge& edge) {
                if (candidate.isAliveAtHead.get(edge.to.index()) || std::ranges::contains(edge.arguments(), candidate.value) || !place.blocksBetween.get(edge.to.index()))
                    return;
                place.headsThatFind.set(edge.to.index());
                // The code may jump over a block that does nothing.
                bool doesNothing = std::ranges::all_of(m_code.valuesOf(edge.to), [&](ValueID value) { return m_code.at(value).opcode == Opcode::CheckProof; });
                candidate.isRefused |= (doesNothing || m_code.at(edge.to).frequency == BlockFrequency::Normal) && !m_code.at(edge.to).isHandlerBlock();
            });
        };
        lookAtWaysOutOf(candidate.home);
        for (size_t block : candidate.isAliveAtHead)
            lookAtWaysOutOf(BlockID(block));
    }

    bool waitsUnseen(const Candidate& candidate)
    {
        BitVector blocksElsewhere = candidate.isAliveAtHead;
        blocksElsewhere.exclude(placeOf(candidate).blocksBetween);
        // Some loops are laid out with what follows them, and without code for Decimals.
        for (size_t block : candidate.isAliveAtHead) {
            if (m_code.at(BlockID(block)).isLoopHead)
                return false;
        }
        return blocksElsewhere.isEmpty() && std::ranges::none_of(m_candidates, [&](const Candidate& other) {
            return other.place == candidate.place && other.isOtherName && isAliveBehind(candidate, other.home, other.position);
        });
    }

    Candidate* find(ValueID value)
    {
        if (!value)
            return nullptr;
        auto found = m_indices.find(value.index());
        return found == m_indices.end() ? nullptr : &m_candidates[found->value];
    }

    Candidate& groupOf(Candidate& candidate)
    {
        Candidate* root = &candidate;
        while (&m_candidates[root->group] != root)
            root = &m_candidates[root->group];
        candidate.group = root->group;
        return *root;
    }

    Candidate& groupOf(ValueID value) { return groupOf(*find(value)); }

    uint32_t lastPositionThatTakes(BlockID from, EdgeID way) const
    {
        const Terminator& terminator = m_code.at(from).terminator;
        bool isTakenByValuesOnly = way == m_code.handlerOf(from) && terminator.kind == TerminatorKind::Jump && !sweptTerminatorMayThrowToHandler(m_code, terminator);
        return isTakenByValuesOnly ? m_code.valuesOf(from).size() : behindAllValues;
    }

    void noteRead(Candidate& candidate, BlockID block, uint32_t position)
    {
        candidate.reads.append({ block, position });
        Vector<BlockID> pending { block };
        while (!pending.isEmpty()) {
            BlockID reached = pending.takeLast();
            if (reached == candidate.home || candidate.isAliveAtHead.set(reached.index()))
                continue;
            for (auto [predecessor, way] : m_waysIn[reached.index()]) {
                if (uint32_t last = lastPositionThatTakes(predecessor, way); last != behindAllValues)
                    candidate.reads.append({ predecessor, last });
                else
                    candidate.isAliveAtEnd.set(predecessor.index());
                pending.append(predecessor);
            }
        }
    }

    enum class Ways : bool { Usual, All };
    bool someWayRoundAvoids(const BitVector& loop, BlockID home, Ways ways, BitVector blocks, const BitVector& edges) const
    {
        if (blocks.get(home.index()))
            return false;
        Vector<BlockID> pending { home };
        while (!pending.isEmpty()) {
            for (auto [predecessor, way] : m_waysIn[pending.takeLast().index()]) {
                if (!loop.get(predecessor.index()) || edges.get(way.index()) || (ways == Ways::Usual && m_code.at(predecessor).frequency != BlockFrequency::Normal))
                    continue;
                if (predecessor == home)
                    return true;
                if (!blocks.set(predecessor.index()))
                    pending.append(predecessor);
            }
        }
        return false;
    }

    bool isReadBehindItsRun(const Candidate& candidate) const
    {
        std::optional<DecimalRun> run = m_runs.find(candidate.home, m_code.valuesOf(candidate.home).subspan(candidate.position - 1), { }, ReusedDecimals());
        return run && run->parts.first().isReadBehindRun;
    }

    // A loop that makes a value and lets the object go in each turn loses by it, which is made up for by a loop inside.
    bool isWorthIt(std::span<Candidate* const> group) const
    {
        BitVector blocksThatLetGo;
        BitVector edgesThatLetGo;
        for (const LiveAtSuspension& record : m_code.suspensions())
            blocksThatLetGo.set(m_code.blockOf(record.suspension).index());
        for (const Candidate* candidate : group) {
            blocksThatLetGo.merge(candidate->blocksThatLetGo);
            edgesThatLetGo.merge(candidate->edgesThatLetGo);
        }

        Vector<BlockID> gains;
        Vector<std::pair<Candidate*, const BitVector*>> losses;
        for (Candidate* candidate : group) {
            if (candidate->isRefused)
                return false;
            size_t place = m_innermostLoops[candidate->home.index()];
            if (!candidate->isResult() || place == notFound || m_code.at(candidate->home).frequency != BlockFrequency::Normal)
                continue;
            const BitVector& loop = m_loops[place];
            Ways ways = someWayRoundAvoids(loop, candidate->home, Ways::Usual, { }, { }) ? Ways::Usual : Ways::All;
            if (!someWayRoundAvoids(loop, candidate->home, ways, blocksThatLetGo, edgesThatLetGo))
                losses.append({ candidate, &loop });
            else if (group.size() > 1 || candidate->place || candidate->kindOfHolder || !candidate->isAliveAtHead.isEmpty() || isReadBehindItsRun(*candidate))
                gains.append(candidate->home);
        }
        for (auto [candidate, loop] : losses)
            candidate->loses = std::ranges::none_of(gains, [&](BlockID block) { return loop->get(block.index()); });
        return !gains.isEmpty() && std::ranges::none_of(group, &Candidate::loses);
    }

    static bool isAliveBehind(const Candidate& candidate, BlockID block, uint32_t position)
    {
        if (candidate.home == block ? candidate.position > position : !candidate.isAliveAtHead.get(block.index()))
            return false;
        return candidate.isAliveAtEnd.get(block.index()) || std::ranges::any_of(candidate.reads, [&](auto& read) {
            return read.first == block && read.second > position;
        });
    }

    static bool takeTurns(std::span<Candidate* const> group)
    {
        return std::ranges::none_of(group, [&](const Candidate* candidate) {
            return !candidate->isOtherName && std::ranges::any_of(group, [&](const Candidate* other) {
                return other != candidate && isAliveBehind(*other, candidate->home, candidate->position);
            });
        });
    }

    const Program& m_program;
    const Plan& m_plan;
    const TypeArena& m_types;
    const Code& m_code;
    const DecimalRuns& m_runs;
    std::span<const BlockID> m_order;
    const ScopedLambda<Effects(ValueID)>& m_effectsOf;
    Vector<Candidate> m_candidates;
    HashMap<uint32_t, uint32_t, DefaultHash<uint32_t>, WTF::UnsignedWithZeroKeyHashTraits<uint32_t>> m_indices;
    HashMap<uint32_t, ValueID, DefaultHash<uint32_t>, WTF::UnsignedWithZeroKeyHashTraits<uint32_t>> m_kindsOfHolders;
    BitVector m_decimalsReadFromHolders;
    Vector<ValueID> m_kinds;
    Vector<Contents> m_contents;
    Vector<AccessToContents> m_accessesToContents;
    Vector<View> m_views;
    std::span<const FieldOfAccess> m_fieldsLeftAlone;
    Vector<FieldOfAccess> m_fieldsCountedOn;
    Vector<std::pair<ValueID, ValueID>> m_storesIntoHolders;
    unsigned m_searchesLeft { 256 };
    Vector<Place> m_places;
    Vector<StoredValue> m_storedValues;
    Vector<std::pair<ValueID, uint32_t>> m_endsOfWaits;
    Vector<std::pair<Candidate*, Candidate*>> m_namesPassedToJoins;
    Vector<std::pair<ValueID, ValueID>> m_lastThatSeeBehindResults;
    BitVector m_stores;
    BitVector m_readersThatLeaveObject;
    Vector<Vector<std::pair<BlockID, EdgeID>>> m_waysIn;
    Vector<BitVector> m_loops;
    Vector<size_t> m_innermostLoops;
};

} // anonymous namespace

ReusedDecimals::ReusedDecimals(const Inputs& inputs)
{
    using Candidate = FinderOfReusedDecimals::Candidate;
    if (!inputs.runs.mayFindSome())
        return;
    // What is stored by them may have an object by itself.
    BitVector storesLeftAlone;
    constexpr unsigned attemptsToKeepSomeStores = 2;
    constexpr unsigned attemptsWithStores = 5;
    BitVector birthsLeftAlone;
    Vector<FinderOfReusedDecimals::FieldOfAccess> fieldsLeftAlone;
    unsigned attemptsWithHoldersLeft = inputs.collectorMayFindValuesAnyTime ? 0 : 4;
    for (unsigned attempt = 0; ;) {
        FinderOfReusedDecimals finder(inputs);
        finder.findWaysIn();
        finder.findLoops(inputs.dominates);
        if (attemptsWithHoldersLeft)
            finder.findHolders(birthsLeftAlone, fieldsLeftAlone.span(), storesLeftAlone);
        if (attempt < attemptsWithStores)
            finder.findStores(storesLeftAlone);
        Vector<Vector<Candidate*>> groups;
        BitVector reusedValues;
        if (finder.findCandidates()) {
            finder.findReads();
            finder.findGroups();
            finder.findGroupsOfPlaces();
            finder.findGroupsOfContents();
            finder.forEachGroupWorthIt([&](auto group) {
                groups.constructAndAppend(group);
                for (Candidate* candidate : group)
                    reusedValues.set(candidate->value.index());
                if (group.front()->place)
                    finder.placeOf(*group.front()).hasObject = true;
            });
        } else if (finder.hasHolders()) {
            attemptsWithHoldersLeft = 0;
            continue;
        }
        if (finder.leaveAloneHoldersWithoutObject(reusedValues, birthsLeftAlone, fieldsLeftAlone)) {
            --attemptsWithHoldersLeft;
            continue;
        }
        if (finder.leaveAloneStoresWithoutObject(storesLeftAlone, static_cast<FinderOfReusedDecimals::Blame>(attempt++ < attemptsToKeepSomeStores)))
            continue;

        m_values = WTF::move(reusedValues);
        for (auto& group : groups) {
            m_holders.set(m_numberOfObjects, !!group.first()->kindOfHolder);
            if (finder.isStored(*group.first()))
                m_storedObjects.set(m_numberOfObjects);
            for (Candidate* candidate : group) {
                m_objects.append({ candidate->value, m_numberOfObjects });
                if (candidate->waitsForStore)
                    m_valuesThatWait.set(candidate->value.index());
            }
            if (group.first()->place) {
                auto note = [&](ObjectsByIndex& objects, uint32_t index) { objects.add(index, BitVector()).iterator->value.set(m_numberOfObjects); };
                auto& place = finder.placeOf(*group.first());
                for (ValueID operation : place.operationsThatFind)
                    note(m_foundByOperations, operation.index());
                for (size_t block : place.headsThatFind)
                    note(m_foundAtHeads, block);
                for (size_t block : place.endsThatFind)
                    note(m_foundAtEnds, block);
                for (size_t block : place.blocksBetween)
                    note(m_foundByOtherCode, block);
            }
            ++m_numberOfObjects;
        }
        for (auto& laid : finder.accessesToContents()) {
            if (!laid.laysValue())
                continue;
            m_operandsLeftByReaders.append({ laid.access, laid.value });
            m_heldByHolders.add(objectOf(laid.holder), BitVector()).iterator->value.set(objectOf(laid.value));
        }
        for (BitVector& objects : m_foundByOtherCode.values()) {
            for (unsigned depth = 0; depth < 2; ++depth) {
                for (size_t object : BitVector(objects))
                    objects.merge(objectsHeldBy(object));
            }
        }
        m_lastThatSeeBehindResults = finder.takeLastThatSeeBehindResults();
        for (auto [store, holder] : finder.storesIntoHolders()) {
            if (inputs.code.at(store).valueOperand() != holder)
                m_operandsLeftByReaders.append({ store, holder });
        }
        if (m_numberOfObjects)
            m_totals = finder.findTotals(m_values);
        m_readersThatLeaveObject = finder.takeReadersThatLeaveObject();
        m_endsOfWaits = finder.endsOfWaits();
        return;
    }
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
