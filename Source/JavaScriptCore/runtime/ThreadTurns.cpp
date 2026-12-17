/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadTurns.h"

#include "JSCInlines.h"
#include "JSPromise.h"
#include "ThreadCarrierInlines.h"
#include "TopExceptionScope.h"
#include <wtf/DataLog.h>
#include <wtf/SetForScope.h>
#include <wtf/text/MakeString.h>

namespace JSC {

// For a thread that has been woken to get to its errors.
static constexpr Seconds timeToRespond = 250_ms;

static Seconds longestDeferral()
{
    return Seconds::fromMilliseconds(Options::jsThreadErrorDeadline());
}

class ThreadDeferral final : public ThreadSafeRefCounted<ThreadDeferral> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(ThreadDeferral);
public:
    RefPtr<ThreadWaiter> takeWaiter() { return adoptRef(waiter.exchange(nullptr)); }
    void wake()
    {
        if (RefPtr taken = takeWaiter())
            taken->wake();
    }
    void countDown()
    {
        if (!--numberOfOpenTurns)
            wake();
    }

    std::atomic<unsigned> numberOfOpenTurns { 1 };
    std::atomic<ThreadWaiter*> waiter { nullptr };
    std::atomic<bool> hasBegun { false };
    std::atomic<bool> isWatched { true };
    // Only for the monitor, once it is in the list.
    MonotonicTime deadline;
    bool isOverdue { false };

    uint64_t threadID { 0 };
    Function<void()> function;
    // The waiter's ticket is cancelled if its realm is retired.
    Vector<JSCell*> cells;
    // Open while it is watched. Null if it is not about errors.
    RefPtr<ThreadTurn> judgement;
    // Under the lock of the list.
    DeferredErrors::Warnings warnings;
};

ThreadTurn::ThreadTurn() = default;
ThreadTurn::~ThreadTurn() = default;

void ThreadTurn::endPart()
{
    if (--m_numberOfParts)
        return;
    Locker locker { m_lock };
    auto deferrals = std::exchange(m_deferrals, { });
    locker.unlockEarly();
    for (auto& deferral : deferrals)
        deferral->countDown();
}

COLD void ThreadTurn::holdUp(ThreadDeferral& deferral)
{
    Locker locker { m_lock };
    if (!isOpen())
        return;
    while (!m_deferrals.isEmpty() && !m_deferrals.first()->waiter.load())
        m_deferrals.removeFirst();
    ++deferral.numberOfOpenTurns;
    m_deferrals.append(deferral);
}

ThreadTurn& TurnsOfThread::ensureOwn()
{
    if (!m_own)
        m_current.append(*(m_own = adoptRef(new ThreadTurn)));
    return *m_own;
}

void TurnsOfThread::endParts()
{
    while (hasParts())
        m_current[m_numberEnded++]->endPart();
    // A worker that only ever blocks has one turn for life.
    m_current.removeAllMatching([&](auto& turn) { return turn.ptr() == m_own || !turn->isOpen(); });
    m_numberEnded = m_current.size();
    if (!m_own)
        return;
    MonotonicTime now = MonotonicTime::now();
    if (m_earlier.size() >= m_sizeToPruneAt)
        pruneEarlier(now);
    m_timeToForgetEarlier = now + longestDeferral();
    m_earlier.append({ m_own.releaseNonNull(), m_timeToForgetEarlier });
}

void TurnsOfThread::pruneEarlier(MonotonicTime now)
{
    m_earlier.removeAllMatching([&](auto& earlier) { return !earlier.first->isOpen() || earlier.second < now; });
    m_sizeToPruneAt = 2 * m_earlier.size() + 4;
}

void TurnsOfThread::end()
{
    if (m_current.isEmpty())
        return;
    endParts();
    m_current.shrink(0);
    m_numberEnded = 0;
}

bool TurnsOfThread::mayBringHandler(bool areDeliveriesDue)
{
    if (!m_current.isEmpty() || !m_timeToForgetEarlier)
        return !m_current.isEmpty();
    MonotonicTime now = MonotonicTime::now();
    while (!m_earlier.isEmpty() && (!m_earlier.last().first->isOpen() || m_earlier.last().second < now))
        m_earlier.removeLast();
    return !m_earlier.isEmpty() || (areDeliveriesDue && now < m_timeToForgetEarlier);
}

