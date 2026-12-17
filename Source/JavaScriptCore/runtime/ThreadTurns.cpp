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
    // Only for the monitor, once it is in the list.
    MonotonicTime deadline;
    bool isOverdue { false };

    uint64_t threadID { 0 };
    Function<void()> function;
    // Open while it is in the list. Null if it is not about errors.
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

COLD void DeferredErrors::willLeaveToOtherThread(VM& vm, JSCell* error)
{
    if (!mayHandlerCome(vm))
        return;
    ThreadTurns turns = openTurns(vm);
    DeferredErrors& self = *of(vm);
    MonotonicTime now = MonotonicTime::now();
    Locker locker { self.m_lock };
    // Nobody takes that of an error that has been handled on its way.
    if (self.m_passedOn.size() >= self.m_sizeToPruneAt) {
        self.m_passedOn.removeIf([&](auto& entry) { return entry.value.second < now || std::ranges::none_of(entry.value.first, [](auto& turn) { return turn->isOpen(); }); });
        self.m_sizeToPruneAt = 2 * self.m_passedOn.size() + 64;
    }
    self.m_passedOn.set(error, std::pair { WTF::move(turns), now + longestDeferral() });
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
        else if (auto* thread = dynamicDowncast<JSThread>(cell); thread && !vm.isThreadVM())
            deferral->warnings.append({ cell, ThreadScheduler::describeFailure(vm, thread).isolatedCopy() });
    }
    ThreadTurns turns = openTurns(vm);
    {
        Locker locker { self.m_lock };
        for (JSCell* cell : cells)
            turns.appendVector(self.m_passedOn.take(cell).first);
    }
    self.start(realm, deferral, turns, WTF::move(cells));
}

COLD bool DeferredErrors::tryCallWhenJudged(JSGlobalObject* realm, Seconds limit, Function<void()>&& function)
{
    VM& vm = realm->vm();
    DeferredErrors* self = of(vm);
    if (!self || (!mayHandlerCome(vm) && self->errors().isEmpty()))
        return false;
    auto callAfter = [self, realm, latest = MonotonicTime::now() + limit](const ThreadTurns& turns, Seconds patience, Function<void()>&& function) {
        Ref deferral = adoptRef(*new ThreadDeferral);
        deferral->deadline = std::min(latest, MonotonicTime::now() + patience);
        deferral->function = WTF::move(function);
        self->start(realm, deferral, turns, { });
    };
    callAfter(openTurns(vm), longestDeferral(), [self, callAfter, function = WTF::move(function)] mutable {
        callAfter(self->errors().map([](auto& error) { return Ref { *error->judgement }; }), longestDeferral() + timeToRespond, WTF::move(function));
    });
    return true;
}

COLD void DeferredErrors::start(JSGlobalObject* realm, ThreadDeferral& deferral, const ThreadTurns& turns, Vector<JSCell*>&& cells)
{
    VM& vm = realm->vm();
    deferral.threadID = vm.groupMember()->threadID;
    auto continuation = [this, deferral = Ref { deferral }](JSGlobalObject* realm, JSPromise*) {
        VM& vm = realm->vm();
        // The task for them is posted by their first sender, who can be slower than a later one.
        if (ThreadScheduler::hasDueDeliveries(vm)) {
            ThreadScheduler::takeDeliveries(vm);
            vm.group()->scheduler().client().performCheckpoint(vm);
        }
        run(vm, deferral);
    };
    deferral.waiter.store(&ThreadWaiter::createAsync(vm, JSPromise::create(vm, realm->promiseStructure()), WTF::move(cells), WTF::move(continuation)).leakRef());
    Locker locker { m_lock };
    m_all.add(deferral);
    m_isAny.store(true);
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

COLD void DeferredErrors::remove(ThreadDeferral& deferral)
{
    Locker locker { m_lock };
    if (!m_all.remove(deferral))
        return;
    m_isAny.store(!m_all.isEmpty());
    Warnings warnings = std::exchange(deferral.warnings, { });
    warnings.removeAllMatching([&](auto& warning) {
        if (deferral.hasBegun.load())
            return true;
        if (warning.first->type() == JSPromiseType)
            return static_cast<JSPromise*>(warning.first)->isHandled();
        return !static_cast<JSThread*>(warning.first)->isFailureUnhandled();
    });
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
            remove(deferral);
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

COLD void DeferredErrors::judgeAllNow(VM& vm)
{
    DeferredErrors* self = of(vm);
    if (!self)
        return;
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
    ThreadCarrier::PinScope pin { vm };
    auto errors = self->errors();
    for (auto& error : errors) {
        error->wake();
        if (error->threadID == vm.groupMember()->threadID && !scope.exception())
            self->run(vm, error);
    }
    MonotonicTime deadline = MonotonicTime::now() + timeToRespond;
    for (auto& error : errors) {
        while (!scope.exception() && error->threadID != vm.groupMember()->threadID && error->judgement->isOpen() && MonotonicTime::now() < deadline)
            ThreadScheduler::sleep(vm, 1_ms);
    }
}

COLD void DeferredErrors::warnOfAll(VM& vm)
{
    if (DeferredErrors* self = of(vm)) {
        for (auto& error : self->errors()) {
            self->remove(error);
            error->wake();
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
        for (auto& warning : deferral->warnings)
            function(warning.first);
    }
}

} // namespace JSC
