/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "ModuleThreads.h"
#include "PromisesOfTurns.h"
#include "ThreadParker.h"
#include "ThreadPlatform.h"
#include "ThreadScheduler.h"
#include "UGPRPair.h"
#include <bmalloc/BPlatform.h>
#include <wtf/FixedVector.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

// See "Scheduling" in docs/Threads.md.

class ThreadCarrierPool;
struct ThreadStack;
struct ThreadStacks;
struct ThreadWait;
struct VMEntryRecord;

namespace AOT {
struct Instance;
}

// Has one writer at a time, and readers that can do with an old value.
// A load must not pass an earlier sequentially consistent store, as one that only acquires can on ARM64.
template<typename T>
class Published {
public:
    Published(T value = { })
        : m_value(value)
    {
    }
    operator T() const { return get(); }
    T get() const { return m_value.load(); }
    void operator=(T value) { m_value.store(value, std::memory_order_release); }
    void operator++() { *this = get() + 1; }
    void operator--() { *this = get() - 1; }

private:
    std::atomic<T> m_value;
};

// A Thread that has started, with those that it is running inside join(). Others than its carrier only use what unpark() does.
struct alignas(16) ThreadFiber final : ThreadParker {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(ThreadFiber);

    explicit ThreadFiber(ThreadCarrier& carrier)
        : carrier(&carrier)
    {
    }

    // What it begins with when it gets a stack.
    enum class Job : uint8_t { CallFunction, EndFunction, FinishTurn, TakeMail };
    static constexpr uint32_t noTimer = UINT32_MAX;

    // Changes only between being woken and running.
    ThreadCarrier* carrier;
    // It is among the ReleasedFibers of its carrier, whose lock guards all of it.
    Published<bool> isReleased;
    ThreadFiber* nextInInbox { nullptr };
    Published<uint16_t> indexOfWaker;
    Published<bool> wakerHasFollowed;

    // Since a Thread of its own carrier last woke it.
    uint16_t wakesFromElsewhere { 0 };
    // Grows whenever it is moved away for want of a core.
    uint8_t reluctance { 0 };
    bool wakesNeighbors { false };
    bool waitsForLock { false };
    // Like that for a Lock, this wait does not end its part in a ThreadTurn: it is a short sleep, or for a module.
    bool staysInTurn { false };
    bool isOfferedToWaker { false };
    bool hasRunBriefly { false };
    // During its first run on the carrier of its waker.
    bool hasFollowed { false };

    // While it is set aside there.
    ThreadWait* wait { nullptr };
    ThreadFiber* nextReady { nullptr };
    ThreadStack* stack { nullptr };
    void* stackPointer { nullptr };
    JSThread* threadOfJob { nullptr };
    uint8_t* copyOfFrames { nullptr };
    // Scanned like its frames.
    Vector<uint64_t, 0, CrashOnOverflow, 1> wordsSetAside;
    uint32_t capacityOfCopy { 0 };
    // In the copied frames, see setBuffersAside().
    uint32_t numberOfBuffersSetAside { 0 };
    uint32_t index { 0 };
    uint32_t indexOfTimer { noTimer };
    uint16_t numberOfPins { 0 };
    // Of native code that is not done with a task, see waitWithLocksSetAside().
    uint16_t numberOfWaitsInsideTasks { 0 };
    // Of the copy, if that can go on any stack. Its pointers, and those above, are still as they were on the last.
    uint16_t sizeOfDetachedFrames { 0 };
    Job job { Job::CallFunction };
    bool isParked { false };
    bool isWoken { false };
    bool hasComeBack { false };
    bool ignoresTermination { false };
    // A Condition's wait() must not return to script without the lock.
    Published<bool> takesLockBack;
};

struct ThreadStack : ThreadPlatform::Stack {
    void setBounds(const Stack& bounds) { static_cast<Stack&>(*this) = bounds; }

    void* lastStackTop { nullptr };
    // join() runs another Thread only above this.
    void* limitOfNesting { std::bit_cast<void*>(UINTPTR_MAX) };
    void* softLimit { nullptr };
    void* limit { nullptr };
    size_t reservedZoneOfLimits { 0 };
    // The others that have started here have a copy of their frames.
    ThreadFiber* occupant { nullptr };
    unsigned numberOfFibers { 0 };
    bool isShared { false };
    bool isResident { true };
    // Any other has one only while it is resident.
    bool hasLastingGuard { false };
    ThreadPlatform::PassingGuard passingGuard;
    // Set once it has been released with a fiber. It goes back when that is done with it.
    ThreadCarrier* lender { nullptr };
    bool wasShared { false };
    Vector<ThreadFiber*> waitingForPinnedOccupant;
};

struct ThreadStacks {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(ThreadStacks);
    static std::unique_ptr<ThreadStacks> tryCreate(unsigned count, bool hasGuard);
    ~ThreadStacks();

    std::span<uint8_t> mapping;
    FixedVector<ThreadStack> stacks;
};

// The native thread of a carrier, as those see it who have work for an idle one.
struct alignas(64) ThreadWorker {
    enum State : uint32_t { Busy, Spinning, Napping, Sleeping };
    ThreadPlatform::Futex state { Busy };
    // Where it last found work.
    Published<int> core { -1 };
    MonotonicTime timeToChangeCore;
};

// Fibers that need nothing of their carrier any more. Once one is woken it is on offer, and any carrier with access to the heap may claim it.
struct ReleasedFibers {
    inline void lock();
    void unlock() { isLocked.store(false, std::memory_order_release); }

    void add(ThreadFiber&);
    void remove(ThreadFiber&);
    void offer(ThreadFiber&);
    ThreadFiber* takeOffer();

    std::atomic<bool> isLocked { false };
    Published<unsigned> size;
    Published<unsigned> numberOfOffers;
    Published<uint32_t> timesEmptied;
    // How many more the carrier releases. Whoever finds a use for one renews it.
    Published<unsigned> credit;
    // Those that the collector has scanned here are first.
    unsigned numberOfScanned { 0 };
    ThreadFiber* firstOffer { nullptr };
    ThreadFiber* lastOffer { nullptr };
    Vector<ThreadFiber*> fibers;
    Vector<ThreadStack*> returnedStacks;
};

