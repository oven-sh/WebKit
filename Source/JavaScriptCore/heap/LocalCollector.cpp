/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "LocalCollector.h"

#include "AOTHeapHooks.h"
#include "AOTSharingCheck.h"
#include "AbstractSlotVisitorInlines.h"
#include "BlockDirectoryInlines.h"
#include "CollectingScope.h"
#include "Collector.h"
#include "ConservativeRoots.h"
#include "ErrorInstance.h"
#include "GCIncomingRefCountedInlines.h"
#include "GCIncomingRefCountedSetInlines.h"
#include "InlineCellVisits.h"
#include "JSArrayBuffer.h"
#include "JSArrayBufferViewInlines.h"
#include "JSCInlines.h"
#include "JSLexicalEnvironment.h"
#include "JSThread.h"
#include "JSWeakMapInlines.h"
#include "JSWeakObjectRef.h"
#include "JSWeakSet.h"
#include "MachineStackMarker.h"
#include "MarkedSpaceInlines.h"
#include "MarkingConstraint.h"
#include "Publication.h"
#include "RetainedStrings.h"
#include "SubspaceInlines.h"
#include "SweepingScope.h"
#include "ThreadCarrier.h"
#include "VMGroup.h"
#include "WeakMapImplInlines.h"

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN
// The annotations know of no heap that is stopped while others run.
IGNORE_CLANG_WARNINGS_BEGIN("thread-safety")

namespace JSC {

using SharedBits = MarkedBlock::Handle::SharedBits;

// Marking more than this at once would stall the thread, and a global pause with it, for too long.
static constexpr size_t maxOldLocalBytes = 128 * MB;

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

// Something can be published at the end of a collection, before its weak references are pruned.
bool LocalCollector::isKnownToBeDead(const HeapCell* cell) const
{
    MarkedSpace& space = m_heap.objectSpace();
    return m_heap.m_collectionScope && !space.isMarking() && !Heap::isMarked(space.markingVersion(), cell);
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
        functor(*static_cast<JSWeakSet::Base*>(cell));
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
        if (cell && (share(cell) || tryShareRestOfScope(cell)))
            m_pending.append(cell);
    }

    ScanResult visitAgain(const JSCell* cell, bool mayRace)
    {
        SetForScope races { m_mayRace, mayRace };
        SetForScope skips { m_skipsRootsOfThreads, true };
        SetForScope scope { m_scopeOfScannedClosure, cell->type() == JSFunctionType && !Options::runsCompiledImage() ? uncheckedDowncast<JSFunction>(const_cast<JSCell*>(cell))->scopeUnchecked() : nullptr };
        m_didRace = false;
        visitChildren(const_cast<JSCell*>(cell));
        if (!mayRace)
            visitFramesIfError(const_cast<JSCell*>(cell));
        return { !m_pending.isEmpty(), m_didRace };
    }

    void visitChildren(JSCell* cell)
    {
        if (cell->type() == StructureType)
            visitStructure(uncheckedDowncast<Structure>(cell));
        else
            cell->methodTable()->visitChildren(cell, *this);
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
        // A global eden collection keeps that transition alive by visiting this.
        if (m_isFirstVisit && structure->m_transitionTable.trySingleTransition())
            m_owner.m_heap.writeBarrierWithoutPublication(structure);
    }

    void visitBuffer(ArrayBuffer& buffer)
    {
        if (!buffer.isLocal())
            return;
        buffer.setIsLocal(false);
        reportExtraMemoryVisited(buffer.gcSizeEstimateInBytes());
        appendUnbarriered(buffer.m_wrapper.get());
        for (size_t i = 0; i < buffer.numberOfIncomingReferences(); ++i)
            appendUnbarriered(buffer.incomingReferenceAt(i));
        if (buffer.dataIsInHeap() && !buffer.isDetached())
            markAuxiliary(buffer.data());
    }

    // Those through which another thread can get a cell.
    void visitWeakEdges(JSCell* cell)
    {
        withWeakTable(cell, [&](auto& table) {
            for (auto& bucket : table.bucketsInPause()) {
                if (!bucket.isEmpty() && !bucket.isDeleted())
                    m_owner.noteWeakEntry(cell, bucket.key(), bucket.value());
            }
        });
        if (cell->type() == ObjectType && cell->classInfo() == JSWeakObjectRef::info())
            appendUnbarriered(uncheckedDowncast<JSWeakObjectRef>(cell)->m_value.get());
        else if (auto* view = dynamicDowncast<JSArrayBufferView>(cell); view && view->hasArrayBuffer())
            visitBuffer(*view->possiblySharedBuffer());
        else if (auto* wrapper = dynamicDowncast<JSArrayBuffer>(cell))
            visitBuffer(*wrapper->impl());
        else
            visitFramesIfError(cell);
    }

