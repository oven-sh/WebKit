/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadCarrier.h"

#include "AOTAsyncResumption.h"
#include "AOTBuiltinCells.h"
#include "AOTCompiledCall.h"
#include "AOTInstance.h"
#include "AOTInstanceViews.h"
#include "AOTMembersLeftOut.h"
#include "AOTModules.h"
#include "AOTOperationScope.h"
#include "AOTPropertyCaches.h"
#include "AOTRemovableFeature.h"
#include "AOTRuntimeHooks.h"
#include "AOTState.h"
#include "AOTStubEntrypoints.h"
#include "CheckpointOSRExitSideState.h"
#include "CodeBlockSetInlines.h"
#include "ErrorSettings.h"
#include "FrameTracers.h"
#include "FunctionPrototype.h"
#include "InternalFieldTuple.h"
#include "JSCInlines.h"
#include "JSThread.h"
#include "LoopHolds.h"
#include "MachineStackMarker.h"
#include "MicrotaskQueue.h"
#include "MicrotaskRealmScope.h"
#include "OwnLastIndices.h"
#include "StableSlots.h"
#include "ThreadCarrierInlines.h"
#include "ThreadMemory.h"
#include "ThreadWait.h"
#include "TopExceptionScope.h"
#include "VMEntryRecord.h"
#include "VMEntryScopeInlines.h"
#include "Watchdog.h"
#include <wtf/InlineASM.h>
#include <wtf/ParkingLot.h>
#include <wtf/RAMSize.h>
#include <wtf/Scope.h>
#include <wtf/SetForScope.h>
#include <wtf/StackPointer.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

using Job = ThreadFiber::Job;
using ParkResult = ThreadParker::Result;

static constexpr size_t stackForNestedThreads = 256 * KB;

// Threads that have not started.

ALWAYS_INLINE void UnstartedThreads::lock()
{
    for (unsigned spins = 0; m_isLocked.exchange(true, std::memory_order_acquire);) {
        while (m_isLocked.load(std::memory_order_relaxed))
            ++spins < 200 ? spinLoopPause(1) : Thread::yield();
    }
}

ALWAYS_INLINE void UnstartedThreads::trimAndUnlock(bool isOwner)
{
    uint32_t oldest = m_oldest;
    uint32_t end = m_end;
    while (oldest != end && !slot(oldest))
        ++oldest;
    m_oldest = oldest;
    if (oldest == end)
        ++m_timesEmptied;
    else if (isOwner) {
        while (!slot(end - 1))
            --end;
        m_end = end;
    }
    if (m_endOfScanned - oldest > end - oldest)
        m_endOfScanned = static_cast<int32_t>(m_endOfScanned - end) > 0 ? end : oldest;
    m_isLocked.store(false, std::memory_order_release);
}

NEVER_INLINE void UnstartedThreads::grow()
{
    uint32_t capacity = std::max(2 * m_capacity, 64u);
    RELEASE_ASSERT(capacity <= 1u << 30);
    auto* slots = static_cast<JSThread**>(fastMalloc(capacity * sizeof(JSThread*)));
    lock();
    for (uint32_t position = m_oldest; position != m_end; ++position)
        slots[position & (capacity - 1)] = slot(position);
    std::swap(m_slots, slots);
    m_capacity = capacity;
    m_isLocked.store(false, std::memory_order_release);
    fastFree(slots);
}

ALWAYS_INLINE bool UnstartedThreads::tryTake(JSThread* thread, bool isOwner)
{
    uint32_t position = thread->m_positionInQueue.load(std::memory_order_relaxed);
    lock();
    bool isThere = position - m_oldest < m_end - m_oldest && slot(position) == thread;
    if (isThere)
        slot(position) = nullptr;
    trimAndUnlock(isOwner);
    return isThere;
}

void UnstartedThreads::didMiss(JSThread* thread)
{
    // The Threads of one starter mostly have consecutive IDs.
    constexpr uint64_t mostBetween = 128;
    lock();
    if (size())
        areJoinedOldestFirst = slot(m_oldest)->id() - thread->id() <= mostBetween;
    m_isLocked.store(false, std::memory_order_release);
}

JSThread* UnstartedThreads::takeSecondOldest(uint32_t limit)
{
    JSThread* thread = nullptr;
    lock();
    for (uint32_t offset = 1, end = std::min(size(), limit + 1); !thread && offset < end; ++offset)
        thread = std::exchange(slot(m_oldest + offset), nullptr);
    trimAndUnlock(false);
    return thread;
}

void UnstartedThreads::forgetUrgentThatHaveLeft()
{
    for (; numberOfUrgent(); ++m_firstUrgent) {
        if (uint32_t position = m_positionsOfUrgent[m_firstUrgent % mostUrgent]; position - m_oldest < size() && slot(position))
            return;
    }
}

std::optional<uint32_t> UnstartedThreads::numberAheadOfUrgent()
{
    std::optional<uint32_t> result;
    if (!numberOfUrgent())
        return result;
    lock();
    forgetUrgentThatHaveLeft();
    if (numberOfUrgent())
        result = m_positionsOfUrgent[m_firstUrgent % mostUrgent] - m_oldest;
    m_isLocked.store(false, std::memory_order_release);
    return result;
}

bool UnstartedThreads::tryMarkNewestAsUrgent()
{
    if (m_positionsOfUrgent.isEmpty())
        m_positionsOfUrgent = FixedVector<uint32_t>(mostUrgent);
    lock();
    forgetUrgentThatHaveLeft();
    bool hasRoom = numberOfUrgent() < mostUrgent;
    if (hasRoom) {
        m_positionsOfUrgent[m_endOfUrgent % mostUrgent] = m_end - 1;
        ++m_endOfUrgent;
    }
    m_isLocked.store(false, std::memory_order_release);
    return hasRoom;
}

void UnstartedThreads::trimRemainders()
{
    auto clamp = [oldest = m_oldest.get(), size = size()](uint32_t position) { return oldest + std::clamp<int32_t>(position - oldest, 0, size); };
    for (auto& [next, end] : m_remainders) {
        for (next = clamp(next), end = clamp(end); next != end && !slot(next);)
            ++next;
    }
    m_remainders.removeAllMatching([](Remainder remainder) { return remainder.next == remainder.end; });
    m_hasRemainders = !m_remainders.isEmpty();
}

void UnstartedThreads::addNewestToRemainder(bool isFirst)
{
    lock();
    uint32_t position = m_end - 1;
    if (size_t index = isFirst ? notFound : m_remainders.reverseFindIf([&](Remainder remainder) { return remainder.end == position; }); index != notFound)
        ++m_remainders[index].end;
    else {
        trimRemainders();
        if (m_remainders.size() == mostUrgent)
            m_remainders.removeAt(std::ranges::min_element(m_remainders, { }, [&](Remainder remainder) { return remainder.next - m_oldest; }) - m_remainders.begin());
        m_remainders.insert(isFirst ? m_remainders.size() : 0, Remainder { position, m_end });
        m_hasNewRemainder |= isFirst;
        m_hasRemainders = true;
    }
    m_isLocked.store(false, std::memory_order_release);
}

JSThread* UnstartedThreads::takeFromRemainder(bool movesOn, bool isOnlyQueue)
{
    lock();
    trimRemainders();
    // It is the backlog now.
    if (isOnlyQueue)
        m_remainders.removeAllMatching([&](Remainder remainder) { return remainder.next == m_oldest; });
    JSThread* thread = nullptr;
    if (!m_remainders.isEmpty()) {
        if (!std::exchange(m_hasNewRemainder, false) && movesOn)
            m_remainders.insert(0, m_remainders.takeLast());
        thread = std::exchange(slot(m_remainders.last().next), nullptr);
    }
    trimAndUnlock(false);
    return thread;
}

JSThread* UnstartedThreads::takeUrgent()
{
    if (!numberOfUrgent())
        return nullptr;
    JSThread* thread = nullptr;
    lock();
    if (std::exchange(m_oldestPassedOver, m_oldest.get()) != m_oldest)
        m_timesPassedOver = 0;
    if (++m_timesPassedOver > 3 && size())
        thread = std::exchange(slot(m_oldest), nullptr);
    for (; !thread && numberOfUrgent(); ++m_firstUrgent) {
        if (uint32_t position = m_positionsOfUrgent[m_firstUrgent % mostUrgent]; position - m_oldest < m_end - m_oldest)
            thread = std::exchange(slot(position), nullptr);
    }
    trimAndUnlock(false);
    return thread;
}

JSThread* UnstartedThreads::takeNewest()
{
    JSThread* thread = nullptr;
    lock();
    for (uint32_t end = m_end; !thread && end != m_oldest; --end)
        thread = std::exchange(slot(end - 1), nullptr);
    trimAndUnlock(true);
    return thread;
}

ALWAYS_INLINE size_t UnstartedThreads::takeOldest(std::span<JSThread*> threads, bool leavesUrgent)
{
    size_t count = 0;
    lock();
    uint32_t end = m_end;
    // They would not be urgent in the thief's queue. A single one runs at once.
    if (leavesUrgent) [[unlikely]] {
        forgetUrgentThatHaveLeft();
        if (numberOfUrgent())
            end = m_oldest + std::max(m_positionsOfUrgent[m_firstUrgent % mostUrgent] - m_oldest, 1u);
        trimRemainders();
        for (Remainder remainder : m_remainders) {
            if (remainder.next != m_oldest && remainder.next - m_oldest < end - m_oldest)
                end = remainder.next;
        }
    }
    for (uint32_t position = m_oldest; position != end && count < threads.size(); ++position) {
        if (JSThread* thread = std::exchange(slot(position), nullptr))
            threads[count++] = thread;
    }
    trimAndUnlock(false);
    return count;
}

void UnstartedThreads::scan(bool all, const ScopedLambda<void(void*, void*)>& function)
{
    for (uint32_t position = all ? m_oldest.get() : m_endOfScanned; position != m_end;) {
        uint32_t count = std::min(m_end - position, m_capacity - (position & (m_capacity - 1)));
        function(&slot(position), &slot(position) + count);
        position += count;
    }
    m_endOfScanned = m_end;
}

ThreadCarrier::ThreadCarrier(ThreadCarrierPool& pool, unsigned index)
    : m_pool(pool)
    , m_index(index)
{
}

ThreadCarrier::~ThreadCarrier()
{
    for (ThreadFiber* fiber : m_fibers)
        delete fiber;
    delete m_spareFiber;
}

// Fibers and their stacks.

ALWAYS_INLINE ThreadFiber& ThreadCarrier::createFiber(Job job, JSThread* thread)
{
    ThreadFiber& fiber = m_spareFiber ? *std::exchange(m_spareFiber, nullptr) : *new ThreadFiber(*this);
    fiber.job = job;
    fiber.threadOfJob = thread;
    fiber.reluctance = 0;
    addFiber(fiber);
    return fiber;
}

ALWAYS_INLINE void ThreadCarrier::destroyFiber(ThreadFiber& fiber)
{
    ASSERT(!fiber.stack && !fiber.isWoken && fiber.wordsSetAside.isEmpty() && fiber.index >= m_numberOfScannedFibers);
    removeFiber(fiber);
    delete std::exchange(m_spareFiber, &fiber);
}

ALWAYS_INLINE void ThreadCarrier::setCurrentFiber(ThreadFiber& fiber)
{
    m_current = &fiber;
    m_member->parker = &fiber;
    willNeedScan(fiber);
}

void ThreadCarrier::attachRoot(VM& vm, VMGroupMember& member)
{
    m_vm = &vm;
    m_member = &member;
    m_hasVM = true;
    m_currentStack = &m_nativeStack;
    member.carrier = this;
    setCurrentFiber(createFiber(Job::CallFunction, nullptr));
    m_current->stack = &m_nativeStack;
}

// What one page of a page table maps. That page is only freed with all of it.
static constexpr size_t granuleOfStacks = 2 * MB;

static size_t sizeOfThreadStack()
{
    return roundUpToMultipleOf<granuleOfStacks>(Options::maxPerThreadStackUsage() + 1 * MB);
}

static constinit std::atomic<size_t> s_numberOfMappedStacks;

static bool failsForTest(size_t numberOfStacks, unsigned limit)
{
    return limit && numberOfStacks >= limit;
}

ThreadStacks::~ThreadStacks()
{
    s_numberOfMappedStacks -= stacks.size();
    ThreadPlatform::unmapStacks(mapping);
}

std::unique_ptr<ThreadStacks> ThreadStacks::tryCreate(unsigned count, bool hasGuard)
{
    size_t size = count * sizeOfThreadStack() + (count > 1 ? granuleOfStacks : 0);
    uint8_t* pages = failsForTest(s_numberOfMappedStacks, Options::jsThreadStacksUnderLimit()) ? nullptr : ThreadPlatform::tryMapStacks(size).data();
    if (!pages)
        return nullptr;
    s_numberOfMappedStacks += count;
    auto result = makeUnique<ThreadStacks>();
    result->mapping = { pages, size };
    result->stacks = FixedVector<ThreadStack>(count);
    // A guard takes one of vm.max_map_count, or else a page of a page table.
    if (count > 1)
        pages = std::bit_cast<uint8_t*>(roundUpToMultipleOf<granuleOfStacks>(std::bit_cast<uintptr_t>(pages)));
    else if (hasGuard && !ThreadPlatform::tryGuard(ThreadPlatform::stackIn(result->mapping)))
        return nullptr;
    for (ThreadStack& stack : result->stacks) {
        stack.setBounds(ThreadPlatform::stackIn({ pages, sizeOfThreadStack() }));
        stack.hasLastingGuard = hasGuard;
        pages += sizeOfThreadStack();
        // Or their first pages would all compete for one set of the TLB.
        stack.origin = pages - (std::bit_cast<uintptr_t>(pages) / sizeOfThreadStack() % 64) * 4 * KB;
        stack.lastStackTop = stack.origin;
        if (Options::useJSThreadInlineJoin())
            stack.limitOfNesting = stack.origin - std::min<size_t>(stackForNestedThreads, Options::maxPerThreadStackUsage() / 16);
    }
    return result;
}

bool ThreadCarrier::tryAddSharedStack()
{
    auto mapping = ThreadStacks::tryCreate(1, true);
    if (!mapping || !ThreadPlatform::tryCommit(mapping->stacks[0]))
        return false;
    mapping->stacks[0].isShared = true;
    m_sharedStacks.append(&mapping->stacks[0]);
    m_mappings.append(WTF::move(mapping));
    return true;
}

ThreadStack* ThreadCarrier::tryTakeOwnStack(bool isForNewThread)
{
    if (m_freeStacks.isEmpty()) {
        if (!ThreadPlatform::commitsStacks && failsForTest(m_mappings.size(), Options::jsThreadStacksBeforeFailure()))
            return nullptr;
        unsigned numberOfGuardedStacks = m_pool.isExtra(*this) ? 4 : 64;
        bool hasGuard = m_mappings.size() < numberOfGuardedStacks;
        auto mapping = m_pool.m_hasLimitOnMemory ? m_pool.takeReservedStack() : ThreadStacks::tryCreate(hasGuard ? 1 : 256, hasGuard);
        if (!mapping)
            return nullptr;
        for (ThreadStack& stack : mapping->stacks) {
            stack.isResident = false;
            m_freeStacks.append(&stack);
        }
        m_mappings.append(WTF::move(mapping));
    }
    if (ThreadPlatform::commitsStacks && !tryCommit(*m_freeStacks.last(), isForNewThread))
        return nullptr;
    return m_freeStacks.takeLast();
}

NEVER_INLINE ThreadStack* ThreadCarrier::tryChooseStack(const ThreadFiber& fiber, bool mayShare)
{
    if (m_numberOfLentStacks && m_freeStacks.isEmpty())
        takeBackStacks();
    for (ThreadStack* stack : m_sharedStacks) {
        if (!stack->numberOfFibers)
            return stack;
    }
    if (m_sharedStacks.size() < Options::jsThreadStacksPerCarrier() && !m_pool.m_hasLimitOnMemory && tryAddSharedStack())
        return m_sharedStacks.last();
    auto tryShare = [&]() -> ThreadStack* {
        if (m_currentStack->isShared && !m_currentStack->occupant)
            return m_currentStack;
        for (size_t tries = m_sharedStacks.size(); tries--;) {
            ThreadStack* stack = m_sharedStacks[m_nextSharedStack++ % m_sharedStacks.size()];
            if (!stack->occupant || !(stack->occupant->numberOfPins || (stack->occupant == m_current && hasNativeFrames())))
                return stack;
        }
        return nullptr;
    };
    // Microtasks and tasks have native frames below them, so they get a stack that no other fiber needs back.
    if (fiber.job != Job::CallFunction)
        return tryTakeOwnStack(false) ?: mayShare ? tryShare() : nullptr;
    return (Options::jsThreadStacksPerCarrier() ? tryShare() : nullptr) ?: tryTakeOwnStack(!fiber.wait);
}

// The heap knows a MarkedArgumentBuffer by its address, where other frames or none will be. Until it is back, its values are scanned with the fiber.
struct ThreadCarrier::BufferSetAside {
    static constexpr size_t numberOfWords = 3;

    struct Access : MarkedVectorBase {
        static void* valuesOf(const MarkedVectorBase& buffer) { return buffer.*&Access::m_buffer; }
    };

    MarkedVectorBase* buffer;
    uint64_t* values;
    size_t size;
};

NEVER_INLINE void ThreadCarrier::setBuffersAside(ThreadFiber& fiber, size_t sizeOfFrames)
{
    auto begin = std::bit_cast<uintptr_t>(fiber.stackPointer);
    m_vm->heap.markListSet().removeIf([&](MarkedVectorBase* buffer) {
        if (std::bit_cast<uintptr_t>(buffer) - begin >= sizeOfFrames)
            return false;
        auto words = std::bit_cast<std::array<uint64_t, BufferSetAside::numberOfWords>>(BufferSetAside { buffer, static_cast<uint64_t*>(BufferSetAside::Access::valuesOf(*buffer)), buffer->size() });
        fiber.wordsSetAside.append(std::span { words });
        ++fiber.numberOfBuffersSetAside;
        return true;
    });
    // In a collection that is marking, the fiber can have been scanned before the buffers were.
    if (fiber.numberOfBuffersSetAside)
        willNeedScan(fiber);
}

template<typename Function>
ALWAYS_INLINE void ThreadCarrier::forEachBufferSetAside(const ThreadFiber& fiber, const Function& function)
{
    std::span words = fiber.wordsSetAside.span().last(fiber.numberOfBuffersSetAside * BufferSetAside::numberOfWords);
    for (; !words.empty(); words = words.subspan(BufferSetAside::numberOfWords)) {
        BufferSetAside entry;
        memcpy(&entry, words.data(), sizeof(entry));
        function(entry);
    }
}

NEVER_INLINE void ThreadCarrier::takeBackBuffers(ThreadFiber& fiber)
{
    forEachBufferSetAside(fiber, [&](const BufferSetAside& entry) {
        m_vm->heap.markListSet().add(entry.buffer);
    });
    fiber.wordsSetAside.shrink(fiber.wordsSetAside.size() - std::exchange(fiber.numberOfBuffersSetAside, 0) * BufferSetAside::numberOfWords);
}

