/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadReactions.h"

#include "GlobalObjectMethodTable.h"
#include "JITWorklist.h"
#include "JSCInlines.h"
#include "JSPromisePrototype.h"
#include "JSPromiseReaction.h"
#include "ThreadCarrierInlines.h"
#include "TopExceptionScope.h"
#include "VMEntryScope.h"
#include <wtf/Scope.h>
#include <wtf/text/MakeString.h>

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
    Registrant previous = promise->registrant() & ~followsOthers;
    if (previous == current)
        return;
    auto* marker = JSSlimPromiseReaction::create(vm, jsUndefined(), taskOfMarker, jsNumber(previous), promise->reactionHead(vm));
    promise->setPackedCell(vm, promise->flags(), marker);
    promise->registrant() = current | followsOthers;
}

// A delivery is a cell with a settled promise and some of its reactions.
static JSPromise* promiseOf(JSCell* delivery)
{
    return uncheckedDowncast<JSPromise>(uncheckedDowncast<JSPromiseReaction>(delivery)->promise());
}

void ThreadReactions::queueJobs(VM& vm, JSCell* delivery)
{
    JSPromise* promise = promiseOf(delivery);
    JSPromise::triggerPromiseReactions(vm, promise->realm(), promise->status(), uncheckedDowncast<JSPromiseReaction>(delivery)->next(), promise->settlementValue());
    --vm.group()->untakenDeliveries;
}

void ThreadReactions::waitUntilSent(JSPromise* promise)
{
    if (!(promise->flags() & JSPromise::mayHaveUndeliveredReactionsFlag))
        return;
    WTF::loadLoadFence();
    // The settler runs no script until it is done, but it can need a collection or a lock.
    if ((settlement(promise).load() & isBeingSent) && !ThreadLocks::holdsAny()) {
        BlockingScope::run(WhileBlocked::Collect, [&] {
            while (settlement(promise).load() & isBeingSent)
                Thread::yield();
        });
    }
}

void ThreadReactions::noteSettlement(VM& vm, JSPromise* promise)
{
    settlement(promise).store(shortened(registrantIfEnlisted(vm)) << bitsOfNumber | static_cast<uint32_t>(vm.group()->lastDelivery.load()));
}

uint64_t ThreadReactions::numberOf(JSCell* delivery)
{
    return static_cast<uint64_t>(uncheckedDowncast<JSSlimPromiseReaction>(delivery)->handlerOrContext().asNumber());
}

// The first of several threads to get a promise's reactions can settle another promise before the last has got its own.
static void waitForSeveralDeliveries(VM& vm)
{
    if (Lock& lock = vm.group()->lockOfSeveralDeliveries; lock.isHeld()) [[unlikely]] {
        Locker locker { lock };
    }
}

bool ThreadDeliveries::hasOneNotAfter(uint32_t number)
{
    if (!areDue())
        return false;
    Locker locker { m_lock };
    return !m_cells.isEmpty() && static_cast<int32_t>(static_cast<uint32_t>(m_oldestNumber) - number) <= 0;
}

bool ThreadReactions::mustFollowDeliveries(VM& vm, JSPromise* promise)
{
    waitUntilSent(promise);
    Registrant current = registrantIfEnlisted(vm);
    uint64_t word = settlement(promise).load();
    // A thread goes on at once with what it has settled itself, as it would alone. One that is not enlisted has been sent nothing.
    // A realm with a job queue of its own runs its jobs when it has evaluated something, which can be before the thread takes a delivery.
    if (current && current != whoeverSettles && word >> bitsOfNumber != shortened(current) && &promise->realm()->microtaskQueue() == &vm.defaultMicrotaskQueue()) {
        waitForSeveralDeliveries(vm);
        ThreadDeliveries* deliveries = ThreadDeliveries::ofCurrentThread(vm);
        if (deliveries && deliveries->hasOneNotAfter(static_cast<uint32_t>(word)))
            return true;
    }
    if (!(word & isBeingSent) && !vm.group()->untakenDeliveries.load()) {
        CellLocker locker { promise };
        promise->setFlags(promise->flags() & ~JSPromise::mayHaveUndeliveredReactionsFlag);
    }
    return false;
}

