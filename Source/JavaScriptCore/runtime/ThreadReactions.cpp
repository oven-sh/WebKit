/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadReactions.h"

#include "FunctionPrototype.h"
#include "GlobalObjectMethodTable.h"
#include "JSCInlines.h"
#include "JSMicrotask.h"
#include "JSPromiseCombinatorsGlobalContext.h"
#include "JSPromiseConstructor.h"
#include "JSPromisePrototype.h"
#include "JSPromiseReaction.h"
#include "MicrotaskQueueInlines.h"
#include "ThreadCarrierInlines.h"
#include "TopExceptionScope.h"
#include "VMTrapsInlines.h"

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

using Status = JSPromise::Status;
using Registrant = ThreadReactions::Registrant;

// No reaction has this task.
static constexpr InternalMicrotask taskOfMarker = InternalMicrotask::Opaque;

static Registrant registrantIfEnlisted(VM& vm)
{
    Registrant& known = vm.synchronizationState().registrant;
    if (known)
        return known;
    JSThread* thread = vm.groupMember()->thread;
    if (!thread)
        return known = vm.isThreadVM() ? ThreadReactions::whoeverSettles : ThreadReactions::root;
    ThreadMailbox* mailbox = thread->mailbox();
    return known = mailbox ? mailbox->registrant : ThreadReactions::unknown;
}

void ThreadReactions::willAdd(VM& vm, JSPromise* promise)
{
    Registrant current = registrantIfEnlisted(vm);
    if (!current)
        current = vm.synchronizationState().registrant = ThreadCarrier::of(vm).enlistCurrentThread();
    if (!promise->hasReaction()) {
        promise->registrant() = current;
        return;
    }
    if (promise->registrant() & isWatched) {
        promise->registrant() &= ~isWatched;
        vm.group()->scheduler().pool().wakeHoldersOfSteps();
    }
    Registrant previous = promise->registrant() & ~flags;
    if (previous == current)
        return;
    auto* marker = JSSlimPromiseReaction::create(vm, jsUndefined(), taskOfMarker, jsNumber(previous), promise->reactionHead(vm));
    promise->setPackedCell(vm, promise->flags(), marker);
    promise->registrant() = current | followsOthers;
}

namespace {

// A job that only passes a result on to another promise.
struct Step {
    static Step of(JSPromiseReaction* reaction, Status status, JSValue value)
    {
        Step passOn { InternalMicrotask::PromiseResolveWithoutHandlerJob, status, reaction->promise(), value, jsUndefined() };
        if (auto* full = dynamicDowncast<JSFullPromiseReaction>(reaction))
            return (status == Status::Fulfilled ? full->onFulfilled() : full->onRejected()).isUndefined() ? passOn : Step { };
        auto* slim = uncheckedDowncast<JSSlimPromiseReaction>(reaction);
        if (slim->internalMicrotask() == InternalMicrotask::None)
            return slim->isFulfillHandler() != (status == Status::Fulfilled) ? passOn : Step { };
        return { slim->internalMicrotask(), status, slim->promise(), value, slim->handlerOrContext() };
    }

    bool callsNoScript(JSGlobalObject* realm) const
    {
        // What has fulfilled one promise is not asked for its `then` again, or a later result could overtake it. Only native code fulfills with a promise.
        auto isPlain = [](JSValue value) { return !value.inherits<JSPromise>(); };
        switch (task) {
        case InternalMicrotask::PromiseResolveWithoutHandlerJob:
        case InternalMicrotask::PromiseRaceResolveJob:
            return target.inherits<JSPromise>() && (status == Status::Rejected || isPlain(value));
        case InternalMicrotask::PromiseAnyResolveJob:
            return status == Status::Rejected || isPlain(value);
        case InternalMicrotask::PromiseAllResolveJob:
        case InternalMicrotask::PromiseAllSettledResolveJob:
            return combinator()->mode() == PromiseCombinatorMode::Iterable && isDefinitelyNonThenable(asObject(combinator()->values()), realm);
        default:
            return false;
        }
    }

