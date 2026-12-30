/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "SoloMarker.h"

#include "InlineCellVisits.h"
#include "JSCInlines.h"
#include <wtf/text/ParsingUtilities.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

static ALWAYS_INLINE void prefetch(const void* pointer, ptrdiff_t offset = 0)
{
    __builtin_prefetch(std::bit_cast<const void*>(std::bit_cast<uintptr_t>(pointer) + offset));
}

template<typename Word, bool hasCompany>
static ALWAYS_INLINE Word wordAt(const JSCell* cell, size_t offset)
{
    auto* word = std::bit_cast<Word*>(std::bit_cast<uintptr_t>(cell) + offset);
    return hasCompany ? std::bit_cast<Atomic<Word>*>(word)->loadRelaxed() : *word;
}

// Holds what changes all the time. Its address must not escape, or that leaves the registers.
template<bool hasCompany>
class SoloMarker::Appender {
public:
    ALWAYS_INLINE explicit Appender(SoloMarker& marker)
        : m_marker(marker)
        , m_markingVersion(marker.m_visitor.markingVersion())
    {
        load();
    }
    ALWAYS_INLINE ~Appender() { store(); }

    ALWAYS_INLINE void load()
    {
        top = m_marker.m_top;
        m_bytes = m_marker.m_bytesMarkedInVM;
    }
    ALWAYS_INLINE void store()
    {
        m_marker.m_top = top;
        m_marker.m_bytesMarkedInVM = m_bytes;
    }

    static ALWAYS_INLINE bool isCell(uint64_t bits) { return !(bits & JSValue::NotCellMask) && WTF::opaque(bits); }

    // There is room for maxFieldsOfPlan of these after makeRoom().
    ALWAYS_INLINE void markAndPush(JSCell* cell)
    {
        if (cell->isPreciseAllocation()) [[unlikely]] {
            if (!cell->preciseAllocation().isMarked()) [[unlikely]]
                appendOutOfLine(visitor(), cell);
            return;
        }
        mark(cell, [&](size_t size) ALWAYS_INLINE_LAMBDA {
            ASSERT(!cell->isZapped());
            prefetch(cell);
            prefetch(cell, size - 1);
            *top++ = cell;
        });
    }
    ALWAYS_INLINE void makeRoom()
    {
        if (top < m_marker.m_stack.data() + capacity) [[likely]]
            return;
        m_marker.m_top = top;
        m_marker.spill(capacity * 3 / 4);
        top = m_marker.m_top;
    }

    template<typename T, typename Traits>
    ALWAYS_INLINE void append(const WriteBarrierBase<T, Traits>& slot) { appendUnbarriered(slot.get()); }
    ALWAYS_INLINE void appendValues(const WriteBarrierBase<Unknown>* barriers, size_t count)
    {
        m_marker.m_bytesVisited += count * sizeof(*barriers);
        for (auto& barrier : std::span { barriers, count })
            append(barrier);
    }
    ALWAYS_INLINE void appendValuesHidden(const WriteBarrierBase<Unknown>* barriers, size_t count) { appendValues(barriers, count); }
    ALWAYS_INLINE void appendUnbarriered(JSValue value)
    {
        if (!isCell(JSValue::encode(value)))
            return;
        markAndPush(value.asCell());
        makeRoom();
    }
    ALWAYS_INLINE void appendUnbarriered(JSCell* cell)
    {
        if (!cell)
            return;
        markAndPush(cell);
        makeRoom();
    }
    ALWAYS_INLINE void markAuxiliary(const void* base)
    {
        auto* cell = std::bit_cast<HeapCell*>(base);
        if (cell->isPreciseAllocation()) [[unlikely]]
            visitor().markAuxiliary(base);
        else
            mark(cell, [](size_t) { });
    }
    // Making its plan has marked it. If the cell has changed Structure since, that is as if it had after its visit.
    ALWAYS_INLINE void appendStructure(Structure*) { }

