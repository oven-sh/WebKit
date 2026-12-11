/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTRecordLists.h"

#if ENABLE(AOT)

#include "AOTBuildContext.h"
#include "AOTBuiltinTable.h"
#include "AOTRecordList.h"
#include "AOTRecordListsFlow.h"
#include "AOTSchemaBodyWalkers.h"
#include "AOTTypeArena.h"
#include "JSCJSValueInlines.h"

namespace JSC { namespace AOT { namespace Typed {

namespace {

// A record becomes one value for each field, its words. No block is added, so a body is written out in one pass.
class RecordListRewriter {
    WTF_MAKE_NONCOPYABLE(RecordListRewriter);
public:
    RecordListRewriter(Program& program, BodyIndexTable& bodies, RecordListFlow& flow)
        : m_program(program)
        , m_bodies(bodies)
        , m_flow(flow)
    {
    }

    void run();

private:
    using GroupID = RecordListFlow::GroupID;
    using NodeID = RecordListFlow::NodeID;
    using Trait = RecordListFlow::Trait;
    using Words = Vector<uint32_t, RecordList::maxFields>;
    using Fields = Vector<uint32_t, 16>;

    struct LayoutsOfRecord {
        LayoutID fields; // Never allocated. Link finds what each field holds as it does for a scope.
        LayoutID result;
    };

    struct ExtendedUnit {
        std::unique_ptr<UnitIDRemap> remap;
        std::array<Vector<uint32_t>, numberOfRemappedIDKinds> added;
    };

    struct CountedLoop {
        ValueID step;
        uint32_t position { 0 };
        uint32_t count { 0 };
        uint32_t next { 0 };
    };

    NodeID nodeOf(ValueID value) const { return m_flow.nodeOf(m_function, value); }
    GroupID recordOf(ValueID value) const { return m_flow.recordAt(nodeOf(value)); }
    GroupID listOf(ValueID value) const { return m_flow.listAt(nodeOf(value)); }
    unsigned widthOf(GroupID record) const { return record ? m_flow.at(record).members.size() : 1; }
    uint32_t fieldOf(GroupID record, PropertyKeyID key) const { return m_flow.at(record).members.findIf([&](const auto& member) { return member.key == key; }); }
    uint32_t renamed(ValueID value) const { return m_values[value.index()].first(); }
    Words widened(Words, GroupID record) const;
    Words wordsOf(ValueID value, GroupID record) const { return widened(m_values[value.index()], record); }
    LayoutsOfRecord layoutsOf(GroupID record);
    template<typename IDType> uint32_t wordFor(IDType);
    uint32_t layoutWordOfList(GroupID list) { return wordFor(layoutsOf(m_flow.recordsOf(list) ? m_flow.recordsOf(list) : list).fields); }

    uint32_t emit(Opcode, const Fields& = { }, uint16_t flags = 0);
    uint32_t emitInteger(int64_t);
    uint32_t emitObject(LayoutID, std::span<const uint32_t> fields, std::span<const uint32_t> values);
    uint32_t copy(const BodyValue&, const Fields* variadicOperands = nullptr);
    uint32_t requireObject(ValueID, uint32_t word, NullishAccess, StringID name = { });
    void emitPrefetch(GroupID record, uint32_t field, uint32_t value);
    Words emitRecord(GroupID, LayoutID, std::span<const uint32_t> fields, std::span<const uint32_t> values);
    uint32_t emitList(GroupID, std::span<const Words> records, std::optional<uint32_t> reused = { });
    std::optional<uint32_t> listReusedBy(ValueID made) const { return m_values[made.index()].isEmpty() ? std::nullopt : std::optional(renamed(made)); }
    uint32_t emitAppend(GroupID, uint32_t list, const Words&);
    uint32_t emitCount(GroupID, uint32_t list);
    uint32_t emitLength(GroupID, uint32_t list, uint32_t count);
    Words emitRead(GroupID, uint32_t list, uint32_t count, uint32_t key, bool isBelowLength = false);
    void emitRemoval(GroupID, uint32_t list, bool removesAll);
    Words emitData(const DataNode&, GroupID& next, std::optional<uint32_t> reused = { });
    bool holdsRecordsOrLists(const DataNode&, GroupID& next) const;

    bool isRemovedIteration(ValueID iterator) const;
    FunctionID calleeOf(const BodyValue&) const;
    Words rewriteCall(const BodyValue&);
    Words rewriteOperation(const BodyValue&);
    void emitTarget(BlockID from, BlockID to, std::span<const ValueID> arguments, std::span<const uint32_t> proofs);
    void rewriteTerminator(const BodyBlock&);
    void rewriteBlock(const BodyBlock&);
    bool needsRewriting() const;
    Body rewriteBody();

    Program& m_program;
    BodyIndexTable& m_bodies;
    RecordListFlow& m_flow;
    HashMap<GroupID, LayoutsOfRecord> m_layouts;
    HashMap<const UnitIDRemap*, ExtendedUnit> m_units;

