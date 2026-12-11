/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "Publication.h"

#include "AbstractSlotVisitorInlines.h"
#include "BlockDirectoryInlines.h"
#include "CollectorInlines.h"
#include "ConservativeRoots.h"
#include "JSCInlines.h"
#include "JSLexicalEnvironment.h"
#include "JSWeakMap.h"
#include "JSWeakSet.h"
#include "LocalCollector.h"
#include "LoopHolds.h"
#include "MarkedBlockInlines.h"
#include "MarkedSpaceInlines.h"
#include "MarkingConstraintSet.h"
#include "VMGroup.h"
#include <wtf/FilePrintStream.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

constinit CellState g_stateOfNewCells = CellState::DefinitelyWhite;
constinit thread_local bool Publication::hasOwnersToScan;
static constinit thread_local const char* s_nameOfTable;
static constinit thread_local Heap* s_heapOfWeakTable;

static bool isShared(const HeapCell* cell) { return LocalCollector::isShared(cell); }
static bool isInFrame(const JSCell* cell) { return !isWithinThreshold(cell->cellState(), tautologicalThresholdWithLocalStates); }

static ASCIILiteral classOf(const HeapCell* cell)
{
    if (!isJSCellKind(cell->cellKind()))
        return "(storage)"_s;
    return static_cast<const JSCell*>(cell)->structureID().decontaminate().decode()->classInfoForCells()->className;
}

template<typename... Parts>
static NEVER_INLINE void reportViolation(const Parts&... parts)
{
    static Lock lock;
    static NeverDestroyed<HashSet<String>> reported;
    Locker locker { lock };
    StringPrintStream line;
    line.print("PUBLICATION: ", parts..., "\n");
    if (!reported->add(line.toString()).isNewEntry)
        return;
    const char* path = getenv("PUBLICATION_LOG");
    FILE* file = path ? fopen(path, "a") : nullptr;
    FilePrintStream(file ? file : stderr, file ? FilePrintStream::Adopt : FilePrintStream::Borrow).print(line.toString());
    RELEASE_ASSERT(Options::verifyPublication() < 2);
}

// Runs when marking has ended, with all threads stopped.
class PublicationVerifier final : public AbstractSlotVisitor {
public:
    explicit PublicationVerifier(Collector& collector)
        : AbstractSlotVisitor(collector, "Publication"_s, collector.m_opaqueRoots)
    {
        m_ignoreNewOpaqueRoots = true;
        m_skipsRootsOfThreads = true;
    }

    void append(const ConservativeRoots&) final { }
    void appendHiddenUnbarriered(JSCell* cell) final { appendUnbarriered(cell); }
    bool isFirstVisit() const final { return false; }
    bool isMarked(MarkedBlock&, HeapCell* cell) const final { return isMarked(cell); }
    bool isMarked(PreciseAllocation&, HeapCell* cell) const final { return isMarked(cell); }
    void addParallelConstraintTask(RefPtr<SharedTask<void(AbstractSlotVisitor&)>> task) final { task->run(*this); }
    void addParallelConstraintTask(RefPtr<SharedTask<void(SlotVisitor&)>>) final { RELEASE_ASSERT_NOT_REACHED(); }
    void reportExtraMemoryVisited(size_t) final { }
#if ENABLE(RESOURCE_USAGE)
    void reportExternalMemoryVisited(size_t) final { }
#endif
    bool mutatorsAreStopped() const final { return true; }
    void didRace(const VisitRaceKey&) final { }
    void visitAsConstraint(const JSCell*) final { }

