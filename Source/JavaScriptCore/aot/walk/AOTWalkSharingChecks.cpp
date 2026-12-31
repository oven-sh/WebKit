/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTWalkSharingChecks.h"

#if ENABLE(AOT)

#include "AOTSharingCheck.h"

namespace JSC { namespace AOT { namespace Typed {

// It goes by opcodes alone. The models of the analysis and the rows of the table are what it checks.
class SharingChecks {
public:
    SharingChecks(Walker& walker, const BodyValue& value)
        : m_walker(walker)
        , m_program(walker.program())
        , m_index(walker.currentBodyIndex())
        , m_value(value)
    {
    }

    static bool areOn(const Walker& walker) { return walker.m_inputs.options.checksSharing; }

    void buildInFront();
    void buildBehind();

private:
    using Kind = SharingEvent::Kind;
    using Name = SharingEvent::Name;

    struct Place {
        Name name { Name::None };
        uint32_t number { 0 };
    };

    Place placeOf(PropertyKeyID key) const { return { m_program.at(key).kind == PropertyKeyKind::Text ? Name::Identifier : Name::Symbol, key.index() }; }
    Reference operand(ValueID) const;
    Reference cell(ValueID) const;
    uint32_t position() const;
    void build(Kind, Place, Reference object, Reference value = { });
    void access(Kind, Place, ValueID object, ValueID stored = { });
    void accessVariable(Kind, Place, ValueID stored);

