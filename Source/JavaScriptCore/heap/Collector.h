/*
 *  Copyright (C) 1999-2000 Harri Porten (porten@kde.org)
 *  Copyright (C) 2001 Peter Kelly (pmk@post.com)
 *  Copyright (C) 2003-2026 Apple Inc. All rights reserved.
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation; either
 *  version 2 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Lesser General Public License for more details.
 *
 *  You should have received a copy of the GNU Lesser General Public
 *  License along with this library; if not, write to the Free Software
 *  Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 */

#pragma once

#include <JavaScriptCore/CollectorPhase.h>
#include <JavaScriptCore/ConstraintConcurrency.h>
#include <JavaScriptCore/ConstraintParallelism.h>
#include <JavaScriptCore/ConstraintVolatility.h>
#include <JavaScriptCore/GCConductor.h>
#include <JavaScriptCore/GCRequest.h>
#include <JavaScriptCore/MachineStackMarker.h>
#include <JavaScriptCore/Options.h>
#include <JavaScriptCore/SlotVisitor.h>
#include <wtf/AutomaticThread.h>
#include <wtf/Box.h>
#include <wtf/ConcurrentPtrHashSet.h>
#include <wtf/Condition.h>
#include <wtf/Deque.h>
#include <wtf/Lock.h>
#include <wtf/MonotonicTime.h>
#include <wtf/Noncopyable.h>
#include <wtf/ParallelHelperPool.h>
#include <wtf/SharedTask.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/Threading.h>
#include <wtf/Vector.h>
#include <wtf/text/CString.h>

namespace JSC {

class Heap;
class HeapCell;
class MarkStackArray;
class MarkingConstraint;
class MarkingConstraintSet;
class MutatorScheduler;
class SlotVisitor;
class VerifierSlotVisitor;

// Being a Collector's own thread. Exists only for thread-safety analysis.
class WTF_CAPABILITY("collector thread") CollectorThreadRole { };

// State belonging to a collection cycle.
class Collector {
    WTF_MAKE_NONCOPYABLE(Collector);
    WTF_MAKE_TZONE_ALLOCATED(Collector);
public:
    Collector();
    ~Collector();

    // The process singleton Collector that drives global collections across all heaps. Exists only with useGlobalGC.
    static Collector& globalCollector();

    // FIXME: remove all uses of this. This exists only so multi-heap support can be added incrementally.
    Heap& heap()
    {
        ASSERT(m_heaps.size() == 1);
        return *m_heaps.first();
    }

    template<typename Func>
    void forEachHeap(NOESCAPE const Func& func)
    {
        for (Heap* heap : m_heaps)
            func(*heap);
    }

    bool hasHeap(Heap& heap) const { return m_heaps.contains(&heap); }

    SlotVisitor& collectorSlotVisitor() LIFETIME_BOUND { return *m_collectorSlotVisitor; }

    // The GC verifier (Options::verifyGC()).
    bool isMarkingForGCVerifier() const { return m_isMarkingForGCVerifier; }
    void setKeepVerifierSlotVisitor() { m_keepVerifierSlotVisitor = true; }
    void clearVerifierSlotVisitor();
    // This is a debug function for checking who marked the target cell.
    void dumpVerifierMarkerData(HeapCell*);

    // Every marking worker of the cycle: this Collector's own visitors, plus each participant's.
    template<typename Func>
    inline void forEachSlotVisitor(NOESCAPE const Func&);

    void runTaskInParallel(RefPtr<SharedTask<void(SlotVisitor&)>>);

    template<typename Func>
    void runFunctionInParallel(const Func& func)
    {
        runTaskInParallel(createSharedTask<void(SlotVisitor&)>(func));
    }

    // A heap joining or leaving a Collector, or adding a marking constraint to it. Applied between collections: by the
    // requester when the Collector is idle, and otherwise by whichever thread conducts next.
    struct MembershipChange {
        using Ticket = uint64_t;
        enum class Kind : uint8_t { Join, Leave, AddConstraint };
        Kind kind;
        Heap* heap;
        std::unique_ptr<MarkingConstraint> constraint;
    };
    MembershipChange::Ticket requestMembershipChange(MembershipChange&&);