ALWAYS_INLINE void ThreadCarrier::copyFramesAway(ThreadStack& stack)
{
    ThreadFiber* fiber = std::exchange(stack.occupant, nullptr);
    if (!fiber)
        return;
    RELEASE_ASSERT(!fiber->numberOfPins);
    size_t size = fiber->sizeOfDetachedFrames ?: stack.origin - static_cast<uint8_t*>(fiber->stackPointer);
    if (size > fiber->capacityOfCopy || size < fiber->capacityOfCopy / 4) {
        fastFree(fiber->copyOfFrames);
        fiber->copyOfFrames = static_cast<uint8_t*>(fastMalloc(size));
        fiber->capacityOfCopy = size;
    }
    if (!m_vm->heap.markListSet().isEmpty()) [[unlikely]]
        setBuffersAside(*fiber, size);
    ThreadPlatform::willCopyFrames(stack, fiber->stackPointer);
    memcpy(fiber->copyOfFrames, fiber->stackPointer, size);
#if ASSERT_ENABLED
    memset(fiber->stackPointer, 0xdb, size);
#endif
    ++m_counts.copies;
    m_counts.bytesCopied += size;
}

void ThreadCarrier::detachFrames(ThreadFiber& fiber, size_t size)
{
    ThreadStack& stack = *std::exchange(fiber.stack, nullptr);
    fiber.sizeOfDetachedFrames = size;
    if (stack.occupant == &fiber)
        copyFramesAway(stack);
    --stack.numberOfFibers;
    if (!stack.isShared && !stack.numberOfFibers)
        stack.lender ? leaveBorrowedStack(&stack) : m_freeStacks.append(&stack);
}

// Of those that have had their pages for the longest.
void ThreadCarrier::releaseStacks(size_t count)
{
    Vector<std::span<uint8_t>, usualNumberOfResidentStacks / 2> ranges;
    while (count--) {
        ThreadStack& stack = *m_residentStacks.takeFirst();
        bool isPinned = stack.occupant && stack.occupant->numberOfPins;
        if (&stack == m_currentStack || (isPinned && !ThreadPlatform::commitsStacks)) {
            m_residentStacks.append(&stack);
            continue;
        }
        stack.isResident = false;
        stack.passingGuard.remove(stack);
        if (isPinned) {
            stack.lastStackTop = stack.occupant->stackPointer;
            ThreadPlatform::decommitBelow(stack, stack.lastStackTop);
            continue;
        }
        copyFramesAway(stack);
        stack.lastStackTop = stack.origin;
        ranges.constructAndAppend(stack.end - ThreadPlatform::sizeOfStackGuard, sizeOfThreadStack());
    }
    ThreadPlatform::releaseStacks(ranges.mutableSpan());
}

// Only a Thread that has started takes the pages of another. For that a carrier keeps two stacks, and the lock keeps other carriers from what it gives up.
inline bool ThreadCarrier::tryCommit(ThreadStack& stack, bool isForNewThread)
{
    if (stack.isResident)
        return true;
    {
        static Lock lock;
        Locker locker { lock };
        // As if another process were taking whatever becomes free.
        static unsigned numberOfCallsInTest;
        if (Options::jsThreadStacksBeforeFailure() && !isForNewThread && !(++numberOfCallsInTest % 8))
            return false;
        auto commit = [&] {
            return !failsForTest(m_sharedStacks.size() + m_residentStacks.size(), Options::jsThreadStacksBeforeFailure()) && ThreadPlatform::tryCommit(stack);
        };
        if (isForNewThread && !tryWhileLeavingRoom(commit))
            return false;
        for (size_t left = m_residentStacks.size(); !isForNewThread && !commit(); releaseStacks(1)) {
            if (!left--)
                return false;
        }
    }
    // The stacks of all carriers get an eighth of the memory.
    size_t limit = std::max<size_t>(ramSize() / 8 / sizeOfThreadStack() / m_pool.carriers().size(), 4);
    if (m_residentStacks.size() >= limit)
        releaseStacks(m_residentStacks.size() + 1 - limit);
    makeResident(stack);
    return true;
}

NEVER_INLINE void ThreadCarrier::makeResident(ThreadStack& stack)
{
    if (m_residentStacks.size() >= m_limitOfResidentStacks) {
        // Coming back takes a page fault. Fibers that keep doing so keep their pages until the carrier is idle.
        MonotonicTime now = MonotonicTime::now();
        if (40_us * std::exchange(m_numberOfRepeatedReturns, 0) > now - std::exchange(m_timeOfLastRelease, now))
            m_limitOfResidentStacks *= 2;
        else {
            releaseStacks(usualNumberOfResidentStacks / 2);
            m_limitOfResidentStacks = std::max(m_limitOfResidentStacks, m_residentStacks.size() + usualNumberOfResidentStacks / 4);
        }
    }
    if (!stack.hasLastingGuard)
        stack.passingGuard.install(stack);
    stack.isResident = true;
    m_residentStacks.append(&stack);
}

// A switch cannot fail, so this comes first. After true the fiber has to run next, and after false it has been dealt with.
ALWAYS_INLINE bool ThreadCarrier::tryPrepareStack(ThreadFiber& fiber)
{
    if (fiber.stack) {
        if (!ThreadPlatform::commitsStacks || tryCommit(*fiber.stack, false))
            return true;
    } else if (m_currentStack->isShared && !m_currentStack->numberOfFibers) {
        m_preparedStack = m_currentStack;
        return true;
    } else if ((m_preparedStack = tryChooseStack(fiber))) [[likely]]
        return true;
    else if (fiber.wait && m_currentStack != &m_nativeStack && !(m_current && (m_current->numberOfPins || hasNativeFrames()))) {
        // It has given up its own, and whoever has this one may be waiting for it.
        if (m_stackToReturn == m_currentStack)
            m_stackToReturn = nullptr;
        m_freeStacks.removeFirst(m_currentStack);
        m_preparedStack = m_currentStack;
        return true;
    }
    didFindNoStack(fiber);
    return false;
}

NEVER_INLINE void ThreadCarrier::didFindNoStack(ThreadFiber& fiber)
{
    m_hasJustLookedAtHost = false;
    // One that has started, or that the client has requested, has nowhere to throw an error.
    if (fiber.stack || fiber.wait || fiber.job != Job::CallFunction || fiber.threadOfJob->m_usesEventLoop || fiber.threadOfJob->m_staysOnVM) {
        m_waitingForMemory.append(&fiber);
        ++numberOfOpenWaits;
        return checkTimersBy(MonotonicTime::now() + 10_ms);
    }
    JSThread* thread = fiber.threadOfJob;
    willNeedScan(fiber);
    destroyFiber(fiber);
    thread->result().clear();
    thread->exception().clear();
    // Whoever is told of the failure can look at once.
    thread->m_ending = m_pool.isTerminating() ? JSThread::Ending::Terminated : JSThread::Ending::NeverStarted;
    m_pool.m_scheduler.threadDidFail(thread);
    thread->didFinish(*m_vm, thread->m_ending);
    m_pool.ensureLookout();
}

ALWAYS_INLINE void ThreadCarrier::giveStack(ThreadFiber& fiber)
{
    fiber.stack = m_preparedStack;
    ++fiber.stack->numberOfFibers;
    if (fiber.wait)
        return;
    fiber.stackPointer = nullptr;
    ++m_numberOfFibersWithFrames;
}

// The carrier goes on using the stack until it has found the next fiber.
ALWAYS_INLINE void ThreadCarrier::leaveStack(ThreadFiber& fiber)
{
    ThreadStack& stack = *std::exchange(fiber.stack, nullptr);
    stack.occupant = nullptr;
    --stack.numberOfFibers;
    --m_numberOfFibersWithFrames;
    if (!stack.waitingForPinnedOccupant.isEmpty()) [[unlikely]]
        retryWaitersForStack();
    if (!stack.isShared && !stack.numberOfFibers) [[unlikely]]
        stack.lender ? leaveBorrowedStack(&stack) : m_freeStacks.append(&stack);
    if (std::exchange(fiber.capacityOfCopy, 0)) {
        fastFree(std::exchange(fiber.copyOfFrames, nullptr));
        fiber.hasComeBack = false;
    }
    m_current = nullptr;
}

void ThreadCarrier::enterStack(ThreadStack& stack)
{
    ASSERT(stack.isResident || !ThreadPlatform::commitsStacks);
    if (!stack.isResident) [[unlikely]]
        makeResident(stack);
    VM& vm = *m_vm;
    m_currentStack->lastStackTop = std::exchange(vm.m_lastStackTop, stack.lastStackTop);
    m_currentStack = &stack;
    Thread& thread = *m_nativeThread;
    thread.setStack(stack.origin, stack.end);
    thread.setSavedLastStackTop(stack.lastStackTop);
    if (m_stackBoundsOfClient)
        *m_stackBoundsOfClient = thread.stack();
    if (stack.reservedZoneOfLimits != vm.m_currentSoftReservedZoneSize) [[unlikely]] {
        // VM::updateStackLimits() is only for the stack that it runs on.
        size_t size = std::min<size_t>(stack.origin - stack.end, Options::maxPerThreadStackUsage());
        stack.reservedZoneOfLimits = vm.m_currentSoftReservedZoneSize;
        stack.softLimit = stack.origin - size + std::min(size, stack.reservedZoneOfLimits);
        stack.limit = stack.origin - size + std::min<size_t>(size, Options::reservedZoneSize());
    }
    vm.m_stackPointerAtVMEntry = stack.origin;
    vm.m_stackLimit = stack.limit;
    vm.traps().setStackSoftLimit(stack.softLimit);
}

// On the native stack.
void* ThreadCarrier::putFramesInPlace(void* argument)
{
    auto& carrier = *static_cast<ThreadCarrier*>(argument);
    ThreadFiber& fiber = *carrier.m_current;
    ThreadStack& stack = *fiber.stack;
    carrier.copyFramesAway(stack);
    stack.occupant = &fiber;
    if (fiber.sizeOfDetachedFrames)
        return carrier.attachFrames(fiber);
    if (fiber.stackPointer) {
        carrier.m_numberOfRepeatedReturns += std::exchange(fiber.hasComeBack, true);
        memcpy(fiber.stackPointer, fiber.copyOfFrames, stack.origin - static_cast<uint8_t*>(fiber.stackPointer));
        if (fiber.numberOfBuffersSetAside) [[unlikely]]
            carrier.takeBackBuffers(fiber);
        return fiber.stackPointer;
    }
    return ThreadPlatform::makeFirstFrame(stack, runFibers, &carrier);
}

ALWAYS_INLINE auto ThreadCarrier::prepareToSwitchTo(ThreadFiber& fiber) -> Switch
{
    ++m_counts.switches;
    if (!fiber.stack)
        giveStack(fiber);
    if (fiber.stack != m_currentStack)
        enterStack(*fiber.stack);
    setCurrentFiber(fiber);
    if (fiber.stack->occupant == &fiber)
        return { fiber.stackPointer, nullptr };
    return { ThreadPlatform::stackPointerForDetour(m_nativeStackPointer), putFramesInPlace };
}

ALWAYS_INLINE void ThreadCarrier::switchTo(ThreadFiber& fiber, void** savedStackPointer)
{
    auto [stackPointer, function] = prepareToSwitchTo(fiber);
    ThreadPlatform::switchStacks(savedStackPointer, *fiber.stack, stackPointer, { &m_nativeStack, function, this });
}

// ConservativeRoots finds the narrow references of such a cell by their distance from its header.
static ALWAYS_INLINE bool mayBeHeaderOfCellInFrame([[maybe_unused]] uint64_t word)
{
#if ENABLE(AOT)
    return (word & 0xff00ff0000000000ull) == (static_cast<uint64_t>(AOT::frameCellState) << 56 | static_cast<uint64_t>(CompiledObjectType) << 40);
#else
    return false;
#endif
}

void ThreadCarrier::scanOtherStacks(const ScopedLambda<void(void*, void*)>& function)
{
    // What a scan has marked stays marked until the next full collection begins.
    JSC::Heap& heap = m_vm->heap;
    uint32_t version = heap.objectSpace().markingVersion();
    bool all = std::exchange(m_versionOfLastScan, version) != version || Options::verifyGC();
#if ENABLE(WEBASSEMBLY)
    all |= !!heap.boxedWasmCalleeFilter().bits();
#endif
    m_unstarted.scan(all, function);
    if (isRoot())
        return;

    // Most words of a copy are the same as in the one before.
    Vector<uint64_t> words;
    std::span<uint64_t> previous;
    auto flush = [&] {
        if (!words.isEmpty())
            function(words.begin(), words.end());
        words.shrink(0);
    };
    auto scanCopy = [&](std::span<uint64_t> copy, void* address) {
        size_t size = words.size();
        words.grow(size + copy.size());
        uint64_t* next = words.begin() + size;
        bool hasCell = false;
        for (size_t i = 0; i < copy.size(); ++i) {
            uint64_t word = copy[i];
            hasCell |= mayBeHeaderOfCellInFrame(word);
            *next = word;
            next += (i >= previous.size() || word != previous[i]) & (word - std::bit_cast<uintptr_t>(address) > copy.size_bytes()) & (word >= 64 * KB);
        }
        words.shrink(hasCell ? size : next - words.begin());
        if (hasCell)
            function(copy.data(), std::to_address(copy.end()));
        previous = copy;
        if (words.size() > 1024)
            flush();
    };
    auto scanFiber = [&](ThreadFiber* fiber) {
        if (!fiber->wordsSetAside.isEmpty())
            function(fiber->wordsSetAside.begin(), fiber->wordsSetAside.end());
        forEachBufferSetAside(*fiber, [&](const BufferSetAside& entry) {
            function(entry.values, entry.values + entry.size);
        });
        if (fiber == m_current)
            return;
        if (fiber->sizeOfDetachedFrames)
            scanCopy({ std::bit_cast<uint64_t*>(fiber->copyOfFrames), fiber->sizeOfDetachedFrames / sizeof(uint64_t) }, fiber->stackPointer);
        else if (!fiber->stack)
            words.append(std::bit_cast<uint64_t>(fiber->threadOfJob));
        else if (fiber->stack->occupant == fiber)
            function(fiber->stackPointer, fiber->stack->origin);
        else
            scanCopy({ std::bit_cast<uint64_t*>(fiber->copyOfFrames), (fiber->stack->origin - static_cast<uint8_t*>(fiber->stackPointer)) / sizeof(uint64_t) }, fiber->stackPointer);
    };
    for (ThreadFiber* fiber : m_fibers.subspan(all ? 0 : m_numberOfScannedFibers))
        scanFiber(fiber);
    for (ThreadFiber* fiber : m_released.fibers.subspan(all ? 0 : m_released.numberOfScanned))
        scanFiber(fiber);
    m_released.numberOfScanned = m_released.fibers.size();
    flush();
    m_numberOfScannedFibers = m_fibers.size();
    if (m_current)
        setCurrentFiber(*m_current);

    // The interpreter writes to a running CodeBlock without a barrier, so each collection has to be told of those again.
    auto& codeBlocks = m_codeBlocksOfScannedFibers;
    if (!all && !codeBlocks.isEmpty())
        function(codeBlocks.begin(), codeBlocks.end());
    codeBlocks.shrink(0);
    if (m_numberOfScannedFibers) {
        heap.codeBlockSet().iterateCurrentlyExecuting([&](CodeBlock* codeBlock) {
            codeBlocks.append(codeBlock);
        });
    }
}

// The state of a Thread that is kept in the VM.

NEVER_INLINE void ThreadCarrier::clearModuleMarksOfThread()
{
    for (uint8_t* mark : modules.marksOfThread)
        *mark = 0;
    modules.marksOfThread.shrink(0);
}

ALWAYS_INLINE void ThreadCarrier::setCurrentThread(JSThread* thread)
{
    if (!modules.marksOfThread.isEmpty() && thread != m_member->thread) [[unlikely]]
        clearModuleMarksOfThread();
    // Also for the same thread, which may have been on another carrier since.
    m_member->recentThreadLocals.clear();
    m_member->thread = thread;
    m_member->threadID = thread ? thread->id() : 0;
    m_vm->synchronizationState().setThreadID(m_member->threadID);
    if (thread && m_numberOfOwnLoops) [[unlikely]]
        switchToEventLoopOf(thread);
}

NEVER_INLINE void ThreadCarrier::switchToEventLoopOf(JSThread* thread)
{
    void* eventLoop = thread->m_usesEventLoop ? thread->mailbox()->eventLoop : nullptr;
    if (std::exchange(m_eventLoop, eventLoop) == eventLoop)
        return;
    m_client->switchToEventLoop(*m_vm, eventLoop);
    m_stateOfEventLoop = m_client->state(*m_vm).ofEventLoop;
}

ALWAYS_INLINE unsigned ThreadCarrier::numberOfEntriesIntoVM() const
{
    unsigned count = 0;
    for (EntryFrame* frame = m_vm->topEntryFrame; frame; frame = recordOf(frame)->prevTopEntryFrame())
        ++count;
    return count;
}

ALWAYS_INLINE bool ThreadCarrier::hasNativeFrames() const
{
    return numberOfEntriesIntoVM() != m_member->numberOfMovableCalls;
}

unsigned ThreadCarrier::numberOfOtherBusyCarriers() const
{
    return std::ranges::count_if(m_pool.carriersInUse(*this), [&](ThreadCarrier* carrier) {
        return carrier != this && !(carrier->m_inbox.load(std::memory_order_relaxed) & (isIdleBit | isInEventLoopBit));
    });
}

ALWAYS_INLINE bool ThreadCarrier::hasRegExpStatics() const
{
    RegExpGlobalData& data = *m_member->realmState->lastRegExpGlobalData;
    return data.cachedResult().m_lastRegExp || data.cachedResult().m_state != RegExpCachedResult::State::Lazy || data.multiline() || !data.substringGlobalAtomCache().isEmpty() || !m_earlierRealms.isEmpty();
}

// With the RegExp statics, all that can be there when JavaScript has called a function, and no native code is below it.
ALWAYS_INLINE bool ThreadCarrier::hasRareState() const
{
    VM& vm = *m_vm;
    if (m_isPreempting || !vm.m_defaultMicrotaskQueue->isEmpty() || vm.hasOwnLastIndices() || !m_member->keptWeakRefTargets.isEmpty()
        || !vm.m_aboutToBeNotifiedRejectedPromises.isEmpty() || vm.stringRecursionCheckFirstObject || vm.topJSPIContext || vm.watchdog() || modules.numberOfClaims
        || vm.traps().isDeferringTermination() || currentThreadDefersCollections() || !vm.m_didPopListeners.isEmpty() || vm.hasCheckpointOSRSideState()) [[unlikely]]
        return true;
#if ENABLE(AOT)
    if (auto& instances = vm.aotState().instances; !instances.isEmpty())
        return instances.size() > 1 || instances[0]->coroutines.stepInProgress || instances[0]->coroutines.resumableFrame || vm.aotState().parentOfSuperCall;
#endif
    return false;
}

namespace {

class WordsSetAside {
public:
    explicit WordsSetAside(ThreadFiber& fiber)
        : m_words(fiber.wordsSetAside)
    {
    }

    void push(std::span<const uint8_t> bytes)
    {
        size_t start = m_words.size();
        m_words.grow(start + (bytes.size() + 7) / 8);
        memcpy(m_words.begin() + start, bytes.data(), bytes.size());
    }

