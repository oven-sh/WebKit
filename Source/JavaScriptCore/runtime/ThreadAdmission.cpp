/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadCarrierInlines.h"

#include "JSCInlines.h"

// "Starting Threads while no core is free" in docs/Threads.md.

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

static Seconds timeSlices(double count)
{
    return count * Seconds::fromMicroseconds(Options::jsThreadTimeSlice());
}

// The carrier's part.

void ThreadCarrier::beginTrial(const Trial& trial)
{
    // Those without a place can come without end.
    constexpr size_t mostWithoutPlace = 64;
    if (m_trials.size() >= mostWithoutPlace && !m_trials.last().hasPlace)
        m_trials.removeLast();
    m_trials.append(trial);
    m_balanceBeforeTrial = balance();
    m_bytesBeforeTrial = m_member->bytesEverReported.load(std::memory_order_relaxed);
    publishTrial();
}

void ThreadCarrier::publishTrial()
{
    if (!m_trials.isEmpty()) {
        m_startOfTrial = m_trials.last().start;
        m_trialHasPlace = m_trials.last().hasPlace;
    }
    m_backlogOfTrial = m_trials.isEmpty() ? nullptr : m_trials.last().backlog;
}

ThreadFiber* ThreadCarrier::tryStartOnTrial(const Trial& trial)
{
    if (!takesThreads() || (m_pool.m_keepsThreadsApart && m_firstReady))
        return nullptr;
    m_mayHaveThreads = true;
    // One only, or the other would wait behind it.
    m_isHelping = false;
    ThreadFiber* fiber = startFrom(*trial.queue, trial.backlog == &m_pool.newcomers());
    if (fiber)
        beginTrial(trial);
    return fiber;
}

ThreadFiber* ThreadCarrier::takeGrantedTrial()
{
    for (ThreadBacklog& backlog : m_pool.m_backlogs) {
        ThreadCarrier* queue = backlog.grant.exchange(nullptr);
        if (!queue)
            continue;
        if (ThreadFiber* fiber = tryStartOnTrial({ &backlog, queue, MonotonicTime::now(), true }))
            return fiber;
        ++backlog.numberOfUnusedGrants;
    }
    return nullptr;
}

// A Thread has just ended, or the last has moved away. Returns the one that gets the place.
NEVER_INLINE ThreadFiber* ThreadCarrier::endTrials()
{
    MonotonicTime now = MonotonicTime::now();
    bool isEmpty = !numberOfFibers() && !m_unstarted.size();
    // What has ended can be a Thread that was here before, while the one on trial goes on to make more. So that keeps its place.
    bool haveLeftThreads = m_unstarted.size() > m_mostUnstartedAfterTrial + UnstartedThreads::mostNewcomersThatAreNoBatch;
    if (haveLeftThreads || m_unstarted.size() <= m_mostUnstartedAfterTrial / 4)
        m_mostUnstartedAfterTrial = m_unstarted.size();
    do {
        Trial trial = m_trials.takeLast();
        if (haveLeftThreads)
            break;
        ThreadBacklog& backlog = *trial.backlog;
        Seconds time = now - trial.start;
        bool isNewcomer = &backlog == &m_pool.newcomers();
        if (isNewcomer && time < timeSlices(ThreadCarrierPool::slicesUntilOverdue))
            trial.queue->m_unstarted.didEndNewcomerSoon();
        if (time < timeSlices(1) && (isNewcomer || trial.queue->m_isStarved) && !m_inbox.load() && !m_requests.load()) {
            if (ThreadFiber* next = tryStartOnTrial(trial))
                return next;
        }
        if (!isEmpty)
            m_timeOfNextTrial = now + std::min(time, timeSlices(ThreadCarrierPool::slicesUntilOverdueIfThreadsEnd));
        if (trial.start >= backlog.startOfTiming.get() && time > backlog.longestTrial.get())
            backlog.longestTrial = time;
        ++backlog.numberOfEndedTrials;
    } while (isEmpty && !m_trials.isEmpty());
    m_balanceBeforeTrial = balance();
    publishTrial();
    m_pool.wakeMonitor();
    return nullptr;
}

// The monitor's part.

struct ThreadCarrierPool::Load {
    Seconds patience;
    // What each running Thread has had of the time since the last look.
    Seconds progress;
    // For how long no trial may end before all Threads are started.
    Seconds price;
    size_t numberOfUnstarted { 0 };
    bool isAnyCoreFree { false };
};

