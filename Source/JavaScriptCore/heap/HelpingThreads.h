/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "LargeWeakMaps.h"
#include <wtf/BitVector.h>
#include <wtf/Condition.h>
#include <wtf/MonotonicTime.h>
#include <wtf/Noncopyable.h>
#include <wtf/ScopedLambda.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/Threading.h>
#include <wtf/Vector.h>

namespace JSC {

class Collector;
class Heap;
class HelpingThreads;
class SlotVisitor;
class VM;
class VMGroupMember;

// While a stopped thread of a VMGroup works for the collector, it is like one of the collector's own: it has no VM, except
// that of the heap whose caches it finalizes.
class ActAsCollectorScope {
    WTF_MAKE_NONCOPYABLE(ActAsCollectorScope);
    WTF_FORBID_HEAP_ALLOCATION;
public:
    ActAsCollectorScope(Collector&, GCThreadType);
    ~ActAsCollectorScope();

    static bool isActiveFor(const Collector&);
    static bool isActive();

private:
    const Collector* m_previousCollector;
    VM* m_previousVM;
    GCThreadType m_previousType;
    bool m_isOnThreadOfVM;
};

struct HelpingThread {
    // Called by the stopped thread while it spins. Returns whether there was a task.
    static bool runTaskIfAny(VMGroupMember&);

    HelpingThreads* all;
    VMGroupMember* member;
    Heap* heap;
    SlotVisitor* visitor;
};

// The threads of a VMGroup that spin through a pause. Each does the work for its own heap, which is in the caches of its core.
// None is relied on: the conductor takes back a task that has not been started. Everything here is for the conductor, unless it says otherwise.
class HelpingThreads {
    WTF_MAKE_NONCOPYABLE(HelpingThreads);
    WTF_MAKE_TZONE_ALLOCATED(HelpingThreads);
public:
    explicit HelpingThreads(Collector&);
    ~HelpingThreads();

    class Assists;
    Assists& assists() LIFETIME_BOUND { return *m_assists; }

    // The heap of the thread that conducts. Null if the collector thread does.
    void setHeapOfConductor(Heap* heap) { m_heapOfConductor = heap; }
    void didStopThreads(bool beginsCollection);
    size_t size() const { return m_threads.size(); }
    LargeWeakMaps& largeWeakMaps() LIFETIME_BOUND { return m_largeWeakMaps; }

    // Until the end of this pause, no other marker is woken and nobody sleeps. Both take longer than marking a little.
    void markAlone();
    // This pause does no more than findFirstRoots().
    void leaveMarkingForLater();
    bool pauseIsOnlyForRoots() const { return m_pauseIsOnlyForRoots; }
    void findFirstRoots(SlotVisitor&);
    bool canAssist() const;
    void willMarkConcurrently();
    Seconds leastTimeToFinish() const;

    // How many of the collector's helpers may mark. The others wait, and none is started for a limit of zero.
    static constexpr size_t noLimit = std::numeric_limits<size_t>::max();
    void limitMarkers(size_t);
    // For a helper, with Collector::m_markingMutex.
    void markerDidArrive(const AbstractLocker&) { ++m_numberOfMarkers; }
    void markerWillLeave(const AbstractLocker&) { --m_numberOfMarkers; }
    bool hasTooManyMarkers(const AbstractLocker&) const { return m_numberOfMarkers > m_limitOfMarkers; }
    void waitUntilMarkerIsAllowed(const AbstractLocker&);
    void didEndMarking(const AbstractLocker&);

    // Without a lock, the step may write to nothing but the heap that it is given and its VM.
    void forEachHeapInParallel(const ScopedLambda<void(Heap&)>&);
    // Once marking is complete, and while the collector's helpers are still there to stand in for the threads that do not help.
    void pruneCachesOfOtherHeaps();

    // MarkingConstraintSet::executeConvergence(). Each thread goes on to mark from its own roots for a while.
    bool executeConvergence(SlotVisitor&);
    void drainInParallel(SlotVisitor&, MonotonicTime timeout);

private:
    friend struct HelpingThread;
    using Task = ScopedLambda<void(Heap&, SlotVisitor&)>;

    void run(const Task&, const ScopedLambda<void()>& meanwhile);
    bool executeConstraints(SlotVisitor&);
    MonotonicTime latestEndOfPause() const;
    bool visitLargeWeakMaps(SlotVisitor&);

    Collector& m_collector;
    Heap* m_heapOfConductor { nullptr };
    Vector<HelpingThread> m_threads;
    // By VMGroupMember::index().
    BitVector m_indices;
    Vector<Heap*> m_otherHeaps;
    LargeWeakMaps m_largeWeakMaps;
    bool m_largeWeakMapsAreAdvancing { false };
    bool m_marksAlone { false };
    bool m_pauseIsOnlyForRoots { false };
    bool m_pauseLeavesRoots { false };
    bool m_pauseFollowsAssists { false };
    // Collector::m_hasStartedHelpers is set, so that the markers share their work, but no helper has been started.
    bool m_holdsHelpersBack { false };
    size_t m_numberOfMarkers { 0 };
    size_t m_limitOfMarkers { noLimit };
    Condition m_markerMayBeAllowed;
    const std::unique_ptr<Assists> m_assists;
    const Task* m_task { nullptr };
    [[maybe_unused]] std::array<uint8_t, 64> m_padding;
    std::atomic<size_t> m_numberOfUnfinishedTasks { 0 };
};

} // namespace JSC