    static Step of(const QueuedTask& job) { return { job.job(), static_cast<Status>(job.payload()), job.arguments()[0], job.arguments()[1], job.arguments()[2] }; }
    bool adopts() const { return task == InternalMicrotask::PromiseResolveThenableJobFast && target.inherits<JSPromise>() && value.inherits<JSPromise>(); }
    JSPromise* promiseToSettle() const { return uncheckedDowncast<JSPromise>(adopts() ? value : promiseReactionPacksGlobalContextAndIndex(task) ? combinator()->promise() : target); }

    void take(VM& vm, JSGlobalObject* realm) const
    {
        DeferTraps deferTraps { vm };
        auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
        JSPromise* promise = promiseToSettle();
        if (status == Status::Rejected && task != InternalMicrotask::PromiseAllSettledResolveJob)
            runInternalMicrotask(realm, vm, task, static_cast<uint8_t>(status), target, value, index, JSValue());
        else if (task == InternalMicrotask::PromiseResolveWithoutHandlerJob)
            promise->fulfillPromise(vm, value);
        else if (task == InternalMicrotask::PromiseRaceResolveJob || task == InternalMicrotask::PromiseAnyResolveJob)
            promise->fulfill(vm, value);
        else {
            JSValue element = value;
            if (task == InternalMicrotask::PromiseAllSettledResolveJob)
                element = (status == Status::Fulfilled ? createPromiseAllSettledFulfilledResult : createPromiseAllSettledRejectedResult)(vm, promise->realm(), value);
            asObject(combinator()->values())->putDirectIndex(promise->realm(), index.asAnyInt(), element);
            if (!scope.exception() && !combinator()->decrementRemainingElementsCount())
                promise->fulfill(vm, combinator()->values());
        }
        if (Exception* outOfMemory = scope.exception(); outOfMemory && scope.clearExceptionExceptTermination())
            promise->reject(vm, outOfMemory);
    }

    JSPromiseCombinatorsGlobalContext* combinator() const { return uncheckedDowncast<JSPromiseCombinatorsGlobalContext>(target); }

    InternalMicrotask task { InternalMicrotask::None };
    Status status { Status::Pending };
    JSValue target;
    JSValue value;
    JSValue index;
};

} // anonymous namespace

using Delivery = ThreadReactions::Delivery;

static JSPromise* settledPromiseOf(Delivery* delivery) { return uncheckedDowncast<JSPromise>(delivery->promise()); }
static JSPromiseReaction* reactionsOf(Delivery* delivery) { return uncheckedDowncast<JSPromiseReaction>(delivery->onFulfilled()); }
static Delivery* causeOf(Delivery* delivery) { return dynamicDowncast<Delivery>(delivery->context()); }

Delivery* ThreadReactions::createDelivery(VM& vm, JSPromise* promise, JSPromiseReaction* reactions, Delivery* cause)
{
    ++undelivered(promise);
    return Delivery::create(vm, promise, reactions, jsUndefined(), cause ? JSValue(cause) : jsUndefined(), nullptr);
}

void ThreadReactions::countDown(JSPromise* promise, Delivery* cause)
{
    for (; !(--undelivered(promise) & ~isBeingSent) && cause; cause = causeOf(cause))
        promise = settledPromiseOf(cause);
}

void ThreadReactions::queueJobs(VM& vm, Delivery* delivery)
{
    JSPromise* promise = settledPromiseOf(delivery);
    JSPromise::triggerPromiseReactions(vm, promise->realm(), promise->status(), reactionsOf(delivery), promise->settlementValue());
    countDown(promise, causeOf(delivery));
}