Seconds ThreadCarrierPool::priceOfStarting(double count, unsigned numberOfBusy, bool isAnyInNativeWork)
{
    constexpr double slicesPerByte = 5.0 / MB;
    constexpr double freeBytes = 16 * MB;
    constexpr double bytesOfAnyThread = 256 * KB;
    // The first blocks of a heap.
    constexpr double bytesToIgnore = 512 * KB;
    constexpr double assumedBytesOfNativeWork = 4 * MB;
    if (count <= 4)
        return 0_s;

    double bytes = std::min<double>(m_bytesPerTrial, 32 * MB);
    // Most of what they allocate may be garbage.
    if (m_group.numberOfCollections() - m_collectionsBeforeTrials >= 2)
        bytes = std::min<double>(bytes, m_group.sizeAfterLastCollection() / std::max(numberOfBusy, 1u));
    bytes = std::max(bytes - bytesToIgnore, isAnyInNativeWork ? assumedBytesOfNativeWork : 0);
    double total = std::min<double>(count * bytesOfAnyThread, 160 * MB) + count * bytes;
    return timeSlices(std::clamp((total - freeBytes) * slicesPerByte, 0.0, 15000.0));
}

void ThreadCarrierPool::updateBacklogs(MonotonicTime now, Seconds sinceLastLook)
{
    assertIsHeld(m_lock);
    Load load;
    uint32_t finished = 0;
    unsigned busy = 0;
    unsigned hosts = 0;
    size_t bytesOfTrials = 0;
    bool isAnyInNativeWork = false;
    for (ThreadBacklog& backlog : m_backlogs)
        backlog.seen = { };
    for (ThreadCarrier* carrier : carriers()) {
        finished += carrier->m_numberOfFinishedThreads;
        uint32_t size = carrier->m_unstarted.size();
        load.numberOfUnstarted += size;
        backlogOf(*carrier).seen.numberOfUnstarted += size;
        if (carrier->isRoot() || !carrier->m_hasVM)
            continue;
        bool isIdle = carrier->m_inbox.load() & ThreadCarrier::isIdleBit;
        bool isBusy = isIdle ? !!carrier->m_numberAwaitingWork : carrier->m_numberOfFibers && carrier->usesCore();
        busy += isBusy ? 1 + carrier->m_numberOfPreempted : 0;
        isAnyInNativeWork |= isBusy && carrier->m_member->computesWhileBlocked.load(std::memory_order_relaxed);
        ThreadBacklog* backlog = carrier->m_backlogOfTrial;
        if (!backlog)
            continue;
        // Its Thread has moved away.
        if (isIdle && !carrier->numberOfFibers() && !carrier->m_unstarted.size())
            carrier->request(0);
        if (carrier->m_startOfTrial.get() < backlog->episode.start)
            continue;
        ++hosts;
        size_t bytesBefore = carrier->m_bytesBeforeTrial;
        bytesOfTrials += carrier->m_member->bytesEverReported.load(std::memory_order_relaxed) - bytesBefore;
        backlog->seen.numberOfComputing += isBusy && carrier->m_trialHasPlace;
        backlog->seen.isAnyGoingToWake |= !isBusy && (!isIdle || carrier->numberOfOpenWaits);
    }

    if (hosts && bytesOfTrials / hosts > m_bytesPerTrial) {
        if (!m_bytesPerTrial)
            m_collectionsBeforeTrials = m_group.numberOfCollections();
        m_bytesPerTrial = bytesOfTrials / hosts;
    }
    // Threads that have been running for long are not a batch.
    Seconds step = std::min(sinceLastLook, timeSlices(slicesUntilOverdueIfThreadsEnd));
    m_usualNumberOfBusy = std::max<double>(width(), std::min<double>(busy, m_usualNumberOfBusy + (1 + m_usualNumberOfBusy / 16) * (step / timeSlices(500))));
    double extra = std::max(busy - m_usualNumberOfBusy, 0.0);
    if (busy >= width() || m_startOfShortage)
        m_timeWithoutFreeCore = now;
    m_threadsEnd = m_sightingOfFinished.age(finished, now) < timeSlices(slicesUntilOverdue);

    load.patience = timeSlices(m_threadsEnd ? slicesUntilOverdueIfThreadsEnd : slicesUntilOverdue);
    load.progress = step * m_usualNumberOfBusy / (m_usualNumberOfBusy + extra);
    load.price = priceOfStarting(load.numberOfUnstarted + extra, busy, isAnyInNativeWork);
    load.isAnyCoreFree = now - m_timeWithoutFreeCore > timeSlices(slicesUntilOverdue);

    bool holdsBack = false;
    bool isAnyEpisode = false;
    for (ThreadBacklog& backlog : m_backlogs) {
        backlog.queue = &backlog == &newcomers() ? (holdsBack ? findNewcomers(now) : nullptr) : findStarved(backlog, load, now);
        holdsBack |= updateBacklog(backlog, load, now);
        isAnyEpisode |= !backlog.episode.start.isInfinity();
    }
    if (!isAnyEpisode)
        m_bytesPerTrial = 0;
    if (holdsBack != m_holdsThreadsBack)
        m_holdsThreadsBack = holdsBack;
}

