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
        m_found.header = header;
    }

    std::optional<CodeGenerator::ScanLoop> find();
    std::optional<CodeGenerator::ScanLoop> findGapsBetween(const CodeGenerator::ScanLoop& words, unsigned indexOfPosition);

    static ValueID textBehind(const Code&, ValueID);

private:
    // The position is taken to be in [0, bound) for every bound that it is compared with.
    enum class Kind : uint8_t { Unknown, Number, Position, NextPosition, Invariant, OtherParameter, Length, Opaque };
    struct Known {
        Kind kind { Kind::Unknown };
        int64_t number { 0 };
        ValueID invariant { };
        bool isUnit { false };
    };

    Known knownOf(ValueID) const;
    Known evaluate(const Operation&, int64_t unit);
    const Edge* findNextEdge(const Terminator&);
    Known evaluateInGap(ValueID, int64_t unit);
    bool turnOnlySteps(int64_t unit);
    unsigned findRanges();

    CodeGenerator& m_generator;
    const Code& m_code;
    BlockID m_header;
    const CodeGenerator::ScanLoop* m_words { nullptr };
    bool m_mayTellWideUnitsApart { false };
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
    return m_code.blockOf(value) != m_header && m_generator.blockDominates(m_code.blockOf(value), m_header) ? Known { Kind::Invariant, 0, value } : Known();
}

ValueID ScanLoopFinder::textBehind(const Code& code, ValueID value)
{
    static constexpr OpcodeSet names { Opcode::FlattenString, Opcode::Narrowed, Opcode::Unbox, Opcode::Box };
    while (names.contains(code.at(value).opcode))
        value = code.at(value).operand(0);
    return value;
}