    void pop(std::span<uint8_t> bytes)
    {
        size_t start = m_words.size() - (bytes.size() + 7) / 8;
        memcpy(bytes.data(), m_words.begin() + start, bytes.size());
        m_words.shrink(start);
    }

    NEVER_INLINE void push(uint64_t word) { m_words.append(word); }
    uint64_t pop() { return m_words.takeLast(); }

    // In place of take() and putBack().
    void takeZeros() { push(0); }
    void discard()
    {
        uint64_t mask = pop();
        m_words.shrink(m_words.size() - std::popcount(mask));
    }

    // Only the fields that are not zero take room.
    template<typename... Fields>
    ALWAYS_INLINE void take(std::tuple<Fields&...> fields)
    {
        uint64_t mask = 0;
        uint64_t bit = 1;
        auto takeOne = [&](auto& field) ALWAYS_INLINE_LAMBDA {
            static_assert(sizeof(field) <= sizeof(uint64_t));
            uint64_t word = 0;
            memcpy(&word, &field, sizeof(field));
            if (word) [[unlikely]] {
                push(word);
                field = { };
                mask |= bit;
            }
            bit <<= 1;
        };
        std::apply([&](auto&... field) ALWAYS_INLINE_LAMBDA { (takeOne(field), ...); }, fields);
        push(mask);
    }

    template<typename... Fields>
    ALWAYS_INLINE void putBack(std::tuple<Fields&...> fields)
    {
        uint64_t mask = pop();
        size_t start = m_words.size() - std::popcount(mask);
        const uint64_t* next = m_words.subspan(start).data();
        auto putOne = [&](auto& field) ALWAYS_INLINE_LAMBDA {
            uint64_t word = mask & 1 ? *next++ : 0;
            memcpy(static_cast<void*>(&field), &word, sizeof(field));
            mask >>= 1;
        };
        std::apply([&](auto&... field) ALWAYS_INLINE_LAMBDA { (putOne(field), ...); }, fields);
        m_words.shrink(start);
    }

private:
    decltype(ThreadFiber::wordsSetAside)& m_words;
};

} // anonymous namespace

void ThreadCarrier::didLeaveRealm(JSGlobalObject* realm)
{
    m_earlierRealms.removeAllMatching([](auto& each) {
        return !each;
    });
    if (!m_earlierRealms.containsIf([&](auto& each) { return each.get() == realm; }))
        m_earlierRealms.append(realm);
}

NEVER_INLINE void ThreadCarrier::setRegExpStaticsAside(ThreadFiber* fiber)
{
    if (fiber)
        WordsSetAside { *fiber }.push(0);
    if (!hasRegExpStatics())
        return;
    ThreadRealmState& state = *m_member->realmState;
    auto take = [&](JSGlobalObject* realm) {
        RegExpGlobalData& data = state.regExpGlobalDataIn(realm);
        if (fiber) {
            WordsSetAside words { *fiber };
            words.push({ std::bit_cast<uint8_t*>(&data.cachedResult()), sizeof(RegExpCachedResult) });
            words.push(data.multiline());
            words.push(std::bit_cast<uint64_t>(realm));
        }
        data.reset(*m_vm, realm);
    };
    take(state.realmOfLastRegExpGlobalData);
    if (m_earlierRealms.isEmpty()) [[likely]]
        return;
    for (auto& realm : std::exchange(m_earlierRealms, { })) {
        if (realm)
            take(realm.get());
    }
    state.regExpGlobalDataIn(m_member->thread->realm());
    m_earlierRealms.clear();
#if ENABLE(AOT)
    // Compiled code goes to those of its realm without telling the state, on a Thread of any realm.
    for (AOT::Instance* instance : m_vm->aotState().instances) {
        if (instance->globalObject != state.realmOfLastRegExpGlobalData)
            didLeaveRealm(instance->globalObject);
    }
#endif
}

NEVER_INLINE void ThreadCarrier::takeBackRegExpStatics(ThreadFiber& fiber)
{
    WordsSetAside words { fiber };
    auto* realm = std::bit_cast<JSGlobalObject*>(words.pop());
    if (!realm)
        return;
    RegExpGlobalData& data = m_member->realmState->regExpGlobalDataIn(realm);
    data.setMultiline(words.pop());
    RegExpCachedResult saved;
    words.pop({ std::bit_cast<uint8_t*>(&saved), sizeof(saved) });
    RegExpCachedResult& result = data.cachedResult();
    result.m_result = saved.m_result;
    result.m_oneCharacterMatch = saved.m_oneCharacterMatch;
    result.m_inputStart = saved.m_inputStart;
    result.m_inputLength = saved.m_inputLength;
    result.m_lastInput.copyFrom(saved.m_lastInput);
    result.m_lastRegExp.copyFrom(saved.m_lastRegExp);
    // In any other state these are stale, and the marker may still be going by an earlier one.
    if (saved.m_state == RegExpCachedResult::State::Reified) {
        result.m_reifiedResult.copyFrom(saved.m_reifiedResult);
        result.m_reifiedInput.copyFrom(saved.m_reifiedInput);
        result.m_reifiedLeftContext.copyFrom(saved.m_reifiedLeftContext);
        result.m_reifiedRightContext.copyFrom(saved.m_reifiedRightContext);
    }
    WTF::storeStoreFence();
    result.m_state = saved.m_state;
    m_vm->writeBarrier(realm);
    takeBackRegExpStatics(fiber);
}

#if ENABLE(AOT)
// A Thread can load the modules of any realm, and its own may have none.
static void setLoadsOfCompiledModulesAside(std::span<AOT::Instance* const> instances, const ScopedLambda<void()>& function)
{
    if (instances.empty())
        return function();
    auto others = [&] {
        setLoadsOfCompiledModulesAside(instances.subspan(1), function);
    };
    AOT::Modules* modules = instances[0]->state ? instances[0]->state->modules.get() : nullptr;
    if (!modules)
        return others();
    EnsureStillAliveScope keepsRealm { instances[0]->globalObject };
    modules->setStateOfThreadAside(others);
}
#endif

static size_t softReservedZoneAtRest([[maybe_unused]] VM& vm)
{
#if ENABLE(AOT)
    if (vm.aotState().image)
        return Options::softReservedZoneSize() + AOT::BuiltinCells::stackKeptFromProgram;
#endif
    return Options::softReservedZoneSize();
}

#if ENABLE(DFG_JIT)
NEVER_INLINE void ThreadCarrier::setStateOfJITAside(const ScopedLambda<void()>& function)
{
    JSC_REMOVABLE_DEFINITION(JIT, &ThreadCarrier::setStateOfJITAside);
    VM& vm = *m_vm;
    WordsSetAside words { *m_current };

    auto checkpoints = std::exchange(vm.m_checkpointSideState, { });
    Vector<std::span<uint8_t>> ranges;
    for (auto& checkpoint : checkpoints)
        ranges.append({ std::bit_cast<uint8_t*>(&checkpoint->tmps), sizeof(checkpoint->tmps) });
    vm.forEachActiveScratchBuffer([&](void* begin, void* end) {
        ranges.append({ static_cast<uint8_t*>(begin), static_cast<uint8_t*>(end) });
        ScratchBuffer::fromData(begin)->setActiveLength(0);
    });
    for (auto bytes : ranges)
        words.push(bytes);

    setRareStateAside(function);

    for (size_t i = ranges.size(); i--;) {
        words.pop(ranges[i]);
        if (i >= checkpoints.size())
            ScratchBuffer::fromData(ranges[i].data())->setActiveLength(ranges[i].size());
    }
    vm.m_checkpointSideState = WTF::move(checkpoints);
}
#endif

NEVER_INLINE void ThreadCarrier::setRareStateAside(const ScopedLambda<void()>& function)
{
    VM& vm = *m_vm;
    ThreadFiber& fiber = *m_current;
    WordsSetAside words { fiber };
    size_t sizeOfWords = fiber.wordsSetAside.size();
    bool isPinned = hasNativeFrames();
    bool isPreempted = m_isPreempting;
    SetForScope isPreempting { m_isPreempting, false };
    auto keep = [&](JSValue value) {
        words.push(JSValue::encode(value));
    };

    MicrotaskQueue& queue = vm.m_defaultMicrotaskQueue.get();
    auto fieldsOfVM = [&]() ALWAYS_INLINE_LAMBDA {
        return std::tie(vm.m_lastException, vm.topJSPIContext, vm.stringRecursionCheckFirstObject, vm.m_drainMicrotaskDelayScopeCount, vm.m_synchronousModuleQueue,
            vm.allowLazyMaterializationOfImmutablePropertiesCount, vm.m_deletePropertyMode, vm.traps().m_deferTerminationCount, vm.traps().m_suspendedTerminationException,
            queue.m_isPerformingMicrotaskCheckpoint, MicrotaskRealmScope::s_current, m_member->awaitedLazyProperty, VMGroup::innermostLazyInitialization(), modules.numberOfClaims);
    };
#if ENABLE(AOT)
    AOT::VMState& compiled = vm.aotState();
    auto fieldsOfCompiledCode = [&]() ALWAYS_INLINE_LAMBDA {
        return std::tie(compiled.parentOfSuperCall, compiled.newTargetOfSuperCall, compiled.classPrototypeBeingDefined, compiled.unobservedClassHolder, compiled.modulesWithEagerLoads,
            compiled.classCalledWithoutNew, compiled.stackPointerOfImport, compiled.importFrameInLoader, compiled.requesterRejectsUncompiledCode, compiled.isResolvingImportCall,
            compiled.isResolvingImportCallWithoutAttributes, compiled.requireRunsMocks, compiled.lastSharedStep.collection, compiled.lastSharedStep.table, vm.m_suspendedSynchronousModuleQueue,
            compiled.exceptionCatcherStackPointer, compiled.literalBeingDefined, compiled.spreadTarget, AOT::innermostDroppedResumeWatch(), vm.m_moduleBeingMadeInline,
            compiled.memberBeingDefined, compiled.classDefinedFromRecord, compiled.classWhoseModuleEnds);
    };
    auto fieldsOf = [](AOT::CoroutineWords& steps, AOT::ExceptionWords& exceptions) ALWAYS_INLINE_LAMBDA {
        return std::tie(steps.waiterToResume, steps.lastPromiseResolvedWithSettled, steps.waiterResolution, steps.waiterAsyncContext, steps.delegatedResult, steps.stepInProgress,
            steps.resumableFrame, steps.stepStatus, steps.nextEntryEndsJob, steps.asyncContextIsPutBack, steps.handlerReturnsFulfillment, steps.enteredFrame, steps.enteredAsyncGenerator,
            steps.promiseOfEnteredHandler, exceptions.thrownValue, exceptions.stackPointerOfHandler, exceptions.returnAddressOfAwaitedCall);
    };
    auto propertyCachesOf = [](AOT::Instance* instance) {
        return instance->state ? instance->state->propertyCaches.getIfCreated() : nullptr;
    };
    auto matchOutput = [&](size_t size) {
        return asWritableBytes(std::span { compiled.regExpMatchOutput.get(), size });
    };
#endif

    auto swapState = [&] {
        RefPtr<MicrotaskQueue> microtasks;
        if (!queue.isEmpty()) {
            microtasks = MicrotaskQueue::create(vm);
            microtasks->m_queue.swap(queue.m_queue);
        }
        auto rejectedPromises = std::exchange(vm.m_aboutToBeNotifiedRejectedPromises, { });
        auto joinedObjects = std::exchange(vm.stringRecursionCheckVisitedObjects, { });
        auto weakRefTargets = std::exchange(m_member->keptWeakRefTargets.ofJob(vm.currentWeakRefVersion()), { });
        for (JSCell* target : weakRefTargets)
            keep(target);
        auto* lastIndices = m_member->ownLastIndices->setAside();
        for (auto* each = vm.m_synchronousModuleQueue; each; each = each->prev) {
            for (auto& task : each->tasks) {
                for (JSValue argument : { task.arg0, task.arg1, task.arg2, task.arg3 })
                    keep(argument);
            }
        }
        bool hadOwnLastIndices = vm.hasOwnLastIndices();
        bool changesQueueing = hadOwnLastIndices || vm.m_synchronousModuleQueue;
        intptr_t lockCount = std::exchange(vm.apiLock().m_lockCount, 1);
        setRegExpStaticsAside(&fiber);
        words.take(fieldsOfVM());
        // A VMInquiry can wait, as for the thread that is formatting an error's stack.
        SetForScope disallowVMEntryCount { vm.disallowVMEntryCount, 0u };
        SetForScope trapsDeferred { vm.traps().m_trapsDeferred, false };
        auto idleListeners = std::exchange(vm.m_didPopListeners, { });
#if ENABLE(AOT)
        SetForScope frameWithFoundHandler { compiled.frameWithFoundHandler, nullptr };
        SetForScope foundHandler { compiled.foundHandler, HandlerType { } };
        SetForScope callThatCollected { compiled.returnAddressOfCallThatCollected, nullptr };
        SetForScope deferredWatchpoints { AOT::RuntimeHooks::watchpointsOfRealmBeingCreated(), nullptr };
#if ASSERT_ENABLED
        SetForScope frameOfGuard { AOT::NoCollectionGuard::innermostFrameRecord(), nullptr };
#endif
        words.take(AOT::fieldsOfMemberReification());
        words.take(fieldsOfCompiledCode());
        size_t numberOfInstances = compiled.instances.size();
        for (AOT::Instance* instance : compiled.instances) {
            // The loop that fills it polls.
            instance->arrays.sortKeys = nullptr;
            words.take(fieldsOf(instance->coroutines, instance->runtime.exceptions));
            if (AOT::PropertyCaches* caches = propertyCachesOf(instance))
                words.take(caches->fieldsOfRunningLookups());
            else
                words.takeZeros();
            words.push(std::bit_cast<uint64_t>(instance));
        }
        size_t sizeOfMatchOutput = isPreempted ? compiled.sizeOfRegExpMatchOutput : 0;
        if (sizeOfMatchOutput) {
            words.push(matchOutput(sizeOfMatchOutput));
            words.push(asBytes(compiled.narrowSubject()));
        }
#endif
        if (changesQueueing)
            vm.setHasOwnLastIndices(false);

        size_t reservedZone = vm.softReservedZoneSize();
        bool handlesError = reservedZone != softReservedZoneAtRest(vm);
        if (handlesError)
            vm.updateSoftReservedZoneSize(softReservedZoneAtRest(vm));

        // They stay in force, since its frames may have references that no scan finds.
        unsigned deferrals = vm.heap.deferralDepth() - m_deferralsSetAside;
        m_deferralsSetAside += deferrals;
        fiber.numberOfPins += isPinned;
        Watchdog* watchdog = vm.watchdog();
        auto timeLeft = watchdog && watchdog->isActive() ? std::optional(watchdog->suspend()) : std::nullopt;
        ThreadLocks::setSuspendedAside([](const void* function) { (*static_cast<const ScopedLambda<void()>*>(function))(); }, &function);
        if (timeLeft)
            watchdog->resume(*timeLeft);
        fiber.numberOfPins -= isPinned;
        m_deferralsSetAside -= deferrals;

        if (handlesError)
            vm.updateSoftReservedZoneSize(reservedZone);

#if ENABLE(AOT)
        if (sizeOfMatchOutput) {
            words.pop(asWritableBytes(compiled.narrowSubject()));
            words.pop(matchOutput(sizeOfMatchOutput));
        }
        while (numberOfInstances--) {
            auto* instance = std::bit_cast<AOT::Instance*>(words.pop());
            bool isAlive = compiled.instances.contains(instance);
            if (AOT::PropertyCaches* caches = isAlive ? propertyCachesOf(instance) : nullptr)
                words.putBack(caches->fieldsOfRunningLookups());
            else
                words.discard();
            if (isAlive) {
                words.putBack(fieldsOf(instance->coroutines, instance->runtime.exceptions));
                instance->arrays.lastMapLookup = { };
                continue;
            }
            words.discard();
        }
        words.putBack(fieldsOfCompiledCode());
        words.putBack(AOT::fieldsOfMemberReification());
#endif
        if (!idleListeners.isEmpty()) {
            vm.m_didPopListeners.appendVector(WTF::move(idleListeners));
            vm.requestEntryScopeService(VM::EntryScopeService::PopListeners);
        }
        words.putBack(fieldsOfVM());
        takeBackRegExpStatics(fiber);
        vm.apiLock().m_lockCount = lockCount;
        m_member->ownLastIndices->takeBack(lastIndices);
        if (changesQueueing)
            vm.setHasOwnLastIndices(hadOwnLastIndices);
        m_member->keptWeakRefTargets.ofJob(vm.currentWeakRefVersion()) = WTF::move(weakRefTargets);
        vm.stringRecursionCheckVisitedObjects = WTF::move(joinedObjects);
        vm.m_aboutToBeNotifiedRejectedPromises = WTF::move(rejectedPromises);
        if (microtasks)
            microtasks->m_queue.swap(queue.m_queue);
    };

    auto swapWithClient = [&] {
        m_client->setThreadAside(vm, keep, swapState);
    };
#if ENABLE(AOT)
    if (isPinned && modules.wasEverUsed)
        setLoadsOfCompiledModulesAside(compiled.instances.span(), swapWithClient);
    else
#endif
        swapWithClient();
    fiber.wordsSetAside.shrink(sizeOfWords);
}

