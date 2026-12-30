/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "AOTRemovableFeature.h"
#include "BytecodeStructs.h"
#include "CodeBlock.h"
#include "LinkTimeConstant.h"
#include "PreciseJumpTargetsInlines.h"

namespace JSC {

#pragma clang attribute push(__attribute__((minsize)), apply_to = function)

// What BytecodeGenerator::emitWithDecimalOperator() puts ahead of an operator. Unless left and right are Decimals, it has no effect and goes on at end.
struct DecimalOperatorPreamble {
    JSInstructionStream::Offset begin;
    JSInstructionStream::Offset moves;
    JSInstructionStream::Offset call;
    JSInstructionStream::Offset end;
    VirtualRegister left;
    VirtualRegister right;

    // BytecodeOptimizer can have changed where the operands are read, and what follows the test of the result.
    static NEVER_INLINE std::optional<DecimalOperatorPreamble> tryAt(CodeBlock* codeBlock, JSInstructionStream::Ref instruction)
    {
        JSC_REMOVABLE_DEFINITION(Decimal, &DecimalOperatorPreamble::tryAt);
        auto targetOf = [&]<typename Op>() -> JSInstructionStream::Offset { return instruction.offset() + jumpTargetForInstruction<Op>(codeBlock, instruction); };
        DecimalOperatorPreamble result { instruction.offset(), 0, 0, 0, { }, { } };
        for (unsigned i = 0; i < 2 && instruction->is<OpIsObject>(); ++i) {
            result.right = instruction->as<OpIsObject>().m_operand;
            if (!i)
                result.left = result.right;
            instruction = instruction.next();
            if (!instruction->is<OpJfalse>())
                return std::nullopt;
            auto target = targetOf.template operator()<OpJfalse>();
            if (result.end && result.end != target)
                return std::nullopt;
            result.end = target;
            instruction = instruction.next();
        }
        if (!result.end || !instruction->is<OpMov>())
            return std::nullopt;

        result.moves = instruction.offset();
        VirtualRegister function = instruction->as<OpMov>().m_src;
        if (!function.isConstant() || codeBlock->constantSourceCodeRepresentation(function) != SourceCodeRepresentation::LinkTimeConstant
            || static_cast<LinkTimeConstant>(codeBlock->unlinkedCodeBlock()->getConstant(function).asInt32AsAnyInt()) != LinkTimeConstant::decimalOperator)
            return std::nullopt;

        while (instruction->is<OpMov>())
            instruction = instruction.next();
        if (!instruction->is<OpCall>())
            return std::nullopt;
        result.call = instruction.offset();
        instruction = instruction.next();
        if (!instruction->is<OpJstricteq>() || targetOf.template operator()<OpJstricteq>() != result.end || result.end <= instruction.offset())
            return std::nullopt;
        return result;
    }

    unsigned cost(CodeBlock* codeBlock) const
    {
        unsigned result = 0;
        for (auto instruction = codeBlock->instructions().at(begin); instruction.offset() < end; instruction = instruction.next())
            result += opcodeLengths[instruction->opcodeID()] + 1;
        return result;
    }

    bool returnsOrJumpsOverOrdinaryOperator(CodeBlock* codeBlock) const
    {
        auto last = codeBlock->instructions().at(call).next().next();
        if (last->is<OpMov>())
            last = last.next();
        if (last.next().offset() != end)
            return false;
        if (!last->is<OpJmp>())
            return last->is<OpRet>();
        auto targetOf = [&](JSInstructionStream::Ref jump) -> JSInstructionStream::Offset { return jump.offset() + jumpTargetForInstruction<OpJmp>(codeBlock, jump); };
        auto behind = last.next().next();
        return targetOf(last) == behind.offset() || (behind->is<OpJmp>() && targetOf(last) == targetOf(behind));
    }
};

void computePreciseJumpTargets(CodeBlock*, std::span<const DecimalOperatorPreamble> withoutJumps, Vector<JSInstructionStream::Offset, 32>& out);

template<typename Functor>
void forEachDecimalOperatorPreamble(CodeBlock* codeBlock, NOESCAPE const Functor& functor)
{
    if (!Options::useDecimal() || !Options::useDecimalOperators()) [[likely]]
        return;

    auto& instructions = codeBlock->instructions();
    for (JSInstructionStream::Offset offset = 0; offset < instructions.size();) {
        auto instruction = instructions.at(offset);
        if (auto preamble = DecimalOperatorPreamble::tryAt(codeBlock, instruction)) {
            functor(*preamble);
            offset = preamble->end;
        } else
            offset += instruction->size();
    }
}

#pragma clang attribute pop

} // namespace JSC
