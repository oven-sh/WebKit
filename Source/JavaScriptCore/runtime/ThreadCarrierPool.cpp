/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadCarrierInlines.h"

#include "AOTImage.h"
#include "AOTInstanceViews.h"
#include "AOTModuleHost.h"
#include "AOTOwnership.h"
#include "AddressSpaceBudget.h"
#include "JSCInlines.h"
#include "JSThread.h"
#include "MarkedBlockCage.h"
#include "ThreadCarrierInlines.h"
#include "ThreadMemory.h"
#include <wtf/NumberOfCores.h>
#include <wtf/OSAllocator.h>
#include <wtf/Scope.h>
#include <wtf/StackPointer.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

static constexpr Seconds timeToSpin = 40_us;

// Those that the pools of the process have beyond their spare carriers.
static constinit std::atomic<unsigned> s_numberOfExtraCarriers;
// A native thread allocates its VM some time after room has been found for it. That room is enough for only so many.
static constexpr unsigned maxStartingCarriers = 12;
static constexpr Seconds timeUntilCarrierIsUnused = 50_ms;
static constexpr Seconds timeBetweenLooksAtLongRun = 100_ms;
static constexpr Seconds timeUntilMonitorDozes = 10_ms;
static constexpr Seconds timeBetweenLooksWhileDozing = 50_ms;
static constexpr unsigned slicesUntilOverdue = 5;
static constexpr unsigned slicesUntilOverdueIfThreadsEnd = 50;
static constexpr unsigned slicesUntilOverdueIfLeftBehind = 500;
static constexpr unsigned slicesUntilOverdueIfUrgent = 10;
static constexpr unsigned slicesOfUrgencyAfterBacklog = 1000;
static constexpr unsigned slicesPerInput = 50;
static constexpr unsigned slicesOfSteadyInput = 200;
static constexpr unsigned mostSlicesOfInput = 500;
static constexpr unsigned mostSlicesOfWarmUp = 500;
static constexpr unsigned fewestCopiesForBacklog = 50;

ThreadCarrierPool::ThreadCarrierPool(VMGroup& group, ThreadScheduler& scheduler)
    : m_group(group)
    , m_scheduler(scheduler)
    , m_root(*this, 0)
{
}

ThreadCarrierPool::~ThreadCarrierPool()
{
    s_numberOfExtraCarriers -= m_numberOfExtraCarriers;
    for (ThreadCarrier* carrier : carriers().subspan(1))
        delete carrier;
}

// Workers.

auto ThreadCarrierPool::survey(ThreadCarrier& first, MonotonicTime now) -> Survey
{
    Survey result;
    auto all = carriersInUse(first);
    Seconds stealDelay = Seconds::fromMicroseconds(Options::jsThreadStealDelay());
    unsigned fibersOfHost = UINT_MAX;
    for (size_t count = all.size(), index = first.m_index; count--; index = index + 1 < all.size() ? index + 1 : 0) {
        ThreadCarrier& carrier = *all[index];
        uintptr_t inbox = carrier.m_inbox.load();
        bool isIdle = inbox & ThreadCarrier::isIdleBit;
        bool isWanted = isIdle && ThreadCarrier::hasNews(inbox);
        result.activity += carrier.m_numberOfEntries + carrier.m_numberOfStartedThreads;
        if (isWanted) {
            result.withNews = &carrier;
            ++result.numberWithNews;
            result.rootHasNews |= !index;
        }
        if (uint32_t size = carrier.m_unstarted.size()) {
            result.numberOfUnstarted += size;
            if ((!result.victim || isLeftBehind(carrier)) && carrier.m_sightingOfUnstarted.age(carrier.m_unstarted.timesEmptied(), now) >= stealDelay)
                result.victim = &carrier;
        }
        if (unsigned offers = isIdle && !carrier.passesOffersOn() ? 0 : carrier.m_released.numberOfOffers.get()) {
            result.numberOfOffers += offers;
            result.hasOverdueOffer = result.hasOverdueOffer || carrier.hasOverdueOffer(now);
        }
        if (!carrier.takesThreads() || (carrier.m_isStuck && !isIdle)) {
            result.numberOfRunning += !isIdle && !carrier.m_isStuck && carrier.runsJoinedThreads();
            result.numberOfLongRunning += !isIdle && carrier.m_isStuck && !carrier.isInBlockingCall();
            result.numberBehindLocks += carrier.m_isPrivate && carrier.m_lastWaitWasForLock && (isIdle || !carrier.m_isStuck) && carrier.runsJoinedThreads();
            continue;
        }
        unsigned fibers = carrier.m_numberOfFibers;
        ++result.numberOfOpen;
        result.numberOfRunning += !isIdle;
        result.numberOfEmpty += !fibers;
        result.numberOfCrowded += m_movesThreads && !m_hasSeveralRealms && !isIdle && carrier.numberOfFibers() > 1;
        if (!fibers || (isIdle && !isWanted))
            result.fewestFibers = std::min(result.fewestFibers, fibers);
        if (isIdle && !isWanted && fibers < fibersOfHost) {
            fibersOfHost = fibers;
            result.host = &carrier;
        }
    }
    if (result.numberBehindLocks) {
        result.isAnyBehindLock = true;
        // Otherwise the holder may be on offer, or waiting for a Thread that has not started.
        bool holderMayRun = !result.numberOfOffers && (result.numberOfRunning || result.numberOfLongRunning || result.numberWithNews);
        if (!holderMayRun || !m_keepsThreadsApart || m_growsDespiteLocks || all.size() < m_numberOfCarriers)
            result.numberBehindLocks = 0;
    }
    result.taker = result.host;
    if (fibersOfHost > result.fewestFibers)
        result.host = nullptr;
    if (m_isAnyEngrossed && result.numberOfUnstarted && !canHost(result)) [[unlikely]]
        result.stranded = findStranded(result, all, now);
    return result;
}

// A Thread is stranded if its own carrier is not going to run it and no other is about to look. One at a time does not wait for a core.
NEVER_INLINE ThreadCarrier* ThreadCarrierPool::findStranded(const Survey& survey, std::span<ThreadCarrier* const> all, MonotonicTime now)
{
    if (!m_keepsThreadsApart || survey.numberOfRunning < width())
        return nullptr;
    ThreadCarrier* stranded = nullptr;
    Seconds longestWait = -Seconds::infinity();
    unsigned engrossed = 0;
    unsigned others = 0;
    bool isAnyRecent = false;
    for (ThreadCarrier* carrier : all) {
        uintptr_t inbox = carrier->m_inbox.load();
        bool isIdle = inbox & ThreadCarrier::isIdleBit;
        if (isIdle && ThreadCarrier::hasNews(inbox) && carrier->takesThreads())
            return nullptr;
        if (!isIdle && !carrier->m_isStuck && carrier->runsJoinedThreads()) {
            if (Engrossed state = carrier->m_engrossed; state != Engrossed::No) {
                ++engrossed;
                isAnyRecent |= state == Engrossed::Lately;
            } else if (!carrier->m_isPrivate || ++others >= width())
                return nullptr;
            // It takes its newest Thread, and may never get to the oldest.
            if (!carrier->m_unstarted.size() || carrier->m_sightingOfUnstarted.age(carrier->m_unstarted.timesEmptied(), now) < slicesUntilOverdueIfThreadsEnd * Seconds::fromMicroseconds(Options::jsThreadTimeSlice()))
                continue;
        }
        if (carrier->m_unstarted.size()) {
            if (Seconds wait = carrier->m_sightingOfStranded.age(carrier->m_unstarted.positionOfOldest(), now); wait > longestWait) {
                longestWait = wait;
                stranded = carrier;
            }
        }
    }
    // The last one may have turned out to be more of the same. A queue of those gets carriers no faster than by being overdue.
    return engrossed > width() && isAnyRecent ? nullptr : stranded;
}

bool ThreadCarrierPool::needsCarrierForStranded(const Survey& survey) const
{
    return survey.stranded && !survey.taker && survey.numberBehindLocks < m_targetSize && !m_numberOfStartingCarriers && !m_cannotGrow;
}