// Only the owner adds, without the lock. Whoever takes a thread out has access to the heap, and runs it.
class UnstartedThreads {
public:
    ~UnstartedThreads() { fastFree(m_slots); }

    uint32_t size() const
    {
        uint32_t oldest = m_oldest;
        return std::max<int32_t>(m_end - oldest, 0);
    }
    uint32_t positionOfOldest() const { return m_oldest; }
    uint32_t timesEmptied() const { return m_timesEmptied; }

    inline void add(JSThread*, unsigned indexOfCarrier);
    bool tryTake(JSThread*, bool isOwner);
    JSThread* takeNewest();
    // See "Backlogs" in Threads.md. The first is for the owner, and fails if there are too many.
    bool tryMarkNewestAsUrgent();
    // Or the oldest, once three have passed it. A carrier without a core gives up its turn for the others.
    JSThread* takeUrgent();
    std::optional<uint32_t> numberAheadOfUrgent();
    // Some may have been taken in another way.
    uint32_t numberOfUrgent() const { return m_endOfUrgent - m_firstUrgent; }
    uint32_t numberOfUrgentTaken() const { return m_firstUrgent; }
    static constexpr unsigned mostUrgent = 128;
    // What an event starts behind its urgent Threads is a remainder. The first is for the owner.
    void addNewestToRemainder(bool isFirst);
    JSThread* takeFromRemainder(bool movesOn, bool isOnlyQueue);
    bool hasRemainders() const { return m_hasRemainders; }
    // Null once the oldest has been passed over so often.
    JSThread* takeSecondOldest(uint32_t limit);
    // Notes from which end the owner joins, given that it has to wait for this Thread.
    void didMiss(JSThread*);
    // Until the owner ends or waits for anything else.
    Published<bool> areJoinedOldestFirst;
    size_t takeOldest(std::span<JSThread*>, bool leavesUrgent);
    void scan(bool all, const ScopedLambda<void(void*, void*)>&);

private:
    JSThread*& slot(uint32_t position) { return m_slots[position & (m_capacity - 1)]; }
    void lock();
    void trimAndUnlock(bool isOwner);
    void forgetUrgentThatHaveLeft();
    void trimRemainders();
    void grow();

    JSThread** m_slots { nullptr };
    uint32_t m_capacity { 0 };
    Published<uint32_t> m_oldest;
    Published<uint32_t> m_end;
    uint32_t m_endOfScanned { 0 };
    Published<uint32_t> m_timesEmptied;
    std::atomic<bool> m_isLocked { false };
    Published<uint32_t> m_firstUrgent;
    Published<uint32_t> m_endOfUrgent;
    uint32_t m_oldestPassedOver { 0 };
    uint32_t m_timesPassedOver { 0 };
    FixedVector<uint32_t> m_positionsOfUrgent;
    struct Remainder {
        uint32_t next;
        uint32_t end;
    };
    // The last one has the turn.
    Vector<Remainder> m_remainders;
    bool m_hasNewRemainder { false };
    Published<bool> m_hasRemainders;
};

// A VM with the thread-local variables of the native thread that made it. The root's runs no Thread but its own.
class alignas(64) ThreadCarrier {
    WTF_MAKE_NONCOPYABLE(ThreadCarrier);
public:
    ThreadCarrier(ThreadCarrierPool&, unsigned index);
    ~ThreadCarrier();

    static ThreadCarrier& of(VM& vm) { return *vm.groupMember()->carrier; }
    unsigned numberOfOtherBusyCarriers() const;
    void attachRoot(VM&, VMGroupMember&);

    uint64_t takeThreadID();
    inline bool tryStart(JSThread*);
    // Runs the thread on this core if it has not started. Returns when it has finished, or throws termination.
    // Given a ThreadWait, it may leave the waiting to that.
    void join(JSThread*, ThreadWait* = nullptr);
    // The carrier keeps its kernel thread, but is not going to use the core.
    void willBlock();
    // The last that was found among those that the compiler has seen to be started.
    uint32_t checkedFunction { UINT32_MAX };
    // Before its joiners hear of it, so that they can start another thread after a termination.
    void countFinishedThread() { ++m_numberOfFinishedThreads; }
    void willUseEventLoop();
    void yieldInNativeCode();
    bool waitForEvents(intptr_t descriptor, Seconds timeout);
    bool hasOtherThreads() const { return numberOfFibers() > 1; }
    uint32_t numberOfSwitches() const { return m_numberOfSwitches; }
    bool isIdle() const { return m_inbox.load() & isIdleBit; }
    // As far as the state of the VM goes.
    bool mayBeInterruptedHere() const;
    // By Threads that are set aside. The heap has one count for all.
    bool areCollectionsDeferredByOthers() const { return m_deferralsSetAside; }
    bool currentThreadDefersCollections() const { return m_vm->heap.deferralDepth() != m_deferralsSetAside; }
    bool holdsForeignLock() const;
    static constexpr Seconds patienceWithForeignLock = 1_s;
    // For ThreadScheduler::tryRunElsewhere().
    MonotonicTime endOfLastBriefCall;
    MonotonicTime timeToSpinForHelperAgain;
    // It takes no further Threads meanwhile.
    bool tryReserve();
    void endReservation();
    void setTimerOfVM(MonotonicTime);
    bool tryLeaveRejectionToMaker(JSPromise*);
    void willStop()
    {
        if (m_member->thread)
            m_promises.chargeSlow(m_member->thread);
    }
    void stayAsideUntil(MonotonicTime, const ScopedLambda<void()>&);
    // These go by the low bits of a Thread's ID. The second is called in a pause, and gives null once the Thread has ended.
    void willMakeFinalizationRegistry();
    ThreadMailbox* mailboxForCleanup(uint32_t threadID) { return m_mailboxesForCleanup.get(uint64_t { threadID } + 1); }
    void listAsOwner();
    bool tryGiveEventLoopTo(uint64_t threadID);
    // Not even a termination ends it.
    void waitForUnpark();
    // The Thread goes on to use the RegExp statics of another realm.
    void didLeaveRealm(JSGlobalObject*);

