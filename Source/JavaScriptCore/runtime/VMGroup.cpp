/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "VMGroup.h"

#include "AOTInstanceViews.h"
#include "AOTOwnership.h"
#include "BlockDirectoryInlines.h"
#include "CodeBlock.h"
#include "Collector.h"
#include "ConservativeRoots.h"
#include "DeferTermination.h"
#include "HelpingThreadsAssists.h"
#include "IncrementalSweeper.h"
#include "JSCInlines.h"
#include "LLIntThreads.h"
#include "LoopHolds.h"
#include "MachineStackMarker.h"
#include "OwnLastIndices.h"
#include "ThreadCarrier.h"
#include "ThreadMemory.h"
#include "ThreadScheduler.h"
#include <wtf/NumberOfCores.h>
#include <wtf/ParkingLot.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/text/AtomStringTable.h>

#if OS(LINUX)
#include <sched.h>
#endif

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

WTF_MAKE_TZONE_ALLOCATED_IMPL(VMGroup);
WTF_MAKE_TZONE_ALLOCATED_IMPL(VMGroupMember);

// See "Small heaps" in docs/Threads.md.
static constexpr size_t largestSmallHeap = 64 * MB;
static constexpr size_t smallestEden = MB;
static constexpr size_t negligibleAllocation = 256 * KB;
static constexpr size_t sizeOfEmptyProcess = 16 * MB;
// One percent of the time in pauses is worth this many percent of the memory of the process.
static constexpr double weightOfTime = 6;
static constexpr double mostSurvive = 0.5;
// What a pause does for a heap takes about as long as marking this much.
static constexpr size_t fixedCostOfHeapInMarkedBytes = 32 * KB;

static constinit thread_local VM* s_currentVM;
static constinit thread_local void* s_originOfStack;

// The group whose other threads this one has stopped.
static constinit thread_local const VMGroup* s_stoppedGroup;
static constinit thread_local unsigned s_depthOfStop;

VM* VMGroup::currentVM()
{
    return s_currentVM;
}

VM* VMGroup::exchangeCurrentVM(VM* vm)
{
    AOT::Ownership::forgetWordsOfThread();
    return std::exchange(s_currentVM, vm);
}

void VMGroup::setOriginOfCurrentStack(void* origin)
{
    s_originOfStack = origin;
}

VM& vmOfCurrentThreadSlow(VM& vm)
{
    VM* current = s_currentVM;
    // The root is the usual argument, and its thread keeps writing next to its group().
    if (current && &current->rootVM() == &vm) [[likely]]
        return *current;
    return current && (current == &vm || current->group() == vm.group()) ? *current : vm;
}

#if ENABLE(AOT)
AOT::Instance* JSGlobalObject::aotInstanceOfCurrentThreadSlow(AOT::Instance* instance)
{
    if (VM* current = s_currentVM; current && instance) [[likely]] {
        if (AOT::Instance* only = current->aotState().onlyInstance; only && only->globalObject == instance->globalObject) [[likely]]
            return only;
    }
    return AOT::findInstanceOfCurrentThread(instance);
}
#endif

extern "C" VM* SYSV_ABI llint_current_vm() REFERENCED_FROM_ASM WTF_INTERNAL;
extern "C" VM* SYSV_ABI llint_current_vm()
{
    return s_currentVM;
}

extern "C" CodeBlock* SYSV_ABI llint_code_block_of_current_thread(CallFrame*) REFERENCED_FROM_ASM WTF_INTERNAL;
extern "C" CodeBlock* SYSV_ABI llint_code_block_of_current_thread(CallFrame* callFrame)
{
    ASSERT(!ThreadLocks::holdsAny());
    VM& vm = *s_currentVM;
    CodeBlock* codeBlock = callFrame->codeBlock();
    if (codeBlock->isRunBy(vm))
        return codeBlock;
    if (CodeBlock* copy = codeBlock->copyForThread(vm.groupMember()->index())) [[likely]]
        return copy;
    return codeBlock->createCopyForThread(vm, uncheckedDowncast<JSCallee>(callFrame->jsCallee())->scope());
}

VMGroupMember::VMGroupMember(VM& vm, Ref<VMGroup>&& group)
    : ownLastIndices(makeUnique<OwnLastIndices>(&vm == &group->rootVM() ? StripedLastIndices::create() : group->rootVM().groupMember()->ownLastIndices->striped.copyRef()))
    , m_vm(vm)
    , m_group(WTF::move(group))
{
    m_group->add(*this);
    if (!m_index)
        m_group->scheduler().pool().root().attachRoot(vm, *this);
}

VMGroupMember::~VMGroupMember()
{
    if (s_currentVM == &m_vm)
        s_currentVM = nullptr;
    m_group->endDestruction(*this);
}

VMGroup::VMGroup(VM& root)
    : m_rootVM(root)
    , m_scheduler(makeUnique<ThreadScheduler>(*this))
{
}

VMGroup::~VMGroup() = default;

bool VMGroup::tryPrepareForFirstThread()
{
    ASSERT(s_currentVM == &m_rootVM);
    {
        // While there is room for it.
        Collector& collector = m_rootVM.heap.collector();
        Locker locker { *collector.m_threadLock };
        if (Options::useGC() && !collector.handWorkToThread(locker))
            return false;
    }
    m_rootVM.createCellsThatThreadsShare();
    m_sharedAtomStringTable->willBeUsedInParallel();
    m_hasThreads = true;
    m_edenIsSmall = heapIsSmall();
    // A stop is slow while threads are starting, and how many will is not known yet.
    if (!m_numberOfCollections.load())
        m_limitOfEden = WTF::numberOfProcessorCores() * smallestEden + 2 * bytesAllocatedThisCycle();
    if (!m_rootVM.heap.objectSpace().isMarking())
        updateBytesAllowedPerCycle();
    return true;
}

// The new VM counts as running until it is constructed, so no pause sees a part of it, and no collection begins or ends.
void VMGroup::add(VMGroupMember& member)
{
    Locker locker { m_lock };
    member.m_index = m_members.size() + m_membersToAdmit.size();
    if (!m_numberOfStopsOfAll) {
        m_members.append(&member);
        return;
    }
    m_membersToAdmit.append(&member);
    while (member.m_index >= m_members.size())
        m_didAdmitMembers.wait(m_lock);
}

void VMGroup::didEndStopOfAll()
{
    Locker locker { m_lock };
    if (--m_numberOfStopsOfAll || m_membersToAdmit.isEmpty())
        return;
    m_members.appendVector(std::exchange(m_membersToAdmit, { }));
    m_didAdmitMembers.notifyAll();
}

void VMGroup::didConstruct(VM& vm)
{
    if (&vm == &m_rootVM) {
        // From the start, because the collector thread destroys cells.
        m_sharedAtomStringTable = vm.atomStringTable();
        m_sharedAtomStringTable->startSharing();
        updateBytesAllowedPerCycle();
    }
    vm.groupMember()->m_isConstructed.store(true);
}

Vector<VM*, 8> VMGroup::vms()
{
    Locker locker { m_lock };
    Vector<VM*, 8> result;
    for (VMGroupMember* member : m_members) {
        if (member->m_isConstructed.load())
            result.append(&member->m_vm);
    }
    return result;
}

size_t VMGroup::sumOverHeaps(size_t (*function)(JSC::Heap&))
{
    Locker locker { m_lock };
    CheckedSize sum = 0;
    for (VMGroupMember* member : m_members) {
        if (member->m_isConstructed.load())
            sum += function(member->m_vm.heap);
    }
    return sum.hasOverflowed() ? std::numeric_limits<size_t>::max() : sum.value();
}

bool VMGroup::hasRunSinceLastCollection(const VM& vm) const
{
    return vm.groupMember()->m_hasRunSinceLastCollection;
}

bool VMGroup::currentThreadHasStoppedOthers() const
{
    return s_stoppedGroup == this;
}

// The side of the thread that stops.

constexpr bool VMGroup::isHeld(uint8_t state)
{
    return ((state & wantedForCollection) && (state & stoppedForCollection))
        || ((state & wantedForAnyChange) && (state & stoppedForAnyChange))
        || ((state & wantedForBoth) && (state & stoppedBits) == stoppedBits);
}

uint8_t VMGroup::whatMayBeDoneHere(VM& vm, WhileBlocked whileBlocked)
{
    JSC::Heap& heap = vm.heap;
    if (ThreadLocks::holdsAny() || !vm.groupMember()->m_isConstructed.load(std::memory_order_relaxed))
        return 0;
    // In a destructor or a walk of the heap, the heap is not fit for another thread to walk either.
    if (heap.mutatorState() == MutatorState::Sweeping || heap.mutatorState() == MutatorState::Collecting || heap.objectSpace().isIterating())
        return 0;
    return (heap.isDeferred() ? 0 : stoppedForCollection) | (whileBlocked == WhileBlocked::ChangeAnything ? stoppedForAnyChange : 0);
}

void VMGroup::didStop(VMGroupMember& member, uint8_t stopped)
{
    ASSERT(member.m_isRunning);
    if (member.carrier)
        member.carrier->willStop();
    member.m_isRunning = false;
    member.m_vm.heap.setHasAccessInGroup(false);
    if (member.m_state.exchangeOr(stopped) & stopperIsParked) {
        member.m_state.exchangeAnd(static_cast<uint8_t>(~stopperIsParked));
        ParkingLot::unparkAll(&member);
    }
}

void VMGroup::willRun(VMGroupMember& member)
{
    constexpr unsigned spinsBeforeParking = 64;
    for (unsigned spins = 0; ; ) {
        uint8_t state = member.m_state.load();
        if (!isHeld(state)) {
            if (member.m_state.compareExchangeWeak(state, state & ~(stoppedBits | waitsToRun | isParked)))
                break;
        } else if (!(state & waitsToRun))
            member.m_state.compareExchangeWeak(state, state | waitsToRun);
        else if (spins++ < spinsBeforeParking)
            spinLoopPause(16);
        else if (member.m_state.compareExchangeWeak(state, state | isParked))
            ParkingLot::compareAndPark(&member.m_state, state | isParked);
    }
    member.m_isRunning = true;
    member.m_threadState = nullptr;
    member.m_hasRunSinceLastCollection = true;
    member.m_vm.heap.setHasAccessInGroup(true);
}

