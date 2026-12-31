/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadSynchronization.h"

#include "AsyncContextSwapScope.h"
#include "ErrorSettings.h"
#include "JSCInlines.h"
#include "JSNativeStdFunction.h"
#include "JSPromise.h"
#include "JSThread.h"
#include "JSWeakMapInlines.h"
#include "ThreadCarrier.h"
#include "ThreadWait.h"
#include "TopExceptionScope.h"
#include "VMTrapsInlines.h"
#include "WeakMapImplInlines.h"

namespace JSC {

const ClassInfo JSThreadLock::s_info = { "Lock"_s, &Base::s_info, nullptr, nullptr, CREATE_METHOD_TABLE(JSThreadLock) };
const ClassInfo JSThreadCondition::s_info = { "Condition"_s, &Base::s_info, nullptr, nullptr, CREATE_METHOD_TABLE(JSThreadCondition) };
const ClassInfo JSThreadLocal::s_info = { "ThreadLocal"_s, &Base::s_info, nullptr, nullptr, CREATE_METHOD_TABLE(JSThreadLocal) };

static constexpr Seconds timeUntilThreadLockIsFair = 1_ms;

static bool releaseIsPlainStore(VM& vm)
{
    return isX86_64() && (vm.hasCompiledCode() || Options::useDFGJIT());
}

// Where the system cannot make other threads fence, every lock is born with needsFence.
static bool releaseCanMissWaiter(VM& vm)
{
    return releaseIsPlainStore(vm) && ThreadPlatform::mayFenceAllThreads();
}

// To move a cache line to another core takes as long as a hundred uses of it. So a thread that collides again and again stays away
// for longer each time, until the threads get something done between two collisions.
Seconds ThreadSynchronizationState::backOff()
{
    constexpr Seconds shortest = 50_ns;
    constexpr Seconds longest = 16_us;
    constexpr Seconds usefulRun = 1_us;
    MonotonicTime start = MonotonicTime::now();
    Seconds run = start - endOfLastBackOff;
    lastBackOff = std::clamp(run < usefulRun ? lastBackOff * 2 : lastBackOff * (usefulRun / run), shortest, longest);
    do {
        spinLoopPause(1);
        endOfLastBackOff = MonotonicTime::now();
    } while (endOfLastBackOff < start + lastBackOff);
    return endOfLastBackOff - start;
}

namespace {

// What a ThreadParker has in its words while it waits here.
struct LockSleeper {
    static LockSleeper& of(ThreadParker& parker) { return *std::bit_cast<LockSleeper*>(&parker.words); }

    uint64_t holder; // Zero for an AsyncConditionWaiter.
    JSThreadLock* lockOfCondition; // Only while it is in the queue of a Condition. The sleeper's stack keeps it alive.
    MonotonicTime since; // Zero until it has lost the lock to another thread.
};
static_assert(sizeof(LockSleeper) <= sizeof(ThreadParker::words));

struct AsyncConditionWaiter final : ThreadParker {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(AsyncConditionWaiter);

    explicit AsyncConditionWaiter(Ref<ThreadWaiter>&& waiter)
        : waiter(WTF::move(waiter))
    {
    }

    const Ref<ThreadWaiter> waiter;
};

} // anonymous namespace

ALWAYS_INLINE void ThreadParkerQueue::lock()
{
    while (m_isLocked.exchange(true, std::memory_order_acquire)) [[unlikely]] {
        for (unsigned spins = 0; m_isLocked.load(std::memory_order_relaxed); ++spins) {
            if (spins < 100)
                spinLoopPause(1);
            else
                Thread::yield();
        }
    }
}

ALWAYS_INLINE void ThreadParkerQueue::append(ThreadParker& parker)
{
    ThreadParker* head = first();
    parker.next = head ? head : &parker;
    parker.previous = head ? head->previous : &parker;
    parker.previous->next = &parker;
    parker.next->previous = &parker;
    if (!head)
        m_first.store(&parker, std::memory_order_relaxed);
}

void ThreadParkerQueue::prepend(ThreadParker& parker)
{
    append(parker);
    m_first.store(&parker, std::memory_order_relaxed);
}

ALWAYS_INLINE void ThreadParkerQueue::remove(ThreadParker& parker)
{
    if (first() == &parker)
        m_first.store(parker.next == &parker ? nullptr : parker.next, std::memory_order_relaxed);
    parker.previous->next = parker.next;
    parker.next->previous = parker.previous;
    parker.next = nullptr;
}

// Made when somebody first sleeps for the lock. The lock of the sleepers guards all of it.
class JSThreadLock::Waiters final : public JSDestructibleObject {
public:
    using Base = JSDestructibleObject;

    template<typename CellType, SubspaceAccess>
    static CompleteSubspace* subspaceFor(VM& vm) { return &vm.destructibleObjectSpace(); }

    DECLARE_INFO;
    DECLARE_VISIT_CHILDREN;
    static void destroy(JSCell* cell) { static_cast<Waiters*>(cell)->~Waiters(); }

    static Waiters* create(VM& vm, Structure* structure)
    {
        auto* waiters = new (NotNull, allocateCell<Waiters>(vm)) Waiters(vm, structure);
        waiters->finishCreation(vm);
        return waiters;
    }

    // The requests of one thread, in order. The waiter is null from when it is woken until its task has run.
    struct AsyncQueue {
        Holder thread;
        Deque<AsyncRequest> requests;
        RefPtr<ThreadWaiter> waiter;
        MonotonicTime since;
    };
    struct Async {
        WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Async);

