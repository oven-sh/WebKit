/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(DFG_JIT)

#include "CCallHelpers.h"
#include "DFGOperations.h"
#include "Intrinsic.h"

namespace JSC::DFG {

class Graph;
struct Node;

// The forms that nodes for built-in objects have with threads, for both tiers. See "Built-in objects" in docs/ThreadsJIT.md.
// Each function returns its slow cases. The registers of a call all differ, and its operands stay as they are.
namespace SharedBuiltins {

using JumpList = CCallHelpers::JumpList;
// The FTL has it in a register.
using RunningVM = Variant<VM*, GPRReg>;

// Any other stays a call.
bool mayInline(Intrinsic);

// With threads a WebAssembly function has no intrinsic. Its entry for call caches checks the thread, and is faster than a direct call.
bool prefersCallCache(JSFunction*);

// A PutInternalField that may fill in a new object, behind the fence of its allocation.
bool mayInitializeField(Node*);

struct Context {
    VM& vm;
    RunningVM runningVM;
    unsigned variant;
    // The results, the operands and then the scratch ones.
    std::array<GPRReg, 8> registers { };
    GPRReg operator[](unsigned index) const { return registers[index]; }
};
using Emitter = JumpList (*)(CCallHelpers&, const Context&);

// The whole of a node. Its children are the operands, and it gets a register for a result even if it has none.
// Its slow cases call operationBuiltinWithThreads(). MapIteratorStep has two results and an operation of its own.
struct Form {
    uint8_t numberOfScratch;
    bool writes;
    Emitter emit;
    // What the emitter has to know of the node, which is gone when the FTL runs it.
    unsigned variant { 0 };
};
Form formOf(Graph&, Node*);
bool hasSlowCases(Node*);

void loadWeakRandom(CCallHelpers&, RunningVM, JSGlobalObject*, GPRReg result);

// The link to the first entry with that hash. The chain behind it can be followed with no further test.
JumpList loadFirstLink(CCallHelpers&, GPRReg table, GPRReg storage, GPRReg hash, GPRReg link);

JumpList loadEnumeratedProperty(CCallHelpers&, GPRReg base, GPRReg enumerator, GPRReg index, GPRReg result, GPRReg scratch);

// For a /g or /y RegExp it fails unless lastIndex is writable and the thread has its own. For any other the result only tells whether it is an int32.
JumpList loadLastIndexForSearch(CCallHelpers&, RunningVM, GPRReg object, GPRReg isGlobalOrSticky, GPRReg result, GPRReg scratch);
// For code that uses the word in the object. With the forms for threads it also jumps for one that threads can share.
CCallHelpers::Jump branchIfLastIndexCannotBeStored(CCallHelpers&, Graph&, GPRReg object);
JumpList branchIfSearchMayTakeLong(CCallHelpers&, RunningVM, GPRReg regExp, GPRReg length, GPRReg start, GPRReg scratch1, GPRReg scratch2);
// The VM can be in `result`, and for the store in `scratch2`.
JumpList loadLastIndex(CCallHelpers&, RunningVM, GPRReg object, GPRReg result, GPRReg scratch);
JumpList storeLastIndex(CCallHelpers&, RunningVM, GPRReg object, GPRReg value, GPRReg scratch1, GPRReg scratch2);
// RegExp::forCurrentThread(), in place.
JumpList replaceByCopyOfThread(CCallHelpers&, RunningVM, GPRReg regExp, GPRReg scratch1, GPRReg scratch2);
JumpList checkCanRecordMatch(CCallHelpers&, RunningVM, GPRReg realm, GPRReg scratch);
// Behind that check. The thread's RegExpGlobalData is at JSGlobalObject::regExpGlobalDataOffset() from this, which is the realm without threads.
GPRReg baseForRecordingMatch(CCallHelpers&, RunningVM, GPRReg realm, GPRReg scratch);

} // namespace SharedBuiltins

// Only BeginHold and the nodes of Atomics can leave an exception, in the VM.
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationBuiltinWithThreads, EncodedJSValue, (JSGlobalObject*, JSCell* child1, EncodedJSValue child2, EncodedJSValue child3, EncodedJSValue child4, int32_t nodeType));
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationMapIteratorStep, UGPRPair, (JSCell*));
JSC_DECLARE_JIT_OPERATION(operationAsyncIteratorNext, EncodedJSValue, (JSGlobalObject*, JSObject* iterator, EncodedJSValue resumeValue));
// It does not look for a `then`, which another thread may have added.
JSC_DECLARE_JIT_OPERATION(operationNewFulfilledPromise, JSCell*, (JSGlobalObject*, EncodedJSValue));

