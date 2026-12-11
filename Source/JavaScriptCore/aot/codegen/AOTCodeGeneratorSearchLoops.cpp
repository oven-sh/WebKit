/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTCodeGenerator.h"

#if ENABLE(AOT)

#include "AOTArrayStorageForms.h"
#include "AOTElementAccessEmitter.h"
#include "AOTImageText.h"
#include "AOTOperationContext.h"
#include "AOTOperationEmitter.h"
#include "AOTStringEmitter.h"
#include "JSString.h"
#include <algorithm>
#include <ranges>

namespace JSC { namespace AOT { namespace Typed {

struct SearchLoop {
    ValueID counter;
    ValueID bound;
    ValueID array;
    ValueID sought;
    ValueID equality;
    bool isBoundedByLength { false };
    bool isKnownArray { false };
    bool isStrict { false };
    bool skipsOtherValues { false };
};

static constexpr int64_t fewestElementsSkipped = 4;
static constexpr int64_t mostElementsSkipped = 1 << 20;

class SearchLoopFinder {
public:
    SearchLoopFinder(const CodeGenerator& generator, BlockID header)
        : m_generator(generator)
        , m_code(generator.code())
        , m_header(header)
    {
    }

    std::optional<SearchLoop> find();

private:
    const Operation& at(ValueID value) const { return m_code.at(value); }
    bool isPlainBlock(BlockID id) const
    {
        const Block& block = m_code.at(id);
        return m_code.isReached(id) && block.frequency == BlockFrequency::Normal && !m_code.handlerOf(id) && !block.subject && !block.isEntry && !block.isHandlerBlock();
    }
    bool isAvailableBefore(ValueID value) const { return m_code.isConstant(value) || (!m_blocks.contains(m_code.blockOf(value)) && m_generator.m_values[value.index()]); }
    ValueID withoutNames(ValueID value) const
    {
        while (!m_code.isConstant(value)) {
            if (isName(at(value).opcode)) {
                value = at(value).operand(0);
                continue;
            }
            size_t place = m_passedArguments.findIf([&](const std::pair<ValueID, ValueID>& passed) { return passed.first == value; });
            if (place == notFound)
                break;
            value = m_passedArguments[place].second;
        }
        return value;
    }
    static bool isName(Opcode opcode)
    {
        static constexpr OpcodeSet names { Opcode::Narrowed, Opcode::Unbox, Opcode::Box, Opcode::WidenInteger, Opcode::NarrowInteger };
        return names.contains(opcode);
    }
    bool addOperation(ValueID);
    const Edge* findNextEdge(const Terminator&);
    bool passArguments(const Edge&);
    bool passesParametersOn(const Edge& backEdge) const;

