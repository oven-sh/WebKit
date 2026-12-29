/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTLinkDecimals.h"

#if ENABLE(AOT)

#include "AOTBodyIndex.h"
#include "AOTBuiltinIDs.h"
#include "AOTBuiltinsInReach.h"
#include "AOTIRProgram.h"
#include "AOTOpcodeSets.h"
#include <algorithm>
#include <ranges>

namespace JSC { namespace AOT { namespace Typed {

namespace {

std::span<const FunctionID> fewFunctionsOf(const LinkFlow& flow, const LinkType& type LIFETIME_BOUND)
{
    if (type.functions == LinkType::Functions::Closure)
        return singleElementSpan(type.function);
    return type.functions == LinkType::Functions::Set ? flow.functionsOfSet(type) : std::span<const FunctionID>();
}

// The ways through a body that only a missing constructor leads to.
class WaysWithoutConstructorOfDecimals {
public:
    WaysWithoutConstructorOfDecimals(const LinkFlow& flow, FunctionID function, const BodyIndex& body, BitVector&& reads, BitVector&& questions, const BitVector& placesOfSeveralBodies)
        : m_flow(flow)
        , m_function(function)
        , m_body(body)
        , m_constructors(WTF::move(reads))
        , m_questions(WTF::move(questions))
        , m_ways(FillWith { }, body.numberOfBlocks(), noWay)
        , m_blocks(body.numberOfBlocks())
    {
        m_constructors.ensureSize(body.numberOfValues());
        Vector<Store> all;
        forEachBlock([&](BlockID block) {
            for (BodyValue value : body.block(block).values()) {
                if (FlowNodeID place = stores.contains(value.opcode()) ? placeOf(flow, value) : FlowNodeID(); place && !placesOfSeveralBodies.get(place.index()))
                    all.append({ place, value.id() });
            }
        });
        std::ranges::sort(all);
        forEachPlace(all.span(), [&](std::span<const Store> storesThere) {
            static constexpr size_t few = 8;
            if (storesThere.size() <= few)
                m_stores.append(storesThere);
        });
        while (look()) { }
    }

    bool contain(BlockID block) const { return m_blocks.get(block.index()); }
    bool leaveConstructorAsItIs(ValueID store) const { return m_body.opcodeOf(store) == Opcode::PropSet && isConstructor(m_body.value(store).valueOperand()); }

    struct PlacesTaken {
        Vector<FlowNodeID> nodes;
        size_t numberOfJoins { 0 };
    };
    // In its place: where the other ways bring no function but the constructor.
    PlacesTaken findPlacesTaken(NOESCAPE const ScopedLambda<bool(ValueID)>& counts) const
    {
        PlacesTaken places;
        BitVector joinsThatTake = m_constructors;
        bool isTakenFurtherUp = true;
        auto isJoin = [&](ValueID value) { return m_body.isParameter(value) && m_body.immediateDominator(m_body.blockOf(value)); };
        auto take = [&](ValueID value) {
            if (value = originOf(value); isJoin(value))
                isTakenFurtherUp |= !joinsThatTake.set(value.index());
            else
                counts(value);
        };
        auto returnedBy = [&](BlockID block) {
            BodyTerminator terminator = m_body.terminator(block);
            return terminator.kind() == TerminatorKind::Return || terminator.kind() == TerminatorKind::ReturnCall ? terminator.operand(0) : ValueID();
        };
        auto blocks = m_body.blocksInDominatorOrder();
        // Once it is lost, the calls that were handed its returns one by one are those that came first.
        bool isHandedToSomeCalls = m_flow.listsReturns(m_function) && m_flow.lostFunctions.get(m_function.index());
        if (!isHandedToSomeCalls && std::ranges::all_of(blocks, [&](BlockID block) { return !returnedBy(block) || contain(block) || isConstructor(returnedBy(block)); })) {
            for (BlockID block : blocks) {
                if (!returnedBy(block) || !contain(block))
                    continue;
                take(returnedBy(block));
                places.nodes.append(m_flow.result(m_function, 0));
            }
        }
        forEachPlace(m_stores.span(), [&](std::span<const Store> storesThere) {
            auto isTaken = [&](const Store& store) {
                BlockID block = m_body.blockOf(store.second);
                auto standsOnWayWith = [&](const Store& other) {
                    std::optional<BodyIncomingEdge> wayIn = m_body.onlyIncomingEdge(m_body.blockOf(other.second));
                    return wayIn && wayIn->from == block && !contain(block, wayIn->targetIndex) && nothingGetsAtPlaceBetween(store, other.second);
                };
                return contain(block) || (m_ways[block.index()] != noWay && std::ranges::any_of(storesThere, standsOnWayWith));
            };
            auto leavesPlaceToConstructor = [&](const Store& store) {
                ValueID stored = originOf(m_body.value(store.second).valueOperand());
                return isTaken(store) || isConstructor(stored) || noFunctions.contains(m_body.opcodeOf(stored));
            };
            if (!std::ranges::all_of(storesThere, leavesPlaceToConstructor))
                return;
            for (const Store& store : storesThere) {
                if (!isTaken(store))
                    continue;
                take(m_body.value(store.second).valueOperand());
                places.nodes.append(store.first);
            }
        });
        Vector<std::pair<ValueID, ValueID>> arrivals;
        while (std::exchange(isTakenFurtherUp, false)) {
            arrivals.shrink(0);
            for (BlockID block : blocks | std::views::reverse) {
                uint32_t way = 0;
                for (BodyTarget target : m_body.terminator(block).targets()) {
                    bool isWithout = contain(block, way++);
                    for (uint32_t place = 0; place < target.arguments().size() && isWithout; ++place) {
                        ValueID join = m_body.block(target.block()).parameter(place);
                        if (!target.arguments()[place] || !joinsThatTake.get(join.index()))
                            continue;
                        take(target.arguments()[place]);
                        arrivals.append({ join, originOf(target.arguments()[place]) });
                    }
                }
            }
        }
        BitVector joinsTaken(m_body.numberOfValues());
        for (bool foundSome = true; std::exchange(foundSome, false);) {
            for (auto [join, value] : arrivals | std::views::reverse) {
                if (isJoin(value) ? joinsTaken.get(value.index()) && !m_constructors.get(value.index()) : counts(value))
                    foundSome |= !joinsTaken.set(join.index());
            }
        }
        joinsTaken.filter(m_constructors);
        places.numberOfJoins = joinsTaken.bitCount();
        return places;
    }

    static FlowNodeID placeReadBy(const LinkFlow& flow, BodyValue value) { return reads.contains(value.opcode()) ? placeOf(flow, value) : FlowNodeID(); }

private:
    using Store = std::pair<FlowNodeID, ValueID>;

    static constexpr uint8_t noWay = 2;
    static constexpr OpcodeSet reads { Opcode::GetModuleVariable, Opcode::GetEnvironmentField };
    static constexpr OpcodeSet noFunctions = primitiveConstants | OpcodeSet { Opcode::Data, Opcode::NewArray, Opcode::NewObject, Opcode::FinishObject };
    static constexpr OpcodeSet stores { Opcode::PutModuleVariable, Opcode::PutEnvironmentField };
    static constexpr OpcodeSet stepsOfQuestion = noFunctions | inputPassThroughOpcodes | reads | stores
        | OpcodeSet { Opcode::Builtin, Opcode::NewClosure, Opcode::PropGet, Opcode::PropHas, Opcode::TypeTest, Opcode::ToBoolean, Opcode::LogicalNot };

    static FlowNodeID placeOf(const LinkFlow& flow, BodyValue access)
    {
        if (access.opcode() == Opcode::GetEnvironmentField || access.opcode() == Opcode::PutEnvironmentField)
            return flow.field({ access.layout(), access.field() });
        return access.variable() ? flow.variable(access.variable()) : FlowNodeID();
    }

    static void forEachPlace(std::span<const Store> stores, NOESCAPE const ScopedLambda<void(std::span<const Store>)>& functor)
    {
        while (!stores.empty())
            functor(consumeSpan(stores, std::ranges::upper_bound(stores, stores.front().first, { }, &Store::first) - stores.begin()));
    }

    // As they are written: what leads to a block is mostly ahead of it.
    void forEachBlock(NOESCAPE const ScopedLambda<void(BlockID)>& functor) const
    {
        for (uint32_t index = 0; index < m_body.numberOfBlocks(); ++index) {
            if (m_body.isReachable(BlockID(index)))
                functor(BlockID(index));
        }
    }

    // An assignment may check that the place is initialized.
    bool nothingGetsAtPlaceBetween(const Store& first, ValueID second) const
    {
        static constexpr uint32_t few = 32;
        auto leavesPlaceAlone = [&](ValueID value) {
            if (placeReadBy(m_flow, m_body.value(value)) != first.first)
                return stepsOfQuestion.contains(m_body.opcodeOf(value));
            ValueID check = m_body.onlyUsingValue(value);
            return check && m_body.opcodeOf(check) == Opcode::CheckInitialized && m_body.isUnused(check);
        };
        uint32_t seen = 0;
        for (uint32_t value = first.second.index() + 1; m_body.isInBlock(ValueID(value), m_body.blockOf(first.second)); ++value) {
            if (++seen > few || !leavesPlaceAlone(ValueID(value)))
                return false;
        }
        for (uint32_t value = second.index() - 1; m_body.isInBlock(ValueID(value), m_body.blockOf(second)) && !m_body.isParameter(ValueID(value)); --value) {
            if (++seen > few || !leavesPlaceAlone(ValueID(value)))
                return false;
        }
        return true;
    }

    bool contain(BlockID block, uint32_t way) const { return contain(block) || (way < noWay && m_ways[block.index()] == way); }
    bool precedes(ValueID one, ValueID other) const
    {
        return m_body.blockOf(one) == m_body.blockOf(other) ? one < other : m_body.dominates(m_body.blockOf(one), m_body.blockOf(other));
    }

