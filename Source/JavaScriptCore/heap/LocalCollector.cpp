/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "LocalCollector.h"

#include "AOTHeapHooks.h"
#include "AbstractSlotVisitorInlines.h"
#include "BlockDirectoryInlines.h"
#include "CollectingScope.h"
#include "Collector.h"
#include "ConservativeRoots.h"
#include "ErrorInstance.h"
#include "InlineCellVisits.h"
#include "JSArrayBuffer.h"
#include "JSArrayBufferViewInlines.h"
#include "JSCInlines.h"
#include "JSThread.h"
#include "JSWeakMapInlines.h"
#include "JSWeakObjectRef.h"
#include "JSWeakSet.h"
#include "MachineStackMarker.h"
#include "MarkedSpaceInlines.h"
#include "MarkingConstraint.h"
#include "RetainedStrings.h"
#include "SubspaceInlines.h"
#include "SweepingScope.h"
#include "VMGroup.h"
#include "WeakMapImplInlines.h"

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN
// The annotations know of no heap that is stopped while others run.
IGNORE_CLANG_WARNINGS_BEGIN("thread-safety")

namespace JSC {

using SharedBits = MarkedBlock::Handle::SharedBits;

// Marking more than this would keep a global pause waiting.
static constexpr size_t maxOldLocalBytes = 32 * MB;

static thread_local bool s_isCollecting;

bool LocalCollector::isCollectingOnCurrentThread()
{
    return s_isCollecting;
}

static SharedBits& ensureSharedBits(MarkedBlock::Handle& handle)
{
    SharedBits* bits = handle.sharedBits.load();
    if (bits)
        return *bits;
    auto* fresh = static_cast<SharedBits*>(fastZeroedMalloc(sizeof(SharedBits)));
    if (handle.sharedBits.compare_exchange_strong(bits, fresh))
        return *fresh;
    fastFree(fresh);
    return *bits;
}

bool LocalCollector::isShared(const HeapCell* cell)
{
    if (cell->isPreciseAllocation())
        return cell->preciseAllocation().m_isShared;
    MarkedBlock& block = cell->markedBlock();
    SharedBits* bits = block.handle().sharedBits.load();
    return bits && bits->get(block.atomNumber(cell));
}

size_t LocalCollector::indexInFilter(const JSCell* cell)
{
    return std::bit_cast<uintptr_t>(cell) * 0x9e3779b97f4a7c15 >> 48;
}

static void withWeakTable(JSCell* cell, NOESCAPE const auto& functor)
{
    if (cell->type() == JSWeakMapType)
        functor(*uncheckedDowncast<JSWeakMap>(cell));
    else if (cell->type() == JSWeakSetType)
        functor(*uncheckedDowncast<JSWeakSet>(cell));
}

class LocalCollector::Publisher final : public AbstractSlotVisitor {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Publisher);
public:
    explicit Publisher(LocalCollector& owner)
        : AbstractSlotVisitor(owner.m_heap.collector(), "Publisher"_s, owner.m_heap.collector().m_opaqueRoots)
        , m_owner(owner)
    {
        didStartMarking(CollectionScope::Eden, false);
    }

    void appendUnbarriered(JSCell* cell) final
    {
        if (cell && share(cell))
            m_pending.append(cell);
    }

    void visitAgain(const JSCell* cell)
    {
        m_current = cell;
        if (cell->type() == StructureType)
            visitStructure(uncheckedDowncast<Structure>(const_cast<JSCell*>(cell)));
        else
            cell->methodTable()->visitChildren(const_cast<JSCell*>(cell), *this);
        m_current = nullptr;
    }

    // Its visitChildren() takes its lock, drops its table and follows a transition, which can have a local prototype.
    void visitStructure(Structure* structure)
    {
        AbstractSlotVisitor& visitor = *this;
        visitor.appendUnbarriered(structure->structure());
        visitor.append(structure->m_realm);
        visitor.append(structure->m_prototype);
        visitor.append(structure->m_cachedPrototypeChain);
        visitor.append(structure->m_previousOrRareData);
        visitor.append(structure->m_propertyTableUnsafe);
        structure->visitChildrenOfVariant(visitor);
    }

    // Those through which another thread can get a cell.
    void visitWeakEdges(JSCell* cell)
    {
        withWeakTable(cell, [&](auto& table) {
            SharedCellLocker locker { cell };
            table.forEach([&](JSCell* key, JSValue value) {
                m_owner.noteWeakEntry(cell, key, value);
                return std::decay_t<decltype(table)>::IterationState::Continue;
            });
        });
        if (cell->type() == ObjectType && cell->classInfo() == JSWeakObjectRef::info())
            appendUnbarriered(uncheckedDowncast<JSWeakObjectRef>(cell)->m_value.get());
        else if (auto* view = dynamicDowncast<JSArrayBufferView>(cell); view && view->hasArrayBuffer())
            appendUnbarriered(view->possiblySharedBuffer()->m_wrapper.get());
        else if (auto* error = dynamicDowncast<ErrorInstance>(cell); error && error->stackTrace()) {
            for (StackFrame& frame : *error->stackTrace())
                frame.visitAggregate(static_cast<AbstractSlotVisitor&>(*this));
        }
    }

