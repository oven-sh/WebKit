/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "DFGSharedBuiltins.h"

#if ENABLE(DFG_JIT)

#include "AOTOwnership.h"
#include "AOTStripedTable.h"
#include "AtomicSlots.h"
#include "CellLockAssembler.h"
#include "CompileForSize.h"
#include "DFGSlowPathGenerator.h"
#include "DFGSpeculativeJIT.h"
#include "ForEachCursor.h"
#include "FrameTracers.h"
#include "JSCInlines.h"
#include "JSGenerator.h"
#include "JSMapIterator.h"
#include "JSMicrotask.h"
#include "JSPromise.h"
#include "JSPropertyNameEnumerator.h"
#include "JSSetIterator.h"
#include "JSWeakMap.h"
#include "JSWeakSet.h"
#include "KeyAtomStringCacheInlines.h"
#include "ObjectPrototype.h"
#include "OwnLastIndices.h"
#include "RegExpGlobalDataInlines.h"
#include "RegExpMatchesArray.h"
#include "RegExpObject.h"
#include "RepatchWithThreads.h"
#include "ThreadAPI.h"
#include "ThreadSynchronization.h"
#include "ThreadsAccessAssembler.h"
#include "VMGroup.h"
#include "WeakMapImplInlines.h"
#include "WeakMapPrototype.h"
#include "WeakSetPrototype.h"
#include "WebAssemblyFunction.h"
#include <wtf/Scope.h>

IGNORE_WARNINGS_BEGIN("frame-address")

