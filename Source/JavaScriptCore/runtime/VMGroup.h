/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/CodeInvalidation.h>
#include <JavaScriptCore/ExecutableMemoryHandle.h>
#include <JavaScriptCore/JSCJSValue.h>
#include <JavaScriptCore/RecentThreadLocals.h>
#include <JavaScriptCore/ThreadLocks.h>
#include <wtf/Condition.h>
#include <wtf/HashMap.h>
#include <wtf/HashSet.h>
#include <wtf/Lock.h>
#include <wtf/ScopedLambda.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/Threading.h>

namespace JSC {

class BlockDirectory;
class CodeInstaller;
class Heap;
class JSThread;
class MarkedBlock;
class OwnLastIndices;
class RetiredSlots;
class WatchpointSet;
struct AtomicSlots;
class ThreadCarrier;
class ThreadMemory;
class ThreadParker;
class ThreadScheduler;
class VM;
class VMGroup;
struct BufferInUse;
struct CurrentThreadState;
struct HelpingThread;
struct ThreadRealmState;

class MegamorphicCacheWithThreads;

namespace LLInt {
class PropertyCacheOfThread;
}

// What other threads may do while this one does not use the heap.
enum class WhileBlocked : uint8_t {
    // Like an allocation. Nothing is detached or moved, and the caller keeps its locks.
    Collect,
    // Like a call to JavaScript.
    ChangeAnything,
};

// What CodeBlock::versionFor() has found for calls that are not linked. LLInt::emitJumpToCodeOfThread() fills it.
struct RecentVersions {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(RecentVersions);
    struct Entry {
        CodeBlock* key; // The first copy, or that of this VM.
        CodeBlock* version;
        void* entry;
        void* entryWithArityCheck;
    };
    static constexpr unsigned size = 1024;
    static constexpr unsigned shift = 7;

    void forget(CodeBlock* key) { entries[(std::bit_cast<uintptr_t>(key) >> shift) % size].key = nullptr; }
    void clear()
    {
        if (std::exchange(isUsed, false))
            entries = { };
    }

    std::array<Entry, size> entries { };
    bool isUsed { false };
};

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
    static constexpr ptrdiff_t offsetOfIndex() { return OBJECT_OFFSETOF(VMGroupMember, m_index); }

    // Null in the root VM, and between two threads.
    JSThread* thread { nullptr };
    uint64_t threadID { 0 };
    ThreadParker* parker { nullptr };
    // Null while the VM of a carrier is being made.
    ThreadCarrier* carrier { nullptr };
    // With the JIT: its copies of CodeBlocks that have not been destroyed.
    std::atomic<unsigned> numberOfCopies { 0 };
    // From when it first has machine code.
    std::unique_ptr<RecentVersions> recentVersions;
#if ENABLE(DFG_JIT)
    // See DFG::tryKeepExitStubWithThreads().
    RefPtr<ExecutableMemoryHandle> rampOfLastExit;
#endif
    unsigned numberOfMovableCalls { 0 };
    // Null in the root VM.
    std::unique_ptr<ThreadRealmState> realmState;
    // Null in the root VM.
    std::unique_ptr<ThreadMemory> memory;
    std::unique_ptr<LLInt::PropertyCacheOfThread> propertyCacheOfInterpreter;
    // Machine code has its address.
    std::unique_ptr<MegamorphicCacheWithThreads> megamorphicCache;
    // Property keys that optimized code has concatenated. Each collection drops them.
    struct RecentKeys {
        WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(RecentKeys);
        struct Key {
            std::array<JSString*, 3> parts;
            JSString* whole;
        };
        std::array<Key, 64> keys { };
    };
    std::unique_ptr<RecentKeys> recentKeys;
    // For tests.
    unsigned missesOfInlineCaches { 0 };
    // After one has found no room in the pool.
    unsigned handlersNotToCompile { 0 };
    // Null unless threadsUseJIT().
    std::unique_ptr<RetiredSlots> retiredSlots;
    // See $vm.meetBetweenNodes().
    std::atomic<int32_t>* wordsOfMeeting { nullptr };

    // Set for good by ThreadScheduler::terminateThreads().
    std::atomic<bool> isTerminated { false };

