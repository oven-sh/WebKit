/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

namespace JSC { namespace AOT { namespace Typed {

// Calls the functor with each value that the operation stores and what it stores it in, which is none for a root that all threads use.
template<typename AnyOperation, typename AnyPlan, typename Functor>
void forEachOperandToPublish(Opcode opcode, const AnyOperation& operation, const AnyPlan& plan, const Functor& functor)
{
    switch (opcode) {
    case Opcode::PutEnvironmentField:
        if (plan.promotedEnvironments().variableOf(operation.layout(), operation.field()))
            return functor(ValueID(), operation.valueOperand());
        break;
    case Opcode::PutModuleVariable:
    case Opcode::PutStaticField:
    case Opcode::PutGlobalBinding:
    case Opcode::SetGlobalBinding:
        return functor(ValueID(), operation.valueOperand());
    case Opcode::PutKeyedProperty:
        return functor(operation.operand(1), operation.operand(2));
    case Opcode::PutHeapFrameWord:
    case Opcode::PutHeapFrameScope:
        return functor(operation.operand(0), operation.operand(1));
    // C++ makes these stores.
    case Opcode::NewClass:
    case Opcode::DefineMethod:
    case Opcode::DefineAccessors:
    case Opcode::TryDefineLiveBinding:
    case Opcode::TryReExportFields:
        return;
    default:
        break;
    }
    operation.forEachOperand([&](ValueID operand, uint32_t index) {
        if (operand && retainedInOf(opcode, index) == RetainedIn::Operand)
            functor(operation.operand(*retainingOperandOf(opcode, index)), operand);
    });
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