void ThreadReactions::queueEarlierReactions(VM& vm, JSPromise* promise)
{
    WTF::loadLoadFence();
    // The settler runs no script until it is done, but it can need a collection or a lock.
    if ((undelivered(promise).load() & isBeingSent) && !ThreadLocks::holdsAny()) {
        BlockingScope::run(WhileBlocked::Collect, [&] {
            while (undelivered(promise).load() & isBeingSent)
                Thread::yield();
        });
    }
    if (undelivered(promise).load())
        return ThreadScheduler::takeDeliveries(vm, promise);
    CellLocker locker { promise };
    promise->setFlags(promise->flags() & ~JSPromise::mayHaveUndeliveredReactionsFlag);
}

void ThreadReactions::send(VM& vm, Registrant registrant, JSPromise* promise, JSPromiseReaction* reactions, Delivery* cause)
{
    if (!reactions)
        return;
    if (registrant == whoeverSettles)
        return JSPromise::triggerPromiseReactions(vm, promise->realm(), promise->status(), reactions, promise->settlementValue());
    Delivery* delivery = createDelivery(vm, promise, reactions, cause);
    if (!vm.group()->scheduler().pool().tryDeliver(vm, registrant, delivery))
        queueJobs(vm, delivery);
}

// The loader has rules of its own for which thread goes on with a module.
static bool isStepOfLoader(InternalMicrotask task)
{
#if ENABLE(AOT)
    if (task == InternalMicrotask::CompiledModuleBodyResume)
        return false;
#endif
    return task == InternalMicrotask::PromiseFulfillWithoutHandlerJob || (task >= InternalMicrotask::AsyncModuleExecutionDone && task <= InternalMicrotask::ImportModuleSource);
}

bool ThreadReactions::trySettleForOthers(VM& vm, JSPromise* promise, Status status, JSValue value, CellLocker& locker)
{
    Registrant current = registrantIfEnlisted(vm);
    if (promise->registrant() == current)
        return false;
    Registrant registrant = promise->registrant() & ~flags;
    JSPromiseReaction* newest = promise->reactionHead(vm);
    JSGlobalObject* realm = promise->realm();
    ThreadCarrier& carrier = ThreadCarrier::of(vm);
    Delivery* cause = carrier.currentStepOfReactions;
    if (cause)
        ++undelivered(settledPromiseOf(cause));
    undelivered(promise).store(isBeingSent + 1, std::memory_order_relaxed);
    promise->setSlot(vm, value);
    promise->setPackedCell(vm, promise->flags() | static_cast<uint16_t>(status) | JSPromise::mayHaveUndeliveredReactionsFlag, nullptr);
    if (status == Status::Rejected && !promise->isHandled())
        realm->globalObjectMethodTable()->promiseRejectionTracker(realm, promise, JSPromiseRejectionOperation::Reject);
    locker.unlockEarly();

    // Each marker still tells of those behind it afterwards.
    JSPromiseReaction* oldest = nullptr;
    while (JSPromiseReaction* reaction = newest) {
        newest = reaction->next();
        reaction->setNext(vm, std::exchange(oldest, reaction));
        if (reaction->internalMicrotask() == taskOfMarker) {
            auto* marker = uncheckedDowncast<JSSlimPromiseReaction>(reaction);
            marker->setHandlerOrContext(vm, jsNumber(std::exchange(registrant, static_cast<Registrant>(marker->handlerOrContext().asNumber()))));
        }
    }

    // Either thread may be blocked by the time of a job, so steps are taken here. They settle further promises, which only add to this list.
    Delivery*& lastStep = carrier.lastStepOfReactions;
    Delivery* lastStepOfOthers = lastStep;
    Delivery* firstStep = nullptr;
    bool mayTakeSteps = !ThreadLocks::holdsAny() && !vm.exceptionForInspection();
    JSPromiseReaction* run = nullptr;
    Registrant takerOfRun = unknown;
    while (JSPromiseReaction* reaction = oldest) {
        oldest = reaction->next();
        if (reaction->internalMicrotask() == taskOfMarker) {
            registrant = static_cast<Registrant>(uncheckedDowncast<JSSlimPromiseReaction>(reaction)->handlerOrContext().asNumber());
            continue;
        }
        Registrant taker = registrant == current || isStepOfLoader(reaction->internalMicrotask()) ? whoeverSettles : registrant;
        if (taker != whoeverSettles && mayTakeSteps && Step::of(reaction, status, value).callsNoScript(realm)) {
            Delivery* step = createDelivery(vm, promise, reaction, cause);
            if (Delivery* before = std::exchange(lastStep, step))
                before->setNext(vm, step);
            else
                firstStep = step;
            continue;
        }
        if (taker != takerOfRun)
            send(vm, std::exchange(takerOfRun, taker), promise, std::exchange(run, nullptr), cause);
        reaction->setNext(vm, std::exchange(run, reaction));
    }
    send(vm, takerOfRun, promise, run, cause);
    if (lastStep == lastStepOfOthers)
        undelivered(promise) &= ~isBeingSent;
    countDown(promise, cause);

    if (!firstStep)
        return true;
    for (Delivery* step = firstStep; step; step = uncheckedDowncast<Delivery>(step->next())) {
        JSPromise* settled = settledPromiseOf(step);
        carrier.currentStepOfReactions = step;
        Step::of(reactionsOf(step), settled->status(), settled->settlementValue()).take(vm, settled->realm());
    }
    carrier.currentStepOfReactions = lastStep = nullptr;
    for (Delivery* step = firstStep; step; step = uncheckedDowncast<Delivery>(step->next())) {
        undelivered(settledPromiseOf(step)) &= ~isBeingSent;
        countDown(settledPromiseOf(step), causeOf(step));
    }
    return true;
}