// Whatever a scope sets in the VM belongs here, whether it is set aside or no switch is expected in that scope.
inline void ThreadCarrier::assertIsAtRest() const
{
#if ASSERT_ENABLED
    VM& vm = *m_vm;
    ASSERT(!MicrotaskRealmScope::s_current);
    // Threads that are terminated do not clean up.
    if (m_member->isTerminated.load())
        return;
    ASSERT(!vm.exceptionForInspection());
    ASSERT(!vm.topJSPIContext);
    ASSERT(!vm.hasCheckpointOSRSideState());
#if ENABLE(DFG_JIT)
    vm.forEachActiveScratchBuffer([](void*, void*) { ASSERT_NOT_REACHED(); });
#endif
    ASSERT(!vm.stringRecursionCheckFirstObject);
    ASSERT(!vm.m_drainMicrotaskDelayScopeCount);
    ASSERT(!vm.m_synchronousModuleQueue);
    ASSERT(!vm.allowLazyMaterializationOfImmutablePropertiesCount);
    ASSERT(!vm.disallowVMEntryCount);
    ASSERT(!vm.m_executingRegExp);
    ASSERT(!vm.m_activeHeapAnalyzer);
    ASSERT(!vm.m_allowRedeclaringSymbols);
    ASSERT(!vm.currentlyDestructingCallbackObject);
    ASSERT(!vm.hasOwnLastIndices());
    ASSERT(!vm.traps().m_trapsDeferred);
    ASSERT(!vm.traps().m_deferTerminationCount);
    ASSERT(!vm.traps().m_suspendedTerminationException);
    ASSERT(!vm.m_defaultMicrotaskQueue->m_isPerformingMicrotaskCheckpoint);
    ASSERT(!vm.heap.objectSpace().isIterating());
    ASSERT(vm.heap.mutatorState() == MutatorState::Running);
    ASSERT(vm.m_deletePropertyMode == VM::DeletePropertyMode::Default);
    ASSERT(vm.m_defaultMicrotaskQueue->isEmpty());
    ASSERT(vm.m_didPopListeners.isEmpty());
    ASSERT(vm.m_aboutToBeNotifiedRejectedPromises.isEmpty());
    ASSERT(vm.apiLock().m_lockCount == 1);
    ASSERT(vm.softReservedZoneSize() == softReservedZoneAtRest(vm));
    ASSERT(!currentThreadDefersCollections());
    ASSERT(!m_isPreempting);
    ASSERT(!modules.numberOfClaims);
    ASSERT(!m_member->awaitedLazyProperty);
    ASSERT(!VMGroup::innermostLazyInitialization());
    ASSERT(!m_pool.m_group.currentThreadHasStoppedOthers());
    ASSERT(!ThreadLocks::holdsAny());
    ASSERT(!threadsUseJIT() || !PropertyMoveScope::isActive(vm));
    // It stays in force like the deferral, without which a Thread must not wait under it.
    ASSERT(!AssertNoGC::isInEffectOnCurrentThread() || areCollectionsDeferredByOthers());
#if ENABLE(AOT)
    AOT::VMState& compiled = vm.aotState();
    ASSERT(!compiled.newTargetOfSuperCall);
    ASSERT(!compiled.classPrototypeBeingDefined);
    ASSERT(!compiled.unobservedClassHolder);
    ASSERT(!compiled.memberBeingDefined);
    ASSERT(!compiled.classDefinedFromRecord);
    ASSERT(!compiled.classWhoseModuleEnds);
    ASSERT(!compiled.modulesWithEagerLoads);
    ASSERT(!compiled.classCalledWithoutNew);
    ASSERT(!compiled.stackPointerOfImport);
    ASSERT(!compiled.importFrameInLoader);
    ASSERT(!compiled.requesterRejectsUncompiledCode);
    ASSERT(!compiled.isResolvingImportCall);
    ASSERT(!compiled.isResolvingImportCallWithoutAttributes);
    ASSERT(!compiled.requireRunsMocks);
    ASSERT(!compiled.exceptionCatcherStackPointer);
    ASSERT(!compiled.literalBeingDefined);
    ASSERT(!compiled.spreadTarget);
    ASSERT(!compiled.isAboutToReplaceMember);
    ASSERT(!vm.m_suspendedSynchronousModuleQueue);
    ASSERT(!vm.m_moduleBeingMadeInline);
    ASSERT(!AOT::innermostDroppedResumeWatch());
    ASSERT(!AOT::RuntimeHooks::watchpointsOfRealmBeingCreated());
    ASSERT(AOT::fieldsOfMemberReification() == std::tuple(false, false));
    for (AOT::Instance* instance : compiled.instances) {
        ASSERT(!instance->coroutines.stepInProgress);
        ASSERT(!instance->coroutines.resumableFrame);
        ASSERT(!instance->coroutines.waiterToResume);
        ASSERT(!instance->coroutines.enteredFrame);
        ASSERT(!instance->coroutines.enteredAsyncGenerator);
        ASSERT(!instance->coroutines.promiseOfEnteredHandler);
        ASSERT(!instance->json.sourceOwnerStackPointer);
        ASSERT(!instance->modules.moduleThatRunTimeStartsPlusOne);
        ASSERT(!instance->modules.runsImportedFilesAlone);
        ASSERT(instance->modules.evaluatingMark == static_cast<uint32_t>(AOT::StoredModuleStatus::Evaluating));
        AOT::PropertyCaches* caches = instance->state ? instance->state->propertyCaches.getIfCreated() : nullptr;
        ASSERT(!caches || caches->fieldsOfRunningLookups() == std::tuple(false, nullptr, nullptr));
    }
#endif
    m_client->assertIsAtRest(vm);
#endif
}

// In the function the VM is as it is between two Threads. The locals keep the cells alive.
template<typename Function>
ALWAYS_INLINE void ThreadCarrier::setThreadAside(bool hostHasState, const Function& function)
{
    auto swapCommonState = [this, function]() ALWAYS_INLINE_LAMBDA {
        VM& vm = *m_vm;
        JSThread* thread = m_member->thread;
        m_promises.charge(thread);
        SetForScope topCallFrame { vm.topCallFrame, nullptr };
        SetForScope topEntryFrame { vm.topEntryFrame, nullptr };
        SetForScope entryScope { vm.entryScope, nullptr };
        SetForScope movableCalls { m_member->numberOfMovableCalls, 0u };
        SetForScope innermostHold { vm.synchronizationState().innermostHold, nullptr };
#if ENABLE(EXCEPTION_SCOPE_VERIFICATION)
        SetForScope topExceptionScope { vm.m_topExceptionScope, nullptr };
        SetForScope needExceptionCheck { vm.m_needExceptionCheck, false };
#endif
        InternalFieldTuple* context = m_member->realmState->asyncContextData;
        JSValue asyncContext = context->getInternalField(0);
        JSValue stateOfLibrary = context->getInternalField(1);
        context->putInternalField(vm, 0, jsUndefined());
        context->putInternalField(vm, 1, jsUndefined());

        assertIsAtRest();
        function();
        assertIsAtRest();

        // For a VMEntryObserver. That of another Thread may have cleared it.
        vm.didEnterVM = true;
        context->putInternalField(vm, 0, asyncContext);
        context->putInternalField(vm, 1, stateOfLibrary);
        setCurrentThread(thread);
#if ENABLE(AOT)
        vm.aotState().instanceOfRecentRun.entryFrame = nullptr;
#endif
    };
    if (hostHasState || hasRareState() || hasRegExpStatics() || hasNativeFrames() || m_current->numberOfWaitsInsideTasks) [[unlikely]] {
        auto copy = swapCommonState;
#if ENABLE(DFG_JIT)
        if (threadsUseJIT())
            setStateOfJITAside(copy);
        else
#endif
            setRareStateAside(copy);
    } else
        swapCommonState();
    // Each Thread uses up the request.
    if (m_member->isTerminated.load()) [[unlikely]]
        m_vm->notifyNeedTermination();
}

// Charges the current Thread with what has been started since the last look. True if it needs a checkpoint.
ALWAYS_INLINE bool ThreadCarrier::lookAtHost()
{
    auto state = m_client->state(*m_vm);
    if (state.ofEventLoop != m_stateOfEventLoop) [[unlikely]] {
        m_stateOfEventLoop = state.ofEventLoop;
        if (m_current && m_current->isParked)
            willLeaveFiberThatStays();
        willUseEventLoop();
    }
    return state.needsCheckpoint;
}

void ThreadCarrier::willUseEventLoop()
{
    JSThread* thread = m_member->thread;
    if (!thread || std::exchange(thread->m_usesEventLoop, true))
        return;
    ThreadMailbox& mailbox = thread->ensureMailbox();
    m_eventLoop = mailbox.eventLoop = m_client->claimEventLoop(*m_vm, mailbox);
    if (m_eventLoop) {
        ++m_numberOfOwnLoops;
        mailbox.setOwnerOfEventLoop(*m_vm, m_client->inheritedOwner(*m_vm) ?: thread->id());
        return;
    }
    ++m_numberOfLoopUsers;
    ++m_numberOfLoopUsersInScript;
}

// Finding the next fiber.

ALWAYS_INLINE ThreadFiber* ThreadCarrier::takeReady()
{
    while (ThreadFiber* fiber = m_firstReady) {
        m_firstReady = fiber->nextReady;
        ThreadFiber* occupant = fiber->stack ? fiber->stack->occupant : nullptr;
        if (!occupant || occupant == fiber || !(occupant->numberOfPins || (occupant == m_current && hasNativeFrames()))) [[likely]]
            return fiber;
        ++m_counts.waitsForPinned;
        fiber->stack->waitingForPinnedOccupant.append(fiber);
    }
    return nullptr;
}

ALWAYS_INLINE void ThreadCarrier::willLeaveFiberThatStays()
{
    if (bool isForLock = m_pool.m_keepsThreadsApart && m_current && m_current->waitsForLock; isForLock != m_lastWaitWasForLock)
        m_lastWaitWasForLock = isForLock;
    if (m_isPrivate || isRoot())
        return;
    if (m_pool.m_keepsThreadsApart)
        m_isPrivate = true;
    else if (!m_hasSharedFibers)
        m_hasSharedFibers = true;
}

// In front of taking another Thread.
NEVER_INLINE void ThreadCarrier::separateIfThreadsAreFew()
{
    if (!m_fibers.isEmpty() && (m_fibers.size() > m_pool.m_mostThreadsKeptApart || !m_pool.updateWhetherToKeepThreadsApart()))
        return;
    m_hasSharedFibers = false;
    for (size_t index = m_pool.m_movesThreads && !m_pool.m_hasSeveralRealms ? m_fibers.size() : 0; index--;) {
        if (m_fibers[index]->isParked)
            tryRelease(*m_fibers[index]);
    }
    if (!m_fibers.isEmpty())
        m_isPrivate = true;
}

NEVER_INLINE void ThreadCarrier::updatePrivacy()
{
    if (m_fibers.isEmpty() || m_pool.isTerminating())
        m_isPrivate = false;
}

// The one that is returned may run for long, so the others are put where any carrier can get them.
NEVER_INLINE ThreadFiber* ThreadCarrier::takeReadyWhileSharing()
{
    if (!m_hasJustLookedAtHost && m_pool.m_keepsThreadsApart && m_current && m_member->thread) {
        lookAtHost();
        if (m_member->thread->m_staysOnVM)
            willLeaveFiberThatStays();
    }
    if (passesOffersOn()) [[unlikely]] {
        passOffersOn();
        return takeReady();
    }
    ThreadFiber* fiber = m_numberOfSwitches % 2 ? takeReady() ?: claimOffer(*this) : claimOffer(*this) ?: takeReady();
    if (m_firstReady && (m_released.credit || m_pool.m_keepsThreadsApart))
        offerReadyFibers(m_pool.m_keepsThreadsApart ? UINT_MAX : 32);
    if (m_released.numberOfOffers)
        m_pool.didOffer();
    return fiber;
}

NEVER_INLINE void ThreadCarrier::retryWaitersForStack()
{
    for (ThreadFiber* fiber : std::exchange(m_currentStack->waitingForPinnedOccupant, { }))
        makeReady(*fiber);
}

void ThreadCarrier::request(uint32_t requests)
{
    m_requests.fetch_or(requests);
    uintptr_t inbox = m_inbox.fetch_or(isSignalledBit);
    if (inbox & isIdleBit)
        m_pool.wakeWorkerFor(*this);
    else if (!m_pool.m_hasMonitor.load())
        ParkingLot::unparkAll(&m_inbox);
}

// One that is not idle looks at its next switch. A signal would keep it from spinning for locks until then, as if it had other work.
void ThreadCarrier::requestInstallation()
{
    m_requests.fetch_or(InstallCode);
    if (m_inbox.load() & isIdleBit)
        m_pool.wakeMonitorIfAsleep();
}

void ThreadCarrier::requestThread()
{
    ++m_requestedThreads;
    request(StartRequested);
    m_pool.wakeMonitorIfAsleep();
}

void ThreadCarrier::startRequestedThreads()
{
    m_mayHaveThreads = true;
    for (unsigned count = m_requestedThreads.exchange(0); count--; m_client->didFinishThreads()) {
        if (m_member->isTerminated.load())
            continue;
        JSObject* function = m_client->functionOfRequestedThread(*m_vm);
        MarkedArgumentBuffer values;
        values.append(function);
        ASSERT(!values.hasOverflowed());
        JSThread* thread = JSThread::create(*m_vm, function->realm()->threadClassStructure(ThreadClass::Thread), values);
        thread->forgetStarter();
        thread->keepOnVM();
        if (!m_pool.tryActivate(*this, function->realm())) {
            m_requestedThreads += count + 1;
            return checkTimersBy(MonotonicTime::now() + 10_ms);
        }
        makeReady(createFiber(Job::CallFunction, thread));
        WTF::storeLoadFence();
        m_pool.wakeMonitorIfAsleep();
    }
}

void ThreadCarrier::requestResume()
{
    ++m_requestsToResume;
    request(Resume);
}

NEVER_INLINE void ThreadCarrier::idle()
{
    ThreadPlatform::KeepLastErrorScope keepLastError;
    VM& vm = *m_vm;
    VMGroup& group = m_pool.m_group;
    if (m_member->m_shouldCollect) [[unlikely]]
        group.requestCollectionIfDue(vm);
    if (m_fibers.isEmpty())
        m_mayHaveThreads = false;
    m_isHelping = false;

    CurrentThreadState state;
    ALLOCATE_AND_GET_REGISTER_STATE(registers);
    state.registerState = &registers;
    state.stackTop = currentStackPointer();
    // An embedder can pass the root VM from one native thread to another.
    if (isRoot())
        m_nativeStack.origin = static_cast<uint8_t*>(Thread::currentSingleton().stack().origin());
    state.stackOrigin = m_currentStack->origin;
    m_member->m_threadState = m_current ? &state : nullptr;
    m_member->m_copyOfStackIsLive.store(false, std::memory_order_relaxed);
    ASSERT(!ThreadLocks::holdsAny());
    bool isPlain = vm.heap.mutatorState() == MutatorState::Running && !vm.heap.isDeferred() && !vm.heap.objectSpace().isIterating();
    m_isStoppedForIdling = true;
    group.didStop(*m_member, isPlain ? VMGroup::stoppedBits : group.whatMayBeDoneHere(vm, WhileBlocked::ChangeAnything));

    bool hasNewsAlready = hasNews(m_inbox.fetch_add(isIdleBit));
    if (m_requests.load() & InstallCode) [[unlikely]]
        m_pool.wakeMonitorIfAsleep();
    if (!hasNewsAlready)
        m_pool.waitForWork(*this);
    else
        endIdling();
    m_endOfIdling = MonotonicTime::now();

    group.willRun(*m_member);
    m_isStoppedForIdling = false;
    if (m_member->m_needsEpilogue) [[unlikely]]
        group.didBlock(vm);
}

NEVER_INLINE JSThread* ThreadCarrier::steal(ThreadCarrier& victim, Share share)
{
    size_t size = victim.m_unstarted.size();
    // A private carrier runs only the Thread that it joins, so it would stand still if thieves kept taking that one.
    if (victim.keepsOldestForJoin() && m_pool.m_keepsThreadsApart && share != Share::Oldest) {
        if (JSThread* thread = victim.m_unstarted.takeSecondOldest(2 * m_pool.m_targetSize)) {
            ++m_counts.stolen;
            return thread;
        }
    }
    // In a recursion the oldest thread stands for half of the work, and there are few.
    return stealUpTo(victim, share != Share::Many || size < 64 ? 1 : size / 4);
}

JSThread* ThreadCarrier::stealUpTo(ThreadCarrier& victim, size_t limit, bool runsOldestLast)
{
    std::array<JSThread*, 128> room;
    auto threads = std::span { room }.first(victim.m_unstarted.takeOldest(std::span { room }.first(std::min(limit, room.size())), m_pool.m_takesUrgentFirst || victim.m_unstarted.hasRemainders()));
    if (threads.empty())
        return nullptr;
    m_counts.stolen += threads.size();
    for (JSThread* thread : threads) {
        __builtin_prefetch(thread, 1);
        __builtin_prefetch(std::bit_cast<uint8_t*>(thread) + sizeof(JSThread) - 1, 1);
    }
    for (JSThread* thread : threads)
        __builtin_prefetch(thread->m_values[0].get().asCell());
    if (!runsOldestLast)
        std::ranges::reverse(threads);
    for (JSThread* thread : threads.first(threads.size() - 1))
        m_unstarted.add(thread, m_index);
    return threads.back();
}

// m_mayHaveThreads was set before the thread was taken, so either this carrier sees a termination or that sees this carrier.
ALWAYS_INLINE bool ThreadCarrier::mayRun(JSThread* thread)
{
    if (threadsUseJIT())
        ++m_numberOfThreadsTakenInTurn;
    if (!m_member->isTerminated.load() || m_pool.isTerminating()) [[likely]]
        return true;
    m_unstarted.add(thread, m_index);
    m_pool.ensureLookout();
    return false;
}

ALWAYS_INLINE ThreadFiber* ThreadCarrier::fiberForNewThread(JSThread* thread)
{
    return thread && mayRun(thread) ? &createFiber(Job::CallFunction, thread) : nullptr;
}

// The joiner is going to wait for its other Threads next. If they take long, they are stolen from here.
ALWAYS_INLINE JSThread* ThreadCarrier::acceptInvitation()
{
    constexpr Seconds timeOfShortBatch = 20_us;
    if (m_startOfBatch)
        m_wasLastBatchShort = MonotonicTime::now() - std::exchange(m_startOfBatch, { }) < timeOfShortBatch && !m_unstarted.size();
    if (!m_inviter.load(std::memory_order_relaxed))
        return nullptr;
    ThreadCarrier& inviter = *m_inviter.exchange(nullptr);
    if (!m_fibers.isEmpty() && m_fibers.size() > inviter.m_fibersOfLastHelper)
        return nullptr;
    // These would go ahead of its own, which do not become overdue.
    if (m_unstarted.size() && m_worksOffBacklog)
        return nullptr;
    m_isHelping = true;
    // The joiner is then woken once, and not for each Thread.
    JSThread* thread = stealUpTo(inviter, SIZE_MAX, m_wasLastBatchShort);
    if (m_unstarted.size()) {
        m_startOfBatch = MonotonicTime::now();
        m_pool.ensureLookout();
    }
    return thread;
}

// Whoever has news for a carrier that is not idle only has to write them to its inbox.
NEVER_INLINE bool ThreadCarrier::spinForNews()
{
    constexpr Seconds patience = 5_us;
    if (m_pool.m_numberOfCores < 2 || (!std::exchange(m_hasInvited, false) && m_unstarted.size()))
        return false;
    if (m_spinsToSkip) {
        --m_spinsToSkip;
        return false;
    }
    for (MonotonicTime end; ;) {
        for (unsigned looks = 32; looks--; spinLoopPause(1)) {
            if (hasNews(m_inbox.load(std::memory_order_relaxed))) {
                m_failedSpins = 0;
                return true;
            }
        }
        if (MonotonicTime now = MonotonicTime::now(); !end)
            end = now + patience;
        else if (now >= end)
            break;
    }
    m_spinsToSkip = (1 << m_failedSpins) - 1;
    m_failedSpins += m_failedSpins < 5;
    return false;
}

NEVER_INLINE void ThreadCarrier::markAsUrgentIfAwaited()
{
    if (uintptr_t turn = m_vm->currentWeakRefVersion(); std::exchange(m_turnOfLastStart, turn) != turn) {
        // The monitor may have yet to see that the root has a backlog.
        if (isRoot() ? m_pool.m_marksNoneAsUrgent.get() : !m_pool.m_takesUrgentFirst) {
            m_urgentStartsForInput = m_urgentStartsForTimer = 0;
            m_nextStart = NextStart::IsOrdinary;
            return;
        }
        // A request may await something first, and may start a few. If its first finds no queue, the others only wait for their own kind.
        constexpr unsigned urgentStartsPerEvent = 16;
        unsigned allowance = m_unstarted.size() > 1 || m_pool.m_hasBacklog ? urgentStartsPerEvent : 0;
        if (uint32_t version = m_client->versionOfInput(); std::exchange(m_versionOfInput, version) != version)
            m_urgentStartsForInput = allowance;
        m_urgentStartsForTimer = m_client->isInTimer() ? allowance : 0;
        if (!allowance)
            m_nextStart = NextStart::IsOrdinary;
    }
    if (unsigned& left = m_urgentStartsForTimer ? m_urgentStartsForTimer : m_urgentStartsForInput) {
        bool isUrgent = m_unstarted.tryMarkNewestAsUrgent();
        left = isUrgent ? left - 1 : 0;
        if (!left)
            m_nextStart = NextStart::BeginsRemainder;
        if (isUrgent)
            return;
    }
    if (m_nextStart != NextStart::IsOrdinary)
        m_unstarted.addNewestToRemainder(std::exchange(m_nextStart, NextStart::ExtendsRemainder) == NextStart::BeginsRemainder);
}

