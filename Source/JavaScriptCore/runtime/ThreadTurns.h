/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "Options.h"
#include <JavaScriptCore/JSExportMacros.h>
#include <wtf/Deque.h>
#include <wtf/Function.h>
#include <wtf/HashMap.h>
#include <wtf/HashSet.h>
#include <wtf/ListHashSet.h>
#include <wtf/Lock.h>
#include <wtf/MonotonicTime.h>
#include <wtf/ScopedLambda.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/text/WTFString.h>

namespace JSC {

class DeferredErrors;
class JSCell;
class JSGlobalObject;
class JSPromise;
class JSValue;
class ThreadDeferral;
class VM;
class VMGroup;

// A turn that has sent reactions. It is open until it and the turns that run them have ended or begun to wait.
// Those do not keep it open for what they send in turn, or steady traffic would never close it.
class ThreadTurn final : public ThreadSafeRefCounted<ThreadTurn> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(ThreadTurn);
public:
    ThreadTurn();
    ~ThreadTurn();

    bool isOpen() const { return m_numberOfParts.load(); }
    void addPart() { ++m_numberOfParts; }
    bool tryAddPart();
    bool hasOnePart() const { return m_numberOfParts.load() == 1; }
    // Not under the lock of a mailbox.
    void endPart();
    void holdUp(ThreadDeferral&);
    void dropWokenDeferrals();

    // A wait of the test runner has timed out on it. A thread that polls has one turn for life.
    std::atomic<bool> hasOutlastedWait { false };

private:
    std::atomic<unsigned> m_numberOfParts { 1 };
    Lock m_lock;
    Deque<Ref<ThreadDeferral>> m_deferrals;
};
using ThreadTurns = Vector<Ref<ThreadTurn>>;

// Only its thread uses it.
class TurnsOfThread {
public:
    ThreadTurn& ensureOwn(DeferredErrors&);
    void adoptPart(Ref<ThreadTurn>&& turn) { m_current.append(WTF::move(turn)); }
    bool isCurrent(ThreadTurn& turn) const { return m_current.containsIf([&](auto& each) { return each.ptr() == &turn; }); }
    bool hasParts() const { return m_numberEnded < m_current.size(); }
    void endParts();
    void end();

    bool mayBringHandler();
    ThreadTurns open();
    void keepThoseOfSenders();
    void didTakeDeliveries();
    bool hasTakenDeliveriesSince(uint64_t wake) const { return m_wakesAtLastTake >= wake; }

    // Until end(). The parts do not tell, because a wait ends them and a waiting thread gets none.
    bool isRootInReaction { false };
    bool hasEndedParts { false };

private:
    void beginOwn();
    void pruneEarlier(MonotonicTime now);

    RefPtr<ThreadTurn> m_own;
    // That one, and those whose reactions the running turn has taken. Its part in the first ones has ended at a wait.
    ThreadTurns m_current;
    // More parts of the running turn, which add nothing to what its errors wait for.
    ThreadTurns m_redundant;
    unsigned m_numberEnded { 0 };
    unsigned m_sizeToPruneAt { 0 };
    // Its own, with the time at which they stop counting.
    Vector<std::pair<Ref<ThreadTurn>, MonotonicTime>> m_earlier;
    MonotonicTime m_timeToStopReusing;
    uint64_t m_wakesAtLastTake { 0 };
};

// On one thread, errors are judged to be unhandled after the reactions of their turn. Across threads they wait for its ThreadTurns to close,
// or for a deadline. An error is a rejected JSPromise or a failed JSThread.
class DeferredErrors {
public:
    explicit DeferredErrors(VMGroup&);
    ~DeferredErrors();

    // For other threads.
    static Seconds longestWait(bool isHeardOrInTest) { return Seconds::fromMilliseconds(Options::jsThreadErrorDeadline()) * (isHeardOrInTest ? 1 : 10); }