    // False if there is more.
    bool drain(size_t limit = std::numeric_limits<size_t>::max())
    {
        SetForScope isFirstVisit { m_isFirstVisit, true };
        Appender appender(*this);
        bool hasWeakEntries = !m_owner.m_weakEntries.isEmpty();
        for (; limit && !m_pending.isEmpty(); --limit) {
            JSCell* cell = m_pending.takeLast();
            // So that stores into it take the slow path of the barrier. While the marker runs, they all do.
            if (appender.marks())
                cell->setCellState(CellState::PossiblyBlack);
            if (hasWeakEntries)
                mayHaveSharedWeakKey |= m_owner.m_filterOfWeakKeys.get(indexInFilter(cell));
            Structure* structure = cell->structureID().decontaminate().decode();
            hasSharedPrototype |= structure->mayBePrototype();
            if (tryVisitInline<CellVisitPlacement::InLoop>(appender, cell, structure, structure->cellVisitKind())) [[likely]]
                continue;
            visitAgain(cell);
            visitWeakEdges(cell);
        }
        return m_pending.isEmpty();
    }

    void appendAll(std::span<JSCell* const> cells)
    {
        Appender appender(*this);
        for (JSCell* cell : cells)
            appender.appendUnbarriered(cell);
    }

    Vector<JSCell*> takePending() { return std::exchange(m_pending, { }); }

    void appendHiddenUnbarriered(JSCell* cell) final { appendUnbarriered(cell); }
    void markAuxiliary(const void* base) final { share(static_cast<HeapCell*>(const_cast<void*>(base))); }
    bool isPublishing() const final { return true; }
    bool isFirstVisit() const final { return m_isFirstVisit; }
    bool isMarked(const void* cell) const final { return isShared(static_cast<const HeapCell*>(cell)); }
    bool isMarked(MarkedBlock&, HeapCell* cell) const final { return isShared(cell); }
    bool isMarked(PreciseAllocation&, HeapCell* cell) const final { return isShared(cell); }
    bool mutatorsAreStopped() const final { return false; }
    void didRace(const VisitRaceKey& race) final { m_pending.append(race.cell()); }
    void reportExtraMemoryVisited(size_t size) final { m_owner.m_bytesGivenUp += m_isFirstVisit ? size : 0; }
#if ENABLE(RESOURCE_USAGE)
    void reportExternalMemoryVisited(size_t) final { }
#endif
    NO_RETURN_DUE_TO_CRASH void append(const ConservativeRoots&) final { RELEASE_ASSERT_NOT_REACHED(); }
    NO_RETURN_DUE_TO_CRASH void visitAsConstraint(const JSCell*) final { RELEASE_ASSERT_NOT_REACHED(); }
    NO_RETURN_DUE_TO_CRASH void addParallelConstraintTask(RefPtr<SharedTask<void(AbstractSlotVisitor&)>>) final { RELEASE_ASSERT_NOT_REACHED(); }
    NO_RETURN_DUE_TO_CRASH void addParallelConstraintTask(RefPtr<SharedTask<void(SlotVisitor&)>>) final { RELEASE_ASSERT_NOT_REACHED(); }

    bool mayHaveSharedWeakKey { false };
    bool hasSharedPrototype { false };
    bool isVerifying { false };

private:
    // For the inline visits. Only its own VM has a local cell, and so only that writes the bits of its block.
    class Appender {
    public:
        explicit Appender(Publisher& publisher)
            : m_publisher(publisher)
            , m_vm(publisher.m_owner.m_heap.vm())
            , m_markingVersion(m_vm.heap.objectSpace().markingVersion())
            , m_marks(!m_vm.heap.objectSpace().isMarking())
        {
        }

        ~Appender() { m_publisher.didShare(m_bytes, m_newlyMarkedBytes); }

        template<typename T, typename Traits>
        ALWAYS_INLINE void append(const WriteBarrierBase<T, Traits>& slot) { appendUnbarriered(slot.get()); }

        ALWAYS_INLINE void appendValues(const WriteBarrierBase<Unknown>* barriers, size_t count)
        {
            for (size_t i = 0; i < count; ++i)
                append(barriers[i]);
        }

        ALWAYS_INLINE void appendUnbarriered(JSValue value)
        {
            if (value.isCell())
                appendUnbarriered(value.asCell());
        }

        ALWAYS_INLINE void appendUnbarriered(JSCell* cell)
        {
            if (cell && share(cell))
                m_publisher.m_pending.append(cell);
        }

        ALWAYS_INLINE void appendStructure(Structure* structure)
        {
            if (std::exchange(m_lastStructure, structure) != structure)
                appendUnbarriered(structure);
        }

