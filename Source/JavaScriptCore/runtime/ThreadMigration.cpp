/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadCarrier.h"

#include "AOTCallSiteCache.h"
#include "AOTCompiledFrame.h"
#include "AOTInstance.h"
#include "AOTStringBuilderStorage.h"
#include "AOTStubFrames.h"
#include "ThreadCarrierInlines.h"
#include "ThreadWait.h"

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

// See "Moving Threads" in docs/Threads.md.

namespace JSC {

// The frames of a fiber that is set aside in a ThreadWait, by the addresses that they have or had on a stack.
class ThreadCarrier::ParkedFrames {
public:
    explicit ParkedFrames(ThreadFiber& fiber)
        : m_fiber(fiber)
        , m_begin(std::bit_cast<uint8_t*>(fiber.wait) - sizeof(ThreadPlatform::SavedRegisters))
        , m_distance(fiber.stack && fiber.stack->occupant == &fiber ? 0 : fiber.copyOfFrames - m_begin)
    {
    }

    template<typename T>
    T& at(const void* base, ptrdiff_t offset = 0) const
    {
        auto* address = std::bit_cast<uint8_t*>(base) + offset;
        RELEASE_ASSERT(static_cast<size_t>(address - m_begin) <= size() - sizeof(T));
        return *std::bit_cast<T*>(address + m_distance);
    }

    ThreadWait& wait() const { return *std::bit_cast<ThreadWait*>(m_begin + sizeof(ThreadPlatform::SavedRegisters) + m_distance); }
    // Up to the entry into the VM.
    size_t size() const { return std::bit_cast<uint8_t*>(wait().topEntryFrame) + sizeof(CallerFrameAndPC) + ThreadPlatform::zerosAboveMovedFrames - m_begin; }

    struct Freedom {
        bool mayChangeVM { false };
        bool mayChangeAddress { false };
    };
    Freedom freedom() const
    {
        ThreadWait& wait = this->wait();
        if (!std::exchange(wait.knowsFreedom, true)) {
            Freedom found = findFreedom();
            wait.mayChangeVM = found.mayChangeVM;
            wait.mayChangeAddress = found.mayChangeAddress;
        }
        return { wait.mayChangeVM, wait.mayChangeAddress };
    }
    void changeVM(ThreadCarrier&) const;
    void leaveCaller() const;

private:
    Freedom findFreedom() const;