    // At a poll of JavaScript code.
    static void preemptIfRequested(VM& vm)
    {
        if (threadsEnabled() && wantsPreemption(vm)) [[unlikely]]
            of(vm).preempt();
    }
    static bool wantsPreemption(VM& vm) { return vm.groupMember()->carrier && (of(vm).m_requests.load(std::memory_order_relaxed) & (Preempt | ShareAtPoll)); }
    void didResumeBurst() { ++m_counts.resumedBursts; }
    // Native code takes traps too, and must not swallow that of a preemption.
    static bool shouldTrapAgain(VM& vm) { return wantsPreemption(vm) && (++of(vm).m_trapsWithoutPreemption % 64); }

    enum Request : uint32_t {
        CheckTimers = 1 << 0,
        Interrupt = 1 << 1,
        Tidy = 1 << 2,
        Preempt = 1 << 3,
        StartOverdue = 1 << 4,
        Resume = 1 << 5,
        FailUnstarted = 1 << 6,
        End = 1 << 7,
        StartRequested = 1 << 8,
        ShareAtPoll = 1 << 9,
        InstallCode = 1 << 10,
    };
    // From any thread.
    void request(uint32_t);
    void requestInstallation();
    bool isInEventLoop() const { return m_inbox.load() & isInEventLoopBit; }
    void requestResume();
    void requestThread();

    // In a pause. Leaves out the stack that the carrier has stopped on.
    void scanOtherStacks(const ScopedLambda<void(void*, void*)>&);

    // For a wait in native code whose frames others may know of.
    class PinScope {
    public:
        explicit PinScope(VM& vm)
            : m_count(vm.groupMember()->numberOfMovableCalls)
        {
            m_count += more;
        }
        ~PinScope() { m_count -= more; }

    private:
        static constexpr unsigned more = 1 << 24;
        unsigned& m_count;
    };

    // Those that can end although every thread of the group is waiting.
    Published<int> numberOfOpenWaits;
    // Of those, the ones that only another group can end.
    Published<int> numberOfWaitsOnBuffers;
    // It does not count as blocked: the first Thread of a further carrier is likely to wait for the same.
    Published<bool> waitsWithoutSwitch;

    // See ThreadReactions.
    uint64_t enlistCurrentThread();
    void delist(ThreadMailbox&);
    void takeDeliveriesOfGuests();

    // For ModuleClaim.
    static inline constinit std::atomic<unsigned> numberOfWaitsForModules;
    inline bool isInResumedCode() const;
    inline ModuleClaim::Record* claimForNewThread();
    struct {
        unsigned numberOfClaims { 0 };
        bool wasEverUsed { false };
        bool isCached { false };
        uint64_t threadID { 0 };
        uintptr_t job { 0 };
        JSCell* resumedModule { nullptr };
        ModuleClaim::Record* claimForNewThread { nullptr };
        Published<JSThread*> joinedByRoot;
        // Bytes that let the current Thread require() a module which the next one may have to wait for.
        Vector<uint8_t*> marksOfThread;
    } modules;
    void clearModuleMarksOfThread();

private:
    friend void enterThreadWait();
    friend class ThreadCarrierPool;
    friend class ThreadParker;
    friend struct ThreadWait;

    // m_inbox is a list of fibers that have been unparked, and these.
    static constexpr uintptr_t isIdleBit = 1;
    static constexpr uintptr_t isSignalledBit = 2;
    static constexpr uintptr_t isInEventLoopBit = 4;
    static constexpr uintptr_t inboxBits = 7;
    static bool hasNews(uintptr_t inbox) { return inbox & ~(isIdleBit | isInEventLoopBit); }

    bool isRoot() const { return !m_index; }
    bool isInBlockingCall() const
    {
        uint8_t state = m_member->m_state.load();
        return (state & VMGroup::stoppedForAnyChange) && !(state & (VMGroup::wantedBits | VMGroup::waitsToRun));
    }
    bool isStoppedForCollection() const { return m_member->m_state.load() & VMGroup::stoppedForCollection; }
    unsigned numberOfFibers() const { return m_numberOfFibers + m_released.size; }
    bool hasReadyFiber() const { return m_firstReady || m_released.numberOfOffers; }
    bool runsJoinedThreads() const { return m_isOpen && !m_numberOfLoopUsers && !m_numberOfReservations; }
    bool keepsOldestForJoin() const { return m_unstarted.areJoinedOldestFirst && m_isPrivate && runsJoinedThreads(); }
    bool takesThreads() const { return runsJoinedThreads() && !m_isPrivate; }

    // "Keeping Threads apart" in docs/Threads.md.
    inline void willLeaveFiberThatStays();
    void updatePrivacy();
    void separateIfThreadsAreFew();
    bool mayLeaveFromWait(ThreadFiber&, ThreadWait&);
    bool passesOffersOn() const;
    void passOffersOn();

    void run(VM&);
    [[noreturn]] static void runFibers(void* carrier);
    ThreadFiber* runJob(ThreadFiber&);
    bool tryCallCompiledFunction(JSThread*, JSGlobalObject*);
    void didCallCompiledFunction(JSThread*, JSValue);
    bool runFunction(JSThread*);
    bool didRunFunction(JSThread*);
    JSThread* takeThreadForSameFiber();
    void waitUntilFinished(JSThread*, ThreadWait*);
    static uintptr_t endJoin(VM&, ThreadWait&);
    void giveUpJoin(JSThread*);
    void runNested(JSThread*);
    void unlistOwner(JSThread*);
    bool runTurns(ThreadFiber&, JSThread*);
    void runEventLoop(JSThread*);
    void runOwnEventLoop(JSThread*);
    void switchToEventLoopOf(JSThread*);
    bool takeRequestsToResume();
    void finish(JSThread*);
    void setCurrentThread(JSThread*);
    void failUnstarted();

