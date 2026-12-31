/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTSharingFlow.h"

#if ENABLE(AOT)

#include "AOTSchemaBodyWalkers.h"

namespace JSC { namespace AOT { namespace Typed { namespace SharingAnalysis {

// Modules.

Object Flow::objectOf(VariableID id)
{
    if (variables[id.index()])
        return variables[id.index()];
    Object object = newObject(ObjectKind::Variable);
    variables[id.index()] = object;
    const Variable& variable = program.at(id);
    const Module& module = program.at(variable.module);
    m_cannotFollow |= !!variable.owner;
    if (variable.initialization == VariableInitialization::Function) {
        Object function = isOfLibrary(variable.function) ? unknownObject : newClosure(variable.function, { });
        at(function).isHoisted = function != unknownObject;
        add(willStoreIn(object, Slot::Value), function);
    }
    auto imported = std::ranges::find(module.syntheticExports, id, &SyntheticExport::variable);
    if (Node exports = imported == module.syntheticExports.end() ? Node() : valueOfModule(variable.module); exports && exports != m_unknown) {
        at(object).isOfHost = true;
        Object whole = objectsOf(exports)[0];
        // What a patched export may be is left to its calls.
        watch(memberOfLibrary(whole, keyOf(imported->name)), [this, object, whole, mayBePrimitive = false](Object found) mutable {
            mayBePrimitive |= !at(found).entry && found != libraryProperty;
            if (found != libraryProperty)
                add(willStoreIn(object, Slot::Value), at(found).isAccessor() ? unknownObject : found);
            else if (mayBePrimitive)
                flow(valueOfLibrary(at(whole).entry, PartOfEntry::Other), willStoreIn(object, Slot::Value));
        });
        return object;
    }
    if (!module.body || module.runtimeModule || module.flags.contains(ModuleFlags::IsLibrary) || variable.flags.containsAny({ VariableFlags::IsReplaceable, VariableFlags::HoldsMock, VariableFlags::OriginalMayRun }))
        add(m_escaped, object);
    return object;
}

static bool isFollowed(const Module& module)
{
    return isProgramModuleOf(module.kind) && module.body && !module.flags.contains(ModuleFlags::IsLibrary);
}

static bool areExportsFollowed(const Facts& facts, ModuleID id)
{
    const Module& module = facts.program().at(id);
    return isFollowed(module) && module.kind == ModuleKind::CommonJs && module.exportsVariable && facts.linked().modulesWhoseValueStaysIn.get(id.index())
        && !facts.program().at(module.body).numberOfEntryParameters();
}

Activation Flow::bodyOf(ModuleID id)
{
    const Module& module = program.at(id);
    if (bodiesOfModules[id.index()] || !isFollowed(module))
        return bodiesOfModules[id.index()];
    Activation body = newActivation(module.body, Side::Main, { });
    bodiesOfModules[id.index()] = body;
    for (Node parameter : at(body).values)
        add(parameter, unknownObject);
    flow(m_unknown, at(body).rest);
    if (!program.at(module.body).isCoroutine())
        flow(at(body).result, m_escaped);
    return body;
}

void Flow::evaluateModule(Step step, ModuleID id)
{
    // The loader is native code that may be hooked, and it keeps what a module has thrown.
    Node ofLibrary = valueOfModule(id);
    didRunUnknownCode(step, ofLibrary ? worldOf(step, objectsOf(ofLibrary)[0]) : unknownObject);
    if (program.at(id).kind != ModuleKind::CommonJs)
        mayEvaluateAtAnyTime(id);
    else if (Activation body = bodyOf(id)) {
        addEdge(step, body, EdgeKind::Call);
        flow(at(body).thrown, m_escaped);
    }
}

void Flow::mayEvaluateAtAnyTime(ModuleID first)
{
    Vector<ModuleID, 8> worklist { first };
    while (!worklist.isEmpty()) {
        ModuleID id = worklist.takeLast();
        const Module& module = program.at(id);
        Activation body = bodyOf(id);
        if (m_modulesEvaluatedAtAnyTime.set(id.index()))
            continue;
        // A thread may still go on with it: see Classifier::letThreadsRunStartUp().
        if (id == m_entryThatBeginsFirst) {
            for (size_t index : modulesOfStartUp) {
                if (isFollowed(program.modules[index]) && facts.mayBeReached(program.modules[index].body))
                    flow(at(bodyOf(ModuleID(index))).thrown, m_escaped);
            }
            continue;
        }
        if (body) {
            addEdge(unknownStep, body, EdgeKind::Call);
            flow(at(body).thrown, m_escaped);
        }
        for (const ModuleRequest& request : module.requests) {
            if (module.kind != ModuleKind::CommonJs)
                worklist.append(request.target);
        }
    }
}

void Flow::exposeModule(ModuleID first)
{
    Vector<ModuleID, 8> worklist { first };
    while (!worklist.isEmpty()) {
        ModuleID id = worklist.takeLast();
        const Module& module = program.at(id);
        flow(valueOfModule(id), m_escaped);
        if (m_exposedModules.set(id.index()) || module.flags.contains(ModuleFlags::IsLibrary))
            continue;
        if (module.exportsVariable)
            add(m_escaped, objectOf(module.exportsVariable));
        for (const ModuleExport& entry : module.exports) {
            if (entry.variable)
                add(m_exposed, objectOf(entry.variable));
            else if (entry.module)
                worklist.append(entry.module);
        }
        for (const SyntheticExport& entry : module.syntheticExports) {
            if (entry.variable)
                add(m_escaped, objectOf(entry.variable));
        }
        for (const ModuleRequest& request : module.requests) {
            if (request.isDynamicStarExport || (module.kind == ModuleKind::SourceText && module.exportRule != SyntheticExportRule::None))
                worklist.append(request.target);
        }
    }
}

Node Flow::exportsOf(Step step, ModuleID id)
{
    if (Node ofLibrary = valueOfModule(id))
        return ofLibrary;
    if (areExportsFollowed(facts, id))
        return load(step, nodeOf(objectOf(program.at(id).exportsVariable)), Slot::Value);
    exposeModule(id);
    return m_unknown;
}

void Flow::followModules()
{
    // A holder of opened names is followed like a built-in that was never locked. The models do not expect that of Object.prototype, nor a member to be shadowed.
    bool opensWhatModelsRead = std::ranges::any_of(program.openedNames, [&](const OpenedName& opened) {
        BuiltinName name = builtins.nameOf(program.strings[opened.name]);
        return opened.holder == Builtins::ObjectPrototype || (name && builtins.findMember(opened.holder, name).outcome == BuiltinMemberLookup::Outcome::Found);
    });
    if (program.replacesLockedMembers() || opensWhatModelsRead || program.admitsInspector || !program.moduleInstances.isEmpty()) {
        m_cannotFollow = true;
        return;
    }

    Vector<ModuleID> scripts;
    Vector<Vector<ModuleID>> importedLater(program.modules.size());
    for (uint32_t index = 0; index < program.modules.size(); ++index) {
        if (program.modules[index].flags.contains(ModuleFlags::IsFoundByName) && !std::ranges::contains(program.entries, ModuleID(index), &Entry::module))
            scripts.append(ModuleID(index));
    }
    for (uint32_t index = 0; (m_limits.coarseCode == CoarseCode::FarFromThreads || !scripts.isEmpty()) && index < program.functions.size(); ++index) {
        const BodyIndex* body = facts.bodies().find(FunctionID(index));
        for (uint32_t i = 0; body && i < body->numberOfValues(); ++i) {
            BodyValue value = body->value(ValueID(i));
            if (value.opcode() == Opcode::Builtin ? value.builtin() == Builtins::Thread : value.opcode() == Opcode::PropGet && value.key() == program.keyOf(BuiltinNames::Thread))
                m_modulesThatNameThread.set(program.functions[index].module.index());
            else if (value.opcode() == Opcode::ImportModule)
                importedLater[program.functions[index].module.index()].append(value.module());
        }
    }

    Vector<ModuleID> worklist;
    for (const Entry& entry : program.entries) {
        worklist.append(entry.module);
        const Module& module = program.at(entry.module);
        for (const HostRead& read : entry.hostReads) {
            if (module.kind != ModuleKind::SourceText || module.exportRule != SyntheticExportRule::None || std::ranges::contains(module.exports, read.exportName, &ModuleExport::name))
                exposeModule(entry.module);
        }
    }
    bool mayStartWorker = isSeenToStartWorker();
    BitVector runsUnseenCode;
    for (const UnseenCodeRecord& record : facts.unseenCode()) {
        if (record.witness.function != Wire::none)
            runsUnseenCode.set(program.functions[record.witness.function].module.index());
    }
    // A Worker that is started out of sight can have any module that is found by name for its script or preload.
    for (BitVector isSeen; !scripts.isEmpty();) {
        ModuleID id = scripts.takeLast();
        if (isSeen.set(id.index()) || !isFollowed(program.at(id)))
            continue;
        mayStartWorker |= m_modulesThatNameThread.get(id.index()) || runsUnseenCode.get(id.index());
        for (const ModuleRequest& request : program.at(id).requests)
            scripts.append(request.target);
        scripts.appendVector(importedLater[id.index()]);
    }
    mayRunUnknownCodeAtStartUp |= program.entries.size() > 1 || mayStartWorker;
    bool importsCommonJS = false;
    while (!worklist.isEmpty()) {
        ModuleID id = worklist.takeLast();
        if (modulesOfStartUp.set(id.index()))
            continue;
        const Module& module = program.at(id);
        importsCommonJS |= isFollowed(module) && isCommonJSFacade(program, module);
        for (const ModuleRequest& request : module.requests) {
            if (isEvaluatedBefore(request))
                worklist.append(request.target);
            else if (request.phase == ImportPhase::Defer) {
                mayRunUnknownCodeAtStartUp = true;
                mayEvaluateAtAnyTime(request.target);
            }
        }
    }
    // The loader may run CommonJS files while it is still loading.
    if (program.entries.size() == 1 && !mayRunUnknownCodeAtStartUp && !importsCommonJS && !mayRunAgain(program.at(program.entries[0].module)))
        m_entryThatBeginsFirst = program.entries[0].module;

    for (uint32_t index = 0; index < program.modules.size(); ++index) {
        ModuleID id(index);
        const Module& module = program.at(id);
        if (module.flags.containsAny({ ModuleFlags::MayBeMocked, ModuleFlags::IsReloadable }))
            m_cannotFollow = true;
        bool isExposed = (facts.unseenCodeCanRun() && module.kind == ModuleKind::Data) || module.flags.containsAny({ ModuleFlags::IsFoundByName, ModuleFlags::MayBeEvicted, ModuleFlags::LoaderReturnsNamespace, ModuleFlags::IsExposedByRequireCache, ModuleFlags::IsExposedByTestRunner });
        if (module.runtimeModule && tellsLibraryApart() && !isExposed)
            continue;
        if (isExposed || (module.exportsVariable && !areExportsFollowed(facts, id)))
            exposeModule(id);
        if (isFollowed(module) && module.kind == ModuleKind::SourceText) {
            for (const ModuleExport& entry : module.exports) {
                if (entry.kind == ModuleExportKind::Variable && entry.variable && program.at(entry.variable).module == id && !facts.linked().exportsThatStayIn.get(entry.variable.index()))
                    add(m_exposed, objectOf(entry.variable));
            }
        }
        if (!isFollowed(module)) {
            for (const SyntheticExport& entry : module.syntheticExports) {
                if (entry.variable)
                    add(m_escaped, objectOf(entry.variable));
            }
            continue;
        }
        if (!facts.mayBeReached(module.body))
            continue;
        Activation body = bodyOf(id);
        bool isLoadedByOperations = module.kind == ModuleKind::CommonJs && !isExposed && !module.flags.contains(ModuleFlags::IsLoadedByLoader) && !program.at(module.body).numberOfEntryParameters();
        if (isExposed || !(modulesOfStartUp.get(index) || isLoadedByOperations))
            mayEvaluateAtAnyTime(id);
        if (!modulesOfStartUp.get(index))
            flow(at(body).thrown, m_escaped);
        else
            handToListeners(Side::Main, at(body).thrown);
        mayPrintLater(unknownStep, at(body).thrown);
    }
}

// Link has found a way to them.
bool Flow::followModulesThatNothingLoads()
{
    BitVector isLoaded;
    for (const Edge& edge : edges)
        isLoaded.set(edge.to.index());
    size_t numberOfEdges = edges.size();
    for (uint32_t index = 0; index < program.modules.size(); ++index) {
        if (bodiesOfModules[index] && !modulesOfStartUp.get(index) && !isLoaded.get(bodiesOfModules[index].index()))
            mayEvaluateAtAnyTime(ModuleID(index));
    }
    return edges.size() != numberOfEdges;
}

// Bodies.

ValueID operandPassedOn(const BodyValue& value)
{
    switch (value.opcode()) {
    case Opcode::Upcast:
    case Opcode::NarrowByField:
    case Opcode::NarrowByTest:
    case Opcode::Check:
    case Opcode::Convert:
    case Opcode::CheckInitialized:
    case Opcode::RequireObjectCoercible:
    case Opcode::RequireObject:
    case Opcode::FinishObject:
    case Opcode::FinishClass:
    case Opcode::ResultAt:
        return value.operand(0);
    default:
        return { };
    }
}

class BodyFollower {
public:
    BodyFollower(Flow& flow, Activation activation)
        : m_flow(flow)
        , m_program(flow.program)
        , m_id(activation)
        , m_activation(flow.at(activation))
        , m_function(m_program.at(m_activation.function))
        , m_body(flow.facts.bodies().at(m_activation.function))
    {
    }

