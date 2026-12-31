/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/DeferredWorkTimer.h>
#include <JavaScriptCore/SlotVisitorMacros.h>
#include <JavaScriptCore/ThreadParker.h>
#include <JavaScriptCore/ThreadTurns.h>
#include <JavaScriptCore/VMGroup.h>
#include <wtf/Deque.h>
#include <wtf/DoublyLinkedList.h>
#include <wtf/HashMap.h>
#include <wtf/Threading.h>
#include <wtf/TriState.h>

namespace JSC {

class Exception;
class JSPromise;
class StackFrame;
class ThreadCarrierPool;
class ThreadMailbox;

// A thread's wait for something that another thread does. Either the thread sleeps, or it has a promise that keeps its event
// loop alive. Whoever takes a waiter out of its queue wakes it.
class ThreadWaiter final : public ThreadSafeRefCounted<ThreadWaiter>, public DoublyLinkedListNode<ThreadWaiter> {
    WTF_MAKE_TZONE_ALLOCATED(ThreadWaiter);
public:
    static Ref<ThreadWaiter> createSync(VM& vm) { return adoptRef(*new ThreadWaiter(vm)); }

    // The continuation runs as a task of this thread. The promise and the cells stay alive until then.
    using Continuation = Function<void(JSGlobalObject*, JSPromise*)>;
    static Ref<ThreadWaiter> createAsync(VM&, JSPromise*, Vector<JSCell*>&&, Continuation&&);

    ~ThreadWaiter();

    VM& vm() const { return m_vm; }
    // Woken, but yet to be unparked. No safepoint may come in between: one that is terminated spins until then.
    struct Sleepers : Vector<ThreadParker*, 16> {
        void unpark();
    };
    // False if nothing is going to come of it, because the thread has been terminated or the realm is gone.
    bool wake(Sleepers* = nullptr);

    using Result = ThreadParker::Result;
    // With Terminated, and only then, an exception has been thrown.
    Result sleep(MonotonicTime deadline = MonotonicTime::infinity());
    // The two halves of that, around ThreadParker::park(). The first is false if it has been woken, and the second is for a park that was not.
    bool tryFallAsleep();
    bool tryStopSleeping(VM&);
    // Sleeps for at most that long. True if it has not been woken and never will be, because every thread of the group is
    // waiting for another. May throw termination.
    bool sleepAndFindDeadlock(Seconds);
    // In front of a sleep. Keeps the other Threads of the VM waiting until it is woken, or at most until then.
    void waitWithoutSwitch(MonotonicTime deadline);

private:
    friend class JSThread;
    friend class ThreadMailbox;
    friend class WTF::DoublyLinkedListNode<ThreadWaiter>;

    explicit ThreadWaiter(VM&);
    void takeTicket();
    bool scheduleContinuation();

    enum class State : uint8_t { Awake, Sleeping, KeepingCarrier, Woken };
    std::atomic<State> m_state { State::Awake };
    bool m_isInMailbox { false };
    bool m_hasDeadline { false };
    VM& m_vm;
    ThreadParker* m_parker { nullptr };
    // It is in the mailbox of a Thread that has no event loop, or else it has a ticket.
    RefPtr<ThreadMailbox> m_mailbox;
    ThreadWaiter* m_prev { nullptr };
    ThreadWaiter* m_next { nullptr };
    JSPromise* m_promise { nullptr };
    Vector<JSCell*> m_cells;
    DeferredWorkTimer::WeakTicket m_ticket;
    Continuation m_continuation;
};

// A Thread stays alive for an answer from the event loop of another. None comes if that one joins it, or joins one that does.
class AwaitedAnswer final : public ThreadSafeRefCounted<AwaitedAnswer> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(AwaitedAnswer);
public:
    // Any thread may call these. The first is not used for the root VM. The second is called at most once.
    using FindThread = Function<JSThread*()>;
    using GiveUp = Function<void()>;
    JS_EXPORT_PRIVATE static Ref<AwaitedAnswer> add(VM&, VM& vmOfAnswerer, FindThread&&, GiveUp&&);
    JS_EXPORT_PRIVATE ~AwaitedAnswer();

