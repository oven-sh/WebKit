/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "HelpingThreads.h"
#include <wtf/ThreadingPrimitives.h>

namespace JSC {

// The concurrent phase of a group that has threads. See "Marking while threads run" in docs/Threads.md.
//
// Nothing here decides that marking is complete. A pause does, from all constraints, so all of this only leaves less to it.
class HelpingThreads::Assists {
    WTF_MAKE_NONCOPYABLE(Assists);
    WTF_MAKE_TZONE_ALLOCATED(Assists);
public:
    explicit Assists(HelpingThreads&);

    static bool leavesFewCores(size_t numberOfAllocatingThreads);

    // These change in pauses only. A thread that assists counts as running, so no pause begins meanwhile.
    bool isOpen() const { return m_isOpen; }
    void open();
    void close();

    // For a running thread, where it could stop for a pause. If this returns true, it has to stop and call
    // Collector::collectInStoppedThread().
    bool assist(VM&, size_t bytesAllocated, bool markersAreBehind);

    // For the conductor. Returns whether a pause comes next. If not, the caller may no longer be the conductor.
    bool conduct(SlotVisitor&);
    // For the threads of the group.
    void wakeCollectorThread();
    void pauseIsOverdue();

    void log() const;

private:
    size_t divideCores();
    SlotVisitor* tryBecomeMarker();
    bool tryTakeWork(SlotVisitor&);
    void mark(SlotVisitor&, MonotonicTime deadline, const VM* ofRunningThread = nullptr);
    void stopBeingMarker(SlotVisitor&, Seconds spent);
    bool mayHaveSharedWork() const;
    bool isReadyForPause();
    bool tryBecomeConductor();
    void standAside();

    HelpingThreads& m_helpingThreads;
    Collector& m_collector;
    bool m_isOpen { false };
    std::atomic<bool> m_coresAreTaken { false };
    std::atomic<unsigned> m_numberOfThreadsToAnswer { 0 };
    std::atomic<unsigned> m_round { 0 };

    // Under Collector::m_markingMutex.
    Vector<SlotVisitor*> m_availableVisitors;
    bool m_collectorThreadWaitsForRoots { false };
    std::atomic<unsigned> m_numberOfAnswers { 0 };
    MonotonicTime m_startOfRound;
    Seconds m_lengthOfLastRound;
    Seconds m_timeOfThreads;
    std::optional<MonotonicTime> m_endOfLastRound;
    std::atomic<bool> m_isReadyForPause { false };

    // Under Collector::m_threadLock.
    bool m_collectorThreadStandsAside { false };

    // Not a Condition, which on Windows spins through the last millisecond of every timed wait.
    ThreadCondition m_wakeCondition;
    Mutex m_wakeMutex;
    bool m_shouldWake { false };
};

} // namespace JSC