namespace JSC::DFG {

BEGIN_COMPILE_FOR_SIZE

namespace SharedBuiltins {

using Address = CCallHelpers::Address;
using BaseIndex = CCallHelpers::BaseIndex;
using Jump = CCallHelpers::Jump;
using TrustedImm32 = CCallHelpers::TrustedImm32;
using TrustedImm64 = CCallHelpers::TrustedImm64;
using TrustedImmPtr = CCallHelpers::TrustedImmPtr;

bool mayInline(Intrinsic intrinsic)
{
    switch (intrinsic) {
    // Numbers
#define CASE_OF_UNARY_OP(capitalizedName, lowerName) case capitalizedName##Intrinsic:
    FOR_EACH_ARITH_UNARY_OP(CASE_OF_UNARY_OP)
#undef CASE_OF_UNARY_OP
    case AbsIntrinsic:
    case SignIntrinsic:
    case MinIntrinsic:
    case MaxIntrinsic:
    case FRoundIntrinsic:
    case F16RoundIntrinsic:
    case SqrtIntrinsic:
    case PowIntrinsic:
    case Clz32Intrinsic:
    case RoundIntrinsic:
    case FloorIntrinsic:
    case CeilIntrinsic:
    case TruncIntrinsic:
    case IMulIntrinsic:
    case RandomIntrinsic:
    case ParseIntIntrinsic:
    case GlobalIsNaNIntrinsic:
    case NumberIsNaNIntrinsic:
    case GlobalIsFiniteIntrinsic:
    case NumberIsFiniteIntrinsic:
    case NumberIsIntegerIntrinsic:
    case NumberIsSafeIntegerIntrinsic:
    case ToIntegerOrInfinityIntrinsic:
    case ToLengthIntrinsic:
    case NumberPrototypeToStringIntrinsic:
    case NumberConstructorIntrinsic:
    case BooleanConstructorIntrinsic:
    // Arrays and views. See intrinsicOnElementsStaysCallWithThreads() too.
    case ArrayConstructorOfIntrinsic:
    case ArrayEntriesIntrinsic:
    case ArrayKeysIntrinsic:
    case ArrayValuesIntrinsic:
    case ArrayIsArrayIntrinsic:
    case ArrayPushIntrinsic:
    case ArrayPopIntrinsic:
    case ArrayConcatIntrinsic:
    case ArrayIncludesIntrinsic:
    case ArrayIndexOfIntrinsic:
    case ArrayJoinIntrinsic:
    case ArrayShiftIntrinsic:
    case ArraySliceIntrinsic:
    case ArraySortIntrinsic:
    case ArraySpliceIntrinsic:
    case ArrayUnshiftIntrinsic:
    case TypedArrayEntriesIntrinsic:
    case TypedArrayKeysIntrinsic:
    case TypedArrayValuesIntrinsic:
    case TypedArraySetIntrinsic:
    case TypedArrayLengthIntrinsic:
    case TypedArrayByteLengthIntrinsic:
    case TypedArrayByteOffsetIntrinsic:
    case TypedArrayBufferIntrinsic:
    case DataViewByteLengthIntrinsic:
    case DataViewGetInt8:
    case DataViewGetUint8:
    case DataViewGetInt16:
    case DataViewGetUint16:
    case DataViewGetInt32:
    case DataViewGetUint32:
    case DataViewGetFloat16:
    case DataViewGetFloat32:
    case DataViewGetFloat64:
    case DataViewGetBigInt64:
    case DataViewGetBigUint64:
    case DataViewSetInt8:
    case DataViewSetUint8:
    case DataViewSetInt16:
    case DataViewSetUint16:
    case DataViewSetInt32:
    case DataViewSetUint32:
    case DataViewSetFloat16:
    case DataViewSetFloat32:
    case DataViewSetFloat64:
    case DataViewSetBigInt64:
    case DataViewSetBigUint64:
    case AtomicsAddIntrinsic:
    case AtomicsAndIntrinsic:
    case AtomicsCompareExchangeIntrinsic:
    case AtomicsExchangeIntrinsic:
    case AtomicsIsLockFreeIntrinsic:
    case AtomicsLoadIntrinsic:
    case AtomicsOrIntrinsic:
    case AtomicsStoreIntrinsic:
    case AtomicsSubIntrinsic:
    case AtomicsXorIntrinsic:
#if USE(BUN_JSC_ADDITIONS)
    case BufferAccessorIntrinsic:
#endif
    case IsTypedArrayViewIntrinsic:
    case ArrayBufferIsViewIntrinsic:
    // Strings and symbols
    case CharCodeAtIntrinsic:
    case CharAtIntrinsic:
    case FromCharCodeIntrinsic:
    case FromCodePointIntrinsic:
    case StringConstructorIntrinsic:
    case StringPrototypeAtIntrinsic:
    case StringPrototypeCodePointAtIntrinsic:
    case StringPrototypeConcatIntrinsic:
    case StringPrototypeEndsWithIntrinsic:
    case StringPrototypeIncludesIntrinsic:
    case StringPrototypeIndexOfIntrinsic:
    case StringPrototypeLastIndexOfIntrinsic:
    case StringPrototypeLocaleCompareIntrinsic:
    case StringPrototypeMatchIntrinsic:
    case StringPrototypeReplaceIntrinsic:
    case StringPrototypeReplaceAllIntrinsic:
    case StringPrototypeSearchIntrinsic:
    case StringPrototypeSliceIntrinsic:
    case StringPrototypeSplitIntrinsic:
    case StringPrototypeStartsWithIntrinsic:
    case StringPrototypeSubstrIntrinsic:
    case StringPrototypeSubstringIntrinsic:
    case StringPrototypeToLowerCaseIntrinsic:
    case StringPrototypeToUpperCaseIntrinsic:
    case StringPrototypeTrimIntrinsic:
    case StringPrototypeTrimEndIntrinsic:
    case StringPrototypeTrimStartIntrinsic:
    case StringPrototypeValueOfIntrinsic:
    case JSStringIteratorIntrinsic:
    case SymbolPrototypeToStringIntrinsic:
    // Regular expressions
    case RegExpExecIntrinsic:
    case RegExpTestIntrinsic:
    case RegExpSearchIntrinsic:
    case RegExpMatchIntrinsic:
    case RegExpSplitIntrinsic:
    case RegExpStringIteratorCreateIntrinsic:
    case RegExpStringIteratorNextIntrinsic:
    case RegExpHasIndicesIntrinsic:
    case RegExpGlobalIntrinsic:
    case RegExpIgnoreCaseIntrinsic:
    case RegExpMultilineIntrinsic:
    case RegExpDotAllIntrinsic:
    case RegExpUnicodeIntrinsic:
    case RegExpUnicodeSetsIntrinsic:
    case RegExpStickyIntrinsic:
    // Collections
    case JSStringIteratorNextIntrinsic:
    case JSMapIteratorNextIntrinsic:
    case JSSetIteratorNextIntrinsic:
    case JSMapGetIntrinsic:
    case JSMapHasIntrinsic:
    case JSMapSetIntrinsic:
    case JSMapDeleteIntrinsic:
    case JSMapSizeIntrinsic:
    case JSMapEntriesIntrinsic:
    case JSMapKeysIntrinsic:
    case JSMapValuesIntrinsic:
    case JSMapIterationNextIntrinsic:
    case JSMapIterationEntryIntrinsic:
    case JSMapIterationEntryKeyIntrinsic:
    case JSMapIterationEntryValueIntrinsic:
    case JSSetHasIntrinsic:
    case JSSetAddIntrinsic:
    case JSSetDeleteIntrinsic:
    case JSSetSizeIntrinsic:
    case JSSetEntriesIntrinsic:
    case JSSetValuesIntrinsic:
    case JSSetIterationNextIntrinsic:
    case JSSetIterationEntryIntrinsic:
    case JSSetIterationEntryKeyIntrinsic:
    case JSWeakMapGetIntrinsic:
    case JSWeakMapHasIntrinsic:
    case JSWeakMapSetIntrinsic:
    case JSWeakSetHasIntrinsic:
    case JSWeakSetAddIntrinsic:
    // Promises and iterators
    case ResolvePromiseWithFirstResolvingFunctionCallCheckIntrinsic:
    case RejectPromiseWithFirstResolvingFunctionCallCheckIntrinsic:
    case FulfillPromiseWithFirstResolvingFunctionCallCheckIntrinsic:
    case NewResolvedPromiseIntrinsic:
    case NewRejectedPromiseIntrinsic:
    case PromiseConstructorResolveIntrinsic:
    case PromiseConstructorRejectIntrinsic:
    case PromiseResolveIntrinsic:
    case PromiseRejectIntrinsic:
    case PromisePrototypeThenIntrinsic:
    case PromisePrototypeCatchIntrinsic:
    case IteratorIntrinsic:
    case AsyncIteratorIntrinsic:
    case IteratorHelperCreateIntrinsic:
    case WrapForValidIteratorCreateIntrinsic:
    // Objects and functions
    case ObjectCreateIntrinsic:
    case ObjectDefinePropertyIntrinsic:
    case ObjectIsIntrinsic:
    case ObjectKeysIntrinsic:
    case ObjectGetOwnPropertyNamesIntrinsic:
    case ObjectGetOwnPropertySymbolsIntrinsic:
    case ObjectGetPrototypeOfIntrinsic:
    case ObjectHasOwnIntrinsic:
    case ObjectToStringIntrinsic:
    case HasOwnPropertyIntrinsic:
    case ReflectGetPrototypeOfIntrinsic:
    case ReflectOwnKeysIntrinsic:
    case UnderscoreProtoIntrinsic:
    case SpeciesGetterIntrinsic:
    case ErrorIsErrorIntrinsic:
    case FunctionToStringIntrinsic:
    case FunctionBindIntrinsic:
    case BoundFunctionCallIntrinsic:
    case WebAssemblyInstanceExportsIntrinsic:
    // Dates
    case DateNowIntrinsic:
    case DatePrototypeGetTimeIntrinsic:
    case DatePrototypeGetTimezoneOffsetIntrinsic:
    case DatePrototypeGetYearIntrinsic:
    case DatePrototypeGetFullYearIntrinsic:
    case DatePrototypeGetMonthIntrinsic:
    case DatePrototypeGetDateIntrinsic:
    case DatePrototypeGetDayIntrinsic:
    case DatePrototypeGetHoursIntrinsic:
    case DatePrototypeGetMinutesIntrinsic:
    case DatePrototypeGetSecondsIntrinsic:
    case DatePrototypeGetMillisecondsIntrinsic:
    case DatePrototypeGetUTCFullYearIntrinsic:
    case DatePrototypeGetUTCMonthIntrinsic:
    case DatePrototypeGetUTCDateIntrinsic:
    case DatePrototypeGetUTCDayIntrinsic:
    case DatePrototypeGetUTCHoursIntrinsic:
    case DatePrototypeGetUTCMinutesIntrinsic:
    case DatePrototypeGetUTCSecondsIntrinsic:
    case DatePrototypeGetUTCMillisecondsIntrinsic:
    // Tests
    case DFGTrueIntrinsic:
    case FTLTrueIntrinsic:
    case OSRExitIntrinsic:
    case IsFinalTierIntrinsic:
    case SetInt32HeapPredictionIntrinsic:
    case CheckInt32Intrinsic:
    case FiatInt52Intrinsic:
    case CPUMfenceIntrinsic:
    case CPURdtscIntrinsic:
    case CPUCpuidIntrinsic:
    case CPUPauseIntrinsic:
        return true;
    default:
        return false;
    }
}

bool prefersCallCache([[maybe_unused]] JSFunction* function)
{
#if ENABLE(WEBASSEMBLY)
    return threadsEnabled() && function && function->inherits<WebAssemblyFunction>();
#else
    return false;
#endif
}

bool mayInitializeField(Node* node)
{
    return node->child1()->op() == NewInternalFieldObject || node->child1()->op() == MaterializeNewInternalFieldObject;
}

// All that belongs to a thread is reached from here.
static void loadVM(CCallHelpers& jit, RunningVM vm, GPRReg result)
{
    if (auto* gpr = std::get_if<GPRReg>(&vm))
        jit.move(*gpr, result);
    else
        jit.move(TrustedImmPtr(std::get<VM*>(vm)), result);
}

static void loadGroupMember(CCallHelpers& jit, RunningVM vm, GPRReg result)
{
    loadVM(jit, vm, result);
    jit.loadPtr(Address(result, VM::offsetOfGroupMember()), result);
}

// Jumps on the root VM, which uses what is in the realm.
static Jump loadRealmState(CCallHelpers& jit, RunningVM vm, GPRReg result)
{
    loadGroupMember(jit, vm, result);
    jit.loadPtr(Address(result, OBJECT_OFFSETOF(VMGroupMember, realmState)), result);
    return jit.branchTestPtr(CCallHelpers::Zero, result);
}

void loadWeakRandom(CCallHelpers& jit, RunningVM vm, JSGlobalObject* realm, GPRReg result)
{
    Jump isRoot = loadRealmState(jit, vm, result);
    jit.addPtr(TrustedImm32(OBJECT_OFFSETOF(ThreadRealmState, weakRandom)), result);
    Jump done = jit.jump();
    isRoot.link(&jit);
    jit.move(TrustedImmPtr(&realm->m_weakRandom), result);
    done.link(&jit);
}

// JSGlobalObject::asyncContextData().
static JumpList loadAsyncContext(CCallHelpers& jit, RunningVM vm, GPRReg contextOfRealm, GPRReg result, GPRReg scratch)
{
    jit.move(contextOfRealm, result);
    Jump isRoot = loadRealmState(jit, vm, scratch);
    jit.loadPtr(Address(scratch, OBJECT_OFFSETOF(ThreadRealmState, asyncContextData)), result);
    isRoot.link(&jit);
    return { };
}

// The tables of Map and Set differ only in their entries.
using Table = JSMap::Helper;

static Address slotOf(GPRReg storage, unsigned index)
{
    return Address(storage, Table::offsetInStorageForIndex(index));
}

static BaseIndex slotOf(GPRReg storage, GPRReg index, unsigned addend)
{
    return BaseIndex(storage, index, CCallHelpers::TimesEight, Table::offsetInStorageForIndex(addend));
}

// Comes behind all earlier loads, and in front of all later ones.
static Jump branchIfLocked(CCallHelpers& jit, GPRReg cell)
{
    Ordering::fenceLoads(jit);
    Jump isLocked = jit.branchTest8(CCallHelpers::NonZero, CellLockAssembler::addressOfLock(cell), CellLockAssembler::heldBit);
    Ordering::fenceLoads(jit);
    return isLocked;
}

static void checkIsUnlockedAndLive(CCallHelpers& jit, GPRReg table, GPRReg storage, JumpList& slowCases)
{
    slowCases.append(branchIfLocked(jit, table));
    // An obsolete storage has a pointer in place of the count.
    slowCases.append(jit.branchTest32(CCallHelpers::PositiveOrZero, slotOf(storage, Table::aliveEntryCountIndex()).withOffset(sizeof(uint32_t))));
}

JumpList loadFirstLink(CCallHelpers& jit, GPRReg table, GPRReg storage, GPRReg hash, GPRReg link)
{
    JumpList slowCases;
    // A rehash overwrites the capacity with a smaller number, which can be zero.
    jit.load32(slotOf(storage, Table::capacityIndex()), link);
    slowCases.append(jit.branchSub32(CCallHelpers::Signed, TrustedImm32(1), link));
    jit.and32(hash, link);
    jit.load64(slotOf(storage, link, Table::hashTableStartIndex()), link);
    checkIsUnlockedAndLive(jit, table, storage, slowCases);
    return slowCases;
}

static JumpList loadSize(CCallHelpers& jit, GPRReg table, GPRReg result)
{
    // A deletion changes the count after readers can see it, and an insertion before.
    JumpList slowCases = branchIfLocked(jit, table);
    jit.loadPtr(Address(table, JSMap::offsetOfStorage()), result);
    Jump hasNoStorage = jit.branchTestPtr(CCallHelpers::Zero, result);
    jit.load64(slotOf(result, Table::aliveEntryCountIndex()), result);
    slowCases.append(jit.branchTest64(CCallHelpers::PositiveOrZero, result));
    slowCases.append(branchIfLocked(jit, table));
    jit.zeroExtend32ToWord(result, result);
    hasNoStorage.link(&jit);
    return slowCases;
}

// `entry` goes from where to start to behind the entry that is found. `value` starts as the Map or the Set. Jumps at the end, with an empty key.
static Jump findNextEntry(CCallHelpers& jit, VM& vm, bool isMap, GPRReg storage, GPRReg entry, GPRReg key, GPRReg value, GPRReg index, JumpList& slowCases)
{
    const TrustedImmPtr deleted { vm.orderedHashTableDeletedValue() };
    static_assert(JSMap::Helper::EntrySize == 3 && JSSet::Helper::EntrySize == 2);

    // With the smaller capacity that a rehash leaves, this is still inside the storage.
    CCallHelpers::Label loop = jit.label();
    jit.getEffectiveAddress(BaseIndex(entry, entry, isMap ? CCallHelpers::TimesTwo : CCallHelpers::TimesOne), index);
    jit.add32(slotOf(storage, Table::capacityIndex()), index);
    jit.load64(slotOf(storage, index, Table::hashTableStartIndex()), key);
    checkIsUnlockedAndLive(jit, value, storage, slowCases);
    Jump isAtEnd = jit.branchIfEmpty(key);
    jit.add32(TrustedImm32(1), entry);
    Jump isAlive = jit.branchPtr(CCallHelpers::NotEqual, key, deleted);
    // A deleted entry stays so, and `index` has been checked. So a run of them needs no look at the lock.
    CCallHelpers::Label skips = jit.label();
    jit.add32(TrustedImm32(isMap ? JSMap::Helper::EntrySize : JSSet::Helper::EntrySize), index);
    jit.add32(TrustedImm32(1), entry);
    jit.branchPtr(CCallHelpers::Equal, slotOf(storage, index, Table::hashTableStartIndex()), key).linkTo(skips, &jit);
    jit.sub32(TrustedImm32(1), entry);
    jit.jump().linkTo(loop, &jit);
    isAlive.link(&jit);
    if (isMap) {
        jit.load64(slotOf(storage, index, Table::hashTableStartIndex() + 1), value);
        slowCases.append(jit.branchPtr(CCallHelpers::Equal, value, deleted));
    } else
        jit.move(key, value);
    return isAtEnd;
}

// `key` gets the value too if that is what the iterator gives.
static JumpList stepIterator(CCallHelpers& jit, VM& vm, bool isMap, GPRReg iterator, GPRReg iterable, GPRReg key, GPRReg value, std::array<GPRReg, 3> scratch)
{
    using enum JSMapIterator::Field;
    static_assert(std::to_underlying(Entry) == std::to_underlying(JSSetIterator::Field::Entry) && std::to_underlying(Storage) == std::to_underlying(JSSetIterator::Field::Storage)
        && std::to_underlying(IteratedObject) == std::to_underlying(JSSetIterator::Field::IteratedObject));
    auto [storage, entry, index] = scratch;
    const TrustedImmPtr sentinel { vm.orderedHashTableSentinel() };
    auto field = [&](JSMapIterator::Field which) {
        return Address(iterator, JSMapIterator::offsetOfInternalField(std::to_underlying(which)));
    };
    // Only the loop has an iterator that it has made itself.
    auto ifShared = [&](auto emit) {
        Jump isOwn = jit.branchPtr(CCallHelpers::NotEqual, iterator, iterable);
        emit();
        isOwn.link(&jit);
    };
    auto generateInPlace = [&](ThreadsAccess::SlowPath slowPath) {
        Jump done = jit.jump();
        slowPath.generate(jit);
        done.link(&jit);
    };
    auto unlock = [&] {
        jit.loadCurrentVM(index);
        generateInPlace(ThreadsAccess::endWrite(jit, index, ThreadsAccess::RunsBarrier::No));
    };

    JumpList slowCases;
    JumpList slowCasesWithLock;
    ifShared([&] {
        jit.loadCurrentVM(storage);
        generateInPlace(ThreadsAccess::beginWrite(jit, storage, iterator, entry));
    });
    jit.loadPtr(field(Storage), storage);
    jit.loadPtr(field(IteratedObject), value);
    Jump hasNoStorage = jit.branchTestPtr(CCallHelpers::Zero, storage);
    slowCasesWithLock.append(jit.branchPtr(CCallHelpers::Equal, storage, sentinel));
    jit.load32(field(Entry), entry);
    JumpList isAtEnd = findNextEntry(jit, vm, isMap, storage, entry, key, value, index, slowCasesWithLock);
    jit.store32(entry, field(Entry));
    if (isMap) {
        Jump isOtherKind = jit.branch32(CCallHelpers::NotEqual, field(Kind), TrustedImm32(std::to_underlying(IterationKind::Values)));
        jit.move(value, key);
        isOtherKind.link(&jit);
    }
    Jump found = jit.jump();

    hasNoStorage.link(&jit);
    jit.loadPtr(Address(value, JSMap::offsetOfStorage()), key);
    isAtEnd.append(jit.branchTestPtr(CCallHelpers::Zero, key));
    slowCasesWithLock.link(&jit);
    ifShared(unlock);
    slowCases.append(jit.jump());

    isAtEnd.link(&jit);
    jit.storePtr(sentinel, field(Storage));
    found.link(&jit);
    ifShared(unlock);
    return slowCases;
}

static JumpList stepCursor(CCallHelpers& jit, VM& vm, bool isMap, GPRReg cursor, GPRReg from, GPRReg result, std::array<GPRReg, 4> scratch)
{
    using Field = ForEachCursor::Field;
    auto [storage, entry, key, value] = scratch;
    const TrustedImmPtr sentinel { vm.orderedHashTableSentinel() };
    auto field = [&](Field which) {
        return slotOf(cursor, std::to_underlying(which));
    };

    JumpList slowCases;
    JumpList isAtEnd = jit.branchPtr(CCallHelpers::Equal, cursor, sentinel);
    jit.loadPtr(field(Field::Storage), storage);
    jit.loadPtr(field(Field::Table), value);
    jit.zeroExtend32ToWord(from, entry);
    isAtEnd.append(findNextEntry(jit, vm, isMap, storage, entry, key, value, result, slowCases));
    jit.add64(TrustedImm64(JSValue::NumberTag - 1), entry);
    jit.store64(entry, field(Field::Entry));
    jit.store64(key, field(Field::Key));
    if (isMap)
        jit.store64(value, field(Field::Value));
    jit.move(cursor, result);
    Jump found = jit.jump();

    isAtEnd.link(&jit);
    jit.move(sentinel, result);
    found.link(&jit);
    return slowCases;
}

static ForEachCursor::Field fieldOfCursorReadBy(Node* node)
{
    if (node->op() == MapIterationEntry)
        return ForEachCursor::Field::Entry;
    return node->op() == MapIterationEntryKey ? ForEachCursor::Field::Key : ForEachCursor::Field::Value;
}

static JumpList findInWeakTable(CCallHelpers& jit, bool isMap, GPRReg table, GPRReg key, GPRReg hash, GPRReg result, std::array<GPRReg, 4> scratch)
{
    using Bucket = WeakMapBucket<WeakMapBucketDataKeyValue>;
    static_assert(JSWeakMap::offsetOfVersion() == JSWeakSet::offsetOfVersion() && sizeof(Bucket) == 16 && sizeof(WeakMapBucket<WeakMapBucketDataKey>) == 8);
    auto [version, index, bucket, found] = scratch;

    jit.load64(Address(table, JSWeakMap::offsetOfVersion()), version);
    jit.and64(TrustedImm32(~static_cast<int32_t>(JSWeakMap::versionBitOfRehash)), version);
    Ordering::makeDependent(jit, table, version);
    jit.move(hash, index);

    CCallHelpers::Label loop = jit.label();
    jit.load32(Address(table, JSWeakMap::offsetOfCapacity()), bucket);
    Ordering::makeDependent32(jit, table, bucket);
    jit.sub32(TrustedImm32(1), bucket);
    jit.and32(index, bucket);
    jit.lshift64(TrustedImm32(isMap ? 4 : 3), bucket);
    jit.add64(Address(table, JSWeakMap::offsetOfBuffer()), bucket);
    jit.loadPtr(Address(bucket, Bucket::offsetOfKey()), found);
    if (isMap)
        jit.load64(Ordering::behind(jit, found, Address(bucket, Bucket::offsetOfValue())), result);
    else
        jit.move(found, result);
    Ordering::makeDependent(jit, table, result);
    Jump hasMoved = jit.branch64(CCallHelpers::NotEqual, Address(table, JSWeakMap::offsetOfVersion()), version);
    Jump isKey = jit.branchPtr(CCallHelpers::Equal, found, key);
    jit.add32(TrustedImm32(1), index);
    jit.branchTestPtr(CCallHelpers::NonZero, found).linkTo(loop, &jit);
    jit.move(found, result);
    isKey.link(&jit);
    return hasMoved;
}

JumpList loadEnumeratedProperty(CCallHelpers& jit, GPRReg base, GPRReg enumerator, GPRReg index, GPRReg result, GPRReg scratch)
{
    const Address structureID { enumerator, JSPropertyNameEnumerator::cachedStructureIDForNamesAndOffsetsOffset() };
    jit.load32(structureID, scratch);
    JumpList slowCases = Ordering::branch32AndMakeDependent(jit, CCallHelpers::NotEqual, scratch, Address(base, JSCell::structureIDOffset()), base);

    jit.load32(Address(enumerator, JSPropertyNameEnumerator::cachedInlineCapacityOffset()), scratch);
    jit.zeroExtend32ToWord(index, result);
    Jump isInline = jit.branch32(CCallHelpers::Below, result, scratch);
    jit.sub64(result, scratch);
    jit.loadPtr(Address(base, JSObject::butterflyOffset()), result);
    jit.load64(BaseIndex(result, scratch, CCallHelpers::TimesEight, offsetInButterfly(firstOutOfLineOffset) * static_cast<int32_t>(sizeof(EncodedJSValue))), result);
    Jump isLoaded = jit.jump();
    isInline.link(&jit);
    jit.load64(BaseIndex(base, result, CCallHelpers::TimesEight, JSObject::offsetOfInlineStorage()), result);
    isLoaded.link(&jit);

    jit.load32(structureID, scratch);
    slowCases.append(CellLockAssembler::branchIfLockedOrStructureChanged(jit, base, scratch, result));
    slowCases.append(jit.branchIfEmpty(result));
    return slowCases;
}

static Jump branchIfNotSharedByThreads(CCallHelpers& jit, GPRReg object, GPRReg scratch)
{
    jit.loadPtr(Address(object, RegExpObject::offsetOfRegExpAndFlags()), scratch);
    jit.and32(TrustedImm32(RegExpObject::sharedByThreadsFlags), scratch);
    return jit.branch32(CCallHelpers::NotEqual, scratch, TrustedImm32(RegExpObject::sharedByThreadsFlags));
}

static Jump branchIfNoRecentLastIndex(CCallHelpers& jit, RunningVM vm, GPRReg object, GPRReg table, GPRReg entry)
{
    loadGroupMember(jit, vm, table);
    jit.loadPtr(Address(table, OBJECT_OFFSETOF(VMGroupMember, ownLastIndices)), table);
    jit.urshift32(object, TrustedImm32(OwnLastIndices::shiftOfAddress), entry);
    jit.and32(TrustedImm32(OwnLastIndices::maskOfOffset), entry);
    jit.addPtr(table, entry);
    return jit.branchPtr(CCallHelpers::NotEqual, Address(entry, OwnLastIndices::offsetOfRecent() + OBJECT_OFFSETOF(OwnLastIndices::Recent, key)), object);
}

static Jump branchIfMayBeStriped(CCallHelpers& jit, GPRReg object)
{
    return jit.branchTest8(CCallHelpers::NonZero, Address(object, JSCell::typeInfoFlagsOffset()), TrustedImm32(TypeInfoPerCellBit));
}

static Address recentLastIndex(GPRReg entry)
{
    return Address(entry, OwnLastIndices::offsetOfRecent() + OBJECT_OFFSETOF(OwnLastIndices::Recent, value));
}

JumpList loadLastIndex(CCallHelpers& jit, RunningVM vm, GPRReg object, GPRReg result, GPRReg scratch)
{
    Jump isNotShared = branchIfNotSharedByThreads(jit, object, scratch);
    Jump isNotRecent = branchIfNoRecentLastIndex(jit, vm, object, scratch, result);
    jit.load64(recentLastIndex(result), result);
    Jump done = jit.jump();

    isNotRecent.link(&jit);
    JumpList slowCases = jit.branchTest8(CCallHelpers::NonZero, Address(scratch, OwnLastIndices::offsetOfMayHaveOthers()));
    // The word has only been the newest since this bit was cleared.
    jit.load8(Address(object, JSCell::typeInfoFlagsOffset()), scratch);
    slowCases.append(jit.branchTest32(CCallHelpers::NonZero, scratch, TrustedImm32(TypeInfoPerCellBit)));
    isNotShared.link(&jit);
    jit.load64(Ordering::behind(jit, scratch, Address(object, RegExpObject::offsetOfLastIndex())), result);
    done.link(&jit);
    return slowCases;
}

// Nothing can tell which value is converted, unless the thread's own is a cell.
JumpList loadLastIndexForTypeCheck(CCallHelpers& jit, RunningVM vm, GPRReg object, GPRReg result, GPRReg scratch)
{
    loadGroupMember(jit, vm, scratch);
    jit.loadPtr(Address(scratch, OBJECT_OFFSETOF(VMGroupMember, ownLastIndices)), scratch);
    jit.load64(Address(object, RegExpObject::offsetOfLastIndex()), result);
    return jit.branchTest8(CCallHelpers::NonZero, Address(scratch, OwnLastIndices::offsetOfMayHoldCells()));
}

JumpList loadLastIndexForSearch(CCallHelpers& jit, RunningVM vm, GPRReg object, GPRReg isGlobalOrSticky, GPRReg result, GPRReg scratch)
{
    Jump needsValue = jit.branchTest32(CCallHelpers::NonZero, isGlobalOrSticky);
    JumpList slowCases = loadLastIndexForTypeCheck(jit, vm, object, result, scratch);
    Jump done = jit.jump();
    needsValue.link(&jit);
    slowCases.append(branchIfNotSharedByThreads(jit, object, scratch));
    slowCases.append(branchIfNoRecentLastIndex(jit, vm, object, scratch, result));
    jit.load64(recentLastIndex(result), result);
    done.link(&jit);
    return slowCases;
}

Jump branchIfLastIndexCannotBeStored(CCallHelpers& jit, Graph& graph, GPRReg object)
{
    const Address flags { object, RegExpObject::offsetOfRegExpAndFlags() };
    JumpList isWritable;
    if (threadsEnabled() && !graph.usesThreads())
        isWritable.append(jit.branchTest32(CCallHelpers::NonZero, flags, TrustedImm32(RegExpObject::sharedLiteralFlag)));
    Jump result = jit.branchTest32(CCallHelpers::NonZero, flags, TrustedImm32(RegExpObject::lastIndexIsNotWritableFlag));
    isWritable.link(&jit);
    return result;
}

JumpList storeLastIndex(CCallHelpers& jit, RunningVM vm, GPRReg object, GPRReg value, GPRReg scratch, GPRReg entry)
{
    const Address word { object, RegExpObject::offsetOfLastIndex() };
    JumpList slowCases = jit.branchIfNotInt32(value, DoNotHaveTagRegisters);
    slowCases.append(branchIfNotSharedByThreads(jit, object, scratch));
    slowCases.append(branchIfNoRecentLastIndex(jit, vm, object, scratch, entry));
    slowCases.append(branchIfMayBeStriped(jit, object));
    jit.load64(word, scratch);
    Jump isSame = jit.branch64(CCallHelpers::Equal, scratch, value);
    // The operation notes that another thread has stored.
    slowCases.append(jit.branch64(CCallHelpers::NotEqual, recentLastIndex(entry), scratch));
    // Any other is made read-only without a stop.
    jit.loadPtr(Address(object, RegExpObject::offsetOfRegExpAndFlags()), scratch);
    jit.andPtr(TrustedImm32(static_cast<int32_t>(RegExpObject::regExpMask)), scratch);
    slowCases.append(jit.branchTest16(CCallHelpers::Zero, Address(scratch, RegExp::offsetOfFlags()), TrustedImm32(RegExp::globalOrStickyFlagsMask)));
    jit.store64(value, word);
    isSame.link(&jit);
    jit.store64(value, recentLastIndex(entry));
    return slowCases;
}

static void loadOwningVM(CCallHelpers& jit, GPRReg cell, GPRReg result)
{
    constexpr ptrdiff_t offsetInBlock = MarkedBlock::offsetOfHeader + MarkedBlock::Header::offsetOfVM();
    jit.move(cell, result);
    jit.andPtr(TrustedImm32(static_cast<int32_t>(MarkedBlock::blockMask)), result);
    Jump isInBlock = jit.branchTestPtr(CCallHelpers::Zero, cell, TrustedImm32(PreciseAllocation::halfAlignment));
    jit.addPtr(TrustedImm32(PreciseAllocation::offsetOfWeakSet() + WeakSet::offsetOfVM() - static_cast<ptrdiff_t>(PreciseAllocation::headerSize()) - offsetInBlock), cell, result);
    isInBlock.link(&jit);
    jit.loadPtr(Address(result, offsetInBlock), result);
}

JumpList replaceByCopyOfThread(CCallHelpers& jit, RunningVM vm, GPRReg regExp, GPRReg owner, GPRReg index)
{
    JumpList slowCases;
    auto follow = [&](auto address) {
        jit.loadPtr(address, regExp);
        slowCases.append(jit.branchTestPtr(CCallHelpers::Zero, regExp));
    };
    loadOwningVM(jit, regExp, owner);
    loadVM(jit, vm, index);
    Jump isOwn = jit.branchPtr(CCallHelpers::Equal, owner, index);
    jit.loadPtr(Address(index, VM::offsetOfGroupMember()), index);
    jit.load32(Address(index, VMGroupMember::offsetOfIndex()), index);
    follow(Address(regExp, RegExp::offsetOfConcurrentData()));
    follow(Address(regExp, RegExp::offsetOfCopiesInConcurrentData()));
    slowCases.append(jit.branch32(CCallHelpers::AboveOrEqual, index, Address(regExp, JSCellButterfly::offsetOfPublicLength())));
    follow(slotOf(regExp, index, 0));
    isOwn.link(&jit);
    return slowCases;
}

JumpList checkCanRecordMatch(CCallHelpers& jit, RunningVM vm, GPRReg realm, GPRReg scratch)
{
    Jump isRoot = loadRealmState(jit, vm, scratch);
    Jump isOtherRealm = jit.branchPtr(CCallHelpers::NotEqual, Address(scratch, OBJECT_OFFSETOF(ThreadRealmState, realmOfLastRegExpGlobalData)), realm);
    isRoot.link(&jit);
    return isOtherRealm;
}

GPRReg baseForRecordingMatch(CCallHelpers& jit, RunningVM vm, GPRReg realm, GPRReg scratch)
{
    if (!threadsEnabled())
        return realm;
    Jump isRoot = loadRealmState(jit, vm, scratch);
    jit.loadPtr(Address(scratch, OBJECT_OFFSETOF(ThreadRealmState, lastRegExpGlobalData)), scratch);
    jit.subPtr(TrustedImm32(JSGlobalObject::regExpGlobalDataOffset()), scratch);
    Jump done = jit.jump();
    isRoot.link(&jit);
    jit.move(realm, scratch);
    done.link(&jit);
    return scratch;
}

// It acquires, and can fail for no reason. `expected` is lost.
static JumpList tryCompareAndSwap(CCallHelpers& jit, GPRReg expected, GPRReg replacement, Address address)
{
#if CPU(ARM64)
    if (!jit.supportsLSE())
        return jit.branchAtomicWeakCAS64(CCallHelpers::Failure, expected, replacement, address);
#endif
    return Ordering::branchCompareAndSwap<64>(jit, CCallHelpers::Failure, expected, replacement, address);
}

static Address fieldOf(GPRReg generator, JSGenerator::Field field)
{
    return Address(generator, JSGenerator::offsetOfInternalField(std::to_underlying(field)));
}

static JumpList tryClaimGenerator(CCallHelpers& jit, bool usesThreads, GPRReg generator, GPRReg body, GPRReg state, GPRReg scratch)
{
    jit.moveTrustedValue(jsNull(), scratch);
    JumpList slowCases = jit.branch64(CCallHelpers::Equal, body, scratch);
    if (usesThreads) {
        jit.move(body, state);
        slowCases.append(tryCompareAndSwap(jit, state, scratch, fieldOf(generator, JSGenerator::Field::Next)));
    } else
        jit.store64(scratch, fieldOf(generator, JSGenerator::Field::Next));
    jit.load32(fieldOf(generator, JSGenerator::Field::State), state);
    Jump isSuspended = jit.branchTest32(CCallHelpers::PositiveOrZero, state);
    Ordering::storeRelease64(jit, body, fieldOf(generator, JSGenerator::Field::Next));
    slowCases.append(jit.jump());

    isSuspended.link(&jit);
    jit.storeTrustedValue(jsNumber(std::to_underlying(JSGenerator::State::Executing)), fieldOf(generator, JSGenerator::Field::State));
    return slowCases;
}

static void releaseGenerator(CCallHelpers& jit, GPRReg generator, GPRReg body, GPRReg isDone, GPRReg scratch)
{
    jit.load32(fieldOf(generator, JSGenerator::Field::State), isDone);
    jit.compare32(CCallHelpers::Equal, isDone, TrustedImm32(std::to_underlying(JSGenerator::State::Executing)), isDone);
    Jump hasYielded = jit.branchTest32(CCallHelpers::Zero, isDone);
    jit.moveTrustedValue(jsNumber(std::to_underlying(JSGenerator::State::Completed)), scratch);
    Ordering::storeRelease64(jit, scratch, fieldOf(generator, JSGenerator::Field::State));
    hasYielded.link(&jit);
    Ordering::storeRelease64(jit, body, fieldOf(generator, JSGenerator::Field::Next));
}

#define STATE_OF(vm, member) Address(vm, VM::offsetOfSynchronizationState() + OBJECT_OFFSETOF(ThreadSynchronizationState, member))

static Jump branchIfSynchronizingHasWork(CCallHelpers& jit, GPRReg vm)
{
    return jit.branchTest8(CCallHelpers::NonZero, Address(vm, VM::offsetOfHasOwnLastIndices()));
}

static void moveHold(CCallHelpers& jit, GPRReg hold, Address fromList, Address toList, GPRReg scratch)
{
    const Address link { hold, OBJECT_OFFSETOF(CompiledHold, previous) };
    jit.loadPtr(link, scratch);
    jit.storePtr(scratch, fromList);
    jit.loadPtr(toList, scratch);
    jit.storePtr(scratch, link);
    jit.storePtr(hold, toList);
}

static JumpList beginHold(CCallHelpers& jit, RunningVM currentVM, GPRReg lock, std::array<GPRReg, 4> scratch)
{
    auto [word, holder, vm, hold] = scratch;
    loadVM(jit, currentVM, vm);
    JumpList slowCases = branchIfSynchronizingHasWork(jit, vm);
    jit.loadPtr(STATE_OF(vm, unusedBuiltinHolds), hold);
    slowCases.append(jit.branchTestPtr(CCallHelpers::Zero, hold));
    jit.load64(STATE_OF(vm, lockHolder), holder);
    jit.move(TrustedImm32(0), word);
    slowCases.append(tryCompareAndSwap(jit, word, holder, Address(lock, JSThreadLock::offsetOfHolder())));

    moveHold(jit, hold, STATE_OF(vm, unusedBuiltinHolds), STATE_OF(vm, innermostHold), word);
    jit.storePtr(lock, Address(hold, OBJECT_OFFSETOF(BuiltinHold, lock)));
    jit.loadPtr(Address(vm, VM::topEntryFrameOffset()), word);
    jit.storePtr(word, Address(hold, OBJECT_OFFSETOF(BuiltinHold, entryFrame)));
    return slowCases;
}

static JumpList endHold(CCallHelpers& jit, RunningVM currentVM, GPRReg lock, std::array<GPRReg, 3> scratch)
{
    auto [word, vm, hold] = scratch;
    loadVM(jit, currentVM, vm);
    JumpList slowCases = branchIfSynchronizingHasWork(jit, vm);
    jit.loadPtr(STATE_OF(vm, innermostHold), hold);
    slowCases.append(jit.branchPtr(CCallHelpers::NotEqual, Address(hold, OBJECT_OFFSETOF(CompiledHold, lock)), lock));

    Ordering::storeZeroRelease64(jit, Address(lock, JSThreadLock::offsetOfHolder()));
#if CPU(ARM64)
    jit.loadAcq64(Ordering::withoutOffset(jit, Address(lock, JSThreadLock::offsetOfFlags())), word);
#else
    jit.load64(Address(lock, JSThreadLock::offsetOfFlags()), word);
#endif
    slowCases.append(jit.branchTest32(CCallHelpers::NonZero, word, TrustedImm32(JSThreadLock::allFlags)));
    moveHold(jit, hold, STATE_OF(vm, innermostHold), STATE_OF(vm, unusedBuiltinHolds), word);
    return slowCases;
}

#undef STATE_OF

static constexpr ptrdiff_t offsetOfRecentThreadLocals = OBJECT_OFFSETOF(VMGroupMember, recentThreadLocals);

static Jump findPlaceOfThreadLocal(CCallHelpers& jit, RunningVM vm, GPRReg local, GPRReg member, GPRReg place)
{
    constexpr ptrdiff_t entries = offsetOfRecentThreadLocals + RecentThreadLocals::offsetOfEntries();
    loadGroupMember(jit, vm, member);
    jit.urshift32(local, TrustedImm32(RecentThreadLocals::shiftOfAddress), place);
    jit.and32(TrustedImm32(RecentThreadLocals::maskOfOffset), place);
    jit.addPtr(member, place);
    Jump isNotRecent = jit.branchPtr(CCallHelpers::NotEqual, Address(place, entries + OBJECT_OFFSETOF(RecentThreadLocals::Entry, key)), local);
    jit.loadPtr(Address(place, entries + OBJECT_OFFSETOF(RecentThreadLocals::Entry, value)), place);
    return isNotRecent;
}

static JumpList loadThreadLocal(CCallHelpers& jit, RunningVM vm, GPRReg local, GPRReg result, GPRReg scratch)
{
    JumpList slowCases = findPlaceOfThreadLocal(jit, vm, local, scratch, result);
    jit.load64(Address(result), result);
    return slowCases;
}

static JumpList storeThreadLocal(CCallHelpers& jit, RunningVM vm, GPRReg local, GPRReg value, GPRReg member, GPRReg scratch)
{
    JumpList slowCases = findPlaceOfThreadLocal(jit, vm, local, member, scratch);
    jit.store64(value, Address(scratch));
    Jump isNotCell = jit.branchIfNotCell(value, DoNotHaveTagRegisters);
    // The operation stores again, with the barrier.
    jit.loadPtr(Address(member, offsetOfRecentThreadLocals + RecentThreadLocals::offsetOfMap()), scratch);
    jit.moveConditionallyTest64(CCallHelpers::Zero, scratch, scratch, local, scratch);
    jit.load8(Address(scratch, JSCell::cellStateOffset()), scratch);
    loadVM(jit, vm, member);
    slowCases.append(jit.branch32(CCallHelpers::BelowOrEqual, scratch, Address(member, VM::offsetOfHeapBarrierThreshold())));
    isNotCell.link(&jit);
    return slowCases;
}

// See tryAtomicOnKnownSlot().
static JumpList performAtomicOnProperty(CCallHelpers& jit, const Context& r)
{
    using Entry = AtomicSlots::Entry;
    const auto op = static_cast<NodeType>(r.variant);
    const unsigned last = 2 + numExtraAtomicsArgs(op);
    const GPRReg result = r[0], object = r[1], key = r[2], operand = r[3], place = r[last + 1], scratch1 = r[last + 2], scratch2 = r[last + 3];

    loadVM(jit, r.runningVM, scratch1);
    JumpList slowCases = branchIfSynchronizingHasWork(jit, scratch1);
    jit.loadPtr(Address(scratch1, VM::offsetOfGroupMember()), scratch1);
    jit.loadPtr(Address(scratch1, OBJECT_OFFSETOF(VMGroupMember, atomicSlots)), scratch1);
    slowCases.append(jit.branchTestPtr(CCallHelpers::Zero, scratch1));
    auto field = [&](ptrdiff_t offset) {
        return BaseIndex(scratch1, place, CCallHelpers::TimesOne, OBJECT_OFFSETOF(AtomicSlots, entries) + offset);
    };

    if (op == AtomicsLoad)
        jit.memoryFence();
    // The word of a rope matches no name.
    jit.loadPtr(Address(key, JSString::offsetOfValue()), scratch2);
    jit.load32(Address(object, JSCell::structureIDOffset()), result);
    jit.xor32(result, scratch2, place);
    CCallHelpers::Label search = jit.label();
    jit.and32(TrustedImm32(AtomicSlots::maskOfOffset), place);
    Jump isOtherName = jit.branch64(CCallHelpers::NotEqual, field(OBJECT_OFFSETOF(Entry, name)), scratch2);
    jit.load32(field(OBJECT_OFFSETOF(Entry, structureID)), scratch2);
    Jump found = jit.branch32(CCallHelpers::Equal, scratch2, result);
    jit.loadPtr(Address(key, JSString::offsetOfValue()), scratch2);
    isOtherName.link(&jit);
    slowCases.append(jit.branchTest64(CCallHelpers::Zero, field(OBJECT_OFFSETOF(Entry, name))));
    jit.add32(TrustedImm32(sizeof(Entry)), place);
    jit.jump().linkTo(search, &jit);

    found.link(&jit);
    if (op != AtomicsLoad)
        slowCases.append(jit.branchTest8(CCallHelpers::Zero, field(OBJECT_OFFSETOF(Entry, hasAskedToStore))));
    // The address depends on the load of the structure.
    jit.load16(field(OBJECT_OFFSETOF(Entry, offset)), place);
    slowCases.append(jit.branch32(CCallHelpers::AboveOrEqual, place, TrustedImm32(firstOutOfLineOffset)));
    jit.getEffectiveAddress(BaseIndex(object, place, CCallHelpers::TimesEight, JSObject::offsetOfInlineStorage()), place);
    auto load = [&] {
#if CPU(ARM64)
        jit.loadAcq64(Address(place), result);
#else
        jit.load64(Address(place), result);
#endif
        return jit.branchIfEmpty(result);
    };
    if (op == AtomicsLoad) {
        slowCases.append(load());
        return slowCases;
    }

    auto branchIfStructureHasChanged = [&] {
        return jit.branch32(CCallHelpers::NotEqual, Address(object, JSCell::structureIDOffset()), result);
    };
    auto branchUnlessBothAreInt32s = [&] {
        jit.and64(result, operand, scratch2);
        return jit.branchIfNotInt32(scratch2, DoNotHaveTagRegisters);
    };
    JumpList done;
    // One that fails is a load. Threads that retry it would keep the lock from the one that can succeed.
    if (op == AtomicsCompareExchange) {
        Jump mayMatch = jit.branch64(CCallHelpers::Equal, Address(place), operand);
        jit.move(result, scratch1);
        jit.memoryFence();
        slowCases.append(load());
        // Whoever holds the lock may have stored the last value of a property that becomes read-only. The operation can tell.
        static_assert(!JSCell::structureIDOffset() && ThreadLocks::offsetOfWordInCell == sizeof(StructureID));
        jit.load64(Address(object), scratch2);
        slowCases.append(jit.branch32(CCallHelpers::NotEqual, scratch2, scratch1));
        jit.urshift64(TrustedImm32(32), scratch2);
        slowCases.append(jit.branchTest32(CCallHelpers::NonZero, scratch2, TrustedImm32(ThreadLocks::heldBit)));
        slowCases.append(jit.branch64(CCallHelpers::Equal, result, operand));
        Jump isNumber = jit.branchIfNumber(result, DoNotHaveTagRegisters);
        done.append(jit.branchIfNotCell(result, DoNotHaveTagRegisters));
        done.append(jit.branchIfObject(result));
        isNumber.link(&jit);
        slowCases.append(branchUnlessBothAreInt32s());
        done.append(jit.jump());
        mayMatch.link(&jit);
    }

    loadVM(jit, r.runningVM, scratch1);
    auto begin = ThreadsAccess::beginWrite(jit, scratch1, object, scratch2);
    JumpList givesUp = branchIfStructureHasChanged();
    givesUp.append(load());
    if (op == AtomicsCompareExchange)
        givesUp.append(jit.branch64(CCallHelpers::NotEqual, result, operand));
    if (op == AtomicsCompareExchange || op == AtomicsExchange || op == AtomicsStore)
        jit.move(r[last], scratch2);
    else {
        givesUp.append(branchUnlessBothAreInt32s());
        if (op == AtomicsAdd)
            givesUp.append(jit.branchAdd32(CCallHelpers::Overflow, result, operand, scratch2));
        else if (op == AtomicsSub)
            givesUp.append(jit.branchSub32(CCallHelpers::Overflow, result, operand, scratch2));
        else if (op == AtomicsOr)
            jit.or32(result, operand, scratch2);
        else if (op == AtomicsXor)
            jit.xor32(result, operand, scratch2);
        jit.or64(TrustedImm64(JSValue::NumberTag), scratch2);
    }
    jit.move(result, scratch1);
    givesUp.append(tryCompareAndSwap(jit, scratch1, scratch2, Address(place)));
    if (op == AtomicsStore)
        jit.move(operand, result);
    loadVM(jit, r.runningVM, scratch1);
    auto end = ThreadsAccess::endWrite(jit, scratch1, ThreadsAccess::RunsBarrier::No);
    done.append(jit.jump());

    givesUp.link(&jit);
    loadVM(jit, r.runningVM, scratch1);
    auto endWithoutChange = ThreadsAccess::endWrite(jit, scratch1, ThreadsAccess::RunsBarrier::No);
    slowCases.append(jit.jump());
    for (auto& slowPath : { begin, end, endWithoutChange })
        slowPath.generate(jit);
    done.link(&jit);
    return slowCases;
}

Form formOf(Graph& graph, Node* node)
{
#define FORM(numberOfScratch, writes, ...) \
    return { numberOfScratch, writes, [](CCallHelpers& jit, const Context& r) -> JumpList { __VA_ARGS__; }, variant }

    unsigned variant = 0;
    switch (node->op()) {
    case MapOrSetSize:
        FORM(0, false, return loadSize(jit, r[1], r[0]));
    case MapIteratorStep:
        variant = node->child1().useKind() == MapIteratorObjectUse;
        FORM(3, true, return stepIterator(jit, r.vm, r.variant, r[2], r[3], r[0], r[1], { r[5], r[6], r[7] }));
    case MapIterationNext:
        variant = node->bucketOwnerType() == BucketOwnerType::Map;
        FORM(4, true, return stepCursor(jit, r.vm, r.variant, r[1], r[2], r[0], { r[3], r[4], r[5], r[6] }));
    case MapIterationEntry:
    case MapIterationEntryKey:
    case MapIterationEntryValue:
        variant = std::to_underlying(fieldOfCursorReadBy(node));
        FORM(0, false, jit.load64(slotOf(r[1], r.variant), r[0]); return { });
    case WeakMapGet:
        variant = node->child1().useKind() == WeakMapObjectUse;
        FORM(4, false, return findInWeakTable(jit, r.variant, r[1], r[2], r[3], r[0], { r[4], r[5], r[6], r[7] }));
    case GetRegExpObjectLastIndex:
        variant = node->getsLastIndexOnlyForTypeCheck();
        FORM(1, false, return (r.variant ? loadLastIndexForTypeCheck : loadLastIndex)(jit, r.runningVM, r[1], r[0], r[2]));
    case SetRegExpObjectLastIndex:
        FORM(1, true, return storeLastIndex(jit, r.runningVM, r[1], r[2], r[0], r[3]));
    case ClaimGenerator:
        variant = graph.usesThreads();
        FORM(1, true, return tryClaimGenerator(jit, r.variant, r[1], r[2], r[0], r[3]));
    case ReleaseGenerator:
        FORM(1, true, releaseGenerator(jit, r[1], r[2], r[0], r[3]); return { });
    case BeginHold:
        FORM(3, true, return beginHold(jit, r.runningVM, r[1], { r[0], r[2], r[3], r[4] }));
    case EndHold:
        FORM(2, true, return endHold(jit, r.runningVM, r[1], { r[0], r[2], r[3] }));
    case GetAsyncContextOfThread:
        FORM(1, false, return loadAsyncContext(jit, r.runningVM, r[1], r[0], r[2]));
    case GetThreadLocal:
        FORM(1, false, return loadThreadLocal(jit, r.runningVM, r[1], r[0], r[2]));
    case PutThreadLocal:
        FORM(1, true, return storeThreadLocal(jit, r.runningVM, r[1], r[2], r[0], r[3]));
    case AtomicsAdd:
    case AtomicsAnd:
    case AtomicsCompareExchange:
    case AtomicsExchange:
    case AtomicsLoad:
    case AtomicsOr:
    case AtomicsStore:
    case AtomicsSub:
    case AtomicsXor:
        return { 3, true, performAtomicOnProperty, node->op() };
    default:
        RELEASE_ASSERT_NOT_REACHED();
    }
#undef FORM
}

bool hasSlowCases(Node* node)
{
    return node->op() != MapIterationEntry && node->op() != MapIterationEntryKey && node->op() != MapIterationEntryValue && node->op() != ReleaseGenerator && node->op() != GetAsyncContextOfThread;
}

} // namespace SharedBuiltins

void SpeculativeJIT::compileBuiltinWithThreads(Node* node)
{
    const SharedBuiltins::Form form = SharedBuiltins::formOf(m_graph, node);
    SharedBuiltins::Context context { vm(), &vm(), form.variant };
    unsigned count = 0;
    auto addTemporaries = [&](unsigned number) {
        while (number--)
            context.registers[count++] = allocate();
    };

    const unsigned numberOfChildren = m_graph.numChildren(node);
    for (unsigned i = 0; i < numberOfChildren && m_graph.child(node, i); ++i)
        speculate(node, m_graph.child(node, i));
    addTemporaries(node->isTuple() ? 2 : 1);
    for (unsigned i = 0; i < numberOfChildren && m_graph.child(node, i); ++i)
        context.registers[count++] = fillJSValue(m_graph.child(node, i));
    auto child = [&, last = count - 1](unsigned number) { return context[std::min(number, last)]; };
    addTemporaries(form.numberOfScratch);
    auto unlockAll = makeScopeExit([&] {
        while (count)
            unlock(context[--count]);
    });

    JumpList slowCases = form.emit(*this, context);
    const GPRReg result = context[0];

    if (node->op() == MapIteratorStep) {
        const GPRReg value = context[1];
        const GPRReg isDone = context[5];
        Vector<SilentRegisterSavePlan> savePlans;
        silentSpillAllRegistersImpl(false, savePlans, result, value);
        addSlowPathGeneratorLambda([=, this, iterator = context[2], done = label()] {
            slowCases.link(this);
            silentSpill(savePlans);
            setupArguments<decltype(operationMapIteratorStep)>(iterator);
            appendCallSetResult(operationMapIteratorStep, result, value);
            silentFill(savePlans);
            jump().linkTo(done, this);
        });
        moveFalseTo(isDone);
        Jump found = branchIfNotEmpty(result);
        moveTrueTo(isDone);
        move(context[4], result);
        move(context[4], value);
        found.link(this);
        useChildren(node);
        jsValueTupleResultWithoutUsingChildren(result, node, 0);
        jsValueTupleResultWithoutUsingChildren(value, node, 1);
        jsValueTupleResultWithoutUsingChildren(isDone, node, 2, DataFormatJSBoolean);
        return;
    }

    Jump isStored = node->op() == SetRegExpObjectLastIndex ? jump() : Jump();
    if (!slowCases.empty()) {
        addSlowPathGenerator(slowPathCall(slowCases, this, operationBuiltinWithThreads, NeedToSpill,
            node->op() == BeginHold || node->hasArrayMode() ? ExceptionCheckRequirement::CheckNeeded : ExceptionCheckRequirement::CheckNotNeeded,
            result, LinkableConstant::globalObject(*this, node), child(1), child(2), child(3), child(4), TrustedImm32(node->op())));
    }
    if (isStored.isSet()) {
        speculationCheck(ExoticObjectMode, JSValueSource(), nullptr, branchTest32(Zero, result));
        isStored.link(this);
    }

    if (node->op() == MapOrSetSize || node->op() == ClaimGenerator)
        strictInt32Result(result, node);
    else if (node->op() == ReleaseGenerator)
        unblessedBooleanResult(result, node);
    else if (node->hasResult())
        jsValueResult(result, node);
    else
        noResult(node);
}

END_COMPILE_FOR_SIZE

// JSGlobalObject::vm() without its call.
static ALWAYS_INLINE VM& runningVM(JSGlobalObject* globalObject)
{
#if ENABLE(AOT)
    if (VM* vm = AOT::Ownership::s_wordsOfThread->vm) [[likely]] {
        ASSERT(vm == &globalObject->vm());
        return *vm;
    }
#endif
    return globalObject->vm();
}

// What the thunk of a write does, for a cell that C++ is about to lock.
static NEVER_INLINE void considerAdopting([[maybe_unused]] VM& vm, [[maybe_unused]] JSCell* cell)
{
#if ENABLE(AOT)
    using namespace AOT::Ownership;
    AOT::OwnershipWords& words = vm.ownership();
    auto& header = headerOf(ThreadLocks::wordOf(cell));
    uint32_t found = header.load(std::memory_order_relaxed);
    const uint32_t owned = WTF::atomicLoad<MemoryOrder::Relaxed>(&words.owned);
    if (tagIn(found) == tagIn(owned))
        return;
    if (tagIn(found) == static_cast<int>(CellState::DefinitelyWhite) && !(found & lockBits) && tagIn(owned) >= FirstOwner && !cell->isPreciseAllocation() && &cell->owningVM() == &vm)
        header.compare_exchange_strong(found, (found & ~tagMask) | (owned & tagMask));
    else if (--words.locksUntilReview < 0)
        reviewWrite(vm, cell, false);
#endif
}

// False if it takes the lock or another storage.
template<typename Collection>
static ALWAYS_INLINE bool tryAddAsOwner([[maybe_unused]] VM& vm, [[maybe_unused]] JSGlobalObject* globalObject, [[maybe_unused]] Collection* table, [[maybe_unused]] JSValue key, [[maybe_unused]] JSValue value, [[maybe_unused]] uint32_t hash)
{
#if ENABLE(AOT)
    using Helper = typename Collection::Helper;
    if (!AOT::Ownership::tryBeginSectionAsOwner(vm.ownership(), table)) {
        // That can take the lock, which would undo the stripes.
        if (!AOT::StripedTable::of(table))
            considerAdopting(vm, table);
        return false;
    }
    auto* storage = table->storage() ? &Helper::ordinary(*table->storage()) : nullptr;
    const bool isDone = storage && !Helper::isObsolete(*storage) && [&] ALWAYS_INLINE_LAMBDA {
        const auto capacity = Helper::capacity(*storage);
        const auto bucket = Helper::bucketIndex(capacity, hash);
        for (JSValue link = Helper::get(*storage, bucket); link; link = Helper::get(*storage, Helper::toNumber(link) + Helper::ChainOffset)) {
            // Keys that have been hashed are no ropes.
            JSValue other = Helper::get(*storage, Helper::toNumber(link));
            if (other != key && !(key.isCell() && !key.isObject() && other.isCell() && areKeysEqual(globalObject, key, other)))
                continue;
            publicationFence();
            if constexpr (std::is_same_v<Collection, JSMap>)
                Helper::set(*storage, Helper::toNumber(link) + 1, value);
            return true;
        }
        const auto entry = Helper::usedCapacity(*storage);
        if (entry >= Helper::dataCapacity(capacity))
            return false;

        // Readers see no section, so they get the held bit.
        auto& word = ThreadLocks::wordOf(table);
        const uint8_t bits = word.load(std::memory_order_relaxed);
        word.store(bits | ThreadLocks::heldBit, std::memory_order_relaxed);
        WTF::storeStoreFence();
        const auto index = Helper::entryDataStartIndex(Helper::dataTableStartIndex(capacity), entry);
        Helper::incrementAliveEntryCount(*storage);
        Helper::addToChain(*storage, bucket, index);
        Helper::set(*storage, index, key);
        if constexpr (std::is_same_v<Collection, JSMap>)
            Helper::set(*storage, index + 1, value);
        word.store(bits, std::memory_order_release);
        return true;
    }();
    AOT::Ownership::endSection(vm.ownership());
    if (isDone && (key.isCell() || value.isCell()))
        vm.writeBarrier(storage);
    return isDone;
#else
    return false;
#endif
}

#define BEGIN_OPERATION() \
    assumeThreadsEnabledIs<true>(); \
    VM& vm = runningVM(globalObject); \
    CallFrame* callFrame = DECLARE_CALL_FRAME(vm); \
    JITOperationPrologueCallFrameTracer tracer(vm, callFrame); \
    auto scope = DECLARE_THROW_SCOPE(vm)

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationBuiltinWithThreads, EncodedJSValue, (JSGlobalObject* globalObject, JSCell* base, EncodedJSValue child2, EncodedJSValue child3, EncodedJSValue child4, int32_t nodeType))
{
    BEGIN_OPERATION();
    scope.release();
    const JSValue operand = JSValue::decode(child2);
    auto performAtomic = [&](PropertyAtomic operation) {
        std::array arguments { JSValue::encode(base), child2, child3, child4 };
        return performPropertyAtomic(globalObject, ArgList(arguments.data(), arguments.size()), operation);
    };
    switch (static_cast<NodeType>(nodeType)) {
    case AtomicsAdd:
        return performAtomic(PropertyAtomic::Add);
    case AtomicsAnd:
        return performAtomic(PropertyAtomic::And);
    case AtomicsCompareExchange:
        return performAtomic(PropertyAtomic::CompareExchange);
    case AtomicsExchange:
        return performAtomic(PropertyAtomic::Exchange);
    case AtomicsLoad:
        return performAtomic(PropertyAtomic::Load);
    case AtomicsOr:
        return performAtomic(PropertyAtomic::Or);
    case AtomicsStore:
        return performAtomic(PropertyAtomic::Store);
    case AtomicsSub:
        return performAtomic(PropertyAtomic::Sub);
    case AtomicsXor:
        return performAtomic(PropertyAtomic::Xor);
    case MapOrSetSize:
#if ENABLE(AOT)
        if (std::optional<uint32_t> size = AOT::StripedTable::trySize(base))
            return *size;
#endif
        return base->type() == JSMapType ? uncheckedDowncast<JSMap>(base)->size() : uncheckedDowncast<JSSet>(base)->size();
    case MapIterationNext:
        if (ForEachCursor::get(base, ForEachCursor::Field::Table).asCell()->type() == JSMapType)
            return ForEachCursor::advance<JSMap>(vm, base, operand);
        return ForEachCursor::advance<JSSet>(vm, base, operand);
    case WeakMapGet:
        return JSValue::encode(base->type() == JSWeakMapType ? uncheckedDowncast<JSWeakMap>(base)->findWithThreads(operand.asCell()) : uncheckedDowncast<JSWeakSet>(base)->findWithThreads(operand.asCell()));
    case GetRegExpObjectLastIndex:
        return JSValue::encode(uncheckedDowncast<RegExpObject>(base)->getLastIndex());
    case SetRegExpObjectLastIndex:
        // The fast path needs an entry, also while there is no other thread.
        if (!vm.hasOwnLastIndices())
            vm.setHasOwnLastIndices(true);
        return uncheckedDowncast<RegExpObject>(base)->setLastIndex(globalObject, operand, /* shouldThrow */ false);
    case ClaimGenerator:
        // The caller may have put the body back.
        vm.writeBarrier(base);
        return static_cast<uint32_t>(claimGenerator(vm, uncheckedDowncast<JSGenerator>(base), operand));
    case BeginHold:
        uncheckedDowncast<JSThreadLock>(base)->beginBuiltinHold(globalObject);
        return 0;
    case EndHold:
        JSThreadLock::endBuiltinHold(vm);
        return 0;
    case GetThreadLocal:
        return JSValue::encode(uncheckedDowncast<JSThreadLocal>(base)->value(vm));
    case PutThreadLocal:
        uncheckedDowncast<JSThreadLocal>(base)->setValue(vm, operand);
        return 0;
    default:
        RELEASE_ASSERT_NOT_REACHED();
    }
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationMapIteratorStep, UGPRPair, (JSCell* iterator))
{
    VM& vm = iterator->vm();
    if (iterator->type() == JSSetIteratorType) {
        EncodedJSValue key = JSValue::encode(uncheckedDowncast<JSSetIterator>(iterator)->nextWithAdvance(vm));
        return makeUGPRPair(key, key);
    }
    auto [key, value] = uncheckedDowncast<JSMapIterator>(iterator)->nextWithAdvance(vm);
    return makeUGPRPair(JSValue::encode(key && uncheckedDowncast<JSMapIterator>(iterator)->kind() == IterationKind::Values ? value : key), JSValue::encode(value));
}