    // Summed over the heaps, for the MutatorScheduler.
    NODELETE size_t totalBytesAllocatedThisCycle();
    NODELETE size_t totalMaxEdenSize();

    bool hasStartedHelpers() const { return m_hasStartedHelpers.load(std::memory_order_relaxed); }
    // Between the two calls, a collection that starts its helpers lazily starts none: the thread that conducts it marks alone.
    void willCollectWithoutHelpers() { m_collectionsWithoutHelpers.fetch_add(1, std::memory_order_relaxed); }
    void didCollectWithoutHelpers() { m_collectionsWithoutHelpers.fetch_sub(1, std::memory_order_relaxed); }

    void dump(PrintStream&) const;

#if ASSERT_ENABLED
    // For asserts that accept more than one role, which thread-safety analysis cannot express.
    bool currentThreadIsConductor() const;
    // Asserts that the current thread is the conductor or one of its marking helpers.
    void assertIsConductorOrHelper() const;
    // Asserts that every member heap's world is stopped and that the current thread is a marker, meaning the
    // conductor or one of its marking helpers: the only threads that run against a stopped heap.
    void assertIsMarkerWithWorldStopped() const WTF_ASSERTS_ACQUIRED_SHARED_CAPABILITY(markerWithWorldStoppedRole);
#else
    ALWAYS_INLINE void assertIsMarkerWithWorldStopped() const WTF_ASSERTS_ACQUIRED_SHARED_CAPABILITY(markerWithWorldStoppedRole) { }
#endif

private:
    class CollectorThread;
    class ParallelMarkingClient;
    friend class Heap;
    friend class MarkStackMergingConstraint;
    friend class SlotVisitor;
    friend class VerifierSlotVisitor;

    // Checks that the current thread is the conductor conn names, and that the conn bits agree. Runs in every build, where
    // a thread starts conducting and at each phase change; elsewhere, assertIsConductor() runs it in debug builds only.
    void checkIsConductor(GCConductor) WTF_ASSERTS_ACQUIRED_CAPABILITY(conductorRole);
#if ASSERT_ENABLED
    void assertIsConductor(GCConductor) WTF_ASSERTS_ACQUIRED_CAPABILITY(conductorRole);
    void assertIsConductorWithWorldStopped(GCConductor) WTF_ASSERTS_ACQUIRED_CAPABILITY(conductorRole) WTF_ASSERTS_ACQUIRED_CAPABILITY(conductorWithWorldStoppedRole);
    void assertIsCollectorThread() const WTF_ASSERTS_ACQUIRED_CAPABILITY(m_collectorThreadRole);
#else
    ALWAYS_INLINE void assertIsConductor(GCConductor) WTF_ASSERTS_ACQUIRED_CAPABILITY(conductorRole) { }
    ALWAYS_INLINE void assertIsConductorWithWorldStopped(GCConductor) WTF_ASSERTS_ACQUIRED_CAPABILITY(conductorRole) WTF_ASSERTS_ACQUIRED_CAPABILITY(conductorWithWorldStoppedRole) { }
    ALWAYS_INLINE void assertIsCollectorThread() const WTF_ASSERTS_ACQUIRED_CAPABILITY(m_collectorThreadRole) { }
#endif

    GCRequest::Ticket requestCollection(Heap& requester, GCRequest);
    bool isSubsumedByQueuedRequest(const GCRequest&);

    // Call after a mutator gives up the conn, so that any work waiting for the conn can proceed.
    void didRelinquishConn();

