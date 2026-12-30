/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "DFGThreadSupport.h"

#if ENABLE(DFG_JIT)

#include "DFGClobberize.h"
#include "DFGDoesGC.h"
#include "DFGGraph.h"
#include "DFGInsertionSet.h"
#include "DFGNaturalLoops.h"
#include "DFGSharedElements.h"
#include "JSCJSValueInlines.h"
#include <wtf/CommaPrinter.h>
#include <wtf/StringPrintStream.h>

namespace JSC::DFG {

// See performSharedElementsLowering().
static ThreadSupport byArrayMode(Node* node, ThreadSupport ifGeneric)
{
    switch (node->arrayMode().type()) {
    case Array::DirectArguments:
    case Array::ScopedArguments:
    case Array::ForceExit:
    case Array::String:
        return ThreadSupport::Safe;
    case Array::Generic:
        return ifGeneric;
    case Array::Undecided:
    case Array::Int32:
    case Array::Double:
    case Array::Contiguous:
        return node->op() == GetArrayLength || ((node->op() == GetByVal || node->op() == PutByVal || node->op() == PutByValDirect) && node->arrayMode().speculation() == Array::InBounds) ? ThreadSupport::HasForm : ThreadSupport::Refused;
    default:
        return node->arrayMode().isSomeTypedArrayView() ? ThreadSupport::Safe : ThreadSupport::Refused;
    }
}

#pragma GCC diagnostic push
#pragma GCC diagnostic error "-Wswitch"

ThreadSupport threadSupportOf(Graph& graph, Node* node)
{
    using enum ThreadSupport;
    ASSERT(graph.m_planStage >= PlanStage::AfterFixup);

#define ENTRY(op, ...) case op: return __VA_ARGS__;
    switch (node->op()) {
    // Constants, locals and hints
    ENTRY(JSConstant, Safe)
    ENTRY(DoubleConstant, Safe)
    ENTRY(Int52Constant, Safe)
    ENTRY(Identity, Safe)
    ENTRY(IdentityWithProfile, Safe)
    ENTRY(GetCallee, Safe)
    ENTRY(SetCallee, Safe)
    ENTRY(GetArgumentCountIncludingThis, Safe)
    ENTRY(SetArgumentCountIncludingThis, Safe)
    ENTRY(GetArgument, Safe)
    ENTRY(GetLocal, Safe)
    ENTRY(SetLocal, Safe)
    ENTRY(PutStack, Safe)
    ENTRY(KillStack, Safe)
    ENTRY(GetStack, Safe)
    ENTRY(MovHint, Safe)
    ENTRY(ZombieHint, Safe)
    ENTRY(ExitOK, Safe)
    ENTRY(Phantom, Safe)
    ENTRY(Check, Safe)
    ENTRY(CheckVarargs, Safe)
    ENTRY(Upsilon, Safe)
    ENTRY(Phi, Safe)
    ENTRY(Flush, Safe)
    ENTRY(PhantomLocal, Safe)
    ENTRY(ExtractFromTuple, Safe)
    ENTRY(SetArgumentDefinitely, Safe)
    ENTRY(SetArgumentMaybe, Safe)
    ENTRY(InitializeEntrypointArguments, Safe)
    ENTRY(PutHint, Safe)
    ENTRY(BottomValue, Safe)
    ENTRY(FilterCallLinkStatus, Safe)
    ENTRY(FilterGetByStatus, Safe)
    ENTRY(FilterInByStatus, Safe)
    ENTRY(FilterPutByStatus, Safe)
    ENTRY(FilterDeleteByStatus, Safe)
    ENTRY(FilterCheckPrivateBrandStatus, Safe)
    ENTRY(FilterSetPrivateBrandStatus, Safe)
    ENTRY(LazyJSConstant, Safe)

    // Arithmetic
    ENTRY(ArithBitNot, Safe)
    ENTRY(ArithBitAnd, Safe)
    ENTRY(ArithBitOr, Safe)
    ENTRY(ArithBitXor, Safe)
    ENTRY(ArithBitLShift, Safe)
    ENTRY(ArithBitRShift, Safe)
    ENTRY(ArithBitURShift, Safe)
    ENTRY(ValueToInt32, Safe)
    ENTRY(UInt32ToNumber, Safe)
    ENTRY(BooleanToNumber, Safe)
    ENTRY(DoubleAsInt32, Safe)
    ENTRY(DoubleRep, Safe)
    ENTRY(Int52Rep, Safe)
    ENTRY(ValueRep, Safe)
    ENTRY(PurifyNaN, Safe)
    ENTRY(FiatInt52, Safe)
    ENTRY(ArithAdd, Safe)
    ENTRY(ArithClz32, Safe)
    ENTRY(ArithSub, Safe)
    ENTRY(ArithNegate, Safe)
    ENTRY(ArithMul, Safe)
    ENTRY(ArithIMul, Safe)
    ENTRY(ArithDiv, Safe)
    ENTRY(ArithMod, Safe)
    ENTRY(ArithAbs, Safe)
    ENTRY(ArithSign, Safe)
    ENTRY(ArithMin, Safe)
    ENTRY(ArithMax, Safe)
    ENTRY(ArithFRound, Safe)
    ENTRY(ArithF16Round, Safe)
    ENTRY(ArithPow, Safe)
    ENTRY(ArithRound, Safe)
    ENTRY(ArithFloor, Safe)
    ENTRY(ArithCeil, Safe)
    ENTRY(ArithTrunc, Safe)
    ENTRY(ArithSqrt, Safe)
    ENTRY(ArithUnary, Safe)
    ENTRY(ValueBitNot, Safe)
    ENTRY(ValueBitAnd, Safe)
    ENTRY(ValueBitOr, Safe)
    ENTRY(ValueBitXor, Safe)
    ENTRY(ValueBitLShift, Safe)
    ENTRY(ValueBitRShift, Safe)
    ENTRY(ValueBitURShift, Safe)
    ENTRY(Inc, Safe)
    ENTRY(Dec, Safe)
    ENTRY(ValueNegate, Safe)
    ENTRY(ValueAdd, Safe)
    ENTRY(ValueSub, Safe)
    ENTRY(ValueMul, Safe)
    ENTRY(ValueDiv, Safe)
    ENTRY(ValuePow, Safe)
    ENTRY(ValueMod, Safe)

    // Comparisons and tests of types
    ENTRY(CompareLess, Safe)
    ENTRY(CompareLessEq, Safe)
    ENTRY(CompareGreater, Safe)
    ENTRY(CompareGreaterEq, Safe)
    ENTRY(CompareEq, Safe)
    ENTRY(CompareStrictEq, Safe)
    ENTRY(SameValue, Safe)
    ENTRY(ToBoolean, Safe)
    ENTRY(LogicalNot, Safe)
    ENTRY(CompareBelow, Safe)
    ENTRY(CompareBelowEq, Safe)
    ENTRY(CompareEqPtr, Safe)
    ENTRY(CheckIsConstant, Safe)
    ENTRY(CheckNotEmpty, Safe)
    ENTRY(AssertNotEmpty, Safe)
    ENTRY(CheckBadValue, Safe)
    ENTRY(AssertInBounds, Safe)
    ENTRY(CheckInBounds, Safe)
    ENTRY(CheckInBoundsInt52, Safe)
    ENTRY(IsEmpty, Safe)
    ENTRY(IsEmptyStorage, Safe)
    ENTRY(IsUndefinedOrNull, Safe)
    ENTRY(IsBoolean, Safe)
    ENTRY(IsNumber, Safe)
    ENTRY(IsObject, Safe)
    ENTRY(NumberIsNaN, Safe)
    ENTRY(NumberIsFinite, Safe)
    ENTRY(NumberIsInteger, Safe)
    ENTRY(NumberIsSafeInteger, Safe)
    ENTRY(CheckIdent, Safe)
    ENTRY(CheckTypeInfoFlags, Safe)
    ENTRY(CheckJSCast, Safe)
    ENTRY(CheckNotJSCast, Safe)
    ENTRY(IsCellWithType, Safe)
    ENTRY(HasStructureWithFlags, Safe)
    ENTRY(TypeOfIsUndefined, Safe)
    ENTRY(TypeOfIsObject, Safe)
    ENTRY(TypeOfIsFunction, Safe)
    ENTRY(IsCallable, Safe)
    ENTRY(IsConstructor, Safe)
    ENTRY(TypeOf, Safe)

    // Control
    ENTRY(Jump, Safe)
    ENTRY(EntrySwitch, Safe)
    ENTRY(Return, Safe)
    ENTRY(Unreachable, Safe)
    ENTRY(LoopHint, Safe)
    ENTRY(ForceOSRExit, Safe)
    ENTRY(Branch, Safe)
    ENTRY(Switch, Safe)
    ENTRY(Throw, Safe)
    ENTRY(ThrowStaticError, Safe)

    // Polls, tiers and OSR
    ENTRY(CheckTraps, HasForm)
    ENTRY(CheckTierUpInLoop, Safe)
    ENTRY(CheckTierUpAndOSREnter, Safe)
    ENTRY(CheckTierUpAtReturn, Safe)
    ENTRY(ExtractOSREntryLocal, Safe)
    ENTRY(ExtractCatchLocal, Safe)
    ENTRY(ClearCatchLocals, Safe)

    // Calls
    ENTRY(GetExecutable, Safe)
    ENTRY(Call, HasForm)
    ENTRY(DirectCall, HasForm)
    ENTRY(Construct, HasForm)
    ENTRY(DirectConstruct, HasForm)
    ENTRY(TailCall, HasForm)
    ENTRY(DirectTailCall, HasForm)
    ENTRY(TailCallInlinedCaller, HasForm)
    ENTRY(DirectTailCallInlinedCaller, HasForm)
    ENTRY(CallDirectEval, Safe)

    // Watchpoints and barriers
    ENTRY(InvalidationPoint, HasForm)
    ENTRY(NotifyWrite, HasForm)
    ENTRY(StoreBarrier, Safe)
    ENTRY(FencedStoreBarrier, Safe)

    // Objects, functions and scopes
    ENTRY(ToThis, Safe)
    ENTRY(CreateThis, HasForm)
    ENTRY(NewObject, Safe)
    ENTRY(PhantomNewObject, Safe)
    ENTRY(MaterializeNewObject, Safe)
    ENTRY(CreateActivation, Safe)
    ENTRY(PhantomCreateActivation, Safe)
    ENTRY(MaterializeCreateActivation, Safe)
    ENTRY(PushWithScope, Generic)
    ENTRY(NewFunction, Safe)
    ENTRY(NewGeneratorFunction, Safe)
    ENTRY(NewAsyncGeneratorFunction, Safe)
    ENTRY(NewAsyncFunction, Safe)
    ENTRY(PhantomNewFunction, Safe)
    ENTRY(PhantomNewGeneratorFunction, Safe)
    ENTRY(PhantomNewAsyncFunction, Safe)
    ENTRY(PhantomNewAsyncGeneratorFunction, Safe)
    ENTRY(SetFunctionName, Generic)

    // Variables
    ENTRY(GetScope, Safe)
    ENTRY(GetEvalScope, Safe)
    ENTRY(SkipScope, Safe)
    ENTRY(ResolveScope, Generic)
    ENTRY(ResolveScopeForHoistingFuncDeclInEval, Generic)
    ENTRY(GetGlobalObject, Safe)
    ENTRY(GetGlobalThis, Safe)
    ENTRY(UnwrapGlobalProxy, Safe)
    ENTRY(GetClosureVar, Safe)
    ENTRY(GetLazyClosureVar, Safe)
    ENTRY(PutClosureVar, Safe)
    ENTRY(GetGlobalVar, Safe)
    ENTRY(GetGlobalLexicalVariable, Safe)
    ENTRY(PutGlobalVariable, Safe)
    ENTRY(GetDynamicVar, Generic)
    ENTRY(PutDynamicVar, Generic)

    // Structures, prototypes and named properties
    ENTRY(CheckStructure, Safe)
    ENTRY(CheckStructureOrEmpty, Safe)
    ENTRY(CheckStructureImmediate, Safe)
    ENTRY(MatchStructure, Safe)
    ENTRY(PutStructure, HasForm)
    ENTRY(AllocatePropertyStorage, HasForm)
    ENTRY(ReallocatePropertyStorage, HasForm)
    ENTRY(GetButterfly, HasForm)
    ENTRY(NukeStructureAndSetButterfly, HasForm)
    ENTRY(GetGetter, Safe)
    ENTRY(GetSetter, Safe)
    ENTRY(GetByOffset, HasForm)
    ENTRY(GetGetterSetterByOffset, HasForm)
    ENTRY(MultiGetByOffset, HasForm)
    ENTRY(PutByOffset, HasForm)
    ENTRY(MultiPutByOffset, HasForm)
    ENTRY(MultiDeleteByOffset, node->multiDeleteByOffsetData().writesStructures() ? Refused : Safe) // Only those that delete nothing are cached.
    ENTRY(GetPrototypeOf, HasForm)
    ENTRY(OverridesHasInstance, Safe)
    ENTRY(InstanceOfCustom, Generic)
    ENTRY(PutByIdWithThis, Generic)
    ENTRY(PutByValWithThis, Generic)
    ENTRY(PutGetterById, Generic)
    ENTRY(PutSetterById, Generic)
    ENTRY(PutGetterSetterById, Generic)
    ENTRY(PutGetterByVal, Generic)
    ENTRY(PutSetterByVal, Generic)

    // Only with threads
    ENTRY(RetestStructure, HasForm)
    ENTRY(ExpectAccess, HasForm)
    ENTRY(CheckReload, HasForm)
    ENTRY(BeginWrite, HasForm)
    ENTRY(EndWrite, HasForm)
    ENTRY(PublicationFence, HasForm)
    ENTRY(BeginStrip, HasForm)
    ENTRY(StripGoesOn, HasForm)
    ENTRY(ReleaseHolds, HasForm)

    // Inline caches
    ENTRY(GetById, HasForm)
    ENTRY(GetByIdFlush, HasForm)
    ENTRY(GetByIdWithThis, HasForm)
    ENTRY(GetByIdDirect, HasForm)
    ENTRY(GetByIdDirectFlush, HasForm)
    ENTRY(GetByValWithThis, HasForm)
    ENTRY(PutById, HasForm)
    ENTRY(PutByIdFlush, HasForm)
    ENTRY(PutByIdDirect, HasForm)
    ENTRY(DeleteById, HasForm)
    ENTRY(DeleteByVal, HasForm)
    ENTRY(InById, HasForm)
    ENTRY(InByVal, HasForm)
    ENTRY(InstanceOf, HasForm)
    ENTRY(GetPrivateName, HasForm)
    ENTRY(GetPrivateNameById, HasForm)
    ENTRY(PutPrivateName, HasForm)
    ENTRY(PutPrivateNameById, HasForm)
    ENTRY(CheckPrivateBrand, HasForm)
    ENTRY(SetPrivateBrand, HasForm)
    ENTRY(HasPrivateName, HasForm)
    ENTRY(HasPrivateBrand, HasForm)
    ENTRY(GetByIdMegamorphic, Refused) // Not made.
    ENTRY(GetByIdWithThisMegamorphic, Refused) // Not made.
    ENTRY(GetByValMegamorphic, Refused) // Not made.
    ENTRY(GetByValWithThisMegamorphic, Refused) // Not made.
    ENTRY(PutByIdMegamorphic, Refused) // Not made.
    ENTRY(PutByValMegamorphic, Refused) // Not made.
    ENTRY(InByIdMegamorphic, Refused) // Not made.
    ENTRY(InByValMegamorphic, Refused) // Not made.
    ENTRY(InstanceOfMegamorphic, Safe)

    // Arrays
    ENTRY(AccessSharedElements, HasForm)
    ENTRY(GetValidatedButterfly, HasForm)
    ENTRY(CheckButterfly, HasForm)
    ENTRY(GetByVal, byArrayMode(node, Generic))
    ENTRY(MultiGetByVal, HasForm)
    ENTRY(PutByVal, byArrayMode(node, Generic))
    ENTRY(PutByValDirect, byArrayMode(node, Generic))
    ENTRY(PutByValDirectResolved, initializesNewArray(node) ? HasForm : byArrayMode(node, Refused))
    ENTRY(MultiPutByVal, HasForm)
    ENTRY(HasIndexedProperty, byArrayMode(node, Generic))
    ENTRY(CheckArray, Safe)
    ENTRY(CheckArrayOrEmpty, Safe)
    ENTRY(Arrayify, HasForm)
    ENTRY(ArrayifyToStructure, HasForm)
    ENTRY(GetArrayLength, byArrayMode(node, Refused))
    ENTRY(GetVectorLength, Refused)
    ENTRY(ArrayIsArray, Safe)
    ENTRY(ArrayPush, byArrayMode(node, Refused))
    ENTRY(ArrayPop, byArrayMode(node, Refused))
    ENTRY(ArrayShift, byArrayMode(node, Refused))
    ENTRY(ArrayUnshift, Refused)
    ENTRY(ArraySlice, HasForm)
    ENTRY(ArrayConcatArray, Refused)
    ENTRY(ArrayConcatAppendOne, Refused)
    ENTRY(ArrayIncludes, HasForm)
    ENTRY(ArrayIndexOf, HasForm)
    ENTRY(ArrayJoin, Refused)
    ENTRY(ArraySplice, Refused)
    ENTRY(ArraySortCompact, HasForm)
    ENTRY(ArraySortCommit, HasForm)
    ENTRY(GetCellButterflySlot, Safe)
    ENTRY(PutCellButterflySlot, Safe)
    ENTRY(NewArray, Safe)
    ENTRY(NewArrayWithSpread, Safe)
    ENTRY(NewArrayWithSpecies, Safe)
    ENTRY(NewArrayWithSize, Safe)
    ENTRY(NewArrayWithSizeAndStructure, Safe)
    ENTRY(NewArrayBuffer, Safe)
    ENTRY(NewArrayWithButterfly, Safe)
    ENTRY(NewButterflyWithSize, Safe)
    ENTRY(Spread, Generic)
    ENTRY(PhantomNewButterflyWithSize, Safe)
    ENTRY(PhantomNewArrayWithButterfly, Safe)
    ENTRY(MaterializeNewArrayWithButterfly, Safe)
    ENTRY(PhantomSpread, Safe)
    ENTRY(PhantomNewArrayWithSpread, Safe)
    ENTRY(PhantomNewArrayBuffer, Safe)

    // Typed arrays
    ENTRY(CheckDetached, Safe)
    ENTRY(GetIndexedPropertyStorage, Safe)
    ENTRY(ConstantStoragePointer, Safe)
    ENTRY(GetUndetachedTypeArrayLength, Safe)
    ENTRY(GetTypedArrayLengthAsInt52, Safe)
    ENTRY(GetTypedArrayByteOffset, Safe)
    ENTRY(GetTypedArrayByteOffsetAsInt52, Safe)
    ENTRY(GetTypedArrayBuffer, Generic)
    ENTRY(NewTypedArray, Safe)
    ENTRY(NewTypedArrayBuffer, Safe)
    ENTRY(TypedArraySet, Safe)
    ENTRY(DataViewGetInt, Safe)
    ENTRY(DataViewGetFloat, Safe)
    ENTRY(DataViewSet, Safe)
    ENTRY(DataViewGetByteLength, Safe)
    ENTRY(DataViewGetByteLengthAsInt52, Safe)
    ENTRY(BufferReadInt, Safe)
    ENTRY(BufferReadFloat, Safe)
    ENTRY(BufferWrite, Safe)
    ENTRY(AtomicsAdd, HasForm)
    ENTRY(AtomicsAnd, HasForm)
    ENTRY(AtomicsCompareExchange, HasForm)
    ENTRY(AtomicsExchange, HasForm)
    ENTRY(AtomicsIsLockFree, Safe)
    ENTRY(AtomicsLoad, HasForm)
    ENTRY(AtomicsOr, HasForm)
    ENTRY(AtomicsStore, HasForm)
    ENTRY(AtomicsSub, HasForm)
    ENTRY(AtomicsXor, HasForm)

    // Arguments and varargs
    ENTRY(CreateDirectArguments, Safe)
    ENTRY(CreateScopedArguments, Safe)
    ENTRY(CreateClonedArguments, Safe)
    ENTRY(CreateRest, Safe)
    ENTRY(PhantomDirectArguments, Safe)
    ENTRY(PhantomClonedArguments, Safe)
    ENTRY(PhantomCreateRest, Safe)
    ENTRY(GetFromArguments, Safe)
    ENTRY(PutToArguments, Safe)
    ENTRY(GetMyArgumentByVal, Safe)
    ENTRY(GetMyArgumentByValOutOfBounds, Safe)
    ENTRY(VarargsLength, Safe)
    ENTRY(LoadVarargs, Safe)
    ENTRY(VarargsLengthWithSpread, Safe)
    ENTRY(LoadVarargsWithSpread, Safe)
    ENTRY(ForwardVarargs, Safe)
    ENTRY(CallVarargs, HasForm)
    ENTRY(CallVarargsWithSpread, HasForm)
    ENTRY(CallForwardVarargs, HasForm)
    ENTRY(ConstructVarargs, HasForm)
    ENTRY(ConstructForwardVarargs, HasForm)
    ENTRY(TailCallVarargs, HasForm)
    ENTRY(TailCallForwardVarargs, HasForm)
    ENTRY(TailCallVarargsInlinedCaller, HasForm)
    ENTRY(TailCallForwardVarargsInlinedCaller, HasForm)

    // Regular expressions
    ENTRY(GetRegExpObjectLastIndex, HasForm)
    ENTRY(SetRegExpObjectLastIndex, HasForm)
    ENTRY(RecordRegExpCachedResult, Refused) // Not made.
    ENTRY(RegExpExec, Generic)
    ENTRY(RegExpExecNonGlobalOrSticky, Safe)
    ENTRY(RegExpExecSticky, Generic)
    ENTRY(RegExpTest, HasForm)
    ENTRY(RegExpTestInline, HasForm)
    ENTRY(RegExpMatchFast, Generic)
    ENTRY(RegExpMatchFastGlobal, Safe)
    ENTRY(RegExpSearch, HasForm)
    ENTRY(RegExpSplitFast, Generic)
    ENTRY(RegExpStringIteratorNext, Safe)
    ENTRY(GetRegExpFlag, Safe)
    ENTRY(StringReplace, Generic)
    ENTRY(StringReplaceAll, Generic)
    ENTRY(StringReplaceRegExp, Generic)
    ENTRY(StringReplaceString, Safe)
    ENTRY(StringMatch, Generic)
    ENTRY(StringSearch, Generic)
    ENTRY(NewRegExp, HasForm)
    ENTRY(NewRegExpUntyped, Generic)
    ENTRY(PhantomNewRegExp, Safe)

    // Conversions
    ENTRY(ParseInt, Safe)
    ENTRY(GlobalIsNaN, Safe)
    ENTRY(GlobalIsFinite, Safe)
    ENTRY(ToPrimitive, Safe)
    ENTRY(ToPropertyKey, Safe)
    ENTRY(ToPropertyKeyOrNumber, Safe)
    ENTRY(ToString, Safe)
    ENTRY(ToNumber, Safe)
    ENTRY(ToNumeric, Safe)
    ENTRY(ToObject, Safe)
    ENTRY(ToIntegerOrInfinity, Safe)
    ENTRY(ToLength, Safe)
    ENTRY(CallObjectConstructor, Safe)
    ENTRY(CallStringConstructor, Safe)
    ENTRY(CallNumberConstructor, Safe)
    ENTRY(NumberToStringWithRadix, Safe)
    ENTRY(NumberToStringWithValidRadixConstant, Safe)

    // Strings and symbols
    ENTRY(StrCat, Safe)
    ENTRY(ResolveRope, Safe)
    ENTRY(SymbolToString, Safe)
    ENTRY(StringIndexOf, Safe)
    ENTRY(StringLastIndexOf, Safe)
    ENTRY(StringStartsWith, Safe)
    ENTRY(StringEndsWith, Safe)
    ENTRY(StringSplit, Generic)
    ENTRY(StringAt, Safe)
    ENTRY(StringCharCodeAt, Safe)
    ENTRY(StringCodePointAt, Safe)
    ENTRY(StringCharAt, Safe)
    ENTRY(StringIteratorNext, Safe)
    ENTRY(StringIteratorNextWithUndefined, Safe)
    ENTRY(StringFromCharCode, Safe)
    ENTRY(StringFromCodePoint, Safe)
    ENTRY(NewSymbol, Safe)
    ENTRY(NewStringObject, Safe)
    ENTRY(MakeRope, HasForm)
    ENTRY(MakeAtomString, Generic)
    ENTRY(StringValueOf, Safe)
    ENTRY(StringSlice, Safe)
    ENTRY(StringSubstring, Safe)
    ENTRY(StringSubstr, Safe)
    ENTRY(StringLocaleCompare, Safe)
    ENTRY(ToLowerCase, Safe)
    ENTRY(ToUpperCase, Safe)
    ENTRY(StringTrim, Safe)

    // Collections
    ENTRY(NewMap, Safe)
    ENTRY(NewSet, Safe)
    ENTRY(NewWeakMap, HasForm)
    ENTRY(NewWeakSet, HasForm)
    ENTRY(MapHash, Safe)
    ENTRY(NormalizeMapKey, Safe)
    ENTRY(MapGet, HasForm)
    ENTRY(LoadMapValue, HasForm)
    ENTRY(MapIteratorNext, Refused) // Not made.
    ENTRY(MapIteratorStep, HasForm)
    ENTRY(MapIteratorKey, Refused) // Not made.
    ENTRY(MapIteratorValue, Refused) // Not made.
    ENTRY(MapStorage, Safe)
    ENTRY(MapStorageOrSentinel, Refused) // Not made.
    ENTRY(MapIterationNext, HasForm)
    ENTRY(MapIterationEntry, HasForm)
    ENTRY(MapIterationEntryKey, HasForm)
    ENTRY(MapIterationEntryValue, HasForm)
    ENTRY(MapOrSetSize, HasForm)
    ENTRY(SetAdd, Generic)
    ENTRY(MapSet, Generic)
    ENTRY(MapOrSetDelete, Generic)
    ENTRY(WeakMapGet, HasForm)
    ENTRY(WeakSetAdd, Generic)
    ENTRY(WeakMapSet, Generic)
    ENTRY(ExtractValueFromWeakMapGet, Safe)
    ENTRY(SelectValue, Safe)

    // Promises, generators and iterators
    ENTRY(CreatePromise, Safe)
    ENTRY(CreateGenerator, Safe)
    ENTRY(CreateAsyncGenerator, Safe)
    ENTRY(NewInternalFieldObject, Safe)
    ENTRY(NewPromise, Safe)
    ENTRY(PhantomNewInternalFieldObject, Safe)
    ENTRY(MaterializeNewInternalFieldObject, Safe)
    ENTRY(PhantomNewPromise, Safe)
    ENTRY(OpenAsyncFromSyncIterator, Generic)
    ENTRY(EnqueueAsyncGeneratorDriver, Refused) // Not made.
    ENTRY(AsyncIteratorNext, Generic)
    ENTRY(GetInternalField, Safe)
    ENTRY(PutInternalField, HasForm)
    ENTRY(ClaimGenerator, HasForm)
    ENTRY(ReleaseGenerator, HasForm)
    ENTRY(ResolvePromiseFirstResolving, Generic)
    ENTRY(RejectPromiseFirstResolving, Generic)
    ENTRY(FulfillPromiseFirstResolving, Generic)
    ENTRY(NewResolvedPromise, HasForm)
    ENTRY(NewRejectedPromise, Generic)
    ENTRY(PromiseResolve, Generic)
    ENTRY(PromiseReject, Generic)
    ENTRY(PromiseThen, Generic)
    ENTRY(PerformPromiseThen, Generic)
    ENTRY(PerformPromiseThenOneHandler, Generic)

    // Listing and defining properties
    ENTRY(DefineDataProperty, Generic)
    ENTRY(DefineAccessorProperty, Generic)
    ENTRY(ObjectDefineProperty, Generic)
    ENTRY(ObjectDefinePropertyFromFields, Generic)
    ENTRY(ObjectAssign, Refused) // Not made.
    ENTRY(ObjectCreate, Safe)
    ENTRY(ObjectKeys, Safe)
    ENTRY(ObjectGetOwnPropertyNames, Safe)
    ENTRY(ObjectGetOwnPropertySymbols, Safe)
    ENTRY(ObjectToString, Safe)
    ENTRY(ReflectOwnKeys, Safe)
    ENTRY(HasOwnProperty, Safe)
    ENTRY(GetPropertyEnumerator, Safe)
    ENTRY(EnumeratorNextUpdateIndexAndMode, node->enumeratorMetadata() == JSPropertyNameEnumerator::IndexedMode ? Refused : Safe)
    ENTRY(EnumeratorNextUpdatePropertyName, Safe)
    ENTRY(EnumeratorGetByVal, node->arrayMode().type() == Array::Generic || node->arrayMode().type() == Array::ForceExit ? HasForm : Refused)
    ENTRY(EnumeratorInByVal, Safe)
    ENTRY(EnumeratorHasOwnProperty, Safe)
    ENTRY(EnumeratorPutByVal, Refused) // Not made.

    // Other built-in objects
    ENTRY(ArithRandom, HasForm)
    ENTRY(NewProxyObject, Safe)
    ENTRY(FunctionToString, Safe)
    ENTRY(FunctionBind, Generic)
    ENTRY(NewBoundFunction, Safe)
    ENTRY(DateNow, Generic)
    ENTRY(DateGetStorage, Safe)
    ENTRY(DateGetInt32OrNaN, Safe)
    ENTRY(DateGetMilliseconds, Safe)
    ENTRY(DateGetTime, Safe)
    ENTRY(DateSetTime, Refused) // Not made.
    ENTRY(BeginHold, HasForm)
    ENTRY(EndHold, HasForm)
    ENTRY(GetAsyncContextOfThread, HasForm)
    ENTRY(GetThreadLocal, HasForm)
    ENTRY(PutThreadLocal, HasForm)

    // Calls of the host and of WebAssembly
    ENTRY(GetWebAssemblyInstanceExports, Safe)
    ENTRY(CallWasm, Refused) // Not made.
    ENTRY(TailCallInlinedCallerWasm, Refused) // Not made.
    ENTRY(CallFFI, HasForm)
    ENTRY(CallCustomAccessorGetter, Generic)
    ENTRY(CallCustomAccessorSetter, Refused) // Not made.
    ENTRY(CallDOMGetter, Generic)
    ENTRY(CallDOM, Generic)

    // Profilers and the debugger
    ENTRY(LogShadowChickenPrologue, Safe)
    ENTRY(LogShadowChickenTail, Safe)
    ENTRY(ProfileType, Safe)
    ENTRY(ProfileControlFlow, Safe)
    ENTRY(CountExecution, Safe)
    ENTRY(SuperSamplerBegin, Safe)
    ENTRY(SuperSamplerEnd, Safe)
    ENTRY(CPUIntrinsic, Safe)

    case LastNodeType:
        break;
    }
#undef ENTRY
    RELEASE_ASSERT_NOT_REACHED();
}

#pragma GCC diagnostic pop

static void logRefusal(Graph& graph, Node* node)
{
    StringPrintStream out;
    CommaPrinter comma;
    out.print(Graph::opName(node->op()), "(");
    graph.doToChildren(node, [&](Edge edge) {
        out.print(comma, edge.useKind());
    });
    if (node->hasArrayMode())
        out.print(comma, node->arrayMode());
    dataLogLn("Refused for threads: ", out.toString(), ") in ", graph.m_plan.mode(), " of ", graph.m_codeBlock->inferredNameWithHash(), " at ", node->origin.semantic);
}

// These are only refused because they would race. They leave cells as threads expect them, and their operations allow for threads.
static bool isSafeBeforeFirstThread(Node* node)
{
    switch (node->op()) {
    case ArrayIncludes:
    case ArrayIndexOf:
    case ArrayPop:
    case ArrayPush:
    case ArraySlice:
    case EnumeratorGetByVal:
    case EnumeratorNextUpdateIndexAndMode:
    case GetArrayLength:
    case GetByVal:
    case GetVectorLength:
    case HasIndexedProperty:
    case MapIteratorKey:
    case MapIteratorNext:
    case MapIteratorValue:
    case MultiGetByVal:
    case MultiPutByVal:
    case PutByVal:
    case PutByValDirect:
    case PutByValDirectResolved:
        return true;
    default:
        return false;
    }
}

bool isRefusedForThreads(Graph& graph)
{
    if (graph.m_planStage < PlanStage::AfterFixup)
        return false;

    bool isRefused = false;
    for (BasicBlock* block : graph.blocksInNaturalOrder()) {
        for (Node* node : *block) {
            if (threadSupportOf(graph, node) != ThreadSupport::Refused) [[likely]]
                continue;
            if (!graph.usesThreads() && isSafeBeforeFirstThread(node))
                continue;
            if (Options::logDFGRefusalsForThreads())
                logRefusal(graph, node);
            isRefused = true;
        }
    }
    return isRefused && !Options::ignoreDFGRefusalsForThreads();
}

// The first Thread can start in a call, and the frame exits only behind that bytecode. To wrap the result of that call touches nothing shared.
bool usesHeapBeforeInvalidationPoint(Graph& graph)
{
    for (BasicBlock* block : graph.blocksInNaturalOrder()) {
        bool mayHaveThreads = false;
        for (Node* node : *block) {
            if (node->op() == InvalidationPoint)
                mayHaveThreads = false;
            else if (!mayHaveThreads)
                mayHaveThreads = node->op() != ToObject && clobbersHeap(graph, node);
            else if (node->op() != NewStringObject && accessesOverlap(graph, node, Heap)) {
                if (Options::logDFGRefusalsForThreads())
                    logRefusal(graph, node);
                return true;
            }
        }
    }
    return false;
}

static bool mayAllocate(Graph& graph, Node* node)
{
    return node->op() != CheckTierUpInLoop && node->op() != CheckTierUpAndOSREnter && node->op() != CheckTierUpAtReturn && doesGC(graph, node);
}

// What a thread may not do under a lock, such as to collect, it leaves to its next poll. So a loop or a function that may allocate needs one.
template<typename Loops>
static void insertPolls(Graph& graph, const Loops& loops)
{
    bool functionAllocates = false;
    BitVector loopsThatAllocate;
    for (BasicBlock* block : graph.blocksInNaturalOrder()) {
        if (std::ranges::none_of(*block, [&](Node* node) { return mayAllocate(graph, node); }))
            continue;
        functionAllocates = true;
        for (auto* loop = loops.innerMostLoopOf(block); loop; loop = loops.innerMostOuterLoop(*loop))
            loopsThatAllocate.set(loop->index());
    }
    if (!functionAllocates)
        return;

    InsertionSet insertionSet(graph);
    for (BasicBlock* block : graph.blocksInNaturalOrder()) {
        auto* loop = loops.innerMostLoopOf(block);
        for (unsigned index = 0; index < block->size(); ++index) {
            Node* node = block->at(index);
            if (node->op() != InvalidationPoint || !node->isVMTrapsBreakpointSite())
                continue;
            const bool isEntry = !node->origin.semantic.bytecodeIndex().offset();
            const bool isInlined = node->origin.semantic.inlineCallFrame();
            // A recursive tail call makes a loop of an entry.
            const bool beginsTurn = !isEntry || loops.headerOf(block);
            if ((isEntry && !isInlined) || (beginsTurn && (!loop || loopsThatAllocate.get(loop->index())))) {
                insertionSet.insertNode(index, SpecNone, CheckTraps, node->origin);
                insertionSet.insertNode(index, SpecNone, ExitOK, node->origin);
                insertionSet.execute(block);
                break;
            }
        }
    }
}

bool tryFinishCodeBeforeFirstThread(Graph& graph)
{
    if (isRefusedForThreads(graph))
        return false;
    if (Options::usePollingTraps() || graph.m_plan.isUnlinked())
        return true;
    if (graph.m_form == SSA)
        insertPolls(graph, graph.ensureSSANaturalLoops());
    else
        insertPolls(graph, graph.ensureCPSNaturalLoops());
    return true;
}

} // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