        ALWAYS_INLINE void appendValuesHidden(const WriteBarrierBase<Unknown>* barriers, size_t count) { appendValues(barriers, count); }
        ALWAYS_INLINE void markAuxiliary(const void* base) { share(static_cast<HeapCell*>(const_cast<void*>(base))); }
        void reportExtraMemoryVisited(size_t size) { m_publisher.reportExtraMemoryVisited(size); }
        void didRace(JSCell* cell, const char*) { m_publisher.m_pending.append(cell); }
        void setCurrentCell(const JSCell*) { }
        CollectionScope collectionScope() const { return CollectionScope::Eden; }
        HeapVersion markingVersion() const { return m_markingVersion; }
        bool mutatorsAreStopped() const { return false; }
        bool isAnalyzingHeap() const { return false; }
        bool marks() const { return m_marks; }

    private:
        ALWAYS_INLINE bool share(HeapCell* cell)
        {
            if (cell->isPreciseAllocation()) [[unlikely]]
                return m_publisher.share(cell);
            MarkedBlock& block = cell->markedBlock();
            size_t atom = block.candidateAtomNumber(cell);
            SharedBits* bits = block.handle().sharedBits.load(std::memory_order_acquire);
            if (bits && bits->get(atom))
                return false;
            if (!bits || &block.vm() != &m_vm) [[unlikely]]
                return m_publisher.share(cell);
            size_t size = block.cellSizeInHeader();
            m_bytes += size;
            if (m_marks) {
                block.aboutToMark(m_markingVersion, cell);
                if (!block.header().m_marks.testAndSet(atom)) {
                    block.noteMarked();
                    m_newlyMarkedBytes += size;
                }
            }
            bits->set(atom);
            return true;
        }

        Publisher& m_publisher;
        VM& m_vm;
        const HeapVersion m_markingVersion;
        const bool m_marks;
        Structure* m_lastStructure { nullptr };
        size_t m_bytes { 0 };
        size_t m_newlyMarkedBytes { 0 };
    };

    void didShare(size_t bytes, size_t newlyMarkedBytes)
    {
        m_owner.m_bytesGivenUp += bytes;
        m_owner.m_heap.m_oldGenerationCellBytes += newlyMarkedBytes;
        m_owner.m_oldLocalBytes -= std::min(m_owner.m_oldLocalBytes, bytes - newlyMarkedBytes);
    }

    NEVER_INLINE bool share(HeapCell* cell)
    {
        if (isShared(cell))
            return false;
        if (isVerifying && !m_isFirstVisit) [[unlikely]]
            dataLogLn("Local collection: a shared ", m_current->className(), " has a local ", isJSCellKind(cell->cellKind()) ? static_cast<JSCell*>(cell)->className() : "storage"_s);
        // A cell that the global marker finds marked is not visited. It marks all that survive.
        MarkedSpace& space = m_owner.m_heap.objectSpace();
        bool isNewlyMarked = !space.isMarking() && !Heap::testAndSetMarked(space.markingVersion(), cell);
        if (isNewlyMarked)
            cell->cellContainer().noteMarked();
        didShare(cell->cellSize(), isNewlyMarked ? cell->cellSize() : 0);
        if (cell->isPreciseAllocation())
            cell->preciseAllocation().m_isShared = true;
        else
            ensureSharedBits(cell->markedBlock().handle()).concurrentTestAndSet(cell->markedBlock().atomNumber(cell));
        return true;
    }

    LocalCollector& m_owner;
    Vector<JSCell*> m_pending;
    const JSCell* m_current { nullptr };
    bool m_isFirstVisit { false };
};

LocalCollector::LocalCollector(Heap& heap)
    : m_heap(heap)
    , m_publisher(makeUnique<Publisher>(*this))
    , m_visitor(makeUnique<SlotVisitor>(heap.collector(), "L"_s))
    , m_nurserySize(Options::localNurserySize())
    , m_limitOfOldLocalBytes(m_nurserySize / 2)
{
    m_visitor->setMutatorsAreStopped(true);
}

LocalCollector::~LocalCollector() = default;

void LocalCollector::publish(JSCell* cell)
{
    m_storedCells.append(cell);
    finishPublishing();
}

void LocalCollector::pin(JSCell* cell)
{
    // The caches of the interpreter are not handled.
    if (cell->type() == CodeBlockType)
        m_isLeftToGlobalCollector = true;
    else if (m_heap.localCollector() && !isShared(cell)) {
        m_pinned.append(cell);
        m_bytesGivenUp += cell->cellSize();
    }
}

void willAddWeakEntry(VM& vm, JSCell* table, JSCell* key, JSValue value)
{
    if (auto* collector = vm.heap.localCollector())
        collector->willAddWeakEntry(table, key, value);
}

void LocalCollector::willAddWeakEntry(JSCell* table, JSCell* key, JSValue value)
{
    if (isShared(table))
        noteWeakEntry(table, key, value);
}

