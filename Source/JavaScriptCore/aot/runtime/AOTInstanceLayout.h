/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTRecordTypes.h"
#include "AOTTarget.h"
#include <algorithm>
#include <limits>
#include <wtf/MathExtras.h>
#include <wtf/StdLibExtras.h>

namespace JSC { namespace AOT {

struct InstanceSizes {
    uint32_t sizeOfStatics;
    uint32_t numberOfStringCells;
    uint32_t numberOfGlobalBindings;
    uint32_t numberOfSiteCaches;
    uint32_t sizeOfMethodTable;
};
static_assert(sizeof(InstanceSizes) == 20 && isImageRecord<InstanceSizes>);

struct InstanceLayout {
    static constexpr size_t granuleBelowInstance = 64 * KB;
    static constexpr size_t granuleAboveInstance = 16 * KB;
    static constexpr unsigned cardShift = 8;
    static constexpr size_t sizeOfStringCell = sizeof(uint32_t);
    static constexpr unsigned stringCellCardShift = 7;
    static constexpr size_t sizeOfGlobalBinding = 24;
    static constexpr size_t sizeOfSiteCache = 16;
    static constexpr size_t sizeOfSiteAnswers = 16;
    static constexpr unsigned sizeOfIndexOfSiteAnswersShift = 1;
    static constexpr size_t sizeOfIndexOfSiteAnswers = 1 << sizeOfIndexOfSiteAnswersShift;
    static constexpr uint16_t nameOfSiteStandsBehind = UINT16_MAX;
    static constexpr uint32_t numbersOfSiteWhoseNameStandsBehind = 3;
#if defined(BUN_HARDENED)
    static constexpr size_t offsetOfWordsWrittenOnce = 16 * KB;
#endif
#if defined(BUN_HARDENED) && CPU(ARM64) && OS(LINUX)
    static constexpr ptrdiff_t offsetOfBoxedCalls = 32 * KB;
#else
    static constexpr ptrdiff_t offsetOfBoxedCalls = -static_cast<ptrdiff_t>(32 * KB);
#endif
    static constexpr size_t bytesReservedForBoxedCalls = 16 * KB;
    static constexpr ptrdiff_t offsetOfKeyedValuePlaces = -static_cast<ptrdiff_t>(80 * KB);
    static constexpr size_t bytesReservedForKeyedValuePlaces = 32 * KB;
    static constexpr size_t bytesReservedForSiteAnswers = sizeof(uint64_t) << (8 * sizeOfIndexOfSiteAnswers);
    static constexpr ptrdiff_t offsetOfSiteAnswers = offsetOfKeyedValuePlaces - static_cast<ptrdiff_t>(bytesReservedForSiteAnswers);
    static constexpr size_t bytesReservedForMissesOfPlaces = size_t { 1 } << 16;
    static constexpr ptrdiff_t offsetOfMissesOfPlaces = offsetOfSiteAnswers - static_cast<ptrdiff_t>(bytesReservedForMissesOfPlaces);
    static constexpr size_t bytesReservedForPrototypeChainFilters = 16 * KB;
    static constexpr ptrdiff_t offsetOfPrototypeChainFilters = offsetOfMissesOfPlaces - static_cast<ptrdiff_t>(bytesReservedForPrototypeChainFilters);
    static constexpr ptrdiff_t offsetOfCopiesWithoutFrame = -static_cast<ptrdiff_t>(48 * KB);
    static constexpr size_t bytesReservedForCopiesWithoutFrame = 16 * KB;

    static constexpr size_t reachAboveInstance = static_cast<size_t>(std::numeric_limits<int32_t>::max());
    static constexpr size_t reachBelowInstance = static_cast<size_t>(std::numeric_limits<int32_t>::max());