bool ThreadCarrierPool::canHost(const Survey& survey) const
{
    return survey.host && (!survey.fewestFibers || isFull(survey)) && survey.numberOfRunning < m_numberOfCores;
}

bool ThreadCarrierPool::hasFreeCore(const Survey& survey, unsigned otherSpinners, unsigned alsoRunning) const
{
    // A carrier with news is waiting for a core.
    bool rootRuns = !m_root.isInBlockingCall();
    unsigned waiting = survey.numberWithNews - (rootRuns && survey.rootHasNews);
    return survey.numberOfRunning + alsoRunning + rootRuns + std::max(waiting, otherSpinners) < m_numberOfCores;
}

size_t ThreadCarrierPool::numberOfWorkersNeeded(const Survey& survey) const
{
    return (survey.victim && canHost(survey) ? survey.numberOfUnstarted : survey.stranded && survey.taker) + (survey.taker && hasFreeCore(survey) ? survey.numberOfOffers : 0);
}

// For a worker that has a core and nothing to do. True if it is worth its while to look again soon.
bool ThreadCarrierPool::askBusyCarriersToShare(MonotonicTime now)
{
    // About what it costs to move a Thread and what it has in the caches.
    constexpr Seconds patience = 4_us;
    // A trap changes the protection of a page, twice.
    constexpr Seconds patienceBeforeTrap = 300_us;
    bool looksAgain = false;
    for (ThreadCarrier* carrier : carriersInUse(m_root)) {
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
    // The root's can only wake another.
    return std::ranges::any_of(carriersInUse(m_root).subspan(1), [&](ThreadCarrier* carrier) {
        return !carrier->m_isPrivate && tryWake(carrier->m_worker);
    }) || tryWake(m_root.m_worker);
}

NEVER_INLINE void ThreadCarrierPool::addLookout()
{
    // Whoever gives up a core looks first.
    Survey found = survey(m_root, MonotonicTime::now());
    if (hasFreeCore(found) && tryWakeWorker())
        return;
    m_lookouts |= monitorLooksBit;
    if (m_monitorIsAsleep.load() || !isFull(found))
        wakeMonitor();
}

void ThreadCarrierPool::didOffer()
{
    if (m_lookouts.load() >= oneSpinningWorker)
        return;
    auto others = carriersInUse(m_root).subspan(1);
    auto sleeper = std::ranges::find_if(others, [](ThreadCarrier* carrier) {
        return carrier->m_worker.state.load(std::memory_order_relaxed) >= ThreadWorker::Napping && carrier->takesThreads();
    });
    if (sleeper == others.end() || !hasFreeCore(survey(m_root, MonotonicTime::now())) || !tryWake((*sleeper)->m_worker))
        ensureLookout();
}

// Wakes another carrier if the work is for that one.
bool ThreadCarrierPool::hasWorkFor(ThreadCarrier& carrier, const Survey& survey)
{
    if (ThreadCarrier::hasNews(carrier.m_inbox.load()))
        return true;
    if (survey.hasOverdueOffer && survey.taker && survey.numberOfRunning < m_numberOfCores) {
        if (carrier.takesThreads())
            return true;
        wakeWorkerFor(*survey.taker);
    }
    if (survey.withNews && !survey.numberOfUnstarted)
        wakeWorkerFor(*survey.withNews);
    carrier.m_victimIsStranded = survey.stranded;
    if (survey.stranded) [[unlikely]] {
        if (survey.taker == &carrier) {
            carrier.m_victim = survey.stranded;
            return true;
        }
        if (survey.taker)
            wakeWorkerFor(*survey.taker);
        else if (needsCarrierForStranded(survey))
            wakeMonitor();
        return false;
    }
    if (!survey.victim)
        return false;
    if (!canHost(survey)) {
        if (!isFull(survey) && !survey.numberOfEmpty && !m_numberOfStartingCarriers)
            wakeMonitor();
        return false;
    }
    if (survey.host != &carrier) {
        wakeWorkerFor(*survey.host);
        return false;
    }
    carrier.m_victim = survey.victim;
    return true;
}

// Linux often wakes a thread on the core of its waker although another is idle, and leaves both there if they keep sleeping.
void ThreadCarrierPool::avoidCoresOfOthers(ThreadCarrier& carrier, MonotonicTime now)
{
    ThreadWorker& worker = carrier.m_worker;
    int core = Options::useJSThreadCoreChanges() ? ThreadPlatform::currentCore() : -1;
    if (core != worker.core)
        worker.core = core;
    if (core < 0 || carrier.isRoot() || now < worker.timeToChangeCore)
        return;
    Vector<int, 32> taken;
    for (ThreadCarrier* other : carriersInUse(m_root).subspan(1)) {
        if (other != &carrier && other->m_worker.state.load() <= ThreadWorker::Spinning && other->m_worker.core >= 0 && other->runsJoinedThreads() && !(other->m_isStuck && other->isInBlockingCall()))
            taken.append(other->m_worker.core);
    }
    if (taken.size() + 1 < m_numberOfCores && carrier.m_inviter.load() == &m_root && m_root.m_worker.core >= 0)
        taken.append(m_root.m_worker.core);
    if (taken.size() >= m_numberOfCores || !taken.contains(core))
        return;
    worker.core = -1;
    ThreadPlatform::moveToCoreOtherThan(taken.span());
    worker.core = ThreadPlatform::currentCore();
    // If it has had to wait there, that core is busy with something else, and the kernel knew better.
    Seconds cost = MonotonicTime::now() - now;
    worker.timeToChangeCore = now + cost * (cost > 500_us ? 200 : 4);
}

// Without a look for other work, which is left to the monitor. False if it was woken to look.
bool ThreadCarrierPool::trySleepUntilNews(ThreadCarrier& carrier)
{
    ThreadWorker& worker = carrier.m_worker;
    worker.state.store(ThreadWorker::Sleeping);
    ensureMonitorLooksAgain();
    if (!ThreadCarrier::hasNews(carrier.m_inbox.load()))
        worker.state.sleepIf(ThreadWorker::Sleeping, carrier.timeUntilDeadline());
    if (worker.state.exchange(ThreadWorker::Busy) == ThreadWorker::Spinning) {
        m_lookouts -= oneSpinningWorker;
        // Others may have counted on this worker.
        wakeMonitorIfAsleep();
    }
    carrier.signalDeadlineIfDue(MonotonicTime::now());
    if (!ThreadCarrier::hasNews(carrier.m_inbox.load()))
        return false;
    carrier.endIdling();
    ensureMonitorLooksAgain();
    return true;
}

// Without access to the heap. The carrier is no longer idle afterwards.
void ThreadCarrierPool::waitForWork(ThreadCarrier& carrier)
{
    // The monitor lets the root end. To count Threads takes a look at every carrier.
    if (m_monitorDozes.load() && m_isActive.load()) {
        uint64_t dormancies = m_timesDormancyBegan.load();
        bool mayBeLast = std::exchange(carrier.m_dormanciesAtLastWait, dormancies) != dormancies || !carrier.numberOfFibers();
        if (mayBeLast && ((!m_areAllDormant.load() && findThatAllAreDormant()) || (!carrier.numberOfFibers() && !numberOfLiveThreads())))
            wakeMonitor();
    }
    if (carrier.m_isPrivate && isSurveySlow() && !carrier.m_unstarted.size() && trySleepUntilNews(carrier))
        return;
    ThreadWorker& worker = carrier.m_worker;
    auto look = [&] {
        Survey found = survey(carrier, MonotonicTime::now());
        if ((found.numberOfUnstarted || found.numberOfOffers || found.numberOfCrowded) && m_monitorDozes.load())
            wakeMonitor();
        return found;
    };

    Survey found = look();
    if (carrier.m_unstarted.size())
        found.victim = &carrier;
    if (hasWorkFor(carrier, found))
        return carrier.endIdling();

    worker.state.store(ThreadWorker::Spinning);
    m_lookouts += oneSpinningWorker;
    Seconds patience = timeToSpin;
    Seconds nap = 0_s;
    for (uint64_t activity = found.activity; ;) {
        if (m_lookouts.load() & monitorLooksBit)
            m_lookouts &= ~monitorLooksBit;
        ensureMonitorLooksAgain();

        MonotonicTime start = MonotonicTime::now();
        carrier.signalDeadlineIfDue(start);
        for (MonotonicTime now = start; ;) {
            found = look();
            if (hasWorkFor(carrier, found)) {
                carrier.endIdling();
                worker.state.store(ThreadWorker::Busy);
                size_t spinning = (m_lookouts -= oneSpinningWorker) / oneSpinningWorker;
                // Others have counted on this worker until now.
                if (spinning < 2) {
                    found = look();
                    found.numberOfOffers -= !!found.numberOfOffers;
                    found.numberOfUnstarted -= carrier.m_victim && found.numberOfUnstarted;
                    for (size_t needed = std::min<size_t>(numberOfWorkersNeeded(found), 3); needed > spinning && tryWakeWorker(); --needed) { }
                    if (found.numberOfUnstarted || found.numberOfCrowded)
                        ensureLookout();
                }
                return avoidCoresOfOthers(carrier, MonotonicTime::now());
            }
            if (found.numberOfCrowded && found.taker && hasFreeCore(found) && (askBusyCarriersToShare(now) || found.numberOfOffers))
                patience = std::max(patience, timeToSpin / 4);
            // Not sched_yield() in place of sleeping: beside other processes that makes a barrier ten times as slow.
            bool isAboutToSteal = m_numberOfCores > 1 && found.numberOfUnstarted && !found.victim && found.host == &carrier && canHost(found) && now - start < timeToSpin / 4;
            bool keepsThiefWaiting = carrier.isRoot() && found.victim && found.numberOfUnstarted > found.numberOfRunning;
            // The root gives way to the others.
            unsigned otherSpinners = m_lookouts.load() / oneSpinningWorker - 1;
            otherSpinners -= otherSpinners && !carrier.isRoot() && m_root.m_worker.state.load() == ThreadWorker::Spinning;
            if (now - start >= patience || keepsThiefWaiting || !(hasFreeCore(found, otherSpinners, found.numberOfLongRunning) || isAboutToSteal))
                break;
            __atomic_store_n(&carrier.m_counts.spins, carrier.m_counts.spins + (now == start), __ATOMIC_RELAXED);
            // Each look takes cache lines away from the carriers that are running.
            MonotonicTime next = now + std::clamp((now - start) / 4, 0.25_us, 4_us) * std::min<uint32_t>(m_lookouts.load() / oneSpinningWorker, 4);
            do
                spinLoopPause(1);
            while ((now = MonotonicTime::now()) < next && !ThreadCarrier::hasNews(carrier.m_inbox.load()));
        }

        // While carriers start or wake Threads, one worker keeps looking now and then, or each of them would have to wake one.
        bool isBusy = ((std::exchange(activity, found.activity) != found.activity || found.numberWithNews) && !m_monitorDozes.load()) || found.numberOfUnstarted || found.numberOfCrowded;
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
        if (!ThreadCarrier::hasNews(carrier.m_inbox.load()) && !(isLast && found.numberOfUnstarted)) {
            if (isLast && m_isActive.load() && !numberOfLiveThreads())
                wakeMonitor();
            nap = std::clamp(nap * 1.25, 20_us, 200_us);
            worker.state.sleepIf(state, std::min(naps ? nap : Seconds::infinity(), carrier.timeUntilDeadline()));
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

// Making carriers.

namespace {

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

bool ThreadCarrierPool::tryTakeCarrierIntoUse(uint32_t requests)
{
    assertIsHeld(m_lock);
    m_timeToUseFewerCarriers = MonotonicTime::now() + timeUntilCarrierIsUnused;
    while (m_numberOfCarriersInUse < m_numberOfCarriers) {
        ThreadCarrier& unused = *carriers()[m_numberOfCarriersInUse];
        ++m_numberOfCarriersInUse;
        if (unused.takesThreads()) {
            unused.request(requests);
            return true;
        }
    }
    return false;
}

#if BUSE(HARDENED_MALLOC)
// This malloc maps as it goes, and refuses well before the system does. Whether it can still serve those that start after one more stack.
static bool mallocHasRoomForCarriers([[maybe_unused]] VM& rootVM, unsigned numberOfStartingCarriers, [[maybe_unused]] unsigned numberOfVMs)
{
    // As for a Worker, in AOT::tryEnsureRoomInAllocator().
    constexpr size_t sizeMappedAhead = 32 * MB;
    constexpr size_t sizeOfPagesOfThread = 16 * MB;
    size_t size = Options::maxPerThreadStackUsage() + sizeMappedAhead + numberOfStartingCarriers * sizeOfPagesOfThread;
#if ENABLE(AOT)
    if (rootVM.hasCompiledCode())
        size += numberOfStartingCarriers * AOT::sizeOfMappingsForNewThread(rootVM) + AOT::sizeOfStructureRowsToReserve(numberOfVMs);
#endif
    return size <= bmalloc::MimallocDomains::room();
}
#endif

COLD void ThreadCarrierPool::didFailToGrow()
{
    assertIsHeld(m_lock);
    if (m_numberOfStartingCarriers)
        return;
    for (ThreadCarrier* carrier : carriers())
        carrier->m_unstartedToRefuse = carrier->m_unstartedAtLastTryToGrow;
}

COLD bool ThreadCarrierPool::tryAddCarrier(uint32_t requests)
{
    assertIsHeld(m_lock);
    VM& rootVM = m_group.rootVM();
    unsigned index = m_numberOfCarriers;
    if (tryTakeCarrierIntoUse(requests))
        return true;
    // Tries that overlap count as the first of them.
    if (!m_numberOfStartingCarriers) {
        for (ThreadCarrier* each : carriers())
            each->m_unstartedAtLastTryToGrow = each->m_unstarted.size();
    }
    auto failure = makeScopeExit([&] { didFailToGrow(); });
    if (!m_realm || index >= UINT16_MAX || index - m_numberOfRetiredCarriers > Options::maxJSThreads() || !cageHasRoomForThread(rootVM, false))
        return false;
#if BUSE(HARDENED_MALLOC)
    if (!mallocHasRoomForCarriers(rootVM, m_numberOfStartingCarriers + 1, index + 1 - m_numberOfEndedCarriers))
        return false;
#endif
    std::unique_ptr<ThreadCarrier> newCarrier { m_carriersThatFailedToStart.isEmpty() ? new ThreadCarrier(*this, index) : nullptr };
    ThreadCarrier* carrier = newCarrier ? newCarrier.get() : m_carriersThatFailedToStart.last();
    RoomForVMOfThread room { m_instanceOfRealm };
    if ((newCarrier && !carrier->tryAddSharedStack()) || !room.tryReserve(rootVM, index + 1 - m_numberOfEndedCarriers))
        return false;
    carrier->m_client = &m_scheduler.client();
    carrier->m_realmToStartIn = m_realm;
    carrier->m_requests.store(requests);

    auto entry = [this, room, carrier] {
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
        m_cannotGrow = true;
        m_carriersThatFailedToStart.append(carrier);
        --m_numberOfStartingCarriers;
        didFailToGrow();
        ++m_numberOfRetiredCarriers;
        ++m_numberOfEndedCarriers;
        m_didChangeState.notifyAll();
        wakeMonitor();
    };
    // Too small for a huge page, even with the thread-local storage that musl adds. It writes there before the thread can refuse one.
    constexpr size_t sizeOfNativeStack = 2 * MB - 256 * KB;
    RefPtr nativeThread = Thread::tryCreate("JS Thread"_s, WTF::move(entry), ThreadType::JavaScript, Thread::defaultQOS, Thread::defaultSchedulingPolicy, StackAllocationSpecification::RequestCommittedSize(sizeOfNativeStack));
    if (!nativeThread) {
        carrier->m_realmToStartIn = nullptr;
        room.release();
        return false;
    }
    failure.release();
    ++m_numberOfStartingCarriers;
    if (RefPtr failedThread = std::exchange(carrier->m_nativeThread, WTF::move(nativeThread))) {
        // It has let go of the lock, and has only to exit.
        failedThread->waitForCompletion();
        m_carriersThatFailedToStart.removeLast();
        --m_numberOfRetiredCarriers;
        --m_numberOfEndedCarriers;
        return true;
    }

    // Workers may still be reading the earlier lists.
    if (m_listsOfCarriers.isEmpty() || index == m_listsOfCarriers.last().size()) {
        FixedVector<ThreadCarrier*> list(std::max(2 * index, 64u));
        std::ranges::copy(carriers(), list.begin());
        m_carriers = list.begin();
        m_listsOfCarriers.append(WTF::move(list));
    }
    m_carriers.get()[index] = newCarrier.release();
    ++m_numberOfCarriers;
    ++m_numberOfCarriersInUse;
    return true;
}

NEVER_INLINE void ThreadCarrierPool::runNativeThread(ThreadCarrier& carrier, const ScopedLambda<void(VM&, JSGlobalObject*)>& didCreateVM)
{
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
            for (ThreadCarrier* each : carriers()) {
                each->m_unstartedAtLastTryToGrow = 0;
                each->m_unstartedToRefuse = 0;
            }
            if (isExtra(carrier)) {
                // Other processes may share the limits.
                if (!(++m_numberOfExtraCarriers % 8) && m_mostThreadsKeptApart)
                    m_numberOfAffordableCarriers = ThreadPlatform::numberOfAffordableCarriers(s_numberOfExtraCarriers);
                if (++s_numberOfExtraCarriers > m_numberOfAffordableCarriers && Options::jsThreadsKeptApart() == UINT_MAX)
                    stopKeepingThreadsApart();
            }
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
#if BUSE(HARDENED_MALLOC)
        if (!mallocHasRoomForCarriers(m_group.rootVM(), m_numberOfStartingCarriers, m_numberOfCarriers - m_numberOfEndedCarriers))
            return false;
#endif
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
    if (m_refusesThreads.load())
        return false;
    if (isTerminating()) {
        if (m_isShuttingDown || numberOfLiveThreads())
            return false;
        m_isTerminating.store(false);
    }
    if (!m_monitor) {
        m_root.m_client = &m_scheduler.client();
        m_hasLimitOnMemory = hasAddressSpaceLimit() || ThreadPlatform::hasLimitOnData() || Options::jsThreadStacksUnderLimit();
        m_numberOfCores = WTF::numberOfProcessorCores();
        m_movesThreads = ThreadPlatform::mayMoveThreads && Options::useJSThreadMigration() && instance && !m_hasLimitOnMemory;
        m_targetSize = std::min(Options::jsThreadCarriers() ?: m_numberOfCores, Options::maxJSThreads());
        m_numberOfAffordableCarriers = ThreadPlatform::numberOfAffordableCarriers(s_numberOfExtraCarriers);
        unsigned mostKeptApart = Options::jsThreadsKeptApart() != UINT_MAX ? Options::jsThreadsKeptApart() : Options::jsThreadCarriers() ? 0 : std::min<size_t>(512, m_numberOfAffordableCarriers);
        m_mostThreadsKeptApart = m_hasLimitOnMemory ? 0 : mostKeptApart;
        m_keepsThreadsApart = !!m_mostThreadsKeptApart;
        if (!(m_monitor = Thread::tryCreate("JS Monitor"_s, [this] { runMonitor(); })))
            return false;
        m_hasMonitor.store(true);
    }
    m_realm = realm;
    if (!m_firstRealm)
        m_firstRealm = realm;
    else if (m_firstRealm != realm)
        m_hasSeveralRealms = true;
    m_instanceOfRealm = instance;
    if (m_numberOfCarriers == m_numberOfRetiredCarriers + 1) {
        m_cannotGrow = false;
        if (!tryAddCarrier())
            return false;
        ++starter.m_unstartedAtLastTryToGrow;
    }
    ++starter.m_numberOfStartedThreads;
    didActivate = !m_isActive.exchange(true);
    keepRootAliveAgain();
    wakeMonitorIfAsleep();
    return true;
}

COLD void ThreadCarrierPool::deactivateIfNoThreadIsLeft()
{
    assertIsHeld(m_lock);
    if (!m_isActive.load())
        return;
    if (numberOfLiveThreads())
        return letRootEndIfAllAreDormant();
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
                result += __atomic_load_n(&(carrier->m_counts.*count), __ATOMIC_RELAXED);
            return result;
        };
        StringPrintStream ofOwners;
        AOT::Ownership::dumpCounts(ofOwners);
        dataLogLn("[Threads: ", carriers().size() - 1, " carriers, ", sum(&Counts::nested), " run by join, ", sum(&Counts::stolen), " stolen, ", sum(&Counts::moves), " moved, ",
            sum(&Counts::switches), " switches, ", sum(&Counts::copies), " copies of ", sum(&Counts::bytesCopied) / std::max<uint64_t>(sum(&Counts::copies), 1), " bytes, ", sum(&Counts::preemptions), " preempted, ",
            sum(&Counts::resumedBursts), " bursts resumed, ", sum(&Counts::spins), " spins, ",
            sum(&Counts::waitsForPinned), " waits for a stack, ", sum(&Counts::eventLoops), " event loops, ", sum(&Counts::guests), " guests", ofOwners.toString(), "]");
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

void ThreadCarrierPool::ensureMonitorLooksAgain()
{
    if (m_monitorIsAsleep.load() && !m_monitorDozes.load())
        wakeMonitor();
}

// False if the carrier wakes the monitor when it needs it before `next`.
bool ThreadCarrierPool::watch(ThreadCarrier& carrier, MonotonicTime now, MonotonicTime& next)
{
    // A carrier that is woken can end the doze, unlike one that wakes by itself.
    if (!m_monitorDozes.load() || !(carrier.m_inbox.load() & ThreadCarrier::isIdleBit))
        carrier.signalDeadlineIfDue(now);

    if (carrier.m_isPrivate && !m_mostThreadsKeptApart) [[unlikely]]
        carrier.m_isPrivate = false;

    uintptr_t inbox = carrier.m_inbox.load();
    if (inbox & ThreadCarrier::isIdleBit) {
        if (carrier.m_released.numberOfOffers && !carrier.passesOffersOn())
            carrier.request(0);
        // See tryPutOffWaking().
        if (ThreadCarrier::hasNews(inbox))
            wakeWorkerFor(carrier);
        carrier.m_sightingOfWaiting.forget();
        carrier.m_sightingOfBlocked.forget();
        if (carrier.m_isStuck)
            carrier.m_isStuck = false;
        if (carrier.m_engrossed != Engrossed::No)
            carrier.m_engrossed = Engrossed::No;
        MonotonicTime start = now - carrier.m_sightingOfIdle.age(carrier.m_numberOfEntries, now);
        if (carrier.m_requests.load() & ThreadCarrier::InstallCode) {
            // One that gets work before that installs it then.
            constexpr Seconds sleepBeforeInstalling = 5_ms;
            if (MonotonicTime time = start + sleepBeforeInstalling; time > now)
                next = std::min(next, time);
            else {
                carrier.request(ThreadCarrier::InstallCode);
                return true;
            }
        }
        MonotonicTime time = start + VMGroupMember::sleepBeforeSweeping;
        if (!carrier.m_member->hasGarbage())
            time = std::max<MonotonicTime>(time, carrier.m_timeToTidy);
        if (time > now) {
            next = std::min(next, time);
            return false;
        }
        carrier.request(ThreadCarrier::Tidy);
        return true;
    }
    if (carrier.isRoot())
        return false;

    // One that has lost its core on the way into or out of idle() is stopped too, and another carrier would only add to the load.
    bool isBlocked = carrier.isInBlockingCall() && !carrier.m_isStoppedForIdling && !carrier.waitsWithoutSwitch;
    if (!isBlocked)
        carrier.m_sightingOfBlocked.forget();
    bool isStuck = isBlocked && carrier.m_sightingOfBlocked.age(carrier.m_numberOfSwitches, now) >= 0.5_ms;
    // From then on the system shares its core out.
    bool runsForLong = m_keepsThreadsApart && !carrier.m_isStoppedForIdling && carrier.m_sightingOfSameThread.age(carrier.m_numberOfSwitches + carrier.m_numberOfFinishedThreads + carrier.m_numberOfEntries, now) >= 100_ms;
    runsForLong &= !carrier.m_worksOffBacklog;
    isStuck |= runsForLong;
    if (isStuck != carrier.m_isStuck)
        carrier.m_isStuck = isStuck;
    Engrossed engrossed = Engrossed::No;
    if (m_keepsThreadsApart && !isStuck && !carrier.m_isStoppedForIdling && !carrier.m_worksOffBacklog) {
        Seconds slice = Seconds::fromMicroseconds(Options::jsThreadTimeSlice());
        if (Seconds age = carrier.m_sightingOfOwnWork.age(carrier.m_timesOutOfWork + carrier.m_numberOfEntries, now); age >= slicesUntilOverdue * slice)
            engrossed = age >= slicesUntilOverdueIfThreadsEnd * slice ? Engrossed::ForLong : Engrossed::Lately;
    }
    if (engrossed != carrier.m_engrossed)
        carrier.m_engrossed = engrossed;

    bool isInEventLoop = inbox & ThreadCarrier::isInEventLoopBit;
    uint32_t requests = carrier.m_requests.load();
    if (requests & ThreadCarrier::ShareAtPoll)
        carrier.m_vm->traps().fireTrap(VMTraps::NeedSafepoint);
    bool othersWait = carrier.m_released.numberOfOffers || (carrier.hasOtherThreads() && (carrier.m_firstReady || (inbox & ~ThreadCarrier::inboxBits) || (requests & ThreadCarrier::CheckTimers)));
    bool runsAlone = runsForLong && !carrier.hasOtherThreads();
    // It was asked just as it took its Thread, and is not preempted for that. Another carrier gets what is still overdue.
    if (runsAlone)
        requests &= ~ThreadCarrier::StartOverdue;
    if (!othersWait && !(requests & (ThreadCarrier::StartOverdue | ThreadCarrier::StartRequested))) {
        carrier.m_sightingOfWaiting.forget();
        // There is nobody to preempt it for. New work wakes the monitor, but not always behind a fence, so it still looks.
        if (runsAlone && !isInEventLoop) {
            next = std::min(next, now + timeBetweenLooksAtLongRun);
            return false;
        }
        return !isInEventLoop;
    }
    if (isInEventLoop)
        carrier.ringEventLoop();
    // A Thread that is preempted cannot move. What is on offer gets another carrier instead.
    bool leavesItAlone = (m_keepsThreadsApart || carrier.m_isPrivate) && !(m_hasSeveralRealms && carrier.m_released.numberOfOffers) && carrier.m_numberOfFibers < 2 && !(inbox & ~ThreadCarrier::inboxBits) && !(requests & ThreadCarrier::StartRequested);
    if (carrier.m_sightingOfWaiting.age(carrier.m_numberOfSwitches, now) >= Seconds::fromMicroseconds(Options::jsThreadTimeSlice()) && !leavesItAlone) {
        carrier.m_requests.fetch_or(ThreadCarrier::Preempt);
        carrier.m_vm->traps().fireTrap(VMTraps::NeedSafepoint);
    }
    return true;
}

// True if all cores work it off. A Thread that spins until another has started neither ends nor keeps getting to new functions.
COLD bool ThreadCarrierPool::updateBacklog(MonotonicTime now)
{
    Seconds slice = Seconds::fromMicroseconds(Options::jsThreadTimeSlice());
    Seconds patience = slicesUntilOverdueIfThreadsEnd * slice;
    auto copiesOf = [](ThreadCarrier* carrier) { return carrier->m_hasVM ? carrier->m_member->numberOfCopies.load(std::memory_order_relaxed) : 0; };
    size_t unstarted = 0;
    bool hasSteadyInput = m_endOfRecentInput > now + slicesOfSteadyInput * slice;
    bool areRequestsQueued = false;
    unsigned numberOfQueues = 0;
    // The VM that has run a function first has no copy of it.
    unsigned mostCopies = 0;
    for (ThreadCarrier* carrier : carriers()) {
        unstarted += carrier->m_unstarted.size();
        mostCopies = std::max(mostCopies, copiesOf(carrier));
        // The input stops if all clients wait for these.
        auto& endOfRequests = carrier->m_endOfStartsDuringInput;
        uint32_t oldest = carrier->m_unstarted.positionOfOldest();
        uint32_t size = carrier->m_unstarted.size();
        if (hasSteadyInput && carrier->m_startedAtLastLook != carrier->m_numberOfStartedThreads)
            endOfRequests = oldest + size;
        if (endOfRequests && (!size || static_cast<int32_t>(*endOfRequests - oldest) <= 0))
            endOfRequests.reset();
        numberOfQueues += !!size;
        areRequestsQueued |= !!endOfRequests;
        if (uint64_t started = carrier->m_numberOfStartedThreads; std::exchange(carrier->m_startedAtLastLook, started) != started && carrier->m_index != m_indexOfLastStarter) {
            m_indexOfLastStarter = carrier->m_index;
            // The Threads of several starters are taken in no order.
            if (now - std::exchange(m_timeOfNewStarter, now) < mostSlicesOfCredit * slice)
                m_earliestBacklog = now + mostSlicesOfCredit * slice;
        }
    }
    // Input that has found no queue has nothing to wait behind, and may be from long before this look.
    // Steady input stays so while the Threads of one queue run, or the next would begin as a backlog.
    uint32_t version = m_scheduler.client().versionOfInput();
    if (std::exchange(m_versionOfInput, version) != version && (m_hadUnstarted || hasSteadyInput))
        m_endOfRecentInput = std::min(std::max(m_endOfRecentInput, now) + slicesPerInput * slice, now + mostSlicesOfInput * slice);
    m_hadUnstarted = unstarted;

    if (!m_hasBacklog)
        m_startOfBacklog = now;
    bool hasBacklog = unstarted > width() && mostCopies >= fewestCopiesForBacklog && now >= m_earliestBacklog && !hasSteadyInput && !areRequestsQueued && !m_scheduler.client().mayAnswerRequests();
    if (hasBacklog != m_hasBacklog)
        m_hasBacklog = hasBacklog;
    // The queue that it has let grow does not go away at once.
    if (hasBacklog)
        m_endOfUrgency = std::max(m_endOfUrgency, now + std::min(now - m_startOfBacklog, slicesOfUrgencyAfterBacklog * slice));
    if (bool takes = unstarted && now <= m_endOfUrgency; takes != m_takesUrgentFirst)
        m_takesUrgentFirst = takes;
    if (bool marksNone = hasSteadyInput && unstarted && !m_takesUrgentFirst; marksNone != m_marksNoneAsUrgent)
        m_marksNoneAsUrgent = marksNone;

    unsigned working = 0;
    int64_t endless = 0;
    int64_t allFinished = 0;
    bool isAnyOverdue = false;
    bool isUrgentOverdue = false;
    for (ThreadCarrier* carrier : carriers()) {
        MonotonicTime& end = carrier->m_endOfCredit;
        Seconds sinceTaken = carrier->m_sightingOfTaken.age(carrier->m_numberOfThreadsTakenInTurn, now);
        if (unsigned copies = copiesOf(carrier), before = std::exchange(carrier->m_copiesAtLastLook, copies); copies > before && sinceTaken < mostSlicesOfWarmUp * slice)
            end = std::max(end, std::min(std::max(end, now) + (copies - before) * slice, now + patience));
        uint64_t finished = carrier->m_numberOfFinishedThreads;
        Seconds sinceEnd = carrier->m_sightingOfEnds.age(finished, now);
        bool isLikelyToEnd = std::min(sinceEnd, now - m_startOfBacklog) < patience;
        if (!sinceTaken && finished && isLikelyToEnd)
            end = std::max(end, now + std::min(mostCopies, mostSlicesOfCredit) * slice);

        bool isWaiting = (carrier->m_inbox.load() & (ThreadCarrier::isIdleBit | ThreadCarrier::isInEventLoopBit)) || (carrier->m_isStuck && carrier->isInBlockingCall());
        // The starter takes its newest Thread, and may never get to the oldest.
        bool works = m_hasBacklog && now < end && !isWaiting && !carrier->isRoot() && carrier->m_index != m_indexOfLastStarter;
        if (works != carrier->m_worksOffBacklog)
            carrier->m_worksOffBacklog = works;
        working += works;
        endless += !works && !isWaiting && (!finished || sinceEnd >= now - m_startOfBacklog) && !carrier->isRoot() && carrier->m_numberOfFibers;
        allFinished += finished;
        if (isLeftBehind(*carrier) && carrier->m_unstarted.size())
            isAnyOverdue |= carrier->m_sightingOfOldest.age(carrier->m_unstarted.positionOfOldest(), now) >= slicesUntilOverdueIfLeftBehind * slice;
        // If there are many, or no others, they are the backlog.
        UnstartedThreads& queue = carrier->m_unstarted;
        if (auto ahead = m_hasBacklog ? queue.numberAheadOfUrgent() : std::nullopt; ahead && (*ahead || numberOfQueues > 1) && queue.numberOfUrgent() <= UnstartedThreads::mostUrgent / 2)
            isUrgentOverdue |= carrier->m_sightingOfUrgent.age(queue.numberOfUrgentTaken(), now) >= slicesUntilOverdueIfUrgent * slice;
    }
    if (m_startOfBacklog == now)
        m_finishedBeforeBacklog = allFinished;
    // If Threads do not end, each needs a VM anyway. So their number doubles.
    bool isEnough = working >= std::max<int64_t>(width(), endless - (allFinished - m_finishedBeforeBacklog));
    m_areOnlyUrgentOverdue = isUrgentOverdue && !isAnyOverdue && isEnough;
    // Each further VM slows down the others, until they lose their credit and leave more behind.
    if (isEnough)
        m_numberOfOverdueStarts = 1;
    return isEnough && !isAnyOverdue && !isUrgentOverdue;
}

JSThread* ThreadCarrierPool::takeUrgent(bool onlyBehindOthers)
{
    if (!m_takesUrgentFirst)
        return nullptr;
    auto all = carriersInUse(*carriers()[0]);
    for (ThreadCarrier* carrier : all) {
        auto hasOthers = [&](ThreadCarrier* other) { return other != carrier && other->m_unstarted.size(); };
        if (onlyBehindOthers && carrier->m_unstarted.numberAheadOfUrgent() == 0u && std::ranges::none_of(all, hasOthers))
            continue;
        if (JSThread* thread = carrier->m_unstarted.takeUrgent())
            return thread;
    }
    return nullptr;
}

// Those that are running may be spinning until one of the others has run.
COLD void ThreadCarrierPool::startOverdueThreads(const Survey& survey, MonotonicTime now)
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
    bool threadsEnd = m_sightingOfFinished.age(finished, now) < slicesUntilOverdue * slice;
    // Nobody is preempted for these.
    unsigned stalledOffers = 0;
    for (ThreadCarrier* carrier : m_keepsThreadsApart && survey.numberOfOffers ? carriers() : carriers().first(0)) {
        if (unsigned offers = carrier->m_released.numberOfOffers; offers && (carrier->m_isPrivate || carrier->m_sightingOfWaiting.age(carrier->m_numberOfSwitches, now) >= slicesUntilOverdue * slice))
            stalledOffers += offers;
    }
    threadsEnd &= !stalledOffers;
    if (threadsEnd || !(survey.numberOfUnstarted || stalledOffers))
        m_numberOfOverdueStarts = 1;
    Seconds patience = (threadsEnd ? slicesUntilOverdueIfThreadsEnd : slicesUntilOverdue) * slice;
    bool canStartByItself = !isFull(survey) && survey.numberOfRunning < m_numberOfCores;
    if (now - m_timeOfLastOverdueStart < patience || m_numberOfStartingCarriers || isTerminating())
        return;
    if (longestWait < (canStartByItself ? 100 * slice : patience))
        victim = nullptr;
    // One that cannot be preempted may be waiting in native code for a Thread that it has on offer.
    auto isStalled = [&](ThreadCarrier* carrier) {
        return carrier->m_released.numberOfOffers && (carrier->m_isPrivate || carrier->m_sightingOfWaiting.age(carrier->m_numberOfSwitches, now) >= patience);
    };
    for (ThreadCarrier* carrier : carriers()) {
        if (isStalled(carrier))
            victim = carrier;
    }
    if (!victim)
        return;
    m_timeOfLastOverdueStart = now;
    m_overdueVictim.store(victim);

    unsigned limit = mostOpenCarriers();
    unsigned waiting = victim->m_unstarted.size() + std::max<unsigned>(victim->m_released.numberOfOffers, stalledOffers);
    // An empty carrier may only wait for a core, as a new one would. But it can also be in a finalizer that waits for the Thread.
    bool mayGrow = m_keepsThreadsApart || survey.numberOfEmpty < waiting || isStalled(victim) || longestWait >= slicesUntilOverdueIfLeftBehind * slice;
    for (unsigned count = std::min(m_numberOfOverdueStarts, waiting); count--;) {
        auto load = [&](ThreadCarrier* carrier) -> uint64_t {
            if (!carrier->takesThreads() || carrier->m_isStuck || isStalled(carrier) || (carrier->m_requests.load() & ThreadCarrier::StartOverdue))
                return UINT64_MAX;
            return carrier->m_numberOfFibers + (carrier->m_inbox.load() & ThreadCarrier::isIdleBit ? 0 : 1ull << 32);
        };
        auto all = carriersInUse(m_root);
        ThreadCarrier* host = *std::ranges::min_element(all, { }, load);
        // An empty carrier that is not idle, or has been asked already, is sweeping or waits for a collection or a core. So would a new one.
        if (m_keepsThreadsApart && survey.numberOfEmpty >= waiting && load(host) > UINT32_MAX) {
            if (load(host) == UINT64_MAX || host->m_numberOfFibers)
                break;
            host->request(ThreadCarrier::StartOverdue);
            continue;
        }
        if (load(host) > UINT32_MAX && tryTakeCarrierIntoUse(ThreadCarrier::StartOverdue))
            continue;
        if (load(host) && mayGrow && !(m_keepsThreadsApart && load(host) <= UINT32_MAX) && survey.numberOfOpen + m_numberOfStartingCarriers < limit) {
            if (m_keepsThreadsApart && m_numberOfStartingCarriers >= maxStartingCarriers)
                break;
            if (tryAddCarrier(ThreadCarrier::StartOverdue))
                continue;
            stopKeepingThreadsApart();
        }
        if (load(host) != UINT64_MAX)
            host->request(ThreadCarrier::StartOverdue);
    }
    if (mayGrow)
        m_numberOfOverdueStarts = std::min(2 * m_numberOfOverdueStarts, limit);
}

bool ThreadCarrierPool::updateWhetherToKeepThreadsApart()
{
    // In this order, Threads that come and go meanwhile make the count too low, and not too high.
    int64_t count = 0;
    int64_t seen = 0;
    for (ThreadCarrier* carrier : carriers()) {
        count += carrier->m_numberOfStartedThreads;
        seen += carrier->isRoot() ? 0 : carrier->numberOfFibers();
    }
    for (ThreadCarrier* carrier : carriers())
        count -= carrier->m_numberOfFinishedThreads;
    int64_t most = m_mostThreadsKeptApart.get();
    bool keepsApart = most && std::max(count, seen) <= most;
    if (keepsApart != m_keepsThreadsApart)
        m_keepsThreadsApart = keepsApart;
    return keepsApart;
}

void ThreadCarrierPool::updateCarriersInUse(MonotonicTime now)
{
    assertIsHeld(m_lock);
    auto all = carriers();
    unsigned count = all.size();
    while (isExtra(*all[count - 1]) && !all[count - 1]->numberOfFibers() && !all[count - 1]->m_unstarted.size())
        --count;
    if (m_cannotGrow || m_numberOfStartingCarriers)
        count = all.size();
    if (count < m_numberOfCarriersInUse && now < m_timeToUseFewerCarriers)
        return;
    m_timeToUseFewerCarriers = now + timeUntilCarrierIsUnused;
    if (count != m_numberOfCarriersInUse)
        m_numberOfCarriersInUse = count;
}

// For good, when no further carrier can be had.
void ThreadCarrierPool::stopKeepingThreadsApart()
{
    m_mostThreadsKeptApart = 0;
    m_keepsThreadsApart = false;
}

void ThreadCarrierPool::runMonitor()
{
    Locker locker { m_lock };
    uint64_t activity = 0;
    MonotonicTime lastTimeWithHope = MonotonicTime::now();
    MonotonicTime timeOfLastLook = lastTimeWithHope;
    MonotonicTime timeToGrowForStranded;
    Seconds timeLostBehindLocks;
    double rateOfLoss = 0;
    uint64_t startedAtLastLook = 0;
    MonotonicTime timeToDoze;
    MonotonicTime timeOfLastBusyLook;
    bool wasAnyLongRunning = false;
    ThreadCarrier::Sighting sightingOfSwitches;
    for (bool wasBusy = true; m_hasMonitor.load();) {
        if (m_scheduler.deferredErrors().timeToLook() <= MonotonicTime::now()) {
            DropLockForScope dropLock { locker };
            m_scheduler.deferredErrors().look();
            continue;
        }
        bool hasDozed = m_monitorDozes.load();
        bool isNeeded = m_monitorIsWoken.exchange(0) && hasDozed;
        m_deadlineOfMonitor.store(MonotonicTime::infinity());
        MonotonicTime now = MonotonicTime::now();
        if (wasBusy)
            timeOfLastBusyLook = timeOfLastLook;
        bool dozes = ThreadPlatform::monitorMayDoze && (wasBusy || wasAnyLongRunning || (hasDozed && timeOfLastLook - timeOfLastBusyLook < timeBetweenLooksWhileDozing)) && !isNeeded && timeOfLastLook >= timeToDoze;
        const bool wasToDoze = dozes;
        m_monitorDozes.store(dozes);
        if (!wasBusy || dozes) {
            m_monitorIsAsleep.store(true);
            m_lookouts &= ~monitorLooksBit;
        }
        MonotonicTime next = std::min(m_scheduler.askRootToLookAtFailures(now, m_isActive.load()), m_scheduler.deferredErrors().timeToLook());
        bool isBusy = m_lookouts.load() & ~monitorLooksBit;
        bool isBacklogWorkedOff = threadsUseJIT() && updateBacklog(now);
        bool isAnyEngrossed = false;
        bool isAnyStuckOutsideLoop = false;
        bool mayAnyGoOn = false;
        MonotonicTime deadline = MonotonicTime::infinity();
        uint64_t started = 0;
        for (ThreadCarrier* carrier : carriers()) {
            // Or a new Thread would wait until the monitor has seen for itself that the carrier is engrossed.
            if (uint32_t count = carrier->m_timesOutOfWork + carrier->m_numberOfEntries; hasDozed && !carrier->m_isStoppedForIdling) {
                if (MonotonicTime end = carrier->m_endOfIdling; end > timeOfLastLook)
                    carrier->m_sightingOfOwnWork.age(count, end);
            }
            isBusy |= carrier->m_hasVM && watch(*carrier, now, next);
            if (carrier->m_hasVM)
                deadline = std::min(deadline, carrier->m_earliestDeadline.load());
            started += carrier->m_numberOfStartedThreads;
            isNeeded |= carrier->hasOtherThreads() || (carrier->m_requests.load() & ThreadCarrier::StartRequested);
            isAnyEngrossed |= carrier->m_engrossed != Engrossed::No;
            mayAnyGoOn |= carrier->m_hasVM && (carrier->numberOfOpenWaits || !carrier->isIdle() || (carrier->m_inbox.load() & ~ThreadCarrier::inboxBits));
            isAnyStuckOutsideLoop |= carrier->m_hasVM && carrier->m_isStuck && !(carrier->m_inbox.load() & ThreadCarrier::isInEventLoopBit);
        }
        if (isAnyEngrossed != m_isAnyEngrossed)
            m_isAnyEngrossed = isAnyEngrossed;

        updateWhetherToKeepThreadsApart();
        updateCarriersInUse(now);
        Survey found = survey(m_root, now);
        isNeeded |= std::exchange(startedAtLastLook, started) != started || found.numberOfUnstarted || found.numberOfOffers || !m_keepsThreadsApart || isTerminating();
        bool isRootBlocked = m_root.isIdle() && m_root.mayBeToldOfDeadlock();
        // A root that is not blocked hears of a deadlock only after a look that is not busy, and a doze may have none.
        isNeeded |= sightingOfSwitches.age(numberOfSwitchesOfThreads() + m_root.numberOfSwitches(), now) >= timeBetweenLooksWhileDozing && dozes && !isNeeded && !isRootBlocked
            && std::ranges::none_of(carriers(), [](ThreadCarrier* carrier) { return carrier->m_hasVM && (carrier->numberOfOpenWaits || (!carrier->isRoot() && !carrier->isIdle())); })
            && (findDormantThreadWithBlockedJoiner() || m_scheduler.deferredErrors().findThreadWithStuckError());
        if (isNeeded) {
            timeToDoze = now + timeUntilMonitorDozes;
            if (std::exchange(dozes, false))
                m_monitorDozes.store(false);
        }
        wasAnyLongRunning = found.numberOfLongRunning;
        // The new Threads may have nothing to do with those Locks, or be what a holder waits for. So that may take only a tenth of the time.
        Seconds sinceLastLook = now - std::exchange(timeOfLastLook, now);
        Seconds mostTimeLost = 100 * Seconds::fromMicroseconds(Options::jsThreadTimeSlice());
        timeLostBehindLocks = std::clamp(timeLostBehindLocks + sinceLastLook * rateOfLoss, 0_s, mostTimeLost);
        bool isHeldUp = found.numberBehindLocks && found.numberOfUnstarted && found.numberOfOpen < m_targetSize && isFull(found) && found.numberOfRunning < m_numberOfCores;
        isHeldUp |= found.stranded && !found.taker && found.numberBehindLocks >= m_targetSize;
        rateOfLoss = isHeldUp ? 1 : found.isAnyBehindLock ? 0 : -0.1;
        if (bool grows = timeLostBehindLocks == mostTimeLost || (m_growsDespiteLocks && timeLostBehindLocks); grows != m_growsDespiteLocks)
            m_growsDespiteLocks = grows;
        isBusy |= !!found.numberOfOffers;
        isBusy |= std::exchange(activity, found.activity) != found.activity || found.numberWithNews || found.numberOfUnstarted;
        if ((numberOfWorkersNeeded(found) && (m_lookouts.load() < oneSpinningWorker || isSurveySlow())) || (m_lookouts.load() == monitorLooksBit && hasFreeCore(found)))
            tryWakeWorker();
        if ((found.numberWithNews && !dozes) || found.numberOfUnstarted)
            next = std::min(next, now + (!found.numberOfUnstarted || found.victim || isFull(found) || found.numberOfEmpty ? 1_ms : 20_us));

        if (found.numberOfOpen || !found.numberOfUnstarted || !wasBusy)
            lastTimeWithHope = now;
        // A carrier whose Threads were terminated is never used again, nor freed.
        if (m_mostThreadsKeptApart && (m_cannotGrow || m_numberOfRetiredCarriers >= m_mostThreadsKeptApart))
            stopKeepingThreadsApart();
        if (m_cannotGrow && now >= m_timeToTryGrowing)
            m_cannotGrow = false;
        if (found.numberOfUnstarted && isTerminating()) {
            for (ThreadCarrier* carrier : carriers()) {
                if (carrier->m_hasVM)
                    carrier->request(ThreadCarrier::FailUnstarted);
            }
        } else if (found.victim) {
            // The Thread that was waiting when its queue was read can be the one that keeps a carrier busy now, or that one can just have ended.
            if (!isFull(found)) {
                for (ThreadCarrier* carrier : carriers()) {
                    // The fiber of an idle carrier is parked. The carrier has no current Thread either if another has ended there since.
                    bool isIdle = carrier->m_inbox.load() & ThreadCarrier::isIdleBit;
                    found.numberOfEmpty += !isIdle && carrier->takesThreads() && carrier->m_numberOfFibers == 1 && !__atomic_load_n(&carrier->m_member->threadID, __ATOMIC_RELAXED);
                }
                if (Survey again = survey(m_root, now); !again.victim || again.numberOfEmpty > found.numberOfEmpty)
                    found.numberOfUnstarted = 0;
            }
            for (unsigned starting = m_numberOfStartingCarriers; !m_cannotGrow && starting < maxStartingCarriers && found.numberOfOpen + found.numberBehindLocks + starting < m_targetSize && found.numberOfEmpty + starting < found.numberOfUnstarted; ++starting) {
                m_cannotGrow = !tryAddCarrier();
                m_timeToTryGrowing = now + 100_ms;
                {
                    DropLockForScope letOthersStart { locker };
                }
                // The root has seen the last Thread end. tryAddCarrier() would fail, but not for a lack of anything.
                if (!m_realm) {
                    found = survey(m_root, now);
                    break;
                }
            }
            bool isAtLimit = m_numberOfCarriers - m_numberOfRetiredCarriers > Options::maxJSThreads();
            // One that is stuck may only be waiting for a collection, or for a core.
            auto mayOpenSoon = [&](ThreadCarrier* carrier) { return carrier->runsJoinedThreads() && (carrier->m_isPrivate || now - lastTimeWithHope < 2_s); };
            if (m_cannotGrow && !isAtLimit && !m_numberOfStartingCarriers && !survey(m_root, now).numberOfOpen && std::ranges::none_of(carriers(), mayOpenSoon)) {
                m_root.request(ThreadCarrier::FailUnstarted);
                m_scheduler.client().postTask(m_group.rootVM(), [](VM& vm) {
                    ThreadCarrier::of(vm).failUnstarted();
                });
            }
        }
        // In place of those that have become private.
        if (m_mostThreadsKeptApart && found.numberOfOffers && !found.taker && !isFull(found) && !m_numberOfStartingCarriers && !isTerminating() && !isFull(survey(m_root, now)) && !tryAddCarrier())
            stopKeepingThreadsApart();
        if (needsCarrierForStranded(found) && now >= timeToGrowForStranded && !isTerminating() && needsCarrierForStranded(survey(m_root, now))) {
            if (!tryAddCarrier())
                timeToGrowForStranded = now + 100_ms;
            else if (!found.stranded->keepsOldestForJoin()) {
                // Or the same Thread would get a second carrier for being overdue.
                found.stranded->m_sightingOfOldest.forget();
            }
        }
        if (isBacklogWorkedOff && !found.numberOfOffers)
            m_timeOfLastOverdueStart = now;
        else
            startOverdueThreads(found, now);
        deactivateIfNoThreadIsLeft();
        // Between two looks of a doze, some carrier may always wake to sweep or for an old deadline, which counts as busy.
        // Only a blocked root is asked despite that. Otherwise a sweep could still wake a Thread.
        if ((!isBusy || (dozes && !mayAnyGoOn && isRootBlocked)) && !isAnyStuckOutsideLoop)
            next = std::min(next, askRootToLookForDeadlock(now));

        if (isBusy && !dozes)
            m_monitorIsAsleep.store(false);
        // A carrier may have acted on the old state, and does not always add work behind a fence. So one more look follows each change.
        bool looksSoon = std::exchange(wasBusy, isBusy) || isBusy || wasToDoze || hasDozed;
        if (dozes && hasDozed)
            next = std::min(next, now + (isBusy || !wasAnyLongRunning ? timeBetweenLooksWhileDozing : timeBetweenLooksAtLongRun));
        else
            next = std::min({ next, deadline, looksSoon ? now + std::min(2_ms, Seconds::fromMicroseconds(Options::jsThreadTimeSlice())) : next });
        m_deadlineOfMonitor.store(next);
        DropLockForScope dropLock { locker };
        m_monitorIsWoken.sleepIf(0, next - MonotonicTime::now());
    }
}

// The end of the threads.

COLD void ThreadCarrierPool::terminateThreads()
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
        if (carrier->m_isOpen && mayHaveThreads())
            terminate(*carrier);
    }
    wakeMonitor();
}

COLD void ThreadCarrierPool::includeInTermination(ThreadCarrier& carrier)
{
    Locker locker { m_lock };
    ASSERT(isTerminating());
    if (carrier.m_isOpen)
        terminate(carrier);
    wakeMonitor();
}

COLD void ThreadCarrierPool::terminate(ThreadCarrier& carrier)
{
    assertIsHeld(m_lock);
    // A terminated thread leaves its event loop as it was, so its carrier gets no other.
    carrier.m_isOpen = false;
    ++m_numberOfRetiredCarriers;
    carrier.m_member->isTerminated.store(true);
    carrier.m_vm->notifyNeedTermination();
    carrier.request(ThreadCarrier::FailUnstarted);
    m_scheduler.client().didRequestTermination(*carrier.m_vm);
}

bool ThreadCarrierPool::addWaiterForAllThreads(ThreadWaiter& waiter)
{
    Locker locker { m_lock };
    deactivateIfNoThreadIsLeft();
    if (!m_isActive.load() || (m_areAllDormant.load() && !isTerminating()))
        return false;
    m_waitersForAllThreads.append(waiter);
    return true;
}

void ThreadCarrierPool::wakeWaitersForAllThreads()
{
    Locker locker { m_lock };
    m_waitersForAllThreads.wake();
}

COLD uint32_t ThreadCarrierPool::numberOfSwitchesOfThreads()
{
    uint32_t switches = 0;
    for (ThreadCarrier* carrier : carriers().subspan(1))
        switches += carrier->m_numberOfSwitches;
    return switches;
}

COLD bool ThreadCarrierPool::areOtherThreadsBlocked(ThreadCarrier& own, bool otherGroupsMayNotify)
{
    auto look = [&]() -> std::optional<uint64_t> {
        uint64_t entries = 0;
        for (ThreadCarrier* carrier : carriers()) {
            entries += carrier->m_numberOfEntries;
            uintptr_t inbox = carrier->m_inbox.load();
            if (carrier->m_unstarted.size() || carrier->numberOfOpenWaits > (otherGroupsMayNotify ? 0 : carrier->numberOfWaitsOnBuffers.get()) || (inbox & ~ThreadCarrier::inboxBits) || carrier->hasReadyFiber())
                return std::nullopt;
            if (carrier != &own && carrier->m_hasVM && (!(inbox & ThreadCarrier::isIdleBit) || (carrier->m_requests.load() & (ThreadCarrier::Resume | ThreadCarrier::StartRequested))))
                return std::nullopt;
        }
        return entries;
    };
    // If the second look finds the same, all of them were asleep between the two.
    Locker locker { m_lock };
    auto entries = look();
    return entries && !m_scheduler.deferredErrors().isAny() && entries == look();
}

// Such a one cannot install finished code either. One that is awake for a moment does not count.
COLD bool ThreadCarrierPool::doesSleepingThreadDeferCollections()
{
    Locker locker { m_lock };
    return std::ranges::any_of(carriers(), [](ThreadCarrier* carrier) {
        if (carrier->isRoot() || !carrier->m_hasVM)
            return false;
        uint32_t entries = carrier->m_numberOfEntries;
        return carrier->isIdle() && !carrier->isStoppedForCollection() && carrier->isIdle() && entries == carrier->m_numberOfEntries;
    });
}

COLD void ThreadCarrierPool::terminateThreadsForGood()
{
    {
        Locker locker { m_lock };
        m_isShuttingDown = true;
    }
    terminateThreads();
}

COLD void ThreadCarrierPool::shutDown()
{
    terminateThreadsForGood();
    if (!m_monitor)
        return;
    m_root.failUnstarted();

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