    void follow()
    {
        m_flow.spend(m_body.numberOfValues());
        m_activation.values.grow(m_body.numberOfValues());
        m_stepsOfValues.grow(m_body.numberOfValues());
        m_caught.grow(m_body.numberOfBlocks());
        enter();
        for (uint32_t index = 0; index < m_body.numberOfBlocks(); ++index) {
            BodyBlock block = m_body.block(BlockID(index));
            if (!m_body.isReachable(block.id()))
                continue;
            m_block = block.id();
            Node thrown = block.hasHandler() ? caughtBy(block.handler().block()) : m_uncaught;
            for (BodyValue value : block.values()) {
                m_step = m_flow.newStep(m_id, m_block, value.id().index(), thrown);
                m_flow.at(m_step).isOperation = true;
                m_stepsOfValues[value.id().index()] = m_step;
                Node result = operandPassedOn(value) ? valueOf(originOf(value.id())) : followOperation(value);
                Node& kept = m_activation.values[value.id().index()];
                if (kept)
                    m_flow.flow(result, kept);
                else
                    kept = result;
            }
            m_step = m_flow.newStep(m_id, m_block, block.endOfValues().index(), thrown);
            followTerminator(block);
        }
        if (m_function.isCoroutine())
            followThrowOutOfCoroutine();
    }

private:
    bool isAsync() const { return m_function.has(FunctionFlags::IsAsync); }
    bool isGenerator() const { return m_function.has(FunctionFlags::IsGenerator); }

