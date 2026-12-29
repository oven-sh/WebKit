/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <wtf/Platform.h>

// CPU() is the processor that this code runs on. TARGET_CPU() is the one that the generators of machine code in this translation unit write for.
// They differ in othercpu/, where ENABLE(AOT_CROSS_COMPILATION) compiles the sources of those generators a second time.
// What is compiled twice stands between TargetCPUBegin.h and TargetCPUEnd.h, where CPU() means TARGET_CPU(). Everything else has one meaning in all translation units.
#define TARGET_CPU(name) (defined JSC_TARGET_CPU_##name && JSC_TARGET_CPU_##name)

#if defined(JSC_COMPILES_FOR_OTHER_CPU)
#define JSC_COMPILES_FOR_THIS_CPU 0
#if CPU(X86_64)
#define JSC_TARGET_CPU_ARM64 1
#else
#define JSC_TARGET_CPU_X86_64 1
#endif
#else
#define JSC_COMPILES_FOR_THIS_CPU 1
#if CPU(X86_64)
#define JSC_TARGET_CPU_X86_64 1
#elif CPU(ARM64)
#define JSC_TARGET_CPU_ARM64 1
#elif CPU(RISCV64)
#define JSC_TARGET_CPU_RISCV64 1
#endif
#endif

// Whether the registers, the assemblers and the conventions of a processor are declared.
#define JSC_KNOWS_X86_64 (CPU(X86_64) || ENABLE(AOT))
#define JSC_KNOWS_ARM64 (CPU(ARM64) || ENABLE(AOT))

#define JSC_FRIEND_CLASS_OF_EITHER_CPU(name) friend class name; friend class name##OfOtherCPU

#ifdef __cplusplus
namespace JSC {
class CCallHelpers;
class CCallHelpersOfOtherCPU;
class LinkBuffer;
class LinkBufferOfOtherCPU;
class MacroAssembler;
using CCallHelpersOfThisCPU = CCallHelpers;
using MacroAssemblerOfThisCPU = MacroAssembler;
}
#endif

#if !JSC_COMPILES_FOR_THIS_CPU

#define JSC_NAME_FOR_TARGET(name, meaningElsewhere) meaningElsewhere

// Code that is compiled once may name the types of operands through these. It fails to compile here if it names what belongs to one processor.
#define MacroAssembler JSC_NAME_FOR_TARGET(MacroAssembler, MacroAssemblerOperands)
#define AssemblyHelpers JSC_NAME_FOR_TARGET(AssemblyHelpers, MacroAssemblerOperands)
#define CCallHelpers JSC_NAME_FOR_TARGET(CCallHelpers, MacroAssemblerOperands)

// What else has a definition for each processor. A name that is missing here is defined twice, and Tools/Scripts/aot/check-other-cpu.py reports it if the linker does not.
#define Assembler JSC_NAME_FOR_TARGET(Assembler, Assembler)
#define BBQJIT JSC_NAME_FOR_TARGET(BBQJIT, BBQJIT)
#define BBQJITImpl JSC_NAME_FOR_TARGET(BBQJITImpl, BBQJITImpl)
#define BaselineJITRegisters JSC_NAME_FOR_TARGET(BaselineJITRegisters, BaselineJITRegisters)
#define BinarySwitch JSC_NAME_FOR_TARGET(BinarySwitch, BinarySwitch)
#define CodeGenerator JSC_NAME_FOR_TARGET(CodeGenerator, CodeGenerator)
#define GenerateDispatchTable JSC_NAME_FOR_TARGET(GenerateDispatchTable, GenerateDispatchTable)
#define LinkBuffer JSC_NAME_FOR_TARGET(LinkBuffer, LinkBuffer)
#define MacroAssemblerBase JSC_NAME_FOR_TARGET(MacroAssemblerBase, MacroAssemblerBase)
#define OMGExpression JSC_NAME_FOR_TARGET(OMGExpression, OMGExpression)
#define OMGIRGenerator JSC_NAME_FOR_TARGET(OMGIRGenerator, OMGIRGenerator)
#define PreferredArgumentImpl JSC_NAME_FOR_TARGET(PreferredArgumentImpl, PreferredArgumentImpl)
#define ScratchRegisterAllocator JSC_NAME_FOR_TARGET(ScratchRegisterAllocator, ScratchRegisterAllocator)
#define SuppressRegisterAllocationValidation JSC_NAME_FOR_TARGET(SuppressRegisterAllocationValidation, SuppressRegisterAllocationValidation)
#define YarrJITDefaultRegisters JSC_NAME_FOR_TARGET(YarrJITDefaultRegisters, YarrJITDefaultRegisters)
#define canGenerateSharedRoutine JSC_NAME_FOR_TARGET(canGenerateSharedRoutine, canGenerateSharedRoutine)
#define canImportStubCallClosure JSC_NAME_FOR_TARGET(canImportStubCallClosure, canImportStubCallClosure)
#define g_generateWithOriginsDispatchTable JSC_NAME_FOR_TARGET(g_generateWithOriginsDispatchTable, g_generateWithOriginsDispatchTable)
#define generateCode JSC_NAME_FOR_TARGET(generateCode, generateCode)
#define icEntrypointSavedRegisters JSC_NAME_FOR_TARGET(icEntrypointSavedRegisters, icEntrypointSavedRegisters)
#define jsCallingConvention JSC_NAME_FOR_TARGET(jsCallingConvention, jsCallingConvention)
#define makeGenerateWithOriginsDispatchTable JSC_NAME_FOR_TARGET(makeGenerateWithOriginsDispatchTable, makeGenerateWithOriginsDispatchTable)
#define parseAndCompileBBQ JSC_NAME_FOR_TARGET(parseAndCompileBBQ, parseAndCompileBBQ)
#define parseAndCompileOMG JSC_NAME_FOR_TARGET(parseAndCompileOMG, parseAndCompileOMG)
#define preferredArgumentFPR JSC_NAME_FOR_TARGET(preferredArgumentFPR, preferredArgumentFPR)
#define preferredArgumentGPR JSC_NAME_FOR_TARGET(preferredArgumentGPR, preferredArgumentGPR)
#define registerDeadBehindFrameTeardown JSC_NAME_FOR_TARGET(registerDeadBehindFrameTeardown, registerDeadBehindFrameTeardown)
#define toInfoFromReg JSC_NAME_FOR_TARGET(toInfoFromReg, toInfoFromReg)
#define wasmCallingConvention JSC_NAME_FOR_TARGET(wasmCallingConvention, wasmCallingConvention)

#endif