    bool hasPendingGCRequest()
    {
        Locker locker { *m_threadLock };
        return hasPendingGCRequestWithLock();
    }
    bool hasServedTicket(GCRequest::Ticket ticket)
    {
        Locker locker { *m_threadLock };
        return m_lastServedTicket >= ticket;
    }
    bool hasAppliedMembershipChange(MembershipChange::Ticket ticket)
    {
        Locker locker { *m_threadLock };
        return m_lastAppliedMembershipChange >= ticket;
    }
    bool hasPendingGCRequestWithLock() const WTF_REQUIRES_LOCK(*m_threadLock)
    {
        RELEASE_ASSERT(m_lastServedTicket <= m_lastGrantedTicket);
        // A request stays queued until it is served.
        ASSERT(m_requests.size() == m_lastGrantedTicket - m_lastServedTicket);
        return m_lastServedTicket < m_lastGrantedTicket;
    }

    bool hasPendingMembershipChangeWithLock() const WTF_REQUIRES_LOCK(*m_threadLock) { return !m_membershipChanges.isEmpty(); }
    void applyAllMembershipChangesWithLock(Vector<Heap*, 8>& changedHeaps) WTF_REQUIRES_LOCK(*m_threadLock) WTF_REQUIRES_CAPABILITY(conductorRole);
    void applyMembershipChangeWithLock(MembershipChange&) WTF_REQUIRES_LOCK(*m_threadLock);

    bool hasWorkWithLock() const WTF_REQUIRES_LOCK(*m_threadLock) { return hasPendingGCRequestWithLock() || hasPendingMembershipChangeWithLock(); }

    // No collection is running or queued and nobody holds the conn, so nothing can start one while the lock is held.
    bool isIdleWithLock() WTF_REQUIRES_LOCK(*m_threadLock);

    bool anyMutatorHasConnWithLock() WTF_REQUIRES_LOCK(*m_threadLock);

    bool isNotRunning() const;
    bool canSkipMarking();

    bool shouldCollectInCollectorThread() WTF_REQUIRES_LOCK(*m_threadLock) WTF_REQUIRES_CAPABILITY(m_collectorThreadRole);
    CollectionScope decideCollectionScope() WTF_REQUIRES_CAPABILITY(conductorWithWorldStoppedRole);
    void collectInCollectorThread() WTF_REQUIRES_CAPABILITY(m_collectorThreadRole);
    void collectInMutatorThread(Heap& conductor);
    // A mutator gives the conn only to a thread that is there. False where there is work and the system refuses the thread.
    bool tryEnsureThreadForWork();

    void startCollectingContinuously();
    void stopCollectingContinuously();

    void shutDown();
    void stopThread();

    enum class RunCurrentPhaseResult {
        // This conductor stops for now: no collection is queued (including once one ends), the conn went to a mutator,
        // or a mutator conducting the Concurrent phase goes back to running JS while marking continues.
        Finished,
        // Run the next phase.
        Continue,
        // A mutator must capture its machine state before conducting Fixpoint.
        NeedCurrentThreadState
    };
    RunCurrentPhaseResult runCurrentPhase(GCConductor, CurrentThreadState*) WTF_REQUIRES_CAPABILITY(conductorRole);

    // Returns true if we should keep doing things.
    bool runNotRunningPhase(GCConductor) WTF_REQUIRES_CAPABILITY(conductorRole);
    bool runBeginPhase(GCConductor) WTF_REQUIRES_CAPABILITY(conductorRole);
    bool runFixpointPhase(GCConductor) WTF_REQUIRES_CAPABILITY(conductorRole);
    bool runConcurrentPhase(GCConductor) WTF_REQUIRES_CAPABILITY(conductorRole);
    bool runReloopPhase(GCConductor) WTF_REQUIRES_CAPABILITY(conductorRole);
    bool runEndPhase(GCConductor) WTF_REQUIRES_CAPABILITY(conductorRole);
    bool changePhase(GCConductor, CollectorPhase) WTF_REQUIRES_CAPABILITY(conductorRole);
    bool finishChangingPhase(GCConductor) WTF_REQUIRES_CAPABILITY(conductorRole);