        size_t indexOfQueue(Holder thread) const
        {
            return queues.findIf([&](auto& queue) {
                return queue.thread == thread;
            });
        }

        Vector<AsyncQueue> queues;
        Holder lastHolder { reserved };
        Holder lastGrant { nobody };
        Holder threadOfLastGrant { nobody };
        RefPtr<AsyncHolds> holdsOfLastGrant;
        Holder reservedFor { nobody };
        // Set while a hold that began before needsFence may still end without seeing it.
        std::optional<MonotonicTime> timeToFenceOthers;
    };
    std::span<AsyncQueue> asyncQueues() { return async ? async->queues.mutableSpan() : std::span<AsyncQueue> { }; }

    // The one that has waited longest is first.
    ThreadParkerQueue sleepers;
    // Until this one has the lock or sleeps again, no other sleeper is woken, and they do not count for mayHaveWaiters.
    std::atomic<ThreadParker*> waking { nullptr };
    // Until then the lock is not handed over again, and a reservation stands.
    MonotonicTime endOfHandOver;
    std::unique_ptr<Async> async;

private:
    Waiters(VM& vm, Structure* structure)
        : Base(vm, structure)
    {
    }
};

const ClassInfo JSThreadLock::Waiters::s_info = { "LockWaiters"_s, &Base::s_info, nullptr, nullptr, CREATE_METHOD_TABLE(JSThreadLock::Waiters) };

template<typename Visitor>
void JSThreadLock::Waiters::visitChildrenImpl(JSCell* cell, Visitor& visitor)
{
    auto* waiters = static_cast<Waiters*>(cell);
    Base::visitChildren(waiters, visitor);
    Locker locker { waiters->sleepers };
    for (auto& queue : waiters->asyncQueues()) {
        for (auto& request : queue.requests) {
            visitor.appendUnbarriered(request.promise);
            visitor.appendUnbarriered(request.function);
            visitor.appendUnbarriered(request.asyncContext);
            visitor.appendUnbarriered(request.notifiedBy);
        }
    }
}

DEFINE_VISIT_CHILDREN(JSThreadLock::Waiters);

JSThreadLock* JSThreadLock::create(VM& vm, Structure* structure)
{
    auto* object = new (NotNull, allocateCell<JSThreadLock>(vm)) JSThreadLock(vm, structure);
    if (releaseIsPlainStore(vm) && !ThreadPlatform::mayFenceAllThreads()) [[unlikely]]
        object->m_waitersAndFlags.store(needsFence, std::memory_order_relaxed);
    object->finishCreation(vm);
    return object;
}

Structure* JSThreadLock::createStructureOfWaiters(VM& vm, JSGlobalObject* globalObject)
{
    return Structure::create(vm, globalObject, jsNull(), TypeInfo(ObjectType, Waiters::StructureFlags), Waiters::info());
}

template<typename Visitor>
void JSThreadLock::visitChildrenImpl(JSCell* cell, Visitor& visitor)
{
    auto* lock = uncheckedDowncast<JSThreadLock>(cell);
    ASSERT_GC_OBJECT_INHERITS(lock, info());
    Base::visitChildren(lock, visitor);
    visitor.appendUnbarriered(lock->waiters());
}

DEFINE_VISIT_CHILDREN(JSThreadLock);

NEVER_INLINE auto JSThreadLock::ensureWaiters(VM& vm) -> Waiters&
{
    if (!waiters()) {
        Waiters* created = Waiters::create(vm, realm()->threadClassStructure(ThreadClass::LockWaiters));
        uintptr_t flags = m_waitersAndFlags.load() & needsFence;
        m_waitersAndFlags.compare_exchange_strong(flags, std::bit_cast<uintptr_t>(created) | flags);
        vm.writeBarrier(this, created);
    }
    return *waiters();
}

ALWAYS_INLINE void JSThreadLock::setMayHaveWaiters(bool value)
{
    m_waitersAndFlags.store((m_waitersAndFlags.load(std::memory_order_relaxed) & ~mayHaveWaiters) | (value ? mayHaveWaiters : 0), std::memory_order_release);
}

ALWAYS_INLINE bool JSThreadLock::tryAcquire(Holder holder)
{
    Holder expected = nobody;
    return m_holder.compare_exchange_strong(expected, holder);
}

bool JSThreadLock::tryAcquireEvenIfReserved(Holder thread, Holder holder)
{
    if (m_holder.load() != reserved)
        return tryAcquire(holder);
    if (waiters()->async->reservedFor != thread && MonotonicTime::now() < waiters()->endOfHandOver)
        return false;
    m_holder.store(holder);
    return true;
}

NEVER_INLINE bool JSThreadLock::tryAcquireBySpinning(VM& vm, Holder holder)
{
    constexpr Seconds longestSpin = 16_us;
    for (Seconds spun; spun < longestSpin && ThreadParker::shouldSpin(vm);) {
        spun += vm.synchronizationState().backOff();
        if (tryAcquire(holder))
            return true;
    }
    return false;
}

// By the thread that was waking, which has the lock now.
ALWAYS_INLINE void JSThreadLock::didFinishWaking()
{
    waiters()->waking.store(nullptr, std::memory_order_relaxed);
    if (waiters()->sleepers.first())
        setMayHaveWaiters(true);
}