    ValueID originOf(ValueID value) const
    {
        for (value = m_body.stripCasts(value); !m_constructors.get(value.index()); value = m_body.stripCasts(value)) {
            if (ValueID narrowed = m_body.valueNarrowedInto(value))
                value = narrowed;
            else if (m_body.opcodeOf(value) == Opcode::CheckInitialized)
                value = m_body.value(value).operand(0);
            else
                break;
        }
        return value;
    }

    bool storesConstructor(ValueID store) const { return m_constructors.get(originOf(m_body.value(store).valueOperand()).index()); }

    bool isConstructor(ValueID value) const
    {
        value = originOf(value);
        if (m_constructors.get(value.index()))
            return true;
        FlowNodeID place = placeReadBy(m_flow, m_body.value(value));
        auto storesThere = std::ranges::equal_range(m_stores, place, { }, &Store::first);
        ValueID last;
        for (auto [place, store] : storesThere) {
            if (precedes(store, value) && (!last || precedes(last, store)))
                last = store;
        }
        return last && std::ranges::all_of(storesThere, [&](const Store& other) {
            return storesConstructor(other.second) || precedes(other.second, last) || contain(m_body.blockOf(other.second)) || (precedes(value, other.second) && !m_body.loopOf(m_body.blockOf(value)));
        });
    }

    uint8_t wayOutOf(BlockID block) const
    {
        BodyTerminator terminator = m_body.terminator(block);
        if (terminator.kind() != TerminatorKind::Branch)
            return noWay;
        bool holds = true;
        for (ValueID tested = terminator.as<TerminatorKind::Branch>().conditionOperand(); ; tested = m_body.value(tested).operand(0)) {
            tested = m_body.stripCasts(tested);
            if (m_questions.get(tested.index()) || isConstructor(tested))
                return holds;
            if (BodyValue test = m_body.value(tested); test.opcode() == Opcode::TypeTest)
                return isConstructor(test.operand(0)) ? holds == m_flow.program.types.at(test.as<Opcode::TypeTest>().testedType()).anyFunction : noWay;
            if (m_body.opcodeOf(tested) == Opcode::LogicalNot)
                holds = !holds;
            else if (m_body.opcodeOf(tested) != Opcode::ToBoolean)
                return noWay;
        }
    }

    // What ways join in is the constructor if each brings it, or is one of these.
    bool look()
    {
        BitVector areGivenIt(m_body.numberOfValues());
        BitVector areGivenOthers(m_body.numberOfValues());
        Vector<std::array<uint32_t, 2>> waysIn(FillWith { }, m_body.numberOfBlocks(), std::array<uint32_t, 2> { });
        bool foundSome = false;
        forEachBlock([&](BlockID block) {
            if (BlockID above = m_body.immediateDominator(block); above && contain(above))
                foundSome |= !m_blocks.set(block.index());
            m_ways[block.index()] = wayOutOf(block);
            uint32_t way = 0;
            for (BodyTarget target : m_body.terminator(block).targets()) {
                bool isWithout = contain(block, way++);
                auto& [with, without] = waysIn[target.block().index()];
                ++(isWithout ? without : with);
                bool isLast = with + without == m_body.numberOfIncomingEdges(target.block());
                if (isLast && !with)
                    foundSome |= !m_blocks.set(target.block().index());
                for (uint32_t place = 0; place < target.arguments().size(); ++place) {
                    ValueID argument = target.arguments()[place];
                    uint32_t join = m_body.block(target.block()).parameter(place).index();
                    if (!isWithout)
                        (argument && isConstructor(argument) ? areGivenIt : areGivenOthers).set(join);
                    if (isLast && areGivenIt.get(join) && !areGivenOthers.get(join))
                        foundSome |= !m_constructors.set(join);
                }
            }
        });
        return foundSome;
    }

    const LinkFlow& m_flow;
    FunctionID m_function;
    const BodyIndex& m_body;
    BitVector m_constructors;
    BitVector m_questions;
    Vector<uint8_t> m_ways;
    BitVector m_blocks;
    Vector<Store> m_stores;
};

class FollowerOfDecimals {
public:
    explicit FollowerOfDecimals(const LinkFlow& flow)
        : m_flow(flow)
        , m_program(flow.program)
    {
    }

    LinkedDecimals run()
    {
        findMakers();
        if (m_constructors.isEmpty() && m_decimals.isEmpty())
            return { };
        findPools();
        m_holdConstructor = nodesReachedFrom(WTF::move(m_constructors), passesConstructor);
        for (Step construction : m_constructions) {
            if (m_holdConstructor.get(startOf(construction).index()))
                m_decimals.append(endOf(construction));
        }
        findSubstitutes();
        findMethodsAddedToPrototype();
        findWhatBelongsToSubstitutes();
        if (m_decimals.isEmpty())
            return { };
        findWhatDecimalsRefuse();
        findCallbacks();
        Vector<Step> operations = findOperations();
        follow(operations, { });
        if (Vector<FlowNodeID> parameters = findParametersTakenAtTheirWord(); !parameters.isEmpty())
            follow(operations, WTF::move(parameters));
        return { listCalls(), listConstructions(), listFields(), listAppendedFields(), WTF::move(m_callbacks), WTF::move(m_layoutsOfSubstitutes), WTF::move(m_codeOfSubstitutes), m_constructorIsStoredAgain };
    }

private:
    using Step = uint64_t;
    static Step step(FlowNodeID from, FlowNodeID to) { return static_cast<uint64_t>(from.index()) << 32 | to.index(); }
    static FlowNodeID startOf(Step step) { return FlowNodeID(static_cast<uint32_t>(step >> 32)); }
    static FlowNodeID endOf(Step step) { return FlowNodeID(static_cast<uint32_t>(step)); }

    struct StoreOfConstructor {
        FunctionID function;
        FlowNodeID value;
        bool isOnWayWithout;
    };

    bool isLeftOut(FunctionID function) const { return isLibraryCode(m_program, m_program.at(function)) || m_codeOfSubstitutes.get(function.index()); }

    enum class Library : bool { IsLeftOut, IsIncluded };
    void forEachSummary(Library library, NOESCAPE const ScopedLambda<void(FunctionID, const ThinSummary&)>& functor) const
    {
        for (size_t index : m_flow.reached) {
            FunctionID function(static_cast<uint32_t>(index));
            if (library == Library::IsIncluded || !isLeftOut(function))
                functor(function, m_flow.summaries.at(function));
        }
    }

    void forEachField(NOESCAPE const ScopedLambda<void(FieldReference, FlowNodeID)>& functor) const
    {
        for (uint32_t index = 0; index < m_program.layouts.size(); ++index) {
            for (uint32_t place = 0; place < m_program.layouts[index].fields.size(); ++place)
                functor(FieldReference { LayoutID(index), place }, m_flow.field({ LayoutID(index), place }));
        }
    }

    void forEachAppendedField(NOESCAPE const ScopedLambda<void(LayoutID, PropertyKeyID, FlowNodeID)>& functor) const
    {
        for (uint32_t index = 0; index < m_program.layouts.size(); ++index) {
            m_flow.forEachAppendedField(LayoutID(index), [&](PropertyKeyID key, FlowNodeID node) {
                functor(LayoutID(index), key, node);
            });
        }
    }

    // What is lost among few still tells what arrives. Without a layout it is what prototypes that meet leave behind: nothing.
    bool isLost(const LinkType& type) const
    {
        static constexpr uint32_t few = 32;
        return type.objects == LinkType::Objects::Lost && type.layout && m_flow.unitedLayouts.sizeOfFamilyOf(type.layout.index()) > few;
    }
    static bool passesEveryObject(const Type& test) { return !test.isJavaScriptValue() || test.anyObject || test.traitsOfNamed.containsAll({ ObjectTrait::HasNoShape, ObjectTrait::IsOtherObject }); }
    static bool passesConstructor(const Type& test) { return test.anyFunction || passesEveryObject(test); }
    bool holdsOnlySubstitutes(const LinkType& type) const
    {
        std::span<const FunctionID> functions = fewFunctionsOf(m_flow, type);
        return !functions.empty() && std::ranges::all_of(functions, [&](FunctionID function) { return m_substitutes.get(function.index()); });
    }
    bool areOfSubstitutes(std::span<const LayoutID> layouts) const { return !layouts.empty() && std::ranges::all_of(layouts, [&](LayoutID layout) { return m_layoutsOfSubstitutes.get(layout.index()); }); }
    bool holdsOnlyWhatSubstitutesMake(const LinkType& type) const { return areOfSubstitutes(m_flow.knownLayoutsOf(type)); }
    bool namesFunctionsOrBuiltins(const LinkType& type) const { return type.classes != LinkType::Classes::None || type.builtin || (type.functions != LinkType::Functions::None && !holdsOnlySubstitutes(type)); }
    bool namesObjects(const LinkType& type) const
    {
        if (namesFunctionsOrBuiltins(type))
            return true;
        return (type.objects == LinkType::Objects::Lost ? !!type.layout : type.objects != LinkType::Objects::None) && !holdsOnlyWhatSubstitutesMake(type);
    }
    static bool isNamed(PropertyKeyID key) { return key && !liesInThread(key); }
    bool namesConstructor(PropertyKeyID key) const { return isNamed(key) && m_program.namesDecimalConstructor(key); }
    // Behind the nodes of the flow: no edge leaves it.
    FlowNodeID nodeOf(PropertyKeyID key) const { return FlowNodeID(static_cast<uint32_t>(m_flow.numberOfNodes() + key.index())); }

