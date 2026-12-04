/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTCGraph.h"

#if ENABLE(AOT)

namespace JSC { namespace AOT { namespace C {

template<typename Functor>
static void forEachChildOfCNode(const Input& input, const Node& node, const Functor& functor)
{
    switch (node.op) {
    case Op::Nop:
    case Op::Const:
    case Op::FConst:
    case Op::Var:
    case Op::LAddr:
    case Op::GAddr:
    case Op::LabelAddr:
    case Op::SPSave:
    case Op::FrameAddr:
    case Op::Fence:
    case Op::Trap:
        return;

    case Op::SetVar:
    case Op::PostSet:
        functor(node.b);
        return;

    case Op::Call:
        if (!(node.x & Node::callIsDirect))
            functor(node.a);
        for (uint32_t index = 0; index < node.c; ++index)
            functor(input.extra[node.b + 4 + index * 2]);
        return;

    case Op::Insn:
        for (uint32_t index = 0; index < node.c; ++index)
            functor(input.extra[node.b + index]);
        return;

    case Op::Select:
    case Op::CmpXchg:
        functor(node.a);
        functor(node.b);
        functor(node.c);
        return;

    case Op::Store:
    case Op::RMW:
    case Op::Add:
    case Op::Sub:
    case Op::Mul:
    case Op::Div:
    case Op::UDiv:
    case Op::Mod:
    case Op::UMod:
    case Op::And:
    case Op::Or:
    case Op::Xor:
    case Op::Shl:
    case Op::Shr:
    case Op::Sar:
    case Op::Rol:
    case Op::Ror:
    case Op::MulHi:
    case Op::UMulHi:
    case Op::Cmp:
    case Op::Comma:
    case Op::Copy:
    case Op::Atomic:
    case Op::Opaque:
        functor(node.a);
        functor(node.b);
        return;

    case Op::Load:
    case Op::Neg:
    case Op::Not:
    case Op::FAbs:
    case Op::Sqrt:
    case Op::Clz:
    case Op::Ctz:
    case Op::PopCnt:
    case Op::BSwap:
    case Op::Ext:
    case Op::SExt:
    case Op::ZExt:
    case Op::Trunc:
    case Op::I2F:
    case Op::U2F:
    case Op::F2I:
    case Op::F2U:
    case Op::F2F:
    case Op::BitCast:
    case Op::Zero:
    case Op::Alloca:
    case Op::SPRestore:
    case Op::Prefetch:
    case Op::Asm:
        functor(node.a);
        return;
    }
    RELEASE_ASSERT_NOT_REACHED();
}

Graph::Graph(const Input& input)
    : m_input(input)
{
    findBlocks();
    findEdges();
    findOrder();
    findDominators();
    surveyBlocks();
    if (m_isSupported)
        placePhis();
}

uint32_t Graph::blockAt(uint32_t label) const
{
    while (m_input.aliasOfLabel[label])
        label = m_input.aliasOfLabel[label];
    return m_blockOfLabel[label];
}

bool Graph::isValue(uint32_t variable) const
{
    if (variable == targetOfDispatch())
        return true;
    const Variable& data = m_input.variables[variable];
    return !(data.flags & (Variable::hasAddress | Variable::isVolatile)) && data.type < Type::Agg && data.type != Type::F80;
}

bool Graph::endsBlock(const Statement& statement) const
{
    if (statement.kind != StatementKind::Eval)
        return statement.kind >= StatementKind::Jmp && statement.kind <= StatementKind::IJmp;
    const Node& node = m_input.nodes[statement.a];
    return node.op == Op::Trap || (node.op == Op::Call && node.x & Node::callNeverReturns);
}

void Graph::findBlocks()
{
    m_blockOfLabel.fill(noIndex, m_input.function.endOfLabels);
    m_blocks.reserveInitialCapacity(64);
    m_blocks.append(BasicBlock());
    bool isOpen = true;
    bool holdsOnlyLabels = false;
    for (uint32_t index = 0; index < m_input.function.endOfStatements; ++index) {
        const Statement& statement = m_input.statements[index];
        if (statement.kind == StatementKind::Nop || statement.kind == StatementKind::Scope)
            continue;
        if (!isOpen || (statement.kind == StatementKind::Label && !holdsOnlyLabels)) {
            if (isOpen)
                m_blocks.last().endOfStatements = index;
            m_blocks.append(BasicBlock());
            m_blocks.last().firstStatement = index;
            isOpen = true;
            holdsOnlyLabels = true;
        }
        if (statement.kind == StatementKind::Label) {
            m_blockOfLabel[statement.a] = m_blocks.size() - 1;
            continue;
        }
        holdsOnlyLabels = false;
        if (endsBlock(statement)) {
            m_blocks.last().endOfStatements = index + 1;
            m_blocks.last().neverReturns = statement.kind == StatementKind::Eval;
            isOpen = false;
        }
    }
    ASSERT(!isOpen);
}

void Graph::findEdges()
{
    uint32_t count = m_blocks.size();
    if (m_input.numberOfLabels) {
        m_dispatch = count;
        m_blocks.append(BasicBlock());
        for (uint32_t index = 0; index < m_input.numberOfLabels; ++index)
            m_blocks.last().successors.appendIfNotContains(blockAt(m_input.labels[index]));
    }

    Vector<uint32_t> lastPredecessor(FillWith { }, count, noIndex);
    for (uint32_t from = 0; from < count; ++from) {
        BasicBlock& block = m_blocks[from];
        auto addEdge = [&](uint32_t to) {
            if (lastPredecessor[to] != from)
                block.successors.append(to);
            lastPredecessor[to] = from;
        };
        if (!block.endOfStatements) {
            addEdge(from + 1);
            continue;
        }
        const Statement& last = m_input.statements[block.endOfStatements - 1];
        switch (last.kind) {
        case StatementKind::Jmp:
            addEdge(blockAt(last.b));
            break;
        case StatementKind::Brt:
        case StatementKind::Brf:
            addEdge(from + 1);
            addEdge(blockAt(last.b));
            break;
        case StatementKind::Switch:
            for (uint32_t index = 0; index < m_input.extra[last.b]; ++index)
                addEdge(blockAt(m_input.extra[last.b + 5 + index * 5]));
            addEdge(blockAt(last.c));
            break;
        case StatementKind::IJmp:
            if (m_dispatch != noIndex)
                block.successors.append(m_dispatch);
            break;
        case StatementKind::Ret:
        case StatementKind::Ret2:
            break;
        case StatementKind::Nop:
        case StatementKind::Eval:
        case StatementKind::Label:
        case StatementKind::Scope:
            if (!block.neverReturns)
                addEdge(from + 1);
            break;
        }
    }
}

void Graph::findOrder()
{
    struct Visit {
        uint32_t block;
        uint32_t successorsSeen;
    };
    Vector<Visit> stack { { 0, 0 } };
    m_blocks[0].order = 0;
    while (!stack.isEmpty()) {
        uint32_t from = stack.last().block;
        const auto& successors = m_blocks[from].successors;
        if (stack.last().successorsSeen == successors.size()) {
            m_order.append(from);
            stack.removeLast();
            continue;
        }
        uint32_t to = successors[successors.size() - ++stack.last().successorsSeen];
        m_blocks[to].predecessors.append(from);
        if (m_blocks[to].order == noIndex) {
            m_blocks[to].order = 0;
            stack.append({ to, 0 });
        }
    }
    m_order.reverse();
    for (uint32_t index = 0; index < m_order.size(); ++index)
        m_blocks[m_order[index]].order = index;
}

uint32_t Graph::commonDominator(uint32_t first, uint32_t second) const
{
    while (first != second) {
        while (m_blocks[first].order > m_blocks[second].order)
            first = m_blocks[first].dominator;
        while (m_blocks[second].order > m_blocks[first].order)
            second = m_blocks[second].dominator;
    }
    return first;
}

// Cooper, Harvey and Kennedy, "A Simple, Fast Dominance Algorithm".
void Graph::findDominators()
{
    m_blocks[0].dominator = 0;
    for (bool changed = true; changed;) {
        changed = false;
        for (uint32_t index = 1; index < m_order.size(); ++index) {
            BasicBlock& block = m_blocks[m_order[index]];
            uint32_t dominator = noIndex;
            for (uint32_t from : block.predecessors) {
                if (m_blocks[from].dominator != noIndex)
                    dominator = dominator == noIndex ? from : commonDominator(dominator, from);
            }
            changed |= dominator != block.dominator;
            block.dominator = dominator;
        }
    }

    for (uint32_t index = 1; index < m_order.size(); ++index) {
        uint32_t to = m_order[index];
        BasicBlock& block = m_blocks[to];
        m_blocks[block.dominator].dominated.append(to);
        for (uint32_t from : block.predecessors) {
            if (m_blocks[from].order >= index) {
                block.headsLoop = true;
                block.isEnteredFromBehindItsDominator |= commonDominator(from, to) != to;
                m_blocks[block.dominator].dominatesLoopWithSeveralEntries |= block.isEnteredFromBehindItsDominator;
            }
            if (block.predecessors.size() == 1)
                continue;
            for (uint32_t runner = from; runner != block.dominator; runner = m_blocks[runner].dominator) {
                auto& frontier = m_blocks[runner].frontier;
                if (!frontier.isEmpty() && frontier.last() == to)
                    break;
                frontier.append(to);
            }
        }
    }
}

void Graph::noteUse(uint32_t variable, uint32_t block)
{
    m_isUsed[variable] = true;
    Mentions& mentions = m_mentionsOf[variable];
    if (mentions.lastBlockWithDefinition == block || mentions.lastBlockWithUse == block)
        return;
    mentions.lastBlockWithUse = block;
    m_mentions.append({ block, mentions.firstUse });
    mentions.firstUse = m_mentions.size() - 1;
}

void Graph::noteDefinition(uint32_t variable, uint32_t block)
{
    m_isUsed[variable] = true;
    Mentions& mentions = m_mentionsOf[variable];
    if (mentions.lastBlockWithDefinition == block)
        return;
    mentions.lastBlockWithDefinition = block;
    m_mentions.append({ block, mentions.firstDefinition });
    mentions.firstDefinition = m_mentions.size() - 1;
}

void Graph::survey(uint32_t index, uint32_t block)
{
    const Node& node = m_input.nodes[index];
    if (node.type == Type::F80 || node.op == Op::LabelAddr)
        m_isSupported = false;
    m_holdsVectors |= isVector(node.type);
    m_calls |= node.op == Op::Call || (node.op == Op::Copy && node.c > mostBytesCopiedInline) || (node.op == Op::Zero && node.c > mostBytesFilledInline);

    if (node.op == Op::Var || node.op == Op::PostSet)
        noteUse(node.a, block);
    else if (node.op == Op::LAddr)
        m_isUsed[node.a] = true;

    forEachChildOfCNode(m_input, node, [&](uint32_t child) {
        survey(child, block);
    });

    if (node.op == Op::SetVar || node.op == Op::PostSet)
        noteDefinition(node.a, block);
    else if (node.op == Op::Insn) {
        for (uint32_t index = 1; index < patternOf(m_input, node).numberOfResults; ++index)
            noteDefinition(m_input.extra[node.b + node.c + index - 1], block);
    } else if (node.op == Op::Call && node.x & Node::callSetsTwoVariables) {
        noteDefinition(m_input.extra[node.b + 2], block);
        noteDefinition(m_input.extra[node.b + 3] >> 8, block);
    } else if (node.op == Op::Call && node.x & Node::callReturnsAggregate) {
        m_isUsed[m_input.extra[node.b + 2]] = true;
        uint8_t parts = m_input.extra[node.b + 3];
        if (parts == Parts::x87Register || (parts >= Parts::floats && Parts::typeOfFloats(parts) == Type::F80))
            m_isSupported = false;
    }
}

void Graph::surveyBlocks()
{
    m_mentionsOf.grow(targetOfDispatch() + 1);
    m_isUsed.fill(false, targetOfDispatch() + 1);
    m_isUsed[m_input.frameThatIsLeft] = true;
    if (m_input.function.flags & Function::isVariadic)
        m_isUsed[m_input.function.saveArea] = true;

    for (uint32_t block : m_order) {
        if (block == m_dispatch) {
            noteUse(targetOfDispatch(), block);
            continue;
        }
        for (uint32_t index = m_blocks[block].firstStatement; index < m_blocks[block].endOfStatements; ++index) {
            const Statement& statement = m_input.statements[index];
            switch (statement.kind) {
            case StatementKind::Nop:
            case StatementKind::Label:
            case StatementKind::Scope:
            case StatementKind::Jmp:
                break;
            case StatementKind::Eval:
            case StatementKind::Brt:
            case StatementKind::Brf:
            case StatementKind::Ret:
            case StatementKind::Switch:
                survey(statement.a, block);
                break;
            case StatementKind::Ret2:
                survey(statement.a, block);
                survey(statement.b, block);
                break;
            case StatementKind::IJmp:
                survey(statement.a, block);
                noteDefinition(targetOfDispatch(), block);
                break;
            }
        }
    }
}

// A phi stands where definitions meet and the variable is live.
void Graph::placePhis()
{
    Vector<uint32_t> isLiveAtHead(FillWith { }, m_blocks.size(), noIndex);
    Vector<uint32_t> defines(isLiveAtHead);
    Vector<uint32_t> hasPhi(isLiveAtHead);
    Vector<uint32_t> work;
    for (uint32_t variable = 1; variable <= targetOfDispatch(); ++variable) {
        const Mentions& mentions = m_mentionsOf[variable];
        if (mentions.firstUse == noIndex || mentions.firstDefinition == noIndex || !isValue(variable))
            continue;

        for (uint32_t at = mentions.firstDefinition; at != noIndex; at = m_mentions[at].next)
            defines[m_mentions[at].block] = variable;
        for (uint32_t at = mentions.firstUse; at != noIndex; at = m_mentions[at].next) {
            isLiveAtHead[m_mentions[at].block] = variable;
            work.append(m_mentions[at].block);
        }
        while (!work.isEmpty()) {
            for (uint32_t from : m_blocks[work.takeLast()].predecessors) {
                if (isLiveAtHead[from] != variable && defines[from] != variable) {
                    isLiveAtHead[from] = variable;
                    work.append(from);
                }
            }
        }

        for (uint32_t at = mentions.firstDefinition; at != noIndex; at = m_mentions[at].next)
            work.append(m_mentions[at].block);
        while (!work.isEmpty()) {
            for (uint32_t join : m_blocks[work.takeLast()].frontier) {
                if (hasPhi[join] == variable || isLiveAtHead[join] != variable)
                    continue;
                hasPhi[join] = variable;
                m_blocks[join].variablesWithPhi.append(variable);
                if (defines[join] != variable)
                    work.append(join);
            }
        }
    }
}

} } } // namespace JSC::AOT::C

#endif // ENABLE(AOT)