void VMGroup::whileStopped(VM& vm, uint8_t stopped, const ScopedLambda<void()>& function)
{
    VMGroupMember& member = *vm.groupMember();
    callWithCurrentThreadState([&](CurrentThreadState& state) {
        if (s_originOfStack)
            state.stackOrigin = s_originOfStack;
        member.m_threadState = &state;
        didStop(member, stopped);
        function();
        willRun(member);
    });
}

// A stop waits for the slowest thread, and the conductor's own steps are for each heap.
Seconds VMGroup::longestQuickStop() const
{
    constexpr Seconds forEightCores = 500_us;
    // Twice this is less than patienceOfStoppedThreads, so a stop with a straggler counts as slow.
    constexpr Seconds longest = 2_ms;
    // A large heap takes the conductor longer than that, if its thread has gone to sleep.
    if (m_pausesAreRare.load(std::memory_order_relaxed))
        return longest;
    return std::clamp(forEightCores * m_numberOfCoresToStop.load(std::memory_order_relaxed) / 8, forEightCores, longest);
}

// A slow stop has usually waited for a thread that has no core. A thread that spins then keeps a core from it, and uses up its own
// time slice.
bool VMGroup::coresAreBusy() const
{
    return m_recentSlowStops.load() >= 8;
}

void VMGroup::noteLengthOfStop(Seconds length)
{
    int change = length > 2 * longestQuickStop() ? 4 : -1;
    m_recentSlowStops.store(std::clamp(m_recentSlowStops.load() + change, 0, 24));
}

// Linux often wakes two threads on one core while another is idle. The pause would wait for the second until the first gives up.
static void spinInPause([[maybe_unused]] MonotonicTime now, [[maybe_unused]] MonotonicTime& lastYield)
{
#if OS(LINUX)
    if (now - lastYield > 30_us) {
        sched_yield();
        lastYield = MonotonicTime::now();
    }
#endif
    spinLoopPause(4);
}

void VMGroup::helpWithPause(VMGroupMember& member)
{
    Seconds longestWaitForTask = 2 * longestQuickStop();
    MonotonicTime lastYield = MonotonicTime::now();
    MonotonicTime deadline = lastYield + longestQuickStop();
    for (;;) {
        uint8_t state = member.m_state.load();
        if (!(state & wantedForCollection) || !(state & stoppedForCollection))
            break;
        if (!(state & waitsToRun))
            member.m_state.compareExchangeWeak(state, state | waitsToRun);
        else if (HelpingThread::runTaskIfAny(member))
            deadline = MonotonicTime::now() + longestWaitForTask;
        else if (MonotonicTime now = MonotonicTime::now(); now < deadline)
            spinInPause(now, lastYield);
        else
            break;
    }
    member.offersHelpInPause.store(false, std::memory_order_relaxed);
}

static bool canActAsCollector(VM& vm)
{
    // Beyond the reserved zone, which is all that a mutator without threads is sure to have when it conducts.
    constexpr uintptr_t roomOnStack = 128 * KB;
    return !s_stoppedGroup && &vm == s_currentVM && std::bit_cast<uintptr_t>(currentStackPointer()) > std::bit_cast<uintptr_t>(vm.softStackLimit()) + roomOnStack;
}

void VMGroup::stopWhileWanted(VM& vm, uint8_t stopped)
{
    VMGroupMember& member = *vm.groupMember();
    bool helps = m_eachThreadHasCore.load(std::memory_order_relaxed) && !coresAreBusy()
        && Options::numberOfGCMarkers() > 1 && Options::useParallelMarkingConstraintSolver() && canActAsCollector(vm);
    member.offersHelpInPause.store(helps, std::memory_order_relaxed);
    sanitizeStackForVM(vm);
    whileStopped(vm, stopped, [&] {
        if (helps)
            helpWithPause(member);
    });
}

// The thread goes on to run native code, which moves what is in its registers and in its frames around.
static NEVER_INLINE SUPPRESS_ASAN SUPPRESS_TSAN void copyRegistersAndStack(Vector<uintptr_t>& copy, CurrentThreadState& state)
{
    auto* registers = std::bit_cast<const uintptr_t*>(state.registerState);
    constexpr size_t numberOfRegisters = sizeof(RegisterState) / sizeof(uintptr_t);
    auto* stack = static_cast<const uintptr_t*>(state.stackTop);
    size_t stackSize = static_cast<const uintptr_t*>(s_originOfStack ? s_originOfStack : state.stackOrigin) - stack;
    if (copy.capacity() > 8 * (numberOfRegisters + stackSize) + 4 * KB)
        copy.clear();
    copy.resize(numberOfRegisters + stackSize);
    uintptr_t* out = copy.mutableSpan().data();
    memcpy(out, registers, numberOfRegisters * sizeof(uintptr_t));
#if ASAN_ENABLED || TSAN_ENABLED
    for (size_t i = 0; i < stackSize; ++i)
        out[numberOfRegisters + i] = isPoisonedForConservativeScan(stack + i) ? 0 : *static_cast<const volatile uintptr_t*>(stack + i);
#else
    memcpy(out + numberOfRegisters, stack, stackSize * sizeof(uintptr_t));
#endif
}

void VMGroup::releaseAccess(VM& vm)
{
    requestCollectionIfDue(vm);
    if (rootMustConduct()) [[unlikely]]
        stopForCollectionIfNecessary(vm);
    VMGroupMember& member = *vm.groupMember();
    if (member.carrier)
        member.carrier->willBlock();
    uint8_t stopped = whatMayBeDoneHere(vm, WhileBlocked::ChangeAnything);
    if (stopped & stoppedForCollection) {
        callWithCurrentThreadState([&](CurrentThreadState& state) {
            copyRegistersAndStack(member.m_copyOfStack, state);
        });
        member.m_copyOfStackIsLive.store(true, std::memory_order_relaxed);
    }
    didStop(member, stopped);
}

void VMGroup::acquireAccess(VM& vm)
{
    VMGroupMember& member = *vm.groupMember();
    willRun(member);

    Thread& thread = Thread::currentSingleton();
    if (std::exchange(member.m_nativeThreadUID, thread.uid()) != thread.uid()) [[unlikely]] {
        member.m_stacksOfOtherNativeThreads.append({ std::exchange(member.m_nativeThread, thread), WTF::move(member.m_copyOfStack) });
        member.m_stacksOfOtherNativeThreads.removeAllMatching([&](auto& entry) {
            RefPtr other = entry.first.get();
            return !other || other == &thread;
        });
    }
    runEpilogueIfPossible(vm);
    didBlock(vm);
}

// Leaves the epilogue to the next poll or allocation.
void VMGroup::didBlock(VM& vm)
{
    if (vm.groupMember()->m_needsEpilogue && !vm.traps().needHandling(VMTraps::NeedSafepoint)) [[unlikely]]
        vm.traps().fireTrap(VMTraps::NeedSafepoint);
}

// Only for a thread that is stopped and will not return to any frame that uses a cell.
void VMGroup::forgetStack(VM& vm)
{
    vm.groupMember()->m_copyOfStackIsLive.store(false, std::memory_order_relaxed);
}

void VMGroup::forEachStackOfStoppedThread(VM& vm, const ScopedLambda<void(void* begin, void* end)>& function)
{
    VMGroupMember& member = *vm.groupMember();
    member.m_stackWasScannedInPause = true;
    auto scanCopy = [&](Vector<uintptr_t>& copy) {
        function(copy.mutableSpan().data(), copy.mutableSpan().data() + copy.size());
    };
    if (CurrentThreadState* state = member.m_threadState) {
        function(state->registerState, std::bit_cast<uintptr_t*>(state->registerState) + sizeof(RegisterState) / sizeof(uintptr_t));
        function(state->stackTop, state->stackOrigin);
    } else if (member.m_copyOfStackIsLive.load(std::memory_order_relaxed))
        scanCopy(member.m_copyOfStack);
    for (auto& entry : member.m_stacksOfOtherNativeThreads)
        scanCopy(entry.second);
    if (member.carrier)
        member.carrier->scanOtherStacks(function);
}

void VMGroup::forEachStackOfCurrentThread(const ScopedLambda<void(void* begin, void* end)>& function)
{
    callWithCurrentThreadState([&](CurrentThreadState& state) {
        function(state.registerState, std::bit_cast<uintptr_t*>(state.registerState) + sizeof(RegisterState) / sizeof(uintptr_t));
        function(state.stackTop, s_originOfStack ? s_originOfStack : state.stackOrigin);
    });
}

bool VMGroup::isAskedToStop(const VM& vm)
{
    return vm.groupMember()->m_state.loadRelaxed() & wantedBits;
}

// Destroys what has died since the last collection, and lets other heaps have the empty blocks beyond the given size.
static void giveBackSurplus(VM& vm, size_t emptyBytesToKeep)
{
    DeferGCForAWhile deferGC(vm);
    MarkedSpace& space = vm.heap.objectSpace();
    size_t emptyBytes = 0;
    for (BlockDirectory* directory = space.firstDirectory(); directory; directory = directory->nextDirectory()) {
        for (unsigned cursor = 0; MarkedBlock::Handle* block = directory->findBlockToSweep(cursor); ++cursor) {
            if (directory->destruction() != DoesNotNeedDestruction || block->isEmpty())
                block->sweep(nullptr);
            if (block->isEmpty() && (emptyBytes += MarkedBlock::blockSize) > emptyBytesToKeep)
                space.freeBlock(block);
            else
                directory->didFinishUsingBlock(block);
        }
    }
}

void VMGroup::runEpilogueIfPossible(VM& vm)
{
    VMGroupMember& member = *vm.groupMember();
    if (!member.m_needsEpilogue || !whatMayBeDoneHere(vm, WhileBlocked::Collect)) [[likely]]
        return;
    member.m_needsEpilogue = false;
    if (member.memory && member.hasGarbage())
        member.memory->scheduleRelease();
    vm.heap.runCollectionEpilogueOfOwnThread();
    if (std::exchange(member.m_wasAheadOfShare, false))
        giveBackSurplus(vm, member.m_emptyBytesToKeep);
}

bool VMGroup::stopAtPoll(VM& vm)
{
    VMGroupMember& member = *vm.groupMember();
    uint8_t stopped = whatMayBeDoneHere(vm, WhileBlocked::ChangeAnything);
    if (isHeld(member.m_state.load() | stopped))
        stopWhileWanted(vm, stopped);
    stopForCollectionIfNecessary(vm);
    return vm.didSynchronizeWithOtherThreads() && !(member.m_state.load() & wantedBits) && !ThreadCarrier::shouldTrapAgain(vm);
}