    ValueID originOf(ValueID id) const
    {
        while (ValueID operand = m_body.isParameter(id) ? ValueID() : operandPassedOn(m_body.value(id)))
            id = operand;
        return id;
    }

    // Also behind the tests that it has passed.
    ValueID identityOf(ValueID id) const
    {
        while (ValueID tested = m_body.valueNarrowedInto(id = originOf(id)))
            id = tested;
        return id;
    }

    Node valueOf(ValueID id)
    {
        Node& node = m_activation.values[id.index()];
        if (!node && !m_stepsOfValues[id.index()])
            node = m_flow.newNode({ }, m_activation.isCoarse);
        return node;
    }

    Node use(ValueID id)
    {
        if (!id)
            return { };
        id = originOf(id);
        if (!m_body.isParameter(id) && m_body.opcodeOf(id) == Opcode::PropGet && !m_takenReads.set(id.index()))
            m_flow.willTakeByName(valueOf(originOf(m_body.value(id).objectOperand())), m_flow.keyOf(m_body.value(id).key()));
        return useAsCallee(id);
    }

    Node useAsCallee(ValueID id)
    {
        id = originOf(id);
        Node node = m_flow.alias(valueOf(id), m_step);
        if (node)
            m_flow.at(node).usedValue = id;
        return node;
    }

    Node useAll(std::span<const ValueID> values)
    {
        Node all = m_flow.newNode(m_step);
        for (ValueID value : values)
            m_flow.flow(use(value), all);
        return all;
    }

    Node literal(Node primitive, Key key)
    {
        Node node = m_flow.alias(primitive, { });
        m_flow.at(node).literal = key;
        m_flow.at(node).isNeverNullish = true;
        return node;
    }

    Node keyOperand(const BodyValue& value) { return value.key() ? literal(m_flow.m_string, m_flow.keyOf(value.key())) : use(value.computedKeyOperand()); }

    Node newThrown()
    {
        Node node = m_flow.join({ }, { m_flow.m_errorsOfEngine[static_cast<size_t>(m_activation.side)] });
        m_flow.at(node).isStale = true;
        return node;
    }

    Node caughtBy(BlockID handler)
    {
        Node& node = m_caught[handler.index()];
        if (!node)
            node = newThrown();
        return node;
    }

    // Link often knows that a value which comes from unknown code is a primitive.
    Node narrowed(Node node, TypeID proven)
    {
        if (!proven)
            return node;
        Type type = m_program.at(proven);
        if (type.hasObjects() || !type.isJavaScriptValue() || type.isNever())
            return node;
        if (!(type.primitives & ~(Primitive::UndefinedOrNull | Primitive::Absent)))
            return { };
        if (type.primitives & (Primitive::Symbol | Primitive::LiteralSymbol))
            return m_flow.m_primitives;
        if (!(type.primitives & Primitive::AnyString))
            return m_flow.m_number;
        Node result = m_flow.join({ }, { type.isAnyStringOrNullish() || type.isAnyString() ? Node() : m_flow.m_number });
        m_flow.watch(node, [&flow = m_flow, result](Object object) { flow.add(result, object == stringObject || flow.isUnknown(object) ? stringObject : ordinaryStringObject); });
        return result;
    }

    Key keyOfField(LayoutID layout, uint32_t field) const
    {
        if (m_program.at(layout).isEnvironment())
            return { Key::Kind::Field, field };
        PropertyKeyID key = m_program.at(layout).fields[field].key;
        return key ? m_flow.keyOf(key) : Key(Key::Kind::Private, 0);
    }

    void enter();
    void followThrowOutOfCoroutine();
    void fillSyntheticExports();
    void finish(Node result);
    void suspend();
    void followTerminator(const BodyBlock&);
    Node followOperation(const BodyValue&);
    Node followData(const DataNode&);
    Node followCall(const BodyValue&, ValueID callee, bool constructs, bool takesList);
    Node followStepOfIterator(const BodyValue&, BuiltinName method, Node sent);
    Node followUnknownOperation(const BodyValue&);