    ThreadParker::Result park(ThreadFiber&, MonotonicTime);
    ThreadParker::Result parkSlow(ThreadFiber&, MonotonicTime);
    void suspend(ThreadFiber&);
    void switchThreads(ThreadFiber& next);
    void yield();
    void willGoOnInEventLoop();
    void retryWaitersForStack();
    ThreadCarrier* findHelper();
    void inviteHelper();
    JSThread* acceptInvitation();
    bool spinForNews();
    void preempt();
    void preemptAtNextPoll();
    inline void didUnpark(ThreadFiber&);
    inline void makeReady(ThreadFiber&);
    inline void takeInbox();
    inline void takeNews(uintptr_t);
    ThreadFiber* takeReady();
    ThreadFiber* findNext();
    ThreadFiber* findNextOutOfLine();
    ThreadFiber* findNewThread();
    bool mayRun(JSThread*);
    ThreadFiber* fiberForNewThread(JSThread*);
    ThreadFiber* handleRequests();
    ThreadFiber* resumeForLateTasks();
    void startRequestedThreads();
    enum class Share : uint8_t { Oldest, One, Many };
    JSThread* steal(ThreadCarrier& victim, Share);
    JSThread* stealUpTo(ThreadCarrier&, size_t, bool runsOldestLast = false);
    void tidy();
    // For the root, which has one fiber.
    bool mayBeToldOfDeadlock() const { return modules.joinedByRoot.get() || (__atomic_load_n(&m_current->waitsForLock, __ATOMIC_RELAXED) && !m_current->takesLockBack); }

    // The arguments of jscSwitchStacks().
    struct Switch {
        void* stackPointer { nullptr };
        void* (*function)(void*) { nullptr };
    };
    Switch prepareToSwitchTo(ThreadFiber&);
    bool mayParkAtOnce(ThreadFiber&) const;
    Switch beginWait(ThreadFiber&, ThreadWait&);
    uintptr_t endWait(ThreadFiber&, ThreadWait&);
    void markAsUrgentIfAwaited();
    JSThread* tryTakeUrgentInTurn();
    JSThread* tryTakeRemainderInTurn();
    static void didCheckException(VM& vm) { std::ignore = vm.exception(); }
    static UGPRPair SYSV_ABI willWait(ThreadWait&);
    static uintptr_t SYSV_ABI didWait(ThreadWait&);
#if OS(WINDOWS) || ASAN_ENABLED
    static void* SYSV_ABI takeDetourOfWait(void*);
    void* (*m_detourOfWait)(void*) { nullptr };
#endif

    static constexpr unsigned wakesBetweenOffers = 8;
    class ParkedFrames;
    bool tryPassStackOn(ThreadFiber& current, ThreadFiber& next, bool willBeReleased);
    void* attachFrames(ThreadFiber&);
    void detachFrames(ThreadFiber&, size_t);
    bool tryLendStack(ThreadFiber&);
    void leaveBorrowedStack(ThreadStack*);
    void takeBackStacks();
    bool tryLetGoOf(ThreadFiber&);
    bool tryRelease(ThreadFiber&);
    static void* releaseAndSwitch(void* carrier);
    bool tryOffer(ThreadFiber&, ThreadCarrier* waker);
    bool mayMoveTo(const ThreadCarrier& taker) const { return taker.takesThreads() && taker.m_realmOfEntryScope == m_realmOfEntryScope; }
    void handOver(ThreadFiber&, ThreadCarrier& taker);
    bool tryGive(ThreadFiber&, ThreadCarrier& taker);
    void adopt(ThreadFiber&);
    ThreadFiber* claimOffer(ThreadCarrier& giver);
    void claimAllReleased();
    static void returnFromMovedFunction();
    [[noreturn]] static void SYSV_ABI didReturnFromMovedFunction(EncodedJSValue);
    void renewCredit();
    void offerReadyFibers(unsigned limit);
    ThreadFiber* takeReadyWhileSharing();
    bool hasOverdueOffer(MonotonicTime);
    ThreadFiber* stealOffer();
    void shareAtPoll();
    void shareBeforePreempting();
    ThreadCarrier* findBetterCarrier(ThreadFiber&);
    bool tryGiveToWaker(ThreadFiber&);
    void endTimedRun(ThreadFiber&);

    bool tryPutOffWaking(ThreadCarrier&);
    void wakeWhatWasPutOff();
    void idle();
    void endIdling()
    {
        m_inbox.fetch_sub(isIdleBit);
        ++m_numberOfEntries;
    }
    void ringEventLoop();

    static inline VMEntryRecord* recordOf(EntryFrame*);
    unsigned numberOfEntriesIntoVM() const;
    bool hasNativeFrames() const;
    bool hasRareState() const;
    void assertIsAtRest() const;
    bool hasRegExpStatics() const;
    bool lookAtHost();
    template<typename Function> void setThreadAside(bool hostHasState, const Function&);
    void setRareStateAside(const ScopedLambda<void()>&);
    void setStateOfJITAside(const ScopedLambda<void()>&); // And the rare state.
    // Without a fiber they are dropped.
    void setRegExpStaticsAside(ThreadFiber*);
    void takeBackRegExpStatics(ThreadFiber&);

    ThreadFiber& createFiber(ThreadFiber::Job, JSThread*);
    void destroyFiber(ThreadFiber&);
    inline void addFiber(ThreadFiber&);
    inline void removeFiber(ThreadFiber&);
    inline void willNeedScan(ThreadFiber&);
    void setCurrentFiber(ThreadFiber&);
    void leaveStack(ThreadFiber&);
    void giveStack(ThreadFiber&);
    bool tryPrepareStack(ThreadFiber&);
    void didFindNoStack(ThreadFiber&);
    void finishTurnOfNested(JSThread*);
    ThreadStack* tryChooseStack(const ThreadFiber&, bool mayShare = true);
    ThreadStack* tryTakeOwnStack(bool isForNewThread);
    void makeResident(ThreadStack&);
    bool tryCommit(ThreadStack&, bool isForNewThread);
    void releaseStacks(size_t count);
    void copyFramesAway(ThreadStack&);
    struct BufferSetAside;
    void setBuffersAside(ThreadFiber&, size_t sizeOfFrames);
    template<typename Function> void forEachBufferSetAside(const ThreadFiber&, const Function&);
    void takeBackBuffers(ThreadFiber&);
    bool tryAddSharedStack();
    void enterStack(ThreadStack&);
    void switchTo(ThreadFiber&, void** savedStackPointer);
    static void* putFramesInPlace(void* carrier);