void ThreadReactions::deliverToSelf(VM& vm, JSPromise* promise, JSPromise* holder)
{
    send(vm, registrantIfEnlisted(vm), promise, holder->reactionHead(vm));
}

JSCell* ThreadReactions::newDelivery(VM& vm, JSPromise* promise, JSPromiseReaction* reactions)
{
    ++vm.group()->untakenDeliveries;
    return JSSlimPromiseReaction::create(vm, promise, taskOfMarker, jsNumber(static_cast<double>(++vm.group()->lastDelivery)), reactions);
}

void ThreadReactions::send(VM& vm, Registrant registrant, JSPromise* promise, JSPromiseReaction* reactions)
{
    if (registrant == whoeverSettles)
        return JSPromise::triggerPromiseReactions(vm, promise->realm(), promise->status(), reactions, promise->settlementValue());
    JSCell* delivery = newDelivery(vm, promise, reactions);
    waitForSeveralDeliveries(vm);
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
    Registrant registrant = promise->registrant() & ~followsOthers;
    JSPromiseReaction* newest = promise->reactionHead(vm);
    JSGlobalObject* realm = promise->realm();
    settlement(promise).store(isBeingSent, std::memory_order_relaxed);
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

    // One delivery for each thread, or the jobs that follow from its first reactions could overtake its later ones.
    Vector<std::pair<Registrant, JSPromiseReaction*>, 4> lists;
    HashMap<Registrant, size_t> indicesAfterFirst;
    while (JSPromiseReaction* reaction = oldest) {
        oldest = reaction->next();
        if (reaction->internalMicrotask() == taskOfMarker) {
            registrant = static_cast<Registrant>(uncheckedDowncast<JSSlimPromiseReaction>(reaction)->handlerOrContext().asNumber());
            continue;
        }
        Registrant taker = registrant == current || isStepOfLoader(reaction->internalMicrotask()) ? whoeverSettles : registrant;
        size_t index = lists.isEmpty() || taker == lists[0].first ? 0 : indicesAfterFirst.add(taker, lists.size()).iterator->value;
        if (index == lists.size())
            lists.append({ taker, nullptr });
        reaction->setNext(vm, std::exchange(lists[index].second, reaction));
    }
    MarkedArgumentBuffer keepsAlive;
    for (auto& list : lists)
        keepsAlive.appendWithCrashOnOverflow(list.second);
    if (lists.size() < 2) {
        for (size_t i = 0; i < lists.size(); ++i)
            send(vm, lists[i].first, promise, uncheckedDowncast<JSPromiseReaction>(keepsAlive.at(i)));
    } else {
        // All are counted before a thread can react to the first.
        MarkedArgumentBuffer deliveries;
        for (size_t i = 0; i < lists.size(); ++i)
            deliveries.appendWithCrashOnOverflow(lists[i].first == whoeverSettles ? jsNull() : JSValue(newDelivery(vm, promise, uncheckedDowncast<JSPromiseReaction>(keepsAlive.at(i)))));
        Vector<size_t, 4> left;
        {
            Locker sending { vm.group()->lockOfSeveralDeliveries };
            for (size_t i = 0; i < lists.size(); ++i) {
                if (lists[i].first == whoeverSettles || !vm.group()->scheduler().pool().tryDeliver(vm, lists[i].first, deliveries.at(i).asCell()))
                    left.append(i);
            }
        }
        for (size_t i : left) {
            if (lists[i].first == whoeverSettles)
                send(vm, whoeverSettles, promise, uncheckedDowncast<JSPromiseReaction>(keepsAlive.at(i)));
            else
                queueJobs(vm, deliveries.at(i).asCell());
        }
    }
    noteSettlement(vm, promise);
    return true;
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
    // A terminated Thread has not refused them yet, and leaves what it was sent.
    m_member->group().untakenDeliveries -= mailbox.refuseDeliveries();
    Locker locker { m_registrantsLock };
    m_registrants.remove(mailbox.registrant);
}