static bool tryAdopt(VM& vm, JSPromise* promise, JSPromise* resolution)
{
    if (promise == resolution || !resolution->isThenFastAndNonObservable() || !promiseSpeciesWatchpointIsValid(vm, resolution))
        return false;
    JSGlobalObject* realm = resolution->realm();
    CellLocker locker { resolution };
    if (resolution->status() == Status::Pending) {
        resolution->performPromiseThenWithInternalMicrotask(vm, InternalMicrotask::PromiseResolveWithoutHandlerJob, promise, jsUndefined());
        return true;
    }
    if (resolution->status() == Status::Rejected && !resolution->isHandled())
        realm->globalObjectMethodTable()->promiseRejectionTracker(realm, resolution, JSPromiseRejectionOperation::Handle);
    resolution->markAsHandled();
    locker.unlockEarly();
    Step step { InternalMicrotask::PromiseResolveWithoutHandlerJob, resolution->status(), promise, resolution->settlementValue(), jsUndefined() };
    if (!step.callsNoScript(realm))
        return false;
    step.take(vm, realm);
    return true;
}

bool ThreadReactions::tryAdoptAtOnce(VM& vm, JSPromise* promise, JSPromise* resolution)
{
    if (!vm.group()->hasThreads() || ThreadLocks::holdsAny() || vm.exceptionForInspection())
        return false;
    // Whoever has made it may be about to await it.
    bool isOfOtherThread = (promise->isPreciseAllocation() ? &promise->preciseAllocation().weakSet() : &promise->markedBlock().weakSet())->heap() != &vm.heap;
    if (promise->hasReaction()) {
        CellLocker locker { promise };
        isOfOtherThread = promise->registrant() != registrantIfEnlisted(vm);
    }
    return isOfOtherThread && tryAdopt(vm, promise, resolution);
}