COLD ThreadTurns TurnsOfThread::open()
{
    pruneEarlier(MonotonicTime::now());
    ThreadTurns turns = m_current;
    for (auto& earlier : m_earlier)
        turns.append(earlier.first);
    return turns;
}

static bool mayHandlerCome(VM& vm)
{
    ThreadDeliveries* deliveries = ThreadDeliveries::ofCurrentThread(vm);
    // A receiver answers before it ends its part, so the turns are looked at first.
    return deliveries && (deliveries->turns.mayBringHandler(false) || (deliveries->areDue() && deliveries->turns.mayBringHandler(true)));
}

static ThreadTurns openTurns(VM& vm)
{
    ThreadDeliveries* deliveries = ThreadDeliveries::ofCurrentThread(vm);
    return deliveries ? deliveries->turns.open() : ThreadTurns { };
}

DeferredErrors::DeferredErrors() = default;
DeferredErrors::~DeferredErrors() = default;

DeferredErrors* DeferredErrors::of(VM& vm)
{
    return vm.group() && vm.group()->hasThreads() ? &vm.group()->scheduler().deferredErrors() : nullptr;
}

void DeferredErrors::endTurn(VM& vm)
{
    if (ThreadDeliveries* deliveries = ThreadDeliveries::ofCurrentThread(vm))
        deliveries->turns.end();
}

bool DeferredErrors::hasTurnToEnd(VM& vm)
{
    ThreadDeliveries* deliveries = ThreadDeliveries::ofCurrentThread(vm);
    return deliveries && deliveries->turns.hasParts();
}

COLD void DeferredErrors::willLeaveToOtherThread(VM& vm, JSCell* error)
{
    if (!mayHandlerCome(vm))
        return;
    ThreadTurns turns = openTurns(vm);
    DeferredErrors& self = *of(vm);
    MonotonicTime now = MonotonicTime::now();
    Locker locker { self.m_lock };
    self.addPassedOn(error, turns, now + longestDeferral());
}

COLD void DeferredErrors::inheritTurns(JSCell* failed, JSCell* endedStarter)
{
    Locker locker { m_lock };
    if (auto [turns, expiry] = m_passedOn.get(endedStarter); MonotonicTime::now() < expiry)
        addPassedOn(failed, turns, expiry);
}

COLD void DeferredErrors::addPassedOn(JSCell* key, const ThreadTurns& turns, MonotonicTime expiry)
{
    // Nobody takes that of an error that has been handled on its way.
    if (m_passedOn.size() >= m_sizeToPruneAt) {
        MonotonicTime now = MonotonicTime::now();
        m_passedOn.removeIf([&](auto& entry) { return entry.value.second < now || std::ranges::none_of(entry.value.first, [](auto& turn) { return turn->isOpen(); }); });
        m_sizeToPruneAt = 2 * m_passedOn.size() + 64;
    }
    auto& entry = m_passedOn.add(key, std::pair<ThreadTurns, MonotonicTime> { }).iterator->value;
    entry.first.removeAllMatching([](auto& turn) { return !turn->isOpen(); });
    entry.first.appendVector(turns);
    entry.second = std::max(entry.second, expiry);
}

COLD bool DeferredErrors::shouldDefer(VM& vm, JSCell* error)
{
    DeferredErrors* self = of(vm);
    if (!self || (vm.isThreadVM() && !vm.groupMember()->thread))
        return false;
    if (mayHandlerCome(vm))
        return true;
    Locker locker { self->m_lock };
    auto found = self->m_passedOn.find(error);
    return found != self->m_passedOn.end() && MonotonicTime::now() < found->value.second;
}

COLD void DeferredErrors::defer(JSGlobalObject* realm, Vector<JSCell*>&& cells, Function<void()>&& judge)
{
    VM& vm = realm->vm();
    DeferredErrors& self = *of(vm);
    Ref deferral = adoptRef(*new ThreadDeferral);
    deferral->judgement = adoptRef(new ThreadTurn);
    deferral->deadline = MonotonicTime::now() + longestDeferral();
    deferral->function = WTF::move(judge);
    // Compiled code may take the error for this thread's own, so no other may read it. Only the root may read a failure.
    for (JSCell* cell : cells) {
        bool hasFrames = deferral->warnings.size() < 4;
        if (auto* promise = dynamicDowncast<JSPromise>(cell))
            deferral->warnings.append({ cell, ThreadScheduler::describeError(realm, promise->result(), { }, hasFrames).isolatedCopy() });
        else if (auto* thread = dynamicDowncast<JSThread>(cell))
            deferral->warnings.append({ cell, vm.isThreadVM() ? makeString("Thread "_s, thread->id(), " has failed"_s) : ThreadScheduler::describeFailure(vm, thread).isolatedCopy() });
    }
    ThreadTurns turns = openTurns(vm);
    {
        Locker locker { self.m_lock };
        // Those of a Thread are also for the Threads that it has started.
        for (JSCell* cell : cells)
            turns.appendVector((cell->inherits<JSThread>() ? self.m_passedOn.get(cell) : self.m_passedOn.take(cell)).first);
    }
    self.start(realm, deferral, turns, WTF::move(cells));
}