    static bool isWrittenCallOfMethod(const SummaryCall& call) { return call.callee == SummaryCall::Callee::Name && !call.isMadeByProtocol && !call.passesList && call.receiver != noSummaryNode && call.site; }
    static bool isConstructionByValue(const SummaryCall& call) { return call.callee == SummaryCall::Callee::Value && call.isConstruction && !call.continuesConstruction && call.subject != noSummaryNode; }
    std::optional<DecimalOperation> operationOf(const SummaryCall& call) const { return isWrittenCallOfMethod(call) ? m_program.decimalOperationNamed(call.key) : std::nullopt; }

    // A program may ask whether there is a constructor, and take a class of its own if there is none. There is one.
    void findSubstitutes()
    {
        BitVector placesOfSomeBody(m_flow.numberOfNodes());
        BitVector placesOfSeveralBodies(m_flow.numberOfNodes());
        Vector<FunctionID> makers(FillWith { }, m_program.layouts.size(), FunctionID());
        forEachSummary(Library::IsLeftOut, [&](FunctionID function, const ThinSummary& summary) {
            for (const SummaryNode& node : summary.nodes) {
                if (node.kind == SummaryNode::Kind::Allocation)
                    makers[node.first] = function;
            }
            BitVector areStored(summary.nodes.size());
            for (const SummaryEdge& edge : summary.edges) {
                const SummaryNode& place = summary.nodes[edge.to];
                if (place.kind != SummaryNode::Kind::Variable && place.kind != SummaryNode::Kind::Field)
                    continue;
                bool isDeclaredHere = place.kind == SummaryNode::Kind::Field ? makers[place.first] == function : m_program.at(function).isModuleBody();
                if (isDeclaredHere && summary.nodes[edge.from].kind == SummaryNode::Kind::Constant)
                    continue;
                if (!areStored.set(edge.to) && placesOfSomeBody.set(m_flow.nodeOf(function, edge.to).index()))
                    placesOfSeveralBodies.set(m_flow.nodeOf(function, edge.to).index());
            }
        });
        for (auto& [function, accesses] : m_accessesToConstructor)
            findSubstitutesIn(function, m_flow.summaries.at(function), accesses, placesOfSeveralBodies);
    }

    void findSubstitutesIn(FunctionID function, const ThinSummary& summary, const BitVector& accessesToConstructor, const BitVector& placesOfSeveralBodies)
    {
        static constexpr OpcodeSet usesThatAskNothing = constructionsByValue | OpcodeSet { Opcode::PropGet, Opcode::InstanceOf };
        const BodyIndex* body = bodiesLookedAt(m_flow.looks).find(function);
        BitVector reads;
        BitVector questions;
        Vector<const SummaryAccess*> stores;
        bool mayAsk = false;
        for (size_t number : accessesToConstructor) {
            const SummaryAccess& access = summary.accesses[number];
            LinkType holder = m_flow.typeAt(m_flow.nodeOf(function, access.subject));
            holder.builtin = { };
            if (access.laysValueInSightUnderName())
                stores.append(&access);
            else if (body && access.site && holder.functions == LinkType::Functions::None && !namesObjects(holder) && (access.kind == SummaryAccess::Kind::Read || access.kind == SummaryAccess::Kind::Has)) {
                (access.kind == SummaryAccess::Kind::Read ? reads : questions).set(access.site.index());
                ValueID user = body->onlyUsingValue(access.site);
                mayAsk |= !user || !usesThatAskNothing.contains(body->opcodeOf(user));
            }
        }
        auto valueOf = [&](const SummaryAccess& store) { return store.value == noSummaryNode ? FlowNodeID() : m_flow.nodeOf(function, store.value); };
        if (!mayAsk) {
            for (const SummaryAccess* store : stores)
                m_storesOfConstructors.append({ function, valueOf(*store), false });
            return;
        }

        WaysWithoutConstructorOfDecimals ways(m_flow, function, *body, WTF::move(reads), WTF::move(questions), placesOfSeveralBodies);
        for (const SummaryAccess* store : stores) {
            bool isOnWayWithout = store->site && ways.contain(body->blockOf(store->site));
            if (store->site && ways.leaveConstructorAsItIs(store->site))
                m_constructorIsStoredAgain |= !isOnWayWithout;
            else
                m_storesOfConstructors.append({ function, valueOf(*store), isOnWayWithout });
        }
        for (uint32_t number = 0; number < summary.calls.size(); ++number) {
            if (ValueID site = summary.calls[number].site; site && ways.contain(body->blockOf(site)))
                m_callsWithoutConstructor.set(m_flow.firstCallOfFunction[function.index()] + number);
        }
        for (BlockID block : body->blocksInDominatorOrder()) {
            if (!ways.contain(block))
                continue;
            for (BodyValue value : body->block(block).values()) {
                if (value.opcode() == Opcode::NewClosure)
                    m_madeWithoutConstructor.set(value.as<Opcode::NewClosure>().function().index());
            }
        }
        BitVector meetConstructor;
        for (uint32_t number = 0; number < summary.nodes.size(); ++number) {
            FlowNodeID node = m_flow.nodeOf(function, number);
            LinkType held = m_holdConstructor.get(node.index()) ? m_flow.typeAt(node) : LinkType();
            for (FunctionID met : fewFunctionsOf(m_flow, held))
                meetConstructor.set(met.index());
        }
        if (meetConstructor.isEmpty())
            return;

        Vector<FlowNodeID> answers(FillWith { }, body->numberOfValues(), FlowNodeID());
        for (uint32_t number = 0; number < summary.nodes.size(); ++number) {
            const SummaryNode& node = summary.nodes[number];
            if (node.kind == SummaryNode::Kind::Parameter || (node.kind == SummaryNode::Kind::Capture && !node.second))
                answers[node.first] = m_flow.nodeOf(function, number);
            else if (ValueID site = node.kind == SummaryNode::Kind::ResultOfAccess ? summary.accesses[node.first].site : node.kind == SummaryNode::Kind::ResultOfCall ? summary.calls[node.first].site : ValueID())
                answers[site.index()] = m_flow.nodeOf(function, number);
        }
        auto places = ways.findPlacesTaken([&](ValueID value) {
            auto note = [&](std::span<const FunctionID> taken) {
                bool someCounts = false;
                for (FunctionID candidate : taken) {
                    if (!meetConstructor.get(candidate.index()))
                        continue;
                    m_substitutes.set(candidate.index());
                    someCounts = true;
                }
                return someCounts;
            };
            while (body->opcodeOf(value) == Opcode::FinishClass || body->opcodeOf(value) == Opcode::NewClass)
                value = body->stripCasts(body->value(value).operand(0));
            if (body->opcodeOf(value) == Opcode::NewClosure) {
                FunctionID made = body->value(value).as<Opcode::NewClosure>().function();
                return note(singleElementSpan(made));
            }
            FlowNodeID place = WaysWithoutConstructorOfDecimals::placeReadBy(m_flow, body->value(value));
            FlowNodeID node = place ? place : answers[value.index()];
            LinkType held = m_holdConstructor.get(node.index()) ? LinkType() : m_flow.typeAt(node);
            return note(fewFunctionsOf(m_flow, held));
        });
        for (FlowNodeID node : places.nodes)
            m_placesLeftToConstructor.set(node.index());
        m_joinsTakenBySubstitutes.append({ function, places.numberOfJoins });
    }

    enum class CallsWithoutConstructor : bool { AreLeftOut, AreMade };
    void spreadOverWhatIsEnteredBy(const BitVector& functions, CallsWithoutConstructor callsWithoutConstructor, NOESCAPE const ScopedLambda<bool(FunctionID, bool isMade)>& isNew) const
    {
        Vector<FunctionID> open;
        for (size_t index : functions)
            open.append(FunctionID(static_cast<uint32_t>(index)));
        BitVector sharedCalls;
        auto enter = [&](const LinkFlow::CalleesOfCall& callees) {
            for (FunctionID callee : callees.listed()) {
                if (isNew(callee, false))
                    open.append(callee);
            }
        };
        auto call = [&](size_t number) {
            const LinkFlow::CalleesOfCall& callees = m_flow.calleesOfCallsAsSettled()[number];
            enter(callees);
            for (uint32_t shared : callees.shared()) {
                if (!sharedCalls.set(shared))
                    enter(m_flow.calleesOfSharedCallsAsSettled()[shared]);
            }
        };
        if (callsWithoutConstructor == CallsWithoutConstructor::AreMade) {
            for (size_t number : m_callsWithoutConstructor)
                call(number);
        }
        while (!open.isEmpty()) {
            FunctionID function = open.takeLast();
            if (m_program.at(function).isModuleBody()) {
                for (const ModuleRequest& request : m_program.at(m_program.at(function).module).requests) {
                    if (FunctionID body = m_program.at(request.target).body; body && request.kind == ModuleRequestKind::Import && isNew(body, false))
                        open.append(body);
                }
            }
            for (const SummaryNode& node : m_flow.summaries.at(function).nodes) {
                if (node.kind == SummaryNode::Kind::Closure && isNew(FunctionID(node.first), true))
                    open.append(FunctionID(node.first));
            }
            for (uint32_t number = m_flow.firstCallOfFunction[function.index()]; number < m_flow.firstCallOfFunction[function.index() + 1]; ++number) {
                if (!m_callsWithoutConstructor.get(number))
                    call(number);
            }
        }
    }