    bool isOver() const { return m_isOver.load(); }
    // From any thread that has a reference. False if it was over.
    JS_EXPORT_PRIVATE bool tryEnd();
    static Vector<Ref<AwaitedAnswer>> allOf(ThreadMailbox&);

    // Behind a read-modify-write, so that either this or add() sees the other. A join of the asker by asyncJoin() is not found.
    static void willWaitInJoin(JSThread* joined)
    {
        if (s_numberInUse.load()) [[unlikely]]
            giveUpThoseThatCannotCome(joined);
    }

private:
    AwaitedAnswer(VM& vmOfAnswerer, FindThread&&, GiveUp&&);
    static void giveUpThoseThatCannotCome(JSThread* joined);
    void giveUpIfAnswererJoins(JSThread* asker);

    static std::atomic<unsigned> s_numberInUse;

    std::atomic<bool> m_isOver { false };
    // The asker's, which has this one until it is over.
    RefPtr<ThreadMailbox> m_mailbox;
    VM& m_vmOfAnswerer;
    const FindThread m_findAnswerer;
    const GiveUp m_giveUp;
};

class ThreadWaiterQueue {
public:
    bool isEmpty() const { return m_waiters.isEmpty(); }
    size_t size() const { return m_waiters.size(); }
    void append(Ref<ThreadWaiter>&& waiter) { m_waiters.append(WTF::move(waiter)); }
    bool remove(ThreadWaiter&);
    unsigned wake(unsigned count = UINT_MAX, ThreadWaiter::Sleepers* = nullptr);

private:
    Deque<Ref<ThreadWaiter>> m_waiters;
};

// A thread's reactions to promises that other threads have settled. See ThreadReactions.
class ThreadDeliveries {
public:
    explicit ThreadDeliveries(Lock& lock)
        : m_lock(lock)
    {
    }

    static ThreadDeliveries* ofCurrentThread(VM&);

    // These two are used under the lock. True if the caller has to see to a task for run().
    bool add(JSCell*, ThreadTurn*);
    const Deque<JSCell*>& cells() const { return m_cells; }
    bool areDue() const { return m_areDue.load(); }
    bool hasOneNotAfter(uint32_t number);

    void run(VM&, bool performsCheckpoint = true);
    // Ahead of that task.
    void take(VM&);
    // Under the lock. Returns how many there were.
    size_t drop() { return std::exchange(m_cells, { }).size(); }

    // Under the lock, for the checks of failures among the tasks of its mailbox. The second is for when the last task is taken.
    void addPartForTask(ThreadTurn&);
    void takePartsOfTasks();

    // Meanwhile its thread has no part in any ThreadTurn.
    void willWait();
    void didWait() { m_isWaiting.store(false, std::memory_order_relaxed); }

    TurnsOfThread turns;

private:
    void queueJobs(VM&, Locker<Lock>&);

    Lock& m_lock;
    Deque<JSCell*> m_cells;
    // Of those in m_cells, or a smaller one. They need not be in order.
    uint64_t m_oldestNumber { 0 };
    // A part in the turns that have sent them.
    ThreadTurns m_parts;
    ThreadTurns m_partsOfTasks;
    std::atomic<bool> m_areDue { false };
    std::atomic<bool> m_isWaiting { false };
    std::atomic<bool> m_mayHavePartsOfTasks { false };
};

// Runs the JSThreads of a VMGroup, many on each ThreadCarrier.
class ThreadScheduler {
    WTF_MAKE_NONCOPYABLE(ThreadScheduler);
    WTF_MAKE_TZONE_ALLOCATED(ThreadScheduler);
public:
    // What an embedder with an event loop of its own provides. The VM is the calling thread's, and its API lock is held.
    class Client {
        WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Client);
    public:
        virtual ~Client() = default;