    static constexpr unsigned mostBlocks = 10;
    const CodeGenerator& m_generator;
    const Code& m_code;
    BlockID m_header;
    Vector<BlockID, mostBlocks> m_blocks;
    Vector<std::pair<ValueID, ValueID>, 4> m_passedArguments;
    Vector<ValueID, 4> m_testedValues;
    ValueID m_length;
    ValueID m_test;
    ValueID m_element;
    ValueID m_increment;
    SearchLoop m_found;
};

bool SearchLoopFinder::addOperation(ValueID value)
{
    const Operation& operation = at(value);
    auto setOnce = [&](ValueID& place) {
        return !std::exchange(place, value);
    };
    switch (operation.opcode) {
    case Opcode::LoopHint:
        return !operation.throwsOwedError();
    case Opcode::CheckProof:
    case Opcode::TypeTest:
        return true;
    case Opcode::GetArrayLength:
        return setOnce(m_length);
    case Opcode::Less:
        return operation.form() == OperatorForm::Integers && setOnce(m_test);
    case Opcode::Increment:
        return operation.form() == OperatorForm::Integers && setOnce(m_increment);
    case Opcode::GetArrayElement:
        return (operation.arrayStorage() == ArrayStorage::Contiguous || operation.arrayStorage() == ArrayStorage::Other) && setOnce(m_element);
    case Opcode::Eq:
    case Opcode::StrictEq: {
        static constexpr uint16_t strings = Primitive::AnyString;
        if (!m_element || !setOnce(m_found.equality))
            return false;
        ValueID left = withoutNames(operation.leftOperand());
        ValueID right = withoutNames(operation.rightOperand());
        if (left != m_element && right != m_element)
            return false;
        m_found.sought = left == m_element ? right : left;
        m_found.isStrict = operation.opcode == Opcode::StrictEq;
        return m_generator.typeOf(left).primitives & m_generator.typeOf(right).primitives & strings;
    }
    default:
        return isName(operation.opcode);
    }
}

const Edge* SearchLoopFinder::findNextEdge(const Terminator& terminator)
{
    if (terminator.kind == TerminatorKind::Jump)
        return &m_code.at(terminator.next());
    if (terminator.kind != TerminatorKind::Branch)
        return nullptr;
    ValueID condition = withoutNames(terminator.conditionOperand());
    if (condition == m_test)
        return &m_code.at(terminator.taken());
    if (condition == m_found.equality)
        return &m_code.at(terminator.notTaken());
    if (m_code.isConstant(condition) || at(condition).opcode != Opcode::TypeTest || !m_blocks.contains(m_code.blockOf(condition)))
        return nullptr;
    uint16_t testedStrings = m_generator.m_inputs.types.at(at(condition).testedType()).primitives & Primitive::AnyString;
    if (testedStrings && testedStrings != Primitive::AnyString)
        return nullptr;
    m_testedValues.append(withoutNames(at(condition).operand(0)));
    return &m_code.at(testedStrings ? terminator.taken() : terminator.notTaken());
}

bool SearchLoopFinder::passArguments(const Edge& edge)
{
    std::span<const ValueID> parameters = m_code.at(edge.to).parameters();
    if (edge.arguments().size() != parameters.size())
        return false;
    for (size_t index = 0; index < parameters.size(); ++index)
        m_passedArguments.append({ parameters[index], edge.arguments()[index] });
    return true;
}

bool SearchLoopFinder::passesParametersOn(const Edge& backEdge) const
{
    std::span<const ValueID> parameters = m_code.at(m_header).parameters();
    if (backEdge.arguments().size() != parameters.size())
        return false;
    for (size_t index = 0; index < parameters.size(); ++index) {
        ValueID expected = parameters[index] == m_found.counter ? m_increment : parameters[index];
        if (withoutNames(backEdge.arguments()[index]) != expected || m_generator.isCarriedBoxed(parameters[index]))
            return false;
    }
    return true;
}

std::optional<SearchLoop> SearchLoopFinder::find()
{
    const Edge* edge = nullptr;
    for (BlockID id = m_header; !edge || id != m_header; id = edge->to) {
        const Block& block = m_code.at(id);
        if (m_blocks.size() == mostBlocks || !isPlainBlock(id) || m_blocks.contains(id) || (edge && (block.isLoopHead || !passArguments(*edge))))
            return std::nullopt;
        m_blocks.append(id);
        for (ValueID value : m_code.valuesOf(block)) {
            if (!addOperation(value))
                return std::nullopt;
        }
        edge = findNextEdge(block.terminator);
        if (!edge)
            return std::nullopt;
    }
    bool testsOtherValue = std::ranges::any_of(m_testedValues, [&](ValueID tested) { return tested != m_element && tested != m_found.sought; });
    if (!m_test || !m_found.equality || !m_increment || testsOtherValue)
        return std::nullopt;
    m_found.skipsOtherValues = m_found.isStrict && m_testedValues.isEmpty();
    const Operation& test = at(m_test);
    const Operation& element = at(m_element);
    m_found.counter = withoutNames(test.leftOperand());
    m_found.bound = withoutNames(test.rightOperand());
    m_found.array = element.arrayOperand();
    ValueID array = withoutNames(m_found.array);
    m_found.isBoundedByLength = m_length && m_found.bound == m_length && withoutNames(at(m_length).arrayOperand()) == array;
    bool hasCounter = std::ranges::contains(m_code.at(m_header).parameters(), m_found.counter) && m_generator.m_values[m_found.counter.index()] && withoutNames(element.positionOperand()) == m_found.counter
        && withoutNames(at(m_increment).operand(0)) == m_found.counter;
    if (!hasCounter || !passesParametersOn(*edge))
        return std::nullopt;
    auto isInteger = [&](ValueID value) {
        Representation representation = at(value).representation;
        return representation == Representation::Int32 || representation == Representation::Int64;
    };
    auto isBoxedOrCell = [&](ValueID value) {
        Representation representation = at(value).representation;
        return representation == Representation::JSValue || representation == Representation::Cell;
    };
    if (!isInteger(m_found.counter) || (!m_found.isBoundedByLength && (!isInteger(m_found.bound) || !isAvailableBefore(m_found.bound))))
        return std::nullopt;
    if (!isAvailableBefore(m_found.array) || !isBoxedOrCell(m_found.array))
        return std::nullopt;
    m_found.isKnownArray = element.level() == KnowledgeLevel::Proven && m_generator.typeOf(m_found.array).isObject();
    if (!isAvailableBefore(m_found.sought) || !isBoxedOrCell(m_found.sought))
        return std::nullopt;
    return m_found;
}

class SearchLoopEmitter final : public OperationEmitter {
public:
    SearchLoopEmitter(CodeGenerator& generator, const SearchLoop& loop)
        : OperationEmitter(generator)
        , m_loop(loop)
    {
    }