    struct Timer {
        MonotonicTime deadline;
        ThreadFiber* fiber;
    };
    void addTimer(ThreadFiber&, MonotonicTime);
    void removeTimer(ThreadFiber&);
    void checkTimersBy(MonotonicTime);
    void setEarliestDeadline(MonotonicTime);
    Seconds timeUntilDeadline() const;
    void signalDeadlineIfDue(MonotonicTime now);
    void placeTimer(uint32_t, Timer);

    // For whoever is running the carrier.
    ThreadCarrierPool& m_pool;
    const unsigned m_index;
    VM* m_vm { nullptr };
    VMGroupMember* m_member { nullptr };
    ThreadScheduler::Client* m_client { nullptr };
    ThreadFiber* m_current { nullptr };
    ThreadStack* m_currentStack { nullptr };
    Published<ThreadFiber*> m_firstReady;
    ThreadFiber* m_lastReady { nullptr };
    Published<uint32_t> m_timesNothingWasReady;
    Published<unsigned> m_numberOfPreempted;
    ThreadFiber* m_timedFiber { nullptr };
    ThreadCarrier* m_takerOfCurrentFiber { nullptr };
    MonotonicTime m_startOfTimedRun;
    Seconds m_pauseInSharing;
    ThreadFiber* m_fiberToRelease { nullptr };
    ThreadStack* m_stackToReturn { nullptr };
    unsigned m_numberOfLentStacks { 0 };
    ThreadFiber* m_spareFiber { nullptr };
    ThreadCarrier* m_lastHelper { nullptr };
    ThreadCarrier* m_carrierToWake { nullptr };
    MonotonicTime m_timeToWake;
    VMEntryScope* m_entryScope { nullptr };
    const void* m_closureEntrypoint { nullptr };
    const void* m_slimClosureEntrypoint { nullptr };
    // Whether it has taken the Threads of a joiner, and whether it has asked another carrier to take its own.
    bool m_isHelping { false };
    bool m_hasInvited { false };
    // Within beginWait(), until anything has been done that the client could notice.
    bool m_hasJustLookedAtHost { false };
    bool m_keepsOrderOfJoins { false };
    bool m_wasLastBatchShort { false };
    MonotonicTime m_startOfBatch;
    uint8_t m_spinsToSkip { 0 };
    uint8_t m_failedSpins { 0 };
    uint64_t m_nextThreadID { 0 };
    uint64_t m_endOfThreadIDs { 0 };
    uintptr_t m_turnOfLastStart { 0 };
    uint32_t m_versionOfInput { 0 };
    unsigned m_urgentStartsForInput { 0 };
    unsigned m_urgentStartsForTimer { 0 };
    enum class NextStart : uint8_t { IsOrdinary, BeginsRemainder, ExtendsRemainder };
    NextStart m_nextStart { NextStart::IsOrdinary };
    // A new carrier is as far over its turn as can be. It may replace one on which a remainder blocks until older Threads are done.
    bool m_isTurnOfRemainders { true };
    std::optional<MonotonicTime> m_endOfTurn { -MonotonicTime::infinity() };
    uint32_t m_takenBeforeTurn { UINT32_MAX };
    unsigned m_indexOfQueueInTurn { 0 };
    uint64_t m_stateOfEventLoop { 0 };
    unsigned m_numberOfOwnLoops { 0 };
    unsigned m_quotaOfFibers { 0 };
    uint64_t m_dormanciesAtLastWait { 0 };
    Published<unsigned> m_numberOfFibersWithFrames;
    Published<unsigned> m_fibersOfLastHelper;
    unsigned m_trapsWithoutPreemption { 0 };
    unsigned m_preemptionsPutOff { 0 };
    unsigned m_deferralsSetAside { 0 };
    bool m_isPreempting { false };
    bool m_isEnding { false };
    Published<bool> m_mayHaveThreads;
    Published<uint32_t> m_numberOfSwitches;
    Published<uint64_t> m_numberOfFinishedThreads;
    Published<MonotonicTime> m_timeToTidy;
    // Zero if it has run out of work since.
    Published<MonotonicTime> m_endOfIdling;
    PromisesOfTurns m_promises;

    // Its Threads that have added a reaction to a pending promise.
    Lock m_registrantsLock;
    HashMap<uint64_t, JSThread*> m_registrants WTF_GUARDED_BY_LOCK(m_registrantsLock);
    uint64_t m_lastRegistrant { 0 };

    // What it has found while it was idle.
    ThreadCarrier* m_victim { nullptr };
    bool m_victimIsStranded { false };

    // Those that have not run since the collector scanned them are first.
    Vector<ThreadFiber*> m_fibers;
    unsigned m_numberOfScannedFibers { 0 };
    uint32_t m_versionOfLastScan { 0 };
    Vector<CodeBlock*> m_codeBlocksOfScannedFibers;
    Vector<std::unique_ptr<ThreadStacks>> m_mappings;
    ThreadStack* m_preparedStack { nullptr };
    Vector<ThreadFiber*> m_waitingForMemory;
    Vector<ThreadStack*> m_sharedStacks;
    // These two have the stacks that are never shared.
    Vector<ThreadStack*> m_freeStacks;
    Deque<ThreadStack*> m_residentStacks;
    static constexpr size_t usualNumberOfResidentStacks = 128;
    size_t m_limitOfResidentStacks { usualNumberOfResidentStacks };
    unsigned m_numberOfRepeatedReturns { 0 };
    MonotonicTime m_timeOfLastRelease;
    unsigned m_nextSharedStack { 0 };
    ThreadStack m_nativeStack;
    void* m_nativeStackPointer { nullptr };
    StackBounds* m_stackBoundsOfClient { nullptr };
    Vector<Timer> m_timers;
    Vector<Weak<JSGlobalObject>> m_earlierRealms;
    HashMap<uint64_t, ThreadMailbox*> m_mailboxesForCleanup;
    HashMap<uint64_t, JSThread*> m_listedOwners;