    Walker& m_walker;
    const Program& m_program;
    const BodyIndex& m_index;
    const BodyValue& m_value;
};

// None for what the image may have no object for.
Reference SharingChecks::operand(ValueID input) const
{
    Reference reference = input ? m_walker.referenceOf(input) : Reference();
    if (!reference || !reference.isRecord() || !m_walker.typeOf(reference))
        return { };
    const Operation* record = &m_walker.code().at(reference.id());
    while (record->opcode == Opcode::Narrowed || record->opcode == Opcode::Box || record->opcode == Opcode::Unbox)
        record = &m_walker.code().at(record->valueOperand());
    if (record->opcode == Opcode::Builtin || record->opcode == Opcode::Unspecified)
        return { };
    if (record->opcode == Opcode::NewClosure && (record->capturesOperands().empty() || record->closureForm() == ClosureForm::Deferred || !m_walker.facts().linked().mayBeMentionedBy(m_walker.unit(), record->function())))
        return { };
    return reference;
}

Reference SharingChecks::cell(ValueID input) const
{
    Reference reference = operand(input);
    return reference && m_walker.types().at(m_walker.typeOf(reference)).hasObjects() ? reference : Reference();
}

uint32_t SharingChecks::position() const
{
    for (uint32_t index = m_value.id().index() + 1; index--;) {
        if (BodyValue value = m_index.value(ValueID(index)); value.hasPosition())
            return value.origin().position;
    }
    return m_program.at(m_walker.currentFunction()).position;
}

void SharingChecks::build(Kind kind, Place place, Reference object, Reference value)
{
    const SharingFacts& sharing = m_walker.facts().sharing();
    FunctionID id = m_walker.currentFunction();
    const Function& function = m_program.at(id);
    bool isShared = sharing.ofOperation(id, m_index, m_value.id()) == Sharing::Shared && !m_walker.m_inputs.options.shouldReportNoAccessAsShared;
    SharingEvent event { kind, place.name, isShared, SharingEvent::Expectation::RunsAnywhere };
    if (function.role == FunctionRole::Source && !m_program.at(function.module).flags.contains(ModuleFlags::IsLibrary) && sharing.isTakenNeverToRun(id))
        event.expectation = SharingEvent::Expectation::NeverRuns;
    else if (!sharing.mayRunOffMainThread(id))
        event.expectation = SharingEvent::Expectation::RunsOnMainThread;
    else if (kind == Kind::Run)
        return;

    Origin origin = m_walker.originOf(m_value);
    origin.isTailCall = false;
    Draft check(Opcode::CheckSharing, origin);
    if (object)
        check.setObjectOperand(object);
    if (value)
        check.setValueOperand(value);
    if (place.name == Name::Identifier)
        check.setKey(PropertyKeyID(place.number));
    check.setSharingEvent(std::bit_cast<uint32_t>(event));
    check.setSharingName(place.number);
    check.setSharingModule(function.module.index());
    check.setSharingPosition(position());
    SetForScope inPlace(m_walker.m_isBuildingInPlace, true);
    m_walker.build(WTF::move(check));
}

void SharingChecks::access(Kind kind, Place place, ValueID input, ValueID stored)
{
    Reference object = cell(input);
    if (!object)
        return;
    build(kind, place, object, place.name == Name::Computed ? operand(m_value.propertyOperand()) : Reference());
    if (Reference value = cell(stored))
        build(Kind::Hold, { }, object, value);
}

void SharingChecks::accessVariable(Kind kind, Place place, ValueID stored)
{
    build(kind, place, { });
    if (Reference value = cell(stored))
        build(Kind::Hold, place, { }, value);
}

void SharingChecks::buildInFront()
{
    const BodyValue& value = m_value;
    // The first value is a handler's if the blocks before it are empty, and nothing may come between a handler and what it catches.
    static constexpr OpcodeSet catches { Opcode::CatchValue, Opcode::CatchException };
    ValueID first = m_index.block(BlockID(0u)).firstValue();
    while (first.index() <= value.id().index() && !m_index.isParameter(first) && catches.contains(m_index.opcodeOf(first)))
        first = ValueID(first.index() + 1);
    if (value.id() == first)
        build(Kind::Run, { }, { });

    switch (Opcode opcode = value.opcode()) {
    case Opcode::GetModuleVariable:
        return accessVariable(Kind::Read, { Name::Variable, value.variable().index() }, { });
    case Opcode::PutModuleVariable:
        return accessVariable(Kind::Write, { Name::Variable, value.variable().index() }, value.valueOperand());
    case Opcode::GetEnvironmentField:
    case Opcode::PutEnvironmentField: {
        ValueID stored = opcode == Opcode::PutEnvironmentField ? value.valueOperand() : ValueID();
        if (VariableID variable = m_walker.plan().promotedEnvironments().variableOf(value.layout(), value.field()))
            return accessVariable(stored ? Kind::Write : Kind::Read, { Name::PromotedVariable, variable.index() }, stored);
        return access(stored ? Kind::Write : Kind::Read, { Name::Field, value.field() }, value.environmentOperand(), stored);
    }
    case Opcode::PropGet:
    case Opcode::PropHas:
        return access(Kind::Read, placeOf(value.key()), value.objectOperand());
    case Opcode::PropSet:
        return access(Kind::Write, placeOf(value.key()), value.objectOperand(), value.valueOperand());
    case Opcode::PropDefine:
        return access(Kind::Reshape, placeOf(value.key()), value.objectOperand(), value.valueOperand());
    case Opcode::PropDelete:
        return access(Kind::Reshape, placeOf(value.key()), value.objectOperand());
    case Opcode::ElemGet:
    case Opcode::ElemHas:
        return access(Kind::Read, { Name::Computed }, value.objectOperand());
    case Opcode::ElemSet:
        return access(Kind::Write, { Name::Computed }, value.objectOperand(), value.valueOperand());
    case Opcode::ElemDefine:
        return access(Kind::Reshape, { Name::Computed }, value.objectOperand(), value.valueOperand());
    case Opcode::ElemDelete:
        return access(Kind::Reshape, { Name::Computed }, value.objectOperand());
    case Opcode::PrivateGet:
    case Opcode::PrivateHas:
    case Opcode::PrivateSet:
    case Opcode::PrivateDefine: {
        Kind kind = opcode == Opcode::PrivateSet ? Kind::Write : opcode == Opcode::PrivateDefine ? Kind::Reshape : Kind::Read;
        return access(kind, { Name::Private, m_program.at(value.layout()).fields[value.field()].key.bits() }, value.objectOperand(), kind == Kind::Read ? ValueID() : value.valueOperand());
    }
    case Opcode::CopyObject:
    case Opcode::CopyDataProperties:
        return access(Kind::Read, { Name::Any }, value.sourceOperand());
    case Opcode::ForInOpen:
        return access(Kind::Read, { }, value.objectOperand());
    case Opcode::IteratorOpen:
    case Opcode::AppendSpread:
        return access(Kind::Iterate, { }, value.iterableOperand());
    case Opcode::Await:
        return access(Kind::Await, { }, value.valueOperand());
    case Opcode::Call:
    case Opcode::CallList: {
        access(Kind::Use, { }, value.calleeOperand());
        Reference receiver = cell(value.thisValueOperand());
        if (receiver && value.calleeKey() && placeOf(value.calleeKey()).name == Name::Identifier)
            build(Kind::CallMethod, placeOf(value.calleeKey()), receiver, opcode == Opcode::Call && value.numberOfVariadicOperands() ? cell(value.variadicOperands().back()) : Reference());
        return;
    }
    default:
        return;
    }
}

void SharingChecks::buildBehind()
{
    static constexpr OpcodeSet allocations { Opcode::NewObject, Opcode::NewArray, Opcode::NewClosure };
    if (m_value.opcode() == Opcode::Await)
        return build(Kind::Run, { }, { });
    Reference object = allocations.contains(m_value.opcode()) ? cell(m_value.id()) : Reference();
    if (!object)
        return;
    for (ValueID input : m_value.variadicOperands()) {
        if (Reference value = cell(input))
            build(Kind::Hold, { }, object, value);
    }
}

bool checksSharing(const Walker& walker)
{
    return SharingChecks::areOn(walker);
}

void checkSharingInFrontOf(Walker& walker, const BodyValue& value)
{
    if (walker.hasThreads())
        SharingChecks(walker, value).buildInFront();
}

void checkSharingBehind(Walker& walker, const BodyValue& value)
{
    if (walker.hasThreads() && !walker.isUnreachable() && !walker.hasFailed())
        SharingChecks(walker, value).buildBehind();
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
