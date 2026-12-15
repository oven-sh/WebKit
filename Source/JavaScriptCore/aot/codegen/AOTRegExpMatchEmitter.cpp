/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTRegExpMatchEmitter.h"

#if ENABLE(AOT)

#include "AOTLatin1Test.h"
#include "AOTStringEmitter.h"
#include <algorithm>
#include <array>
#include <bit>
#include <wtf/ASCIICType.h>
#include <wtf/SetForScope.h>

namespace JSC { namespace AOT { namespace Typed {

static constexpr unsigned maxCharactersUnrolled = 4;
static constexpr unsigned planesOfTable = 8;
static constexpr unsigned maxChoices = 8;
static constexpr unsigned maxAlternativesRepeated = 6;

static bool isSubset(const Latin1Set& part, const Latin1Set& whole)
{
    Latin1Set outside = part;
    outside.exclude(whole);
    return outside.isEmpty();
}

static bool isFixed(const RegExpMatchNode& node)
{
    return node.kind == RegExpMatchNode::Kind::Characters && !node.isRun();
}

static bool isLiteral(const RegExpMatchNode& node)
{
    if (!isFixed(node))
        return false;
    size_t count = node.characters.count();
    if (count == 1)
        return true;
    unsigned first = node.characters.findBit(0, true);
    return count == 2 && isASCIIAlpha(first) && node.characters.get(first ^ caseBitOfLatin1);
}

void RegExpMatchEmitter::addSetOfTable(const Latin1Set& set)
{
    if (Latin1Test::of(set).usesTable && !m_setsOfTable.contains(set))
        m_setsOfTable.append(set);
}

void RegExpMatchEmitter::collectSetsOfTable(std::span<const Node> nodes)
{
    for (const Node& node : nodes) {
        switch (node.kind) {
        case Node::Kind::Characters:
            addSetOfTable(node.characters);
            break;
        case Node::Kind::WordBoundary:
        case Node::Kind::NoWordBoundary:
            addSetOfTable(m_wordCharacters);
            break;
        case Node::Kind::Group:
        case Node::Kind::Lookahead:
        case Node::Kind::NegativeLookahead:
            for (const Sequence& alternative : node.alternatives)
                collectSetsOfTable(alternative.span());
            break;
        case Node::Kind::StartOfSubject:
        case Node::Kind::StartOfLine:
        case Node::Kind::EndOfSubject:
        case Node::Kind::EndOfLine:
            break;
        }
    }
}

RegExpMatchEmitter::RegExpMatchEmitter(CodeGenerator& generator, const RegExpMatchPlan& plan, Pointer characters, Word32 length, Groups groups)
    : PrimitiveEmitter(generator)
    , m_plan(plan)
    , m_keepsGroups(groups == Groups::Kept)
    , m_start(characters.value())
    , m_end(m_out.add(characters.value(), zeroExtended(length).value()))
{
    static constexpr Latin1Set wordCharacters = [] {
        Latin1Set characters;
        for (unsigned character = 0; character < 256; ++character) {
            if (isASCIIAlphanumeric(character) || character == '_')
                characters.set(character);
        }
        return characters;
    }();
    m_wordCharacters = wordCharacters;
    m_newlines.set('\n');
    m_newlines.set('\r');

    for (const Sequence& alternative : plan.alternatives)
        collectSetsOfTable(alternative.span());
    if (plan.firstCharacters)
        addSetOfTable(*plan.firstCharacters);
    for (size_t first = 0; first < m_setsOfTable.size(); first += planesOfTable) {
        std::array<uint8_t, 256> table { };
        for (size_t plane = 0; plane < planesOfTable && first + plane < m_setsOfTable.size(); ++plane) {
            m_setsOfTable[first + plane].forEachSetBit([&](size_t character) {
                table[character] |= 1 << plane;
            });
        }
        m_tables.append(m_out.addConstantData(table, ConstantKind::Unlabeled));
    }
}

std::optional<bool> RegExpMatchEmitter::isWordCharacter(const std::optional<Latin1Set>& characters) const
{
    if (!characters || characters->isEmpty())
        return std::nullopt;
    if (isSubset(*characters, m_wordCharacters))
        return true;
    Latin1Set words = *characters;
    words.filter(m_wordCharacters);
    if (words.isEmpty())
        return false;
    return std::nullopt;
}

LValue RegExpMatchEmitter::loadCharacterAt(LValue address, ptrdiff_t offset)
{
    return m_out.load8ZeroExt32(m_out.address(m_heaps.characters8.atAnyIndex(), address, offset));
}

LValue RegExpMatchEmitter::loadCharacter(const State& state, unsigned offset)
{
    return loadCharacterAt(state.base, static_cast<ptrdiff_t>(state.offset) + offset);
}

LValue RegExpMatchEmitter::addressOf(const State& state)
{
    return state.offset ? m_out.add(state.base, static_cast<int64_t>(state.offset)) : state.base;
}

void RegExpMatchEmitter::continueIf(LValue condition, LBasicBlock otherwise)
{
    LBasicBlock continuation = newBlock();
    m_out.branch(condition, normalEdge(continuation), normalEdge(otherwise));
    m_out.appendTo(continuation);
}

Condition RegExpMatchEmitter::isInTable(LValue character, const Latin1Set& set)
{
    size_t index = m_setsOfTable.find(set);
    RELEASE_ASSERT(index != notFound);
    LValue table = m_out.relocatable(SymbolSpace::Constant, m_tables[index / planesOfTable]);
    Word32 planes(m_out.load8ZeroExt32(m_out.address(m_heaps.AOTImage_tables, m_out.add(table, m_out.zeroExtPtr(character)))));
    return hasBits(planes, 1u << (index % planesOfTable));
}

void RegExpMatchEmitter::branchOnCharacter(LValue character, const Latin1Set& set, LBasicBlock isIn, LBasicBlock isOut)
{
    Latin1Test test = Latin1Test::of(set);
    if (test.usesTable) {
        m_out.branch(isInTable(character, set).value(), normalEdge(isIn), normalEdge(isOut));
        return;
    }
    LBasicBlock isInRanges = test.isInverted ? isOut : isIn;
    LBasicBlock isOutOfRanges = test.isInverted ? isIn : isOut;
    if (test.ranges.isEmpty()) {
        m_out.jump(isOutOfRanges);
        return;
    }
    if (test.isFolded)
        character = m_out.bitOr(character, caseBitOfLatin1);
    for (size_t index = 0; index < test.ranges.size(); ++index) {
        auto [first, last] = test.ranges[index];
        if (!first && last == 255) {
            m_out.jump(isInRanges);
            return;
        }
        LValue isInRange = first == last ? m_out.equal(character, first)
            : !first ? m_out.belowOrEqual(character, last)
            : last == 255 ? m_out.aboveOrEqual(character, first)
            : m_out.belowOrEqual(m_out.sub(character, first), last - first);
        bool isLast = index + 1 == test.ranges.size();
        LBasicBlock next = isLast ? isOutOfRanges : newBlock();
        m_out.branch(isInRange, normalEdge(isInRanges), normalEdge(next));
        if (!isLast)
            m_out.appendTo(next);
    }
}

void RegExpMatchEmitter::requireCharacters(std::span<const Node> sequence, unsigned minimumLengthAfter, State& state, LBasicBlock fails)
{
    if (state.available >= sequence.front().minimum)
        return;
    unsigned length = std::max(minimumLengthOf(sequence) + minimumLengthAfter, sequence.front().minimum);
    continueIf(m_out.aboveOrEqual(m_out.sub(m_end, state.base), static_cast<int64_t>(state.offset) + length), fails);
    state.available = length;
}

void RegExpMatchEmitter::emitLiterals(std::span<const Node> nodes, State& state, LBasicBlock fails)
{
    Vector<uint8_t, 32> characters;
    Vector<uint8_t, 32> caseBits;
    for (const Node& node : nodes) {
        bool hasBothCases = node.characters.count() == 2;
        unsigned character = node.characters.findBit(0, true);
        for (unsigned count = 0; count < node.minimum; ++count) {
            characters.append(static_cast<uint8_t>(hasBothCases ? character | caseBitOfLatin1 : character));
            caseBits.append(hasBothCases ? caseBitOfLatin1 : 0);
        }
    }
    for (size_t position = 0; position < characters.size();) {
        size_t left = characters.size() - position;
        unsigned width = left >= 8 ? 8 : left >= 4 ? 4 : left >= 2 ? 2 : 1;
        size_t from = position;
        if (left < 8 && left > 4 && characters.size() >= 8) {
            width = 8;
            from = characters.size() - 8;
        } else if (left == 3 && characters.size() >= 4) {
            width = 4;
            from = characters.size() - 4;
        }
        uint64_t expected = 0;
        uint64_t folded = 0;
        for (unsigned byte = 0; byte < width; ++byte) {
            expected |= static_cast<uint64_t>(characters[from + byte]) << (8 * byte);
            folded |= static_cast<uint64_t>(caseBits[from + byte]) << (8 * byte);
        }
        LValue read = loadBytes(m_out, width, m_out.address(m_heaps.characters8.atAnyIndex(), state.base, static_cast<ptrdiff_t>(state.offset + from)));
        if (folded)
            read = m_out.bitOr(read, static_cast<int64_t>(folded));
        continueIf(m_out.equal(read, static_cast<int64_t>(expected)), fails);
        position = from + width;
    }
    state.offset += characters.size();
    state.available -= characters.size();
    state.next = std::nullopt;
    state.previous = nodes.back().characters;
}

void RegExpMatchEmitter::emitFixedCharacters(const Node& node, State& state, LBasicBlock fails)
{
    unsigned count = node.minimum;
    if (count > maxCharactersUnrolled) {
        LBasicBlock loop = newBlock();
        LBasicBlock isIn = newBlock();
        LBasicBlock isMatched = newBlock();
        LValue first = addressOf(state);
        LValue limit = m_out.add(first, static_cast<int64_t>(count));
        ValueFromBlock begin = m_out.anchor(first);
        m_out.jump(loop);

        m_out.appendTo(loop);
        LValue position = m_out.phi(Machine::Int64, begin);
        branchOnCharacter(loadCharacterAt(position), node.characters, isIn, fails);

        m_out.appendTo(isIn);
        LValue next = m_out.add(position, 1);
        m_out.addIncomingToPhi(position, m_out.anchor(next));
        m_out.branch(m_out.equal(next, limit), normalEdge(isMatched), normalEdge(loop));
        m_out.appendTo(isMatched);
    } else {
        for (unsigned index = state.next && isSubset(*state.next, node.characters) ? 1 : 0; index < count; ++index) {
            LBasicBlock isIn = newBlock();
            branchOnCharacter(loadCharacter(state, index), node.characters, isIn, fails);
            m_out.appendTo(isIn);
        }
    }
    state.offset += count;
    state.available -= count;
    state.next = std::nullopt;
    state.previous = node.characters;
}

LValue RegExpMatchEmitter::limitOfRun(const Node& node, LValue first, LValue end)
{
    if (node.maximum == Node::unbounded)
        return end;
    return m_out.select(m_out.below(m_out.sub(end, first), static_cast<int64_t>(node.maximum)), end, m_out.add(first, static_cast<int64_t>(node.maximum)));
}

// Code in place cannot be ended from outside, since nothing says what is in its registers. So it asks after each sample.
void RegExpMatchEmitter::pollIn(const Node& node)
{
    if (!m_plan.pollsInPlace || !node.polls)
        return;
    LBasicBlock polls = newBlock();
    LBasicBlock isAnswered = newBlock();
    LBasicBlock continuation = newBlock();
    LValue mustPoll = m_out.load8ZeroExt32(instanceField(m_heaps.entire(AbstractHeap::RegExpState), AOT_INSTANCE_OFFSET(regExpMatchMustPoll)));
    m_out.branch(m_out.notZero32(mustPoll), rareEdge(polls), normalEdge(continuation));

    m_out.appendTo(polls);
    LValue answer = (*m_poll)(Pointer(m_end)).value();
    m_out.branch(m_out.notZero64(answer), rareEdge(isAnswered), normalEdge(continuation));
    m_out.appendTo(isAnswered);
    if (!m_isAnsweredByPoll)
        m_isAnsweredByPoll = newBlock();
    m_answersOfPolls.append(m_out.anchor(answer));
    m_out.jump(m_isAnsweredByPoll);
    m_out.appendTo(continuation);
}

void RegExpMatchEmitter::emitAnswerOfPoll(Join& found, size_t numberOfBounds, LBasicBlock misses)
{
    m_out.appendTo(m_isAnsweredByPoll);
    LValue bounds = m_out.phi(Machine::Int64);
    for (const ValueFromBlock& answer : m_answersOfPolls)
        m_out.addIncomingToPhi(bounds, answer);
    State answer;
    for (size_t index = 0; index < numberOfBounds; ++index) {
        answer.bounds.append(m_out.load64(m_out.address(m_heaps.entire(AbstractHeap::RegExpState), bounds, index * sizeof(void*))));
        if (!index)
            continueIf(m_out.notZero64(answer.bounds[0]), misses);
    }
    answer.base = answer.bounds[1];
    addTo(found, answer);
}

// On most subjects this saves more than the polls cost. The run leaves room for the rest, and for one character at least, so the
// rest does not test for the end of the subject again. A rest that can be empty has a copy for the end, which has no runs.
void RegExpMatchEmitter::emitRunOfPollingPlan(const Node& node, std::span<const Node> rest, unsigned minimumLengthAfter, State&& state, LBasicBlock fails, const Continuation& next)
{
    const unsigned lengthOfRest = minimumLengthOf(rest) + minimumLengthAfter;
    const unsigned room = std::max(lengthOfRest, 1u);
    auto endOfRoom = [&] { return m_out.sub(m_end, room - 1); };
    auto requireCharacterAt = [&](LValue position, LBasicBlock isOut) {
        LBasicBlock isIn = newBlock();
        branchOnCharacter(loadCharacterAt(position), node.characters, isIn, isOut);
        m_out.appendTo(isIn);
    };
    auto beginLoop = [&](LBasicBlock loop, LValue first) {
        ValueFromBlock begin = m_out.anchor(first);
        m_out.jump(loop);
        m_out.appendTo(loop);
        return m_out.phi(Machine::Int64, begin);
    };
    LBasicBlock isTooFar = node.isGreedy && node.givesBack ? newBlock() : fails;
    LBasicBlock hasNoRoom = lengthOfRest ? isTooFar : newBlock();
    auto emitRestAtEnd = [&] {
        if (lengthOfRest || !hasNoRoom->numberOfIncomingEdges())
            return;
        m_out.appendTo(hasNoRoom);
        emitSequence(rest, minimumLengthAfter, State { .base = m_end, .isAtEnd = true, .bounds = state.bounds }, isTooFar, next);
    };

    if (state.available < lengthOfRest)
        continueIf(m_out.aboveOrEqual(m_out.sub(m_end, state.base), static_cast<int64_t>(state.offset) + room), fails);
    LValue first = addressOf(state);
    const bool mayBeginAtEnd = !state.available && !lengthOfRest;
    if (mayBeginAtEnd)
        continueIf(m_out.notEqual(first, m_end), hasNoRoom);

    LValue position = first;
    if (node.isGreedy) {
        Typed::Join<Pointer> longest(m_out);
        LBasicBlock isOut = newBlock();
        LBasicBlock loop = node.maximum > 1 ? newBlock() : nullptr;
        LValue limit = loop ? limitOfRun(node, first, endOfRoom()) : nullptr;
        if (loop)
            position = beginLoop(loop, first);
        requireCharacterAt(position, isOut);
        LValue taken = m_out.add(position, 1);
        if (loop) {
            m_out.addIncomingToPhi(position, m_out.anchor(taken));
            continueIf(m_out.equal(taken, limit), loop);
        }
        if (node.maximum == Node::unbounded && isOut->numberOfIncomingEdges())
            m_out.jump(hasNoRoom);
        else {
            continueIf(m_out.notEqual(taken, endOfRoom()), hasNoRoom);
            longest.add(Pointer(taken));
        }
        if (isOut->numberOfIncomingEdges()) {
            m_out.appendTo(isOut);
            longest.add(Pointer(position));
        }
        emitRestAtEnd();
        if (node.givesBack && isTooFar->numberOfIncomingEdges()) {
            m_out.appendTo(isTooFar);
            if (mayBeginAtEnd)
                continueIf(m_out.notEqual(first, m_end), fails);
            longest.add(Pointer(m_out.sub(m_end, room)));
        }
        position = longest.finish().value();
    }

    LBasicBlock test = newBlock();
    LBasicBlock retries = node.givesBack ? newBlock() : fails;
    LValue last = node.isGreedy ? first : node.maximum != Node::unbounded ? m_out.add(first, node.maximum) : nullptr;
    LValue limitOfLazyRun = node.isGreedy ? nullptr : endOfRoom();
    position = beginLoop(test, position);
    SetForScope innermost(m_retries, node.givesBack && node.polls ? Retries { retries, newBlock() } : Retries { });
    emitSequence(rest, minimumLengthAfter, State { .base = position, .available = room, .bounds = state.bounds }, retries, next);
    const bool hasShortTries = retries->numberOfIncomingEdges();
    if (m_retries.afterLongTry && m_retries.afterLongTry->numberOfIncomingEdges()) {
        m_out.appendTo(m_retries.afterLongTry);
        if (hasShortTries)
            pollIn(node);
        m_out.jump(retries);
    }
    if (node.givesBack && retries->numberOfIncomingEdges()) {
        m_out.appendTo(retries);
        if (last)
            continueIf(m_out.notEqual(position, last), fails);
        if (!node.isGreedy)
            requireCharacterAt(position, fails);
        if (!hasShortTries)
            pollIn(node);
        LValue other = m_out.add(position, node.isGreedy ? -1 : 1);
        if (!node.isGreedy)
            continueIf(m_out.notEqual(other, limitOfLazyRun), hasNoRoom);
        m_out.addIncomingToPhi(position, m_out.anchor(other));
        m_out.jump(test);
    }
    if (!node.isGreedy)
        emitRestAtEnd();
}

void RegExpMatchEmitter::emitRun(const Node& node, std::span<const Node> rest, unsigned minimumLengthAfter, State&& state, LBasicBlock fails, const Continuation& next)
{
    LValue first = addressOf(state);
    LValue limit = limitOfRun(node, first, m_end);

    State behind = WTF::move(state);
    behind.offset = 0;
    behind.available = 0;
    behind.next = std::nullopt;
    behind.previous = std::nullopt;

    if (!node.isGreedy) {
        LBasicBlock test = newBlock();
        LBasicBlock retries = newBlock();
        LBasicBlock hasMore = newBlock();
        LBasicBlock isIn = newBlock();
        ValueFromBlock begin = m_out.anchor(first);
        m_out.jump(test);

        m_out.appendTo(test);
        LValue position = m_out.phi(Machine::Int64, begin);
        behind.base = position;
        emitSequence(rest, minimumLengthAfter, WTF::move(behind), retries, next);
        if (!retries->numberOfIncomingEdges())
            return;

        m_out.appendTo(retries);
        m_out.branch(m_out.equal(position, limit), normalEdge(fails), normalEdge(hasMore));
        m_out.appendTo(hasMore);
        branchOnCharacter(loadCharacterAt(position), node.characters, isIn, fails);
        m_out.appendTo(isIn);
        m_out.addIncomingToPhi(position, m_out.anchor(m_out.add(position, 1)));
        m_out.jump(test);
        return;
    }

    LBasicBlock loop = newBlock();
    LBasicBlock hasMore = newBlock();
    LBasicBlock isIn = newBlock();
    LBasicBlock isBehind = newBlock();
    ValueFromBlock begin = m_out.anchor(first);
    m_out.jump(loop);

    m_out.appendTo(loop);
    LValue position = m_out.phi(Machine::Int64, begin);
    m_out.branch(m_out.equal(position, limit), normalEdge(isBehind), normalEdge(hasMore));
    m_out.appendTo(hasMore);
    branchOnCharacter(loadCharacterAt(position), node.characters, isIn, isBehind);
    m_out.appendTo(isIn);
    m_out.addIncomingToPhi(position, m_out.anchor(m_out.add(position, 1)));
    m_out.jump(loop);

    m_out.appendTo(isBehind);
    behind.base = position;
    if (!node.givesBack) {
        emitSequence(rest, minimumLengthAfter, WTF::move(behind), fails, next);
        return;
    }

    LBasicBlock test = newBlock();
    LBasicBlock retries = newBlock();
    LBasicBlock hasLess = newBlock();
    ValueFromBlock longest = m_out.anchor(position);
    m_out.jump(test);

    m_out.appendTo(test);
    LValue end = m_out.phi(Machine::Int64, longest);
    behind.base = end;
    emitSequence(rest, minimumLengthAfter, WTF::move(behind), retries, next);
    if (!retries->numberOfIncomingEdges())
        return;

    m_out.appendTo(retries);
    m_out.branch(m_out.equal(end, first), normalEdge(fails), normalEdge(hasLess));
    m_out.appendTo(hasLess);
    m_out.addIncomingToPhi(end, m_out.anchor(m_out.sub(end, 1)));
    m_out.jump(test);
}

void RegExpMatchEmitter::resetInnerGroups(const Node& node, Bounds& bounds)
{
    if (!node.firstInnerGroup || !m_keepsGroups)
        return;
    for (unsigned index = 2 * node.firstInnerGroup; index < 2 * (node.lastInnerGroup + 1); ++index)
        bounds[index] = nullptr;
}

RegExpMatchEmitter::Join RegExpMatchEmitter::createJoin(unsigned firstGroup, unsigned lastGroup)
{
    Join join { .block = newBlock() };
    if (firstGroup && m_keepsGroups) {
        join.firstChangedBound = 2 * firstGroup;
        join.endOfChangedBounds = 2 * (lastGroup + 1);
    }
    return join;
}

void RegExpMatchEmitter::addTo(Join& join, const State& state)
{
    Vector<ValueFromBlock, 8> values;
    values.append(m_out.anchor(addressOf(state)));
    for (unsigned index = join.firstChangedBound; index < join.endOfChangedBounds; ++index)
        values.append(m_out.anchor(state.bounds[index] ? state.bounds[index] : m_out.int64Zero));
    m_out.jump(join.block);
    join.incoming.append(WTF::move(values));
    join.available = std::min(join.available, state.available);
}

RegExpMatchEmitter::State RegExpMatchEmitter::finish(const Join& join, const Bounds& boundsInFront)
{
    RELEASE_ASSERT(!join.incoming.isEmpty());
    m_out.appendTo(join.block);
    auto phiOf = [&](size_t index) {
        LValue phi = m_out.phi(Machine::Int64);
        for (auto& values : join.incoming)
            m_out.addIncomingToPhi(phi, values[index]);
        return phi;
    };
    State joined { .base = phiOf(0), .available = join.available, .bounds = boundsInFront };
    for (unsigned index = join.firstChangedBound; index < join.endOfChangedBounds; ++index)
        joined.bounds[index] = phiOf(index - join.firstChangedBound + 1);
    return joined;
}

void RegExpMatchEmitter::emitAlternativesInOrder(std::span<const Sequence> alternatives, uint64_t chosen, unsigned minimumLengthAfter, const State& state, LBasicBlock fails, const Continuation& matches)
{
    while (chosen) {
        const size_t index = std::countr_zero(chosen);
        chosen &= chosen - 1;
        LBasicBlock next = chosen ? newBlock() : fails;
        emitSequence(alternatives[index].span(), minimumLengthAfter, State(state), next, matches);
        if (!chosen || !next->numberOfIncomingEdges())
            return;
        m_out.appendTo(next);
    }
}

void RegExpMatchEmitter::emitChoiceOfAlternatives(std::span<const Sequence> alternatives, std::span<const Latin1Set> beginnings, unsigned minimumLengthAfter, const State& state, LBasicBlock fails, const Continuation& matches)
{
    struct Choice {
        uint64_t alternatives;
        Latin1Set characters { };
    };
    Vector<Choice, maxChoices + 1> choices;
    Latin1Set others;
    for (unsigned character = 0; character < 256 && choices.size() <= maxChoices; ++character) {
        if (state.next && !state.next->get(character))
            continue;
        uint64_t chosen = 0;
        for (size_t index = 0; index < beginnings.size(); ++index)
            chosen |= static_cast<uint64_t>(beginnings[index].get(character)) << index;
        if (!chosen) {
            others.set(character);
            continue;
        }
        size_t place = choices.findIf([&](const Choice& choice) { return choice.alternatives == chosen; });
        if (place == notFound) {
            place = choices.size();
            choices.append({ .alternatives = chosen });
        }
        choices[place].characters.set(character);
    }
    unsigned numberEmitted = 0;
    for (const Choice& choice : choices)
        numberEmitted += std::popcount(choice.alternatives);
    if (choices.isEmpty() || choices.size() > maxChoices || numberEmitted > alternatives.size() + maxAlternativesRepeated) {
        emitAlternativesInOrder(alternatives, ~uint64_t(0) >> (64 - alternatives.size()), minimumLengthAfter, state, fails, matches);
        return;
    }

    State chosen = state;
    if (!chosen.available) {
        unsigned length = std::numeric_limits<unsigned>::max();
        for (const Sequence& alternative : alternatives)
            length = std::min(length, minimumLengthOf(alternative.span()));
        length += minimumLengthAfter;
        continueIf(m_out.aboveOrEqual(m_out.sub(m_end, chosen.base), static_cast<int64_t>(chosen.offset) + length), fails);
        chosen.available = length;
    }
    if (choices.size() == 1 && others.isEmpty()) {
        chosen.next = choices[0].characters;
        emitAlternativesInOrder(alternatives, choices[0].alternatives, minimumLengthAfter, chosen, fails, matches);
        return;
    }
    std::array<uint8_t, 256> table { };
    Vector<SwitchTarget, maxChoices> targets;
    Vector<LBasicBlock, maxChoices> blocks;
    for (size_t index = 0; index < choices.size(); ++index) {
        choices[index].characters.forEachSetBit([&](size_t character) {
            table[character] = static_cast<uint8_t>(index + 1);
        });
        blocks.append(newBlock());
        targets.append(SwitchTarget { static_cast<int64_t>(index + 1), normalEdge(blocks.last()) });
    }
    LValue character = loadCharacter(chosen, 0);
    LValue constant = m_out.relocatable(SymbolSpace::Constant, m_out.addConstantData(table, ConstantKind::Unlabeled));
    LValue choice = m_out.load8ZeroExt32(m_out.address(m_heaps.AOTImage_tables, m_out.add(constant, m_out.zeroExtPtr(character))));
    m_out.switchOn(choice, targets.span(), normalEdge(fails));
    for (size_t index = 0; index < choices.size(); ++index) {
        m_out.appendTo(blocks[index]);
        chosen.next = choices[index].characters;
        emitAlternativesInOrder(alternatives, choices[index].alternatives, minimumLengthAfter, chosen, fails, matches);
    }
}

void RegExpMatchEmitter::emitAlternatives(std::span<const Sequence> alternatives, std::span<const Latin1Set> beginnings, bool mayBeLeftOut, unsigned minimumLengthAfter, const State& state, LBasicBlock fails, const Continuation& matches, const Continuation& isLeftOut)
{
    LBasicBlock none = mayBeLeftOut ? newBlock() : fails;
    if (beginnings.empty()) {
        for (size_t index = 0; index < alternatives.size(); ++index) {
            const bool isLast = index + 1 == alternatives.size();
            LBasicBlock next = isLast ? none : newBlock();
            emitSequence(alternatives[index].span(), minimumLengthAfter, State(state), next, matches);
            if (isLast)
                break;
            if (!next->numberOfIncomingEdges())
                return;
            m_out.appendTo(next);
        }
    } else
        emitChoiceOfAlternatives(alternatives, beginnings, minimumLengthAfter, state, none, matches);
    if (!mayBeLeftOut || !none->numberOfIncomingEdges())
        return;
    m_out.appendTo(none);
    State leftOut = state;
    isLeftOut(leftOut, fails);
}

void RegExpMatchEmitter::emitGroup(const Node& node, std::span<const Node> rest, unsigned minimumLengthAfter, State&& state, LBasicBlock fails, const Continuation& next)
{
    const unsigned minimumLengthAfterGroup = minimumLengthOf(rest) + minimumLengthAfter;
    const bool mayBeLeftOut = !node.minimum;
    resetInnerGroups(node, state.bounds);
    const bool isKept = node.group && m_keepsGroups;
    LValue start = isKept ? addressOf(state) : nullptr;
    auto close = [&](State& inner) {
        if (!isKept)
            return;
        inner.bounds[2 * node.group] = start;
        inner.bounds[2 * node.group + 1] = addressOf(inner);
    };

    if (node.commits && (mayBeLeftOut || node.alternatives.size() > 1)) {
        Join join = createJoin(node.firstInnerGroup, node.lastInnerGroup);
        auto matches = [&](State& inner, LBasicBlock) {
            close(inner);
            addTo(join, inner);
        };
        auto isLeftOut = [&](State& inner, LBasicBlock) {
            addTo(join, inner);
        };
        emitAlternatives(node.alternatives.span(), node.beginnings.span(), mayBeLeftOut, minimumLengthAfterGroup, state, fails, matches, isLeftOut);
        State joined = finish(join, state.bounds);
        joined.isAtEnd = state.isAtEnd;
        emitSequence(rest, minimumLengthAfter, WTF::move(joined), fails, next);
        return;
    }

    auto matches = [&](State& inner, LBasicBlock innerFails) {
        close(inner);
        emitSequence(rest, minimumLengthAfter, WTF::move(inner), innerFails, next);
    };
    auto isLeftOut = [&](State& inner, LBasicBlock innerFails) {
        emitSequence(rest, minimumLengthAfter, WTF::move(inner), innerFails, next);
    };
    emitAlternatives(node.alternatives.span(), { }, mayBeLeftOut, minimumLengthAfterGroup, state, fails, matches, isLeftOut);
}

void RegExpMatchEmitter::emitGroupLoop(const Node& node, std::span<const Node> rest, unsigned minimumLengthAfter, State&& state, LBasicBlock fails, const Continuation& next)
{
    LBasicBlock loop = newBlock();
    LBasicBlock ends = newBlock();
    resetInnerGroups(node, state.bounds);
    LValue first = addressOf(state);
    Vector<unsigned, 8> changed;
    if (node.firstInnerGroup && m_keepsGroups) {
        for (unsigned index = 2 * node.firstInnerGroup; index < 2 * (node.lastInnerGroup + 1); ++index)
            changed.append(index);
    }
    ValueFromBlock begin = m_out.anchor(first);
    Vector<ValueFromBlock, 8> none;
    for (size_t index = 0; index < changed.size(); ++index)
        none.append(m_out.anchor(m_out.int64Zero));
    m_out.jump(loop);

    m_out.appendTo(loop);
    LValue position = m_out.phi(Machine::Int64, begin);
    State behind = WTF::move(state);
    behind.base = position;
    behind.offset = 0;
    behind.available = 0;
    behind.next = std::nullopt;
    behind.previous = std::nullopt;
    for (size_t index = 0; index < changed.size(); ++index)
        behind.bounds[changed[index]] = m_out.phi(Machine::Int64, none[index]);

    State iteration = behind;
    resetInnerGroups(node, iteration.bounds);
    auto matches = [&](State& inner, LBasicBlock) {
        pollIn(node);
        LValue end = addressOf(inner);
        if (node.group && m_keepsGroups) {
            inner.bounds[2 * node.group] = position;
            inner.bounds[2 * node.group + 1] = end;
        }
        m_out.addIncomingToPhi(position, m_out.anchor(end));
        for (unsigned index : changed)
            m_out.addIncomingToPhi(behind.bounds[index], m_out.anchor(inner.bounds[index] ? inner.bounds[index] : m_out.int64Zero));
        m_out.jump(loop);
    };
    emitAlternatives(node.alternatives.span(), node.beginnings.span(), false, 0, iteration, ends, matches, matches);

    m_out.appendTo(ends);
    if (node.minimum)
        continueIf(m_out.notEqual(position, first), fails);
    emitSequence(rest, minimumLengthAfter, WTF::move(behind), fails, next);
}

void RegExpMatchEmitter::emitLookahead(const Node& node, State& state, LBasicBlock fails)
{
    LBasicBlock continuation = newBlock();
    const bool isNegative = node.kind == Node::Kind::NegativeLookahead;
    auto matches = [&](State&, LBasicBlock) {
        m_out.jump(isNegative ? fails : continuation);
    };
    State beginning = state;
    beginning.next = std::nullopt;
    emitAlternatives(node.alternatives.span(), node.beginnings.span(), false, 0, beginning, isNegative ? continuation : fails, matches, matches);
    m_out.appendTo(continuation);
}

void RegExpMatchEmitter::emitWordBoundary(const Node& node, std::span<const Node> rest, State& state, LBasicBlock fails)
{
    const bool isBoundary = node.kind == Node::Kind::WordBoundary;
    const bool mayBeAtStart = !state.previous && !state.offset;
    std::optional<bool> isPrecededByWordCharacter = isWordCharacter(state.previous);
    if (state.base == m_start && !state.offset)
        isPrecededByWordCharacter = false;
    std::optional<bool> isWordBehind;
    if (!rest.empty() && rest.front().kind == Node::Kind::Characters && rest.front().minimum)
        isWordBehind = isWordCharacter(rest.front().characters);

    LBasicBlock continuation = newBlock();
    auto branchOnPrecedingCharacter = [&](bool isExpected) {
        LBasicBlock isWord = isExpected ? continuation : fails;
        LBasicBlock isNoWord = isExpected ? fails : continuation;
        if (isWordBehind) {
            m_out.jump(*isWordBehind ? isWord : isNoWord);
            return;
        }
        if (!state.available) {
            LBasicBlock hasMore = newBlock();
            m_out.branch(m_out.equal(addressOf(state), m_end), normalEdge(isNoWord), normalEdge(hasMore));
            m_out.appendTo(hasMore);
        }
        branchOnCharacter(loadCharacter(state, 0), m_wordCharacters, isWord, isNoWord);
    };
    if (isPrecededByWordCharacter)
        branchOnPrecedingCharacter(*isPrecededByWordCharacter != isBoundary);
    else {
        LBasicBlock isWord = newBlock();
        LBasicBlock isNoWord = newBlock();
        if (mayBeAtStart) {
            LBasicBlock hasPrevious = newBlock();
            m_out.branch(m_out.equal(state.base, m_start), normalEdge(isNoWord), normalEdge(hasPrevious));
            m_out.appendTo(hasPrevious);
        }
        branchOnCharacter(loadCharacterAt(state.base, static_cast<ptrdiff_t>(state.offset) - 1), m_wordCharacters, isWord, isNoWord);
        m_out.appendTo(isWord);
        branchOnPrecedingCharacter(!isBoundary);
        m_out.appendTo(isNoWord);
        branchOnPrecedingCharacter(isBoundary);
    }
    m_out.appendTo(continuation);
}

static bool hasRunOrLoop(const RegExpMatchNode& node)
{
    return node.isRun() || node.maximum == RegExpMatchNode::unbounded || node.alternatives.containsIf([](auto& sequence) { return sequence.containsIf(hasRunOrLoop); });
}

static bool makesTryLong(const RegExpMatchNode& node)
{
    if (node.kind != RegExpMatchNode::Kind::Group)
        return hasRunOrLoop(node);
    // The nodes of a plain group are asked in their turn. One that does not commit has the rest in each of its alternatives.
    const bool isPlain = node.alternatives.size() == 1 && node.minimum == node.maximum;
    return !isPlain && (!node.commits || hasRunOrLoop(node));
}

void RegExpMatchEmitter::emitSequence(std::span<const Node> nodes, unsigned minimumLengthAfter, State&& state, LBasicBlock fails, const Continuation& next)
{
    for (size_t index = 0; index < nodes.size(); ++index) {
        const Node& node = nodes[index];
        std::span<const Node> rest = nodes.subspan(index + 1);
        if (fails == m_retries.afterShortTry && makesTryLong(node))
            fails = m_retries.afterLongTry;
        switch (node.kind) {
        case Node::Kind::Characters: {
            if (node.isRun()) {
                if (state.isAtEnd)
                    break;
                if (m_plan.pollsInPlace)
                    emitRunOfPollingPlan(node, rest, minimumLengthAfter, WTF::move(state), fails, next);
                else
                    emitRun(node, rest, minimumLengthAfter, WTF::move(state), fails, next);
                return;
            }
            requireCharacters(nodes.subspan(index), minimumLengthAfter, state, fails);
            size_t end = index;
            unsigned length = 0;
            while (end < nodes.size() && isLiteral(nodes[end]) && length + nodes[end].minimum <= state.available)
                length += nodes[end++].minimum;
            if (length > 1) {
                emitLiterals(nodes.subspan(index, end - index), state, fails);
                index = end - 1;
            } else
                emitFixedCharacters(node, state, fails);
            break;
        }
        case Node::Kind::Group:
            if (node.maximum == Node::unbounded)
                emitGroupLoop(node, rest, minimumLengthAfter, WTF::move(state), fails, next);
            else
                emitGroup(node, rest, minimumLengthAfter, WTF::move(state), fails, next);
            return;
        case Node::Kind::StartOfSubject:
            if (state.base != m_start || state.offset)
                continueIf(m_out.equal(addressOf(state), m_start), fails);
            break;
        case Node::Kind::StartOfLine: {
            if (state.base == m_start && !state.offset)
                break;
            LBasicBlock isAtStart = newBlock();
            if (!state.previous && !state.offset) {
                LBasicBlock hasPrevious = newBlock();
                m_out.branch(m_out.equal(state.base, m_start), normalEdge(isAtStart), normalEdge(hasPrevious));
                m_out.appendTo(hasPrevious);
            }
            branchOnCharacter(loadCharacterAt(state.base, static_cast<ptrdiff_t>(state.offset) - 1), m_newlines, isAtStart, fails);
            m_out.appendTo(isAtStart);
            break;
        }
        case Node::Kind::EndOfSubject:
            continueIf(m_plan.pollsInPlace && state.available ? m_out.int32Zero : m_out.equal(addressOf(state), m_end), fails);
            break;
        case Node::Kind::EndOfLine: {
            LBasicBlock isAtEnd = newBlock();
            LBasicBlock hasMore = newBlock();
            m_out.branch(m_out.equal(addressOf(state), m_end), normalEdge(isAtEnd), normalEdge(hasMore));
            m_out.appendTo(hasMore);
            branchOnCharacter(loadCharacter(state, 0), m_newlines, isAtEnd, fails);
            m_out.appendTo(isAtEnd);
            break;
        }
        case Node::Kind::WordBoundary:
        case Node::Kind::NoWordBoundary:
            emitWordBoundary(node, rest, state, fails);
            break;
        case Node::Kind::Lookahead:
        case Node::Kind::NegativeLookahead:
            emitLookahead(node, state, fails);
            break;
        }
    }
    next(state, fails);
}

bool RegExpMatchEmitter::isSearched(Begin begin) const
{
    return m_plan.isSearched && begin != Begin::AtPlace;
}

bool RegExpMatchEmitter::testsFirstCharacterAtPlace() const
{
    if (!m_plan.firstCharacters || m_plan.firstCharacters->count() == 256)
        return false;
    if (m_plan.alternatives.size() > 1)
        return true;
    const Sequence& only = m_plan.alternatives[0];
    return only.isEmpty() || !isFixed(only.first());
}

LValue RegExpMatchEmitter::addressAt(Word32 index)
{
    return m_out.add(m_start, zeroExtended(index).value());
}

RegExpMatchEmitter::Bounds RegExpMatchEmitter::match(LBasicBlock misses, Begin where, LValue first, const Poll& poll)
{
    if (where == Begin::AtStart)
        first = m_start;
    m_poll = &poll;
    State state { .base = first };
    for (unsigned bound = 0; bound < 2 * ((m_keepsGroups ? m_plan.numberOfGroups : 0) + 1); ++bound)
        state.bounds.append(nullptr);

    LBasicBlock fails = misses;
    LBasicBlock loop { nullptr };
    LValue begin = first;
    LValue last { nullptr };
    if (isSearched(where)) {
        if (m_plan.minimumLength)
            continueIf(m_out.aboveOrEqual(m_out.sub(m_end, first), static_cast<int64_t>(m_plan.minimumLength)), misses);
        if (m_plan.maximumLengthToEnd) {
            int64_t length = *m_plan.maximumLengthToEnd;
            first = m_out.select(m_out.above(m_out.sub(m_end, first), length), m_out.sub(m_end, length), first);
        }
        last = m_plan.minimumLength ? m_out.sub(m_end, static_cast<int64_t>(m_plan.minimumLength)) : m_end;
        loop = newBlock();
        fails = newBlock();
        ValueFromBlock start = m_out.anchor(first);
        m_out.jump(loop);

        m_out.appendTo(loop);
        begin = m_out.phi(Machine::Int64, start);
        if (m_plan.firstCharacters) {
            LBasicBlock tries = newBlock();
            branchOnCharacter(loadCharacterAt(begin), *m_plan.firstCharacters, tries, fails);
            m_out.appendTo(tries);
            state.next = m_plan.firstCharacters;
        }
        state.base = begin;
        state.available = m_plan.minimumLength;
    } else if (where == Begin::AtPlace && testsFirstCharacterAtPlace()) {
        continueIf(m_out.aboveOrEqual(m_out.sub(m_end, first), static_cast<int64_t>(m_plan.minimumLength)), misses);
        LBasicBlock tries = newBlock();
        branchOnCharacter(loadCharacterAt(begin), *m_plan.firstCharacters, tries, misses);
        m_out.appendTo(tries);
        state.available = m_plan.minimumLength;
        state.next = m_plan.firstCharacters;
    }

    Join found = createJoin(1, m_plan.numberOfGroups);
    state.bounds[0] = begin;
    if (m_plan.pollsInPlace && isSearched(where)) {
        found.firstChangedBound = 0;
        found.endOfChangedBounds = state.bounds.size();
    }
    auto matches = [&](State& inner, LBasicBlock) {
        addTo(found, inner);
    };
    emitAlternatives(m_plan.alternatives.span(), m_plan.beginnings.span(), false, 0, state, fails, matches, matches);

    if (loop && fails->numberOfIncomingEdges()) {
        LBasicBlock advances = newBlock();
        m_out.appendTo(fails);
        m_out.branch(m_out.equal(begin, last), normalEdge(misses), normalEdge(advances));
        m_out.appendTo(advances);
        m_out.addIncomingToPhi(begin, m_out.anchor(m_out.add(begin, 1)));
        m_out.jump(loop);
    }
    if (m_isAnsweredByPoll)
        emitAnswerOfPoll(found, state.bounds.size(), misses);
    State end = finish(found, state.bounds);
    end.bounds[1] = end.base;
    return WTF::move(end.bounds);
}

Word32 RegExpMatchEmitter::indexOf(LValue bound)
{
    return Word32(m_out.castToInt32(m_out.sub(bound, m_start)));
}

Word32 RegExpMatchEmitter::indexOfGroupBound(LValue boundOrNull)
{
    if (!boundOrNull)
        return word32(-1);
    if (boundOrNull->opcode() != Machine::Phi)
        return indexOf(boundOrNull);
    return Word32(m_out.select(m_out.isZero64(boundOrNull), m_out.constInt32(-1), indexOf(boundOrNull).value()));
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
