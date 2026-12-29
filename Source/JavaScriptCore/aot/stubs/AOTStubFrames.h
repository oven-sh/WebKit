/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTConvention.h"
#include "AOTStubRegisters.h"
#include <array>

namespace JSC { namespace AOT {

enum class StubFrameKind : uint8_t {
    Plain,
    Adapter,
    ConstructAdapter,
    SavedFrameAdapter,
    HandlerOfJob,
    EngineCallee,
    HostCall,
    GeneratorBody,
    AsyncGeneratorBody,
    ArgumentList,
    FirstOfTwoReads,
    MethodRead,
    BelowSpilledArguments,
    PlainFunctionConstruct,
    PlainFunctionConstructMakesThis,
    ConstructAdapterMakesThis,
    AtStubEntry,
    InHostCallFrame,
    ReturnsAfterOperation,
    ModuleStart,
};
inline constexpr unsigned numberOfStubFrameKinds = 20;
static_assert(static_cast<unsigned>(StubFrameKind::ModuleStart) + 1 == numberOfStubFrameKinds);

constexpr bool hasSingleReturnSite(StubFrameKind kind)
{
    switch (kind) {
    case StubFrameKind::Adapter:
    case StubFrameKind::ConstructAdapter:
    case StubFrameKind::SavedFrameAdapter:
    case StubFrameKind::AsyncGeneratorBody:
    case StubFrameKind::ArgumentList:
    case StubFrameKind::EngineCallee:
        return true;
    case StubFrameKind::Plain:
    case StubFrameKind::ReturnsAfterOperation:
    case StubFrameKind::HandlerOfJob:
    case StubFrameKind::HostCall:
    case StubFrameKind::GeneratorBody:
    case StubFrameKind::FirstOfTwoReads:
    case StubFrameKind::MethodRead:
    case StubFrameKind::BelowSpilledArguments:
    case StubFrameKind::PlainFunctionConstruct:
    case StubFrameKind::PlainFunctionConstructMakesThis:
    case StubFrameKind::ConstructAdapterMakesThis:
    case StubFrameKind::AtStubEntry:
    case StubFrameKind::InHostCallFrame:
    case StubFrameKind::ModuleStart:
        return false;
    }
    RELEASE_ASSERT_NOT_REACHED_UNDER_CONSTEXPR_CONTEXT();
}

constexpr unsigned bytesAboveReturnAddressOf(StubFrameKind kind)
{
    switch (kind) {
    case StubFrameKind::EngineCallee:
    case StubFrameKind::BelowSpilledArguments:
    case StubFrameKind::PlainFunctionConstruct:
    case StubFrameKind::PlainFunctionConstructMakesThis:
        return sizeOfSpilledArgumentRegisters.onThisCPU();
    case StubFrameKind::Plain:
    case StubFrameKind::ReturnsAfterOperation:
    case StubFrameKind::Adapter:
    case StubFrameKind::ConstructAdapter:
    case StubFrameKind::ConstructAdapterMakesThis:
    case StubFrameKind::SavedFrameAdapter:
    case StubFrameKind::HandlerOfJob:
    case StubFrameKind::HostCall:
    case StubFrameKind::GeneratorBody:
    case StubFrameKind::AsyncGeneratorBody:
    case StubFrameKind::ArgumentList:
    case StubFrameKind::FirstOfTwoReads:
    case StubFrameKind::MethodRead:
    case StubFrameKind::AtStubEntry:
    case StubFrameKind::InHostCallFrame:
    case StubFrameKind::ModuleStart:
        return 0;
    }
    RELEASE_ASSERT_NOT_REACHED_UNDER_CONSTEXPR_CONTEXT();
}

struct ModuleStartFrame {
    static constexpr ptrdiff_t offsetOfNextStep = -8;
    static constexpr ptrdiff_t offsetOfModuleToAbandon = -16;
    static constexpr ptrdiff_t offsetOfException = -24;
    static constexpr ptrdiff_t offsetOfNextRequest = -32;
    static constexpr ptrdiff_t offsetOfEndOfRequests = -40;
    static constexpr unsigned size = 48;

    static constexpr uint64_t hasThrownBit = 1;
    static constexpr uint32_t resumesLoad = 1;
};

struct PlainFunctionConstructFrame {
    static constexpr ptrdiff_t offsetOfThis = -8;
    static constexpr ptrdiff_t offsetOfCallee = -16;
    static constexpr ptrdiff_t offsetOfWord = -24;
    static constexpr ptrdiff_t offsetOfCount = -32;
};

struct AdapterFrame {
    struct SavedRegister {
        GPRReg reg;
        ptrdiff_t offset;
    };

    static constexpr std::array<SavedRegister, 5> savedRegistersOnX86_64 { {
        { GPRInfoX86_64::notCellMaskRegister, -8 },
        { GPRInfoX86_64::numberTagRegister, -16 },
        { instanceGPR.onX86_64, -24 },
        { X86Registers::r12, -32 },
        { X86Registers::ebx, -40 },
    } };
    static constexpr std::array<SavedRegister, 4> savedRegistersOnARM64 { {
        { GPRInfoARM64::notCellMaskRegister, -8 },
        { GPRInfoARM64::numberTagRegister, -16 },
        { instanceGPR.onARM64, -24 },
        { cellCageBaseGPR.onARM64, -32 },
    } };
    static constexpr PerCPUSpan<SavedRegister> savedRegisters { savedRegistersOnX86_64, savedRegistersOnARM64 };
    static constexpr PerCPU<ptrdiff_t> offsetOfInstance { -48, -40 };
    static constexpr PerCPU<unsigned> saveAreaSize { 64, 48 };
    static_assert(savedRegistersOnARM64[0].offset == savedRegistersOnARM64[1].offset + 8);
    static_assert(savedRegistersOnARM64[3].offset == offsetOfInstance.onARM64 + 8);
    static constexpr PerCPU<ptrdiff_t> offsetOfNewTarget = offsetOfInstance - 8;
    static_assert(!(saveAreaSize % 16) && -offsetOfNewTarget <= PerCPU<ptrdiff_t> { saveAreaSize });
};

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