JSC_DEFINE_JIT_OPERATION(operationAsyncIteratorNext, EncodedJSValue, (JSGlobalObject* globalObject, JSObject* iterator, EncodedJSValue resumeValue))
{
    BEGIN_OPERATION();
    // With threads it uses no driver, and gives a promise.
    OPERATION_RETURN(scope, JSValue::encode(asyncIteratorNextWithDriver(globalObject, iterator, nullptr, JSValue::decode(resumeValue), &vm.syncResumeCallCache())));
}

JSC_DEFINE_JIT_OPERATION(operationNewFulfilledPromise, JSCell*, (JSGlobalObject* globalObject, EncodedJSValue value))
{
    BEGIN_OPERATION();
    auto* promise = JSPromise::create(vm, globalObject->promiseStructure());
    promise->fulfill(vm, JSValue::decode(value));
    OPERATION_RETURN(scope, promise);
}

JSC_DEFINE_JIT_OPERATION(operationArrayPushWithThreads, EncodedJSValue, (JSGlobalObject* globalObject, EncodedJSValue value, JSArray* array))
{
    BEGIN_OPERATION();
    CellLocker locker { array };
    array->push(globalObject, JSValue::decode(value));
    OPERATION_RETURN(scope, JSValue::encode(jsNumber(array->length())));
}