    void visitFramesIfError(JSCell* cell)
    {
        auto* error = dynamicDowncast<ErrorInstance>(cell);
        if (!error)
            return;
        for (Vector<StackFrame>* frames : error->framesThatCanHaveCells()) {
            for (size_t i = 0; frames && i < frames->size(); ++i)
                frames->at(i).visitAggregate(static_cast<AbstractSlotVisitor&>(*this));
        }
    }

    void drain()
    {
        SetForScope isFirstVisit { m_isFirstVisit, true };
        Appender appender(*this);
        bool hasWeakEntries = !m_owner.m_weakEntries.isEmpty();
        // The appender knows nothing of private variables.
        bool visitsInline = Options::runsCompiledImage();
        while (!m_pending.isEmpty()) {
            JSCell* cell = m_pending.takeLast();
            setStateOfSharedCell(cell);
            if (hasWeakEntries)
                mayHaveSharedWeakKey |= m_owner.m_filterOfWeakKeys.get(indexInFilter(cell));
            Structure* structure = cell->structureID().decontaminate().decode();
            hasSharedPrototype |= structure->mayBePrototype();
            if (visitsInline && tryVisitInline<CellVisitPlacement::InLoop>(appender, cell, structure, structure->cellVisitKind())) [[likely]]
                continue;
            if (cell->type() == JSFunctionType && tryAppendVariablesOf(uncheckedDowncast<JSFunction>(cell)))
                m_scopeOfScannedClosure = uncheckedDowncast<JSFunction>(cell)->scope();
            visitChildren(cell);
            m_scopeOfScannedClosure = nullptr;
            visitWeakEdges(cell);
            hasWeakEntries = !m_owner.m_weakEntries.isEmpty();
        }
    }

    void appendAll(std::span<JSCell* const> cells)
    {
        Appender appender(*this);
        for (JSCell* cell : cells) {
            if (m_owner.m_privateVariables.isEmpty())
                appender.appendUnbarriered(cell);
            else
                appendUnbarriered(cell);
        }
    }

    void appendHiddenUnbarriered(JSCell* cell) final { appendUnbarriered(cell); }
    void markAuxiliary(const void* base) final { share(static_cast<HeapCell*>(const_cast<void*>(base))); }
    bool isFirstVisit() const final { return m_isFirstVisit; }
    bool isMarked(const void* cell) const final { return isShared(static_cast<const HeapCell*>(cell)); }
    bool isMarked(MarkedBlock&, HeapCell* cell) const final { return isShared(cell); }
    bool isMarked(PreciseAllocation&, HeapCell* cell) const final { return isShared(cell); }
    // Only this thread can change what it is publishing, and it may have the lock.
    bool mutatorsAreStopped() const final { return !m_mayRace; }
    void didRace(const VisitRaceKey&) final { m_didRace = true; }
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
    HashMap<FunctionExecutable*, HashSet<String>> wordsOfFunctions;

private:
    // Within sharedThreshold, so that stores into it take the slow path of the barrier.
    void setStateOfSharedCell(JSCell* cell)
    {
        if (!m_owner.m_heap.objectSpace().isMarking())
            cell->setCellState(CellState::PossiblyBlack);
        else if (CellState state = cell->cellState(); state == CellState::DefinitelyWhite || !isWithinThreshold(state, sharedThreshold))
            cell->atomicCompareExchangeCellStateStrong(state, CellState::PossiblyGrey);
    }

    // Whatever else than a closure leads to a scope may use all of it.
    ALWAYS_INLINE bool tryShareRestOfScope(JSCell* cell)
    {
        return !m_owner.m_privateVariables.isEmpty() && cell != m_scopeOfScannedClosure && cell->type() == LexicalEnvironmentType && m_owner.m_privateVariables.remove(cell);
    }

