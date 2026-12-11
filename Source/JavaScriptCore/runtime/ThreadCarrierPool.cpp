/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadCarrierInlines.h"

#include "AOTImage.h"
#include "AOTInstanceViews.h"
#include "AOTModuleHost.h"
#include "AddressSpaceBudget.h"
#include "JSCInlines.h"
#include "JSThread.h"
#include "MarkedBlockCage.h"
#include "ThreadMemory.h"
#include <wtf/NumberOfCores.h>
#include <wtf/OSAllocator.h>
#include <wtf/Scope.h>
#include <wtf/StackPointer.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

// How long a carrier with news is left to the one that woke it, which may be about to park.
static constexpr Seconds timeForHandOff = 1_us;
static constexpr Seconds timeToSpin = 40_us;

ThreadCarrierPool::ThreadCarrierPool(VMGroup& group, ThreadScheduler& scheduler)
    : m_group(group)
    , m_scheduler(scheduler)
    , m_root(*this, 0)
{
}

ThreadCarrierPool::~ThreadCarrierPool()
{
    for (ThreadCarrier* carrier : carriers().subspan(1))
        delete carrier;
}

// Workers.

auto ThreadCarrierPool::survey(ThreadCarrier& first, MonotonicTime now) -> Survey
{
    Survey result;
    auto all = carriers();
    Seconds stealDelay = Seconds::fromMicroseconds(Options::jsThreadStealDelay());
    unsigned fibersOfHost = UINT_MAX;
    for (size_t count = all.size(), index = first.m_index; count--; index = index + 1 < all.size() ? index + 1 : 0) {
        ThreadCarrier& carrier = *all[index];
        uintptr_t inbox = carrier.m_inbox.load();
        bool isIdle = inbox & ThreadCarrier::isIdleBit;
        bool isWanted = isIdle && ThreadCarrier::hasNews(inbox);
        result.activity += carrier.m_numberOfEntries + carrier.m_numberOfStartedThreads;
        if (isWanted) {
            ++result.numberWithNews;
            result.rootHasNews |= !index;
            if (!result.due && ((inbox & ThreadCarrier::isUrgentBit) || carrier.m_sightingOfNews.age(carrier.m_numberOfEntries, now) >= timeForHandOff))
                result.due = &carrier;
        }
        if (uint32_t size = carrier.m_unstarted.size()) {
            result.numberOfUnstarted += size;
            if (!result.victim && carrier.m_sightingOfUnstarted.age(carrier.m_unstarted.timesEmptied(), now) >= stealDelay)
                result.victim = &carrier;
        }
        if (unsigned offers = isIdle ? 0 : carrier.m_released.numberOfOffers.get()) {
            result.numberOfOffers += offers;
            result.hasOverdueOffer = result.hasOverdueOffer || carrier.hasOverdueOffer(now);
        }
        if (!carrier.takesThreads() || (carrier.m_isStuck && !isIdle))
            continue;
        unsigned fibers = carrier.m_numberOfFibers;
        ++result.numberOfOpen;
        result.numberOfRunning += !isIdle;
        result.numberOfEmpty += !fibers;
        result.numberOfCrowded += m_movesThreads && !isIdle && carrier.numberOfFibers() > 1;
        if (!fibers || (isIdle && !isWanted))
            result.fewestFibers = std::min(result.fewestFibers, fibers);
        if (isIdle && !isWanted && fibers < fibersOfHost) {
            fibersOfHost = fibers;
            result.host = &carrier;
        }
    }
    result.taker = result.host;
    if (fibersOfHost > result.fewestFibers)
        result.host = nullptr;
    return result;
}

bool ThreadCarrierPool::canHost(const Survey& survey) const
{
    return survey.host && (!survey.fewestFibers || isFull(survey)) && survey.numberOfRunning < m_numberOfCores;
}

bool ThreadCarrierPool::hasFreeCore(const Survey& survey) const
{
    // Without lending, a carrier with news is waiting for a core for its own worker.
    bool rootRuns = !m_root.isInBlockingCall();
    unsigned waiting = m_lends.load() ? 0 : survey.numberWithNews - (rootRuns && survey.rootHasNews);
    return survey.numberOfRunning + rootRuns + waiting < m_numberOfCores;
}

size_t ThreadCarrierPool::numberOfWorkersNeeded(const Survey& survey) const
{
    return (survey.due ? survey.numberWithNews : 0) + (survey.victim && canHost(survey) ? survey.numberOfUnstarted : 0) + (survey.taker && hasFreeCore(survey) ? survey.numberOfOffers : 0);
}

// For a worker that has a core and nothing to do. True if it is worth its while to look again soon.
bool ThreadCarrierPool::askBusyCarriersToShare(MonotonicTime now)
{
    // About what it costs to move a Thread and what it has in the caches.
    constexpr Seconds patience = 4_us;
    // A trap changes the protection of a page, twice.
    constexpr Seconds patienceBeforeTrap = 300_us;
    bool looksAgain = false;
    for (ThreadCarrier* carrier : carriers()) {
        if (now < carrier->m_timeToLookForReady || !carrier->hasOtherThreads())
            continue;
        uintptr_t inbox = carrier->m_inbox.load();
        if (inbox & ThreadCarrier::isIdleBit)
            continue;
        carrier->m_timeToLookForReady = now + patience;
        if (!carrier->m_firstReady && !(inbox & ~ThreadCarrier::inboxBits))
            continue;
        if (carrier->m_sightingOfReady.age(carrier->m_timesNothingWasReady, now) < patience) {
            looksAgain = true;
            continue;
        }
        carrier->renewCredit();
        if (carrier->m_sightingOfRun.age(carrier->m_numberOfSwitches, now) >= patienceBeforeTrap && now >= carrier->m_timeToShareAtPoll) {
            carrier->m_timeToShareAtPoll = now + patienceBeforeTrap;
            carrier->m_requests.fetch_or(ThreadCarrier::ShareAtPoll);
            wakeMonitor();
        }
    }
    return looksAgain;
}