    // These, and what is made or called by nothing but them or where there is no constructor.
    BitVector findWhatIsNotExpectedToRun(BitVector&& unexpected) const
    {
        unexpected.filter(m_flow.reached);
        BitVector areStarted = modulesThatHostAsksFor(m_program);
        for (const Module& module : m_program.modules) {
            for (const ModuleRequest& request : module.body ? std::span<const ModuleRequest>() : module.requests.span())
                areStarted.set(request.target.index());
        }
        BitVector entered = unexpected;
        BitVector made;
        spreadOverWhatIsEnteredBy(unexpected, CallsWithoutConstructor::AreMade, [&](FunctionID function, bool isMade) {
            if (!m_flow.reached.get(function.index()) || isLeftOut(function))
                return false;
            if (isMade)
                made.set(function.index());
            else if (m_program.at(function).isModuleBody() ? areStarted.get(m_program.at(function).module.index()) : m_flow.escapedFunctions.get(function.index()) || m_flow.lostFunctions.get(function.index()))
                return false;
            return !entered.set(function.index());
        });
        BitVector others = m_flow.reached;
        others.exclude(entered);
        spreadOverWhatIsEnteredBy(others, CallsWithoutConstructor::AreLeftOut, [&](FunctionID function, bool isMade) {
            return isMade == made.get(function.index()) && !unexpected.get(function.index()) && entered.clear(function.index());
        });
        return entered;
    }

    bool mayStoreConstructorAgain(const StoreOfConstructor& store) const { return !store.isOnWayWithout && m_holdConstructor.get(store.value.index()); }

    // By way of variables, with nothing but substitutes joining in.
    bool whatMayBeConstructorIsStoredAlone() const
    {
        if (std::ranges::none_of(m_storesOfConstructors, [&](const StoreOfConstructor& store) { return mayStoreConstructorAgain(store); }))
            return true;
        Vector<FlowNodeID> mixed;
        forEachSummary(Library::IsIncluded, [&](FunctionID function, const ThinSummary& summary) {
            for (uint32_t number = 0; number < summary.nodes.size(); ++number) {
                const SummaryNode& node = summary.nodes[number];
                bool isHandedIn = node.kind == SummaryNode::Kind::Parameter || node.kind == SummaryNode::Kind::ResultOfCall || (node.kind == SummaryNode::Kind::ResultOfAccess && !namesConstructor(summary.accesses[node.first].key));
                if (isHandedIn && m_holdConstructor.get(m_flow.nodeOf(function, number).index()))
                    mixed.append(m_flow.nodeOf(function, number));
            }
            for (const SummaryEdge& edge : summary.edges) {
                FlowNodeID from = m_flow.nodeOf(function, edge.from), to = m_flow.nodeOf(function, edge.to);
                if (!m_holdConstructor.get(to.index()) || m_holdConstructor.get(from.index()))
                    continue;
                LinkType other = m_flow.typeAt(from);
                bool isEmptySlot = summary.nodes[edge.from].kind == SummaryNode::Kind::Constant && other.primitives & Primitive::Absent;
                if (!isEmptySlot && !holdsOnlySubstitutes(other))
                    mixed.append(to);
            }
        });
        BitVector holdOthers = nodesReachedFrom(WTF::move(mixed), passesConstructor);
        return std::ranges::none_of(m_storesOfConstructors, [&](const StoreOfConstructor& store) { return mayStoreConstructorAgain(store) && holdOthers.get(store.value.index()); });
    }

    void findWhatIsStoredAsConstructor()
    {
        bool someStandsElsewhere = std::ranges::any_of(m_storesOfConstructors, [&](const StoreOfConstructor& store) { return !store.isOnWayWithout && !mayStoreConstructorAgain(store); });
        BitVector unexpected = someStandsElsewhere ? findWhatIsNotExpectedToRun(BitVector(m_madeWithoutConstructor)) : BitVector();
        for (const StoreOfConstructor& store : m_storesOfConstructors) {
            m_constructorIsStoredAgain |= mayStoreConstructorAgain(store);
            if (mayStoreConstructorAgain(store))
                continue;
            m_constructorMayBeReplaced |= !store.isOnWayWithout && !unexpected.get(store.function.index());
            LinkType laid = m_flow.typeAt(store.value);
            for (FunctionID substitute : fewFunctionsOf(m_flow, laid))
                m_substitutes.set(substitute.index());
        }
        m_constructorMayBeReplaced = m_constructorMayBeReplaced || !whatMayBeConstructorIsStoredAlone();
    }

    void findCodeOfSubstitutes()
    {
        BitVector members = m_substitutes;
        members.merge(m_madeWithoutConstructor);
        auto noteMembersAt = [&](FlowNodeID node) {
            LinkType laid = node ? m_flow.typeAt(node) : LinkType();
            for (FunctionID member : fewFunctionsOf(m_flow, laid))
                members.set(member.index());
        };
        for (const LinkFlow::NameOnPrototype& name : m_flow.namesOnPrototypes()) {
            if (m_layoutsOfSubstitutes.get(name.layout.index()))
                std::ranges::for_each(std::array { name.storedInSight, name.getter, name.setter }, noteMembersAt);
        }
        for (const LinkFlow::NameOnClosures& name : m_flow.namesOnClosures()) {
            if (m_substitutes.get(name.function.index()))
                noteMembersAt(name.laid);
        }
        auto forEachStoreInSight = [&](NOESCAPE const ScopedLambda<void(PropertyKeyID, const LinkType& holder, FlowNodeID value)>& functor) {
            forEachSummary(Library::IsLeftOut, [&](FunctionID function, const ThinSummary& summary) {
                for (const SummaryAccess& store : summary.accesses) {
                    if (store.laysValueInSightUnderName() && store.value != noSummaryNode)
                        functor(store.key, m_flow.typeAt(m_flow.nodeOf(function, store.subject)), m_flow.nodeOf(function, store.value));
                }
            });
        };
        BitVector prototypes;
        forEachStoreInSight([&](PropertyKeyID key, const LinkType& holder, FlowNodeID value) {
            if (LinkType laid = m_flow.typeAt(value); key == m_program.keyOf(BuiltinNames::prototype) && holdsOnlySubstitutes(holder) && laid.objects == LinkType::Objects::Layout)
                prototypes.set(laid.layout.index());
        });
        forEachStoreInSight([&](PropertyKeyID, const LinkType& holder, FlowNodeID value) {
            if (holder.objects == LinkType::Objects::Layout && prototypes.get(holder.layout.index()))
                noteMembersAt(value);
        });
        BitVector classesAbove;
        BitVector classesAboveOthers;
        auto noteClassesAbove = [&](size_t index, BitVector& classes) {
            for (LayoutID above = m_program.layouts[index].base; above && !classes.set(above.index());)
                above = m_program.at(above).base;
        };
        for (size_t index : m_layoutsOfSubstitutes)
            noteClassesAbove(index, classesAbove);
        for (size_t index = 0; index < m_program.layouts.size(); ++index) {
            if (m_flow.reached.get(m_program.layouts[index].constructor.index()) && !m_layoutsOfSubstitutes.get(index) && !classesAbove.get(index))
                noteClassesAbove(index, classesAboveOthers);
        }
        classesAbove.exclude(classesAboveOthers);
        auto typeOfThisIn = [&](FunctionID function) -> std::optional<LinkType> {
            std::optional<unsigned> thisValue = m_program.at(function).thisParameterIndex();
            return thisValue ? std::optional { m_flow.typeAt(m_flow.parameter(function, *thisValue)) } : std::nullopt;
        };
        auto isCalledOnNothingElse = [&](FunctionID method) {
            std::optional<LinkType> passed = typeOfThisIn(method);
            return passed && !namesObjects(*passed);
        };
        forEachSummary(Library::IsLeftOut, [&](FunctionID function, const ThinSummary& summary) {
            for (const SummaryMember& member : summary.members) {
                LinkType laid = m_flow.typeAt(m_flow.nodeOf(function, member.value));
                for (FunctionID method : fewFunctionsOf(m_flow, laid)) {
                    if (m_layoutsOfSubstitutes.get(member.classLayout.index()) || (classesAbove.get(member.classLayout.index()) && isCalledOnNothingElse(method)))
                        members.set(method.index());
                }
            }
            if (m_program.at(function).kind == FunctionKind::Initializer && holdsOnlySubstitutes(typeOfThisIn(function).value_or(LinkType())))
                members.set(function.index());
        });
        members.exclude(m_methodsAddedToPrototype);
        members.exclude(m_functionsAddedToConstructor);
        m_codeOfSubstitutes = findWhatIsNotExpectedToRun(WTF::move(members));
    }

    void findWhatOnlySubstitutesMake()
    {
        BitVector madeByThem;
        BitVector madeByOthers;
        forEachSummary(Library::IsIncluded, [&](FunctionID function, const ThinSummary& summary) {
            for (const SummaryNode& node : summary.nodes) {
                if (node.kind == SummaryNode::Kind::Allocation)
                    (m_codeOfSubstitutes.get(function.index()) ? madeByThem : madeByOthers).set(node.first);
            }
        });
        madeByThem.exclude(madeByOthers);
        m_layoutsOfSubstitutes.merge(madeByThem);
    }

    void findWhatSubstitutesAnswer()
    {
        for (size_t index : m_codeOfSubstitutes) {
            FunctionID function(static_cast<uint32_t>(index));
            for (uint32_t result = 0; result < m_program.at(function).results.size(); ++result)
                m_resultsOfSubstitutes.append(m_flow.result(function, result));
        }
        m_holdAnswersOfSubstitutes = nodesReachedFrom(Vector<FlowNodeID>(m_resultsOfSubstitutes), [](const Type& test) { return test.hasObjects(); });
    }