    // The per-heap part of the Begin and End phases.
    void beginCollectionInEachHeap(GCConductor, CollectionScope, MonotonicTime startTime) WTF_REQUIRES_CAPABILITY(conductorWithWorldStoppedRole);
    void setUpVisitors(CollectionScope) WTF_REQUIRES_CAPABILITY(conductorWithWorldStoppedRole);
    void createParallelSlotVisitors();
    // The helpers are threads of heapHelperPool(), as in a process that runs a compiled image (createHelperClient). Such a
    // helper does not leave its collection, and a collection can get none.
    static bool usesHeapHelperPool() { return Options::runsCompiledImage(); }
    // Bun: no helper is in a collection until a marker asks for one (didShareCells). Upstream has every helper in every
    // collection from its start: each waits for the first cells, and at the end the conductor waits for each. In the
    // collection of a small heap that was most of what the collection did.
    static bool helpersJoinWhenWorkIsShared() { return usesHeapHelperPool() || (Options::gcHelpersJoinWhenWorkIsShared() && !Options::collectContinuously()); }
    // In a collection that has no helper yet, a marker keeps its cells until it has this many on a mark stack (a segment
    // and more), or has visited minCellsVisitedPerHelper.
    static constexpr size_t minCellsPerHelper = 512;
    // The cells that are shared at once for each helper: a marker that gives away 100 segments asks for all of them.
    static constexpr size_t minCellsSharedPerHelper = 8 * minCellsPerHelper;
    // What a marker visits before it asks the shared pool for one more helper (askForOneMoreHelper): about a millisecond
    // of marking, where a thread of the pool takes about a tenth of that to come. A collection that is over before
    // that, and shares little at once, has one helper.
    static constexpr size_t minCellsVisitedPerHelper = 32 * minCellsPerHelper;
    // What a collection expects to visit for each helper that it has from its start.
    static constexpr size_t bytesPerHelper = 16 * MB;
    // The processor time that the threads of the last collection spent in bonus tasks, for each helper that the first
    // bonus task of this one asks for. A task does not say how much work it is: the constraint that walks every
    // WeakMap is one.
    static constexpr Seconds bonusTaskTimePerHelper { Seconds::fromMilliseconds(1) };
    // The clock for that: a thread reads it before and after a bonus task. It is the processor time of the thread, so
    // a thread that the system took the processor from, or that waits for a lock, adds nothing. On Windows the
    // processor time of a thread goes on in ticks of the scheduler, about 15.6 ms each (GetThreadTimes), which is
    // 0 or 15 helpers for a task of 1 ms. There it is the time that went by.
    static Seconds timeOfThreadForBonusTasks();
    // What was allocated since the last collection, and for a full one the heap that the last one left.
    size_t bytesToVisit(CollectionScope) WTF_REQUIRES_CAPABILITY(conductorWithWorldStoppedRole);
    // Nothing else gives m_helperClient its task, or its demand on the shared pool: the guards and hasStartedHelpers() are
    // here for both. On the shared pool the collection asks for count helpers, and only for more than it has asked for
    // before: m_helperDemand. A helper that leaves takes the demand of the pool away (helperWillLeave), recallHelpers()
    // gives it back, and the End phase takes it away for the last time.
    void askForHelpers(const AbstractLocker&, unsigned count) WTF_REQUIRES_LOCK(m_markingMutex);
    // The helpers that were asked for and have not come: each takes a share of what is on the shared mark stacks.
    unsigned numberOfHelpersOnTheirWay(const AbstractLocker&) const WTF_REQUIRES_LOCK(m_markingMutex)
    {
        unsigned demand = m_helpersHaveLeft ? 0 : m_helperDemand;
        return demand > m_numberOfHelpersInCollection ? demand - m_numberOfHelpersInCollection : 0;
    }