    static constexpr size_t bytesReservedForStatics(InstanceSizes sizes) { return roundUpToMultipleOf<granuleBelowInstance>(std::max<size_t>(sizes.sizeOfStatics, 1)); }
};

// What follows from the size of the pages that the runtime is built for.
struct InstancePages {
    constexpr size_t bytesReservedForLoopPollPage() const { return largestPageSize; }
    constexpr size_t bytesReservedForPrefixAndPollPage() const { return 1 * MB + (distanceToPageEdge ? largestPageSize - distanceToPageEdge : 0); }
    constexpr size_t shiftAboveLoopPollPage() const { return largestPageSize - 16 * KB; }
    constexpr size_t offsetOfStringCells() const { return 384 * KB + shiftAboveLoopPollPage(); }
    constexpr size_t offsetOfTablesAboveInstance() const { return 32 * KB + shiftAboveLoopPollPage(); }
    constexpr size_t offsetOfBuiltinCells() const { return 128 * KB + shiftAboveLoopPollPage(); }
    constexpr size_t offsetOfBuiltinValues() const { return 256 * KB + shiftAboveLoopPollPage(); }
    constexpr ptrdiff_t offsetOfLoopPollPage() const { return loopPollPageLiesAboveInstance ? static_cast<ptrdiff_t>(offsetOfTablesAboveInstance() - bytesReservedForLoopPollPage()) : -static_cast<ptrdiff_t>(bytesReservedForPrefixAndPollPage()); }
    constexpr ptrdiff_t offsetOfStatics(InstanceSizes sizes) const { return -static_cast<ptrdiff_t>(bytesReservedForPrefixAndPollPage() + InstanceLayout::bytesReservedForStatics(sizes)); }
    constexpr ptrdiff_t offsetOfCards(InstanceSizes sizes) const { return offsetOfStatics(sizes) - static_cast<ptrdiff_t>(InstanceLayout::bytesReservedForStatics(sizes) >> InstanceLayout::cardShift); }
    constexpr size_t bytesReservedBelowInstance(InstanceSizes sizes) const
    {
        size_t statics = InstanceLayout::bytesReservedForStatics(sizes);
        return bytesReservedForPrefixAndPollPage() + statics + roundUpToMultipleOf<InstanceLayout::granuleBelowInstance>(statics >> InstanceLayout::cardShift);
    }
    constexpr bool holdsBuiltinCells(size_t numberOfKeys) const { return numberOfKeys * sizeof(void*) <= offsetOfBuiltinValues() - offsetOfBuiltinCells(); }
    constexpr size_t offsetOfStringCell(uint32_t number) const { return offsetOfStringCells() + number * InstanceLayout::sizeOfStringCell; }
    constexpr size_t offsetOfGlobalBindings(InstanceSizes sizes) const { return roundUpToMultipleOf<sizeof(uint64_t)>(offsetOfStringCell(sizes.numberOfStringCells)); }
    constexpr size_t endOfGlobalBindings(InstanceSizes sizes) const { return offsetOfGlobalBindings(sizes) + sizes.numberOfGlobalBindings * InstanceLayout::sizeOfGlobalBinding; }
    constexpr bool beginsAtPage(ptrdiff_t offset) const { return !((offset - static_cast<ptrdiff_t>(distanceToPageEdge)) % static_cast<ptrdiff_t>(largestPageSize)); }
    constexpr size_t firstPageAt(size_t offset) const { return roundUpToMultipleOf(largestPageSize, offset - distanceToPageEdge) + distanceToPageEdge; }
    constexpr size_t offsetOfMethodTable(InstanceSizes sizes) const { return firstPageAt(endOfGlobalBindings(sizes)); }
    constexpr size_t bytesReservedForMethodTable(InstanceSizes sizes) const { return roundUpToMultipleOf(largestPageSize, sizes.sizeOfMethodTable); }
    constexpr size_t offsetOfSiteCaches(InstanceSizes sizes) const { return offsetOfMethodTable(sizes) + bytesReservedForMethodTable(sizes); }
    constexpr size_t offsetOfSiteCache(InstanceSizes sizes, uint32_t number) const { return offsetOfSiteCaches(sizes) + number * InstanceLayout::sizeOfSiteCache; }
    constexpr size_t offsetOfIndicesOfSiteAnswers(InstanceSizes sizes) const { return firstPageAt(offsetOfSiteCache(sizes, sizes.numberOfSiteCaches)); }
    constexpr size_t offsetOfIndexOfSiteAnswers(InstanceSizes sizes, uint32_t number) const { return offsetOfIndicesOfSiteAnswers(sizes) + number * InstanceLayout::sizeOfIndexOfSiteAnswers; }
    constexpr size_t bytesReservedFromInstance(InstanceSizes sizes) const { return firstPageAt(offsetOfIndexOfSiteAnswers(sizes, sizes.numberOfSiteCaches)); }
    constexpr bool isAddressable(InstanceSizes sizes) const
    {
        return bytesReservedFromInstance(sizes) <= InstanceLayout::reachAboveInstance && bytesReservedBelowInstance(sizes) <= InstanceLayout::reachBelowInstance;
    }