    // Where they get without the constructor, and whether they meet it at another place than one that is left to it.
    bool followSubstitutesByName(BitVector& nameThem) const
    {
        Vector<FlowNodeID> open;
        forEachSummary(Library::IsIncluded, [&](FunctionID function, const ThinSummary& summary) {
            for (uint32_t number = 0; number < summary.nodes.size(); ++number) {
                if (summary.nodes[number].kind == SummaryNode::Kind::Closure && m_substitutes.get(summary.nodes[number].first))
                    open.append(m_flow.nodeOf(function, number));
            }
        });
        for (uint32_t index = 0; index < m_program.variables.size(); ++index) {
            if (const Variable& variable = m_program.variables[index]; variable.initialization == VariableInitialization::Function && m_substitutes.get(variable.function.index()))
                open.append(m_flow.variable(VariableID(index)));
        }
        nameThem = nodesReachedFrom(WTF::move(open), passesConstructor, { }, m_holdConstructor);

        BitVector meetings(m_flow.numberOfNodes());
        for (uint32_t node : nameThem) {
            if (m_holdConstructor.get(node))
                return true;
            m_flow.forEachEdgeOutOf(FlowNodeID(node), scopedLambda<void(FlowNodeID, TypeID)>([&](FlowNodeID to, TypeID test) {
                if (m_holdConstructor.get(to.index()) && !m_placesLeftToConstructor.get(to.index()) && (!test || passesConstructor(m_program.types.at(test))))
                    meetings.set(to.index());
            }));
        }
        for (auto [function, joinsLeft] : m_joinsTakenBySubstitutes) {
            const ThinSummary& summary = m_flow.summaries.at(function);
            for (uint32_t number = 0; number < summary.nodes.size() && joinsLeft; ++number) {
                if (summary.nodes[number].kind == SummaryNode::Kind::Join && meetings.clear(m_flow.nodeOf(function, number).index()))
                    --joinsLeft;
            }
        }
        // The flow may hand what a function returns to each call.
        auto leavesResultToConstructor = [&](FunctionID callee) { return !m_program.at(callee).results.isEmpty() && m_placesLeftToConstructor.get(m_flow.result(callee, 0).index()); };
        forEachSummary(Library::IsIncluded, [&](FunctionID function, const ThinSummary& summary) {
            for (uint32_t number = 0; number < summary.nodes.size(); ++number) {
                FlowNodeID node = m_flow.nodeOf(function, number);
                if (summary.nodes[number].kind != SummaryNode::Kind::ResultOfCall || !m_holdConstructor.get(node.index()))
                    continue;
                const LinkFlow::CalleesOfCall& callees = m_flow.calleesOfCallsAsSettled()[m_flow.firstCallOfFunction[function.index()] + summary.nodes[number].first];
                if (std::ranges::any_of(callees.listed(), [&](FunctionID callee) { return m_flow.listsReturns(callee) && leavesResultToConstructor(callee); }))
                    meetings.set(node.index(), callees.mayEnterLost || !callees.shared().isEmpty() || !std::ranges::all_of(callees.listed(), leavesResultToConstructor));
            }
        });
        return !meetings.isEmpty();
    }

    // Other code may make some constants beside the class. What makes more than that by name uses it.
    void findWhatBelongsToSubstitutes()
    {
        findWhatIsStoredAsConstructor();
        if (m_constructorMayBeReplaced)
            m_substitutes.clearAll();
        if (m_substitutes.isEmpty())
            return;
        for (bool foundSome = true; std::exchange(foundSome, false);) {
            for (uint32_t index = 0; index < m_program.layouts.size(); ++index) {
                const Layout& layout = m_program.layouts[index];
                if (!layout.constructor || m_layoutsOfSubstitutes.get(index))
                    continue;
                if (layout.base && m_layoutsOfSubstitutes.get(layout.base.index()))
                    m_substitutes.set(layout.constructor.index());
                if (m_substitutes.get(layout.constructor.index())) {
                    m_layoutsOfSubstitutes.set(index);
                    foundSome = true;
                }
            }
        }
        findCodeOfSubstitutes();
        findWhatOnlySubstitutesMake();

        BitVector modules;
        for (size_t index : m_substitutes)
            modules.set(m_program.at(FunctionID(static_cast<uint32_t>(index))).module.index());
        BitVector nameThem;
        bool someIsInUse = followSubstitutesByName(nameThem);
        forEachSummary(Library::IsLeftOut, [&](FunctionID function, const ThinSummary& summary) {
            if (someIsInUse)
                return;
            auto namesSome = [&](uint32_t node) {
                if (node == noSummaryNode || m_holdConstructor.get(m_flow.nodeOf(function, node).index()))
                    return false;
                LinkType type = m_flow.typeAt(m_flow.nodeOf(function, node));
                return nameThem.get(m_flow.nodeOf(function, node).index()) || std::ranges::any_of(fewFunctionsOf(m_flow, type), [&](FunctionID named) {
                    return m_substitutes.get(named.index()) || (m_codeOfSubstitutes.get(named.index()) && !m_madeWithoutConstructor.get(named.index()));
                });
            };
            for (const SummaryChange& change : summary.changes) {
                if (change.kind != SummaryChange::Kind::BecomesPrototype || change.other == noSummaryNode || !namesSome(change.subject))
                    continue;
                LinkType heir = m_flow.typeAt(m_flow.nodeOf(function, change.other));
                someIsInUse |= std::ranges::any_of(fewFunctionsOf(m_flow, heir), [&](FunctionID named) { return !m_codeOfSubstitutes.get(named.index()); });
            }
            bool standsBesideSome = m_program.at(function).isModuleBody() ? modules.get(m_program.at(function).module.index()) : std::ranges::any_of(summary.nodes, [&](const SummaryNode& node) {
                return node.kind == SummaryNode::Kind::Closure && m_substitutes.get(node.first);
            });
            for (uint32_t number = 0; number < summary.nodes.size() && !someIsInUse; ++number) {
                const SummaryNode& node = summary.nodes[number];
                const SummaryCall* call = node.kind == SummaryNode::Kind::ResultOfCall ? &summary.calls[node.first] : nullptr;
                if (call && m_callsWithoutConstructor.get(m_flow.firstCallOfFunction[function.index()] + node.first))
                    continue;
                if (call && call->builtin == Builtins::ReflectConstruct)
                    someIsInUse |= std::ranges::any_of(summary.arguments.span().subspan(call->firstArgument, call->numberOfArguments), namesSome);
                if (call ? !namesSome(call->subject) && !namesSome(call->receiver) : node.kind != SummaryNode::Kind::ResultOfAccess || !namesSome(summary.accesses[node.first].subject))
                    continue;
                LinkType answer = m_flow.typeAt(m_flow.nodeOf(function, number));
                someIsInUse |= (call && call->key == m_program.keyOf(BuiltinNames::bind)) || std::ranges::any_of(fewFunctionsOf(m_flow, answer), [&](FunctionID member) {
                    return m_codeOfSubstitutes.get(member.index()) && !m_substitutes.get(member.index());
                });
                bool isMadeByThem = call && answer.classes != LinkType::Classes::None;
                m_flow.forEachLayoutOf(answer, [&](LayoutID layout) { isMadeByThem |= m_layoutsOfSubstitutes.get(layout.index()); });
                if (!isMadeByThem)
                    continue;
                someIsInUse |= !standsBesideSome || (call && call->isInLoop);
                m_madeByNameOfSubstitutes.append(m_flow.nodeOf(function, number));
            }
        });
        if (!someIsInUse) {
            findWhatSubstitutesAnswer();
            return;
        }
        m_substitutes.clearAll();
        m_layoutsOfSubstitutes.clearAll();
        m_codeOfSubstitutes.clearAll();
        m_madeByNameOfSubstitutes.clear();
        m_constructorMayBeReplaced = !whatMayBeConstructorIsStoredAlone();
    }

    void findMakers()
    {
        forEachSummary(Library::IsLeftOut, [&](FunctionID function, const ThinSummary& summary) {
            auto isToConstructor = [&](const auto& access) {
                if (!namesConstructor(access.key))
                    return false;
                BuiltinID holder = m_flow.typeAt(m_flow.nodeOf(function, access.subject)).builtin;
                return holder && m_flow.isGlobalObject(m_program.builtins().canonicalID(holder));
            };
            for (const SummaryChange& change : summary.changes)
                m_constructorMayBeReplaced |= change.kind == SummaryChange::Kind::Deletes && isToConstructor(change);
            BitVector accessesToConstructor;
            for (size_t number = 0; number < summary.accesses.size(); ++number) {
                if (isToConstructor(summary.accesses[number]))
                    accessesToConstructor.set(number);
            }
            for (uint32_t number = 0; number < summary.nodes.size(); ++number) {
                const SummaryNode& node = summary.nodes[number];
                if (node.kind == SummaryNode::Kind::ResultOfAccess) {
                    if (summary.accesses[node.first].kind == SummaryAccess::Kind::Read && accessesToConstructor.get(node.first))
                        m_constructors.append(m_flow.nodeOf(function, number));
                } else if (node.kind == SummaryNode::Kind::ResultOfCall) {
                    const SummaryCall& call = summary.calls[node.first];
                    if (call.callee == SummaryCall::Callee::Builtin && call.builtin == Builtins::LinkTimeConstantDecimalLiteral)
                        m_decimals.append(m_flow.nodeOf(function, number));
                    else if (isConstructionByValue(call))
                        m_constructions.append(step(m_flow.nodeOf(function, call.subject), m_flow.nodeOf(function, number)));
                }
            }
            if (!accessesToConstructor.isEmpty())
                m_accessesToConstructor.append({ function, WTF::move(accessesToConstructor) });
        });
    }

