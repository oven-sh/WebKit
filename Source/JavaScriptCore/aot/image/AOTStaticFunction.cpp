/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTStaticFunction.h"

#if ENABLE(AOT)

#include <charconv>
#include <ranges>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC { namespace AOT {

class StaticFunction::Parser {
public:
    Parser(StaticFunction& function, std::string_view text)
        : m_function(function)
    {
        while (!text.empty()) {
            m_rest = takeUntil(text, '\n');
            Line line { .firstOperand = static_cast<uint32_t>(function.m_operands.size()) };
            parse(line);
            line.numberOfOperands = function.m_operands.size() - line.firstOperand;
            if (line.kind != Kind::Block)
                function.blocks[m_block].lines.append(function.lines.size());
            function.lines.append(line);
        }
    }

private:
    static std::string_view takeUntil(std::string_view& text, char separator)
    {
        std::string_view taken = text.substr(0, text.find(separator));
        text.remove_prefix(std::min(text.size(), taken.size() + 1));
        return taken;
    }

    std::string_view word() { return takeUntil(m_rest, ' '); }

    int64_t number()
    {
        std::string_view digits = word();
        int64_t result = none;
        RELEASE_ASSERT(digits == "-" || std::from_chars(digits.data(), digits.data() + digits.size(), result).ec == std::errc());
        return result;
    }

    static Machine::TypeKind typeNamed(std::string_view name)
    {
        static constexpr std::array types { Machine::Void, Machine::Int32, Machine::Int64, Machine::Float, Machine::Double };
        return types.at(std::string_view("vwifd").find(name));
    }

    Machine::TypeKind type() { return typeNamed(word()); }

    void result(Line& line)
    {
        std::string_view rest = word();
        std::string_view name = takeUntil(rest, '@');
        line.type = typeNamed(name.substr(0, 1));
        line.content = name.ends_with('N') || name == "f" ? StaticContent::Number : name == "iV" || name[0] == 'd' ? StaticContent::Whole : StaticContent::Any;
        RELEASE_ASSERT(rest.empty() || std::from_chars(rest.data(), rest.data() + rest.size(), line.moment).ec == std::errc());
    }

    void operands(unsigned count = none)
    {
        while (count-- && !m_rest.empty())
            m_function.m_operands.append(number());
    }

    uint32_t block(uint32_t index)
    {
        if (m_function.blocks.size() <= index)
            m_function.blocks.grow(index + 1);
        return index;
    }

    // A negative number makes the edge rare, and 0 is no edge.
    bool successor(int64_t caseValue = 0)
    {
        int64_t index = number();
        if (uint32_t target = block(std::abs(index)))
            m_function.blocks[m_block].successors.append(Successor { target, index < 0 ? Machine::EdgeClass::Rare : Machine::EdgeClass::Normal, caseValue });
        return index;
    }

    uint32_t variable()
    {
        uint32_t index = number();
        while (m_function.variables.size() <= index)
            m_function.variables.append(Machine::Void);
        return index;
    }