NEVER_INLINE JSThread* ThreadCarrier::tryTakeUrgentInTurn()
{
    // One that is next anyway is left to steal(), which a carrier without a core does not get to.
    return (m_numberOfThreadsTakenInTurn % 4 ? m_pool.takeUrgent(true) : nullptr) ?: tryTakeRemainderInTurn();
}

JSThread* ThreadCarrier::tryTakeRemainderInTurn()
{
    auto all = m_pool.carriersInUse(*m_pool.carriers()[0]);
    if (std::ranges::none_of(all, [](ThreadCarrier* carrier) { return carrier->m_unstarted.hasRemainders(); })) {
        m_isTurnOfRemainders = false;
        m_endOfTurn.reset();
        return nullptr;
    }
    // A turn is at least one Thread and a time slice. It makes up for the time by which the last one was too long.
    MonotonicTime now = MonotonicTime::now();
    Seconds excess = now - m_endOfTurn.value_or(now);
    bool isNewTurn = excess >= 0_s && m_takenBeforeTurn != m_numberOfThreadsTakenInTurn;
    if (isNewTurn) {
        // As with steal(), or a VM that was added for an urgent Thread would go on.
        if (!m_isTurnOfRemainders && !m_unstarted.size() && m_pool.survey(*this, now).numberOfRunning > m_pool.m_numberOfCores)
            return nullptr;
        Seconds slice = Seconds::fromMicroseconds(Options::jsThreadTimeSlice());
        m_isTurnOfRemainders = !m_isTurnOfRemainders;
        m_takenBeforeTurn = m_numberOfThreadsTakenInTurn;
        m_endOfTurn = now + std::clamp(excess, slice, ThreadCarrierPool::mostSlicesOfCredit * slice);
    }
    if (!m_isTurnOfRemainders)
        return nullptr;
    for (size_t i = 0; i < all.size(); ++i) {
        size_t index = (m_indexOfQueueInTurn + isNewTurn + i) % all.size();
        UnstartedThreads& queue = all[index]->m_unstarted;
        if (!queue.hasRemainders())
            continue;
        bool isOnlyQueue = std::ranges::none_of(all, [&](ThreadCarrier* other) { return other != all[index] && other->m_unstarted.size(); });
        if (JSThread* thread = queue.takeFromRemainder(isNewTurn, isOnlyQueue)) {
            m_indexOfQueueInTurn = index;
            return thread;
        }
    }
    return nullptr;
}

NEVER_INLINE ThreadFiber* ThreadCarrier::findNewThread()
{
    ThreadCarrier* victim = std::exchange(m_victim, nullptr);
    if (m_current)
        lookAtHost();
    if (!takesThreads())
        return nullptr;
    m_mayHaveThreads = true;
    if (JSThread* thread = m_pool.m_takesUrgentFirst && m_fibers.size() <= m_quotaOfFibers ? tryTakeUrgentInTurn() : nullptr) [[unlikely]]
        return fiberForNewThread(thread);
    if (JSThread* thread = acceptInvitation())
        return fiberForNewThread(thread);
    // The next invitation usually comes sooner than a survey would end.
    if (m_isHelping && !victim && !m_unstarted.size())
        return nullptr;
    if (victim && victim != this) {
        if (JSThread* thread = steal(*victim, m_victimIsStranded ? Share::One : Share::Many))
            return fiberForNewThread(thread);
    }

    // A Thread stays where it has started, so those that wait are spread over the carriers. They may all have work later.
    if (m_unstarted.size() && (victim || m_fibers.size() <= m_quotaOfFibers))
        return fiberForNewThread(m_unstarted.takeNewest());
    auto survey = m_pool.survey(*this, MonotonicTime::now());
    unsigned fewest = std::min<unsigned>(survey.fewestFibers, m_fibers.size());
    m_quotaOfFibers = m_pool.isFull(survey) ? fewest + fewest / 4 : 0;
    if (m_fibers.size() > m_quotaOfFibers)
        return nullptr;
    if (m_unstarted.size())
        return fiberForNewThread(m_unstarted.takeNewest());
    m_endOfIdling = MonotonicTime();
    ++m_timesOutOfWork;
    if (!survey.victim || survey.numberOfRunning > m_pool.m_numberOfCores)
        return nullptr;
    bool isExtra = m_pool.m_isAnyEngrossed && survey.numberOfRunning + m_isStuck > m_pool.width();
    return fiberForNewThread(steal(*survey.victim, isExtra ? Share::One : Share::Many));
}

// Null only when the carrier ends.
ALWAYS_INLINE ThreadFiber* ThreadCarrier::findNext()
{
    ++m_numberOfSwitches;
    m_timeToTidy = MonotonicTime();
    if (m_unstarted.areJoinedOldestFirst && !std::exchange(m_keepsOrderOfJoins, false)) [[unlikely]]
        m_unstarted.areJoinedOldestFirst = false;
    if (m_carrierToWake && MonotonicTime::now() >= m_timeToWake) [[unlikely]]
        wakeWhatWasPutOff();
    if (!m_currentStack->waitingForPinnedOccupant.isEmpty() && !hasNativeFrames()) [[unlikely]]
        retryWaitersForStack();
    for (;;) {
        // The monitor may not have seen yet that a crowd has gone.
        if (m_hasSharedFibers && (m_pool.m_keepsThreadsApart || (m_fibers.size() < 2 && !m_firstReady)))
            separateIfThreadsAreFew();
        takeInbox();
        if (m_isPrivate) [[unlikely]]
            updatePrivacy();
        if (m_requests.load() || m_requestsToResume.load() || m_hasCodeToInstall) [[unlikely]] {
            m_hasJustLookedAtHost = false;
            if (ThreadFiber* fiber = handleRequests(); fiber ? tryPrepareStack(*fiber) : m_isEnding)
                return fiber;
        }
        if (ThreadFiber* fiber = m_released.numberOfOffers || m_released.credit ? takeReadyWhileSharing() : takeReady()) {
            if (!m_firstReady)
                ++m_timesNothingWasReady;
            if ((fiber->isOfferedToWaker && tryGiveToWaker(*fiber)) || !tryPrepareStack(*fiber)) [[unlikely]]
                continue;
            return fiber;
        }
        m_hasJustLookedAtHost = false;
        if (!isRoot()) {
            if (ThreadFiber* fiber = findNewThread() ?: stealOffer()) {
                if (tryPrepareStack(*fiber)) [[likely]]
                    return fiber;
                continue;
            }
        }
        wakeWhatWasPutOff();
        if (spinForNews())
            continue;
        idle();
    }
}

NEVER_INLINE ThreadFiber* ThreadCarrier::handleRequests()
{
    uint32_t requests = m_requests.exchange(0);
    if (requests & CheckTimers) {
        for (ThreadFiber* fiber : std::exchange(m_waitingForMemory, { })) {
            makeReady(*fiber);
            --numberOfOpenWaits;
        }
        MonotonicTime now = MonotonicTime::now();
        while (!m_timers.isEmpty() && m_timers[0].deadline <= now) {
            ThreadFiber& fiber = *m_timers[0].fiber;
            removeTimer(fiber);
            if (fiber.isParked)
                makeReady(fiber);
        }
        if (m_timerOfVM <= now) {
            auto* waiter = static_cast<ThreadFiber*>(m_firstWaiterForEvents);
            if (waiter && waiter->isParked)
                makeReady(*waiter);
            // That one can end or block before it looks at the timers.
            m_timerOfVM = waiter ? now + 1_ms : MonotonicTime::infinity();
            m_hasTimerOfVMFired = true;
        }
        if (MonotonicTime next = m_timers.isEmpty() ? m_timerOfVM : std::min(m_timerOfVM, m_timers[0].deadline); !next.isInfinity())
            setEarliestDeadline(next);
    }
    if ((requests & Interrupt) && m_current && m_current->isParked)
        makeReady(*m_current);
    if (requests & FailUnstarted) {
        failUnstarted();
        claimAllReleased();
        for (ThreadFiber* fiber : m_fibers) {
            if (fiber->isParked)
                makeReady(*fiber);
        }
    }
    if (requests & End) {
        RELEASE_ASSERT(!numberOfFibers());
        m_isEnding = true;
        return nullptr;
    }
#if ENABLE(JIT)
    // If it cannot yet, it tries again at the next switch, or the root once it is back in its event loop.
    if ((requests & InstallCode) || m_hasCodeToInstall) {
        m_hasCodeToInstall = !m_pool.m_group.tryInstallCodeWhileIdle(*m_vm);
        if (m_hasCodeToInstall && isRoot())
            m_pool.m_group.installCodeInEventLoopOfRoot();
    }
#endif
    if (requests & Tidy)
        tidy();
    if ((requests & (StartRequested | CheckTimers)) && m_requestedThreads.load())
        startRequestedThreads();
    if (requests & StartOverdue) {
        if (m_current)
            lookAtHost();
        m_mayHaveThreads = true;
        ThreadCarrier& victim = *m_pool.m_overdueVictim.load();
        if (m_pool.m_keepsThreadsApart) {
            // One only, or the other would wait behind it.
            m_isHelping = false;
            if (ThreadFiber* fiber = !takesThreads() || m_firstReady ? nullptr : fiberForNewThread(m_pool.takeUrgentAsOverdue() ?: steal(victim, Share::Oldest)) ?: (victim.mayMoveTo(*this) ? claimOffer(victim) : nullptr) ?: stealOffer())
                return fiber;
            return m_requestsToResume.load() ? resumeForLateTasks() : nullptr;
        }
        if (ThreadFiber* fiber = victim.mayMoveTo(*this) ? claimOffer(victim) : nullptr)
            makeReady(*fiber);
        if (ThreadFiber* fiber = takesThreads() ? fiberForNewThread(m_pool.takeUrgentAsOverdue() ?: steal(victim, Share::Oldest)) : nullptr)
            return fiber;
    }
    return m_requestsToResume.load() ? resumeForLateTasks() : nullptr;
}

// Nothing says which Thread the tasks are for. Any event loop runs them, and one is started if none is waiting.
ThreadFiber* ThreadCarrier::resumeForLateTasks()
{
    if (auto* waiter = static_cast<ThreadFiber*>(m_firstWaiterForEvents); waiter && waiter->isParked)
        makeReady(*waiter);
    if (m_numberOfFibersWithFrames || m_numberOfLoopUsers || m_numberOfOwnLoops) {
        if (m_firstWaiterForEvents || m_numberOfLoopUsers || m_numberOfReservations || m_pool.isTerminating())
            return nullptr;
        // A task can be the rejection of a promise that a Thread made in an earlier turn, and handles in this one. Each switch looks again.
        constexpr size_t mostFibersToLookAt = 64;
        if (m_fibers.size() > mostFibersToLookAt || m_fibers.containsIf([](ThreadFiber* fiber) { return fiber->stack && fiber->job != Job::CallFunction; }))
            return nullptr;
        // Those in the middle of a turn may be blocked for good.
        for (unsigned count = m_requestsToResume.exchange(0); count--;)
            requestThread();
        return nullptr;
    }
    if (m_fibers.size() == 1) {
        if (m_fibers[0]->isParked)
            makeReady(*m_fibers[0]);
        return nullptr;
    }
    JSGlobalObject* realm = m_client->realmToResumeIn(*m_vm);
    MarkedArgumentBuffer function;
    function.append(realm->functionPrototype());
    ASSERT(!function.hasOverflowed());
    JSThread* thread = JSThread::create(*m_vm, realm->threadClassStructure(ThreadClass::Thread), function);
    m_mayHaveThreads = true;
    bool mayRun = !m_member->isTerminated.load() && m_pool.tryActivate(*this, realm);
    for (unsigned count = m_requestsToResume.exchange(0); count--;)
        m_client->didFinishThreads();
    if (!mayRun)
        return nullptr;
    setCurrentThread(thread);
    willUseEventLoop();
    setCurrentThread(nullptr);
    return &createFiber(Job::CallFunction, thread);
}

void ThreadCarrier::tidy()
{
    auto hasOtherWork = [&] {
        signalDeadlineIfDue(MonotonicTime::now());
        return hasReadyFiber() || hasNews(m_inbox.load());
    };
    m_pool.m_group.sweepWhileIdle(*m_vm, hasOtherWork);
    if (hasOtherWork())
        return;
#if BUSE(HARDENED_MALLOC)
    // The thread that still takes retired pages may never get here, so one idle carrier comes back for them.
    auto watchRetiredPages = makeScopeExit([&] {
        auto& watcher = m_pool.m_watcherOfRetiredPages;
        ThreadCarrier* other = this;
        watcher.compare_exchange_strong(other, nullptr);
        if ((other && other != this && (other->m_inbox.load() & isIdleBit)) || m_vm->heap.objectSpace().retiredPages().isEmpty())
            return;
        watcher.store(this);
        m_timeToTidy = std::min<MonotonicTime>(m_timeToTidy, MonotonicTime::now() + 250_ms);
    });
#endif
    leaveBorrowedStack(nullptr);
    takeBackStacks();
    // See tryCommit().
    size_t numberToKeep = ThreadPlatform::commitsStacks && m_numberOfFibersWithFrames ? 2 : 0;
    releaseStacks(m_residentStacks.size() - std::min(numberToKeep, m_residentStacks.size()));
    m_limitOfResidentStacks = m_residentStacks.size() + usualNumberOfResidentStacks;
    if (m_pool.m_hasLimitOnMemory ? m_fibers.isEmpty() : !m_numberOfFibersWithFrames && !m_numberOfLentStacks) {
        m_freeStacks.clear();
        m_mappings.removeAllMatching([&](auto& mapping) {
            if (mapping->stacks[0].isShared)
                return false;
            if (m_currentStack < mapping->stacks.begin() || m_currentStack >= mapping->stacks.end())
                return true;
            for (ThreadStack& stack : mapping->stacks)
                m_freeStacks.append(&stack);
            return false;
        });
    }
    MonotonicTime time = m_member->memory ? m_member->memory->willSleep() : MonotonicTime::infinity();
    m_timeToTidy = time;
    if (time > MonotonicTime::now() + VMGroupMember::sleepBeforeSweeping)
        return;
    m_member->memory->release();
    m_timeToTidy = m_member->memory->willSleep();
    for (ThreadStack* stack : m_sharedStacks) {
        if (stack == m_currentStack)
            continue;
        stack->lastStackTop = stack->occupant ? stack->occupant->stackPointer : stack->origin;
        ThreadMemory::releasePages({ stack->end, static_cast<uint8_t*>(stack->lastStackTop) });
    }
    ThreadMemory::releasePages({ m_nativeStack.end, static_cast<uint8_t*>(m_nativeStackPointer) });
}

void ThreadCarrier::placeTimer(uint32_t index, Timer timer)
{
    auto moveFrom = [&](uint32_t other) {
        m_timers[index] = m_timers[other];
        m_timers[index].fiber->indexOfTimer = index;
        index = other;
    };
    while (index && timer.deadline < m_timers[(index - 1) / 2].deadline)
        moveFrom((index - 1) / 2);
    for (uint32_t child; (child = 2 * index + 1) < m_timers.size(); moveFrom(child)) {
        child += child + 1 < m_timers.size() && m_timers[child + 1].deadline < m_timers[child].deadline;
        if (timer.deadline <= m_timers[child].deadline)
            break;
    }
    m_timers[index] = timer;
    timer.fiber->indexOfTimer = index;
}

void ThreadCarrier::addTimer(ThreadFiber& fiber, MonotonicTime deadline)
{
    m_timers.grow(m_timers.size() + 1);
    placeTimer(m_timers.size() - 1, { deadline, &fiber });
    checkTimersBy(deadline);
}

void ThreadCarrier::setTimerOfVM(MonotonicTime deadline)
{
    m_hasTimerOfVMFired = false;
    checkTimersBy(m_timerOfVM = deadline);
}

void ThreadCarrier::checkTimersBy(MonotonicTime deadline)
{
    if (deadline < m_earliestDeadline.load())
        setEarliestDeadline(deadline);
}

void ThreadCarrier::setEarliestDeadline(MonotonicTime deadline)
{
    m_earliestDeadline.store(deadline);
    // While its only Thread waits, a carrier is idle and wakes by itself.
    if (deadline < m_pool.m_deadlineOfMonitor.load() && (!m_pool.m_monitorDozes.load() || hasOtherThreads()))
        m_pool.wakeMonitor();
}

Seconds ThreadCarrier::timeUntilDeadline() const
{
    MonotonicTime deadline = m_earliestDeadline.load();
    return !ThreadPlatform::monitorMayDoze || deadline.isInfinity() ? Seconds::infinity() : deadline - MonotonicTime::now();
}

// If this overwrites a new deadline, the carrier sets that again when it checks its timers.
void ThreadCarrier::signalDeadlineIfDue(MonotonicTime now)
{
    if (m_earliestDeadline.load() > now)
        return;
    m_earliestDeadline.store(MonotonicTime::infinity());
    request(CheckTimers);
}

void ThreadCarrier::removeTimer(ThreadFiber& fiber)
{
    uint32_t index = std::exchange(fiber.indexOfTimer, ThreadFiber::noTimer);
    if (index == ThreadFiber::noTimer)
        return;
    Timer last = m_timers.takeLast();
    if (index < m_timers.size())
        placeTimer(index, last);
}

// Whoever parks with a timer of its own sets that again if it is early.
void ThreadCarrier::stayAsideUntil(MonotonicTime time, const ScopedLambda<void()>& function)
{
    ThreadFiber& fiber = *m_current;
    if (time.isInfinity() || fiber.ignoresTermination || (fiber.indexOfTimer != ThreadFiber::noTimer && m_timers[fiber.indexOfTimer].deadline <= time))
        return function();
    removeTimer(fiber);
    addTimer(fiber, time);
    function();
    removeTimer(fiber);
}

bool ThreadCarrier::tryLeaveRejectionToMaker(JSPromise* promise)
{
    JSThread* maker = m_promises.findOtherThatMayHaveMade(promise, m_member->thread);
    if (!maker)
        return false;
    callRemovable<RemovableFeature::Threads, RemovedFeatureStub::Abort, DeferredErrors::willLeaveToOtherThread>(*m_vm, promise);
    maker->ensureMailbox().addTask(promise);
    m_vm->writeBarrier(maker);
    return true;
}

void ThreadCarrier::willMakeFinalizationRegistry()
{
    if (JSThread* thread = m_member->thread)
        m_mailboxesForCleanup.set((thread->id() & UINT32_MAX) + 1, &thread->ensureMailbox());
}