    // Set when a collection has left dead cells in this VM's heap. Only its own thread can
    // destroy them, so one that sleeps for long calls VMGroup::sweepWhileIdle().
    bool hasGarbage() const { return m_hasGarbage.load(std::memory_order_relaxed); }
    static constexpr Seconds sleepBeforeSweeping = 50_ms;

    // While it runs no JSThread.
    JSCell* errorSettingsOfTurn { nullptr };

    // What this thread has got out of the WeakRefs of other threads. It stays alive until this thread's job ends.
    class KeptWeakRefTargets {
    public:
        HashSet<JSCell*>& ofJob(uintptr_t weakRefVersion) LIFETIME_BOUND
        {
            if (std::exchange(m_weakRefVersion, weakRefVersion) != weakRefVersion)
                m_targets.clear();
            return m_targets;
        }

    bool isEmpty() const { return m_targets.isEmpty(); }

    private:
        HashSet<JSCell*> m_targets;
        uintptr_t m_weakRefVersion { 0 };
    };
    KeptWeakRefTargets keptWeakRefTargets;

    CodeToJettison codeToJettison;

    const std::unique_ptr<OwnLastIndices> ownLastIndices;
    RecentThreadLocals recentThreadLocals;
    std::unique_ptr<AtomicSlots> atomicSlots;

    // For Symbol.for, by the hash of the key.
    std::array<RefPtr<WTF::SymbolImpl>, 64> recentRegisteredSymbols;

    // The LazyProperty that this thread waits for another to initialize. Under EngineLock::Code.
    uintptr_t* awaitedLazyProperty { nullptr };

    // For HelpingThreads. The offer is only a hint. Whoever takes the task out runs it.
    std::atomic<const HelpingThread*> taskInPause { nullptr };
    std::atomic<bool> offersHelpInPause { false };

private:
    friend class BlockingScope;
    friend class ThreadCarrier;
    friend class VMGroup;

    VM& m_vm;
    const Ref<VMGroup> m_group;
    unsigned m_index { 0 };
    // The thread parks on this. Whoever waits for it to stop parks on the member.
    Atomic<uint8_t> m_state { 0 };
    std::atomic<bool> m_isConstructed { false };
    std::atomic<bool> m_hasGarbage { false };
    std::atomic<bool> m_copyOfStackIsLive { false };
    std::atomic<MonotonicTime> m_timeOfLastReport { };
    bool m_isRunning { true };

    // The rest belongs to the thread while it runs, and to the collector in a pause.
    bool m_hasRunSinceLastCollection { true };
    bool m_needsEpilogue { false };
    bool m_codeMayHaveBeenPatched { false };
    bool m_sweepIsDue { false };
    bool m_wasAheadOfShare { false };
    bool m_shouldCollect { false };
    MonotonicTime m_lastSeenAllocating;
    MonotonicTime m_timeToRestartSweeper;
    MonotonicTime m_timeToFreeSpareBlocks { MonotonicTime::infinity() };
    // For sweepForAWhile(). Infinite if there is nothing left to do.
    MonotonicTime m_timeToSweep { MonotonicTime::infinity() };
    BlockDirectory* m_directoryToSweep { nullptr };
    unsigned m_blockToSweep { 0 };
    unsigned m_collectionsBeforeSweep { 0 };
    uint32_t m_switchesAtLastCollection { 0 };
    size_t m_bytesReported { 0 };
    size_t m_averageBytesPerCycle { 0 };
    size_t m_shareOfEden { 0 };
    size_t m_emptyBytesToKeep { 0 };
    size_t m_bytesNotPaced { 0 };
    size_t m_sizeAfterLastCollection { 0 };

    // The registers and the stack of the stopped thread: where they are, or else a copy.
    CurrentThreadState* m_threadState { nullptr };
    Vector<uintptr_t> m_copyOfStack;
    // An embedder can pass the root VM from one native thread to another.
    ThreadSafeWeakPtr<Thread> m_nativeThread;
    uint32_t m_nativeThreadUID { 0 };
    Vector<std::pair<ThreadSafeWeakPtr<Thread>, Vector<uintptr_t>>> m_stacksOfOtherNativeThreads;

public:
    // Changed by the thread while it runs, and read by one that has stopped it.
    Vector<BufferInUse*> buffersInUse;
#if ENABLE(FFI)
    // See FFI::runCallbackOfBlockedCall().
    RefPtr<ExecutableMemoryHandle> thunkOfLastCallbackOutsideFFICall;
#endif
};