// By way of steps only. If it does not, whoever adds a reaction on that way wakes this thread.
bool ThreadReactions::leadsToOtherThread(VM& vm, JSPromise* first, const QueuedAdopters& adopters, HashMap<JSPromise*, bool>& known)
{
    MarkedArgumentBuffer reached;
    Vector<size_t, 8> reachedFrom;
    size_t current = notFound;
    bool leads = false;
    auto reach = [&](JSPromise* promise) {
        auto result = known.add(promise, false);
        leads |= result.iterator->value;
        if (!result.isNewEntry)
            return;
        reached.appendWithCrashOnOverflow(promise);
        reachedFrom.append(current);
    };
    reach(first);
    for (size_t i = 0; i < reached.size() && !leads; ++i) {
        current = i;
        auto* promise = uncheckedDowncast<JSPromise>(reached.at(i));
        JSGlobalObject* realm = promise->realm();
        CellLocker locker { promise };
        if (promise->status() != Status::Pending)
            continue;
        if (!promise->hasReaction()) {
            // Compiled code adds the first one without a look at the word. With two handlers it is not inline, which an unhandled promise cannot have.
            uint16_t flagToClear = ~promise->flags() & JSPromise::isHandledFlag;
            promise->performPromiseThen(vm, realm, realm->functionPrototype(), realm->functionPrototype(), JSPromise::create(vm, realm->promiseStructure()));
            promise->setFlags(promise->flags() & ~flagToClear);
        }
        leads |= (promise->registrant() & ~isWatched) != registrantIfEnlisted(vm);
        promise->registrant() |= isWatched;
        if (auto found = adopters.find(promise); found != adopters.end())
            std::ranges::for_each(found->value, reach);
        for (JSPromiseReaction* reaction = promise->reactionHead(vm); reaction; reaction = reaction->next()) {
            for (Status status : { Status::Fulfilled, Status::Rejected }) {
                if (Step step = Step::of(reaction, status, jsUndefined()); step.callsNoScript(realm))
                    reach(step.promiseToSettle());
            }
        }
    }
    if (!leads)
        return false;
    for (size_t i = 0; i < reached.size(); ++i)
        known.remove(uncheckedDowncast<JSPromise>(reached.at(i)));
    for (; current != notFound; current = reachedFrom[current])
        known.add(uncheckedDowncast<JSPromise>(reached.at(current)), true);
    return true;
}

bool ThreadReactions::mayHaveQueuedSteps(VM& vm)
{
    if (!vm.entryScope || ThreadLocks::holdsAny() || vm.exceptionForInspection())
        return false;
    constexpr size_t mostJobsToLookAt = 1024;
    MicrotaskQueue& queue = vm.defaultMicrotaskQueue();
    return queue.size() > mostJobsToLookAt || !queue.allOf([](const QueuedTask& job) {
        InternalMicrotask task = job.job();
        return task != InternalMicrotask::PromiseResolveThenableJobFast && task != InternalMicrotask::PromiseResolveWithoutHandlerJob
            && task != InternalMicrotask::PromiseRaceResolveJob && !promiseReactionPacksGlobalContextAndIndex(task);
    });
}

bool ThreadReactions::takeQueuedSteps(VM& vm)
{
    MicrotaskQueue& queue = vm.defaultMicrotaskQueue();
    QueuedAdopters adopters;
    queue.allOf([&](const QueuedTask& job) {
        if (Step step = Step::of(job); step.adopts())
            adopters.add(uncheckedDowncast<JSPromise>(step.target), Vector<JSPromise*, 1> { }).iterator->value.append(step.promiseToSettle());
        return true;
    });
    HashMap<JSPromise*, bool> known;
    MarkedArgumentBuffer valuesOfJobs;
    Vector<QueuedTask> otherJobs;
    bool didTake = false;
    while (!queue.isEmpty()) {
        QueuedTask job = queue.takeFirst();
        valuesOfJobs.appendWithCrashOnOverflow(job.dispatcher());
        for (JSValue value : job.arguments())
            valuesOfJobs.appendWithCrashOnOverflow(value ? value : jsUndefined());
        Step step = Step::of(job);
        bool takes = (step.adopts() || step.callsNoScript(job.globalObject())) && leadsToOtherThread(vm, step.promiseToSettle(), adopters, known);
        if (takes && step.adopts())
            takes = tryAdopt(vm, step.promiseToSettle(), uncheckedDowncast<JSPromise>(step.target));
        else if (takes)
            step.take(vm, job.globalObject());
        didTake |= takes;
        if (!takes)
            otherJobs.append(WTF::move(job));
    }
    for (QueuedTask& job : otherJobs)
        queue.enqueue(WTF::move(job));
    return didTake;
}