bool ThreadCarrierPool::tryWake(ThreadWorker& worker)
{
    uint32_t state = worker.state.load();
    if (state < ThreadWorker::Napping)
        return false;
    // Counted first, because the worker may stop spinning at once.
    m_lookouts += oneSpinningWorker;
    if (!worker.state.compare_exchange_strong(state, ThreadWorker::Spinning)) {
        if ((m_lookouts -= oneSpinningWorker) < oneSpinningWorker)
            wakeMonitor();
        return false;
    }
    worker.state.wake();
    return true;
}

bool ThreadCarrierPool::tryWakeWorker()
{
    // Without lending, the root's can only wake another.
    return std::ranges::any_of(carriers().subspan(1), [&](ThreadCarrier* carrier) {
        return tryWake(carrier->m_homeWorker);
    }) || tryWake(m_root.m_homeWorker);
}

void ThreadCarrierPool::wakeWorkerFor(ThreadCarrier& carrier)
{
    if (!m_lends.load())
        tryWake(carrier.m_homeWorker);
    else if (m_lookouts.load() < oneSpinningWorker && !tryWakeWorker())
        wakeMonitorIfAsleep();
}

NEVER_INLINE void ThreadCarrierPool::addLookout()
{
    if (tryWakeWorker())
        return;
    m_lookouts |= monitorLooksBit;
    if (m_monitorIsAsleep.load() || carriers().size() <= m_targetSize)
        wakeMonitor();
}

void ThreadCarrierPool::didOffer()
{
    if (m_lookouts.load() >= oneSpinningWorker)
        return;
    auto others = carriers().subspan(1);
    auto sleeper = std::ranges::find_if(others, [](ThreadCarrier* carrier) {
        return carrier->m_homeWorker.state.load(std::memory_order_relaxed) >= ThreadWorker::Napping && carrier->takesThreads();
    });
    if (sleeper == others.end() || !hasFreeCore(survey(m_root, MonotonicTime::now())) || !tryWake((*sleeper)->m_homeWorker))
        ensureLookout();
}

ThreadCarrier* ThreadCarrierPool::tryEnterAny(ThreadWorker& worker, ThreadCarrier& home, const Survey& survey)
{
    bool lends = m_lends.load();
    if (!lends && ThreadCarrier::hasNews(home.m_inbox.load()) && home.tryEnter(worker))
        return &home;
    if (survey.due) {
        if (!lends)
            tryWake(survey.due->m_homeWorker);
        else if (survey.due->tryEnter(worker))
            return survey.due;
    }
    if (survey.hasOverdueOffer && survey.taker && survey.numberOfRunning < m_numberOfCores) {
        if (home.takesThreads() && home.tryEnter(worker))
            return &home;
        if (!lends)
            tryWake(survey.taker->m_homeWorker);
        else if (survey.taker->tryEnter(worker))
            return survey.taker;
    }
    if (!survey.victim)
        return nullptr;
    if (!canHost(survey)) {
        if (!isFull(survey) && !survey.numberOfEmpty && !m_numberOfStartingCarriers)
            wakeMonitor();
        return nullptr;
    }
    if (!lends && survey.host != &home) {
        tryWake(survey.host->m_homeWorker);
        return nullptr;
    }
    if (!survey.host->tryEnter(worker))
        return nullptr;
    survey.host->m_victim = survey.victim;
    return survey.host;
}

