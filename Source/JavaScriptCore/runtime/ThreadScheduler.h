/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/DeferredWorkTimer.h>
#include <JavaScriptCore/SlotVisitorMacros.h>
#include <JavaScriptCore/VMGroup.h>
#include <wtf/Deque.h>
#include <wtf/HashMap.h>
#include <wtf/Threading.h>

namespace JSC {

class Exception;
class JSPromise;

// A thread's wait for something that another thread does. Either the thread sleeps, or it has a promise that keeps its event
// loop alive. Whoever takes a waiter out of its queue wakes it.
class ThreadWaiter final : public ThreadSafeRefCounted<ThreadWaiter> {
    WTF_MAKE_TZONE_ALLOCATED(ThreadWaiter);
public:
    static Ref<ThreadWaiter> createSync(VM& vm) { return adoptRef(*new ThreadWaiter(vm)); }

    // The continuation runs as a task of this thread. The promise and the cells stay alive until then.
    using Continuation = Function<void(JSGlobalObject*, JSPromise*)>;
    static Ref<ThreadWaiter> createAsync(VM&, JSPromise*, Vector<JSCell*>&&, Continuation&&);

    VM& vm() const { return m_vm; }
    // False if nothing is going to come of it, because the thread has been terminated or the realm is gone.
    bool wake();

    enum class Result : uint8_t { Woken, TimedOut, Terminated };
    // With Terminated, and only then, an exception has been thrown.
    Result sleep(MonotonicTime deadline = MonotonicTime::infinity());
    // Sleeps for at most that long. True if it has not been woken and never will be, because every thread of the group is
    // waiting for another. May throw termination.
    bool sleepAndFindDeadlock(Seconds);

private:
    friend class ThreadScheduler;

    explicit ThreadWaiter(VM& vm)
        : m_vm(vm)
    {
    }

    VM& m_vm;
    std::atomic<bool> m_isWoken { false };
    bool m_looksForDeadlock { false };
    DeferredWorkTimer::WeakTicket m_ticket;
    Continuation m_continuation;
};

class ThreadWaiterQueue {
public:
    bool isEmpty() const { return m_waiters.isEmpty(); }
    void append(Ref<ThreadWaiter>&& waiter) { m_waiters.append(WTF::move(waiter)); }
    bool remove(ThreadWaiter&);
    unsigned wake(unsigned count = UINT_MAX);

private:
    Deque<Ref<ThreadWaiter>> m_waiters;
};

// Runs the JSThreads of a VMGroup. A native thread keeps its VM for good, because the VM's heap has cells that outlive the
// JSThread and that have to be destroyed on that thread. Between two JSThreads it sleeps, and sweeps after full collections.
class ThreadScheduler {
    WTF_MAKE_NONCOPYABLE(ThreadScheduler);
    WTF_MAKE_TZONE_ALLOCATED(ThreadScheduler);
public:
    // What an embedder with an event loop of its own provides. The VM is the calling thread's, and its API lock is held.
    class Client {
        WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Client);
    public:
        virtual ~Client() = default;

        // All of a native thread's life happens inside this call. It has no VM yet. If the body is not called, join() throws.
        virtual void runNativeThread(const ScopedLambda<void()>& body) { body(); }
        virtual void didCreateVM(VM&, JSGlobalObject*) { }
        virtual void willDestroyVM(VM&) { }
        // It may be waiting in the middle of a call to JavaScript.
        virtual void releaseMemoryOfIdleThread(VM&) { }
        // Around the work that a stopped thread, the root's included, does for the collector. What it calls in between can be
        // about any VM of the group, and must find the thread-local variables of a thread that has none. The calls do not nest.
        virtual void willActAsCollector() { }
        virtual void didActAsCollector() { }

