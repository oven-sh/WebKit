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
#include <wtf/NeverDestroyed.h>
#include <wtf/DataLog.h>
#include <wtf/SetForScope.h>
#include <wtf/text/MakeString.h>

namespace JSC {

// For a thread that has been woken to get to its errors.
static constexpr Seconds timeToRespond = 250_ms;

// The monitor looks this often, to notice errors that have been handled and time in which no thread could run.
static constexpr Seconds periodOfLooks = 50_ms;

static Seconds longestDeferral()
{
    return DeferredErrors::longestWait(true);
}

// Each keeps its error and its text.
static constexpr unsigned mostLongDeferrals = 10000;

static Seconds longestFatalDeferral()
{
    return DeferredErrors::longestWait(false);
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
    void endJudgement()
    {
        if (judgement && !hasEndedJudgement.exchange(true))
            judgement->endPart();
    }

    std::atomic<bool> hasEndedJudgement { false };
    std::atomic<unsigned> numberOfOpenTurns { 1 };
    std::atomic<ThreadWaiter*> waiter { nullptr };
    std::atomic<bool> hasBegun { false };
    std::atomic<bool> isWatched { true };
    std::atomic<bool> isLate { false };
    std::atomic<bool> hasWarned { false };
    std::atomic<bool> hasFailedTests { false };
    // An exit, a test or a test file has given up on its thread.
    std::atomic<bool> isOverdue { false };
    // A Thread has judged it, but only the root can report it. That can have blocked while it was put off.
    std::atomic<bool> isLeftToRoot { false };
    std::atomic<uint64_t> numberOfWake { 0 };
    // Only for the monitor, once it is in the list.
    MonotonicTime start { MonotonicTime::now() };
    Seconds patience;

    uint64_t placeInQueueOfRoot { 0 };
    bool isOnThread { false };
    bool isFailure { false };
    bool isFatal { false };
    bool mayBeFatal { false };
    bool hasOwner { false };
    // Only for the root, once it is in the list.
    bool lacksText { false };
    uint64_t threadID { 0 };
    Function<void()> function;
    // The waiter's ticket is cancelled if its realm is retired.
    Vector<JSCell*> cells;
    // Open until it has been judged or is no longer watched. Null if it is not about errors.
    RefPtr<ThreadTurn> judgement;
    // Under the lock of the list.
    DeferredErrors::Warnings warnings;
    ThreadTurns turns;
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
    ++deferral.numberOfOpenTurns;
    m_deferrals.append(deferral);
}

COLD void ThreadTurn::dropWokenDeferrals()
{
    Locker locker { m_lock };
    while (!m_deferrals.isEmpty() && !m_deferrals.first()->waiter.load())
        m_deferrals.removeFirst();
    if (m_deferrals.isEmpty())
        m_deferrals = { };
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
            m_timeToStopReusing = now + (m_earlier.size() < 28 || !m_earlier[m_earlier.size() - 20].first->isOpen() ? 50_ms : 1_s);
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
    hasEndedParts = true;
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
    m_earlier.append({ m_own.releaseNonNull(), now + longestFatalDeferral() });
}

void TurnsOfThread::pruneEarlier(MonotonicTime now)
{
    m_earlier.removeAllMatching([&](auto& earlier) { return !earlier.first->isOpen() || earlier.second < now; });
    m_sizeToPruneAt = 2 * m_earlier.size() + 4;
}

void TurnsOfThread::end()
{
    isRootInReaction = false;
    if (!m_current.isEmpty()) {
        endParts();
        m_current.shrink(0);
        m_numberEnded = 0;
    }
    hasEndedParts = false;
}

bool TurnsOfThread::mayBringHandler()
{
    if (!m_current.isEmpty() || m_earlier.isEmpty())
        return !m_current.isEmpty();
    MonotonicTime now = MonotonicTime::now();
    while (!m_earlier.isEmpty() && (!m_earlier.last().first->isOpen() || m_earlier.last().second < now))
        m_earlier.removeLast();
    return !m_earlier.isEmpty();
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

COLD void TurnsOfThread::keepThoseOfSenders()
{
    for (auto& turn : m_current) {
        if (turn.ptr() != m_own && turn->isOpen()) {
            turn->hasOutlastedWait.store(false);
            m_earlier.append({ turn.copyRef(), MonotonicTime::now() + longestFatalDeferral() });
        }
    }
}

COLD void DeferredErrors::keepTurnsOfSenders(VM& vm)
{
    if (ThreadDeliveries* deliveries = ThreadDeliveries::ofCurrentThread(vm))
        deliveries->turns.keepThoseOfSenders();
}

static bool mayHandlerCome(VM& vm)
{
    ThreadDeliveries* deliveries = ThreadDeliveries::ofCurrentThread(vm);
    // A receiver answers before it ends its part, so the turns are looked at first.
    return deliveries && (deliveries->turns.mayBringHandler() || deliveries->areDue());
}

static ThreadTurns openTurns(VM& vm)
{
    ThreadDeliveries* deliveries = ThreadDeliveries::ofCurrentThread(vm);
    return deliveries ? deliveries->turns.open() : ThreadTurns { };
}

static Lock s_lockOfAllGroups;

static Vector<DeferredErrors*>& ofAllGroups() WTF_REQUIRES_LOCK(s_lockOfAllGroups)
{
    static NeverDestroyed<Vector<DeferredErrors*>> all;
    return all;
}

DeferredErrors::DeferredErrors(VMGroup& group)
    : m_group(group)
{
    Locker locker { s_lockOfAllGroups };
    ofAllGroups().append(this);
}

DeferredErrors::~DeferredErrors()
{
    Locker locker { s_lockOfAllGroups };
    ofAllGroups().removeFirst(this);
}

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

COLD void DeferredErrors::willEndLastTestFile(VM& vm)
{
    DeferredErrors* self = of(vm);
    if (!self)
        return;
    self->m_isEndingLastFile = true;
    if (self->m_leftovers.load() == Leftovers::OfLastFile)
        return;
    self->m_leftovers.store(Leftovers::None);
    Locker locker { self->m_lock };
    for (auto& turn : self->m_recentTurns)
        turn->hasOutlastedWait.store(false);
}

COLD void DeferredErrors::didEndTestFile(VM& vm, bool wasSlow, bool wasLast)
{
    DeferredErrors* self = of(vm);
    if (!self)
        return;
    self->m_isEndingLastFile = false;
    bool areBusy = wasSlow || self->hasOpenTurn() || std::ranges::any_of(self->all(), [](auto& each) { return each->isWatched.load() && !each->isLeftToRoot.load(); });
    self->m_leftovers.store(!areBusy ? Leftovers::None : wasLast ? Leftovers::OfLastFile : Leftovers::OfEarlierFile);
}

COLD bool DeferredErrors::hasOpenTurn()
{
    Locker locker { m_lock };
    return std::ranges::any_of(m_recentTurns, [](auto& turn) { return turn->isOpen(); });
}

COLD bool DeferredErrors::isAnyStillToJudge(VM& vm)
{
    DeferredErrors* self = of(vm);
    return self && std::ranges::any_of(self->errors(), [&](auto& error) { return !error->isOverdue.load() && self->hasUnhandled(error); });
}

// In the order in which an error gets to the root.
COLD bool DeferredErrors::mayEarlierErrorCome(VM& vm)
{
    DeferredErrors* self = of(vm);
    if (!self)
        return false;
    ThreadScheduler& scheduler = vm.group()->scheduler();
    auto isAnyOnItsWay = [&] {
        Locker locker { self->m_lock };
        self->prunePassedOn();
        return !self->m_passedOn.isEmpty();
    };
    return self->hasOpenTurn() || isAnyOnItsWay() || isAnyStillToJudge(vm) || scheduler.hasUnreportedFailure() || scheduler.client().hasErrorsForTestRunner() || ThreadScheduler::hasDueDeliveries(vm);
}

// On the root. That of a Thread which has not got to it in time stays for the end of the file, or a later test's retry could absorb it.
COLD Vector<Ref<ThreadDeferral>> DeferredErrors::errorsThatTestsWaitFor()
{
    auto found = errors();
    found.removeAllMatching([&](auto& error) {
        if (!error->isOnThread)
            return false;
        if (error->isLate.load())
            error->isOverdue.store(true);
        return hasLeftovers() && !m_isEndingLastFile;
    });
    return found;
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
    else if (auto* deliveries = ThreadDeliveries::ofCurrentThread(vm); !deliveries || !deliveries->turns.hasEndedParts)
        return;
    if (auto* promise = dynamicDowncast<JSPromise>(error))
        of(vm)->watchOnItsWay(promise);
}

// The turn that has rejected it can have woken its maker, which has then blocked for good.
COLD void DeferredErrors::watchOnItsWay(JSPromise* promise)
{
    {
        Locker locker { m_lock };
        pruneThoseOnTheirWay();
        if (m_onTheirWay.size() >= 4 || m_numberOfWarningsLeft.load() <= 0 || promise->status() != JSPromise::Status::Rejected)
            return;
    }
    String text = ThreadScheduler::describeError(promise->realm(), promise->result(), { }).isolatedCopy();
    Locker locker { m_lock };
    m_onTheirWay.add(promise, std::pair { WTF::move(text), MonotonicTime::now() + longestFatalDeferral() / 2 });
    planLookAndUnlock(locker);
}

COLD void DeferredErrors::pruneThoseOnTheirWay()
{
    m_onTheirWay.removeIf([](auto& entry) { return !isUnhandled(entry.key); });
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
    m_passedOn.add(key, std::pair { ThreadTurns { }, MonotonicTime::now() + longestFatalDeferral() }).iterator->value.first.appendVector(turns);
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
    if (!self)
        return false;
    if (error->type() == JSPromiseType) {
        Locker locker { self->m_lock };
        self->m_onTheirWay.remove(error);
    }
    if (vm.isThreadVM() && !vm.groupMember()->thread)
        return false;
    if (mayHandlerCome(vm) || isInReaction(vm))
        return true;
    Locker locker { self->m_lock };
    return self->m_passedOn.contains(keyOfError(error));
}

COLD bool DeferredErrors::isInReaction(VM& vm)
{
    ThreadDeliveries* deliveries = ThreadDeliveries::ofCurrentThread(vm);
    return deliveries && deliveries->turns.isRootInReaction;
}

COLD void DeferredErrors::defer(JSGlobalObject* realm, Vector<JSCell*>&& cells, Function<void()>&& judge, const Vector<JSCell*>& otherCells, bool hasOwner)
{
    VM& vm = realm->vm();
    DeferredErrors& self = *of(vm);
    Ref deferral = adoptRef(*new ThreadDeferral);
    deferral->judgement = adoptRef(new ThreadTurn);
    deferral->function = WTF::move(judge);
    MarkedArgumentBuffer keepsAlive;
    for (JSCell* cell : cells)
        keepsAlive.appendWithCrashOnOverflow(cell);
    deferral->isFailure = cells[0]->inherits<JSThread>();
    deferral->isOnThread = vm.isThreadVM();
    deferral->lacksText = deferral->isOnThread && deferral->isFailure;
    deferral->hasOwner = hasOwner;
    TriState isFatal = hasOwner ? TriState::False : vm.group()->scheduler().client().wouldErrorBeFatal(realm, !deferral->isFailure);
    deferral->isFatal = isFatal == TriState::True;
    deferral->mayBeFatal = isFatal != TriState::False;
    deferral->patience = longestWait(!deferral->mayBeFatal || vm.group()->scheduler().client().runsTests());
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
    {
        Locker locker { self.m_lock };
        for (auto& warning : deferral->warnings)
            turns.addAll(self.m_passedOn.take(keyOfError(warning.first)).first);
    }
    cells.appendVector(otherCells);
    self.start(realm, deferral, copyToVector(turns), WTF::move(cells));
}

COLD bool DeferredErrors::tryCallWhenJudged(JSGlobalObject* realm, Function<void()>&& function)
{
    VM& vm = realm->vm();
    DeferredErrors* self = of(vm);
    if (!self || (!mayHandlerCome(vm) && !isInReaction(vm) && std::ranges::none_of(self->errorsThatTestsWaitFor(), [](auto& error) { return error->judgement->isOpen(); })))
        return false;
    auto callAfter = [self, realm](const ThreadTurns& turns, Seconds patience, Function<void()>&& function) {
        Ref deferral = adoptRef(*new ThreadDeferral);
        deferral->patience = patience;
        deferral->function = WTF::move(function);
        self->start(realm, deferral, turns, { });
    };
    TurnsOfThread& own = ThreadDeliveries::ofCurrentThread(vm)->turns;
    ThreadTurns turns = own.open();
    turns.removeAllMatching([&](auto& turn) { return self->hasLeftovers() || (turn->hasOutlastedWait.load() && !own.isCurrent(turn)); });
    // Its rejections are only found at its end.
    auto runningTurn = [&own] {
        Ref turn = adoptRef(*new ThreadTurn);
        own.adoptPart(turn.copyRef());
        return turn;
    };
    auto callAfterErrors = [self, callAfter, function = WTF::move(function)] mutable {
        auto errors = self->errorsThatTestsWaitFor();
        callAfter(errors.map([](auto& error) { return Ref { *error->judgement }; }), longestJudgement(), [errors, function = WTF::move(function)] {
            for (auto& error : errors)
                error->isOverdue.store(true);
            function();
        });
    };
    turns.append(runningTurn());
    callAfter(turns, longestDeferral(), [turns, runningTurn, callAfter, callAfterErrors = WTF::move(callAfterErrors)] mutable {
        for (auto& turn : turns)
            turn->hasOutlastedWait.store(turn->isOpen());
        // This one can have run their answers.
        callAfter({ runningTurn() }, longestDeferral(), WTF::move(callAfterErrors));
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
    deferral.turns = turns;
    deferral.cells = cells;
    deferral.cells.append(realm);
    auto continuation = [this, deferral = Ref { deferral }](JSGlobalObject* realm, JSPromise*) {
        VM& vm = realm->vm();
        // The task for them is posted by their first sender, who can be slower than a later one. Newer ones have to wait, since each can make another deferral.
        if (auto* deliveries = ThreadDeliveries::ofCurrentThread(vm); deliveries && !deliveries->turns.hasTakenDeliveriesSince(deferral->numberOfWake.load()) && (!deferral->judgement || hasUnhandled(deferral)))
            runDueReactions(vm);
        run(vm, deferral);
    };
    m_group.scheduler().client().callForWholeRealm(realm, [&] {
        deferral.waiter.store(&ThreadWaiter::createAsync(vm, JSPromise::create(vm, realm->promiseStructure()), WTF::move(cells), WTF::move(continuation)).leakRef());
    });
    watch(deferral);
    for (auto& turn : turns)
        turn->holdUp(deferral);
    deferral.countDown();
}

COLD void DeferredErrors::watch(ThreadDeferral& deferral)
{
    Locker locker { m_lock };
    m_all.add(deferral);
    ++m_numberWatched;
    planLookAndUnlock(locker);
}

COLD void DeferredErrors::planLookAndUnlock(Locker<Lock>& locker) WTF_IGNORES_THREAD_SAFETY_ANALYSIS
{
    bool isNext = m_timeToLook.load().isInfinity();
    if (isNext)
        m_timeToLook.store(MonotonicTime::now() + periodOfLooks);
    locker.unlockEarly();
    if (isNext)
        m_group.scheduler().pool().wakeMonitorIfAsleep();
}

COLD bool DeferredErrors::isJudging(VM& vm)
{
    Locker locker { m_lock };
    return std::ranges::any_of(m_all, [&](auto& each) { return each->judgement && each->threadID == vm.groupMember()->threadID && each->hasBegun.load() && !each->isLeftToRoot.load(); });
}

COLD void DeferredErrors::leaveToTestRunner(JSGlobalObject* realm, JSValue error, const ScopedLambda<bool()>& addToQueue)
{
    VM& vm = realm->vm();
    DeferredErrors& self = *of(vm);
    auto* exception = dynamicDowncast<Exception>(error);
    String text = ThreadScheduler::describeError(realm, exception ? exception->value() : error, { }).isolatedCopy();
    // run() goes on watching one that has been put off.
    if (!addToQueue() || self.isJudging(vm))
        return;
    Ref deferral = adoptRef(*new ThreadDeferral);
    deferral->judgement = adoptRef(new ThreadTurn);
    deferral->endJudgement();
    deferral->threadID = vm.groupMember()->threadID;
    deferral->isOnThread = true;
    deferral->hasBegun.store(true);
    deferral->isLeftToRoot.store(true);
    deferral->warnings.append({ nullptr, WTF::move(text) });
    self.watch(deferral);
}

COLD void DeferredErrors::run(VM& vm, ThreadDeferral& deferral)
{
    bool runsTests = m_group.scheduler().client().runsTests();
    // It is left to takeOverdue(). Without the waiter, nothing is sure to keep the cells of the function.
    if (runsTests && deferral.isOnThread && deferral.isOverdue.load() && !deferral.isFatal && !deferral.hasOwner && hasUnhandled(deferral))
        deferral.function = nullptr;
    // The thread that was to handle it can have been terminated first.
    if (deferral.isOnThread && m_group.scheduler().isTerminatingThreads())
        deferral.function = nullptr;
    if (!deferral.function || vm.hasPendingTermination() || vm.executionForbidden())
        return;
    // Another thread's exit can take it from the list while it runs.
    MarkedArgumentBuffer keepsAlive;
    {
        Locker locker { m_lock };
        if (!m_all.contains(deferral) || deferral.hasBegun.exchange(true))
            return;
        for (JSCell* cell : deferral.cells)
            keepsAlive.appendWithCrashOnOverflow(cell);
    }
    bool mayLeaveToRoot = deferral.isOnThread && (deferral.isFailure || runsTests) && hasUnhandled(deferral);
    std::exchange(deferral.function, nullptr)();
    deferral.placeInQueueOfRoot = m_group.scheduler().numberOfUncaughtFailuresAdded();
    if (!mayLeaveToRoot || !isInQueueOfRoot(deferral))
        return remove(deferral);
    deferral.isLeftToRoot.store(true);
    deferral.endJudgement();
    // A fatal one is kept for an exit.
    if (!deferral.isWatched.load() && !deferral.isFatal)
        remove(deferral);
}

COLD bool DeferredErrors::isInQueueOfRoot(ThreadDeferral& deferral)
{
    ThreadScheduler& scheduler = m_group.scheduler();
    return deferral.isFailure ? scheduler.numberOfUncaughtFailuresTaken() < deferral.placeInQueueOfRoot : scheduler.client().hasErrorsForTestRunner();
}

COLD bool DeferredErrors::hasUnhandled(ThreadDeferral& deferral)
{
    if (deferral.isLeftToRoot.load())
        return isInQueueOfRoot(deferral);
    Locker locker { m_lock };
    return m_all.contains(deferral) && std::ranges::any_of(deferral.warnings, [](auto& warning) { return isUnhandled(warning.first); });
}

COLD void DeferredErrors::remove(ThreadDeferral& deferral)
{
    Locker locker { m_lock };
    ThreadTurns turns = std::exchange(deferral.turns, { });
    m_all.remove(deferral);
    locker.unlockEarly();
    // Only now, or a test that has waited for it could still find it in the list.
    stopWatching(deferral);
    for (auto& turn : turns)
        turn->dropWokenDeferrals();
}

COLD void DeferredErrors::stopWatching(ThreadDeferral& deferral)
{
    if (deferral.isWatched.exchange(false))
        --m_numberWatched;
    deferral.endJudgement();
}

COLD bool DeferredErrors::isUnreported(ThreadDeferral& deferral)
{
    return (!deferral.hasBegun.load() || deferral.isLeftToRoot.load()) && hasUnhandled(deferral);
}

COLD Vector<String> DeferredErrors::texts(ThreadDeferral& deferral)
{
    Vector<String> texts;
    Locker locker { m_lock };
    if (!m_all.contains(deferral))
        return texts;
    for (auto& [error, text] : deferral.warnings) {
        if (texts.size() < 10 && (!error || (deferral.isFailure && deferral.isLeftToRoot.load()) || isUnhandled(error)))
            texts.append(text.isolatedCopy());
    }
    return texts;
}

static COLD void printWarning(const String& text)
{
    dataLogLn("warn: An error is unhandled so far, and its report waits for a thread that is blocked, busy or stopping:\n", text);
}

COLD void DeferredErrors::warn(ThreadDeferral& deferral, bool isLastChance)
{
    MonotonicTime now = MonotonicTime::now();
    bool ignoresLimit = isLastChance && deferral.mayBeFatal && now - m_timeOfLastWarning.load() >= 1_s;
    if ((m_numberOfWarningsLeft.load() <= 0 && !ignoresLimit) || !isUnreported(deferral) || deferral.hasWarned.exchange(true))
        return;
    m_timeOfLastWarning.store(now);
    for (auto& text : texts(deferral)) {
        if (std::exchange(ignoresLimit, false) || (m_numberOfWarningsLeft.load() > 0 && m_numberOfWarningsLeft--))
            printWarning(text);
    }
}

COLD std::optional<uint64_t> DeferredErrors::findThreadWithStuckError()
{
    if (isAny())
        return std::nullopt;
    for (auto& error : errors()) {
        if (error->isLate.load() && isUnreported(error))
            return error->threadID;
    }
    return std::nullopt;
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

COLD void DeferredErrors::lookAt(ThreadDeferral& deferral, Seconds age)
{
    bool isLeftToRoot = deferral.isLeftToRoot.load();
    if (isLeftToRoot && !isInQueueOfRoot(deferral))
        return remove(deferral);
    // That takes the lock, which the threads of a flood of errors need too.
    bool isHandled = deferral.judgement && deferral.waiter.load() && (deferral.mayBeFatal || m_numberWatched.load() < 1000) && !hasUnhandled(deferral);
    if (isHandled || age >= (deferral.mayBeFatal && m_numberWatched.load() > mostLongDeferrals ? longestDeferral() : deferral.patience))
        deferral.wake();
    if (age < longestDeferral() + timeToRespond)
        return;
    deferral.isLate.store(true);
    bool isWoken = !deferral.waiter.load();
    warn(deferral, isWoken);
    if (!isWoken || (deferral.isFatal && !deferral.hasWarned.load() && isUnreported(deferral)))
        return;
    stopWatching(deferral);
    if (deferral.isLeftToRoot.load() && !deferral.isFatal)
        remove(deferral);
}

COLD void DeferredErrors::look()
{
    MonotonicTime due = m_timeToLook.exchange(MonotonicTime::infinity());
    bool isStopped = m_group.isStoppingAllThreads();
    MonotonicTime now = MonotonicTime::now();
    // If this look is late, the process has been suspended or had no core.
    Seconds timeLost = now - due + (isStopped ? periodOfLooks : 0_s);
    for (auto& deferral : all()) {
        if (!deferral->isWatched.load())
            continue;
        deferral->start = std::min(deferral->start + timeLost, now);
        lookAt(deferral, now - deferral->start);
    }
    Locker locker { m_lock };
    pruneThoseOnTheirWay();
    Vector<String> texts;
    bool isAnyToWarnOf = false;
    m_onTheirWay.removeIf([&](auto& entry) {
        auto& [text, time] = entry.value;
        if (time > now) {
            isAnyToWarnOf |= !time.isInfinity();
            return false;
        }
        if (m_numberOfWarningsLeft-- > 0)
            texts.append(text.isolatedCopy());
        time = MonotonicTime::infinity();
        return !m_group.scheduler().client().runsTests();
    });
    if (isAny() || isAnyToWarnOf)
        m_timeToLook.store(MonotonicTime::now() + periodOfLooks);
    locker.unlockEarly();
    for (auto& text : texts)
        printWarning(text);
}

COLD bool DeferredErrors::judgeAllNow(VM& vm, bool runsReactions)
{
    DeferredErrors* self = of(vm);
    if (!self)
        return false;
    auto errors = self->errors();
    auto isOwn = [&](auto& error) { return error->threadID == vm.groupMember()->threadID; };
    // A listener that exits is not called again.
    if ((errors.isEmpty() && !runsReactions) || self->isJudging(vm))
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
        ThreadTurns turns = self->hasLeftovers() ? ThreadTurns { } : copyToVector(std::exchange(self->m_recentTurns, { }));
        locker.unlockEarly();
        turns.removeAllMatching([&](auto& turn) {
            bool wasOutlasted = turn->hasOutlastedWait.load();
            sleepWhile([&] { return turn->isOpen() && !wasOutlasted; });
            if (!turn->isOpen())
                return false;
            turn->hasOutlastedWait.store(true);
            Locker locker { self->m_lock };
            self->m_recentTurns.add(turn);
            return wasOutlasted;
        });
        errors = self->errorsThatTestsWaitFor();
        if (errors.isEmpty() && turns.isEmpty())
            return false;
        // One that is handled or overdue stays in the list for as long as its thread is blocked.
        mayLeadToMore = !turns.isEmpty() || std::ranges::any_of(errors, [&](auto& error) { return error->judgement->isOpen() && (error->hasBegun.load() || self->hasUnhandled(error)); });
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

// A handler can still be on its way, so a test run neither prints it nor fails for it unless it has been printed.
COLD bool DeferredErrors::willCutOff(ThreadDeferral& deferral)
{
    if (m_group.scheduler().client().runsTests())
        return deferral.hasWarned.load() && isUnreported(deferral) && !deferral.hasFailedTests.exchange(true);
    warn(deferral, true);
    return false;
}

COLD bool DeferredErrors::warnOfAll(VM& vm, bool haveThreadsEnded)
{
    bool failsTests = false;
    if (DeferredErrors* self = of(vm)) {
        self->m_leftovers.store(Leftovers::None);
        self->m_timeOfLastWarning.store({ });
        if (haveThreadsEnded) {
            Locker locker { self->m_lock };
            self->m_onTheirWay.clear();
        }
        for (auto& deferral : self->all()) {
            failsTests |= self->willCutOff(deferral);
            if (!haveThreadsEnded)
                continue;
            self->remove(deferral);
            deferral->wake();
        }
    }
    return failsTests;
}

COLD bool DeferredErrors::warnOfThoseOfOtherGroups(VM& vm)
{
    bool failsTests = false;
    Locker locker { s_lockOfAllGroups };
    for (DeferredErrors* other : ofAllGroups()) {
        if (&other->m_group == vm.group())
            continue;
        other->m_timeOfLastWarning.store({ });
        for (auto& error : other->errors())
            failsTests |= other->willCutOff(error);
    }
    return failsTests;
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

COLD String DeferredErrors::takeOverdue(VM& vm, bool isExit)
{
    DeferredErrors* self = of(vm);
    if (!self)
        return { };
    if (!vm.isThreadVM())
        self->addTextsOfFailures(vm);
    bool runsTests = vm.group()->scheduler().client().runsTests();
    Vector<String> texts;
    {
        Locker locker { self->m_lock };
        self->pruneThoseOnTheirWay();
        self->m_onTheirWay.removeIf([&](auto& entry) {
            if (entry.value.second.isInfinity())
                texts.append(WTF::move(entry.value.first));
            return entry.value.second.isInfinity();
        });
    }
    for (auto& error : self->errors()) {
        bool isInTestOutput = runsTests && error->hasWarned.load();
        bool failsTests = runsTests && (!error->hasOwner || isInTestOutput) && (isExit || !error->isLeftToRoot.load());
        if (!(error->isFatal || failsTests) || !(error->isOverdue.load() || isInTestOutput || (isExit && error->isLate.load())))
            continue;
        // One that another thread has begun to report could come too late.
        if (error->hasBegun.exchange(true) && !error->isLeftToRoot.load() && error->threadID == vm.groupMember()->threadID)
            continue;
        if (texts.size() < 10 && self->hasUnhandled(error))
            texts.appendVector(self->texts(error));
        self->remove(error);
        error->wake();
    }
    return texts.isEmpty() ? String() : makeStringByJoining(texts.span(), "\n"_s);
}

COLD void DeferredErrors::willDestroyVMs()
{
    {
        Locker locker { m_lock };
        m_passedOn.clear();
        m_onTheirWay.clear();
    }
    auto left = all();
    for (auto& deferral : left)
        deferral->takeWaiter();
    for (auto& deferral : left) {
        willCutOff(deferral);
        remove(deferral);
    }
    Locker locker { s_lockOfAllGroups };
    ofAllGroups().removeFirst(this);
}

void DeferredErrors::forEachCell(const ScopedLambda<void(JSCell*)>& function)
{
    Locker locker { m_lock };
    for (auto& deferral : m_all) {
        for (JSCell* cell : deferral->cells)
            function(cell);
    }
    pruneThoseOnTheirWay();
    for (JSCell* promise : m_onTheirWay.keys())
        function(promise);
    if (!m_passedOn.isEmpty())
        prunePassedOn();
    for (uintptr_t key : m_passedOn.keys()) {
        if (JSCell* error = errorOfKey(key))
            function(error);
    }
}

} // namespace JSC