COLD bool DeferredErrors::tryCallWhenJudged(JSGlobalObject* realm, Function<void()>&& function)
{
    VM& vm = realm->vm();
    DeferredErrors* self = of(vm);
    if (!self || (!mayHandlerCome(vm) && std::ranges::none_of(self->errors(), [](auto& error) { return error->judgement->isOpen(); })))
        return false;
    auto callAfter = [self, realm](const ThreadTurns& turns, Seconds patience, Function<void()>&& function) {
        Ref deferral = adoptRef(*new ThreadDeferral);
        deferral->deadline = MonotonicTime::now() + patience;
        deferral->function = WTF::move(function);
        self->start(realm, deferral, turns, { });
    };
    callAfter(openTurns(vm), longestDeferral(), [self, callAfter, function = WTF::move(function)] mutable {
        callAfter(self->errors().map([](auto& error) { return Ref { *error->judgement }; }), longestDeferral() + timeToRespond, WTF::move(function));
    });
    return true;
}

static void runDueReactions(VM& vm)
{
    if (ThreadScheduler::hasDueDeliveries(vm)) {
        ThreadDeliveries::ofCurrentThread(vm)->take(vm, nullptr);
        vm.group()->scheduler().client().performCheckpoint(vm);
    }
}

COLD void DeferredErrors::start(JSGlobalObject* realm, ThreadDeferral& deferral, const ThreadTurns& turns, Vector<JSCell*>&& cells)
{
    VM& vm = realm->vm();
    deferral.threadID = vm.groupMember()->threadID;
    deferral.cells = cells;
    deferral.cells.append(realm);
    auto continuation = [this, deferral = Ref { deferral }](JSGlobalObject* realm, JSPromise*) {
        VM& vm = realm->vm();
        // The task for them is posted by their first sender, who can be slower than a later one.
        runDueReactions(vm);
        run(vm, deferral);
    };
    deferral.waiter.store(&ThreadWaiter::createAsync(vm, JSPromise::create(vm, realm->promiseStructure()), WTF::move(cells), WTF::move(continuation)).leakRef());
    Locker locker { m_lock };
    m_all.add(deferral);
    ++m_numberWatched;
    bool isNext = deferral.deadline < m_timeToLook.load();
    if (isNext)
        m_timeToLook.store(deferral.deadline);
    locker.unlockEarly();
    if (isNext)
        vm.group()->scheduler().pool().wakeMonitorIfAsleep();
    for (auto& turn : turns)
        turn->holdUp(deferral);
    deferral.countDown();
}

COLD void DeferredErrors::run(VM& vm, ThreadDeferral& deferral)
{
    if (vm.hasPendingTermination() || vm.executionForbidden() || deferral.hasBegun.exchange(true))
        return;
    std::exchange(deferral.function, nullptr)();
    remove(deferral);
}

static bool isUnhandled(JSCell* error)
{
    return error->type() == JSPromiseType ? !static_cast<JSPromise*>(error)->isHandled() : static_cast<JSThread*>(error)->isFailureUnhandled();
}

COLD bool DeferredErrors::hasUnhandled(ThreadDeferral& deferral)
{
    Locker locker { m_lock };
    return std::ranges::any_of(deferral.warnings, [](auto& warning) { return isUnhandled(warning.first); });
}

COLD void DeferredErrors::remove(ThreadDeferral& deferral)
{
    stopWatching(deferral);
    Locker locker { m_lock };
    m_all.remove(deferral);
}

