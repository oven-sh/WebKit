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
    void didBeginCollection(CollectionScope);
    void open();
    void close();

    // These are for a running thread, where it could stop for a pause. The first returns whether it has done anything. If the second
    // returns true, the thread has to stop and call Collector::collectInStoppedThread().
    enum class IsIdle : bool { No, Yes };
    bool assist(VM&, size_t bytesAllocated, IsIdle);
    bool tryBecomeConductor();

    // For the conductor. Returns whether a pause comes next. If not, the caller may no longer be the conductor.
    bool conduct(SlotVisitor&);
    // For the threads of the group.
    void wakeCollectorThread();
    void pauseIsOverdue();

    // Nonzero if the rounds have stopped getting shorter. A pause has about as much to do as the last of them.
    Seconds lengthOfStalledRound() const { return m_lengthOfStalledRound; }

    void log() const;

private:
    size_t divideCores();
    size_t bytesMarked();
    void updatePace();
    Seconds timeOwed(size_t bytesAllocated, Seconds sinceLastAssist, bool answers) const;
    SlotVisitor* tryBecomeMarker();
    bool tryTakeWork(SlotVisitor&);
    void mark(SlotVisitor&, MonotonicTime deadline, const VM* ofRunningThread = nullptr);
    void stopBeingMarker(SlotVisitor&, Seconds spent, size_t bytesMarked, IsIdle);
    bool mayHaveSharedWork() const;
    bool isReadyForPause();
    void standAside();

    HelpingThreads& m_helpingThreads;
    Collector& m_collector;
    bool m_isOpen { false };
    size_t m_bytesAllocatedAtBeginning { 0 };
    size_t m_goal { 0 };
    size_t m_expectedWork { 0 };
    // Where events are served, what a thread owes for each megabyte.
    std::atomic<Seconds> m_pace;
    // And at the least for each second that it has run, in eighths of one.
    std::atomic<unsigned> m_leastShare { 1 };
    std::atomic<bool> m_coresAreTaken { false };
    std::atomic<unsigned> m_numberOfThreadsToAnswer { 0 };
    std::atomic<unsigned> m_round { 0 };

    // Under Collector::m_markingMutex.
    Vector<SlotVisitor*> m_availableVisitors;
    bool m_collectorThreadWaitsForRoots { false };
    std::atomic<unsigned> m_numberOfAnswers { 0 };
    MonotonicTime m_startOfRound;
    Seconds m_lengthOfLastRound;
    Seconds m_lengthOfStalledRound;
    size_t m_bytesMarkedBeforeRound { 0 };
    Seconds m_timeOfThreads;
    Seconds m_idleTimeOfThreads;
    // Of the recent assists. They start as a guess.
    Seconds m_timeOfSample { 1_ms };
    double m_bytesOfSample { MB / 2 };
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
