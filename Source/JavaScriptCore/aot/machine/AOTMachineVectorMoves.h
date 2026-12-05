/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTMachineOpcode.h"
#include "CCallHelpers.h"

namespace JSC { namespace AOT { namespace Machine {

#if CPU(X86_64)
enum class WideVectorMove : uint8_t { Load = 0x10, Store = 0x11 };
// Without an offset the base is a vector register.
void emitMoveOfWideVector(CCallHelpers&, Width, WideVectorMove, FPRReg, unsigned base, std::optional<GPRReg> index, unsigned shift, std::optional<int32_t> offset);

inline void emitMoveOfWideVector(CCallHelpers& jit, Width width, WideVectorMove move, FPRReg vector, MacroAssembler::Address address)
{
    emitMoveOfWideVector(jit, width, move, vector, address.base, std::nullopt, 0, address.offset);
}

inline void emitMoveOfWideVector(CCallHelpers& jit, Width width, WideVectorMove move, FPRReg vector, MacroAssembler::BaseIndex address)
{
    emitMoveOfWideVector(jit, width, move, vector, address.base, address.index, address.scale, address.offset);
}
#endif

inline void moveVectorOfWidth(CCallHelpers& jit, [[maybe_unused]] Width width, FPRReg source, FPRReg destination)
{
#if CPU(X86_64)
    if (width > Width128)
        return emitMoveOfWideVector(jit, width, WideVectorMove::Load, destination, source, std::nullopt, 0, std::nullopt);
#endif
    jit.moveVector(source, destination);
}

template<typename AddressType>
void loadVectorOfWidth(CCallHelpers& jit, [[maybe_unused]] Width width, AddressType source, FPRReg destination)
{
#if CPU(X86_64)
    if (width > Width128)
        return emitMoveOfWideVector(jit, width, WideVectorMove::Load, destination, source);
#endif
    jit.loadVector(source, destination);
}

template<typename AddressType>
void storeVectorOfWidth(CCallHelpers& jit, [[maybe_unused]] Width width, FPRReg source, AddressType destination)
{
#if CPU(X86_64)
    if (width > Width128)
        return emitMoveOfWideVector(jit, width, WideVectorMove::Store, source, destination);
#endif
    jit.storeVector(source, destination);
}

} } } // namespace JSC::AOT::Machine

#endif // ENABLE(AOT)