// The VMs whose threads share objects: one made by the embedder, the root, and one for each thread that it has started.
// With useJSThreads every VM is in one. See docs/Threads.md.
class VMGroup final : public ThreadSafeRefCountedAndCanMakeThreadSafeWeakPtr<VMGroup> {
    WTF_MAKE_TZONE_ALLOCATED(VMGroup);
public:
    static Ref<VMGroup> create(VM& root) { return adoptRef(*new VMGroup(root)); }
    JS_EXPORT_PRIVATE ~VMGroup();

    // The VM whose API lock this thread took last. Null without useJSThreads.
    JS_EXPORT_PRIVATE static VM* currentVM();
    // Each has stopped all threads.
    unsigned numberOfCollections() const { return m_numberOfCollections.load(); }

    // See ThreadReactions.
    std::atomic<uint64_t> untakenDeliveries { 0 };
    std::atomic<uint64_t> lastDelivery { 0 };
    // Held while a promise's reactions are sent to several threads, without a safepoint.
    Lock lockOfSeveralDeliveries;
    static VM* exchangeCurrentVM(VM*);
    // While a compiler thread works for the VM, JSGlobalObject::vm() and HeapCell::vm() return that there. It is not the current
    // VM: the thread can neither stop nor allocate for it.
    class CompilationForScope {
        WTF_MAKE_NONCOPYABLE(CompilationForScope);
        WTF_FORBID_HEAP_ALLOCATION;
    public:
        ALWAYS_INLINE explicit CompilationForScope(VM& vm)
        {
            if (threadsEnabled()) [[unlikely]]
                m_outer = exchangeVMOfCompilation(&vm);
        }

        ALWAYS_INLINE ~CompilationForScope()
        {
            if (threadsEnabled()) [[unlikely]]
                exchangeVMOfCompilation(m_outer);
        }

    private:
        static VM* exchangeVMOfCompilation(VM*);

        VM* m_outer { nullptr };
    };
    // No cell will be on this thread's stack beyond the address. With glibc, all its thread-local variables are there.
    static void setOriginOfCurrentStack(void*);

    VM& rootVM() const { return m_rootVM; }
    ThreadScheduler& scheduler() const { return *m_scheduler; }
    SharedStateLock& engineLock(EngineLock which) { return m_engineLocks[static_cast<unsigned>(which)]; }

    // Once true, stays true. Only the root's thread can see it change.
    bool hasThreads() const { return m_hasThreads.load(std::memory_order_relaxed); }

    // For a table whose lookups take no lock. Keeps its change in front of the thread's next lookup in another one.
    void fenceBehindChangeOfTable() const
    {
        if (hasThreads())
            WTF::storeLoadFence();
    }

    // Whether optimized code may still assume that there is one Thread. See "Before the first Thread" in docs/ThreadsJIT.md.
    bool noThreadsWatchpointIsValid() const { return m_noThreadsWatchpointIsValid.load(std::memory_order_relaxed); }
    WatchpointSet& noThreadsWatchpointSet() const { return *m_noThreadsWatchpointSet; }
    // While there is still a VM to take its lock.
    void destroyNoThreadsWatchpointSet();
    // On the root's thread, if it has not fired. No such code runs on behind the current call.
    void fireNoThreadsWatchpoint();

    // While this is valid, a module's constant is folded without an invalidation point. A namespace can export one of another realm.
    WatchpointSet& constantExportsWatchpointSet() const { return *m_constantExportsWatchpointSet; }
    // While nothing is being compiled.
    void setConstantExportsWatchpointSet(RefPtr<WatchpointSet>&&);

    bool tryPrepareForFirstThread();
    // A collection is due and there is no collector thread, and so no thread but the root's.
    void setRootMustConduct(bool value) { m_rootMustConduct.store(value, std::memory_order_relaxed); }

    // The VMs are running, unless the caller has stopped them.
    JS_EXPORT_PRIVATE Vector<VM*, 8> vms();
    // Without the lock. The caller has stopped the others.
    void forEachVMWithOthersStopped(const ScopedLambda<void(VM&)>&);

