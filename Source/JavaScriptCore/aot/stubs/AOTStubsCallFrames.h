/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTConvention.h"
#include "AOTStubFrames.h"
#include "AOTTargetAssembler.h"
#include "StackAlignment.h"
#include <array>
#include <wtf/ScopedLambda.h>

namespace JSC { namespace AOT {

struct EngineCalleeFrame {
    static constexpr std::array<AdapterFrame::SavedRegister, 2> savedRegistersOnX86_64 { {
        { GPRInfoX86_64::numberTagRegister, -8 },
        { GPRInfoX86_64::notCellMaskRegister, -16 },
    } };
    static constexpr PerCPUSpan<AdapterFrame::SavedRegister> savedRegisters { savedRegistersOnX86_64, { } };
    static constexpr PerCPU<unsigned> saveAreaSize { savedRegisters.size() * sizeof(CPURegister) };
    static_assert(!(saveAreaSize % stackAlignmentBytes()));
};

void emitSpillArgumentRegisters(CCallHelpers&);
void emitDropSpilledArgumentRegisters(CCallHelpers&);
void emitReturnDroppingSpilledArgumentRegisters(CCallHelpers&);

void emitDropArgumentListFrames(CCallHelpers&, GPRReg scratch);
void emitMoveStackWordsToArgumentListFrame(CCallHelpers&, unsigned numberOfWords, unsigned bytesAboveFrameRecord);
[[nodiscard]] CCallHelpers::Jump emitMoveStackWordsKeepingReturnAddress(CCallHelpers&, unsigned numberOfWords, unsigned bytesAboveFrameRecord);

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