// For a thread among the sleepers. True if it has been woken or has thrown, and false once the holder is sure to see the flag.
// If the system refuses the fence, it keeps looking.
NEVER_INLINE bool JSThreadLock::watchForMissedRelease(VM& vm)
{
    auto scope = DECLARE_THROW_SCOPE(vm);
    // A store that is on its way has nearly always arrived by then.
    for (unsigned spins = 0; spins < 32 && (m_waitersAndFlags.load() & mayHaveWaiters) && ThreadParker::shouldSpin(vm); ++spins) {
        spinLoopPause(1);
        if (m_holder.load() == nobody)
            wakeWaiters(vm);
    }
    for (Seconds delay = timeUntilThreadLockIsFair;; delay = std::min(delay * 8, 500_ms)) {
        auto result = ThreadParker::current(vm).park(vm, MonotonicTime::now() + delay);
        if (scope.exception() || result == ThreadParker::Result::Woken)
            return true;
        bool seesEveryRelease = !releaseCanMissWaiter(vm) || (delay > 50_ms && ThreadPlatform::tryFenceAllThreads());
        if (Holder holder = m_holder.load(); holder == nobody || holder == reserved)
            wakeWaiters(vm);
        if (seesEveryRelease)
            return false;
    }
}

// Has the lock unless it throws, or leaves the waiting to the ThreadWait.
void JSThreadLock::acquire(VM& vm, Holder holder, bool isWaking, ThreadWait* wait)
{
    auto scope = DECLARE_THROW_SCOPE(vm);
    for (;; isWaking = true) {
        if ((isWaking && (tryAcquire(holder) || m_holder.load() == holder)) || tryAcquireBySpinning(vm, holder)) {
            if (isWaking) {
                Locker locker { waiters()->sleepers };
                didFinishWaking();
            }
            return;
        }

        Waiters& waiters = ensureWaiters(vm);
        ThreadParker& parker = ThreadParker::current(vm);
        bool watches;
        {
            Locker locker { waiters.sleepers };
            if (isWaking)
                waiters.waking.store(nullptr, std::memory_order_relaxed);
            watches = !waiters.waking.load(std::memory_order_relaxed) && !(m_waitersAndFlags.fetch_or(mayHaveWaiters) & mayHaveWaiters) && releaseCanMissWaiter(vm);
            if (tryAcquireEvenIfReserved(holderFor(vm), holder))
                return;
            // Nothing announces the end of a reservation.
            watches |= m_holder.load() == reserved;
            LockSleeper& sleeper = LockSleeper::of(parker);
            sleeper = { holder, nullptr, isWaking && sleeper.since ? sleeper.since : MonotonicTime::now() };
            if (isWaking)
                waiters.sleepers.prepend(parker);
            else
                waiters.sleepers.append(parker);
        }

        auto& fiber = static_cast<ThreadFiber&>(parker);
        fiber.waitsForLock = true;
        bool isOver = watches && watchForMissedRelease(vm);
        if (!scope.exception() && !isOver) {
            if (wait) {
                wait->cells[0] = this;
                return wait->parkAndThen(parker, goOnAcquiring);
            }
            parker.park(vm);
        }
        fiber.waitsForLock = false;
        if (scope.exception()) [[unlikely]]
            return giveUp(vm, holder);
    }
}

uintptr_t JSThreadLock::goOnAcquiring(VM& vm, ThreadWait& wait)
{
    auto scope = DECLARE_THROW_SCOPE(vm);
    auto* lock = uncheckedDowncast<JSThreadLock>(wait.cells[0]);
    static_cast<ThreadFiber&>(ThreadParker::current(vm)).waitsForLock = false;
    if (scope.exception()) [[unlikely]]
        lock->giveUp(vm, holderFor(vm));
    else
        lock->acquire(vm, holderFor(vm), true, &wait);
    if (!scope.exception() && !wait.continuation)
        vm.synchronizationState().innermostHold->lock = lock;
    return std::bit_cast<uintptr_t>(scope.exception());
}

// Passes on the lock or the wake-up, if this thread was given either.
NEVER_INLINE void JSThreadLock::giveUp(VM& vm, Holder holder)
{
    Waiters& waiters = *this->waiters();
    ThreadParker& parker = ThreadParker::current(vm);
    bool wasUnparked;
    {
        Locker locker { waiters.sleepers };
        wasUnparked = !parker.next;
        if (!wasUnparked)
            waiters.sleepers.remove(parker);
        else if (waiters.waking.load() == &parker)
            waiters.waking.store(nullptr);
    }
    if (wasUnparked)
        parker.consumeUnpark(vm);
    if (!wakeWaiters(vm, holder))
        wakeWaiters(vm);
}

// False if somebody else has the lock, or nobody: Condition.prototype.asyncWait can have ended the hold.
ALWAYS_INLINE bool JSThreadLock::release(VM& vm, Holder holder)
{
    if (m_waitersAndFlags.load(std::memory_order_relaxed) & mayHaveWaiters)
        return wakeWaiters(vm, holder);
    if (!m_holder.compare_exchange_strong(holder, nobody))
        return false;
    if (m_waitersAndFlags.load() & mayHaveWaiters)
        wakeWaiters(vm);
    return true;
}

void JSThreadLock::didReleaseWithoutFence(VM& vm)
{
    if (m_waitersAndFlags.load() & needsFence) [[unlikely]]
        WTF::storeLoadFence();
    if (m_waitersAndFlags.load() & mayHaveWaiters)
        wakeWaiters(vm);
}

// Compiled code lets go without asking who has the lock.
static void didLoseLockInsideOfHold(VM& vm, JSThreadLock* lock)
{
    for (CompiledHold* hold = vm.synchronizationState().innermostHold; hold; hold = hold->previous) {
        if (hold->lock == lock)
            hold->lock = nullptr;
    }
}