    // What goes in there comes out everywhere: unseen code, and the nodes at which the flow gathers what it has lost.
    // Lists that meet share their contents through one of them. Which one depends on the order of the work.
    void findPools()
    {
        m_standInProgram.ensureSize(m_flow.numberOfNodes());
        forEachSummary(Library::IsIncluded, [&](FunctionID function, const ThinSummary& summary) {
            for (uint32_t number = 0; number < summary.nodes.size(); ++number) {
                if (summary.nodes[number].kind != SummaryNode::Kind::Contents)
                    m_standInProgram.quickSet(m_flow.nodeOf(function, number).index());
            }
        });
        forEachField([&](FieldReference, FlowNodeID node) {
            m_standInProgram.quickSet(node.index());
        });
        forEachAppendedField([&](LayoutID layout, PropertyKeyID key, FlowNodeID node) {
            m_standInProgram.quickSet(node.index());
            if (FlowNodeID stored = m_flow.findAppendedStoreNode(layout, key))
                m_standInProgram.quickSet(stored.index());
        });
        m_pools.ensureSize(m_flow.numberOfNodes());
        for (uint32_t node = 0; node < m_flow.numberOfNodes(); ++node) {
            if (!m_standInProgram.quickGet(node) && isLost(m_flow.typeAt(FlowNodeID(node))))
                m_pools.quickSet(node);
        }
        // So does what has been laid at the places of a written list by the time its family has none.
        BitVector listsOfWhatIsLost;
        m_flow.forEachContents(scopedLambda<void(SiteID, SlotOfContents, FlowNodeID)>([&](SiteID site, SlotOfContents slot, FlowNodeID node) {
            if (slot == SlotOfContents(ContentsSlot::Element) && m_pools.quickGet(node.index()))
                listsOfWhatIsLost.set(site.index());
        }));
        m_flow.forEachContents(scopedLambda<void(SiteID, SlotOfContents, FlowNodeID)>([&](SiteID site, SlotOfContents slot, FlowNodeID node) {
            if (slot.writtenPlace() && listsOfWhatIsLost.get(site.index()))
                m_pools.quickSet(node.index());
        }));
        m_pools.quickSet(m_flow.unseen().index());
    }

    BitVector nodesReachedFrom(Vector<FlowNodeID>&& open, bool (*isPassed)(const Type& test), std::span<const Step> stepsBesideEdges = { }, const BitVector& closedToEdges = { }) const
    {
        BitVector reached = m_pools;
        reached.ensureSize(m_flow.numberOfNodes() + m_program.types.numberOfPropertyKeys());
        while (!open.isEmpty()) {
            FlowNodeID node = open.takeLast();
            if (reached.set(node.index()))
                continue;
            m_flow.forEachEdgeOutOf(node, scopedLambda<void(FlowNodeID, TypeID)>([&](FlowNodeID to, TypeID test) {
                if (!reached.quickGet(to.index()) && !closedToEdges.get(to.index()) && (!test || isPassed(m_program.types.at(test))))
                    open.append(to);
            }));
            for (Step step : std::ranges::equal_range(stepsBesideEdges, node, { }, startOf))
                open.append(endOf(step));
        }
        reached.exclude(m_pools);
        return reached;
    }

    void findMethodsAddedToPrototype()
    {
        Vector<FlowNodeID> reads;
        forEachSummary(Library::IsLeftOut, [&](FunctionID function, const ThinSummary& summary) {
            for (uint32_t number = 0; number < summary.nodes.size(); ++number) {
                if (summary.nodes[number].kind != SummaryNode::Kind::ResultOfAccess)
                    continue;
                if (const SummaryAccess& read = summary.accesses[summary.nodes[number].first]; read.key == m_program.keyOf(BuiltinNames::prototype) && m_holdConstructor.get(m_flow.nodeOf(function, read.subject).index()))
                    reads.append(m_flow.nodeOf(function, number));
            }
        });
        BitVector holdPrototype = reads.isEmpty() ? BitVector() : nodesReachedFrom(WTF::move(reads), passesEveryObject);
        forEachSummary(Library::IsLeftOut, [&](FunctionID function, const ThinSummary& summary) {
            for (const SummaryAccess& store : summary.accesses) {
                if (!store.laysValueInSightUnderName() || store.value == noSummaryNode || !isNamed(store.key))
                    continue;
                bool isToConstructor = m_holdConstructor.get(m_flow.nodeOf(function, store.subject).index());
                if (!isToConstructor && !holdPrototype.get(m_flow.nodeOf(function, store.subject).index()))
                    continue;
                LinkType laid = m_flow.typeAt(m_flow.nodeOf(function, store.value));
                std::span<const FunctionID> functions = fewFunctionsOf(m_flow, laid);
                if (!functions.empty() && std::ranges::all_of(functions, [&](FunctionID added) { return m_madeWithoutConstructor.get(added.index()); }))
                    continue;
                if (!isToConstructor)
                    m_namesAddedToPrototype.set(store.key.index());
                for (FunctionID added : functions) {
                    (isToConstructor ? m_functionsAddedToConstructor : m_methodsAddedToPrototype).set(added.index());
                    if (std::optional<unsigned> thisValue = m_program.at(added).thisParameterIndex(); thisValue && !isToConstructor && m_flow.reached.get(added.index()))
                        m_decimals.append(m_flow.parameter(added, *thisValue));
                }
            }
        });
    }

    bool textsAnswerTo(PropertyKeyID key) const
    {
        BuiltinName name = m_program.builtinNameOf(key);
        return name && std::ranges::contains(m_program.builtins().classesWithInstanceMember(name), BuiltinClassID(BuiltinClasses::String));
    }

    // No other function of the program is taken for a method of Decimal.
    void findWhatDecimalsRefuse()
    {
        m_areTakenForOtherObjects.ensureSize(m_flow.numberOfNodes());
        m_areTakenForPrimitives.ensureSize(m_flow.numberOfNodes());
        forEachSummary(Library::IsLeftOut, [&](FunctionID function, const ThinSummary& summary) {
            if (std::optional<unsigned> thisValue = m_program.at(function).thisParameterIndex(); thisValue && !m_methodsAddedToPrototype.get(function.index()))
                m_areTakenForOtherObjects.quickSet(m_flow.parameter(function, *thisValue).index());
            auto noteAsked = [&](uint32_t subject, PropertyKeyID key) {
                if (isNamed(key) && !m_program.decimalsAnswerTo(key) && !m_namesAddedToPrototype.get(key.index()))
                    (textsAnswerTo(key) ? m_areTakenForPrimitives : m_areTakenForOtherObjects).quickSet(m_flow.nodeOf(function, subject).index());
            };
            for (const SummaryAccess& access : summary.accesses) {
                if (access.keyIsSurelyIndex)
                    m_areTakenForOtherObjects.quickSet(m_flow.nodeOf(function, access.subject).index());
                noteAsked(access.subject, access.key);
            }
            for (const SummaryCall& call : summary.calls) {
                if (call.callee == SummaryCall::Callee::Name && !call.isMadeByProtocol && call.receiver != noSummaryNode)
                    noteAsked(call.receiver, call.key);
            }
            for (const SummaryOperator& found : summary.operators) {
                for (uint32_t operand : found.operands) {
                    if (operand != noSummaryNode && allNumericOperators.contains(found.opcode))
                        m_areTakenForPrimitives.quickSet(m_flow.nodeOf(function, operand).index());
                }
            }
        });
    }

    FunctionID callbackOf(FunctionID function, const ThinSummary& summary, const SummaryCall& call) const
    {
        static constexpr std::array methods { BuiltinNames::every, BuiltinNames::filter, BuiltinNames::find, BuiltinNames::findIndex, BuiltinNames::findLast, BuiltinNames::findLastIndex, BuiltinNames::flatMap,
            BuiltinNames::forEach, BuiltinNames::map, BuiltinNames::reduce, BuiltinNames::reduceRight, BuiltinNames::some, BuiltinNames::sort, BuiltinNames::toSorted };
        if (!isWrittenCallOfMethod(call) || !call.numberOfArguments || std::ranges::none_of(methods, [&](BuiltinName method) { return call.key == m_program.keyOf(method); }))
            return { };
        LinkType passed = m_flow.typeAt(m_flow.nodeOf(function, summary.arguments[call.firstArgument]));
        return passed.functions == LinkType::Functions::Closure && !passed.hasUnknownObjects && m_flow.reached.get(passed.function.index()) ? passed.function : FunctionID();
    }

    // The flow follows nothing through a method of a list that is out of sight.
    void findCallbacks()
    {
        forEachSummary(Library::IsLeftOut, [&](FunctionID function, const ThinSummary& summary) {
            for (const SummaryCall& call : summary.calls) {
                FunctionID callback = callbackOf(function, summary, call);
                if (!callback)
                    continue;
                m_callbacks.append({ function, call.site, call.key, callback });
                if (call.key == m_program.keyOf(BuiltinNames::forEach) && summary.nodes[summary.arguments[call.firstArgument]].kind == SummaryNode::Kind::Closure)
                    m_callbacksOfForEach.set(callback.index());
            }
            for (uint32_t number = 0; number < summary.nodes.size(); ++number) {
                if (summary.nodes[number].kind != SummaryNode::Kind::ResultOfCall)
                    continue;
                const SummaryCall& call = summary.calls[summary.nodes[number].first];
                bool hasStart = call.numberOfArguments == 2 && (call.key == m_program.keyOf(BuiltinNames::reduce) || call.key == m_program.keyOf(BuiltinNames::reduceRight));
                FunctionID callback = hasStart ? callbackOf(function, summary, call) : FunctionID();
                if (!callback || !m_program.at(callback).numberOfPositionalParameters() || m_program.at(callback).isCoroutine())
                    continue;
                for (FlowNodeID total : { m_flow.nodeOf(function, summary.arguments[call.firstArgument + 1]), m_flow.result(callback, 0) }) {
                    m_stepsThroughFolds.append(step(total, m_flow.parameter(callback, m_program.at(callback).firstParameterIndex())));
                    m_stepsThroughFolds.append(step(total, m_flow.nodeOf(function, number)));
                }
            }
        });
    }