// These stand in for operations that are only for programs without threads.
#define OR_WITH_THREADS(operation) (threadsEnabled() ? operation##WithThreads : operation)
JSC_DECLARE_JIT_OPERATION(operationArrayPushWithThreads, EncodedJSValue, (JSGlobalObject*, EncodedJSValue, JSArray*));
JSC_DECLARE_JIT_OPERATION(operationArrayPushMultipleSlowWithThreads, EncodedJSValue, (JSGlobalObject*, JSArray*, EncodedJSValue* buffer, int32_t elementCount));
JSC_DECLARE_JIT_OPERATION(operationMakeAtomString1WithThreads, JSString*, (JSGlobalObject*, JSString*));
JSC_DECLARE_JIT_OPERATION(operationMakeAtomString2WithThreads, JSString*, (JSGlobalObject*, JSString*, JSString*));
JSC_DECLARE_JIT_OPERATION(operationMakeAtomString3WithThreads, JSString*, (JSGlobalObject*, JSString*, JSString*, JSString*));
JSC_DECLARE_JIT_OPERATION(operationGetByValObjectStringWithThreads, EncodedJSValue, (JSGlobalObject*, JSCell*, JSCell* string));
JSC_DECLARE_JIT_OPERATION(operationPutByValCellStringStrictWithThreads, void, (JSGlobalObject*, JSCell*, JSCell* string, EncodedJSValue encodedValue));
JSC_DECLARE_JIT_OPERATION(operationPutByValCellStringSloppyWithThreads, void, (JSGlobalObject*, JSCell*, JSCell* string, EncodedJSValue encodedValue));
JSC_DECLARE_JIT_OPERATION(operationRegExpExecNonGlobalOrStickyWithThreads, EncodedJSValue, (JSGlobalObject*, RegExp*, JSString*));
JSC_DECLARE_JIT_OPERATION(operationRegExpExecStickyKnownRegExpWithThreads, EncodedJSValue, (JSGlobalObject*, RegExp*, RegExpObject*, JSString*));
JSC_DECLARE_JIT_OPERATION(operationRegExpMatchFastGlobalStringWithThreads, EncodedJSValue, (JSGlobalObject*, RegExp*, JSString*));
JSC_DECLARE_JIT_OPERATION(operationRegExpTestStringWithThreads, size_t, (JSGlobalObject*, RegExpObject*, JSString*));
JSC_DECLARE_JIT_OPERATION(operationNewRegExpWithLastIndexWithThreads, JSCell*, (JSGlobalObject*, JSCell*, EncodedJSValue));
JSC_DECLARE_JIT_OPERATION(operationStringSubstrWithThreads, JSCell*, (JSGlobalObject*, JSCell*, int32_t, int32_t));
JSC_DECLARE_JIT_OPERATION(operationCompareStringLessWithThreads, uintptr_t, (JSGlobalObject*, JSString*, JSString*));
JSC_DECLARE_JIT_OPERATION(operationCompareStringLessEqWithThreads, uintptr_t, (JSGlobalObject*, JSString*, JSString*));
JSC_DECLARE_JIT_OPERATION(operationCompareStringGreaterWithThreads, uintptr_t, (JSGlobalObject*, JSString*, JSString*));
JSC_DECLARE_JIT_OPERATION(operationCompareStringGreaterEqWithThreads, uintptr_t, (JSGlobalObject*, JSString*, JSString*));
JSC_DECLARE_JIT_OPERATION(operationHasOwnPropertyWithThreads, size_t, (JSGlobalObject*, JSObject*, EncodedJSValue));
JSC_DECLARE_JIT_OPERATION(operationMapHashWithThreads, UCPUStrictInt32, (JSGlobalObject*, EncodedJSValue input));
// If Graph::usesThreads(), the result of MapGet for a Map is the bits of the value, since an entry in stripes has no lasting address.
JSC_DECLARE_JIT_OPERATION(operationFindInSharedTable, JSValue*, (JSGlobalObject*, JSCell*, EncodedJSValue, int32_t));
JSC_DECLARE_JIT_OPERATION(operationFindRopeInSharedTable, EncodedJSValue, (JSGlobalObject*, JSCell*, JSString*));
JSC_DECLARE_JIT_OPERATION(operationMapGetWithThreads, JSValue*, (JSGlobalObject*, JSCell*, EncodedJSValue, int32_t));
JSC_DECLARE_JIT_OPERATION(operationSetGetWithThreads, JSValue*, (JSGlobalObject*, JSCell*, EncodedJSValue, int32_t));
JSC_DECLARE_JIT_OPERATION(operationSetAddWithThreads, void, (JSGlobalObject*, JSCell*, EncodedJSValue, int32_t));
JSC_DECLARE_JIT_OPERATION(operationMapSetWithThreads, void, (JSGlobalObject*, JSCell*, EncodedJSValue, EncodedJSValue, int32_t));
JSC_DECLARE_JIT_OPERATION(operationWeakSetAddWithThreads, void, (JSGlobalObject*, JSCell*, JSCell*, int32_t));
JSC_DECLARE_JIT_OPERATION(operationWeakMapSetWithThreads, void, (JSGlobalObject*, JSCell*, JSCell*, EncodedJSValue, int32_t));
JSC_DECLARE_JIT_OPERATION(operationSetDeleteWithThreads, size_t, (JSGlobalObject*, JSCell*, EncodedJSValue, int32_t));
JSC_DECLARE_JIT_OPERATION(operationMapDeleteWithThreads, size_t, (JSGlobalObject*, JSCell*, EncodedJSValue, int32_t));

} // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