    // Whether the collection goes on when a mutator polls (Heap::stopIfNecessary), and not before: the concurrent phase
    // with the conn on a mutator. Nothing says when that is. A mutator can sleep in Atomics.wait or in a system call with
    // its heap access. For the helpers, which read it with no lock that a conductor takes: the answer can be out of date.
    bool waitsForMutatorToPoll() const;
    // A helper of the shared pool with nothing to do leaves the collection when waitsForMutatorToPoll() for longer than
    // gcHelpersLeaveDelayMS: its thread is one that every heap and every compiler of the process waits for
    // (SlotVisitor::drainFromShared). Every site that gives the helpers something to do asks for them again with
    // recallHelpers(): shared cells, a bonus task.
    void helperWillLeave(const AbstractLocker&) WTF_REQUIRES_LOCK(m_markingMutex);
    void recallHelpers(const AbstractLocker&) WTF_REQUIRES_LOCK(m_markingMutex)
    {
        if (m_helpersHaveLeft) [[unlikely]]
            recallHelpersSlow();
    }
    void recallHelpersSlow() WTF_REQUIRES_LOCK(m_markingMutex);

    // Bun: how a thread that waits in marking is woken. A helper waits on one condition, for cells on the shared mark
    // stacks, for a bonus task, or for the end of the collection. The thread that conducts waits on another one, for
    // termination, and in SlotVisitor::drainFromShared(MainDrain) for shared cells too. Each event below wakes the
    // threads that it gives something to do, and no more of them than it has work for. Upstream has one condition and
    // notifyAll() at each of these events: every helper then takes m_markingMutex to find out that the event was for
    // another thread, and a helper that stops with nothing to do wakes all the others.
    //
    // Cells are on the shared mark stacks. Every site that puts cells there calls this. It also asks for the helpers:
    // for one per minCellsSharedPerHelper of the cells, at least one, and for the ones that left (recallHelpers). And
    // for one more if the sharer has visited minCellsVisitedPerHelper (askForOneMoreHelper). Returns true if the
    // sharer starts to count its cells again.
    bool didShareCells(const AbstractLocker&, bool sharerHasVisitedEnoughForAHelper = false) WTF_REQUIRES_LOCK(m_markingMutex);
    // For a marker that has visited minCellsVisitedPerHelper cells since it last got the collection a helper, and that
    // shares cells or finds shared cells that no marker has taken. It asks if every helper that the collection asked
    // for has come and no marker looks for work: then the markers have work, and there is more. Returns true if it
    // asked, or if the collection has every helper.
    bool askForOneMoreHelper(const AbstractLocker&) WTF_REQUIRES_LOCK(m_markingMutex);
    // A marker in SlotVisitor::drainFromShared has taken its share and leaves the rest to the others.
    void didTakeSharedWork(const AbstractLocker&) WTF_REQUIRES_LOCK(m_markingMutex);
    void didSetBonusTask(const AbstractLocker&) WTF_REQUIRES_LOCK(m_markingMutex);
    // A helper takes the bonus task while it is set, so the next helper can take it too: the task says nothing about
    // how many threads it has work for, and one that is short ends before a second helper is awake.
    void didTakeBonusTask(const AbstractLocker& locker) WTF_REQUIRES_LOCK(m_markingMutex) { wakeHelpers(locker, 1); }
    void didReachTerminationInHelper(const AbstractLocker&) WTF_REQUIRES_LOCK(m_markingMutex);
    // What lets a helper leave can be true now (SlotVisitor::drainFromShared): the helpers that wait look again.
    void helpersCanLeaveNow(const AbstractLocker& locker) WTF_REQUIRES_LOCK(m_markingMutex) { wakeHelpers(locker, std::numeric_limits<unsigned>::max()); }
    void dismissHelpers(const AbstractLocker&) WTF_REQUIRES_LOCK(m_markingMutex);
    void wakeHelpers(const AbstractLocker&, unsigned count) WTF_REQUIRES_LOCK(m_markingMutex);
    // Wakes as many markers as there are cells and deferred root regions to take, less the markers that are awake in
    // drainFromShared with nothing yet. selfIsInDrainFromShared: the caller is one of those and has its share.
    void wakeMarkersForSharedWork(const AbstractLocker&, bool selfIsInDrainFromShared) WTF_REQUIRES_LOCK(m_markingMutex);