void ThreadCarrier::listAsOwner()
{
    JSThread* thread = m_member->thread;
    if (m_pool.m_movesThreads && !thread->m_staysOnVM)
        return;
    thread->m_isListedAsOwner = true;
    m_listedOwners.add(thread->id(), thread);
}

NEVER_INLINE void ThreadCarrier::unlistOwner(JSThread* thread)
{
    bool wasListedHere = m_listedOwners.remove(thread->id());
    RELEASE_ASSERT(wasListedHere);
}

bool ThreadCarrier::tryGiveEventLoopTo(uint64_t threadID)
{
    JSThread* thread = m_listedOwners.get(threadID);
    if (!thread)
        return false;
    thread->m_needsEventLoop = true;
    thread->ensureMailbox().ring();
    return true;
}

// Parking.

NEVER_INLINE void ThreadCarrier::switchThreads(ThreadFiber& next)
{
    setThreadAside(lookAtHost(), [this, &next]() ALWAYS_INLINE_LAMBDA {
        switchTo(next, &m_current->stackPointer);
    });
}

NEVER_INLINE ThreadFiber* ThreadCarrier::findNextOutOfLine()
{
    return findNext();
}

// Returns once the fiber has been made ready. While no other runs here, its state stays in the VM.
NEVER_INLINE void ThreadCarrier::suspend(ThreadFiber& fiber)
{
    SuspendLocksScope suspendLocks;
    willLeaveFiberThatStays();
    if (ThreadFiber* next = findNextOutOfLine(); next != &fiber)
        switchThreads(*next);
    if (m_fiberInEventLoop == &fiber) [[unlikely]]
        willGoOnInEventLoop();
    m_vm->didSynchronizeWithOtherThreads();
}

ALWAYS_INLINE bool ThreadCarrier::mayParkAtOnce(ThreadFiber& fiber) const
{
    LoopHolds::checkMayStop();
    return !fiber.isWoken && !m_vm->traps().needHandling(VMTraps::NeedTermination | VMTraps::NeedWatchdogCheck | VMTraps::NeedExceptionHandling)
        && !m_vm->hasTerminationRequest() && !m_member->isTerminated.load() && m_pool.m_hasMonitor.load();
}

static ALWAYS_INLINE ThreadDeliveries* deliveriesIfWaitEndsTurn(VM& vm, JSThread* thread, ThreadFiber& fiber)
{
    if ((thread && !thread->mailbox()) || fiber.waitsForLock || fiber.staysInTurn) [[likely]]
        return nullptr;
    return ThreadDeliveries::ofCurrentThread(vm);
}

// After VMGroup::endScriptAfterCalls() the termination counts as having come first, which leaves this to consumeUnpark().
static ALWAYS_INLINE bool tryTakeUnpark(ThreadFiber& fiber, VM& vm, VMGroupMember& member)
{
    if (member.isTerminated.load() && vm.group()->endsScriptAfterCalls() && !vm.traps().isDeferringTermination()) [[unlikely]]
        return false;
    return std::exchange(fiber.isWoken, false);
}

ALWAYS_INLINE ParkResult ThreadCarrier::park(ThreadFiber& fiber, MonotonicTime deadline)
{
    ASSERT(&fiber == m_current);
    ThreadDeliveries* deliveries = deliveriesIfWaitEndsTurn(*m_vm, m_member->thread, fiber);
    if (deliveries)
        deliveries->willWait();
    auto didWait = makeScopeExit([&] {
        if (deliveries)
            deliveries->didWait();
    });
    if (deadline.isInfinity() && mayParkAtOnce(fiber)) [[likely]] {
        fiber.isParked = true;
        suspend(fiber);
    }
    if (tryTakeUnpark(fiber, *m_vm, *m_member)) [[likely]]
        return ParkResult::Woken;
    return parkSlow(fiber, deadline);
}

NEVER_INLINE ParkResult ThreadCarrier::parkSlow(ThreadFiber& fiber, MonotonicTime deadline)
{
    LoopHolds::checkMayStop();
    VM& vm = *m_vm;
    auto scope = DECLARE_THROW_SCOPE(vm);
    for (;;) {
        if (isRoot() && !scope.exception())
            m_pool.m_scheduler.lookAtFailuresIfAsked(vm, deadline.isInfinity());
        takeInbox();
        if (tryTakeUnpark(fiber, vm, *m_member))
            return ParkResult::Woken;
        RETURN_IF_EXCEPTION(scope, ParkResult::Terminated);
        if (!vm.traps().isDeferringTermination()) {
            if (m_member->isTerminated.load())
                vm.notifyNeedTermination();
            vm.throwTerminationExceptionIfNeeded();
            RETURN_IF_EXCEPTION(scope, ParkResult::Terminated);
        } else if (m_member->isTerminated.load()) {
            // Nobody is going to wake it, and the termination exception has to wait.
            JSGlobalObject* globalObject = vm.entryScope->globalObject();
            throwException(globalObject, scope, createError(globalObject, "Thread was terminated"_s));
            return ParkResult::Terminated;
        }
        if (MonotonicTime::now() >= deadline)
            return ParkResult::TimedOut;
        if (isRoot() && deadline.isInfinity() && m_pool.throwIfRootIsInDeadlock(vm)) [[unlikely]]
            RELEASE_AND_RETURN(scope, ParkResult::Terminated);

        if (!m_pool.m_hasMonitor.load()) {
            ThreadPlatform::KeepLastErrorScope keepLastError;
            BlockingScope::run(WhileBlocked::ChangeAnything, [&] {
                ParkingLot::parkConditionally(&m_inbox, [&] { return !hasNews(m_inbox.load()); }, [] { }, deadline);
            });
            continue;
        }
        bool isTimed = !deadline.isInfinity();
        if (isTimed) {
            addTimer(fiber, deadline);
            ++numberOfOpenWaits;
        }
        fiber.isParked = true;
        suspend(fiber);
        if (isTimed) {
            removeTimer(fiber);
            --numberOfOpenWaits;
        }
    }
}

auto ThreadParker::park(VM&, MonotonicTime deadline) -> Result
{
    assumeThreadsEnabledIs<true>();
    auto& fiber = static_cast<ThreadFiber&>(*this);
    return fiber.carrier->park(fiber, deadline);
}

#if HAVE(JS_THREAD_MIGRATION)

// What this does not deal with is left to park().
ALWAYS_INLINE auto ThreadCarrier::beginWait(ThreadFiber& fiber, ThreadWait& wait) -> Switch
{
    VM& vm = *m_vm;
    if (ThreadDeliveries* deliveries = deliveriesIfWaitEndsTurn(vm, m_member->thread, fiber))
        deliveries->willWait();
    if (!mayParkAtOnce(fiber) || hasNativeFrames() || !m_member->thread) [[unlikely]]
        return { };
    ASSERT(!ThreadLocks::holdsAny() && m_fiberInEventLoop != &fiber);
    if (m_timedFiber) [[unlikely]]
        endTimedRun(fiber);
    fiber.hasFollowed = false;
    fiber.isOfferedToWaker |= Options::jsThreadsMoveAtEveryWait();
    fiber.isParked = true;
    m_takerOfCurrentFiber = nullptr;
    wait.knowsFreedom = false;
    bool isReleased = m_pool.m_keepsThreadsApart && m_pool.m_movesThreads && !m_pool.m_hasSeveralRealms && !lookAtHost() && !hasRareState() && mayLeaveFromWait(fiber, wait);
    if (!isReleased)
        willLeaveFiberThatStays();
    else if (m_isPrivate && m_fibers.size() == 1)
        m_isPrivate = false;
    m_hasJustLookedAtHost = isReleased;
    ThreadFiber* next = findNext();
    bool hasLooked = std::exchange(m_hasJustLookedAtHost, false);
    if (next == &fiber && !m_takerOfCurrentFiber)
        return { };
    if ((!hasLooked && lookAtHost()) || hasRareState()) [[unlikely]] {
        willLeaveFiberThatStays();
        if (next != &fiber)
            switchThreads(*next);
        return { };
    }

    if ((wait.hasRegExpStatics = hasRegExpStatics()))
        setRegExpStaticsAside(&fiber);
    wait.thread = m_member->thread;
    m_promises.charge(wait.thread);
    wait.topCallFrame = std::exchange(vm.topCallFrame, nullptr);
    wait.topEntryFrame = std::exchange(vm.topEntryFrame, nullptr);
    wait.entryScope = std::exchange(vm.entryScope, nullptr);
    wait.innermostHold = std::exchange(vm.synchronizationState().innermostHold, nullptr);
    wait.numberOfMovableCalls = std::exchange(m_member->numberOfMovableCalls, 0);
#if ENABLE(EXCEPTION_SCOPE_VERIFICATION)
    wait.topExceptionScope = std::exchange(vm.m_topExceptionScope, nullptr);
#endif
    InternalFieldTuple* context = m_member->realmState->asyncContextData;
    wait.asyncContext = context->getInternalField(0);
    wait.stateOfLibrary = context->getInternalField(1);
    context->putInternalField(vm, 0, jsUndefined());
    context->putInternalField(vm, 1, jsUndefined());
    assertIsAtRest();
    fiber.wait = &wait;
    if (next != &fiber) [[likely]] {
        if (!next->stack)
            tryPassStackOn(fiber, *next, isReleased);
        Switch result = prepareToSwitchTo(*next);
        if (!m_released.credit && !isReleased)
            return result;
        m_fiberToRelease = &fiber;
        return { ThreadPlatform::stackPointerForDetour(m_nativeStackPointer), releaseAndSwitch };
    }

    // run() gives it away.
    enterStack(m_nativeStack);
    return { m_nativeStackPointer, nullptr };
}

ALWAYS_INLINE uintptr_t ThreadCarrier::endWait(ThreadFiber& fiber, ThreadWait& wait)
{
    VM& vm = *m_vm;
    if (std::exchange(fiber.wait, nullptr)) {
        assertIsAtRest();
        setCurrentThread(wait.thread);
        vm.topCallFrame = wait.topCallFrame;
        vm.topEntryFrame = wait.topEntryFrame;
        vm.entryScope = wait.entryScope;
        vm.synchronizationState().innermostHold = wait.innermostHold;
        m_member->numberOfMovableCalls = wait.numberOfMovableCalls;
#if ENABLE(EXCEPTION_SCOPE_VERIFICATION)
        vm.m_topExceptionScope = wait.topExceptionScope;
#endif
        InternalFieldTuple* context = m_member->realmState->asyncContextData;
        context->putInternalField(vm, 0, wait.asyncContext);
        context->putInternalField(vm, 1, wait.stateOfLibrary);
        if (wait.hasRegExpStatics)
            takeBackRegExpStatics(fiber);
#if ENABLE(AOT)
        vm.aotState().instanceOfRecentRun.entryFrame = nullptr;
#endif
        if (m_member->isTerminated.load()) [[unlikely]]
            vm.notifyNeedTermination();
    }
    if (ThreadDeliveries* deliveries = deliveriesIfWaitEndsTurn(vm, m_member->thread, fiber))
        deliveries->didWait();
    if (!(wait.wasWoken = tryTakeUnpark(fiber, vm, *m_member))) [[unlikely]] {
        wait.wasWoken = fiber.park(vm) == ParkResult::Woken;
        didCheckException(vm);
    }
    if (Options::jsThreadsPreemptAtPolls()) [[unlikely]]
        preemptAtNextPoll();
    return std::exchange(wait.continuation, nullptr)(vm, wait);
}

#if OS(WINDOWS) || ASAN_ENABLED
SUPPRESS_ASAN void* SYSV_ABI ThreadCarrier::takeDetourOfWait(void* argument)
{
    ThreadPlatform::didArriveOnStack(nullptr);
    auto& carrier = *static_cast<ThreadCarrier*>(argument);
    void* stackPointer = carrier.m_detourOfWait(argument);
    ThreadPlatform::willRunOn(*carrier.m_currentStack, nullptr);
    return stackPointer;
}
#endif

UGPRPair SYSV_ABI ThreadCarrier::willWait(ThreadWait& wait)
{
#if ASSERT_ENABLED || ASAN_ENABLED
    if (Options::jsThreadsWaitInNativeFrames())
        return { };
#endif
    assumeThreadsEnabledIs<true>();
    auto& fiber = static_cast<ThreadFiber&>(*wait.parker);
    ThreadCarrier& carrier = *fiber.carrier;
    didCheckException(*carrier.m_vm);
    auto [stackPointer, detour] = carrier.beginWait(fiber, wait);
#if OS(WINDOWS) || ASAN_ENABLED
    if ((carrier.m_detourOfWait = detour)) {
        ThreadPlatform::willRunOn(carrier.m_nativeStack, wait.placeForFakeStack());
        return encodeResult(stackPointer, reinterpret_cast<void*>(takeDetourOfWait));
    }
    if (stackPointer)
        ThreadPlatform::willRunOn(*carrier.m_currentStack, wait.placeForFakeStack());
#endif
    return encodeResult(stackPointer, reinterpret_cast<void*>(detour));
}

uintptr_t SYSV_ABI ThreadCarrier::didWait(ThreadWait& wait)
{
#if ASSERT_ENABLED || ASAN_ENABLED
    if (Options::jsThreadsWaitInNativeFrames())
        return wait.finish();
#endif
    assumeThreadsEnabledIs<true>();
    auto& fiber = static_cast<ThreadFiber&>(*wait.parker);
#if ASAN_ENABLED
    if (fiber.wait)
        ThreadPlatform::didArriveOnStack(wait.fakeStack);
#endif
    return fiber.carrier->endWait(fiber, wait);
}

// The caller's callee-saved registers are as it left them when they get to jscSwitchStacks().
JSC_WAITING_FUNCTION void enterThreadWait()
{
    __asm__(
#if CPU(X86_64)
        JSC_ASM_ON_WINDOWS(".seh_proc %P[self]")
        "    pushq %%rbp\n"
        JSC_ASM_ON_WINDOWS(".seh_pushreg %%rbp")
        "    movq %%rsp, %%rbp\n"
        "    subq %[size], %%rsp\n"
        JSC_ASM_ON_WINDOWS(".seh_stackalloc %c[size]\n.seh_endprologue")
        "    movq $0, %c[continuation](%%rsp)\n"
        "    movq %%rsp, %%rcx\n"
        "    callq *%%r11\n"
        "    cmpq $0, %c[continuation](%%rsp)\n"
        "    je 2f\n"
        "0:  movq %%rsp, %%rdi\n"
        "    callq %P[willWait]\n"
        "    testq %%rax, %%rax\n"
        "    jz 1f\n"
        "    movq %c[parker](%%rsp), %%rdi\n"
        "    movq %c[carrier](%%rdi), %%rcx\n"
        "    addq %[stackPointer], %%rdi\n"
        "    movq %%rax, %%rsi\n"
        "    callq " SYMBOL_STRING(jscSwitchStacks) "\n"
        "1:  movq %%rsp, %%rdi\n"
        "    callq %P[didWait]\n"
        "    cmpq $0, %c[continuation](%%rsp)\n"
        "    jne 0b\n"
        "2:  addq %[size], %%rsp\n"
        "    popq %%rbp\n"
        "    retq\n"
#else
        JSC_ASM_ON_WINDOWS(".seh_proc %[self]")
        "    stp x29, x30, [sp, #-16]!\n"
        JSC_ASM_ON_WINDOWS(".seh_save_fplr_x 16")
        "    mov x29, sp\n"
        JSC_ASM_ON_WINDOWS(".seh_set_fp\n.seh_endprologue")
        "    sub sp, sp, #%c[size]\n"
        "    str xzr, [sp, #%c[continuation]]\n"
        "    mov x3, sp\n"
        "    blr x9\n"
        "    ldr x9, [sp, #%c[continuation]]\n"
        "    cbz x9, 2f\n"
        "0:  mov x0, sp\n"
        "    bl %[willWait]\n"
        "    cbz x0, 1f\n"
        "    mov x2, x1\n"
        "    mov x1, x0\n"
        "    ldr x0, [sp, #%c[parker]]\n"
        "    ldr x3, [x0, #%c[carrier]]\n"
        "    add x0, x0, #%c[stackPointer]\n"
        "    bl " SYMBOL_STRING(jscSwitchStacks) "\n"
        "1:  mov x0, sp\n"
        "    bl %[didWait]\n"
        "    ldr x9, [sp, #%c[continuation]]\n"
        "    cbnz x9, 0b\n"
        "2:\n"
        JSC_ASM_ON_WINDOWS(".seh_startepilogue")
        "    mov sp, x29\n"
        JSC_ASM_ON_WINDOWS(".seh_set_fp")
        "    ldp x29, x30, [sp], #16\n"
        JSC_ASM_ON_WINDOWS(".seh_save_fplr_x 16\n.seh_endepilogue")
        "    ret\n"
#endif
        JSC_ASM_ON_WINDOWS(".seh_endproc")
        :
        : [size] "i"(ThreadWait::sizeInFrame()), [continuation] "i"(OBJECT_OFFSETOF(ThreadWait, continuation)), [parker] "i"(OBJECT_OFFSETOF(ThreadWait, parker)), [carrier] "i"(OBJECT_OFFSETOF(ThreadFiber, carrier)),
        [stackPointer] "i"(OBJECT_OFFSETOF(ThreadFiber, stackPointer)), [willWait] "X"(ThreadCarrier::willWait), [didWait] "X"(ThreadCarrier::didWait), [self] "X"(enterThreadWait));
}

#endif // HAVE(JS_THREAD_MIGRATION)

uintptr_t ThreadWait::finish()
{
    VM& vm = *VMGroup::currentVM();
    for (;;) {
        ThreadCarrier::didCheckException(vm);
        wasWoken = parker->park(vm) == ParkResult::Woken;
        ThreadCarrier::didCheckException(vm);
        if (uintptr_t result = std::exchange(continuation, nullptr)(vm, *this); !continuation)
            return result;
    }
}

// While no core is free, the sleeper would take one from a Thread, most likely only to wait again. The monitor wakes it at the latest.
NEVER_INLINE bool ThreadCarrier::tryPutOffWaking(ThreadCarrier& sleeper)
{
    if (sleeper.m_poolForWakers != &m_pool || !m_pool.m_group.isRunning(*m_vm) || (m_carrierToWake && m_carrierToWake != &sleeper) || sleeper.m_worker.state.load() < ThreadWorker::Napping)
        return false;
    if (m_pool.isSurveySlow())
        return false;
    MonotonicTime now = MonotonicTime::now();
    auto survey = m_pool.survey(*this, now);
    if (survey.numberOfRunning + !m_pool.m_root.isInBlockingCall() < m_pool.m_numberOfCores)
        return false;
    m_carrierToWake = &sleeper;
    m_timeToWake = now + 500_us;
    m_pool.wakeMonitorIfAsleep();
    return true;
}

void ThreadCarrier::wakeWhatWasPutOff()
{
    if (ThreadCarrier* sleeper = std::exchange(m_carrierToWake, nullptr); sleeper && hasNews(sleeper->m_inbox.load()))
        m_pool.wakeWorkerFor(*sleeper);
}