void LocalCollector::noteWeakEntry(JSCell* table, JSCell* key, JSValue value)
{
    JSCell* cell = value && value.isCell() ? value.asCell() : nullptr;
    if (isShared(key) || key->heap() != &m_heap) {
        m_storedCells.appendList({ key, cell });
        return;
    }
    m_weakEntries.add(table, Vector<WeakEntry>()).iterator->value.append({ key, cell });
    m_filterOfWeakKeys.set(indexInFilter(key));
}

void LocalCollector::finishPublishing()
{
    Publisher& publisher = *m_publisher;
    do {
        publisher.appendAll(m_storedCells.span());
        m_storedCells.shrink(0);
        publisher.drain();
        if (std::exchange(publisher.mayHaveSharedWeakKey, false)) {
            for (auto& entries : m_weakEntries.values()) {
                entries.removeAllMatching([&](WeakEntry entry) {
                    if (isShared(entry.key))
                        m_storedCells.append(entry.value);
                    return isShared(entry.key);
                });
            }
        }
        // Another thread finds a Structure in a table only if it has its prototype.
        m_pinned.removeAllMatching([&](JSCell* cell) {
            JSValue prototype = cell->type() == StructureType ? uncheckedDowncast<Structure>(cell)->m_prototype.get() : JSValue();
            if (prototype && prototype.isCell() && !isShared(prototype.asCell()))
                return false;
            m_storedCells.append(cell);
            return true;
        }, std::exchange(publisher.hasSharedPrototype, false) ? 0 : m_numberOfExaminedPins);
        m_numberOfExaminedPins = m_pinned.size();
    } while (!m_storedCells.isEmpty());
}

// Returns whether the owner need not be remembered.
bool LocalCollector::didStore(const JSCell* owner, JSCell* value)
{
    if (owner == m_realmWithUnknownStores && !value)
        return !m_heap.objectSpace().isMarking();
    // It is in a frame.
    if (owner->cellState() > CellState::PossiblyGrey)
        return true;
    if (!isShared(owner)) {
        if (owner->heap() == &m_heap)
            return false;
        m_storedCells.append(const_cast<JSCell*>(owner));
    }
    if (!value && owner->type() == GlobalObjectType && !m_realmWithUnknownStores)
        m_realmWithUnknownStores = owner;
    else if (!value || owner->type() == JSWeakMapType || owner->type() == JSWeakSetType)
        m_ownersOfUnknownStores.add(owner);
    else if (!isShared(value))
        m_storedCells.append(value);
    return !m_heap.objectSpace().isMarking();
}

void LocalCollector::publishWhatWasStored()
{
    if (!m_heap.vm().group()->hasThreads())
        return;
    for (const JSCell* owner : std::exchange(m_ownersOfUnknownStores, { }))
        m_publisher->visitAgain(owner);
    finishPublishing();
}

// Stores into these have no barrier.
void LocalCollector::publishRootsOfRealm()
{
    if (m_realmWithUnknownStores)
        m_ownersOfUnknownStores.add(std::exchange(m_realmWithUnknownStores, nullptr));
    AOT::HeapHooks::visitRootsOfHomes(m_heap.vm(), *m_publisher, [&] {
        publishWhatWasStored();
    });
}

void LocalCollector::willStartThread(JSThread* thread)
{
    VM& vm = m_heap.vm();
    AbstractSlotVisitor& publisher = *m_publisher;
    if (!isShared(thread->realm())) {
        vm.smallStrings.visitStrongReferences(publisher);
        vm.visitAggregate(publisher);
    }
    publisher.appendUnbarriered(thread);
    publishRootsOfRealm();
}

// With the stack empty, nearly all that survives belongs to the result. A large one is shared block by block instead of cell by cell.
void LocalCollector::didFinishThread(JSValue result)
{
    constexpr size_t mostCellsToPublishOneByOne = 4096;
    if (result && result.isCell())
        m_publisher->appendUnbarriered(result.asCell());
    if (!canCollect() || m_publisher->drain(mostCellsToPublishOneByOne))
        return publishRootsOfRealm();
    for (JSCell* cell : m_publisher->takePending())
        m_visitor->mutatorMarkStack().append(cell);
    collect(CollectionScope::Eden);
    shareAllMarkedCells();
}

void LocalCollector::shareAllMarkedCells()
{
    m_heap.objectSpace().forEachBlock([&](MarkedBlock::Handle* handle) {
        if (!handle->block().areMarksStale() && !handle->block().marks().isEmpty())
            ensureSharedBits(*handle) = handle->block().marks();
        else
            fastFree(handle->sharedBits.exchange(nullptr));
    });
    for (PreciseAllocation* allocation : m_heap.objectSpace().preciseAllocations())
        allocation->m_isShared = allocation->isMarked();
    m_bytesGivenUp += m_oldLocalBytes;
    forgetLocalCells();
}

void LocalCollector::forgetLocalCells()
{
    m_storedCells.clear();
    m_ownersOfUnknownStores.clear();
    m_realmWithUnknownStores = nullptr;
    m_oldLocalBytes = 0;
    m_limitOfOldLocalBytes = m_nurserySize / 2;
    m_weakEntries.clear();
    m_pinned.clear();
    m_numberOfExaminedPins = 0;
}