    // Returns false if the time ran out with the predicate false. A notifier takes the helpers that it wakes off
    // m_numberOfParkedHelpers, with the lock that the helper waits with: the count is of the helpers that no event has
    // woken yet.
    template<typename Predicate>
    bool waitAsHelper(const AbstractLocker&, const TimeWithDynamicClockType& timeout, NOESCAPE const Predicate& predicate) WTF_REQUIRES_LOCK(m_markingMutex)
    {
        while (!predicate()) {
            m_markerWaits.numberOfParkedHelpers++;
            if (!m_markerWaits.helperCondition.waitUntil(m_markingMutex, timeout)) {
                m_markerWaits.numberOfParkedHelpers--;
                return predicate();
            }
        }
        return true;
    }
    enum class ConductorWait : uint8_t {
        None,
        // SlotVisitor::drainFromShared(MainDrain): the conductor marks, and has nothing to mark.
        ForWorkOrTermination,
        // SlotVisitor::drainInParallelPassively: the helpers mark.
        ForTermination,
    };
    // One wait, which a notification or the timeout ends: the caller looks at the state again.
    void waitAsConductor(const AbstractLocker&, MonotonicTime timeout, ConductorWait) WTF_REQUIRES_LOCK(m_markingMutex);
    void wakeConductor(const AbstractLocker&) WTF_REQUIRES_LOCK(m_markingMutex);
    void endCollectionInEachHeap(GCConductor) WTF_REQUIRES_CAPABILITY(conductorWithWorldStoppedRole);

    void stopThePeriphery(GCConductor) WTF_REQUIRES_CAPABILITY(conductorRole);
    void resumeThePeriphery(GCConductor) WTF_REQUIRES_CAPABILITY(conductorRole);

    bool suspendCompilerThreads() WTF_REQUIRES_CAPABILITY(conductorRole);
    void resumeCompilerThreads() WTF_REQUIRES_CAPABILITY(conductorRole);

    void verifyGC() WTF_REQUIRES_CAPABILITY(conductorWithWorldStoppedRole);
    void verifierMark() WTF_REQUIRES_CAPABILITY(conductorWithWorldStoppedRole);

    void assertMarkStacksEmpty() WTF_REQUIRES_CAPABILITY(conductorWithWorldStoppedRole);

    size_t bytesMarked() WTF_REQUIRES_CAPABILITY(conductorWithWorldStoppedRole);
    UTF8CString bytesMarkedPerVisitorDump() WTF_REQUIRES_CAPABILITY(conductorWithWorldStoppedRole);

    // Summed over the heaps, for logging.
    size_t capacity() WTF_REQUIRES_CAPABILITY(conductorWithWorldStoppedRole);
    uintptr_t barriersExecuted() WTF_REQUIRES_CAPABILITY(conductorWithWorldStoppedRole);
    size_t mutatorMarkStacksSize() WTF_REQUIRES_CAPABILITY(conductorWithWorldStoppedRole);

    void beginSignpost(CollectionScope, GCConductor) WTF_REQUIRES_CAPABILITY(conductorWithWorldStoppedRole);
    void endSignpost() WTF_REQUIRES_CAPABILITY(conductorWithWorldStoppedRole);

    // Returns false for a helper that left the collection (helperWillLeave).
    bool runParallelMarkingHelper();

    // The heaps this Collector's collections cover.
    Vector<Heap*, 1> m_heaps;