JSC_DEFINE_JIT_OPERATION(operationArrayPushMultipleSlowWithThreads, EncodedJSValue, (JSGlobalObject* globalObject, JSArray* array, EncodedJSValue* buffer, int32_t elementCount))
{
    BEGIN_OPERATION();
    // A setter can use the buffer again.
    MarkedArgumentBuffer values;
    for (EncodedJSValue value : unsafeMakeSpan(buffer, elementCount))
        values.append(JSValue::decode(value));
    if (values.hasOverflowed()) [[unlikely]] {
        throwOutOfMemoryError(globalObject, scope);
        OPERATION_RETURN(scope, encodedJSValue());
    }
    CellLocker locker { array };
    for (unsigned i = 0; i < values.size(); ++i) {
        array->push(globalObject, values.at(i));
        OPERATION_RETURN_IF_EXCEPTION(scope, encodedJSValue());
    }
    OPERATION_RETURN(scope, JSValue::encode(jsNumber(array->length())));
}

static JSString* tryMakeShortKey(VM& vm, std::initializer_list<JSString*> parts)
{
    std::array<Latin1Character, KeyAtomStringCache::maxStringLengthForCache> characters;
    size_t length = 0;
    for (JSString* part : parts) {
        const StringImpl* text = part->tryGetValueImpl();
        if (!text || !text->is8Bit() || text->length() > characters.size() - length)
            return nullptr;
        for (Latin1Character character : text->span8())
            characters[length++] = character;
    }
    WTF::HashTranslatorCharBuffer<Latin1Character> buffer { std::span { characters }.first(length) };
    return vm.keyAtomStringCache.make(vm, buffer, [](VM& vm, auto& buffer) {
        return jsString(vm, AtomStringImpl::add(buffer));
    });
}