    void* m_eventLoop { nullptr };
    ThreadParker* m_firstWaiterForEvents { nullptr };
    MonotonicTime m_timerOfVM { MonotonicTime::infinity() };
    bool m_hasTimerOfVMFired { false };
    // Its only Thread blocks in its event loop.
    bool m_isDedicated { false };

    // For a client that has one loop for all.
    ThreadFiber* m_fiberInEventLoop { nullptr };
    Vector<ThreadFiber*> m_guestsOfEventLoop;
    unsigned m_numberOfLoopUsersInScript { 0 };
    bool m_eventLoopWaitsForUsers { false };
    Published<bool> m_isStoppedForIdling;

    struct {
        uint64_t nested, stolen, switches, copies, bytesCopied, preemptions, waitsForPinned, eventLoops, guests, moves, resumedBursts, spins;
    } m_counts { };

    alignas(64) std::atomic<uintptr_t> m_inbox { 0 };
    ThreadCarrierPool* const m_poolForWakers { &m_pool };
    std::atomic<uint32_t> m_requests { 0 };
    Published<uint32_t> m_numberOfEntries;
    Published<uint32_t> m_timesOutOfWork;
    Published<unsigned> m_numberOfFibers;
    Published<unsigned> m_numberOfLoopUsers;
    Published<unsigned> m_numberOfReservations;
    Published<bool> m_isOpen;
    Published<bool> m_isStuck;
    // It has not looked for work for a while. Unlike one that is stuck, it may be running the Threads of its own queue.
    enum class Engrossed : uint8_t { No, Lately, ForLong };
    Published<Engrossed> m_engrossed;
    // It has a Thread that cannot move, and runs no other.
    Published<bool> m_isPrivate;
    Published<bool> m_lastWaitWasForLock;
    // It has left a fiber while Threads were not kept apart.
    bool m_hasSharedFibers { false };
    std::atomic<bool> m_didRingEventLoop { false };
    bool m_hasCodeToInstall { false };
    std::atomic<ThreadCarrier*> m_inviter { nullptr };
    std::atomic<unsigned> m_requestsToResume { 0 };
    std::atomic<unsigned> m_requestedThreads { 0 };
    std::atomic<MonotonicTime> m_earliestDeadline { MonotonicTime::infinity() };
    Published<JSGlobalObject*> m_realmOfEntryScope;
    // See "Backlogs" in Threads.md.
    Published<bool> m_worksOffBacklog;
    // With the JIT. Not those that join() runs.
    Published<uint32_t> m_numberOfThreadsTakenInTurn;

    alignas(64) ReleasedFibers m_released;

    alignas(64) UnstartedThreads m_unstarted;
    Published<uint64_t> m_numberOfStartedThreads;
    // Less those that have been refused since. Both change under the pool's lock.
    size_t m_unstartedAtLastTryToGrow { 0 };
    Published<size_t> m_unstartedToRefuse; // The same for the last try that failed, since another may always be under way.

    // When a count was first seen to have its value. Racing observers can only get the time wrong.
    struct Sighting {
        Seconds age(uint32_t count, MonotonicTime now)
        {
            if (m_count != count) {
                m_time = now;
                m_count = count;
            }
            return now - m_time.get();
        }
        void forget() { m_count = UINT64_MAX; }

        Published<uint64_t> m_count { UINT64_MAX };
        Published<MonotonicTime> m_time;
    };
    alignas(64) Sighting m_sightingOfUnstarted;
    Sighting m_sightingOfReady;
    Sighting m_sightingOfStranded;
    alignas(64) Sighting m_sightingOfOffers;
    Sighting m_sightingOfRun;
    Published<MonotonicTime> m_timeToLookForReady;
    Published<MonotonicTime> m_timeToShareAtPoll;

    // The monitor's.
    alignas(64) Sighting m_sightingOfOldest;
    Sighting m_sightingOfWaiting;
    Sighting m_sightingOfBlocked;
    Sighting m_sightingOfSameThread;
    Sighting m_sightingOfOwnWork;
    Sighting m_sightingOfIdle;
    Sighting m_sightingOfEnds;
    Sighting m_sightingOfTaken;
    Sighting m_sightingOfUrgent;
    std::optional<uint32_t> m_endOfStartsDuringInput;
    uint64_t m_startedAtLastLook { 0 };
    unsigned m_copiesAtLastLook { 0 };
    MonotonicTime m_endOfCredit;

    // Under the pool's lock.
    RefPtr<Thread> m_nativeThread;
    JSGlobalObject* m_realmToStartIn { nullptr };
    bool m_hasVM { false };

    ThreadWorker m_worker;
};

class alignas(64) ThreadCarrierPool {
    WTF_MAKE_NONCOPYABLE(ThreadCarrierPool);
public:
    // From the same allocator as its owner, whose memory LeakSanitizer does not scan.
    void* operator new(size_t size, std::align_val_t alignment) { return fastAlignedMalloc(static_cast<size_t>(alignment), size); }
    void operator delete(void* pool) { fastFree(pool); }

    ThreadCarrierPool(VMGroup&, ThreadScheduler&);
    ~ThreadCarrierPool();

    ThreadCarrier& root() { return m_root; }
    bool isTerminating() const { return m_isTerminating.load(); }
    void setRefusesThreads(bool value) { m_refusesThreads.store(value); }
    void terminateThreads();
    void terminateThreadsForGood();
    // It has a Thread, so the termination cannot have ended.
    void includeInTermination(ThreadCarrier&);
    // False if no thread is left.
    bool addWaiterForAllThreads(ThreadWaiter&);
    void wakeWaitersForAllThreads();
    bool areOtherThreadsBlocked(ThreadCarrier&, bool otherGroupsMayNotify = true);
    // Changes when a Thread has run.
    uint32_t numberOfSwitchesOfThreads();
    void wakeMonitorIfAsleep();
    // For what can wait until the next look of a monitor that dozes.
    void ensureMonitorLooksAgain();
    void shutDown();
    void destroyVMs();
    void waitForDestroyedVMs();
    void forEachRealm(const ScopedLambda<void(JSGlobalObject*)>&);

