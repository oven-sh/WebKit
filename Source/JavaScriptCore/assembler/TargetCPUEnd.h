/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

// No include guard.

#if !defined(JSC_IS_IN_SCOPE_OF_TARGET_CPU)
#error "TargetCPUBegin.h is missing"
#endif
#undef JSC_IS_IN_SCOPE_OF_TARGET_CPU

#undef GPRInfo
#undef FPRInfo
#undef B3Target
#undef TargetCPU
#undef isARM64
#undef isX86
#undef isX86_64
#undef prologueStackPointerDelta

#if JSC_COMPILES_FOR_THIS_CPU
#undef MacroAssembler
#endif

#if !JSC_COMPILES_FOR_THIS_CPU

#undef JSC_NAME_FOR_TARGET
#define JSC_NAME_FOR_TARGET(name, meaningElsewhere) meaningElsewhere

#pragma pop_macro("WTF_CPU_X86_64")
#pragma pop_macro("WTF_CPU_X86_SSE2")
#pragma pop_macro("WTF_CPU_ARM64")
#pragma pop_macro("ENABLE_BRANCH_COMPACTION")
#pragma pop_macro("ENABLE_YARR_JIT_UNICODE_CAN_INCREMENT_INDEX_FOR_NON_BMP")
#pragma pop_macro("ENABLE_JUMP_ISLANDS")
#pragma pop_macro("NUMBER_OF_ARGUMENT_REGISTERS")
#pragma pop_macro("NUMBER_OF_CALLEE_SAVES_REGISTERS")

#endif