    // FIXME: This stands in for the free variables, which the parser does not keep. It is empty if the function may use any.
    const HashSet<String>& wordsOf(FunctionExecutable* executable)
    {
        return wordsOfFunctions.ensure(executable, [&] {
            HashSet<String> words;
            StringView text = executable->source().view();
            if (executable->parseMode() == SourceParseMode::ClassFieldInitializerMode || executable->isClassConstructorFunction() || text.contains("\\u"_s))
                return words;
            words = { "this"_s, "arguments"_s };
            for (unsigned begin = 0, end = 0; begin < text.length(); begin = ++end) {
                while (end < text.length() && isPartOfWord(text[end]))
                    ++end;
                if (end > begin)
                    words.add(text.substring(begin, end - begin).toString());
            }
            if (words.contains("eval"_s))
                words.clear();
            return words;
        }).iterator->value;
    }

    static bool isPartOfWord(char16_t character) { return isASCIIAlphanumeric(character) || character == '_' || character == '$'; }

    // A variable that no published closure names can be used by this thread alone, so it stays private in a scope that is shared.
    bool tryAppendVariablesOf(JSFunction* function)
    {
        if (Options::runsCompiledImage() || function->isHostOrBuiltinFunction() || function->scope()->type() != LexicalEnvironmentType)
            return false;
        auto& words = wordsOf(function->jsExecutable());
        if (words.isEmpty())
            return false;
        Vector<JSValue, 16> values;
        JSScope* scope = function->scope();
        for (; scope->type() == LexicalEnvironmentType; scope = scope->next()) {
            auto* environment = uncheckedDowncast<JSLexicalEnvironment>(scope);
            SymbolTable* table = environment->symbolTable();
            if (share(scope)) {
                setStateOfSharedCell(scope);
                // It is marked, and its private variables are not.
                m_owner.m_heap.writeBarrierWithoutPublication(scope);
                values.appendList({ JSValue(table), JSValue(scope->structure()) });
                BitVector& all = m_owner.m_privateVariables.add(scope, BitVector()).iterator->value;
                for (unsigned index = table->scopeSize(); index--;)
                    all.set(index);
            }
            auto found = m_owner.m_privateVariables.find(scope);
            if (found == m_owner.m_privateVariables.end())
                continue;
            ConcurrentJSLocker locker(table->m_lock);
            // Direct eval adds its variables as properties.
            if (table->usesSloppyEval())
                values.append(scope);
            for (auto entry = table->begin(locker), end = table->end(locker); entry != end; ++entry) {
                if (!entry->value.varOffset().isScope() || !found->value.get(entry->value.scopeOffset().offset()))
                    continue;
                String name = entry->key.get();
                if (!entry->key->isSymbol() && name.containsOnly<isPartOfWord>() && !words.contains(name))
                    continue;
                found->value.clear(entry->value.scopeOffset().offset());
                values.append(environment->variableAt(entry->value.scopeOffset()).get());
            }
        }
        values.append(scope);
        for (JSValue value : values)
            AbstractSlotVisitor::appendUnbarriered(value);
        return true;
    }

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
        NO_RETURN_DUE_TO_CRASH void didRace(JSCell*, const char*) { RELEASE_ASSERT_NOT_REACHED(); }
        void setCurrentCell(const JSCell*) { }
        CollectionScope collectionScope() const { return CollectionScope::Eden; }
        HeapVersion markingVersion() const { return m_markingVersion; }
        bool mutatorsAreStopped() const { return true; }
        bool isAnalyzingHeap() const { return false; }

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
        if (isShared(cell) || m_owner.isKnownToBeDead(cell))
            return false;
        if (Options::verifyPublication()) [[unlikely]]
            Publication::verifyUse(cell);
        // Its own thread is late in publishing it, and may be collecting. The owner is scanned again.
        if (m_mayRace && cell->heap() != &m_owner.m_heap && !m_owner.m_heap.worldIsStopped()) {
            m_didRace = true;
            return false;
        }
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
    const JSCell* m_scopeOfScannedClosure { nullptr };
    bool m_mayRace { false };
    bool m_didRace { false };
    bool m_isFirstVisit { false };
};

LocalCollector::LocalCollector(Heap& heap)
    : m_heap(heap)
    , m_publisher(makeUnique<Publisher>(*this))
    , m_visitor(makeUnique<SlotVisitor>(heap.collector(), "L"_s))
    , m_nurserySize(std::min(Options::localNurserySize(), Options::initialLocalNurserySize()))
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
        // Another thread can find it as soon as it is in the table.
        if (m_heap.vm().group() && m_heap.vm().group()->hasThreads())
            finishPublishing();
    }
}

