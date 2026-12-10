/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/ThreadLocks.h>
#include <wtf/Condition.h>
#include <wtf/HashSet.h>
#include <wtf/Lock.h>
#include <wtf/ScopedLambda.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/Threading.h>
#include <wtf/text/AtomStringTable.h>

namespace JSC {

class JSThread;
class ThreadScheduler;
class VM;
class VMGroup;
struct ThreadRealmState;

namespace LLInt {
class PropertyCacheOfThread;
}

// What a VM has for being in a VMGroup.
class VMGroupMember {
    WTF_MAKE_NONCOPYABLE(VMGroupMember);
    WTF_MAKE_TZONE_ALLOCATED(VMGroupMember);
public:
    VMGroupMember(VM&, Ref<VMGroup>&&);
    ~VMGroupMember();

    VMGroup& group() const { return m_group.get(); }
    // Dense. The root VM has zero.
    unsigned index() const { return m_index; }

    // Thread.current. The root VM makes its own at the first use.
    JSThread* thread { nullptr };
    // Null in the root VM.
    std::unique_ptr<ThreadRealmState> realmState;
    std::unique_ptr<LLInt::PropertyCacheOfThread> propertyCacheOfInterpreter;

    // Set for good by ThreadScheduler::terminateThreads().
    std::atomic<bool> isTerminated { false };

    // What the thread sleeps on in a ThreadWaiter.
    Lock parkingLock;
    Condition parkingCondition;

    // What this thread has got out of the WeakRefs of other threads. It stays alive until this thread's job ends.
    class KeptWeakRefTargets {
    public:
        HashSet<JSCell*>& ofJob(uintptr_t weakRefVersion) LIFETIME_BOUND
        {
            if (std::exchange(m_weakRefVersion, weakRefVersion) != weakRefVersion)
                m_targets.clear();
            return m_targets;
        }

    private:
        HashSet<JSCell*> m_targets;
        uintptr_t m_weakRefVersion { 0 };
    };
    KeptWeakRefTargets keptWeakRefTargets;

    // For Symbol.for, by the hash of the key. The registry keeps them alive.
    std::array<WTF::SymbolImpl*, 64> recentRegisteredSymbols { };

    // The LazyProperty that this thread waits for another to initialize. Under EngineLock::Code.
    uintptr_t* awaitedLazyProperty { nullptr };

private:
    friend class VMGroup;

    VM& m_vm;
    const Ref<VMGroup> m_group;
    unsigned m_index { 0 };
    std::atomic<uint8_t> m_stoppedFor { 0 };
    std::atomic<bool> m_hasBeenInReach { false };
    bool m_isRunning { true };
    bool m_isConstructed { false };
    bool m_needsEpilogue { false };
    size_t m_bytesReported { 0 };
    // The registers and the stack, as they were when the thread stopped running.
    Vector<uintptr_t> m_conservativeRoots;
};

// The VMs whose threads share objects: one made by the embedder, the root, and one for each thread that it has started.
// With useJSThreads every VM is in one. See docs/Threads.md.
class VMGroup final : public ThreadSafeRefCounted<VMGroup> {
    WTF_MAKE_TZONE_ALLOCATED(VMGroup);
public:
    static Ref<VMGroup> create(VM& root) { return adoptRef(*new VMGroup(root)); }
    JS_EXPORT_PRIVATE ~VMGroup();

    // The VM whose API lock this thread took last. Null without useJSThreads.
    JS_EXPORT_PRIVATE static VM* currentVM();
    static VM* exchangeCurrentVM(VM*);

    VM& rootVM() const { return m_rootVM; }
    ThreadScheduler& scheduler() const { return *m_scheduler; }
    SharedStateLock& engineLock(EngineLock which) { return m_engineLocks[static_cast<unsigned>(which)]; }

    // Once true, stays true. Only the root's thread can see it change.
    bool hasThreads() const { return m_hasThreads; }
    void willStartFirstThread();

    // The VMs are running, unless the caller has stopped them.
    JS_EXPORT_PRIVATE Vector<VM*, 8> vms();

    // Calls the function while every other thread is at a poll or blocked, where it holds no lock and expects nothing of any
    // object. To the caller this is like a call to JavaScript: other threads can do anything before and after the function.
    JS_EXPORT_PRIVATE void runWithOtherThreadsStopped(VM&, const ScopedLambda<void()>&);
    bool currentThreadHasStoppedOthers() const
    {
        Thread* stopper = m_stopper.load(std::memory_order_relaxed);
        return stopper && stopper == &Thread::currentSingleton();
    }
    // Calls the function as the thread of each VM. The other threads must be stopped.
    JS_EXPORT_PRIVATE void actAsEachVM(const ScopedLambda<void(VM&)>&);

