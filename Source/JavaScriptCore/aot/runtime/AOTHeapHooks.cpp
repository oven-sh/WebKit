/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTHeapHooks.h"

#if ENABLE(AOT)

#include "AOTSharedTables.h"
#include "AOTCompiledCallee.h"
#include "AOTCompiledFrame.h"
#include "AOTEmptyPages.h"
#include "AOTHeapCacheRegistry.h"
#include "AOTImage.h"
#include "AOTInstance.h"
#include "AOTObject.h"
#include "AOTOwnership.h"
#include "AOTSharingCheck.h"
#include "AOTState.h"
#include "AOTUnwinding.h"
#include "AOTVMState.h"
#include "AbstractSlotVisitorInlines.h"
#include "Collector.h"
#include "DeferGCInlines.h"
#include "FastMarkAppender.h"
#include "HeapInlines.h"
#include "HeapUtil.h"
#include "JSCInlines.h"
#include "JSObject.h"
#include "MarkedBlockCage.h"
#include "Publication.h"
#include "SimpleMarkingConstraint.h"
#include "SlotVisitorInlines.h"
#include "VM.h"
#include "VMGroup.h"
#include <algorithm>
#include <span>
#include <type_traits>

extern "C" void Bun__didFinishFirstCollectionOfCompiledProgram();
#include <wtf/Locker.h>
#include <wtf/StdLibExtras.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/WTFProcess.h>
#include <wtf/text/WTFString.h>

