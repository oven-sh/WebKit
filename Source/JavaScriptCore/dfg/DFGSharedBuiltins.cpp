/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "DFGSharedBuiltins.h"

#if ENABLE(DFG_JIT)

#include "CellLockAssembler.h"
#include "DFGSlowPathGenerator.h"
#include "DFGSpeculativeJIT.h"
#include "FrameTracers.h"
#include "JSCInlines.h"
#include "JSGenerator.h"
#include "JSMapIterator.h"
#include "JSMicrotask.h"
#include "JSPropertyNameEnumerator.h"
#include "JSSetIterator.h"
#include "JSWeakMap.h"
#include "JSWeakSet.h"
#include "OwnLastIndices.h"
#include "RegExpObject.h"
#include "ThreadAPI.h"
#include "ThreadSynchronization.h"
#include "ThreadsAccessAssembler.h"
#include "VMGroup.h"
#include "WeakMapImplInlines.h"

IGNORE_WARNINGS_BEGIN("frame-address")

namespace JSC::DFG {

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

JumpList loadSize(CCallHelpers& jit, GPRReg table, GPRReg result)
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
    jit.branchPtr(CCallHelpers::Equal, key, deleted).linkTo(loop, &jit);
    if (isMap) {
        jit.load64(slotOf(storage, index, Table::hashTableStartIndex() + 1), value);
        slowCases.append(jit.branchPtr(CCallHelpers::Equal, value, deleted));
    } else
        jit.move(key, value);
    return isAtEnd;
}

JumpList stepIterator(CCallHelpers& jit, VM& vm, bool isMap, GPRReg iterator, GPRReg iterable, GPRReg key, GPRReg value, std::array<GPRReg, 3> scratch)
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

JumpList stepCursor(CCallHelpers& jit, VM& vm, bool isMap, GPRReg cursor, GPRReg from, GPRReg result, std::array<GPRReg, 4> scratch)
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

ForEachCursor::Field fieldOfCursorReadBy(Node* node)
{
    if (node->op() == MapIterationEntry)
        return ForEachCursor::Field::Entry;
    return node->op() == MapIterationEntryKey ? ForEachCursor::Field::Key : ForEachCursor::Field::Value;
}

JumpList findInWeakTable(CCallHelpers& jit, bool isMap, GPRReg table, GPRReg key, GPRReg hash, GPRReg result, std::array<GPRReg, 4> scratch)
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
    Jump mayBeInMap = jit.branchTest8(CCallHelpers::NonZero, Address(scratch, OwnLastIndices::offsetOfMayHaveOthers()));
    isNotShared.link(&jit);
    jit.load64(Ordering::behind(jit, scratch, Address(object, RegExpObject::offsetOfLastIndex())), result);
    done.link(&jit);
    return mayBeInMap;
}