    ALWAYS_INLINE void setCurrentCell(JSCell* cell) { m_currentCell = cell; }
    ALWAYS_INLINE void reportExtraMemoryVisited(size_t size)
    {
        SetForScope currentCell { visitor().m_currentCell, m_currentCell };
        visitor().reportExtraMemoryVisited(size);
    }
    ALWAYS_INLINE void didRace(JSCell* cell, const char* reason) { visitor().didRace(cell, reason); }
    ALWAYS_INLINE CollectionScope collectionScope() const { return visitor().collectionScope(); }
    ALWAYS_INLINE HeapVersion markingVersion() const { return m_markingVersion; }
    ALWAYS_INLINE bool mutatorsAreStopped() const { return visitor().mutatorsAreStopped(); }
    ALWAYS_INLINE bool isAnalyzingHeap() const { return false; }

    JSCell** top;

private:
    ALWAYS_INLINE SlotVisitor& visitor() const { return m_marker.m_visitor; }

    static NEVER_INLINE PRESERVE_MOST void appendOutOfLine(SlotVisitor& visitor, JSCell* cell) { visitor.appendHiddenUnbarriered(cell); }
    static NEVER_INLINE PRESERVE_MOST void retire(MarkedBlock& block) { block.noteMarkedSlow(); }

    ALWAYS_INLINE void prepareBlockOf(HeapCell* cell)
    {
        m_marker.m_bytesMarkedInVM = m_bytes;
        m_marker.prepareBlockOf(cell);
        m_bytes = m_marker.m_bytesMarkedInVM;
    }

    ALWAYS_INLINE bool trySetMarkInCompany(HeapCell* cell, MarkedBlock::Header& header)
    {
        // Another marker clears the marks of a block, and then sets its version.
        HeapVersion version;
        Dependency dependency = Dependency::loadAndFence(&header.m_markingVersion, version);
        if (version != m_markingVersion) [[unlikely]] {
            prepareBlockOf(cell);
            WTF::loadLoadFence();
        }
        uintptr_t atom = std::bit_cast<uintptr_t>(cell) / MarkedBlock::atomSize;
        auto* word = std::bit_cast<Atomic<uint64_t>*>(dependency.consume(header.m_marks.storage().data() + atom % MarkedBlock::atomsPerBlock / 64));
        uint64_t marks = word->loadRelaxed();
        if (marks >> atom % 64 & 1)
            return false;
        if (m_marker.m_othersMark) {
            uint64_t bit = 1ull << WTF::opaque(atom) % 64;
            return !(word->exchangeOr<MemoryOrder::Relaxed>(bit) & bit);
        }
        // Mutators only read marks.
        word->storeRelaxed(marks | 1ull << WTF::opaque(atom) % 64);
        return true;
    }

    ALWAYS_INLINE void mark(HeapCell* cell, const auto& didMark)
    {
        MarkedBlock& block = cell->markedBlock();
        MarkedBlock::Header& header = block.header();
        if constexpr (hasCompany) {
            if (!trySetMarkInCompany(cell, header))
                return;
        } else {
            if (header.m_markingVersion != m_markingVersion) [[unlikely]]
                prepareBlockOf(cell);
            uintptr_t atom = std::bit_cast<uintptr_t>(cell) / MarkedBlock::atomSize;
            uint64_t& word = header.m_marks.storage().data()[atom % MarkedBlock::atomsPerBlock / 64];
            if (word >> atom % 64 & 1)
                return;
            word |= 1ull << WTF::opaque(atom) % 64;
        }
        if (header.m_vm != m_marker.m_vm) [[unlikely]]
            prepareBlockOf(cell);
        size_t size = header.m_cellSize;
        m_bytes += size;
        didMark(size);
        if (!++header.m_biasedMarkCount) [[unlikely]]
            retire(block);
    }

    SoloMarker& m_marker;
    const HeapVersion m_markingVersion;
    size_t m_bytes;
    JSCell* m_currentCell { nullptr };
};

SoloMarker::SoloMarker(SlotVisitor& visitor)
    : m_visitor(visitor)
    , m_top(m_stack.data())
{
    for (Plan& plan : m_plans)
        plan.structureID = StructureID::nukedStructureIDBit;
}