COLD void ThreadCarrierPool::forEachRegistrant(const ScopedLambda<void(JSThread*, ThreadMailbox&)>& function)
{
    for (ThreadCarrier* carrier : carriers()) {
        Locker locker { carrier->m_registrantsLock };
        for (JSThread* thread : carrier->m_registrants.values())
            function(thread, *thread->mailbox());
    }
}

bool ThreadCarrierPool::tryDeliver(VM& vm, Registrant registrant, JSCell* delivery)
{
    auto ownTurn = [&]() -> ThreadTurn* {
        if (JSThread* sender = vm.groupMember()->thread)
            return &sender->ensureMailbox().deliveries().turns.ensureOwn(m_scheduler.deferredErrors());
        return vm.isThreadVM() ? nullptr : &m_scheduler.deliveriesOfRoot().turns.ensureOwn(m_scheduler.deferredErrors());
    };
    if (registrant == ThreadReactions::root) {
        m_scheduler.deliverToRoot(delivery, ownTurn());
        return true;
    }
    ThreadCarrier& carrier = *carriers()[registrant >> ThreadReactions::bitsOfSerialNumber];
    Locker locker { carrier.m_registrantsLock };
    JSThread* thread = carrier.m_registrants.get(registrant);
    if (!thread)
        return false;
    Ref mailbox = *thread->mailbox();
    locker.unlockEarly();
    bool isDelivered = mailbox->tryDeliver(vm, *carrier.m_vm, delivery, ownTurn());
    vm.writeBarrier(thread);
    return isDelivered;
}

bool ThreadDeliveries::add(JSCell* delivery, ThreadTurn* turn)
{
    uint64_t number = ThreadReactions::numberOf(delivery);
    m_oldestNumber = m_cells.isEmpty() ? number : std::min(m_oldestNumber, number);
    m_cells.append(delivery);
    bool isFirst = !areDue() && !m_areDue.exchange(true);
    // Either this or willWait() sees the other.
    if (turn && !m_isWaiting.load() && (m_parts.isEmpty() || m_parts.last().ptr() != turn)) {
        turn->addPart();
        m_parts.append(*turn);
    }
    return isFirst;
}

COLD void ThreadDeliveries::addPartForTask(ThreadTurn& turn)
{
    m_mayHavePartsOfTasks.store(true);
    if (m_isWaiting.load())
        return;
    turn.addPart();
    m_partsOfTasks.append(turn);
}

COLD void ThreadDeliveries::takePartsOfTasks()
{
    m_mayHavePartsOfTasks.store(false);
    for (auto& turn : std::exchange(m_partsOfTasks, { }))
        turns.adoptPart(WTF::move(turn));
}

void ThreadDeliveries::willWait()
{
    m_isWaiting.store(true);
    if (turns.hasParts())
        turns.endParts();
    if (!areDue() && !m_mayHavePartsOfTasks.load())
        return;
    Locker locker { m_lock };
    ThreadTurns parts = std::exchange(m_parts, { });
    parts.appendVector(std::exchange(m_partsOfTasks, { }));
    locker.unlockEarly();
    for (auto& turn : parts)
        turn->endPart();
}

void ThreadDeliveries::queueJobs(VM& vm, Locker<Lock>& locker)
{
    turns.isRootInReaction |= !m_cells.isEmpty() && !vm.isThreadVM();
    while (!m_cells.isEmpty()) {
        JSCell* delivery = m_cells.takeFirst();
        DropLockForScope dropLock { locker };
        vm.didSynchronizeWithOtherThreads();
        ThreadReactions::queueJobs(vm, delivery);
    }
    // Those of a guest run in the turn of its host.
    ThreadDeliveries* taker = ofCurrentThread(vm) ?: this;
    for (auto& turn : m_parts)
        taker->turns.adoptPart(WTF::move(turn));
    m_parts.shrink(0);
    turns.didTakeDeliveries();
}

void ThreadDeliveries::take(VM& vm)
{
    Locker locker { m_lock };
    queueJobs(vm, locker);
}

void ThreadDeliveries::run(VM& vm, bool performsCheckpoint)
{
    Locker locker { m_lock };
    queueJobs(vm, locker);
    m_areDue.store(false, std::memory_order_release);
    locker.unlockEarly();
    if (performsCheckpoint)
        vm.group()->scheduler().client().performCheckpoint(vm);
}