    // Calls the function while every other thread is at a poll or blocked, where it holds no lock and expects nothing of any
    // object. To the caller this is like a call to JavaScript: other threads can do anything before and after the function.
    JS_EXPORT_PRIVATE void runWithOtherThreadsStopped(VM&, const ScopedLambda<void()>&);
    // Also true on the thread that conducts a pause.
    JS_EXPORT_PRIVATE bool currentThreadHasStoppedOthers() const;
    bool isStoppingAllThreads()
    {
        Locker locker { m_lock };
        return m_numberOfStopsOfAll;
    }
    // Calls the function as the thread of each VM. The other threads must be stopped.
    // If the function can change machine code, each thread fences before it runs on.
    enum class MayPatchCode : bool { No, Yes };
    JS_EXPORT_PRIVATE void actAsEachVM(const ScopedLambda<void(VM&)>&, MayPatchCode = MayPatchCode::Yes);

    // For a root that is exiting, and about to free the bytes of buffers. See "Freeing buffers at an exit" in docs/Threads.md.
    JS_EXPORT_PRIVATE void endScriptAfterCalls();
    bool endsScriptAfterCalls() const { return m_endsScriptAfterCalls.load(); }

    // Whether the VM's thread, which must be the caller, has access to the heap.
    JS_EXPORT_PRIVATE bool isRunning(const VM&) const;
    // Of another thread, so it may no longer be true.
    static bool isStoppedForAnyChange(const VMGroupMember& member) { return member.m_state.load() & stoppedForAnyChange; }
    // Whether the caller could stop for a pause of the collector where it is.
    bool mayBeCollectedHere(VM& vm) { return whatMayBeDoneHere(vm, WhileBlocked::Collect); }

    // Destroys the dead cells of the caller's heap and frees its empty blocks, until that is done or the function returns true.
    JS_EXPORT_PRIVATE void sweepWhileIdle(VM&, const ScopedLambda<bool()>& hasOtherWork);
#if ENABLE(JIT)
    bool tryInstallCodeWhileIdle(VM&);
    // From a compiler thread that has finished a plan of the VM, or from a look for a deadlock.
    void askToInstallCode(VM&);
    void installCodeInEventLoopOfRoot();
#endif

    // For Heap.
    void acquireAccess(VM&);
    void releaseAccess(VM&);
    bool canWaitForCollector(const VM&) const;
    void waitForCollector(VM&, const ScopedLambda<bool()>& isDone);
    bool reportAllocation(VM&);
    void stopForCollectionIfNecessary(VM&);
    void forEachStackOfStoppedThread(VM&, const ScopedLambda<void(void* begin, void* end)>&);
    size_t sumOverHeaps(size_t (*)(Heap&));
    bool hasRunSinceLastCollection(const VM&) const;
    // In the first pause of each collection. Also true if it is in the middle of a sweep, or has swept in an event loop.
    static bool carrierHasRunThreadSinceLastCall(const VM&);
    bool takeTurnToMeasureFootprint();
    void updateBytesAllowedPerCycle();
    // Until resumeOtherThreads(), nothing is collected unless the caller asks for it. The two nest.
    void stopOtherThreadsWhereCollectionIsPossible(VM& vm) { stopOtherThreads(vm, wantedForBoth); }
    JS_EXPORT_PRIVATE void resumeOtherThreads();

    // For Collector, on the thread that conducts. Whether the first succeeds or not, somebody has to go on to the second, which
    // returns when the threads were asked to stop.
    bool tryStopForPauseQuickly();
    MonotonicTime stopForPause();
    void resumeAfterPause(bool endsCollection);
    size_t numberOfThreadsThatWereRunning() const;
    size_t bytesMarkedByLastEden() const { return m_bytesMarkedByLastEden; }
    bool heapIsSmall() const;
    void sampleEden();
    size_t bytesAllowedPerCycle() const { return m_bytesAllowed.load(std::memory_order_relaxed); }
    // A limit of eden starts a collection earlier. It does not bring forward the point where marking stops being concurrent.
    size_t bytesAllowedWithoutLimitOfEden() const { return m_bytesAllowedWithoutLimitOfEden.load(std::memory_order_relaxed); }
    Seconds timeToFinishMarkingInPause() const;
    size_t bytesAllocatedThisCycle() const { return m_bytesAllocated.load(std::memory_order_relaxed); }
    bool collectorWaitsForStragglers() const { return m_collectorWaitsForStragglers.load(); }