// Well before the headroom is used up, which would stop all threads until marking is complete.
size_t VMGroup::goalOfMarking(size_t bytesToMark, bool threadsHaveTimeToSpare) const
{
    double endOfHeadroom = bytesAllowedWithoutLimitOfEden() * Options::concurrentGCMaxHeadroom();
    if (m_servesEvents) {
        // Timers start most of these collections, long before eden is full.
        double eden = bytesAllocatedThisCycle();
        double room = std::max({ bytesToMark * 0.5, eden * 0.75, m_rootVM.heap.m_sizeAfterLastCollect / 8.0, 16.0 * MB });
        // Saturated threads use all the room they get. Others only use what they need to mark while idle.
        if (threadsHaveTimeToSpare)
            room *= 2;
        return eden + std::min(room, (std::max(endOfHeadroom, eden * Options::concurrentGCMaxHeadroom()) - eden) * 7 / 8);
    }
    // A full collection starts early, to leave room for what is allocated while it marks.
    size_t eden = (3 * bytesAllowedPerCycle() + std::min(m_limitOfEden, bytesAllowedWithoutLimitOfEden())) / 4;
    return std::min<double>(eden + std::max<size_t>(eden / 8, 16 * MB), (eden + endOfHeadroom) / 2);
}

void VMGroup::decideWhetherEventsAreServed()
{
    constexpr size_t fewestEvents = 32;
    constexpr Seconds longestTimeBetweenEvents = 20_ms;
    for (VMGroupMember* member : m_members)
        m_numberOfEvents += std::exchange(member->numberOfEvents, 0);
    if (m_numberOfEvents >= fewestEvents) {
        // A server may have been idle for hours before these came.
        Seconds time = std::min(m_startOfPause - std::exchange(m_startOfCountOfEvents, m_startOfPause), 10_s);
        if (time < longestTimeBetweenEvents * std::exchange(m_numberOfEvents, 0))
            m_endOfServingEvents = m_startOfPause + 5_s;
    }
    bool servesEvents = m_hasThreads && m_startOfPause < m_endOfServingEvents;
    if (!m_lengthOfEarlierPauses) {
        if (servesEvents)
            noteUseOfCores();
        m_isBusyServer = servesEvents && m_coresAreUsed;
    }
    m_servesEvents = servesEvents && !m_isBusyServer;
}

// Marking in idle time makes the answers of a server faster until it has little of that, and takes more time than a few helpers would.
void VMGroup::noteUseOfCores()
{
    constexpr Seconds timeBetweenLooks = 1_s;
    constexpr double partThatLeavesIdleTime = 0.6;
    constexpr double partThatIsBusy = 0.7;
    // A longer time says little about the load of now.
    constexpr Seconds longestTime = 10_s;
    Seconds time = m_lastCPUTime ? m_startOfPause - m_lastCPUTime->cpuTime : Seconds::infinity();
    if (time < timeBetweenLooks)
        return;
    auto now = CPUTime::get();
    if (now && time < longestTime) {
        double part = now->percentageCPUUsageSince(*m_lastCPUTime) / 100 / WTF::numberOfProcessorCores();
        m_coresAreUsed = part > (m_coresAreUsed ? partThatLeavesIdleTime : partThatIsBusy);
    }
    m_lastCPUTime = now;
}

bool VMGroup::canAssistHere(VM& vm)
{
    return vm.heap.collector().m_helpingThreads->assists().isOpen() && !vm.groupMember()->m_needsEpilogue && !isAskedToStop(vm)
        && whatMayBeDoneHere(vm, WhileBlocked::Collect) && canActAsCollector(vm);
}

static constexpr Seconds longestSilenceOfAllocatingThread = 15_ms;

bool VMGroup::markWhileIdle(VM& vm)
{
    VMGroupMember& member = *vm.groupMember();
    if (!member.m_isRunning || !vm.heap.objectSpace().isMarking() || !m_servesEvents || !canAssistHere(vm))
        return false;
    // The core of any other thread has been given to a helper.
    if (MonotonicTime::now() - member.m_timeOfLastReport.load(std::memory_order_relaxed) > longestSilenceOfAllocatingThread)
        return false;

    auto& assists = vm.heap.collector().m_helpingThreads->assists();
    bool didMark = assists.assist(vm, vm.heap.totalBytesAllocatedThisCycle(), HelpingThreads::Assists::IsIdle::Yes);
    member.m_timeOfLastAllocation.store(MonotonicTime::now(), std::memory_order_relaxed);
    if (!assists.tryBecomeConductor())
        return didMark;
    conductPause(vm);
    runEpilogueIfPossible(vm);
    return true;
}

void VMGroup::stopForCollectionIfNecessary(VM& vm)
{
    VMGroupMember& member = *vm.groupMember();
    if (member.m_isRunning && std::exchange(member.m_mayAssist, false) && canAssistHere(vm)) [[unlikely]] {
        auto& assists = vm.heap.collector().m_helpingThreads->assists();
        assists.assist(vm, vm.heap.totalBytesAllocatedThisCycle(), HelpingThreads::Assists::IsIdle::No);
        if (assists.tryBecomeConductor())
            conductPause(vm);
    }

    // Not running, this is another thread in actAsEachVM() or an embedder that has not acquired access.
    if (!member.m_isRunning)
        return;
    bool canWait = !(member.m_needsEpilogue || member.m_shouldCollect || member.m_bytesNotPaced || (member.m_state.loadRelaxed() & wantedForCollection) || rootMustConduct());
    if (canWait && !member.m_sweepIsDue)
        return;
    if (!whatMayBeDoneHere(vm, WhileBlocked::Collect)) {
        if (!canWait && !vm.traps().needHandling(VMTraps::NeedSafepoint) && !vm.heap.isDeferred())
            vm.traps().fireTrap(VMTraps::NeedSafepoint);
        return;
    }
    // Dead cells are destroyed before the next pause is joined, however quickly collections follow each other.
    runEpilogueIfPossible(vm);
    paceAllocation(vm);
    if (std::exchange(member.m_shouldCollect, false))
        startCollection(vm);
    if (rootMustConduct() && !member.m_needsEpilogue) [[unlikely]] {
        sanitizeStackForVM(vm);
        whileStopped(vm, stoppedForCollection, [&] {
            conductInStoppedRoot();
        });
    }
    if (!member.m_needsEpilogue && (member.m_state.load() & wantedForCollection))
        stopWhileWanted(vm, stoppedForCollection);
    runEpilogueIfPossible(vm);
    if (member.m_sweepIsDue)
        sweepForAWhile(vm);
}

// A thread that never waits does this while it allocates, for a tenth of the time. All of a large heap takes hundreds of milliseconds.
void VMGroup::sweepForAWhile(VM& vm)
{
    VMGroupMember& member = *vm.groupMember();
    vm.heap.assertIsAccessHolder();
    DeferGCForAWhile deferGC(vm);
    MarkedSpace& space = vm.heap.objectSpace();
    member.m_sweepIsDue = false;
    MonotonicTime start = MonotonicTime::now();
    Seconds slice = 200_us;
    if (member.m_timeToSweep == MonotonicTime::infinity()) {
        member.m_directoryToSweep = space.firstDirectory();
        member.m_blockToSweep = 0;
        member.m_collectionsBeforeSweep = m_numberOfCollections.load();
    } else // One that allocates little gets here less often.
        slice = std::min(slice + (start - member.m_timeToSweep) / 9, 2_ms);

    // A collection does not send this back to the start, or it might never get to the end.
    while (BlockDirectory* directory = member.m_directoryToSweep) {
        MarkedBlock::Handle* block = directory->findBlockToSweep(member.m_blockToSweep);
        if (!block) {
            member.m_directoryToSweep = directory->nextDirectory();
            member.m_blockToSweep = 0;
            continue;
        }
        block->sweep(nullptr);
        if (block->isEmpty())
            space.freeBlock(block);
        else {
            block->shrink();
            directory->didFinishUsingBlock(block);
        }
        if (MonotonicTime now = MonotonicTime::now(); now - start >= slice) {
            member.m_timeToSweep = now + 9 * (now - start);
            return;
        }
    }
    member.m_timeToSweep = MonotonicTime::infinity();
    if (m_numberOfCollections.load() == member.m_collectionsBeforeSweep)
        member.m_hasGarbage.store(false);
    vm.heap.freeEmptyBlocks();
}

void VMGroup::sweepWhileIdle(VM& vm, const ScopedLambda<bool()>& hasOtherWork)
{
    SuspendLocksScope suspendLocks;
    VMGroupMember& member = *vm.groupMember();
    if (!whatMayBeDoneHere(vm, WhileBlocked::Collect) || !member.m_hasGarbage.exchange(false))
        return;
    IncrementalSweeper& sweeper = vm.heap.sweeper();
    sweeper.startSweeping(vm.heap);
    do {
        if (hasOtherWork()) {
            member.m_hasGarbage.store(true);
            return;
        }
        stopAtPoll(vm);
    } while (sweeper.sweepAndFreeNextBlock(vm));
    sweeper.stopSweeping();
    member.m_timeToSweep = MonotonicTime::infinity();
    member.m_sweepIsDue = false;
    member.m_timeToRestartSweeper = { };
    vm.heap.releaseMemoryOfIdleThread();
    if (member.memory)
        member.memory->scheduleRelease();
}

// The side of whoever stops the threads.

static constexpr Seconds patienceOfStoppedThreads = 5_ms;

void VMGroup::ask(const Members& members, uint8_t wanted)
{
    auto hasStopped = [&](VMGroupMember* member) {
        return isHeld((member->m_state.load() & stoppedBits) | wanted);
    };
    auto interrupt = [&](VMGroupMember* member) {
        // One that is being constructed releases access at the end of that.
        if (!hasStopped(member) && member->m_isConstructed.load())
            member->m_vm.traps().fireTrap(VMTraps::NeedSafepoint);
    };

    bool eachThreadHasCore = false;
    if (wanted == wantedForCollection) {
        int running = std::ranges::count_if(members, [](VMGroupMember* member) {
            uint8_t state = member->m_state.load();
            return !(state & stoppedBits) || (state & waitsToRun);
        });
        eachThreadHasCore = running < WTF::numberOfProcessorCores();
        m_numberOfCoresToStop.store(eachThreadHasCore ? running : 0, std::memory_order_relaxed);
        m_eachThreadHasCore.store(eachThreadHasCore, std::memory_order_relaxed);
    }
    for (VMGroupMember* member : members)
        member->m_state.exchangeOr(wanted);

    // A trap in compiled code changes the protection of a page twice, and each time interrupts every core that the process is
    // on. A thread that allocates stops without one when it needs its next block.
    Members allocating;
    MonotonicTime now = MonotonicTime::now();
    for (VMGroupMember* member : members) {
        if (eachThreadHasCore && Options::runsCompiledImage() && now - member->m_timeOfLastReport.load(std::memory_order_relaxed) < 1_ms)
            allocating.append(member);
        else
            interrupt(member);
    }
    MonotonicTime deadline = now + std::min(25_us * allocating.size(), 200_us);
    for (VMGroupMember* member : allocating) {
        while (!hasStopped(member) && MonotonicTime::now() < deadline)
            spinLoopPause(4);
        interrupt(member);
    }
}