        // All of a native thread's life happens inside this call. It has no VM yet. It need not call the body.
        virtual void runNativeThread(const ScopedLambda<void()>& body) { body(); }
        virtual void didCreateVM(VM&, JSGlobalObject*) { }
        virtual void willDestroyVM(VM&) { }
        // It may be waiting in the middle of a call to JavaScript.
        virtual void releaseMemoryOfIdleThread(VM&) { }
        // Around the work that a stopped thread, the root's included, does for the collector. What it calls in between can be
        // about any VM of the group, and must find the thread-local variables of a thread that has none. The calls do not nest.
        virtual void willActAsCollector() { }
        virtual void didActAsCollector() { }

        // On the thread that calls `new Thread` while there is none. Each call is followed by one of didFinishThreads().
        virtual void willStartThreads(VM&, JSGlobalObject*) { }
        // On any thread.
        virtual void didFinishThreads() { }
        // That is also called when all Threads are dormant. This takes it back, on any thread and under locks.
        virtual void didWakeDormantThreads() { }
        // These two are for the root VM's thread. The first is about what no Thread counts as its work, such as I/O that one has left behind.
        virtual bool mayWakeThreadByItself() { return false; }
        // In a task. Nothing but a Thread can make it run script again.
        virtual bool onlyWaitsForThreads(VM&) { return false; }
        virtual void reportDeadlock(VM&, const String&) { }

        // See DeferredErrors. Whether a report now would end the process, or whatever else the group is.
        // One that is indeterminate waits as long as a fatal one, but does not make an exit fail.
        virtual TriState wouldErrorBeFatal(JSGlobalObject*, bool /* isRejection */) { return TriState::False; }
        virtual bool runsTests() { return false; }
        // On any thread, under locks. Whether somebody outside of the process may be waiting for a Thread. See "Backlogs" in Threads.md.
        virtual bool mayAnswerRequests() { return Options::jsThreadsAnswerRequests(); }
        // Likewise, for an embedder that says no to that. It differs from the last answer if input has come from outside since.
        virtual uint32_t versionOfInput() { return 0; }
        // On the thread of any VM.
        virtual bool isInTimer() { return false; }
        // On any thread. Whether Threads have reported errors that the root has yet to take.
        virtual bool hasErrorsForTestRunner() { return false; }
        // Whether a join by the root would hold up an error. If indeterminate, it is only warned of when no Thread has work.
        virtual TriState mayJoinHoldUpError(JSGlobalObject*) { return TriState::False; }
        // The pending work that the function adds is the realm's, not that of a part of the program which can be disposed of.
        virtual void callForWholeRealm(JSGlobalObject*, const ScopedLambda<void()>& function) { function(); }