        // On the thread that calls `new Thread`. Each call is followed by one of didFinishThread().
        virtual void willStartThread(VM&, JSGlobalObject*) { }
        // Calls the thread's function, and returns when nothing keeps the thread alive or it has been terminated.
        JS_EXPORT_PRIVATE virtual void runThread(VM&, JSGlobalObject*, const ScopedLambda<void()>& callFunction);
        // Gets the root VM, without its lock, for a thread whose body was not called.
        virtual void didFinishThread(VM&) { }
        // On any thread, for the VM of another. runThread() has to notice even if it is waiting for events.
        JS_EXPORT_PRIVATE virtual void didRequestTermination(VM&);
        // For a client that calls resumeThread().
        virtual JSGlobalObject* realmToResumeIn(VM&) { return nullptr; }
        // On any thread, for any VM. Its event loop has to call checkFailedThread() in a task, and to stay alive for that.
        JS_EXPORT_PRIVATE virtual void scheduleCheckOfFailedThread(VM&);
        // On the root VM's thread.
        JS_EXPORT_PRIVATE virtual void reportUncaughtException(JSGlobalObject*, Exception*);
    };

    explicit ThreadScheduler(VMGroup&);
    ~ThreadScheduler();

    // Before the first thread starts.
    void setClient(std::unique_ptr<Client>&& client) { m_client = WTF::move(client); }
    Client& client() const { return *m_client; }

    uint64_t takeThreadID() { return ++m_lastThreadID; }
    bool tryStart(VM&, JSThread*);
    // From any thread, for a VM that has been given a task after its JSThread ended. It gets one whose function does nothing.
    // Each call is followed by one of Client::didFinishThread(), unless the threads are shut down first.
    JS_EXPORT_PRIVATE void resumeThread(VM&);

    // The failure is an uncaught exception, unless the thread has been joined when its starter's event loop comes to it.
    void threadDidFail(JSThread*);
    // False if there was none for this VM.
    JS_EXPORT_PRIVATE bool checkFailedThread(VM&);
    // For Client::reportUncaughtException(), if nothing handles the failure. May throw termination.
    JS_EXPORT_PRIVATE void willPrintFatalError(VM&);

    // From any thread. The running threads end as soon as they can, and no other starts until they have.
    JS_EXPORT_PRIVATE void terminateThreads();
    bool isTerminating() const { return m_isTerminating.load(); }
    // On the root VM's thread, which checks failed threads meanwhile. False if that VM has been asked to terminate.
    JS_EXPORT_PRIVATE bool waitUntilNoThreadRuns();

    // On the root VM's thread. Terminates the threads and returns when each has been through Client::willDestroyVM().
    // The root VM's destructor does it too.
    JS_EXPORT_PRIVATE void shutDownThreads();

    bool areOtherThreadsBlocked(VM&);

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
    struct Runner;
    void run(Runner&);
    void resume(Runner&, VM&);
    void runJob(Runner&, VM&, JSThread*);
    void didFailToRun(Runner&);
    void waitUntilFewRunnersAreStarting();
    void retire(Runner&);
    void didFinishJob(VM&);
    bool hasRunnerWithJob() const;

    struct Failure {
        JSThread* thread;
        VM* checker;
        bool isUncaught;
    };
    VM& addFailure(JSThread*, bool isUncaught);

    VMGroup& m_group;
    std::unique_ptr<Client> m_client;
    std::atomic<uint64_t> m_lastThreadID { 0 };
    std::atomic<bool> m_isTerminating { false };

    // Never held by a thread that is stopped for a collection.
    Lock m_lock;
    Condition m_runnerDidChangeState;
    Vector<std::unique_ptr<Runner>> m_runners;
    Vector<Runner*> m_idleRunners;
    unsigned m_numberOfRunningThreads { 0 };
    // A terminated thread leaves its event loop as it was, so its runner gets no other job.
    unsigned m_numberOfRetiredRunners { 0 };
    std::atomic<unsigned> m_numberOfStartingRunners { 0 };
    bool m_isShuttingDown { false };
    enum class Teardown : uint8_t { None, Clients, VMs };
    Teardown m_teardown { Teardown::None };
    unsigned m_numberOfRunnersReadyForDestruction { 0 };
    ThreadWaiterQueue m_waitersForAllThreads;
    Deque<Failure> m_failures;
    JSThread* m_reportedThread { nullptr }; // Only for the root VM's thread.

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