    // Whether the VM's thread, which must be the caller, has access to the heap.
    JS_EXPORT_PRIVATE bool isRunning(const VM&) const;

    // For Heap.
    void acquireAccess(VM&);
    void releaseAccess(VM&);
    void waitForCollector(VM&, const ScopedLambda<bool()>& isDone);
    bool reportAllocation(VM&);
    void stopForCollectionIfNecessary(VM&);
    void forEachStoppedStack(const ScopedLambda<void(std::span<uintptr_t>)>&);

    // For Collector, on its thread.
    void stopForPause(bool beginsCollection);
    void resumeAfterPause(bool endsCollection);
    bool needsFullCollection();
    size_t bytesAllowedPerCycle() const { return m_bytesAllowed.load(std::memory_order_relaxed); }

    // For LazyProperty. Under EngineLock::Code.
    struct LazyInitialization {
        uintptr_t* property;
        VM* vm;
        uintptr_t value;
    };
    Vector<LazyInitialization*> lazyInitializations;

    // For VMTraps. False if the thread has to try again at its next poll.
    bool stopAtPoll(VM&);

    // For VM.
    void didConstruct(VM&);
    void forgetStack(VM&);

    // The VMs point into each other's heaps, so they are destroyed together, one running at a time.
    void willDestroyAllVMs();
    void beginDestruction();
    void waitForOtherVMsToGetHere();
    void endDestruction(VMGroupMember&);
    void keepAtomStringTable(std::unique_ptr<AtomStringTable>&&);

private:
    friend class VMGroupMember;

    explicit VMGroup(VM&);

    // What may be done while a thread is stopped.
    static constexpr uint8_t forCollection = 1 << 0;
    static constexpr uint8_t forAnyChange = 1 << 1;

    void add(VMGroupMember&);
    void didStop(VMGroupMember&, uint8_t stoppedFor);
    void willRun(VMGroupMember&);
    void stopUntilResumed(VM&, uint8_t stoppedFor);
    void beginStop(uint8_t purpose) WTF_REQUIRES_LOCK(m_lock);
    // Returns a thread that did not stop in time, or null.
    VMGroupMember* waitForOtherThreads(Seconds patience);
    void resumeOtherThreads();
    void didFinishCollection();
    void runEpilogueIfNeeded(VM&);

    VM& m_rootVM;
    const std::unique_ptr<ThreadScheduler> m_scheduler;
    AtomStringTable* m_sharedAtomStringTable { nullptr };
    std::unique_ptr<AtomStringTable> m_ownedAtomStringTable;
    bool m_hasThreads { false };
    bool m_isBeingDestroyed { false };

    std::atomic<Thread*> m_stopper { nullptr };
    std::atomic<uint8_t> m_purposeOfStop { 0 };
    std::atomic<bool> m_didRequestCollection { false };
    std::atomic<bool> m_collectorHasResponded { false };
    std::atomic<size_t> m_bytesAllowed;
    size_t m_sizeAfterLastCollection { 0 };
    size_t m_sizeThatCallsForFullCollection;

    Lock m_lock;
    Condition m_threadDidStop;
    Condition m_stopDidEnd;
    Condition m_collectorMayStop;
    // Changes under m_lock, and not during a stop or a collection.
    Vector<VMGroupMember*> m_members;
    bool m_isCollecting { false };
    bool m_collectorWaitsToStop { false };
    // A collection does not begin before these have had their turn.
    unsigned m_numberOfVMsToAdd { 0 };
    unsigned m_numberOfThreadsToResume { 0 };

    Lock m_destructionLock;
    Condition m_destructionCondition;
    unsigned m_arrivalsDuringDestruction { 0 };

    // Written all the time, so away from what polls read.
    [[maybe_unused]] std::array<uint8_t, 64> m_padding;
    std::atomic<size_t> m_bytesAllocated { 0 };
    std::array<SharedStateLock, numberOfEngineLocks> m_engineLocks;
};

// Around a wait or a system call that can take long, so that other threads can collect in the meantime. Inside, nothing of
// the JavaScript heap may be used. Like a call to JavaScript, it lets other threads change anything. Does nothing without
// useJSThreads, on a thread without a VM, or inside another one.
class BlockingScope {
    WTF_MAKE_NONCOPYABLE(BlockingScope);
    WTF_FORBID_HEAP_ALLOCATION;
public:
    ALWAYS_INLINE BlockingScope()
    {
        if (threadsEnabled()) [[unlikely]]
            m_vm = enter();
    }

    ALWAYS_INLINE ~BlockingScope()
    {
        if (m_vm) [[unlikely]]
            leave(*m_vm);
    }

    JS_EXPORT_PRIVATE static VM* enter();
    JS_EXPORT_PRIVATE static void leave(VM&);

private:
    SuspendLocksScope m_suspendLocks;
    VM* m_vm { nullptr };
};

} // namespace JSC