void JSThreadLock::endCompiledHoldsBelow(VM& vm, const void* frame)
{
    for (CompiledHold*& hold = vm.synchronizationState().innermostHold; hold && hold < frame; hold = hold->previous) {
        if (hold->lock)
            hold->lock->release(vm, holderFor(vm));
        vm.didReachSynchronizationPoint();
    }
}

// From that holder, who may be nobody, to a waiter that has been losing for too long or else to nobody.
ALWAYS_INLINE bool JSThreadLock::passOn(Holder holder)
{
    Waiters& waiters = *this->waiters();
    ThreadParker* waking = waiters.waking.load(std::memory_order_relaxed);
    Holder next = nobody;
    Holder reservedFor = nobody;
    MonotonicTime oldest = MonotonicTime::infinity();
    if (ThreadParker* first = waking ? waking : waiters.sleepers.first(); first && LockSleeper::of(*first).since) {
        oldest = LockSleeper::of(*first).since;
        next = waking ? nobody : LockSleeper::of(*first).holder;
    }
    for (auto& queue : waiters.asyncQueues()) {
        if (queue.waiter && queue.since < oldest) {
            oldest = queue.since;
            next = reserved;
            reservedFor = queue.thread;
        }
    }
    MonotonicTime now;
    if (next != nobody) {
        now = MonotonicTime::now();
        if (now < waiters.endOfHandOver || now < oldest + timeUntilThreadLockIsFair)
            next = nobody;
    }

    if (holder != next && !m_holder.compare_exchange_strong(holder, next))
        return false;
    if (next != nobody)
        waiters.endOfHandOver = now + timeUntilThreadLockIsFair;
    if (next == reserved)
        waiters.async->reservedFor = reservedFor;
    return true;
}

// False if that holder does not have the lock.
NEVER_INLINE bool JSThreadLock::wakeWaiters(VM& vm, Holder toRelease)
{
    Waiters& waiters = *this->waiters();
    ThreadParker* sleeper = nullptr;
    Vector<Ref<ThreadWaiter>> asyncWaiters;
    {
        Locker locker { waiters.sleepers };
        if (toRelease != nobody && m_holder.load() != toRelease)
            return false;
        if (!passOn(toRelease) && toRelease != nobody)
            return false;
        if (!waiters.waking.load(std::memory_order_relaxed) && (sleeper = waiters.sleepers.first())) {
            waiters.sleepers.remove(*sleeper);
            waiters.waking.store(sleeper, std::memory_order_relaxed);
        }
        for (auto& queue : waiters.asyncQueues()) {
            if (queue.waiter)
                asyncWaiters.append(queue.waiter.releaseNonNull());
        }
        setMayHaveWaiters(false);
    }
    if (sleeper)
        sleeper->unpark(&vm);
    for (auto& waiter : asyncWaiters)
        waiter->wake();
    return true;
}

// An asynchronous hold counts, because what ends it is waiting for this thread's event loop.
ALWAYS_INLINE bool JSThreadLock::isHeldByCurrentThread(VM& vm)
{
    if (Holder holder = m_holder.load(); !isAsync(holder)) [[likely]]
        return holder == holderFor(vm);
    Locker locker { waiters()->sleepers };
    return m_holder.load() == waiters()->async->lastGrant && waiters()->async->threadOfLastGrant == holderFor(vm);
}

static AsyncHolds& ensureAsyncHolds(VM& vm)
{
    JSThread* thread = vm.groupMember()->thread;
    RefPtr<AsyncHolds>& holds = thread ? thread->ensureMailbox().asyncHolds : vm.groupMember()->asyncHolds;
    if (!holds)
        holds = adoptRef(*new AsyncHolds);
    return *holds;
}

bool JSThreadLock::isAnyHeldByCurrentThread(VM& vm)
{
    if (!vm.groupMember())
        return false;
    for (CompiledHold* hold = vm.synchronizationState().innermostHold; hold; hold = hold->previous) {
        if (hold->lock)
            return true;
    }
    JSThread* thread = vm.groupMember()->thread;
    if (thread && !thread->mailbox())
        return false;
    const RefPtr<AsyncHolds>& holds = thread ? thread->mailbox()->asyncHolds : vm.groupMember()->asyncHolds;
    return holds && !holds->hasOneRef();
}

void JSThreadLock::didGrant(VM& vm, Holder holder, Ref<AsyncHolds>&& holds)
{
    auto& async = *waiters()->async;
    async.lastGrant = holder;
    async.threadOfLastGrant = holderFor(vm);
    async.holdsOfLastGrant = WTF::move(holds);
}

// Also for a hold that has lost the lock in a wait.
NEVER_INLINE bool JSThreadLock::releaseAsync(VM& vm, Holder holder)
{
    bool wasHeld = release(vm, holder);
    {
        Locker locker { waiters()->sleepers };
        if (auto& async = *waiters()->async; m_holder.load() != async.lastGrant && async.lastGrant == holder)
            async.holdsOfLastGrant = nullptr;
    }
    vm.group()->scheduler().client().didEndAsyncHold(vm);
    return wasHeld;
}

void JSThreadLock::acquireAfterFailedAttempt(JSGlobalObject* globalObject, ThreadWait* wait)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    if (isHeldByCurrentThread(vm)) {
        throwException(globalObject, scope, createError(globalObject, "Lock is not recursive"_s));
        return;
    }
    checkThreadMayBlock(globalObject, "Lock.prototype.hold"_s);
    RETURN_IF_EXCEPTION(scope, void());
    RELEASE_AND_RETURN(scope, acquire(vm, holderFor(vm), false, wait));
}