// Returns the threads that have not stopped, once none has for the given time.
auto VMGroup::waitFor(const Members& members, uint8_t wanted, Seconds patience) -> Members
{
    auto hasStopped = [&](VMGroupMember* member) {
        return isHeld((member->m_state.load() & stoppedBits) | wanted);
    };
    Members late = members;
    late.removeAllMatching(hasStopped);
    for (unsigned spins = 0; spins < 128 && !late.isEmpty(); ++spins) {
        spinLoopPause(16);
        while (!late.isEmpty() && hasStopped(late.last()))
            late.removeLast();
    }

    MonotonicTime deadline = MonotonicTime::now() + patience;
    while (!late.isEmpty()) {
        VMGroupMember* member = late.last();
        ParkingLot::parkConditionally(member, [&] {
            member->m_state.exchangeOr(stopperIsParked);
            return !hasStopped(member);
        }, [] { }, deadline);
        MonotonicTime now = MonotonicTime::now();
        if (late.removeAllMatching(hasStopped))
            deadline = now + patience;
        else if (now >= deadline)
            break;
    }
    return late;
}

// With a turn, the thread is running from now on, even before it gets a core, and the next stop has to wait for it. Returns
// whether the thread was waiting.
bool VMGroup::letGo(VMGroupMember& member, uint8_t wanted, GiveTurn giveTurn)
{
    for (;;) {
        uint8_t state = member.m_state.load();
        uint8_t newState = state & ~wanted;
        bool wakes = (state & waitsToRun) && !isHeld(newState);
        if (wakes)
            newState &= ~(giveTurn == GiveTurn::Yes ? stoppedBits | waitsToRun | isParked : isParked);
        if (!member.m_state.compareExchangeWeak(state, newState))
            continue;
        if (wakes && (state & isParked))
            ParkingLot::unparkOne(&member.m_state);
        return wakes;
    }
}

// A thread can be out of reach for any time: in a regular expression, in WebAssembly, or in a system call that has no
// BlockingScope, perhaps waiting for one of the stopped threads. So the others do not wait for such stragglers. They are
// gathered first, and are themselves let go if the rest of them takes too long.
bool VMGroup::stopThreads(uint8_t wanted, VMGroupMember* self, Members& stopped)
{
    constexpr Seconds maximumPatienceOfStragglers = 10_s;
    Seconds patienceOfStragglers = 20_ms;
    Members stragglers;
    auto letGoOfAllBut = [&](const Members& members, const Members& kept) {
        for (VMGroupMember* member : members) {
            if (!kept.contains(member))
                letGo(*member, wanted, GiveTurn::No);
        }
    };

    for (;;) {
        {
            Locker locker { m_lock };
            ++m_numberOfStopsOfAll;
            stopped = m_members;
        }
        stopped.removeFirst(self);
        ask(stopped, wanted);
        Members late = waitFor(stopped, wanted, patienceOfStoppedThreads);
        if (late.isEmpty())
            return true;
        stragglers.appendVector(late);
        if (wanted == wantedForCollection && !m_collectorWaitsForStragglers.exchange(true))
            m_rootVM.heap.collector().willWaitForStragglers();
        letGoOfAllBut(stopped, stragglers);
        didEndStopOfAll();

        while (!(late = waitFor(stragglers, wanted, stragglers.size() == 1 ? 250_ms : patienceOfStragglers)).isEmpty()) {
            // The straggler may be waiting for m_stopperLock, with collections deferred.
            if (wanted == wantedForBoth && m_numberOfWaitingStoppers.load()) {
                letGoOfAllBut(stragglers, { });
                return false;
            }
            if (late.size() == stragglers.size())
                continue;
            letGoOfAllBut(stragglers, late);
            stragglers = late;
            patienceOfStragglers = std::min(patienceOfStragglers * 2, maximumPatienceOfStragglers);
        }
    }
}

bool VMGroup::resumeThreads(Members& stopped, uint8_t wanted, GiveTurn giveTurn)
{
    didEndStopOfAll();
    bool anyWasWaiting = false;
    for (VMGroupMember* member : stopped)
        anyWasWaiting |= letGo(*member, wanted, giveTurn);
    stopped.shrink(0);
    return anyWasWaiting;
}

// The collector can have its pauses until this returns, and afterwards only where the caller lets it.
void VMGroup::stopOtherThreads(VM& vm, uint8_t wanted) WTF_IGNORES_THREAD_SAFETY_ANALYSIS
{
    if (currentThreadHasStoppedOthers()) {
        ++s_depthOfStop;
        return;
    }
    RELEASE_ASSERT(!s_stoppedGroup);
    if (&vm == s_currentVM && isRunning(vm))
        requestCollectionIfDue(vm);

    if (m_hasThreads && !m_isBeingDestroyed) {
        RELEASE_ASSERT(&vm == s_currentVM && isRunning(vm));
        SuspendLocksScope suspendLocks;
        // Whatever the caller is in the middle of, it has to let those go first that are ahead of it.
        whileStopped(vm, whatMayBeDoneHere(vm, WhileBlocked::Collect) | stoppedForAnyChange, [&]() WTF_IGNORES_THREAD_SAFETY_ANALYSIS {
            for (;;) {
                ++m_numberOfWaitingStoppers;
                m_stopperLock.lock();
                --m_numberOfWaitingStoppers;
                while ((m_startOfStop = MonotonicTime::now()) < m_earliestNextStop)
                    Thread::yield();
                if (stopThreads(wanted, vm.groupMember(), m_stoppedByThread))
                    break;
                m_stopperLock.unlockFairly();
            }
        });
        m_wantedByStopper = wanted;
        LoopHolds::didStopOtherThreads();
    }
    s_stoppedGroup = this;
}

void VMGroup::resumeOtherThreads() WTF_IGNORES_THREAD_SAFETY_ANALYSIS
{
    ASSERT(currentThreadHasStoppedOthers());
    if (s_depthOfStop) {
        --s_depthOfStop;
        return;
    }
    s_stoppedGroup = nullptr;
    uint8_t wanted = std::exchange(m_wantedByStopper, 0);
    if (!wanted)
        return;
    dataLogLnIf(Options::logGC(), "[Threads: one stopped the others for ", (MonotonicTime::now() - m_startOfStop).milliseconds(), "ms]");
    // However often they are stopped, the others get about half of the time.
    if (resumeThreads(m_stoppedByThread, wanted, GiveTurn::Yes)) {
        MonotonicTime now = MonotonicTime::now();
        m_earliestNextStop = now + std::min(now - m_startOfStop, 200_us);
    }
    m_stopperLock.unlock();
}

StopOtherThreadsScope::StopOtherThreadsScope(VM& vm)
    : m_group(vm.group())
{
    if (m_group)
        m_group->stopOtherThreads(vm, VMGroup::wantedForAnyChange);
}

StopOtherThreadsScope::~StopOtherThreadsScope()
{
    if (m_group)
        m_group->resumeOtherThreads();
}

void VMGroup::runWithOtherThreadsStopped(VM& vm, const ScopedLambda<void()>& function)
{
    StopOtherThreadsScope stopOtherThreads { vm };
    DeferGCForAWhile deferGC(vm);
    function();
}

void VMGroup::actAsEachVM(const ScopedLambda<void(VM&)>& function)
{
    RELEASE_ASSERT(currentThreadHasStoppedOthers());
    VM* self = s_currentVM;
    if (m_isBeingDestroyed) {
        function(*self);
        return;
    }
    DeferGCForAWhile deferOwnGC(self ? *self : m_rootVM);
    for (VMGroupMember* member : m_members) {
        VM& vm = member->m_vm;
        SetForScope actAsVM { s_currentVM, &vm };
        bool hadAccess = vm.heap.hasAccess();
        if (!hadAccess)
            vm.heap.setHasAccessInGroup(true);
        {
            DeferGCForAWhile deferGC(vm);
            function(vm);
        }
        if (!hadAccess)
            vm.heap.setHasAccessInGroup(false);
        member->m_hasRunSinceLastCollection = true;
    }
}

// Collection.

// A thread that has done little since the last collection may only have been waiting for a core.
static constexpr Seconds longestWaitForCore = 100_ms;

size_t VMGroup::numberOfAllocatingCores() const
{
    return std::min<size_t>(WTF::numberOfProcessorCores(), std::ranges::count_if(m_members, [&](VMGroupMember* member) {
        return m_startOfPause - member->m_lastSeenAllocating < longestWaitForCore;
    }));
}

size_t VMGroup::numberOfThreadsThatWereRunning() const
{
    return std::ranges::count_if(m_members, [](VMGroupMember* member) {
        return member->m_bytesReported || (member->m_state.loadRelaxed() & waitsToRun);
    });
}

// One that has only just blocked is likely to be in a system call that keeps its core.
std::pair<size_t, size_t> VMGroup::countThreadsThatAllocate()
{
    MonotonicTime now = MonotonicTime::now();
    size_t running = 0;
    size_t blocked = 0;
    Locker locker { m_lock };
    for (VMGroupMember* member : m_members) {
        uint8_t state = member->m_state.loadRelaxed();
        Seconds silence = now - member->m_timeOfLastReport.load(std::memory_order_relaxed);
        if ((state & stoppedBits) && !(state & waitsToRun))
            blocked += silence < 3_ms;
        else
            running += silence < longestSilenceOfAllocatingThread;
    }
    return { running, blocked };
}