void willAddWeakEntry(VM& vm, JSCell* table, JSCell* key, JSValue value)
{
    if (auto* collector = vm.heap.localCollector())
        collector->willAddWeakEntry(table, key, value);
}

void LocalCollector::willAddWeakEntry(JSCell* table, JSCell* key, JSValue value)
{
    if (!isShared(table))
        return;
    noteWeakEntry(table, key, value);
    if (!m_storedCells.isEmpty())
        finishPublishing();
}

void LocalCollector::noteWeakEntry(JSCell* table, JSCell* key, JSValue value)
{
    if (isKnownToBeDead(key))
        return;
    JSCell* cell = value && value.isCell() ? value.asCell() : nullptr;
    // The embedder lists the keys of its own kinds of set.
    if (isShared(key) || (table->type() == JSWeakSetType && table->classInfo() != JSWeakSet::info())) {
        m_storedCells.appendList({ key, cell });
        return;
    }
    m_weakEntries.add(table, Vector<WeakEntry>()).iterator->value.append({ key, cell });
    m_filterOfWeakKeys.set(indexInFilter(key));
}

void LocalCollector::finishPublishing()
{
    if (m_isPublishing)
        return;
    SetForScope isPublishing { m_isPublishing, true };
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
    publicationFence();
}

auto LocalCollector::publishChildren(const JSCell* owner, bool mayRace) -> ScanResult
{
    m_isPublishing = true;
    ScanResult result = m_publisher->visitAgain(owner, mayRace);
    m_isPublishing = false;
    finishPublishing();
    return result;
}

// Those whose scan has raced with a change.
void LocalCollector::scanOwners()
{
    ownersToScan.removeAllMatching([&](auto& entry) { return !publishChildren(entry.first, true).didRace; });
}

bool LocalCollector::isPrivateVariable(const JSCell* scope, const void* slot) const
{
    if (!hasPrivateVariables(scope))
        return false;
    auto* variables = uncheckedDowncast<JSLexicalEnvironment>(const_cast<JSCell*>(scope))->variables();
    return m_privateVariables.find(scope)->value.get(static_cast<const WriteBarrierBase<Unknown>*>(slot) - variables);
}

// Most of what a program builds before its first thread is input for the threads. Publishing would visit all of that on one core.
// An eden collection visits only the young cells, which the next one would have had to.
void LocalCollector::shareHeapIfLarge()
{
    constexpr size_t largestHeapToPublish = 4 * MB;
    if (!Options::useUnsoundLocalCollection() || m_heap.objectSpace().capacity() <= largestHeapToPublish || m_heap.isDeferred())
        return;
    m_sharesSurvivors.store(true);
    m_heap.collect(Synchronousness::Sync, CollectionScope::Eden);
    m_sharesSurvivors.store(false);
}

void LocalCollector::shareSurvivorsIfAsked()
{
    if (!m_sharesSurvivors.load() && !Options::shareAllSurvivors())
        return;
    m_heap.forEachHeapOfGroup([](Heap& heap) {
        heap.m_threadLocalCollector->forgetLocalCells();
        heap.m_threadLocalCollector->shareAllMarkedCells();
    });
    dataLogLnIf(Options::logLocalCollection(), "[Local cells that survived are shared]");
}

void LocalCollector::willStartFirstThread(JSGlobalObject* realm)
{
    VM& vm = m_heap.vm();
    AbstractSlotVisitor& publisher = *m_publisher;
    {
        SetForScope isPublishing { m_isPublishing, true };
        vm.smallStrings.visitStrongReferences(publisher);
        vm.visitAggregate(publisher);
        if (vm.hasCompiledCode())
            AOT::HeapHooks::visitRootsOfHomes(vm, publisher);
    }
    publish(realm);
    m_bytesGivenUp = 0;
}

void LocalCollector::addTicket(DeferredWorkTimer::Ticket& ticket)
{
    if (m_heap.vm().isThreadVM())
        m_tickets.append(ticket);
}

// Marking has just ended, so all of them are black or grey.
void LocalCollector::shareAllMarkedCells()
{
    m_heap.objectSpace().forEachBlock([&](MarkedBlock::Handle* handle) {
        if (!handle->block().areMarksStale() && !handle->block().marks().isEmpty())
            ensureSharedBits(*handle) = handle->block().marks();
    });
    for (PreciseAllocation* allocation : m_heap.objectSpace().preciseAllocations())
        allocation->m_isShared = allocation->isMarked();
}