// A turn is only skipped while the window is filled, so the loop of the words has been entered with this text.
ScanLoopFinder::Known ScanLoopFinder::evaluateInGap(ValueID value, int64_t unit)
{
    const Operation& operation = m_code.at(value);
    const ValueID text = textBehind(m_code, m_words->string);
    if (textBehind(m_code, value) == text || operation.opcode == Opcode::GetModuleVariable)
        return { Kind::Opaque };
    if (operation.opcode == Opcode::GetStringLength)
        return { textBehind(m_code, operation.stringOperand()) == text ? Kind::Length : Kind::Unknown };
    if (operation.opcode == Opcode::GetStringCodeUnit)
        return textBehind(m_code, operation.stringOperand()) == text && knownOf(operation.positionOperand()).kind == Kind::Position ? Known { Kind::Number, unit, { }, true } : Known();
    if (operation.opcode != Opcode::TypeTest)
        return evaluate(operation, unit);

    // The text keeps its type, and a variable stays initialized.
    const bool asksInitialization = operation.testedType() == TypeTable::absent && m_code.at(operation.operand(0)).opcode == Opcode::GetModuleVariable;
    const Terminator& branch = m_code.at(m_code.blockOf(value)).terminator;
    if ((!asksInitialization && textBehind(m_code, operation.operand(0)) != text) || branch.kind != TerminatorKind::Branch || branch.conditionOperand() != value)
        return { };
    const BlockID passed = m_code.at(asksInitialization ? branch.notTaken() : branch.taken()).to;
    unsigned numberOfWays = 0;
    m_code.forEachIncomingEdgeUnsealed(passed, [&](const Edge& edge) {
        numberOfWays += m_code.isReached(edge.from);
    });
    return numberOfWays == 1 && m_generator.blockDominates(passed, m_words->header) ? Known { Kind::Number, !asksInitialization } : Known();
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
        return { Kind::Number, unit, { }, true };
    }
    if (!operators.contains(opcode) || operation.form() != OperatorForm::Integers)
        return { };

    Known left = knownOf(operation.operand(0));
    Known right = opcode == Opcode::Increment ? Known { Kind::Number, 1 } : knownOf(operation.operand(1));
    if (left.kind == Kind::Position && right.kind == Kind::Position && (opcode == Opcode::Sub || (allRelations | allEqualities).contains(opcode)))
        left = right = { Kind::Number, 0 };
    if (right.kind == Kind::Position && (opcode == Opcode::LessEq || opcode == Opcode::Greater)) {
        std::swap(left, right);
        opcode = opcode == Opcode::LessEq ? Opcode::GreaterEq : Opcode::Less;
    }
    const bool adds = opcode == Opcode::Add || opcode == Opcode::Increment;
    if (left.kind == Kind::Position) {
        const bool isOrder = opcode == Opcode::Less || opcode == Opcode::GreaterEq;
        if (right.kind == Kind::Length && isOrder)
            return { Kind::Number, opcode == Opcode::Less };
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
    if (left.isUnit || right.isUnit)
        m_mayTellWideUnitsApart |= !(allRelations | allEqualities).contains(opcode) || (left.isUnit ? b : a) >= UINT8_MAX;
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

const Edge* ScanLoopFinder::findNextEdge(const Terminator& terminator)
{
    if (terminator.kind == TerminatorKind::Jump)
        return &m_code.at(terminator.next());
    if (Known subject = terminator.kind == TerminatorKind::Switch ? knownOf(terminator.subjectOperand()) : Known(); subject.kind == Kind::Number && m_code.at(terminator.subjectOperand()).representation == Representation::Int32) {
        for (uint32_t index = 0; index < terminator.cases().size(); ++index) {
            m_mayTellWideUnitsApart |= terminator.cases()[index] >= UINT8_MAX;
            if (terminator.cases()[index] == subject.number)
                return &m_code.at(terminator.caseEdge(index));
        }
        return &m_code.at(terminator.otherwise());
    }
    Known condition = terminator.kind == TerminatorKind::Branch ? knownOf(terminator.conditionOperand()) : Known();
    return condition.kind == Kind::Number ? &m_code.at(condition.number ? terminator.taken() : terminator.notTaken()) : nullptr;
}

bool ScanLoopFinder::turnOnlySteps(int64_t unit)
{
    constexpr unsigned mostBlocks = 48;
    constexpr size_t mostValues = 64;
    m_known.shrink(0);
    std::span<const ValueID> parameters = m_code.at(m_header).parameters();
    for (unsigned index = 0; index < parameters.size(); ++index)
        m_known.append({ parameters[index], { index == m_found.indexOfPosition ? Kind::Position : Kind::OtherParameter, index } });
    BlockID innerHeader = m_words ? m_words->header : BlockID();
    BlockID id = m_header;
    for (unsigned count = 0; count < mostBlocks; ++count) {
        const Block& block = m_code.at(id);
        if (block.frequency == BlockFrequency::Rare || block.subject || (count && block.isLoopHead && id != std::exchange(innerHeader, { })))
            return false;
        for (ValueID value : m_code.valuesOf(block)) {
            const Operation& operation = m_code.at(value);
            if (operation.opcode == Opcode::CheckProof || (operation.opcode == Opcode::LoopHint && !operation.throwsOwedError()))
                continue;
            Known known = m_words ? evaluateInGap(value, unit) : evaluate(operation, unit);
            if (known.kind == Kind::Unknown || m_known.size() > mostValues)
                return false;
            m_known.append({ value, known });
        }
        const Edge* edge = findNextEdge(block.terminator);
        if (!edge || edge->arguments().size() != m_code.at(edge->to).parameters().size())
            return false;
        if (edge->to == m_header) {
            for (unsigned index = 0; index < parameters.size(); ++index) {
                Known passed = knownOf(edge->arguments()[index]);
                if (index == m_found.indexOfPosition ? passed.kind != Kind::NextPosition : passed.kind != Kind::OtherParameter || passed.number != index)
                    return false;
            }
            if (!m_generator.blockDominates(m_header, id))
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
    if (startsAtConstant || !turnOnlySteps('e') || !m_found.string || findRanges() < fewestMembers || std::ranges::max(m_found.ranges) < 'z')
        return std::nullopt;
    return WTF::move(m_found);
}

std::optional<CodeGenerator::ScanLoop> ScanLoopFinder::findGapsBetween(const CodeGenerator::ScanLoop& words, unsigned indexOfPosition)
{
    m_words = &words;
    m_found.indexOfPosition = indexOfPosition;
    m_found.string = words.string;
    if (!turnOnlySteps(' ') || turnOnlySteps('e'))
        return std::nullopt;
    findRanges();
    return WTF::move(m_found);
}

unsigned ScanLoopFinder::findRanges()
{
    unsigned numberOfMembers = 0;
    size_t end = 0;
    for (unsigned unit = 1; unit <= UINT8_MAX; ++unit) {
        m_mayTellWideUnitsApart = false;
        if (!turnOnlySteps(unit) || (unit == UINT8_MAX && m_mayTellWideUnitsApart))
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
    m_found.goesOnAtSomeWideUnits = std::ranges::max(m_found.ranges) != UINT8_MAX && (turnOnlySteps(u'\u0430') || turnOnlySteps(u'\u4e00'));
    return numberOfMembers;
}

bool CodeGenerator::canSkipTurnsOf(BlockID header, unsigned indexOfPosition)
{
    ValueID position = code().at(header).parameters()[indexOfPosition];
    if (!isX86_64() || m_keepsValuesInHeapFrame || m_checksEffects || !m_values[position.index()] || isCarriedBoxed(position) || isCarriedSum(position))
        return false;
    Representation carried = carriedRepresentationOf(position);
    return carried == Representation::Int32 || carried == Representation::Int64;
}

bool CodeGenerator::findScanLoop(BlockID header)
{
    if (!code().opcodesOfValues().contains(Opcode::FlattenString))
        return false;
    for (const ScanWindow& window : m_scanWindows) {
        if (header == window.words.header)
            m_scanLoops.append(window.words);
        if (header == window.words.header || header == window.gaps.header || header == window.loopAround)
            return true;
    }
    if (code().at(header).parameters().size() != 1 || !canSkipTurnsOf(header, 0))
        return false;
    std::optional<ScanLoop> loop = ScanLoopFinder(*this, header).find();
    if (loop)
        m_scanLoops.append(WTF::move(*loop));
    return !!loop;
}

bool CodeGenerator::loopContainsBlock(BlockID header, BlockID block)
{
    BitVector seen;
    seen.set(header.index());
    Vector<BlockID, 16> pending { header };
    while (!pending.isEmpty() && !seen.get(block.index())) {
        code().forEachIncomingEdgeUnsealed(pending.takeLast(), [&](const Edge& edge) {
            if (code().isReached(edge.from) && blockDominates(header, edge.from) && !seen.set(edge.from.index()))
                pending.append(edge.from);
        });
    }
    return seen.get(block.index());
}

void CodeGenerator::findScanWindows()
{
    constexpr size_t mostWindows = 4;
    constexpr size_t mostParameters = 16;
    if (code().hasSuspensions())
        return;
    for (BlockID id : m_order) {
        const Block& block = code().at(id);
        if (!block.isLoopHead || block.parameters().size() != 1 || !canSkipTurnsOf(id, 0) || carriesBesideParameters(id) || m_scanWindows.size() == mostWindows)
            continue;
        std::optional<ScanLoop> words = ScanLoopFinder(*this, id).find();
        ValueID text = words ? ScanLoopFinder::textBehind(code(), words->string) : ValueID();
        if (!text)
            continue;
        std::optional<ScanLoop> gaps;
        for (BlockID above = nearestDominatorOf(id); above && (code().isConstant(text) || above != code().blockOf(text)); above = nearestDominatorOf(above)) {
            if (!code().at(above).isLoopHead)
                continue;
            size_t numberOfParameters = code().at(above).parameters().size();
            bool isTaken = m_scanWindows.containsIf([&](const ScanWindow& window) { return window.gaps.header == above; });
            for (unsigned index = 0; !gaps && !isTaken && numberOfParameters <= mostParameters && index < numberOfParameters; ++index) {
                if (canSkipTurnsOf(above, index))
                    gaps = ScanLoopFinder(*this, above).findGapsBetween(*words, index);
            }
            if (!loopContainsBlock(above, id))
                continue;
            if (gaps && numberOfParameters)
                m_scanWindows.append({ WTF::move(*words), WTF::move(*gaps), above });
            break;
        }
    }
}

class ScanLoopEmitter final : public OperationEmitter {
public:
    explicit ScanLoopEmitter(CodeGenerator& generator)
        : OperationEmitter(generator)
    {
    }

    Operand skipTurns(const OperationContext&, const CodeGenerator::ScanLoop&, Operand position);
    void emptyWindow(CodeGenerator::ScanWindow&);
    Operand skipTurnsInWindow(const OperationContext&, CodeGenerator::ScanWindow&, const CodeGenerator::ScanLoop&, Operand position);

private:
    static constexpr int32_t unitsPerStep = 16;
    static constexpr int32_t unitsPerWindow = 64;
    enum class WindowWord : uint8_t { Start, StopsOfWords, StopsOfGaps, Count };

    bool hasOperandsOf(const CodeGenerator::ScanLoop&);
    TypedPointer addressOf(CodeGenerator::ScanWindow&, WindowWord);
    Pointer rangesOf(const CodeGenerator::ScanLoop& loop) { return Pointer(m_out.relocatable(SymbolSpace::Constant, m_out.addConstantData(loop.ranges, ConstantKind::Unlabeled))); }
    void continueIfWithinOtherBounds(const CodeGenerator::ScanLoop&, Integer end, LBasicBlock otherwise);
    void moveWindow(const OperationContext&, CodeGenerator::ScanWindow&, Integer position, LBasicBlock outsideText);
    LValue findStopsInWindow(Pointer units, Pointer ranges, bool is8Bit);
    LValue countUnitsInRanges(Pointer units, Pointer ranges, bool is8Bit);
};

#if CPU(X86_64)
// Sixteen code units as bytes, with 255 for those that do not fit.
static void loadUnitsForScan(CCallHelpers& jit, CCallHelpers::Address units, bool is8Bit, FPRReg result, FPRReg upperHalf, FPRReg limits)
{
    jit.loadVector(units, result);
    if (is8Bit)
        return;
    jit.loadVector(units.withOffset(16), upperHalf);
    jit.m_assembler.pcmpeqw_rr(limits, limits);
    jit.m_assembler.psrlw_i8r(8, limits);
    jit.m_assembler.pminuw_rr(limits, result);
    jit.m_assembler.pminuw_rr(limits, upperHalf);
    jit.m_assembler.packuswb_rr(upperHalf, result);
}
#endif

LValue ScanLoopEmitter::countUnitsInRanges(Pointer units, Pointer ranges, bool is8Bit)
{
#if CPU(X86_64)
    Machine::PatchOperation* count = m_out.patchpoint(Machine::Int32);
    count->appendSomeRegister(units.value());
    count->appendSomeRegister(ranges.value());
    count->resultConstraints = { Machine::ValueRep::reg(X86Registers::ecx) };
    count->numFPScratchRegisters = is8Bit ? 1 : 2;
    count->effects = Machine::Effects::none();
    count->effects.reads = Machine::HeapSet::top();
    count->setRunsWithoutFrame(true);
    count->setGenerator([is8Bit](CCallHelpers& jit, const Machine::PatchParameters& params) {
        constexpr uint8_t firstByteOutsideRanges = 0x14;
        const FPRReg text = params.fpScratch(0);
        const FPRReg other = MacroAssembler::fpTempRegister;
        loadUnitsForScan(jit, CCallHelpers::Address(params[1].gpr()), is8Bit, text, other, is8Bit ? InvalidFPRReg : params.fpScratch(1));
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

bool ScanLoopEmitter::hasOperandsOf(const CodeGenerator::ScanLoop& loop)
{
    return std::ranges::all_of(loop.bounds, [&](ValueID bound) { return !!generator().m_values[bound.index()]; });
}

Operand ScanLoopEmitter::skipTurns(const OperationContext& context, const CodeGenerator::ScanLoop& loop, Operand passed)
{
    if (!hasOperandsOf(loop) || !generator().m_values[loop.string.index()] || generator().mayStayRope(loop.string))
        return passed;
    Machine::DeclaredAccessesSuspension suspension(m_out);
    StringEmitter& strings = emitter<StringEmitter>();
    const CharacterView view = strings.viewOf(context, loop.string);
    const bool isWord = passed.is<Word32>();
    const Integer position = isWord ? zeroExtended(passed.as<Word32>()) : passed.as<Integer>();
    LBasicBlock skipsNothing = newBlock();
    LBasicBlock continuation = newBlock();
    ScopeFork fork = m_out.forkScope();

    if (loop.goesOnAtSomeWideUnits)
        strings.continueIf(view.is8Bit, normalEdge(skipsNothing));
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

    const Pointer ranges = rangesOf(loop);
    const Word32 count = strings.selectByWidth<Word32>(loop.goesOnAtSomeWideUnits ? boolean(true) : view.is8Bit, [&](bool is8Bit) {
        return Word32(countUnitsInRanges(offsetBy(view.characters, position, !is8Bit), ranges, is8Bit));
    });
    ensureStillAliveHere(view.owner);
    // As a branch, so that the next turn need not wait for a search that keeps finding nothing.
    strings.continueIf(isNotZero(count), unlikelyEdge(skipsNothing));
    ValueFromBlock skipped = m_out.anchor(m_out.add(passed.value, isWord ? count.value() : zeroExtended(count).value()));
    m_out.jump(continuation);

    m_out.appendTo(skipsNothing);
    ValueFromBlock unchanged = m_out.anchor(passed.value);
    m_out.jump(continuation);

    m_out.appendToJoin(continuation, fork);
    passed.value = m_out.phi(passed.value->type(), skipped, unchanged);
    return passed;
}

TypedPointer ScanLoopEmitter::addressOf(CodeGenerator::ScanWindow& window, WindowWord word)
{
    if (!window.slot)
        window.slot = m_out.lockedStackSlot(std::to_underlying(WindowWord::Count) * sizeof(uint64_t))->slot();
    return m_out.address(m_heaps.frameSlots, m_out.slotBase(window.slot), std::to_underlying(word) * sizeof(uint64_t));
}

void ScanLoopEmitter::emptyWindow(CodeGenerator::ScanWindow& window)
{
    Machine::DeclaredAccessesSuspension suspension(m_out);
    m_out.store64(m_out.constInt64(std::numeric_limits<int64_t>::min()), addressOf(window, WindowWord::Start));
}

// A bit for each unit that is outside the ranges, and for the last one. There may be more bits, behind a unit of 0.
LValue ScanLoopEmitter::findStopsInWindow(Pointer units, Pointer ranges, bool is8Bit)
{
#if CPU(X86_64)
    Machine::PatchOperation* stops = m_out.patchpoint(Machine::Int64);
    stops->appendSomeRegister(units.value());
    stops->appendSomeRegister(ranges.value());
    stops->resultConstraints = { Machine::ValueRep::SomeEarlyRegister };
    stops->numGPScratchRegisters = 1;
    RegisterSet vectors;
    for (FPRReg vector : { X86Registers::xmm0, X86Registers::xmm1, X86Registers::xmm2 })
        vectors.add(vector, IgnoreVectors);
    stops->clobber(vectors);
    stops->effects = Machine::Effects::none();
    stops->effects.reads = Machine::HeapSet::top();
    stops->setGenerator([is8Bit](CCallHelpers& jit, const Machine::PatchParameters& params) {
        constexpr uint8_t bytesOutsideRanges = 0x14;
        const GPRReg result = params[0].gpr();
        jit.loadVector(CCallHelpers::Address(params[2].gpr()), MacroAssembler::fpTempRegister);
        for (int32_t first = 0; first < unitsPerWindow; first += unitsPerStep) {
            loadUnitsForScan(jit, CCallHelpers::Address(params[1].gpr(), is8Bit ? first : 2 * first), is8Bit, X86Registers::xmm1, X86Registers::xmm0, X86Registers::xmm2);
            jit.m_assembler.pcmpistrm_i8rr(bytesOutsideRanges, X86Registers::xmm1, MacroAssembler::fpTempRegister);
            jit.moveFloatTo32(X86Registers::xmm0, first ? params.gpScratch(0) : result);
            if (first) {
                jit.lshift64(CCallHelpers::TrustedImm32(first), params.gpScratch(0));
                jit.or64(params.gpScratch(0), result);
            }
        }
    });
    return m_out.bitOr(stops, m_out.constInt64(std::numeric_limits<int64_t>::min()));
#else
    UNUSED_PARAM(units);
    UNUSED_PARAM(ranges);
    UNUSED_PARAM(is8Bit);
    RELEASE_ASSERT_NOT_REACHED();
#endif
}

// Other than the length of the text, which no window goes beyond.
void ScanLoopEmitter::continueIfWithinOtherBounds(const CodeGenerator::ScanLoop& loop, Integer end, LBasicBlock otherwise)
{
    StringEmitter& strings = emitter<StringEmitter>();
    const Code& code = generator().code();
    for (ValueID bound : loop.bounds) {
        const bool isLength = opcodeOf(bound) == Opcode::GetStringLength;
        if (!isLength || ScanLoopFinder::textBehind(code, operationAt(bound).stringOperand()) != ScanLoopFinder::textBehind(code, loop.string))
            strings.continueIf(lessThanOrEqual(end, isLength ? zeroExtended(strings.word32Of(bound)) : integerOf(bound)), unlikelyEdge(otherwise));
    }
}

void ScanLoopEmitter::moveWindow(const OperationContext& context, CodeGenerator::ScanWindow& window, Integer position, LBasicBlock outsideText)
{
    // The text may only be flattened if the first turn reads it.
    continueIfWithinOtherBounds(window.words, add(position, integer(1)), outsideText);
    StringEmitter& strings = emitter<StringEmitter>();
    const CharacterView view = strings.viewOf(context, window.words.string);
    const Integer length = zeroExtended(view.length);
    const bool needs8Bit = window.words.goesOnAtSomeWideUnits || window.gaps.goesOnAtSomeWideUnits;
    if (needs8Bit)
        strings.continueIf(view.is8Bit, normalEdge(outsideText));
    strings.continueIf(greaterThanOrEqual(length, integer(unitsPerWindow)), unlikelyEdge(outsideText));
    strings.continueIf(Condition(m_out.below(position.value(), length.value())), unlikelyEdge(outsideText));
    const Integer lastStart = add(length, integer(-unitsPerWindow));
    const Integer start(m_out.select(lessThanOrEqual(position, lastStart).value(), position.value(), lastStart.value()));
    m_out.store64(start.value(), addressOf(window, WindowWord::Start));
    const Integer stops = strings.selectByWidth<Integer>(needs8Bit ? boolean(true) : view.is8Bit, [&](bool is8Bit) {
        const Pointer units = offsetBy(view.characters, start, !is8Bit);
        const Integer stopsOfWords(findStopsInWindow(units, rangesOf(window.words), is8Bit));
        m_out.store64(findStopsInWindow(units, rangesOf(window.gaps), is8Bit), addressOf(window, WindowWord::StopsOfGaps));
        return stopsOfWords;
    });
    m_out.store64(stops.value(), addressOf(window, WindowWord::StopsOfWords));
    ensureStillAliveHere(view.owner);
}

Operand ScanLoopEmitter::skipTurnsInWindow(const OperationContext& context, CodeGenerator::ScanWindow& window, const CodeGenerator::ScanLoop& loop, Operand passed)
{
    constexpr int32_t unitsWantedAheadOfWord = 16;
    const bool isOfWords = &loop == &window.words;
    if (!hasOperandsOf(loop) || (isOfWords && (!generator().m_values[loop.string.index()] || generator().mayStayRope(loop.string))))
        return passed;
    Machine::DeclaredAccessesSuspension suspension(m_out);
    StringEmitter& strings = emitter<StringEmitter>();
    const bool isWord = passed.is<Word32>();
    const Integer position = isWord ? zeroExtended(passed.as<Word32>()) : passed.as<Integer>();
    LBasicBlock skipsNothing = newBlock();
    LBasicBlock continuation = newBlock();
    ScopeFork fork = m_out.forkScope();

    auto loadOffset = [&] { return m_out.sub(position.value(), m_out.load64(addressOf(window, WindowWord::Start))); };
    LValue offset = loadOffset();
    if (isOfWords) {
        LBasicBlock moves = newBlock();
        LBasicBlock isInside = newBlock();
        ScopeFork forkToMove = m_out.forkScope();
        strings.continueIf(Condition(m_out.below(offset, m_out.constInt64(unitsPerWindow - unitsWantedAheadOfWord))), unlikelyEdge(moves));
        ValueFromBlock kept = m_out.anchor(offset);
        m_out.jump(isInside);

        m_out.appendTo(moves);
        moveWindow(context, window, position, skipsNothing);
        ValueFromBlock moved = m_out.anchor(loadOffset());
        m_out.jump(isInside);

        m_out.appendToJoin(isInside, forkToMove);
        offset = m_out.phi(Machine::Int64, kept, moved);
    } else
        strings.continueIf(Condition(m_out.below(offset, m_out.constInt64(unitsPerWindow))), unlikelyEdge(skipsNothing));

    LValue stops = m_out.lShr(m_out.load64(addressOf(window, isOfWords ? WindowWord::StopsOfWords : WindowWord::StopsOfGaps)), m_out.castToInt32(offset));
    const Integer end(m_out.add(position.value(), countTrailingZerosOfNonZero(stops)));
    continueIfWithinOtherBounds(loop, end, skipsNothing);
    ValueFromBlock skipped = m_out.anchor(isWord ? m_out.castToInt32(end.value()) : end.value());
    m_out.jump(continuation);

    m_out.appendTo(skipsNothing);
    ValueFromBlock unchanged = m_out.anchor(passed.value);
    m_out.jump(continuation);

    m_out.appendToJoin(continuation, fork);
    passed.value = m_out.phi(passed.value->type(), skipped, unchanged);
    return passed;
}

void CodeGenerator::skipTurnsByWindows(const Edge& edge, std::span<Operand> passed)
{
    if (!code().at(edge.to).isLoopHead)
        return;
    const bool enters = !blockDominates(edge.to, edge.from);
    const bool maySkip = !m_headOfTurnsLaidOut && m_operation && code().at(edge.from).frequency != BlockFrequency::Rare && code().at(edge.from).terminator.kind == TerminatorKind::Jump;
    for (ScanWindow& window : m_scanWindows) {
        const ScanLoop* loop = edge.to == window.gaps.header ? &window.gaps : edge.to == window.words.header && enters ? &window.words : nullptr;
        if (enters && edge.to == window.loopAround)
            ScanLoopEmitter(*this).emptyWindow(window);
        else if (loop && maySkip)
            passed[loop->indexOfPosition] = ScanLoopEmitter(*this).skipTurnsInWindow(*m_operation, window, *loop, passed[loop->indexOfPosition]);
    }
}

Operand CodeGenerator::skipTurnsOfScanLoop(const Edge& edge, Operand position)
{
    const ScanLoop* loop = std::ranges::find(m_scanLoops, &edge, &ScanLoop::backEdge);
    return loop == m_scanLoops.end() || m_headOfTurnsLaidOut ? position : ScanLoopEmitter(*this).skipTurns(*m_operation, *loop, position);
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