    void run()
    {
        size_t bytes[2] { };
        forEachMarkedCell([&](HeapCell* cell) {
            bytes[isShared(cell)] += cell->cellSize();
            if (!isShared(cell) && isJSCellKind(cell->cellKind()))
                m_localCells.add(cell);
        });
        dataLogLnIf(Options::logPublication(), "Marked: ", bytes[0] / KB, " KB local, ", bytes[1] / KB, " KB shared");
        forEachMarkedCell([&](HeapCell* cell) {
            if (isJSCellKind(cell->cellKind()))
                verify(static_cast<JSCell*>(cell));
        });

        m_owner = nullptr;
        SetForScope verifying(m_collector.m_isMarkingForGCVerifier, true);
        for (auto& constraint : m_collector.m_constraintSet->m_set) {
            m_nameOfRoots = constraint->name().data();
            m_heap = constraint->m_heap;
            s_nameOfTable = nullptr;
            // Output constraints are edges of cells.
            if (m_heap && !strstr(m_nameOfRoots, "Output"))
                constraint->executeSynchronously(*this);
        }
    }

    bool isMarked(const void* cell) const final { return Heap::isMarked(static_cast<const HeapCell*>(cell)->heap()->objectSpace().markingVersion(), cell); }
    void markAuxiliary(const void* base) final { verifyEdge(static_cast<const HeapCell*>(base)); }

    void appendUnbarriered(JSCell* cell) final
    {
        // An executable also visits the transitions that its CodeBlock has cached.
        if (cell && !(m_owner && cell->type() == StructureType && m_owner->inherits<ScriptExecutable>()))
            verifyEdge(cell);
    }

private:
    void forEachMarkedCell(const auto& functor)
    {
        m_collector.forEachHeap([&](Heap& heap) {
            heap.objectSpace().forEachBlock([&](MarkedBlock::Handle* block) {
                block->forEachMarkedCell([&](size_t, HeapCell* cell, HeapCell::Kind) {
                    functor(cell);
                    return IterationStatus::Continue;
                });
            });
            for (auto* allocation : heap.objectSpace().preciseAllocations()) {
                if (allocation->isMarked())
                    functor(allocation->cell());
            }
        });
    }

    bool isInSharedTable() const
    {
        if (!s_nameOfTable || m_heap->vm().isThreadVM())
            return false;
        for (const char* ofEachThread : { "Structures ", "coroutine resume state", "key lists", "regexp literals" }) {
            if (!strncmp(s_nameOfTable, ofEachThread, strlen(ofEachThread)))
                return false;
        }
        return true;
    }

    void verifyEdge(const HeapCell* cell)
    {
        if (isShared(cell) || (cell->heap() == m_heap && (m_owner || !isInSharedTable())))
            return;
        m_hasBadEdge = true;
        if (m_owner)
            reportViolation("edge: ", m_heap ? "another thread's " : "shared ", classOf(m_owner), " -> ", classOf(cell));
        else
            reportViolation("root: ", s_nameOfTable ? s_nameOfTable : m_nameOfRoots, " -> ", classOf(cell));
    }

    void verify(JSCell* cell)
    {
        m_owner = cell;
        m_heap = isShared(cell) ? nullptr : cell->heap();
        m_hasBadEdge = false;
        if (!m_heap && !isWithinThreshold(cell->cellState(), sharedThreshold))
            reportViolation("hint: shared ", classOf(cell), " says that it is local");
        // Only its own thread runs it.
        if (cell->type() == CodeBlockType)
            m_heap = cell->heap();
        if (auto* local = cell->heap()->localCollector(); local->hasPrivateVariables(cell)) {
            auto* scope = uncheckedDowncast<JSLexicalEnvironment>(cell);
            verifyEdge(scope->next());
            for (auto& variable : std::span { scope->variables(), scope->symbolTable()->scopeSize() }) {
                if (!local->isPrivateVariable(scope, &variable))
                    AbstractSlotVisitor::append(variable);
            }
            m_heap = cell->heap();
        }
        cell->methodTable()->visitChildren(cell, *this);
        if (cell->type() == JSWeakMapType) {
            for (auto& bucket : uncheckedDowncast<JSWeakMap>(cell)->bucketsInPause()) {
                if (bucket.isEmpty() || bucket.isDeleted() || !isMarked(bucket.key()) || !bucket.value().isCell())
                    continue;
                SetForScope heapOfKey(m_heap, m_heap || isShared(bucket.key()) ? m_heap : bucket.key()->heap());
                verifyEdge(bucket.value().asCell());
            }
        } else if (cell->type() != JSWeakSetType && !m_heap && !m_hasBadEdge && Options::verifyPublication() < 2)
            lookForUnvisitedReferences(cell);
    }

