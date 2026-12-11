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
#include "VMGroup.h"
#include "WeakMapImplInlines.h"

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN
// The annotations know of no heap that is stopped while others run.
IGNORE_CLANG_WARNINGS_BEGIN("thread-safety")

namespace JSC {

using SharedBits = MarkedBlock::Handle::SharedBits;

// Marking more than this would keep a global pause waiting.
static constexpr size_t maxOldLocalBytes = 32 * MB;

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

ptrdiff_t LocalCollector::offsetOfHandleInBlock()
{
    // m_handle is a reference, and the first member.
    static_assert(OBJECT_OFFSETOF(MarkedBlock::Header, m_vm) == sizeof(void*));
    return MarkedBlock::offsetOfHeader;
}

ptrdiff_t LocalCollector::offsetOfSharedBitsInHandle()
{
    return OBJECT_OFFSETOF(MarkedBlock::Handle, sharedBits);
}

ptrdiff_t LocalCollector::offsetOfIsSharedFromPreciseCell()
{
    return static_cast<ptrdiff_t>(OBJECT_OFFSETOF(PreciseAllocation, m_isShared)) - static_cast<ptrdiff_t>(PreciseAllocation::headerSize());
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
        m_isPublishing = true;
    }

    void appendUnbarriered(JSCell* cell) final
    {
        if (!cell || !(share(cell) || tryShareRestOfScope(cell)))
            return;
        m_pending.append(cell);
        mayHaveSharedWeakKey |= m_owner.m_filterOfWeakKeys.get(indexInFilter(cell));
        hasSharedPrototype |= cell->isObject() && cell->structureID().decontaminate().decode()->mayBePrototype();
    }

    ScanResult visitAgain(const JSCell* cell, bool mayRace)
    {
        SetForScope races { m_mayRace, mayRace };
        SetForScope skips { m_skipsRootsOfThreads, true };
        m_didRace = false;
        cell->methodTable()->visitChildren(const_cast<JSCell*>(cell), *this);
        return { !m_pending.isEmpty(), m_didRace };
    }

    // False if there is more.
    bool drain(size_t limit = std::numeric_limits<size_t>::max())
    {
        SetForScope isFirstVisit { m_isFirstVisit, true };
        for (; limit && !m_pending.isEmpty(); --limit) {
            JSCell* cell = m_pending.takeLast();
            setStateOfSharedCell(cell);
            if (cell->type() == JSFunctionType && tryAppendVariablesOf(uncheckedDowncast<JSFunction>(cell)))
                m_scopeOfScannedClosure = uncheckedDowncast<JSFunction>(cell)->scope();
            cell->methodTable()->visitChildren(cell, *this);
            m_scopeOfScannedClosure = nullptr;
            withWeakTable(cell, [&](auto& table) {
                SharedCellLocker locker { cell };
                table.forEach([&](JSCell* key, JSValue value) {
                    m_owner.noteWeakEntry(cell, key, value);
                    return std::decay_t<decltype(table)>::IterationState::Continue;
                });
            });
            if (cell->type() == ObjectType && cell->classInfo() == JSWeakObjectRef::info())
                appendUnbarriered(uncheckedDowncast<JSWeakObjectRef>(cell)->m_value.get());
        }
        return m_pending.isEmpty();
    }

    Vector<JSCell*> takePending() { return std::exchange(m_pending, { }); }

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
        else if (CellState state = cell->cellState(); !isWithinThreshold(state, sharedThreshold))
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