JumpList storeLastIndex(CCallHelpers& jit, RunningVM vm, GPRReg object, GPRReg value, GPRReg scratch, GPRReg entry)
{
    const Address word { object, RegExpObject::offsetOfLastIndex() };
    JumpList slowCases = jit.branchIfNotInt32(value, DoNotHaveTagRegisters);
    slowCases.append(branchIfNotSharedByThreads(jit, object, scratch));
    slowCases.append(branchIfNoRecentLastIndex(jit, vm, object, scratch, entry));
    Jump isSame = jit.branch64(CCallHelpers::Equal, word, value);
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

JumpList tryClaimGenerator(CCallHelpers& jit, GPRReg generator, GPRReg body, GPRReg state, GPRReg scratch)
{
    jit.moveTrustedValue(jsNull(), scratch);
    JumpList slowCases = jit.branch64(CCallHelpers::Equal, body, scratch);
    jit.move(body, state);
    slowCases.append(tryCompareAndSwap(jit, state, scratch, fieldOf(generator, JSGenerator::Field::Next)));
    jit.load32(fieldOf(generator, JSGenerator::Field::State), state);
    Jump isSuspended = jit.branchTest32(CCallHelpers::PositiveOrZero, state);
    Ordering::storeRelease64(jit, body, fieldOf(generator, JSGenerator::Field::Next));
    slowCases.append(jit.jump());

    isSuspended.link(&jit);
    jit.storeTrustedValue(jsNumber(std::to_underlying(JSGenerator::State::Executing)), fieldOf(generator, JSGenerator::Field::State));
    return slowCases;
}

void releaseGenerator(CCallHelpers& jit, GPRReg generator, GPRReg body, GPRReg isDone, GPRReg scratch)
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

JumpList beginHold(CCallHelpers& jit, RunningVM currentVM, GPRReg lock, std::array<GPRReg, 4> scratch)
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

JumpList endHold(CCallHelpers& jit, RunningVM currentVM, GPRReg lock, std::array<GPRReg, 3> scratch)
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

JumpList loadThreadLocal(CCallHelpers& jit, RunningVM vm, GPRReg local, GPRReg result, GPRReg scratch)
{
    JumpList slowCases = findPlaceOfThreadLocal(jit, vm, local, scratch, result);
    jit.load64(Address(result), result);
    return slowCases;
}

JumpList storeThreadLocal(CCallHelpers& jit, RunningVM vm, GPRReg local, GPRReg value, GPRReg member, GPRReg scratch)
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

template<size_t count>
class Temporaries {
public:
    explicit Temporaries(SpeculativeJIT* jit)
    {
        for (size_t i = 0; i < count; ++i) {
            m_temporaries[i] = GPRTemporary(jit);
            gprs[i] = m_temporaries[i].gpr();
        }
    }

    std::array<GPRReg, count> gprs;

private:
    std::array<GPRTemporary, count> m_temporaries;
};

} // namespace SharedBuiltins

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationMapOrSetSizeWithThreads, UCPUStrictInt32, (JSCell* table))
{
    return toUCPUStrictInt32(table->type() == JSMapType ? uncheckedDowncast<JSMap>(table)->size() : uncheckedDowncast<JSSet>(table)->size());
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationMapIteratorStep, UGPRPair, (JSCell* iterator))
{
    VM& vm = iterator->vm();
    if (iterator->type() == JSSetIteratorType) {
        EncodedJSValue key = JSValue::encode(uncheckedDowncast<JSSetIterator>(iterator)->nextWithAdvance(vm));
        return makeUGPRPair(key, key);
    }
    auto [key, value] = uncheckedDowncast<JSMapIterator>(iterator)->nextWithAdvance(vm);
    return makeUGPRPair(JSValue::encode(key), JSValue::encode(value));
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAdvanceForEachCursor, EncodedJSValue, (JSCell* cursor, int32_t from))
{
    VM& vm = cursor->vm();
    if (ForEachCursor::get(cursor, ForEachCursor::Field::Table).asCell()->type() == JSMapType)
        return ForEachCursor::advance<JSMap>(vm, cursor, jsNumber(from));
    return ForEachCursor::advance<JSSet>(vm, cursor, jsNumber(from));
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationWeakMapGetWithThreads, EncodedJSValue, (JSCell* table, JSCell* key))
{
    return JSValue::encode(table->type() == JSWeakMapType ? uncheckedDowncast<JSWeakMap>(table)->findWithThreads(key) : uncheckedDowncast<JSWeakSet>(table)->findWithThreads(key));
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationGetLastIndexWithThreads, EncodedJSValue, (RegExpObject* object))
{
    return JSValue::encode(object->getLastIndex());
}

JSC_DEFINE_JIT_OPERATION(operationTrySetLastIndexWithThreads, size_t, (JSGlobalObject* globalObject, RegExpObject* object, EncodedJSValue value))
{
    VM& vm = globalObject->vm();
    CallFrame* callFrame = DECLARE_CALL_FRAME(vm);
    JITOperationPrologueCallFrameTracer tracer(vm, callFrame);
    auto scope = DECLARE_THROW_SCOPE(vm);
    OPERATION_RETURN(scope, object->setLastIndex(globalObject, JSValue::decode(value), /* shouldThrow */ false));
}

JSC_DEFINE_JIT_OPERATION(operationAsyncIteratorNext, EncodedJSValue, (JSGlobalObject* globalObject, JSObject* iterator, EncodedJSValue resumeValue))
{
    VM& vm = globalObject->vm();
    CallFrame* callFrame = DECLARE_CALL_FRAME(vm);
    JITOperationPrologueCallFrameTracer tracer(vm, callFrame);
    auto scope = DECLARE_THROW_SCOPE(vm);
    // With threads it uses no driver, and gives a promise.
    OPERATION_RETURN(scope, JSValue::encode(asyncIteratorNextWithDriver(globalObject, iterator, nullptr, JSValue::decode(resumeValue), &vm.syncResumeCallCache())));
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationClaimGenerator, UCPUStrictInt32, (JSCell* generator, EncodedJSValue body))
{
    VM& vm = generator->vm();
    // The caller may have put the body back.
    vm.writeBarrier(generator);
    return toUCPUStrictInt32(claimGenerator(vm, uncheckedDowncast<JSGenerator>(generator), JSValue::decode(body)));
}