    // Mutated by the marking threads, grouped so that marking dirties as few cache lines as possible and
    // so that fields the mutator reads are not on those lines.
    unsigned m_numberOfActiveParallelMarkers { 0 };
    unsigned m_numberOfWaitingParallelMarkers WTF_GUARDED_BY_LOCK(m_markingMutex) { 0 };
    Lock m_markingMutex;
    // Where the markers wait. Only the functions from didShareCells() to wakeConductor() reach it: SlotVisitor is a
    // friend of Collector and not of this class, so it cannot notify by hand.
    class MarkerWaits {
        friend class Collector;
        Condition helperCondition;
        Condition conductorCondition;
        unsigned numberOfParkedHelpers { 0 };
        ConductorWait conductorWait { ConductorWait::None };
    };
    MarkerWaits m_markerWaits WTF_GUARDED_BY_LOCK(m_markingMutex);
    // The helpers that the marking events of this collection woke, for logGC.
    unsigned m_numberOfHelperWakeups WTF_GUARDED_BY_LOCK(m_markingMutex) { 0 };
    Condition m_bonusVisitorTaskConditionVariable;
    bool m_parallelMarkersShouldExit { false };
    // A helper left, and nothing has asked for the helpers since: the demand on the shared pool is 0.
    bool m_helpersHaveLeft WTF_GUARDED_BY_LOCK(m_markingMutex) { false };
    // The helpers of the shared pool that this collection has asked for, and the ones in SlotVisitor::drainFromShared.
    unsigned m_helperDemand WTF_GUARDED_BY_LOCK(m_markingMutex) { 0 };
    unsigned m_numberOfHelpersInCollection WTF_GUARDED_BY_LOCK(m_markingMutex) { 0 };
    // The processor time that the threads of this collection, and of the last one, spent in bonus tasks.
    Seconds m_timeInBonusTasks WTF_GUARDED_BY_LOCK(m_markingMutex);
    Seconds m_timeInBonusTasksOfLastCollection WTF_GUARDED_BY_LOCK(m_markingMutex);
    Lock m_parallelSlotVisitorLock;
    Lock m_raceMarkStackLock;
    std::atomic<bool> m_hasStartedHelpers { false };
    std::atomic<unsigned> m_collectionsWithoutHelpers { 0 };
    RefPtr<SharedTask<void(SlotVisitor&)>> m_bonusVisitorTask WTF_GUARDED_BY_LOCK(m_markingMutex);
    std::unique_ptr<MarkStackArray> m_sharedCollectorMarkStack;
    std::unique_ptr<MarkStackArray> m_sharedMutatorMarkStack;
    Vector<DeferredRootRegion> m_deferredRootRegions;

    // Cells whose visit lost a race, to be revisited before marking can terminate.
    std::unique_ptr<MarkStackArray> m_raceMarkStack;

    // Declared ahead of the visitors, each of which binds a reference to it on construction.
    ConcurrentPtrHashSet m_opaqueRoots;

    std::unique_ptr<SlotVisitor> m_collectorSlotVisitor;

    // We pool the slot visitors used by parallel marking threads. It's useful to be able to
    // enumerate over them, and it's useful to have them cache some small amount of memory from
    // one GC to the next.
    // They are created by the first collection: two mark stacks each are more memory than a short program's heap.
    Vector<std::unique_ptr<SlotVisitor>> m_parallelSlotVisitors;
    unsigned m_numberOfParallelSlotVisitors { 0 };
    // GC marking threads claim these at the start of marking, and return them at the end.
    Vector<SlotVisitor*> m_availableParallelSlotVisitors WTF_GUARDED_BY_LOCK(m_parallelSlotVisitorLock);
    // Upstream has the second alone (WebKit/WebKit@6a719e0b40). The first is for a collector that starts its helpers lazily: createHelperClient().
    using HelperClient = Variant<ParallelHelperClient, std::unique_ptr<ParallelMarkingClient>>;
    static HelperClient createHelperClient(Collector&);
    HelperClient m_helperClient;

    std::unique_ptr<MarkingConstraintSet> m_constraintSet;