    // Of the CodeBlocks that the latest full collection has found old, those that it has not dropped, and at how many it stops looking.
    std::atomic<size_t> numberOfOldCopies { 0 };
    size_t limitOfOldCopies { 0 };
    // A function keeps its bytecode, so that has the debugger's hooks from the moment a debugger could attach.
    std::atomic<bool> generatesCodeForDebugger { false };
    // How many threads are in JSObject::replaceValueAndAttributesAtomically(), between the store of the value and that of the structure. First those
    // that change a prototype. Each for-in over cached names may read that count, so it is not on the line of the other, which any object's change writes.
    std::atomic<unsigned> numberOfAttributeChangesOfPrototypes { 0 };
    [[maybe_unused]] std::array<uint8_t, 64> m_paddingBeforeAttributeChanges;
    std::atomic<unsigned> numberOfAttributeChanges { 0 };
    [[maybe_unused]] std::array<uint8_t, 64> m_paddingBehindAttributeChanges;

    // Goes up when the object gets another prototype and keeps its structure: after the store, under its lock. Other objects share the count.
    static std::atomic<unsigned>& polyProtoChanges(const JSCell*);

    // For LazyProperty. Under EngineLock::Code.
    struct LazyInitialization {
        uintptr_t* property;
        VM* vm;
        uint64_t threadID;
        uintptr_t value;
        LazyInitialization* outer;
    };
    Vector<LazyInitialization*> lazyInitializations;
    static LazyInitialization*& innermostLazyInitialization();

    // For VMTraps. False if the thread has to try again at its next poll.
    bool stopAtPoll(VM&);
    static bool isAskedToStop(const VMGroupMember& member) { return member.m_state.loadRelaxed() & wantedBits; }

    // For VM.
    void didConstruct(VM&);
    void forgetStack(VM&);

    // The VMs point into each other's heaps, so they are destroyed together, one running at a time.
    void willDestroyAllVMs();
    void beginDestruction();
    void waitForOtherVMsToGetHere();
    void endDestruction(VMGroupMember&);

private:
    friend class BlockingScope;
    friend class ThreadCarrier;
    friend class StopOtherThreadsScope;
    friend class VMGroupMember;

    explicit VMGroup(VM&);

    // VMGroupMember::m_state. The thread sets these, and may clear them only if it is wanted for nothing that they allow.
    static constexpr uint8_t stoppedForCollection = 1 << 0;
    static constexpr uint8_t stoppedForAnyChange = 1 << 1;
    static constexpr uint8_t stoppedBits = stoppedForCollection | stoppedForAnyChange;
    // The collector sets the first, and the holder of m_stopperLock one of the others.
    static constexpr uint8_t wantedForCollection = 1 << 2;
    static constexpr uint8_t wantedForAnyChange = 1 << 3;
    static constexpr uint8_t wantedForBoth = 1 << 4;
    static constexpr uint8_t wantedBits = wantedForCollection | wantedForAnyChange | wantedForBoth;
    static constexpr uint8_t waitsToRun = 1 << 5;
    static constexpr uint8_t isParked = 1 << 6;
    static constexpr uint8_t stopperIsParked = 1 << 7;
    static constexpr bool isHeld(uint8_t state);

    using Members = Vector<VMGroupMember*, 16>;

    void add(VMGroupMember&);
    uint8_t whatMayBeDoneHere(VM&, WhileBlocked);
    void didStop(VMGroupMember&, uint8_t stopped);
    void willRun(VMGroupMember&);
    void whileStopped(VM&, uint8_t stopped, const ScopedLambda<void()>&);
    void didBlock(VM&);
    void stopWhileWanted(VM&, uint8_t stopped);
    void helpWithPause(VMGroupMember&);
    bool coresAreBusy() const;
    void noteLengthOfStop(Seconds);
    void startCollection(VM&);
    bool rootMustConduct() const { return m_rootMustConduct.load(std::memory_order_relaxed); }
    void conductInStoppedRoot();
    void requestCollection(VM&);
    void requestCollectionIfDue(VM&);
    void runEpilogueIfPossible(VM&);
    void paceAllocation(VM&);
    void waitForEndOfCollection(unsigned numberOfCollections, Seconds timeout);