SoloMarker::~SoloMarker()
{
    spill(m_top - m_stack.data());
    flushBytes();
    // This can be the stack of the program, where a later scan would find them.
    secureZeroSpan(std::span { m_stack });
    secureZeroSpan(std::span { m_batch });
}

ALWAYS_INLINE bool SoloMarker::isEnabledFor(SlotVisitor& visitor)
{
    if (visitor.m_validatesCellVisits && !Options::verifySoloMarking())
        return false;
    return Options::useSoloMarking() && !visitor.isAnalyzingHeap();
}

bool SoloMarker::canDrain(SlotVisitor& visitor)
{
    // A large table that keeps changing is visited in each round. The faster that goes, the more rounds it takes until the program
    // leaves the table alone for long enough. Few other collections take that many.
    constexpr unsigned maximumRounds = 16;
    // The number can only be read where no other thread conducts.
    return isEnabledFor(visitor) && visitor.collector().marksAlone(visitor) && (threadsEnabled() || visitor.collector().numberOfRounds() <= maximumRounds);
}

void SoloMarker::flushBytes()
{
    if (!m_bytesMarkedInVM)
        return;
    ++m_visitor.m_visitCount;
    m_visitor.noteBytesMarked(m_vm->heap, std::exchange(m_bytesMarkedInVM, 0));
}

NEVER_INLINE void SoloMarker::prepareBlockOf(HeapCell* cell)
{
    MarkedBlock& block = cell->markedBlock();
    block.aboutToMark(m_visitor.markingVersion(), cell);
    if (m_vm == &block.vm())
        return;
    flushBytes();
    m_vm = &block.vm();
}

NEVER_INLINE void SoloMarker::spill(size_t count)
{
    // No cell would be lost without this. One that stays black can be visited twice, and have its extra memory counted twice.
    for (JSCell* cell : std::span { m_stack }.first(count))
        cell->setCellState(CellState::PossiblyGrey);
    for (std::span cells = std::span { m_stack }.first(count); !cells.empty();) {
        m_visitor.collectorMarkStack().append(consume(cells));
        MarkStackArray::Cursor cursor(m_visitor.collectorMarkStack());
        cursor.next = std::ranges::copy(consumeSpan(cells, std::min<size_t>(cells.size(), cursor.end - cursor.next)), cursor.next).out;
    }
    if (count)
        m_top = std::copy(m_stack.data() + count, m_top, m_stack.data());
}

NEVER_INLINE void SoloMarker::makePlan(Plan& plan, JSCell* cell)
{
    // Read once, since a mutator can change it. A plan in the place of another is merely not found again.
    uint32_t structureID = wordAt<uint32_t, true>(cell, JSCell::structureIDOffset());
    Structure* structure = std::bit_cast<StructureID>(structureID).decontaminate().decode();
    m_visitor.appendHiddenUnbarriered(structure);
    plan = { };
    plan.structureID = structureID;
    plan.kind = Plan::Kind::Other;
    // A load of the header would wait for the store of the cell's state.
    plan.offsetOfMore = sizeof(JSCell);

    CellVisitKind kind = structure->cellVisitKind();
    if (kind == CellVisitKind::String)
        plan.kind = Plan::Kind::String;
    else if (kind == CellVisitKind::Array || kind == CellVisitKind::FinalObject)
        plan.kind = Plan::Kind::Butterfly;
#if ENABLE(AOT)
    if (kind != CellVisitKind::CompiledObject)
        return;
    constexpr size_t maxOffset = (maxFieldsOfPlan - 1) * sizeof(uint32_t);
    auto setMore = [&](size_t offset, uint64_t bits) {
        plan.offsetOfMore = roundDownToMultipleOf<8>(offset);
        return offset <= maxOffset && !std::exchange(plan.bitsOfMore, bits << offset % 8 * 8);
    };
    SUPPRESS_MEMORY_UNSAFE_CAST auto& compiled = *static_cast<AOT::CompiledStructure*>(structure);
    if (std::span table = AOT::referenceTableOf(compiled.layout()); !table.empty()) {
        std::span counts = consumeSpan(table, AOT::numberOfInlineReferenceCounts);
        for (uint32_t offset : consumeSpan(table, counts[0] + counts[1])) {
            if (offset > maxOffset || offset % 8)
                return;
            plan.wideFields |= 1ull << offset / 8;
        }
        for (uint32_t offset : consumeSpan(table, counts[2])) {
            if (offset > maxOffset || offset % 4)
                return;
            plan.narrowFields |= 1ull << offset / 4;
        }
        if (!table.empty()) {
            auto slot = AOT::SlotData::decode(table[0]);
            if (!setMore(slot.offset, slot.representation() == AOT::SlotRepresentation::Cell ? UINT64_MAX : UINT32_MAX))
                return;
        }
    }
    if (compiled.hasSpareWord() && !setMore(AOT::offsetOfOrderWord, AOT::orderWordHasExtraProperties))
        return;
    plan.kind = Plan::Kind::Fields;
#endif
}