    void parse(Line& line)
    {
        static constexpr std::pair<std::string_view, Kind> kinds[] = {
#define NAMED(kind) { #kind, Kind::kind }
            NAMED(Const), NAMED(Get), NAMED(Set), NAMED(Block), NAMED(Invoke), NAMED(Call), NAMED(CCall), NAMED(DToI), NAMED(Slot), NAMED(Frame), NAMED(Mark), NAMED(Parameters),
#undef NAMED
        };
        std::string_view mnemonic = word();
        if (auto found = std::ranges::find(kinds, mnemonic, &std::pair<std::string_view, Kind>::first); found != std::end(kinds))
            line.kind = found->second;
        switch (line.kind) {
        case Kind::Operation:
            return parseOperation(line, mnemonic);
        case Kind::Block:
            m_block = block(number());
            return;
        case Kind::Parameters:
            for (; !m_rest.empty(); ++line.number) {
                Line parameter;
                result(parameter);
                m_function.variables.append(parameter.type);
                m_function.contentsOfParameters.append(parameter.content);
            }
            return;
        case Kind::Const:
            line.type = type();
            [[fallthrough]];
        case Kind::Mark:
            line.number = number();
            return;
        case Kind::Slot:
            line.number = number();
            line.isList = !m_rest.empty() && number();
            if (!m_rest.empty()) {
                m_function.layouts.append({ static_cast<uint64_t>(number()), static_cast<uint64_t>(number()) });
                line.note = m_function.layouts.size();
            }
            if (!m_rest.empty()) {
                Lifetime lifetime;
                while (!m_rest.empty())
                    lifetime.bounds.append(number());
                RELEASE_ASSERT(std::ranges::is_sorted(lifetime.bounds));
                m_function.lifetimes.append(WTF::move(lifetime));
                line.moment = m_function.lifetimes.size();
            }
            return;
        case Kind::Get:
            line.type = type();
            line.number = variable();
            m_function.variables[line.number] = line.type;
            return;
        case Kind::Set:
            operands(1);
            line.number = variable();
            return;
        case Kind::Call:
        case Kind::Invoke:
            result(line);
            line.number = number();
            line.access = Access::Writes;
            // It has a note, then the blocks that follow it and that handle its exception.
            if (line.kind == Kind::Invoke) {
                line.isIndirect = !line.number;
                line.note = number();
                line.moment = line.moment ?: line.note;
                successor();
                m_function.hasHandlers |= line.hasHandler = successor();
            }
            return operands();
        case Kind::CCall: {
            result(line);
            std::string_view access = word();
            line.access = access == "writes" ? Access::Writes : access == "reads" ? Access::Reads : Access::None;
            line.isIndirect = true;
            return operands();
        }
        case Kind::Frame:
        case Kind::DToI:
            return operands();
        }
    }

    void parseOperation(Line& line, std::string_view mnemonic)
    {
        static constexpr std::string_view names[] = {
#define NAMED(opcode, children, traits) #opcode,
            FOR_EACH_AOT_MACHINE_OPCODE(NAMED)
#undef NAMED
        };
        if (mnemonic == "Site") {
            line.note = number();
            RELEASE_ASSERT(line.note && !(line.note % 16));
            mnemonic = word();
        }
        line.opcode = static_cast<Machine::Opcode>(std::ranges::find(names, mnemonic) - names);
        RELEASE_ASSERT(line.opcode < Machine::numberOfOpcodes);
        RELEASE_ASSERT(!line.note || line.opcode == Machine::Load || line.opcode == Machine::Store);
        if (bool stores = Machine::isStore(line.opcode); stores || Machine::isLoad(line.opcode)) {
            line.type = Machine::Int32;
            if (line.opcode == Machine::Load)
                result(line);
            line.access = stores ? Access::Writes : Access::Reads;
            operands(1 + stores);
            line.number = number();
            if (uint32_t heap = number())
                line.heap = m_heaps.ensure(heap, [&] { return m_function.heaps.add(Machine::rootHeapIndex, "static"_s); }).iterator->value;
            return;
        }
        if (!Machine::isTerminal(line.opcode))
            return operands();
        operands(line.opcode != Machine::Jump);
        // The first successor of a switch is its default.
        for (bool hasValue = false; !m_rest.empty(); hasValue = line.opcode == Machine::Switch)
            RELEASE_ASSERT(successor(hasValue ? number() : 0));
    }

    StaticFunction& m_function;
    std::string_view m_rest;
    uint32_t m_block { 0 };
    HashMap<uint32_t, Machine::HeapIndex> m_heaps;
};

StaticFunction::StaticFunction(std::string_view text)
{
    Parser(*this, text);
    dropUnusedLines();
    simplifyEdges();
    copyTestsIntoPredecessors();
    classifyEdges();
    findOrder();
    placePhis();
    demoteCrowdedVariables();
}