    void emit(LValue first, LBasicBlock written, LValue counterOfWritten);

private:
    LValue cellOf(ValueID value)
    {
        LValue lowered = get(value).value;
        m_out.clearDeclaredAccesses();
        return lowered;
    }
    LValue widen(LValue integer) { return integer->type() == Machine::Int32 ? m_out.signExt32To64(integer) : integer; }
    void branchOrLeave(Condition condition, LBasicBlock left)
    {
        LBasicBlock holds = newBlock();
        m_out.branch(condition.value(), normalEdge(holds), unlikelyEdge(left));
        m_out.appendTo(holds);
    }
    Word32 loadFlags(Pointer text) { return loadField<Word32>(text, m_heaps.StringImpl_hashAndFlags); }
    Word32 loadLength(Pointer text) { return loadField<Word32>(text, m_heaps.StringImpl_length); }

    const SearchLoop& m_loop;
};

void SearchLoopEmitter::emit(LValue first, LBasicBlock written, LValue counterOfWritten)
{
    build().statistics().count(StatisticID::SearchLoops);
    m_out.clearDeclaredAccesses();
    m_out.setOrigin(Machine::Origin());
    LBasicBlock unchanged = newBlock();
    LBasicBlock left = newBlock();
    LBasicBlock done = newBlock();
    LBasicBlock iteration = newBlock();
    LBasicBlock next = newBlock();
    LBasicBlock again = newBlock();
    ElementAccessEmitter& elements = emitter<ElementAccessEmitter>();

    Boxed list(cellOf(m_loop.array));
    CellPointer array = unboxCell(list);
    if (!m_loop.isKnownArray) {
        branchOrLeave(isCellAndNotEmpty(list), unchanged);
        branchOrLeave(hasCellType(array, ArrayType), unchanged);
    }
    ArrayElements storage = elements.elementsOf(array);
    LValue limit = m_out.zeroExt(elements.publicLengthAsWord(storage).value(), Machine::Int64);
    if (!m_loop.isBoundedByLength) {
        LValue bound = widen(cellOf(m_loop.bound));
        limit = m_out.select(m_out.lessThan(bound, limit), bound, limit);
    }
    LValue firstIndex = widen(first);
    branchOrLeave(Condition(m_out.greaterThanOrEqual(m_out.sub(limit, firstIndex), m_out.constInt64(fewestElementsSkipped))), unchanged);
    if (typeOf(m_loop.counter).integers.minimum < 0)
        branchOrLeave(Condition(m_out.greaterThanOrEqual(firstIndex, m_out.constInt64(0))), unchanged);
    branchOrLeave(elements.hasArrayStorage(array, ArrayStorage::Contiguous), unchanged);
    Boxed sought(cellOf(m_loop.sought));
    branchOrLeave(isCellAndNotEmpty(sought), unchanged);
    branchOrLeave(hasCellType(unboxCell(sought), StringType), unchanged);
    Pointer soughtText = loadField<Pointer>(unboxCell(sought), m_heaps.JSString_value);
    branchOrLeave(hasNoBits(soughtText, JSString::isRopeInPointer), unchanged);
    Word32 soughtLength = loadLength(soughtText);
    Word32 soughtFlags = bitAnd(loadFlags(soughtText), word32(flagsOfUniqueTexts));
    LValue farthest = m_out.add(firstIndex, m_out.constInt64(mostElementsSkipped));
    limit = m_out.select(m_out.lessThan(limit, farthest), limit, farthest);
    LValue index = m_out.phiIn(iteration, Machine::Int64);
    m_out.upsilon(firstIndex, index);
    m_out.jump(normalEdge(iteration));

    m_out.appendTo(iteration);
    Boxed element(m_out.load64(elements.elementOfStorage(ArrayStorage::Contiguous, storage.butterfly.value(), index)));
    LBasicBlock isPresentCell = newBlock();
    LBasicBlock isString = newBlock();
    LBasicBlock isNoCell = m_loop.skipsOtherValues ? newBlock() : left;
    LBasicBlock mayShareText = newBlock();
    m_out.branch(isCellAndNotEmpty(element).value(), normalEdge(isPresentCell), unlikelyEdge(isNoCell));
    if (m_loop.skipsOtherValues) {
        m_out.appendTo(isNoCell);
        m_out.branch(m_out.isZero64(element.value()), unlikelyEdge(left), normalEdge(next));
    }
    m_out.appendTo(isPresentCell);
    m_out.branch(hasCellType(unboxCell(element), StringType).value(), normalEdge(isString), unlikelyEdge(m_loop.skipsOtherValues ? next : left));
    m_out.appendTo(isString);
    Pointer text = loadField<Pointer>(unboxCell(element), m_heaps.JSString_value);
    branchOrLeave(hasNoBits(text, JSString::isRopeInPointer), left);
    branchOrLeave(notEqual(text, soughtText), left);
    m_out.branch(m_out.testIsZero32(loadFlags(text).value(), soughtFlags.value()), normalEdge(mayShareText), normalEdge(next));
    m_out.appendTo(mayShareText);
    m_out.branch(equal(loadLength(text), soughtLength).value(), unlikelyEdge(left), normalEdge(next));

    m_out.appendTo(next);
    LValue nextIndex = m_out.add(index, 1);
    m_out.branch(m_out.lessThan(nextIndex, limit), normalEdge(again), unlikelyEdge(done));
    m_out.appendTo(again);
    m_out.upsilon(nextIndex, index);
    m_out.jump(normalEdge(iteration));

    auto leave = [&](LBasicBlock from, LValue counter) {
        m_out.appendTo(from);
        m_out.upsilon(first->type() == counter->type() ? counter : m_out.castToInt32(counter), counterOfWritten);
        m_out.jump(normalEdge(written));
    };
    leave(done, nextIndex);
    leave(left, index);
    leave(unchanged, first);
}

bool CodeGenerator::carriesBesideParameters(BlockID head) const
{
    auto isAtHead = [&](const auto& carried) { return carried.block == head; };
    return std::ranges::any_of(m_listStorages, [&](const ListStorage& storage) { return !storage.isBehindCall && isAtHead(storage); })
        || std::ranges::any_of(m_loopCarriedStrings, [&](const LoopCarriedString& string) { return string.head == head; })
        || std::ranges::any_of(m_loopCarriedTables, isAtHead) || std::ranges::any_of(m_carriedSubstrings, isAtHead)
        || m_firstLoopCarriedNumbers.contains(head.index());
}

void CodeGenerator::tryEmitSearchLoop(BlockID header)
{
    if (m_keepsValuesInHeapFrame || (m_followsNumbersOutOfBytes && !m_followsMarkers) || m_interleaving || m_headOfTurnsLaidOut || m_checksEffects)
        return;
    if (carriesBesideParameters(header))
        return;
    std::optional<SearchLoop> loop = SearchLoopFinder(*this, header).find();
    if (!loop)
        return;
    LValue first = m_values[loop->counter.index()];
    LBasicBlock writtenHeader = m_out.newBlock();
    LBasicBlock written = m_out.newBlock();
    LValue counterOfWritten = m_out.phiIn(written, first->type());
    std::span<const ValueID> parameters = code().at(header).parameters();
    Vector<LValue, 4> phis;
    for (ValueID parameter : parameters) {
        LValue phi = m_values[parameter.index()];
        phis.append(phi ? m_out.phiIn(writtenHeader, phi->type()) : nullptr);
    }
    m_out.appendTo(blockFor(header));
    {
        ValueContext equality = contextOf(code().blockOf(loop->equality), loop->equality);
        SetForScope<const OperationContext*> whileSearching(m_operation, &equality);
        SearchLoopEmitter(*this, *loop).emit(first, written, counterOfWritten);
    }
    if (m_hasFailed)
        return;
    m_out.appendTo(written);
    for (size_t index = 0; index < parameters.size(); ++index) {
        LValue& value = m_values[parameters[index].index()];
        if (!phis[index])
            continue;
        m_out.upsilon(parameters[index] == loop->counter ? counterOfWritten : value, phis[index]);
        value = phis[index];
    }
    m_out.jump(normalEdge(writtenHeader));
    m_blocks[header.index()] = writtenHeader;
}

// `while (i < end && isLetter(text.charCodeAt(i))) i++;` It runs one turn on paper for each code unit, to learn for which of them a turn only steps the position.
class ScanLoopFinder {
public:
    ScanLoopFinder(CodeGenerator& generator, BlockID header)
        : m_generator(generator)
        , m_code(generator.code())
        , m_header(header)
    {
    }