void ThreadCarrierPool::wakeHoldersOfSteps()
{
    for (ThreadCarrier* carrier : carriers()) {
        if (carrier->m_numberOfHoldersOfSteps.load())
            carrier->request(ThreadCarrier::WakeHoldersOfSteps);
    }
}

// Getting them to a thread.

Registrant ThreadCarrier::enlistCurrentThread()
{
    JSThread* thread = m_member->thread;
    ThreadMailbox& mailbox = thread->ensureMailbox();
    constexpr Registrant firstOfNextCarrier = 1ull << ThreadReactions::bitsOfSerialNumber;
    Locker locker { m_registrantsLock };
    do
        mailbox.registrant = m_index * firstOfNextCarrier + ++m_lastRegistrant % firstOfNextCarrier;
    while (!m_registrants.add(mailbox.registrant, thread).isNewEntry);
    return mailbox.registrant;
}

void ThreadCarrier::delist(ThreadMailbox& mailbox)
{
    if (!mailbox.registrant)
        return;
    Locker locker { m_registrantsLock };
    m_registrants.remove(mailbox.registrant);
}

bool ThreadCarrierPool::tryDeliver(VM& vm, Registrant registrant, JSCell* delivery)
{
    if (registrant == ThreadReactions::root) {
        m_scheduler.deliverToRoot(delivery);
        return true;
    }
    ThreadCarrier& carrier = *carriers()[registrant >> ThreadReactions::bitsOfSerialNumber];
    Locker locker { carrier.m_registrantsLock };
    JSThread* thread = carrier.m_registrants.get(registrant);
    if (!thread)
        return false;
    Ref mailbox = *thread->mailbox();
    locker.unlockEarly();
    bool isDelivered = mailbox->tryDeliver(vm, *carrier.m_vm, delivery);
    vm.writeBarrier(thread);
    return isDelivered;
}

// A promise in the list stands for the answer that none does.
static bool doesOneStemFrom(JSPromise* promise, Deque<JSCell*>& deliveries)
{
    for (JSCell* cell : deliveries) {
        if (cell == promise)
            return false;
        for (auto* delivery = dynamicDowncast<Delivery>(cell); delivery; delivery = causeOf(delivery)) {
            if (settledPromiseOf(delivery) == promise)
                return true;
        }
    }
    constexpr size_t mostAnswers = 8;
    if (deliveries.size() > mostAnswers && !(*std::next(deliveries.begin(), mostAnswers))->inherits<JSPromise>())
        deliveries.prepend(promise);
    return false;
}

static void queueAllJobs(VM& vm, Lock& lock, Deque<JSCell*>& deliveries, JSPromise* ifOneStemsFrom)
{
    Locker locker { lock };
    // Otherwise results that keep coming would keep the thread in its microtask queue.
    if (ifOneStemsFrom && !doesOneStemFrom(ifOneStemsFrom, deliveries))
        return;
    while (!deliveries.isEmpty()) {
        auto* delivery = dynamicDowncast<Delivery>(deliveries.takeFirst());
        if (!delivery)
            continue;
        DropLockForScope dropLock { locker };
        vm.didSynchronizeWithOtherThreads();
        ThreadReactions::queueJobs(vm, delivery);
    }
}

void ThreadScheduler::deliverToRoot(JSCell* delivery)
{
    {
        Locker locker { m_deliveriesLock };
        m_deliveries.append(delivery);
        if (m_deliveries.size() > 1)
            return;
    }
    if (m_isRootWaitingForAllThreads.load())
        m_pool->wakeWaitersForAllThreads();
    m_client->postTask(m_group.rootVM(), [](VM& vm) {
        vm.group()->scheduler().takeDeliveriesOfRoot(vm);
    });
}