ThreadCarrier* ThreadCarrierPool::findStarved(ThreadBacklog& backlog, const Load& load, MonotonicTime now)
{
    ThreadCarrier* result = nullptr;
    auto distance = [&](ThreadCarrier* carrier) { return carrier->m_index - backlog.indexOfQueue; };
    for (ThreadCarrier* carrier : &backlog == &backlogOf(m_root) ? carriers().first(1) : carriers().subspan(1)) {
        UnstartedThreads& queue = carrier->m_unstarted;
        bool wasStarved = carrier->m_isStarved;
        bool isStarved = queue.size() && (carrier->m_sightingOfOldest.age(queue.positionOfOldest(), now) >= load.patience || (wasStarved && carrier->m_timesEmptiedWhenStarved == queue.timesEmptied()));
        if (isStarved != wasStarved)
            carrier->m_isStarved = isStarved;
        if (!isStarved)
            continue;
        carrier->m_timesEmptiedWhenStarved = queue.timesEmptied();
        if (!result || distance(carrier) < distance(result))
            result = carrier;
    }
    return result;
}

ThreadCarrier* ThreadCarrierPool::findNewcomers(MonotonicTime now)
{
    ThreadCarrier* result = nullptr;
    auto distance = [&](ThreadCarrier* carrier) { return carrier->m_index - newcomers().indexOfQueue; };
    for (ThreadCarrier* carrier : carriers()) {
        uint32_t count = carrier->m_unstarted.numberOfNewcomers();
        if (!count)
            continue;
        // Otherwise the owner is running them itself, or is still making a batch.
        bool isStill = carrier->m_sightingOfOwner.age(carrier->m_numberOfStartedThreads + carrier->m_numberOfFinishedThreads, now) >= timeSlices(1);
        if (carrier->isRoot() ? !carrier->m_isStarved || (!isStill && count > UnstartedThreads::mostNewcomersThatAreNoBatch) : !isStill)
            continue;
        if (!result || distance(carrier) < distance(result))
            result = carrier;
    }
    return result;
}

