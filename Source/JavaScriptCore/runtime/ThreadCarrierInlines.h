/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "InternalFieldTuple.h"
#include "JSCInlines.h"
#include "JSPromise.h"
#include "JSThread.h"
#include "StackAlignment.h"
#include "ThreadCarrier.h"
#include "ThreadWait.h"
#include "VMEntryRecord.h"
#include <wtf/OSAllocator.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

#if BUSE(HARDENED_MALLOC)
#include <bmalloc/MimallocDomains.h>
#endif

namespace JSC {

// A thread is refused while the process can still allocate, and start the collector's threads.
bool tryWhileLeavingRoom(NOESCAPE const Invocable<bool()> auto& map)
{
#if BUSE(HARDENED_MALLOC)
    // Under a limit mallocHasRoomForCarriers() decides. The mapping below would make malloc fail on other threads.
    if (bmalloc::MimallocDomains::room() != std::numeric_limits<size_t>::max())
        return map();
#endif
    constexpr size_t size = 128 * MB;
    void* room = OSAllocator::tryReserveAndCommit(size);
    if (!room)
        return false;
    bool didMap = map();
    OSAllocator::releaseDecommitted(room, size, 0);
    return didMap;
}

ALWAYS_INLINE void UnstartedThreads::add(JSThread* thread, unsigned indexOfCarrier)
{
    uint32_t end = m_end;
    if (end - m_oldest == m_capacity) [[unlikely]]
        grow();
    // Whoever sees the index has to find it in the list of carriers.
    thread->m_indexOfQueue.store(indexOfCarrier, std::memory_order_release);
    thread->m_positionInQueue.store(end, std::memory_order_relaxed);
    slot(end) = thread;
    m_end = end + 1;
}

ALWAYS_INLINE void ReleasedFibers::lock()
{
    for (unsigned spins = 0; isLocked.exchange(true);) {
        while (isLocked.load(std::memory_order_relaxed))
            ++spins < 200 ? spinLoopPause(1) : Thread::yield();
    }
}

ALWAYS_INLINE void ThreadCarrier::addFiber(ThreadFiber& fiber)
{
    fiber.index = m_fibers.size();
    m_fibers.append(&fiber);
    ++m_numberOfFibers;
}

ALWAYS_INLINE void ThreadCarrier::removeFiber(ThreadFiber& fiber)
{
    ThreadFiber* last = m_fibers.takeLast();
    if (last != &fiber) {
        last->index = fiber.index;
        m_fibers[fiber.index] = last;
    }
    --m_numberOfFibers;
}

ALWAYS_INLINE void ThreadCarrier::willNeedScan(ThreadFiber& fiber)
{
    if (fiber.index < m_numberOfScannedFibers) [[unlikely]] {
        ThreadFiber& other = *m_fibers[--m_numberOfScannedFibers];
        std::swap(m_fibers[fiber.index], m_fibers[other.index]);
        std::swap(fiber.index, other.index);
    }
}

ALWAYS_INLINE void ThreadCarrier::makeReady(ThreadFiber& fiber)
{
    fiber.isParked = false;
    fiber.nextReady = nullptr;
    if (m_firstReady)
        m_lastReady->nextReady = &fiber;
    else
        m_firstReady = &fiber;
    m_lastReady = &fiber;
}

ALWAYS_INLINE void ThreadCarrier::didUnpark(ThreadFiber& fiber)
{
    ASSERT(!fiber.isWoken);
    if (fiber.isReleased && tryOffer(fiber, this)) [[unlikely]]
        return;
    fiber.isWoken = true;
    if (fiber.isParked)
        makeReady(fiber);
}

ALWAYS_INLINE void ThreadCarrier::takeNews(uintptr_t inbox)
{
    ThreadFiber* oldest = nullptr;
    for (auto* fiber = std::bit_cast<ThreadFiber*>(inbox & ~inboxBits); fiber;)
        oldest = std::exchange(fiber, std::exchange(fiber->nextInInbox, oldest));
    while (oldest) {
        ThreadFiber& fiber = *std::exchange(oldest, oldest->nextInInbox);
        fiber.isOfferedToWaker |= !(++fiber.wakesFromElsewhere % wakesBetweenOffers) || fiber.wakerHasFollowed;
        didUnpark(fiber);
    }
}

ALWAYS_INLINE void ThreadCarrier::takeInbox()
{
    if (uintptr_t inbox = m_inbox.load(); hasNews(inbox))
        takeNews(m_inbox.exchange(inbox & isInEventLoopBit));
}

// vmEntryRecord() without a call.
ALWAYS_INLINE VMEntryRecord* ThreadCarrier::recordOf(EntryFrame* frame)
{
    auto* record = std::bit_cast<VMEntryRecord*>(std::bit_cast<uintptr_t>(frame) - roundUpToMultipleOf<stackAlignmentBytes()>(sizeof(VMEntryRecord)));
    ASSERT(record == vmEntryRecord(frame));
    return record;
}

// Whether an async function or a module may have been resumed below the caller.
ALWAYS_INLINE bool ThreadCarrier::isInResumedCode() const
{
    for (EntryFrame* frame = m_vm->topEntryFrame; frame; frame = recordOf(frame)->prevTopEntryFrame()) {
        if (recordOf(frame)->m_context) [[unlikely]]
            return true;
    }
    return false;
}

ALWAYS_INLINE ModuleClaim::Record* ThreadCarrier::claimForNewThread()
{
    if (!isInResumedCode()) [[likely]] {
        if (!modules.numberOfClaims)
            return m_member->thread ? m_member->thread->moduleClaim() : nullptr;
        if (modules.isCached && !modules.resumedModule && modules.threadID == m_member->threadID) [[likely]]
            return modules.claimForNewThread;
    }
    return ModuleClaim::claimForNewThread(*m_vm);
}

ALWAYS_INLINE bool ThreadCarrier::tryStart(JSThread* thread)
{
    if (m_pool.m_hasLimitOnMemory && !m_pool.tryReserveStack()) [[unlikely]]
        return false;
    // Any other carrier has a Thread that keeps the pool active.
    ++m_numberOfStartedThreads;
    if (isRoot())
        WTF::storeLoadFence();
    if (!m_pool.m_isActive.load() || m_pool.isTerminating()) [[unlikely]] {
        --m_numberOfStartedThreads;
        if (!m_pool.tryActivate(*this, thread->realm()))
            return false;
    }
    if (m_pool.m_areAllDormant.load()) [[unlikely]]
        m_pool.keepRootAliveAgain();
    if (threadsUseJIT() && std::exchange(m_turnOfLastStart, m_vm->currentWeakRefVersion()) != m_vm->currentWeakRefVersion()) {
        if (m_pool.m_mayQueueRequests ? !m_hasSplitQueue && m_pool.m_hasHeldBackQueue : m_pool.m_hasQueue || m_unstarted.size() > m_pool.width())
            endBacklogIfAnsweringRequest();
    }
    m_unstarted.add(thread, m_index);
    // The monitor may be about to stop looking at this carrier.
    if (m_isStuck || (m_inbox.load(std::memory_order_relaxed) & isInEventLoopBit)) [[unlikely]]
        WTF::storeLoadFence();
    m_pool.ensureLookout();
    return true;
}

ALWAYS_INLINE JSThread::JSThread(VM& vm, Structure* structure, uint64_t id)
    : Base(vm, structure)
    , m_id(id)
{
}

ALWAYS_INLINE JSThread* JSThread::create(VM& vm, Structure* structure, const ArgList& functionAndArguments)
{
    size_t numberOfArguments = functionAndArguments.size() - 1;
    JSCell* list = numberOfArguments > numberOfInlineArguments ? createListOfArguments(vm, functionAndArguments) : nullptr;
    ModuleClaim::Record* claim = ThreadCarrier::of(vm).claimForNewThread();

    VMGroupMember& member = *vm.groupMember();
    auto* thread = new (NotNull, allocateCell<JSThread>(vm)) JSThread(vm, structure, member.carrier->takeThreadID());
    // The next atomic instruction waits for the stores to the cell.
    __builtin_prefetch(std::bit_cast<uint8_t*>(thread) + 1024, 1);
    __builtin_prefetch(std::bit_cast<uint8_t*>(thread) + 1088, 1);
    thread->m_values[0].setWithoutWriteBarrier(functionAndArguments.at(0));
    thread->m_values[1].setWithoutWriteBarrier(vm.isAsyncContextTrackingEnabled() ? structure->realm()->asyncContextData()->getInternalField(0) : jsUndefined());
    if (list)
        thread->m_values[2].setWithoutWriteBarrier(list);
    else {
        for (unsigned i = 0; i < numberOfArguments; ++i)
            thread->m_values[2 + i].setWithoutWriteBarrier(functionAndArguments.at(i + 1));
    }
    thread->m_numberOfArguments = std::min<size_t>(numberOfArguments, numberOfInlineArguments + 1);
    thread->m_starter.setWithoutWriteBarrier(member.thread);
    if (member.thread && !member.thread->isStarter())
        member.thread->m_joinerBits.fetch_or(JSThread::isStarterBit, std::memory_order_relaxed);
    thread->m_moduleClaim = claim;
    thread->finishCreation(vm);
    return thread;
}

ALWAYS_INLINE auto JSThread::takeValues() -> Values
{
    Values values;
    for (size_t i = 0; i < values.size(); ++i) {
        values[i] = JSValue::encode(m_values[i].get());
        m_values[i].clear();
    }
    m_isRunning.store(true, std::memory_order_release);
    return values;
}

ALWAYS_INLINE void JSThread::didReturn(VM& vm, JSValue value)
{
    result().set(vm, this, value);
    if (auto* promise = dynamicDowncast<JSPromise>(value)) [[unlikely]]
        keepPromiseForJoiner(vm, promise);
}

ALWAYS_INLINE void JSThread::didFinish(VM& vm, Ending ending)
{
    m_ending = ending == Ending::Completed && !result() ? Ending::Terminated : ending;
    mapOfLocals().clear();
    // Or a chain of threads that each start the next would stay alive. A promise can still be rejected.
    if (auto* promise = result() ? dynamicDowncast<JSPromise>(result().get()) : nullptr; !promise || promise->status() != JSPromise::Status::Pending)
        m_starter.clear();
    ThreadCarrier::of(vm).countFinishedThread();
    uintptr_t state = m_state.exchange(isFinishedBit);
    if (state & hasMailboxBit) [[unlikely]]
        closeMailbox(vm);
    if (auto* joiner = std::bit_cast<ThreadParker*>(state & ~hasMailboxBit))
        joiner->unpark(&vm);
}

ALWAYS_INLINE JSValue JSThread::join(JSGlobalObject* globalObject, VM& vm, ThreadWait& wait)
{
    auto scope = DECLARE_THROW_SCOPE(vm);
    if (!isFinished()) {
        ThreadCarrier& carrier = ThreadCarrier::of(vm);
        JSThread* joiner = vm.groupMember()->thread;
        if (!joiner || joiner == this || m_isStandIn || carrier.isInResumedCode() || ThreadCarrier::numberOfWaitsForModules.load()) [[unlikely]]
            RELEASE_AND_RETURN(scope, joinSlow(globalObject));
        m_hasJoiner.store(true, std::memory_order_release);
        joiner->setJoined(this);
        carrier.join(this, &wait);
        if (wait.continuation) {
            wait.cells[1] = globalObject;
            RELEASE_AND_RETURN(scope, { });
        }
        joiner->setJoined(nullptr);
        RETURN_IF_EXCEPTION(scope, { });
    }
    RELEASE_AND_RETURN(scope, resultOfJoin(globalObject, vm));
}

ALWAYS_INLINE JSValue JSThread::resultOfJoin(JSGlobalObject* globalObject, VM& vm)
{
    JSValue value = result().get();
    if (m_ending != Ending::Completed || m_didThrow || dynamicDowncast<JSPromise>(value)) [[unlikely]]
        return joinSlow(globalObject);
    vm.didSynchronizeWithOtherThreads();
    vm.didReachSynchronizationPoint();
    return value;
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