bool LocalCollector::canCollect() const
{
    return m_heap.vm().isThreadVM() && !m_isLeftToGlobalCollector && !m_heap.objectSpace().isMarking() && m_heap.vm().hasCompiledCode();
}

size_t LocalCollector::bytesInNursery() const
{
    return m_heap.totalBytesAllocatedThisCycle() - m_startOfNursery;
}

size_t LocalCollector::bytesForGlobalCollector() const
{
    if (!m_heap.vm().isThreadVM())
        return bytesInNursery();
    return m_bytesGivenUp + (canCollect() ? 0 : bytesInNursery());
}

bool LocalCollector::hasWork() const
{
    if (!m_heap.vm().group()->hasThreads())
        return false;
    return !m_storedCells.isEmpty() || !m_ownersOfUnknownStores.isEmpty() || m_numberOfExaminedPins < m_pinned.size() || (bytesInNursery() > m_nurserySize && canCollect());
}

void LocalCollector::doWork()
{
    if (bytesInNursery() <= m_nurserySize || !canCollect())
        return publishWhatWasStored();
    collect(m_oldLocalBytes > m_limitOfOldLocalBytes && m_oldLocalBytes < maxOldLocalBytes ? CollectionScope::Full : CollectionScope::Eden);
}

// Other threads read the marks of shared cells meanwhile, and those stay set.
void LocalCollector::unmarkLocalCells()
{
    MarkedSpace& space = m_heap.objectSpace();
    size_t sharedBytes = 0;
    space.forEachDirectory([&](BlockDirectory& directory) {
        directory.markingNotEmptyBits().forEachSetBit([&](size_t index) {
            MarkedBlock::Handle& handle = *directory.m_blocks[index].first;
            MarkedBlock::Header& header = handle.block().header();
            SharedBits* bits = handle.sharedBits.load();
            if (bits)
                header.m_marks.filter(*bits);
            else {
                header.m_marks.clearAll();
                header.m_markingVersion = MarkedSpace::nullVersion;
                directory.setIsMarkingNotEmpty(index, false);
            }
            size_t count = bits ? bits->count() : 0;
            sharedBytes += count * handle.cellSize();
            header.m_biasedMarkCount = header.m_markCountBias + count;
            directory.setIsMarkingRetired(index, header.m_biasedMarkCount >= 0);
        });
        return IterationStatus::Continue;
    });
    for (PreciseAllocation* allocation : space.preciseAllocations()) {
        if (allocation->m_isShared)
            sharedBytes += allocation->cellSize();
        else
            allocation->flip();
    }
    m_heap.m_oldGenerationCellBytes = sharedBytes;
    m_heap.m_extraMemorySize = 0;
    m_oldLocalBytes = 0;
    m_opaqueRoots.clear();
    m_visitor->useOpaqueRoots(m_opaqueRoots);
}

NEVER_INLINE void LocalCollector::markRoots(CurrentThreadState& state)
{
    VM& vm = m_heap.vm();
    SlotVisitor& visitor = *m_visitor;
    bool isFull = m_heap.m_collectionScope == CollectionScope::Full;

    // Finding these asks which cells are live, so it comes before the marks are cleared.
    m_heap.objectSpace().prepareForConservativeScanOfThisSpace();
    ConservativeRoots roots(m_heap, ConservativeRoots::OnlyThisHeap);
    roots.add(state.registerState, std::bit_cast<uintptr_t*>(state.registerState) + sizeof(RegisterState) / sizeof(uintptr_t), *m_heap.m_jitStubRoutines, *m_heap.m_codeBlocks);
    roots.add(state.stackTop, state.stackOrigin, *m_heap.m_jitStubRoutines, *m_heap.m_codeBlocks);
    Vector<JSCell*> otherRoots;
    for (const JSString* string : m_heap.m_stringsFoundOnStack)
        otherRoots.append(RetainedStrings::formerSubstringBase(m_heap.objectSpace().blocks(), string));
    // Their destructors unlink things that threads share.
    for (IsoSubspace* space : { &m_heap.functionExecutableSpaceAndSet.space, &m_heap.unlinkedFunctionExecutableSpaceAndSet.space, &m_heap.symbolTableSpace, m_heap.m_functionRareDataSpace.get() }) {
        if (space)
            space->forEachLiveCell([&](HeapCell* cell, HeapCell::Kind) { otherRoots.append(static_cast<JSCell*>(cell)); });
    }
    if (isFull)
        unmarkLocalCells();

    visitor.append(roots);
    for (auto* cells : { &otherRoots, &m_pinned }) {
        for (JSCell* cell : *cells)
            visitor.appendUnbarriered(cell);
    }
    MarkStackArray& remembered = *m_heap.m_mutatorMarkStack;
    while (!remembered.isEmpty()) {
        remembered.refill();
        const JSCell* cell = remembered.removeLast();
        if (!isFull && !isShared(cell))
            visitor.mutatorMarkStack().append(cell);
    }

    if (m_coreConstraints.isEmpty()) {
        m_coreConstraints = m_heap.createCoreConstraints();
        for (auto& constraint : m_coreConstraints) {
            if (std::ranges::contains(std::array { "Msr"_s, "Sh"_s, "Ws"_s }, constraint->abbreviatedName()))
                addConstraint(*constraint);
        }
    }
    for (MarkingConstraint* constraint : m_constraints) {
        if (constraint->volatility() != ConstraintVolatility::GreyedByMarking)
            constraint->execute(visitor);
    }
    AOT::HeapHooks::visitRootsOfViews(vm, visitor, true);
}