namespace JSC { namespace AOT {

template<RootVolatility volatility, typename Visitor>
static void visitRootsOfCompiledCode(VM& vm, Visitor& visitor)
{
    if (!vm.hasCompiledCode() || !visitor.collector().hasHeap(vm.heap))
        return;
    SetRootMarkReasonScope rootScope(visitor, RootMarkReason::CodeBlocks);
    VMState& state = vm.aotState();
    state.caches->visitRoots(visitor, volatility);

    SetRootMarkReasonScope scopeOfWhatFollowsRealms(visitor, RootMarkReason::Output);
    Locker locker { state.instancesLock };
    for (Instance* instance : state.instances) {
        if (!visitor.isMarked(livenessToken(instance)))
            continue;
        CacheRegistry& caches = *instance->state->caches;
        caches.visitRoots(visitor, volatility);
        if (volatility == RootVolatility::GreyedByMarking && (std::is_same_v<Visitor, AbstractSlotVisitor> || !caches.hasVisitedExecutionRoots()))
            caches.visitRoots(visitor, RootVolatility::GreyedByExecution);
    }
}

WTF::Vector<std::unique_ptr<MarkingConstraint>> createMarkingConstraints(VM& vm)
{
    WTF::Vector<std::unique_ptr<MarkingConstraint>> constraints;
    constraints.append(makeUnique<SimpleMarkingConstraint>(
        "Ao"_s, "Instances of Statically Compiled Code"_s,
        MAKE_MARKING_CONSTRAINT_EXECUTOR_PAIR(([&vm] (auto& visitor) {
            visitRootsOfCompiledCode<RootVolatility::GreyedByMarking>(vm, visitor);
        })),
        ConstraintVolatility::GreyedByMarking,
        ConstraintConcurrency::Concurrent,
        ConstraintParallelism::Sequential));
    constraints.append(makeUnique<SimpleMarkingConstraint>(
        "At"_s, "Static Variables of Compiled Code"_s,
        MAKE_MARKING_CONSTRAINT_EXECUTOR_PAIR(([&vm] (auto& visitor) {
            visitRootsOfCompiledCode<RootVolatility::GreyedByExecution>(vm, visitor);
        })),
        ConstraintVolatility::GreyedByExecution,
        ConstraintConcurrency::Concurrent,
        ConstraintParallelism::Sequential));
    return constraints;
}

void setBarrierThreshold(Instance& instance, unsigned threshold)
{
    static_assert(JSCell::cellStateOffset() == sizeof(uint64_t) - 1 && std::endian::native == std::endian::little);
    instance.barrierThreshold = threshold;
    if (threadsEnabled()) [[unlikely]]
        Ownership::setIsMarking(instance, threshold > sharedThreshold);
    instance.barrierHeaderThreshold = (static_cast<uint64_t>(threshold) + 1) << 8 * JSCell::cellStateOffset();
}

void initializeCollectorWords(VM& vm, Instance& instance)
{
    if (vm.heap.localCollectorEvenIfSuspended() && !(vm.aotState().image->programTables().flags & ProgramTables::publishesEveryStore)) [[unlikely]] {
        dataLogLn("Publication can only be tracked in a program that is compiled with --aot-testing=PublishCells");
        exitProcess(EXIT_FAILURE);
    }
    setBarrierThreshold(instance, vm.heap.barrierThreshold());
    instance.mutatorShouldBeFenced = vm.heap.mutatorShouldBeFenced();
    instance.cellCageBase = vm.heap.cage().base();
    instance.heap.storedCellLog = &vm.heap.storedCellLog();
    instance.heap.mutatorMarkStack = &HeapUtil::mutatorMarkStack(vm.heap);
    instance.heap.barriersExecuted = &HeapUtil::barriersExecuted(vm.heap);
    auto* headSegmentWord = std::bit_cast<MutatorMarkStackLayout::Segment**>(std::bit_cast<uint8_t*>(instance.heap.mutatorMarkStack) + MutatorMarkStackLayout::offsetOfHeadSegment());
    RELEASE_ASSERT(*headSegmentWord == MutatorMarkStackLayout::headSegmentOf(*instance.heap.mutatorMarkStack));
}

namespace HeapHooks {

void zeroCachesBeforeFinalize(VM& vm, CollectionScope scope)
{
    for (Instance* instance : vm.aotState().instances) {
        if (vm.heap.isMarked(livenessToken(instance)))
            instance->state->caches->zeroCachesBeforeFinalize(vm, scope);
    }
}

// What threads share is in the registry of a home. A view has what its thread also changes while the others run.
bool canFinalizeInParallel(VM& vm)
{
    if (!vm.isThreadVM() || !vm.hasCompiledCode() || SharingCheck::ifRunning() || !vm.aotState().realmsWithBorrowedTables.isEmpty())
        return false;
    return std::ranges::all_of(vm.aotState().instances, [&](Instance* instance) {
        return instance->state->isView() && instance->state->home.instance.vm == &vm.rootVM();
    });
}

void finalize(VM& vm, CollectionScope scope)
{
    if (auto* check = SharingCheck::ifRunning()) [[unlikely]]
        check->didMark(vm);
    VMState& state = vm.aotState();
    {
        Locker locker { state.instancesLock };
        state.instances.removeAllMatching([&](Instance* instance) {
            if (vm.heap.isMarked(livenessToken(instance)))
                return false;
            state.instancesToDestroy.append(instance);
            return true;
        });
        state.didChangeInstances();
    }
    state.realmsWithBorrowedTables.removeAllMatching([&](JSGlobalObject* realm) {
        return !vm.heap.isMarked(realm);
    });
    state.lendTablesOfLivingInstances();
    if (state.realmWhoseDatesAreWrittenInPlace && !vm.heap.isMarked(state.realmWhoseDatesAreWrittenInPlace))
        state.realmWhoseDatesAreWrittenInPlace = nullptr;

    state.caches->finalize(vm, scope);
    for (Instance* instance : state.instances)
        instance->state->caches->finalize(vm, scope);
    if (!std::exchange(state.didFinishCollection, true) && !vm.isThreadVM())
        Bun__didFinishFirstCollectionOfCompiledProgram();
}

void didChangeBarrierThreshold(VM& vm, unsigned threshold, bool mutatorShouldBeFenced)
{
    VMState& state = vm.aotState();
    Locker locker { state.instancesLock };
    for (Instance* instance : state.instances) {
        setBarrierThreshold(*instance, threshold);
        instance->mutatorShouldBeFenced = mutatorShouldBeFenced;
    }
}

void willAnalyzeHeap(VM& vm)
{
    DeferGCForAWhile deferGC(vm);
    vm.heap.forEachHeapOfGroup([&](JSC::Heap& heap) {
        VMState& state = heap.vm().aotState();
        state.caches->willAnalyzeHeap(vm);
        for (Instance* instance : state.instances)
            instance->state->caches->willAnalyzeHeap(vm);
    });
}

void willCollectForExhaustedCage(VM& vm)
{
    vm.aotState().returnAddressOfCallThatCollected = returnAddressOfInnermostCompiledCall(vm);
}

void didFindNoRoomWhereCollectionMayRun(VM& vm)
{
    vm.aotState().returnAddressOfCallThatCollected = returnAddressOfInnermostCompiledCall(vm);
}

String compiledCalleeName(JSCell* cell)
{
    return CompiledCallee::isCompiledCallee(cell) ? CompiledCallee::name(asObject(cell)) : String();
}

std::span<const uint32_t> narrowReferenceOffsets(const Structure* structure)
{
    if (!MarkedBlock::isAtomAligned(structure))
        return { };
    if (!structure->isCompiledStructure() || !uncheckedDowncast<CompiledStructure>(structure)->describesObject())
        return { };
    std::span<const uint32_t> table = inlineReferenceTableOf(uncheckedDowncast<CompiledStructure>(structure)->layout());
    if (table.empty())
        return { };
    return table.subspan(numberOfInlineReferenceCounts + table[0] + table[1], table[2]);
}

void visitRootsOfHomes(VM& vm, AbstractSlotVisitor& visitor)
{
    VMState& state = vm.aotState();
    Locker locker { state.instancesLock };
    for (auto volatility : { RootVolatility::GreyedByMarking, RootVolatility::GreyedByExecution }) {
        state.caches->visitRoots(visitor, volatility);
        for (Instance* instance : state.instances)
            instance->state->caches->visitRoots(visitor, volatility);
    }
}

void visitRootsOfViews(VM& vm, SlotVisitor& visitor, bool isFirstVisit)
{
    auto volatility = isFirstVisit ? RootVolatility::GreyedByExecution : RootVolatility::GreyedByMarking;
    vm.aotState().caches->visitRoots(visitor, volatility);
    for (Instance* instance : vm.aotState().instances) {
        instance->state->caches->visitRoots(visitor, volatility);
        if (isFirstVisit)
            instance->globalObject->regExpGlobalData().visitAggregate(visitor);
    }
}

void willWorkOnThisThread(VM& vm)
{
    Image::setCurrentOfThread(vm.aotState().image);
}

void crashOnCellVisitMismatch(VM&, const JSCell* cell)
{
    CRASH_WITH_INFO(std::bit_cast<uintptr_t>(cell));
}

} // namespace HeapHooks

WTF_MAKE_TZONE_ALLOCATED_IMPL(CacheRegistry);

CacheRegistry::CacheRegistry() = default;
CacheRegistry::~CacheRegistry() = default;

static void zeroNonzeroPieces(std::span<uint8_t> bytes)
{
    constexpr size_t pieceSize = 4 * KB;
    while (!bytes.empty()) {
        auto piece = bytes.first(std::min(bytes.size(), pieceSize));
        if (!holdsOnlyZeros(piece))
            zeroSpan(piece);
        bytes = bytes.subspan(piece.size());
    }
}

#if OS(LINUX)
static constexpr bool pageGivenBackStaysAwayWhenRead = true;
#else
static constexpr bool pageGivenBackStaysAwayWhenRead = false;
#endif

namespace {

class PagesToGiveBack {
    WTF_MAKE_NONCOPYABLE(PagesToGiveBack);
public:
    PagesToGiveBack() = default;
    ~PagesToGiveBack() { giveBack(); }