// A thread that was allocating a moment ago and has fallen silent is likely to be in a page fault, in a long operation or without
// its core. The others would wait for it.
bool VMGroup::someThreadMayBeSlowToStop()
{
    if (!m_pausesAreRare.load(std::memory_order_relaxed))
        return false;
    MonotonicTime now = MonotonicTime::now();
    Locker locker { m_lock };
    return std::ranges::any_of(m_members, [&](VMGroupMember* member) {
        Seconds silence = now - member->m_timeOfLastAllocation.load(std::memory_order_relaxed);
        return !(member->m_state.loadRelaxed() & stoppedForCollection) && silence > 300_us && silence < patienceOfStoppedThreads;
    });
}

bool VMGroup::heapIsSmall() const
{
    return m_hasThreads && m_rootVM.heap.m_sizeAfterLastFullCollect <= largestSmallHeap && m_rootVM.heap.m_sizeAfterLastCollect <= 2 * largestSmallHeap;
}

bool VMGroup::mostOfEdenSurvives() const
{
    return m_survivalRates[0] > mostSurvive;
}

size_t VMGroup::bytesExpectedToBeMarked(CollectionScope scope) const
{
    size_t young = mostOfEdenSurvives() ? bytesAllocatedThisCycle() * m_survivalRates[0] : m_bytesMarkedByLastEden;
    if (scope == CollectionScope::Eden)
        return young;
    size_t alive = m_rootVM.heap.m_sizeAfterLastFullCollect;
    double partThatSurvives = alive ? 1 - m_partOfPromotedThatDies : 1;
    return young + alive + m_bytesPromotedSinceFullCollection * partThatSurvives;
}

// The first collection may be a full one, but it finds no old cells.
bool VMGroup::lastCollectionWasOfYoungCells() const
{
    return m_rootVM.heap.lastCollectionScope() == CollectionScope::Eden || (!m_numberOfCollections.load() && m_hasThreads && !m_rootVM.heap.collector().m_currentRequest.scope);
}

void VMGroup::noteSurvivors()
{
    JSC::Heap& rootHeap = m_rootVM.heap;
    size_t size = rootHeap.m_sizeAfterLastCollect;
    size_t sizeBefore = std::exchange(m_sizeAfterLastCollection, size);
    if (lastCollectionWasOfYoungCells()) {
        m_bytesMarkedByLastEden = 0;
        for (VMGroupMember* member : m_members)
            m_bytesMarkedByLastEden += member->m_vm.heap.m_oldGenerationCellBytes - member->m_sizeAfterLastCollection;
        if (rootHeap.lastCollectionScope() == CollectionScope::Eden)
            m_bytesPromotedSinceFullCollection += size - std::min(sizeBefore, size);
        if (m_lengthOfEarlierPauses)
            m_bytesAllocatedPerByteMarked = static_cast<double>(bytesAllocatedThisCycle() - m_bytesAllocatedBeforeMarking) / std::max(m_bytesMarkedByLastEden, smallestEden);
        // The first collection marks everything too.
        if (!sizeBefore)
            m_lengthOfFullCollection = rootHeap.collector().m_afterGC - rootHeap.collector().m_beforeGC;
        return;
    }
    m_oldBytesFreedByLastFullCollection = sizeBefore - std::min(sizeBefore, size);
    if (double promoted = std::exchange(m_bytesPromotedSinceFullCollection, 0))
        m_partOfPromotedThatDies = std::clamp(m_oldBytesFreedByLastFullCollection / promoted, 0.125, 1.0);
    m_lengthOfFullCollection = rootHeap.lastFullGCLength();
    m_endOfLastFullCollection = MonotonicTime::now();
}

// Where much survives, a small eden saves little memory. It promotes cells that would have died, and so brings full collections forward.
void VMGroup::decideOnSmallEden()
{
    JSC::Heap& rootHeap = m_rootVM.heap;
    bool beganWithThreads = std::exchange(m_cycleBeganWithThreads, m_hasThreads);
    if (lastCollectionWasOfYoungCells()) {
        double rate = static_cast<double>(m_bytesMarkedByLastEden) / std::max(bytesAllocatedThisCycle(), smallestEden);
        m_mostOfLastEdenSurvived = rate > mostSurvive;
        if (beganWithThreads)
            m_survivalRates = { rate, m_survivalRates[0] };
    } else
        m_mostOfLastEdenSurvived = false;
    // A heap that is built up and dropped again and again would go back to a small eden each time.
    if (rootHeap.m_sizeAfterLastCollect > largestSmallHeap)
        m_earliestSmallEden = m_startOfPause + 5_s;
    bool muchSurvives = m_survivalRates[0] > mostSurvive || std::ranges::min(m_survivalRates) > 0.25;
    m_edenIsSmall = m_hasThreads && !muchSurvives && m_startOfPause >= m_earliestSmallEden;
    m_pausesAreRare.store(m_hasThreads && !m_edenIsSmall);
}

// Cells that live long are marked once whatever the size of eden, and come from all of the cycle. Cells that were merely in use at
// the time come from its end. An allocator goes through its blocks in order, so the first half of them tells the two apart.
void VMGroup::sampleEden()
{
    constexpr size_t blocksToLookAt = 48;
    if (!m_edenIsSmall || m_bytesMarkedByLastEden < m_members.size() * fixedCostOfHeapInMarkedBytes / 2)
        return;
    VMGroupMember* member = nullptr;
    for (size_t i = 0; i < m_members.size() && (!member || member->m_bytesReported < negligibleAllocation); ++i)
        member = m_members[(m_numberOfCollections.load() + i) % m_members.size()];

    SampleOfEden sample;
    size_t stride = member->m_bytesReported / MarkedBlock::blockSize / blocksToLookAt + 1;
    size_t position = 0;
    double room = 0;
    double roomInSample = 0;
    for (BlockDirectory* directory = member->m_vm.heap.objectSpace().firstDirectory(); directory; directory = directory->nextDirectory()) {
        directory->assertMayAccessBitsUnlocked();
        size_t count = directory->edenBitsView().bitCount();
        if (count < 2)
            continue;
        size_t number = 0;
        directory->forEachBlock([&](MarkedBlock::Handle* block) {
            directory->assertMayAccessBitsUnlocked();
            if (!directory->isEden(block))
                return;
            bool isInFirstHalf = number++ < count / 2;
            if (position++ % stride)
                return;
            size_t marked = block->size();
            room += MarkedBlock::payloadSize - marked;
            if (!isInFirstHalf)
                return;
            roomInSample += MarkedBlock::payloadSize - marked;
            sample.bytesMarked += marked;
            sample.blocks.append(&block->block());
        });
    }
    if (!roomInSample)
        return;
    sample.member = member;
    // For each byte, since the thread goes on allocating while marking is concurrent.
    sample.scale = stride * room / roomInSample / (member->m_bytesReported + 1);
    m_sampleOfEden = WTF::move(sample);
}

// No block of eden is freed before the epilogue.
void VMGroup::evaluateSampleOfEden()
{
    SampleOfEden sample = std::exchange(m_sampleOfEden, { });
    if (!sample.member || m_rootVM.heap.lastCollectionScope() != CollectionScope::Eden)
        return;
    double marked = 0;
    for (MarkedBlock* block : sample.blocks)
        marked += block->handle().size();
    constexpr double decay = 0.875;
    m_recentLongLivedSurvivors = m_recentLongLivedSurvivors * decay + (marked - sample.bytesMarked) * sample.scale * sample.member->m_bytesReported;
    m_recentSurvivors = m_recentSurvivors * decay + sample.member->m_vm.heap.m_oldGenerationCellBytes - sample.member->m_sizeAfterLastCollection + 1;
}

// The part of the pauses that a larger eden would save, as the bytes that the threads allocate in that time.
double VMGroup::avoidableCostOfPauses(Seconds paused, Seconds running)
{
    double fixed = m_members.size() * fixedCostOfHeapInMarkedBytes;
    double survivors = m_bytesMarkedByLastEden;
    double shortLived = survivors * std::clamp(1 - m_recentLongLivedSurvivors / m_recentSurvivors, 0.0, 1.0);
    Seconds perByte = paused / (fixed + survivors);
    // It also takes a full collection to get rid of them.
    Seconds avoidable = perByte * (fixed + 2 * shortLived);
    Seconds unavoidable = running + perByte * (survivors - shortLived);

    // The heaps keep the memory of their largest eden, so one slow pause must not set its size.
    if (m_rootVM.heap.lastCollectionScope() == CollectionScope::Eden) {
        std::ranges::rotate(m_recentCostsOfPauses, m_recentCostsOfPauses.begin() + 1);
        m_recentCostsOfPauses.back() = std::min(bytesAllocatedThisCycle(), m_limitOfEden) * (avoidable / unavoidable);
    }
    auto costs = m_recentCostsOfPauses;
    std::ranges::sort(costs);
    return costs[costs.size() / 2];
}

// The size E for which (1 + cost / E) ^ weightOfTime * (memory + E) is least.
static double balancedSizeOfEden(double cost, double memory)
{
    double half = (weightOfTime - 1) * cost / 2;
    return half + std::sqrt(half * half + weightOfTime * cost * memory);
}

// A pause stops every thread and has some work for every heap. The threads get to allocate as much between two collections as
// makes the pauses a small part of the time, up to a limit for each of them.
void VMGroup::updateBytesForThreads(double costOfPausesInBytes)
{
    constexpr double runningTimePerPausedTime = 30;
    constexpr size_t limitPerHeap = 256 * KB;
    JSC::Heap& rootHeap = m_rootVM.heap;
    size_t limitPerThread = std::min<size_t>(Options::maxEdenSizePerJSThread(), 4 * rootHeap.m_minBytesPerCycle);
    size_t cores = m_hasThreads ? numberOfAllocatingCores() : 0;
    double limit = (m_members.size() - 1) * limitPerHeap;
    // The first gets no more than makes up for the second heap that its pauses have to look at.
    if (cores)
        limit += std::min<size_t>(limitPerThread, 4 * MB) + (cores - 1) * limitPerThread;
    m_mostBytesForThreads = limit;

    double wanted = costOfPausesInBytes * runningTimePerPausedTime;
    if (m_edenIsSmall) {
        // The old generation has about as much again in holes and in strings that are too short to be reported.
        double otherMemory = sizeOfEmptyProcess + 2.0 * rootHeap.m_sizeAfterLastCollect;
        wanted = std::min(balancedSizeOfEden(costOfPausesInBytes, otherMemory), 2.0 * m_limitOfEden);
        // Beyond this, page faults and cache misses take about what fewer pauses save.
        if (!coresAreBusy())
            wanted = std::min(wanted, otherMemory);
        limit = std::max<double>(limit, rootHeap.m_maxEdenSize);
        // The memory for what was allocated during concurrent marking has been taken already.
        if (m_lengthOfEarlierPauses && bytesAllocatedThisCycle() > bytesAllowedPerCycle())
            m_bytesForThreads = std::max(m_bytesForThreads, std::min<size_t>(bytesAllocatedThisCycle() - bytesAllowedPerCycle(), 0.75 * limit));
    }
    m_bytesForThreads = std::min((3 * m_bytesForThreads + std::min(wanted, limit)) / 4, limit);
}