ThreadCarrier& ThreadCarrierPool::findCarrier(ThreadWorker& worker, ThreadCarrier& last)
{
    auto& home = *std::bit_cast<ThreadCarrier*>(std::bit_cast<uintptr_t>(&worker) - OBJECT_OFFSETOF(ThreadCarrier, m_homeWorker));
    auto look = [&] {
        return survey(m_lends.load() ? last : home, MonotonicTime::now());
    };

    Survey found = look();
    if (last.m_unstarted.size())
        found.victim = &last;
    if (ThreadCarrier* carrier = tryEnterAny(worker, home, found))
        return *carrier;

    worker.state.store(ThreadWorker::Spinning);
    m_lookouts += oneSpinningWorker;
    Seconds patience = timeToSpin;
    Seconds nap = 0_s;
    for (uint64_t activity = found.activity; ;) {
        if (m_lookouts.load() & monitorLooksBit)
            m_lookouts &= ~monitorLooksBit;
        wakeMonitorIfAsleep();

        MonotonicTime start = MonotonicTime::now();
        for (MonotonicTime now = start; ;) {
            found = look();
            if (ThreadCarrier* carrier = tryEnterAny(worker, home, found)) {
                worker.state.store(ThreadWorker::Busy);
                size_t spinning = (m_lookouts -= oneSpinningWorker) / oneSpinningWorker;
                // Others have counted on this worker until now.
                if (spinning < 2) {
                    found = look();
                    found.numberOfOffers -= !!found.numberOfOffers;
                    found.numberOfUnstarted -= carrier->m_victim && found.numberOfUnstarted;
                    for (size_t needed = std::min<size_t>(numberOfWorkersNeeded(found), 3); needed > spinning && tryWakeWorker(); --needed) { }
                    if (found.numberWithNews || found.numberOfUnstarted || found.numberOfCrowded)
                        ensureLookout();
                }
                return *carrier;
            }
            if (found.numberOfCrowded && found.taker && hasFreeCore(found) && (askBusyCarriersToShare(now) || found.numberOfOffers))
                patience = std::max(patience, timeToSpin / 4);
            if (now - start >= patience || (!hasFreeCore(found) && !(m_numberOfCores > 1 && found.numberOfUnstarted && !found.victim && canHost(found) && now - start < timeToSpin / 4)))
                break;
            // Each look takes cache lines away from the carriers that are running.
            MonotonicTime next = now + std::clamp((now - start) / 4, 0.25_us, 4_us) * std::min<uint32_t>(m_lookouts.load() / oneSpinningWorker, 4);
            do
                spinLoopPause(1);
            while ((now = MonotonicTime::now()) < next && (m_lends.load() || !ThreadCarrier::hasNews(home.m_inbox.load())));
        }

        // While carriers hand off to each other, one worker keeps looking now and then, or each of them would have to wake one.
        bool isBusy = std::exchange(activity, found.activity) != found.activity || found.numberWithNews || found.numberOfUnstarted || found.numberOfCrowded;
        bool leavesItToMonitor = isBusy && !hasFreeCore(found);
        if (leavesItToMonitor) {
            m_lookouts |= monitorLooksBit;
            wakeMonitorIfAsleep();
        }
        bool naps = isBusy && !leavesItToMonitor && !(m_lookouts.fetch_or(workerNapsBit) & workerNapsBit);
        uint32_t state = naps ? ThreadWorker::Napping : ThreadWorker::Sleeping;
        worker.state.store(state);
        bool isLast = !(m_lookouts -= oneSpinningWorker);
        found = look();
        uintptr_t inboxOfHome = home.m_inbox.load();
        bool isNeeded = m_lends.load() ? !!found.due : (inboxOfHome & ThreadCarrier::isIdleBit) && ThreadCarrier::hasNews(inboxOfHome);
        if (!isNeeded && !(isLast && (found.numberWithNews || found.numberOfUnstarted))) {
            if (isLast && m_isActive.load() && !numberOfLiveThreads())
                wakeMonitor();
            nap = std::clamp(nap * 1.25, 20_us, 200_us);
            worker.state.sleepIf(state, naps ? nap : Seconds::infinity());
        }
        bool wasWoken = !worker.state.compare_exchange_strong(state, ThreadWorker::Spinning);
        if (wasWoken)
            nap = 0_s;
        else
            m_lookouts += oneSpinningWorker;
        if (naps)
            m_lookouts &= ~workerNapsBit;
        patience = wasWoken ? timeToSpin : 0_s;
    }
}

// On the worker's own stack, if it has one. Returns where the next carrier goes on.
void* ThreadCarrierPool::runWorker(void* argument)
{
    auto& last = *static_cast<ThreadCarrier*>(argument);
    ThreadCarrierPool& pool = last.m_pool;
    ThreadWorker& worker = *last.m_worker;
    // A signal handler writes errno, which the monitor does not read.
    bool lends = pool.m_lends.load();
    if (lends || &worker != &last.m_homeWorker) {
        worker.hasOwnThreadPointer = false;
        ThreadPlatform::setThreadPointer(pool.m_threadPointerOfMonitor);
    }
    bool hasNews = last.leave();
    bool stays = hasNews && (lends || &worker == &last.m_homeWorker) && last.tryEnter(worker);
    if (hasNews && !stays)
        last.hurry();
    ThreadCarrier& next = stays ? last : pool.findCarrier(worker, last);
    if (ThreadPlatform::currentThreadPointer() != next.m_threadPointer)
        ThreadPlatform::setThreadPointer(next.m_threadPointer);
    return next.m_stackPointerWhileIdle;
}

// Making carriers.

namespace {

// A thread is refused while the process can still allocate, and start the collector's threads.
static bool tryWhileLeavingRoom(NOESCAPE const Invocable<bool()> auto& map)
{
    constexpr size_t size = 128 * MB;
    void* room = OSAllocator::tryReserveAndCommit(size);
    if (!room)
        return false;
    bool didMap = map();
    OSAllocator::releaseDecommitted(room, size, 0);
    return didMap;
}

// A VM cannot fail to be made. So what it needs for compiled code is mapped first.
class RoomForVMOfThread {
public:
#if ENABLE(AOT)
    explicit RoomForVMOfThread(AOT::Instance* instance)
        : m_instance(instance)
    {
    }

    bool tryReserve(VM& vm, unsigned numberOfVMs)
    {
        if (!vm.hasCompiledCode())
            return tryWhileLeavingRoom([] { return true; });
        constexpr bool leavesRoomForEachStartingThread = true;
        m_pages = AOT::tryReservePagesForNewThread(leavesRoomForEachStartingThread);
        auto map = [&] {
            return m_mappings.tryMap(vm, m_instance, !m_pages.pages) && AOT::tryReserveStructureRows(numberOfVMs);
        };
        if (!m_pages.isRefused && (m_pages.pages ? map() : tryWhileLeavingRoom(map)))
            return true;
        release();
        return false;
    }

    void release() const
    {
        AOT::releasePagesForNewThread(m_pages.pages);
        m_mappings.release();
    }