    bool stopThreads(uint8_t wanted, VMGroupMember* self, Members& stopped);
    void ask(const Members&, uint8_t wanted);
    Members waitFor(const Members&, uint8_t wanted, Seconds patience);
    Seconds patienceWithManyThreads(uint8_t wanted, size_t numberOfThreads) const;
    enum class GiveTurn : bool { No, Yes };
    bool letGo(VMGroupMember&, uint8_t wanted, GiveTurn);
    bool resumeThreads(Members&, uint8_t wanted, GiveTurn);
    void didEndStopOfAll();
    JS_EXPORT_PRIVATE void stopOtherThreads(VM&, uint8_t wanted);
    void didFinishCollection(Members& withNewGarbage);
    size_t numberOfAllocatingCores() const;
    void updateBytesForThreads(double costOfPausesInBytes);
    void updateLimitOfEden(double costOfPausesInBytes);
    void updateSharesOfEden();
    void noteSurvivors();
    void decideOnSmallEden();
    void evaluateSampleOfEden();
    double avoidableCostOfPauses(Seconds paused, Seconds running);
    bool fullCollectionOfSmallHeapIsDue() const;
    bool fullCollectionOfLargeHeapIsDue() const;
    void sweepForAWhile(VM&);

    VM& m_rootVM;
    const std::unique_ptr<ThreadScheduler> m_scheduler;
#if ENABLE(JIT)
    RefPtr<CodeInstaller> m_codeInstaller;
#endif
    std::atomic<bool> m_hasThreads { false };
    bool m_isBeingDestroyed { false };

    std::atomic<bool> m_didRequestCollection { false };
    std::atomic<bool> m_rootMustConduct { false };
    std::atomic<bool> m_collectorWaitsForStragglers { false };
    std::atomic<bool> m_eachThreadHasCore { true };
    std::atomic<int> m_numberOfThreadsThatHelp { 0 };
    // Goes up with each slow stop and down with each other one. Only the conductor writes it.
    std::atomic<int> m_recentSlowStops { 0 };
    Atomic<unsigned> m_numberOfCollections { 0 };
    std::atomic<size_t> m_bytesAllowed { 0 };
    std::atomic<size_t> m_bytesAllowedWithoutThreads { 0 };
    // By then the collector should have stopped the threads.
    std::atomic<size_t> m_bytesWhenPauseIsOverdue { 0 };
    size_t m_bytesForThreads { 0 };
    MonotonicTime m_endOfLastCollection { MonotonicTime::now() };
    MonotonicTime m_startOfPause;
    std::optional<MonotonicTime> m_startOfFailedQuickStop;
    std::optional<Seconds> m_lengthOfEarlierPauses;
    Members m_stoppedByCollector;

    Lock m_lock;
    // Grows under m_lock, and only while nobody is stopping all of them.
    Vector<VMGroupMember*> m_members;
    Vector<VMGroupMember*> m_membersToAdmit WTF_GUARDED_BY_LOCK(m_lock);
    unsigned m_numberOfStopsOfAll WTF_GUARDED_BY_LOCK(m_lock) { 0 };
    Condition m_didAdmitMembers;

    RefPtr<WatchpointSet> m_noThreadsWatchpointSet;
    RefPtr<WatchpointSet> m_constantExportsWatchpointSet;
    std::atomic<bool> m_noThreadsWatchpointIsValid { false };

    std::atomic<unsigned> m_numberOfWaitingStoppers { 0 };
    // Held by the thread that stops the others. It guards what follows.
    Lock m_stopperLock;
    uint8_t m_wantedByStopper { 0 };
    Members m_stoppedByThread;
    MonotonicTime m_startOfStop;
    MonotonicTime m_earliestNextStop;

    Lock m_destructionLock;
    Condition m_destructionCondition;
    unsigned m_numberOfVMsToDestroy { 0 };
    unsigned m_arrivalsDuringDestruction { 0 };