    // After the rejections of the current thread's turn have been reported or deferred.
    JS_EXPORT_PRIVATE static void endTurn(VM&);
    // An event loop must not sleep before that.
    JS_EXPORT_PRIVATE static bool hasTurnToEnd(VM&);
    JS_EXPORT_PRIVATE static void willLeaveToOtherThread(VM&, JSCell* error);
    void turnWillSend(ThreadTurn&);
    static void starterWillEnd(VM&, JSCell*);
    void inheritTurns(JSCell* failed, JSCell* endedStarter);
    JS_EXPORT_PRIVATE static bool shouldDefer(VM&, JSCell* error);
    // Whether the current turn is the root's, and has run reactions that another thread sent.
    JS_EXPORT_PRIVATE static bool isInReaction(VM&);
    // The function is called on this thread, and can be destroyed on any. The other cells are kept for it, and the caller keeps them until this returns.
    // An owner reports the errors in its own way.
    JS_EXPORT_PRIVATE static void defer(JSGlobalObject*, Vector<JSCell*>&& errors, Function<void()>&& judge, const Vector<JSCell*>& otherCells = { }, bool hasOwner = false);
    // For the end of a test. False if there is nothing to wait for.
    JS_EXPORT_PRIVATE static bool tryCallWhenJudged(JSGlobalObject*, Function<void()>&&);
    // For an exit, or wherever else a later task is too late. The first blocks and runs script, and the second only prints.
    // If it runs reactions it keeps to the deadlines, and otherwise it only waits for a moment.
    // True if there was a turn or an error to wait for, which can have led to more.
    JS_EXPORT_PRIVATE static bool judgeAllNow(VM&, bool runsReactions);
    // True if a test run has to fail.
    JS_EXPORT_PRIVATE static bool warnOfThoseOfOtherGroups(VM&);
    JS_EXPORT_PRIVATE static bool warnOfAll(VM&, bool haveThreadsEnded);
    // While Threads that a file has left are busy, tests only wait for the root's errors. The others are reported later, by the end of the last file.
    JS_EXPORT_PRIVATE static void willEndLastTestFile(VM&);
    JS_EXPORT_PRIVATE static void didEndTestFile(VM&, bool wasSlow, bool wasLast);
    // On a Thread. Warns of the error if the root does not get to it. The function returns whether it is the first in the queue.
    JS_EXPORT_PRIVATE static void leaveToTestRunner(JSGlobalObject*, JSValue error, const ScopedLambda<bool()>& addToQueue);
    JS_EXPORT_PRIVATE static bool isAnyStillToJudge(VM&);
    // For a test whose wait comes after its hooks, in a later turn.
    JS_EXPORT_PRIVATE static void keepTurnsOfSenders(VM&);
    // For the start of a test.
    JS_EXPORT_PRIVATE static bool mayEarlierErrorCome(VM&);
    // For an exit or the end of a test file, which have to fail. The texts of the errors that have been waited for in vain, or null.
    JS_EXPORT_PRIVATE static String takeOverdue(VM&, bool isExit);

    // For the monitor, which keeps the deadlines. It looks without its lock.
    bool isAny() const { return m_numberWatched.load(); }
    MonotonicTime timeToLook() const { return m_timeToLook.load(); }
    void look();
    // Its id. Only a turn of that thread or of the root can still report the error.
    std::optional<uint64_t> findThreadWithStuckError();

    // On the root, also while it waits. Makes the texts that starters may not make.
    static void describeFailures(VM&);
    void willDestroyVMs();
    void forEachCell(const ScopedLambda<void(JSCell*)>&);
    using Warnings = Vector<std::pair<JSCell*, String>>;

private:
    static DeferredErrors* of(VM&);
    void addPassedOn(uintptr_t key, const ThreadTurns&);
    void prunePassedOn();
    void start(JSGlobalObject*, ThreadDeferral&, const ThreadTurns&, Vector<JSCell*>&&);
    void run(VM&, ThreadDeferral&);
    void stopWatching(ThreadDeferral&);
    void warn(ThreadDeferral&, bool isLastChance);
    Vector<String> texts(ThreadDeferral&);
    void addTextsOfFailures(VM&);
    void remove(ThreadDeferral&);
    bool hasUnhandled(ThreadDeferral&);
    bool isUnreported(ThreadDeferral&);
    bool isInQueueOfRoot(ThreadDeferral&);
    void lookAt(ThreadDeferral&, Seconds age);
    Vector<Ref<ThreadDeferral>> all();
    Vector<Ref<ThreadDeferral>> errors();
    Vector<Ref<ThreadDeferral>> errorsThatTestsWaitFor();
    bool hasOpenTurn();
    bool isJudging(VM&);
    void watch(ThreadDeferral&);
    bool willCutOff(ThreadDeferral&);
    void watchOnItsWay(JSPromise*);
    void pruneThoseOnTheirWay();
    void planLookAndUnlock(Locker<Lock>&);
    bool hasLeftovers() const { return m_leftovers.load() != Leftovers::None; }

    VMGroup& m_group;
    Lock m_lock;
    // The monitor must not fill a pipe.
    std::atomic<int> m_numberOfWarningsLeft { 20 };
    std::atomic<unsigned> m_numberWatched { 0 };
    std::atomic<MonotonicTime> m_timeToLook { MonotonicTime::infinity() };
    ListHashSet<Ref<ThreadDeferral>> m_all;
    // The turns that an error had on the thread that it has left, and when they stop counting. An odd key stands for an ended starter, which can be dead.
    HashMap<uintptr_t, std::pair<ThreadTurns, MonotonicTime>> m_passedOn;
    unsigned m_sizeToPruneAt { 0 };
    // A few of those rejections until they arrive, with their texts and when to warn of them. After that it is infinity, for takeOverdue().
    HashMap<JSCell*, std::pair<String, MonotonicTime>> m_onTheirWay;
    // Only while tests run. The turns that have sent something since judgeAllNow() last ran reactions, or have outlasted that.
    HashSet<Ref<ThreadTurn>> m_recentTurns;
    unsigned m_numberOfTurnsToPruneAt { 0 };
    // A runner that cannot tell takes each file for the last.
    enum class Leftovers : uint8_t { None, OfEarlierFile, OfLastFile };
    std::atomic<Leftovers> m_leftovers { Leftovers::None };
    // Only for the root.
    bool m_isEndingLastFile { false };
    std::atomic<MonotonicTime> m_timeOfLastWarning;
};

} // namespace JSC