        // The client's own copy, which is kept up to date when the stack changes.
        virtual StackBounds* stackBoundsOfCurrentThread() { return nullptr; }
        virtual void willRunThread(VM&) { }
        struct State {
            // Changes when script starts something that needs the event loop, or that has to be closed when its Thread ends.
            uint64_t ofEventLoop;
            // Apart from microtasks.
            bool needsCheckpoint;
        };
        JS_EXPORT_PRIVATE virtual State state(VM&);
        // Ends a turn of a Thread outside the event loop. A termination may be pending.
        JS_EXPORT_PRIVATE virtual void performCheckpoint(VM&);
        // What has been started so far is the current Thread's. A client that returns something keeps that apart from what other Threads
        // start, waits only in waitForEvents(), and wakes the Thread with ring(). Otherwise the Threads of a VM have one loop.
        // After such a loop has run, the Thread ends or claims it again, before any script or other Thread of the VM runs.
        virtual void* claimEventLoop(VM&, ThreadMailbox&) { return nullptr; }
        // Whether the current Thread has something that another might wait for without parking. Its time slice is longer then.
        virtual bool holdsForeignLock(VM&) { return false; }
        // Null stands for one that nobody has claimed, as the current one is again after runEventLoop().
        virtual void switchToEventLoop(VM&, void*) { }
        // Rings once when there is an event. A client that has these can give waitForEvents() a pointer in place of a descriptor.
        JS_EXPORT_PRIVATE virtual bool tryWatch(intptr_t descriptor, ThreadMailbox&);
        JS_EXPORT_PRIVATE virtual void stopWatching(intptr_t descriptor);
        // Returns when nothing keeps the loop alive or the VM has been terminated.
        JS_EXPORT_PRIVATE virtual void runEventLoop(VM&);
        // Calls the function, in which other Threads use the VM. Such calls need not return in order. The frames may be moved
        // meanwhile, and the values that are given to `keep` stay alive.
        virtual void setThreadAside(VM&, const ScopedLambda<void(JSValue)>& /* keep */, const ScopedLambda<void()>& function) { function(); }
        // With assertions, on both sides of every switch, also of those that do without setThreadAside().
        virtual void assertIsAtRest(VM&) { }
        JS_EXPORT_PRIVATE virtual void didTerminateThread(VM&);
        // On any thread, for the VM of another. runEventLoop() has to notice even if it is waiting for events.
        JS_EXPORT_PRIVATE virtual void didRequestTermination(VM&);
        // For a client that calls resumeThread().
        virtual JSGlobalObject* realmToResumeIn(VM&) { return nullptr; }
        // For a client that calls requestThread() or resumeThread(). The function has to call willUseEventLoop().
        virtual JSObject* functionOfRequestedThread(VM&) { return nullptr; }
        // The ID of an earlier Thread of the VM whose objects the current one has taken over. Otherwise its own, or 0.
        virtual uint64_t inheritedOwner(VM&) { return 0; }
        // On any thread, for any VM. Its event loop has to call the function in a task, and to stay alive for that.
        JS_EXPORT_PRIVATE virtual void postTask(VM&, void (*)(VM&));
        // tryPostToOwner() may be called for the current Thread.
        virtual void willTakeTasks(VM&) { }
        // On any thread. As a task of that Thread of the VM, or of one that inherits its objects if it has ended. 0 is the root's.
        virtual bool tryPostToOwner(VM&, uint64_t /* threadID */, Function<void()>&&) { return false; }
        // On the root VM's thread.
        JS_EXPORT_PRIVATE virtual void reportUncaughtException(JSGlobalObject*, Exception*);
        // join() returns the promise, whose rejection the current thread has just tracked as unhandled.
        // Also for one from asyncJoin() on the root that has no handler, and may be about to reject.
        virtual void didJoinRejectedPromise(VM&, JSPromise*) { }
        // Whether the client drops the work of a ticket that the current thread has taken in this async context.
        virtual bool dropsWorkOf(JSGlobalObject*, JSValue /* asyncContext */) { return false; }
    };

    explicit ThreadScheduler(VMGroup&);
    ~ThreadScheduler();

    // Before the first thread starts.
    void setClient(std::unique_ptr<Client>&& client) { m_client = WTF::move(client); }
    Client& client() const { return *m_client; }

    ThreadCarrierPool& pool() const { return *m_pool; }

    // From any thread, for a VM that has been given a task while no Thread runs its event loop.
    // Each call is followed by one of Client::didFinishThreads(), unless the threads are shut down first.
    JS_EXPORT_PRIVATE void resumeThread(VM&);
    // From any thread. Starts a Thread on that VM, whatever its others are doing. The caller then wakes an event loop that blocks on its descriptor.
    // It is followed by Client::didFinishThreads() as resumeThread() is.
    JS_EXPORT_PRIVATE static void requestThread(VM&);
    // Once, on a thread without a VM. Never, if the system refuses to watch the descriptor.
    JS_EXPORT_PRIVATE static void callWhenReadable(int descriptor, Function<void()>&&);
    // For what Client::state() does not show.
    JS_EXPORT_PRIVATE static void willUseEventLoop(VM&);
    // Lets tryGiveEventLoopTo() find the current Thread until it ends, unless it can still move to another VM.
    JS_EXPORT_PRIVATE static void listAsOwner(VM&);
    // On its VM. The Thread claims one as soon as it is between turns. False if it is not listed.
    JS_EXPORT_PRIVATE static bool tryGiveEventLoopTo(VM&, uint64_t threadID);
    // True if another Thread of the VM may have made it in a turn that has not ended. The rejection is tracked again there, after that turn.
    JS_EXPORT_PRIVATE static bool tryLeaveRejectionToMaker(VM&, JSPromise*);
    // The current Thread has something that belongs to the VM, or to its native thread.
    JS_EXPORT_PRIVATE static void keepCurrentThreadOnVM(VM&);
    // The same, and names the owner as a Lock names its holder. No two VMs have an owner in common.
    JS_EXPORT_PRIVATE static uint64_t becomeOwner(VM&);
    // For an owner of this VM.
    JS_EXPORT_PRIVATE static bool actsForOwner(VM&, uint64_t owner);
    static uint64_t becomeOwnerThatTakesTasks(VM&);
    // From any thread, for what that has returned. False if the client cannot.
    static bool tryPostToOwner(VM&, uint64_t owner, Function<void()>&&);
    // Parks until the descriptor, unless it is -1, can be read, or until ring(), resumeThread() or a termination, which is not thrown.
    // False if the caller keeps no Thread waiting, and had better block on the descriptor itself.
    // Between turns it runs tasks of the engine. One that is terminated leaves the exception for the caller to take.
    JS_EXPORT_PRIVATE static bool waitForEvents(VM&, intptr_t descriptor, Seconds timeout);
    // From any thread. Ends the current or the next waitForEvents().
    JS_EXPORT_PRIVATE static void ring(ThreadMailbox&);
    // For an event loop that has nothing left. If the Thread's function is still awaiting, it has to wait all the same, and keeps nothing alive meanwhile.
    JS_EXPORT_PRIVATE static bool isStillAwaiting(VM&);
    enum class UnrefedWork : uint8_t { None, Some, OpenHandles };
    JS_EXPORT_PRIVATE static void waitWhileDormant(VM&, UnrefedWork, const ScopedLambda<void()>& wait);
    JS_EXPORT_PRIVATE bool areAllThreadsDormant() const;
    // From any thread, between queuing the Thread's work and waking it through its descriptor. It ends the waitForEvents() of a dormant one.
    JS_EXPORT_PRIVATE static void willWake(ThreadMailbox&);
    JS_EXPORT_PRIVATE static bool hasOtherThreads(VM&);
    // Unlike Heap::isDeferred(), not for what the VM's other Threads have deferred.
    JS_EXPORT_PRIVATE static bool currentThreadDefersCollections(VM&);
    // Lets the other Threads of the VM run until none has deferred collections, or throws. A Thread has to call it before it touches
    // the HeapProfiler, and must not run script between this and the snapshot.
    JS_EXPORT_PRIVATE static void prepareForHeapSnapshot(JSGlobalObject*);
    // In front of waitForEvents(), for a timer that any event loop of the VM can fire. It ends one wait. False if it is left to the caller.
    JS_EXPORT_PRIVATE static bool trySetTimerOfVM(VM&, Seconds);
    // In Client::setThreadAside(), for a Thread that join() runs no other on. By then it gets the VM back, and looks for a termination.
    JS_EXPORT_PRIVATE static void stayAsideUntil(VM&, MonotonicTime, const ScopedLambda<void()>&);
    // For calls that would wait for each other anyway. However many there are, one helper makes them, in order. It has to live forever.
    // Those of Threads that have been terminated meanwhile are left out.
    class Lane {
        friend class ThreadScheduler;
        bool tryRun(Function<void()>&&, MonotonicTime& busySince, size_t& length);

        Lock m_lock;
        Deque<Function<void()>> m_functions;
        // Of the current function. Zero without a helper.
        MonotonicTime m_start;
    };
    // hasOtherThreads(), for code that is also reached where no script could run.
    JS_EXPORT_PRIVATE static bool mayLetOtherThreadsRunHere(VM&);
    // Parks while a thread without a VM calls the function. False if there is no such thread.
    // It keeps its turn if the call is over within the patience.
    JS_EXPORT_PRIVATE static bool tryRunElsewhere(VM&, const ScopedLambda<void()>&, Seconds patience = { }, Lane* = nullptr);
    // For a thread without a VM whose last use of the group this is. The Thread and the program can end before it returns.
    void unparkFromHelper(ThreadParker&);
    // Lets the other Threads of the VM run. May throw termination.
    JS_EXPORT_PRIVATE static void sleep(VM&, Seconds);
    // For native frames that may hold ThreadLocks, with no JavaScript below them to tell so.
    JS_EXPORT_PRIVATE static void waitWithLocksSetAside(VM&, const ScopedLambda<void()>& wait);

    // The failure is an uncaught exception, unless the thread has been joined when its starter's event loop comes to it.
    void threadDidFail(JSThread*);
    // A joiner only hears of it when the thread ends, which one with a server never does.
    void watchUnfinishedFailure(JSThread*);
    static void checkFailure(VM&, JSThread*);
    void leaveFailureToRoot(JSThread*, bool isUncaught);
    // On the root VM's thread. False if there was none.
    JS_EXPORT_PRIVATE bool checkFailedThread(VM&, bool mayDefer = true);
    // The same for one that its starter has found uncaught.
    bool checkUncaughtFailure(VM&);
    // From any thread. Such a one counts until the root has finished reporting it.
    bool hasUncaughtFailure() const { return m_numberOfUncaughtFailures.load(); }
    // The root takes them in order.
    uint64_t numberOfUncaughtFailuresAdded() const { return m_numberOfUncaughtFailuresAdded.load(); }
    uint64_t numberOfUncaughtFailuresTaken() const { return m_numberOfUncaughtFailuresTaken.load(); }
    // For Client::reportUncaughtException(): the thread that has failed.
    JSThread* reportedThread() const { return m_reportedThread; }
    // For Client::reportUncaughtException(), if nothing handles the failure. May throw termination.
    JS_EXPORT_PRIVATE void willPrintFatalError(VM&);
    // For the monitor. Returns when to call it again.
    MonotonicTime askRootToLookAtFailures(MonotonicTime now, bool threadsKeepRootAlive);
    // On the root VM's thread, also in the middle of a wait. Warns of those that a blocked thread keeps from being reported.
    void lookAtFailuresIfAsked(VM&, bool rootWaitsWithoutEnd);

    // From any thread. The running threads end as soon as they can, and no other starts until they have.
    // A requested Thread that has been made counts as started, and may run until its VM is terminated.
    JS_EXPORT_PRIVATE void terminateThreads();
    // From before the first of them is interrupted until the last has ended.
    JS_EXPORT_PRIVATE bool isTerminatingThreads() const;
    // On the root VM's thread, which checks failed threads meanwhile. False if that VM has been asked to terminate.
    JS_EXPORT_PRIVATE bool waitUntilNoThreadRuns(bool runsReactions = true);
    // No Thread starts until it returns. One that the client has requested would not be terminated, and might never end.
    JS_EXPORT_PRIVATE void terminateThreadsAndWait();

    // On the root VM's thread. Terminates the threads and returns when each has been through Client::willDestroyVM().
    // The root VM's destructor does it too.
    JS_EXPORT_PRIVATE void shutDownThreads();

    // See ThreadReactions.
    void deliverToRoot(JSCell*, ThreadTurn*);
    ThreadDeliveries& deliveriesOfRoot() { return m_deliveries; }
    DeferredErrors& deferredErrors() { return m_deferredErrors; }
    // They run no JavaScript, and leave `stack` to be made by whoever reads it.
    static String describeError(JSGlobalObject*, JSValue, const Vector<StackFrame>& otherFrames, bool hasFrames = true);
    static String describeFailure(VM&, JSThread*);
    // Queues the jobs of the current thread's reactions now, and not in a task.
    JS_EXPORT_PRIVATE static void takeDeliveries(VM&);
    static bool hasDueDeliveries(VM&);
    // On the root VM's thread. Those without open handles or a blocked joiner end as if their functions had not returned a promise, which unlike a termination leaves their carriers usable.
    JS_EXPORT_PRIVATE void endDormantThreads();
    void warnOfFailuresBehindDeadlock(VM&);
    bool hasUnreportedFailure();
    // Unref'd work keeps a join that waits for the root's own jobs from being found as a deadlock.
    void watchJoinOfRoot(bool onlyIfAllAreDormant);
    void stopWatchingJoinOfRoot() { m_watchesJoinOfRoot.store(false); }
    // On the root, before the Threads are terminated. Their starters get as long to join them as other threads get to handle an error.
    JS_EXPORT_PRIVATE static void reportAllFailures(VM&);

    void didLeaveGarbage();
    void destroyThreads();
    void waitForDestroyedThreads();

    // Atomics.wait on a property: the object, and the address of the name or an odd number for an index. A waiter keeps both alive.
    using PropertyKey = std::pair<JSCell*, uint64_t>;
    void addPropertyWaiter(const PropertyKey&, Ref<ThreadWaiter>&&);
    bool removePropertyWaiter(const PropertyKey&, ThreadWaiter&);
    unsigned wakePropertyWaiters(const PropertyKey&, unsigned count);

    DECLARE_VISIT_AGGREGATE;