void ThreadParker::unpark(VM* waker)
{
    auto& fiber = static_cast<ThreadFiber&>(*this);
    ThreadCarrier* own = waker ? waker->groupMember()->carrier : nullptr;
    ThreadCarrier& carrier = *fiber.carrier;
    if (own == &carrier) {
        fiber.wakesFromElsewhere = 0;
        if (own->m_current)
            own->m_current->wakesNeighbors = true;
        own->didUnpark(fiber);
        if (own->m_fiberInEventLoop) [[unlikely]]
            own->ringEventLoop();
        if (own->m_pool.m_movesThreads)
            own->m_pool.ensureLookout();
        return;
    }

    fiber.indexOfWaker = own && carrier.m_poolForWakers == &own->m_pool ? own->m_index : 0;
    fiber.wakerHasFollowed = own && own->m_current && own->m_current->hasFollowed;
    if (fiber.isReleased && carrier.tryOffer(fiber, own))
        return;
    // A fiber that is released must not get into the inbox, which the carrier may not look at for long.
    std::optional<Locker<ReleasedFibers>> locker;
    if (ThreadCarrierPool& pool = *carrier.m_poolForWakers; pool.m_movesThreads && pool.m_keepsThreadsApart && !carrier.isRoot()) {
        locker.emplace(carrier.m_released);
        if (fiber.isReleased) [[unlikely]] {
            locker.reset();
            return unpark(waker);
        }
    }
    uintptr_t inbox = carrier.m_inbox.load(std::memory_order_relaxed);
    do
        fiber.nextInInbox = std::bit_cast<ThreadFiber*>(inbox & ~ThreadCarrier::inboxBits);
    while (!carrier.m_inbox.compare_exchange_weak(inbox, std::bit_cast<uintptr_t>(&fiber) | (inbox & ThreadCarrier::inboxBits)));
    locker.reset();

    if (!(inbox & ThreadCarrier::isIdleBit)) {
        if (inbox & ThreadCarrier::isInEventLoopBit) [[unlikely]]
            carrier.ringEventLoop();
        if (carrier.hasOtherThreads() && carrier.m_poolForWakers->m_movesThreads)
            carrier.m_poolForWakers->ensureLookout();
        return;
    }
    if (!own || !(ThreadCarrier::hasNews(inbox) || own->tryPutOffWaking(carrier)))
        carrier.m_poolForWakers->wakeWorkerFor(carrier);
}

void ThreadParker::consumeUnpark(VM&)
{
    auto& fiber = static_cast<ThreadFiber&>(*this);
    for (fiber.carrier->takeInbox(); !std::exchange(fiber.isWoken, false); fiber.carrier->takeInbox())
        Thread::yield();
}

bool ThreadParker::shouldSpin(VM& vm)
{
    ThreadCarrier& carrier = ThreadCarrier::of(vm);
    return !carrier.m_carrierToWake && !carrier.hasReadyFiber() && !ThreadCarrier::hasNews(carrier.m_inbox.load(std::memory_order_relaxed));
}

void ThreadCarrier::yield()
{
    ThreadFiber& fiber = *m_current;
    willLeaveFiberThatStays();
    takeInbox();
    if (ThreadFiber* overdue = handleRequests())
        makeReady(*overdue);
    if (ThreadFiber* offered = passesOffersOn() ? nullptr : claimOffer(*this))
        makeReady(*offered);
    makeReady(fiber);
    suspend(fiber);
}

void ThreadCarrier::yieldInNativeCode()
{
    if (!m_current)
        return;
    PinScope pin { *m_vm };
    // A lazy property can be asked for while one is pending.
    std::optional<SuspendExceptionScope> suspendException;
    if (m_vm->exceptionForInspection() && !m_vm->hasPendingTerminationException())
        suspendException.emplace(*m_vm);
    yield();
}

bool ThreadCarrier::mayBeInterruptedHere() const
{
    VM& vm = *m_vm;
    return m_current && m_member->thread && !vm.exceptionForInspection() && !vm.hasPendingTermination() && !vm.traps().isDeferringTermination() && !vm.traps().m_trapsDeferred
        && !vm.traps().needsOutOfMemoryError() && !currentThreadDefersCollections() && m_pool.m_group.whatMayBeDoneHere(vm, WhileBlocked::ChangeAnything)
        && !m_pool.m_group.currentThreadHasStoppedOthers();
}

bool ThreadCarrier::holdsForeignLock() const
{
    return m_eventLoop && m_client->holdsForeignLock(*m_vm);
}

NEVER_INLINE void ThreadCarrier::preempt()
{
    VM& vm = *m_vm;
    uint32_t requests = m_requests.fetch_and(~(Preempt | ShareAtPoll));
    if (!mayBeInterruptedHere())
        return;
    if (requests & ShareAtPoll)
        shareAtPoll();
    if (!(requests & Preempt))
        return;
    if (m_pool.m_movesThreads)
        shareBeforePreempting();
    // Native code that calls the library may not expect any other script. One entry is that of a microtask or a task.
    unsigned patienceWithNativeCode = Options::jsThreadsPreemptAtPolls() ? 0 : 20;
    if (numberOfEntriesIntoVM() > m_member->numberOfMovableCalls + (m_current->job != Job::CallFunction) && ++m_preemptionsPutOff < patienceWithNativeCode)
        return;
    if (holdsForeignLock() && m_sightingOfWaiting.age(m_numberOfSwitches, MonotonicTime::now()) < patienceWithForeignLock)
        return;
#if ENABLE(AOT)
    for (AOT::Instance* instance : vm.aotState().instances) {
        if (instance->json.sourceOwnerStackPointer)
            return;
    }
#endif
    m_preemptionsPutOff = 0;
    ++m_counts.preemptions;
    m_requests.fetch_and(~Tidy);
    m_isPreempting = true;
    ++m_numberOfPreempted;
    yield();
    --m_numberOfPreempted;
    m_isPreempting = false;
    if (unsigned polls = Options::jsThreadsPreemptAtPolls(); polls && m_counts.preemptions % polls && hasReadyFiber()) [[unlikely]]
        preemptAtNextPoll();
}

NEVER_INLINE void ThreadCarrier::preemptAtNextPoll()
{
    if (isRoot())
        return;
    m_trapsWithoutPreemption = 0;
    m_requests.fetch_or(Preempt);
    m_vm->traps().fireTrap(VMTraps::NeedSafepoint);
}

// Running Threads.

void ThreadCarrier::failUnstarted()
{
    // The monitor may have asked long ago.
    bool hasNoCarrier = isRoot() && m_pool.m_cannotGrow && !m_pool.survey(*this, MonotonicTime::now()).numberOfOpen;
    bool didFail = false;
    for (ThreadCarrier* carrier : m_pool.carriers()) {
        while (carrier->m_unstarted.size()) {
            // A Thread is not failed for what was missing before it was made.
            bool isRefused = hasNoCarrier && carrier->m_unstartedToRefuse && m_pool.m_cannotGrow;
            if (!isRefused && !m_pool.isTerminating())
                break;
            JSThread* thread = steal(*carrier, Share::Oldest);
            if (!thread)
                break;
            // With a thread in hand, no termination ends.
            bool isTerminating = m_pool.isTerminating();
            if (!isTerminating && !isRefused) {
                m_unstarted.add(thread, m_index);
                return m_pool.ensureLookout();
            }
            thread->result().clear();
            thread->exception().clear();
            if (!isTerminating)
                m_pool.m_scheduler.leaveFailureToRoot(thread, false);
            thread->didFinish(*m_vm, isTerminating ? JSThread::Ending::Terminated : JSThread::Ending::NeverStarted);
            if (isRefused) {
                Locker locker { m_pool.m_lock };
                if (carrier->m_unstartedAtLastTryToGrow)
                    --carrier->m_unstartedAtLastTryToGrow;
                if (carrier->m_unstartedToRefuse)
                    --carrier->m_unstartedToRefuse;
                didFail = true;
            }
        }
    }
    if (didFail)
        m_pool.m_cannotGrow = false;
}

ALWAYS_INLINE void ThreadCarrier::finish(JSThread* thread)
{
    VM& vm = *m_vm;
    ThreadRealmState& state = *m_member->realmState;
    if (hasRegExpStatics())
        setRegExpStaticsAside(nullptr);
    state.asyncContextData->putInternalField(vm, 0, jsUndefined());
    state.asyncContextData->putInternalField(vm, 1, jsUndefined());
    if (JSThread::errorSettingsOfTurn(vm)) [[unlikely]]
        callRemovable<RemovableFeature::Threads, RemovedFeatureStub::Abort, ErrorSettings::endTurn>(vm);
    vm.finalizeSynchronousJSExecution();
    vm.clearLastException();
    if (!m_member->keptWeakRefTargets.isEmpty()) [[unlikely]]
        m_member->keptWeakRefTargets.ofJob(vm.currentWeakRefVersion());
    m_promises.didEndTurn(thread);
    if (thread->m_isListedAsOwner) [[unlikely]]
        unlistOwner(thread);
    setCurrentThread(nullptr);
    thread->didFinish(vm, m_pool.isTerminating() ? JSThread::Ending::Terminated : JSThread::Ending::Completed);
    if (m_carrierToWake && MonotonicTime::now() >= m_timeToWake) [[unlikely]]
        wakeWhatWasPutOff();
}

ALWAYS_INLINE void ThreadCarrier::didCallCompiledFunction(JSThread* thread, JSValue value)
{
    VM& vm = *m_vm;
    m_member->numberOfMovableCalls = 0;
    vm.didEnterVM = true;
    vm.entryScope = nullptr;
    if (vm.m_entryScopeServicesRawBits) [[unlikely]]
        vm.executeEntryScopeServicesOnExit();
    if (vm.exception()) [[unlikely]]
        thread->didThrow(vm);
    else
        thread->didReturn(vm, value);
    m_member->realmState->asyncContextData->putInternalField(vm, 0, jsUndefined());
}

void SYSV_ABI ThreadCarrier::didReturnFromMovedFunction(EncodedJSValue value)
{
    ThreadCarrier& carrier = of(*VMGroup::currentVM());
    carrier.didCallCompiledFunction(carrier.m_current->threadOfJob, JSValue::decode(value));
    carrier.m_current->job = Job::EndFunction;
    auto beginAnew = [](void* carrier) {
        return ThreadPlatform::makeFirstFrame(*static_cast<ThreadCarrier*>(carrier)->m_currentStack, runFibers, carrier);
    };
    ThreadPlatform::switchStacks(nullptr, *carrier.m_currentStack, ThreadPlatform::stackPointerForDetour(carrier.m_nativeStackPointer), { &carrier.m_nativeStack, beginAnew, &carrier });
    RELEASE_ASSERT_NOT_REACHED();
}

// JSThread::callFunction() for the usual case.
ALWAYS_INLINE bool ThreadCarrier::tryCallCompiledFunction([[maybe_unused]] JSThread* thread, [[maybe_unused]] JSGlobalObject* realm)
{
#if ENABLE(AOT)
    VM& vm = *m_vm;
    JSObject* function = asObject(thread->m_values[0].get());
    const void* entrypoint = m_slimClosureEntrypoint;
    if (function->type() == CompiledClosureType && !(uncheckedDowncast<AOT::Closure>(function)->entry() >> AOT::ClosureWord::isNotCallableBit))
        entrypoint = m_closureEntrypoint;
    else if (function->type() != SlimClosureType)
        return false;
    unsigned count = thread->m_numberOfArguments;
    if (count > JSThread::numberOfInlineArguments || realm != m_entryScope->globalObject() || !thread->m_values[1].get().isUndefined() || vm.hasAnyEntryScopeServiceRequest()) [[unlikely]]
        return false;

    [[maybe_unused]] auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
    vm.didSynchronizeWithOtherThreads();
    auto values = thread->takeValues();
    ASSERT(!ThreadLocks::holdsAny());
    auto call = [&](auto entry, auto... arguments) ALWAYS_INLINE_LAMBDA {
        return JSValue::decode(entry(const_cast<void*>(entrypoint), &vm, nullptr, function, jsUndefined(), nullptr, JSValue::decode(arguments)...));
    };
    vm.entryScope = m_entryScope;
    ++vm.m_outermostEntryCount;
    m_member->numberOfMovableCalls = 1;
    JSValue value = !count ? call(vmEntryToJavaScriptWith0Arguments)
        : count == 1 ? call(vmEntryToJavaScriptWith1Arguments, values[2])
        : count == 2 ? call(vmEntryToJavaScriptWith2Arguments, values[2], values[3])
        : call(vmEntryToJavaScriptWith3Arguments, values[2], values[3], values[4]);
    didCallCompiledFunction(thread, value);
    return true;
#else
    return false;
#endif
}

// False if the Thread has more to do. Its state is still in the VM then.
ALWAYS_INLINE bool ThreadCarrier::runFunction(JSThread* thread)
{
    VM& vm = *m_vm;
    thread->m_indexOfQueue.store(JSThread::notQueued, std::memory_order_relaxed);
    setCurrentThread(thread);
    if (m_pool.isTerminating()) [[unlikely]] {
        // terminateThreads() spares this carrier if it is idle by the time it gets here. The client then counts on every Thread that it has requested.
        bool wasRequested = thread->m_staysOnVM;
        if (!wasRequested || m_member->isTerminated.load()) {
            // Its event loop may still run.
            thread->takeValues();
            return false;
        }
    }
    JSGlobalObject* realm = thread->realm();
    if (realm != m_member->realmState->realmOfLastRegExpGlobalData) [[unlikely]] {
#if ENABLE(AOT)
        AOT::ensureViewForCurrentThread(realm);
#endif
        m_member->realmState->reset(realm);
    }
    m_client->willRunThread(vm);
    if (!tryCallCompiledFunction(thread, realm))
        thread->callFunction(vm);
    return didRunFunction(thread);
}

ALWAYS_INLINE bool ThreadCarrier::didRunFunction(JSThread* thread)
{
    VM& vm = *m_vm;
    if (lookAtHost() || thread->m_usesEventLoop || thread->mailbox() || !vm.m_defaultMicrotaskQueue->isEmpty() || !vm.m_aboutToBeNotifiedRejectedPromises.isEmpty()
        || m_member->realmState->asyncContextData->getInternalField(1).isCell() || vm.hasPendingTermination() || (m_requestsToResume.load(std::memory_order_relaxed) && !thread->m_isOnVMOfJoiner)) [[unlikely]]
        return false;
    finish(thread);
    return true;
}

ALWAYS_INLINE void ThreadCarrier::runNested(JSThread* thread)
{
    ++m_counts.nested;
    thread->m_isOnVMOfJoiner = true;
    if (!runFunction(thread)) [[unlikely]]
        finishTurnOfNested(thread);
}

// Its state is in the VM, so it cannot wait for a stack. The joiner's will do, since that waits for it anyway.
NEVER_INLINE void ThreadCarrier::finishTurnOfNested(JSThread* thread)
{
    ThreadFiber& fiber = createFiber(Job::FinishTurn, thread);
    willLeaveFiberThatStays();
    if ((m_preparedStack = tryChooseStack(fiber, false))) [[likely]] {
        makeReady(*m_current);
        m_pool.wakeMonitorIfAsleep();
        return switchTo(fiber, &m_current->stackPointer);
    }
    SetForScope job { m_current->job, Job::FinishTurn };
    bool isFinished = runTurns(fiber, thread);
    willNeedScan(fiber);
    if (isFinished)
        return destroyFiber(fiber);
    fiber.job = Job::TakeMail;
    fiber.isParked = true;
}

NEVER_INLINE ThreadCarrier* ThreadCarrier::findHelper()
{
    auto survey = m_pool.survey(*this, MonotonicTime::now());
    m_lastHelper = m_pool.canHost(survey) ? survey.host : nullptr;
    m_fibersOfLastHelper = survey.fewestFibers;
    return m_lastHelper;
}

ALWAYS_INLINE void ThreadCarrier::inviteHelper()
{
    auto invite = [&](ThreadCarrier& helper) {
        m_hasInvited = true;
        helper.m_inviter.store(this, std::memory_order_release);
        return helper.m_inbox.fetch_or(isSignalledBit) & isIdleBit;
    };
    // One that is not idle may only just have finished the last Thread. If it is busy for longer, stealing goes as usual.
    ThreadCarrier* helper = m_lastHelper;
    if (helper)
        __builtin_prefetch(&helper->m_inbox, 1);
    if (!helper || !helper->takesThreads() || helper->m_index >= m_pool.m_numberOfCarriersInUse || helper->m_inviter.load(std::memory_order_relaxed) || helper->m_numberOfFibers > m_fibersOfLastHelper + !(helper->m_inbox.load(std::memory_order_relaxed) & isIdleBit))
        helper = findHelper();
    if (helper && invite(*helper))
        m_pool.wakeWorkerFor(*helper);
}

void ThreadCarrier::join(JSThread* thread, ThreadWait* wait)
{
    LoopHolds::checkMayStop();
    assumeThreadsEnabledIs<true>();
    m_vm->didReachSynchronizationPoint();
    uint32_t index = thread->m_indexOfQueue.load(std::memory_order_acquire);
    // Neither can move while one runs above the other, and a Thread of another starter is likely to wait for further ones.
    bool mayNest = !m_pool.m_movesThreads || thread->m_starter.get() == m_member->thread;
    if (index != JSThread::notQueued && mayNest && currentStackPointer() > m_currentStack->limitOfNesting) [[likely]] {
        bool hostHasState = lookAtHost();
        if (runsJoinedThreads() && !m_eventLoop && (index == m_index ? m_unstarted.tryTake(thread, true) : m_pool.carriers()[index]->m_unstarted.tryTake(thread, false))) [[likely]] {
            ASSERT(!ThreadLocks::holdsAny());
            ThreadDeliveries* deliveries = deliveriesIfWaitEndsTurn(*m_vm, m_member->thread, *m_current);
            if (deliveries)
                deliveries->willWait();
            setThreadAside(hostHasState, [this, thread]() ALWAYS_INLINE_LAMBDA {
                runNested(thread);
            });
            if (deliveries)
                deliveries->didWait();
            if (thread->isFinished()) [[likely]]
                return;
        }
    }
    waitUntilFinished(thread, wait);
}

NEVER_INLINE void ThreadCarrier::waitUntilFinished(JSThread* thread, ThreadWait* wait)
{
    ThreadFiber& fiber = *m_current;
    bool isOwn = thread->m_indexOfQueue.load(std::memory_order_relaxed) == m_index;
    if (m_isPrivate && runsJoinedThreads() && !m_eventLoop) {
        if (m_unstarted.size())
            m_unstarted.didMiss(thread);
        m_keepsOrderOfJoins = m_unstarted.areJoinedOldestFirst;
    }
    auto parkInWait = [&](ThreadWaiter* waiter) {
        wait->cells[0] = thread;
        wait->words[0] = std::bit_cast<uintptr_t>(waiter);
        wait->parkAndThen(fiber, endJoin);
    };
    uintptr_t state = thread->m_state.load() & JSThread::hasMailboxBit;
    if (!thread->m_state.compare_exchange_strong(state, state | std::bit_cast<uintptr_t>(static_cast<ThreadParker*>(&fiber)))) [[unlikely]] {
        Ref waiter = ThreadWaiter::createSync(*m_vm);
        thread->addJoiner(waiter.copyRef());
        AwaitedAnswer::willWaitInJoin(thread);
        if (!wait)
            waiter->sleep();
        else if (waiter->tryFallAsleep())
            parkInWait(&waiter.leakRef());
        return;
    }
    AwaitedAnswer::willWaitInJoin(thread);
    if (isOwn && (isRoot() || m_eventLoop))
        inviteHelper();
    if (wait)
        return parkInWait(nullptr);
    if (park(fiber, MonotonicTime::infinity()) != ParkResult::Woken)
        giveUpJoin(thread);
}