// Heap lets eden grow to a multiple of the old generation. Cells do not move, so what dies there stays resident as holes between
// the survivors. Those are marked once however often eden is collected, so a smaller one costs little more than its pauses.
void VMGroup::updateLimitOfEden(double costOfPausesInBytes, double costOfMarkingInBytes)
{
    constexpr double runningTimePerPausedTime = 10;
    constexpr double partOfHeap = 0.125;

    JSC::Heap& rootHeap = m_rootVM.heap;
    size_t size = rootHeap.m_sizeAfterLastCollect;
    if (rootHeap.lastCollectionScope() == CollectionScope::Eden)
        m_costOfEdenPausesInBytes = (3 * m_costOfEdenPausesInBytes + std::min<double>(costOfPausesInBytes, size)) / 4;
    size_t smallestLimit = std::min<size_t>(32 * MB, rootHeap.memoryLimitForGrowth() / 32);
    if (m_edenIsSmall) {
        // Eden grows until no more than an eighth of it survives. One burst of survivors does not count.
        size_t forSurvivors = m_survivalRates[0] ? 8 * m_bytesMarkedByLastEden * (std::ranges::min(m_survivalRates) / m_survivalRates[0]) : 0;
        size_t limit = std::max({ smallestEden, numberOfAllocatingCores() * smallestEden, size / 4, forSurvivors });
        m_limitOfEden = std::max(std::min(limit, smallestLimit), m_bytesForThreads);
        return;
    }
    // Where cells die old, the heap has that much room anyway, and a smaller eden would only promote more of them.
    m_limitOfEden = std::max({ smallestLimit, m_bytesForThreads, m_oldBytesFreedByLastFullCollection, static_cast<size_t>(std::max(size * partOfHeap, m_costOfEdenPausesInBytes * runningTimePerPausedTime)) });
    // Without spare cores, the threads pay for marking themselves. Most of it is for cells that live long, which no size of eden saves,
    // so that only gets them their shares on top.
    constexpr double runningTimePerMarkingTime = 30;
    constexpr double largestPartOfHeap = 0.2;
    if (HelpingThreads::Assists::leavesFewCores(numberOfAllocatingCores()))
        m_limitOfEden = std::max<size_t>(m_limitOfEden, std::min({ costOfMarkingInBytes * runningTimePerMarkingTime, m_bytesForThreads + size * partOfHeap, size * largestPartOfHeap }));
}

// No heap can use the blocks of another, so a thread that gets ahead of the rest for a moment does not get all that they leave.
void VMGroup::updateSharesOfEden()
{
    double total = 1;
    for (VMGroupMember* member : m_members)
        total += member->m_averageBytesPerCycle;
    double equalPart = 1.0 / std::max<size_t>(numberOfAllocatingCores(), 1);
    bool threadsTakeTurns = !m_eachThreadHasCore.load(std::memory_order_relaxed) || coresAreBusy();
    for (VMGroupMember* member : m_members) {
        double part = std::max(equalPart, member->m_averageBytesPerCycle / total);
        member->m_shareOfEden = 1.25 * (m_edenIsSmall ? m_limitOfEden : m_bytesForThreads) * (threadsTakeTurns ? 1 : part);
        member->m_emptyBytesToKeep = 1.25 * m_limitOfEden * part;
    }
}

// Heap would let the old generation grow to a multiple of its smallest size, however little of it is alive.
bool VMGroup::fullCollectionOfSmallHeapIsDue() const
{
    size_t size = m_rootVM.heap.m_sizeAfterLastCollect;
    size_t alive = m_rootVM.heap.m_sizeAfterLastFullCollect;
    if (size < alive + std::max(alive, smallestEden) / 2)
        return false;
    double expectedGrowth = 1 + (size - alive) * (1 - m_partOfPromotedThatDies) / std::max(alive, smallestEden);
    double partOfTime = m_lengthOfFullCollection * expectedGrowth / (m_endOfLastCollection - m_endOfLastFullCollection);
    double partOfMemory = (size - alive) * m_partOfPromotedThatDies / (sizeOfEmptyProcess + size + m_limitOfEden);
    return weightOfTime * partOfTime < partOfMemory;
}

// Every eden collection raises the limit of Heap, which therefore starts a full one only when the old generation is about four times
// what was alive. Here twice as much is enough, if about as much is expected to be dead.
bool VMGroup::fullCollectionOfLargeHeapIsDue() const
{
    size_t size = m_rootVM.heap.m_sizeAfterLastCollect;
    size_t alive = m_rootVM.heap.m_sizeAfterLastFullCollect;
    if (!alive || size <= largestSmallHeap || size < 2 * alive)
        return false;
    if ((size - alive) * m_partOfPromotedThatDies >= alive)
        return true;
    // Little dies while a heap is built up, which says nothing about later. A server that has loaded its data goes on to replace it, so to
    // find out may take an eighth of its time. A program that only computes is more likely to end first.
    if (!m_servesEvents && !m_isBusyServer)
        return false;
    Seconds expectedLength = m_lengthOfFullCollection * (static_cast<double>(size) / alive);
    return 8 * expectedLength < m_endOfLastCollection - m_endOfLastFullCollection;
}

void VMGroup::updateBytesAllowedPerCycle()
{
    JSC::Heap& rootHeap = m_rootVM.heap;
    size_t allowed = rootHeap.bytesAllowedPerCycleOfGroup(m_bytesForThreads);
    m_bytesAllowedWithoutLimitOfEden.store(allowed);
    m_bytesAllowedWithoutThreads.store(rootHeap.bytesAllowedPerCycleOfGroup(0));
    bool limitsEden = m_hasThreads && Options::useGenerationalGC() && !VM::isInMiniMode();
    bool isDue = limitsEden && !m_edenIsSmall && fullCollectionOfLargeHeapIsDue();
    if (allowed > m_limitOfEden && limitsEden) {
        // Heap asks for a full collection once it has little room left, which can be after every eden. That waits for the room to be used up.
        if (rootHeap.m_sizeAfterLastCollect - rootHeap.m_sizeAfterLastFullCollect + m_limitOfEden < allowed)
            rootHeap.m_shouldDoFullCollection = false;
        rootHeap.m_shouldDoFullCollection |= isDue;
        // The threads can allocate about an eden while a full collection marks.
        size_t whileMarking = std::min(0.75 * m_limitOfEden, m_edenIsSmall || m_servesEvents ? m_limitOfEden : m_bytesAllocatedPerByteMarked * rootHeap.m_sizeAfterLastCollect);
        allowed = m_limitOfEden - (rootHeap.m_shouldDoFullCollection ? whileMarking : 0);
    } else
        rootHeap.m_shouldDoFullCollection |= isDue;
    if (limitsEden && m_edenIsSmall) {
        rootHeap.m_shouldDoFullCollection |= fullCollectionOfSmallHeapIsDue();
        if (rootHeap.m_shouldDoFullCollection)
            allowed = std::min(allowed, m_limitOfEden / 2);
        m_bytesAllowedWithoutThreads.store(std::max(smallestEden, rootHeap.m_sizeAfterLastFullCollect / 4));
        // Marking stays concurrent for as long as it would with the largest eden, unless all of that may get marked too.
        if (!m_mostOfLastEdenSurvived) {
            SetForScope keepDecision { rootHeap.m_shouldDoFullCollection, false };
            m_bytesAllowedWithoutLimitOfEden.store(rootHeap.bytesAllowedPerCycleOfGroup(std::max(m_mostBytesForThreads, m_bytesForThreads)));
        }
    }
    m_bytesAllowed.store(allowed);
    m_bytesWhenPauseIsOverdue.store(allowed + allowed / 8);
}

void VMGroup::requestCollection(VM& vm)
{
    Collector& collector = vm.heap.collector();
    if (!m_didRequestCollection.exchange(true) && !collector.hasPendingGCRequest())
        collector.requestCollection(vm.heap, GCRequest());
}

// For a thread that may not come back to stopForCollectionIfNecessary() soon, or must not start a collection when it does.
void VMGroup::requestCollectionIfDue(VM& vm)
{
    if (std::exchange(vm.groupMember()->m_shouldCollect, false) && !m_isBeingDestroyed) [[unlikely]]
        requestCollection(vm);
}

void VMGroup::startCollection(VM& vm)
{
    if (m_isBeingDestroyed)
        return;
    if (coresAreBusy() || !canActAsCollector(vm))
        return requestCollection(vm);
    if (m_didRequestCollection.exchange(true) || !vm.heap.collector().requestCollectionToConduct())
        return;
    conductPause(vm);
}

void VMGroup::conductPause(VM& vm)
{
    sanitizeStackForVM(vm);
    whileStopped(vm, stoppedForCollection, [&] {
        vm.heap.collector().collectInStoppedThread(vm.heap);
    });
}

void VMGroup::conductInStoppedRoot()
{
    RELEASE_ASSERT(!m_hasThreads);
    SetForScope stoppedGroup { s_stoppedGroup, nullptr };
    SetForScope depthOfStop { s_depthOfStop, 0u };
    m_rootVM.heap.collector().collectWithoutThread(m_rootVM.heap);
}