JSC_DEFINE_JIT_OPERATION(operationBeginHold, void, (JSGlobalObject* globalObject, JSCell* lock))
{
    VM& vm = globalObject->vm();
    CallFrame* callFrame = DECLARE_CALL_FRAME(vm);
    JITOperationPrologueCallFrameTracer tracer(vm, callFrame);
    auto scope = DECLARE_THROW_SCOPE(vm);
    uncheckedDowncast<JSThreadLock>(lock)->beginBuiltinHold(globalObject);
    OPERATION_RETURN(scope);
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationEndHold, void, (JSCell* lock))
{
    VM& vm = lock->vm();
    CallFrame* callFrame = DECLARE_CALL_FRAME(vm);
    JITOperationPrologueCallFrameTracer tracer(vm, callFrame);
    JSThreadLock::endBuiltinHold(vm);
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationGetThreadLocal, EncodedJSValue, (JSCell* local))
{
    VM& vm = local->vm();
    CallFrame* callFrame = DECLARE_CALL_FRAME(vm);
    JITOperationPrologueCallFrameTracer tracer(vm, callFrame);
    return JSValue::encode(uncheckedDowncast<JSThreadLocal>(local)->value(vm));
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationPutThreadLocal, void, (JSCell* local, EncodedJSValue value))
{
    VM& vm = local->vm();
    CallFrame* callFrame = DECLARE_CALL_FRAME(vm);
    JITOperationPrologueCallFrameTracer tracer(vm, callFrame);
    uncheckedDowncast<JSThreadLocal>(local)->setValue(vm, JSValue::decode(value));
}