template<typename CellType>
static void forEachMarkedLocalCell(IsoSubspace* space, NOESCAPE const auto& functor)
{
    if (!space)
        return;
    space->forEachMarkedCell([&](HeapCell* cell, HeapCell::Kind) {
        if (!LocalCollector::isShared(cell))
            functor(static_cast<CellType*>(cell));
    });
}

void LocalCollector::markUntilFixpoint()
{
    SlotVisitor& visitor = *m_visitor;
    ParallelModeEnabler enabler(visitor);
    size_t visitCount;
    do {
        visitor.drainWithoutDonating(MonotonicTime::infinity());
        visitCount = visitor.visitCount();
        for (MarkingConstraint* constraint : m_constraints) {
            if (constraint->volatility() == ConstraintVolatility::GreyedByMarking)
                constraint->execute(visitor);
        }
        AOT::HeapHooks::visitRootsOfViews(m_heap.vm(), visitor, false);
        forEachMarkedLocalCell<JSWeakMap>(m_heap.m_weakMapSpace.get(), [&](JSWeakMap* map) {
            JSWeakMap::visitOutputConstraints(map, visitor);
        });
        for (auto& entries : m_weakEntries.values()) {
            for (auto [key, value] : entries) {
                if (value && m_heap.isMarked(key))
                    visitor.appendUnbarriered(value);
            }
        }
        for (auto& buffer : m_heap.m_arrayBuffersWithDataInHeap)
            visitor.markAuxiliary(buffer->data());
    } while (!visitor.isEmpty() || visitor.visitCount() != visitCount);
}

// MarkedSpace::endMarking() without a new version, which all heaps have in common.
void LocalCollector::finishMarking()
{
    MarkedSpace& space = m_heap.objectSpace();
    space.forEachDirectory([&](BlockDirectory& directory) {
        directory.edenBits().forEachSetBit([&](size_t index) {
            MarkedBlock& block = *directory.m_blocks[index].second;
            if (block.header().m_newlyAllocatedVersion == space.newlyAllocatedVersion())
                block.resetNewlyAllocatedForVersionWrap();
        });
        directory.endMarking();
        return IterationStatus::Continue;
    });
    for (PreciseAllocation* allocation : space.m_preciseAllocations.subspan(space.m_preciseAllocationsOffsetForThisCollection))
        allocation->clearNewlyAllocated();
    space.m_isMarking = false;
    space.snapshotUnswept();
}

void LocalCollector::removeDeadWeakEntries()
{
    m_filterOfWeakKeys.clearAll();
    Vector<JSCell*> deadKeys;
    for (auto& [table, entries] : m_weakEntries) {
        deadKeys.shrink(0);
        entries.removeAllMatching([&](WeakEntry entry) {
            if (m_heap.isMarked(entry.key)) {
                m_filterOfWeakKeys.set(indexInFilter(entry.key));
                return false;
            }
            deadKeys.append(entry.key);
            return true;
        });
        withWeakTable(table, [&](auto& table) { table.removeDeadKeys(deadKeys.span()); });
    }
}