void StaticFunction::dropUnusedLines()
{
    Vector<Vector<uint32_t, 1>> sets(variables.size());
    Vector<uint32_t> pending;
    auto use = [&](uint32_t number, bool asPointer) {
        if (number == none || (asPointer ? lines[number].isUsedAsPointer : lines[number].isUsed))
            return;
        lines[number].isUsed = true;
        lines[number].isUsedAsPointer = asPointer;
        pending.append(number);
    };
    for (uint32_t number = 0; number < lines.size(); ++number) {
        const Line& line = lines[number];
        if (line.kind == Kind::Set)
            sets[line.number].append(number);
        else if (line.access == Access::Writes || line.kind == Kind::Parameters || line.kind == Kind::Mark || Machine::isTerminal(line.opcode))
            use(number, false);
    }
    Vector<uint8_t> usesOfVariables(FillWith { }, variables.size(), 0);
    while (!pending.isEmpty()) {
        const Line& line = lines[pending.takeLast()];
        if (line.kind == Kind::Get && usesOfVariables[line.number] < 1 + line.isUsedAsPointer) {
            usesOfVariables[line.number] = 1 + line.isUsedAsPointer;
            for (uint32_t set : sets[line.number])
                use(set, line.isUsedAsPointer);
        }
        auto operands = operandsOf(line);
        for (uint32_t operand : operands)
            use(operand, false);
        if (Machine::isMemoryAccess(line.opcode))
            use(operands.back(), true);
        else if (line.kind == Kind::Set || line.opcode == Machine::Add)
            use(operands.front(), line.isUsedAsPointer);
    }
    for (Block& block : blocks)
        block.lines.removeAllMatching([&](uint32_t number) { return !lines[number].isUsed; });
}

void StaticFunction::simplifyEdges()
{
    constexpr unsigned longestChain = 16;
    for (Block& block : blocks) {
        if (block.successors.isEmpty() || lines[block.lines.last()].hasHandler)
            continue;
        for (Successor& next : block.successors) {
            for (unsigned steps = 0; steps < longestChain && lines[blocks[next.block].lines[0]].opcode == Machine::Jump; ++steps)
                next.block = blocks[next.block].successors[0].block;
        }
        block.successors.removeAllMatching([first = block.successors[0].block](const Successor& next) { return next.block == first; }, 1);
        if (block.successors.size() == 1)
            lines[block.lines.last()].opcode = Machine::Jump;
    }
}

// An inlined predicate sets a variable that the next block tests.
void StaticFunction::copyTestsIntoPredecessors()
{
    constexpr unsigned mostLines = 8;
    constexpr unsigned longestChain = 6;
    Vector<uint32_t> owners(FillWith { }, lines.size(), none);
    Vector<bool> isCopyable(blocks.size(), [&](size_t index) {
        for (uint32_t number : blocks[index].lines)
            owners[number] = index;
        return blocks[index].lines.size() <= mostLines && std::ranges::all_of(blocks[index].lines, [&](uint32_t number) {
            auto [kind, opcode] = std::pair { lines[number].kind, lines[number].opcode };
            if (kind == Kind::Get)
                return lines[number].type == Machine::Int32;
            return kind == Kind::Const || kind == Kind::Set || opcode == Machine::Equal || opcode == Machine::NotEqual || opcode == Machine::Jump || opcode == Machine::Branch;
        });
    });
    for (uint32_t number = 0; number < lines.size(); ++number) {
        for (uint32_t operand : operandsOf(lines[number])) {
            if (lines[number].isUsed && operand != none && owners[operand] != owners[number])
                isCopyable[owners[operand]] = false;
        }
    }

    for (Block& block : blocks) {
        auto valueOf = [&](this auto& valueOf, uint32_t number) -> std::optional<int64_t> {
            const Line& line = lines[number];
            if (line.kind == Kind::Const && line.type == Machine::Int32)
                return static_cast<int32_t>(line.number);
            if (line.opcode == Machine::Equal || line.opcode == Machine::NotEqual) {
                if (lines[operandsOf(line)[1]].kind != Kind::Const)
                    return std::nullopt;
                auto [left, right] = std::pair { valueOf(operandsOf(line)[0]), valueOf(operandsOf(line)[1]) };
                return left && right ? std::optional<int64_t>((left == right) == (line.opcode == Machine::Equal)) : std::nullopt;
            }
            for (size_t at = line.kind == Kind::Get ? block.lines.reverseFind(number) + 1 : 0; at--;) {
                if (const Line& set = lines[block.lines[at]]; set.kind == Kind::Set && set.number == line.number)
                    return valueOf(operandsOf(set)[0]);
            }
            return std::nullopt;
        };
        for (unsigned steps = 0; steps < longestChain && block.successors.size() == 1; ++steps) {
            const Block& next = blocks[block.successors[0].block];
            if (&next == &block || !isCopyable[block.successors[0].block] || next.lines.size() > 4 * mostLines)
                break;
            block.lines.removeLast();
            uint32_t firstCopy = lines.size();
            for (uint32_t number : next.lines) {
                Line copy = lines[number];
                uint32_t from = std::exchange(copy.firstOperand, m_operands.size());
                for (uint32_t index = 0; index < copy.numberOfOperands; ++index) {
                    uint32_t operand = m_operands[from + index];
                    size_t at = next.lines.find(operand);
                    m_operands.append(at == notFound ? operand : firstCopy + at);
                }
                block.lines.append(lines.size());
                lines.append(copy);
            }
            block.successors = next.successors;
            if (auto known = block.successors.size() == 2 ? valueOf(m_operands.last()) : std::nullopt) {
                block.successors.removeAt(!!*known);
                lines.last().opcode = Machine::Jump;
            }
        }
    }
}