    void adopt() const
    {
        AOT::adoptPagesForNewThread(m_pages.pages);
        m_mappings.adopt();
    }

    static void didCreateVM(VM& vm, JSGlobalObject* realm)
    {
        if (!vm.hasCompiledCode() || !hasAddressSpaceLimit())
            return;
        // Asking for it maps this thread's view.
        RELEASE_ASSERT(realm->aotInstance() || !realm->aotHomeInstance());
        AOT::didStartThread(nullptr);
    }

private:
    AOT::Instance* m_instance;
    AOT::PagesForNewThread m_pages;
    AOT::MappingsForNewThread m_mappings;
#else
    explicit RoomForVMOfThread(AOT::Instance*) { }
    bool tryReserve(VM&, unsigned) { return tryWhileLeavingRoom([] { return true; }); }
    void release() const { }
    void adopt() const { }
    static void didCreateVM(VM&, JSGlobalObject*) { }
#endif
};

} // anonymous namespace

// A new heap takes a block for each kind of cell before its thread can be given an error.
static bool cageHasRoomForThread(VM& vm, bool mayCollect)
{
    if (!MarkedBlockCage::isRequired())
        return true;
    MarkedBlockCage& cage = vm.heap.cage();
    if (static_cast<uint64_t>(cage.usedIndices().count) << MarkedBlockCage::shift < g_jscConfig.markedBlockCageSize / 2)
        return true;
    auto hasRoom = [&] {
        std::array<void*, 128> blocks;
        size_t count = 0;
        while (count < blocks.size() && (blocks[count] = cage.tryAllocateAligned(MarkedBlock::blockSize, MarkedBlock::blockSize)))
            ++count;
        for (void* block : std::span { blocks }.first(count))
            cage.free(block);
        return count == blocks.size();
    };
    return hasRoom() || (mayCollect && vm.heap.tryCollectForExhaustedCage(nullptr, nullptr) && hasRoom());
}

static bool tryGiveStack(ThreadWorker& worker)
{
    // Signal handlers run on it.
    constexpr size_t size = 256 * KB;
    if (!ThreadPlatform::mayLend || !worker.stack.empty())
        return true;
    worker.stack = ThreadPlatform::tryMapStacks(size);
    return !worker.stack.empty();
}

bool ThreadCarrierPool::tryAddCarrier(uint32_t requests)
{
    assertIsHeld(m_lock);
    VM& rootVM = m_group.rootVM();
    unsigned index = m_numberOfCarriers;
    if (!m_realm || index >= UINT16_MAX || index - m_numberOfRetiredCarriers > Options::maxJSThreads() || !cageHasRoomForThread(rootVM, false))
        return false;
    std::unique_ptr<ThreadCarrier> carrier { new ThreadCarrier(*this, index) };
    RoomForVMOfThread room { m_instanceOfRealm };
    if (!tryGiveStack(carrier->m_homeWorker) || !carrier->tryAddSharedStack() || !room.tryReserve(rootVM, index + 1 - m_numberOfEndedCarriers))
        return false;
    carrier->m_client = &m_scheduler.client();
    carrier->m_realmToStartIn = m_realm;
    carrier->m_requests.store(requests);

    auto entry = [this, room, carrier = carrier.get(), startedByRoot = m_root.m_numberOfStartedThreads.get()] {
        ThreadMemory::didStartNativeThread();
        carrier->m_nativeStack.setBounds(ThreadPlatform::adoptNativeStack());
        bool didRun = false;
        m_scheduler.client().runNativeThread([&] {
            didRun = true;
            room.adopt();
            VMGroup::setOriginOfCurrentStack(currentStackPointer());
            runNativeThread(*carrier, [](VM& vm, JSGlobalObject* realm) {
                RoomForVMOfThread::didCreateVM(vm, realm);
            });
            VMGroup::setOriginOfCurrentStack(nullptr);
        });
        if (didRun)
            return;
        room.release();
        Locker locker { m_lock };
        carrier->m_realmToStartIn = nullptr;
        m_timeToTryGrowing = MonotonicTime::now() + 100_ms;
        // A Thread is not failed for what was missing before it was made.
        m_cannotGrow = m_root.m_numberOfStartedThreads == startedByRoot || !m_mayTryAgainAtOnce.exchange(false);
        --m_numberOfStartingCarriers;
        ++m_numberOfRetiredCarriers;
        ++m_numberOfEndedCarriers;
        m_didChangeState.notifyAll();
        wakeMonitor();
    };
    carrier->m_nativeThread = Thread::tryCreate("JS Thread"_s, WTF::move(entry), ThreadType::JavaScript, Thread::defaultQOS, Thread::defaultSchedulingPolicy, StackAllocationSpecification::RequestCommittedSize(2 * MB));
    if (!carrier->m_nativeThread) {
        room.release();
        return false;
    }

    // Workers may still be reading the earlier lists.
    if (m_listsOfCarriers.isEmpty() || index == m_listsOfCarriers.last().size()) {
        FixedVector<ThreadCarrier*> list(std::max(2 * index, 64u));
        std::ranges::copy(carriers(), list.begin());
        m_carriers = list.begin();
        m_listsOfCarriers.append(WTF::move(list));
    }
    m_carriers.get()[index] = carrier.release();
    ++m_numberOfCarriers;
    ++m_numberOfStartingCarriers;
    return true;
}