void JSThreadLock::beginBuiltinHold(JSGlobalObject* globalObject)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    if (!tryAcquire(holderFor(vm))) {
        acquireAfterFailedAttempt(globalObject);
        if (scope.exception()) [[unlikely]]
            return;
    }
    vm.didSynchronizeWithOtherThreads();
    vm.didReachSynchronizationPoint();

    auto& state = vm.synchronizationState();
    auto* hold = state.unusedBuiltinHolds ? static_cast<BuiltinHold*>(std::exchange(state.unusedBuiltinHolds, state.unusedBuiltinHolds->previous)) : state.builtinHolds.add();
    *hold = { { state.innermostHold, this }, vm.topEntryFrame };
    state.innermostHold = hold;
}

void JSThreadLock::endBuiltinHold(VM& vm)
{
    auto& state = vm.synchronizationState();
    CompiledHold* hold = state.innermostHold;
    if (hold->lock && !hold->lock->release(vm, holderFor(vm)))
        hold->lock->didReleaseWithoutFence(vm);
    state.innermostHold = std::exchange(hold->previous, std::exchange(state.unusedBuiltinHolds, hold));
    vm.didReachSynchronizationPoint();
}

void JSThreadLock::endBuiltinHoldsOfTopEntry(VM& vm)
{
    if (vm.hasCompiledCode())
        return;
    for (CompiledHold*& hold = vm.synchronizationState().innermostHold; hold && static_cast<BuiltinHold*>(hold)->entryFrame == vm.topEntryFrame;)
        endBuiltinHold(vm);
}

// The record has to be on the real stack, for endCompiledHoldsBelow().
SUPPRESS_ASAN NEVER_INLINE JSValue JSThreadLock::hold(JSGlobalObject* globalObject, JSValue function, const CallData& callData)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    Holder holder = holderFor(vm);
    if (!tryAcquire(holder)) {
        acquireAfterFailedAttempt(globalObject);
        if (scope.exception()) [[unlikely]]
            return { };
    }
    scope.release();
    vm.didSynchronizeWithOtherThreads();
    vm.didReachSynchronizationPoint();
    MovableCallScope movable { vm, function, 0 };
    BuiltinHold record { { vm.synchronizationState().innermostHold, this }, nullptr };
    vm.synchronizationState().innermostHold = &record;
    JSValue result = call(globalObject, function, callData, jsUndefined(), ArgList { });
    vm.synchronizationState().innermostHold = record.previous;
    release(vm, holder);
    vm.didReachSynchronizationPoint();
    return result;
}

auto JSThreadLock::newAsyncHolder(VM& vm) -> Holder
{
    Waiters& waiters = ensureWaiters(vm);
    Locker locker { waiters.sleepers };
    if (!waiters.async) {
        waiters.async = makeUnique<Waiters::Async>();
        if (releaseCanMissWaiter(vm)) {
            m_waitersAndFlags.fetch_or(needsFence);
            waiters.async->timeToFenceOthers = MonotonicTime::now() + 1_ms;
        }
    }
    return waiters.async->lastHolder += 2;
}

static JSValue asyncContextOfLockRequest([[maybe_unused]] JSGlobalObject* globalObject)
{
#if USE(BUN_JSC_ADDITIONS)
    return globalObject->asyncContextData()->getInternalField(0);
#else
    return jsUndefined();
#endif
}

static bool isLockRequestDropped(JSGlobalObject* globalObject, JSValue asyncContext)
{
    return asyncContext.isCell() && globalObject->vm().group()->scheduler().client().dropsWorkOf(globalObject, asyncContext);
}

// Others wait behind it, so its continuation has to run even when the request has been dropped.
static Ref<ThreadWaiter> createWaiterForLockRequest(VM& vm, JSPromise* promise, Vector<JSCell*>&& cells, ThreadWaiter::Continuation&& continuation)
{
#if USE(BUN_JSC_ADDITIONS)
    AsyncContextSwapScope noAsyncContext(vm, promise->realm(), jsUndefined());
#endif
    return ThreadWaiter::createAsync(vm, promise, WTF::move(cells), WTF::move(continuation));
}

JSPromise* JSThreadLock::asyncHold(JSGlobalObject* globalObject, JSValue function)
{
    VM& vm = globalObject->vm();
    JSPromise* promise = JSPromise::create(vm, globalObject->promiseStructure());
    enqueue(vm, { newAsyncHolder(vm), promise, function, asyncContextOfLockRequest(globalObject) });
    return promise;
}

void JSThreadLock::enqueue(VM& vm, const AsyncRequest& request)
{
    Holder thread = holderFor(vm);
    bool isFirst;
    {
        Locker locker { waiters()->sleepers };
        auto& async = *waiters()->async;
        isFirst = async.indexOfQueue(thread) == notFound;
        if (isFirst)
            async.queues.append({ thread, { }, nullptr, MonotonicTime::now() });
        async.queues[async.indexOfQueue(thread)].requests.append(request);
    }
    vm.writeBarrier(waiters());
    if (isFirst)
        awaitTurn(vm, thread, request.promise);
}