void StaticFunction::classifyEdges()
{
    auto calls = [&](const Block& block) { return std::ranges::any_of(block.lines, [&](uint32_t number) { return lines[number].kind == Kind::Call || lines[number].kind == Kind::CCall; }); };
    for (Block& block : blocks) {
        if (block.successors.size() < 2 || lines[block.lines.last()].hasHandler)
            continue;
        for (Successor& next : block.successors) {
            const Block& target = blocks[next.block];
            const Successor& other = block.successors[&next == block.successors.begin()];
            if (lines[target.lines.last()].opcode == Machine::Oops)
                next.edgeClass = Machine::EdgeClass::Rare;
            // A call that is only skipped, such as that of a destructor.
            else if (block.successors.size() == 2 && next.edgeClass == other.edgeClass && target.successors.size() == 1 && target.successors[0].block == other.block && calls(target))
                next.edgeClass = Machine::EdgeClass::Rare;
        }
    }
}

// Phis that do not fit the registers would be moved from one spill slot to another at each join.
void StaticFunction::demoteCrowdedVariables()
{
    constexpr unsigned mostPhisInBlock = 16;
    constexpr unsigned mostCrowdedJoins = 6;
    heapsOfVariables.fill(Machine::rootHeapIndex, variables.size());
    Vector<uint32_t> crowdedJoins(FillWith { }, variables.size(), 0);
    for (const Block& block : blocks) {
        if (block.variablesWithPhis.size() <= mostPhisInBlock)
            continue;
        for (uint32_t variable : block.variablesWithPhis) {
            if (crowdedJoins[variable]++ == mostCrowdedJoins)
                heapsOfVariables[variable] = heaps.add(Machine::rootHeapIndex, "variable"_s);
        }
    }
    for (Block& block : blocks)
        block.variablesWithPhis.removeAllMatching([&](uint32_t variable) { return heapsOfVariables[variable]; });
    for (Line& line : lines) {
        if (line.kind == Kind::Set && (line.heap = heapsOfVariables[line.number]))
            line.access = Access::Writes;
    }
}

void StaticFunction::findOrder()
{
    // Rare successors are visited first, so that they come last, and what they write does not end the loads of the others.
    Vector<uint32_t> postorder;
    Vector<std::pair<uint32_t, uint32_t>> stack { { 0, 0 } };
    while (!stack.isEmpty()) {
        auto [index, step] = stack.last();
        size_t count = blocks[index].successors.size();
        if (stack.last().second++ == 2 * count) {
            postorder.append(stack.takeLast().first);
            continue;
        }
        const Successor& next = blocks[index].successors[count - 1 - step % count];
        if ((next.edgeClass != Machine::EdgeClass::Normal) != (step < count))
            continue;
        if (blocks[next.block].predecessors.isEmpty())
            stack.append({ next.block, 0 });
        blocks[next.block].predecessors.append(index);
    }
    postorder.reverse();
    for (uint32_t position = 0; position < postorder.size(); ++position)
        blocks[postorder[position]].position = position;
    auto rest = postorder.span().subspan(1);
    for (uint32_t index : rest)
        std::ranges::sort(blocks[index].predecessors, std::greater { }, [&](uint32_t from) { return blocks[from].position; });

    blocks[0].dominator = 0;
    // A walk ends where an earlier one for the same block has been.
    Vector<uint32_t> lastWalks(FillWith { }, blocks.size(), 0);
    uint32_t walk = 0;
    for (bool changed = true; std::exchange(changed, false);) {
        for (uint32_t index : rest) {
            uint32_t common = none;
            ++walk;
            for (uint32_t other : blocks[index].predecessors) {
                if (blocks[other].dominator == none)
                    continue;
                if (common == none)
                    common = other;
                while (common != other && lastWalks[other] != walk) {
                    uint32_t& later = blocks[common].position > blocks[other].position ? common : other;
                    lastWalks[later] = walk;
                    later = blocks[later].dominator;
                }
            }
            changed |= std::exchange(blocks[index].dominator, common) != common;
        }
    }

    for (uint32_t index : rest | std::views::reverse)
        blocks[blocks[index].dominator].numberDominated += blocks[index].numberDominated;
    Vector<uint32_t> numberPlaced(FillWith { }, blocks.size(), 1);
    order.fill(0, postorder.size());
    for (uint32_t index : rest) {
        Block& block = blocks[index];
        block.position = blocks[block.dominator].position + numberPlaced[block.dominator];
        numberPlaced[block.dominator] += block.numberDominated;
        order[block.position] = index;
    }
}