    size_t largestPageSize;
    size_t distanceToPageEdge;
    bool loopPollPageLiesAboveInstance;
};

inline constexpr InstancePages instancePagesOfThisRuntime {
#if CPU(ARM64) && OS(LINUX)
    .largestPageSize = 64 * KB,
    .distanceToPageEdge = 16 * KB,
#else
    .largestPageSize = 16 * KB,
    .distanceToPageEdge = 0,
#endif
#if CPU(ARM64) && !defined(BUN_HARDENED)
    .loopPollPageLiesAboveInstance = true,
#else
    .loopPollPageLiesAboveInstance = false,
#endif
};

ALWAYS_INLINE InstancePages instancePagesOfTarget()
{
    const TargetRuntime& target = targetRuntime();
    return { target.largestPageSizeOfInstance, target.distanceFromInstanceToPageEdge, target.loopPollPageLiesAboveInstance };
}

static_assert(instancePagesOfThisRuntime.largestPageSize <= InstanceLayout::granuleBelowInstance && !(instancePagesOfThisRuntime.largestPageSize % InstanceLayout::granuleAboveInstance));
static_assert(instancePagesOfThisRuntime.beginsAtPage(-static_cast<ptrdiff_t>(instancePagesOfThisRuntime.bytesReservedForPrefixAndPollPage())) && instancePagesOfThisRuntime.beginsAtPage(instancePagesOfThisRuntime.offsetOfLoopPollPage()));
static_assert(!(instancePagesOfThisRuntime.offsetOfStringCells() % InstanceLayout::granuleAboveInstance));
#if defined(BUN_HARDENED)
static_assert(instancePagesOfThisRuntime.beginsAtPage(InstanceLayout::offsetOfWordsWrittenOnce) && instancePagesOfThisRuntime.beginsAtPage(instancePagesOfThisRuntime.offsetOfTablesAboveInstance()));
static_assert(InstanceLayout::offsetOfBoxedCalls < 0
    ? instancePagesOfThisRuntime.beginsAtPage(InstanceLayout::offsetOfBoxedCalls) && instancePagesOfThisRuntime.beginsAtPage(InstanceLayout::offsetOfBoxedCalls + static_cast<ptrdiff_t>(InstanceLayout::bytesReservedForBoxedCalls))
    : static_cast<size_t>(InstanceLayout::offsetOfBoxedCalls) + InstanceLayout::bytesReservedForBoxedCalls <= instancePagesOfThisRuntime.offsetOfTablesAboveInstance());
#endif
static_assert(!(InstanceLayout::offsetOfBoxedCalls % static_cast<ptrdiff_t>(InstanceLayout::granuleAboveInstance)) && !(InstanceLayout::bytesReservedForBoxedCalls % InstanceLayout::granuleAboveInstance));
static_assert(-static_cast<ptrdiff_t>(instancePagesOfThisRuntime.bytesReservedForPrefixAndPollPage() - instancePagesOfThisRuntime.bytesReservedForLoopPollPage()) <= InstanceLayout::offsetOfBoxedCalls);
static_assert(-static_cast<ptrdiff_t>(instancePagesOfThisRuntime.bytesReservedForPrefixAndPollPage() - instancePagesOfThisRuntime.bytesReservedForLoopPollPage()) <= InstanceLayout::offsetOfKeyedValuePlaces);
static_assert(InstanceLayout::offsetOfKeyedValuePlaces + static_cast<ptrdiff_t>(InstanceLayout::bytesReservedForKeyedValuePlaces) <= InstanceLayout::offsetOfCopiesWithoutFrame);
static_assert(-static_cast<ptrdiff_t>(instancePagesOfThisRuntime.bytesReservedForPrefixAndPollPage() - instancePagesOfThisRuntime.bytesReservedForLoopPollPage()) <= InstanceLayout::offsetOfSiteAnswers && !(InstanceLayout::offsetOfSiteAnswers % static_cast<ptrdiff_t>(InstanceLayout::sizeOfSiteAnswers)));
static_assert(-static_cast<ptrdiff_t>(instancePagesOfThisRuntime.bytesReservedForPrefixAndPollPage() - instancePagesOfThisRuntime.bytesReservedForLoopPollPage()) <= InstanceLayout::offsetOfPrototypeChainFilters);
static_assert(InstanceLayout::offsetOfCopiesWithoutFrame + static_cast<ptrdiff_t>(InstanceLayout::bytesReservedForCopiesWithoutFrame) <= -static_cast<ptrdiff_t>(32 * KB));
static_assert(!(instancePagesOfThisRuntime.offsetOfLoopPollPage() % static_cast<ptrdiff_t>(InstanceLayout::granuleAboveInstance)) && !(instancePagesOfThisRuntime.bytesReservedForLoopPollPage() % InstanceLayout::granuleAboveInstance));
static_assert(instancePagesOfThisRuntime.offsetOfLoopPollPage() < 0 || instancePagesOfThisRuntime.offsetOfLoopPollPage() + instancePagesOfThisRuntime.bytesReservedForLoopPollPage() <= instancePagesOfThisRuntime.offsetOfTablesAboveInstance());
static_assert(instancePagesOfThisRuntime.offsetOfTablesAboveInstance() <= instancePagesOfThisRuntime.offsetOfBuiltinCells());
static_assert(instancePagesOfThisRuntime.offsetOfStringCells() - instancePagesOfThisRuntime.offsetOfBuiltinValues() == instancePagesOfThisRuntime.offsetOfBuiltinValues() - instancePagesOfThisRuntime.offsetOfBuiltinCells());
static_assert(instancePagesOfThisRuntime.offsetOfStringCell(1) <= instancePagesOfThisRuntime.bytesReservedFromInstance({ 0, 1, 0 }) && instancePagesOfThisRuntime.beginsAtPage(static_cast<ptrdiff_t>(instancePagesOfThisRuntime.bytesReservedFromInstance({ 0, 1, 0 }))));
static_assert(instancePagesOfThisRuntime.offsetOfStringCell(1) <= instancePagesOfThisRuntime.offsetOfGlobalBindings({ 0, 1, 1 }) && !(instancePagesOfThisRuntime.offsetOfGlobalBindings({ 0, 1, 1 }) % sizeof(uint64_t)) && !(InstanceLayout::sizeOfGlobalBinding % sizeof(uint64_t)));
static_assert(instancePagesOfThisRuntime.endOfGlobalBindings({ 0, 1, 1 }) <= instancePagesOfThisRuntime.bytesReservedFromInstance({ 0, 1, 1 }) && instancePagesOfThisRuntime.beginsAtPage(static_cast<ptrdiff_t>(instancePagesOfThisRuntime.bytesReservedFromInstance({ 0, 1, 1 }))));
static_assert(!(InstanceLayout::granuleAboveInstance % InstanceLayout::sizeOfSiteCache) && instancePagesOfThisRuntime.endOfGlobalBindings({ 0, 1, 1, 1 }) <= instancePagesOfThisRuntime.offsetOfSiteCaches({ 0, 1, 1, 1 }));
static_assert(instancePagesOfThisRuntime.offsetOfSiteCache({ 0, 1, 1, 1 }, 1) <= instancePagesOfThisRuntime.bytesReservedFromInstance({ 0, 1, 1, 1 }) && instancePagesOfThisRuntime.beginsAtPage(static_cast<ptrdiff_t>(instancePagesOfThisRuntime.bytesReservedFromInstance({ 0, 1, 1, 1 }))));
static_assert(instancePagesOfThisRuntime.beginsAtPage(static_cast<ptrdiff_t>(instancePagesOfThisRuntime.offsetOfMethodTable({ 0, 1, 1, 1, 4 }))) && instancePagesOfThisRuntime.endOfGlobalBindings({ 0, 1, 1, 1, 4 }) <= instancePagesOfThisRuntime.offsetOfMethodTable({ 0, 1, 1, 1, 4 }));
static_assert(instancePagesOfThisRuntime.offsetOfMethodTable({ 0, 1, 1, 1, 4 }) + 4 <= instancePagesOfThisRuntime.offsetOfSiteCaches({ 0, 1, 1, 1, 4 }) && instancePagesOfThisRuntime.beginsAtPage(static_cast<ptrdiff_t>(instancePagesOfThisRuntime.offsetOfSiteCaches({ 0, 1, 1, 1, 4 }))));
static_assert(instancePagesOfThisRuntime.offsetOfSiteCache({ 0, 1, 1, 1, 4 }, 1) <= instancePagesOfThisRuntime.bytesReservedFromInstance({ 0, 1, 1, 1, 4 }) && instancePagesOfThisRuntime.beginsAtPage(static_cast<ptrdiff_t>(instancePagesOfThisRuntime.bytesReservedFromInstance({ 0, 1, 1, 1, 4 }))));
static_assert(instancePagesOfThisRuntime.isAddressable({ 64 * MB, 4 * MB, MB, 4 * MB, 16 * MB }) && !instancePagesOfThisRuntime.isAddressable({ 0, 0, 0, 128 * MB, 0 }) && !instancePagesOfThisRuntime.isAddressable({ UINT32_MAX, 0, 0, 0, 0 }));
static_assert(instancePagesOfThisRuntime.offsetOfCards({ 0, 0, 0 }) < instancePagesOfThisRuntime.offsetOfStatics({ 0, 0, 0 }) && instancePagesOfThisRuntime.offsetOfStatics({ 0, 0, 0 }) < instancePagesOfThisRuntime.offsetOfLoopPollPage(), "The collector reads a word of cards even when the statics are empty, and the loop poll page can be inaccessible.");
static_assert(-instancePagesOfThisRuntime.offsetOfCards({ 1, 0, 0 }) <= static_cast<ptrdiff_t>(instancePagesOfThisRuntime.bytesReservedBelowInstance({ 1, 0, 0 })));
static_assert(instancePagesOfThisRuntime.isAddressable({ 0, 0, 0 }));

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
