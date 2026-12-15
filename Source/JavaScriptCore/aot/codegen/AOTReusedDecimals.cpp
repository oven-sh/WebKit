/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTReusedDecimals.h"

#if ENABLE(AOT)

#include "AOTArrayStorageForms.h"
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
        Vector<std::pair<BlockID, uint32_t>, 4> reads { };
        BitVector blocksThatLetGo { };
        BitVector edgesThatLetGo { };
        bool isRefused { false };
        // Of what was there before: it needs no turn.
        bool isOtherName { false };
        bool waitsForStore { false };
        bool loses { false };
        // From 1.
        uint32_t place { 0 };
        uint32_t groupWithoutPlace { 0 };

        bool isResult() const { return position && !isOtherName; }
    };

    struct Place {
        Vector<ValueID, 2> stores;
        // From a result that is stored there to the next one.
        BitVector blocksBetween { };
        Vector<ValueID, 8> operationsThatFind { };
        BitVector headsThatFind { };
        BitVector endsThatFind { };
        bool hasObject { false };
    };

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
        // Each operation is asked about each.
        constexpr size_t mostPlaces = 16;
        for (BlockID id : m_order) {
            std::span<const ValueID> values = m_code.valuesOf(id);
            for (uint32_t index = 0; m_code.at(id).isInLoop && index < values.size(); ++index) {
                ValueID store = values[index];
                if (storesLeftAlone.get(store.index()) || !mayStoreToPlace(m_code.at(store)))
                    continue;
                uint32_t place = std::min(m_places.findIf([&](const Place& place) { return isSamePlace(store, place.stores[0]); }), m_places.size()) + 1;
                if (place > mostPlaces)
                    continue;
                ValueID value = m_code.at(store).valueOperand();
                BitVector parametersMet;
                if (m_runs.makesDecimal(value) && !findStored(value) && followsUnseen(store, values.first(index)))
                    m_storedValues.append({ value, place, false });
                else if (!findWhatWaitsIn(value, place, parametersMet))
                    continue;
                if (place > m_places.size())
                    m_places.append({ });
                m_places[place - 1].stores.append(store);
                m_stores.set(store.index());
                m_readersThatLeaveObject.set(store.index());
            }
        }

        for (size_t place = 0; place < m_places.size(); ++place) {
            BitVector behind;
            BitVector ahead;
            Vector<BlockID, 16> pendingBehind;
            for (const StoredValue& stored : m_storedValues) {
                if (stored.place == place + 1)
                    pendingBehind.append(m_code.blockOf(stored.value));
            }
            Vector<BlockID, 16> pendingAhead = pendingBehind;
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
                if (const StoredValue* stored = findStored(value)) {
                    m_candidates.last().place = stored->place;
                    m_candidates.last().waitsForStore = stored->waitsForStore;
                }
                return m_candidates.last();
            };
            for (ValueID parameter : block.parameters()) {
                if (block.isEntry || block.isHandlerBlock() || !m_code.isNeeded(parameter) || !m_runs.isLikelyDecimal(parameter))
                    continue;
                if (Candidate& candidate = add(parameter, 0); !candidate.place && !block.isLoopHead && !m_places.isEmpty())
                    joinNamesIn(candidate);
            }
            std::span<const ValueID> values = m_code.valuesOf(id);
            for (uint32_t index = 0; index < values.size(); ++index) {
                ValueID value = values[index];
                const Operation& operation = m_code.at(value);
                if (m_runs.makesDecimal(value)) {
                    add(value, index + 1);
                    someAreMadeInLoops |= block.isInLoop;
                } else if (uint32_t place = placeReadBy(id, value)) {
                    Candidate& read = add(value, index + 1);
                    read.isOtherName = true;
                    read.place = place;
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
            Vector<BlockID, 16> pending { head };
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
                    if (!m_runs.onlyReadsWordsOf(values[index], operand) && !m_readersThatLeaveObject.get(values[index].index()))
                        candidate->blocksThatLetGo.set(id.index());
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
                    candidate->blocksThatLetGo.set(id.index());
                    candidate->isRefused |= candidate->waitsForStore;
                }
            });
            m_code.forEachEdgeOf(id, [&](EdgeID way, const Edge& edge) {
                for (ValueID argument : edge.arguments()) {
                    if (Candidate* candidate = find(argument))
                        noteRead(*candidate, id, lastPositionThatTakes(id, way));
                }
            });
            if (Candidate* candidate = find(block.subject))
                candidate->isRefused = true;
        }
    }

    void findGroups()
    {
        Vector<std::tuple<Candidate*, Candidate*, EdgeID>, 4> waysOutOfLoops;
        for (BlockID id : m_order) {
            m_code.forEachEdgeOf(id, [&](EdgeID way, const Edge& edge) {
                std::span<const ValueID> arguments = edge.arguments();
                std::span<const ValueID> parameters = m_code.at(edge.to).parameters();
                for (size_t index = 0; index < arguments.size(); ++index) {
                    Candidate* argument = find(arguments[index]);
                    if (!argument || (!argument->waitsForStore && !m_code.isNeeded(parameters[index])))
                        continue;
                    Candidate* parameter = find(parameters[index]);
                    bool isOfSamePlace = parameter && parameter->place == argument->place;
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
            Vector<Candidate*, 8> both;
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
        Vector<Candidate*, 4> firsts(m_places.size(), [](size_t) { return nullptr; });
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
            return groupsInTheWay.get(find(m_code.at(store).valueOperand())->groupWithoutPlace);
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

    Vector<std::pair<ValueID, ValueID>, 4> findTotals(const BitVector& reusedValues)
    {
        Vector<std::pair<Candidate*, Candidate*>, 8> operandsOfSums;
        for (Candidate& sum : m_candidates) {
            std::optional<DecimalCall> call = sum.isResult() ? m_runs.callAt(sum.value) : std::nullopt;
            if (!call || call->operation > DecimalOperation::Subtract)
                continue;
            for (ValueID value : { call->receiver, call->otherDecimal }) {
                if (Candidate* operand = find(value); operand && (operand->isResult() || reusedValues.get(value.index())))
                    operandsOfSums.append({ operand, &sum });
            }
        }
        Vector<Vector<Candidate*, 2>> sumsOfGroups(m_candidates.size());
        for (auto [operand, sum] : operandsOfSums)
            sumsOfGroups[groupOf(*operand).group].append(sum);

        Vector<std::pair<ValueID, ValueID>, 4> totals;
        for (auto [operand, sum] : operandsOfSums) {
            BitVector groupsReached;
            for (Vector<Candidate*, 8> pending { sum }; !pending.isEmpty();) {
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
        Vector<Vector<Candidate*, 4>> groups(m_candidates.size());
        for (Candidate& candidate : m_candidates)
            groups[groupOf(candidate).group].append(&candidate);
        for (auto& group : groups) {
            if (!group.isEmpty() && isWorthIt(group.span()) && takeTurns(group.span()))
                functor(group.span());
        }
    }

private:
    static constexpr uint32_t behindAllValues = std::numeric_limits<uint32_t>::max();
    static constexpr OpcodeSet tests { Opcode::TypeTest, Opcode::ToBoolean, Opcode::TypeOf };
    static constexpr OpcodeSet otherNames { Opcode::Narrowed, Opcode::CheckInitialized, Opcode::RequireObjectCoercible };
    static constexpr OpcodeSet accessesToSlots { Opcode::GetSlot, Opcode::GetSlotOrUndefined, Opcode::PutSlot, Opcode::PutSlotOrAdd };
    static constexpr OpcodeSet accessesToEnvironments { Opcode::GetEnvironmentField, Opcode::PutEnvironmentField };
    static constexpr OpcodeSet accessesToVariables { Opcode::GetModuleVariable, Opcode::PutModuleVariable, Opcode::GetStaticFieldOrAbsent, Opcode::PutStaticField };
    static constexpr OpcodeSet stores { Opcode::PutSlot, Opcode::PutSlotOrAdd, Opcode::PutEnvironmentField, Opcode::PutModuleVariable, Opcode::PutStaticField };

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
        if (!stores.contains(operation.opcode) || (accessesToSlots.contains(operation.opcode) && operation.level() != KnowledgeLevel::Proven))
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
        return m_runs.originOf(accessesToSlots.contains(access.opcode) ? access.objectOperand() : access.environmentOperand());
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

    // Nothing sees the place between the value and its store.
    bool followsUnseen(ValueID store, std::span<const ValueID> ahead) const
    {
        for (ValueID value : ahead | std::views::reverse) {
            if (value == m_code.at(store).valueOperand())
                return true;
            if (m_code.at(value).traits().mayExitSideways() || maySeeWhatIsStoredBy(store, value))
                return false;
        }
        return false;
    }

    void forEachArgumentFor(ValueID parameter, NOESCAPE const Invocable<void(ValueID)> auto& functor) const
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
        if (stores.contains(read.opcode) || read.representation != Representation::JSValue)
            return 0;
        uint32_t place = m_places.findIf([&](const Place& place) { return place.blocksBetween.get(block.index()) && isSamePlace(value, place.stores[0]); }) + 1;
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

    uint32_t lastPositionThatTakes(BlockID from, EdgeID way) const
    {
        const Terminator& terminator = m_code.at(from).terminator;
        bool isTakenByValuesOnly = way == m_code.handlerOf(from) && terminator.kind == TerminatorKind::Jump && !sweptTerminatorMayThrowToHandler(m_code, terminator);
        return isTakenByValuesOnly ? m_code.valuesOf(from).size() : behindAllValues;
    }

    void noteRead(Candidate& candidate, BlockID block, uint32_t position)
    {
        candidate.reads.append({ block, position });
        Vector<BlockID, 16> pending { block };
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
        Vector<BlockID, 16> pending { home };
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

        Vector<BlockID, 4> gains;
        Vector<std::pair<Candidate*, const BitVector*>, 4> losses;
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
            else if (group.size() > 1 || candidate->place || !candidate->isAliveAtHead.isEmpty() || isReadBehindItsRun(*candidate))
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
    Vector<Candidate, 16> m_candidates;
    HashMap<uint32_t, uint32_t, DefaultHash<uint32_t>, WTF::UnsignedWithZeroKeyHashTraits<uint32_t>> m_indices;
    Vector<Place, 2> m_places;
    Vector<StoredValue, 4> m_storedValues;
    Vector<std::pair<ValueID, uint32_t>, 4> m_endsOfWaits;
    Vector<std::pair<Candidate*, Candidate*>, 4> m_namesPassedToJoins;
    BitVector m_stores;
    BitVector m_readersThatLeaveObject;
    Vector<Vector<std::pair<BlockID, EdgeID>, 2>> m_waysIn;
    Vector<BitVector, 4> m_loops;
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
    for (unsigned attempt = 0; ; ++attempt) {
        FinderOfReusedDecimals finder(inputs);
        finder.findWaysIn();
        if (attempt < attemptsWithStores)
            finder.findStores(storesLeftAlone);
        Vector<Vector<Candidate*, 4>, 4> groups;
        if (finder.findCandidates()) {
            finder.findLoops(inputs.dominates);
            finder.findReads();
            finder.findGroups();
            finder.findGroupsOfPlaces();
            finder.forEachGroupWorthIt([&](auto group) {
                groups.constructAndAppend(group);
                if (group.front()->place)
                    finder.placeOf(*group.front()).hasObject = true;
            });
        }
        if (finder.leaveAloneStoresWithoutObject(storesLeftAlone, static_cast<FinderOfReusedDecimals::Blame>(attempt < attemptsToKeepSomeStores)))
            continue;

        for (auto& group : groups) {
            for (Candidate* candidate : group) {
                m_values.set(candidate->value.index());
                m_objects.append({ candidate->value, m_numberOfObjects });
                if (candidate->waitsForStore)
                    m_valuesThatWait.set(candidate->value.index());
            }
            if (group.first()->place) {
                auto note = [&](ObjectsByIndex& objects, uint32_t index) { objects.add(index, BitVector()).iterator->value.set(m_numberOfObjects); };
                auto& place = finder.placeOf(*group.first());
                m_storedObjects.set(m_numberOfObjects);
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
        if (m_numberOfObjects)
            m_totals = finder.findTotals(m_values);
        m_readersThatLeaveObject = finder.takeReadersThatLeaveObject();
        m_endsOfWaits = finder.endsOfWaits();
        return;
    }
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
