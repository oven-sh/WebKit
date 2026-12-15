/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTSharingFlow.h"

#if ENABLE(AOT)

#include "AOTSchemaBodyWalkers.h"

// The built-ins that move the program's objects around have models here. The rest goes by the rows of the table, and an operand
// that a row does more than look at escapes.

namespace JSC { namespace AOT { namespace Typed { namespace SharingAnalysis {

class RowFollower {
public:
    RowFollower(Flow& flow, BuiltinID builtin, const Call& call, Object world)
        : m_flow(flow)
        , m_builtin(builtin)
        , m_call(call)
        , m_world(world)
    {
    }

    void dispatch(BuiltinDispatchTarget) const;

private:
    enum class Match : uint8_t { No, Maybe, Yes };

    Node operand(BuiltinOperand) const;
    Match match(const BuiltinType&, Object) const;
    void apply(const BuiltinOverload&) const;
    bool applyTimer(const BuiltinOverload&, Node result) const;
    void describeIfRefused(const BuiltinParameter&) const;
    void inspect(Node, const BuiltinParameter&, const BuiltinOverload&, Node result) const;
    Node make(BuiltinTypeID, unsigned depth = 0) const;
    Node makeUnknown() const;
    Node makeInstance(const BuiltinTypePart&, BuiltinFreshness, unsigned depth) const;