    void add(std::span<uint8_t> page)
    {
        if (!m_pages.empty() && m_pages.data() + m_pages.size() == page.data()) {
            m_pages = { m_pages.data(), m_pages.size() + page.size() };
            return;
        }
        giveBack();
        m_pages = page;
    }

private:
    void giveBack()
    {
        if (!m_pages.empty())
            decommitPagesOfZeros(m_pages.data(), m_pages.size());
    }

    std::span<uint8_t> m_pages;
};

} // anonymous namespace

static void forEachPiece(std::span<uint8_t> bytes, NOESCAPE const Invocable<void(size_t number, std::span<uint8_t> piece, bool isWholePage)> auto& functor)
{
    size_t sizeOfPage = pageSize();
    for (size_t number = 0; !bytes.empty(); ++number) {
        size_t upToNextPage = sizeOfPage - reinterpret_cast<uintptr_t>(bytes.data()) % sizeOfPage;
        auto piece = bytes.first(std::min(bytes.size(), upToNextPage));
        bytes = bytes.subspan(piece.size());
        functor(number, piece, piece.size() == sizeOfPage);
    }
}

static void zeroNonzeroPiecesAndGiveBackWholePages(std::span<uint8_t> bytes)
{
    PagesToGiveBack pages;
    forEachPiece(bytes, [&](size_t, std::span<uint8_t> piece, bool isWholePage) {
        if (holdsOnlyZeros(piece))
            return;
        zeroSpan(piece);
        if (isWholePage)
            pages.add(piece);
    });
}

static void zeroDirtyPiecesAndReleaseIdlePages(std::span<uint8_t> bytes, BitVector& writtenPages)
{
    PagesToGiveBack pages;
    forEachPiece(bytes, [&](size_t number, std::span<uint8_t> piece, bool isWholePage) {
        if (!holdsOnlyZeros(piece)) {
            zeroSpan(piece);
            if (isWholePage)
                writtenPages.quickSet(number);
        } else if (writtenPages.quickGet(number)) {
            writtenPages.quickClear(number);
            pages.add(piece);
        }
    });
}

static void zeroDirtyPieces(std::span<uint8_t> bytes, BitVector& writtenPages)
{
    forEachPiece(bytes, [&](size_t number, std::span<uint8_t> piece, bool isWholePage) {
        // memcmp() has wider vectors than this file is compiled for.
        if (!piece[0] && equalSpans(piece.first(piece.size() - 1), piece.subspan(1)))
            return;
        zeroSpan(piece);
        if (isWholePage)
            writtenPages.set(number);
    });
}

void CacheRegistry::append(Entry&& entry)
{
    Locker locker { m_lock };
    m_entries.append(WTF::move(entry));
}

void CacheRegistry::addStrongRoots(ASCIILiteral name, std::span<JSCell* const> cellsOrNull, RootVolatility volatility)
{
    Entry entry {
        .kind = CacheKind::StrongRoots,
        .volatility = volatility,
        .name = name,
        .owner = const_cast<JSCell**>(cellsOrNull.data()),
        .size = cellsOrNull.size(),
    };
    auto visitCells = [](Entry& entry, auto& visitor) {
        for (JSCell* cell : unsafeMakeSpan(static_cast<JSCell* const*>(entry.owner), entry.size)) {
            if (cell)
                visitor.appendUnbarriered(cell);
        }
    };
    entry.visitWithSlotVisitor = visitCells;
    entry.visitWithAbstractSlotVisitor = visitCells;
    append(WTF::move(entry));
}

void CacheRegistry::addClearedEachCollection(ASCIILiteral name, std::span<uint8_t> zeroedByClear, const uint8_t* mayBeFilled)
{
    Entry entry {
        .kind = CacheKind::ClearedEachCollection,
        .name = name,
        .owner = zeroedByClear.data(),
        .size = zeroedByClear.size(),
        .mayBeFilled = mayBeFilled,
    };
    if (pageGivenBackStaysAwayWhenRead && zeroedByClear.size() >= pageSize())
        entry.writtenPages.ensureSize(zeroedByClear.size() / pageSize() + 2);
    entry.clear = [](Entry& entry) {
        if (entry.mayBeFilled && !*entry.mayBeFilled)
            return;
        auto bytes = unsafeMakeSpan(static_cast<uint8_t*>(entry.owner), entry.size);
        if (pageGivenBackStaysAwayWhenRead && entry.size >= pageSize())
            zeroDirtyPiecesAndReleaseIdlePages(bytes, entry.writtenPages);
        else
            zeroNonzeroPieces(bytes);
    };
    append(WTF::move(entry));
}

void CacheRegistry::addClearedAndGivenBackEachCollection(ASCIILiteral name, std::span<uint8_t> zeroedByClear)
{
    Entry entry {
        .kind = CacheKind::ClearedEachCollection,
        .name = name,
        .owner = zeroedByClear.data(),
        .size = zeroedByClear.size(),
    };
    entry.clear = [](Entry& entry) {
        auto bytes = unsafeMakeSpan(static_cast<uint8_t*>(entry.owner), entry.size);
        if (pageGivenBackStaysAwayWhenRead)
            zeroNonzeroPiecesAndGiveBackWholePages(bytes);
        else
            zeroNonzeroPieces(bytes);
    };
    append(WTF::move(entry));
}

template<typename Visitor>
void CacheRegistry::visitRoots(Visitor& visitor, RootVolatility volatility)
{
    Locker locker { m_lock };
    for (Entry& entry : m_entries) {
        if (entry.kind != CacheKind::StrongRoots || entry.volatility != volatility)
            continue;

        if constexpr (std::is_same_v<Visitor, SlotVisitor>)
            entry.visitWithSlotVisitor(entry, visitor);
        else {
            Publication::willVisitTable(entry.name.characters());
            entry.visitWithAbstractSlotVisitor(entry, visitor);
        }
    }

    if constexpr (std::is_same_v<Visitor, SlotVisitor>) {
        if (volatility == RootVolatility::GreyedByExecution)
            m_hasVisitedExecutionRoots = true;
    }
}

template void CacheRegistry::visitRoots<SlotVisitor>(SlotVisitor&, RootVolatility);
template void CacheRegistry::visitRoots<AbstractSlotVisitor>(AbstractSlotVisitor&, RootVolatility);

// Only its own thread fills the caches of a view. A full collection looks at them all the same, to give their pages back.
static bool cachesOfThreadAreStillClear(VM& vm, CollectionScope scope)
{
    if (!vm.isThreadVM() || scope != CollectionScope::Eden || vm.group()->hasRunSinceLastCollection(vm))
        return false;
    return std::ranges::all_of(vm.aotState().instances, [](Instance* instance) {
        return instance->state->isView();
    });
}

void CacheRegistry::zeroCachesBeforeFinalize(VM& vm, CollectionScope scope)
{
    if (cachesOfThreadAreStillClear(vm, scope))
        return;
    // Giving a page back interrupts every core of the process, and a short eden does not show that the page is idle.
    bool keepsPages = pageGivenBackStaysAwayWhenRead && scope == CollectionScope::Eden && vm.group()->hasThreads();
    // Other threads fill some caches of the root, but not the tables that its own code writes to.
    Instance* instanceThatSlept = keepsPages && !vm.group()->hasRunSinceLastCollection(vm) ? vm.aotState().onlyInstance : nullptr;
    for (Entry& entry : m_entries) {
        if (!entry.isClearedByZeroing())
            continue;
        auto bytes = unsafeMakeSpan(static_cast<uint8_t*>(entry.owner), entry.size);
        if (!keepsPages || entry.size < pageSize())
            entry.clear(entry);
        else if (instanceThatSlept && entry.mayBeFilled == &instanceThatSlept->propertyCaches.hasRunSinceClear)
            ASSERT(holdsOnlyZeros(bytes));
        else if (!entry.mayBeFilled || *entry.mayBeFilled)
            zeroDirtyPieces(bytes, entry.writtenPages);
    }
    m_hasZeroedCaches = true;
}

void CacheRegistry::finalize(VM& vm, CollectionScope scope)
{
    bool isStillClear = cachesOfThreadAreStillClear(vm, scope);
    bool clearsAll = !std::exchange(m_hasZeroedCaches, false) && !isStillClear;
    for (Entry& entry : m_entries) {
        switch (entry.kind) {
        case CacheKind::StrongRoots:
        case CacheKind::Observer:
            break;
        case CacheKind::WeakByKey:
            if (ASSERT_ENABLED)
                Publication::willPruneTable(&vm.heap, entry.name.characters());
            entry.removeDeadEntries(entry, vm, scope);
            if (ASSERT_ENABLED)
                Publication::willPruneTable(nullptr);
            break;
        case CacheKind::ClearedEachCollection:
            if (clearsAll) [[likely]]
                entry.clear(entry);
            else if (!isStillClear && !entry.isClearedByZeroing())
                entry.clear(entry);
            break;
        }
    }

    for (Entry& entry : m_entries) {
        if (entry.kind == CacheKind::Observer)
            entry.didFinishCollection(entry, vm, scope);
    }

    m_hasVisitedExecutionRoots = false;
}

void CacheRegistry::willAnalyzeHeap(VM& vm)
{
    for (Entry& entry : m_entries) {
        if (entry.willAnalyzeHeap)
            entry.willAnalyzeHeap(entry, vm);
    }
}

WTF_MAKE_TZONE_ALLOCATED_IMPL(ImmortalCells);

void ImmortalCells::add(JSCell* cell)
{
    Publication::publish(vmOfCurrentThread(*m_state.instance.vm), cell);
    ASSERT(cell);
    Locker locker { m_state.caches->lock() };
    if (!m_last || m_last->size == Segment::capacity) {
        Segment* segment = static_cast<Segment*>(m_state.instance.vm->aotState().pages->allocate(sizeof(Segment)));
        segment->next = nullptr;
        segment->size = 0;
        (m_last ? m_last->next : m_first) = segment;
        m_last = segment;
    }
    m_last->cells[m_last->size++] = cell;
}

template<typename Functor>
ALWAYS_INLINE void ImmortalCells::forEachSegment(Segment* first, size_t firstInSegment, const Functor& functor)
{
    for (Segment* segment = first; segment; segment = segment->next) {
        if (segment->size > firstInSegment)
            functor(unsafeMakeSpan(segment->cells, segment->size).subspan(firstInSegment));
        firstInSegment = 0;
    }
}

static void visitDeferredSegment(SlotVisitor& visitor, void* segment, size_t begin, size_t end)
{
    appendRoots(visitor, [&](auto& appender) ALWAYS_INLINE_LAMBDA {
        for (JSCell* cell : unsafeMakeSpan(static_cast<JSCell**>(segment), end).subspan(begin))
            appender.appendUnbarriered(cell);
    });
}

template<typename Visitor>
void ImmortalCells::visitRoots(Visitor& visitor)
{
    Segment* first = m_first;
    size_t firstInSegment = 0;
    if constexpr (std::is_same_v<Visitor, SlotVisitor>) {
        JSC::Heap& heap = m_state.instance.vm->heap;
        HeapVersion version = heap.objectSpace().newlyAllocatedVersion();
        bool isFirstVisitInCollection = version != m_lastVisitVersion || visitor.isLocal();
        if (!visitor.isLocal())
            m_lastVisitVersion = version;
        bool visitsEveryCell = isFirstVisitInCollection && heap.collectionScope() != CollectionScope::Eden;
        if (!visitsEveryCell && m_lastVisited) {
            first = m_lastVisited;
            firstInSegment = m_numberVisitedInLastVisited;
        }
        m_lastVisited = m_last;
        m_numberVisitedInLastVisited = m_last ? m_last->size : 0;

        if (visitsEveryCell && visitor.defersRootRegions()) {
            forEachSegment(m_first, 0, [&](std::span<JSCell*> cells) {
                visitor.deferRootRegion({ visitDeferredSegment, cells.data(), 0, cells.size() });
            });
            return;
        }
    }
    appendRoots(visitor, [&](auto& appender) ALWAYS_INLINE_LAMBDA {
        forEachSegment(first, firstInSegment, [&](std::span<JSCell*> cells) ALWAYS_INLINE_LAMBDA {
            for (JSCell* cell : cells)
                appender.appendUnbarriered(cell);
        });
    });
}

template void ImmortalCells::visitRoots(AbstractSlotVisitor&);
template void ImmortalCells::visitRoots(SlotVisitor&);

ImmortalCells::ImmortalCells(State& state)
    : m_state(state)
{
    state.caches->add(CacheKind::StrongRoots, "immortal cells"_s, *this, RootVolatility::GreyedByExecution);
}

ImmortalCells::~ImmortalCells()
{
    PagesOfVM& pages = *m_state.instance.vm->aotState().pages;
    for (Segment* segment = m_first; segment;) {
        Segment* next = segment->next;
        pages.release(segment, sizeof(Segment));
        segment = next;
    }
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