void LocalCollector::collect(CollectionScope scope)
{
    MonotonicTime start = MonotonicTime::now();
    VM& vm = m_heap.vm();
    MarkedSpace& space = m_heap.objectSpace();
    SlotVisitor& visitor = *m_visitor;
    bool isFull = scope == CollectionScope::Full;
    sanitizeStackForVM(vm);
    CollectingScope collectingScope(m_heap);
    SetForScope isCollecting { s_isCollecting, true };
    SetForScope isCollectingLocally { m_heap.m_isCollectingLocally, true };
    publishRootsOfRealm();

    m_heap.m_collectionScope = scope;
    m_heap.m_hasAllocatedSinceLastCollection = true;
    m_heap.m_mutatorExecutionVersion++;
    m_heap.m_numberOfLocalCollections++;
    m_heap.collector().m_numberOfLocalCollections++;
    m_heap.m_worldIsStopped = true;
    space.stopAllocating();
    space.m_preciseAllocationsOffsetForThisCollection = isFull ? 0 : space.m_preciseAllocationsNurseryOffset;
    space.m_edenVersion = MarkedSpace::nextVersion(space.m_edenVersion);
    space.m_isMarking = true;
    vm.beginMarking();
    size_t extraMemoryBefore = isFull ? 0 : m_heap.m_extraMemorySize;
    visitor.willCollectLocally();
    visitor.didStartMarking(scope, space.markingVersion(), false, false);
    VMGroup::withStackOfRunningThread([&](CurrentThreadState& state) {
        markRoots(state);
    });
    markUntilFixpoint();
    visitor.flushBytesMarked();
    visitor.flushExtraMemoryVisited();
    visitor.reset();
    finishMarking();

    removeDeadWeakEntries();
    auto reconcile = [&](auto* cell) { cell->reconcileWeakReferencesAtGCEnd(vm, scope); };
    forEachMarkedLocalCell<JSWeakMap>(m_heap.m_weakMapSpace.get(), reconcile);
    forEachMarkedLocalCell<JSWeakSet>(m_heap.m_weakSetSpace.get(), reconcile);
    forEachMarkedLocalCell<JSWeakObjectRef>(m_heap.m_weakObjectRefSpace.get(), reconcile);
    forEachMarkedLocalCell<ErrorInstance>(m_heap.m_errorInstanceSpace.get(), reconcile);
    forEachMarkedLocalCell<StructureRareData>(&m_heap.structureRareDataSpace, reconcile);
    m_heap.reapWeakHandles();
    m_heap.sweepArrayBuffers();
    AOT::HeapHooks::finalize(vm, scope);
    m_heap.clearStringCachesInGroup();
    vm.reconcileWeakReferencesAtGCEnd();
    if (vm.clientData)
        vm.clientData->reconcileWeakReferencesAtGCEnd(vm, scope);
    space.prepareForAllocation();
    space.m_conservativeScanIsPrepared = false;
    m_heap.m_worldIsStopped = false;
    m_heap.m_collectionScope = std::nullopt;
    {
        SetForScope lastScope { m_heap.m_lastCollectionScope, scope };
        m_heap.sweepAndClearCachesInEpilogue();
        SweepingScope sweepingScope(m_heap);
        m_heap.sweepEagerlyInEpilogue();
        vm.retainedStrings().releaseUnused();
    }

    size_t marked = m_heap.m_bytesMarkedThisCycle.exchange<MemoryOrder::Relaxed>(0);
    m_heap.m_oldGenerationCellBytes += marked;
    size_t survived = marked + (m_heap.m_extraMemorySize - extraMemoryBefore);
    m_oldLocalBytes += survived;
    if (isFull)
        m_limitOfOldLocalBytes = m_oldLocalBytes + std::max(m_oldLocalBytes, m_nurserySize / 2);
    else if (m_oldLocalBytes >= maxOldLocalBytes)
        m_bytesGivenUp += survived;
    else if (survived > bytesInNursery() * 3 / 4) {
        // It is building something.
        m_limitOfOldLocalBytes += survived;
    }
    m_startOfNursery = m_heap.totalBytesAllocatedThisCycle();
    dataLogLnIf(Options::logLocalCollection(), "[Local ", scope, " of thread ", vm.groupMember()->index(), ": ", (MonotonicTime::now() - start).milliseconds(), " ms, survived ", survived / KB, " kb, old ", m_oldLocalBytes / KB, " kb, given up ", m_bytesGivenUp / KB, " kb, pinned ", m_pinned.size(), "]");
}

// Prints the stores that have not been published.
void LocalCollector::verify()
{
    SetForScope isVerifying { m_publisher->isVerifying, true };
    auto check = [&](HeapCell* cell) {
        if (!isJSCellKind(cell->cellKind()))
            return;
        m_publisher->visitAgain(static_cast<JSCell*>(cell));
        m_publisher->drain();
    };
    m_heap.objectSpace().forEachBlock([&](MarkedBlock::Handle* handle) {
        if (SharedBits* bits = handle->sharedBits.load())
            bits->forEachSetBit([&](size_t atom) { check(std::bit_cast<HeapCell*>(&handle->block().atoms()[atom])); });
    });
    for (PreciseAllocation* allocation : m_heap.objectSpace().preciseAllocations()) {
        if (allocation->m_isShared)
            check(allocation->cell());
    }
}

void LocalCollector::willBeginGlobalCollection()
{
    size_t givenUp = 0;
    m_heap.forEachHeapOfGroup([&](Heap& heap) {
        LocalCollector& each = *heap.m_threadLocalCollector;
        if (each.m_realmWithUnknownStores)
            each.m_ownersOfUnknownStores.add(std::exchange(each.m_realmWithUnknownStores, nullptr));
        each.publishWhatWasStored();
        givenUp += heap.vm().isThreadVM() ? each.m_bytesGivenUp : 0;
    });
    if (Options::verifyLocalCollection()) {
        m_heap.forEachHeapOfGroup([](Heap& heap) {
            heap.m_threadLocalCollector->verify();
        });
    }
    // It is all marked, so an eden collection would free none of it.
    if (!m_heap.collector().m_publishedCellsSurvive)
        m_heap.m_shouldDoFullCollection |= givenUp > m_heap.vm().group()->bytesAllowedPerCycle() / 2;
}

