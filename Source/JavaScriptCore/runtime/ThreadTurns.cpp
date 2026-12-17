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

// The monitor looks this often, to notice when no thread could run.
static constexpr Seconds periodOfLooks = 50_ms;

static Seconds longestDeferral()
{
    return Seconds::fromMilliseconds(Options::jsThreadErrorDeadline());
}

// By then the monitor has given up on a thread that does not respond.
static Seconds longestJudgement()
{
    return longestDeferral() + 2 * timeToRespond;
}

static std::atomic<uint64_t> s_numberOfWakes;

class ThreadDeferral final : public ThreadSafeRefCounted<ThreadDeferral> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(ThreadDeferral);
public:
    RefPtr<ThreadWaiter> takeWaiter() { return adoptRef(waiter.exchange(nullptr)); }
    void wake()
    {
        if (RefPtr taken = takeWaiter()) {
            numberOfWake.store(++s_numberOfWakes);
            taken->wake();
        }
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
    std::atomic<bool> isOverdue { false };
    // A fatal failure that its starter has found uncaught. The root can have blocked while it was put off.
    std::atomic<bool> isLeftToRoot { false };
    std::atomic<uint64_t> numberOfWake { 0 };
    // Only for the monitor, once it is in the list.
    MonotonicTime deadline;
    unsigned numberOfSteps { 0 };

    bool isFatal { false };
    bool hasOwner { false };
    // Only for the root, once it is in the list.
    bool lacksText { false };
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

bool ThreadTurn::tryAddPart()
{
    unsigned count = m_numberOfParts.load();
    while (count && !m_numberOfParts.compare_exchange_weak(count, count + 1)) { }
    return count;
}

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

ThreadTurn& TurnsOfThread::ensureOwn(DeferredErrors& errors)
{
    if (!m_own)
        beginOwn();
    errors.turnWillSend(*m_own);
    return *m_own;
}

void TurnsOfThread::beginOwn()
{
    // Every error waits for each open one, so behind a slow receiver consecutive turns share one.
    if (m_earlier.size() >= 8) {
        if (MonotonicTime now = MonotonicTime::now(); now >= m_timeToStopReusing)
            m_timeToStopReusing = now + 50_ms;
        else if (m_earlier.last().first->tryAddPart())
            m_own = m_earlier.takeLast().first;
    }
    if (!m_own)
        m_own = adoptRef(new ThreadTurn);
    m_current.append(*m_own);
}

void TurnsOfThread::didTakeDeliveries()
{
    m_wakesAtLastTake = s_numberOfWakes.load();
}

void TurnsOfThread::endParts()
{
    while (hasParts())
        m_current[m_numberEnded++]->endPart();
    while (!m_redundant.isEmpty())
        m_redundant.takeLast()->endPart();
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
    isRootInReaction = false;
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
    HashSet<ThreadTurn*> seen;
    // The first part stays, for the end of this turn.
    for (size_t i = m_current.size(); i-- > m_numberEnded + 1;) {
        if (m_current[i].ptr() != m_own && (m_current[i]->hasOnePart() || !seen.add(m_current[i].ptr()).isNewEntry)) {
            m_current[i].swap(m_current.last());
            m_redundant.append(m_current.takeLast());
        }
    }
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

DeferredErrors::DeferredErrors(VMGroup& group)
    : m_group(group)
{
}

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

void DeferredErrors::turnWillSend(ThreadTurn& turn)
{
    if (!m_group.scheduler().client().runsTests() || turn.hasOutlastedWait.load()) [[likely]]
        return;
    Locker locker { m_lock };
    if (m_recentTurns.size() > m_numberOfTurnsToPruneAt) {
        m_recentTurns.removeIf([](auto& each) { return !each->isOpen(); });
        m_numberOfTurnsToPruneAt = 2 * m_recentTurns.size() + 16;
    }
    m_recentTurns.add(turn);
}

bool DeferredErrors::hasTurnToEnd(VM& vm)
{
    ThreadDeliveries* deliveries = ThreadDeliveries::ofCurrentThread(vm);
    return deliveries && (deliveries->turns.hasParts() || deliveries->turns.isRootInReaction);
}

static bool isUnhandled(JSCell* error)
{
    return error->type() == JSPromiseType ? !static_cast<JSPromise*>(error)->isHandled() : static_cast<JSThread*>(error)->isFailureUnhandled();
}

static uintptr_t keyOfError(JSCell* cell) { return std::bit_cast<uintptr_t>(cell); }
static uintptr_t keyOfStarter(JSCell* cell) { return keyOfError(cell) | 1; }
static JSCell* errorOfKey(uintptr_t key) { return key & 1 ? nullptr : std::bit_cast<JSCell*>(key); }

COLD void DeferredErrors::willLeaveToOtherThread(VM& vm, JSCell* error)
{
    if (mayHandlerCome(vm))
        of(vm)->addPassedOn(keyOfError(error), openTurns(vm));
}

COLD void DeferredErrors::starterWillEnd(VM& vm, JSCell* starter)
{
    if (mayHandlerCome(vm))
        of(vm)->addPassedOn(keyOfStarter(starter), openTurns(vm));
}

COLD void DeferredErrors::inheritTurns(JSCell* failed, JSCell* endedStarter)
{
    Locker locker { m_lock };
    auto [turns, expiry] = m_passedOn.get(keyOfStarter(endedStarter));
    locker.unlockEarly();
    if (MonotonicTime::now() < expiry)
        addPassedOn(keyOfError(failed), turns);
}

COLD void DeferredErrors::addPassedOn(uintptr_t key, const ThreadTurns& turns)
{
    Locker locker { m_lock };
    if (m_passedOn.size() >= m_sizeToPruneAt)
        prunePassedOn();
    if (!errorOfKey(key))
        m_passedOn.remove(key);
    m_passedOn.add(key, std::pair { ThreadTurns { }, MonotonicTime::now() + longestDeferral() }).iterator->value.first.appendVector(turns);
}

// Nobody takes that of a starter, or of an error that has been handled on its way.
COLD void DeferredErrors::prunePassedOn()
{
    MonotonicTime now = MonotonicTime::now();
    m_passedOn.removeIf([&](auto& entry) {
        JSCell* error = errorOfKey(entry.key);
        return entry.value.second < now || (error ? !isUnhandled(error) : std::ranges::none_of(entry.value.first, [](auto& turn) { return turn->isOpen(); }));
    });
    m_sizeToPruneAt = 2 * m_passedOn.size() + 64;
}

COLD bool DeferredErrors::shouldDefer(VM& vm, JSCell* error)
{
    DeferredErrors* self = of(vm);
    if (!self || (vm.isThreadVM() && !vm.groupMember()->thread))
        return false;
    if (mayHandlerCome(vm) || isInReaction(vm))
        return true;
    Locker locker { self->m_lock };
    auto found = self->m_passedOn.find(keyOfError(error));
    return found != self->m_passedOn.end() && MonotonicTime::now() < found->value.second;
}

COLD bool DeferredErrors::isInReaction(VM& vm)
{
    ThreadDeliveries* deliveries = ThreadDeliveries::ofCurrentThread(vm);
    return deliveries && deliveries->turns.isRootInReaction;
}

COLD void DeferredErrors::defer(JSGlobalObject* realm, Vector<JSCell*>&& cells, Function<void()>&& judge)
{
    VM& vm = realm->vm();
    DeferredErrors& self = *of(vm);
    Ref deferral = adoptRef(*new ThreadDeferral);
    deferral->judgement = adoptRef(new ThreadTurn);
    deferral->function = WTF::move(judge);
    MarkedArgumentBuffer keepsAlive;
    for (JSCell* cell : cells)
        keepsAlive.appendWithCrashOnOverflow(cell);
    deferral->lacksText = vm.isThreadVM() && cells[0]->inherits<JSThread>();
    deferral->hasOwner = std::ranges::any_of(cells.subspan(1), [&](JSCell* cell) { return cell != realm && cell->type() != JSPromiseType; });
    deferral->isFatal = !deferral->hasOwner && vm.group()->scheduler().client().wouldErrorBeFatal(realm, cells[0]->type() == JSPromiseType);
    // Compiled code may take the error for this thread's own, so no other may read it. Only the root may read a failure.
    for (JSCell* cell : cells) {
        bool hasFrames = deferral->warnings.size() < 4;
        if (auto* promise = dynamicDowncast<JSPromise>(cell))
            deferral->warnings.append({ cell, ThreadScheduler::describeError(realm, promise->result(), { }, hasFrames).isolatedCopy() });
        else if (auto* thread = dynamicDowncast<JSThread>(cell))
            deferral->warnings.append({ cell, vm.isThreadVM() ? makeString("Thread "_s, thread->id(), " has failed"_s) : ThreadScheduler::describeFailure(vm, thread).isolatedCopy() });
    }
    HashSet<Ref<ThreadTurn>> turns;
    turns.addAll(openTurns(vm));
    MonotonicTime now = MonotonicTime::now();
    {
        Locker locker { self.m_lock };
        for (auto& warning : deferral->warnings) {
            auto [passedOn, deadline] = self.m_passedOn.take(keyOfError(warning.first));
            if (now < deadline)
                turns.addAll(passedOn);
            deferral->deadline = std::max(deferral->deadline, now < deadline ? deadline : now + longestDeferral());
        }
    }
    self.start(realm, deferral, copyToVector(turns), WTF::move(cells));
}

COLD bool DeferredErrors::tryCallWhenJudged(JSGlobalObject* realm, Function<void()>&& function)
{
    VM& vm = realm->vm();
    DeferredErrors* self = of(vm);
    if (!self || (!mayHandlerCome(vm) && !isInReaction(vm) && std::ranges::none_of(self->errors(), [](auto& error) { return error->judgement->isOpen(); })))
        return false;
    auto callAfter = [self, realm](const ThreadTurns& turns, Seconds patience, Function<void()>&& function) {
        Ref deferral = adoptRef(*new ThreadDeferral);
        deferral->deadline = MonotonicTime::now() + patience;
        deferral->function = WTF::move(function);
        self->start(realm, deferral, turns, { });
    };
    ThreadTurns turns = openTurns(vm);
    callAfter(turns, longestDeferral(), [self, turns, callAfter, function = WTF::move(function)] mutable {
        for (auto& turn : turns)
            turn->hasOutlastedWait.store(turn->isOpen());
        callAfter(self->errors().map([](auto& error) { return Ref { *error->judgement }; }), longestJudgement(), WTF::move(function));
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
        // The task for them is posted by their first sender, who can be slower than a later one. Newer ones have to wait, since each can make another deferral.
        if (auto* deliveries = ThreadDeliveries::ofCurrentThread(vm); deliveries && !deliveries->turns.hasTakenDeliveriesSince(deferral->numberOfWake.load()) && (!deferral->judgement || hasUnhandled(deferral)))
            runDueReactions(vm);
        run(vm, deferral);
    };
    deferral.waiter.store(&ThreadWaiter::createAsync(vm, JSPromise::create(vm, realm->promiseStructure()), WTF::move(cells), WTF::move(continuation)).leakRef());
    Locker locker { m_lock };
    m_all.add(deferral);
    ++m_numberWatched;
    bool isNext = m_timeToLook.load().isInfinity();
    if (isNext)
        m_timeToLook.store(MonotonicTime::now() + periodOfLooks);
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
    if (deferral.isFatal && vm.isThreadVM() && deferral.cells[0]->type() != JSPromiseType && m_group.scheduler().isFailureLeftToRoot(deferral.cells[0]))
        return deferral.isLeftToRoot.store(true);
    remove(deferral);
}

static COLD Vector<String> textsOfUnhandled(ThreadDeferral& deferral)
{
    Vector<String> texts;
    for (auto& [error, text] : deferral.warnings) {
        if (texts.size() < 10 && (deferral.isLeftToRoot.load() || isUnhandled(error)))
            texts.append(text.isolatedCopy());
    }
    return texts;
}

COLD bool DeferredErrors::hasUnhandled(ThreadDeferral& deferral)
{
    if (deferral.isLeftToRoot.load())
        return m_group.scheduler().isFailureLeftToRoot(deferral.cells[0]);
    Locker locker { m_lock };
    return deferral.isWatched.load() && std::ranges::any_of(deferral.warnings, [](auto& warning) { return isUnhandled(warning.first); });
}

COLD void DeferredErrors::remove(ThreadDeferral& deferral)
{
    stopWatching(deferral);
    Locker locker { m_lock };
    m_all.remove(deferral);
}

COLD void DeferredErrors::stopWatching(ThreadDeferral& deferral, bool printsAnyway)
{
    Locker locker { m_lock };
    if (!deferral.isWatched.exchange(false))
        return;
    --m_numberWatched;
    Vector<String> texts = deferral.hasBegun.load() && !printsAnyway ? Vector<String> { } : textsOfUnhandled(deferral);
    locker.unlockEarly();
    for (auto& text : texts) {
        if (deferral.isFatal || (m_numberOfWarningsLeft.load() > 0 && m_numberOfWarningsLeft--))
            dataLogLn("warn: An error is unhandled, and the thread that would report it is blocked or stopping:\n", text);
    }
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

COLD Seconds DeferredErrors::escalate(ThreadDeferral& deferral)
{
    unsigned step = deferral.numberOfSteps++;
    if (!step) {
        deferral.wake();
        return timeToRespond;
    }
    bool isStuck = (!deferral.hasBegun.load() || deferral.isLeftToRoot.load()) && hasUnhandled(deferral);
    if (isStuck)
        deferral.isOverdue.store(true);
    ThreadScheduler& scheduler = m_group.scheduler();
    bool isFatal = isStuck && deferral.isFatal;
    if (isFatal && step == 1) {
        scheduler.client().postFatalErrors(m_group.rootVM());
        return timeToRespond;
    }
    if (isFatal) {
        Locker locker { m_lock };
        Vector<String> texts = m_all.contains(deferral) ? textsOfUnhandled(deferral) : Vector<String> { };
        locker.unlockEarly();
        if (!texts.isEmpty()) {
            deferral.hasBegun.store(true);
            bool isReported = scheduler.client().tryExitForFatalErrors(makeStringByJoining(texts.span(), "\n"_s));
            stopWatching(deferral, !isReported);
            remove(deferral);
        }
    }
    stopWatching(deferral, isFatal);
    if (!isFatal && deferral.isLeftToRoot.load())
        remove(deferral);
    return Seconds::infinity();
}

COLD void DeferredErrors::look()
{
    MonotonicTime due = m_timeToLook.exchange(MonotonicTime::infinity());
    bool isStopped = m_group.isStoppingAllThreads();
    MonotonicTime now = MonotonicTime::now();
    // If this look is late, the process has been suspended or had no core.
    Seconds timeLost = now - due + (isStopped ? periodOfLooks : 0_s);
    MonotonicTime next = MonotonicTime::infinity();
    for (auto& deferral : all()) {
        deferral->deadline = std::max(deferral->deadline, std::min(deferral->deadline + timeLost, now + longestJudgement()));
        if (deferral->deadline <= now)
            deferral->deadline = now + escalate(deferral);
        if (!deferral->deadline.isInfinity())
            next = now + periodOfLooks;
    }
    Locker locker { m_lock };
    m_timeToLook.store(std::min(next, m_timeToLook.load()));
}

COLD bool DeferredErrors::judgeAllNow(VM& vm, bool runsReactions)
{
    DeferredErrors* self = of(vm);
    if (!self)
        return false;
    auto errors = self->errors();
    auto isOwn = [&](auto& error) { return error->threadID == vm.groupMember()->threadID; };
    // A listener that exits is not called again.
    if ((errors.isEmpty() && !runsReactions) || std::ranges::any_of(errors, [&](auto& error) { return isOwn(error) && error->hasBegun.load() && !error->isLeftToRoot.load(); }))
        return false;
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
    ThreadScheduler& scheduler = vm.group()->scheduler();
    bool mayLeadToMore = false;
    if (runsReactions) {
        // They can still fail.
        Locker locker { self->m_lock };
        auto turns = std::exchange(self->m_recentTurns, { });
        locker.unlockEarly();
        for (auto& turn : turns) {
            sleepWhile([&] { return turn->isOpen() && !turn->hasOutlastedWait.load(); });
            turn->hasOutlastedWait.store(turn->isOpen());
        }
        errors = self->errors();
        if (errors.isEmpty() && turns.isEmpty())
            return false;
        // One that is handled or overdue stays in the list for as long as its thread is blocked.
        mayLeadToMore = !turns.isEmpty() || std::ranges::any_of(errors, [&](auto& error) { return error->hasBegun.load() || self->hasUnhandled(error); });
        deadline = MonotonicTime::now() + longestDeferral();
    }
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
    deadline = MonotonicTime::now() + (runsReactions ? longestJudgement() : timeToRespond);
    for (auto& error : errors)
        sleepWhile([&] { return error->judgement->isOpen() && !error->isLeftToRoot.load() && (error->hasBegun.load() || self->hasUnhandled(error)); });
    if (vm.isThreadVM())
        sleepWhile([&] { return scheduler.hasUncaughtFailure(); });
    while (!vm.isThreadVM() && !scope.exception() && scheduler.checkUncaughtFailure(vm)) { }
    for (auto& error : errors) {
        if (self->hasUnhandled(error))
            error->isOverdue.store(true);
    }
    return mayLeadToMore;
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

COLD void DeferredErrors::describeFailures(VM& vm)
{
    vm.group()->scheduler().deferredErrors().addTextsOfFailures(vm);
}

COLD void DeferredErrors::addTextsOfFailures(VM& vm)
{
    for (auto& error : errors()) {
        Locker locker { m_lock };
        if (!m_all.contains(error) || !std::exchange(error->lacksText, false))
            continue;
        auto* failed = uncheckedDowncast<JSThread>(error->cells[0]);
        EnsureStillAliveScope keepsFailed { failed };
        locker.unlockEarly();
        String text = ThreadScheduler::describeFailure(vm, failed).isolatedCopy();
        Locker again { m_lock };
        error->warnings[0].second = WTF::move(text);
    }
}

COLD String DeferredErrors::takeOverdue(VM& vm, bool onlyFatal)
{
    DeferredErrors* self = of(vm);
    if (!self)
        return { };
    if (!vm.isThreadVM())
        self->addTextsOfFailures(vm);
    Vector<String> texts;
    for (auto& error : self->errors()) {
        if (!error->isOverdue.load() || (!error->isFatal && (onlyFatal || error->hasOwner || error->threadID == vm.groupMember()->threadID)))
            continue;
        // A fatal one that is being reported could still lose to an exit, so it stays until warnOfAll().
        if (error->hasBegun.exchange(true) && !error->isFatal)
            continue;
        self->stopWatching(error);
        Locker locker { self->m_lock };
        Vector<String> unhandled = self->m_all.contains(error) ? textsOfUnhandled(error) : Vector<String> { };
        if (!error->isFatal || unhandled.isEmpty())
            self->m_all.remove(error);
        if (texts.size() < 10)
            texts.appendVector(unhandled);
    }
    return texts.isEmpty() ? String() : makeStringByJoining(texts.span(), "\n"_s);
}

COLD void DeferredErrors::willDestroyVMs()
{
    {
        Locker locker { m_lock };
        m_passedOn.clear();
    }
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
    if (!m_passedOn.isEmpty())
        prunePassedOn();
    for (uintptr_t key : m_passedOn.keys()) {
        if (JSCell* error = errorOfKey(key))
            function(error);
    }
}

} // namespace JSC