COLD void DeferredErrors::stopWatching(ThreadDeferral& deferral)
{
    Locker locker { m_lock };
    if (!deferral.isWatched.exchange(false))
        return;
    --m_numberWatched;
    Warnings warnings = std::exchange(deferral.warnings, { });
    warnings.removeAllMatching([&](auto& warning) { return deferral.hasBegun.load() || !isUnhandled(warning.first); });
    locker.unlockEarly();
    for (auto& warning : warnings)
        dataLogLn("warn: An error is unhandled, and the thread that would report it is blocked or stopping:\n", warning.second);
    if (deferral.judgement)
        deferral.judgement->endPart();
}

COLD Vector<Ref<ThreadDeferral>> DeferredErrors::all()
{
    Locker locker { m_lock };
    return copyToVector(m_all);
}

COLD Vector<Ref<ThreadDeferral>> DeferredErrors::errors()
{
    auto found = all();
    found.removeAllMatching([](auto& deferral) { return !deferral->judgement; });
    return found;
}

COLD void DeferredErrors::look()
{
    m_timeToLook.store(MonotonicTime::infinity());
    MonotonicTime now = MonotonicTime::now();
    MonotonicTime next = MonotonicTime::infinity();
    for (auto& deferral : all()) {
        if (deferral->deadline <= now && std::exchange(deferral->isOverdue, true)) {
            stopWatching(deferral);
            continue;
        }
        if (deferral->deadline <= now) {
            deferral->wake();
            deferral->deadline = now + timeToRespond;
        }
        next = std::min(next, std::max(deferral->deadline, now + 10_ms));
    }
    Locker locker { m_lock };
    m_timeToLook.store(std::min(next, m_timeToLook.load()));
}

COLD void DeferredErrors::judgeAllNow(VM& vm, bool runsReactions)
{
    DeferredErrors* self = of(vm);
    if (!self)
        return;
    auto errors = self->errors();
    auto isOwn = [&](auto& error) { return error->threadID == vm.groupMember()->threadID; };
    // A listener that exits is not called again.
    if (errors.isEmpty() || std::ranges::any_of(errors, [&](auto& error) { return isOwn(error) && error->hasBegun.load(); }))
        return;
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
    ThreadCarrier::PinScope pin { vm };
    MonotonicTime deadline = MonotonicTime::now() + (runsReactions ? longestDeferral() : timeToRespond);
    ThreadDeliveries* deliveries = ThreadDeliveries::ofCurrentThread(vm);
    SetForScope staysInTurn { static_cast<ThreadFiber&>(ThreadParker::current(vm)).staysInTurn, runsReactions };
    auto sleepWhile = [&](const ScopedLambda<bool()>& condition) {
        while (!scope.exception() && condition() && MonotonicTime::now() < deadline) {
            if (runsReactions && deliveries) {
                runDueReactions(vm);
                deliveries->turns.endParts();
            }
            if (!scope.exception())
                ThreadWaiter::createSync(vm)->sleep(MonotonicTime::now() + 1_ms);
        }
    };
    for (auto& error : errors) {
        sleepWhile([&] { return error->waiter.load() && self->hasUnhandled(error); });
        error->wake();
    }
    if (runsReactions && !scope.exception())
        runDueReactions(vm);
    for (auto& error : errors) {
        if (isOwn(error) && !scope.exception())
            self->run(vm, error);
    }
    deadline = MonotonicTime::now() + timeToRespond;
    for (auto& error : errors)
        sleepWhile([&] { return error->judgement->isOpen() && (error->hasBegun.load() || self->hasUnhandled(error)); });
    auto checkFailure = [&] { return vm.group()->scheduler().checkUncaughtFailure(vm); };
    if (vm.isThreadVM())
        return sleepWhile(checkFailure);
    while (!scope.exception() && checkFailure()) { }
}

COLD void DeferredErrors::warnOfAll(VM& vm)
{
    if (DeferredErrors* self = of(vm)) {
        for (auto& deferral : self->all()) {
            self->remove(deferral);
            deferral->wake();
        }
    }
}

COLD void DeferredErrors::willDestroyVMs()
{
    auto left = all();
    for (auto& deferral : left)
        deferral->takeWaiter();
    for (auto& deferral : left)
        remove(deferral);
}

void DeferredErrors::forEachCell(const ScopedLambda<void(JSCell*)>& function)
{
    Locker locker { m_lock };
    for (auto& deferral : m_all) {
        for (JSCell* cell : deferral->cells)
            function(cell);
    }
}

} // namespace JSC