void JSThreadLock::awaitTurn(VM& vm, Holder thread, JSPromise* promise)
{
    RefPtr waiter = createWaiterForLockRequest(vm, promise, { this }, [this, thread](JSGlobalObject* globalObject, JSPromise*) {
        takeTurn(globalObject, thread);
    });
    {
        Locker locker { waiters()->sleepers };
        auto& async = *waiters()->async;
        if (async.timeToFenceOthers) [[unlikely]] {
            Holder holder = m_holder.load();
            bool isOver = holder == nobody || holder & 1 || holder == holderFor(vm);
            if (!isOver && MonotonicTime::now() >= *async.timeToFenceOthers) {
                waiters()->sleepers.unlock();
                isOver = ThreadPlatform::tryFenceAllThreads();
                waiters()->sleepers.lock();
            }
            if (isOver)
                async.timeToFenceOthers = std::nullopt;
        }
        if (!async.timeToFenceOthers) {
            m_waitersAndFlags.fetch_or(mayHaveWaiters);
            // Nothing announces the end of a reservation.
            if (Holder holder = m_holder.load(); holder != nobody && holder != reserved) {
                async.queues[async.indexOfQueue(thread)].waiter = WTF::move(waiter);
                return;
            }
        }
    }
    waiter->wake();
}

void JSThreadLock::takeTurn(JSGlobalObject* globalObject, Holder thread)
{
    VM& vm = globalObject->vm();
    std::optional<AsyncRequest> granted;
    JSPromise* next = nullptr;
    AsyncHolds& holds = ensureAsyncHolds(vm);
    {
        Locker locker { waiters()->sleepers };
        auto& async = *waiters()->async;
        size_t index = async.indexOfQueue(thread);
        auto& requests = async.queues[index].requests;
        if (tryAcquireEvenIfReserved(thread, requests.first().holder)) {
            granted = requests.takeFirst();
            didGrant(vm, granted->holder, holds);
            async.queues[index].since = MonotonicTime::now();
        }
        if (requests.isEmpty())
            async.queues.removeAt(index);
        else
            next = requests.first().promise;
    }
    // The next turn may follow at once, with no poll between, while the holder waits for this carrier.
    if (!granted && ThreadCarrier::wantsPreemption(vm))
        ThreadCarrier::of(vm).yieldInNativeCode();
    if (next)
        awaitTurn(vm, thread, next);
    if (granted)
        didAcquireAsync(globalObject, *granted);
}

void JSThreadLock::didAcquireAsync(JSGlobalObject* globalObject, const AsyncRequest& request)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
    vm.didSynchronizeWithOtherThreads();
    vm.didReachSynchronizationPoint();
    Holder holder = request.holder;

    if (isLockRequestDropped(globalObject, request.asyncContext)) [[unlikely]] {
        releaseAsync(vm, holder);
        if (request.notifiedBy)
            uncheckedDowncast<JSThreadCondition>(request.notifiedBy)->notify(vm, 1);
        return;
    }

    if (request.function.isUndefined()) {
        auto* releaseFunction = JSNativeStdFunction::create(vm, globalObject, 0, "release"_s, [this, holder](JSGlobalObject* globalObject, CallFrame*) {
            auto scope = DECLARE_THROW_SCOPE(globalObject->vm());
            if (!releaseAsync(globalObject->vm(), holder))
                return throwVMError(globalObject, scope, "Lock has already been released"_s);
            globalObject->vm().didReachSynchronizationPoint();
            return encodedJSUndefined();
        }, this);
        request.promise->fulfill(vm, releaseFunction);
        return;
    }

#if USE(BUN_JSC_ADDITIONS)
    AsyncContextSwapScope asyncContextScope(vm, globalObject, request.asyncContext);
#endif
    JSValue result = call(globalObject, request.function, JSC::getCallData(request.function), jsUndefined(), ArgList { });
    if (Exception* exception = scope.exception()) {
        releaseAsync(vm, holder);
        if (scope.clearExceptionExceptTermination())
            request.promise->reject(vm, exception);
        return;
    }
    resolveOnCurrentThread(globalObject, request.promise, result, this, [this, holder] {
        releaseAsync(this->vm(), holder);
    });
    scope.assertNoExceptionExceptTermination();
}

JSThreadCondition* JSThreadCondition::create(VM& vm, Structure* structure)
{
    auto* object = new (NotNull, allocateCell<JSThreadCondition>(vm)) JSThreadCondition(vm, structure);
    object->finishCreation(vm);
    return object;
}

void JSThreadCondition::destroy(JSCell* cell)
{
    // Those of threads that were terminated. One that sleeps keeps the condition alive.
    auto& waiters = static_cast<JSThreadCondition*>(cell)->m_waiters;
    while (ThreadParker* waiter = waiters.first()) {
        waiters.remove(*waiter);
        if (!LockSleeper::of(*waiter).holder)
            delete static_cast<AsyncConditionWaiter*>(waiter);
    }
}

void JSThreadCondition::beginWait(JSGlobalObject* globalObject, VM& vm, JSThreadLock* lock, ThreadWait& wait, ThreadWait::Continuation continuation)
{
    if (JSThread::errorSettingsOfTurn(vm)) [[unlikely]]
        callRemovable<RemovableFeature::Threads, RemovedFeatureStub::Abort, ErrorSettings::endTurn>(vm);
    auto scope = DECLARE_THROW_SCOPE(vm);
    auto holder = lock->m_holder.load();
    if (!lock->isHeldByCurrentThread(vm)) [[unlikely]] {
        throwTypeError(globalObject, scope, "Condition.prototype.wait requires the lock to be held by this thread"_s);
        return;
    }
    if (!vm.isThreadVM()) {
        checkThreadMayBlock(globalObject, "Condition.prototype.wait"_s);
        RETURN_IF_EXCEPTION(scope, void());
    }
    if (!lock->waiters()) [[unlikely]]
        lock->ensureWaiters(vm);

    ThreadParker& parker = ThreadParker::current(vm);
    LockSleeper::of(parker) = { holder, lock, { } };
    {
        Locker locker { m_waiters };
        m_waiters.append(parker);
    }
    lock->release(vm, holder);
    wait.cells[0] = this;
    wait.cells[1] = lock;
    wait.words[0] = holder;
    wait.parkAndThen(parker, continuation);
}

