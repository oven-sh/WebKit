/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "JSExportMacros.h"
#include <cstddef>
#include <wtf/Platform.h>

namespace JSC {

#if ENABLE(AOT)
#define FOR_EACH_FACT_OF_AOT_RUNTIME_LAYOUT(macro) \
    macro(ptrdiff_t, offsetOfAOTStateInVM, VM::offsetOfAOTState())
#else
#define FOR_EACH_FACT_OF_AOT_RUNTIME_LAYOUT(macro)
#endif

#if ENABLE(WEBASSEMBLY)
#define FOR_EACH_FACT_OF_WASM_RUNTIME_LAYOUT(macro) \
    macro(ptrdiff_t, offsetOfJSValuesInExternOrAnyRefTable, Wasm::ExternOrAnyRefTable::offsetOfJSValues()) \
    macro(ptrdiff_t, offsetOfFunctionsInFuncRefTable, Wasm::FuncRefTable::offsetOfFunctions()) \
    macro(ptrdiff_t, offsetOfFunctionsInFixedSizedFuncRefTable, Wasm::FuncRefTable::offsetOfFunctionsForFixedSizedTable()) \
    macro(ptrdiff_t, offsetOfWrappersInFuncRefTable, Wasm::FuncRefTable::offsetOfWrappers())
#else
#define FOR_EACH_FACT_OF_WASM_RUNTIME_LAYOUT(macro)
#endif

#define FOR_EACH_FACT_OF_RUNTIME_LAYOUT(macro) \
    macro(size_t, blockMask, MarkedBlock::blockMask) \
    macro(size_t, payloadOfMarkedBlock, MarkedSpace::blockPayload) \
    macro(size_t, largeCutoff, MarkedSpace::largeCutoff) \
    macro(size_t, numberOfSizeClasses, MarkedSpace::numSizeClasses) \
    macro(ptrdiff_t, offsetOfVMFromCellOfPreciseAllocation, PreciseAllocation::offsetOfWeakSet() + WeakSet::offsetOfVM() - PreciseAllocation::headerSize()) \
    FOR_EACH_FACT_OF_AOT_RUNTIME_LAYOUT(macro) \
    macro(ptrdiff_t, offsetOfAsyncContextTrackingEnabledInVM, OBJECT_OFFSETOF(VM, m_asyncContextTrackingEnabled)) \
    macro(ptrdiff_t, offsetOfBarrierThresholdInVM, VM::offsetOfHeapBarrierThreshold()) \
    macro(ptrdiff_t, offsetOfCallFrameForCatchInVM, VM::callFrameForCatchOffset()) \
    macro(ptrdiff_t, offsetOfMutatorShouldBeFencedInVM, VM::offsetOfHeapMutatorShouldBeFenced()) \
    macro(ptrdiff_t, offsetOfOrderedHashTableDeletedValueInVM, VM::offsetOfOrderedHashTableDeletedValue()) \
    macro(ptrdiff_t, offsetOfOrderedHashTableSentinelInVM, VM::offsetOfOrderedHashTableSentinel()) \
    macro(ptrdiff_t, offsetOfTargetMachinePCAfterCatchInVM, OBJECT_OFFSETOF(VM, targetMachinePCAfterCatch)) \
    macro(ptrdiff_t, offsetOfTargetMachinePCForThrowInVM, OBJECT_OFFSETOF(VM, targetMachinePCForThrow)) \
    macro(ptrdiff_t, offsetOfCalleeInCallLinkInfo, CallLinkInfo::offsetOfCallee()) \
    macro(ptrdiff_t, offsetOfCodeBlockInCallLinkInfo, CallLinkInfo::offsetOfCodeBlock()) \
    macro(ptrdiff_t, offsetOfMonomorphicCallDestinationInCallLinkInfo, CallLinkInfo::offsetOfMonomorphicCallDestination()) \
    macro(ptrdiff_t, offsetOfCodeBlockForCallInFunctionExecutable, FunctionExecutable::offsetOfCodeBlockForCall()) \
    macro(ptrdiff_t, offsetOfVMEntryRecordInEntryFrame, EntryFrame::vmEntryRecordOffset()) \
    macro(bool, packsArgumentsOnStack, ThisCPU::isARM64() && isDarwin()) \
    macro(bool, reservesX18, ThisCPU::isARM64() && !isLinuxOrFreeBSD()) \
    macro(bool, usesWin64CallingConvention, ThisCPU::isX86_64() && isWindows()) \
    FOR_EACH_FACT_OF_WASM_RUNTIME_LAYOUT(macro)

// What generated code has to know about the process that runs it, where that is not the same on every platform.
// The JITs have layoutOfThisRuntime. Code for an image has what the executable that is going to load it says about itself.
struct RuntimeLayout {
#define DECLARE_FACT(Type, name, valueInThisRuntime) Type name;
    FOR_EACH_FACT_OF_RUNTIME_LAYOUT(DECLARE_FACT)
#undef DECLARE_FACT
};

extern JS_EXPORT_PRIVATE constinit const RuntimeLayout layoutOfThisRuntime;

} // namespace JSC