void StaticFunction::placePhis()
{
    struct Mentions {
        Vector<uint32_t, 2> sets;
        Vector<uint32_t, 2> getsAtHeads;
    };
    Vector<Mentions> mentions(variables.size());
    Vector<Vector<uint32_t, 2>> frontiers(blocks.size());
    auto endsWith = [](const auto& list, uint32_t index) { return !list.isEmpty() && list.last() == index; };
    for (uint32_t index : order) {
        for (uint32_t number : blocks[index].lines) {
            const Line& line = lines[number];
            if ((line.kind != Kind::Get && line.kind != Kind::Set) || endsWith(mentions[line.number].sets, index))
                continue;
            (line.kind == Kind::Set ? mentions[line.number].sets : mentions[line.number].getsAtHeads).append(index);
        }
        for (uint32_t above : blocks[index].predecessors) {
            for (; above != blocks[index].dominator && !endsWith(frontiers[above], index); above = blocks[above].dominator)
                frontiers[above].append(index);
        }
    }

    Vector<uint32_t> lastSet(FillWith { }, blocks.size(), none);
    Vector<uint32_t> lastLive = lastSet;
    for (uint32_t variable = 0; variable < variables.size(); ++variable) {
        auto& sets = mentions[variable].sets;
        auto& pending = mentions[variable].getsAtHeads;
        if (sets.isEmpty() || (sets.size() == 1 && std::ranges::all_of(pending, [&](uint32_t index) { return index != sets[0] && blocks[sets[0]].dominates(blocks[index]); })))
            continue;
        for (uint32_t index : sets)
            lastSet[index] = variable;
        while (!pending.isEmpty()) {
            uint32_t index = pending.takeLast();
            if (std::exchange(lastLive[index], variable) == variable)
                continue;
            for (uint32_t from : blocks[index].predecessors) {
                if (lastSet[from] != variable)
                    pending.append(from);
            }
        }
        while (!sets.isEmpty()) {
            for (uint32_t join : frontiers[sets.takeLast()]) {
                if (lastLive[join] != variable || endsWith(blocks[join].variablesWithPhis, variable))
                    continue;
                blocks[join].variablesWithPhis.append(variable);
                sets.append(join);
            }
        }
    }
}

Vector<Machine::HeapIndex> StaticFunction::heapsWrittenAround(uint32_t head)
{
    if (m_headThatVisited.isEmpty())
        m_headThatVisited.fill(none, blocks.size());
    m_headThatVisited[blocks[head].dominator] = head;
    Vector<Machine::HeapIndex> written;
    for (Vector<uint32_t> pending { head }; !pending.isEmpty();) {
        uint32_t index = pending.takeLast();
        if (std::exchange(m_headThatVisited[index], head) == head)
            continue;
        pending.appendVector(blocks[index].predecessors);
        for (uint32_t number : blocks[index].lines) {
            if (lines[number].access != Access::Writes)
                continue;
            if (lines[number].heap == Machine::rootHeapIndex)
                return { Machine::rootHeapIndex };
            written.append(lines[number].heap);
        }
    }
    return written;
}

} } // namespace JSC::AOT

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

#endif // ENABLE(AOT)