void ThreadScheduler::deliverToRoot(JSCell* delivery, ThreadTurn* turn)
{
    if (Locker locker { m_deliveriesLock }; !m_deliveries.add(delivery, turn))
        return;
    if (m_isRootWaitingForAllThreads.load())
        m_pool->wakeWaitersForAllThreads();
    m_client->postTask(m_group.rootVM(), [](VM& vm) {
        vm.group()->scheduler().m_deliveries.run(vm);
    });
}

ThreadDeliveries* ThreadDeliveries::ofCurrentThread(VM& vm)
{
    if (!vm.isThreadVM())
        return vm.group() && vm.group()->hasThreads() ? &vm.group()->scheduler().deliveriesOfRoot() : nullptr;
    JSThread* thread = vm.groupMember()->thread;
    return thread && thread->mailbox() ? &thread->mailbox()->deliveries() : nullptr;
}

void ThreadScheduler::takeDeliveries(VM& vm)
{
    if (ThreadDeliveries* deliveries = ThreadDeliveries::ofCurrentThread(vm))
        deliveries->take(vm);
}

bool ThreadScheduler::hasDueDeliveries(VM& vm)
{
    ThreadDeliveries* deliveries = ThreadDeliveries::ofCurrentThread(vm);
    return deliveries && deliveries->areDue();
}

