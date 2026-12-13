/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <wtf/Platform.h>

// Elsewhere automata are interpreted. ARM64E would need an entry through the JIT cage.
#if ENABLE(JIT) && ENABLE(YARR_JIT) && (CPU(X86_64) || (CPU(ARM64) && CPU(ADDRESS64) && !CPU(ARM64E)))
#define ENABLE_YARR_LINEAR_JIT 1
#endif

#if ENABLE(YARR_LINEAR_JIT)

#include "MacroAssemblerCodeRef.h"
#include "MatchResult.h"
#include "Yarr.h"
#include <wtf/Vector.h>

namespace JSC { namespace Yarr {

class LinearAutomaton;

// A snapshot of an automaton. It does not refer to the automaton's cache, and stays right when that is cleared.
struct LinearCode {
    explicit operator bool() const { return !!code; }

    // As LinearAutomaton::run(), or JSRegExpResult::JITCodeFailure at an edge that was not compiled.
    template<typename CharType>
    ALWAYS_INLINE MatchResult execute(std::span<const CharType> subject, unsigned start, int* output) const
    {
        using Function = UGPRPair SYSV_ABI (*)(const void* subject, UCPURegister start, UCPURegister length, int* output, const uint8_t* data);
        return MatchResult(untagCFunctionPtr<Function, YarrEntryPtrTag>(code.code().taggedPtr())(subject.data(), start, subject.size(), output, data.span().data()));
    }

    MacroAssemblerCodeRef<YarrEntryPtrTag> code;
    Vector<uint8_t> data;
};

// Leaves the code empty if it fails.
void jitCompileLinear(LinearAutomaton&, CharSize, LinearCode&);

} } // namespace JSC::Yarr

#endif // ENABLE(YARR_LINEAR_JIT)