// Returns whether its Threads have to wait for a core or a place.
bool ThreadCarrierPool::updateBacklog(ThreadBacklog& backlog, const Load& load, MonotonicTime now)
{
    constexpr double slicesUntilHurry = 500;
    auto& episode = backlog.episode;
    if (!episode.start.isInfinity() && now - episode.timeOfLastNeed > timeSlices(500)) {
        episode = { };
        backlog.grant.store(nullptr);
        backlog.longestTrial = 0_s;
    }
    backlog.wantsGrant = false;
    backlog.hurries = false;
    if (backlog.queue && episode.start.isInfinity()) {
        episode.start = episode.timeOfLastNeed = now;
        backlog.startOfTiming = now;
    }
    unsigned ended = backlog.numberOfEndedTrials.load() ? backlog.numberOfEndedTrials.exchange(0) : 0;
    unsigned unused = backlog.numberOfUnusedGrants.load() ? backlog.numberOfUnusedGrants.exchange(0) : 0;
    episode.numberOfFreePlaces = std::min(episode.numberOfFreePlaces + ended + unused, std::max(episode.numberOfPlaces, 1u));
    auto addPlace = [&] {
        ++episode.numberOfPlaces;
        ++episode.numberOfFreePlaces;
        episode.timeOfLastPlace = now;
    };

    if (&backlog == &newcomers()) {
        constexpr unsigned mostComputing = 4;
        constexpr unsigned mostPlaces = 16;
        if (!backlog.queue || load.isAnyCoreFree)
            return false;
        episode.timeOfLastNeed = now;
        if (!episode.numberOfFreePlaces && episode.numberOfPlaces < mostPlaces && !backlog.grant.load())
            addPlace();
        backlog.wantsGrant = episode.numberOfFreePlaces && backlog.seen.numberOfComputing < mostComputing;
        backlog.indexOfQueue = backlog.queue->m_index + backlog.wantsGrant;
        return false;
    }

    if (!backlog.seen.numberOfUnstarted) {
        backlog.longestTrial = 0_s;
        episode.endOfRelease = { };
    }
    Seconds timeOfTrials = 2 * backlog.longestTrial.get();
    Seconds price = std::max(load.price, timeOfTrials);
    Seconds timeUntilHurry = std::max(price, timeSlices(slicesUntilHurry) * (1 << episode.numberOfFailedHurries));
    // In a hurry, a queue is hardly ever seen to be starved.
    if (ended || !(backlog.queue || (episode.unstartedBeforeHurry && backlog.seen.numberOfUnstarted))) {
        episode.stall = 0_s;
        episode.unstartedBeforeHurry = 0;
    } else
        episode.stall = std::min(episode.stall + load.progress, timeUntilHurry);

    bool isReleased = episode.stall >= price || now < episode.endOfRelease;
    if (isReleased && !episode.isReleased)
        episode.endOfRelease = now + std::min(episode.stall, timeSlices(2500));
    episode.isReleased = isReleased;
    // These may have waited for the others.
    if (isReleased && episode.stall)
        backlog.startOfTiming = now;
    backlog.isHeldBack = !isReleased && !load.isAnyCoreFree;

    if (episode.stall == timeUntilHurry && !backlog.seen.isAnyGoingToWake) {
        if (!episode.unstartedBeforeHurry)
            episode.unstartedBeforeHurry = load.numberOfUnstarted;
        // A recursion only makes more.
        backlog.hurries = load.numberOfUnstarted <= episode.unstartedBeforeHurry * 9 / 8 + 2 * width();
        if (!backlog.hurries) {
            episode.unstartedBeforeHurry = 0;
            episode.numberOfFailedHurries += episode.numberOfFailedHurries < 10;
        }
        episode.timeOfLastNeed = now;
    }

    if (backlog.queue && !load.isAnyCoreFree) {
        bool hasPlace = episode.numberOfFreePlaces && backlog.seen.numberOfComputing <= episode.numberOfSteps;
        bool goesToNextQueue = now - episode.timeOfLastRotation >= timeSlices(slicesUntilOverdueIfThreadsEnd) && hasPlace;
        if (!hasPlace)
            episode.timeOfLastNeed = now;
        if (!hasPlace && !isReleased && !backlog.grant.load()) {
            if (episode.stall >= std::max(timeOfTrials, load.patience * (std::pow(4, episode.numberOfSteps) - 1))) {
                ++episode.numberOfSteps;
                addPlace();
                goesToNextQueue = true;
            } else if (!backlog.seen.numberOfComputing && now - episode.timeOfLastPlace >= load.patience)
                addPlace();
        }
        backlog.wantsGrant = hasPlace && !goesToNextQueue;
        backlog.indexOfQueue = backlog.queue->m_index + goesToNextQueue;
        if (goesToNextQueue)
            episode.timeOfLastRotation = now;
    }
    return !isReleased && (backlog.seen.numberOfUnstarted || load.price);
}

void ThreadCarrierPool::grantTrials(const Survey& survey, MonotonicTime now)
{
    assertIsHeld(m_lock);
    if (isTerminating() || m_numberOfStartingCarriers)
        return;
    for (ThreadBacklog& backlog : m_backlogs) {
        if (backlog.grant.load()) {
            // The carrier that was asked may have failed to start, or be in native code.
            if (now - backlog.timeOfGrant < timeSlices(slicesUntilOverdue) || !backlog.queue)
                continue;
        } else if (backlog.wantsGrant) {
            --backlog.episode.numberOfFreePlaces;
            backlog.grant.store(backlog.queue);
        } else
            continue;
        backlog.timeOfGrant = now;
        tryAskToStart(ThreadCarrier::StartOnTrial, survey, 1, timeSlices(slicesUntilOverdue), now);
    }
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
