/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTLinkDecimals.h"

#if ENABLE(AOT)

#include "AOTBuiltinIDs.h"
#include "AOTIRProgram.h"
#include "AOTOpcodeSets.h"
#include <algorithm>

namespace JSC { namespace AOT { namespace Typed {

namespace {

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
        BitVector holdConstructor = nodesReachedFrom(WTF::move(m_constructors), [](const Type& test) { return test.anyFunction || passesEveryObject(test); });
        for (Step construction : m_constructions) {
            if (holdConstructor.get(startOf(construction).index()))
                m_decimals.append(endOf(construction));
        }
        findMethodsAddedToPrototype(holdConstructor);
        if (m_decimals.isEmpty())
            return { };
        findWhatDecimalsRefuse();
        findCallbacks();
        Vector<Step> operations = findOperations();
        follow(operations, { });
        if (Vector<FlowNodeID> parameters = findParametersTakenAtTheirWord(); !parameters.isEmpty())
            follow(operations, WTF::move(parameters));
        return { listCalls(), listFields(), listAppendedFields(), WTF::move(m_callbacks) };
    }

private:
    using Step = uint64_t;
    static Step step(FlowNodeID from, FlowNodeID to) { return static_cast<uint64_t>(from.index()) << 32 | to.index(); }
    static FlowNodeID startOf(Step step) { return FlowNodeID(static_cast<uint32_t>(step >> 32)); }
    static FlowNodeID endOf(Step step) { return FlowNodeID(static_cast<uint32_t>(step)); }