template<bool hasCompany>
NEVER_INLINE void SoloMarker::visitWithoutPlans(std::span<JSCell*> cells)
{
    Appender<hasCompany> appender(*this);
    m_bytesVisited -= cells.size() * usualCellSize;
    size_t limit = m_bytesVisited + bytesBetweenLooksAtClock;
    for (JSCell* cell : cells) {
        // A batch of large arrays would keep the other markers idle, and the threads stopped.
        // Putting off a second visit while marking alone makes a collection take more rounds, and the heap grow.
        if ((hasCompany || m_visitor.isFirstVisit()) && m_bytesVisited > limit) [[unlikely]] {
            cell->setCellState(CellState::PossiblyGrey);
            (m_visitor.isFirstVisit() ? m_visitor.collectorMarkStack() : m_visitor.mutatorMarkStack()).append(cell);
            continue;
        }
        Structure* structure = cell->structureID().decontaminate().decode();
        CellVisitKind kind = structure->cellVisitKind();
        m_bytesVisited += cell->isPreciseAllocation() ? cell->preciseAllocation().cellSize() : cell->markedBlock().header().m_cellSize;
        if (tryVisitInline<CellVisitPlacement::InLoop>(appender, cell, structure, kind))
            continue;
        size_t before = m_visitor.m_nonCellVisitCount;
        m_visitor.visitChildrenOutOfLoop(cell, kind);
        m_bytesVisited += 8 * usualCellSize + (m_visitor.m_nonCellVisitCount - before) / 8;
    }
}