void LocalCollector::didFinishGlobalMarking()
{
    m_visitor->useOpaqueRoots(m_heap.collector().m_opaqueRoots);
    if (unsigned collectionsLeft = m_heap.collector().m_collectionsLeftOfSuspension) {
        if (collectionsLeft == 1)
            shareAllMarkedCells();
        return;
    }

    auto isDead = [&](const JSCell* cell) { return cell && !m_heap.isMarked(cell); };
    m_storedCells.removeAllMatching(isDead);
    m_ownersOfUnknownStores.removeIf(isDead);
    if (isDead(m_realmWithUnknownStores))
        m_realmWithUnknownStores = nullptr;
    if (m_pinned.removeAllMatching(isDead))
        m_numberOfExaminedPins = 0;
    m_weakEntries.removeIf([&](auto& pair) {
        // A dead value has been replaced, and the new one has an entry of its own.
        pair.value.removeAllMatching([&](WeakEntry entry) { return isDead(entry.key) || isDead(entry.value); });
        return isDead(pair.key);
    });

    MarkedSpace& space = m_heap.objectSpace();
    bool isFull = m_heap.m_collectionScope == CollectionScope::Full;
    size_t sharedBytesBefore = 0;
    size_t sharedBytes = 0;
    space.forEachDirectory([&](BlockDirectory& directory) {
        auto unshareDeadCells = [&](size_t index) {
            MarkedBlock::Handle& handle = *directory.m_blocks[index].first;
            SharedBits* bits = handle.sharedBits.load();
            if (!bits)
                return;
            sharedBytesBefore += bits->count() * handle.cellSize();
            size_t count = 0;
            if (directory.isMarkingNotEmpty(index)) {
                bits->filter(handle.block().marks());
                count = bits->count();
            }
            sharedBytes += count * handle.cellSize();
            if (!count)
                fastFree(handle.sharedBits.exchange(nullptr));
        };
        if (isFull)
            directory.liveBits().forEachSetBit(unshareDeadCells);
        else
            directory.edenBits().forEachSetBit(unshareDeadCells);
        return IterationStatus::Continue;
    });
    for (PreciseAllocation* allocation : space.preciseAllocations()) {
        sharedBytesBefore += allocation->m_isShared ? allocation->cellSize() : 0;
        allocation->m_isShared &= allocation->isMarked();
        sharedBytes += allocation->m_isShared ? allocation->cellSize() : 0;
    }
    size_t marked = m_heap.m_bytesMarkedThisCycle.loadRelaxed();
    if (isFull) {
        m_oldLocalBytes = marked - std::min(marked, sharedBytes);
        m_limitOfOldLocalBytes = m_oldLocalBytes + std::max(m_oldLocalBytes, m_nurserySize / 2);
    } else
        m_oldLocalBytes += marked;
    m_bytesPublishedInVain = std::min(m_bytesGivenUp, sharedBytesBefore - sharedBytes);
    m_startOfNursery = 0;
    m_bytesGivenUpSinceFullCollection += std::exchange(m_bytesGivenUp, 0);
}

// Publishing a cell costs as much as marking it, and makes it old. That is no loss if it survives. If many do not, the global
// collector is faster alone.
void LocalCollector::suspendOrResume()
{
    Collector& collector = m_heap.collector();
    if (collector.m_collectionsLeftOfSuspension) {
        collector.m_didJustResumeLocalCollection = !--collector.m_collectionsLeftOfSuspension;
        return;
    }
    VMGroup& group = *m_heap.vm().group();
    size_t allocated = group.sumOverHeaps([](Heap& heap) { return heap.totalBytesAllocatedThisCycle(); });
    size_t inVain = group.sumOverHeaps([](Heap& heap) { return heap.m_threadLocalCollector->m_bytesPublishedInVain; });
    if (m_heap.m_collectionScope == CollectionScope::Full) {
        size_t givenUp = group.sumOverHeaps([](Heap& heap) { return std::exchange(heap.m_threadLocalCollector->m_bytesGivenUpSinceFullCollection, 0); });
        collector.m_publishedCellsSurvive = givenUp > group.bytesAllowedPerCycle() / 2 && inVain < givenUp / 8;
    }
    bool didJustResume = std::exchange(collector.m_didJustResumeLocalCollection, false);
    if (inVain <= std::max(allocated / 4, m_nurserySize))
        return;
    collector.m_collectionsLeftOfSuspension = didJustResume ? 64 : 16;
    m_heap.forEachHeapOfGroup([](Heap& heap) {
        heap.m_threadLocalCollector->forgetLocalCells();
    });
    dataLogLnIf(Options::logLocalCollection(), "[Local collection is suspended: ", inVain / KB, " of ", allocated / KB, " kb were published and have died]");
}

} // namespace JSC

IGNORE_CLANG_WARNINGS_END
WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