void ThreadCarrier::giveUpJoin(JSThread* thread)
{
    if (thread->m_state.fetch_and(JSThread::isFinishedBit | JSThread::hasMailboxBit) & JSThread::isFinishedBit)
        m_current->consumeUnpark(*m_vm);
}

uintptr_t ThreadCarrier::endJoin(VM& vm, ThreadWait& wait)
{
    ThreadCarrier& carrier = of(vm);
    auto* thread = uncheckedDowncast<JSThread>(wait.cells[0]);
    RefPtr waiter = adoptRef(std::bit_cast<ThreadWaiter*>(wait.words[0]));
    carrier.m_member->thread->setJoined(nullptr);
    if (!vm.exceptionForInspection()) [[likely]]
        return JSValue::encode(thread->resultOfJoin(uncheckedDowncast<JSGlobalObject>(wait.cells[1]), vm));
    if (wait.wasWoken)
        return encodedJSValue();
    if (waiter)
        waiter->tryStopSleeping(vm);
    else
        carrier.giveUpJoin(thread);
    return encodedJSValue();
}

void ThreadCarrier::willBlock()
{
    wakeWhatWasPutOff();
    // Others may have left work for later because the root had the last core.
    uint32_t lookouts = m_pool.m_lookouts.load();
    if (lookouts >= ThreadCarrierPool::oneSpinningWorker || !(m_unstarted.size() || (isRoot() && lookouts == ThreadCarrierPool::monitorLooksBit)))
        return;
    if (auto survey = m_pool.survey(*this, MonotonicTime::now()); (survey.numberOfUnstarted && m_pool.canHost(survey)) || (survey.stranded && survey.taker))
        m_pool.tryWakeWorker();
}

void ThreadCarrier::ringEventLoop()
{
    m_pool.wakeMonitorIfAsleep();
    if (!hasOtherThreads() || m_didRingEventLoop.exchange(true))
        return;
    m_client->postTask(*m_vm, [](VM& vm) {
        ThreadCarrier& carrier = of(vm);
        carrier.m_didRingEventLoop.store(false);
        if (carrier.m_current == carrier.m_fiberInEventLoop)
            carrier.yieldInNativeCode();
    });
}

// The loop must not call back a Thread that is in the middle of a turn.
NEVER_INLINE void ThreadCarrier::willGoOnInEventLoop()
{
    ThreadFiber& fiber = *m_current;
    SetForScope waits { m_eventLoopWaitsForUsers, true };
    while (m_numberOfLoopUsersInScript) {
        fiber.isParked = true;
        if (ThreadFiber* next = findNextOutOfLine(); next != &fiber)
            switchThreads(*next);
    }
    if (hasReadyFiber())
        ringEventLoop();
}

bool ThreadCarrier::tryReserve()
{
    if (hasOtherThreads() || (!m_isDedicated && m_pool.m_numberOfDedicatedCarriers.load() >= std::min(m_pool.m_targetSize, Options::jsThreadSpareCarriers())))
        return false;
    ++m_pool.m_numberOfDedicatedCarriers;
    ++m_numberOfReservations;
    return true;
}

void ThreadCarrier::endReservation()
{
    --m_numberOfReservations;
    --m_pool.m_numberOfDedicatedCarriers;
    m_pool.wakeMonitorIfAsleep();
}

void ThreadCarrier::waitForUnpark()
{
    ThreadFiber& fiber = *m_current;
    SetForScope ignoresTermination { fiber.ignoresTermination, true };
    while (!std::exchange(fiber.isWoken, false)) {
        // A terminated Thread requests one whenever it goes on, so two of them would take turns here without end.
        m_requests.fetch_and(~Interrupt);
        fiber.isParked = true;
        suspend(fiber);
    }
}

// For a Thread that is about to look at the tasks. It keeps the root alive meanwhile.
bool ThreadCarrier::takeRequestsToResume()
{
    if (!m_requestsToResume.load())
        return false;
    for (unsigned count = m_requestsToResume.exchange(0); count--;)
        m_client->didFinishThreads();
    return true;
}

bool ThreadCarrier::waitForEvents(intptr_t descriptor, Seconds timeout)
{
    VM& vm = *m_vm;
    if (!m_current || !m_member->thread)
        return false;
    ThreadFiber& fiber = *m_current;
    ThreadMailbox& mailbox = m_member->thread->ensureMailbox();
    bool isBetweenTurns = !vm.entryScope;
    if (isBetweenTurns) {
        if (timeout && m_hasTimerOfVMFired)
            m_timerOfVM = MonotonicTime::infinity();
        while (fiber.numberOfWaitsInsideTasks < 2 && mailbox.runTask(vm))
            timeout = 0_s;
        m_promises.didEndTurn(m_member->thread);
        // It is the client's to take, and another Thread must not find it.
        if (vm.hasPendingTerminationException()) [[unlikely]]
            return true;
        if (takeRequestsToResume())
            timeout = 0_s;
    }
    bool isDormant = isBetweenTurns && mailbox.isAboutToBeDormant();
    if (descriptor >= 0 && timeout && !isDormant && !hasOtherThreads() && !m_requestedThreads.load()) {
        // Going through the watcher would add a wake-up to each event of a server.
        if (isBetweenTurns && !m_isDedicated && m_pool.m_numberOfDedicatedCarriers.load() < std::min(m_pool.m_targetSize, Options::jsThreadSpareCarriers())) {
            ++m_pool.m_numberOfDedicatedCarriers;
            ++m_numberOfLoopUsers;
            m_isDedicated = true;
            m_inbox.fetch_or(isInEventLoopBit);
            mailbox.setVMToPostTo(&vm);
        }
        if (m_isDedicated || !isBetweenTurns)
            return false;
    }

    std::optional<PinScope> pin;
    if (!isBetweenTurns)
        pin.emplace(vm);
    if (timeout <= 0_s || vm.hasPendingTermination() || m_member->isTerminated.load()) {
        if (hasReadyFiber() || hasNews(m_inbox.load(std::memory_order_relaxed)))
            yield();
        return true;
    }
    if (descriptor >= 0 && !m_client->tryWatch(descriptor, mailbox))
        timeout = std::min(timeout, 1_ms);
    if (mailbox.prepareToWaitForRing(fiber, isDormant ? &m_pool : nullptr)) {
        if (!timeout.isInfinity())
            addTimer(fiber, MonotonicTime::now() + timeout);
        if (isBetweenTurns) {
            fiber.previous = nullptr;
            if ((fiber.next = std::exchange(m_firstWaiterForEvents, &fiber)))
                fiber.next->previous = &fiber;
        }
        bool isOpen = !isDormant || mailbox.unrefedWork.load() != ThreadScheduler::UnrefedWork::None;
        if (isOpen)
            ++numberOfOpenWaits;
        fiber.isParked = true;
        suspend(fiber);
        if (isOpen)
            --numberOfOpenWaits;
        removeTimer(fiber);
        if (!mailbox.cancelWait())
            fiber.consumeUnpark(vm);
        if (isBetweenTurns) {
            (fiber.previous ? fiber.previous->next : m_firstWaiterForEvents) = fiber.next;
            if (fiber.next)
                fiber.next->previous = fiber.previous;
            fiber.next = fiber.previous = nullptr;
            takeRequestsToResume();
        }
    }
    if (descriptor >= 0)
        m_client->stopWatching(descriptor);
    return true;
}

ALWAYS_INLINE void ThreadCarrier::runOwnEventLoop(JSThread* thread)
{
    takeRequestsToResume();
    thread->mailbox()->setOwnerOfEventLoop(*m_vm, m_client->inheritedOwner(*m_vm) ?: thread->id());
    m_client->runEventLoop(*m_vm);
    thread->mailbox()->setOwnerOfEventLoop(*m_vm, 0);
    m_stateOfEventLoop = m_client->state(*m_vm).ofEventLoop;
    m_eventLoop = nullptr;
    --m_numberOfOwnLoops;
    thread->m_usesEventLoop = false;
    if (!std::exchange(m_isDedicated, false))
        return;
    thread->mailbox()->setVMToPostTo(nullptr);
    m_inbox.fetch_and(~isInEventLoopBit);
    --m_numberOfLoopUsers;
    --m_pool.m_numberOfDedicatedCarriers;
    m_pool.wakeMonitorIfAsleep();
}

// The frames of an event loop last as long as the Thread. What its script has left in slots that they never write would stay alive with them.
// Those of a waiting loop take 2.3 KB in a release build of Bun with ASAN.
static NEVER_INLINE SUPPRESS_ASAN void zeroStackForEventLoop()
{
    volatile uintptr_t words[4 * KB / sizeof(uintptr_t)];
    for (auto& word : words)
        word = 0;
}

// The loop cannot tell whose callback it calls. If several Threads of a carrier have started something, one runs it for all.
void ThreadCarrier::runEventLoop(JSThread* thread)
{
    VM& vm = *m_vm;
    ThreadFiber& fiber = *m_current;
    thread->mailbox()->takeTickets();
    if (m_eventLoop)
        return runOwnEventLoop(thread);
    thread->mailbox()->setVMToPostTo(&vm);
    m_stateOfEventLoop = m_client->state(vm).ofEventLoop;
    --m_numberOfLoopUsersInScript;
    if (m_fiberInEventLoop) {
        ++m_counts.guests;
        if (m_eventLoopWaitsForUsers && m_fiberInEventLoop->isParked)
            makeReady(*m_fiberInEventLoop);
        m_guestsOfEventLoop.append(&fiber);
        waitForUnpark();
    } else {
        ++m_counts.eventLoops;
        m_fiberInEventLoop = &fiber;
        m_inbox.fetch_or(isInEventLoopBit);
        if (hasOtherThreads())
            yieldInNativeCode();
        unsigned requestsToResume = m_requestsToResume.exchange(0);
        m_client->runEventLoop(vm);
        while (requestsToResume--)
            m_client->didFinishThreads();
        m_stateOfEventLoop = m_client->state(vm).ofEventLoop;
        m_inbox.fetch_and(~isInEventLoopBit);
        m_fiberInEventLoop = nullptr;
        for (ThreadFiber* guest : std::exchange(m_guestsOfEventLoop, { }))
            didUnpark(*guest);
        m_pool.wakeMonitorIfAsleep();
    }
    thread->mailbox()->setVMToPostTo(nullptr);
    thread->m_usesEventLoop = false;
    --m_numberOfLoopUsers;
}

// False if the Thread is waiting for mail, which it does without frames.
NEVER_INLINE bool ThreadCarrier::runTurns(ThreadFiber& fiber, JSThread* thread)
{
    VM& vm = *m_vm;
    InternalFieldTuple* context = m_member->realmState->asyncContextData;
    WordsSetAside words { fiber };
    if (fiber.job == Job::TakeMail) {
        setCurrentThread(thread);
        if (!fiber.wordsSetAside.isEmpty()) {
            context->putInternalField(vm, 1, JSValue::decode(words.pop()));
            takeBackRegExpStatics(fiber);
        }
        if (fiber.isWoken || !thread->mailbox()->cancelWait())
            fiber.consumeUnpark(vm);
        m_client->willRunThread(vm);
    } else
        m_client->performCheckpoint(vm);

    auto isTerminated = [&] {
        return vm.hasPendingTermination() || vm.executionForbidden() || m_member->isTerminated.load();
    };
    bool hadOwnEventLoop = false;
    for (;;) {
        m_promises.didEndTurn(thread);
        callRemovable<RemovableFeature::Threads, RemovedFeatureStub::Abort, DeferredErrors::endTurn>(vm);
        lookAtHost();
        if (thread->m_needsEventLoop || (m_requestsToResume.load() && m_fibers.size() == 1)) {
            thread->m_needsEventLoop = false;
            willUseEventLoop();
        }
        // terminateThreads() skips an idle carrier, which can still take an unstarted Thread. A late task could keep that one's event loop running for good.
        if (thread->m_usesEventLoop && m_pool.isTerminating() && !isTerminated()) [[unlikely]]
            m_pool.includeInTermination(*this);
        if (isTerminated()) {
            m_client->didTerminateThread(vm);
            if (!m_member->isTerminated.load())
                m_pool.terminateThreads();
        }
        if (thread->m_usesEventLoop) {
            hadOwnEventLoop = m_eventLoop;
            zeroStackForEventLoop();
            runEventLoop(thread);
            continue;
        }
        ThreadMailbox* mailbox = thread->mailbox();
        if (!mailbox || isTerminated())
            break;
        // The client takes it to have ended, and would let another Thread use its objects.
        if (hadOwnEventLoop) {
            auto wait = mailbox->prepareToWait(fiber, nullptr);
            if (wait == ThreadMailbox::Wait::NothingLeft)
                break;
            ASSERT(wait == ThreadMailbox::Wait::HasTask);
            willUseEventLoop();
            // Deliveries run here, since a loop that is shutting down would leave them due.
            mailbox->setOwnerOfEventLoop(vm, 0);
            if (mailbox->runTask(vm))
                m_client->performCheckpoint(vm);
            continue;
        }
        if (mailbox->runTask(vm)) {
            m_client->performCheckpoint(vm);
            continue;
        }
        auto wait = mailbox->prepareToWait(fiber, thread->isStillAwaiting() ? &m_pool : nullptr);
        if (wait == ThreadMailbox::Wait::NothingLeft)
            break;
        if (wait == ThreadMailbox::Wait::HasTask)
            continue;
        if (hasRegExpStatics() || context->getInternalField(1).isCell()) {
            setRegExpStaticsAside(&fiber);
            words.push(JSValue::encode(context->getInternalField(1)));
        }
        context->putInternalField(vm, 0, jsUndefined());
        context->putInternalField(vm, 1, jsUndefined());
        return false;
    }

    if (isTerminated()) {
        vm.setExecutionForbidden();
        vm.m_defaultMicrotaskQueue->clear();
        vm.clearException();
    }
    if (thread->isStarter())
        callRemovable<RemovableFeature::Threads, RemovedFeatureStub::Abort, DeferredErrors::starterWillEnd>(vm, thread);
    m_mailboxesForCleanup.remove((thread->id() & UINT32_MAX) + 1);
    finish(thread);
    return true;
}

// A joiner that has lent its core usually joins its other Threads next, so those go first. If they take long, a worker finds it.
ALWAYS_INLINE JSThread* ThreadCarrier::takeThreadForSameFiber()
{
    if (hasReadyFiber() || m_inbox.load(std::memory_order_relaxed) || m_requests.load(std::memory_order_relaxed) || !takesThreads() || m_fibers.size() > m_quotaOfFibers + 1
        || !m_currentStack->waitingForPinnedOccupant.isEmpty() || (m_hasSharedFibers && m_pool.m_keepsThreadsApart))
        return nullptr;
    JSThread* thread = m_pool.m_takesUrgentFirst ? tryTakeUrgentInTurn() : nullptr;
    if (!thread && m_unstarted.size())
        thread = m_unstarted.takeNewest();
    ++m_numberOfSwitches;
    return thread && mayRun(thread) ? thread : nullptr;
}

// Returns the fiber if it has to go on at once, on another stack.
ALWAYS_INLINE ThreadFiber* ThreadCarrier::runJob(ThreadFiber& fiber)
{
    JSThread* thread = fiber.threadOfJob;
    bool isFinished = false;
    if (fiber.job == Job::EndFunction) {
        fiber.job = Job::CallFunction;
        isFinished = didRunFunction(thread);
    } else {
        while (fiber.job == Job::CallFunction && (isFinished = runFunction(thread)) && (thread = takeThreadForSameFiber()))
            fiber.threadOfJob = thread;
    }
    if (!isFinished) {
        if (fiber.job == Job::CallFunction) {
            fiber.job = Job::FinishTurn;
            if (fiber.stack->numberOfFibers > 1) {
                leaveStack(fiber);
                m_preparedStack = tryChooseStack(fiber) ?: m_currentStack;
                return &fiber;
            }
        }
        if (thread->m_usesEventLoop)
            zeroStackForEventLoop();
        isFinished = runTurns(fiber, thread);
    }
    leaveStack(fiber);
    if (isFinished) {
        destroyFiber(fiber);
        if (m_fibers.isEmpty())
            m_quotaOfFibers = 0;
    } else {
        fiber.job = Job::TakeMail;
        fiber.isParked = true;
        willLeaveFiberThatStays();
    }
    return nullptr;
}

void ThreadCarrier::runFibers(void* argument)
{
    assumeThreadsEnabledIs<true>();
    auto* carrier = static_cast<ThreadCarrier*>(argument);
    for (;;) {
        ThreadFiber* next = carrier->runJob(*carrier->m_current);
        if (!next)
            next = carrier->findNext();
        if (!next) {
            carrier->enterStack(carrier->m_nativeStack);
            ThreadPlatform::switchStacks(nullptr, carrier->m_nativeStack, carrier->m_nativeStackPointer);
            RELEASE_ASSERT_NOT_REACHED();
        }
        if (!next->stack && !next->wait) {
            carrier->giveStack(*next);
            if (next->stack == carrier->m_currentStack) {
                next->stack->occupant = next;
                carrier->setCurrentFiber(*next);
                continue;
            }
        }
        carrier->switchTo(*next, nullptr);
        RELEASE_ASSERT_NOT_REACHED();
    }
}

void ThreadCarrier::run(VM& vm)
{
    m_nativeStackPointer = m_nativeStack.end;
    m_currentStack = &m_nativeStack;
    m_stackBoundsOfClient = m_client->stackBoundsOfCurrentThread();
    m_stateOfEventLoop = m_client->state(vm).ofEventLoop;
    // Threads borrow this. It is only used for one whose realm is at that address, so that need not stay alive.
    VMEntryScope entryScope { vm, m_member->realmState->realmOfLastRegExpGlobalData };
    m_entryScope = std::exchange(vm.entryScope, nullptr);
    if (vm.hasAnyEntryScopeServiceRequest())
        vm.executeEntryScopeServicesOnExit();
#if ENABLE(AOT)
    if (vm.hasCompiledCode()) {
        m_closureEntrypoint = AOT::closureEntrypoint().taggedPtr();
        m_slimClosureEntrypoint = AOT::slimClosureEntrypoint().taggedPtr();
    }
#endif
    m_realmOfEntryScope = entryScope.globalObject();
    while (ThreadFiber* next = findNextOutOfLine()) {
        VMGroup::setOriginOfCurrentStack(nullptr);
        auto [stackPointer, function] = prepareToSwitchTo(*next);
        ThreadPlatform::switchStacks(&m_nativeStackPointer, *next->stack, function ? function(this) : stackPointer);
        m_nativeStackPointer = m_nativeStack.end;
        if (m_isEnding)
            break;
        ThreadFiber& fiber = *std::exchange(m_current, nullptr);
        setCurrentThread(nullptr);
        if (!tryGive(fiber, *m_takerOfCurrentFiber))
            makeReady(fiber);
    }
    // Another carrier may still be on one.
    if (!m_numberOfLentStacks)
        m_mappings.clear();
    m_earlierRealms.clear();
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