NEVER_INLINE void ThreadCarrierPool::runNativeThread(ThreadCarrier& carrier, const ScopedLambda<void(VM&, JSGlobalObject*)>& didCreateVM)
{
    AtomStringTable* ownAtomStringTable = Thread::currentSingleton().setCurrentAtomStringTable(m_group.rootVM().atomStringTable());
    RefPtr<VM> protectedVM = VM::createForThread(m_group);
    VM& vm = *protectedVM;
    VMGroupMember& member = *vm.groupMember();
    {
        JSLockHolder apiLocker(vm);
        vm.ensureTerminationException();
        carrier.m_vm = &vm;
        carrier.m_member = &member;
        member.carrier = &carrier;
        carrier.m_promises.attach(vm);
        JSGlobalObject* realm = carrier.m_realmToStartIn;
        member.realmState = makeUnique<ThreadRealmState>(realm);
        carrier.m_client->didCreateVM(vm, realm);
        didCreateVM(vm, realm);
#if ENABLE(AOT)
        AOT::ensureViewForCurrentThread(realm);
#endif
        member.memory = makeUnique<ThreadMemory>(vm);
        {
            Locker locker { m_lock };
            carrier.m_realmToStartIn = nullptr;
            carrier.m_hasVM = true;
            carrier.m_isOpen = true;
            --m_numberOfStartingCarriers;
            m_didChangeState.notifyAll();
        }
        wakeMonitor();

        carrier.run(vm);

        carrier.m_promises.detach(vm);
        member.memory = nullptr;
        carrier.m_client->willDestroyVM(vm);
    }
    m_group.forgetStack(vm);
    {
        Locker locker { m_lock };
        ++m_numberOfEndedCarriers;
        m_didChangeState.notifyAll();
        while (!m_destroysVMs)
            m_didChangeState.wait(m_lock);
    }
    {
        JSLockHolder apiLocker(vm);
        protectedVM = nullptr;
    }
    Thread::currentSingleton().setCurrentAtomStringTable(ownAtomStringTable);
}

uint64_t ThreadCarrierPool::numberOfLiveThreads() const
{
    // In this order, zero means that there was a moment without any.
    uint64_t count = 0;
    for (ThreadCarrier* carrier : carriers())
        count -= carrier->m_numberOfFinishedThreads;
    for (ThreadCarrier* carrier : carriers())
        count += carrier->m_numberOfStartedThreads;
    return count;
}

// A Thread cannot fail to park. So under a limit on memory it is refused unless there is a stack for each that has none.
NEVER_INLINE bool ThreadCarrierPool::tryReserveStack()
{
    constexpr int64_t numberOfGuardedStacks = 1024;
    Locker locker { m_lock };
    int64_t live = numberOfLiveThreads();
    // A carrier comes with a stack.
    int64_t needed = live ? live + 1 : 0;
    for (ThreadCarrier* carrier : carriers())
        needed -= carrier->m_numberOfFibersWithFrames;
    auto map = [&] {
        auto stack = ThreadStacks::tryCreate(1, live < numberOfGuardedStacks);
        return stack && m_reservedStacks.tryAppend(WTF::move(stack));
    };
    while (static_cast<int64_t>(m_reservedStacks.size()) < needed) {
        if (!tryWhileLeavingRoom(map))
            return false;
    }
    return true;
}

std::unique_ptr<ThreadStacks> ThreadCarrierPool::takeReservedStack()
{
    Locker locker { m_lock };
    return m_reservedStacks.isEmpty() ? ThreadStacks::tryCreate(1, true) : m_reservedStacks.takeLast();
}

// Counts a new thread, unless it returns false.
bool ThreadCarrierPool::tryActivate(ThreadCarrier& starter, JSGlobalObject* realm)
{
    VM& vm = *starter.m_vm;
    if (!m_group.hasThreads()) {
        vm.ensureTerminationException();
        if (!cageHasRoomForThread(vm, true) || !m_group.tryPrepareForFirstThread())
            return false;
    }
    m_scheduler.client().willStartThreads(vm, realm);
    bool didActivate = false;
    auto balance = makeScopeExit([&] {
        if (!didActivate)
            m_scheduler.client().didFinishThreads();
    });
    AOT::Instance* instance = nullptr;
#if ENABLE(AOT)
    instance = realm->aotTableInstance();
#endif

    Locker locker { m_lock };
    if (isTerminating()) {
        if (m_isShuttingDown || numberOfLiveThreads())
            return false;
        m_isTerminating.store(false);
    }
    if (!m_monitor) {
        m_root.m_client = &m_scheduler.client();
        m_hasLimitOnMemory = hasAddressSpaceLimit() || ThreadPlatform::hasLimitOnData();
        m_numberOfCores = WTF::numberOfProcessorCores();
        m_movesThreads = ThreadPlatform::mayMoveThreads && Options::useJSThreadMigration() && instance && !m_hasLimitOnMemory;
        m_targetSize = std::min(Options::jsThreadCarriers() ?: m_numberOfCores, Options::maxJSThreads());
        if (!tryGiveStack(m_root.m_homeWorker) || !(m_monitor = Thread::tryCreate("JS Monitor"_s, [this] { runMonitor(); })))
            return false;
        m_hasMonitor.store(true);
    }
    m_realm = realm;
    m_instanceOfRealm = instance;
    if (m_numberOfCarriers == m_numberOfRetiredCarriers + 1) {
        m_cannotGrow = false;
        if (!tryAddCarrier())
            return false;
    }
    ++starter.m_numberOfStartedThreads;
    didActivate = !m_isActive.exchange(true);
    wakeMonitorIfAsleep();
    return true;
}