    // Written all the time, so away from what polls read.
    [[maybe_unused]] std::array<uint8_t, 64> m_padding;
    std::atomic<size_t> m_bytesAllocated { 0 };
    std::atomic<size_t> m_bytesAllocatedWhileOverdue { 0 };
    std::array<SharedStateLock, numberOfEngineLocks> m_engineLocks;

    size_t m_limitOfEden { SIZE_MAX };
    std::atomic<size_t> m_bytesAllowedWithoutLimitOfEden { 0 };
    size_t m_sizeAfterLastCollection { 0 };
    size_t m_oldBytesFreedByLastFullCollection { 0 };
    double m_costOfEdenPausesInBytes { 0 };
    MonotonicTime m_endOfLastPause;
    MonotonicTime m_timeToMeasureFootprint;

    // For pacing a small heap.
    bool m_edenIsSmall { false };
    MonotonicTime m_earliestSmallEden;
    // Of the last two eden collections, the latest first. Zero for what may have been allocated before the first thread.
    std::array<double, 2> m_survivalRates { };
    bool m_cycleBeganWithThreads { false };
    // Also if it began before the first thread.
    bool m_mostOfLastEdenSurvived { false };
    MonotonicTime m_endOfLastFullCollection { m_endOfLastCollection };
    Seconds m_lengthOfFullCollection;
    size_t m_mostBytesForThreads { 0 };
    size_t m_bytesMarkedByLastEden { 0 };
    size_t m_bytesPromotedSinceFullCollection { 0 };
    double m_partOfPromotedThatDies { 1 };
    std::array<double, 5> m_recentCostsOfPauses { };
    struct SampleOfEden {
        VMGroupMember* member { nullptr };
        Vector<MarkedBlock*> blocks;
        size_t bytesMarked { 0 };
        double scale { 0 };
    };
    SampleOfEden m_sampleOfEden;
    double m_recentSurvivors { 1 };
    double m_recentLongLivedSurvivors { 0 };
    std::atomic<bool> m_endsScriptAfterCalls { false };
};

// VMGroup::runWithOtherThreadsStopped() as a scope, in which collections are not deferred. Does nothing without useJSThreads.
class StopOtherThreadsScope {
    WTF_MAKE_NONCOPYABLE(StopOtherThreadsScope);
    WTF_FORBID_HEAP_ALLOCATION;
public:
    JS_EXPORT_PRIVATE explicit StopOtherThreadsScope(VM&);
    JS_EXPORT_PRIVATE ~StopOtherThreadsScope();

private:
    SuspendLocksScope m_suspendLocks;
    VMGroup* m_group;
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

    // Cheaper than the scope, which has to copy the stack. Neither runs a destructor of a cell.
    JS_EXPORT_PRIVATE static void run(WhileBlocked, const ScopedLambda<void()>&);
    // The same for the call of a host function, followed by didCall(). The scope does that too.
    JS_EXPORT_PRIVATE static void runCall(const ScopedLambda<void()>&);
    // Leaves the termination pending, after VMGroup::endScriptAfterCalls(). The caller need not check.
    JS_EXPORT_PRIVATE static void didCall(VM&);
    // For a callback from the code that blocks. The function may use the heap.
    JS_EXPORT_PRIVATE static void interrupt(const ScopedLambda<void()>&);

    JS_EXPORT_PRIVATE static VM* enter();
    JS_EXPORT_PRIVATE static void leave(VM&);

private:
    friend class BlockingScopeInOperation;

    static void resume(VM&);

    SuspendLocksScope m_suspendLocks;
    VM* m_vm { nullptr };
};

// For a wait of the engine's own, which ends by itself and after which nothing may be thrown.
class BlockingScopeInOperation {
    WTF_MAKE_NONCOPYABLE(BlockingScopeInOperation);
    WTF_FORBID_HEAP_ALLOCATION;
public:
    ALWAYS_INLINE BlockingScopeInOperation()
    {
        if (threadsEnabled()) [[unlikely]]
            m_vm = BlockingScope::enter();
    }

    ALWAYS_INLINE ~BlockingScopeInOperation()
    {
        if (m_vm) [[unlikely]]
            BlockingScope::resume(*m_vm);
    }

private:
    SuspendLocksScope m_suspendLocks;
    VM* m_vm { nullptr };
};

} // namespace JSC