    bool share(HeapCell* cell)
    {
        if (isShared(cell))
            return false;
        if (Options::verifyPublication()) [[unlikely]]
            Publication::verifyUse(cell);
        // A cell that the global marker finds marked is not visited. It marks all that survive.
        MarkedSpace& space = m_owner.m_heap.objectSpace();
        if (!space.isMarking() && !Heap::testAndSetMarked(space.markingVersion(), cell)) {
            cell->cellContainer().noteMarked();
            m_owner.m_heap.m_oldGenerationCellBytes += cell->cellSize();
        } else
            m_owner.m_oldLocalBytes -= std::min(m_owner.m_oldLocalBytes, cell->cellSize());
        m_owner.m_bytesGivenUp += cell->cellSize();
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
    , m_nurserySize(Options::localNurserySize())
    , m_limitOfOldLocalBytes(m_nurserySize / 2)
{
    m_visitor->setMutatorsAreStopped(true);
}

LocalCollector::~LocalCollector() = default;

void LocalCollector::publish(JSCell* cell)
{
    m_publisher->appendUnbarriered(cell);
    finishPublishing();
}

void LocalCollector::pin(JSCell* cell)
{
    // The caches of the interpreter are not handled.
    if (cell->type() == CodeBlockType)
        m_isLeftToGlobalCollector = true;
    else
        m_pinned.append(cell);
    // Another thread can find it as soon as it is in the table.
    if (m_heap.vm().group() && m_heap.vm().group()->hasThreads())
        finishPublishing();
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
    if (m_isPublishing)
        return;
    SetForScope isPublishing { m_isPublishing, true };
    Publisher& publisher = *m_publisher;
    do {
        for (JSCell* cell : m_storedCells)
            publisher.appendUnbarriered(cell);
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

void LocalCollector::willStartThread(JSThread* thread)
{
    VM& vm = m_heap.vm();
    AbstractSlotVisitor& publisher = *m_publisher;
    if (!vm.isThreadVM() && !std::exchange(m_hasPublishedRoots, true)) {
        SetForScope isPublishing { m_isPublishing, true };
        vm.smallStrings.visitStrongReferences(publisher);
        vm.visitAggregate(publisher);
        if (vm.hasCompiledCode())
            AOT::HeapHooks::visitRootsOfHomes(vm, publisher);
    }
    publish(thread);
}

// With the stack empty, nearly all that survives belongs to the result. A large one is shared block by block instead of cell by cell.
void LocalCollector::didFinishThread(JSValue result)
{
    constexpr size_t mostCellsToPublishOneByOne = 4096;
    if (result && result.isCell())
        m_publisher->appendUnbarriered(result.asCell());
    if (!canCollect() || m_publisher->drain(mostCellsToPublishOneByOne))
        return finishPublishing();
    for (JSCell* cell : m_publisher->takePending())
        m_visitor->mutatorMarkStack().append(cell);
    collect(CollectionScope::Eden);
    shareAllMarkedCells();
}

void LocalCollector::shareAllMarkedCells()
{
    // The collection has left every marked cell black, so none says that it is local, but for those that a finalizer has stored into.
    for (MarkStackArray& remembered = *m_heap.m_mutatorMarkStack; !remembered.isEmpty();) {
        remembered.refill();
        const JSCell* cell = remembered.removeLast();
        cell->setCellState(CellState::PossiblyGrey);
        m_rememberedSharedCells.append(cell);
        publishChildren(cell, true);
    }
    m_heap.objectSpace().forEachBlock([&](MarkedBlock::Handle* handle) {
        if (!handle->block().areMarksStale() && !handle->block().marks().isEmpty())
            ensureSharedBits(*handle).merge(handle->block().marks());
    });
    for (PreciseAllocation* allocation : m_heap.objectSpace().preciseAllocations())
        allocation->m_isShared = allocation->isMarked();
    m_bytesGivenUp += std::exchange(m_oldLocalBytes, 0);
    m_limitOfOldLocalBytes = m_nurserySize / 2;
    m_weakEntries.clear();
    m_pinned.clear();
    m_numberOfExaminedPins = 0;
}

bool LocalCollector::canCollect() const
{
    return Options::useUnsoundLocalCollection() && ownersToScan.isEmpty() && m_heap.vm().isThreadVM() && !m_isLeftToGlobalCollector && !m_heap.objectSpace().isMarking() && m_heap.vm().hasCompiledCode();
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
    return !ownersToScan.isEmpty() || (bytesInNursery() > m_nurserySize && canCollect());
}

void LocalCollector::doWork()
{
    if (bytesInNursery() <= m_nurserySize || !canCollect())
        return scanOwners();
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
}

void LocalCollector::markRoots()
{
    VM& vm = m_heap.vm();
    SlotVisitor& visitor = *m_visitor;
    bool isFull = m_heap.m_collectionScope == CollectionScope::Full;

    // Finding these asks which cells are live, so it comes before the marks are cleared.
    m_heap.objectSpace().prepareForConservativeScanOfThisSpace();
    ConservativeRoots roots(m_heap, ConservativeRoots::OnlyThisHeap);
    vm.group()->forEachStackOfRunningThread(vm, [&](void* begin, void* end) {
        roots.add(begin, end, *m_heap.m_jitStubRoutines, *m_heap.m_codeBlocks);
    });
    // Their destructors unlink things that threads share.
    Vector<JSCell*> cellsOfEngine;
    for (IsoSubspace* space : { &m_heap.functionExecutableSpaceAndSet.space, &m_heap.unlinkedFunctionExecutableSpaceAndSet.space, &m_heap.symbolTableSpace, m_heap.m_functionRareDataSpace.get() }) {
        if (space)
            space->forEachLiveCell([&](HeapCell* cell, HeapCell::Kind) { cellsOfEngine.append(static_cast<JSCell*>(cell)); });
    }
    if (isFull)
        unmarkLocalCells();

    visitor.append(roots);
    for (const JSString* string : m_heap.m_stringsFoundOnStack)
        visitor.appendUnbarriered(RetainedStrings::formerSubstringBase(m_heap, string));
    for (auto* cells : { &cellsOfEngine, &m_pinned }) {
        for (JSCell* cell : *cells)
            visitor.appendUnbarriered(cell);
    }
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
    finishPublishing();

    m_heap.m_collectionScope = scope;
    m_heap.m_hasAllocatedSinceLastCollection = true;
    m_heap.m_mutatorExecutionVersion++;
    m_heap.m_worldIsStopped = true;
    space.stopAllocating();
    space.m_preciseAllocationsOffsetForThisCollection = isFull ? 0 : space.m_preciseAllocationsNurseryOffset;
    space.m_edenVersion = MarkedSpace::nextVersion(space.m_edenVersion);
    space.m_isMarking = true;
    vm.beginMarking();
    size_t extraMemoryBefore = isFull ? 0 : m_heap.m_extraMemorySize;
    visitor.willCollectLocally();
    visitor.didStartMarking(scope, space.markingVersion(), false, false);
    markRoots();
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
    auto isDead = [&](const JSCell* cell) { return cell && !m_heap.isMarked(cell); };
    m_storedCells.removeAllMatching(isDead);
    ownersToScan.removeAllMatching([&](auto& entry) { return isDead(entry.first); });
    m_privateVariables.removeIf([&](auto& entry) { return isDead(entry.key); });
    m_publisher->wordsOfFunctions.clear();
    if (m_pinned.removeAllMatching(isDead))
        m_numberOfExaminedPins = 0;
    m_weakEntries.removeIf([&](auto& pair) {
        // A dead value has been replaced, and the new one has an entry of its own.
        pair.value.removeAllMatching([&](WeakEntry entry) { return isDead(entry.key) || isDead(entry.value); });
        return isDead(pair.key);
    });

    size_t localBytes = 0;
    m_heap.objectSpace().forEachBlock([&](MarkedBlock::Handle* handle) {
        MarkedBlock& block = handle->block();
        size_t count = block.markCount();
        if (SharedBits* bits = handle->sharedBits.load()) {
            bits->filter(block.marks());
            size_t shared = count ? bits->count() : 0;
            count -= shared;
            if (!shared)
                fastFree(handle->sharedBits.exchange(nullptr));
        }
        localBytes += count * handle->cellSize();
    });
    for (PreciseAllocation* allocation : m_heap.objectSpace().preciseAllocations()) {
        allocation->m_isShared &= allocation->isMarked();
        localBytes += allocation->isMarked() && !allocation->m_isShared ? allocation->cellSize() : 0;
    }
    m_oldLocalBytes = localBytes;
    if (m_heap.m_collectionScope == CollectionScope::Full)
        m_limitOfOldLocalBytes = m_oldLocalBytes + std::max(m_oldLocalBytes, m_nurserySize / 2);
    m_startOfNursery = 0;
    m_bytesGivenUp = 0;
}

} // namespace JSC

IGNORE_CLANG_WARNINGS_END
WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