void ThreadCarrierPool::deactivateIfNoThreadIsLeft()
{
    assertIsHeld(m_lock);
    if (!m_isActive.load() || numberOfLiveThreads())
        return;
    // The root counts a new thread and then looks at this.
    m_isActive.store(false);
    if (numberOfLiveThreads())
        return m_isActive.store(true);
    m_realm = nullptr;
    m_reservedStacks.clear();
    m_isTerminating.store(m_isShuttingDown);
    if (Options::logJSThreadScheduler()) [[unlikely]] {
        using Counts = decltype(ThreadCarrier::m_counts);
        auto sum = [&](uint64_t Counts::* count) {
            uint64_t result = 0;
            for (ThreadCarrier* carrier : carriers())
                result += carrier->m_counts.*count;
            return result;
        };
        dataLogLn("[Threads: ", carriers().size() - 1, " carriers, ", sum(&Counts::nested), " run by join, ", sum(&Counts::stolen), " stolen, ", sum(&Counts::moves), " moved, ", sum(&Counts::handOffs), " hand-offs, ",
            sum(&Counts::switches), " switches, ", sum(&Counts::copies), " copies of ", sum(&Counts::bytesCopied) / std::max<uint64_t>(sum(&Counts::copies), 1), " bytes, ", sum(&Counts::preemptions), " preempted, ",
            sum(&Counts::waitsForPinned), " waits for a stack, ", sum(&Counts::eventLoops), " event loops, ", sum(&Counts::guests), " guests]");
    }
    m_scheduler.client().didFinishThreads();
    m_waitersForAllThreads.wake();
    m_didChangeState.notifyAll();
}

// The monitor.

void ThreadCarrierPool::wakeMonitor()
{
    if (!m_monitorIsWoken.load() && !m_monitorIsWoken.exchange(1))
        m_monitorIsWoken.wake();
}

void ThreadCarrierPool::wakeMonitorIfAsleep()
{
    if (m_monitorIsAsleep.load())
        wakeMonitor();
}

// False if the carrier wakes the monitor before it needs it again.
bool ThreadCarrierPool::watch(ThreadCarrier& carrier, MonotonicTime now, MonotonicTime& next)
{
    MonotonicTime deadline = carrier.m_earliestDeadline.load();
    if (deadline > now)
        next = std::min(next, deadline);
    else {
        carrier.m_earliestDeadline.store(MonotonicTime::infinity());
        carrier.request(ThreadCarrier::CheckTimers);
    }

    uintptr_t inbox = carrier.m_inbox.load();
    if (inbox & ThreadCarrier::isIdleBit) {
        carrier.m_sightingOfWaiting.forget();
        if (carrier.m_isStuck)
            carrier.m_isStuck = false;
        MonotonicTime time = now + VMGroupMember::sleepBeforeSweeping - carrier.m_sightingOfIdle.age(carrier.m_numberOfEntries, now);
        if (!carrier.m_member->hasGarbage())
            time = std::max<MonotonicTime>(time, carrier.m_timeToTidy);
        if (time > now) {
            next = std::min(next, time);
            return false;
        }
        carrier.request(ThreadCarrier::Tidy);
        return true;
    }
    if (carrier.m_isAway && !m_lends.load() && !m_isShuttingDown) [[unlikely]] {
        carrier.m_requests.fetch_or(ThreadCarrier::Preempt);
        carrier.m_vm->traps().fireTrap(VMTraps::NeedSafepoint);
        if (inbox & ThreadCarrier::isInEventLoopBit) {
            carrier.m_client->postTask(*carrier.m_vm, [](VM& vm) {
                ThreadCarrier::of(vm).goHome();
            });
        }
        return true;
    }
    if (carrier.isRoot())
        return false;

    bool isBlocked = carrier.isInBlockingCall();
    if (!isBlocked)
        carrier.m_sightingOfBlocked.forget();
    bool isStuck = isBlocked && carrier.m_sightingOfBlocked.age(carrier.m_numberOfSwitches, now) >= 0.5_ms;
    if (isStuck != carrier.m_isStuck)
        carrier.m_isStuck = isStuck;

    bool isInEventLoop = inbox & ThreadCarrier::isInEventLoopBit;
    uint32_t requests = carrier.m_requests.load();
    if (requests & ThreadCarrier::ShareAtPoll)
        carrier.m_vm->traps().fireTrap(VMTraps::NeedSafepoint);
    bool othersWait = carrier.m_released.numberOfOffers || (carrier.hasOtherThreads() && (carrier.m_firstReady || (inbox & ~ThreadCarrier::inboxBits) || (requests & ThreadCarrier::CheckTimers)));
    if (!othersWait && !(requests & (ThreadCarrier::StartOverdue | ThreadCarrier::StartRequested))) {
        carrier.m_sightingOfWaiting.forget();
        return !isInEventLoop;
    }
    if (isInEventLoop)
        carrier.ringEventLoop();
    if (carrier.m_sightingOfWaiting.age(carrier.m_numberOfSwitches, now) >= Seconds::fromMicroseconds(Options::jsThreadTimeSlice())) {
        carrier.m_requests.fetch_or(ThreadCarrier::Preempt);
        carrier.m_vm->traps().fireTrap(VMTraps::NeedSafepoint);
    }
    return true;
}