void SpeculativeJIT::compileBuiltinWithThreads(Node* node)
{
    using namespace SharedBuiltins;
    auto callIfSlow = [&](JumpList slowCases, auto operation, auto... resultAndArguments) {
        addSlowPathGenerator(slowPathCall(slowCases, this, operation, NeedToSpill, ExceptionCheckRequirement::CheckNotNeeded, resultAndArguments...));
    };
    m_graph.doToChildren(node, [&](Edge edge) {
        speculate(node, edge);
    });
    SpeculateCellOperand baseOperand(this, m_graph.child(node, 0));
    const GPRReg base = baseOperand.gpr();
    GPRTemporary resultTemporary(this);
    const GPRReg result = resultTemporary.gpr();

    switch (node->op()) {
    case MapOrSetSize:
        callIfSlow(loadSize(*this, base, result), operationMapOrSetSizeWithThreads, result, base);
        return strictInt32Result(result, node);

    case MapIteratorStep: {
        JSValueOperand iterableOperand(this, node->child2());
        JSValueOperand valueAtEndOperand(this, node->child3());
        const GPRReg iterable = iterableOperand.gpr();
        const GPRReg valueAtEnd = valueAtEndOperand.gpr();
        Temporaries<4> temporaries(this);
        auto [key, value, scratch1, scratch2] = temporaries.gprs;

        JumpList slowCases = stepIterator(*this, vm(), node->child1().useKind() == MapIteratorObjectUse, base, iterable, key, value, { result, scratch1, scratch2 });
        Vector<SilentRegisterSavePlan> savePlans;
        silentSpillAllRegistersImpl(false, savePlans, key, value);
        addSlowPathGeneratorLambda([=, this, done = label()] {
            slowCases.link(this);
            silentSpill(savePlans);
            setupArguments<decltype(operationMapIteratorStep)>(base);
            appendCallSetResult(operationMapIteratorStep, key, value);
            silentFill(savePlans);
            jump().linkTo(done, this);
        });
        moveFalseTo(result);
        Jump found = branchIfNotEmpty(key);
        moveTrueTo(result);
        move(valueAtEnd, key);
        move(valueAtEnd, value);
        found.link(this);

        useChildren(node);
        jsValueTupleResultWithoutUsingChildren(key, node, 0);
        jsValueTupleResultWithoutUsingChildren(value, node, 1);
        jsValueTupleResultWithoutUsingChildren(result, node, 2, DataFormatJSBoolean);
        return;
    }

    case MapIterationNext: {
        SpeculateInt32Operand fromOperand(this, node->child2());
        const GPRReg from = fromOperand.gpr();
        Temporaries<4> scratch(this);
        callIfSlow(stepCursor(*this, vm(), node->bucketOwnerType() == BucketOwnerType::Map, base, from, result, scratch.gprs), operationAdvanceForEachCursor, result, base, from);
        return cellResult(result, node);
    }

    case MapIterationEntry:
    case MapIterationEntryKey:
    case MapIterationEntryValue:
        load64(slotOf(base, std::to_underlying(fieldOfCursorReadBy(node))), result);
        return jsValueResult(result, node);

    case WeakMapGet: {
        SpeculateCellOperand keyOperand(this, node->child2());
        SpeculateInt32Operand hashOperand(this, node->child3());
        const GPRReg key = keyOperand.gpr();
        const GPRReg hash = hashOperand.gpr();
        Temporaries<4> scratch(this);
        callIfSlow(findInWeakTable(*this, node->child1().useKind() == WeakMapObjectUse, base, key, hash, result, scratch.gprs), operationWeakMapGetWithThreads, result, base, key);
        return jsValueResult(result, node);
    }

    case GetRegExpObjectLastIndex: {
        GPRTemporary scratch(this);
        callIfSlow(loadLastIndex(*this, &vm(), base, result, scratch.gpr()), operationGetLastIndexWithThreads, result, base);
        return jsValueResult(result, node);
    }

    case SetRegExpObjectLastIndex: {
        JSValueOperand valueOperand(this, node->child2());
        const GPRReg value = valueOperand.gpr();
        GPRTemporary scratch(this);
        JumpList slowCases = storeLastIndex(*this, &vm(), base, value, result, scratch.gpr());
        Jump done = jump();
        addSlowPathGenerator(slowPathCall(slowCases, this, operationTrySetLastIndexWithThreads, result, LinkableConstant::globalObject(*this, node), base, value));
        speculationCheck(ExoticObjectMode, JSValueSource(), nullptr, branchTest32(Zero, result));
        done.link(this);
        return noResult(node);
    }

    case ClaimGenerator:
    case ReleaseGenerator: {
        JSValueOperand bodyOperand(this, node->child2());
        const GPRReg body = bodyOperand.gpr();
        GPRTemporary scratch(this);
        if (node->op() == ReleaseGenerator) {
            releaseGenerator(*this, base, body, result, scratch.gpr());
            return unblessedBooleanResult(result, node);
        }
        callIfSlow(tryClaimGenerator(*this, base, body, result, scratch.gpr()), operationClaimGenerator, result, base, body);
        return strictInt32Result(result, node);
    }

    case BeginHold: {
        Temporaries<4> scratch(this);
        addSlowPathGenerator(slowPathCall(beginHold(*this, &vm(), base, scratch.gprs), this, operationBeginHold, NoResult, LinkableConstant::globalObject(*this, node), base));
        return noResult(node);
    }

    case EndHold: {
        Temporaries<3> scratch(this);
        callIfSlow(endHold(*this, &vm(), base, scratch.gprs), operationEndHold, NoResult, base);
        return noResult(node);
    }

    case GetThreadLocal: {
        GPRTemporary scratch(this);
        callIfSlow(loadThreadLocal(*this, &vm(), base, result, scratch.gpr()), operationGetThreadLocal, result, base);
        return jsValueResult(result, node);
    }

    case PutThreadLocal: {
        JSValueOperand valueOperand(this, node->child2());
        const GPRReg value = valueOperand.gpr();
        GPRTemporary scratch(this);
        callIfSlow(storeThreadLocal(*this, &vm(), base, value, result, scratch.gpr()), operationPutThreadLocal, NoResult, base, value);
        return noResult(node);
    }

    default:
        DFG_CRASH(m_graph, node, "No form for threads"_s);
    }
}

} // namespace JSC::DFG

IGNORE_WARNINGS_END

#endif // ENABLE(DFG_JIT)