    // See ThreadReactions. False if that Thread has ended.
    bool tryDeliver(VM&, uint64_t registrant, JSCell*);
    void didBecomeDormant() { ++m_timesDormancyBegan; }
    void didEndDormancy();
    bool areAllDormant() const { return m_areAllDormant.load(); }
    void forEachRegistrant(const ScopedLambda<void(JSThread*, ThreadMailbox&)>&);
    bool findThatAllAreDormant();
    // Its ID, or 0.
    uint64_t findDormantThreadWithBlockedJoiner();
    bool throwIfRootIsInDeadlock(VM&);
    // Threads that are going to end a deadlock by themselves.
    std::atomic<unsigned> numberOfDeadlockFinders { 0 };

private:
    friend class ThreadCarrier;
    friend class ThreadParker;

    std::span<ThreadCarrier* const> carriers() const
    {
        size_t size = m_numberOfCarriers;
        return { m_carriers.get(), size };
    }

    struct Survey {
        // Idle, with news.
        ThreadCarrier* withNews { nullptr };
        // One of its Threads may start although no core is free.
        ThreadCarrier* stranded { nullptr };
        unsigned numberWithNews { 0 };
        bool rootHasNews { false };
        ThreadCarrier* victim { nullptr };
        size_t numberOfUnstarted { 0 };
        // Idle, and with the fewest fibers.
        ThreadCarrier* host { nullptr };
        unsigned fewestFibers { UINT_MAX };
        // Any that is idle.
        ThreadCarrier* taker { nullptr };
        unsigned numberOfOffers { 0 };
        bool hasOverdueOffer { false };
        unsigned numberOfOpen { 0 };
        // Private since a wait for a Lock, which a further Thread would probably want too. Zero if they are to be replaced all the same.
        unsigned numberBehindLocks { 0 };
        bool isAnyBehindLock { false };
        unsigned numberOfEmpty { 0 };
        unsigned numberOfRunning { 0 };
        // These count as stuck and not as running, but they do use a core.
        unsigned numberOfLongRunning { 0 };
        // Running, with more than one fiber.
        unsigned numberOfCrowded { 0 };
        uint64_t activity { 0 };
    };
    Survey survey(ThreadCarrier& first, MonotonicTime);
    bool isFull(const Survey& survey) const { return survey.numberOfOpen + survey.numberBehindLocks >= m_targetSize || m_cannotGrow; }
    using Engrossed = ThreadCarrier::Engrossed;
    ThreadCarrier* findStranded(const Survey&, std::span<ThreadCarrier* const>, MonotonicTime);
    bool needsCarrierForStranded(const Survey&) const;
    unsigned mostOpenCarriers() const { return std::max(m_targetSize + std::min(m_targetSize, Options::jsThreadSpareCarriers()), m_keepsThreadsApart ? m_mostThreadsKeptApart.get() : 0); }
    unsigned width() const { return std::min(m_targetSize, m_numberOfCores); }
    bool canHost(const Survey&) const;
    bool hasFreeCore(const Survey&, unsigned otherSpinners = 0, unsigned alsoRunning = 0) const;
    size_t numberOfWorkersNeeded(const Survey&) const;

    void waitForWork(ThreadCarrier&);
    void avoidCoresOfOthers(ThreadCarrier&, MonotonicTime);
    bool hasWorkFor(ThreadCarrier&, const Survey&);
    bool askBusyCarriersToShare(MonotonicTime);
    bool tryWake(ThreadWorker&);
    bool tryWakeWorker();
    void wakeWorkerFor(ThreadCarrier& carrier) { tryWake(carrier.m_worker); }
    void ensureLookout()
    {
        if (!m_lookouts.load()) [[unlikely]]
            addLookout();
    }
    void addLookout();
    void didOffer();

    bool tryReserveStack();
    std::unique_ptr<ThreadStacks> takeReservedStack();
    bool tryActivate(ThreadCarrier&, JSGlobalObject*);
    void didFailToGrow();
    bool tryAddCarrier(uint32_t requests = 0);
    void runNativeThread(ThreadCarrier&, const ScopedLambda<void(VM&, JSGlobalObject*)>& didCreateVM);
    uint64_t numberOfLiveThreads() const;

    void wakeMonitor();
    void runMonitor();
    bool watch(ThreadCarrier&, MonotonicTime now, MonotonicTime& next);
    void startOverdueThreads(const Survey&, MonotonicTime);
    static constexpr unsigned mostSlicesOfCredit = 150;
    bool updateBacklog(MonotonicTime now);
    JSThread* takeUrgent(bool onlyBehindOthers = false);
    // Those that run may be spinning until an old one has started.
    JSThread* takeUrgentAsOverdue() { return m_areOnlyUrgentOverdue || m_turnOfOverdue++ % 2 ? takeUrgent() : nullptr; }
    bool isLeftBehind(const ThreadCarrier& carrier) const { return m_hasBacklog && carrier.m_index != m_indexOfLastStarter && !carrier.m_worksOffBacklog; }
    void terminate(ThreadCarrier&);
    void deactivateIfNoThreadIsLeft();
    void letRootEndIfAllAreDormant();
    void keepRootAliveAgain();
    bool canNoThreadGoOn();
    bool doesSleepingThreadDeferCollections();
    MonotonicTime askRootToLookForDeadlock(MonotonicTime now);
    static void reportIfIdleRootIsInDeadlock(VM&);