    enum class Library : bool { IsLeftOut, IsIncluded };
    void forEachSummary(Library library, NOESCAPE const ScopedLambda<void(FunctionID, const ThinSummary&)>& functor) const
    {
        for (size_t index : m_flow.reached) {
            FunctionID function(static_cast<uint32_t>(index));
            if (library == Library::IsIncluded || !isLibraryCode(m_program, m_program.at(function)))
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
    static bool namesObjects(const LinkType& type) { return (type.objects == LinkType::Objects::Lost ? !!type.layout : type.objects != LinkType::Objects::None) || type.functions != LinkType::Functions::None || type.classes != LinkType::Classes::None || type.builtin; }
    static bool isNamed(PropertyKeyID key) { return key && !liesInThread(key); }
    // Behind the nodes of the flow: no edge leaves it.
    FlowNodeID nodeOf(PropertyKeyID key) const { return FlowNodeID(static_cast<uint32_t>(m_flow.numberOfNodes() + key.index())); }

    static bool isWrittenCallOfMethod(const SummaryCall& call) { return call.callee == SummaryCall::Callee::Name && !call.isMadeByProtocol && !call.passesList && call.receiver != noSummaryNode && call.site; }
    std::optional<DecimalOperation> operationOf(const SummaryCall& call) const { return isWrittenCallOfMethod(call) ? m_program.decimalOperationNamed(call.key) : std::nullopt; }

    void findMakers()
    {
        forEachSummary(Library::IsLeftOut, [&](FunctionID function, const ThinSummary& summary) {
            auto isToConstructor = [&](const SummaryAccess& access) {
                if (!isNamed(access.key) || !m_program.namesDecimalConstructor(access.key))
                    return false;
                BuiltinID holder = m_flow.typeAt(m_flow.nodeOf(function, access.subject)).builtin;
                return holder && m_flow.isGlobalObject(m_program.builtins().canonicalID(holder));
            };
            for (const SummaryAccess& access : summary.accesses)
                m_constructorMayBeReplaced |= access.laysValueInSightUnderName() && isToConstructor(access);
            for (uint32_t number = 0; number < summary.nodes.size(); ++number) {
                const SummaryNode& node = summary.nodes[number];
                if (node.kind == SummaryNode::Kind::ResultOfAccess) {
                    if (const SummaryAccess& read = summary.accesses[node.first]; read.kind == SummaryAccess::Kind::Read && isToConstructor(read))
                        m_constructors.append(m_flow.nodeOf(function, number));
                } else if (node.kind == SummaryNode::Kind::ResultOfCall) {
                    const SummaryCall& call = summary.calls[node.first];
                    if (call.callee == SummaryCall::Callee::Builtin && call.builtin == Builtins::LinkTimeConstantDecimalLiteral)
                        m_decimals.append(m_flow.nodeOf(function, number));
                    else if (call.callee == SummaryCall::Callee::Value && call.isConstruction && !call.continuesConstruction && call.subject != noSummaryNode)
                        m_constructions.append(step(m_flow.nodeOf(function, call.subject), m_flow.nodeOf(function, number)));
                }
            }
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

    void findMethodsAddedToPrototype(const BitVector& holdConstructor)
    {
        forEachSummary(Library::IsLeftOut, [&](FunctionID function, const ThinSummary& summary) {
            for (const SummaryAccess& store : summary.accesses) {
                const SummaryNode& holder = summary.nodes[store.subject];
                if (!store.laysValueInSightUnderName() || store.value == noSummaryNode || !isNamed(store.key) || holder.kind != SummaryNode::Kind::ResultOfAccess)
                    continue;
                if (const SummaryAccess& read = summary.accesses[holder.first]; read.key != m_program.keyOf(BuiltinNames::prototype) || !holdConstructor.get(m_flow.nodeOf(function, read.subject).index()))
                    continue;
                m_namesAddedToPrototype.set(store.key.index());
                LinkType method = m_flow.typeAt(m_flow.nodeOf(function, store.value));
                if (method.functions != LinkType::Functions::Closure || !m_flow.reached.get(method.function.index()))
                    continue;
                m_methodsAddedToPrototype.set(method.function.index());
                if (std::optional<unsigned> thisValue = m_program.at(method.function).thisParameterIndex())
                    m_decimals.append(m_flow.parameter(method.function, *thisValue));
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

    std::span<const LayoutID> layoutsDeclaredFor(FunctionID function, const SummaryNode& node, OptionSet<PositionFlags> leftOut = { }) const
    {
        const DeclaredType* declared = node.kind == SummaryNode::Kind::Parameter ? m_program.at(function).declaredEntryParameter(node.first) : nullptr;
        if (!declared || !declared->written() || declared->writtenFlags().containsAny(leftOut))
            return { };
        return membersOf(TypeReader(m_program), m_program.types.at(declared->written()));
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
            if (namesObjects(m_flow.typeAt(endOf(operation))))
                callsOfMethods.append(operation);
        }
        for (uint32_t node : m_standInProgram) {
            if (LinkType type = m_flow.typeAt(FlowNodeID(node)); (namesObjects(type) && !isLost(type) && !results.quickGet(node)) || (type.hasUnknownObjects && m_areTakenForOtherObjects.quickGet(node)))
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
        if (method && (!m_flow.reached.get(laid.function.index()) || isLibraryCode(m_program, *method)))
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
        Vector<uint64_t> calls;
        forEachSummary(Library::IsLeftOut, [&](FunctionID function, const ThinSummary& summary) {
            for (uint32_t number = 0; number < summary.calls.size(); ++number) {
                const SummaryCall& call = summary.calls[number];
                std::optional<DecimalOperation> operation = operationThatCountsAt(function, summary, number);
                if (!operation)
                    continue;
                if (FlowNodeID receiver = m_flow.nodeOf(function, call.receiver); m_holdDecimals.get(receiver.index()))
                    calls.append(LinkTables::placeOfSite(function, call.site) << 1 | (m_constructorMayBeReplaced || m_holdKnownObjects.get(receiver.index())));
                else if (mayMeetDecimalsOutOfSight(function, summary, call, *operation))
                    calls.append(LinkTables::placeOfSite(function, call.site) << 1 | (m_constructorMayBeReplaced || !nothingElseReckonsUnderName(function, summary, call, *operation)));
            }
        });
        std::ranges::sort(calls);
        return calls.map([](uint64_t call) {
            return LinkedCallOnDecimals { FunctionID(static_cast<uint32_t>(call >> 33)), ValueID(static_cast<uint32_t>(call >> 1)), !!(call & 1) };
        });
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
    Vector<LinkedCallback> m_callbacks;
    Vector<Step> m_stepsThroughFolds;
    BitVector m_callbacksOfForEach;
    BitVector m_standInProgram;
    BitVector m_pools;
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
};

} // anonymous namespace

LinkedDecimals followDecimalsWhileWaysOfFlowStand(const LinkFlow& flow)
{
    return FollowerOfDecimals(flow).run();
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