static ALWAYS_INLINE auto& placeOfRecentKey(VM& vm, JSString* a, JSString* b, JSString* c)
{
    auto& recent = vm.groupMember()->recentKeys;
    if (!recent) [[unlikely]]
        recent = makeUnique<VMGroupMember::RecentKeys>();
    auto& keys = recent->keys;
    return keys[WTF::intHash(static_cast<uint64_t>(std::bit_cast<uintptr_t>(a) + std::bit_cast<uintptr_t>(b) * 3 + std::bit_cast<uintptr_t>(c) * 5)) % keys.size()];
}

static NEVER_INLINE JSString* makeKeySlow(VM& vm, JSGlobalObject* globalObject, JSString* a, JSString* b, JSString* c)
{
    auto scope = DECLARE_THROW_SCOPE(vm);
    JSString* whole = tryMakeShortKey(vm, { a, b, c });
    if (!whole) {
        whole = jsString(globalObject, a, b, c);
        RETURN_IF_EXCEPTION(scope, nullptr);
        whole = whole->toStringThatHoldsAtom(globalObject);
        RETURN_IF_EXCEPTION(scope, nullptr);
    }
    placeOfRecentKey(vm, a, b, c) = { { a, b, c }, whole };
    return whole;
}

static ALWAYS_INLINE JSString* makeKey(VM& vm, JSGlobalObject* globalObject, JSString* a, JSString* b, JSString* c)
{
    auto& [parts, whole] = placeOfRecentKey(vm, a, b, c);
    return parts[0] == a && parts[1] == b && parts[2] == c ? whole : makeKeySlow(vm, globalObject, a, b, c);
}