    VMGroup& m_group;
    ThreadScheduler& m_scheduler;
    ThreadCarrier* m_onlyRoot { &m_root };
    Published<ThreadCarrier**> m_carriers { &m_onlyRoot };
    Published<unsigned> m_numberOfCarriers { 1 };
    bool m_hasLimitOnMemory { false };
    bool m_movesThreads { false };
    Published<bool> m_keepsThreadsApart;
    Published<bool> m_growsDespiteLocks;
    Published<bool> m_isAnyEngrossed;
    Published<unsigned> m_mostThreadsKeptApart;
    // Threads only move between carriers that began in the same one.
    const void* m_firstRealm { nullptr };
    Published<bool> m_hasSeveralRealms;
    bool updateWhetherToKeepThreadsApart();
    void stopKeepingThreadsApart();
    size_t m_numberOfAffordableCarriers { 0 };
    unsigned m_numberOfExtraCarriers { 0 };
    bool isSurveySlow() const { return m_numberOfCarriersInUse > 4 * m_targetSize + 1; }
    // The others have had no Thread for a while. Only the monitor looks at them, and takes back one that turns out to have work.
    std::span<ThreadCarrier* const> carriersInUse(const ThreadCarrier& own) const
    {
        size_t count = std::max<size_t>(m_numberOfCarriersInUse, own.m_index + 1);
        return carriers().first(count);
    }
    void updateCarriersInUse(MonotonicTime now);
    bool tryTakeCarrierIntoUse(uint32_t requests);
    bool isExtra(const ThreadCarrier& carrier) const { return carrier.m_index > 2 * m_targetSize; }
    Published<unsigned> m_numberOfCarriersInUse { 1 };
    MonotonicTime m_timeToUseFewerCarriers;
    bool trySleepUntilNews(ThreadCarrier&);
    unsigned m_targetSize { 0 };
    unsigned m_numberOfCores { 0 };
    std::atomic<bool> m_hasMonitor { false };
    // The root's event loop is being kept alive.
    std::atomic<bool> m_isActive { false };
    // Changes under m_dormancyLock, which is taken under any other.
    std::atomic<bool> m_areAllDormant { false };
    std::atomic<bool> m_isTerminating { false };
    std::atomic<bool> m_refusesThreads { false };
#if BUSE(HARDENED_MALLOC)
    std::atomic<ThreadCarrier*> m_watcherOfRetiredPages { nullptr };
#endif
    Published<bool> m_cannotGrow;
    Published<bool> m_hasBacklog;
    Published<bool> m_marksNoneAsUrgent;
    Published<bool> m_takesUrgentFirst;
    Published<unsigned> m_indexOfLastStarter;

    // Work that is left for later needs somebody who is going to look for it.
    static constexpr uint32_t workerNapsBit = 1;
    static constexpr uint32_t monitorLooksBit = 2;
    static constexpr uint32_t oneSpinningWorker = 4;
    alignas(64) std::atomic<uint32_t> m_lookouts { 0 };

    alignas(64) ThreadPlatform::Futex m_monitorIsWoken { 0 };
    std::atomic<bool> m_monitorIsAsleep { false };
    // It then counts as asleep too. See "The monitor" in Threads.md.
    std::atomic<bool> m_monitorDozes { false };
    std::atomic<MonotonicTime> m_deadlineOfMonitor { MonotonicTime::infinity() };
    std::atomic<ThreadCarrier*> m_overdueVictim { nullptr };
    std::atomic<uint64_t> m_nextThreadID { 1 };
    std::atomic<unsigned> m_numberOfDedicatedCarriers { 0 };
    MonotonicTime m_timeOfLastOverdueStart;
    MonotonicTime m_timeToTryGrowing;
    ThreadCarrier::Sighting m_sightingOfFinished;
    unsigned m_numberOfOverdueStarts { 1 };
    MonotonicTime m_timeOfNewStarter;
    MonotonicTime m_earliestBacklog;
    MonotonicTime m_startOfBacklog;
    int64_t m_finishedBeforeBacklog { 0 };
    MonotonicTime m_endOfUrgency;
    MonotonicTime m_endOfRecentInput;
    uint32_t m_versionOfInput { 0 };
    bool m_hadUnstarted { false };
    Published<bool> m_areOnlyUrgentOverdue;
    std::atomic<unsigned> m_turnOfOverdue { 0 };

    alignas(64) std::atomic<uint64_t> m_timesDormancyBegan { 0 };
    std::atomic<uint64_t> m_timesDormancyEnded { 0 };
    Lock m_dormancyLock;
    ThreadCarrier::Sighting m_sightingOfSameThreads;
    Seconds m_ageToLookForDeadlock;
    std::atomic<bool> m_isRootAskedToLookForDeadlock { false };
    std::atomic<bool> m_hasTaskToLookForDeadlock { false };
    std::atomic<bool> m_wasStuckAtLastLook { false };
    uint64_t m_threadOfReportedDeadlock { 0 };

    // Never held by a thread that is stopped for a collection.
    Lock m_lock;
    Condition m_didChangeState;
    RefPtr<Thread> m_monitor;
    Vector<FixedVector<ThreadCarrier*>> m_listsOfCarriers;
    Vector<std::unique_ptr<ThreadStacks>> m_reservedStacks;
    JSGlobalObject* m_realm { nullptr };
    AOT::Instance* m_instanceOfRealm { nullptr };
    Published<unsigned> m_numberOfStartingCarriers;
    unsigned m_numberOfRetiredCarriers { 0 };
    unsigned m_numberOfEndedCarriers { 0 };
    Vector<ThreadCarrier*> m_carriersThatFailedToStart; // They count as retired and ended until they are tried again.
    bool m_isShuttingDown { false };
    bool m_destroysVMs { false };
    ThreadWaiterQueue m_waitersForAllThreads;

    ThreadCarrier m_root;
};

ALWAYS_INLINE uint64_t ThreadCarrier::takeThreadID()
{
    if (m_nextThreadID == m_endOfThreadIDs) [[unlikely]] {
        uint64_t count = std::min<uint64_t>(m_numberOfStartedThreads / 64 + 1, 4096);
        m_nextThreadID = m_pool.m_nextThreadID.fetch_add(count);
        m_endOfThreadIDs = m_nextThreadID + count;
    }
    return m_nextThreadID++;
}

inline bool ThreadCarrier::passesOffersOn() const
{
    return m_isPrivate && !m_pool.m_hasSeveralRealms;
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
