/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

// No include guard. No other #include stands between this one and TargetCPUEnd.h.

#if defined(JSC_IS_IN_SCOPE_OF_TARGET_CPU)
#error "TargetCPUEnd.h is missing"
#endif
#define JSC_IS_IN_SCOPE_OF_TARGET_CPU 1

#if ENABLE(AOT)

// B3 and AOT have these names for what is decided at run time.
#if TARGET_CPU(ARM64)
#define GPRInfo GPRInfoARM64
#define FPRInfo FPRInfoARM64
#else
#define GPRInfo GPRInfoX86_64
#define FPRInfo FPRInfoX86_64
#endif

#define B3Target TargetChosenBy<JSC::B3::ChoiceOfTranslationUnit<!JSC_COMPILES_FOR_THIS_CPU>>

#if JSC_COMPILES_FOR_THIS_CPU
#define TargetCPU ThisCPU
#if defined(JSC_HAS_DEFINED_MACRO_ASSEMBLER)
#define MacroAssembler MacroAssemblerOfThisCPU
#endif
#else
#define TargetCPU OtherCPU
#endif
#define isARM64 TargetCPU::isARM64
#define isX86 TargetCPU::isX86
#define isX86_64 TargetCPU::isX86_64
#define prologueStackPointerDelta TargetCPU::prologueStackPointerDelta

#endif

#if !JSC_COMPILES_FOR_THIS_CPU

#undef JSC_NAME_FOR_TARGET
#define JSC_NAME_FOR_TARGET(name, meaningElsewhere) name##OfOtherCPU

#pragma push_macro("WTF_CPU_X86_64")
#undef WTF_CPU_X86_64
#pragma push_macro("WTF_CPU_X86_SSE2")
#undef WTF_CPU_X86_SSE2
#pragma push_macro("WTF_CPU_ARM64")
#undef WTF_CPU_ARM64
#pragma push_macro("ENABLE_BRANCH_COMPACTION")
#undef ENABLE_BRANCH_COMPACTION
#pragma push_macro("ENABLE_YARR_JIT_UNICODE_CAN_INCREMENT_INDEX_FOR_NON_BMP")
#undef ENABLE_YARR_JIT_UNICODE_CAN_INCREMENT_INDEX_FOR_NON_BMP
#pragma push_macro("ENABLE_JUMP_ISLANDS")
#undef ENABLE_JUMP_ISLANDS
#pragma push_macro("NUMBER_OF_ARGUMENT_REGISTERS")
#undef NUMBER_OF_ARGUMENT_REGISTERS
#pragma push_macro("NUMBER_OF_CALLEE_SAVES_REGISTERS")
#undef NUMBER_OF_CALLEE_SAVES_REGISTERS

#if TARGET_CPU(ARM64)
#define WTF_CPU_ARM64 1
#define ENABLE_BRANCH_COMPACTION ENABLE_JIT
#define ENABLE_YARR_JIT_UNICODE_CAN_INCREMENT_INDEX_FOR_NON_BMP ENABLE_YARR_JIT
#define NUMBER_OF_ARGUMENT_REGISTERS NUMBER_OF_ARGUMENT_REGISTERS_ARM64
#define NUMBER_OF_CALLEE_SAVES_REGISTERS NUMBER_OF_CALLEE_SAVES_REGISTERS_ARM64
#else
#define WTF_CPU_X86_64 1
#define WTF_CPU_X86_SSE2 1
#define NUMBER_OF_ARGUMENT_REGISTERS NUMBER_OF_ARGUMENT_REGISTERS_X86_64
#define NUMBER_OF_CALLEE_SAVES_REGISTERS NUMBER_OF_CALLEE_SAVES_REGISTERS_X86_64
#endif

#endif
