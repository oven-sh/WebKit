/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "ARM64Registers.h"
#include "X86_64Registers.h"
#include <array>
#include <stdint.h>
#include <wtf/text/ASCIILiteral.h>

namespace JSC {

// One type for the registers of both processors, so that code which is compiled once can hold those of either.
namespace MachineRegisters {

#define JSC_DECLARE_REGISTER(id, name, isReserved, isCalleeSave) id,
#define JSC_DECLARE_REGISTER_ALIAS(id, name, alias) id = alias,

enum RegisterID : int8_t {
    FOR_EACH_X86_64_GP_REGISTER(JSC_DECLARE_REGISTER)
    beforeFirstGPROfARM64 = -1,
    FOR_EACH_ARM64_GP_REGISTER(JSC_DECLARE_REGISTER)
    FOR_EACH_ARM64_REGISTER_ALIAS(JSC_DECLARE_REGISTER_ALIAS)
    InvalidGPRReg = -1,
};
static_assert(!eax && !x0);

enum FPRegisterID : int8_t {
    FOR_EACH_X86_64_FP_REGISTER(JSC_DECLARE_REGISTER)
    beforeFirstFPROfARM64 = -1,
    FOR_EACH_ARM64_FP_REGISTER(JSC_DECLARE_REGISTER)
    InvalidFPRReg = -1,
};
static_assert(!xmm0 && !q0);

#undef JSC_DECLARE_REGISTER
#undef JSC_DECLARE_REGISTER_ALIAS

inline constexpr unsigned maxNumberOfGPRs = sp + 1;
inline constexpr unsigned maxNumberOfFPRs = q31 + 1;

} // namespace MachineRegisters

#define JSC_REGISTER_NAME(id, name, isReserved, isCalleeSave) name,

namespace X86Registers {

using MachineRegisters::RegisterID;
using MachineRegisters::FPRegisterID;
using enum RegisterID;
using enum FPRegisterID;
using XMMRegisterID = FPRegisterID;

inline ASCIILiteral gprName(RegisterID id)
{
    static constexpr std::array names { FOR_EACH_X86_64_GP_REGISTER(JSC_REGISTER_NAME) };
    return names[id];
}

inline ASCIILiteral fprName(FPRegisterID id)
{
    static constexpr std::array names { FOR_EACH_X86_64_FP_REGISTER(JSC_REGISTER_NAME) };
    return names[id];
}

} // namespace X86Registers

namespace ARM64Registers {

using MachineRegisters::RegisterID;
using MachineRegisters::FPRegisterID;
using enum RegisterID;
using enum FPRegisterID;

inline ASCIILiteral gprName(RegisterID id)
{
    static constexpr std::array names { FOR_EACH_ARM64_GP_REGISTER(JSC_REGISTER_NAME) };
    return names[id];
}

inline ASCIILiteral fprName(FPRegisterID id)
{
    static constexpr std::array names { FOR_EACH_ARM64_FP_REGISTER(JSC_REGISTER_NAME) };
    return names[id];
}

} // namespace ARM64Registers

#undef JSC_REGISTER_NAME

} // namespace JSC