JSC_DEFINE_JIT_OPERATION(operationMakeAtomString1WithThreads, JSString*, (JSGlobalObject* globalObject, JSString* a))
{
    BEGIN_OPERATION();
    OPERATION_RETURN(scope, makeKey(vm, globalObject, a, jsEmptyString(vm), jsEmptyString(vm)));
}

JSC_DEFINE_JIT_OPERATION(operationMakeAtomString2WithThreads, JSString*, (JSGlobalObject* globalObject, JSString* a, JSString* b))
{
    BEGIN_OPERATION();
    OPERATION_RETURN(scope, makeKey(vm, globalObject, a, b, jsEmptyString(vm)));
}

JSC_DEFINE_JIT_OPERATION(operationMakeAtomString3WithThreads, JSString*, (JSGlobalObject* globalObject, JSString* a, JSString* b, JSString* c))
{
    BEGIN_OPERATION();
    OPERATION_RETURN(scope, makeKey(vm, globalObject, a, b, c));
}

JSC_DEFINE_JIT_OPERATION(operationGetByValObjectStringWithThreads, EncodedJSValue, (JSGlobalObject* globalObject, JSCell* base, JSCell* key))
{
    BEGIN_OPERATION();
    OPERATION_RETURN(scope, JSValue::encode(getByValWithThreads(globalObject, base, base, key, nullptr)));
}