private:
    struct Failure {
        JSThread* thread;
        bool isUncaught;
    };

    void judgeFailureOnRoot(VM&, Failure);

    struct WatchedFailure : Failure {
        // Null once it is up to the root.
        JSThread* starter;
        bool hasWarned { false };
    };
    bool forgetHandledFailures() WTF_REQUIRES_LOCK(m_lock);
    void replaceWatchedFailure(JSThread*, const WatchedFailure&) WTF_REQUIRES_LOCK(m_lock);

    struct UnfinishedFailure {
        JSThread* thread;
        MonotonicTime timeToWarn;
    };
    bool forgetFinishedFailures(JSThread* reported = nullptr) WTF_REQUIRES_LOCK(m_lock);

    VMGroup& m_group;
    std::unique_ptr<Client> m_client;
    const std::unique_ptr<ThreadCarrierPool> m_pool;
    // destroyThreads() waits until there is none.
    std::atomic<unsigned> m_numberOfWakingHelpers { 0 };

    Lock m_deliveriesLock;
    ThreadDeliveries m_deliveries { m_deliveriesLock };
    DeferredErrors m_deferredErrors { m_group };
    std::atomic<bool> m_isRootWaitingForAllThreads { false };

    Lock m_lock;
    Deque<Failure> m_failures WTF_GUARDED_BY_LOCK(m_lock);
    std::atomic<unsigned> m_numberOfUncaughtFailures { 0 };
    std::atomic<uint64_t> m_numberOfUncaughtFailuresAdded { 0 };
    std::atomic<uint64_t> m_numberOfUncaughtFailuresTaken { 0 };
    JSThread* m_reportedThread { nullptr }; // Only for the root VM's thread.

    // Those that no event loop has come to, as far as there is room.
    std::array<WatchedFailure, 16> m_watchedFailures WTF_GUARDED_BY_LOCK(m_lock) { };
    std::array<UnfinishedFailure, 16> m_unfinishedFailures WTF_GUARDED_BY_LOCK(m_lock) { };
    // Zero while none is watched.
    std::atomic<MonotonicTime> m_timeToLookAtFailures { };
    std::atomic<bool> m_watchesJoinOfRoot { false };
    bool m_warnsOfJoinOnlyIfAllAreDormant { false };
    std::atomic<bool> m_isAskedToLookAtFailures { false };
    std::atomic<bool> m_hasTaskToLookAtFailures { false };
    // Only for the root VM's thread. The looks in a row between which no Thread has run.
    unsigned m_numberOfQuietLooks { 0 };
    unsigned m_numberOfLooksAtJoinOfDormantThread { 0 };
    uint32_t m_switchesAtLastLook { 0 };

    struct PropertyWaiters {
        // So that a notify that nobody waits for writes nothing here. Waiting and notifying are ordered by the object's lock.
        std::atomic<bool> isEmpty { true };
        Lock lock;
        HashMap<PropertyKey, ThreadWaiterQueue> queues WTF_GUARDED_BY_LOCK(lock);
    };
    PropertyWaiters& waitersFor(const PropertyKey& key) { return m_propertyWaiters[PtrHash<JSCell*>::hash(key.first) % m_propertyWaiters.size()]; }
    std::array<PropertyWaiters, 64> m_propertyWaiters;
};

} // namespace JSC