uintptr_t JSThreadCondition::endWait(VM& vm, ThreadWait& wait)
{
    assumeThreadsEnabledIs<true>();
    auto scope = DECLARE_THROW_SCOPE(vm);
    auto* condition = uncheckedDowncast<JSThreadCondition>(wait.cells[0]);
    auto* lock = uncheckedDowncast<JSThreadLock>(wait.cells[1]);
    JSThreadLock::Holder holder = wait.words[0];
    ThreadParker& parker = *wait.parker;
    if (scope.exception()) [[unlikely]] {
        condition->giveUp(vm, lock, holder);
        if (JSThreadLock::isAsync(holder))
            lock->releaseAsync(vm, holder);
        return std::bit_cast<uintptr_t>(scope.exception());
    }

    if (bool isWaking = lock->waiters()->waking.load(std::memory_order_relaxed) == &parker; isWaking || !lock->tryAcquire(holder)) {
        auto& fiber = static_cast<ThreadFiber&>(parker);
        fiber.takesLockBack = true;
        lock->acquire(vm, holder, isWaking);
        fiber.takesLockBack = false;
        if (scope.exception()) [[unlikely]] {
            didLoseLockInsideOfHold(vm, lock);
            condition->notify(vm, 1);
            if (JSThreadLock::isAsync(holder))
                lock->releaseAsync(vm, holder);
            return std::bit_cast<uintptr_t>(scope.exception());
        }
    }
    vm.didSynchronizeWithOtherThreads();
    vm.didReachSynchronizationPoint();
    if (JSThreadLock::isAsync(holder)) [[unlikely]] {
        AsyncHolds& holds = ensureAsyncHolds(vm);
        Locker locker { lock->waiters()->sleepers };
        // Another thread can have the function that releases it.
        if (lock->m_holder.load() == holder)
            lock->didGrant(vm, holder, holds);
    }
    return 0;
}

NEVER_INLINE void JSThreadCondition::giveUp(VM& vm, JSThreadLock* lock, JSThreadLock::Holder holder)
{
    didLoseLockInsideOfHold(vm, lock);
    {
        ThreadParker& parker = ThreadParker::current(vm);
        Locker locker { m_waiters };
        if (LockSleeper::of(parker).lockOfCondition)
            return m_waiters.remove(parker);
    }
    lock->giveUp(vm, holder);
    notify(vm, 1);
}

JSPromise* JSThreadCondition::asyncWait(JSGlobalObject* globalObject, JSThreadLock* lock)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    auto holder = lock->m_holder.load();
    if (!lock->isHeldByCurrentThread(vm)) {
        throwTypeError(globalObject, scope, "Condition.prototype.asyncWait requires the lock to be held by this thread"_s);
        return nullptr;
    }

    // An asynchronous hold goes on afterwards, so whatever was going to end it still does.
    auto nextHolder = JSThreadLock::isAsync(holder) ? holder : lock->newAsyncHolder(vm);
    JSPromise* promise = JSPromise::create(vm, globalObject->promiseStructure());
    JSValue asyncContext = asyncContextOfLockRequest(globalObject);
    Vector<JSCell*> cells { this, lock };
    if (asyncContext.isCell())
        cells.append(asyncContext.asCell());
    Ref waiter = createWaiterForLockRequest(vm, promise, WTF::move(cells), [this, lock, nextHolder, asyncContext](JSGlobalObject* globalObject, JSPromise* promise) {
        if (isLockRequestDropped(globalObject, asyncContext)) [[unlikely]]
            notify(globalObject->vm(), 1);
        else
            lock->enqueue(globalObject->vm(), { nextHolder, promise, jsUndefined(), asyncContext, this });
    });
    auto* entry = new AsyncConditionWaiter(WTF::move(waiter));
    {
        Locker locker { m_waiters };
        m_waiters.append(*entry);
    }
    didLoseLockInsideOfHold(vm, lock);
    if (JSThreadLock::isAsync(holder))
        lock->releaseAsync(vm, holder);
    else
        lock->release(vm, holder);
    vm.didReachSynchronizationPoint();
    return promise;
}

unsigned JSThreadCondition::notify(VM& vm, unsigned count)
{
    vm.didReachSynchronizationPoint();
    unsigned notified = 0;
    for (bool hasMore = m_waiters.first(); hasMore && notified < count;) {
        Vector<ThreadParker*, 8> toWake;
        {
            Locker locker { m_waiters };
            while (notified + toWake.size() < count && m_waiters.first()) {
                ThreadParker& parker = *m_waiters.first();
                m_waiters.remove(parker);
                JSThreadLock* lock = std::exchange(LockSleeper::of(parker).lockOfCondition, nullptr);
                if (!lock || lock->m_holder.load() != JSThreadLock::holderFor(vm)) {
                    toWake.append(&parker);
                    continue;
                }
                // It would only wake up to wait for this thread.
                auto& waiters = *lock->waiters();
                Locker lockerOfSleepers { waiters.sleepers };
                waiters.sleepers.append(parker);
                if (!waiters.waking.load(std::memory_order_relaxed))
                    lock->setMayHaveWaiters(true);
                ++notified;
            }
            hasMore = m_waiters.first();
        }
        for (ThreadParker* parker : toWake) {
            if (LockSleeper::of(*parker).holder) {
                parker->unpark(&vm);
                ++notified;
            } else
                notified += std::unique_ptr<AsyncConditionWaiter>(static_cast<AsyncConditionWaiter*>(parker))->waiter->wake();
        }
    }
    return notified;
}