    Flow& m_flow;
    BuiltinID m_builtin;
    Call m_call;
    Object m_world;
};

Node RowFollower::operand(BuiltinOperand operand) const
{
    switch (operand.kind()) {
    case BuiltinOperand::Kind::Receiver:
        return m_call.thisValue;
    case BuiltinOperand::Kind::Argument:
        return m_call.argument(operand.argumentIndex());
    case BuiltinOperand::Kind::ArgumentsFrom:
        return m_flow.argumentsFrom(m_call, operand.argumentIndex());
    }
    RELEASE_ASSERT_NOT_REACHED();
}

RowFollower::Match RowFollower::match(const BuiltinType& type, Object object) const
{
    const ObjectData& data = m_flow.at(object);
    if (type.isAnything())
        return Match::Yes;
    if (data.isPrimitive()) {
        OptionSet<BuiltinPrimitive> kinds { BuiltinPrimitive::Number, BuiltinPrimitive::Boolean, BuiltinPrimitive::BigInt };
        if (object != numberObject)
            kinds = isString(object) ? BuiltinPrimitive::String : BuiltinPrimitive::Symbol;
        bool isNarrower = isString(object) ? !type.stringLiterals.empty() : type.flags.contains(BuiltinTypeFlag::HasOnlyIntegers);
        if (type.primitives.containsAll(kinds) && !isNarrower)
            return Match::Yes;
        return type.primitives.containsAny(kinds) || isNarrower || type.flags.contains(BuiltinTypeFlag::HasPlainData) ? Match::Maybe : Match::No;
    }
    if (m_flow.isUnknown(object))
        return Match::Maybe;
    if (type.flags.contains(BuiltinTypeFlag::HasAnyObject) || (data.isFunction() && type.flags.contains(BuiltinTypeFlag::HasAnyFunction)))
        return Match::Yes;
    Match result = type.flags.contains(BuiltinTypeFlag::HasPlainData) || (!data.builtinClass && type.flags.contains(BuiltinTypeFlag::HasAnyFunction)) ? Match::Maybe : Match::No;
    const BuiltinTable& builtins = m_flow.builtins;
    for (const BuiltinTypePart& part : type.parts) {
        if (part.kind == BuiltinTypePartKind::Builtin && data.builtin == builtins.canonicalID(part.builtin))
            return Match::Yes;
        if (part.kind != BuiltinTypePartKind::Instance || !data.builtinClass || builtins.isSameOrSubclassOf(part.builtinClass, data.builtinClass))
            result = Match::Maybe;
        if (part.kind == BuiltinTypePartKind::Instance && data.builtinClass && builtins.isSameOrSubclassOf(data.builtinClass, part.builtinClass)) {
            if (!part.pristine && part.contents.empty() && !part.isOfClassItself)
                return Match::Yes;
            result = Match::Maybe;
        }
    }
    return result;
}

void RowFollower::dispatch(BuiltinDispatchTarget target) const
{
    Flow& flow = m_flow;
    if (target.isOverload())
        return apply(flow.builtins.at(target.overload));
    if (!target.node)
        return;
    const BuiltinDispatchNode& node = flow.builtins.at(target.node);
    Node tested = operand(node.operand);
    // Each branch gets only the objects that may take it.
    auto take = [self = *this, &node, tested](Vector<Node>& taken, Object object, auto&& matchOf) {
        Flow& flow = self.m_flow;
        for (size_t i = 0; i < node.branches.size(); ++i) {
            const BuiltinDispatchBranch& branch = node.branches[i];
            Match match = branch.tested && i + 1 < node.branches.size() ? matchOf(flow.builtins.at(branch.tested)) : Match::Yes;
            if (match == Match::No)
                continue;
            if (!taken[i]) {
                taken[i] = flow.newNode(self.m_call.step);
                flow.at(taken[i]).isNeverNullish = tested && flow.at(tested).isNeverNullish;
                flow.follows(tested, taken[i]);
                RowFollower narrowed = self;
                if (node.operand.kind() == BuiltinOperand::Kind::Argument && node.operand.argumentIndex() < self.m_call.arguments.size())
                    narrowed.m_call.arguments[node.operand.argumentIndex()] = taken[i];
                narrowed.dispatch(branch.target);
            }
            if (object)
                flow.add(taken[i], object);
            if (match == Match::Yes)
                return;
        }
    };
    Vector<Node> taken(node.branches.size());
    auto takeFor = [&](BuiltinPrimitive primitive) {
        take(taken, Object(), [&](const BuiltinType& type) {
            if (type.primitives.contains(primitive) || (type.isAnything() && primitive != BuiltinPrimitive::NotPassed))
                return Match::Yes;
            return primitive == BuiltinPrimitive::NotPassed && (type.isAnything() || type.primitives.contains(BuiltinPrimitive::Undefined)) ? Match::Maybe : Match::No;
        });
    };
    bool isPassed = node.operand.isReceiver() || node.operand.argumentIndex() < m_call.arguments.size();
    if (!isPassed)
        takeFor(BuiltinPrimitive::NotPassed);
    if (!tested || !flow.at(tested).isNeverNullish) {
        takeFor(BuiltinPrimitive::Undefined);
        if (isPassed || m_call.rest)
            takeFor(BuiltinPrimitive::Null);
    }
    flow.watch(tested, [self = *this, take, taken](Object object) mutable {
        take(taken, object, [&](const BuiltinType& type) { return self.match(type, object); });
    });
}

const BuiltinType& Flow::typeOf(BuiltinTypeID id) const
{
    static constexpr BuiltinType anything { };
    return id ? builtins.at(id) : anything;
}

void Flow::addPrimitivesOf(const BuiltinType& type, Node node)
{
    if (type.isAnything() || type.primitives.containsAny({ BuiltinPrimitive::Number, BuiltinPrimitive::Boolean, BuiltinPrimitive::BigInt }) || !type.integers.isEmpty())
        add(node, numberObject);
    if (type.isAnything() || type.primitives.contains(BuiltinPrimitive::String) || !type.stringLiterals.empty())
        add(node, stringObject);
    if (type.isAnything() || type.primitives.contains(BuiltinPrimitive::Symbol))
        add(node, symbolObject);
}

// An operand may keep it for native code, and hand it out again in the other world or on another thread.
Node RowFollower::makeUnknown() const
{
    Flow& flow = m_flow;
    Step step = m_call.step;
    if (flow.tellsLibraryApart()) {
        flow.escape(step, flow.select(step, m_call.thisValue, [](auto& data) { return (data.kind == ObjectKind::Instance && !data.isView) || data.kind == ObjectKind::Unknown; }), m_world);
        flow.escape(step, flow.select(step, flow.argumentsFrom(m_call, 0), [](auto& data) { return (data.kind == ObjectKind::Instance && data.isOfHost) || (data.kind == ObjectKind::Unknown && !data.entry); }), m_world);
    }
    return flow.valueOf(m_world);
}

Node RowFollower::makeInstance(const BuiltinTypePart& part, BuiltinFreshness freshness, unsigned depth) const
{
    Flow& flow = m_flow;
    Step step = m_call.step;
    Object world = m_world;
    const BuiltinTable& builtins = flow.builtins;
    BuiltinClassID id = part.builtinClass;
    const BuiltinClass& builtinClass = builtins.at(id);
    auto contentsOf = [&](BuiltinSlotID slot) {
        auto found = std::ranges::find(part.contents, slot, &BuiltinSlotContents::slot);
        // A reason that is not new comes from an operand that has escaped.
        if (slot == BuiltinSlots::PromiseReason && (found == part.contents.end() || flow.typeOf(found->type).isAnything()))
            return flow.valueOf(world);
        return found == part.contents.end() ? makeUnknown() : make(found->type, depth + 1);
    };
    // One that is merely unaliased has properties that the table does not list.
    if (freshness != BuiltinFreshness::Yes && !builtins.isSameOrSubclassOf(id, BuiltinClasses::TypedArray))
        return makeUnknown();
    if (id == BuiltinClasses::Array)
        return flow.newArray(step, contentsOf(BuiltinSlots::ArrayElement), depth);
    if (id == BuiltinClasses::Promise) {
        Object object = flow.allocateInstance(step, id, depth);
        Node promise = flow.born(step, object);
        // Another thread could make a stream or a socket settle it.
        flow.watch(flow.join(step, { m_call.thisValue, flow.argumentsFrom(m_call, 0) }), [&flow, object](Object operand) {
            flow.at(object).isSettledByHost |= !flow.at(operand).isPrimitive() && flow.at(operand).kind != ObjectKind::Builtin;
            flow.watch(flow.isUnknown(operand) ? flow.foundIn(operand, { }, Depth::Own) : flow.changesByUnknownCode(operand, Side::Main), [&flow, object](Object property) {
                flow.at(object).isSettledByLocalCode |= property == localProperty;
            });
        });
        flow.initialize(step, promise, Slot::Value, contentsOf(BuiltinSlots::PromiseValue));
        Node reason = flow.join(step, { contentsOf(BuiltinSlots::PromiseReason) });
        // It may be rejected with what the code of an argument throws, though the argument has not escaped.
        flow.whenFilled(flow.select(step, flow.argumentsFrom(m_call, 0), [](auto& data) { return data.isMadeByProgram(); }), [&flow, step, reason] { flow.flow(flow.at(step).thrown, reason); });
        flow.reject(step, promise, reason);
        return promise;
    }
    // It may wrap what an operand has thrown.
    if (depth && (id == BuiltinClasses::Error || id == BuiltinClasses::RangeError || id == BuiltinClasses::TypeError))
        return flow.at(step).thrown;
    if (builtins.has(BuiltinMark::HoldsOnlyPrimitives, builtinClass.prototype) && builtins.at(m_builtin).kind != BuiltinKind::Constructor) {
        Node instance = flow.newInstance(step, id);
        for (BuiltinName name : builtinClass.namesDefinedOnNewInstances)
            flow.initialize(step, instance, flow.keyOf(name), flow.join({ }, { flow.m_string, flow.m_number }));
        return instance;
    }
    bool isView = builtins.isSameOrSubclassOf(id, BuiltinClasses::TypedArray);
    bool holdsNoObjects = isView || builtinClass.slots.empty() || std::ranges::contains(std::initializer_list<BuiltinClassID> { BuiltinClasses::ArrayBuffer, BuiltinClasses::SharedArrayBuffer, BuiltinClasses::DataView, BuiltinClasses::Date }, id);
    if (!holdsNoObjects || !builtinClass.namesDefinedOnNewInstances.empty() || !builtinClass.prototype || builtinClass.hasClosureInstances || id == BuiltinClasses::Object || builtins.isSameOrSubclassOf(id, BuiltinClasses::Error))
        return makeUnknown();
    Node result = flow.join(step, { flow.newInstance(step, id) });
    if (!part.isOfClassItself && builtins.hasClassBelow(id)) {
        for (unsigned index = 0; index < builtins.classCount(); ++index) {
            BuiltinTypePart below = part;
            below.builtinClass = BuiltinClassID(index);
            if (builtins.at(below.builtinClass).parent == id)
                flow.flow(makeInstance(below, freshness, depth), result);
        }
    }
    return result;
}

Node RowFollower::make(BuiltinTypeID id, unsigned depth) const
{
    Flow& flow = m_flow;
    Step step = m_call.step;
    Object world = m_world;
    if (!id || flow.builtins.at(id).isAnything() || depth > 4)
        return makeUnknown();
    const BuiltinType& type = flow.builtins.at(id);
    Node result = flow.newNode(step);
    flow.addPrimitivesOf(type, result);
    bool isFresh = type.freshness == BuiltinFreshness::Yes || type.freshness == BuiltinFreshness::Unaliased;
    if (type.flags.containsAny({ BuiltinTypeFlag::HasAnyObject, BuiltinTypeFlag::HasAnyFunction }))
        flow.flow(makeUnknown(), result);
    if (type.flags.contains(BuiltinTypeFlag::HasPlainData))
        flow.flow(isFresh || std::ranges::any_of(flow.builtins.overloadsOf(m_builtin), &BuiltinOverload::hasTypedResult) ? flow.newPlainData(step) : makeUnknown(), result);
    for (const BuiltinTypePart& part : type.parts) {
        if (part.kind == BuiltinTypePartKind::Operand)
            flow.flow(operand(*part.operand), result);
        else if (part.kind == BuiltinTypePartKind::Builtin && isObjectKind(flow.builtins.at(part.builtin).kind))
            flow.add(result, flow.objectOf(part.builtin));
        else if (part.kind == BuiltinTypePartKind::Instance && isFresh )
            flow.flow(makeInstance(part, type.freshness, depth), result);
        else if (part.kind == BuiltinTypePartKind::Layout && type.freshness == BuiltinFreshness::Yes) {
            const BuiltinLayout& layout = flow.builtins.at(part.layout);
            Node record = layout.isTuple ? flow.newArray(step, { }, depth) : flow.newPlain(step, depth);
            for (const BuiltinLayoutField& field : layout.fields)
                flow.initialize(step, record, layout.isTuple ? Key::element() : flow.keyOf(field.name), make(field.type, depth + 1));
            flow.flow(record, result);
        } else if (part.kind == BuiltinTypePartKind::Slot && !flow.typeOf(flow.builtins.at(part.slot).holds).mayBeObject())
            flow.addPrimitivesOf(flow.typeOf(flow.builtins.at(part.slot).holds), result);
        else {
            if (part.operand)
                flow.escape(step, operand(*part.operand), world);
            flow.flow(makeUnknown(), result);
        }
    }
    return result;
}

void RowFollower::inspect(Node given, const BuiltinParameter& parameter, const BuiltinOverload& overload, Node result) const
{
    Flow& flow = m_flow;
    Step step = m_call.step;
    Object world = m_world;
    Protocols protocols = parameter.protocols;
    BuiltinID holder = flow.builtins.at(m_builtin).holder;
    bool fillsOnlyViews = holder && flow.builtins.has(BuiltinMark::FillsOnlyViews, holder);
    bool goesDeep = parameter.uses.containsAny({ OperandUse::AppliesTransitively, OperandUse::AppliesToContents }) || parameter.conversion == BuiltinConversion::Dictionary;
    Node reached = flow.join(step, { given });
    Node objects = flow.select(step, reached, [](auto& data) { return !data.isPrimitive(); });
    // A BigInt is asked too.
    if (protocols.contains(Protocol::ToJSON) || std::ranges::contains(parameter.calledMembers, BuiltinNames::toJSON))
        flow.flow(flow.invoke(step, flow.select(step, reached, [](auto& data) { return data.kind == ObjectKind::Number; }), BuiltinNames::toJSON, { flow.m_string }), reached);
    flow.whenFilled(objects, [=, &flow, &parameter, &overload] {
        auto reach = [&](Node contents) {
            if (goesDeep)
                flow.flow(contents, reached);
            else if (protocols.contains(Protocol::ToPrimitive))
                flow.convert(step, contents);
        };
        Node promise = protocols ? flow.select(step, result, [](auto& data) { return data.is(BuiltinClasses::Promise); }) : Node();
        if (parameter.operand.isReceiver())
            flow.whenFilled(promise, [=, &flow] { flow.reject(step, promise, flow.at(step).thrown); });
        flow.touch(step, objects, AccessKind::Read);
        if (parameter.uses.contains(OperandUse::WritesContents))
            flow.touch(step, fillsOnlyViews ? flow.select(step, objects, [](auto& data) { return data.kind != ObjectKind::Plain; }) : objects, AccessKind::Write);
        if (overload.effects.writes.contains(AbstractHeap::ExternalState) && !goesDeep)
            flow.changesOfHostState.append({ step, objects });
        if (overload.effects.writes.contains(AbstractHeap::TypedArrayStorage))
            flow.changesOfStorage.append({ step, objects });
        if (protocols.contains(Protocol::PrototypeChain))
            flow.has(step, objects, Key::anyText());
        if (protocols.contains(Protocol::ToPrimitive))
            flow.convert(step, objects);
        if (protocols.contains(Protocol::Iterate))
            reach(flow.iterate(step, objects));
        if (protocols.contains(Protocol::ToJSON))
            reach(flow.invoke(step, objects, BuiltinNames::toJSON, { flow.m_string }));
        if (protocols.contains(Protocol::OwnValues) || (protocols.contains(Protocol::Named) && parameter.namedMembers.empty())) {
            for (Key key : { Key::anyText(), Key::anySymbol() })
                reach(flow.get(step, objects, key, protocols.containsAny({ Protocol::PrototypeChain, Protocol::Named }) ? Depth::WithoutBuiltinMembers : Depth::OwnWithoutBuiltinMembers));
        } else {
            for (BuiltinName name : parameter.namedMembers)
                reach(flow.get(step, objects, name));
        }
        for (BuiltinName name : parameter.convertedMembers)
            flow.convert(step, flow.get(step, objects, name));
        for (BuiltinName name : parameter.calledMembers) {
            Call call = flow.newCall(step, objects, { }, flow.valueOf(world));
            Node methods = flow.get(step, objects, name);
            flow.callMethod(methods, flow.keyOf(name), call);
            // The host evaluates a module of the library for the arguments of such a method (util.inspect.custom).
            if (std::ranges::contains(flow.builtins.namesOfHostMethodsCallingStartupLoads(), name)) {
                Node called = flow.select(step, methods, [&flow](auto& data) {
                    if (data.kind == ObjectKind::Builtin)
                        return !flow.builtins.has(BuiltinMark::IsCalledWithoutStartupLoads, data.builtin);
                    return data.isFunction();
                });
                flow.whenFilled(called, [=, &flow] { flow.didRunLibrary(step); });
            }
            reach(call.result);
            flow.whenFilled(promise, [&flow, step, promise, returned = call.result] { flow.resolve(step, promise, returned); });
            if (flow.typeOf(overload.result.type).isAnything())
                flow.escape(step, call.result, world);
        }
        if (goesDeep || parameter.uses.contains(OperandUse::ReadsContents)) {
            Node instances = flow.select(step, objects, [](auto& data) { return data.kind == ObjectKind::Instance && !data.isView; });
            for (Key key : std::initializer_list<Key> { Key::element(), Slot::MapKey, Slot::Value, Slot::Reason }) {
                Node contents = flow.load(step, instances, key);
                flow.touch(step, contents, AccessKind::Read);
                reach(contents);
            }
        }
    });
}

// The message has the name of its constructor, or else what it prints as, which a function under a symbol can decide.
void RowFollower::describeIfRefused(const BuiltinParameter& parameter) const
{
    if (!parameter.roles.contains(BuiltinOperandRole::DescribedWhenRefused))
        return;
    Flow& flow = m_flow;
    Step step = m_call.step;
    Object world = m_world;
    Node refused = flow.newNode(step);
    Node given = operand(parameter.operand);
    flow.follows(given, refused);
    flow.watch(given, [self = *this, &flow, &parameter, refused, step, world](Object object) {
        const ObjectData& data = self.m_flow.at(object);
        bool isAccepted = parameter.accepted && !self.m_flow.builtins.at(parameter.accepted).isAnything() && self.match(self.m_flow.builtins.at(parameter.accepted), object) == Match::Yes;
        if (!data.isPrimitive() && !isAccepted)
            self.m_flow.add(refused, object);
        bool isBuiltinFunction = data.kind == ObjectKind::Builtin && std::ranges::contains(std::array { BuiltinKind::Constructor, BuiltinKind::Function, BuiltinKind::Method, BuiltinKind::Accessor }, flow.builtins.at(data.builtin).kind);
        if (data.mayBePrintedWhole() && !isBuiltinFunction && !isAccepted)
            flow.whenFilled(flow.lossOfConstructorOf(object), [=, &flow] { flow.escape(step, flow.nodeOf(object), world); });
    });
    // Whether an object is refused in place of a string can depend on the other arguments: buffer.write(object, encoding) converts it.
    if (const BuiltinType& type = flow.typeOf(parameter.accepted); !type.isAnything() && type.primitives.contains(BuiltinPrimitive::String) && type.parts.empty())
        flow.convert(step, flow.select(step, given, [](auto& data) { return !data.isPrimitive(); }));
    flow.whenFilled(refused, [=, &flow] {
        Node named = flow.join(step, { refused, flow.get(step, refused, flow.keyOf(BuiltinNames::constructor), Depth::WithoutBuiltinMembers) });
        flow.convert(step, flow.get(step, named, flow.keyOf(BuiltinNames::name), Depth::WithoutBuiltinMembers));
        flow.whenFilled(flow.get(step, refused, Key::anySymbol(), Depth::WithoutBuiltinMembers), [=, &flow] { flow.escape(step, refused, world); });
    });
}

static bool isNamed(const BuiltinTable& builtins, const Builtin& entry, ASCIILiteral name)
{
    return entry.name && equalSpans(builtins.textOf(entry.name), name.span8());
}

// A function of the global object that calls back later does so from the event loop of its caller.
bool RowFollower::applyTimer(const BuiltinOverload& overload, Node result) const
{
    Flow& flow = m_flow;
    const Builtin& entry = flow.builtins.at(m_builtin);
    if (overload.mode != BuiltinCallMode::Call || !entry.name || flow.builtins.findGlobal(entry.name) != m_builtin || overload.flow.callbacks.size() != 1)
        return false;
    const BuiltinCallback& callback = overload.flow.callbacks[0];
    BuiltinPlaceKind passed = callback.spreadArguments.kind;
    const bool repeats = callback.times == BuiltinCallbackTimes::PerEvent && flow.holdsOnThread(BuiltinMark::RunsNoLibraryOnThreads, m_call.step, m_builtin);
    if ((callback.times != BuiltinCallbackTimes::Later && !repeats) || !callback.arguments.empty() || callback.resultUse != BuiltinCallbackResultUse::Ignored || (passed != BuiltinPlaceKind::None && passed != BuiltinPlaceKind::Operand))
        return false;
    Step job = flow.jobOf(m_call.step);
    if (repeats)
        flow.addEdge(job, flow.at(job).activation, EdgeKind::Later);
    Node function = operand(callback.callee);
    Node arguments = passed == BuiltinPlaceKind::Operand ? operand(*callback.spreadArguments.operand) : Node();
    flow.convert(m_call.step, m_call.argument(1));
    flow.store(m_call.step, result, Slot::Target, flow.join(m_call.step, { function, arguments }));
    Node timer = flow.select(m_call.step, result, [](auto& data) { return data.isMadeByProgram(); });
    flow.timers.append({ m_call.step, timer });
    if (flow.sideOf(m_call.step) == Side::Thread && isNamed(flow.builtins, entry, "setTimeout"_s))
        flow.timeoutsOfThreads.append({ m_call.step, timer });
    // Whoever has it can give it another function.
    flow.get(job, flow.keepFor(job, timer), Key::anyText(), Depth::OwnWithoutBuiltinMembers);
    flow.call(flow.keepFor(job, function), flow.newCall(job, flow.keepFor(job, result), { }, flow.keepFor(job, arguments)));
    flow.reportUncaught(job, flow.at(job).thrown);
    return true;
}

void RowFollower::apply(const BuiltinOverload& overload) const
{
    Flow& flow = m_flow;
    Step step = m_call.step;
    Object world = m_world;
    if (overload.isUndeclared() || overload.resultIsDeclaredOnly())
        return flow.callUnknown(m_call, world);
    Node result = make(overload.result.type);
    flow.flow(result, m_call.result);
    for (const BuiltinResultProperty& property : overload.result.properties)
        flow.store(step, result, flow.keyOf(property.name), make(property.type, 1));
    if (overload.receiver)
        describeIfRefused(*overload.receiver);
    for (const BuiltinParameter& parameter : overload.parameters)
        describeIfRefused(parameter);
    if (applyTimer(overload, result))
        return;
    // A host that runs or keeps code may hand it any of its own objects that take part in the call.
    auto letHostObjectsGo = [&flow, step, world, all = flow.join(step, { result, m_call.thisValue, flow.argumentsFrom(m_call, 0) })] {
        flow.didRunUnknownCode(step, world);
        flow.escape(step, flow.select(step, all, [](auto& data) { return data.isOfHost && data.isMadeByProgram(); }), world);
    };
    if (!overload.flow.handlerCalls.empty() || (overload.effects.capability == BuiltinCapability::JS && !overload.flags.contains(BuiltinOverloadFlag::RunsOnlyOperandCode)))
        letHostObjectsGo();
    if (!overload.flow.callbacks.empty())
        flow.escape(step, result, world);

    auto isOfBytes = [](const ObjectData& data) { return data.isView || data.is(BuiltinClasses::DataView) || data.is(BuiltinClasses::ArrayBuffer) || data.is(BuiltinClasses::SharedArrayBuffer); };
    const BuiltinType* resultType = overload.result.type ? &flow.builtins.at(overload.result.type) : nullptr;
    bool makesView = resultType && resultType->freshness == BuiltinFreshness::Yes && !resultType->parts.empty() && std::ranges::all_of(resultType->parts, [&](const BuiltinTypePart& part) {
        return part.kind == BuiltinTypePartKind::Instance && (part.builtinClass == BuiltinClasses::DataView || flow.builtins.isSameOrSubclassOf(part.builtinClass, BuiltinClasses::TypedArray));
    });

    // What goes into an object that is followed has escaped, or is new.
    for (const BuiltinTransfer& transfer : overload.flow.transfers) {
        bool isToResult = transfer.to.kind == BuiltinPlaceKind::ResultSlot || transfer.to.kind == BuiltinPlaceKind::ResultField || transfer.from.kind == BuiltinPlaceKind::Result;
        if (Node target = transfer.to.operand ? operand(*transfer.to.operand) : isToResult ? result : Node())
            flow.escape(step, flow.select(step, target, [=](auto& data) { return !isOfBytes(data) && !data.is(BuiltinClasses::Date); }), world);
    }
    for (const BuiltinPropertyAction& action : overload.flow.propertyActions)
        flow.escape(step, operand(action.object), world);

    auto applyTo = [&](const BuiltinParameter& parameter) {
        Node node = operand(parameter.operand);
        // What it neither accepts nor converts goes to another overload, or is described in an error.
        Node accepted = flow.newNode(step);
        flow.follows(node, accepted);
        flow.watch(node, [self = *this, &parameter, accepted](Object object) {
            const BuiltinTable& builtins = self.m_flow.builtins;
            BuiltinID holder = builtins.at(self.m_builtin).holder;
            bool isHolder = parameter.operand.isReceiver() && holder && builtins.at(holder).kind != BuiltinKind::Prototype && self.m_flow.at(object).builtin == builtins.canonicalID(holder);
            isHolder |= self.m_flow.m_limits.assumesNothingAdded && parameter.operand.isReceiver() && self.m_flow.at(object).hasMembersOfHost();
            if (!isHolder && (!parameter.accepted || parameter.conversion != BuiltinConversion::None || self.match(self.m_flow.builtins.at(parameter.accepted), object) != Match::No))
                self.m_flow.add(accepted, object);
        });

        OperandUses uses = parameter.uses - OperandUses { OperandUse::Inspects, OperandUse::ReadsContents, OperandUse::WritesContents, OperandUse::AppliesTransitively, OperandUse::AppliesToContents, OperandUse::Returns };
        bool isKept = parameter.protocols.containsAny({ Protocol::Species, Protocol::Thenable, Protocol::HasInstance }) || parameter.roles.containsAny({ BuiltinOperandRole::KeepsWhatCanBeReached, BuiltinOperandRole::PrivateFieldsAreCompared })
            || (parameter.protocols.contains(Protocol::CallsNamed) && parameter.calledMembers.empty());
        if (parameter.uses.contains(OperandUse::Returns))
            flow.flow(accepted, m_call.result);
        if (!isKept && makesView && uses == OperandUse::Retains) {
            Node bytes = flow.select(step, accepted, [=](auto& data) { return isOfBytes(data) || data.kind == ObjectKind::Unknown; });
            flow.initialize(step, result, Slot::Buffer, flow.join(step, { flow.select(step, bytes, [](auto& data) { return !data.isView; }), flow.load(step, bytes, Slot::Buffer, AccessKind::Hold) }));
            return flow.escape(step, flow.select(step, accepted, [=](auto& data) { return !isOfBytes(data); }), world);
        }
        if (isKept || uses) {
            flow.whenFilled(flow.select(step, accepted, [](auto& data) { return !data.isPrimitive(); }), letHostObjectsGo);
            return flow.escape(step, accepted, world);
        }
        inspect(accepted, parameter, overload, result);
        // The result may be, or lead to, what the operand keeps for native code.
        flow.watch(result, [=, &flow](Object object) {
            if (flow.isUnknown(object))
                flow.escape(step, flow.join(step, { flow.load(step, flow.select(step, accepted, [](auto& data) { return data.isOfHost; }), Slot::Target, AccessKind::Hold), flow.load(step, accepted, Slot::Buffer, AccessKind::Hold) }), world);
        });
    };
    if (overload.receiver)
        applyTo(*overload.receiver);
    for (const BuiltinParameter& parameter : overload.parameters)
        applyTo(parameter);
}

// The library.

bool appendFunctionsNamedBy(const Facts& facts, FunctionID id, Vector<FunctionID>& named)
{
    const BodyIndex* body = facts.bodies().find(id);
    bool isStateless = true;
    for (uint32_t index = 0; body && index < body->numberOfValues(); ++index) {
        BodyValue value = body->value(ValueID(index));
        Opcode opcode = value.opcode();
        if (opcode == Opcode::NewClosure || opcode == Opcode::CallDirect)
            named.append(value.function());
        else if (opcode == Opcode::GetModuleVariable && facts.program().at(value.variable()).initialization == VariableInitialization::Function)
            named.append(facts.program().at(value.variable()).function);
        else if (opcode == Opcode::GetModuleVariable || opcode == Opcode::PutModuleVariable || opcode == Opcode::RequireBuiltinModule || familyOf(opcode) == OperationFamily::Module)
            isStateless = false;
    }
    return isStateless;
}

FunctionID Flow::functionOf(RuntimeFunctionID id) const
{
    auto found = std::ranges::lower_bound(program.runtimeFunctions, id, { }, &RuntimeFunctionEntry::id);
    return id && found != program.runtimeFunctions.end() && found->id == id ? found->function : FunctionID();
}

Vector<FunctionID> Flow::functionsBehind(BuiltinID id) const
{
    Vector<FunctionID> functions;
    auto append = [&](RuntimeFunctionID runtimeFunction) {
        if (FunctionID function = functionOf(runtimeFunction))
            functions.appendIfNotContains(function);
    };
    for (const BuiltinOverload& overload : builtins.overloadsOf(id))
        append(overload.code.implementation.function);
    for (const BuiltinCalledFunction& called : builtins.calledFunctionsOf(id))
        append(called.function);
    return functions;
}

// For the marks that promise something only of other threads than the main one, and only as long as nothing listens.
bool Flow::holdsOnThread(BuiltinMark mark, Step step, BuiltinID id)
{
    if (!id || !builtins.has(mark, id) || sideOf(step) != Side::Thread || mayListenForUncaught || tellsLibraryApart())
        return false;
    return mark == BuiltinMark::RunsNoLibraryOnThreads || !mayHookModulesForThreads;
}

void Flow::callBackInTick(const Call& given, Node doubts)
{
    Step job = jobOf(given.step);
    // It is described in an error.
    flow(select(given.step, given.argument(0), [](auto& data) { return !data.isPrimitive() && !data.isFunction(); }), doubts);
    call(keepFor(job, given.argument(0)), newCall(job, { }, { }, keepFor(job, argumentsFrom(given, 1))));
    reportUncaught(job, at(job).thrown);
}

void Flow::callWithPlainData(BuiltinID id, BuiltinCallMode mode, const Call& given, Node doubts)
{
    Step step = given.step;
    Node receiver = builtins.at(id).kind == BuiltinKind::Function ? Node() : given.thisValue;
    Node reached = join(step, { receiver, argumentsFrom(given, 0) });
    watch(reached, [=, this](Object object) {
        const ObjectData& data = at(object);
        if (data.isPrimitive())
            return;
        BuiltinID prototype = data.kind == ObjectKind::Instance && data.builtinClass ? builtins.at(data.builtinClass).prototype : BuiltinID();
        bool isOfMarkedClass = prototype && data.side == Side::Thread && builtins.has(BuiltinMark::RunsNoLibraryForPlainData, prototype);
        if (data.kind != ObjectKind::Plain && !data.isView && !data.is(BuiltinClasses::Array) && !data.is(BuiltinClasses::ArrayBuffer) && !isOfMarkedClass)
            return raise(doubts);
        for (Side side : { Side::Main, Side::Thread })
            flow(changesByUnknownCode(object, side), doubts);
    });
    Node objects = select(step, reached, [](auto& data) { return data.isMadeByProgram(); });
    touch(step, objects, AccessKind::Read);
    for (Key key : { Key::anyText(), Key::anySymbol(), Key::element() })
        flow(get(step, objects, key, Depth::WithoutBuiltinMembers), reached);
    flow(iterate(step, select(step, objects, [](auto& data) { return data.is(BuiltinClasses::Array); })), reached);

    Call inner = newCall(step, { }, { });
    followRows(builtins.at(id).effectsLike, BuiltinCallMode::Call, inner, unknownObject);
    flow(inner.result, given.result);
    if (mode != BuiltinCallMode::Get)
        return;
    // A getter answers the same object each time.
    Node made = select(step, inner.result, [](auto& data) { return !data.isPrimitive(); });
    whenFilled(made, [=, this] {
        store(step, receiver, Slot::Target, made);
        flow(load(step, receiver, Slot::Target), given.result);
    });
}

void Flow::didRunLibrary(Step step, BuiltinID id)
{
    if (holdsOnThread(BuiltinMark::RunsNoLibraryOnThreads, step, id))
        return;
    if (holdsOnThread(BuiltinMark::LoadsOnlyModulesForThreads, step, id))
        return usesOfModulesForThreads.append({ step, id });
    if (tellsLibraryApart())
        return didRunUnknownCode(step, !id || confinementOf(id) == Confinement::KeepsForAll ? worldOf(step) : worldOf(step, id));
    if (!std::exchange(at(step).runsLibrary, true))
        callersOfUnknownCode.append(step);
}

// It, or what holds it, comes out of a module that is loaded when it is first read.
bool Flow::isMadeByLibrary(BuiltinID id) const
{
    for (; id && builtins.at(id).origin == BuiltinOrigin::Host; id = builtins.at(id).holder) {
        if (std::ranges::any_of(builtins.moduleLoadsOf(id), [](auto& load) { return !load.condition; }))
            return true;
    }
    return false;
}

bool Flow::runsStatefulLibrary(BuiltinID id)
{
    return m_runsStatefulLibrary.ensure(id.index(), [&] {
        if (!builtins.moduleLoadsOf(id).empty() || isMadeByLibrary(id))
            return true;
        Vector<FunctionID> worklist = functionsBehind(id);
        SetOfWords seen;
        while (!worklist.isEmpty()) {
            FunctionID function = worklist.takeLast();
            if (seen.add(function.index()).isNewEntry && !appendFunctionsNamedBy(facts, function, worklist))
                return true;
        }
        return false;
    }).iterator->value;
}

// Models.

void Flow::callBuiltin(BuiltinID id, BuiltinCallMode mode, const Call& given)
{
    Step step = given.step;
    const Builtin& entry = builtins.at(id);
    if (entry.origin == BuiltinOrigin::Host && isNamed(builtins, entry, "unref"_s))
        receiversOfUnref.append(given.thisValue);
    if (tellsLibraryApart() && entry.origin == BuiltinOrigin::Host && callByMarks(id, mode, given))
        return;
    // All threads get the same from a property of a built-in object.
    bool isOfOneObject = !isObjectKind(entry.kind) && (!entry.holder || builtins.at(entry.holder).kind != BuiltinKind::Prototype);
    Object world = isOfOneObject ? unknownObject : worldOf(step, id);
    if (!builtins.dispatchOf(id, mode)) {
        bool isCallable = entry.kind == BuiltinKind::Constructor || entry.kind == BuiltinKind::Function || entry.kind == BuiltinKind::Method;
        if (mode == BuiltinCallMode::Get || (entry.origin == BuiltinOrigin::Host && (isCallable || entry.kind == BuiltinKind::Accessor)) || (isCallable && !entry.overloadCount))
            callUnknown(given, world);
        return;
    }
    callsOfBuiltins.append({ step, id });
    m_cannotFollow |= builtins.has(BuiltinMark::ExposesNativeRoots, id);
    if (runsStatefulLibrary(id))
        didRunLibrary(step, id);

    Call call = given;
    if (call.newTarget) {
        call.result = newNode(step);
        flow(call.result, given.result);
        Node subclasses = select(step, call.newTarget, [id](auto& data) { return data.builtin != id; });
        whenFilled(subclasses, [=, this] {
            Node instances = select(step, call.result, [](auto& data) { return data.isMadeByProgram(); });
            Node prototypes = get(step, subclasses, BuiltinNames::prototype);
            store(step, instances, Slot::Prototype, prototypes, AccessKind::Reshape);
            watch(call.result, [=, this](Object instance) {
                if (!isUnknown(instance)) {
                    at(instance).isConstructed = true;
                    return;
                }
                didRunUnknownCode(step, worldOf(step, instance));
                flow(prototypes, worldOf(step, instance) == localObject ? m_locallyExposed : m_exposed);
            });
        });
    }
    if (entry.origin == BuiltinOrigin::Engine) {
        if (entry.kind == BuiltinKind::Constructor && entry.instanceClass && builtins.isSameOrSubclassOf(entry.instanceClass, BuiltinClasses::Error))
            return constructError(id, call);
        if (callListBuiltin(id, call) || callCollectionBuiltin(id, call) || callReflectionBuiltin(id, mode, call) || callTextBuiltin(id, call) || callPromiseBuiltin(id, call) || callThreadBuiltin(id, mode, call))
            return;
    }
    if (id == Builtins::PrivateGlobalsThreadBehindStandIn) {
        flow(select(step, call.argument(0), [](auto& data) { return data.kind == ObjectKind::Unknown; }), m_showsCurrentThread);
        return flow(call.argument(0), call.result);
    }
    if (entry.flags.contains(BuiltinFlag::IsCompilerHelper) && callHelperOfCompiler(id, call))
        return;
    if (builtins.letsInUnseenCodeWhenCalled(id) && facts.unseenCodeCanRun())
        return callUnknown(call);
    const bool callsBack = mode == BuiltinCallMode::Call && holdsOnThread(BuiltinMark::LoadsOnlyModulesForThreads, step, id);
    const bool takesData = (mode == BuiltinCallMode::Call || mode == BuiltinCallMode::Get) && entry.effectsLike && holdsOnThread(BuiltinMark::RunsNoLibraryForPlainData, step, id);
    if (!callsBack && !takesData)
        return followRows(id, mode, call, world);
    Node doubts = newUnboundedNode();
    whenFilled(doubts, [=, this] { callUnknown(call, world); });
    if (callsBack)
        callBackInTick(call, doubts);
    else
        callWithPlainData(id, mode, call, doubts);
}

void Flow::followRows(BuiltinID id, BuiltinCallMode mode, const Call& call, Object world)
{
    if (std::optional<BuiltinDispatchTarget> dispatch = builtins.dispatchOf(id, mode))
        RowFollower(*this, id, call, world).dispatch(*dispatch);
    else
        callUnknown(call, world);
}

Node Flow::argumentsFrom(const Call& call, size_t first)
{
    Node all = join(call.step, { call.rest });
    for (size_t i = first; i < call.arguments.size(); ++i)
        flow(call.arguments[i], all);
    return all;
}

// An instance that gets a prototype or a method of its own escapes.
void Flow::callUnknownUnlessPristine(const Call& call, BuiltinClassID builtinClass)
{
    watch(call.thisValue, [=, this](Object object) {
        if (at(object).is(builtinClass))
            watch(changesByUnknownCode(object, sideOf(call.step)), [=, this](Object property) { callUnknown(call, worldOf(call.step, property)); });
        else if (!at(object).isPrimitive())
            callUnknown(call, worldOf(call.step, object));
    });
}

void Flow::constructError(BuiltinID id, const Call& call)
{
    Step step = call.step;
    Node error = newInstance(step, builtins.at(id).instanceClass);
    size_t message = 0;
    if (id == Builtins::AggregateError)
        initialize(step, error, keyOf(BuiltinNames::errors), newArray(step, iterate(step, call.argument(message++))));
    else if (id == Builtins::SuppressedError) {
        initialize(step, error, keyOf(BuiltinNames::error), call.argument(message++));
        initialize(step, error, keyOf(BuiltinNames::suppressed), call.argument(message++));
    }
    convert(step, call.argument(message));
    initialize(step, error, keyOf(BuiltinNames::cause), get(step, call.argument(message + 1), BuiltinNames::cause));
    flow(error, call.result);
}

Node Flow::newListLike(Step step, Node list, bool isView, bool asksSpecies)
{
    Node result = newNode(step);
    if (isView) {
        watch(list, [=, this](Object object) {
            if (isUnknown(object))
                add(result, worldOf(step, object));
            else if (at(object).isView) {
                add(result, allocateInstance(step, at(object).builtinClass));
                if (BuiltinClassID plain = builtins.typedArrayClassOf(at(object).builtinClass))
                    add(result, allocateInstance(step, plain));
            }
        });
    } else
        flow(newInstance(step, BuiltinClasses::Array), result);
    if (!asksSpecies)
        return result;
    Node constructors = join(step, { get(step, list, keyOf(BuiltinNames::constructor), Depth::WithoutBuiltinMembers) });
    // It may inherit from the prototype of another built-in class.
    lookUp(step, list, keyOf(BuiltinNames::constructor), Depth::Chain, { }, [=, this](Object found, Object object) {
        if (!at(found).builtin || !(isView ? at(object).isView : at(object).is(BuiltinClasses::Array)))
            return;
        BuiltinClassID made = builtins.at(at(found).builtin).instanceClass;
        if (at(found).isAccessor())
            flow(get(step, nodeOf(object), BuiltinNames::constructor), constructors);
        else if (isView && made && builtins.typedArrayClassOf(made))
            add(result, allocateInstance(step, made));
        else if (at(found).builtin != Builtins::Array)
            add(constructors, found);
    });
    whenFilled(constructors, [=, this] {
        Node species = get(step, constructors, BuiltinNames::speciesSymbol);
        call(species, { step, { }, { }, join(step, { m_number, load(step, list, Slot::Buffer, AccessKind::Hold) }), species, result });
    });
    return result;
}

// What the front end makes of Array.from() and of new Array(length).fill(). They are the host's, so they have no place in Builtins.
bool Flow::callHelperOfCompiler(BuiltinID id, const Call& call)
{
    Step step = call.step;
    Node first = call.argument(0);
    String token = builtins.tokenOf(id);
    if (token == "CompilerHelpersCheckedArrayLength"_s)
        flow(first, call.result);
    else if (token == "CompilerHelpersArrayFromList"_s)
        callBuiltin(Builtins::ArrayFrom, BuiltinCallMode::Call, { step, { }, call.arguments, { }, { }, call.result });
    else if (token == "CompilerHelpersArrayFromLength"_s || token == "CompilerHelpersArrayOfUndefined"_s) {
        convert(step, first);
        flow(newArray(step, this->call(step, call.argument(1), { }, { Node(), m_number })), call.result);
    } else if (token == "CompilerHelpersFilledArray"_s)
        flow(newArray(step, call.argument(1)), call.result);
    else if (token == "CompilerHelpersMappedFilledArray"_s)
        flow(newArray(step, this->call(step, call.argument(2), { }, { call.argument(1), m_number, newArray(step, call.argument(1), 1) })), call.result);
    else
        return false;
    return true;
}

bool Flow::callListBuiltin(BuiltinID id, const Call& call)
{
    Step step = call.step;
    Node self = builtins.at(id).holder == Builtins::ArrayPrototype ? toObject(step, call.thisValue) : call.thisValue;
    bool isView = builtins.at(id).holder == Builtins::TypedArrayPrototype;
    auto answer = [&](Node result) {
        flow(result, call.result);
        return true;
    };
    auto elements = [&] {
        if (!isView)
            return elementsOf(step, self);
        touch(step, self, AccessKind::Read);
        return m_number;
    };
    auto write = [&](Node values) {
        set(step, self, Key::element(), values);
        if (!isView)
            set(step, self, keyOf(BuiltinNames::length), m_number);
    };
    // Each list keeps its own elements. Only an accessor or a prototype can bring it a new one.
    auto reorder = [&] {
        Node values = elements();
        write({ });
        lookUp(step, self, Key::element(), Depth::Chain, { }, [=, this, hasSet = false](Object found, Object list) mutable {
            if (!std::ranges::contains(contentsOf(list, Key::element()), found) || at(found).isAccessor()) {
                if (!std::exchange(hasSet, true))
                    set(step, self, Key::element(), values);
            }
        });
        return values;
    };
    auto convertArguments = [&](size_t first, size_t end) {
        for (size_t i = first; i < end; ++i)
            convert(step, call.argument(i));
    };
    auto fill = [&](Node list, Node values) {
        store(step, list, Key::element(), values);
        if (!isView)
            set(step, list, keyOf(BuiltinNames::length), m_number);
        return answer(list);
    };
    auto answerList = [&](Node values, bool asksSpecies) { return fill(newListLike(step, self, isView, asksSpecies), values); };
    auto visit = [&](Node values) { return this->call(step, call.argument(0), call.argument(1), { values, m_number, self }); };
    auto compare = [&](Node values) {
        convert(step, this->call(step, call.argument(0), { }, { values, values }));
        if (!call.argument(0) || !at(call.argument(0)).isNeverNullish)
            convert(step, values);
    };
    auto elementsOfListsIn = [&](Node values) {
        return elementsOf(step, select(step, values, [](auto& data) { return data.is(BuiltinClasses::Array) || data.kind == ObjectKind::Unknown; }));
    };
    auto iterator = [&](Slot slot) {
        Node result = newInstance(step, BuiltinClasses::ArrayIterator);
        initialize(step, result, slot, self);
        touch(step, self, AccessKind::Read);
        return answer(result);
    };
    auto constructThis = [&] {
        Node lists = newNode(step);
        if (builtins.at(id).holder == Builtins::Array)
            flow(newInstance(step, BuiltinClasses::Array), lists);
        Node constructors = select(step, self, [](auto& data) { return data.builtin != Builtins::Array; });
        return this->call(constructors, { step, { }, { m_number }, { }, constructors, lists });
    };

    switch (m_positionsOfBuiltins[id.index()]) {
    case Builtins::Array.position():
        return answer(newArray(step, argumentsFrom(call, 0)));
    case Builtins::ArrayIsArray.position():
    case Builtins::ArrayBufferIsView.position():
        return answer(m_number);
    case Builtins::ArrayOf.position():
    case Builtins::TypedArrayOf.position():
        return fill(constructThis(), argumentsFrom(call, 0));
    case Builtins::ArrayFrom.position():
    case Builtins::TypedArrayFrom.position(): {
        Node values = join(step, { iterate(step, call.argument(0)), elementsOf(step, toObject(step, call.argument(0))) });
        Node mapped = this->call(step, call.argument(1), call.argument(2), { values, m_number });
        if (!call.argument(1) || !at(call.argument(1)).isNeverNullish)
            flow(values, mapped);
        return fill(constructThis(), mapped);
    }
    case Builtins::ArrayPrototypePush.position():
        convert(step, get(step, self, BuiltinNames::length));
        write(argumentsFrom(call, 0));
        return answer(m_number);
    case Builtins::ArrayPrototypeUnshift.position():
        reorder();
        write(argumentsFrom(call, 0));
        return answer(m_number);
    case Builtins::ArrayPrototypePop.position():
    case Builtins::ArrayPrototypeShift.position():
        return answer(reorder());
    case Builtins::ArrayPrototypeFill.position():
    case Builtins::TypedArrayPrototypeFill.position():
        elements();
        convertArguments(1, 3);
        write(call.argument(0));
        return answer(self);
    case Builtins::ArrayPrototypeCopyWithin.position():
    case Builtins::ArrayPrototypeReverse.position():
    case Builtins::TypedArrayPrototypeCopyWithin.position():
    case Builtins::TypedArrayPrototypeReverse.position():
        convertArguments(0, 3);
        reorder();
        return answer(self);
    case Builtins::ArrayPrototypeSort.position():
    case Builtins::TypedArrayPrototypeSort.position():
        compare(reorder());
        return answer(self);
    case Builtins::ArrayPrototypeSplice.position():
        convertArguments(0, 2);
        write(argumentsFrom(call, 2));
        return answerList(reorder(), true);
    case Builtins::TypedArrayPrototypeSet.position():
        convertArguments(1, 2);
        write(elementsOf(step, toObject(step, call.argument(0))));
        return true;
    case Builtins::ArrayPrototypeAt.position():
    case Builtins::TypedArrayPrototypeAt.position():
        convertArguments(0, 1);
        return answer(elements());
    case Builtins::ArrayPrototypeIncludes.position():
    case Builtins::ArrayPrototypeIndexOf.position():
    case Builtins::ArrayPrototypeLastIndexOf.position():
    case Builtins::TypedArrayPrototypeIncludes.position():
    case Builtins::TypedArrayPrototypeIndexOf.position():
    case Builtins::TypedArrayPrototypeLastIndexOf.position():
        convertArguments(1, 2);
        elements();
        return answer(m_number);
    case Builtins::ArrayPrototypeJoin.position():
    case Builtins::TypedArrayPrototypeJoin.position():
        convertArguments(0, 1);
        convert(step, elements());
        return answer(m_string);
    case Builtins::ArrayPrototypeToString.position():
        answer(invoke(step, self, BuiltinNames::join));
        get(step, self, BuiltinNames::toStringTagSymbol);
        return answer(m_ordinaryString);
    case Builtins::ArrayPrototypeSlice.position():
    case Builtins::TypedArrayPrototypeSlice.position():
        convertArguments(0, 2);
        return answerList(elements(), true);
    case Builtins::TypedArrayPrototypeSubarray.position(): {
        convertArguments(0, 2);
        elements();
        Node part = newListLike(step, self, true, true);
        initialize(step, part, Slot::Buffer, load(step, self, Slot::Buffer, AccessKind::Hold));
        return answer(part);
    }
    case Builtins::DataViewPrototypeBuffer.position():
    case Builtins::TypedArrayPrototypeBuffer.position():
        return answer(load(step, self, Slot::Buffer, AccessKind::Hold));
    case Builtins::ArrayPrototypeToReversed.position():
    case Builtins::TypedArrayPrototypeToReversed.position():
        return answerList(elements(), false);
    case Builtins::ArrayPrototypeToSorted.position():
    case Builtins::TypedArrayPrototypeToSorted.position():
        compare(elements());
        return answerList(elements(), false);
    case Builtins::ArrayPrototypeToSpliced.position():
        convertArguments(0, 2);
        return answerList(join(step, { elements(), argumentsFrom(call, 2) }), false);
    case Builtins::ArrayPrototypeWith.position():
    case Builtins::TypedArrayPrototypeWith.position():
        convertArguments(0, 1);
        return answerList(join(step, { elements(), call.argument(1) }), false);
    case Builtins::ArrayPrototypeConcat.position(): {
        Node parts = join(step, { self, argumentsFrom(call, 0) });
        Node values = join(step, { select(step, parts, [](auto& data) { return !data.is(BuiltinClasses::Array); }), elementsOfListsIn(parts) });
        Node isSpreadable = get(step, parts, BuiltinNames::isConcatSpreadableSymbol);
        // Null is not followed, and it keeps a list from being spread.
        watch(parts, [=, this](Object part) {
            watch(storedKeysOf(part), [=, this](Object place) {
                if (places[place.index()].key.kind() == Key::Kind::Symbol )
                    add(values, part);
            });
            watch(storedIn(part, Slot::Prototype), [=, this](Object prototype) {
                if (at(prototype).kind != ObjectKind::Builtin)
                    add(values, part);
            });
        });
        follows(parts, values);
        whenFilled(isSpreadable, [=, this] { flow(join(step, { parts, elementsOf(step, parts) }), values); });
        return answerList(values, true);
    }
    case Builtins::ArrayPrototypeFlat.position(): {
        convertArguments(0, 1);
        Node values = join(step, { elements() });
        flow(elementsOfListsIn(values), values);
        return answerList(values, true);
    }
    case Builtins::ArrayPrototypeFlatMap.position(): {
        Node results = visit(elements());
        return answerList(join(step, { select(step, results, [](auto& data) { return !data.is(BuiltinClasses::Array); }), elementsOfListsIn(results) }), true);
    }
    case Builtins::ArrayPrototypeEvery.position():
    case Builtins::ArrayPrototypeFindIndex.position():
    case Builtins::ArrayPrototypeFindLastIndex.position():
    case Builtins::ArrayPrototypeForEach.position():
    case Builtins::ArrayPrototypeSome.position():
    case Builtins::TypedArrayPrototypeEvery.position():
    case Builtins::TypedArrayPrototypeFindIndex.position():
    case Builtins::TypedArrayPrototypeFindLastIndex.position():
    case Builtins::TypedArrayPrototypeForEach.position():
    case Builtins::TypedArrayPrototypeSome.position():
        visit(elements());
        return answer(m_number);
    case Builtins::ArrayPrototypeFind.position():
    case Builtins::ArrayPrototypeFindLast.position():
    case Builtins::TypedArrayPrototypeFind.position():
    case Builtins::TypedArrayPrototypeFindLast.position():
        visit(elements());
        return answer(elements());
    case Builtins::ArrayPrototypeFilter.position():
    case Builtins::TypedArrayPrototypeFilter.position():
        visit(elements());
        return answerList(elements(), true);
    case Builtins::ArrayPrototypeMap.position():
    case Builtins::TypedArrayPrototypeMap.position():
        return answerList(visit(elements()), true);
    case Builtins::ArrayPrototypeReduce.position():
    case Builtins::ArrayPrototypeReduceRight.position():
    case Builtins::TypedArrayPrototypeReduce.position():
    case Builtins::TypedArrayPrototypeReduceRight.position(): {
        Node values = elements();
        Node accumulator = join(step, { call.argument(1), call.arguments.size() < 2 ? values : Node() });
        flow(this->call(step, call.argument(0), { }, { accumulator, values, m_number, self }), accumulator);
        return answer(accumulator);
    }
    case Builtins::ArrayPrototypeKeys.position():
    case Builtins::TypedArrayPrototypeKeys.position():
        return iterator(Slot::KeysOf);
    case Builtins::ArrayPrototypeValues.position():
    case Builtins::TypedArrayPrototypeValues.position():
        return iterator(Slot::ValuesOf);
    case Builtins::ArrayPrototypeEntries.position():
    case Builtins::TypedArrayPrototypeEntries.position():
        return iterator(Slot::EntriesOf);
    default:
        return false;
    }
}

bool Flow::callCollectionBuiltin(BuiltinID id, const Call& call)
{
    Step step = call.step;
    Node self = call.thisValue;
    auto answer = [&](Node result) {
        flow(result, call.result);
        return true;
    };
    auto iterator = [&](Slot slot) {
        Node result = newInstance(step, builtins.at(id).holder == Builtins::MapPrototype ? BuiltinClasses::MapIterator : BuiltinClasses::SetIterator);
        initialize(step, result, slot, self);
        touch(step, self, AccessKind::Read);
        return answer(result);
    };
    // The key of a weak map cannot be had back.
    auto insert = [&](Node value) {
        if (builtins.at(id).holder == Builtins::MapPrototype)
            store(step, self, Slot::MapKey, call.argument(0));
        store(step, self, Slot::Value, value);
    };

    switch (m_positionsOfBuiltins[id.index()]) {
    case Builtins::Map.position():
    case Builtins::Set.position():
    case Builtins::WeakMap.position():
    case Builtins::WeakSet.position(): {
        Node collection = newInstance(step, builtins.at(id).instanceClass);
        whenFilled(call.argument(0), [=, this] {
            Node values = iterate(step, call.argument(0));
            if (id == Builtins::Set || id == Builtins::WeakSet)
                invoke(step, collection, BuiltinNames::add, { values });
            else {
                Node parts = get(step, values, Key::element());
                invoke(step, collection, BuiltinNames::set, { parts, parts });
            }
        });
        return answer(collection);
    }
    case Builtins::WeakRef.position(): {
        Node reference = newInstance(step, BuiltinClasses::WeakRef);
        initialize(step, reference, Slot::Value, call.argument(0));
        return answer(reference);
    }
    case Builtins::MapPrototypeGet.position():
    case Builtins::WeakMapPrototypeGet.position():
    case Builtins::WeakRefPrototypeDeref.position():
        return answer(load(step, self, Slot::Value));
    case Builtins::MapPrototypeSet.position():
    case Builtins::WeakMapPrototypeSet.position():
        insert(call.argument(1));
        return answer(self);
    case Builtins::MapPrototypeGetOrInsert.position():
    case Builtins::WeakMapPrototypeGetOrInsert.position():
        insert(call.argument(1));
        return answer(load(step, self, Slot::Value));
    case Builtins::MapPrototypeGetOrInsertComputed.position():
    case Builtins::WeakMapPrototypeGetOrInsertComputed.position():
        insert(this->call(step, call.argument(1), { }, { call.argument(0) }));
        return answer(load(step, self, Slot::Value));
    case Builtins::SetPrototypeAdd.position():
        store(step, self, Slot::Value, call.argument(0));
        return answer(self);
    case Builtins::WeakSetPrototypeAdd.position():
        touch(step, self, AccessKind::Write);
        return answer(self);
    case Builtins::MapPrototypeSize.position():
    case Builtins::SetPrototypeSize.position():
    case Builtins::MapPrototypeHas.position():
    case Builtins::SetPrototypeHas.position():
    case Builtins::WeakMapPrototypeHas.position():
    case Builtins::WeakSetPrototypeHas.position():
        touch(step, self, AccessKind::Read);
        return answer(m_number);
    case Builtins::MapPrototypeClear.position():
    case Builtins::SetPrototypeClear.position():
    case Builtins::MapPrototypeDelete.position():
    case Builtins::SetPrototypeDelete.position():
    case Builtins::WeakMapPrototypeDelete.position():
    case Builtins::WeakSetPrototypeDelete.position():
        touch(step, self, AccessKind::Write);
        return answer(m_number);
    case Builtins::MapPrototypeForEach.position():
    case Builtins::SetPrototypeForEach.position():
        this->call(step, call.argument(0), call.argument(1), { load(step, self, Slot::Value), load(step, self, id == Builtins::MapPrototypeForEach ? Slot::MapKey : Slot::Value), self });
        return true;
    case Builtins::SetPrototypeDifference.position():
    case Builtins::SetPrototypeIntersection.position():
    case Builtins::SetPrototypeIsDisjointFrom.position():
    case Builtins::SetPrototypeIsSubsetOf.position():
    case Builtins::SetPrototypeIsSupersetOf.position():
    case Builtins::SetPrototypeSymmetricDifference.position():
    case Builtins::SetPrototypeUnion.position(): {
        Node other = call.argument(0);
        Node values = load(step, self, Slot::Value);
        convert(step, get(step, other, BuiltinNames::size));
        invoke(step, other, BuiltinNames::has, { values });
        Node set = newInstance(step, BuiltinClasses::Set);
        store(step, set, Slot::Value, join(step, { values, drain(step, invoke(step, other, BuiltinNames::keys)) }));
        return answer(join(step, { set, m_number }));
    }
    case Builtins::MapGroupBy.position():
    case Builtins::ObjectGroupBy.position(): {
        Node values = iterate(step, call.argument(0));
        Node keys = this->call(step, call.argument(1), { }, { values, m_number });
        Node group = newArray(step, values);
        if (id == Builtins::MapGroupBy) {
            Node map = newInstance(step, BuiltinClasses::Map);
            store(step, map, Slot::MapKey, keys);
            store(step, map, Slot::Value, group);
            return answer(map);
        }
        Node object = born(step, allocate(step, ObjectKind::Plain));
        forEachKey(step, keys, [=, this](Key key) { store(step, object, key, group); });
        return answer(object);
    }
    case Builtins::MapPrototypeKeys.position():
        return iterator(Slot::KeysOf);
    case Builtins::MapPrototypeValues.position():
    case Builtins::SetPrototypeValues.position():
        return iterator(Slot::ValuesOf);
    case Builtins::MapPrototypeEntries.position():
    case Builtins::SetPrototypeEntries.position():
        return iterator(Slot::EntriesOf);
    case Builtins::ArrayIteratorPrototypeNext.position():
    case Builtins::MapIteratorPrototypeNext.position():
    case Builtins::SetIteratorPrototypeNext.position(): {
        touch(step, self, AccessKind::Write);
        Node value = newNode(step);
        for (Slot slot : { Slot::KeysOf, Slot::ValuesOf, Slot::EntriesOf }) {
            Node iterated = load(step, self, slot, AccessKind::Hold);
            whenFilled(iterated, [=, this] {
                bool isList = id == Builtins::ArrayIteratorPrototypeNext;
                Node values = isList ? elementsOf(step, iterated) : load(step, iterated, Slot::Value);
                Node keys = isList ? m_number : load(step, iterated, Slot::MapKey);
                constexpr uint32_t tag = 103;
                flow(slot == Slot::KeysOf ? keys : slot == Slot::ValuesOf ? values : newArray(step, join(step, { keys, values }), tag), value);
            });
        }
        return answer(newIteratorResult(step, value));
    }
    case Builtins::IteratorPrototypeSymbolIterator.position():
    case Builtins::AsyncIteratorPrototypeSymbolAsyncIterator.position():
    case Builtins::ArraySymbolSpecies.position():
    case Builtins::ArrayBufferSymbolSpecies.position():
    case Builtins::MapSymbolSpecies.position():
    case Builtins::PromiseSymbolSpecies.position():
    case Builtins::RegExpSymbolSpecies.position():
    case Builtins::SetSymbolSpecies.position():
    case Builtins::SharedArrayBufferSymbolSpecies.position():
    case Builtins::TypedArraySymbolSpecies.position():
        return answer(self);
    case Builtins::IteratorPrototypeToArray.position():
        return answer(newArray(step, drain(step, self)));
    case Builtins::GeneratorPrototypeNext.position():
        return answer(newIteratorResult(step, resume(step, self, call.argument(0))));
    case Builtins::GeneratorPrototypeReturn.position():
        return answer(newIteratorResult(step, join(step, { resume(step, self, call.argument(0)), call.argument(0) })));
    case Builtins::GeneratorPrototypeThrow.position():
        flow(call.argument(0), at(step).thrown);
        return answer(newIteratorResult(step, resume(step, self, call.argument(0))));
    case Builtins::AsyncGeneratorPrototypeNext.position():
    case Builtins::AsyncGeneratorPrototypeReturn.position():
    case Builtins::AsyncGeneratorPrototypeThrow.position(): {
        resume(step, self, call.argument(0));
        Node promise = join(step, { load(step, self, Slot::Target, AccessKind::Hold), newInstance(step, BuiltinClasses::Promise) });
        if (id == Builtins::AsyncGeneratorPrototypeReturn)
            store(step, self, Slot::This, call.argument(0));
        reject(step, promise, join(step, { errorOfEngine(step), id == Builtins::AsyncGeneratorPrototypeThrow ? call.argument(0) : Node() }));
        return answer(promise);
    }
    default:
        return false;
    }
}

Node Flow::describe(Step step, Node base, Key key, Depth depth)
{
    constexpr uint32_t tag = 104;
    Node descriptor = newPlain(step, tag);
    Node values = newNode(step);
    Node functions = newNode(step);
    willReadByName(base, key, values);
    willTakeByName(base, key);
    access({ step, base, key, AccessKind::Read, depth != Depth::Own, values, { } });
    lookUp(step, base, key, depth, values, [=, this](Object found, Object object) {
        if (at(object).entry) {
            add(m_escaped, object);
            found = unknownProperty;
        }
        // A lazy member is made for its descriptor.
        if (at(object).mayHaveLazyMembers || (depth == Depth::Chain && (found == unknownProperty || (at(found).isOfHost && !at(found).isMadeByProgram()))))
            didRunLibrary(step);
        if (!at(found).isAccessor())
            add(values, found);
        else if (at(found).isMadeByProgram())
            flow(load(step, nodeOf(found), Slot::Target, AccessKind::Hold), functions);
        else if (at(found).builtin == Builtins::ObjectPrototype__proto__) {
            // Any call under a computed name may find __lookupGetter__, so this is common.
            add(functions, accessorsOfProto());
        } else {
            Object world = isUnknownProperty(found) ? worldOf(step, found) : unknownObject;
            didReadUnknown(world, key);
            add(values, world);
            add(functions, world);
            if (at(found).isOfHost)
                raise(m_leaksHost);
            if (at(found).builtin == Builtins::ThreadCurrent)
                add(m_escaped, objectOf(Builtins::Thread));
        }
    });
    store(step, descriptor, Key::anyText(), m_number);
    store(step, descriptor, keyOf(BuiltinNames::value), values);
    store(step, descriptor, keyOf(BuiltinNames::get), functions);
    store(step, descriptor, keyOf(BuiltinNames::set), functions);
    return descriptor;
}

void Flow::defineByDescriptor(Step step, Node base, Key key, Node descriptor)
{
    for (BuiltinName name : std::initializer_list<BuiltinName> { BuiltinNames::enumerable, BuiltinNames::configurable, BuiltinNames::writable })
        get(step, descriptor, name);
    store(step, base, key, get(step, descriptor, BuiltinNames::value), AccessKind::Reshape);
    defineAccessor(step, base, key, ObjectKind::Getter, get(step, descriptor, BuiltinNames::get));
    defineAccessor(step, base, key, ObjectKind::Setter, get(step, descriptor, BuiltinNames::set));
}

bool Flow::callReflectionBuiltin(BuiltinID id, BuiltinCallMode mode, const Call& call)
{
    Step step = call.step;
    Node self = call.thisValue;
    Node first = call.argument(0);
    Node second = call.argument(1);
    Node third = call.argument(2);
    auto answer = [&](Node result) {
        flow(result, call.result);
        return true;
    };
    auto answerTarget = [&] { return answer(builtins.at(id).holder == Builtins::Reflect ? m_number : first); };
    auto defineAll = [&](Node target) {
        forEachOwnKey(step, second, [=, this](Key key) { defineByDescriptor(step, target, key, get(step, second, key, Depth::Own)); });
        return answer(target);
    };
    auto prototypeOf = [&](Node object) {
        willReadByName(object, Slot::Prototype, call.result);
        return answer(load(step, object, Slot::Prototype));
    };
    auto ownValues = [&] {
        Node values = get(step, first, Key::anyText(), Depth::OwnWithoutBuiltinMembers);
        flow(get(step, select(step, first, [](auto& data) { return data.hasMembersOfHost(); }), Key::anyText(), Depth::Own), values);
        return values;
    };

    switch (m_positionsOfBuiltins[id.index()]) {
    case Builtins::Object.position():
        return answer(join(step, { toObject(step, first), newPlain(step) }));
    case Builtins::ObjectAssign.position():
        copyProperties(step, first = toObject(step, first), argumentsFrom(call, 1), true);
        return answer(first);
    case Builtins::ObjectCreate.position(): {
        Object object = allocate(step, ObjectKind::Plain);
        at(object).isConstructed = true;
        initialize(step, born(step, object), Slot::Prototype, first);
        return defineAll(born(step, object));
    }
    case Builtins::ObjectDefineProperties.position():
        return defineAll(first);
    case Builtins::ObjectDefineProperty.position():
    case Builtins::ReflectDefineProperty.position():
        forEachKey(step, second, [=, this](Key key) { defineByDescriptor(step, first, key, third); });
        return answerTarget();
    case Builtins::ObjectPrototype__defineGetter__.position():
    case Builtins::ObjectPrototype__defineSetter__.position(): {
        Node functions = select(step, second, [](auto& data) { return data.isFunction() || data.kind == ObjectKind::Unknown || data.kind == ObjectKind::Builtin; });
        forEachKey(step, first, [=, this](Key key) { defineAccessor(step, self, key, id == Builtins::ObjectPrototype__defineGetter__ ? ObjectKind::Getter : ObjectKind::Setter, functions); });
        return true;
    }
    case Builtins::ObjectPrototype__lookupGetter__.position():
    case Builtins::ObjectPrototype__lookupSetter__.position():
        forEachKey(step, first, [=, this](Key key) { flow(get(step, describe(step, self, key, Depth::Chain), BuiltinNames::get), call.result); });
        return true;
    case Builtins::ObjectGetOwnPropertyDescriptor.position():
    case Builtins::ReflectGetOwnPropertyDescriptor.position():
        forEachKey(step, second, [=, this](Key key) { flow(describe(step, first, key, Depth::Own), call.result); });
        return true;
    case Builtins::ObjectGetOwnPropertyDescriptors.position(): {
        Node descriptors = newPlain(step);
        for (Key key : { Key::anyText(), Key::anySymbol() })
            store(step, descriptors, key, describe(step, first, key, Depth::Own));
        return answer(descriptors);
    }
    case Builtins::ObjectValues.position():
        willTakeEveryProperty(first);
        return answer(newArray(step, ownValues()));
    case Builtins::ObjectEntries.position():
        willTakeEveryProperty(first);
        return answer(newArray(step, newArray(step, join(step, { enumerate(step, first, false), ownValues() }), 1)));
    case Builtins::ObjectFromEntries.position(): {
        Node object = newPlain(step);
        Node parts = get(step, iterate(step, first), Key::element());
        forEachKey(step, parts, [=, this](Key key) { store(step, object, key, parts); });
        return answer(object);
    }
    case Builtins::ObjectKeys.position():
        touch(step, first, AccessKind::Read);
        return answer(newArray(step, enumerate(step, first, false)));
    case Builtins::ObjectGetOwnPropertyNames.position():
        touch(step, first, AccessKind::Read);
        return answer(newArray(step, m_string));
    case Builtins::ObjectGetOwnPropertySymbols.position():
    case Builtins::ReflectOwnKeys.position():
        touch(step, first, AccessKind::Read);
        return answer(newArray(step, m_primitives));
    case Builtins::ObjectFreeze.position():
    case Builtins::ObjectPreventExtensions.position():
    case Builtins::ObjectSeal.position():
    case Builtins::ReflectDeleteProperty.position():
    case Builtins::ReflectPreventExtensions.position():
        convert(step, second);
        touch(step, first, AccessKind::Reshape);
        if (id == Builtins::ReflectDeleteProperty) {
            didDeleteFrom(first);
            forEachKey(step, second, [this, first](Key key) { didDelete(first, key); });
        }
        return answerTarget();
    case Builtins::ObjectHasOwn.position():
    case Builtins::ObjectIsExtensible.position():
    case Builtins::ObjectIsFrozen.position():
    case Builtins::ObjectIsSealed.position():
    case Builtins::ReflectHas.position():
    case Builtins::ReflectIsExtensible.position():
        convert(step, second);
        has(step, first, Key::anyText());
        return answer(m_number);
    case Builtins::ObjectPrototypeHasOwnProperty.position():
    case Builtins::ObjectPrototypePropertyIsEnumerable.position():
        convert(step, first);
        touch(step, self, AccessKind::Read);
        return answer(m_number);
    case Builtins::ObjectIs.position():
        return answer(m_number);
    case Builtins::ObjectPrototypeIsPrototypeOf.position():
        has(step, first, Slot::Prototype);
        return answer(m_number);
    case Builtins::ObjectGetPrototypeOf.position():
    case Builtins::ReflectGetPrototypeOf.position():
        return prototypeOf(first);
    case Builtins::ObjectSetPrototypeOf.position():
    case Builtins::ReflectSetPrototypeOf.position():
        setPrototype(step, first, second);
        return answerTarget();
    case Builtins::ObjectPrototype__proto__.position():
        if (mode == BuiltinCallMode::Get)
            return prototypeOf(self);
        setPrototype(step, self, select(step, first, [](auto& data) { return !data.isPrimitive(); }));
        return true;
    case Builtins::ObjectPrototypeToString.position():
        get(step, self, BuiltinNames::toStringTagSymbol);
        return answer(m_ordinaryString);
    case Builtins::ObjectPrototypeToLocaleString.position():
        return answer(invoke(step, self, BuiltinNames::toString));
    case Builtins::ObjectPrototypeValueOf.position():
        return answer(toObject(step, self));
    case Builtins::ReflectGet.position():
        return answer(getByValue(step, first, second, join(step, { first, third })));
    case Builtins::ReflectSet.position():
        forEachKey(step, second, [=, this](Key key) { set(step, first, key, third, join(step, { first, call.argument(3) })); });
        return answer(m_number);

    case Builtins::FunctionPrototypeCall.position(): {
        Call inner { step, first, { }, call.rest, { }, call.result };
        if (!call.arguments.isEmpty())
            inner.arguments.append(call.arguments.subspan(1));
        this->call(self, inner);
        return true;
    }
    case Builtins::FunctionPrototypeApply.position():
        return answer(this->call(self, newCall(step, first, { }, elementsOf(step, second))));
    case Builtins::ReflectApply.position():
        return answer(this->call(first, newCall(step, second, { }, elementsOf(step, third))));
    case Builtins::ReflectConstruct.position():
        this->call(first, { step, { }, { }, elementsOf(step, second), join(step, { first, third }), call.result });
        return true;
    case Builtins::FunctionPrototypeBind.position(): {
        Node bound = born(step, allocate(step, ObjectKind::BoundFunction));
        get(step, self, BuiltinNames::name);
        get(step, self, BuiltinNames::length);
        initialize(step, bound, Slot::Prototype, load(step, self, Slot::Prototype));
        initialize(step, bound, Slot::Target, self);
        initialize(step, bound, Slot::This, first);
        // Not empty, even if they are all undefined.
        if (call.arguments.size() > 1 || call.rest)
            initialize(step, bound, Slot::Arguments, join(step, { argumentsFrom(call, 1), m_number }));
        return answer(bound);
    }
    case Builtins::FunctionPrototypeSymbolHasInstance.position():
        has(step, first, Slot::Prototype);
        get(step, self, BuiltinNames::prototype);
        invoke(step, load(step, select(step, self, [](auto& data) { return data.kind == ObjectKind::BoundFunction || data.kind == ObjectKind::Unknown; }), Slot::Target, AccessKind::Hold), BuiltinNames::hasInstanceSymbol, { first });
        return answer(m_number);
    case Builtins::FunctionPrototypeToString.position():
        return answer(m_string);
    case Builtins::FunctionPrototypeArguments.position():
    case Builtins::FunctionPrototypeCaller.position():
        // They are null for a compiled function.
        answer(select(step, self, [](auto& data) { return data.kind == ObjectKind::Unknown; }));
        return true;
    case Builtins::ErrorCaptureStackTrace.position():
        store(step, first, keyOf(BuiltinNames::stack), m_string, AccessKind::Reshape);
        convert(step, join(step, { get(step, first, BuiltinNames::name), get(step, first, BuiltinNames::message) }));
        flow(first, m_errors);
        escape(step, first);
        return true;
    default:
        return false;
    }
}

Node Flow::newMatch(Step step)
{
    constexpr uint32_t tag = 105;
    Node match = newArray(step, m_string, tag);
    Node data = newPlainData(step);
    initialize(step, match, keyNamed("index"_s), m_number);
    initialize(step, match, keyOf(BuiltinNames::input), m_string);
    initialize(step, match, keyNamed("groups"_s), data);
    initialize(step, match, keyNamed("indices"_s), data);
    initialize(step, data, keyNamed("groups"_s), data);
    return match;
}

bool Flow::callTextBuiltin(BuiltinID id, const Call& call)
{
    Step step = call.step;
    Node self = call.thisValue;
    Node first = call.argument(0);
    Node second = call.argument(1);
    auto answer = [&](Node result) {
        flow(result, call.result);
        return true;
    };
    auto isRegExp = [](const ObjectData& data) { return data.is(BuiltinClasses::RegExp); };
    // Does what the method of a string and the one of a regular expression have in common.
    auto search = [&](BuiltinName symbol) {
        if (builtins.at(id).holder == Builtins::RegExpPrototype) {
            callUnknownUnlessPristine(call, BuiltinClasses::RegExp);
            touch(step, self, AccessKind::Write);
            convert(step, first);
            return;
        }
        Node patterns = select(step, first, [](auto& data) { return !data.isPrimitive(); });
        Node others = select(step, patterns, [=](auto& data) { return !isRegExp(data); });
        answer(invoke(step, patterns, symbol, { self, second }));
        get(step, others, BuiltinNames::matchSymbol);
        convert(step, join(step, { self, others, get(step, others, BuiltinNames::flags) }));
    };

    switch (m_positionsOfBuiltins[id.index()]) {
    case Builtins::RegExp.position(): {
        Node others = select(step, first, [=](auto& data) { return !isRegExp(data) && !data.isPrimitive(); });
        get(step, first, BuiltinNames::matchSymbol);
        get(step, first, BuiltinNames::constructor);
        convert(step, join(step, { others, get(step, others, BuiltinNames::source), get(step, others, BuiltinNames::flags), second }));
        if (!call.newTarget)
            answer(select(step, first, [](auto& data) { return !data.isPrimitive(); }));
        return answer(newInstance(step, BuiltinClasses::RegExp));
    }
    case Builtins::RegExpPrototypeExec.position():
    case Builtins::RegExpPrototypeSymbolMatch.position():
    case Builtins::StringPrototypeMatch.position():
        search(BuiltinNames::matchSymbol);
        return answer(newMatch(step));
    case Builtins::RegExpPrototypeSymbolSearch.position():
    case Builtins::RegExpPrototypeTest.position():
    case Builtins::StringPrototypeSearch.position():
        search(BuiltinNames::searchSymbol);
        return answer(m_number);
    case Builtins::RegExpPrototypeSymbolMatchAll.position():
    case Builtins::StringPrototypeMatchAll.position():
        search(BuiltinNames::matchAllSymbol);
        return answer(newInstance(step, BuiltinClasses::RegExpStringIterator));
    case Builtins::RegExpPrototypeSymbolSplit.position():
    case Builtins::StringPrototypeSplit.position():
        search(BuiltinNames::splitSymbol);
        convert(step, second);
        return answer(newArray(step, m_string));
    case Builtins::RegExpPrototypeSymbolReplace.position():
    case Builtins::StringPrototypeReplace.position():
    case Builtins::StringPrototypeReplaceAll.position():
        search(BuiltinNames::replaceSymbol);
        convert(step, select(step, second, [](auto& data) { return !data.isFunction(); }));
        whenFilled(select(step, second, [](auto& data) { return !data.isPrimitive(); }), [=, this] {
            Node groups = born(step, allocate(step, ObjectKind::Plain));
            initialize(step, groups, Key::anyText(), m_string);
            convert(step, this->call(second, newCall(step, { }, { m_string }, join(step, { m_string, m_number, groups }))));
        });
        return answer(m_string);
    case Builtins::StringPrototypeSymbolIterator.position():
        convert(step, self);
        return answer(newInstance(step, BuiltinClasses::StringIterator));
    case Builtins::RegExpStringIteratorPrototypeNext.position():
    case Builtins::StringIteratorPrototypeNext.position():
        touch(step, self, AccessKind::Write);
        answer(select(step, self, [](auto& data) { return data.kind == ObjectKind::Unknown; }));
        return answer(newIteratorResult(step, id == Builtins::StringIteratorPrototypeNext ? m_string : newMatch(step)));
    default:
        return false;
    }
}

bool Flow::callPromiseBuiltin(BuiltinID id, const Call& call)
{
    Step step = call.step;
    Node first = call.argument(0);
    auto newPromise = [&] {
        if (builtins.at(id).holder == Builtins::Promise)
            whenFilled(select(step, call.thisValue, [](auto& data) { return data.builtin != Builtins::Promise; }), [=, this] { callUnknown(call, worldOf(step)); });
        Node promise = newInstance(step, BuiltinClasses::Promise);
        mayPrintLater(step, load(step, promise, Slot::Reason, AccessKind::Hold));
        if (id != Builtins::PromiseWithResolvers)
            flow(promise, call.result);
        return promise;
    };
    auto newResolver = [&](ObjectKind kind, Node promise) {
        Node function = born(step, allocate(step, kind, Builtins::FunctionPrototype));
        initialize(step, function, Slot::Target, promise);
        return function;
    };
    // The step does not keep apart what is thrown inside it.
    auto rejectOnThrow = [&](Node promise) { reject(step, promise, at(step).thrown); };

    switch (m_positionsOfBuiltins[id.index()]) {
    case Builtins::Promise.position(): {
        Node promise = newPromise();
        this->call(step, first, { }, { newResolver(ObjectKind::ResolveFunction, promise), newResolver(ObjectKind::RejectFunction, promise) });
        rejectOnThrow(promise);
        return true;
    }
    case Builtins::PromiseWithResolvers.position(): {
        Node promise = newPromise();
        Node record = newPlain(step);
        initialize(step, record, keyNamed("promise"_s), promise);
        initialize(step, record, keyOf(BuiltinNames::resolve), newResolver(ObjectKind::ResolveFunction, promise));
        initialize(step, record, keyOf(BuiltinNames::reject), newResolver(ObjectKind::RejectFunction, promise));
        // Whoever rejects it, that is reported on this thread.
        reportUncaught(step, { });
        flow(record, call.result);
        return true;
    }
    case Builtins::PromiseResolve.position():
        flow(select(step, first, [](auto& data) { return data.is(BuiltinClasses::Promise) || data.kind == ObjectKind::Unknown; }), call.result);
        resolve(step, newPromise(), first);
        return true;
    case Builtins::PromiseReject.position():
        reject(step, newPromise(), first);
        return true;
    case Builtins::PromiseTry.position(): {
        Node promise = newPromise();
        Node result = this->call(first, newCall(step, { }, { }, argumentsFrom(call, 1)));
        flow(select(step, result, [](auto& data) { return data.is(BuiltinClasses::Promise) || data.kind == ObjectKind::Unknown; }), call.result);
        resolve(step, promise, result);
        rejectOnThrow(promise);
        return true;
    }
    case Builtins::PromiseAll.position():
    case Builtins::PromiseAllSettled.position():
    case Builtins::PromiseAny.position():
    case Builtins::PromiseRace.position(): {
        Node promise = newPromise();
        rejectOnThrow(promise);
        whenFilled(select(step, get(step, call.thisValue, BuiltinNames::resolve), [](auto& data) { return data.builtin != Builtins::PromiseResolve; }), [=, this] { callUnknown(call, worldOf(step)); });
        Step job = jobOf(step);
        Node others = newNode(step);
        Node inputs = thenablesIn(step, iterate(step, first), others);
        react(step, inputs, job);
        promise = keepFor(job, promise);
        inputs = keepFor(job, inputs);
        Node values = keepFor(job, join(job, { stale(others), load(job, inputs, Slot::Value) }));
        Node reasons = keepFor(job, load(job, inputs, Slot::Reason));
        if (id == Builtins::PromiseAllSettled) {
            Node record = newPlain(job);
            initialize(job, record, Key::anyText(), m_string);
            initialize(job, record, keyOf(BuiltinNames::value), values);
            initialize(job, record, keyNamed("reason"_s), std::exchange(reasons, { }));
            values = record;
        } else if (id == Builtins::PromiseAny) {
            Node error = newInstance(job, BuiltinClasses::AggregateError);
            initialize(job, error, keyOf(BuiltinNames::errors), newArray(job, reasons));
            reasons = error;
        }
        resolve(job, promise, id == Builtins::PromiseAll || id == Builtins::PromiseAllSettled ? newArray(job, values) : values);
        reject(job, promise, reasons);
        return true;
    }
    case Builtins::PromisePrototypeCatch.position():
    case Builtins::PromisePrototypeFinally.position():
    case Builtins::PromisePrototypeThen.position(): {
        callUnknownUnlessPristine(call, BuiltinClasses::Promise);
        Step job = jobOf(step);
        react(step, call.thisValue, job);
        Node source = keepFor(job, call.thisValue);
        Node promise = keepFor(job, newPromise());
        Node results = newNode(job);
        auto handle = [&](Node handler, Slot slot, Node unhandled) {
            Node settled = load(job, source, slot);
            flow(this->call(job, keepFor(job, handler), { }, { settled }), results);
            if (!handler || !at(handler).isNeverNullish || id == Builtins::PromisePrototypeFinally)
                flow(settled, unhandled);
            else
                whenFilled(select(step, handler, [](auto& data) { return !data.isFunction(); }), [=, this] { flow(settled, unhandled); });
        };
        handle(id == Builtins::PromisePrototypeCatch ? Node() : first, Slot::Value, results);
        handle(id == Builtins::PromisePrototypeThen ? call.argument(1) : first, Slot::Reason, at(job).thrown);
        resolve(job, promise, results);
        // It passes the value on in the job that waits for a promise from the handler, and asks it for `then` there.
        if (id == Builtins::PromisePrototypeFinally) {
            Step later = jobOf(job);
            thenablesIn(later, keepFor(later, load(job, source, Slot::Value)), newNode(later));
        }
        reject(job, promise, at(job).thrown);
        return true;
    }
    default:
        return false;
    }
}

// The front end writes `Thread.current` as `threadBehindStandIn(Thread.current)`.
bool Flow::seesThroughStandIn(Step step)
{
    FunctionID function = at(step).isOperation ? at(at(step).activation).function : FunctionID();
    const BodyIndex* body = function ? facts.bodies().find(function) : nullptr;
    auto is = [&](ValueID id, Opcode opcode) { return id && id.index() < body->numberOfValues() && !body->isParameter(id) && body->opcodeOf(id) == opcode; };
    ValueID read(at(step).position);
    if (!body || !is(read, Opcode::PropGet) || !is(body->onlyUsingValue(read), Opcode::Call))
        return false;
    ValueID callee = body->value(body->onlyUsingValue(read)).calleeOperand();
    return is(callee, Opcode::Builtin) && body->value(callee).builtin() == Builtins::PrivateGlobalsThreadBehindStandIn;
}

bool Flow::callThreadBuiltin(BuiltinID id, BuiltinCallMode mode, const Call& call)
{
    Step step = call.step;
    Node self = call.thisValue;
    Node first = call.argument(0);
    auto answer = [&](Node result) {
        flow(result, call.result);
        return true;
    };

    switch (m_positionsOfBuiltins[id.index()]) {
    case Builtins::Thread.position(): {
        if (!call.newTarget)
            return true;
        Node thread = newInstance(step, BuiltinClasses::Thread);
        Object outcome = allocate(step, ObjectKind::Outcome);
        initialize(step, thread, Slot::Target, born(step, outcome));
        Step job = jobOf(step, EdgeKind::Spawn);
        flow(keepFor(job, thread), m_threads);
        m_entriesOfThreads.append(newUnboundedNode());
        flow(first, m_entriesOfThreads.last());
        // These starts are rare enough to afford that any climb from the Unknown object may find Thread.
        flow(select(step, first, [](auto& data) { return data.kind == ObjectKind::BoundFunction || data.kind == ObjectKind::Builtin; }), m_leaksWayToThreads);
        // Unknown code may have bound the function.
        Call entry = newCall(job, step == unknownStep ? keepFor(job, m_unknown) : Node(), { }, keepFor(job, call.rest));
        for (size_t i = 1; i < call.arguments.size(); ++i)
            entry.arguments.append(keepFor(job, call.arguments[i]));
        // These are not accesses. Nobody sees the outcome before the thread has ended.
        Node result = stale(this->call(keepFor(job, first), entry));
        flow(result, willStoreIn(outcome, Slot::Value));
        flow(at(job).thrown, willStoreIn(outcome, Slot::Reason));
        // JSThread::keepPromiseForJoiner() adds a reaction to a promise that is returned, and join() changes its flags.
        touch(job, select(job, result, [](auto& data) { return data.is(BuiltinClasses::Promise) || data.kind == ObjectKind::Unknown; }), AccessKind::Write);
        // The listeners get it on the main thread. If this thread has jobs left by then, those count as running unknown code.
        handToListeners(Side::Thread, at(job).thrown);
        flow(m_hasListeners, m_runsLocalCode);
        // Without one the main thread prints it, while those jobs may run.
        Node promise = select(job, result, [](auto& data) { return data.is(BuiltinClasses::Promise); });
        Node failure = join(job, { at(job).thrown, load(job, promise, Slot::Reason, AccessKind::Hold) });
        // One object stands for all errors of the engine, in every catch block. It is left out if it can be, or all of those would be shared.
        Node ofEngine = m_errorsOfEngine[static_cast<size_t>(Side::Thread)];
        // So is the Local object, for the errors of the library. What callbacks throw comes back in its place, as do errors that it was given.
        // ThreadScheduler::willPrintFatalError() protects whatever else it leads to.
        whenFilled(select({ }, failure, [this](auto& data) { return &data == &at(localObject); }), [=, this] {
            flow(at(localStep).thrown, failure);
            flow(select({ }, m_local, [](auto& data) { return data.isError; }), failure);
        });
        Node ofProgram = newNode(job);
        watch(failure, [=, this](Object object) {
            // Every `using` may make one of these around an error of the library.
            if (tellsLibraryApart() && at(object).is(BuiltinClasses::SuppressedError))
                watch(storedKeysOf(object), [=, this](Object place) { flow(places[place.index()].stored, failure); });
            else if (object != objectsOf(ofEngine)[0] && object != localObject)
                add(ofProgram, object);
        });
        whenFilled(m_threadsChangeErrorsOfEngine, [=, this] { flow(ofEngine, ofProgram); });
        failuresOfThreads.append({ job, ofProgram });
        mayPrintLater(unknownStep, failure);
        return answer(thread);
    }
    case Builtins::ThreadCurrent.position():
        // What an addon finds is likely to be compared with it.
        if (!seesThroughStandIn(step) || !facts.loadsOfMachineCode().empty())
            raise(m_showsCurrentThread);
        return answer(sideOf(step) == Side::Main ? join(step, { m_threads, m_mainThread }) : m_threads);
    case Builtins::ThreadRestrict.position():
        touch(step, first, AccessKind::Reshape);
        restricted.append(first);
        return answer(first);
    case Builtins::ThreadPrototypeId.position():
    case Builtins::ConditionPrototypeNotify.position():
    case Builtins::ConditionPrototypeNotifyAll.position():
    case Builtins::ConditionPrototypeWait.position():
        return answer(m_number);
    case Builtins::ThreadPrototypeJoin.position(): {
        Node outcome = load(step, self, Slot::Target, AccessKind::Hold);
        joinedOutcomes.append(outcome);
        flow(load(step, outcome, Slot::Reason, AccessKind::Hold), at(step).thrown);
        return answer(load(step, outcome, Slot::Value, AccessKind::Hold));
    }
    case Builtins::ThreadPrototypeAsyncJoin.position(): {
        Step job = jobOf(step);
        // If the thread has finished, its result is asked for `then` at once.
        addEdge(step, at(job).activation, EdgeKind::Call);
        Node promise = keepFor(job, newInstance(step, BuiltinClasses::Promise));
        Node outcome = load(job, keepFor(job, self), Slot::Target, AccessKind::Hold);
        // It is settled on this thread, whichever settles a promise that the function has returned.
        Node values = newNode(job);
        Node adopted = thenablesIn(job, load(job, outcome, Slot::Value, AccessKind::Hold), values);
        touch(job, adopted, AccessKind::Write);
        store(job, promise, Slot::Value, join(job, { values, adoptValuesOf(job, adopted) }));
        reject(job, promise, join(job, { load(job, outcome, Slot::Reason, AccessKind::Hold), load(job, adopted, Slot::Reason) }));
        return answer(promise);
    }
    case Builtins::Condition.position():
    case Builtins::Lock.position():
    case Builtins::ThreadLocal.position():
        return answer(newInstance(step, builtins.at(id).instanceClass));
    case Builtins::LockPrototypeHold.position():
        return answer(this->call(step, first, { }, { }));
    case Builtins::LockPrototypeAsyncHold.position():
    case Builtins::ConditionPrototypeAsyncWait.position(): {
        Step job = jobOf(step);
        Node promise = keepFor(job, newInstance(step, BuiltinClasses::Promise));
        // A function that does nothing to the program's objects.
        Node release = born(job, allocate(job, ObjectKind::BoundFunction, Builtins::FunctionPrototype));
        resolve(job, promise, join(job, { release, this->call(job, keepFor(job, first), { }, { }) }));
        reject(job, promise, at(job).thrown);
        return answer(promise);
    }
    case Builtins::ThreadLocalPrototypeValue.position():
        if (mode == BuiltinCallMode::Get)
            return answer(stale(load(step, self, Slot::PerThreadValue)));
        store(step, self, Slot::PerThreadValue, first);
        return true;

    case Builtins::AtomicsAdd.position():
    case Builtins::AtomicsAnd.position():
    case Builtins::AtomicsCompareExchange.position():
    case Builtins::AtomicsExchange.position():
    case Builtins::AtomicsLoad.position():
    case Builtins::AtomicsNotify.position():
    case Builtins::AtomicsOr.position():
    case Builtins::AtomicsStore.position():
    case Builtins::AtomicsSub.position():
    case Builtins::AtomicsWait.position():
    case Builtins::AtomicsWaitAsync.position():
    case Builtins::AtomicsXor.position(): {
        bool stores = id == Builtins::AtomicsCompareExchange || id == Builtins::AtomicsExchange || id == Builtins::AtomicsStore;
        bool waits = id == Builtins::AtomicsWait || id == Builtins::AtomicsWaitAsync;
        bool writes = !waits && id != Builtins::AtomicsLoad && id != Builtins::AtomicsNotify;
        Node operands = argumentsFrom(call, 2);
        Node stored = stores ? call.argument(id == Builtins::AtomicsCompareExchange ? 3 : 2) : m_number;
        if (stores)
            whenFilled(select(step, first, [](auto& data) { return data.isView || data.kind == ObjectKind::Unknown; }), [=, this] { convert(step, operands); });
        else
            convert(step, operands);
        operandsOfAtomics.append({ step, first });
        // The table has some data properties of the host's as accessors, which load() passes over.
        Node ofHost = select(step, first, [](auto& data) { return data.hasMembersOfHost(); });
        forEachKey(step, call.argument(1), [=, this](Key key) {
            Node old = load(step, first, key);
            whenFilled(ofHost, [=, this] { flow(get(step, ofHost, key, Depth::Own), old); });
            if (stores || id == Builtins::AtomicsLoad)
                flow(old, call.result);
            if (stores ? id != Builtins::AtomicsStore : id == Builtins::AtomicsLoad) {
                willReadByName(first, key, call.result);
                willTakeByName(first, key);
            }
            if (writes)
                store(step, first, key, stored);
        });
        if (id != Builtins::AtomicsWaitAsync)
            return answer(waits ? m_string : join(step, { m_number, stored }));
        Step job = jobOf(step);
        Node promise = keepFor(job, newInstance(step, BuiltinClasses::Promise));
        resolve(job, promise, m_string);
        Node record = newPlain(step);
        initialize(step, record, Key::anyText(), join(step, { m_number, m_string }));
        initialize(step, record, keyOf(BuiltinNames::value), promise);
        return answer(record);
    }
    default:
        return false;
    }
}

} } } } // namespace JSC::AOT::Typed::SharingAnalysis

#endif // ENABLE(AOT)