JSC_DEFINE_JIT_OPERATION(operationPutByValCellStringStrictWithThreads, void, (JSGlobalObject* globalObject, JSCell* base, JSCell* key, EncodedJSValue value))
{
    BEGIN_OPERATION();
    putByValWithThreads(globalObject, base, key, JSValue::decode(value), nullptr, ECMAMode::strict(), /* isDirect */ false);
    OPERATION_RETURN(scope);
}

JSC_DEFINE_JIT_OPERATION(operationPutByValCellStringSloppyWithThreads, void, (JSGlobalObject* globalObject, JSCell* base, JSCell* key, EncodedJSValue value))
{
    BEGIN_OPERATION();
    putByValWithThreads(globalObject, base, key, JSValue::decode(value), nullptr, ECMAMode::sloppy(), /* isDirect */ false);
    OPERATION_RETURN(scope);
}

// No other thread can change its lastIndex, so a search with it runs no JavaScript.
static NEVER_INLINE RegExpObject* newRegExpObject(VM& vm, JSGlobalObject* globalObject, RegExp* regExp, JSValue lastIndex = jsNumber(0))
{
    return RegExpObject::create(vm, globalObject->regExpStructure(), regExp, lastIndex);
}

JSC_DEFINE_JIT_OPERATION(operationRegExpExecNonGlobalOrStickyWithThreads, EncodedJSValue, (JSGlobalObject* globalObject, RegExp* regExp, JSString* string))
{
    BEGIN_OPERATION();
    OPERATION_RETURN(scope, JSValue::encode(newRegExpObject(vm, globalObject, regExp)->exec(globalObject, string)));
}