bool ThreadMailbox::tryDeliver(VM& sender, VM& receiver, JSCell* delivery, ThreadTurn* turn)
{
    Locker locker { m_lock };
    if (m_refusesDeliveries)
        return false;
    if (!m_deliveries.add(delivery, turn))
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

size_t ThreadMailbox::refuseDeliveries()
{
    Locker locker { m_lock };
    m_refusesDeliveries = true;
    return m_deliveries.drop();
}

bool ThreadMailbox::tryWakeAtNextDelivery(ThreadWaiter& waiter)
{
    Locker locker { m_lock };
    if (m_deliveries.areDue())
        return false;
    m_waiterForDelivery = &waiter;
    return true;
}

void ThreadMailbox::postTaskForDeliveries(Locker<Lock>& locker, VM& vm) WTF_IGNORES_THREAD_SAFETY_ANALYSIS
{
    uint64_t owner = m_ownerOfEventLoop;
    locker.unlockEarly();
    vm.group()->scheduler().client().tryPostToOwner(vm, owner, [&vm, mailbox = Ref { *this }] {
        // Otherwise the Thread has run them after its event loop, and has ended.
        if (JSThread* thread = vm.groupMember()->thread; thread && thread->mailbox() == mailbox.ptr())
            mailbox->m_deliveries.run(vm);
    });
}

void ThreadMailbox::setOwnerOfEventLoop(VM& vm, uint64_t owner)
{
    Locker locker { m_lock };
    if (std::exchange(m_ownerOfEventLoop, owner) != owner && owner && m_deliveries.areDue())
        postTaskForDeliveries(locker, vm);
}

void ThreadCarrier::takeDeliveriesOfGuests()
{
    for (ThreadFiber* guest : m_guestsOfEventLoop)
        guest->threadOfJob->mailbox()->deliveries().run(*m_vm, false);
}

// A Thread that has nothing left but to await what another may settle is dormant.

bool JSThread::isStillAwaiting()
{
    auto* promise = !m_didThrow && result() ? dynamicDowncast<JSPromise>(result().get()) : nullptr;
    if (!promise || !mailbox() || mailbox()->m_hasStoppedAwaiting.load())
        return false;
    // One of a subclass may not start until the joiner calls its then().
    if (promise->status() == Status::Pending)
        return promise->getPrototypeDirect() == promise->realm()->promisePrototype();
    ThreadReactions::waitUntilSent(promise);
    return false;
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

bool ThreadMailbox::isDormant()
{
    Locker locker { m_lock };
    return m_poolIfDormant;
}

void ThreadMailbox::stopAwaiting()
{
    m_hasStoppedAwaiting.store(true);
    ring();
}

COLD void ThreadScheduler::endDormantThreads()
{
    VM& vm = m_group.rootVM();
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
    MarkedArgumentBuffer threads;
    m_pool->forEachRegistrant([&](JSThread* thread, ThreadMailbox& mailbox) {
        // Closing a handle would call its listeners, and a joiner would take the work for done.
        if (!mailbox.isDormant() || mailbox.unrefedWork.load() == UnrefedWork::OpenHandles || thread->hasBlockedJoiner())
            return;
        threads.appendWithCrashOnOverflow(thread);
        mailbox.stopAwaiting();
    });
    // One that has been left out can wake them, or keep their carrier.
    for (size_t i = 0; i < threads.size(); ++i) {
        Ref waiter = ThreadWaiter::createSync(vm);
        uncheckedDowncast<JSThread>(threads.at(i))->addJoiner(waiter.copyRef());
        auto result = waiter->sleep(MonotonicTime::now() + 250_ms);
        if (scope.exception() || result != ThreadWaiter::Result::Woken)
            return;
    }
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

COLD bool ThreadCarrierPool::findThatAllAreDormant()
{
    uint64_t ended = m_timesDormancyEnded.load();
    uint64_t count = m_timesDormancyBegan.load() - ended;
    return count && count == numberOfLiveThreads() && ended == m_timesDormancyEnded.load();
}

// As little as a pending promise do they keep the process running.
COLD void ThreadCarrierPool::letRootEndIfAllAreDormant()
{
    assertIsHeld(m_lock);
    if (m_areAllDormant.load() || !findThatAllAreDormant())
        return;
    {
        // Whoever wakes or starts a Thread counts that, and then looks at this.
        Locker locker { m_dormancyLock };
        m_areAllDormant.store(true);
        WTF::storeLoadFence();
        if (!findThatAllAreDormant())
            return m_areAllDormant.store(false);
        m_scheduler.client().didFinishThreads();
    }
    m_waitersForAllThreads.wake();
}

// Deadlocks over reactions. The monitor asks the root to look, less and less often while no Thread runs.

COLD uint64_t ThreadCarrierPool::findDormantThreadWithBlockedJoiner()
{
    uint64_t found = 0;
    forEachRegistrant([&](JSThread* thread, ThreadMailbox& mailbox) {
        if (thread->hasBlockedJoiner() && mailbox.isDormant())
            found = std::max(found, thread->id());
    });
    return found;
}

COLD MonotonicTime ThreadCarrierPool::askRootToLookForDeadlock(MonotonicTime now)
{
    assertIsHeld(m_lock);
    bool isRootBlocked = (m_root.m_inbox.load() & ThreadCarrier::isIdleBit) && m_root.mayBeToldOfDeadlock();
    bool hasStuckError = !!m_scheduler.deferredErrors().findThreadWithStuckError();
    if (isTerminating() || (!isRootBlocked && !hasStuckError && m_timesDormancyEnded.load() == m_timesDormancyBegan.load()))
        return MonotonicTime::infinity();
    Seconds age = m_sightingOfSameThreads.age(2 * numberOfSwitchesOfThreads() + isRootBlocked, now);
    if (!age) {
        m_ageToLookForDeadlock = isRootBlocked ? 4_ms : 50_ms;
        m_wasStuckAtLastLook.store(false);
    }
    if (age < m_ageToLookForDeadlock)
        return now + (m_ageToLookForDeadlock - age);

    if (isRootBlocked) {
        bool isOverReactions = hasStuckError || m_scheduler.deliveriesOfRoot().areDue();
        forEachRegistrant([&](JSThread*, ThreadMailbox& mailbox) {
            isOverReactions = isOverReactions || mailbox.deliveries().areDue() || mailbox.isDormant();
        });
        if (!isOverReactions)
            return MonotonicTime::infinity();
        m_isRootAskedToLookForDeadlock.store(true);
        m_root.request(ThreadCarrier::Interrupt);
    } else if (!hasStuckError && !findDormantThreadWithBlockedJoiner())
        return MonotonicTime::infinity();
    else if (!m_hasTaskToLookForDeadlock.exchange(true))
        m_scheduler.client().postTask(m_group.rootVM(), reportIfIdleRootIsInDeadlock);
    m_ageToLookForDeadlock = age + std::min(age, 1_s);
    return now + (m_ageToLookForDeadlock - age);
}

COLD bool ThreadCarrierPool::canNoThreadGoOn()
{
    // What the client has can be left by a Thread, and starts one before it stops counting.
    uint32_t switches = numberOfSwitchesOfThreads();
    return areOtherThreadsBlocked(m_root) && !numberOfDeadlockFinders.load() && !m_scheduler.client().mayWakeThreadByItself()
        && areOtherThreadsBlocked(m_root) && switches == numberOfSwitchesOfThreads() && !isTerminating();
}

static constexpr auto startOfDeadlockMessage = "Deadlock: every thread is blocked or awaiting, and a blocked thread runs no callbacks. Use "_s;

bool ThreadCarrierPool::throwIfRootIsInDeadlock(VM& vm)
{
    if (!m_isRootAskedToLookForDeadlock.exchange(false) || !m_root.mayBeToldOfDeadlock() || !canNoThreadGoOn())
        return false;
    m_scheduler.warnOfFailuresBehindDeadlock(vm);
    auto scope = DECLARE_THROW_SCOPE(vm);
    JSGlobalObject* globalObject = vm.entryScope->globalObject();
    throwException(globalObject, scope, createError(globalObject, makeString(startOfDeadlockMessage, m_root.m_current->waitsForLock ? "asyncHold() instead of hold()"_s : "asyncJoin() instead of join()"_s).impl()));
    return true;
}

COLD void ThreadCarrierPool::reportIfIdleRootIsInDeadlock(VM& vm)
{
    ThreadScheduler& scheduler = vm.group()->scheduler();
    ThreadCarrierPool& pool = scheduler.pool();
    // The next one would count as work that is left, and a look can take longer than the time between two.
    auto letMonitorAskAgain = makeScopeExit([&] {
        pool.m_hasTaskToLookForDeadlock.store(false);
    });
    // In this order, since a Thread posts to the root before it blocks.
    auto isStuck = [&] { return !vm.entryScope && pool.canNoThreadGoOn() && scheduler.client().onlyWaitsForThreads(vm); };
    if (!isStuck())
        return pool.m_wasStuckAtLastLook.store(false);
    // An idle collection could still make a FinalizationRegistry call back.
    if (!pool.m_wasStuckAtLastLook.load()) {
        bool areAllInstalled = true;
#if ENABLE(JIT)
        // A compilation keeps cells alive until it is installed.
        if (mayCompileJavaScript()) {
            using enum JITWorklist::Installation;
            auto installation = JITWorklist::ensureGlobalWorklist().waitUntilThreadsHaveInstalledAllPlans(*vm.group(), 1_s);
            if (installation == IsCompiling)
                return;
            areAllInstalled = installation == IsDone;
            // A Thread that has just installed its code may have the CodeBlock in a frame, and may go on.
            if (!isStuck())
                return;
            JITWorklist::ensureGlobalWorklist().completeAllReadyPlansForVM(vm);
        }
#endif
        unsigned collections = vm.group()->numberOfCollections();
        vm.heap.collectNow(Sync, CollectionScope::Full);
        bool hasCollected = vm.group()->numberOfCollections() != collections || !Options::useGC();
        // A Thread that has had no processor catches up by a later look. One that sleeps while it defers collections never does.
        bool isConclusive = (areAllInstalled && hasCollected) || pool.doesSleepingThreadDeferCollections();
        return pool.m_wasStuckAtLastLook.store(isConclusive && isStuck());
    }
    uint64_t joined = pool.findDormantThreadWithBlockedJoiner();
    uint64_t id = joined ?: scheduler.deferredErrors().findThreadWithStuckError().value_or(0);
    if (!id || std::exchange(pool.m_threadOfReportedDeadlock, id) == id)
        return;
    scheduler.warnOfFailuresBehindDeadlock(vm);
    scheduler.client().reportDeadlock(vm, makeString(startOfDeadlockMessage, joined ? "asyncJoin() instead of join() to wait for Thread "_s : "an asynchronous wait to let the error above be reported by Thread "_s, id));
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