// Those that are running may be spinning until one of the others has run.
void ThreadCarrierPool::startOverdueThreads(const Survey& survey, MonotonicTime now)
{
    assertIsHeld(m_lock);
    ThreadCarrier* victim = nullptr;
    Seconds longestWait;
    uint32_t finished = 0;
    for (ThreadCarrier* carrier : carriers()) {
        finished += carrier->m_numberOfFinishedThreads;
        if (!carrier->m_unstarted.size())
            continue;
        if (Seconds wait = carrier->m_sightingOfOldest.age(carrier->m_unstarted.positionOfOldest(), now); wait > longestWait) {
            longestWait = wait;
            victim = carrier;
        }
    }
    Seconds slice = Seconds::fromMicroseconds(Options::jsThreadTimeSlice());
    bool threadsEnd = m_sightingOfFinished.age(finished, now) < 5 * slice;
    if (threadsEnd || !survey.numberOfUnstarted)
        m_numberOfOverdueStarts = 1;
    Seconds patience = (threadsEnd ? 50 : 5) * slice;
    bool canStartByItself = !isFull(survey) && survey.numberOfRunning < m_numberOfCores;
    if (now - m_timeOfLastOverdueStart < patience || m_numberOfStartingCarriers || isTerminating())
        return;
    if (longestWait < (canStartByItself ? 100 * slice : patience))
        victim = nullptr;
    // One that cannot be preempted may be waiting in native code for a Thread that it has on offer.
    auto isStalled = [&](ThreadCarrier* carrier) {
        return carrier->m_released.numberOfOffers && carrier->m_sightingOfWaiting.age(carrier->m_numberOfSwitches, now) >= patience;
    };
    for (ThreadCarrier* carrier : carriers()) {
        if (isStalled(carrier))
            victim = carrier;
    }
    if (!victim)
        return;
    m_timeOfLastOverdueStart = now;
    m_overdueVictim.store(victim);

    unsigned limit = m_targetSize + std::min(m_targetSize, Options::jsThreadSpareCarriers());
    for (unsigned count = std::min(m_numberOfOverdueStarts, victim->m_unstarted.size() + victim->m_released.numberOfOffers); count--;) {
        auto load = [&](ThreadCarrier* carrier) -> uint64_t {
            if (!carrier->takesThreads() || carrier->m_isStuck || isStalled(carrier) || (carrier->m_requests.load() & ThreadCarrier::StartOverdue))
                return UINT64_MAX;
            return carrier->m_numberOfFibers + (carrier->m_inbox.load() & ThreadCarrier::isIdleBit ? 0 : 1ull << 32);
        };
        auto all = carriers();
        ThreadCarrier* host = *std::ranges::min_element(all, { }, load);
        if (load(host) && survey.numberOfOpen + m_numberOfStartingCarriers < limit && tryAddCarrier(ThreadCarrier::StartOverdue))
            continue;
        if (load(host) != UINT64_MAX)
            host->request(ThreadCarrier::StartOverdue);
    }
    m_numberOfOverdueStarts = std::min(2 * m_numberOfOverdueStarts, limit);
}

void ThreadCarrierPool::runMonitor()
{
    Locker locker { m_lock };
    m_threadPointerOfMonitor = ThreadPlatform::currentThreadPointer();
    // A watchdog goes by the CPU time of the kernel thread.
    m_lends.store(Options::useJSThreadLending() && m_mayLend && !m_group.rootVM().watchdog() && ThreadPlatform::canLend() && !m_isShuttingDown);

    uint64_t activity = 0;
    for (bool wasBusy = true; m_hasMonitor.load();) {
        m_monitorIsWoken.store(0);
        m_deadlineOfMonitor.store(MonotonicTime::infinity());
        if (!wasBusy) {
            m_monitorIsAsleep.store(true);
            m_lookouts &= ~monitorLooksBit;
        }
        MonotonicTime now = MonotonicTime::now();
        MonotonicTime next = MonotonicTime::infinity();
        bool isBusy = m_lookouts.load() & ~monitorLooksBit;
        for (ThreadCarrier* carrier : carriers())
            isBusy |= carrier->m_hasVM && watch(*carrier, now, next);

        Survey found = survey(m_root, now);
        isBusy |= std::exchange(activity, found.activity) != found.activity || found.numberWithNews || found.numberOfUnstarted;
        if (found.due)
            found.due->hurry();
        else if ((numberOfWorkersNeeded(found) && m_lookouts.load() < oneSpinningWorker) || (m_lookouts.load() == monitorLooksBit && hasFreeCore(found)))
            tryWakeWorker();
        if (found.numberWithNews || found.numberOfUnstarted)
            next = std::min(next, now + (!found.numberOfUnstarted || found.victim || isFull(found) || found.numberOfEmpty ? 1_ms : 20_us));

        if (m_cannotGrow && now >= m_timeToTryGrowing)
            m_cannotGrow = false;
        if (found.numberOfUnstarted && isTerminating()) {
            for (ThreadCarrier* carrier : carriers()) {
                if (carrier->m_hasVM)
                    carrier->request(ThreadCarrier::FailUnstarted);
            }
        } else if (found.victim) {
            // A native thread allocates its VM some time after room has been found for it. That room is enough for only so many.
            constexpr unsigned maxStartingCarriers = 12;
            // The Thread that was waiting when its queue was read can be the one that keeps a carrier busy now, or that one can just have ended.
            if (!isFull(found)) {
                for (ThreadCarrier* carrier : carriers())
                    found.numberOfEmpty += carrier->takesThreads() && carrier->m_numberOfFibers == 1 && !__atomic_load_n(&carrier->m_member->threadID, __ATOMIC_RELAXED);
                if (Survey again = survey(m_root, now); !again.victim || again.numberOfEmpty > found.numberOfEmpty)
                    found.numberOfUnstarted = 0;
            }
            for (unsigned starting = m_numberOfStartingCarriers; !m_cannotGrow && starting < maxStartingCarriers && found.numberOfOpen + starting < m_targetSize && found.numberOfEmpty + starting < found.numberOfUnstarted; ++starting) {
                m_cannotGrow = !tryAddCarrier();
                m_timeToTryGrowing = now + 100_ms;
                DropLockForScope letOthersStart { locker };
            }
            bool isAtLimit = m_numberOfCarriers - m_numberOfRetiredCarriers > Options::maxJSThreads();
            if (m_cannotGrow && !isAtLimit && !m_numberOfStartingCarriers && !survey(m_root, now).numberOfOpen) {
                m_root.request(ThreadCarrier::FailUnstarted);
                m_scheduler.client().postTask(m_group.rootVM(), [](VM& vm) {
                    ThreadCarrier::of(vm).failUnstarted();
                });
            }
        }
        startOverdueThreads(found, now);
        deactivateIfNoThreadIsLeft();

        if (isBusy)
            m_monitorIsAsleep.store(false);
        if (std::exchange(wasBusy, isBusy) || isBusy)
            next = std::min(next, now + Seconds::fromMicroseconds(Options::jsThreadTimeSlice()));
        m_deadlineOfMonitor.store(next);
        DropLockForScope dropLock { locker };
        m_monitorIsWoken.sleepIf(0, next - MonotonicTime::now());
    }
}