    Flow& m_flow;
    const Program& m_program;
    Activation m_id;
    ActivationData& m_activation;
    const Function& m_function;
    const BodyIndex& m_body;
    Vector<Step> m_stepsOfValues;
    Vector<Node> m_caught;
    BitVector m_takenReads;
    Node m_uncaught;
    Node m_generator;
    Node m_promise;
    BlockID m_block;
    Step m_step;
};

void Flow::followBody(Activation activation)
{
    BodyFollower(*this, activation).follow();
}

void BodyFollower::enter()
{
    Flow& flow = m_flow;
    Vector<Node>& values = m_activation.values;
    m_uncaught = isAsync() && !isGenerator() && !m_function.isModuleBody() ? newThrown() : m_activation.thrown;
    m_step = flow.newStep(m_id, BlockID(0u), 0, m_uncaught);
    for (uint32_t i = 0; i < m_function.captures.size(); ++i)
        flow.flow(flow.load(m_step, m_activation.callee, { Key::Kind::Capture, i }, AccessKind::Hold), values[i]);
    if (auto index = m_function.calleeParameterIndex())
        flow.flow(m_activation.callee, values[*index]);
    if (auto index = m_function.argumentCountParameterIndex())
        flow.add(values[*index], numberObject);
    if (m_function.has(FunctionFlags::HasRestParameter))
        flow.flow(flow.newArray(m_step, m_activation.rest), values[m_function.firstParameterIndex() + m_function.numberOfPositionalParameters()]);
    if (auto index = m_function.hiddenRestParameterIndex())
        flow.flow(flow.newArray(m_step, m_activation.rest), values[*index]);
    if (!m_function.isCoroutine())
        return;

    if (isAsync())
        m_promise = flow.keepFor(m_step, flow.newInstance(m_step, BuiltinClasses::Promise));
    if (isGenerator()) {
        Object generator = flow.allocateInstance(m_step, isAsync() ? BuiltinClasses::AsyncGenerator : BuiltinClasses::Generator);
        flow.at(generator).coroutine = m_id;
        Node born = flow.born(m_step, generator);
        flow.initialize(m_step, born, Slot::Prototype, flow.load(m_step, m_activation.callee, flow.keyOf(BuiltinNames::prototype), AccessKind::Hold));
        // That makes the property if it is not there yet, which matters only to a function that has others.
        Node withProperties = flow.newNode(m_step);
        flow.follows(m_activation.callee, withProperties);
        flow.watch(m_activation.callee, [&flow, withProperties](Object closure) {
            flow.watch(flow.storedKeysOf(closure), [&flow, withProperties, closure](Object place) {
                if (Key key = flow.places[place.index()].key; key.isProperty() && key != flow.keyOf(BuiltinNames::prototype))
                    flow.add(withProperties, closure);
            });
        });
        flow.initialize(m_step, born, Slot::Prototype, flow.load(m_step, withProperties, flow.keyOf(BuiltinNames::prototype)));
        flow.initialize(m_step, born, Slot::Target, m_promise);
        m_generator = flow.keepFor(m_step, born);
    }
    flow.flow(isGenerator() ? m_generator : m_promise, m_activation.result);
}

// It can throw anywhere, so this step is in no block.
void BodyFollower::followThrowOutOfCoroutine()
{
    Flow& flow = m_flow;
    Step exit = flow.newStep(m_id, { }, 0, m_uncaught);
    if (isAsync())
        flow.reject(exit, m_promise, m_uncaught);
    else
        flow.store(exit, m_generator, Slot::Reason, m_uncaught);
}

// The loader does this behind the body of a module that stands for the imports of a CommonJS file.
void BodyFollower::fillSyntheticExports()
{
    Flow& flow = m_flow;
    ModuleID id(flow.bodiesOfModules.find(m_id));
    const Module& module = m_program.at(id);
    // It runs the getters even if nothing is imported.
    if (module.syntheticExports.isEmpty() && !commonJsModuleCapturedBy(m_program, module))
        return;
    if (module.kind != ModuleKind::SourceText || module.requests.size() != 1 || !flow.facts.linked().modulesWhoseValueStaysIn.get(id.index()))
        return flow.exposeModule(id);
    Node exports = flow.exportsOf(m_step, module.requests[0].target);
    flow.get(m_step, exports, Key::anyText(), Depth::Own);
    // A getter can delete a name that has been listed, which is then looked up in the prototypes.
    flow.watch(exports, [&flow, step = m_step](Object object) {
        Node getters = flow.select({ }, flow.foundIn(object, Key::anyText(), Depth::Own), [](auto& data) { return data.kind == ObjectKind::Getter; });
        flow.whenFilled(getters, [=, &flow] { flow.get(step, flow.nodeOf(object), Key::anyText(), Depth::WithoutBuiltinMembers); });
    });
    for (const SyntheticExport& entry : module.syntheticExports) {
        if (!entry.variable)
            continue;
        Node value = flow.get(m_step, exports, flow.keyOf(entry.name));
        if (m_program.builtinName(entry.name) == BuiltinNames::defaultKeyword || flow.keyOf(entry.name) == flow.keyNamed("module.exports"_s))
            flow.flow(exports, value);
        flow.store(m_step, flow.nodeOf(flow.objectOf(entry.variable)), Slot::Value, value);
    }
}

// For a return and for a yield.
void BodyFollower::finish(Node result)
{
    Flow& flow = m_flow;
    if (isGenerator())
        flow.store(m_step, m_generator, Slot::Value, result);
    if (isAsync())
        flow.resolve(m_step, m_promise, isGenerator() ? flow.newIteratorResult(m_step, flow.join(m_step, { result, flow.await(m_step, result) })) : result);
    if (!m_function.isCoroutine())
        flow.flow(result, m_activation.result);
}

void BodyFollower::suspend()
{
    m_flow.at(m_step).suspends = true;
    m_flow.store(m_step, m_generator, Slot::Frame, m_flow.frameOf(m_id));
}

void BodyFollower::followTerminator(const BodyBlock& block)
{
    Flow& flow = m_flow;
    block.forEachOutgoingEdge([&](BodyTarget target, bool) {
        BodyBlock successor = m_body.block(target.block());
        uint32_t index = 0;
        for (ValueID argument : target.arguments())
            flow.flow(use(argument), valueOf(successor.parameter(index++)));
    });
    uint32_t numberOfProofs = 0;
    for (BodyTarget target : block.terminator().targets())
        numberOfProofs += target.proofs().size();
    m_body.forEachEdgeResult(block.id(), [&](const BodyEdgeResult& result) {
        --numberOfProofs;
        Node subject = use(result.subject);
        if (result.test && result.isOnTakenEdge && m_body.opcodeOf(result.test) == Opcode::TypeTest)
            subject = narrowed(subject, m_body.value(result.test).testedType());
        flow.flow(subject, valueOf(result.parameter));
    });
    flow.m_cannotFollow |= !!numberOfProofs;

    BodyTerminator terminator = block.terminator();
    TerminatorKind kind = terminator.kind();
    if (kind == TerminatorKind::Return || kind == TerminatorKind::ReturnCall) {
        finish(use(terminator.operand(0)));
        if (m_function.isModuleBody() && !m_activation.creator)
            fillSyntheticExports();
    } else if (kind == TerminatorKind::Throw || kind == TerminatorKind::Rethrow)
        flow.flow(use(terminator.operand(0)), flow.at(m_step).thrown);
}

// One object for each layout in the literal, and one for the lists under each name.
Node BodyFollower::followData(const DataNode& root)
{
    Flow& flow = m_flow;
    struct Pending {
        const DataNode* node;
        Node holder;
        Key key;
    };
    Node result;
    bool rootHasLayoutToItself = true;
    MapOfWords<Node> made;
    MapOfWords<SetOfWords> stored;
    Vector<Pending, 16> worklist { { &root, { }, { } } };
    while (!worklist.isEmpty()) {
        auto [node, holder, key] = worklist.takeLast();
        Node value = flow.m_number;
        constexpr unsigned mostLists = 16;
        if (auto* string = std::get_if<DataNode::String>(&node->cases)) {
            flow.didSpell(flow.keyOf(string->value));
            value = flow.stringOf(flow.keyOf(string->value));
        } else if (auto* array = std::get_if<DataNode::Array>(&node->cases)) {
            value = made.ensure(wordOf(0, key.bits()), [&] { return flow.newInstance(m_step, BuiltinClasses::Array, std::min<unsigned>(made.size(), mostLists)); }).iterator->value;
            for (const DataNode& element : array->elements)
                worklist.append({ &element, value, Key::element() });
        } else if (auto* object = std::get_if<DataNode::Object>(&node->cases)) {
            value = made.ensure(wordOf(1, object->layout.index()), [&] {
                Object record = flow.newObject(ObjectKind::Plain, m_id);
                flow.at(record).layout = object->layout;
                flow.add(flow.willStoreIn(record, Slot::Prototype), flow.objectOf(Builtins::ObjectPrototype));
                return flow.born(m_step, record);
            }).iterator->value;
            for (const DataMember& member : object->members)
                worklist.append({ &member.value, value, flow.keyOf(member.key) });
        }
        rootHasLayoutToItself &= value != result;
        if (!holder)
            result = value;
        else if (stored.add(holder.index(), SetOfWords()).iterator->value.add(wordOf(key.bits(), value.index())).isNewEntry)
            flow.store(m_step, holder, key, value);
    }
    if (auto* object = std::get_if<DataNode::Object>(&root.cases); object && rootHasLayoutToItself) {
        for (const DataMember& member : object->members)
            flow.initialize(m_step, result, flow.keyOf(member.key), { });
    }
    return result;
}

Node BodyFollower::followCall(const BodyValue& value, ValueID calleeValue, bool constructs, bool takesList)
{
    Flow& flow = m_flow;
    flow.at(m_step).isPlainCall = true;
    Node callee = constructs ? use(calleeValue) : useAsCallee(calleeValue);
    Call call = flow.newCall(m_step, constructs ? Node() : use(value.thisValueOperand()), { });
    call.isOfOperation = true;
    if (takesList)
        call.rest = flow.load(m_step, use(value.listOperand()), Key::element());
    else {
        for (ValueID argument : value.variadicOperands())
            call.arguments.append(use(argument));
    }
    if (constructs) {
        Node newTarget = use(value.newTargetOperand());
        call.newTarget = newTarget ? newTarget : callee;
        flow.at(call.result).isNeverNullish = true;
        return flow.call(callee, call);
    }

    // The walk may build this as a step of an async generator, even if the flow has only an unknown receiver.
    if (isAsync() && value.calleeKey() == m_program.keyOf(BuiltinNames::next))
        flow.access({ m_step, call.thisValue, Slot::Sent, AccessKind::Hold, false, { }, { } });

    BodyValue read = m_body.value(identityOf(calleeValue));
    bool isRead = read.opcode() == Opcode::PropGet || read.opcode() == Opcode::ElemGet;
    if (!isRead || !call.thisValue || identityOf(read.objectOperand()) != identityOf(value.thisValueOperand()))
        return flow.call(callee, call);
    if (read.opcode() == Opcode::PropGet)
        flow.callMethod(callee, flow.keyOf(read.key()), call);
    else
        flow.forEachKey(m_step, use(read.propertyOperand()), [&flow, callee, call](Key key) { flow.callMethod(callee, key, call); });
    return call.result;
}

Node BodyFollower::followStepOfIterator(const BodyValue& value, BuiltinName method, Node sent)
{
    Flow& flow = m_flow;
    flow.at(m_step).partner = m_stepsOfValues[originOf(value.iteratorOperand()).index()];
    // For Graph::UseOfValue: the walk steps through the list itself.
    if (ValueID open = originOf(value.iteratorOperand()); !m_body.isParameter(open) && m_body.opcodeOf(open) == Opcode::IteratorOpen)
        use(m_body.value(open).iterableOperand());
    Node iterator = use(value.iteratorOperand());
    Node result = flow.invoke(m_step, iterator, method, { sent });
    bool waits = value.iteratorKind() == IteratorKind::Async;
    if (method == BuiltinNames::throwKeyword || (waits && method == BuiltinNames::next))
        flow.invoke(m_step, iterator, BuiltinNames::returnKeyword);
    if (waits) {
        suspend();
        result = flow.await(m_step, result);
    }
    flow.get(m_step, result, BuiltinNames::done);
    Node element = flow.get(m_step, result, BuiltinNames::value);
    // Without such a method, what is sent ends the iteration.
    if (method == BuiltinNames::returnKeyword)
        flow.flow(sent, element);
    else if (method == BuiltinNames::throwKeyword)
        flow.flow(sent, flow.at(m_step).thrown);
    return waits ? flow.join(m_step, { element, flow.await(m_step, element) }) : element;
}

Node BodyFollower::followUnknownOperation(const BodyValue& value)
{
    Call call = m_flow.newCall(m_step, { }, { });
    value.forEachOperand([&](ValueID operand, uint32_t) { call.arguments.append(use(operand)); });
    m_flow.callUnknown(call);
    return call.result;
}

Node BodyFollower::followOperation(const BodyValue& value)
{
    Flow& flow = m_flow;
    Step step = m_step;
    switch (value.opcode()) {
    case Opcode::Undefined:
    case Opcode::Null:
    case Opcode::Absent:
    case Opcode::LoopHint:
    case Opcode::ReadScope:
    case Opcode::NewClassToken:
    case Opcode::CountExecution:
    case Opcode::CheckEvaluation:
    case Opcode::ThrowNewError:
        return { };
    case Opcode::Boolean:
    case Opcode::Integer:
    case Opcode::Double:
    case Opcode::BigInt:
        return literal(flow.m_number, Key::element());
    case Opcode::String:
        flow.didSpell(flow.keyOf(value.string()));
        return literal(flow.stringOf(flow.keyOf(value.string())), flow.keyOf(value.string()));
    case Opcode::StrictEq:
    case Opcode::ToBoolean:
    case Opcode::LogicalNot:
    case Opcode::TypeTest:
    case Opcode::IsClosureOf:
    case Opcode::IsConstructor:
    case Opcode::HasJSType:
    case Opcode::WasLoadedSynchronously:
    case Opcode::AreLoaderFunctionsStored:
        return flow.m_number;
    case Opcode::BeginHold:
    case Opcode::AcquireLock:
    case Opcode::EndHold:
    case Opcode::LockForLibrary:
    case Opcode::UnlockForLibrary:
        return { };
    case Opcode::IsUnlockedInstance:
    case Opcode::IsPristineArray:
        flow.touch(step, use(value.valueOperand()), AccessKind::Read);
        return flow.m_number;
    case Opcode::TypeOf:
        return flow.m_ordinaryString;

    case Opcode::Builtin: {
        BuiltinID id = value.builtin();
        const Builtin& entry = flow.builtins.at(id);
        if (flow.isOfModuleOfLibrary(id))
            return flow.valueOfLibrary(id);
        if (flow.isMadeByLibrary(id))
            flow.didRunLibrary(step, id);
        if (isObjectKind(entry.kind))
            return flow.nodeOf(flow.objectOf(id));
        if (BuiltinName name = entry.kind == BuiltinKind::Constant ? flow.builtins.nameOfSymbol(id) : BuiltinName())
            return literal(flow.nodeOf(symbolObject), flow.keyOf(name));
        Call call = flow.newCall(step, entry.holder ? flow.nodeOf(flow.objectOf(entry.holder)) : Node(), { });
        flow.callBuiltin(id, BuiltinCallMode::Get, call);
        return call.result;
    }
    case Opcode::ModuleBuiltin:
        if (flow.tellsLibraryApart() && flow.confinementOf(value.builtin()) == Flow::Confinement::Stays)
            return flow.valueOfLibrary(value.builtin());
        flow.mayHoldAsUnknown(value.builtin());
        return followUnknownOperation(value);
    case Opcode::Data:
        return followData(m_program.at(value.data()).root);
    case Opcode::NewClosure: {
        if (flow.isOfLibrary(value.function()))
            return followUnknownOperation(value);
        Node closure = flow.born(step, flow.newClosure(value.function(), m_id));
        uint32_t index = 0;
        for (ValueID capture : value.variadicOperands())
            flow.initialize(step, closure, { Key::Kind::Capture, index++ }, use(capture));
        return closure;
    }

    case Opcode::GetModuleVariable: {
        Node result = flow.load(step, flow.nodeOf(flow.objectOf(value.variable())), Slot::Value);
        const LinkedCell& linked = flow.facts.linked().variables[value.variable().index()];
        return linked.everyWriterIsKnown && !linked.leavesOutWhatArrives ? narrowed(result, linked.proven) : result;
    }
    case Opcode::PutModuleVariable:
        flow.store(step, flow.nodeOf(flow.objectOf(value.variable())), Slot::Value, use(value.valueOperand()));
        return { };
    case Opcode::GetEnvironmentField:
        return flow.load(step, use(value.environmentOperand()), keyOfField(value.layout(), value.field()));
    case Opcode::PutEnvironmentField:
        flow.store(step, use(value.environmentOperand()), keyOfField(value.layout(), value.field()), use(value.valueOperand()));
        return { };

    case Opcode::NewObject: {
        bool isEnvironment = m_program.at(value.layout()).isEnvironment();
        Object object = flow.allocate(step, isEnvironment ? ObjectKind::Environment : ObjectKind::Plain, isEnvironment || value.prototypeOperand() ? BuiltinID() : BuiltinID(Builtins::ObjectPrototype));
        flow.at(object).layout = value.layout();
        Node result = flow.born(step, object);
        if (value.prototypeOperand()) {
            flow.at(object).isConstructed = true;
            flow.initialize(step, result, Slot::Prototype, use(value.prototypeOperand()));
        }
        uint32_t index = 0;
        for (uint32_t field : value.as<Opcode::NewObject>().fields())
            flow.initialize(step, result, keyOfField(value.layout(), field), use(value.variadicOperands()[index++]));
        return result;
    }
    case Opcode::NewDictionary:
        return flow.newPlain(step);
    case Opcode::NewArray:
        return flow.newArray(step, useAll(value.variadicOperands()));
    case Opcode::AppendElement:
        flow.store(step, use(value.arrayOperand()), Key::element(), use(value.valueOperand()));
        return { };
    case Opcode::AppendSpread:
        flow.store(step, use(value.arrayOperand()), Key::element(), flow.iterate(step, use(value.iterableOperand())));
        return { };
    case Opcode::AppendHole:
        flow.store(step, use(value.arrayOperand()), Key::element(), { });
        return { };
    case Opcode::NewRegExp:
        return flow.newInstance(step, BuiltinClasses::RegExp);
    case Opcode::NewTemplateObject: {
        // It is frozen, but it can still be given private fields.
        Node strings = flow.nodeOf(flow.templateObjects.ensure(wordOf(m_activation.function.index(), value.id().index()), [&] { return flow.allocateInstance(step, BuiltinClasses::Array); }).iterator->value);
        flow.initialize(step, strings, Key::element(), flow.m_string);
        flow.initialize(step, strings, flow.keyOf(BuiltinNames::raw), strings);
        return strings;
    }
    case Opcode::NewRuntimeError:
        return flow.m_errorsOfEngine[static_cast<size_t>(m_activation.side)];
    case Opcode::NewSuppressedError: {
        Node error = flow.newInstance(step, BuiltinClasses::SuppressedError);
        flow.initialize(step, error, flow.keyOf(BuiltinNames::error), use(value.operand(0)));
        flow.initialize(step, error, flow.keyOf(BuiltinNames::suppressed), use(value.operand(1)));
        return error;
    }
    case Opcode::CreateUnmappedArguments:
    case Opcode::CreateMappedArguments: {
        Node arguments = flow.newInstance(step, BuiltinClasses::Arguments);
        flow.initialize(step, arguments, Key::element(), flow.join(step, { useAll(value.variadicOperands()), flow.load(step, use(value.restOperand()), Key::element()) }));
        flow.initialize(step, arguments, flow.keyOf(BuiltinNames::length), flow.m_number);
        flow.initialize(step, arguments, flow.keyOf(BuiltinNames::iteratorSymbol), flow.nodeOf(flow.objectOf(Builtins::ArrayPrototypeValues)));
        // The accessor that throws has no row. Like this one it runs no code of the program's, and its descriptor hands out a function that all threads have.
        Node callee = value.opcode() == Opcode::CreateMappedArguments ? use(value.calleeOperand()) : flow.nodeOf(flow.objectOf(Builtins::FunctionPrototypeCaller, ObjectKind::BuiltinAccessor));
        flow.initialize(step, arguments, flow.keyOf(BuiltinNames::callee), callee);
        return arguments;
    }
    case Opcode::GetMappedArgument:
        return flow.load(step, use(value.operand(0)), Key::element());
    case Opcode::SetMappedArgument:
        flow.store(step, use(value.operand(0)), Key::element(), use(value.valueOperand()));
        return { };

    case Opcode::PropGet: {
        Node object = use(value.objectOperand());
        Node result = flow.get(step, object, flow.keyOf(value.key()));
        flow.willReadByName(object, flow.keyOf(value.key()), result);
        return result;
    }
    case Opcode::PropSet:
        flow.set(step, use(value.objectOperand()), flow.keyOf(value.key()), use(value.valueOperand()));
        // A name that shares the key of elements is none of the bytes of a view.
        if (flow.keyOf(value.key()) == Key::element())
            flow.touch(step, flow.select(step, use(value.objectOperand()), [](auto& data) { return data.isView; }), AccessKind::Reshape);
        return { };
    case Opcode::PropDefine:
        flow.store(step, use(value.objectOperand()), flow.keyOf(value.key()), use(value.valueOperand()), AccessKind::Reshape);
        return { };
    case Opcode::PropHas:
        flow.has(step, use(value.objectOperand()), flow.keyOf(value.key()));
        return flow.m_number;
    case Opcode::ElemDelete:
    case Opcode::PropDelete: {
        Node object = use(value.objectOperand());
        flow.didDeleteFrom(object);
        if (value.opcode() == Opcode::PropDelete)
            flow.didDelete(object, flow.keyOf(value.key()));
        else
            flow.forEachKey(step, use(value.propertyOperand()), [&flow, object](Key key) { flow.didDelete(object, key); });
        flow.touch(step, object, AccessKind::Reshape);
        return flow.m_number;
    }
    case Opcode::ElemGet:
        return flow.getByValue(step, use(value.objectOperand()), use(value.propertyOperand()));
    case Opcode::ElemSet:
        flow.forEachKey(step, use(value.propertyOperand()), [&flow, step, object = use(value.objectOperand()), stored = use(value.valueOperand())](Key key) { flow.set(step, object, key, stored); });
        return { };
    case Opcode::ElemDefine:
        flow.forEachKey(step, use(value.propertyOperand()), [&flow, step, object = use(value.objectOperand()), stored = use(value.valueOperand())](Key key) { flow.store(step, object, key, stored, AccessKind::Reshape); });
        return { };
    case Opcode::ElemHas:
        flow.convert(step, use(value.propertyOperand()));
        flow.has(step, use(value.objectOperand()), Key::anyText());
        return flow.m_number;
    case Opcode::DefineGetter:
    case Opcode::DefineSetter: {
        ObjectKind kind = value.opcode() == Opcode::DefineGetter ? ObjectKind::Getter : ObjectKind::Setter;
        flow.forEachKey(step, keyOperand(value), [&flow, step, kind, object = use(value.objectOperand()), function = use(value.functionOperand())](Key key) { flow.defineAccessor(step, object, key, kind, function); });
        return { };
    }
    case Opcode::SetFunctionName:
        flow.touch(step, use(value.functionOperand()), AccessKind::Reshape);
        return { };
    case Opcode::SetLiteralPrototype:
        flow.store(step, use(value.objectOperand()), Slot::Prototype, use(value.prototypeOperand()), AccessKind::Reshape);
        return { };
    case Opcode::CopyDataProperties:
        flow.copyProperties(step, use(value.targetOperand()), use(value.sourceOperand()), false);
        return { };
    case Opcode::CopyObject: {
        Node copy = flow.newPlain(step);
        flow.copyProperties(step, copy, use(value.sourceOperand()), value.as<Opcode::CopyObject>().assigns());
        return copy;
    }
    case Opcode::TryReExportFields: {
        Node closure = flow.born(step, flow.newClosure(value.function(), m_id));
        for (uint32_t i = 0; i < m_program.at(value.function()).captures.size(); ++i)
            flow.initialize(step, closure, { Key::Kind::Capture, i }, flow.m_unknown);
        flow.escape(step, closure);
        return followUnknownOperation(value);
    }
    case Opcode::GetSuperBase: {
        Node home = use(value.homeOperand());
        if (value.homeKind() == HomeObjectKind::ClassPrototype)
            home = flow.load(step, home, Slot::Target, AccessKind::Hold);
        return flow.load(step, home, Slot::Prototype);
    }
    case Opcode::SuperGet:
        return flow.getByValue(step, use(value.baseOperand()), keyOperand(value), use(value.receiverOperand()));
    case Opcode::SuperSet:
        flow.forEachKey(step, keyOperand(value), [&flow, step, base = use(value.baseOperand()), stored = use(value.valueOperand()), receiver = use(value.receiverOperand())](Key key) { flow.set(step, base, key, stored, receiver); });
        return { };
    case Opcode::PrivateGet:
        return flow.load(step, use(value.objectOperand()), keyOfField(value.layout(), value.field()));
    case Opcode::PrivateHas:
        flow.load(step, use(value.objectOperand()), keyOfField(value.layout(), value.field()));
        return flow.m_number;
    case Opcode::PrivateSet:
    case Opcode::PrivateDefine:
        flow.store(step, use(value.objectOperand()), keyOfField(value.layout(), value.field()), use(value.valueOperand()), value.opcode() == Opcode::PrivateSet ? AccessKind::Write : AccessKind::Reshape);
        return { };

    case Opcode::Add:
    case Opcode::ToString:
    case Opcode::Strcat: {
        Vector<Node, 4> parts;
        value.forEachOperand([&](ValueID operand, uint32_t) { parts.append(use(operand)); });
        return flow.concatenate(step, parts.span(), value.opcode() == Opcode::Add ? flow.m_number : flow.m_ordinaryString);
    }
    case Opcode::Eq:
        if (!use(value.leftOperand()) || !use(value.rightOperand()))
            return flow.m_number;
        [[fallthrough]];
    case Opcode::Sub:
    case Opcode::Mul:
    case Opcode::Div:
    case Opcode::Mod:
    case Opcode::Pow:
    case Opcode::BitAnd:
    case Opcode::BitOr:
    case Opcode::BitXor:
    case Opcode::LShift:
    case Opcode::RShift:
    case Opcode::URShift:
    case Opcode::Negate:
    case Opcode::ToNumeric:
    case Opcode::Increment:
    case Opcode::Decrement:
    case Opcode::BitNot:
    case Opcode::ToNumber:
    case Opcode::Less:
    case Opcode::LessEq:
    case Opcode::Greater:
    case Opcode::GreaterEq:
        value.forEachOperand([&](ValueID operand, uint32_t) { flow.convert(step, use(operand)); });
        return flow.m_number;
    case Opcode::ToPropertyKey:
        // It is only used as a key, for which a number is as good as its text.
        return flow.convert(step, use(value.valueOperand()));
    case Opcode::ToObject:
    case Opcode::ToThis:
        return flow.toObject(step, use(value.valueOperand()));
    case Opcode::InstanceOf: {
        Node object = use(value.valueOperand());
        flow.has(step, object, Slot::Prototype);
        flow.invoke(step, use(value.constructorOperand()), BuiltinNames::hasInstanceSymbol, { object });
        return flow.m_number;
    }

    case Opcode::Call:
    case Opcode::CallList:
        return narrowed(followCall(value, value.calleeOperand(), false, value.opcode() == Opcode::CallList), flow.facts.linked().nativeCallResult(flow.at(m_id).function, value.id()));
    case Opcode::Construct:
    case Opcode::ConstructList:
        return followCall(value, value.calleeOperand(), true, value.opcode() == Opcode::ConstructList);
    case Opcode::SuperConstruct:
    case Opcode::SuperConstructList:
        return followCall(value, value.parentOperand(), true, value.opcode() == Opcode::SuperConstructList);
    case Opcode::CallDirect: {
        if (flow.isOfLibrary(value.function()))
            return followUnknownOperation(value);
        flow.at(step).isPlainCall = true;
        const Function& function = m_program.at(value.function());
        ActivationData& callee = flow.at(flow.activationFor(value.function(), step));
        RELEASE_ASSERT(value.numberOfVariadicOperands() == function.numberOfEntryParameters());
        for (uint32_t index = 0; index < value.numberOfVariadicOperands(); ++index) {
            Node argument = use(value.variadicOperands()[index]);
            flow.flow(argument, index == function.calleeParameterIndex() ? callee.callee : callee.values[index]);
            if (index == function.thisParameterIndex() && function.has(FunctionFlags::IsSloppy) && !(argument && flow.at(argument).isNeverNullish))
                flow.add(callee.values[index], flow.objectOf(Builtins::GlobalThis));
        }
        return flow.join(step, { callee.result });
    }
    case Opcode::Results:
        return useAll(value.variadicOperands());
    case Opcode::CatchValue:
    case Opcode::CatchException:
        flow.m_cannotFollow |= !m_body.block(m_block).isHandlerBlock();
        return caughtBy(m_block);

    case Opcode::ResolveHeritage:
        return flow.get(step, use(value.operand(0)), BuiltinNames::prototype);
    case Opcode::GetConstructPrototype:
        return flow.join(step, { flow.get(step, use(value.operand(0)), BuiltinNames::prototype), flow.nodeOf(flow.objectOf(Builtins::ObjectPrototype)) });
    case Opcode::NewClass: {
        Node constructor = use(value.constructorOperand());
        Object object = flow.allocate(step, ObjectKind::Plain, value.prototypeParentOperand() ? BuiltinID() : BuiltinID(Builtins::ObjectPrototype));
        flow.at(object).layoutOfInstances = value.layout();
        Node prototype = flow.born(step, object);
        flow.initialize(step, prototype, Slot::Prototype, use(value.prototypeParentOperand()));
        flow.initialize(step, prototype, flow.keyOf(BuiltinNames::constructor), constructor);
        flow.initialize(step, constructor, Slot::Prototype, use(value.heritageOperand()));
        flow.initialize(step, constructor, flow.keyOf(BuiltinNames::prototype), prototype);
        flow.initialize(step, constructor, Slot::Target, prototype);
        return constructor;
    }
    case Opcode::GetClassPrototype:
        return flow.load(step, use(value.classObjectOperand()), Slot::Target, AccessKind::Hold);
    case Opcode::DefineMethod: {
        Node holder = use(value.classObjectOperand());
        if (value.side() == ClassSide::Prototype)
            holder = flow.load(step, holder, Slot::Target, AccessKind::Hold);
        flow.forEachKey(step, keyOperand(value), [&flow, step, holder, kind = value.methodKind(), function = use(value.functionOperand())](Key key) {
            if (kind == MethodKind::Method)
                flow.store(step, holder, key, function, AccessKind::Reshape);
            else
                flow.defineAccessor(step, holder, key, kind == MethodKind::Getter ? ObjectKind::Getter : ObjectKind::Setter, function);
        });
        return { };
    }

    case Opcode::IteratorOpen: {
        Node iterable = use(value.iterableOperand());
        Node iterator = flow.invoke(step, iterable, BuiltinNames::iteratorSymbol);
        if (value.iteratorKind() == IteratorKind::Async)
            flow.flow(flow.invoke(step, iterable, BuiltinNames::asyncIteratorSymbol), iterator);
        flow.get(step, iterator, BuiltinNames::next);
        return iterator;
    }
    case Opcode::IteratorResume:
        switch (value.resumeMode()) {
        case ResumeMode::Next:
            return followStepOfIterator(value, BuiltinNames::next, use(value.sentOperand()));
        case ResumeMode::Throw:
            return followStepOfIterator(value, BuiltinNames::throwKeyword, use(value.sentOperand()));
        case ResumeMode::Return:
            return followStepOfIterator(value, BuiltinNames::returnKeyword, use(value.sentOperand()));
        }
        RELEASE_ASSERT_NOT_REACHED();
    case Opcode::IteratorClose:
        followStepOfIterator(value, BuiltinNames::returnKeyword, { });
        return { };
    case Opcode::ForInStep:
        flow.at(step).partner = m_stepsOfValues[originOf(value.enumeratorOperand()).index()];
        [[fallthrough]];
    case Opcode::ForInOpen:
        flow.has(step, use(value.objectOperand()), Key::anyText());
        return value.opcode() == Opcode::ForInStep ? flow.enumerate(step, use(value.objectOperand()), true) : Node();

    case Opcode::Await:
        suspend();
        return flow.await(step, use(value.valueOperand()));
    case Opcode::Yield:
        finish(use(value.valueOperand()));
        [[fallthrough]];
    case Opcode::InitialYield: {
        suspend();
        Node sent = flow.load(step, m_generator, Slot::Sent);
        if (!isAsync())
            return sent;
        // The value of return() is awaited, and it is the answer if the body does not run again.
        Node returned = flow.await(step, flow.load(step, m_generator, Slot::This));
        finish(returned);
        return flow.join(step, { sent, returned });
    }

    case Opcode::EvaluateModule:
        flow.evaluateModule(step, value.module());
        return { };
    case Opcode::RequireModule:
        flow.evaluateModule(step, value.module());
        flow.escape(step, use(value.requirerObjectOperand()));
        return flow.exportsOf(step, value.module());
    case Opcode::RecordRequire:
        if (!flow.valueOfModule(value.module()))
            return followUnknownOperation(value);
        flow.escape(step, use(value.requirerObjectOperand()));
        return { };
    case Opcode::ImportModule:
    case Opcode::ModuleNamespace:
        if (Node ofLibrary = flow.valueOfModule(value.module()); ofLibrary && value.opcode() == Opcode::ModuleNamespace)
            return ofLibrary;
        flow.importsModulesLater |= value.opcode() == Opcode::ImportModule;
        if (value.opcode() == Opcode::ImportModule || value.phase() == ImportPhase::Defer)
            flow.mayEvaluateAtAnyTime(value.module());
        flow.exposeModule(value.module());
        return followUnknownOperation(value);
    case Opcode::ImportDynamic:
        flow.importsModulesLater = true;
        [[fallthrough]];
    case Opcode::GetGlobalBinding:
    case Opcode::NativeBinding:
    case Opcode::RequireBuiltinModule:
    case Opcode::RequireDynamic:
        flow.raise(flow.m_leaksHost);
        return followUnknownOperation(value);
    case Opcode::DirectEval:
        for (EvalScopeID scope = value.evalScope(); scope; scope = m_program.at(scope).outer) {
            for (const EvalBinding& binding : m_program.at(scope).bindings) {
                if (binding.variable)
                    flow.add(flow.m_escaped, flow.objectOf(binding.variable));
            }
        }
        return followUnknownOperation(value);

    default:
        return followUnknownOperation(value);
    }
}

} } } } // namespace JSC::AOT::Typed::SharingAnalysis

#endif // ENABLE(AOT)