    std::optional<CodeGenerator::ScanLoop> find();

private:
    // The position is taken to be in [0, bound) for every bound that it is compared with.
    enum class Kind : uint8_t { Unknown, Number, Position, NextPosition, Invariant };
    struct Known {
        Kind kind { Kind::Unknown };
        int64_t number { 0 };
        ValueID invariant { };
    };

    Known knownOf(ValueID) const;
    Known evaluate(const Operation&, int64_t unit);
    const Edge* findNextEdge(const Terminator&) const;
    bool turnOnlySteps(int64_t unit);

    CodeGenerator& m_generator;
    const Code& m_code;
    BlockID m_header;
    Vector<std::pair<ValueID, Known>, 32> m_known;
    CodeGenerator::ScanLoop m_found;
};

ScanLoopFinder::Known ScanLoopFinder::knownOf(ValueID value) const
{
    if (!value)
        return { };
    if (const Operation& operation = m_code.at(value); m_code.isConstant(value)) {
        if (operation.opcode == Opcode::Boolean)
            return { Kind::Number, operation.boolean() };
        return operation.opcode == Opcode::Integer && isRepresentableAs<int32_t>(operation.integer()) ? Known { Kind::Number, operation.integer() } : Known();
    }
    for (const auto& [defined, known] : m_known | std::views::reverse) {
        if (defined == value)
            return known;
    }
    return m_generator.m_values[value.index()] && m_generator.blockDominates(m_code.blockOf(value), m_header) ? Known { Kind::Invariant, 0, value } : Known();
}

ScanLoopFinder::Known ScanLoopFinder::evaluate(const Operation& operation, int64_t unit)
{
    static constexpr OpcodeSet names { Opcode::Narrowed, Opcode::WidenInteger, Opcode::NarrowInteger };
    static constexpr OpcodeSet operators = allRelations | allEqualities | OpcodeSet { Opcode::BitOr, Opcode::BitAnd, Opcode::URShift, Opcode::Add, Opcode::Sub, Opcode::Increment };
    Opcode opcode = operation.opcode;
    if (names.contains(opcode))
        return knownOf(operation.operand(0));
    if (opcode == Opcode::LogicalNot || (opcode == Opcode::ToNumber && operation.form() == OperatorForm::Booleans)) {
        Known truth = knownOf(operation.operand(0));
        return truth.kind == Kind::Number ? Known { Kind::Number, opcode == Opcode::LogicalNot ? !truth.number : truth.number } : Known();
    }
    if (opcode == Opcode::GetStringCodeUnit) {
        ValueID string = operation.stringOperand();
        if (knownOf(string).invariant != string || m_code.at(string).opcode != Opcode::FlattenString || m_generator.mayStayRope(string))
            return { };
        if (knownOf(operation.positionOperand()).kind != Kind::Position || (m_found.string && m_found.string != string))
            return { };
        m_found.string = string;
        return { Kind::Number, unit };
    }
    if (!operators.contains(opcode) || operation.form() != OperatorForm::Integers)
        return { };

    Known left = knownOf(operation.operand(0));
    Known right = opcode == Opcode::Increment ? Known { Kind::Number, 1 } : knownOf(operation.operand(1));
    if (right.kind == Kind::Position && (opcode == Opcode::LessEq || opcode == Opcode::Greater)) {
        std::swap(left, right);
        opcode = opcode == Opcode::LessEq ? Opcode::GreaterEq : Opcode::Less;
    }
    const bool adds = opcode == Opcode::Add || opcode == Opcode::Increment;
    if (left.kind == Kind::Position) {
        const bool isOrder = opcode == Opcode::Less || opcode == Opcode::GreaterEq;
        if (right.kind == Kind::Invariant && isOrder) {
            ValueID bound = right.invariant;
            if (m_code.at(bound).opcode == Opcode::WidenInteger && knownOf(m_code.at(bound).operand(0)).kind == Kind::Invariant)
                bound = m_code.at(bound).operand(0);
            m_found.bounds.appendIfNotContains(bound);
            return { Kind::Number, opcode == Opcode::Less };
        }
        if (right.kind != Kind::Number)
            return { };
        if (!right.number && isOrder)
            return { Kind::Number, opcode == Opcode::GreaterEq };
        if (!right.number && (adds || opcode == Opcode::URShift))
            return left;
        return adds && right.number == 1 ? Known { Kind::NextPosition } : Known();
    }
    if (left.kind != Kind::Number || right.kind != Kind::Number)
        return { };
    const int64_t a = left.number;
    const int64_t b = right.number;
    const std::pair<Opcode, int64_t> results[] {
        { Opcode::Less, a < b }, { Opcode::LessEq, a <= b }, { Opcode::Greater, a > b }, { Opcode::GreaterEq, a >= b }, { Opcode::StrictEq, a == b }, { Opcode::Eq, a == b },
        { Opcode::BitOr, a | b }, { Opcode::BitAnd, a & b }, { Opcode::URShift, static_cast<uint32_t>(a) >> (b & 31) }, { Opcode::Add, a + b }, { Opcode::Sub, a - b },
    };
    for (auto [computes, result] : results) {
        if (computes == opcode && isRepresentableAs<int32_t>(result))
            return { Kind::Number, result };
    }
    return { };
}

const Edge* ScanLoopFinder::findNextEdge(const Terminator& terminator) const
{
    if (terminator.kind == TerminatorKind::Jump)
        return &m_code.at(terminator.next());
    Known condition = terminator.kind == TerminatorKind::Branch ? knownOf(terminator.conditionOperand()) : Known();
    return condition.kind == Kind::Number ? &m_code.at(condition.number ? terminator.taken() : terminator.notTaken()) : nullptr;
}

bool ScanLoopFinder::turnOnlySteps(int64_t unit)
{
    constexpr unsigned mostBlocks = 48;
    constexpr size_t mostValues = 64;
    m_known.shrink(0);
    m_known.append({ m_code.at(m_header).parameters()[0], { Kind::Position } });
    BlockID id = m_header;
    for (unsigned count = 0; count < mostBlocks; ++count) {
        const Block& block = m_code.at(id);
        if (block.frequency == BlockFrequency::Rare || block.subject || (count && block.isLoopHead))
            return false;
        for (ValueID value : m_code.valuesOf(block)) {
            const Operation& operation = m_code.at(value);
            if (operation.opcode == Opcode::CheckProof || (operation.opcode == Opcode::LoopHint && !operation.throwsOwedError()))
                continue;
            Known known = evaluate(operation, unit);
            if (known.kind == Kind::Unknown || m_known.size() > mostValues)
                return false;
            m_known.append({ value, known });
        }
        const Edge* edge = findNextEdge(block.terminator);
        if (!edge || edge->arguments().size() != m_code.at(edge->to).parameters().size())
            return false;
        if (edge->to == m_header) {
            if (knownOf(edge->arguments()[0]).kind != Kind::NextPosition || !m_generator.blockDominates(m_header, id))
                return false;
            if (!m_found.backEdge)
                m_found.backEdge = edge;
            return true;
        }
        id = edge->to;
        for (size_t index = 0; index < edge->arguments().size(); ++index)
            m_known.append({ m_code.at(id).parameters()[index], knownOf(edge->arguments()[index]) });
    }
    return false;
}

std::optional<CodeGenerator::ScanLoop> ScanLoopFinder::find()
{
    // Runs of blanks or digits are too short, and so is most text that is checked from its start.
    constexpr unsigned fewestMembers = 26;
    bool startsAtConstant = false;
    m_code.forEachIncomingEdgeUnsealed(m_header, [&](const Edge& edge) {
        startsAtConstant |= m_code.isReached(edge.from) && (edge.arguments().empty() || !edge.arguments()[0] || m_code.isConstant(edge.arguments()[0]));
    });
    if (startsAtConstant || !turnOnlySteps('e') || !m_found.string)
        return std::nullopt;

    // 0 ends the list of ranges, and 0 and 255 are what wider code units saturate to.
    unsigned numberOfMembers = 0;
    size_t end = 0;
    for (uint8_t unit = 1; unit < 255; ++unit) {
        if (!turnOnlySteps(unit))
            continue;
        if (!end || m_found.ranges[end - 1] != unit - 1) {
            if (end == m_found.ranges.size())
                break;
            m_found.ranges[end] = unit;
            end += 2;
        }
        m_found.ranges[end - 1] = unit;
        ++numberOfMembers;
    }
    if (numberOfMembers < fewestMembers || m_found.ranges[end - 1] < 'z')
        return std::nullopt;
    return WTF::move(m_found);
}

bool CodeGenerator::findScanLoop(BlockID header)
{
    std::span<const ValueID> parameters = code().at(header).parameters();
    if (!isX86_64() || parameters.size() != 1 || !code().opcodesOfValues().contains(Opcode::FlattenString) || m_keepsValuesInHeapFrame || m_checksEffects)
        return false;
    Representation carried = carriedRepresentationOf(parameters[0]);
    if (!m_values[parameters[0].index()] || isCarriedBoxed(parameters[0]) || (carried != Representation::Int32 && carried != Representation::Int64))
        return false;
    std::optional<ScanLoop> loop = ScanLoopFinder(*this, header).find();
    if (loop)
        m_scanLoops.append(WTF::move(*loop));
    return !!loop;
}

class ScanLoopEmitter final : public OperationEmitter {
public:
    explicit ScanLoopEmitter(CodeGenerator& generator)
        : OperationEmitter(generator)
    {
    }