// Returns whether stopForCollectionIfNecessary() has something to do.
bool VMGroup::reportAllocation(VM& vm)
{
    VMGroupMember& member = *vm.groupMember();
    size_t allowed = bytesAllowedPerCycle();
    size_t bytes = vm.heap.totalBytesAllocatedThisCycle() - member.m_bytesReported;
    if (m_pausesAreRare.load(std::memory_order_relaxed))
        member.m_timeOfLastAllocation.store(MonotonicTime::now(), std::memory_order_relaxed);
    if (allowed && bytes >= std::min<size_t>(64 * KB, allowed / 8) && member.m_isRunning && !m_isBeingDestroyed) {
        member.m_bytesReported += bytes;
        if (member.memory)
            member.memory->postponeRelease();
        size_t total = m_bytesAllocated.fetch_add(bytes, std::memory_order_relaxed) + bytes;
        MonotonicTime now = MonotonicTime::now();
        member.m_timeOfLastReport.store(now, std::memory_order_relaxed);
        member.m_sweepIsDue |= now >= member.m_timeToSweep;
        bool isPastShare = member.m_shareOfEden && member.m_bytesReported > std::max(member.m_shareOfEden, m_bytesAllowedWithoutThreads.load(std::memory_order_relaxed));
        if ((total > allowed || isPastShare) && !m_didRequestCollection.load(std::memory_order_relaxed)) {
            bool waitsForBetterMoment = !isPastShare && total < allowed + allowed / 16 && someThreadMayBeSlowToStop();
            // If it was set already, this thread has not come to a place where it can collect.
            if (!waitsForBetterMoment && (s_stoppedGroup || std::exchange(member.m_shouldCollect, true)))
                requestCollection(vm);
        } else if (total > std::max(allowed, m_bytesWhenPauseIsOverdue.load(std::memory_order_relaxed)) && !rootMustConduct()) {
            // Unless there are stragglers, the collector is waiting for a core. Its next stop ends by letting this thread go.
            if (collectorWaitsForStragglers())
                member.m_bytesNotPaced += bytes;
            else if (!(member.m_state.exchangeOr(wantedForCollection) & wantedForCollection))
                vm.heap.collector().m_helpingThreads->assists().pauseIsOverdue();
        }
    }
    member.m_mayAssist = m_hasThreads && vm.heap.objectSpace().isMarking();
    return member.m_mayAssist || member.m_needsEpilogue || member.m_shouldCollect || member.m_sweepIsDue || member.m_bytesNotPaced || (member.m_state.loadRelaxed() & wantedForCollection) || rootMustConduct();
}

void VMGroup::waitForEndOfCollection(unsigned numberOfCollections, Seconds timeout)
{
    ParkingLot::parkConditionally(&m_numberOfCollections, [&] {
        return m_numberOfCollections.load() == numberOfCollections;
    }, [] { }, MonotonicTime::now() + timeout);
}

// A straggler can take for ever and can depend on this thread, which therefore goes on, the more slowly the more has been
// allocated in the meantime.
void VMGroup::paceAllocation(VM& vm)
{
    size_t bytes = std::exchange(vm.groupMember()->m_bytesNotPaced, 0);
    if (!bytes || !collectorWaitsForStragglers())
        return;
    size_t unit = std::max(bytesAllowedWithoutLimitOfEden(), std::min<size_t>(vm.heap.memoryLimitForGrowth() / 64, 64 * MB));
    double excess = static_cast<double>(m_bytesAllocatedWhileOverdue.fetch_add(bytes, std::memory_order_relaxed) + bytes) / unit;
    Seconds delay = std::min(100_us * excess * excess * excess * bytes / MB, 1_s);
    if (delay < 50_us)
        return;
    unsigned numberOfCollections = m_numberOfCollections.load();
    whileStopped(vm, stoppedForCollection, [&] {
        waitForEndOfCollection(numberOfCollections, delay);
    });
}

bool VMGroup::canWaitForCollector(const VM& vm) const
{
    return isRunning(vm) && (!ThreadLocks::holdsAny() || currentThreadHasStoppedOthers());
}

// Can be called from an allocation, so it lets other threads do no more than one does. It returns early if the collection
// cannot happen: the caller holds a lock, or a straggler, which may be waiting for the caller, has not turned up for a while.
void VMGroup::waitForCollector(VM& vm, const ScopedLambda<bool()>& isDone)
{
    if (!canWaitForCollector(vm))
        return;

    constexpr Seconds patience = 3_s;
    SuspendLocksScope suspendLocks;
    sanitizeStackForVM(vm);
    whileStopped(vm, stoppedForCollection, [&] {
        MonotonicTime deadline = MonotonicTime::now() + patience;
        for (;;) {
            unsigned numberOfCollections = m_numberOfCollections.load();
            if (isDone())
                return;
            if (rootMustConduct()) [[unlikely]] {
                conductInStoppedRoot();
                continue;
            }
            if (!collectorWaitsForStragglers() || (currentThreadHasStoppedOthers() && m_wantedByStopper != wantedForAnyChange) || m_isBeingDestroyed)
                deadline = MonotonicTime::now() + patience;
            else if (MonotonicTime::now() > deadline)
                return;
            // Nothing announces that the collector thread has become idle.
            waitForEndOfCollection(numberOfCollections, m_isBeingDestroyed ? 200_us : 100_ms);
        }
    });
    runEpilogueIfPossible(vm);
}

// A straggler may be waiting for the caller, so it is left to the collector thread, which lets the others go meanwhile.
bool VMGroup::tryStopForPauseQuickly()
{
    m_startOfPause = MonotonicTime::now();
    {
        Locker locker { m_lock };
        ++m_numberOfStopsOfAll;
        m_stoppedByCollector = m_members;
    }
    ask(m_stoppedByCollector, wantedForCollection);
    Seconds patience = longestQuickStop();
    if (m_pausesAreRare.load() && m_eachThreadHasCore.load() && !coresAreBusy()) {
        // A thread that sleeps is often woken on the core of one that spins.
        MonotonicTime lastYield = MonotonicTime::now();
        MonotonicTime deadline = lastYield + std::exchange(patience, 0_s);
        for (VMGroupMember* member : m_stoppedByCollector) {
            for (MonotonicTime now; !(member->m_state.load() & stoppedForCollection) && (now = MonotonicTime::now()) < deadline;)
                spinInPause(now, lastYield);
        }
    }
    if (waitFor(m_stoppedByCollector, wantedForCollection, patience).isEmpty())
        return true;
    m_startOfFailedQuickStop = m_startOfPause;
    m_stoppedByCollector.shrink(0);
    didEndStopOfAll();
    return false;
}

MonotonicTime VMGroup::stopForPause()
{
    MonotonicTime before = m_startOfPause;
    if (m_stoppedByCollector.isEmpty()) {
        before = MonotonicTime::now();
        stopThreads(wantedForCollection, nullptr, m_stoppedByCollector);
    }
    noteLengthOfStop(MonotonicTime::now() - std::exchange(m_startOfFailedQuickStop, std::nullopt).value_or(before));
    m_startOfPause = std::max(before, MonotonicTime::now() - patienceOfStoppedThreads);
    m_collectorWaitsForStragglers.store(false);
    decideWhetherEventsAreServed();
    s_stoppedGroup = this;
    for (VMGroupMember* member : m_members) {
        member->m_vm.heap.setIsStoppedInGroup(true);
        member->m_stackWasScannedInPause = false;
        if (member->m_bytesReported >= MB / 4)
            member->m_lastSeenAllocating = m_startOfPause;
    }
    return before;
}

// Each concurrent phase visits again the large tables that the threads wrote to during the one before, so the phases can go on until
// eden is far past its limit. Once they are not much longer than the pauses have been, one longer pause is cheaper than more of both.
Seconds VMGroup::timeToFinishMarkingInPause() const
{
    if (!m_lengthOfEarlierPauses || m_edenIsSmall || m_servesEvents || bytesAllowedPerCycle() == bytesAllowedWithoutLimitOfEden())
        return 0_s;
    Seconds budget = *m_lengthOfEarlierPauses * 2;
    return m_startOfPause - m_endOfLastPause < budget ? budget : 0_s;
}

void VMGroup::resumeAfterPause(bool endsCollection)
{
    for (VMGroupMember* member : m_members)
        member->m_vm.heap.setIsStoppedInGroup(false);
    Members withNewGarbage;
    if (endsCollection)
        didFinishCollection(withNewGarbage);
    else {
        m_endOfLastPause = MonotonicTime::now();
        for (VMGroupMember* member : m_members)
            member->lastAssist = { m_endOfLastPause, member->m_vm.heap.totalBytesAllocatedThisCycle(), 0 };
        if (!m_lengthOfEarlierPauses) {
            m_bytesAllocatedBeforeMarking = bytesAllocatedThisCycle();
            m_bytesWhenPauseIsOverdue.store(std::max(bytesAllocatedThisCycle(), bytesAllowedWithoutLimitOfEden()) * (Options::concurrentGCMaxHeadroom() + 0.125));
        }
        m_lengthOfEarlierPauses = m_lengthOfEarlierPauses.value_or(0_s) + (m_endOfLastPause - m_startOfPause);
    }
    // Null while the root VM is being made.
    AtomStringTable* sharedAtomStringTable = m_sharedAtomStringTable;
    // That can take longer than a full collection of a small heap. The table also removes them by itself as it grows.
    bool removesAtoms = m_rootVM.heap.lastCollectionScope() == CollectionScope::Full && (!m_edenIsSmall || m_rootVM.heap.collector().m_currentRequest.scope);
    s_stoppedGroup = nullptr;
    resumeThreads(m_stoppedByCollector, wantedForCollection, endsCollection ? GiveTurn::Yes : GiveTurn::No);
    if (!endsCollection)
        return;

    ParkingLot::unparkAll(&m_numberOfCollections);
    if (!withNewGarbage.isEmpty())
        m_scheduler->didLeaveGarbage();
    if (sharedAtomStringTable)
        sharedAtomStringTable->removeUnusedSharedAtoms(removesAtoms);
}