    // To the flow a Decimal is an unknown object: it follows none from the receiver to the result.
    Vector<Step> findOperations()
    {
        Vector<Step> operations;
        m_operationsThatAreRead.ensureSize(m_flow.firstCallOfFunction.last());
        forEachSummary(Library::IsLeftOut, [&](FunctionID function, const ThinSummary& summary) {
            for (uint32_t number = summary.nodes.size(); number--;) {
                if (summary.nodes[number].kind != SummaryNode::Kind::ResultOfCall)
                    continue;
                const SummaryCall& call = summary.calls[summary.nodes[number].first];
                std::optional<DecimalOperation> operation = operationOf(call);
                if (!operation || !givesDecimal(*operation) || (call.isInTailPosition && m_callbacksOfForEach.get(function.index())))
                    continue;
                FlowNodeID receiver = m_flow.nodeOf(function, call.receiver);
                FlowNodeID result = m_flow.nodeOf(function, number);
                if (m_areTakenForOtherObjects.quickGet(result.index()) || m_areTakenForPrimitives.quickGet(result.index())) {
                    m_areTakenForOtherObjects.quickSet(receiver.index());
                    continue;
                }
                operations.append(step(receiver, result));
                m_waysBackToReceivers.append({ *operation, step(result, receiver) });
                m_operationsThatAreRead.set(m_flow.firstCallOfFunction[function.index()] + summary.nodes[number].first);
            }
        });
        std::ranges::sort(operations);
        return operations;
    }

    // What does not read the result means another method: add() of a Set.
    std::optional<DecimalOperation> operationThatCountsAt(FunctionID function, const ThinSummary& summary, uint32_t call) const
    {
        std::optional<DecimalOperation> operation = operationOf(summary.calls[call]);
        if (operation && givesDecimal(*operation) && !m_operationsThatAreRead.get(m_flow.firstCallOfFunction[function.index()] + call))
            return std::nullopt;
        return operation;
    }

    std::span<const LayoutID> layoutsDeclaredFor(FunctionID function, uint32_t parameter, OptionSet<PositionFlags> leftOut = { }) const
    {
        const DeclaredType* declared = m_program.at(function).declaredEntryParameter(parameter);
        if (!declared || !declared->written() || declared->writtenFlags().containsAny(leftOut))
            return { };
        return membersOf(TypeReader(m_program), m_program.types.at(declared->written()));
    }
    std::span<const LayoutID> layoutsDeclaredFor(FunctionID function, const SummaryNode& node, OptionSet<PositionFlags> leftOut = { }) const
    {
        return node.kind == SummaryNode::Kind::Parameter ? layoutsDeclaredFor(function, node.first, leftOut) : std::span<const LayoutID>();
    }

    // What is written beside a parameter counts where it may come out of a pool. The members of a class get there with its instances, and hardly anything calls them there.
    Vector<FlowNodeID> findParametersTakenAtTheirWord() const
    {
        Vector<FlowNodeID> open;
        for (uint32_t node : m_standInProgram) {
            if (LinkType type = m_flow.typeAt(FlowNodeID(node)); !m_holdDecimals.quickGet(node) && (type.hasUnknownObjects || isLost(type)))
                open.append(FlowNodeID(node));
        }
        BitVector arePassedWhatIsOutOfSight(m_flow.numberOfNodes());
        while (!open.isEmpty()) {
            m_flow.forEachEdgeOutOf(open.takeLast(), scopedLambda<void(FlowNodeID, TypeID)>([&](FlowNodeID to, TypeID) {
                if (!arePassedWhatIsOutOfSight.quickSet(to.index()) && !m_standInProgram.quickGet(to.index()) && !m_pools.quickGet(to.index()))
                    open.append(to);
            }));
        }
        Vector<FlowNodeID> parameters;
        forEachSummary(Library::IsLeftOut, [&](FunctionID function, const ThinSummary& summary) {
            bool isHandedOn = m_program.at(function).kind == FunctionKind::Plain || m_program.at(function).kind == FunctionKind::Arrow;
            for (uint32_t number = 0; number < summary.nodes.size(); ++number) {
                FlowNodeID node = m_flow.nodeOf(function, number);
                if (!m_holdDecimals.quickGet(node.index()) || m_holdKnownObjects.quickGet(node.index()))
                    continue;
                bool isPassed = arePassedWhatIsOutOfSight.quickGet(node.index());
                LinkType type = m_flow.typeAt(node);
                bool mayArrive = std::ranges::any_of(layoutsDeclaredFor(function, summary.nodes[number], { PositionFlags::IsFromCompiler, PositionFlags::IsExpected }), [&](LayoutID layout) {
                    if (m_layoutsOfSubstitutes.get(layout.index()))
                        return false;
                    if (m_flow.escapedLayouts.get(layout.index()) && (isPassed || (isHandedOn && m_flow.escapedFunctions.get(function.index()))))
                        return true;
                    return (isPassed || isHandedOn) && isLost(type) && m_flow.unitedLayouts.areUnited(layout.index(), type.layout.index());
                });
                if (mayArrive)
                    parameters.append(node);
            }
        });
        return parameters;
    }

    // What a method of the program gives counts where an object that has it arrives by another way than out of a pool.
    // How many nodes the flow has made for one purpose depends on its threads, so none of them is asked what it holds.
    void findKnownObjects(std::span<const Step> operations, Vector<FlowNodeID>&& holders)
    {
        BitVector results(m_flow.numberOfNodes());
        Vector<Step> callsOfMethods = m_stepsThroughFolds;
        for (Step operation : operations) {
            results.quickSet(endOf(operation).index());
            if (LinkType result = m_flow.typeAt(endOf(operation)); namesObjects(result) || holdsOnlyWhatSubstitutesMake(result))
                callsOfMethods.append(operation);
        }
        for (FlowNodeID result : m_resultsOfSubstitutes)
            results.quickSet(result.index());
        holders.appendVector(m_madeByNameOfSubstitutes);
        for (uint32_t node : m_standInProgram) {
            LinkType type = m_flow.typeAt(FlowNodeID(node));
            if (m_holdAnswersOfSubstitutes.get(node))
                type.classes = LinkType::Classes::None;
            if ((namesObjects(type) && !isLost(type) && !results.quickGet(node)) || (type.hasUnknownObjects && m_areTakenForOtherObjects.quickGet(node)))
                holders.append(FlowNodeID(node));
        }
        std::ranges::sort(callsOfMethods);
        m_holdKnownObjects = nodesReachedFrom(WTF::move(holders), [](const Type& test) { return test.hasObjects(); }, callsOfMethods.span(), results);
    }

    FlowNodeID findFieldOfDeclaredHolder(FunctionID function, const SummaryNode& holder, PropertyKeyID key) const
    {
        std::span<const LayoutID> layouts = layoutsDeclaredFor(function, holder);
        std::optional<FieldReference> field = layouts.size() == 1 ? findField(m_program, layouts[0], key) : std::nullopt;
        return field ? m_flow.field(*field) : FlowNodeID();
    }

    void noteMethod(DecimalOperation name, const LinkType& laid)
    {
        if (laid.functions == LinkType::Functions::None)
            return;
        const Function* method = laid.functions == LinkType::Functions::Closure ? &m_program.at(laid.function) : nullptr;
        if (method && (!m_flow.reached.get(laid.function.index()) || isLeftOut(laid.function)))
            return;
        m_firstParametersOfMethods.append({ name, method && method->numberOfPositionalParameters() ? m_flow.parameter(laid.function, method->firstParameterIndex()) : FlowNodeID() });
        if (!method)
            return;
        const ThinSummary& summary = m_flow.summaries.at(laid.function);
        for (const SummaryEdge& edge : summary.edges) {
            if (summary.nodes[edge.to].kind == SummaryNode::Kind::Result)
                m_returnedByMethods.append({ name, m_flow.nodeOf(laid.function, edge.from) });
        }
    }

    // The flow loses sight of holders. What they are declared to be tells what is read, and so does a name under which no other object is laid.
    // It lays no edge past an await.
    void addStepsUnderKeys(Vector<Step>& steps)
    {
        BitVector giveOtherObjects(m_flow.numberOfNodes() + m_program.types.numberOfPropertyKeys());
        auto noteLaidUnder = [&](PropertyKeyID key, FlowNodeID value) {
            if (!isNamed(key))
                return;
            if (std::optional<DecimalOperation> operation = m_program.decimalOperationNamed(key))
                noteMethod(*operation, m_flow.typeAt(value));
            if (m_holdKnownObjects.get(value.index()))
                giveOtherObjects.set(nodeOf(key).index());
            else if (m_flow.typeAt(value).hasUnknownObjects)
                steps.append(step(value, nodeOf(key)));
        };
        forEachField([&](FieldReference field, FlowNodeID node) {
            noteLaidUnder(m_program.at(field.layout).fields[field.field].key, node);
        });
        forEachSummary(Library::IsIncluded, [&](FunctionID function, const ThinSummary& summary) {
            for (const SummaryAccess& access : summary.accesses) {
                if (access.laysValueInSightUnderName() && access.value != noSummaryNode)
                    noteLaidUnder(access.key, m_flow.nodeOf(function, access.value));
                if (uint32_t whatIsNoPromise = access.whatHoldsNothing(); whatIsNoPromise != noSummaryNode)
                    steps.append(step(m_flow.nodeOf(function, access.subject), m_flow.nodeOf(function, whatIsNoPromise)));
            }
            for (const SummaryMember& member : summary.members)
                noteLaidUnder(member.key, m_flow.nodeOf(function, member.value));
            for (uint32_t number = 0; number < summary.nodes.size(); ++number) {
                if (summary.nodes[number].kind != SummaryNode::Kind::ResultOfAccess)
                    continue;
                const SummaryAccess& read = summary.accesses[summary.nodes[number].first];
                if (read.kind != SummaryAccess::Kind::Read || read.isToContents() || !isNamed(read.key))
                    continue;
                FlowNodeID field = findFieldOfDeclaredHolder(function, summary.nodes[read.subject], read.key);
                if (field && m_holdKnownObjects.get(field.index()))
                    continue;
                FlowNodeID result = m_flow.nodeOf(function, number);
                for (FlowNodeID source : { field, nodeOf(read.key) }) {
                    if (!source)
                        continue;
                    steps.append(step(source, result));
                    if (m_areTakenForOtherObjects.quickGet(result.index()))
                        giveOtherObjects.set(source.index());
                }
            }
        });
        steps.removeAllMatching([&](Step step) {
            return giveOtherObjects.get(startOf(step).index());
        });
    }