bool ThreadScheduler::hasDeliveriesForRoot()
{
    Locker locker { m_deliveriesLock };
    return !m_deliveries.isEmpty();
}

void ThreadScheduler::takeDeliveriesOfRoot(VM& vm, JSPromise* ifOneStemsFrom)
{
    queueAllJobs(vm, m_deliveriesLock, m_deliveries, ifOneStemsFrom);
}

void ThreadScheduler::takeDeliveries(VM& vm, JSPromise* ifOneStemsFrom)
{
    if (!vm.group() || !vm.group()->hasThreads())
        return;
    if (!vm.isThreadVM())
        vm.group()->scheduler().takeDeliveriesOfRoot(vm, ifOneStemsFrom);
    else if (JSThread* thread = vm.groupMember()->thread; thread && thread->mailbox()) {
        thread->mailbox()->takeDeliveries(vm, ifOneStemsFrom);
        vm.writeBarrier(thread);
    }
}

bool ThreadMailbox::tryDeliver(VM& sender, VM& receiver, JSCell* delivery)
{
    Locker locker { m_lock };
    if (m_refusesDeliveries)
        return false;
    m_deliveries.append(delivery);
    if (m_deliveries.size() > 1)
        return true;
    RefPtr waiter = std::exchange(m_waiterForDelivery, nullptr);
    if (m_ownerOfEventLoop)
        postTaskForDeliveries(locker, receiver);
    else
        didGetTask(locker, &sender);
    if (waiter)
        waiter->wake();
    return true;
}

bool ThreadMailbox::tryWakeAtNextDelivery(ThreadWaiter& waiter)
{
    Locker locker { m_lock };
    if (!m_deliveries.isEmpty())
        return false;
    m_waiterForDelivery = &waiter;
    return true;
}

void ThreadMailbox::postTaskForDeliveries(Locker<Lock>& locker, VM& vm) WTF_IGNORES_THREAD_SAFETY_ANALYSIS
{
    uint64_t owner = m_ownerOfEventLoop;
    locker.unlockEarly();
    vm.group()->scheduler().client().tryPostToOwner(vm, owner, [&vm, mailbox = Ref { *this }] {
        if (JSThread* thread = vm.groupMember()->thread; thread && thread->mailbox() == mailbox.ptr())
            return mailbox->takeDeliveries(vm);
        // A Thread and its heir are the same owner, and the other one has got the task.
        Locker locker { mailbox->m_lock };
        if (mailbox->m_deliveries.isEmpty())
            return;
        mailbox->m_ownerOfEventLoop = 0;
        mailbox->didGetTask(locker, &vm);
    });
}

void ThreadMailbox::setOwnerOfEventLoop(VM& vm, uint64_t owner)
{
    Locker locker { m_lock };
    if (std::exchange(m_ownerOfEventLoop, owner) != owner && owner && !m_deliveries.isEmpty())
        postTaskForDeliveries(locker, vm);
}

void ThreadMailbox::takeDeliveries(VM& vm, JSPromise* ifOneStemsFrom)
{
    queueAllJobs(vm, m_lock, m_deliveries, ifOneStemsFrom);
}

void ThreadCarrier::takeDeliveriesOfGuests()
{
    for (ThreadFiber* guest : m_guestsOfEventLoop)
        guest->threadOfJob->mailbox()->takeDeliveries(*m_vm);
}

// A Thread that has nothing left but to await what another may settle is dormant.

bool JSThread::isStillAwaiting()
{
    auto* promise = !m_didThrow && result() ? dynamicDowncast<JSPromise>(result().get()) : nullptr;
    // One of a subclass may not start until the joiner calls its then().
    return promise && promise->status() == Status::Pending && promise->getPrototypeDirect() == promise->realm()->promisePrototype();
}

