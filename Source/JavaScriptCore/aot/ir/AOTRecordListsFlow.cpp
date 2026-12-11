/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTRecordListsFlow.h"

#if ENABLE(AOT)

#include "AOTBuiltinTable.h"
#include "AOTOpcodeSets.h"
#include "AOTRecordList.h"
#include "AOTSchemaBodyWalkers.h"

namespace JSC { namespace AOT { namespace Typed {

static constexpr unsigned maxRecordsInLiteralOfList = 16;

RecordListFlow::RecordListFlow(const Program& program, const BodyIndexTable& bodies)
    : m_program(program)
    , m_bodies(bodies)
    , m_arrayFromLength(program.builtins().builtinFromToken("CompilerHelpersArrayFromLength"_s))
    , m_functions(program.functions.size())
    , m_nodes(numberOfConstants, [](size_t node) { return Node { .primitives = static_cast<uint8_t>(~node) }; })
    , m_uses(1)
    , m_groups(1)
{
    m_nodesOfVariables.fill(0, program.variables.size());
    m_firstNodesOfEnvironments.fill(0, program.layouts.size());
}

auto RecordListFlow::newNode() -> NodeID
{
    m_nodes.append(Node { });
    return m_nodes.size() - 1;
}

auto RecordListFlow::newGroup(Kind kind, OptionSet<Trait> traits) -> GroupID
{
    GroupID id = m_groups.size();
    Group group;
    group.kind = kind;
    group.traits = traits;
    group.parent = id;
    group.self = newNode();
    m_nodes[group.self].group = id;
    m_groups.append(WTF::move(group));
    return id;
}

auto RecordListFlow::find(GroupID id) -> GroupID
{
    while (m_groups[id].parent != id)
        id = m_groups[id].parent = m_groups[m_groups[id].parent].parent;
    return id;
}

auto RecordListFlow::memberOf(GroupID id, PropertyKeyID key) -> NodeID
{
    id = find(id);
    if (at(id).has(Trait::HasEscaped))
        return unknownNode;
    return m_members.ensure(static_cast<uint64_t>(id) << 32 | key.bits(), [&] {
        NodeID node = newNode();
        m_nodes[node].needsWholeObject = at(id).kind != Kind::Array;
        at(id).members.append({ key, node });
        return node;
    }).iterator->value;
}

auto RecordListFlow::variableNode(VariableID id) -> NodeID
{
    if (NodeID node = m_nodesOfVariables[id.index()])
        return node;
    NodeID node = m_nodesOfVariables[id.index()] = newNode();
    m_nodes[node].needsWholeObject = m_nodes[node].isOutsideFrames = true;
    const Variable& variable = m_program.at(id);
    const Module& module = m_program.at(variable.module);
    bool isPlain = !variable.owner && variable.flags.containsOnly(VariableFlags::IsImmutable) && module.body && isFollowed(module.body) && !module.runtimeModule;
    add(node, isPlain ? undefined : unknown);
    if (variable.function)
        flow(closureOf(variable.function), node);
    return node;
}

auto RecordListFlow::environmentNode(LayoutID layout, uint32_t field) -> NodeID
{
    NodeID& first = m_firstNodesOfEnvironments[layout.index()];
    if (!first) {
        first = m_nodes.size();
        for (size_t count = m_program.at(layout).fields.size(); count--;)
            m_nodes.append(Node { .primitives = undefined, .needsWholeObject = true, .isOutsideFrames = true });
    }
    return first + field;
}

auto RecordListFlow::closureOf(FunctionID id) -> NodeID
{
    m_functions[id.index()].isNamed = true;
    return isFollowed(id) ? m_groups[m_functions[id.index()].closure].self : unknownNode;
}

auto RecordListFlow::instanceOf(LayoutID id) -> GroupID
{
    const Layout& layout = m_program.at(id);
    FunctionID constructor = layout.constructor;
    bool isPlainClass = layout.kind == LayoutKind::Instance && !layout.base && !layout.computedKeyCount && !layout.has(LayoutFlags::HasHeritage) && !layout.has(LayoutFlags::IsConstructorFunction);
    return isPlainClass && constructor ? m_functions[constructor.index()].instance : 0;
}

void RecordListFlow::add(NodeID id, uint8_t primitives, GroupID group)
{
    Node& node = m_nodes[id];
    if (group && (node.primitives & unknown))
        return add(m_groups[group].self, unknown);
    if (group && node.group && find(group) != find(node.group))
        m_pendingUnions.append({ group, node.group });
    primitives = primitives & unknown ? UINT8_MAX : primitives | node.primitives;
    if (primitives == node.primitives && (node.group || !group))
        return;
    node.primitives = primitives;
    if (!node.group)
        node.group = group;
    if (!node.isPending)
        m_pendingNodes.append(id);
    node.isPending = true;
}

void RecordListFlow::pass(NodeID from, Use use)
{
    uint8_t primitives = m_nodes[from].primitives;
    switch (use.kind) {
    case Use::Kind::Copy:
        return add(use.target, primitives, m_nodes[from].group);
    case Use::Kind::Sum:
        return add(use.target, number | (primitives & (bigInt | name)));
    case Use::Kind::Arithmetic:
        return add(use.target, number | (primitives & bigInt));
    case Use::Kind::Site:
        return evaluate(m_sites[use.target]);
    }
}

void RecordListFlow::flow(NodeID from, NodeID to, Use::Kind kind)
{
    if (m_nodes[to].primitives & unknown)
        return escape(from);
    Use use { kind, to, m_nodes[from].firstUse };
    if (from >= numberOfConstants) {
        m_nodes[from].firstUse = m_uses.size();
        m_uses.append(use);
    }
    pass(from, use);
}

void RecordListFlow::escape(NodeID node)
{
    m_nodes[node].escapes = true;
    if (GroupID group = m_nodes[node].group)
        add(m_groups[group].self, unknown);
}

void RecordListFlow::unite(GroupID kept, GroupID other)
{
    kept = find(kept);
    other = find(other);
    if (kept == other)
        return;
    if (at(kept).kind != at(other).kind || at(kept).function || (at(kept).traits | at(other).traits).contains(Trait::HasEscaped)) {
        escape(at(kept).self);
        escape(at(other).self);
        return;
    }
    if (at(kept).members.size() < at(other).members.size())
        std::swap(kept, other);
    Group merged = WTF::move(at(other));
    m_groups[other].parent = kept;
    at(kept).traits.add(merged.traits);
    at(kept).numberOfKeysAtBirth = std::min(at(kept).numberOfKeysAtBirth, merged.numberOfKeysAtBirth);
    auto join = [&](NodeID one, NodeID another) {
        flow(one, another);
        flow(another, one);
    };
    join(at(kept).self, merged.self);
    for (auto [key, node] : merged.members)
        join(memberOf(kept, key), node);
}

void RecordListFlow::didEscape(GroupID id)
{
    Group& group = at(id);
    if (group.has(Trait::HasEscaped))
        return;
    group.traits.add(Trait::HasEscaped);
    add(group.self, unknown);
    for (const Member& member : group.members)
        add(member.node, unknown);
    if (!group.function)
        return;
    // A class and its instances lead to each other.
    const FollowedFunction& followed = m_functions[group.function.index()];
    escape(m_groups[followed.closure].self);
    escape(m_groups[followed.instance].self);
    escape(followed.result);
    const Function& function = m_program.at(group.function);
    for (unsigned parameter = function.captures.size(); parameter < function.numberOfEntryParameters(); ++parameter)
        add(parameterOf(group.function, parameter), unknown);
}

void RecordListFlow::solve()
{
    while (!m_pendingNodes.isEmpty() || !m_pendingUnions.isEmpty()) {
        if (m_pendingNodes.isEmpty()) {
            auto [one, other] = m_pendingUnions.takeLast();
            unite(one, other);
            continue;
        }
        NodeID id = m_pendingNodes.takeLast();
        m_nodes[id].isPending = false;
        Node node = m_nodes[id];
        if (node.group && (node.escapes || (node.primitives & unknown)))
            didEscape(node.group);
        for (uint32_t use = node.firstUse; use; use = m_uses[use].next)
            pass(id, m_uses[use]);
    }
}

// The modules that push what may be a record, and those nearest to them by imports. A large program pays for a small part of itself.
BitVector RecordListFlow::chooseModules() const
{
    static constexpr size_t leastBudget = 32768;
    static constexpr size_t valuesPerValueFollowed = 16;
    struct Survey {
        size_t size { 0 };
        bool pushes { false };
        bool isHot { false };
        Vector<ModuleID> neighbors;
    };
    Vector<Survey> surveys(m_program.modules.size());
    PropertyKeyID push = m_program.keyOf(BuiltinNames::push);
    PropertyKeyID pop = m_program.keyOf(BuiltinNames::pop);
    size_t total = 0;
    for (const Function& function : m_program.functions) {
        if (function.hasBody() && !m_program.at(function.module).flags.contains(ModuleFlags::IsLibrary)) {
            surveys[function.module.index()].size += function.body.numberOfValues();
            total += function.body.numberOfValues();
        }
    }
    size_t budget = std::max(leastBudget, total / valuesPerValueFollowed);

    for (uint32_t function = 0; push && function < m_program.functions.size(); ++function) {
        const BodyIndex* index = m_bodies.find(FunctionID(function));
        if (!index || !index->opcodes().contains(Opcode::Call) || (total > budget && !index->numberOfLoops()))
            continue;
        Survey& survey = surveys[m_program.functions[function].module.index()];
        for (uint32_t number = survey.size && survey.size <= budget ? index->numberOfValues() : 0; number--;) {
            if (index->opcodeOf(ValueID(number)) != Opcode::Call)
                continue;
            auto call = index->value(ValueID(number)).as<Opcode::Call>();
            survey.isHot |= pop && call.calleeKey() == pop;
            if (call.calleeKey() != push || call.argumentsOperands().empty())
                continue;
            ValueID pushed = index->stripCasts(call.argumentsOperands()[0]);
            if (index->opcodeOf(pushed) == Opcode::FinishObject)
                pushed = index->value(pushed).operand(0);
            if (index->opcodeOf(pushed) == Opcode::NewObject && index->value(pushed).numberOfVariadicOperands() > RecordList::maxFields)
                continue;
            survey.pushes = true;
            LoopID loop = index->loopOf(index->blockOf(ValueID(number)));
            survey.isHot |= loop && (index->opcodeOf(pushed) == Opcode::NewObject || index->loop(loop).parent);
        }
    }

    Vector<ModuleID> nearest;
    for (uint32_t module = 0; module < surveys.size(); ++module) {
        if (surveys[module].pushes && (surveys[module].isHot || total <= budget))
            nearest.append(ModuleID(module));
    }
    for (uint32_t module = 0; !nearest.isEmpty() && module < surveys.size(); ++module) {
        for (const ModuleRequest& request : m_program.modules[module].requests) {
            if (!request.target)
                continue;
            surveys[module].neighbors.append(request.target);
            surveys[request.target.index()].neighbors.append(ModuleID(module));
        }
    }
    BitVector chosen;
    for (size_t next = 0; next < nearest.size(); ++next) {
        const Survey& survey = surveys[nearest[next].index()];
        if (!survey.size || survey.size > budget || chosen.set(nearest[next].index()))
            continue;
        budget -= survey.size;
        nearest.appendVector(survey.neighbors);
    }
    return chosen;
}

void RecordListFlow::exposeFunction(FunctionID id)
{
    if (!id || !isFollowed(id))
        return;
    escape(closureOf(id));
    for (unsigned capture = 0; capture < m_program.at(id).captures.size(); ++capture)
        add(parameterOf(id, capture), unknown);
}

void RecordListFlow::exposeWhatIsNamedBy(FunctionID unfollowed)
{
    static constexpr OpcodeSet ofVariables { Opcode::GetModuleVariable, Opcode::PutModuleVariable };
    static constexpr OpcodeSet ofEnvironments { Opcode::GetEnvironmentField, Opcode::PutEnvironmentField };
    static constexpr OpcodeSet naming = ofVariables | ofEnvironments | opcodesWhere([](Opcode opcode) { return !!PayloadWord::function(opcode); });
    const BodyIndex& index = m_bodies.at(unfollowed);
    for (uint32_t number = index.holdsAnyOf(naming) ? index.numberOfValues() : 0; number--;) {
        if (!naming.contains(index.opcodeOf(ValueID(number))))
            continue;
        BodyValue value = index.value(ValueID(number));
        if (ofVariables.contains(value.opcode()))
            add(variableNode(value.variable()), unknown);
        else if (ofEnvironments.contains(value.opcode()))
            add(environmentNode(value.layout(), value.field()), unknown);
        else
            exposeFunction(value.function());
    }
}

void RecordListFlow::exposeBindings()
{
    auto expose = [&](VariableID variable) {
        if (variable)
            add(variableNode(variable), unknown);
    };
    for (const Module& module : m_program.modules) {
        expose(module.exportsVariable);
        for (const ModuleExport& entry : module.exports)
            expose(entry.variable);
        for (const SyntheticExport& entry : module.syntheticExports)
            expose(entry.variable);
    }
    for (FieldReference field : m_program.exportedFields())
        add(environmentNode(field.layout, field.field), unknown);
    for (const EvalScope& scope : m_program.evalScopes) {
        for (const EvalBinding& binding : scope.bindings) {
            expose(binding.variable);
            if (!binding.layout || !m_program.at(binding.layout).isEnvironment())
                continue;
            for (uint32_t field = 0; field < m_program.at(binding.layout).fields.size(); ++field)
                add(environmentNode(binding.layout, field), unknown);
        }
    }
    for (uint32_t index = 0; index < m_program.variables.size(); ++index) {
        if (FunctionID function = m_program.variables[index].function; function && isFollowed(function))
            variableNode(VariableID(index));
    }
}

ValueID RecordListFlow::methodReadOf(const BodyIndex& index, const BodyValue& call)
{
    if (call.opcode() != Opcode::Call || !call.thisValueOperand())
        return { };
    ValueID read = call.calleeOperand();
    if (index.opcodeOf(read) != Opcode::PropGet || index.onlyUsingValue(read) != call.id() || std::ranges::contains(call.argumentsOperands(), read))
        return { };
    return index.value(read).objectOperand() == call.thisValueOperand() ? read : ValueID();
}

ValueID RecordListFlow::literalTakenApartBy(const BodyIndex& index, ValueID iterator)
{
    if (index.opcodeOf(iterator) != Opcode::IteratorOpen)
        return { };
    auto open = index.value(iterator).as<Opcode::IteratorOpen>();
    ValueID literal = open.iterableOperand();
    if (!open.isDestructuring() || open.hasRest() || index.opcodeOf(literal) != Opcode::NewArray || index.onlyUsingValue(literal) != iterator)
        return { };
    auto array = index.value(literal).as<Opcode::NewArray>();
    return array.holes().empty() && open.elementCount() == array.elementsOperands().size() ? literal : ValueID();
}

bool RecordListFlow::isCountedLoop(const BodyIndex& index, const BodyValue& step) const
{
    ValueID open = step.iteratorOperand();
    BlockID head = index.blockOf(step.id());
    if (index.hasIrreducibleFlow() || !index.isLoopHead(head) || index.isEnteredByHandlerEdge(head) || index.value(open).as<Opcode::IteratorOpen>().isDestructuring())
        return false;
    LoopID loop = index.loopOf(head);
    BodyTerminator end = index.terminator(head);
    if (index.loop(loop).parent != index.loopOf(index.blockOf(open)) || end.kind() != TerminatorKind::Branch)
        return false;
    ValueID isDone = end.as<TerminatorKind::Branch>().conditionOperand();
    for (uint32_t value = step.id().index() + 1; value < index.block(head).endOfValues().index(); ++value) {
        if (index.opcodeOf(ValueID(value)) != Opcode::ResultAt || index.value(ValueID(value)).operand(0) != step.id())
            return false;
    }
    if (isDone.index() <= step.id().index() || index.value(isDone).index() != static_cast<uint32_t>(IteratorResumeResult::Done))
        return false;
    BodyTarget exit = end.targets()[0];
    BodyTarget turn = end.targets()[1];
    return !index.isInLoop(exit.block(), loop) && exit.proofs().empty() && !turn.numberOfIncomingValues() && index.numberOfIncomingEdges(turn.block()) == 1;
}

auto RecordListFlow::followOpaque(FunctionID function, const BodyValue& value) -> NodeID
{
    value.forEachOperand([&](ValueID operand, uint32_t) { escape(nodeOf(function, operand)); });
    return unknownNode;
}

auto RecordListFlow::addSite(FunctionID function, const BodyValue& value, std::initializer_list<ValueID> watched) -> NodeID
{
    if (m_nodes[nodeOf(function, *watched.begin())].primitives & unknown)
        return followOpaque(function, value);
    for (ValueID operand : watched) {
        if (NodeID node = operand ? nodeOf(function, operand) : unknownNode; node >= numberOfConstants) {
            m_uses.append({ Use::Kind::Site, static_cast<uint32_t>(m_sites.size()), m_nodes[node].firstUse });
            m_nodes[node].firstUse = m_uses.size() - 1;
        }
    }
    m_sites.append({ function, value.id() });
    return newNode();
}

static bool isSmallDataForRecordLists(const DataNode& node, unsigned& budget)
{
    if (!budget--)
        return false;
    if (auto* array = std::get_if<DataNode::Array>(&node.cases))
        return std::ranges::all_of(array->elements, [&](const DataNode& element) { return isSmallDataForRecordLists(element, budget); });
    if (auto* object = std::get_if<DataNode::Object>(&node.cases))
        return object->layout && std::ranges::all_of(object->members, [&](const DataMember& member) { return isSmallDataForRecordLists(member.value, budget); });
    return !std::holds_alternative<DataNode::Hole>(node.cases) && !std::holds_alternative<DataNode::BigInt>(node.cases);
}

auto RecordListFlow::followData(const DataNode& node) -> NodeID
{
    if (auto* array = std::get_if<DataNode::Array>(&node.cases)) {
        GroupID group = newGroup(Kind::Array, array->elements.size() > maxRecordsInLiteralOfList ? Trait::StaysAsWritten : OptionSet<Trait>());
        for (const DataNode& element : array->elements) {
            NodeID held = followData(element);
            flow(held, memberOf(group, { }));
        }
        return at(group).self;
    }
    if (auto* object = std::get_if<DataNode::Object>(&node.cases)) {
        GroupID group = newGroup(Kind::Literal);
        bool fitsLayout = m_program.at(object->layout).kind == LayoutKind::Record;
        for (const DataMember& member : object->members) {
            NodeID held = followData(member.value);
            flow(held, memberOf(group, member.key));
            fitsLayout &= !!m_program.at(object->layout).findField(member.key);
        }
        at(group).layout = object->layout;
        at(group).numberOfKeysAtBirth = at(group).members.size();
        if (!fitsLayout || at(group).members.size() != object->members.size())
            at(group).layout = { };
        return at(group).self;
    }
    return constant(WTF::switchOn(node.cases,
        [](const DataNode::Undefined&) { return undefined; },
        [](const DataNode::Null&) { return null; },
        [](const DataNode::Boolean&) { return boolean; },
        [](const DataNode::Number&) { return number; },
        [](const auto&) { return name; }));
}

static bool looksWiderThanInt32ForRecordLists(const BodyIndex& index, ValueID id, unsigned depth = 3)
{
    static constexpr OpcodeSet sums { Opcode::Add, Opcode::Sub, Opcode::Mul };
    BodyValue value = index.value(index.stripCasts(id));
    if (depth && sums.contains(value.opcode()))
        return looksWiderThanInt32ForRecordLists(index, value.operand(0), depth - 1) || looksWiderThanInt32ForRecordLists(index, value.operand(1), depth - 1);
    return value.opcode() == Opcode::Double || value.opcode() == Opcode::Div || (value.opcode() == Opcode::Integer && !isInBounds<int32_t>(value.integer()));
}

auto RecordListFlow::followAllocation(FunctionID function, const BodyValue& value) -> NodeID
{
    auto made = value.as<Opcode::NewObject>();
    const Layout& layout = m_program.at(made.layout());
    if (layout.isEnvironment()) {
        for (size_t place = 0; place < made.fields().size(); ++place)
            flow(nodeOf(function, made.valuesOperands()[place]), environmentNode(made.layout(), made.fields()[place]));
        return unknownNode;
    }
    bool hasKeys = std::ranges::all_of(made.fields(), [&](uint32_t field) { return layout.fields[field].key && layout.fields[field].form.isEmpty(); });
    GroupID group = instanceOf(made.layout());
    if (group && (!hasKeys || layout.constructor != function))
        escape(at(group).self);
    if (!group && layout.kind == LayoutKind::Record && !made.prototypeOperand() && !layout.has(LayoutFlags::IsOfCreatedObject))
        group = newGroup(Kind::Literal);
    if (!group || !hasKeys)
        return followOpaque(function, value);
    for (size_t place = 0; place < made.fields().size(); ++place)
        flow(nodeOf(function, made.valuesOperands()[place]), memberOf(group, layout.fields[made.fields()[place]].key));
    if (std::ranges::any_of(made.valuesOperands(), [&](ValueID field) { return looksWiderThanInt32ForRecordLists(m_bodies.at(function), field); }))
        at(group).traits.add(Trait::IsCheaperAsObject);
    at(group).layout = made.layout();
    at(group).numberOfKeysAtBirth = at(group).members.size();
    return at(group).self;
}

auto RecordListFlow::followCallOfBuiltin(FunctionID function, const BodyValue& call, BuiltinID builtin) -> NodeID
{
    const BuiltinTable& table = m_program.builtins();
    builtin = table.canonicalID(builtin);
    std::span<const ValueID> arguments = call.argumentsOperands();
    auto isAnyOf = [&](std::initializer_list<BuiltinID> builtins) { return std::ranges::contains(builtins, builtin); };
    if (call.opcode() == Opcode::Call) {
        if (builtin == m_arrayFromLength && arguments.size() == 2) {
            GroupID array = newGroup(Kind::Array, Trait::StaysAsWritten);
            escape(nodeOf(function, arguments[0]));
            if (callBack(function, arguments[1], { constant(undefined), constant(number) }, memberOf(array, { })))
                return at(array).self;
        }
        followOpaque(function, call);
        if (m_program.isUnlocked(builtin))
            return unknownNode;
        if (table.at(builtin).holder == Builtins::Math || isAnyOf({ Builtins::Number, table.canonicalID(Builtins::ParseInt) }))
            return constant(number);
        bool addsNumber = isAnyOf({ Builtins::AtomicsAdd, Builtins::AtomicsSub }) && arguments.size() == 3 && nodeOf(function, arguments[2]) == constant(number);
        return addsNumber ? constant(number) : unknownNode;
    }

    followOpaque(function, call);
    if (call.as<Opcode::Construct>().newTargetOperand())
        return unknownNode;
    if (builtin == Builtins::Map && arguments.empty())
        return at(newGroup(Kind::Map)).self;
    if (builtin == Builtins::Array && arguments.size() == 1) {
        GroupID array = newGroup(Kind::Array, Trait::StaysAsWritten);
        add(memberOf(array, { }), undefined);
        addSite(function, call, { arguments[0] });
        return m_nodes[nodeOf(function, arguments[0])].primitives & unknown ? unknownNode : at(array).self;
    }
    if (!isAnyOf({ Builtins::Int8Array, Builtins::Uint8Array, Builtins::Int16Array, Builtins::Uint16Array, Builtins::Int32Array, Builtins::Uint32Array, Builtins::Float32Array, Builtins::Float64Array }))
        return unknownNode;
    GroupID view = newGroup(Kind::View);
    add(memberOf(view, { }), number);
    return at(view).self;
}

auto RecordListFlow::followOperation(FunctionID function, const BodyValue& value) -> NodeID
{
    const BodyIndex& index = m_bodies.at(function);
    auto operand = [&](unsigned operandIndex) { return nodeOf(function, value.operand(operandIndex)); };
    auto computed = [&](Use::Kind kind, std::initializer_list<NodeID> operands) {
        followOpaque(function, value);
        NodeID result = newNode();
        for (NodeID node : operands)
            flow(node, result, kind);
        return result;
    };
    auto inspected = [&](uint8_t result) {
        value.forEachOperand([&](ValueID each, uint32_t) { keepWhole(nodeOf(function, each)); });
        return constant(result);
    };
    auto converted = [&](uint8_t result) {
        followOpaque(function, value);
        return constant(result);
    };
    auto passToEntry = [&](FunctionID callee) {
        for (uint32_t place = 0; place < value.numberOfVariadicOperands(); ++place) {
            flow(nodeOf(function, value.variadicOperands()[place]), parameterOf(callee, place));
            if (place < m_program.at(callee).firstParameterIndex())
                keepWhole(parameterOf(callee, place));
        }
    };

    switch (value.opcode()) {
    case Opcode::Undefined:
        return constant(undefined);
    case Opcode::Null:
        return constant(null);
    case Opcode::Absent:
        return constant(absent);
    case Opcode::Boolean:
    case Opcode::LogicalNot:
    case Opcode::ToBoolean:
        return constant(boolean);
    case Opcode::Integer:
    case Opcode::Double:
        return constant(number);
    case Opcode::String:
        return constant(name);
    case Opcode::TypeTest:
        return m_program.at(value.testedType()).isUndefinedOrNull() ? constant(boolean) : inspected(boolean);
    case Opcode::StrictEq:
    case Opcode::PrivateHas:
        return inspected(boolean);
    case Opcode::TypeOf:
        return inspected(name);
    case Opcode::Less:
    case Opcode::LessEq:
    case Opcode::Greater:
    case Opcode::GreaterEq:
    case Opcode::Eq:
        return converted(boolean);
    case Opcode::URShift:
    case Opcode::ToNumber:
        return converted(number);
    case Opcode::Add:
        return computed(Use::Kind::Sum, { operand(0), operand(1) });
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
        if (operand(0) == constant(number) || operand(1) == constant(number))
            return converted(number);
        [[fallthrough]];
    case Opcode::Negate:
    case Opcode::BitNot:
    case Opcode::ToNumeric:
    case Opcode::Increment:
    case Opcode::Decrement:
        return computed(Use::Kind::Arithmetic, { operand(0) });
    case Opcode::Convert:
    case Opcode::Upcast:
    case Opcode::NarrowByField:
    case Opcode::NarrowByTest:
    case Opcode::FinishObject:
    case Opcode::FinishClass:
    case Opcode::RequireObjectCoercible:
        return operand(0);
    case Opcode::Check:
    case Opcode::CheckInitialized:
        keepWhole(operand(0));
        return operand(0);
    case Opcode::Await:
    case Opcode::Yield:
        escape(operand(0));
        [[fallthrough]];
    case Opcode::InitialYield:
    case Opcode::ReadScope:
        inspected(0);
        return unknownNode;

    case Opcode::GetModuleVariable:
        return variableNode(value.variable());
    case Opcode::PutModuleVariable:
        flow(operand(0), variableNode(value.variable()));
        return unknownNode;
    case Opcode::GetEnvironmentField:
        return environmentNode(value.layout(), value.field());
    case Opcode::PutEnvironmentField:
        flow(nodeOf(function, value.valueOperand()), environmentNode(value.layout(), value.field()));
        return unknownNode;

    case Opcode::NewObject:
        return followAllocation(function, value);
    case Opcode::Data: {
        unsigned budget = 32;
        const DataNode& root = m_program.at(value.data()).root;
        if (!isSmallDataForRecordLists(root, budget))
            return unknownNode;
        size_t first = m_groups.size();
        NodeID result = followData(root);
        if (std::ranges::any_of(m_groups.subspan(first), [](const Group& group) { return group.kind == Kind::Literal && !group.layout; }))
            escape(result);
        return result;
    }
    case Opcode::NewArray: {
        if (ValueID user = index.onlyUsingValue(value.id()); user && literalTakenApartBy(index, user))
            return constant(0);
        bool hasHoles = !value.as<Opcode::NewArray>().holes().empty();
        GroupID array = newGroup(Kind::Array, hasHoles || value.numberOfVariadicOperands() > maxRecordsInLiteralOfList ? Trait::StaysAsWritten : OptionSet<Trait>());
        add(memberOf(array, { }), hasHoles ? undefined : 0);
        for (ValueID element : value.variadicOperands())
            flow(nodeOf(function, element), memberOf(array, { }));
        return at(array).self;
    }

    case Opcode::NewClosure:
        if (!isFollowed(value.function()))
            break;
        passToEntry(value.function());
        return closureOf(value.function());
    case Opcode::CallDirect:
        if (!isFollowed(value.function()) || m_program.at(value.function()).isCoroutine() || m_program.at(value.function()).has(FunctionFlags::HasNewTarget))
            break;
        closureOf(value.function());
        passToEntry(value.function());
        return resultOf(value.function());
    case Opcode::NewClass:
        if (!instanceOf(value.layout()) || value.heritageOperand() || operand(0) != closureOf(m_program.at(value.layout()).constructor))
            break;
        return operand(0);
    case Opcode::GetConstructPrototype:
        if (!instanceOf(value.layout()))
            break;
        return unknownNode;
    case Opcode::DefineMethod: {
        GroupID instance = instanceOf(value.layout());
        if (!instance || !value.key() || value.side() != ClassSide::Prototype || value.methodKind() == MethodKind::Setter)
            break;
        m_nodes[nodeOf(function, value.functionOperand())].isOutsideFrames = true;
        if (value.methodKind() == MethodKind::Method) {
            flow(nodeOf(function, value.functionOperand()), memberOf(instance, value.key()));
            return unknownNode;
        }
        FunctionID getter = index.opcodeOf(value.functionOperand()) == Opcode::NewClosure ? index.value(value.functionOperand()).function() : FunctionID();
        if (!getter || !isFollowed(getter))
            break;
        enter(getter, at(instance).self, { }, memberOf(instance, value.key()));
        return unknownNode;
    }

    case Opcode::PropGet:
    case Opcode::PropSet:
    case Opcode::PropDefine:
    case Opcode::PrivateGet:
    case Opcode::PrivateSet:
    case Opcode::PrivateDefine:
        return addSite(function, value, { value.objectOperand() });
    case Opcode::ElemGet:
    case Opcode::ElemSet:
        escape(nodeOf(function, value.propertyOperand()));
        return addSite(function, value, { value.objectOperand(), value.propertyOperand() });
    case Opcode::Call:
    case Opcode::Construct:
        if (ValueID callee = index.stripCasts(value.calleeOperand()); index.opcodeOf(callee) == Opcode::Builtin)
            return followCallOfBuiltin(function, value, index.value(callee).builtin());
        return addSite(function, value, { value.calleeOperand(), methodReadOf(index, value) ? value.thisValueOperand() : ValueID() });

    case Opcode::IteratorOpen:
        if (value.iteratorKind() != IteratorKind::Sync || value.as<Opcode::IteratorOpen>().isDelegating())
            break;
        addSite(function, value, { value.operand(0) });
        return operand(0);
    case Opcode::IteratorResume:
        if (ValueID literal = literalTakenApartBy(index, value.iteratorOperand()))
            return nodeOf(function, index.value(literal).variadicOperands()[value.as<Opcode::IteratorResume>().stepIndex().value()]);
        if (index.opcodeOf(value.iteratorOperand()) != Opcode::IteratorOpen || value.numberOfVariadicOperands() || value.as<Opcode::IteratorResume>().sentOperand())
            break;
        return addSite(function, value, { value.iteratorOperand() });
    case Opcode::IteratorClose:
        if (index.opcodeOf(value.iteratorOperand()) != Opcode::IteratorOpen || value.numberOfVariadicOperands())
            break;
        return unknownNode;
    case Opcode::ResultAt:
        if (index.opcodeOf(value.operand(0)) != Opcode::IteratorResume)
            break;
        return value.index() == static_cast<uint32_t>(IteratorResumeResult::Value) ? operand(0) : constant(boolean);
    default:
        break;
    }

    // It may make, enter or look into a closure of the function that it names.
    if (PayloadWord::function(value.opcode()))
        exposeFunction(value.function());
    return followOpaque(function, value);
}

void RecordListFlow::follow(FunctionID function)
{
    const BodyIndex& index = m_bodies.at(function);
    std::span<NodeID> nodes = m_nodesOfValues.mutableSpan().subspan(m_functions[function.index()].firstValue, index.numberOfValues());
    for (BlockID id : index.blocksInDominatorOrder()) {
        BodyBlock block = index.block(id);
        for (uint32_t place = 0; place < block.numberOfParameters(); ++place) {
            ValueID narrowed = index.valueNarrowedInto(block.parameter(place));
            nodes[block.parameter(place).index()] = id == entryBlock ? parameterOf(function, place) : narrowed ? nodes[narrowed.index()] : newNode();
        }
        for (BodyValue value : block.values()) {
            nodes[value.id().index()] = followOperation(function, value);
            if ((value.opcode() == Opcode::NewArray || value.opcode() == Opcode::Data) && index.loopOf(id) && !index.hasIrreducibleFlow() && !m_program.at(function).isCoroutine())
                m_arraysOfTurns.append({ function, value.id(), index.immediateDominator(index.loop(index.loopOf(id)).head) });
        }
        if (block.role() == BlockRole::DisposalCleanup)
            escape(nodes[block.subject().index()]);
    }
    // Another thread may resume it.
    if (m_program.usesThreads && m_program.at(function).isCoroutine()) {
        for (NodeID node : nodes)
            m_nodes[node].isOutsideFrames = true;
    }
    for (BlockID id : index.blocksInDominatorOrder()) {
        BodyBlock block = index.block(id);
        block.forEachOutgoingEdge([&](BodyTarget target, bool) {
            for (uint32_t place = 0; place < target.arguments().size(); ++place)
                flow(nodes[target.arguments()[place].index()], nodes[index.block(target.block()).parameter(place).index()]);
        });
        index.forEachEdgeResult(id, [&](const BodyEdgeResult& result) {
            if (nodes[result.subject.index()] != nodes[result.parameter.index()])
                flow(nodes[result.subject.index()], nodes[result.parameter.index()]);
        });
        BodyTerminator end = block.terminator();
        bool returns = end.kind() == TerminatorKind::Return || end.kind() == TerminatorKind::ReturnCall;
        if (end.kind() == TerminatorKind::Return && !end.as<TerminatorKind::Return>().valueOperand())
            add(resultOf(function), unknown);
        end.forEachOperand([&](ValueID operand, uint32_t) { flow(nodes[operand.index()], returns ? resultOf(function) : unknownNode); });
    }
}

void RecordListFlow::enter(FunctionID id, NodeID thisValue, std::span<const NodeID> arguments, NodeID result)
{
    const Function& callee = m_program.at(id);
    keepWhole(thisValue);
    if (std::optional<unsigned> parameter = callee.thisParameterIndex())
        flow(thisValue, parameterOf(id, *parameter));
    for (size_t place = 0; place < callee.parameters.size(); ++place)
        flow(place < arguments.size() ? arguments[place] : constant(undefined), parameterOf(id, callee.firstParameterIndex() + place));
    flow(resultOf(id), result);
}

bool RecordListFlow::callBack(FunctionID function, ValueID callback, std::initializer_list<NodeID> arguments, NodeID result)
{
    const BodyIndex& index = m_bodies.at(function);
    ValueID made = index.stripCasts(callback);
    FunctionID callee = index.opcodeOf(made) == Opcode::NewClosure ? index.value(made).function() : FunctionID();
    if (!callee || !isFollowed(callee) || m_program.at(callee).hasAny({ FunctionFlags::HasRestParameter, FunctionFlags::HasArgumentCount, FunctionFlags::HasHiddenRest }))
        return false;
    enter(callee, constant(undefined), arguments, result);
    keepWhole(resultOf(callee));
    for (unsigned parameter = 0; parameter < m_program.at(callee).numberOfEntryParameters(); ++parameter)
        keepWhole(parameterOf(callee, parameter));
    return true;
}

BuiltinID RecordListFlow::lockedMemberOf(Kind kind, PropertyKeyID key) const
{
    BuiltinName builtinName = m_program.builtinNameOf(key);
    if (!builtinName)
        return { };
    BuiltinID holder = kind == Kind::Array ? BuiltinID(Builtins::ArrayPrototype) : kind == Kind::Map ? BuiltinID(Builtins::MapPrototype) : BuiltinID(Builtins::Int32ArrayPrototype);
    BuiltinMemberLookup found = m_program.builtins().findMember(holder, builtinName);
    return found.outcome == BuiltinMemberLookup::Outcome::Found && m_program.builtins().at(found.member).mutability == BuiltinMutability::AlwaysLocked ? found.member : BuiltinID();
}

bool RecordListFlow::evaluateNamedAccess(FunctionID function, const BodyValue& access, GroupID holder)
{
    const BodyIndex& index = m_bodies.at(function);
    bool isPrivate = familyOf(access.opcode()) == OperationFamily::PrivateAccess;
    bool reads = access.opcode() == Opcode::PropGet || access.opcode() == Opcode::PrivateGet;
    PropertyKeyID key = isPrivate ? fieldAt(m_program, { access.layout(), access.field() }).key : access.key();
    NodeID value = nodeOf(function, reads ? access.id() : access.valueOperand());
    Kind kind = at(holder).kind;
    if (kind == Kind::Literal || kind == Kind::Instance) {
        if (!key || isOnObjectPrototype(m_program.nameClassOf(key)))
            return false;
        if (!reads) {
            at(holder).traits.add(Trait::StaysAsWritten);
            flow(value, memberOf(holder, key));
            return true;
        }
        add(value, undefined);
        flow(memberOf(holder, key), value);
        return true;
    }
    if (isPrivate || kind == Kind::Closure)
        return false;

    bool isLength = key == m_program.keyOf(kind == Kind::Map ? BuiltinName(BuiltinNames::size) : BuiltinName(BuiltinNames::length));
    if (access.opcode() == Opcode::PropSet && isLength && kind == Kind::Array) {
        bool empties = index.opcodeOf(access.valueOperand()) == Opcode::Integer && !index.value(access.valueOperand()).integer();
        at(holder).traits.add(empties ? Trait::IsShortened : Trait::StaysAsWritten);
        add(memberOf(holder, { }), empties ? 0 : undefined);
        escape(value);
        return true;
    }
    if (!reads)
        return false;
    if (isLength || (kind == Kind::View && key == m_program.keyOf(BuiltinNames::buffer))) {
        add(value, isLength ? number : unknown);
        return true;
    }
    ValueID call = index.onlyUsingValue(access.id());
    return call && methodReadOf(index, index.value(call)) == access.id();
}

bool RecordListFlow::evaluateMethod(FunctionID function, const BodyValue& call, GroupID receiver, PropertyKeyID key)
{
    BuiltinID method = lockedMemberOf(at(receiver).kind, key);
    auto isAnyOf = [&](std::initializer_list<BuiltinID> builtins) { return std::ranges::contains(builtins, method); };
    std::span<const ValueID> arguments = call.argumentsOperands();
    NodeID self = at(receiver).self;
    NodeID elements = memberOf(receiver, { });
    NodeID result = nodeOf(function, call.id());
    auto answer = [&](NodeID given, size_t firstStored = 0, size_t numberStored = 0) {
        for (size_t place = 0; place < arguments.size(); ++place)
            flow(nodeOf(function, arguments[place]), place - firstStored < numberStored ? elements : unknownNode);
        if (firstStored + numberStored > arguments.size())
            add(elements, undefined);
        if (given == elements)
            add(result, undefined);
        flow(given, result);
        return true;
    };

    bool pushes = method == Builtins::ArrayPrototypePush;
    // Another thread could come between two records of one push.
    bool isOfLists = (pushes && (arguments.size() == 1 || (arguments.size() > 1 && !m_program.usesThreads))) || (method == Builtins::ArrayPrototypePop && arguments.empty());
    const BodyIndex& index = m_bodies.at(function);
    static constexpr OpcodeSet readsOfElements { Opcode::ElemGet, Opcode::ResultAt };
    if (pushes && isOfLists && readsOfElements.contains(index.opcodeOf(index.stripCasts(arguments[0]))))
        at(receiver).traits.add(Trait::IsCheaperAsObject);
    bool readsLast = method == Builtins::ArrayPrototypeAt && arguments.size() == 1 && index.opcodeOf(arguments[0]) == Opcode::Integer && index.value(arguments[0]).integer() == -1;
    if (!readsLast)
        at(receiver).traits.add(!isOfLists ? Trait::StaysAsWritten : pushes ? Trait::IsAppendedTo : Trait::IsShortened);

    if (pushes || method == Builtins::ArrayPrototypeUnshift)
        return answer(constant(number), 0, arguments.size());
    if (isAnyOf({ Builtins::ArrayPrototypePop, Builtins::ArrayPrototypeShift, Builtins::ArrayPrototypeAt, Builtins::MapPrototypeGet }))
        return answer(elements);
    if (isAnyOf({ Builtins::ArrayPrototypeSlice, Builtins::ArrayPrototypeReverse, Builtins::TypedArrayPrototypeSubarray, Builtins::TypedArrayPrototypeFill }))
        return answer(self);
    if (method == Builtins::ArrayPrototypeFill)
        return answer(self, 0, 1);
    if (method == Builtins::MapPrototypeSet)
        return answer(self, 1, 1);
    if (isAnyOf({ Builtins::MapPrototypeHas, Builtins::MapPrototypeDelete }))
        return answer(constant(boolean));

    if (arguments.size() != 1 || !isAnyOf({ Builtins::ArrayPrototypeForEach, Builtins::ArrayPrototypeMap, Builtins::ArrayPrototypeFilter, Builtins::ArrayPrototypeSome, Builtins::ArrayPrototypeEvery, Builtins::ArrayPrototypeFind }))
        return false;
    GroupID mapped = newGroup(Kind::Array, Trait::StaysAsWritten);
    add(memberOf(mapped, { }), undefined);
    add(elements, undefined);
    if (method == Builtins::ArrayPrototypeMap)
        flow(at(mapped).self, result);
    else
        flow(method == Builtins::ArrayPrototypeFilter ? self : method == Builtins::ArrayPrototypeFind ? elements : constant(undefined | boolean), result);
    return callBack(function, arguments[0], { elements, constant(number), self }, memberOf(mapped, { }));
}

void RecordListFlow::evaluate(Site& site)
{
    if (site.isOpaque)
        return;
    FunctionID function = site.function;
    const BodyIndex& index = m_bodies.at(function);
    BodyValue value = index.value(site.value);
    Opcode opcode = value.opcode();
    NodeID result = nodeOf(function, site.value);
    auto require = [&](bool isUnderstood) {
        if (isUnderstood)
            return;
        site.isOpaque = true;
        followOpaque(function, value);
        if (opcode != Opcode::IteratorOpen)
            add(result, unknown);
    };

    // `new Array(x)` holds x unless that is a number.
    if (opcode == Opcode::Construct && index.opcodeOf(index.stripCasts(value.calleeOperand())) == Opcode::Builtin)
        return require(!(m_nodes[nodeOf(function, value.argumentsOperands()[0])].primitives & ~(number | undefined)));

    NodeID subject = nodeOf(function, value.operand(0));
    if (m_nodes[subject].primitives & ~(nullish | absent))
        return require(false);
    GroupID group = groupAt(subject);
    Kind kind = at(group).kind;

    if (opcode == Opcode::Call || opcode == Opcode::Construct) {
        ValueID read = methodReadOf(index, value);
        GroupID receiver = read ? groupAt(nodeOf(function, value.thisValueOperand())) : 0;
        bool isOfBuiltin = receiver && at(receiver).kind != Kind::Literal && !at(receiver).function;
        if (isOfBuiltin && !std::exchange(site.hasHolder, true))
            require(evaluateMethod(function, value, receiver, index.value(read).key()));
        if (!group || std::exchange(site.hasCallee, true))
            return;
        FunctionID callee = at(group).function;
        bool constructs = opcode == Opcode::Construct;
        if (kind != Kind::Closure || constructs != !!m_functions[callee.index()].instance || (constructs && value.as<Opcode::Construct>().newTargetOperand()))
            return require(false);
        Vector<NodeID, 8> arguments(value.argumentsOperands().size(), [&](size_t place) { return nodeOf(function, value.argumentsOperands()[place]); });
        if (constructs)
            keepWhole(result);
        return enter(callee, !constructs && value.thisValueOperand() ? nodeOf(function, value.thisValueOperand()) : constant(undefined), arguments.span(), result);
    }
    if (!group)
        return;

    if (opcode == Opcode::ElemGet || opcode == Opcode::ElemSet) {
        // No built-in prototype can be given a property under the text of any other primitive.
        uint8_t key = m_nodes[nodeOf(function, value.propertyOperand())].primitives;
        if ((kind != Kind::Array && kind != Kind::View) || (key & (name | bigInt)))
            return require(false);
        if (key & ~(number | undefined | absent))
            at(group).traits.add(Trait::StaysAsWritten);
        if (opcode == Opcode::ElemSet && kind == Kind::View) {
            escape(nodeOf(function, value.valueOperand()));
            if (!(key & ~number))
                return;
        }
    }
    if (std::exchange(site.hasHolder, true))
        return;

    switch (opcode) {
    case Opcode::ElemGet:
        add(result, undefined);
        return flow(memberOf(group, { }), result);
    case Opcode::ElemSet:
        at(group).traits.add(Trait::IsStoredIntoByKey);
        add(memberOf(group, { }), undefined);
        return flow(nodeOf(function, value.valueOperand()), memberOf(group, { }));
    case Opcode::IteratorOpen:
        if (value.as<Opcode::IteratorOpen>().isDestructuring())
            at(group).traits.add(Trait::StaysAsWritten);
        at(group).traits.add(Trait::IsIterated);
        return require(kind == Kind::Array || kind == Kind::View);
    case Opcode::IteratorResume:
        if (!isCountedLoop(index, value)) {
            at(group).traits.add(Trait::StaysAsWritten);
            add(result, undefined);
        }
        return flow(memberOf(group, { }), result);
    default:
        return require(evaluateNamedAccess(function, value, group));
    }
}

// Starting a thread is an escape, so another thread gets at a group only from a binding, a closure that has escaped or a coroutine.
void RecordListFlow::findWhatMayBeShared()
{
    Vector<GroupID> pending;
    for (NodeID node = numberOfConstants; node < m_nodes.size(); ++node) {
        if (GroupID group = groupAt(node); group && (m_nodes[node].isOutsideFrames || at(group).has(Trait::HasEscaped)))
            pending.append(group);
    }
    while (!pending.isEmpty()) {
        GroupID id = pending.takeLast();
        Group& group = at(id);
        if (!id || group.has(Trait::MayBeShared))
            continue;
        group.traits.add(Trait::MayBeShared);
        for (const Member& member : group.members)
            pending.append(groupAt(member.node));
        for (size_t capture = 0; group.function && capture < m_program.at(group.function).captures.size(); ++capture)
            pending.append(groupAt(parameterOf(group.function, capture)));
    }
}

bool RecordListFlow::choose()
{
    static constexpr OptionSet<Trait> obstacles { Trait::HasEscaped, Trait::StaysAsWritten };
    for (const Node& node : m_nodes) {
        Group& group = at(node.group);
        if (group.kind == Kind::Literal ? node.needsWholeObject || (node.primitives & ~nullish) : node.primitives & ~(nullish | absent))
            group.traits.add(Trait::StaysAsWritten);
    }

    Vector<GroupID> holders;
    for (GroupID id = 1; id < m_groups.size(); ++id) {
        if (find(id) == id && (at(id).kind == Kind::Array || at(id).kind == Kind::Map))
            holders.append(id);
    }
    while (!holders.isEmpty()) {
        for (const Member& member : at(holders.takeLast()).members) {
            if (GroupID held = groupAt(member.node); held && !at(held).has(Trait::IsOneOfMany)) {
                at(held).traits.add(Trait::IsOneOfMany);
                holders.append(held);
            }
        }
    }

    Vector<GroupID> arrays;
    for (GroupID id = 1; id < m_groups.size(); ++id) {
        if (find(id) != id || at(id).kind != Kind::Array || !recordsOf(id) || at(recordsOf(id)).kind != Kind::Literal)
            continue;
        arrays.append(id);
        OptionSet<Trait> traits = at(id).traits;
        bool mayTear = traits.contains(Trait::MayBeShared) && traits.containsAny({ Trait::IsStoredIntoByKey, Trait::IsShortened });
        at(recordsOf(id)).traits.add(mayTear || traits.containsAny(obstacles) ? Trait::StaysAsWritten : traits & OptionSet { Trait::IsAppendedTo, Trait::IsShortened, Trait::IsIterated, Trait::IsCheaperAsObject });
        if (traits.contains(Trait::IsOneOfMany))
            at(recordsOf(id)).traits.add(Trait::LiesInManyLists);
    }

    bool hasList = false;
    for (GroupID array : arrays) {
        Group& record = at(recordsOf(array));
        size_t numberOfFields = record.members.size();
        if (record.traits.containsAny(obstacles) || !record.has(Trait::IsAppendedTo) || numberOfFields != record.numberOfKeysAtBirth || numberOfFields < RecordList::minFields || numberOfFields > RecordList::maxFields)
            continue;
        // A work list saves an allocation for each push, and many short lists save cache misses. The objects of one list that only grows lie side by side anyway.
        bool isWorkList = record.has(Trait::IsShortened);
        if (record.has(Trait::IsCheaperAsObject) ? !isWorkList || record.has(Trait::IsIterated) : !isWorkList && !record.has(Trait::LiesInManyLists))
            continue;
        record.traits.add(Trait::IsRecord);
        at(array).traits.add(Trait::IsList);
        hasList = true;
    }
    return hasList;
}

bool RecordListFlow::growsInInnerLoop(const ArrayOfTurn& array) const
{
    const BodyIndex& index = m_bodies.at(array.function);
    LoopID loop = index.loopOf(index.blockOf(array.made));
    for (BlockID member : index.membersOf(loop)) {
        if (index.loopOf(member) == loop)
            continue;
        for (BodyValue value : index.block(member).values()) {
            if (value.opcode() == Opcode::PropGet && value.key() == m_program.keyOf(BuiltinNames::push) && nodeOf(array.function, value.objectOperand()) == nodeOf(array.function, array.made))
                return true;
        }
    }
    return false;
}

void RecordListFlow::chooseListsOfTurns()
{
    for (NodeID node = numberOfConstants; node < m_nodes.size(); ++node) {
        Group& group = at(m_nodes[node].group);
        if (node != group.self)
            group.traits.add(Trait::HasSecondName);
        if (m_nodes[node].needsWholeObject || m_nodes[node].isOutsideFrames)
            group.traits.add(Trait::OutlivesCalls);
    }
    for (NodeID member : m_members.values())
        at(groupAt(member)).traits.add(Trait::OutlivesCalls);
    for (const FollowedFunction& function : m_functions)
        at(groupAt(function.result)).traits.add(Trait::OutlivesCalls);

    m_arraysOfTurns.removeAllMatching([&](const ArrayOfTurn& array) {
        GroupID id = groupAt(nodeOf(array.function, array.made));
        if (at(id).kind != Kind::Array || !at(id).has(Trait::IsAppendedTo) || at(id).traits.containsAny({ Trait::HasEscaped, Trait::StaysAsWritten, Trait::OutlivesCalls }))
            return true;
        const BodyIndex& index = m_bodies.at(array.function);
        const auto& loop = index.loop(index.loopOf(index.blockOf(array.made)));
        BodyTerminator entry = index.terminator(array.preheader);
        if (entry.kind() != TerminatorKind::Jump || entry.targets()[0].block() != loop.head || index.isEnteredByHandlerEdge(loop.head))
            return true;
        for (uint32_t place = 0; place < index.block(loop.head).numberOfParameters(); ++place) {
            if (groupAt(nodeOf(array.function, index.block(loop.head).parameter(place))) == id)
                return true;
        }
        NodeID elements = memberOf(id, { });
        bool holdsNumbers = !groupAt(elements) && !(m_nodes[elements].primitives & ~(number | undefined));
        if (holdsNumbers && !at(id).traits.containsAny({ Trait::HasSecondName, Trait::IsStoredIntoByKey }) && growsInInnerLoop(array))
            at(id).traits.add(Trait::IsList);
        return !at(id).has(Trait::IsList);
    });
}

bool RecordListFlow::run()
{
    BitVector modules = chooseModules();
    if (modules.isEmpty())
        return false;

    Vector<FunctionID> unfollowed;
    Vector<FunctionID> functions;
    uint32_t numberOfValues = 0;
    for (uint32_t index = 0; index < m_program.functions.size(); ++index) {
        FunctionID id(index);
        const Function& function = m_program.at(id);
        if (!function.hasBody() || m_program.at(function.module).flags.contains(ModuleFlags::IsLibrary))
            continue;
        if (!modules.get(function.module.index())) {
            unfollowed.append(id);
            continue;
        }
        functions.append(id);
        FollowedFunction& followed = m_functions[index];
        followed.isFollowed = true;
        followed.firstValue = std::exchange(numberOfValues, numberOfValues + function.body.numberOfValues());
        followed.result = newNode();
        for (unsigned count = function.numberOfEntryParameters(); count--;)
            m_nodes.append(Node { .isOutsideFrames = function.isCoroutine() });
        followed.closure = newGroup(Kind::Closure);
        at(followed.closure).function = id;
        if (function.kind == FunctionKind::BaseConstructor) {
            followed.instance = newGroup(Kind::Instance);
            at(followed.instance).function = id;
        }

        NodeID closure = at(followed.closure).self;
        if (std::optional<unsigned> callee = function.calleeParameterIndex())
            flow(closure, parameterOf(id, *callee));
        if (std::optional<unsigned> newTarget = function.newTargetParameterIndex())
            flow(followed.instance ? closure : unknownNode, parameterOf(id, *newTarget));
        if (std::optional<unsigned> thisValue = function.thisParameterIndex(); thisValue && function.has(FunctionFlags::IsSloppy))
            add(parameterOf(id, *thisValue), unknown);
        if (function.isCoroutine())
            add(followed.result, unknown);
        if (function.isModuleBody() || function.role != FunctionRole::Source || function.has(FunctionCapabilities::RecordsCallee) || function.hasAny({ FunctionFlags::HasRestParameter, FunctionFlags::HasArgumentCount, FunctionFlags::HasHiddenRest }))
            escape(closure);
    }
    m_nodesOfValues.fill(unknownNode, numberOfValues);

    exposeBindings();
    for (FunctionID id : unfollowed)
        exposeWhatIsNamedBy(id);
    for (FunctionID id : functions)
        follow(id);
    for (FunctionID id : functions) {
        if (!m_functions[id.index()].isNamed)
            exposeFunction(id);
    }
    solve();
    for (Site& site : m_sites) {
        evaluate(site);
        solve();
    }
    if (m_program.usesThreads)
        findWhatMayBeShared();
    bool hasRecords = choose();
    chooseListsOfTurns();
    return hasRecords || !m_arraysOfTurns.isEmpty();
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