// The end of the threads.

void ThreadCarrierPool::terminateThreads()
{
    Locker locker { m_lock };
    if (!m_isShuttingDown && !numberOfLiveThreads())
        return;
    m_isTerminating.store(true);
    for (ThreadCarrier* carrier : carriers().subspan(1)) {
        // Whoever moves a fiber after this sees the termination.
        auto mayHaveThreads = [&] {
            Locker locker { carrier->m_released };
            return carrier->m_released.size || carrier->m_mayHaveThreads;
        };
        if (!carrier->m_isOpen || !mayHaveThreads())
            continue;
        // A terminated thread leaves its event loop as it was, so its carrier gets no other.
        carrier->m_isOpen = false;
        ++m_numberOfRetiredCarriers;
        carrier->m_member->isTerminated.store(true);
        carrier->m_vm->notifyNeedTermination();
        carrier->request(ThreadCarrier::FailUnstarted);
        m_scheduler.client().didRequestTermination(*carrier->m_vm);
    }
    wakeMonitor();
}

bool ThreadCarrierPool::addWaiterForAllThreads(ThreadWaiter& waiter)
{
    Locker locker { m_lock };
    deactivateIfNoThreadIsLeft();
    if (!m_isActive.load())
        return false;
    m_waitersForAllThreads.append(waiter);
    return true;
}

void ThreadCarrierPool::wakeWaitersForAllThreads()
{
    Locker locker { m_lock };
    m_waitersForAllThreads.wake();
}

bool ThreadCarrierPool::areOtherThreadsBlocked(ThreadCarrier& own)
{
    auto look = [&]() -> std::optional<uint64_t> {
        uint64_t entries = 0;
        for (ThreadCarrier* carrier : carriers()) {
            entries += carrier->m_numberOfEntries;
            uintptr_t inbox = carrier->m_inbox.load();
            if (carrier->m_unstarted.size() || carrier->numberOfOpenWaits > 0 || (inbox & ~ThreadCarrier::inboxBits) || carrier->hasReadyFiber())
                return std::nullopt;
            if (carrier != &own && carrier->m_hasVM && (!(inbox & ThreadCarrier::isIdleBit) || (carrier->m_requests.load() & ThreadCarrier::Resume)))
                return std::nullopt;
        }
        return entries;
    };
    // If the second look finds the same, all of them were asleep between the two.
    Locker locker { m_lock };
    auto entries = look();
    return entries && entries == look();
}

void ThreadCarrierPool::shutDown()
{
    {
        Locker locker { m_lock };
        m_isShuttingDown = true;
        m_lends.store(false);
    }
    terminateThreads();
    if (!m_monitor)
        return;
    m_root.failUnstarted();
    m_root.goHome();

    BlockingScope blocking;
    {
        Locker locker { m_lock };
        while (m_isActive.load() || m_numberOfStartingCarriers)
            m_didChangeState.wait(m_lock);
        for (ThreadCarrier* carrier : carriers().subspan(1)) {
            carrier->m_isOpen = false;
            if (std::exchange(carrier->m_hasVM, false))
                carrier->request(ThreadCarrier::End);
        }
        while (m_numberOfEndedCarriers + 1 < m_numberOfCarriers)
            m_didChangeState.wait(m_lock);
        m_hasMonitor.store(false);
    }
    wakeMonitor();
    std::exchange(m_monitor, nullptr)->waitForCompletion();
}

void ThreadCarrierPool::destroyVMs()
{
    Locker locker { m_lock };
    m_destroysVMs = true;
    m_didChangeState.notifyAll();
}

void ThreadCarrierPool::waitForDestroyedVMs()
{
    for (ThreadCarrier* carrier : carriers().subspan(1))
        carrier->m_nativeThread->waitForCompletion();
}

void ThreadCarrierPool::forEachRealm(const ScopedLambda<void(JSGlobalObject*)>& function)
{
    Locker locker { m_lock };
    function(m_realm);
    for (ThreadCarrier* carrier : carriers())
        function(carrier->m_realmToStartIn);
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