void LocalCollector::forgetLocalCells()
{
    m_storedCells.clear();
    ownersToScan.clear();
    m_privateVariables.clear();
    m_tickets.clear();
    m_threadsWithLocals.clear();
    m_numberOfOldTickets = 0;
    // So compiled code finds nothing to publish.
    m_heap.objectSpace().forEachBlock([](MarkedBlock::Handle* handle) {
        fastFree(handle->sharedBits.exchange(nullptr));
    });
    for (PreciseAllocation* allocation : m_heap.objectSpace().preciseAllocations())
        allocation->m_isShared = false;
    for (ArrayBuffer* buffer : m_heap.m_arrayBuffers.objects())
        buffer->setIsLocal(false);
    m_oldLocalBytes = 0;
    didMarkAllLocalCells();
    m_weakEntries.clear();
    m_pinned.clear();
    m_numberOfExaminedPins = 0;
}

bool LocalCollector::canCollect() const
{
    VM& vm = m_heap.vm();
    if (!Options::useUnsoundLocalCollection() || !vm.isThreadVM() || !vm.hasCompiledCode() || !vm.groupMember()->carrier)
        return false;
    // These have weak references that only a global collection prunes.
    if (m_isLeftToGlobalCollector || m_heap.m_webAssemblyInstanceSpace || AOT::SharingCheck::ifRunning())
        return false;
    return ownersToScan.isEmpty() && !m_heap.objectSpace().isMarking();
}

size_t LocalCollector::bytesInNursery() const
{
    return m_heap.totalBytesAllocatedThisCycle() - m_startOfNursery;
}

size_t LocalCollector::bytesForGlobalCollector() const
{
    return canCollect() ? m_bytesGivenUp : std::min(m_bytesGivenUp, m_startOfNursery) + bytesInNursery();
}

bool LocalCollector::hasWork() const
{
    if (!m_heap.vm().group()->hasThreads())
        return false;
    return !ownersToScan.isEmpty() || (bytesInNursery() > m_nurserySize && canCollect());
}

void LocalCollector::doWork()
{
    if (bytesInNursery() <= m_nurserySize || !canCollect())
        return scanOwners();
    // What one task builds is often dead by the next, so nothing is left to the global collector before a full collection has found it alive.
    bool isLastChance = m_oldLocalBytes + bytesInNursery() >= maxOldLocalBytes && m_localBytesAfterFullCollection < maxOldLocalBytes * 2 / 3;
    collect((isLastChance || m_oldLocalBytes > m_limitOfOldLocalBytes) && m_oldLocalBytes < maxOldLocalBytes ? CollectionScope::Full : CollectionScope::Eden);
}

