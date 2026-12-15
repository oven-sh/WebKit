/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTWalkEarlyAccesses.h"

#if ENABLE(AOT)

#include "AOTBursts.h"
#include "AOTDeclaredFunctionsInScopes.h"
#include "AOTOpcodeSets.h"
#include "AOTPlan.h"
#include "AOTWalkSharing.h"

namespace JSC { namespace AOT { namespace Typed {

static bool mayBeObjectOfEarlyAccess(Walker& walker, Reference value)
{
    TypeID type = value ? walker.ownTypeOf(value) : TypeID();
    return type && (walker.types().at(type).hasObjects() || walker.types().at(type).environment);
}

// The walk may bind a value of the input to a record that holds other things than the analysis believes. These are known not to.
static bool isTraceableForEarlyAccess(Walker& walker, const Operation& operation)
{
    static constexpr OpcodeSet given {
        Opcode::Parameter, Opcode::GetArgument, Opcode::ResultAt, Opcode::CatchValue, Opcode::Await, Opcode::AwaitBySavingFrame, Opcode::AwaitCallBySavingFrame,
        Opcode::ToThis, Opcode::ToObject, Opcode::DefineOwnProperty,
    };
    static constexpr OpcodeSet calls {
        Opcode::Call, Opcode::CallDirect, Opcode::CallInline, Opcode::CallList, Opcode::CallResolved, Opcode::CallTable, Opcode::Construct, Opcode::ConstructList,
        Opcode::SuperConstruct, Opcode::SuperConstructList, Opcode::RequireModule,
        Opcode::RequireBuiltinModule, Opcode::RequireDynamic, Opcode::ModuleNamespace,
    };
    static constexpr OpcodeSet made {
        Opcode::NewObject, Opcode::NewDictionary, Opcode::CopyObject, Opcode::CopyObjectAndDefine, Opcode::CopyTwoObjects, Opcode::NewArray, Opcode::NewArrayLike,
        Opcode::NewArrayOfGiven, Opcode::ArraySpeciesCreate, Opcode::CreateRest, Opcode::CreateMappedArguments, Opcode::CreateUnmappedArguments, Opcode::NewClosure,
        Opcode::NewClass, Opcode::Data, Opcode::NewMapFromData, Opcode::NewSetFromData, Opcode::NewRegExp, Opcode::RegExpMatchLiteral, Opcode::NewStringSplitArray,
        Opcode::NewTemplateObject, Opcode::NewPromise,
    };
    static constexpr OpcodeSet loads {
        Opcode::GetModuleVariable, Opcode::GetEnvironmentField, Opcode::GetCapture, Opcode::GetMappedArgument, Opcode::GetWordOfBoundFunction, Opcode::GetGlobalBinding,
        Opcode::GetGlobalProperty, Opcode::Builtin, Opcode::GetBuiltinValue, Opcode::GetWatchedBuiltinValue, Opcode::GetWatchedBuiltinValueOrAbsent, Opcode::PropGet,
        Opcode::PrivateGet, Opcode::SuperGet, Opcode::GetSlot, Opcode::GetSlotOrUndefined, Opcode::GetDeferredClosureSlot, Opcode::GetDeferredClosureSlotOrUndefined,
        Opcode::GetPropertyOfHeir, Opcode::GetStaticFieldOrAbsent, Opcode::GetValueAtSiteOrAbsent, Opcode::ElemGet, Opcode::ElemGetByKeyParts, Opcode::GetByValWithThis,
        Opcode::EnumeratorGetByVal, Opcode::GetKeyedProperty, Opcode::GetKeyedValueOrAbsent, Opcode::GetValueUnderKeyOrAbsent, Opcode::GetOwnValueUnderKeyOrAbsent,
        Opcode::GetArrayElement, Opcode::GetContiguousIndex, Opcode::GetOwnContiguousIndex, Opcode::GetElementInStorageOrAbsent, Opcode::GetValueAtPlaceInMap,
        Opcode::GetMapValueByTag, Opcode::GetMapValueByStringTag, Opcode::GetSharedMapValueByStringRange,
        Opcode::GetClassPrototype, Opcode::GetTemplateObjectRaw,
    };
    if (operation.opcode != Opcode::CallBuiltin)
        return (given | calls | made | loads).contains(operation.opcode);
    const BuiltinTable& table = walker.program().builtins();
    BuiltinID called = table.at(operation.overload()).builtin;
    // estimateOfHolder() makes up for the first.
    const std::array<BuiltinID, 5> helpers {
        Builtins::CompilerHelpersOwnEntriesFlat, Builtins::CompilerHelpersSortByDifference, Builtins::CompilerHelpersSortByReversedDifference,
        Builtins::CompilerHelpersToSortedByDifference, Builtins::CompilerHelpersToSortedByReversedDifference,
    };
    return table.at(called).holder != Builtins::CompilerHelpers || std::ranges::contains(helpers, called);
}

EarlyAccesses::EarlyAccesses(Walker& walker, BlockID inputHead, NOESCAPE const ScopedLambda<ValueID(size_t)>& operationOf)
    : m_graph(walker.facts().sharing().graph())
    , m_function(walker.currentFunction())
    , m_head(inputHead)
    , m_frame(walker.m_frames.size() - 1)
    , m_firstRecord(walker.code().numberOfValues())
{
    const PromotedEnvironments& promoted = walker.plan().promotedEnvironments();
    bool hasPassedProgram = false;
    // A coroutine outlasts the operation that the frames below it are at.
    bool framesAreCalls = walker.m_generatorsWalkedInConsumers.isEmpty();
    for (size_t place = walker.m_frames.size(); place-- && (m_runsOn[Side::Main] || m_runsOn[Side::Thread]);) {
        const Walker::Frame& frame = walker.m_frames[place];
        if (walker.facts().sharing().isNeverCalled(frame.function))
            m_runsOn = { };
        bool hasLoop = place == m_frame;
        framesAreCalls &= hasLoop || !walker.program().at(walker.m_frames[place + 1].function).isCoroutine();
        BlockID here = hasLoop ? inputHead : frame.block;
        const Graph::OfFunction* row = frame.function.index() < m_graph.functions.size() ? &m_graph.functions[frame.function.index()] : nullptr;
        if (!row || !row->body || row->body != frame.index || !here || frame.references.size() < frame.index->numberOfValues())
            continue;
        const BodyIndex& body = *frame.index;
        ValueID call = hasLoop || !framesAreCalls ? ValueID() : operationOf(place);
        // A call of the program's own code that starts the first thread does not count as running beside it, but the rest of its block does.
        bool callsLibrary = !std::exchange(hasPassedProgram, true) && call;
        for (Side side : Graph::sides) {
            if (hasLoop || call)
                m_runsOn[side] &= callsLibrary ? row->operations[side].get(call.index()) : row->blocks[side].get(here.index());
        }
        // Otherwise each loop of a long body takes time for all that came before it.
        static constexpr uint32_t mostValuesSinceLastUse = 256;
        uint32_t position = call ? call.index() : body.block(here).endOfValues().index();
        uint32_t start = call ? position : body.block(here).firstParameter().index();
        size_t numberOfCaptures = walker.program().at(frame.function).captures.size();
        for (const Graph::OfValue& value : row->values) {
            if (value.id.index() >= position || (value.positionOfLastUse + mostValuesSinceLastUse < start && value.id.index() >= numberOfCaptures))
                continue;
            BlockID home = body.blockOf(value.id);
            if (home == here ? !body.isParameter(value.id) && !(call && value.id.index() < call.index()) : !body.dominates(home, here))
                continue;
            // A preheader may run again behind a turn, when a parameter of the head is another object.
            LoopID loop = hasLoop && home != inputHead ? body.loopOf(inputHead) : LoopID();
            auto add = [&](Subject subject, uint32_t which) {
                m_witnesses.add(SharingAnalysis::wordOf(std::to_underlying(subject), which), Vector<Witness, 1>()).iterator->value.append({ &value, &body, loop, call });
            };
            if (Reference bound = walker.referenceBoundIn(frame, value.id); bound && bound.isRecord() && mayBeObjectOfEarlyAccess(walker, bound)) {
                ValueID cell = underlyingCellOf(walker.code(), bound.id());
                add(Subject::Cell, cell.index());
                noteParts(walker, cell, 0);
            }
            if (!body.isParameter(value.id)) {
                if (body.opcodeOf(value.id) == Opcode::NewObject && promoted.isPromoted(body.value(value.id).layout()))
                    add(Subject::PromotedScope, body.value(value.id).layout().index());
                continue;
            }
            for (const RemovedCapture& removed : promoted.removedCapturesOf(frame.function)) {
                if (removed.capture != value.id.index())
                    continue;
                if (removed.variable)
                    add(Subject::PromotedCapture, removed.variable.index());
                else if (LayoutID scope = scopeThatCaptureTakes(walker.program(), frame.function, removed.capture))
                    add(Subject::PromotedScope, scope.index());
            }
        }
    }
    if (!m_runsOn[Side::Main] && !m_runsOn[Side::Thread])
        return;
    // The walk takes what has been stored without loading it again.
    static constexpr uint32_t mostPlaces = 128;
    walker.state().forEachValueInNewestPlaces(mostPlaces, [&](Reference value, Reference holder, std::optional<FieldReference> field, VariableID variable) {
        if (field && !field->layout)
            return;
        if (field && walker.program().at(field->layout).isEnvironment())
            variable = promoted.variableOf(field->layout, field->field);
        if (variable)
            noteHome(walker, value, { { }, { }, variable }, 0);
        else if (holder && holder.isRecord())
            noteHome(walker, value, { holder.id(), field ? keyOf(walker, *field) : Key::element() }, 0);
    });
}

auto EarlyAccesses::keyOf(const Walker& walker, FieldReference field) const -> Key
{
    return walker.program().at(field.layout).isEnvironment() ? Key(Key::Kind::Field, field.field) : m_graph.keyOf(walker.plan().slots().keyOf(walker.program(), field));
}

void EarlyAccesses::noteHome(Walker& walker, Reference value, const Home& home, unsigned depth)
{
    ValueID cell = value.isRecord() && mayBeObjectOfEarlyAccess(walker, value) ? underlyingCellOf(walker.code(), value.id()) : ValueID();
    if (cell && !(home.holder && underlyingCellOf(walker.code(), home.holder) == cell) && m_homes.add(cell.index(), home).isNewEntry)
        noteParts(walker, cell, depth);
}

// The walk takes them without a load, also from an object that was passed or returned field by field.
void EarlyAccesses::noteParts(Walker& walker, ValueID holder, unsigned depth)
{
    static constexpr unsigned deepest = 4;
    const Operation& made = walker.code().at(holder);
    if (depth == deepest || !OpcodeSet { Opcode::NewObject, Opcode::NewClosure, Opcode::NewArray }.contains(made.opcode))
        return;
    for (size_t place = 0; place < made.variadicOperands().size(); ++place) {
        if (ValueID part = made.variadicOperands()[place])
            noteHome(walker, Reference::value(part), { holder, made.opcode == Opcode::NewObject ? keyOf(walker, { made.layout(), made.fields()[place] }) : Key() }, depth + 1);
    }
}

// The objects of all witnesses, since the walk may let a value stand in for its copy or its iterator.
auto EarlyAccesses::witnessed(Subject subject, uint32_t which, Side side) const -> Estimate
{
    auto witnesses = m_witnesses.find(SharingAnalysis::wordOf(std::to_underlying(subject), which));
    if (witnesses == m_witnesses.end())
        return std::nullopt;
    Graph::Referents referents;
    SharingAnalysis::MapOfWords<size_t> places;
    for (const Witness& witness : witnesses->value) {
        // A reference only gets older, so it is no older here than at a use that lies ahead.
        std::optional<Graph::Age> age;
        for (const Graph::UseOfValue& use : witness.value->uses) {
            if (use.isOn[side] && (witness.loop ? witness.body->isInLoop(use.block, witness.loop) : witness.call && use.operation == witness.call))
                age = age.value_or(0) | use.age;
        }
        for (auto object : witness.value->objects[side]) {
            size_t place = places.add(object.index(), referents.size()).iterator->value;
            if (place == referents.size())
                referents.append({ object });
            referents[place].age &= age.value_or(Graph::anyAge);
        }
    }
    return referents;
}

auto EarlyAccesses::load(const Estimate& holder, Key key, Side side, bool asksPrototypes) const -> Estimate
{
    return holder ? m_graph.load(*holder, key, asksPrototypes, side) : std::nullopt;
}

static std::optional<SharingAnalysis::Graph::Referents> anyOfForEarlyAccess(const Vector<SharingAnalysis::Object>& objects, bool isNeverHandedOver)
{
    if (objects.isEmpty())
        return std::nullopt;
    return SharingAnalysis::Graph::Referents(objects.size(), [&](size_t index) { return SharingAnalysis::Graph::Referent { .object = objects[index], .isNeverHandedOver = isNeverHandedOver }; });
}

auto EarlyAccesses::moduleVariable(VariableID variable) const -> Estimate
{
    if (variable.index() >= m_graph.variables.size() || !m_graph.variables[variable.index()])
        return std::nullopt;
    return Graph::Referents { { m_graph.variables[variable.index()] } };
}

auto EarlyAccesses::contentsOf(Walker& walker, VariableID variable, Side side) const -> Estimate
{
    const PromotedVariable* promoted = walker.plan().promotedEnvironments().find(variable);
    if (!promoted)
        return load(moduleVariable(variable), SharingAnalysis::Slot::Value, side);
    // It is read without the closure that leads to it, which this thread may never get.
    if (promoted->layout) {
        Estimate scope = witnessed(Subject::PromotedScope, promoted->layout.index(), side);
        return load(scope ? scope : anyOfForEarlyAccess(m_graph.environmentsByLayout.get(promoted->layout.index()), true), { Key::Kind::Field, promoted->field }, side);
    }
    Estimate capture = witnessed(Subject::PromotedCapture, variable.index(), side);
    return capture ? capture : load(anyOfForEarlyAccess(m_graph.closuresByFunction.get(promoted->function.index()), true), { Key::Kind::Capture, promoted->capture }, side);
}

auto EarlyAccesses::estimateOfJoin(Walker& walker, ValueID parameter, Side side, unsigned& stepsLeft) const -> Estimate
{
    const Code& code = walker.code();
    const Block& join = code.at(code.blockOf(parameter));
    if (join.isEntry || join.isLoopHead || join.isHandlerBlock() || !join.firstEdgeIn() || join.beliefAheadOfEdges != BeliefAheadOfEdges::NoEdgeIsAwaited)
        return std::nullopt;
    size_t place = join.placeOfParameter(parameter);
    Estimate all { std::in_place };
    code.forEachIncomingEdgeUnsealed(code.blockOf(parameter), [&](const Edge& edge) {
        ValueID argument = all && place < edge.arguments().size() ? edge.arguments()[place] : ValueID();
        if (argument && !mayBeObjectOfEarlyAccess(walker, Reference::value(argument))) {
            if (TypeID type = walker.ownTypeOf(Reference::value(argument)); type && !walker.types().at(type).isUndefinedOrNull())
                all->append({ Graph::anyPrimitive });
            return;
        }
        if (Estimate ofArgument = argument ? estimate(walker, argument, side, stepsLeft) : std::nullopt)
            all->appendVector(*ofArgument);
        else
            all = std::nullopt;
    });
    return all;
}

// The objects that hold in the analysis what this record holds.
auto EarlyAccesses::estimateOfHolder(Walker& walker, ValueID record, Side side, unsigned& stepsLeft) const -> Estimate
{
    Estimate holder = estimate(walker, record, side, stepsLeft);
    return isMadeByCallThatListsEntriesFlat(walker, Reference::value(record)) ? load(holder, Key::element(), side) : holder;
}

auto EarlyAccesses::estimateOfLoad(Walker& walker, const Operation& read, Side side, unsigned& stepsLeft) const -> Estimate
{
    using SharingAnalysis::Slot;
    auto under = [&](Key key, bool asksPrototypes = false) { return load(estimateOfHolder(walker, read.operand(0), side, stepsLeft), key, side, asksPrototypes); };
    switch (read.opcode) {
    case Opcode::GetModuleVariable:
        return contentsOf(walker, read.variable(), side);
    case Opcode::GetEnvironmentField:
        if (VariableID variable = walker.plan().promotedEnvironments().variableOf(read.layout(), read.field()))
            return contentsOf(walker, variable, side);
        return under({ Key::Kind::Field, read.field() });
    case Opcode::GetCapture: {
        Key key { Key::Kind::Capture, read.index() };
        Estimate closure = estimate(walker, read.operand(0), side, stepsLeft);
        if (Estimate captured = load(closure, key, side))
            return captured;
        bool isHandedOver = closure && m_graph.handsOverCaptures(*closure, side);
        return load(anyOfForEarlyAccess(m_graph.closuresByFunction.get(read.function().index()), !isHandedOver), key, side);
    }
    case Opcode::GetSlot:
        return under(m_graph.keyOf(read.key()));
    case Opcode::GetPropertyOfHeir:
        return under(keyOf(walker, { read.layout(), read.field() }));
    case Opcode::GetWordOfBoundFunction:
        return under(!read.index() ? Slot::Target : read.index() == 1 ? Slot::This : Slot::Arguments);
    case Opcode::GetOwnValueUnderKeyOrAbsent:
    case Opcode::GetValueUnderKeyOrAbsent:
    case Opcode::GetKeyedValueOrAbsent:
        return under(Key::anyText(), read.opcode == Opcode::GetValueUnderKeyOrAbsent);
    case Opcode::GetSlotOrUndefined:
    case Opcode::GetStaticFieldOrAbsent:
    case Opcode::GetValueAtSiteOrAbsent:
        return under(m_graph.keyOf(read.key()), true);
    case Opcode::GetArrayElement:
    case Opcode::GetContiguousIndex:
    case Opcode::GetOwnContiguousIndex:
    case Opcode::GetElementInStorageOrAbsent:
        return under(Key::element(), true);
    case Opcode::Builtin:
    case Opcode::GetBuiltinValue:
    case Opcode::GetGlobalProperty:
    case Opcode::GetWatchedBuiltinValueOrAbsent:
        return Graph::Referents { { SharingAnalysis::unknownObject } };
    case Opcode::CallInline:
        return read.inlineBuiltin() == InlineBuiltin::MapGet || read.inlineBuiltin() == InlineBuiltin::WeakMapGet ? under(Slot::Value) : std::nullopt;
    default:
        return std::nullopt;
    }
}

auto EarlyAccesses::estimateByHome(Walker& walker, ValueID cell, Side side, unsigned& stepsLeft) const -> Estimate
{
    std::optional<Home> home = m_homes.getOptional(cell.index());
    if (!home)
        return std::nullopt;
    Estimate held = home->variable ? contentsOf(walker, home->variable, side) : load(estimateOfHolder(walker, home->holder, side, stepsLeft), home->key, side);
    // Otherwise the analysis does not have the cell where the walk has it.
    return held && held->containsIf([](const Graph::Referent& referent) { return referent.object != Graph::anyPrimitive; }) ? held : std::nullopt;
}

auto EarlyAccesses::estimate(Walker& walker, ValueID record, Side side, unsigned& stepsLeft) const -> Estimate
{
    if (!stepsLeft)
        return std::nullopt;
    --stepsLeft;
    ValueID cell = underlyingCellOf(walker.code(), record);
    const Operation& operation = walker.code().at(cell);
    if (!isTraceableForEarlyAccess(walker, operation))
        return std::nullopt;
    Estimate traced = estimateOfLoad(walker, operation, side, stepsLeft);
    if (Estimate seen = witnessed(Subject::Cell, cell.index(), side)) {
        // Only the holder has a use in a loop that loads the value again.
        for (const Graph::Referent& loaded : traced ? traced->span() : std::span<const Graph::Referent>()) {
            if (auto same = loaded.age == Graph::anyAge ? seen->end() : std::ranges::find(*seen, loaded.object, &Graph::Referent::object); same != seen->end())
                same->age &= loaded.age;
        }
        return seen;
    }
    if (operation.opcode == Opcode::Parameter)
        traced = estimateOfJoin(walker, cell, side, stepsLeft);
    if (!traced)
        traced = estimateByHome(walker, cell, side, stepsLeft);
    if (!traced && operation.opcode == Opcode::NewClosure)
        traced = anyOfForEarlyAccess(m_graph.closuresByFunction.get(operation.function().index()), true);
    if (LayoutID scope = traced || !operation.type ? LayoutID() : walker.types().at(operation.type).environment)
        traced = anyOfForEarlyAccess(m_graph.environmentsByLayout.get(scope.index()), operation.opcode != Opcode::NewObject);
    return traced;
}

bool EarlyAccesses::isForLibraryAlone(const Walker& walker) const
{
    for (size_t place = m_frame; place < walker.m_frames.size(); ++place) {
        if (FunctionID function = walker.m_frames[place].function; function.index() >= m_graph.functions.size() || !m_graph.functions[function.index()].isOfLibrary)
            return false;
    }
    return true;
}

// No key stands for all. That of the elements also stands for whatever else an object keeps under no name.
auto EarlyAccesses::keyReadBy(Walker& walker, const Draft& draft, AbstractHeapSet reads) const -> Key
{
    static constexpr OpcodeSet readNoName { Opcode::IsPristine, Opcode::HasLayoutPrototype, Opcode::HasStructureOfClass, Opcode::HasNoFieldOutsideSlot, Opcode::HasNoExtraProperties, Opcode::IsNotFrozen, Opcode::GetArrayElement };
    if (draft.opcode == Opcode::GetEnvironmentField || draft.opcode == Opcode::GetPropertyOfHeir)
        return keyOf(walker, { draft.layout(), draft.field() });
    if (draft.opcode == Opcode::GetClassPrototype)
        return m_graph.keyOf(walker.program().keyOf(BuiltinNames::prototype));
    if (draft.opcode == Opcode::GetValueAtSiteOrAbsent && walker.plan().fieldsReadByGetters().maskUnder(walker.program(), draft.key()))
        return { };
    if (Operation::opcodesWithKey.contains(draft.opcode))
        return m_graph.keyOf(draft.key());
    return reads.containsAny({ AbstractHeap::ObjectFields, AbstractHeap::NamedProperties }) && !readNoName.contains(draft.opcode) ? Key() : Key::element();
}

auto EarlyAccesses::riskOf(Walker& walker, const Draft& draft, const Effects& effects, Side side) const -> Risk
{
    static constexpr unsigned mostRecordsTraced = 32;
    static constexpr AbstractHeapSet heapsOfViews { AbstractHeap::TypedArrayStorage, AbstractHeap::TypedArrayElements };
    static constexpr AbstractHeapSet heapsOfEngine { AbstractHeap::MemberGuards, AbstractHeap::ClassObjects, AbstractHeap::WrittenTypes, AbstractHeap::ParserState, AbstractHeap::ExternalState };
    static constexpr OpcodeSet testsOfHeader { Opcode::ShapeTest, Opcode::HasArrayStorage };
    static constexpr OpcodeSet testsOfStructure { Opcode::IsPristine, Opcode::HasLayoutPrototype, Opcode::HasStructureOfClass };
    // The first read may add the property to an object of the host.
    if (draft.opcode == Opcode::GetBuiltinValue && walker.program().builtins().at(draft.builtin()).origin == BuiltinOrigin::Host)
        return m_graph.objects[SharingAnalysis::unknownObject.index()].ofWrite[side] == Risk::Unsafe ? Risk::Unsafe : Risk::None;
    AbstractHeapSet reads = effects.reads.heaps() & ((Bursts::heapsThatThreadsChange | heapsOfViews) - heapsOfEngine);
    bool writes = effects.writes.containsAny(Bursts::heapsThatThreadsChange - heapsOfEngine - AbstractHeapSet { AbstractHeap::ModuleVariables });
    if (!writes && (!reads || testsOfHeader.contains(draft.opcode)))
        return Risk::None;
    // These look further than into their operands.
    if (effects.mayRunOtherCode() || draft.opcode == Opcode::CallDirect || draft.opcode == Opcode::CallBuiltin)
        return Risk::Unsafe;

    // These do the same in their shared form. A binding that is stored once has no other.
    bool isOfVariable = draft.opcode == Opcode::GetModuleVariable ? mustReadBindingInEachTurn(walker, draft.variable(), { })
        : draft.opcode == Opcode::GetEnvironmentField && mustReadBindingInEachTurn(walker, { }, { draft.layout(), draft.field() });
    AbstractHeapSet heapsWithOneForm = heapsOfSharedVariables | (walker.facts().sharing().mayChangeStorageOfSharedViews() ? AbstractHeapSet { AbstractHeap::TypedArrayElements } : heapsOfViews);
    bool hasOneForm = !writes && !isOfVariable && (testsOfStructure.contains(draft.opcode) || reads.containsOnly(heapsWithOneForm));
    bool followsLinks = reads.contains(AbstractHeap::PrototypeLinks) && !testsOfStructure.contains(draft.opcode);
    auto judge = [&](const Estimate& object, Key key, bool isWritten) {
        Risk risk = Risk::Unsafe;
        if (object)
            risk = std::max(m_graph.riskOfRead(*object, key, followsLinks || (reads.contains(AbstractHeap::NamedProperties) && !hasOneForm), side), isWritten ? m_graph.riskOfWrite(*object, side) : Risk::None);
        return risk == Risk::NeedsSharedForm && hasOneForm ? Risk::None : risk;
    };
    if (draft.opcode == Opcode::GetModuleVariable) {
        Estimate variable = moduleVariable(draft.variable());
        return variable ? judge(variable, SharingAnalysis::Slot::Value, false) : Risk::None;
    }
    if (draft.opcode == Opcode::GetEnvironmentField && walker.plan().promotedEnvironments().isPromoted(draft.layout()))
        return Risk::None;
    if (draft.opcode == Opcode::GetGlobalPropertyAddress)
        return judge(Graph::Referents { { SharingAnalysis::unknownObject } }, { }, false);

    bool looksIntoFirstAlone = draft.opcode == Opcode::FillElements || draft.opcode == Opcode::ReserveArrayCapacity || reads.containsAny({ AbstractHeap::CollectionStorage, AbstractHeap::CollectionEntries });
    Risk risk = Risk::None;
    for (uint32_t index = 0; index < draft.numberOfOperands() && !(index && looksIntoFirstAlone); ++index) {
        Reference operand = draft.operand(index);
        if (!mayBeObjectOfEarlyAccess(walker, operand))
            continue;
        ValueID cell = operand.isRecord() ? underlyingCellOf(walker.code(), operand.id()) : ValueID();
        bool isUnpublished = walker.state().isFresh(operand) || staysUnpublishedInBurst(walker, operand) || (cell && cell.index() >= m_firstRecord && walker.code().at(cell).opcode == Opcode::NewArray);
        if (isUnpublished && !followsLinks)
            continue;
        unsigned stepsLeft = mostRecordsTraced;
        Estimate object = cell ? estimate(walker, cell, side, stepsLeft) : std::nullopt;
        // The library has one answer for all that a function of it can get at.
        if (!object && isForLibraryAlone(walker))
            continue;
        for (Graph::Referent& referent : object && isUnpublished ? object->mutableSpan() : std::span<Graph::Referent>())
            referent.age = 0;
        risk = std::max(risk, judge(object, keyReadBy(walker, draft, reads), writes && !index));
    }
    return risk;
}

auto EarlyAccesses::riskOf(Walker& walker, const Draft& draft, const Effects& effects) const -> Risk
{
    Risk risk = Risk::None;
    for (Side side : Graph::sides) {
        if (m_runsOn[side])
            risk = std::max(risk, riskOf(walker, draft, effects, side));
    }
    return risk;
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