// Returns false once there is nothing left.
template<bool hasCompany>
NEVER_INLINE bool SoloMarker::drainUntil(MarkStackArray& stack, size_t bytesVisited)
{
    Appender<hasCompany> appender(*this);
    bool mutatorsMayRun = hasCompany && !m_visitor.mutatorsAreStopped();
    while (m_bytesVisited < bytesVisited) {
        size_t size = m_visitor.isFirstVisit() ? std::min<size_t>(appender.top - m_stack.data(), batchSize) : 0;
        appender.top -= size;
        if (size == 1)
            m_batch[0] = *appender.top;
        else
            std::copy_n(appender.top, size, m_batch.data());
        while (size < batchSize && (stack.canRemoveLast() || (!stack.isEmpty() && stack.refill())))
            m_batch[size++] = const_cast<JSCell*>(stack.popAndPrefetch());
        if (!size)
            return false;
        m_bytesVisited += size * usualCellSize;

        if (mutatorsMayRun) {
            // Marks, then states, then loads from the cells: the reverse of a write barrier.
            // Without the second fence a store can be lost, even if the tests pass on x86-64.
            WTF::storeStoreFence();
            for (JSCell* cell : std::span { m_batch.data(), size })
                cell->setCellState(CellState::PossiblyBlack);
            WTF::storeLoadFence();
        }

        // Those with storage of their own come last, when it has arrived.
        JSCell** endOfLater = m_batch.data();
        for (JSCell* cell : std::span { m_batch.data(), size }) {
            uint32_t structureID = wordAt<uint32_t, hasCompany>(cell, JSCell::structureIDOffset());
            Plan& plan = m_plans[structureID / 32 % m_plans.size()];
            if (plan.structureID != structureID) [[unlikely]]
                makePlan(plan, cell);
            if (!mutatorsMayRun)
                cell->setCellState(CellState::PossiblyBlack);

#if ENABLE(AOT)
            if (plan.kind == Plan::Kind::Fields) [[likely]] {
                if (uint64_t more = wordAt<uint64_t, hasCompany>(cell, plan.offsetOfMore) & plan.bitsOfMore) [[unlikely]] {
                    // Usually that word is the narrow reference to an extension.
                    prefetch(MarkedBlockCage::decode(cageBaseOf(cell), static_cast<uint32_t>(more | more >> 32)), AOT::offsetOfEmptyExtensionInCage);
                    *endOfLater++ = cell;
                    continue;
                }
                for (uint64_t fields = plan.wideFields; fields; fields &= fields - 1) {
                    if (uint64_t bits = wordAt<uint64_t, hasCompany>(cell, std::countr_zero(fields) * sizeof(uint64_t)); appender.isCell(bits))
                        appender.markAndPush(std::bit_cast<JSCell*>(bits));
                }
                for (uint64_t fields = plan.narrowFields; fields; fields &= fields - 1) {
                    if (uint32_t index = wordAt<uint32_t, hasCompany>(cell, std::countr_zero(fields) * sizeof(uint32_t)); index >= MarkedBlockCage::minIndex)
                        appender.markAndPush(MarkedBlockCage::decode(cageBaseOf(cell), index));
                }
                appender.makeRoom();
                continue;
            }
#endif
            if (plan.kind == Plan::Kind::String) {
                auto* string = uncheckedDowncast<JSString>(cell);
                if (string->isRope()) {
                    appender.setCurrentCell(cell);
                    JSString::visitFields(string, appender);
                    continue;
                }
                prefetch(string->tryGetValueImpl());
            } else if (plan.kind == Plan::Kind::Butterfly) {
                if (Butterfly* butterfly = asObject(cell)->butterflyWithoutLock()) {
                    prefetch(butterfly, -8);
                    prefetch(butterfly, 40);
                }
            }
            *endOfLater++ = cell;
        }
        if (endOfLater != m_batch.data()) {
            appender.store();
            visitWithoutPlans<hasCompany>({ m_batch.data(), endOfLater });
            appender.load();
        }
    }
    return true;
}

size_t SoloMarker::drain(SlotVisitor& visitor, MarkStackArray& stack, size_t bytes, MonotonicTime timeout)
{
    SoloMarker marker(visitor);
    while (marker.drainUntil<false>(stack, std::min(bytes, marker.m_bytesVisited + bytesBetweenLooksAtClock))) {
        if (marker.m_bytesVisited >= bytes || hasElapsed(timeout))
            break;
    }
    dataLogIf(Options::verifySoloMarking() && Options::logGC(), "solo=", marker.m_bytesVisited, " ");
    return marker.m_bytesVisited;
}

NEVER_INLINE bool SoloMarker::tryDrainInCompany(SlotVisitor& visitor, MarkStackArray& stack, MonotonicTime timeout)
{
    if (!isEnabledFor(visitor))
        return false;
    constexpr size_t bytesBetweenDonations = 8 * KB;
    SoloMarker marker(visitor);
    for (;;) {
        marker.m_othersMark = !visitor.collector().marksAloneBesideMutators(visitor);
        if (!marker.drainUntil<true>(stack, marker.m_bytesVisited + bytesBetweenDonations) || hasElapsed(timeout))
            break;
        // What the mutators keep storing to is best left grey until the new cells are done.
        if (!visitor.isFirstVisit() && !visitor.mutatorsAreStopped())
            break;
        if (Options::numberOfGCMarkers() > 1 && visitor.m_donatesWhileDraining && !visitor.correspondingGlobalStack(stack).size()) {
            marker.spill(marker.m_top - marker.m_stack.data());
            visitor.donateKnownParallel();
        }
    }
    dataLogIf(Options::verifySoloMarking() && Options::logGC(), marker.m_othersMark ? "beside markers=" : "beside mutators=", marker.m_bytesVisited, " ");
    return true;
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