void LocalCollector::didMarkAllLocalCells()
{
    m_localBytesAfterFullCollection = m_oldLocalBytes;
    m_limitOfOldLocalBytes = m_oldLocalBytes + std::max(m_oldLocalBytes, m_nurserySize / 2);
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
    vm.groupMember()->carrier->scanOtherStacks([&](void* begin, void* end) {
        roots.add(begin, end, *m_heap.m_jitStubRoutines, *m_heap.m_codeBlocks);
    });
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
    m_threadsWithLocals.removeAllMatching([&](JSThread* thread) {
        visitor.appendUnbarriered(thread->localsIfAny());
        return !thread->localsIfAny();
    });
    m_tickets.removeAllMatching([&](auto& weakTicket) {
        RefPtr ticket = weakTicket.get();
        if (!ticket || ticket->isCancelled())
            return true;
        constexpr bool mayBeCancelled = true;
        for (JSCell* cell : ticket->dependencies(mayBeCancelled))
            visitor.appendUnbarriered(cell);
        return false;
    }, isFull ? 0 : m_numberOfOldTickets);
    m_numberOfOldTickets = m_tickets.size();
    MarkStackArray& remembered = *m_heap.m_mutatorMarkStack;
    while (!remembered.isEmpty()) {
        remembered.refill();
        const JSCell* cell = remembered.removeLast();
        if (isShared(cell))
            m_rememberedSharedCells.append(cell);
        else if (!isFull)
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
        m_heap.markDataOfLocalArrayBuffers(visitor);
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

// Returns the size of the local ones that have survived. A local view of a shared buffer stays pending.
size_t LocalCollector::sweepArrayBuffers()
{
    m_heap.m_pendingReferencesToArrayBuffers.removeAllMatching([&](auto reference) {
        auto [cell, buffer] = reference;
        if (!m_heap.isMarked(cell))
            return true;
        if (buffer->isLocal())
            m_heap.m_arrayBuffers.addReference(cell, buffer);
        return buffer->isLocal();
    });
    size_t first = m_heap.m_collectionScope == CollectionScope::Full ? 0 : m_heap.m_arrayBuffers.numberOfOldObjects();
    m_heap.sweepArrayBuffers();
    size_t bytes = 0;
    for (ArrayBuffer* buffer : m_heap.m_arrayBuffers.objects().subspan(first))
        bytes += buffer->isLocal() ? buffer->gcSizeEstimateInBytes() : 0;
    return bytes;
}

// It takes several in a row, because the heap keeps the memory of its largest nursery.
void LocalCollector::growNurseryIfCostly(MonotonicTime startOfCollection)
{
    constexpr double runningTimePerCollectingTime = 25;
    MonotonicTime now = MonotonicTime::now();
    Seconds running = startOfCollection - std::exchange(m_endOfLastCollection, now);
    m_numberOfCostlyCollections = (now - startOfCollection) * runningTimePerCollectingTime > running ? m_numberOfCostlyCollections + 1 : 0;
    if (m_numberOfCostlyCollections < 3)
        return;
    m_numberOfCostlyCollections = 0;
    m_nurserySize = std::min<size_t>(m_nurserySize * 3 / 2, Options::localNurserySize());
}

void LocalCollector::collect(CollectionScope scope)
{
    MonotonicTime start = MonotonicTime::now();
    VM& vm = m_heap.vm();
    MarkedSpace& space = m_heap.objectSpace();
    SlotVisitor& visitor = *m_visitor;
    bool isFull = scope == CollectionScope::Full;
    sanitizeStackForVM(vm);
    vm.groupMember()->carrier->willStop();
    CollectingScope collectingScope(m_heap);
    SetForScope isCollecting { s_isCollecting, true };
    SetForScope isCollectingLocally { m_heap.m_isCollectingLocally, true };
    finishPublishing();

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
    forEachMarkedLocalCell<JSWeakSet::Base>(m_heap.m_weakSetSpace.get(), reconcile);
    forEachMarkedLocalCell<JSWeakObjectRef>(m_heap.m_weakObjectRefSpace.get(), reconcile);
    forEachMarkedLocalCell<ErrorInstance>(m_heap.m_errorInstanceSpace.get(), reconcile);
    forEachMarkedLocalCell<StructureRareData>(&m_heap.structureRareDataSpace, reconcile);
    m_heap.reapWeakHandles();
    size_t bytesOfBuffers = sweepArrayBuffers();
    AOT::HeapHooks::finalize(vm, scope);
    m_heap.clearStringCachesInGroup();
    vm.reconcileWeakReferencesAtGCEnd();
    if (vm.clientData)
        vm.clientData->reconcileWeakReferencesAtGCEnd(vm, scope);
    space.prepareForAllocation();
    vm.groupMember()->carrier->didCollectLocally(scope);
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
    size_t survived = marked + bytesOfBuffers + (m_heap.m_extraMemorySize - extraMemoryBefore);
    m_oldLocalBytes += survived;
    if (isFull)
        didMarkAllLocalCells();
    else if (m_oldLocalBytes >= maxOldLocalBytes)
        m_bytesGivenUp += survived;
    else if (survived > bytesInNursery() * 3 / 4 && m_limitOfOldLocalBytes < maxOldLocalBytes / 8) {
        // It is building something.
        m_limitOfOldLocalBytes += survived;
    }
    m_startOfNursery = m_heap.totalBytesAllocatedThisCycle();
    growNurseryIfCostly(start);
    dataLogLnIf(Options::logLocalCollection(), "[Local ", scope, " of thread ", vm.groupMember()->index(), ": ", (MonotonicTime::now() - start).milliseconds(), " ms, survived ", survived / KB, " kb, old ", m_oldLocalBytes / KB, " kb, given up ", m_bytesGivenUp / KB, " kb, pinned ", m_pinned.size(), "]");
}

void LocalCollector::willBeginGlobalCollection()
{
    size_t givenUp = 0;
    m_heap.forEachHeapOfGroup([&](Heap& heap) {
        heap.m_threadLocalCollector->scanOwners();
        for (const JSCell* cell : std::exchange(heap.m_threadLocalCollector->m_rememberedSharedCells, { }))
            heap.m_mutatorMarkStack->append(cell);
        givenUp += heap.vm().isThreadVM() ? heap.m_threadLocalCollector->m_bytesGivenUp : 0;
    });
    // It is all marked, so an eden collection would free none of it.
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
    m_threadsWithLocals.removeAllMatching(isDead);
    ownersToScan.removeAllMatching([&](auto& entry) { return isDead(entry.first); });
    m_privateVariables.removeIf([&](auto& entry) { return isDead(entry.key); });
    m_publisher->wordsOfFunctions.clear();
    m_tickets.removeAllMatching([](auto& ticket) { return !ticket.get(); });
    m_numberOfOldTickets = m_tickets.size();
    // Before the first thread, each handle of a cell pins it again.
    HashSet<JSCell*> pinned;
    if (m_pinned.removeAllMatching([&](JSCell* cell) { return isDead(cell) || !pinned.add(cell).isNewEntry; }))
        m_numberOfExaminedPins = 0;
    m_weakEntries.removeIf([&](auto& pair) {
        // A dead value has been replaced, and the new one has an entry of its own.
        pair.value.removeAllMatching([&](WeakEntry entry) { return isDead(entry.key) || isDead(entry.value); });
        return isDead(pair.key);
    });

    MarkedSpace& space = m_heap.objectSpace();
    bool isFull = m_heap.m_collectionScope == CollectionScope::Full;
    size_t sharedBytes = 0;
    space.forEachDirectory([&](BlockDirectory& directory) {
        auto unshareDeadCells = [&](size_t index) {
            MarkedBlock::Handle& handle = *directory.m_blocks[index].first;
            SharedBits* bits = handle.sharedBits.load();
            if (!bits)
                return;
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
        allocation->m_isShared &= allocation->isMarked();
        sharedBytes += allocation->m_isShared ? allocation->cellSize() : 0;
    }
    size_t marked = m_heap.m_bytesMarkedThisCycle.loadRelaxed();
    if (isFull) {
        m_oldLocalBytes = marked - std::min(marked, sharedBytes);
        didMarkAllLocalCells();
    } else
        m_oldLocalBytes += marked;
    m_startOfNursery = 0;
    m_bytesGivenUpInLastCycle = std::exchange(m_bytesGivenUp, 0);
}

void LocalCollector::suspendOrResume()
{
    Collector& collector = m_heap.collector();
    if (collector.m_collectionsLeftOfSuspension) {
        collector.m_didJustResumeLocalCollection = !--collector.m_collectionsLeftOfSuspension;
        return;
    }
    VMGroup& group = *m_heap.vm().group();
    if (!group.hasThreads() || !Options::useSuspensionOfLocalCollection() || !Options::useUnsoundLocalCollection())
        return;
    // One cycle of a small heap is too little to go by.
    m_bytesRecentlyAllocatedByGroup += group.sumOverHeaps([](Heap& heap) { return heap.totalBytesAllocatedThisCycle(); });
    m_bytesRecentlyGivenUpByGroup += group.sumOverHeaps([](Heap& heap) { return heap.m_threadLocalCollector->m_bytesGivenUpInLastCycle; });
    bool isWorthIt = m_bytesRecentlyGivenUpByGroup <= m_bytesRecentlyAllocatedByGroup / 8;
    if (!isWorthIt && m_bytesRecentlyGivenUpByGroup <= Options::localNurserySize())
        return;
    size_t allocated = std::exchange(m_bytesRecentlyAllocatedByGroup, 0);
    size_t givenUp = std::exchange(m_bytesRecentlyGivenUpByGroup, 0);
    bool didJustResume = std::exchange(collector.m_didJustResumeLocalCollection, false);
    if (isWorthIt)
        return;
    collector.m_collectionsLeftOfSuspension = didJustResume ? 256 : 16;
    m_heap.forEachHeapOfGroup([](Heap& heap) {
        heap.m_threadLocalCollector->forgetLocalCells();
    });
    dataLogLnIf(Options::logLocalCollection(), "[Local collection is suspended: ", givenUp / KB, " of ", allocated / KB, " kb were given up]");
}

} // namespace JSC

IGNORE_CLANG_WARNINGS_END
WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