    // The publisher and the checks above both trust visitChildren(). This does not, but stale words make it only a lead.
    void lookForUnvisitedReferences(JSCell* cell)
    {
        size_t size = std::min<size_t>(cell->classInfo()->staticClassSize, cell->cellSize());
        for (size_t index = 1; index < size / sizeof(void*); ++index) {
            auto* word = std::bit_cast<JSCell**>(cell)[index];
            if (m_localCells.isValidValue(word) && m_localCells.contains(word))
                reportViolation("word: shared ", classOf(cell), " + ", index * sizeof(void*));
        }
    }

    JSCell* m_owner { nullptr };
    Heap* m_heap { nullptr }; // Whose local cells may be referred to.
    const char* m_nameOfRoots { nullptr };
    bool m_hasBadEdge { false };
    HashSet<const HeapCell*> m_localCells;
};

namespace Publication {

// LocalCollector::willAddWeakEntry() has seen to those.
static bool isInWeakTable(const JSCell* owner, const void* slot)
{
    auto contains = [&](auto buckets) { return std::bit_cast<uintptr_t>(slot) - std::bit_cast<uintptr_t>(buckets.data()) < buckets.size_bytes(); };
    if (owner->type() == JSWeakMapType)
        return contains(uncheckedDowncast<JSWeakMap>(owner)->bucketsInPause());
    return owner->type() == JSWeakSetType && contains(static_cast<const JSWeakSet::Base*>(owner)->bucketsInPause());
}

static bool publishesWhatItHolds(const JSCell* owner)
{
    if (!isWithinThreshold(owner->cellState(), sharedThreshold))
        return false;
    if (Options::verifyPublication()) [[unlikely]]
        verifyUse(owner);
    return isShared(owner) && owner->type() != CodeBlockType;
}

void willStoreSlow(VM& vm, const JSCell* owner, JSCell* value, const void* slot)
{
    LocalCollector* local = vm.heap.localCollector();
    // The start of the first thread publishes the roots. A CodeBlock leads to the copies of other threads.
    if (!local || !(owner ? publishesWhatItHolds(owner) || (owner->type() == CodeBlockType && !value->isObject() && isShared(owner)) : vm.group()->hasThreads()))
        return;
    if (isInFrame(value) || (isShared(value) && !local->hasPrivateVariables(value)))
        return;
    if (slot && (isInWeakTable(owner, slot) || local->isPrivateVariable(owner, slot)))
        return;
    if (unsigned period = Options::skipEveryNthPublication()) [[unlikely]] {
        static std::atomic<unsigned> count;
        if (value->isObject() && vm.isThreadVM() && !(++count % period))
            return;
    }
    local->publish(value);
}

void willStoreAllSlow(VM& vm, const JSCell* owner, std::span<const EncodedJSValue> values)
{
    if (!publishesWhatItHolds(owner))
        return;
    for (EncodedJSValue value : values)
        willStore(vm, owner, JSValue::decode(value));
}

bool isAskedFor()
{
    return threadsEnabled() && Options::useGC() && (Options::trackPublication() || Options::verifyPublication() || (Options::useUnsoundLocalCollection() && Options::runsCompiledImage()));
}

// A pin waits for the first thread, and leaves a Structure local for as long as its prototype is.
void willHoldInHandle(VM& vm, JSValue value)
{
    if (vm.heap.localCollector() && Options::publishFromHandles() && value && value.isCell() && !isShared(value.asCell()))
        pinForLocalCollectorSlow(vm, value.asCell());
}

void didFill(VM& vm, const JSCell* cell)
{
    if (LocalCollector* local = vm.heap.localCollector(); local && publishesWhatItHolds(cell))
        local->publishChildren(cell, false);
}

static bool isLockedByThisThread(const JSCell* cell)
{
    return cell->isObject() && ThreadLocks::holdsExclusively(ThreadLocks::wordOf(cell));
}

static void reportLate(const JSCell* owner, void* caller)
{
    if (Options::verifyPublication())
        reportViolation(isLockedByThisThread(owner) ? "late, locked: " : "late: ", classOf(owner), " at ", RawPointer(caller));
}

static bool tryScanAgain(LocalCollector& local, const JSCell* owner, void* caller)
{
    // A burst must not wait for a lock. The visit of a plain list takes none.
    if (LoopHolds::currentThreadHoldsAny() && (owner->type() != ArrayType || hasAnyArrayStorage(owner->indexingType()) || owner->structureID().decontaminate().decode()->hasElementsStartOffset()))
        return false;
    auto result = local.publishChildren(owner, !isLockedByThisThread(owner));
    if (result.foundCell)
        reportLate(owner, caller);
    return !result.didRace;
}

void didStore(Heap& heap, const JSCell* owner, JSCell* value, void* caller)
{
    LocalCollector& local = *heap.localCollector();
    if (heap.worldIsStopped() || local.isPublishing() || !publishesWhatItHolds(owner))
        return;
    if (value) {
        if (isInFrame(value) || isShared(value))
            return;
        local.publish(value);
        return reportLate(owner, caller);
    }
    // Under its lock, its butterfly may not fit its structure yet.
    if (!isLockedByThisThread(owner) && tryScanAgain(local, owner, caller))
        return;
    if (!local.ownersToScan.containsIf([&](auto& entry) { return entry.first == owner; }))
        local.ownersToScan.append({ owner, caller });
    hasOwnersToScan = true;
}

void willUnlock(const void* word)
{
    VM* vm = VMGroup::currentVM();
    LocalCollector* local = vm ? vm->heap.localCollector() : nullptr;
    if (!local || local->isPublishing() || vm->heap.worldIsStopped())
        return;
    local->ownersToScan.removeAllMatching([&](auto& entry) {
        return (!word || word == &ThreadLocks::wordOf(entry.first) || !isLockedByThisThread(entry.first)) && tryScanAgain(*local, entry.first, entry.second);
    });
    hasOwnersToScan = !local->ownersToScan.isEmpty();
}

void verifyHeaps(Collector& collector)
{
    PublicationVerifier(collector).run();
}

void willVisitTable(const char* name)
{
    s_nameOfTable = name;
}

void willPruneTable(Heap* heap, const char* name)
{
    s_heapOfWeakTable = heap;
    s_nameOfTable = name;
}

void verifyWeakReference(const HeapCell* cell)
{
    Heap* heap = s_heapOfWeakTable;
    // A dead cell has lost its shared bit, and no local collection frees a Structure.
    if (!heap || !heap->localCollector() || cell->heap() == heap || isShared(cell) || !Heap::isMarked(heap->objectSpace().markingVersion(), cell))
        return;
    if (!isJSCellKind(cell->cellKind()) || static_cast<const JSCell*>(cell)->type() != StructureType)
        reportViolation("weak: ", s_nameOfTable, " -> ", classOf(cell));
}

void verifyUse(const HeapCell* cell)
{
    VM* vm = VMGroup::currentVM();
    if (!vm || !vm->heap.localCollector() || Thread::currentSingleton().stack().contains(const_cast<HeapCell*>(cell)))
        return;
    if (!isShared(cell) && cell->heap() != &vm->heap && !vm->heap.worldIsStopped() && !vm->group()->currentThreadHasStoppedOthers())
        reportViolation("use: another thread's ", classOf(cell));
}

// A stale word of a stack can point anywhere, so these too are only leads.
void verifyStack(Heap& heap, const ConservativeRoots& roots)
{
    if (!heap.localCollector() || Options::verifyPublication() > 1)
        return;
    for (HeapCell* cell : std::span { roots.roots(), roots.size() }) {
        if (!isShared(cell) && cell->heap() != &heap && isJSCellKind(cell->cellKind()))
            reportViolation("stack: another thread's ", classOf(cell), cell->isPreciseAllocation() ? " (precise)" : "");
    }
}

} } // namespace JSC::Publication

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