    bool isOutOfSight(FlowNodeID node) const { return m_flow.typeAt(node).hasUnknownObjects && !m_holdKnownObjects.get(node.index()); }

    bool mayTakeDecimals(FlowNodeID parameter) const
    {
        return !parameter || m_holdDecimals.get(parameter.index()) || !(m_holdKnownObjects.get(parameter.index()) || m_areTakenForPrimitives.quickGet(parameter.index()));
    }

    // A Decimal takes nothing but another. What takes one is another, unless a method of the program may.
    enum class Operand : bool { Argument, Receiver };
    void addStepsToOperandsOutOfSight(Vector<Step>& steps, Operand operand) const
    {
        std::array<bool, numberOfDecimalOperations> someMethodTakes { };
        for (auto [name, parameter] : m_firstParametersOfMethods)
            someMethodTakes[static_cast<size_t>(name)] |= operand == Operand::Receiver && mayTakeDecimals(parameter);
        forEachSummary(Library::IsLeftOut, [&](FunctionID function, const ThinSummary& summary) {
            for (uint32_t number = 0; number < summary.calls.size(); ++number) {
                const SummaryCall& call = summary.calls[number];
                std::optional<DecimalOperation> operation = operationThatCountsAt(function, summary, number);
                if (!operation || !takesOtherDecimal(*operation) || call.numberOfArguments != 1 || someMethodTakes[static_cast<size_t>(*operation)])
                    continue;
                FlowNodeID receiver = m_flow.nodeOf(function, call.receiver);
                FlowNodeID argument = m_flow.nodeOf(function, summary.arguments[call.firstArgument]);
                if (isOutOfSight(receiver) && isOutOfSight(argument))
                    steps.append(operand == Operand::Argument ? step(receiver, argument) : step(argument, receiver));
            }
        });
        std::ranges::sort(steps);
    }

    // So is what gives one.
    void addStepsToReceiversOfResults(Vector<Step>& steps) const
    {
        BitVector mayBeDecimals = m_holdDecimals;
        for (auto [name, way] : m_waysBackToReceivers) {
            if (isOutOfSight(endOf(way)))
                mayBeDecimals.set(startOf(way).index());
        }
        std::array<bool, numberOfDecimalOperations> someMethodGives { };
        for (auto [name, returned] : m_returnedByMethods)
            someMethodGives[static_cast<size_t>(name)] |= mayBeDecimals.get(returned.index());
        for (auto [name, way] : m_waysBackToReceivers) {
            if (!someMethodGives[static_cast<size_t>(name)] && isOutOfSight(endOf(way)))
                steps.append(way);
        }
        std::ranges::sort(steps);
    }

    void follow(Vector<Step> steps, Vector<FlowNodeID>&& holdersOfKnownObjects)
    {
        findKnownObjects(steps.span(), WTF::move(holdersOfKnownObjects));
        m_firstParametersOfMethods.shrink(0);
        m_returnedByMethods.shrink(0);
        addStepsUnderKeys(steps);
        steps.appendVector(m_stepsThroughFolds);
        for (Operand operand : { Operand::Argument, Operand::Receiver }) {
            addStepsToOperandsOutOfSight(steps, operand);
            m_holdDecimals = nodesReachedFrom(Vector<FlowNodeID>(m_decimals), passesEveryObject, steps.span());
        }
        addStepsToReceiversOfResults(steps);
        m_holdDecimals = nodesReachedFrom(Vector<FlowNodeID>(m_decimals), passesEveryObject, steps.span());
    }

    bool mayMeetDecimalsOutOfSight(FunctionID function, const ThinSummary& summary, const SummaryCall& call, DecimalOperation operation) const
    {
        if (!isOutOfSight(m_flow.nodeOf(function, call.receiver)))
            return false;
        FlowNodeID argument = call.numberOfArguments == 1 ? m_flow.nodeOf(function, summary.arguments[call.firstArgument]) : FlowNodeID();
        if (takesOtherDecimal(operation))
            return argument && (m_holdDecimals.get(argument.index()) || isOutOfSight(argument));
        if (operation == DecimalOperation::Round || operation == DecimalOperation::Scale10)
            return argument || (operation == DecimalOperation::Round && call.numberOfArguments == 2);
        // Everything has a text, and numbers take no options.
        if (operation == DecimalOperation::ToFixed)
            return argument && m_holdKnownObjects.get(argument.index());
        return operation < DecimalOperation::ToString && !call.numberOfArguments;
    }

    // The classes of the library stay with it.
    bool nothingElseReckonsUnderName(FunctionID function, const ThinSummary& summary, const SummaryCall& call, DecimalOperation operation) const
    {
        if (!givesDecimal(operation) || !takesOtherDecimal(operation) || std::ranges::contains(m_firstParametersOfMethods, operation, &std::pair<DecimalOperation, FlowNodeID>::first))
            return false;
        return isOutOfSight(m_flow.nodeOf(function, summary.arguments[call.firstArgument]));
    }

    Vector<LinkedCallOnDecimals> listCalls() const
    {
        Vector<LinkedCallOnDecimals> calls;
        forEachSummary(Library::IsLeftOut, [&](FunctionID function, const ThinSummary& summary) {
            for (uint32_t number = 0; number < summary.calls.size(); ++number) {
                const SummaryCall& call = summary.calls[number];
                std::optional<DecimalOperation> operation = operationThatCountsAt(function, summary, number);
                if (!operation)
                    continue;
                if (FlowNodeID receiver = m_flow.nodeOf(function, call.receiver); m_holdDecimals.get(receiver.index()))
                    calls.append({ function, call.site, m_constructorMayBeReplaced || m_holdKnownObjects.get(receiver.index()) });
                else if (mayMeetDecimalsOutOfSight(function, summary, call, *operation))
                    calls.append({ function, call.site, m_constructorMayBeReplaced || !nothingElseReckonsUnderName(function, summary, call, *operation) });
            }
        });
        std::ranges::sort(calls, { }, [](const LinkedCallOnDecimals& call) { return LinkTables::placeOfSite(call.function, call.site); });
        return calls;
    }

    Vector<uint64_t> listConstructions() const
    {
        Vector<uint64_t> constructions;
        forEachSummary(Library::IsLeftOut, [&](FunctionID function, const ThinSummary& summary) {
            for (const SummaryCall& call : summary.calls) {
                if (m_constructorMayBeReplaced || !isConstructionByValue(call) || !call.site || call.passesList || call.numberOfArguments != 1 || call.newTarget != noSummaryNode)
                    continue;
                FlowNodeID callee = m_flow.nodeOf(function, call.subject);
                if (LinkType held = m_flow.typeAt(callee); m_holdConstructor.get(callee.index()) && !held.holdsLostBuiltins && !namesFunctionsOrBuiltins(held))
                    constructions.append(LinkTables::placeOfSite(function, call.site));
            }
        });
        std::ranges::sort(constructions);
        return constructions;
    }

    Vector<FieldReference> listFields() const
    {
        Vector<FieldReference> fields;
        forEachField([&](FieldReference field, FlowNodeID node) {
            if (m_holdDecimals.get(node.index()))
                fields.append(field);
        });
        return fields;
    }

    Vector<uint64_t> listAppendedFields() const
    {
        Vector<uint64_t> fields;
        forEachAppendedField([&](LayoutID layout, PropertyKeyID key, FlowNodeID node) {
            if (m_holdDecimals.get(node.index()))
                fields.append(LinkedDecimals::placeOfAppendedField(layout, key));
        });
        std::ranges::sort(fields);
        return fields;
    }

    const LinkFlow& m_flow;
    const Program& m_program;
    Vector<FlowNodeID> m_constructors;
    Vector<Step> m_constructions;
    Vector<FlowNodeID> m_decimals;
    Vector<FlowNodeID> m_madeByNameOfSubstitutes;
    Vector<LinkedCallback> m_callbacks;
    Vector<Step> m_stepsThroughFolds;
    BitVector m_callbacksOfForEach;
    BitVector m_standInProgram;
    BitVector m_pools;
    BitVector m_holdConstructor;
    BitVector m_substitutes;
    BitVector m_layoutsOfSubstitutes;
    BitVector m_codeOfSubstitutes;
    Vector<std::pair<FunctionID, BitVector>> m_accessesToConstructor;
    Vector<StoreOfConstructor> m_storesOfConstructors;
    BitVector m_callsWithoutConstructor;
    BitVector m_madeWithoutConstructor;
    Vector<FlowNodeID> m_resultsOfSubstitutes;
    BitVector m_holdAnswersOfSubstitutes;
    BitVector m_placesLeftToConstructor;
    Vector<std::pair<FunctionID, size_t>> m_joinsTakenBySubstitutes;
    BitVector m_functionsAddedToConstructor;
    BitVector m_namesAddedToPrototype;
    BitVector m_methodsAddedToPrototype;
    BitVector m_areTakenForOtherObjects;
    BitVector m_areTakenForPrimitives;
    BitVector m_operationsThatAreRead;
    Vector<std::pair<DecimalOperation, FlowNodeID>> m_firstParametersOfMethods;
    Vector<std::pair<DecimalOperation, FlowNodeID>> m_returnedByMethods;
    Vector<std::pair<DecimalOperation, Step>> m_waysBackToReceivers;
    BitVector m_holdKnownObjects;
    BitVector m_holdDecimals;
    bool m_constructorMayBeReplaced { false };
    bool m_constructorIsStoredAgain { false };
};

} // anonymous namespace

LinkedDecimals followDecimalsWhileWaysOfFlowStand(const LinkFlow& flow)
{
    return FollowerOfDecimals(flow).run();
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