    ThreadFiber& m_fiber;
    uint8_t* m_begin;
    ptrdiff_t m_distance;
};

auto ThreadCarrier::ParkedFrames::findFreedom() const -> Freedom
{
#if HAVE(JS_THREAD_MIGRATION)
    // Only tryCallCompiledFunction() uses m_entryScope, and there is nothing but runFibers() below that.
    ThreadCarrier& carrier = *m_fiber.carrier;
    if (m_fiber.job != ThreadFiber::Job::CallFunction || wait().thread != m_fiber.threadOfJob || wait().entryScope != carrier.m_entryScope || wait().numberOfMovableCalls != 1)
        return { };

    using AOT::StubFrameKind;
    AOT::VMState& state = carrier.m_vm->aotState();
    Freedom result { true, size() <= UINT16_MAX };
    // That of an operation, or of a host function.
    CallFrame* frame = wait().topCallFrame;
    bool isOperation = frame == m_fiber.wait->frameRecord();
    if (!isOperation && frame != AOT::callerStackPointer(m_fiber.wait->frameRecord()))
        return { };
    CallFrame* framePointer = at<CallerFrameAndPC>(frame).callerFrame;
    void* stackPointer = AOT::callerStackPointer(frame);
    for (bool isInnermost = true; result.mayChangeVM || result.mayChangeAddress; isInnermost = false) {
        void* address = at<CallerFrameAndPC>(frame).returnPC;
        auto* site = state.callSiteCache->find(address) ?: state.callSiteCache->resolve(*state.image, address);
        if (!site)
            break;
        frame = AOT::frameAtReturnSite(site->frame, stackPointer, framePointer);
        if (!site->isStubReturnSite()) {
            result.mayChangeVM &= site->frame.mayChangeVM();
            result.mayChangeAddress &= site->frame.mayChangeAddress();
        } else if (site->stubFrameKind == StubFrameKind::Adapter)
            return static_cast<void*>(at<CallerFrameAndPC>(frame).callerFrame) == wait().topEntryFrame ? result : Freedom { };
        else if (site->stubFrameKind == StubFrameKind::ArgumentList)
            result.mayChangeAddress = false;
        else if (!isInnermost || site->stubFrameKind != (isOperation ? StubFrameKind::ReturnsAfterOperation : StubFrameKind::HostCall))
            break;
        if (site->frame.hasFrameRecord())
            framePointer = at<CallerFrameAndPC>(frame).callerFrame;
        stackPointer = AOT::callerStackPointer(frame, AOT::bytesAboveReturnAddressOf(*site));
    }
#endif
    return { };
}

// Windows unwinds from the instruction in front of a return address, which has to lie behind the prologue.
#if OS(WINDOWS)
static constexpr size_t offsetOfReturnFromMovedFunction = isARM64() ? 8 : 1;
#else
static constexpr size_t offsetOfReturnFromMovedFunction = 0;
#endif

JSC_WAITING_FUNCTION void ThreadCarrier::returnFromMovedFunction()
{
#if HAVE(JS_THREAD_MIGRATION) && OS(WINDOWS)
    __asm__(
#if CPU(X86_64)
        ".seh_proc %P1\n.seh_handler %P2, @except\n.seh_endprologue\nnop\n"
        "movq %%rax, %%rdi\ncallq %P0\nud2\n"
#else
        ".seh_proc %1\n.seh_handler %2, @except\nstp xzr, xzr, [sp, #-16]!\n.seh_save_fplr_x 16\n.seh_endprologue\nnop\n"
        "bl %0\nbrk #1\n"
#endif
        ".seh_endproc" : : "X"(didReturnFromMovedFunction), "X"(returnFromMovedFunction), "X"(ThreadPlatform::handleExceptionOfMovedFrames));
#elif HAVE(JS_THREAD_MIGRATION) && CPU(X86_64)
    __asm__("movq %%rax, %%rdi\ncallq %P0\nud2" : : "X"(didReturnFromMovedFunction));
#elif HAVE(JS_THREAD_MIGRATION)
    __asm__("mov x30, #0\nb %0" : : "S"(didReturnFromMovedFunction));
#endif
}

// The frame of tryCallCompiledFunction() is of the first carrier and the first stack.
ALWAYS_INLINE void ThreadCarrier::ParkedFrames::leaveCaller() const
{
    at<CallerFrameAndPC>(wait().topEntryFrame) = { nullptr, reinterpret_cast<uint8_t*>(returnFromMovedFunction) + offsetOfReturnFromMovedFunction };
    // The caller may have a red zone there.
    if (ThreadPlatform::zerosAboveMovedFrames > 0 && !m_distance)
        ThreadPlatform::willCopyFrames(*m_fiber.stack, wait().topEntryFrame);
    for (size_t offset = 0; offset != ThreadPlatform::zerosAboveMovedFrames; offset += sizeof(void*))
        at<void*>(wait().topEntryFrame, sizeof(CallerFrameAndPC) + offset) = nullptr;
    at<CallFrame*>(recordOf(wait().topEntryFrame), OBJECT_OFFSETOF(VMEntryRecord, m_prevTopCallFrame)) = nullptr;
#if ENABLE(EXCEPTION_SCOPE_VERIFICATION)
    wait().topExceptionScope = nullptr;
#endif
}

#if HAVE(JS_THREAD_MIGRATION)
// Frames can keep these: see isWordOfEveryThread().
static void checkWordsOfEveryThread(const AOT::Instance& a, const AOT::Instance& b)
{
#define CHECK_IS_SAME(member) RELEASE_ASSERT(!memcmp(&a.member, &b.member, sizeof(a.member)))
    CHECK_IS_SAME(cellCageBase);
    CHECK_IS_SAME(globalObject);
    CHECK_IS_SAME(typeStrings);
    CHECK_IS_SAME(closureCells);
    CHECK_IS_SAME(image.data);
    CHECK_IS_SAME(image.code);
    CHECK_IS_SAME(numbers.hashSecrets);
    CHECK_IS_SAME(functionTables.closureWords);
    CHECK_IS_SAME(closures.executables);
    CHECK_IS_SAME(classes.classPrototypes);
    CHECK_IS_SAME(builtins.hostValues);
    CHECK_IS_SAME(realm.emptyArgumentList);
    CHECK_IS_SAME(realm.objectPrototype);
    CHECK_IS_SAME(runtime.constants.keyCells);
    CHECK_IS_SAME(runtime.constants.wideKeyCells);
    CHECK_IS_SAME(runtime.constants.wideStringCells);
    CHECK_IS_SAME(runtime.constants.bigIntCells);
#undef CHECK_IS_SAME
}
#endif

void ThreadCarrier::ParkedFrames::changeVM([[maybe_unused]] ThreadCarrier& carrier) const
{
#if HAVE(JS_THREAD_MIGRATION)
    void* adapter = m_fiber.wait->frameRecord();
    for (void* caller; (caller = at<CallerFrameAndPC>(adapter).callerFrame) != wait().topEntryFrame;)
        adapter = caller;
    AOT::Instance* instance = wait().thread->realm()->aotInstance();
#if CPU(X86_64)
    static_assert(AOT::instanceGPR == X86Registers::r13);
#else
    static_assert(AOT::instanceGPR == ARM64Registers::x26);
#endif
    auto& inRegister = at<ThreadPlatform::SavedRegisters>(m_begin).instance();
    auto& inAdapter = at<AOT::Instance*>(adapter, AOT::AdapterFrame::offsetOfInstance);
    RELEASE_ASSERT(inRegister == inAdapter && instance->vm == carrier.m_vm);
    ASSERT(!at<EntryFrame*>(recordOf(wait().topEntryFrame), OBJECT_OFFSETOF(VMEntryRecord, m_prevTopEntryFrame)));
    leaveCaller();
    if (Options::jsThreadsMoveAtEveryWait()) [[unlikely]] {
        AOT::Instance* last = inAdapter;
        checkWordsOfEveryThread(*last, *instance);
        // Any other copy has to be dead.
        for (void*& word : std::span { &at<void*>(m_begin), size() / sizeof(void*) }) {
            if (word == last || word == last->vm)
                word = std::bit_cast<void*>(uintptr_t { 0xdead } << 48);
        }
    }
    inRegister = inAdapter = instance;
    at<VM*>(recordOf(wait().topEntryFrame), OBJECT_OFFSETOF(VMEntryRecord, m_vm)) = carrier.m_vm;
    wait().entryScope = carrier.m_entryScope;

    AOT::StringBuilderStorage::registerPool(*instance);
    // Places in a Map that the frames or this VM remember are good for as long as this stays the same.
    uint64_t& moves = carrier.m_vm->aotState().movesOfEntriesInCollections;
    moves = std::max(moves, wait().movesOfEntriesInCollections) + 1;
#endif
}

// To another stack.

// For a fiber without a stack. putFramesInPlace() does the copying.
bool ThreadCarrier::tryPassStackOn(ThreadFiber& current, ThreadFiber& next, bool willBeReleased)
{
    // A few fibers take turns faster on stacks of their own. Copying this much takes as long as a page fault.
    constexpr size_t mostBytes = 8 * KB;
    if (!m_pool.m_movesThreads || m_currentStack->numberOfFibers > 1 || (m_fibers.size() <= 4 && !m_released.credit && !willBeReleased && !Options::jsThreadsMoveAtEveryWait()))
        return false;
    ParkedFrames frames { current };
    if (frames.size() > mostBytes)
        return false;
    if (!frames.freedom().mayChangeAddress)
        return false;
    frames.leaveCaller();
    current.sizeOfDetachedFrames = frames.size();
    next.stack = std::exchange(current.stack, nullptr);
    if (!m_preparedStack->isShared && m_preparedStack != m_currentStack)
        m_freeStacks.append(m_preparedStack);
    if (!next.wait) {
        next.stackPointer = nullptr;
        ++m_numberOfFibersWithFrames;
    }
    return true;
}

void* ThreadCarrier::attachFrames(ThreadFiber& fiber)
{
    size_t size = std::exchange(fiber.sizeOfDetachedFrames, 0);
    uint8_t* begin = fiber.stack->origin - size;
    memcpy(begin, fiber.copyOfFrames, size);
    ptrdiff_t distance = begin - static_cast<uint8_t*>(std::exchange(fiber.stackPointer, begin));
    if (!distance)
        return begin;

    auto relocate = [&]<typename T>(T*& pointer) {
        uint8_t* address = std::bit_cast<uint8_t*>(pointer) + distance;
        RELEASE_ASSERT(static_cast<size_t>(address - begin) < size);
        return pointer = std::bit_cast<T*>(address);
    };
    ThreadWait& wait = *relocate(fiber.wait);
    relocate(wait.topEntryFrame);
    // The frame of a host function is not among those of the frame pointer.
    if (relocate(wait.topCallFrame) != wait.frameRecord())
        relocate(std::bit_cast<CallerFrameAndPC*>(wait.topCallFrame)->callerFrame);
    for (auto* record = std::bit_cast<CallerFrameAndPC*>(&std::bit_cast<ThreadPlatform::SavedRegisters*>(begin)->framePointer); record->callerFrame;)
        record = std::bit_cast<CallerFrameAndPC*>(relocate(record->callerFrame));
    for (CompiledHold** link = &wait.innermostHold; *link;)
        link = &relocate(*link)->previous;
    return begin;
}

// To another carrier.

void ThreadScheduler::keepCurrentThreadOnVM(VM& vm)
{
    if (JSThread* thread = vm.groupMember()->thread)
        thread->keepOnVM();
}

ALWAYS_INLINE void ReleasedFibers::add(ThreadFiber& fiber)
{
    fiber.index = fibers.size();
    fibers.append(&fiber);
    ++size;
    fiber.isReleased = true;
    if (fiber.isWoken)
        offer(fiber);
}

ALWAYS_INLINE void ReleasedFibers::remove(ThreadFiber& fiber)
{
    auto moveTo = [&](unsigned index) {
        std::swap(fibers[fiber.index], fibers[index]);
        fibers[fiber.index]->index = fiber.index;
        fiber.index = index;
    };
    if (fiber.index < numberOfScanned)
        moveTo(--numberOfScanned);
    moveTo(fibers.size() - 1);
    fibers.removeLast();
    --size;
    fiber.isReleased = false;
}

ALWAYS_INLINE void ReleasedFibers::offer(ThreadFiber& fiber)
{
    fiber.isWoken = true;
    fiber.isParked = false;
    fiber.nextReady = nullptr;
    (firstOffer ? lastOffer->nextReady : firstOffer) = &fiber;
    lastOffer = &fiber;
    ++numberOfOffers;
}

ALWAYS_INLINE ThreadFiber* ReleasedFibers::takeOffer()
{
    ThreadFiber* fiber = firstOffer;
    if (!fiber)
        return nullptr;
    if (!(firstOffer = fiber->nextReady))
        ++timesEmptied;
    --numberOfOffers;
    remove(*fiber);
    return fiber;
}

static void removeRecent(Deque<ThreadStack*>& stacks, ThreadStack& stack)
{
    for (auto each = stacks.end(); stack.isResident && each != stacks.begin();) {
        if (*--each == &stack)
            return stacks.remove(each);
    }
}

// For frames that have to keep their addresses.
bool ThreadCarrier::tryLendStack(ThreadFiber& fiber)
{
    ThreadStack& stack = *fiber.stack;
    if (&stack == m_currentStack || stack.numberOfFibers > 1 || !stack.waitingForPinnedOccupant.isEmpty())
        return false;
    // Nobody takes the pages of a fiber away while it is released.
    if (stack.isResident && !fiber.isWoken && m_released.size >= 4 * usualNumberOfResidentStacks)
        return false;
    if (std::exchange(stack.isShared, false))
        stack.wasShared = m_sharedStacks.removeFirst(&stack);
    else
        removeRecent(m_residentStacks, stack);
    if (ThreadPlatform::commitsStacks && stack.isResident && !fiber.isWoken && m_released.size >= 4) {
        stack.isResident = false;
        stack.lastStackTop = stack.occupant ? stack.occupant->stackPointer : stack.origin;
        ThreadPlatform::decommitBelow(stack, stack.lastStackTop);
    }
    if (!stack.lender) {
        stack.lender = this;
        ++m_numberOfLentStacks;
    }
    return true;
}

// The one that the carrier is still running on goes back with a later call.
NEVER_INLINE void ThreadCarrier::leaveBorrowedStack(ThreadStack* left)
{
    for (ThreadStack* stack : { std::exchange(m_stackToReturn, nullptr), left }) {
        if (stack == m_currentStack)
            m_stackToReturn = stack;
        else if (stack) {
            removeRecent(m_residentStacks, *stack);
            ReleasedFibers& released = stack->lender->m_released;
            Locker locker { released };
            released.returnedStacks.append(stack);
        }
    }
}

void ThreadCarrier::takeBackStacks()
{
    Locker locker { m_released };
    for (ThreadStack* stack : m_released.returnedStacks) {
        stack->lender = nullptr;
        --m_numberOfLentStacks;
        stack->isShared = std::exchange(stack->wasShared, false) && (stack->isResident || !ThreadPlatform::commitsStacks);
        (stack->isShared ? m_sharedStacks : m_freeStacks).append(stack);
        if (stack->isShared)
            stack->isResident = true;
        else if (stack->isResident)
            m_residentStacks.append(stack);
    }
    m_released.returnedStacks.shrink(0);
}

// For a fiber that is parked, or woken and not in the list of those that are ready. No collection may come before it has a new place.
// From here on another VM may use whatever its frames, its wordsSetAside and its JSThread lead to.
bool ThreadCarrier::tryLetGoOf(ThreadFiber& fiber)
{
    ASSERT(m_pool.m_group.isRunning(*m_vm));
    if (!fiber.wait || &fiber == m_current || !(fiber.isWoken || fiber.isParked) || m_member->isTerminated.load())
        return false;
    // There may be no other carrier of its realm to take it.
    if (m_pool.m_hasSeveralRealms)
        return false;
    ParkedFrames frames { fiber };
    JSThread* thread = frames.wait().thread;
    if (thread->m_staysOnVM || frames.wait().stateOfLibrary.isCell() || m_promises.hasAnyOf(thread))
        return false;
    auto freedom = frames.freedom();
    if (!freedom.mayChangeVM)
        return false;
#if ENABLE(AOT)
    frames.wait().movesOfEntriesInCollections = m_vm->aotState().movesOfEntriesInCollections;
#endif
    if (fiber.stack) {
        if (freedom.mayChangeAddress) {
            frames.leaveCaller();
            detachFrames(fiber, frames.size());
        } else if (!tryLendStack(fiber))
            return false;
    }
    ASSERT(!fiber.numberOfBuffersSetAside);
    willNeedScan(fiber);
    removeFiber(fiber);
    --m_numberOfFibersWithFrames;
    return true;
}

// What tryLetGoOf() is going to say of the current fiber.
bool ThreadCarrier::mayLeaveFromWait(ThreadFiber& fiber, ThreadWait& wait)
{
    JSThread* thread = m_member->thread;
    m_promises.charge(thread);
    if (thread->m_staysOnVM || m_member->realmState->asyncContextData->getInternalField(1).isCell() || m_promises.hasAnyOf(thread))
        return false;
    wait.thread = thread;
    wait.topCallFrame = m_vm->topCallFrame;
    wait.topEntryFrame = m_vm->topEntryFrame;
    wait.entryScope = m_vm->entryScope;
    wait.numberOfMovableCalls = m_member->numberOfMovableCalls;
    SetForScope asIfParked { fiber.wait, &wait };
    return ParkedFrames { fiber }.freedom().mayChangeVM;
}

NEVER_INLINE void ThreadCarrier::passOffersOn()
{
    if (!m_released.numberOfOffers)
        return;
    auto load = [&](ThreadCarrier* carrier) {
        return mayMoveTo(*carrier) && !carrier->m_isStuck ? carrier->m_released.numberOfOffers + (carrier->m_inbox.load() != isIdleBit) : UINT_MAX;
    };
    auto all = m_pool.carriersInUse(*this);
    ThreadCarrier* taker = *std::ranges::min_element(all, { }, load);
    if (load(taker) == UINT_MAX)
        return m_pool.wakeMonitor();
    for (unsigned count = m_released.numberOfOffers; count--;) {
        Locker locker { m_released };
        ThreadFiber* fiber = m_released.takeOffer();
        locker.unlockEarly();
        if (fiber)
            handOver(*fiber, *taker);
    }
}

void ThreadCarrier::adopt(ThreadFiber& fiber)
{
    if (fiber.stack && fiber.stack->isResident)
        m_residentStacks.append(fiber.stack);
    addFiber(fiber);
    ++m_numberOfFibersWithFrames;
    ParkedFrames frames { fiber };
    if (frames.wait().entryScope != m_entryScope) {
        ++m_counts.moves;
        m_hasJustLookedAtHost = false;
        m_client->willRunThread(*m_vm);
        frames.changeVM(*this);
        fiber.carrier = this;
        fiber.wakesFromElsewhere = 0;
        fiber.wakesNeighbors = false;
        fiber.isOfferedToWaker = false;
    }
}

bool ThreadCarrier::tryRelease(ThreadFiber& fiber)
{
    if (unsigned credit = m_released.credit)
        m_released.credit = credit - 1;
    if (!tryLetGoOf(fiber))
        return false;
    Locker locker { m_released };
    m_released.add(fiber);
    return true;
}

// On the native stack.
void* ThreadCarrier::releaseAndSwitch(void* argument)
{
    auto& carrier = *static_cast<ThreadCarrier*>(argument);
    ThreadFiber& next = *carrier.m_current;
    void* stackPointer = next.stack->occupant == &next ? next.stackPointer : putFramesInPlace(argument);
    if (carrier.m_fiberToRelease->isParked)
        carrier.m_hasSharedFibers |= !carrier.tryRelease(*carrier.m_fiberToRelease);
    else
        carrier.offerReadyFibers(carrier.m_pool.m_keepsThreadsApart ? UINT_MAX : 32);
    // See unpark().
    carrier.takeInbox();
    return stackPointer;
}

// unpark() for a fiber that is released. False if it no longer is.
NEVER_INLINE bool ThreadCarrier::tryOffer(ThreadFiber& fiber, ThreadCarrier* waker)
{
    ThreadCarrierPool& pool = *m_poolForWakers;
    if (waker == this) {
        // Or the fiber would be stolen during the system call, although its waker may be about to park.
        if (m_released.credit || m_isPrivate)
            pool.didOffer();
        Locker locker { m_released };
        m_released.offer(fiber);
        return true;
    }

    Locker locker { m_released };
    if (!fiber.isReleased)
        return false;
    bool isOfPool = waker && waker->m_poolForWakers == &pool;
    // If it has to wait anyway, it does so where its data are. On the way there, only the waker's flag shows it to a termination.
    if (isOfPool && waker->m_mayHaveThreads && m_released.numberOfOffers > waker->m_released.numberOfOffers + 1 && pool.m_group.isRunning(*waker->m_vm) && mayMoveTo(*waker) && !pool.isTerminating()) {
        m_released.remove(fiber);
        locker.unlockEarly();
        fiber.isWoken = true;
        pool.didOffer();
        Locker lockerOfWaker { waker->m_released };
        waker->m_released.add(fiber);
        lockerOfWaker.unlockEarly();
        pool.wakeMonitorIfAsleep();
        return true;
    }
    fiber.isOfferedToWaker |= !(++fiber.wakesFromElsewhere % wakesBetweenOffers) || fiber.wakerHasFollowed;
    m_released.offer(fiber);
    // As soon as the lock is free, the Thread can end, and its group after it.
    if (isOfPool)
        locker.unlockEarly();
    uintptr_t inbox = m_inbox.fetch_or(isSignalledBit);
    if (inbox & isIdleBit)
        pool.wakeWorkerFor(*this);
    else
        pool.didOffer();
    if (inbox & isInEventLoopBit) [[unlikely]]
        ringEventLoop();
    return true;
}

// For a fiber that is woken, so that no unpark() can be on the way, and has no place.
void ThreadCarrier::handOver(ThreadFiber& fiber, ThreadCarrier& taker)
{
    ASSERT(m_pool.m_group.isRunning(*m_vm));
    Locker locker { taker.m_released };
    if (m_pool.isTerminating() || !taker.m_isOpen) [[unlikely]] {
        locker.unlockEarly();
        adopt(fiber);
        return makeReady(fiber);
    }
    taker.m_released.add(fiber);
    locker.unlockEarly();
    taker.request(0);
    if (taker.m_inbox.load() & isInEventLoopBit)
        taker.ringEventLoop();
}

bool ThreadCarrier::tryGive(ThreadFiber& fiber, ThreadCarrier& taker)
{
    if (!fiber.isWoken || &taker == this || !mayMoveTo(taker) || taker.m_isStuck || !tryLetGoOf(fiber))
        return false;
    handOver(fiber, taker);
    return true;
}

ThreadFiber* ThreadCarrier::claimOffer(ThreadCarrier& giver)
{
    ASSERT(m_pool.m_group.isRunning(*m_vm));
    if (!giver.m_released.numberOfOffers)
        return nullptr;
    m_mayHaveThreads = true;
    ThreadFiber* fiber = nullptr;
    {
        // Either this sees a termination, or that sees that this carrier may have Threads.
        Locker locker { giver.m_released };
        if (&giver == this || (!m_pool.isTerminating() && m_isOpen))
            fiber = giver.m_released.takeOffer();
    }
    if (fiber)
        adopt(*fiber);
    return fiber;
}

void ThreadCarrier::claimAllReleased()
{
    while (m_released.size) {
        m_mayHaveThreads = true;
        Locker locker { m_released };
        ThreadFiber* fiber = m_released.takeOffer();
        if (!fiber && m_released.size)
            m_released.remove(*(fiber = m_released.fibers.last()));
        locker.unlockEarly();
        if (fiber) {
            adopt(*fiber);
            makeReady(*fiber);
        }
    }
}

// Which Threads move.

void ThreadCarrier::renewCredit()
{
    constexpr unsigned full = 256;
    if (m_released.credit < full / 2)
        m_released.credit = full;
}

void ThreadCarrier::offerReadyFibers(unsigned limit)
{
    ThreadFiber* kept = nullptr;
    for (ThreadFiber* fiber = m_firstReady; fiber && limit && m_released.numberOfOffers < limit; --limit) {
        ThreadFiber* next = fiber->nextReady;
        if (!tryRelease(*fiber))
            kept = fiber;
        else if (kept)
            kept->nextReady = next;
        else
            m_firstReady = next;
        if (!(fiber = next))
            m_lastReady = kept;
    }
}

// A single one is left to its carrier for a moment, because its waker may be about to park there.
bool ThreadCarrier::hasOverdueOffer(MonotonicTime now)
{
    return m_sightingOfOffers.age(m_released.timesEmptied, now) >= 2_us || m_released.numberOfOffers > 1;
}

NEVER_INLINE ThreadFiber* ThreadCarrier::stealOffer()
{
    if (!m_pool.m_movesThreads || m_isHelping)
        return nullptr;
    auto all = m_pool.carriersInUse(*this);
    for (size_t count = all.size(), index = m_index; --count;) {
        ThreadCarrier& giver = *all[index = index + 1 < all.size() ? index + 1 : 0];
        if (!giver.m_released.numberOfOffers || ((giver.m_inbox.load() & isIdleBit) && !giver.m_isPrivate) || !giver.mayMoveTo(*this) || !giver.hasOverdueOffer(MonotonicTime::now()))
            continue;
        if (ThreadFiber* fiber = claimOffer(giver)) {
            fiber->reluctance = std::min(fiber->reluctance + 1, 10);
            giver.renewCredit();
            renewCredit();
            return fiber;
        }
    }
    return nullptr;
}

// The current Thread has kept others waiting for long, and goes on running. Those that are still parked would need another trap.
NEVER_INLINE void ThreadCarrier::shareAtPoll()
{
    constexpr unsigned most = 1024;
    size_t before = m_fibers.size();
    takeInbox();
    offerReadyFibers(most);
    if (m_released.numberOfOffers)
        m_pool.didOffer();
    m_pauseInSharing = m_fibers.size() < before ? 0_s : std::clamp(m_pauseInSharing * 2, 1_ms, 64_ms);
    for (size_t index = m_fibers.size(), count = std::min<size_t>(index, most); count--;) {
        if (ThreadFiber& fiber = *m_fibers[--index]; fiber.isParked)
            tryRelease(fiber);
    }
    takeInbox();
    renewCredit();
    m_timeToShareAtPoll = MonotonicTime::now() + m_pauseInSharing;
}

// A Thread that has been preempted cannot move. So the next one starts where there are fewest of those.
NEVER_INLINE void ThreadCarrier::shareBeforePreempting()
{
    auto load = [&](ThreadCarrier* carrier) {
        return mayMoveTo(*carrier) && !carrier->m_isStuck ? carrier->m_numberOfPreempted + (carrier->m_inbox.load() != isIdleBit) : UINT_MAX;
    };
    auto all = m_pool.carriersInUse(*this);
    ThreadCarrier* taker = *std::ranges::min_element(all, { }, load);
    if (load(taker) > m_numberOfPreempted)
        return;
    takeInbox();
    offerReadyFibers(1024);
    for (unsigned count = m_released.numberOfOffers; count--;) {
        Locker locker { m_released };
        ThreadFiber* fiber = m_released.takeOffer();
        locker.unlockEarly();
        if (fiber)
            handOver(*fiber, *taker);
    }
}

// For a fiber that is about to run, and that only Threads of other carriers have been waking.
NEVER_INLINE ThreadCarrier* ThreadCarrier::findBetterCarrier(ThreadFiber& fiber)
{
    auto all = m_pool.carriers();
    if (Options::jsThreadsMoveAtEveryWait()) [[unlikely]]
        return all.size() > 2 ? all[1 + (m_index + m_numberOfSwitches % (all.size() - 2)) % (all.size() - 1)] : nullptr;

    ThreadCarrier& waker = *all[fiber.indexOfWaker];
    bool wakesNeighbors = std::exchange(fiber.wakesNeighbors, false);
    if (waker.isRoot())
        return nullptr;
    bool isCrowded = hasReadyFiber();
    bool wakerIsCrowded = waker.hasReadyFiber();
    // A chain of Threads that run one at a time gathers where most of them are, each following the one before.
    if (wakesNeighbors && (isCrowded || wakerIsCrowded || waker.numberOfFibers() < numberOfFibers()))
        return nullptr;
    if (fiber.wakerHasFollowed && !isCrowded && !wakerIsCrowded && fiber.reluctance < 3)
        return &waker;
    unsigned reluctance = isCrowded && !wakerIsCrowded ? 0 : fiber.reluctance + 2 * (wakerIsCrowded && !isCrowded);
    return fiber.wakesFromElsewhere >= wakesBetweenOffers << reluctance ? &waker : nullptr;
}

// To share a core is faster only for Threads that wake each other often and do little in between. So one run is timed first.
NEVER_INLINE bool ThreadCarrier::tryGiveToWaker(ThreadFiber& fiber)
{
    if (!m_pool.m_movesThreads || isRoot()) {
        fiber.isOfferedToWaker = false;
        return false;
    }
    if (!std::exchange(fiber.hasRunBriefly, false) && !fiber.wakerHasFollowed && !Options::jsThreadsMoveAtEveryWait()) {
        fiber.isOfferedToWaker = false;
        MonotonicTime now = MonotonicTime::now();
        if (now - std::exchange(m_startOfTimedRun, now) < wakesBetweenOffers * 2_ms)
            m_timedFiber = &fiber;
        return false;
    }
    fiber.isOfferedToWaker = false;
    ThreadCarrier* taker = findBetterCarrier(fiber);
    fiber.hasFollowed = taker;
    fiber.wakerHasFollowed = false;
    if (&fiber == m_current)
        m_takerOfCurrentFiber = taker;
    return taker && &fiber != m_current && tryGive(fiber, *taker);
}

NEVER_INLINE void ThreadCarrier::endTimedRun(ThreadFiber& fiber)
{
    if (std::exchange(m_timedFiber, nullptr) == &fiber && MonotonicTime::now() - m_startOfTimedRun < 15_us)
        fiber.hasRunBriefly = fiber.isOfferedToWaker = true;
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