    Operand skipTurns(const OperationContext&, const CodeGenerator::ScanLoop&, Operand position);

private:
    static constexpr int32_t unitsPerStep = 16;

    LValue countUnitsInRanges(Pointer units, Pointer ranges, bool is8Bit);
};

LValue ScanLoopEmitter::countUnitsInRanges(Pointer units, Pointer ranges, bool is8Bit)
{
#if CPU(X86_64)
    Machine::PatchOperation* count = m_out.patchpoint(Machine::Int32);
    count->appendSomeRegister(units.value());
    count->appendSomeRegister(ranges.value());
    count->resultConstraints = { Machine::ValueRep::reg(X86Registers::ecx) };
    count->numFPScratchRegisters = 1;
    count->effects = Machine::Effects::none();
    count->effects.reads = Machine::HeapSet::top();
    count->setRunsWithoutFrame(true);
    count->setGenerator([is8Bit](CCallHelpers& jit, const Machine::PatchParameters& params) {
        constexpr uint8_t firstByteOutsideRanges = 0x14;
        const FPRReg text = params.fpScratch(0);
        const FPRReg other = MacroAssembler::fpTempRegister;
        jit.loadVector(CCallHelpers::Address(params[1].gpr()), text);
        if (!is8Bit) {
            jit.loadVector(CCallHelpers::Address(params[1].gpr(), unitsPerStep), other);
            jit.m_assembler.packuswb_rr(other, text);
        }
        jit.loadVector(CCallHelpers::Address(params[2].gpr()), other);
        jit.m_assembler.pcmpistri_i8rr(firstByteOutsideRanges, text, other);
    });
    return count;
#else
    UNUSED_PARAM(units);
    UNUSED_PARAM(ranges);
    UNUSED_PARAM(is8Bit);
    RELEASE_ASSERT_NOT_REACHED();
#endif
}

Operand ScanLoopEmitter::skipTurns(const OperationContext& context, const CodeGenerator::ScanLoop& loop, Operand passed)
{
    Machine::DeclaredAccessesSuspension suspension(m_out);
    StringEmitter& strings = emitter<StringEmitter>();
    const CharacterView view = strings.viewOf(context, loop.string);
    const bool isWord = passed.is<Word32>();
    const Integer position = isWord ? zeroExtended(passed.as<Word32>()) : passed.as<Integer>();
    LBasicBlock skipsNothing = newBlock();
    LBasicBlock continuation = newBlock();
    ScopeFork fork = m_out.forkScope();

    if (!isWord && typeOf(loop.backEdge->arguments()[0]).integers.minimum < 0)
        strings.continueIf(greaterThanOrEqual(position, integer(0)), unlikelyEdge(skipsNothing));
    const Integer end = add(position, integer(unitsPerStep));
    bool isBoundedByLength = false;
    for (ValueID bound : loop.bounds) {
        const bool isLength = opcodeOf(bound) == Opcode::GetStringLength;
        isBoundedByLength |= isLength && (operationAt(bound).stringOperand() == loop.string || operationAt(bound).stringOperand() == operationAt(loop.string).stringOperand());
        strings.continueIf(lessThanOrEqual(end, isLength ? zeroExtended(strings.word32Of(bound)) : integerOf(bound)), unlikelyEdge(skipsNothing));
    }
    if (!isBoundedByLength)
        strings.continueIf(lessThanOrEqual(end, zeroExtended(view.length)), unlikelyEdge(skipsNothing));

    const Pointer ranges(m_out.relocatable(SymbolSpace::Constant, m_out.addConstantData(loop.ranges, ConstantKind::Unlabeled)));
    const Word32 count = strings.selectByWidth<Word32>(view.is8Bit, [&](bool is8Bit) {
        return Word32(countUnitsInRanges(offsetBy(view.characters, position, !is8Bit), ranges, is8Bit));
    });
    ensureStillAliveHere(view.owner);
    ValueFromBlock skipped = m_out.anchor(m_out.add(passed.value, isWord ? count.value() : zeroExtended(count).value()));
    m_out.jump(continuation);

    m_out.appendTo(skipsNothing);
    ValueFromBlock unchanged = m_out.anchor(passed.value);
    m_out.jump(continuation);

    m_out.appendToJoin(continuation, fork);
    passed.value = m_out.phi(passed.value->type(), skipped, unchanged);
    return passed;
}

Operand CodeGenerator::skipTurnsOfScanLoop(const Edge& edge, Operand position)
{
    const ScanLoop* loop = std::ranges::find(m_scanLoops, &edge, &ScanLoop::backEdge);
    return loop == m_scanLoops.end() || m_headOfTurnsLaidOut ? position : ScanLoopEmitter(*this).skipTurns(*m_operation, *loop, position);
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