// RegExpObject::exec(), with lastIndex as in loadLastIndexForSearch() and storeLastIndex().
JSC_DEFINE_JIT_OPERATION(operationRegExpExecStringWithThreads, EncodedJSValue, (JSGlobalObject* globalObject, RegExpObject* object, JSString* string))
{
    BEGIN_OPERATION();
    OwnLastIndices& own = *vm.groupMember()->ownLastIndices;
    RegExp* regExp = object->storedRegExp();
    const bool isGlobalOrSticky = regExp->globalOrSticky();
    JSValue lastIndex;
    if (!isGlobalOrSticky) {
        if (object->storedLastIndex().isNumber() && !own.mayHoldCells())
            lastIndex = jsNumber(0);
    } else if (auto* place = own.findRecent(object); place && object->isSharedByThreads())
        lastIndex = JSValue::decode(place->value);
    if (&regExp->owningVM() != &vm)
        regExp = regExp->existingFor(vm);
    if (!regExp || string->isNonSubstringRope() || !lastIndex.isUInt32() || lastIndex.asUInt32() > string->length()) [[unlikely]]
        OPERATION_RETURN(scope, JSValue::encode(object->exec(globalObject, string)));

    auto input = string->view(globalObject);
    scope.assertNoExceptionExceptTermination();
    const unsigned start = lastIndex.asUInt32();
    const std::span<int> offsets = regExp->ovectorSpan();
    std::optional<int> position;
    if (input->length() - start >= RegExp::minLengthOfLongSearch)
        position = regExp->matchIfItMayTakeLong(globalObject, vm, input, start);
    if (!position) [[likely]]
        position = regExp->matchInline<Yarr::MatchFrom::VMThread>(globalObject, vm, input, start, offsets);
    OPERATION_RETURN_IF_EXCEPTION(scope, encodedJSValue());

    MatchResult result = MatchResult::failed();
    JSArray* array = nullptr;
    if (*position != -1) {
        result = MatchResult(*position, offsets[1]);
        RELEASE_ASSERT(result.end >= result.start);
        if (regExp->hasNamedCaptures() || regExp->hasIndices()) [[unlikely]]
            array = createRegExpMatchesArrayWithGroupsOrIndices(vm, globalObject, string, regExp, result, offsets, regExp->numSubpatterns(), regExp->hasNamedCaptures(), regExp->hasIndices());
        else if (globalObject->isHavingABadTime()) [[unlikely]]
            array = createRegExpMatchesArrayForPlainRegExpHavingABadTime(vm, globalObject, string, result, offsets, regExp->numSubpatterns());
        else
            array = createRegExpMatchesArrayForPlainRegExp(vm, globalObject, string, result, offsets, regExp->numSubpatterns());
    }

    assumeThreadsEnabledIs<true>();
    if (isGlobalOrSticky) {
        // The thread may have been stopped since it has looked.
        const int32_t end = array ? result.end : 0;
        auto* place = own.findRecent(object);
        if (place && place->value == JSValue::encode(object->storedLastIndex()) && object->isSharedByThreads() && !object->perCellBit() && object->storedRegExp()->globalOrSticky()) [[likely]] {
            if (std::exchange(place->value, JSValue::encode(jsNumber(end))) != JSValue::encode(jsNumber(end)))
                object->setStoredLastIndex(end);
        } else {
            object->setLastIndex(globalObject, end);
            OPERATION_RETURN_IF_EXCEPTION(scope, encodedJSValue());
        }
    }
    if (!array)
        OPERATION_RETURN(scope, JSValue::encode(jsNull()));
    globalObject->regExpGlobalData().recordMatch(vm, globalObject, regExp, string, result, /* oneCharacterMatch */ false);
    OPERATION_RETURN(scope, JSValue::encode(array));
}

JSC_DEFINE_JIT_OPERATION(operationRegExpExecStickyKnownRegExpWithThreads, EncodedJSValue, (JSGlobalObject* globalObject, RegExp*, RegExpObject* object, JSString* string))
{
    BEGIN_OPERATION();
    OPERATION_RETURN(scope, JSValue::encode(object->exec(globalObject, string)));
}

JSC_DEFINE_JIT_OPERATION(operationRegExpMatchFastGlobalStringWithThreads, EncodedJSValue, (JSGlobalObject* globalObject, RegExp* regExp, JSString* string))
{
    BEGIN_OPERATION();
    OPERATION_RETURN(scope, JSValue::encode(newRegExpObject(vm, globalObject, regExp)->matchGlobal(globalObject, string)));
}

JSC_DEFINE_JIT_OPERATION(operationRegExpTestStringWithThreads, size_t, (JSGlobalObject* globalObject, RegExpObject* object, JSString* string))
{
    BEGIN_OPERATION();
    OPERATION_RETURN(scope, object->test(globalObject, string));
}

JSC_DEFINE_JIT_OPERATION(operationNewRegExpWithLastIndexWithThreads, JSCell*, (JSGlobalObject* globalObject, JSCell* regExp, EncodedJSValue lastIndex))
{
    BEGIN_OPERATION();
    OPERATION_RETURN(scope, newRegExpObject(vm, globalObject, uncheckedDowncast<RegExp>(regExp), JSValue::decode(lastIndex))->markAsSharedByThreads());
}

JSC_DEFINE_JIT_OPERATION(operationStringSubstrWithThreads, JSCell*, (JSGlobalObject* globalObject, JSCell* string, int32_t from, int32_t length))
{
    BEGIN_OPERATION();
    OPERATION_RETURN(scope, jsSubstring(globalObject, vm, asString(string), from, length));
}

static NEVER_INLINE bool isLess(JSGlobalObject* globalObject, JSString* a, JSString* b)
{
    assumeThreadsEnabledIs<true>();
    auto view = a->view(globalObject);
    return !view->isNull() && codePointCompareLessThan(view, b->view(globalObject));
}

JSC_DEFINE_JIT_OPERATION(operationCompareStringLessWithThreads, uintptr_t, (JSGlobalObject* globalObject, JSString* a, JSString* b))
{
    BEGIN_OPERATION();
    OPERATION_RETURN(scope, isLess(globalObject, a, b));
}

JSC_DEFINE_JIT_OPERATION(operationCompareStringLessEqWithThreads, uintptr_t, (JSGlobalObject* globalObject, JSString* a, JSString* b))
{
    BEGIN_OPERATION();
    OPERATION_RETURN(scope, !isLess(globalObject, b, a));
}

JSC_DEFINE_JIT_OPERATION(operationCompareStringGreaterWithThreads, uintptr_t, (JSGlobalObject* globalObject, JSString* a, JSString* b))
{
    BEGIN_OPERATION();
    OPERATION_RETURN(scope, isLess(globalObject, b, a));
}

JSC_DEFINE_JIT_OPERATION(operationCompareStringGreaterEqWithThreads, uintptr_t, (JSGlobalObject* globalObject, JSString* a, JSString* b))
{
    BEGIN_OPERATION();
    OPERATION_RETURN(scope, !isLess(globalObject, a, b));
}

JSC_DEFINE_JIT_OPERATION(operationHasOwnPropertyWithThreads, size_t, (JSGlobalObject* globalObject, JSObject* object, EncodedJSValue encodedKey))
{
    BEGIN_OPERATION();
    JSValue key = JSValue::decode(encodedKey);
    if (key.isString()) {
        auto name = asString(key)->toAtomString(globalObject);
        OPERATION_RETURN_IF_EXCEPTION(scope, false);
        OPERATION_RETURN(scope, objectPrototypeHasOwnProperty(globalObject, object, name.data));
    }
    Identifier name = key.toPropertyKey(globalObject);
    OPERATION_RETURN_IF_EXCEPTION(scope, false);
    OPERATION_RETURN(scope, objectPrototypeHasOwnProperty(globalObject, object, name));
}

JSC_DEFINE_JIT_OPERATION(operationMapHashWithThreads, UCPUStrictInt32, (JSGlobalObject* globalObject, EncodedJSValue key))
{
    BEGIN_OPERATION();
    OPERATION_RETURN(scope, toUCPUStrictInt32(jsMapHash(globalObject, vm, JSValue::decode(key))));
}

JSC_DEFINE_JIT_OPERATION(operationFindInSharedTable, JSValue*, (JSGlobalObject* globalObject, JSCell* table, EncodedJSValue key, int32_t hash))
{
    BEGIN_OPERATION();
    JSValue found = table->type() == JSMapType ? uncheckedDowncast<JSMap>(table)->findNormalizedWithThreads(globalObject, JSValue::decode(key), hash)
        : uncheckedDowncast<JSSet>(table)->findNormalizedWithThreads(globalObject, JSValue::decode(key), hash);
    OPERATION_RETURN(scope, std::bit_cast<JSValue*>(JSValue::encode(found)));
}

JSC_DEFINE_JIT_OPERATION(operationMapGetWithThreads, JSValue*, (JSGlobalObject* globalObject, JSCell* table, EncodedJSValue key, int32_t hash))
{
    BEGIN_OPERATION();
    OPERATION_RETURN(scope, uncheckedDowncast<JSMap>(table)->getKeySlot(globalObject, JSValue::decode(key), hash));
}

JSC_DEFINE_JIT_OPERATION(operationSetGetWithThreads, JSValue*, (JSGlobalObject* globalObject, JSCell* table, EncodedJSValue key, int32_t hash))
{
    BEGIN_OPERATION();
    OPERATION_RETURN(scope, uncheckedDowncast<JSSet>(table)->getKeySlot(globalObject, JSValue::decode(key), hash));
}

JSC_DEFINE_JIT_OPERATION(operationSetAddWithThreads, void, (JSGlobalObject* globalObject, JSCell* table, EncodedJSValue key, int32_t hash))
{
    BEGIN_OPERATION();
    auto* set = uncheckedDowncast<JSSet>(table);
    if (!tryAddAsOwner(vm, globalObject, set, JSValue::decode(key), jsUndefined(), hash))
        set->addNormalized(globalObject, JSValue::decode(key), JSValue(), hash);
    OPERATION_RETURN(scope);
}

JSC_DEFINE_JIT_OPERATION(operationMapSetWithThreads, void, (JSGlobalObject* globalObject, JSCell* table, EncodedJSValue key, EncodedJSValue value, int32_t hash))
{
    BEGIN_OPERATION();
    auto* map = uncheckedDowncast<JSMap>(table);
    if (!tryAddAsOwner(vm, globalObject, map, JSValue::decode(key), JSValue::decode(value), hash))
        map->addNormalized(globalObject, JSValue::decode(key), JSValue::decode(value), hash);
    OPERATION_RETURN(scope);
}

JSC_DEFINE_JIT_OPERATION(operationWeakSetAddWithThreads, void, (JSGlobalObject* globalObject, JSCell* table, JSCell* key, int32_t hash))
{
    BEGIN_OPERATION();
    considerAdopting(vm, table);
    if (canBeHeldWeakly(key)) [[likely]]
        uncheckedDowncast<JSWeakSet>(table)->add(vm, key, JSValue(), hash);
    else
        throwTypeError(globalObject, scope, WeakSetInvalidValueError);
    OPERATION_RETURN(scope);
}

JSC_DEFINE_JIT_OPERATION(operationWeakMapSetWithThreads, void, (JSGlobalObject* globalObject, JSCell* table, JSCell* key, EncodedJSValue value, int32_t hash))
{
    BEGIN_OPERATION();
    considerAdopting(vm, table);
    if (canBeHeldWeakly(key)) [[likely]]
        uncheckedDowncast<JSWeakMap>(table)->add(vm, key, JSValue::decode(value), hash);
    else
        throwTypeError(globalObject, scope, WeakMapInvalidKeyError);
    OPERATION_RETURN(scope);
}

JSC_DEFINE_JIT_OPERATION(operationSetDeleteWithThreads, size_t, (JSGlobalObject* globalObject, JSCell* table, EncodedJSValue key, int32_t hash))
{
    BEGIN_OPERATION();
    OPERATION_RETURN(scope, uncheckedDowncast<JSSet>(table)->removeNormalized(globalObject, JSValue::decode(key), hash));
}

JSC_DEFINE_JIT_OPERATION(operationMapDeleteWithThreads, size_t, (JSGlobalObject* globalObject, JSCell* table, EncodedJSValue key, int32_t hash))
{
    BEGIN_OPERATION();
    OPERATION_RETURN(scope, uncheckedDowncast<JSMap>(table)->removeNormalized(globalObject, JSValue::decode(key), hash));
}

#undef BEGIN_OPERATION

} // namespace JSC::DFG

IGNORE_WARNINGS_END

#endif // ENABLE(DFG_JIT)