void ThreadMailbox::becomeDormant(ThreadCarrierPool& pool)
{
    m_poolIfDormant = &pool;
    pool.didBecomeDormant();
}

void ThreadMailbox::endDormancy()
{
    if (ThreadCarrierPool* pool = std::exchange(m_poolIfDormant, nullptr))
        pool->didEndDormancy();
}

void ThreadMailbox::willBeWoken()
{
    Locker locker { m_lock };
    m_mayBecomeDormant = false;
    // Until the watcher has seen its descriptor, a dormant Thread would pass for one that nothing is going to wake.
    ThreadParker* sleeper = m_poolIfDormant ? std::exchange(m_sleeper, nullptr) : nullptr;
    endDormancy();
    if (sleeper)
        sleeper->unpark(nullptr);
}

void ThreadMailbox::setMayBecomeDormant(bool may)
{
    Locker locker { m_lock };
    m_mayBecomeDormant = may;
}

bool ThreadMailbox::waitsForReactions()
{
    Locker locker { m_lock };
    return m_poolIfDormant || !m_deliveries.isEmpty();
}

void ThreadCarrierPool::didEndDormancy()
{
    ++m_timesDormancyEnded;
    if (m_areAllDormant.load()) [[unlikely]]
        keepRootAliveAgain();
}

COLD void ThreadCarrierPool::keepRootAliveAgain()
{
    Locker locker { m_dormancyLock };
    if (!m_areAllDormant.load())
        return;
    m_scheduler.client().didWakeDormantThreads();
    m_areAllDormant.store(false);
}

// As little as a pending promise do they keep the process running.
COLD void ThreadCarrierPool::letRootEndIfAllAreDormant()
{
    assertIsHeld(m_lock);
    auto areAllDormant = [&] {
        uint64_t ended = m_timesDormancyEnded.load();
        uint64_t count = m_timesDormancyBegan.load() - ended;
        return count && count == numberOfLiveThreads() && ended == m_timesDormancyEnded.load();
    };
    if (m_areAllDormant.load() || !areAllDormant())
        return;
    {
        // Whoever wakes or starts a Thread counts that, and then looks at this.
        Locker locker { m_dormancyLock };
        m_areAllDormant.store(true);
        WTF::storeLoadFence();
        if (!areAllDormant())
            return m_areAllDormant.store(false);
        m_scheduler.client().didFinishThreads();
    }
    m_waitersForAllThreads.wake();
}

COLD bool ThreadCarrierPool::isRootInDeadlockOverReactions()
{
    assertIsHeld(m_lock);
    if (isTerminating() || numberOfDeadlockFinders.load() || m_scheduler.client().mayRequestThreadByItself() || !areOtherThreadsBlockedUnderLock(m_root, true))
        return false;
    return m_scheduler.hasDeliveriesForRoot() || std::ranges::any_of(carriers(), [](ThreadCarrier* carrier) {
        Locker locker { carrier->m_registrantsLock };
        return std::ranges::any_of(carrier->m_registrants.values(), [](JSThread* thread) { return thread->mailbox()->waitsForReactions(); });
    });
}

COLD void ThreadCarrierPool::askRootToLookForDeadlock()
{
    assertIsHeld(m_lock);
    if (!(m_root.m_inbox.load() & ThreadCarrier::isIdleBit) || !m_root.mayBeToldOfDeadlock() || !isRootInDeadlockOverReactions())
        return;
    m_root.m_isAskedToLookForDeadlock.store(true);
    m_root.request(ThreadCarrier::Interrupt);
}

COLD bool ThreadCarrier::findDeadlockOverReactions()
{
    ASSERT(isRoot());
    {
        Locker locker { m_pool.m_lock };
        if (!m_pool.isRootInDeadlockOverReactions())
            return false;
    }
    return !ThreadReactions::mayHaveQueuedSteps(*m_vm) || !ThreadReactions::takeQueuedSteps(*m_vm);
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