    // The phase machine, stepped once per transition.
    CollectorPhase m_lastPhase { CollectorPhase::NotRunning };
    // Atomic for waitsForMutatorToPoll(). Only a conductor writes it.
    std::atomic<CollectorPhase> m_currentPhase { CollectorPhase::NotRunning };
    CollectorPhase m_nextPhase { CollectorPhase::NotRunning };
    bool m_threadIsWorking WTF_GUARDED_BY_LOCK(*m_threadLock) { false };
    bool m_threadShouldStop WTF_GUARDED_BY_LOCK(*m_threadLock) { false };
    bool m_isCompilerThreadsSuspended { false };
    std::atomic<bool> m_hasQueuedRequest { false };
#if ASSERT_ENABLED
    // For assertIsConductorWithWorldStopped(): set once stopThePeriphery() has stopped every heap, and cleared before
    // resumeThePeriphery() resumes any.
    bool m_worldIsStopped { false };
#endif
    uint64_t m_phaseVersion { 0 };
    std::unique_ptr<MutatorScheduler> m_scheduler;

    // The collector thread and the queue of requests it serves.
    Box<Lock> m_threadLock;
    const Ref<AutomaticThreadCondition> m_threadCondition; // The mutator must not wait on this. It would cause a deadlock.
    const RefPtr<AutomaticThread> m_thread;
    NO_UNIQUE_ADDRESS CollectorThreadRole m_collectorThreadRole;
#if ASSERT_ENABLED
    // For assertIsCollectorThread(). Set on each start, since an idle AutomaticThread exits and a later wake starts a
    // new OS thread.
    Atomic<uint32_t> m_collectorThreadUID { 0 };
#endif
    Deque<GCRequest> m_requests WTF_GUARDED_BY_LOCK(*m_threadLock);
    GCRequest m_currentRequest;
    GCRequest::Ticket m_lastServedTicket WTF_GUARDED_BY_LOCK(*m_threadLock) { 0 };
    GCRequest::Ticket m_lastGrantedTicket WTF_GUARDED_BY_LOCK(*m_threadLock) { 0 };
    Deque<MembershipChange> m_membershipChanges WTF_GUARDED_BY_LOCK(*m_threadLock);
    MembershipChange::Ticket m_lastAppliedMembershipChange WTF_GUARDED_BY_LOCK(*m_threadLock) { 0 };
    MembershipChange::Ticket m_lastRequestedMembershipChange WTF_GUARDED_BY_LOCK(*m_threadLock) { 0 };

    // The thread conducting the current phase, a mutator or the collector thread, and when a mutator conducts, its
    // machine state once in Fixpoint. Set by runCurrentPhase() when the phase starts, and valid only while it runs.
    // They are not cleared when it returns: the collector thread hands the conn to a mutator from inside
    // runCurrentPhase(), so the mutator can start running the phase before the collector thread's call has returned.
    SUPPRESS_UNCOUNTED_MEMBER Thread* m_conductorThread { nullptr };
    CurrentThreadState* m_conductingMutatorState { nullptr };
    // The heap whose mutator is conducting. Set by collectInMutatorThread() while it conducts, and null otherwise.
    Heap* m_conductingHeap { nullptr };
    // The conducting mutator has nothing else to do, and no collector thread to hand the conn to: it marks through the concurrent phase too.
    bool m_conductorMarksInConcurrentPhase { false };

    MonotonicTime m_beforeGC;
    MonotonicTime m_afterGC;
    MonotonicTime m_stopTime;

    // Re-marks every heap of the collection, from the same constraints, to check that the collection marked
    // everything it should have. Created at Begin, run in End, kept afterwards only if asked.
    std::unique_ptr<VerifierSlotVisitor> m_verifierSlotVisitor;
    bool m_keepVerifierSlotVisitor { false };
    bool m_isMarkingForGCVerifier { false };

    bool m_shouldStopCollectingContinuously WTF_GUARDED_BY_LOCK(m_collectContinuouslyLock) { false };
    Lock m_collectContinuouslyLock;
    Condition m_collectContinuouslyCondition;
    RefPtr<Thread> m_collectContinuouslyThread { nullptr };

    // Describes the cycle. Built at Begin, cleared at End.
    UTF8CString m_signpostMessage;
    uint64_t m_signpostVersion { 0 };
};

} // namespace JSC