JSThreadLocal* JSThreadLocal::create(VM& vm, Structure* structure)
{
    auto* object = new (NotNull, allocateCell<JSThreadLocal>(vm)) JSThreadLocal(vm, structure);
    object->finishCreation(vm);
    return object;
}

template<typename Visitor>
void JSThreadLocal::visitChildrenImpl(JSCell* cell, Visitor& visitor)
{
    auto* local = uncheckedDowncast<JSThreadLocal>(cell);
    ASSERT_GC_OBJECT_INHERITS(local, info());
    Base::visitChildren(local, visitor);
    visitor.append(local->m_valueOfMainThread);
}

DEFINE_VISIT_CHILDREN(JSThreadLocal);

JSValue JSThreadLocal::value(VM& vm)
{
    if (auto* place = vm.groupMember()->recentThreadLocals.find(this)) [[likely]]
        return place->get();
    return valueSlow(vm);
}

void JSThreadLocal::setValue(VM& vm, JSValue value)
{
    auto& recent = vm.groupMember()->recentThreadLocals;
    if (auto* place = recent.find(this)) [[likely]]
        place->set(vm, recent.map() ? recent.map() : this, value);
    else
        setValueSlow(vm, value);
}

JSValue JSThreadLocal::valueSlow(VM& vm)
{
    RecentThreadLocals& recent = vm.groupMember()->recentThreadLocals;
    JSThread* thread = vm.groupMember()->thread;
    if (!thread) {
        recent.add(this, nullptr, m_valueOfMainThread);
        return m_valueOfMainThread.get();
    }
    JSWeakMap* map = thread->localsIfAny();
    auto* place = map ? map->findPlaceOfValue(this) : nullptr;
    if (!place)
        return jsUndefined();
    recent.add(this, map, *place);
    return place->get();
}

void JSThreadLocal::setValueSlow(VM& vm, JSValue value)
{
    RecentThreadLocals& recent = vm.groupMember()->recentThreadLocals;
    JSThread* thread = vm.groupMember()->thread;
    if (!thread) {
        m_valueOfMainThread.set(vm, this, value);
        recent.add(this, nullptr, m_valueOfMainThread);
        return;
    }
    JSWeakMap* map = thread->locals(vm);
    uint64_t version = map->version();
    map->addWithoutFence(vm, this, value, jsWeakMapHash(this));
    if (map->version() != version)
        recent.clear();
    recent.add(this, map, *map->findPlaceOfValue(this));
}

namespace LibraryLock {

struct alignas(128) State {
    bool tryTake(VM& vm)
    {
        VM* nobody = nullptr;
        return holder.compare_exchange_strong(nobody, &vm, std::memory_order_acquire, std::memory_order_relaxed);
    }

    std::atomic<VM*> holder { nullptr };
    unsigned numberOfInnerHolds { 0 };
};

// The objects of one heap have one lock, so threads that share no objects share no cache line.
static ALWAYS_INLINE State& stateOf(JSValue value)
{
    static constinit State ofNoObject;
    static constinit std::array<State, 64> ofHeaps;
    if (!value.isObject()) [[unlikely]]
        return ofNoObject;
    VMGroupMember& member = *value.asCell()->owningVM().groupMember();
    constexpr uint64_t goldenRatio = 0x9e3779b97f4a7c15;
    return ofHeaps[((std::bit_cast<uintptr_t>(&member.group()) * goldenRatio >> 58) + member.index()) % ofHeaps.size()];
}

// Nobody wakes a waiter, so that letting go is one store.
static NEVER_INLINE void lockSlow(VM& vm, State& state)
{
    if (state.holder.load(std::memory_order_relaxed) == &vm) {
        ++state.numberOfInnerHolds;
        return;
    }
    auto tryAgain = [&] { return !state.holder.load(std::memory_order_relaxed) && state.tryTake(vm); };
    for (unsigned pauses = 4; pauses <= 128; pauses *= 2) {
        spinLoopPause(pauses);
        if (tryAgain())
            return;
    }
    BlockingScope blocking;
    for (unsigned round = 0; !tryAgain(); ++round) {
        if (round < 20)
            Thread::yield();
        else
            WTF::sleep(std::min(1_ms, 1_us * round));
    }
}

void lock(VM& vm, JSValue value)
{
    vm.traps().deferTermination(VMTraps::DeferAction::DeferForAWhile);
    if (State& state = stateOf(value); !state.tryTake(vm)) [[unlikely]]
        lockSlow(vm, state);
}

void unlock(VM& vm, JSValue value)
{
    State& state = stateOf(value);
    ASSERT(state.holder == &vm);
    if (state.numberOfInnerHolds) [[unlikely]]
        --state.numberOfInnerHolds;
    else
        state.holder.store(nullptr, std::memory_order_release);
    vm.traps().undoDeferTermination(VMTraps::DeferAction::DeferForAWhile);
}

} // namespace LibraryLock

} // namespace JSC