    FunctionID m_function;
    const BodyIndex* m_index { nullptr };
    ExtendedUnit* m_unit { nullptr };
    Vector<uint32_t> m_output;
    Vector<Words> m_values;
    Vector<uint32_t> m_blocks;
    Vector<BlockID> m_blocksOfOwnerChecks; // By list.
    BlockID m_block;
    Vector<CountedLoop> m_loops; // By head.
    uint32_t m_numberOfValues { 0 };
    uint32_t m_position { Wire::none };
    ValueID m_forwardedCall;
};

auto RecordListRewriter::widened(Words words, GroupID record) const -> Words
{
    return Words(widthOf(record), [&](size_t field) { return words[words.size() == 1 ? 0 : field]; });
}

auto RecordListRewriter::layoutsOf(GroupID record) -> LayoutsOfRecord
{
    auto append = [&](LayoutKind kind) {
        const Function& user = m_program.at(m_function);
        Layout layout;
        layout.kind = kind;
        layout.module = user.module;
        layout.position = user.position;
        for (const auto& member : m_flow.at(record).members) {
            Field field;
            field.key = member.key ? member.key : m_program.keyOf(BuiltinNames::push);
            field.declared.expect(ExpectedType(TypeTable::anything));
            field.flags.add(FieldFlags::IsRequired);
            layout.fields.append(WTF::move(field));
        }
        layout.ownFieldCount = layout.fields.size();
        layout.indexFields();
        LayoutID id(m_program.layouts.size());
        m_program.layouts.append(WTF::move(layout));
        m_program.setDeclaredMembers(id, kind == LayoutKind::Record ? LayoutSets::of(id) : LayoutSetID());
        return id;
    };
    return m_layouts.ensure(m_flow.find(record), [&] { return LayoutsOfRecord { append(LayoutKind::Environment), append(LayoutKind::Record) }; }).iterator->value;
}

template<typename IDType>
uint32_t RecordListRewriter::wordFor(IDType id)
{
    if (!id)
        return Wire::none;
    constexpr size_t kind = static_cast<size_t>(remappedIDKindOf<IDType>);
    m_unit->added[kind].append(id.bits() + 1);
    return m_unit->remap->tables[kind].size + m_unit->added[kind].size() - 1;
}

uint32_t RecordListRewriter::emit(Opcode opcode, const Fields& fields, uint16_t flags)
{
    RELEASE_ASSERT(numberOfFieldWords(opcode, fields.span().data()) == fields.size());
    m_output.appendList({ static_cast<uint32_t>(opcode), m_position });
    if (hasFlagsWordOnWire(opcode))
        m_output.append(flags);
    m_output.appendVector(fields);
    return m_numberOfValues++;
}

uint32_t RecordListRewriter::emitInteger(int64_t integer)
{
    return emit(Opcode::Integer, { static_cast<uint32_t>(integer), static_cast<uint32_t>(integer >> 32) });
}

static void appendCountedForRecordLists(Vector<uint32_t, 16>& fields, std::span<const uint32_t> list)
{
    fields.append(list.size());
    fields.append(list);
}

uint32_t RecordListRewriter::emitObject(LayoutID layout, std::span<const uint32_t> listed, std::span<const uint32_t> values)
{
    Fields fields { wordFor(layout) };
    appendCountedForRecordLists(fields, listed);
    fields.append(Wire::none);
    appendCountedForRecordLists(fields, values);
    return emit(Opcode::FinishObject, { emit(Opcode::NewObject, fields) });
}

uint32_t RecordListRewriter::copy(const BodyValue& value, const Fields* variadicOperands)
{
    size_t start = m_output.size();
    std::span<const uint32_t> written = unsafeMakeSpan(value.words(), value.sizeInWords());
    m_output.append(written);
    auto rename = [&](size_t offset) {
        if (ValueID operand = ValueID::fromBits(written[offset]))
            m_output[start + offset] = renamed(operand);
    };
    uint64_t outline = outlineOfFieldsOf(value.opcode());
    size_t firstField = BodyValue::numberOfHeadWords;
    if (outline & outlineOfFieldsIsIncomplete)
        firstField += numberOfWordsInFrontOfNamedOperands(outline, written.subspan(firstField).data());
    for (uint64_t places = placesBehindNamedOperandsIn(outline); places; places >>= 8)
        rename(firstField + (places & 0xff) - 1);

    if (std::span<const ValueID> operands = value.variadicOperands(); !operands.empty()) {
        size_t first = reinterpret_cast<const uint32_t*>(operands.data()) - written.data();
        for (size_t place = 0; place < operands.size(); ++place)
            rename(first + place);
        if (variadicOperands) {
            m_output.shrink(start + first - 1);
            m_output.append(variadicOperands->size());
            m_output.appendVector(*variadicOperands);
            m_output.append(written.subspan(first + operands.size()));
        }
    }
    if (value.id() != m_forwardedCall && (recordOf(value.id()) || m_flow.recordAt(m_flow.resultOf(m_function))))
        m_output[start] &= ~Wire::StandsInTailPosition;
    return m_numberOfValues++;
}

uint32_t RecordListRewriter::requireObject(ValueID value, uint32_t word, NullishAccess access, StringID name)
{
    if (m_flow.mayBeNullish(nodeOf(value)))
        word = emit(Opcode::RequireObjectCoercible, { word, static_cast<uint32_t>(access), wordFor(name) });

    // Every use of a list comes through here. If it has reached another thread after all, that thread stops before it touches a record.
    if (GroupID group = listOf(value); group && m_program.usesThreads && !m_flow.at(group).has(Trait::MayBeShared)) {
        ValueID list = m_index->stripCasts(value);
        BlockID& checked = m_blocksOfOwnerChecks[list.index()];
        bool isMadeHere = m_index->opcodeOf(list) == Opcode::NewArray || m_index->opcodeOf(list) == Opcode::Data;
        bool isChecked = checked && (checked == m_block || (!m_index->block(checked).handler() && m_index->dominates(checked, m_block)));
        if (m_program.at(m_function).isCoroutine() || (!isMadeHere && !isChecked)) {
            emit(Opcode::CheckRecordListOwner, { word });
            checked = m_block;
        }
    }
    return word;
}

// A record in a work list is taken out soon, and then the list of the object that it names is gone through.
void RecordListRewriter::emitPrefetch(GroupID record, uint32_t field, uint32_t value)
{
    if (!m_flow.at(record).has(Trait::IsShortened))
        return;
    const auto& members = m_flow.at(m_flow.groupAt(m_flow.at(record).members[field].node)).members;
    if (size_t found = members.findIf([&](const auto& member) { return member.key && m_flow.listAt(member.node); }); found != notFound)
        emit(Opcode::PrefetchField, { value, wordFor(members[found].key) });
}

auto RecordListRewriter::emitRecord(GroupID record, LayoutID layout, std::span<const uint32_t> fields, std::span<const uint32_t> values) -> Words
{
    Words words(widthOf(record));
    for (size_t place = 0; place < fields.size(); ++place) {
        uint32_t field = fieldOf(record, m_program.at(layout).fields[fields[place]].key);
        emitPrefetch(record, field, values[place]);
        words[field] = emit(Opcode::EncodeRecordField, { values[place], wordFor(layoutsOf(record).fields), field });
    }
    return words;
}

uint32_t RecordListRewriter::emitList(GroupID group, std::span<const Words> records, std::optional<uint32_t> reused)
{
    // Both fit the cell of the array. There may be very many lists that are kept.
    unsigned numberOfWords = m_flow.at(group).has(Trait::OutlivesCalls) ? 8 : 16;
    uint32_t capacity = std::max<uint32_t>(records.size(), m_flow.at(group).has(Trait::IsAppendedTo) ? numberOfWords / widthOf(m_flow.recordsOf(group)) : 0);
    if (reused)
        emit(Opcode::RemoveRecords, { *reused, layoutWordOfList(group) }, *FlagMask::removesAll(Opcode::RemoveRecords));
    uint32_t list = reused ? *reused : emit(Opcode::NewRecordList, { layoutWordOfList(group), capacity });
    for (const Words& record : records)
        emitAppend(group, list, record);
    return list;
}

uint32_t RecordListRewriter::emitAppend(GroupID group, uint32_t list, const Words& record)
{
    Words words = widened(record, m_flow.recordsOf(group));
    if (!m_flow.recordsOf(group))
        words[0] = emit(Opcode::EncodeRecordField, { words[0], layoutWordOfList(group), 0 });
    Fields fields { list };
    appendCountedForRecordLists(fields, words.span());
    fields.append(layoutWordOfList(group));
    return emit(Opcode::AppendRecord, fields, m_flow.at(group).has(Trait::MayBeShared) ? *FlagMask::mayBeShared(Opcode::AppendRecord) : 0);
}

uint32_t RecordListRewriter::emitCount(GroupID group, uint32_t list)
{
    return emit(Opcode::CountRecords, { list, layoutWordOfList(group) }, m_flow.at(group).has(Trait::MayBeShared) ? *FlagMask::mayBeShared(Opcode::CountRecords) : 0);
}

uint32_t RecordListRewriter::emitLength(GroupID group, uint32_t list, uint32_t count)
{
    return m_flow.at(group).has(Trait::IsStoredIntoByKey) ? emit(Opcode::GetRecordListLength, { list, count }) : count;
}

auto RecordListRewriter::emitRead(GroupID group, uint32_t list, uint32_t count, uint32_t key, bool isBelowLength) -> Words
{
    uint16_t flags = m_flow.at(group).has(Trait::MayBeShared) ? *FlagMask::mayBeShared(Opcode::GetRecordWord) : 0;
    if (m_flow.at(group).has(Trait::IsStoredIntoByKey))
        flags |= *FlagMask::maySpill(Opcode::GetRecordWord);
    else if (isBelowLength)
        flags |= *FlagMask::isKnownInside(Opcode::GetRecordWord);
    Words words(widthOf(m_flow.recordsOf(group)), [&](size_t field) { return emit(Opcode::GetRecordWord, { list, count, key, layoutWordOfList(group), static_cast<uint32_t>(field) }, flags); });
    if (m_flow.recordsOf(group))
        return words;
    // Tells Link what a read outside the list gives.
    if (!isBelowLength)
        emit(Opcode::EncodeRecordField, { emit(Opcode::Undefined), layoutWordOfList(group), 0 });
    return { emit(Opcode::DecodeRecordField, { words[0], layoutWordOfList(group), 0 }) };
}

void RecordListRewriter::emitRemoval(GroupID group, uint32_t list, bool removesAll)
{
    uint16_t flags = m_flow.at(group).has(Trait::IsStoredIntoByKey) ? *FlagMask::maySpill(Opcode::RemoveRecords) : 0;
    emit(Opcode::RemoveRecords, { list, layoutWordOfList(group) }, flags | (removesAll ? *FlagMask::removesAll(Opcode::RemoveRecords) : 0));
}

bool RecordListRewriter::holdsRecordsOrLists(const DataNode& node, GroupID& next) const
{
    if (auto* array = std::get_if<DataNode::Array>(&node.cases))
        return m_flow.at(next++).has(Trait::IsList) || std::ranges::any_of(array->elements, [&](const DataNode& element) { return holdsRecordsOrLists(element, next); });
    auto* object = std::get_if<DataNode::Object>(&node.cases);
    return object && (m_flow.at(next++).has(Trait::IsRecord) || std::ranges::any_of(object->members, [&](const DataMember& member) { return holdsRecordsOrLists(member.value, next); }));
}

auto RecordListRewriter::emitData(const DataNode& node, GroupID& next, std::optional<uint32_t> reused) -> Words
{
    return WTF::switchOn(node.cases,
        [&](const DataNode::Array& array) -> Words {
            GroupID group = next++;
            Vector<Words> elements = WTF::map(array.elements, [&](const DataNode& element) { return emitData(element, next); });
            if (m_flow.at(group).has(Trait::IsList))
                return { emitList(group, elements.span(), reused) };
            Fields fields { wordFor(array.contents), 0 };
            appendCountedForRecordLists(fields, elements.map([](const Words& element) { return element.first(); }).span());
            return { emit(Opcode::NewArray, fields) };
        },
        [&](const DataNode::Object& object) -> Words {
            GroupID group = next++;
            Fields fields;
            Fields values;
            for (const DataMember& member : object.members) {
                fields.append(*m_program.at(object.layout).findField(member.key));
                values.append(emitData(member.value, next).first());
            }
            if (m_flow.at(group).has(Trait::IsRecord))
                return emitRecord(group, object.layout, fields.span(), values.span());
            return { emitObject(object.layout, fields.span(), values.span()) };
        },
        [&](const DataNode::Number& number) -> Words {
            if (JSValue boxed = jsNumber(number.value); boxed.isInt32())
                return { emitInteger(boxed.asInt32()) };
            uint64_t bits = std::bit_cast<uint64_t>(number.value);
            return { emit(Opcode::Double, { static_cast<uint32_t>(bits), static_cast<uint32_t>(bits >> 32) }) };
        },
        [&](const DataNode::String& string) -> Words { return { emit(Opcode::String, { wordFor(string.value) }) }; },
        [&](const DataNode::Boolean& boolean) -> Words { return { emit(Opcode::Boolean, { boolean.value }) }; },
        [&](const DataNode::Null&) -> Words { return { emit(Opcode::Null) }; },
        [&](const DataNode::Undefined&) -> Words { return { emit(Opcode::Undefined) }; },
        [&](const auto&) -> Words { RELEASE_ASSERT_NOT_REACHED(); });
}

bool RecordListRewriter::isRemovedIteration(ValueID iterator) const
{
    if (ValueID literal = RecordListFlow::literalTakenApartBy(*m_index, iterator))
        return std::ranges::any_of(m_index->value(literal).variadicOperands(), [&](ValueID element) { return recordOf(element); });
    return m_index->opcodeOf(iterator) == Opcode::IteratorOpen && listOf(iterator);
}

FunctionID RecordListRewriter::calleeOf(const BodyValue& value) const
{
    if (value.opcode() == Opcode::CallDirect)
        return m_flow.isFollowed(value.function()) ? value.function() : FunctionID();
    return value.opcode() == Opcode::Call || value.opcode() == Opcode::Construct ? m_flow.at(m_flow.groupAt(nodeOf(value.calleeOperand()))).function : FunctionID();
}

auto RecordListRewriter::rewriteCall(const BodyValue& call) -> Words
{
    ValueID read = RecordListFlow::methodReadOf(*m_index, call);
    if (GroupID group = read ? listOf(call.thisValueOperand()) : 0) {
        uint32_t list = renamed(read);
        if (m_index->value(read).key() == m_program.keyOf(BuiltinNames::at))
            return emitRead(group, list, emitCount(group, list), Wire::none);
        Words result;
        for (ValueID pushed : call.argumentsOperands())
            result = { emitAppend(group, list, m_values[pushed.index()]) };
        if (result.isEmpty()) {
            result = emitRead(group, list, emitCount(group, list), Wire::none);
            emitRemoval(group, list, false);
        }
        return result;
    }

    FunctionID callee = calleeOf(call);
    Fields arguments;
    for (size_t place = 0; place < call.argumentsOperands().size(); ++place) {
        size_t parameter = callee && call.opcode() != Opcode::CallDirect ? m_program.at(callee).firstParameterIndex() + place : place;
        bool isTaken = callee && parameter < m_program.at(callee).numberOfEntryParameters();
        arguments.appendVector(wordsOf(call.argumentsOperands()[place], isTaken ? m_flow.recordAt(m_flow.parameterOf(callee, parameter)) : 0));
    }
    GroupID record = recordOf(call.id());
    BodyTerminator end = m_index->terminator(m_index->blockOf(call.id()));
    if (end.kind() == TerminatorKind::ReturnCall && end.as<TerminatorKind::ReturnCall>().callOperand() == call.id() && record)
        m_forwardedCall = call.id();
    uint32_t result = copy(call, &arguments);
    if (!record || m_forwardedCall == call.id())
        return { result };
    return Words(widthOf(record), [&](size_t field) { return emit(Opcode::PropGet, { result, wordFor(m_flow.at(record).members[field].key) }); });
}

auto RecordListRewriter::rewriteOperation(const BodyValue& value) -> Words
{
    ValueID subject = numberOfNamedOperandsOf(value.opcode()) ? value.operand(0) : ValueID();
    GroupID record = subject ? recordOf(subject) : 0;
    GroupID group = subject ? listOf(subject) : 0;
    switch (value.opcode()) {
    case Opcode::NewObject:
        if (GroupID made = recordOf(value.id()))
            return emitRecord(made, value.layout(), value.as<Opcode::NewObject>().fields(), WTF::map(value.variadicOperands(), [&](ValueID field) { return renamed(field); }).span());
        break;
    case Opcode::NewArray:
        if (GroupID made = listOf(value.id()))
            return { emitList(made, WTF::map(value.variadicOperands(), [&](ValueID element) { return m_values[element.index()]; }).span(), listReusedBy(value.id())) };
        if (ValueID user = m_index->onlyUsingValue(value.id()); user && isRemovedIteration(user))
            return { };
        break;
    case Opcode::Data:
        if (GroupID first = m_flow.firstGroupOfData(m_function, value.id()), next = first; first && holdsRecordsOrLists(m_program.at(value.data()).root, next))
            return emitData(m_program.at(value.data()).root, first, listReusedBy(value.id()));
        break;

    case Opcode::NarrowByField:
    case Opcode::NarrowByTest:
        if (record || group || recordOf(value.operand(1)))
            return m_values[subject.index()];
        break;
    case Opcode::RequireObjectCoercible:
        if (record)
            copy(value);
        [[fallthrough]];
    case Opcode::Convert:
    case Opcode::Upcast:
    case Opcode::FinishObject:
        if (record)
            return m_values[subject.index()];
        break;
    case Opcode::TypeTest:
        if (record && !m_flow.mayBeNullish(nodeOf(subject)))
            return { emit(Opcode::Boolean, { false }) };
        break;
    case Opcode::ToBoolean:
        if (record)
            return { emit(Opcode::LogicalNot, { emit(Opcode::TypeTest, { renamed(subject), wordFor(TypeID(TypeArena::fromPrimitives(Primitive::Undefined | Primitive::Null))) }) }) };
        break;

    case Opcode::PropGet: {
        if (!record && !group)
            break;
        uint32_t field = record ? fieldOf(record, value.key()) : 0;
        // Each read has a check of its own, which keeps the pure decoding from being hoisted to where the record may be missing.
        uint32_t word = requireObject(subject, m_values[subject.index()][field], NullishAccess::Read, m_program.at(value.key()).text);
        if (group)
            return { value.key() == m_program.keyOf(BuiltinNames::length) ? emitLength(group, word, emitCount(group, word)) : word };
        uint32_t held = emit(Opcode::DecodeRecordField, { word, wordFor(layoutsOf(record).fields), field });
        const Layout& written = m_program.at(m_flow.at(record).layout);
        TypeID declared = written.fields[*written.findField(value.key())].declared.written();
        if (m_program.at(declared).isAnything())
            return { held };
        return { emit(Opcode::Convert, { held, wordFor(declared), Wire::none, static_cast<uint32_t>(PositionFlags::IsExpected), static_cast<uint32_t>(IllTypedCause::None) }) };
    }
    case Opcode::PropSet:
        if (!group)
            break;
        emitRemoval(group, requireObject(subject, renamed(subject), NullishAccess::Write, m_program.at(value.key()).text), true);
        return { };
    case Opcode::ElemGet: {
        if (!group)
            break;
        uint32_t list = requireObject(subject, renamed(subject), NullishAccess::Read);
        Words words = emitRead(group, list, emitCount(group, list), renamed(value.propertyOperand()));
        if (m_flow.recordsOf(group) && m_index->opcodeOf(value.propertyOperand()) == Opcode::Integer && !m_index->value(value.propertyOperand()).integer()) {
            for (uint32_t field = 0; field < words.size(); ++field)
                emitPrefetch(m_flow.recordsOf(group), field, words[field]);
        }
        return words;
    }
    case Opcode::ElemSet: {
        if (!group)
            break;
        Fields fields { requireObject(subject, renamed(subject), NullishAccess::Write), renamed(value.propertyOperand()) };
        appendCountedForRecordLists(fields, wordsOf(value.valueOperand(), m_flow.recordsOf(group)).span());
        fields.append(layoutWordOfList(group));
        emit(Opcode::PutRecord, fields);
        return { };
    }
    case Opcode::Call:
    case Opcode::CallDirect:
    case Opcode::Construct:
        return rewriteCall(value);

    case Opcode::IteratorOpen:
        if (!isRemovedIteration(value.id()))
            break;
        return group ? Words { requireObject(subject, renamed(subject), NullishAccess::Iterate), emitInteger(0) } : Words { };
    case Opcode::IteratorResume: {
        if (!isRemovedIteration(subject))
            break;
        if (ValueID literal = RecordListFlow::literalTakenApartBy(*m_index, subject))
            return m_values[m_index->value(literal).variadicOperands()[*value.as<Opcode::IteratorResume>().stepIndex()].index()];
        CountedLoop& loop = m_loops[m_index->blockOf(value.id()).index()];
        loop.count = emitCount(group, renamed(subject));
        return { emit(Opcode::Less, { loop.position, emitLength(group, renamed(subject), loop.count) }) };
    }
    case Opcode::IteratorClose:
        if (isRemovedIteration(subject))
            return { };
        break;
    case Opcode::ResultAt:
        if (m_index->opcodeOf(subject) != Opcode::IteratorResume || !isRemovedIteration(m_index->value(subject).iteratorOperand()))
            break;
        if (m_loops[m_index->blockOf(subject).index()].step == subject)
            return { };
        return value.index() == static_cast<uint32_t>(IteratorResumeResult::Value) ? m_values[subject.index()] : Words { emit(Opcode::Boolean, { false }) };
    default:
        break;
    }
    return { copy(value) };
}

void RecordListRewriter::emitTarget(BlockID from, BlockID to, std::span<const ValueID> arguments, std::span<const uint32_t> proofs)
{
    Fields passed;
    if (const CountedLoop& loop = m_loops[to.index()]; loop.step)
        passed.append(m_index->isInLoop(from, m_index->loopOf(to)) ? loop.next : m_values[m_index->value(loop.step).iteratorOperand().index()].last());
    for (uint32_t place = 0; place < arguments.size(); ++place)
        passed.appendVector(wordsOf(arguments[place], recordOf(m_index->block(to).parameter(place))));
    m_output.appendList({ m_blocks[to.index()], static_cast<uint32_t>(passed.size()), static_cast<uint32_t>(proofs.size()) });
    m_output.appendVector(passed);
    m_output.append(proofs);
}

void RecordListRewriter::rewriteTerminator(const BodyBlock& block)
{
    BodyTerminator end = block.terminator();
    ValueID operand;
    end.forEachOperand([&](ValueID only, uint32_t) { operand = only; });
    m_position = end.position();
    auto emitHead = [&](TerminatorKind kind, uint32_t value) { m_output.appendList({ static_cast<uint32_t>(kind), end.position(), end.numberOfTargets(), value }); };

    if (end.kind() == TerminatorKind::ReturnCall && operand == m_forwardedCall) {
        emitHead(TerminatorKind::ReturnCall, renamed(operand));
        m_output.append(0);
        return;
    }
    if (end.kind() == TerminatorKind::Return || end.kind() == TerminatorKind::ReturnCall) {
        if (GroupID record = m_flow.recordAt(m_flow.resultOf(m_function)))
            return emitHead(TerminatorKind::Return, emitObject(layoutsOf(record).result, Words(widthOf(record), [](size_t field) { return static_cast<uint32_t>(field); }).span(), wordsOf(operand, record).span()));
        if (operand && RecordListFlow::methodReadOf(*m_index, m_index->value(operand)) && listOf(m_index->value(operand).thisValueOperand()))
            return emitHead(TerminatorKind::Return, renamed(operand));
    }
    if (ValueID step = m_loops[block.id().index()].step) {
        emitHead(TerminatorKind::Branch, renamed(step));
        for (unsigned target : { 1, 0 })
            emitTarget(block.id(), end.targets()[target].block(), end.targets()[target].arguments(), { });
        return;
    }

    size_t firstField = m_output.size() + BodyTerminator::numberOfHeadWords;
    m_output.append(unsafeMakeSpan(end.words(), BodyTerminator::numberOfHeadWords + numberOfFieldWords(end.kind(), end.fieldWords().words())));
    if (operand)
        m_output[firstField] = renamed(operand);
    uint32_t targetIndex = 0;
    for (BodyTarget target : end.targets()) {
        Vector<ValueID, 8> arguments(target.arguments());
        bool keepsProofs = true;
        for (uint32_t proof = 0; proof < target.proofs().size(); ++proof) {
            BodyEdgeResult result = *m_index->edgeResult(end, targetIndex, target, proof);
            arguments.append(result.subject);
            keepsProofs &= !recordOf(result.parameter);
        }
        emitTarget(block.id(), target.block(), keepsProofs ? target.arguments() : arguments.span(), keepsProofs ? target.proofs() : std::span<const uint32_t>());
        ++targetIndex;
    }
}

void RecordListRewriter::rewriteBlock(const BodyBlock& block)
{
    m_block = block.id();
    size_t head = m_output.size();
    m_output.append(unsafeMakeSpan(block.words(), BodyBlock::numberOfHeadWords));
    auto setInHead = [&](size_t byteOffset, uint32_t word) { m_output[head + byteOffset / sizeof(uint32_t)] = word; };
    if (block.subject())
        setInHead(offsetof(Wire::BlockHead, subject), renamed(block.subject()));

    uint32_t firstParameter = m_numberOfValues;
    auto addParameter = [&](uint32_t type) {
        m_output.append(type);
        return m_numberOfValues++;
    };
    if (CountedLoop& loop = m_loops[block.id().index()]; loop.step)
        loop.position = addParameter(Wire::none);
    for (uint32_t place = 0; place < block.numberOfParameters(); ++place) {
        GroupID record = recordOf(block.parameter(place));
        uint32_t type = record && block.parameterType(place) ? wordFor(TypeID(TypeTable::anything)) : *block.parameterValue(place).words();
        m_values[block.parameter(place).index()] = Words(widthOf(record), [&](size_t) { return addParameter(type); });
    }
    setInHead(offsetof(Wire::BlockHead, parameterCount), m_numberOfValues - firstParameter);

    BodyTarget handler = block.handler();
    Vector<ValueID, 8> arguments(handler ? handler.arguments() : std::span<const ValueID>());
    while (handler && m_blocks[handler.block().index()] == Wire::none) {
        BodyBlock cleanup = m_index->block(handler.block());
        handler = cleanup.handler();
        Vector<ValueID, 8> passedOn(handler ? handler.arguments() : std::span<const ValueID>());
        for (ValueID& argument : passedOn) {
            if (std::optional<uint32_t> place = cleanup.indexOfParameter(argument))
                argument = arguments[*place];
        }
        arguments = WTF::move(passedOn);
    }
    setInHead(offsetof(Wire::BlockHead, hasHandler), !!handler);
    if (handler)
        emitTarget(block.id(), handler.block(), arguments.span(), { });

    uint32_t firstValue = m_numberOfValues;
    if (std::optional<BodyIncomingEdge> edge = m_index->onlyIncomingEdge(block.id()); edge && m_loops[edge->from.index()].step && m_index->terminator(edge->from).targets()[1].block() == block.id()) {
        CountedLoop& loop = m_loops[edge->from.index()];
        ValueID iterator = m_index->value(loop.step).iteratorOperand();
        Words element = emitRead(listOf(iterator), renamed(iterator), loop.count, loop.position, true);
        for (uint32_t result = loop.step.index() + 1; result < m_index->block(edge->from).endOfValues().index(); ++result)
            m_values[result] = element;
        loop.next = emit(Opcode::Increment, { loop.position });
    }
    for (BodyValue value : block.values()) {
        m_position = value.position();
        m_values[value.id().index()] = rewriteOperation(value);
    }
    for (const auto& list : std::ranges::equal_range(m_flow.listsOfTurns(), m_function.index(), { }, [](const auto& each) { return each.function.index(); })) {
        if (list.preheader == block.id())
            m_values[list.made.index()] = { emitList(listOf(list.made), { }) };
    }
    rewriteTerminator(block);
    setInHead(offsetof(Wire::BlockHead, valueCount), m_numberOfValues - firstValue);
}

bool RecordListRewriter::needsRewriting() const
{
    for (uint32_t number = 0; number < m_index->numberOfValues(); ++number) {
        ValueID value(number);
        if (recordOf(value) || listOf(value))
            return true;
        if (GroupID next = m_index->opcodeOf(value) == Opcode::Data ? m_flow.firstGroupOfData(m_function, value) : 0; next && holdsRecordsOrLists(m_program.at(m_index->value(value).data()).root, next))
            return true;
        // It may pass undefined for a record.
        FunctionID callee = m_index->isParameter(value) ? FunctionID() : calleeOf(m_index->value(value));
        for (unsigned parameter = 0; callee && parameter < m_program.at(callee).numberOfEntryParameters(); ++parameter) {
            if (m_flow.recordAt(m_flow.parameterOf(callee, parameter)))
                return true;
        }
    }
    return false;
}

Body RecordListRewriter::rewriteBody()
{
    const UnitIDRemap& unit = m_program.at(m_function).body.unit();
    m_unit = &m_units.ensure(&unit, [&] { return ExtendedUnit { makeUniqueWithoutFastMallocCheck<UnitIDRemap>(unit), { } }; }).iterator->value;
    m_values.fill({ }, m_index->numberOfValues());
    m_blocksOfOwnerChecks.fill({ }, m_index->numberOfValues());
    m_loops.fill({ }, m_index->numberOfBlocks());
    m_blocks.fill(Wire::none, m_index->numberOfBlocks());
    m_numberOfValues = 0;
    m_forwardedCall = { };

    Vector<BodyBlock> kept;
    for (uint32_t number = 0; number < m_index->numberOfBlocks(); ++number) {
        BodyBlock block = m_index->block(BlockID(number));
        if (!m_index->isReachable(block.id()) || (block.role() == BlockRole::IterationCleanup && isRemovedIteration(block.subject())))
            continue;
        m_blocks[number] = kept.size();
        kept.append(block);
        for (BodyValue value : block.values()) {
            if (value.opcode() == Opcode::IteratorResume && listOf(value.iteratorOperand()))
                m_loops[number].step = value.id();
        }
    }
    for (const BodyBlock& block : kept)
        rewriteBlock(block);
    m_program.rewrittenBodies.words.append(std::exchange(m_output, { }));
    return Body(m_program.rewrittenBodies.words.last().span(), kept.size(), m_numberOfValues, *m_unit->remap);
}

void RecordListRewriter::run()
{
    Vector<std::pair<FunctionID, Body>> rewritten;
    for (uint32_t index = 0; index < m_program.functions.size(); ++index) {
        m_function = FunctionID(index);
        m_index = m_bodies.find(m_function);
        if (m_flow.isFollowed(m_function) && needsRewriting())
            rewritten.append({ m_function, rewriteBody() });
    }

    DeclaredType word { ExpectedType(TypeTable::anything) };
    for (auto& [id, body] : rewritten) {
        Function& function = m_program.at(id);
        m_bodies.forget(id);
        function.body = body;
        auto written = std::exchange(function.parameters, { });
        for (size_t place = 0; place < written.size(); ++place) {
            GroupID record = m_flow.recordAt(m_flow.parameterOf(id, function.firstParameterIndex() + place));
            for (unsigned count = widthOf(record); count--;)
                function.parameters.append(record ? word : written[place]);
        }
        if (m_flow.recordAt(m_flow.resultOf(id)))
            function.results[0] = word;
    }

    for (ExtendedUnit& unit : m_units.values()) {
        for (size_t kind = 0; kind < numberOfRemappedIDKinds; ++kind) {
            if (unit.added[kind].isEmpty())
                continue;
            IDRemapTable& table = unit.remap->tables[kind];
            Vector<uint32_t> entries(unsafeMakeSpan(table.entries, table.size));
            entries.appendVector(unit.added[kind]);
            table = { entries.span().data(), entries.size() };
            m_program.rewrittenBodies.words.append(WTF::move(entries));
        }
        m_program.rewrittenBodies.units.append(WTF::move(unit.remap));
    }
}

} // anonymous namespace

bool inlineRecordsIntoLists(Program& program, BodyIndexTable& bodies, BuildContext& build)
{
    if (program.admitsInspector || program.admitsReplacedBuiltins || program.testsReplaceBuiltins() || !program.moduleInstances.isEmpty())
        return false;
    if (std::ranges::any_of(program.modules, [](const Module& module) { return module.flags.containsAny({ ModuleFlags::MayBeMocked, ModuleFlags::IsReloadable }); }))
        return false;
    RecordListFlow flow(program, bodies);
    if (!flow.run())
        return false;
    RecordListRewriter(program, bodies, flow).run();
    program.types.reserveMembersOfLayoutSets(static_cast<uint32_t>(program.layouts.size()));
    program.indexClasses();
    program.indexNames(build.parallelLoops());
    return true;
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