void VMGroup::didFinishCollection(Members& withNewGarbage)
{
    evaluateSampleOfEden();
    noteSurvivors();
    decideOnSmallEden();
    AtomStringTable* ownAtomStringTable = Thread::currentSingleton().setCurrentAtomStringTable(m_rootVM.atomStringTable());
    for (VMGroupMember* member : m_members) {
        VM& vm = member->m_vm;
        JSC::Heap& heap = vm.heap;
        // Nothing on a stack has a barrier, so no earlier scan stands for that of the last pause.
        ASSERT(member->m_stackWasScannedInPause);
        size_t size = heap.m_oldGenerationCellBytes;
        bool mayHaveGarbage = heap.m_hadAllocatedBeforeLastCollection || size < member->m_sizeAfterLastCollection;
        member->m_sizeAfterLastCollection = size;
#if ASAN_ENABLED
        // A block with newly dead cells counts as empty only after the next collection (poisonDeadCellsIfUnswept()).
        mayHaveGarbage |= Options::runsCompiledImage();
#endif

        // The sweeper's timer is set for much later, and setting it again can wake an event loop.
        bool restartsSweeper = mayHaveGarbage && (!m_hasThreads || m_startOfPause >= member->m_timeToRestartSweeper);
        if (restartsSweeper)
            member->m_timeToRestartSweeper = m_startOfPause + 10_ms;

        {
            SetForScope actAsVM { s_currentVM, &vm };
            heap.setHasAccessInGroup(true);
            {
                DeferGCForAWhile deferGC(vm);
                heap.runCollectionEpilogueWithThreadsStopped(restartsSweeper);
            }
            heap.setHasAccessInGroup(false);
        }

        // No other heap can use this one's blocks, and a thread that never waits runs no incremental sweeper.
        size_t allocated = std::exchange(member->m_bytesReported, 0);
        member->m_averageBytesPerCycle = (15 * member->m_averageBytesPerCycle + allocated) / 16;
        member->m_wasAheadOfShare = m_edenIsSmall && allocated > member->m_emptyBytesToKeep + negligibleAllocation;
        bool hasSpareBlocks = m_hasThreads && member->hasGarbage() && heap.objectSpace().capacity() > 2 * (size + allocated) + 4 * MB;
        member->m_timeToFreeSpareBlocks = hasSpareBlocks ? std::min(member->m_timeToFreeSpareBlocks, m_startOfPause + longestWaitForCore) : MonotonicTime::infinity();
        // A thread may do without allocating for long.
        member->m_sweepIsDue |= m_startOfPause >= member->m_timeToSweep;
        if (m_startOfPause >= member->m_timeToFreeSpareBlocks) {
            member->m_timeToFreeSpareBlocks = MonotonicTime::infinity();
            member->m_sweepIsDue = true;
        }

        member->m_bytesNotPaced = 0;
        member->m_shouldCollect = false;
        member->m_needsEpilogue = true;
        member->m_hasRunSinceLastCollection = false;
        if (mayHaveGarbage && !member->m_hasGarbage.exchange(true))
            withNewGarbage.append(member);
    }
    Thread::currentSingleton().setCurrentAtomStringTable(ownAtomStringTable);

    MonotonicTime now = MonotonicTime::now();
    Seconds paused = m_lengthOfEarlierPauses.value_or(0_s) + (now - m_startOfPause);
    Seconds running = std::max(now - std::exchange(m_endOfLastCollection, now) - paused, 1_us);
    // What the threads would have allocated in that time.
    double costOfPausesInBytes = bytesAllocatedThisCycle() * (paused / running);
    // Between barriers and assists, they run at about half their speed while marking is concurrent.
    Seconds marking = m_lengthOfEarlierPauses && !m_isBusyServer ? std::max(now - m_rootVM.heap.collector().m_beforeGC - paused, 0_s) : 0_s;
    double costOfMarkingInBytes = bytesAllocatedThisCycle() * (marking / 2 / running);
    updateBytesForThreads(m_edenIsSmall ? avoidableCostOfPauses(paused, running) : costOfPausesInBytes + costOfMarkingInBytes);
    updateLimitOfEden(costOfPausesInBytes, costOfMarkingInBytes);
    updateSharesOfEden();
    updateBytesAllowedPerCycle();
    m_lengthOfEarlierPauses = std::nullopt;
    m_bytesAllocated.store(0);
    m_bytesAllocatedWhileOverdue.store(0);
    m_didRequestCollection.store(false);
    m_numberOfCollections.exchangeAdd(1);
}

// That takes a system call, which is a large part of a short pause.
bool VMGroup::takeTurnToMeasureFootprint()
{
    if (m_hasThreads && m_startOfPause < m_timeToMeasureFootprint)
        return false;
    m_timeToMeasureFootprint = m_startOfPause + 10_ms;
    return true;
}

void VMGroup::willDestroyAllVMs()
{
    m_isBeingDestroyed = true;
    Collector& collector = m_rootVM.heap.collector();
    collector.stopCollectingContinuously();
    waitForCollector(m_rootVM, [&] {
        Locker locker { *collector.m_threadLock };
        return collector.isIdleWithLock();
    });

    Locker locker { m_lock };
    m_numberOfVMsToDestroy = std::exchange(m_members, { }).size();
}

void VMGroup::beginDestruction() WTF_IGNORES_THREAD_SAFETY_ANALYSIS
{
    m_destructionLock.lock();
}

void VMGroup::waitForOtherVMsToGetHere() WTF_IGNORES_THREAD_SAFETY_ANALYSIS
{
    unsigned count = m_numberOfVMsToDestroy;
    unsigned goal = (m_arrivalsDuringDestruction++ / count + 1) * count;
    if (m_arrivalsDuringDestruction == goal)
        m_destructionCondition.notifyAll();
    while (m_arrivalsDuringDestruction < goal)
        m_destructionCondition.wait(m_destructionLock);
}

void VMGroup::endDestruction(VMGroupMember& member) WTF_IGNORES_THREAD_SAFETY_ANALYSIS
{
    m_destructionLock.unlock();
    if (member.index())
        return;
    m_scheduler->waitForDestroyedThreads();
    m_sharedAtomStringTable->stopSharing();
}

void VMGroup::keepAtomStringTable(std::unique_ptr<AtomStringTable>&& table)
{
    m_ownedAtomStringTable = WTF::move(table);
}

static VMGroup::LazyInitialization* findLazyInitialization(VMGroup& group, uintptr_t* property)
{
    for (auto* initialization : group.lazyInitializations) {
        if (initialization->property == property)
            return initialization;
    }
    return nullptr;
}

static thread_local VMGroup::LazyInitialization* s_innermostLazyInitialization;

auto VMGroup::innermostLazyInitialization() -> LazyInitialization*&
{
    return s_innermostLazyInitialization;
}

uintptr_t valueSetByInitializerOnCurrentThread(const uintptr_t& property)
{
    for (auto* initialization = s_innermostLazyInitialization; initialization; initialization = initialization->outer) {
        if (initialization->property == &property)
            return initialization->value;
    }
    return 0;
}

uintptr_t initializeLazyPropertyOnce(VM& vm, const JSCell* owner, uintptr_t& property, void (*initializer)(const void*), const void* argument)
{
    constexpr uintptr_t lazyTag = 1;
    constexpr uintptr_t initializingTag = 2;
    VMGroup& group = *vm.group();
    EngineLocker locker { EngineLock::Code };

    // Another thread's initialization can be seen only while its initializer runs JavaScript or has lent the lock.
    while (auto* initialization = findLazyInitialization(group, &property)) {
        for (auto* awaited = initialization; awaited; awaited = findLazyInitialization(group, awaited->vm->groupMember()->awaitedLazyProperty)) {
            if (awaited->threadID != awaited->vm->groupMember()->threadID)
                break;
            if (awaited->vm == &vm)
                return initialization->value;
        }
        SetForScope awaiting { vm.groupMember()->awaitedLazyProperty, &property };
        if (vm.groupMember()->thread)
            ThreadCarrier::of(vm).yieldInNativeCode();
        BlockingScope blocking;
        sleep(100_us);
    }
    if (!(property & lazyTag))
        return property;

    DeferTerminationForAWhile deferTermination { vm };
    VMGroup::LazyInitialization initialization { &property, &vm, vm.groupMember()->threadID, 0, s_innermostLazyInitialization };
    SetForScope innermost { s_innermostLazyInitialization, &initialization };
    group.lazyInitializations.append(&initialization);
    WTF::atomicStore<MemoryOrder::Relaxed>(&property, property | initializingTag);
    initializer(argument);
    group.lazyInitializations.removeLast(&initialization);
    WTF::atomicStore<MemoryOrder::Release>(&property, initialization.value);
    vm.writeBarrier(owner);
    return initialization.value;
}

void setLazyPropertyWithThreads(VM& vm, uintptr_t& property, uintptr_t value)
{
    EngineLocker locker { EngineLock::Code };
    if (auto* initialization = findLazyInitialization(*vm.group(), &property))
        initialization->value = value;
    else
        WTF::atomicStore<MemoryOrder::Release>(&property, value);
}

static VM* vmThatCanBlock()
{
    VM* vm = s_currentVM;
    return vm && !s_stoppedGroup && vm->group()->isRunning(*vm) ? vm : nullptr;
}

void BlockingScope::run(WhileBlocked whileBlocked, const ScopedLambda<void()>& function)
{
    VM* vm = vmThatCanBlock();
    if (!vm)
        return function();
    unsigned suspendedLocks = whileBlocked == WhileBlocked::ChangeAnything ? ThreadLocks::suspend() : 0;
    VMGroup& group = *vm->group();
    group.requestCollectionIfDue(*vm);
    if (group.rootMustConduct() && whileBlocked == WhileBlocked::ChangeAnything) [[unlikely]]
        group.stopForCollectionIfNecessary(*vm);
    if (ThreadCarrier* carrier = vm->groupMember()->carrier; carrier && whileBlocked == WhileBlocked::ChangeAnything)
        carrier->willBlock();
    group.whileStopped(*vm, group.whatMayBeDoneHere(*vm, whileBlocked), function);
    group.didBlock(*vm);
    if (whileBlocked == WhileBlocked::ChangeAnything)
        vm->didSynchronizeWithOtherThreads();
    if (suspendedLocks)
        ThreadLocks::resume(suspendedLocks);
}

void BlockingScope::interrupt(const ScopedLambda<void()>& function)
{
    VM* vm = s_currentVM;
    if (!vm || vm->group()->isRunning(*vm))
        return function();
    VMGroupMember& member = *vm->groupMember();
    CurrentThreadState* threadState = member.m_threadState;
    uint8_t stopped = member.m_state.load() & VMGroup::stoppedBits;
    leave(*vm);
    function();
    if (!threadState)
        return vm->group()->releaseAccess(*vm);
    member.m_threadState = threadState;
    vm->group()->didStop(member, stopped);
}

VM* BlockingScope::enter()
{
    VM* vm = vmThatCanBlock();
    if (vm)
        vm->group()->releaseAccess(*vm);
    return vm;
}

void BlockingScope::leave(VM& vm)
{
    vm.group()->willRun(*vm.groupMember());
    vm.group()->didBlock(vm);
    vm.didSynchronizeWithOtherThreads();
}

bool VMGroup::isRunning(const VM& vm) const
{
    return vm.groupMember()->m_isRunning;
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
