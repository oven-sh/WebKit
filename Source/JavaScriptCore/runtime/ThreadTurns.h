/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/JSExportMacros.h>
#include <wtf/Deque.h>
#include <wtf/Function.h>
#include <wtf/HashMap.h>
#include <wtf/ListHashSet.h>
#include <wtf/Lock.h>
#include <wtf/ScopedLambda.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/text/WTFString.h>

namespace JSC {

class JSCell;
class JSGlobalObject;
class ThreadDeferral;
class VM;

// A turn that has sent reactions. It is open until it and the turns that run them have ended or begun to wait.
// Those do not keep it open for what they send in turn, or steady traffic would never close it.
class ThreadTurn final : public ThreadSafeRefCounted<ThreadTurn> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(ThreadTurn);
public:
    ThreadTurn();
    ~ThreadTurn();

    bool isOpen() const { return m_numberOfParts.load(); }
    void addPart() { ++m_numberOfParts; }
    // Not under the lock of a mailbox.
    void endPart();
    void holdUp(ThreadDeferral&);

private:
    std::atomic<unsigned> m_numberOfParts { 1 };
    Lock m_lock;
    Deque<Ref<ThreadDeferral>> m_deferrals;
};
using ThreadTurns = Vector<Ref<ThreadTurn>>;

// Only its thread uses it.
class TurnsOfThread {
public:
    ThreadTurn& ensureOwn();
    void adoptPart(Ref<ThreadTurn>&& turn) { m_current.append(WTF::move(turn)); }
    bool hasParts() const { return m_numberEnded < m_current.size(); }
    void endParts();
    void end();

    bool mayBringHandler(bool areDeliveriesDue);
    ThreadTurns open();

private:
    void pruneEarlier(MonotonicTime now);

    RefPtr<ThreadTurn> m_own;
    // That one, and those whose reactions the running turn has taken. Its part in the first ones has ended at a wait.
    ThreadTurns m_current;
    unsigned m_numberEnded { 0 };
    unsigned m_sizeToPruneAt { 0 };
    // Its own, with the time at which they stop counting.
    Vector<std::pair<Ref<ThreadTurn>, MonotonicTime>> m_earlier;
    MonotonicTime m_timeToForgetEarlier;
};

// On one thread, errors are judged to be unhandled after the reactions of their turn. Across threads they wait for its ThreadTurns to close,
// or for a deadline. An error is a rejected JSPromise or a failed JSThread.
class DeferredErrors {
public:
    DeferredErrors();
    ~DeferredErrors();

    // After the rejections of the current thread's turn have been reported or deferred.
    JS_EXPORT_PRIVATE static void endTurn(VM&);
    // An event loop must not sleep before that.
    JS_EXPORT_PRIVATE static bool hasTurnToEnd(VM&);
    JS_EXPORT_PRIVATE static void willLeaveToOtherThread(VM&, JSCell* error);
    void inheritTurns(JSCell* failed, JSCell* endedStarter);
    JS_EXPORT_PRIVATE static bool shouldDefer(VM&, JSCell* error);
    // The cells are the errors and whatever else has to stay alive. The function is called on this thread, and can be destroyed on any.
    JS_EXPORT_PRIVATE static void defer(JSGlobalObject*, Vector<JSCell*>&&, Function<void()>&& judge);
    // For the end of a test. False if there is nothing to wait for.
    JS_EXPORT_PRIVATE static bool tryCallWhenJudged(JSGlobalObject*, Function<void()>&&);
    // For an exit, or wherever else a later task is too late. The first blocks and runs script, and the second only prints.
    // If it runs reactions it keeps to the deadlines, and otherwise it only waits for a moment.
    JS_EXPORT_PRIVATE static void judgeAllNow(VM&, bool runsReactions);
    JS_EXPORT_PRIVATE static void warnOfAll(VM&);

    // For the monitor, which keeps the deadlines. It looks without its lock.
    bool isAny() const { return m_numberWatched.load(); }
    MonotonicTime timeToLook() const { return m_timeToLook.load(); }
    void look();

    void willDestroyVMs();
    void forEachCell(const ScopedLambda<void(JSCell*)>&);
    using Warnings = Vector<std::pair<JSCell*, String>>;

private:
    static DeferredErrors* of(VM&);
    void addPassedOn(JSCell*, const ThreadTurns&, MonotonicTime expiry);
    void start(JSGlobalObject*, ThreadDeferral&, const ThreadTurns&, Vector<JSCell*>&&);
    void run(VM&, ThreadDeferral&);
    // Prints its errors if its thread has not got to them. It may still do so.
    void stopWatching(ThreadDeferral&);
    void remove(ThreadDeferral&);
    bool hasUnhandled(ThreadDeferral&);
    Vector<Ref<ThreadDeferral>> all();
    Vector<Ref<ThreadDeferral>> errors();

    Lock m_lock;
    std::atomic<unsigned> m_numberWatched { 0 };
    std::atomic<MonotonicTime> m_timeToLook { MonotonicTime::infinity() };
    ListHashSet<Ref<ThreadDeferral>> m_all;
    // The turns that an error had on the thread that it has left. The keys can be dead.
    HashMap<JSCell*, std::pair<ThreadTurns, MonotonicTime>> m_passedOn;
    unsigned m_sizeToPruneAt { 0 };
};

} // namespace JSC
