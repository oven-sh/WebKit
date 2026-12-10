/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT) && CPU(X86_64)

#include "AOTCompiledFrame.h"
#include "AOTNativeFrame.h"
#include <optional>
#include <span>

namespace JSC { namespace AOT {

struct StubInstruction {
    enum class Kind : uint8_t {
        Other,
        Push,
        Pop,
        AddToStackPointer,
        SetStackPointerOffFramePointer,
        SetStackPointerOtherwise,
        MoveStackPointerToFramePointer,
        SetFramePointerOtherwise,
        Leave,
        Branch,
        Jump,
        IndirectJump,
        Return,
        Trap,
        Unknown,
    };

    Kind kind;
    uint8_t size;
    // The register that is pushed or popped, a number of bytes, or the distance from the next instruction.
    int32_t operand { 0 };
};

JS_EXPORT_PRIVATE StubInstruction decodeStubInstruction(std::span<const uint8_t> code);

struct ExitOfStub {
    const void* returnAddress;
    void* const* wordAboveReturnAddress;
    CallFrame* framePointer;
    bool mayBeBelowSpilledArguments;
};

// Nothing says what a stub has on the stack at a given instruction, and what calls have left there looks like what it was called with.
// So this follows the code as far as a return, or a jump in the place of one.
JS_EXPORT_PRIVATE std::optional<ExitOfStub> findExitOfStub(std::span<const uint8_t> sharedCode, const SampledRegisters&, const SuspendedThreadStack&);

} } // namespace JSC::AOT

#endif // ENABLE(AOT) && CPU(X86_64)
