/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(DFG_JIT)

#include "CCallHelpers.h"
#include "DFGOperations.h"
#include "ForEachCursor.h"
#include "Intrinsic.h"

namespace JSC::DFG {

struct Node;

// The forms that nodes for built-in objects have with threads, for both tiers. See "Built-in objects" in docs/ThreadsJIT.md.
// Each function returns its slow cases. The registers of a call all differ, and its operands stay as they are.
namespace SharedBuiltins {

using JumpList = CCallHelpers::JumpList;
// The FTL has it in a register.
using RunningVM = Variant<VM*, GPRReg>;

// Any other stays a call.
bool mayInline(Intrinsic);

void loadWeakRandom(CCallHelpers&, RunningVM, JSGlobalObject*, GPRReg result);

// The link to the first entry with that hash. The chain behind it can be followed with no further test.
JumpList loadFirstLink(CCallHelpers&, GPRReg table, GPRReg storage, GPRReg hash, GPRReg link);
JumpList loadSize(CCallHelpers&, GPRReg table, GPRReg result);
// At the end the key is empty. The key of a Set is also its value.
JumpList stepIterator(CCallHelpers&, VM&, bool isMap, GPRReg iterator, GPRReg iterable, GPRReg key, GPRReg value, std::array<GPRReg, 3> scratch);
JumpList stepCursor(CCallHelpers&, VM&, bool isMap, GPRReg cursor, GPRReg from, GPRReg result, std::array<GPRReg, 4> scratch);
ForEachCursor::Field fieldOfCursorReadBy(Node*);
JumpList findInWeakTable(CCallHelpers&, bool isMap, GPRReg table, GPRReg key, GPRReg hash, GPRReg result, std::array<GPRReg, 4> scratch);

JumpList loadEnumeratedProperty(CCallHelpers&, GPRReg base, GPRReg enumerator, GPRReg index, GPRReg result, GPRReg scratch);

JumpList loadLastIndex(CCallHelpers&, RunningVM, GPRReg object, GPRReg result, GPRReg scratch);
JumpList storeLastIndex(CCallHelpers&, RunningVM, GPRReg object, GPRReg value, GPRReg scratch1, GPRReg scratch2);
// RegExp::forCurrentThread(), in place.
JumpList replaceByCopyOfThread(CCallHelpers&, RunningVM, GPRReg regExp, GPRReg scratch1, GPRReg scratch2);
JumpList checkCanRecordMatch(CCallHelpers&, RunningVM, GPRReg realm, GPRReg scratch);
// Behind that check. The thread's RegExpGlobalData is at JSGlobalObject::regExpGlobalDataOffset() from this, which is the realm without threads.
GPRReg baseForRecordingMatch(CCallHelpers&, RunningVM, GPRReg realm, GPRReg scratch);

JumpList tryClaimGenerator(CCallHelpers&, GPRReg generator, GPRReg body, GPRReg state, GPRReg scratch);
void releaseGenerator(CCallHelpers&, GPRReg generator, GPRReg body, GPRReg isDone, GPRReg scratch);

JumpList beginHold(CCallHelpers&, RunningVM, GPRReg lock, std::array<GPRReg, 4> scratch);
JumpList endHold(CCallHelpers&, RunningVM, GPRReg lock, std::array<GPRReg, 3> scratch);
JumpList loadThreadLocal(CCallHelpers&, RunningVM, GPRReg local, GPRReg result, GPRReg scratch);
JumpList storeThreadLocal(CCallHelpers&, RunningVM, GPRReg local, GPRReg value, GPRReg scratch1, GPRReg scratch2);

} // namespace SharedBuiltins

JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationMapOrSetSizeWithThreads, UCPUStrictInt32, (JSCell*));
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationMapIteratorStep, UGPRPair, (JSCell*));
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationAdvanceForEachCursor, EncodedJSValue, (JSCell*, int32_t));
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationWeakMapGetWithThreads, EncodedJSValue, (JSCell*, JSCell*));
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationGetLastIndexWithThreads, EncodedJSValue, (RegExpObject*));
JSC_DECLARE_JIT_OPERATION(operationTrySetLastIndexWithThreads, size_t, (JSGlobalObject*, RegExpObject*, EncodedJSValue));
JSC_DECLARE_JIT_OPERATION(operationAsyncIteratorNext, EncodedJSValue, (JSGlobalObject*, JSObject* iterator, EncodedJSValue resumeValue));
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationClaimGenerator, UCPUStrictInt32, (JSCell*, EncodedJSValue));
JSC_DECLARE_JIT_OPERATION(operationBeginHold, void, (JSGlobalObject*, JSCell*));
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationEndHold, void, (JSCell*));
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationGetThreadLocal, EncodedJSValue, (JSCell*));
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationPutThreadLocal, void, (JSCell*, EncodedJSValue));

} // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
