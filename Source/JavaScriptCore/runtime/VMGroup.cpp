/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "VMGroup.h"

#include "CodeBlock.h"
#include "Collector.h"
#include "DeferTermination.h"
#include "JSCInlines.h"
#include "MachineStackMarker.h"
#include "ThreadScheduler.h"
#include <wtf/NumberOfCores.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/text/AtomStringTable.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

WTF_MAKE_TZONE_ALLOCATED_IMPL(VMGroup);
WTF_MAKE_TZONE_ALLOCATED_IMPL(VMGroupMember);

static constinit thread_local VM* s_currentVM;

// A thread can be out of reach for any time: in WebAssembly, or in a system call that has no BlockingScope, perhaps waiting
// for one of the stopped threads. So a stop is given up after a while, and tried again later with more patience.
static constexpr Seconds initialPatienceOfStop = 20_ms;
static constexpr Seconds maximumPatienceOfStop = 2_s;

VM* VMGroup::currentVM()
{
    return s_currentVM;
}

VM* VMGroup::exchangeCurrentVM(VM* vm)
{
    return std::exchange(s_currentVM, vm);
}

VM& vmOfCurrentThreadSlow(VM& vm)
{
    VM* current = s_currentVM;
    return current && (current == &vm || current->group() == vm.group()) ? *current : vm;
}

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

// Threads that fill different parts of one array do not take turns.
extern "C" uintptr_t SYSV_ABI llint_try_overwrite_element(JSCell*, uintptr_t, EncodedJSValue) REFERENCED_FROM_ASM WTF_INTERNAL;
extern "C" uintptr_t SYSV_ABI llint_try_overwrite_element(JSCell* cell, uintptr_t index, EncodedJSValue encodedValue)
{
    JSValue value = JSValue::decode(encodedValue);
    SharedCellLocker locker { cell };
    switch (cell->indexingMode() & (IndexingShapeMask | CopyOnWrite)) {
    case Int32Shape:
        if (!value.isInt32())
            return false;
        break;
    case DoubleShape:
        if (!value.isNumber() || std::isnan(value.asNumber()))
            return false;
        encodedValue = std::bit_cast<EncodedJSValue>(value.asNumber());
        break;
    case ContiguousShape:
        break;
    default:
        return false;
    }
    Butterfly* butterfly = asObject(cell)->butterfly();
    if (index >= butterfly->publicLength())
        return false;
    WTF::atomicStore<MemoryOrder::Release>(butterfly->indexingPayload<EncodedJSValue>() + index, encodedValue);
    return true;
}

VMGroupMember::VMGroupMember(VM& vm, Ref<VMGroup>&& group)
    : m_vm(vm)
    , m_group(WTF::move(group))
{
    m_group->add(*this);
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
    , m_bytesAllowed(Options::gcMaxHeapSize() ? Options::gcMaxHeapSize() : Options::largeHeapSize())
    , m_sizeThatCallsForFullCollection(Options::largeHeapSize())
{
}

VMGroup::~VMGroup() = default;

void VMGroup::willStartFirstThread()
{
    ASSERT(s_currentVM == &m_rootVM);
    m_rootVM.createCellsThatThreadsShare();
    m_hasThreads = true;
}

// The new VM counts as running until it is constructed, so no collection sees a part of it.
void VMGroup::add(VMGroupMember& member)
{
    Locker locker { m_lock };
    ++m_numberOfVMsToAdd;
    while (m_stopper.load() || m_isCollecting)
        m_stopDidEnd.wait(m_lock);
    member.m_index = m_members.size();
    m_members.append(&member);
    if (!--m_numberOfVMsToAdd)
        m_collectorMayStop.notifyOne();
}

void VMGroup::didConstruct(VM& vm)
{
    // From the start, because the collector thread destroys cells.
    if (&vm == &m_rootVM) {
        m_sharedAtomStringTable = vm.atomStringTable();
        m_sharedAtomStringTable->startSharing();
    }

    Locker locker { m_lock };
    vm.groupMember()->m_isConstructed = true;
}

Vector<VM*, 8> VMGroup::vms()
{
    Locker locker { m_lock };
    Vector<VM*, 8> result;
    for (VMGroupMember* member : m_members) {
        if (member->m_isConstructed)
            result.append(&member->m_vm);
    }
    return result;
}

// The thread goes on to run native code, which moves what is in its registers and in its frames around.
static NEVER_INLINE SUPPRESS_ASAN SUPPRESS_TSAN void copyRegistersAndStack(Vector<uintptr_t>& copy, CurrentThreadState& state)
{
    auto* registers = std::bit_cast<const volatile uintptr_t*>(state.registerState);
    constexpr size_t numberOfRegisters = sizeof(RegisterState) / sizeof(uintptr_t);
    auto* stack = static_cast<const volatile uintptr_t*>(state.stackTop);
    size_t stackSize = static_cast<const volatile uintptr_t*>(state.stackOrigin) - stack;
    copy.resize(numberOfRegisters + stackSize);
    uintptr_t* out = copy.mutableSpan().data();
    for (size_t i = 0; i < numberOfRegisters; ++i)
        *out++ = registers[i];
    for (size_t i = 0; i < stackSize; ++i)
        *out++ = stack[i];
}

void VMGroup::didStop(VMGroupMember& member, uint8_t stoppedFor)
{
    ASSERT(member.m_isRunning);
    member.m_isRunning = false;
    if (stoppedFor & forCollection) {
        member.m_hasBeenInReach.store(true, std::memory_order_relaxed);
        callWithCurrentThreadState([&](CurrentThreadState& state) {
            copyRegistersAndStack(member.m_conservativeRoots, state);
        });
    }
    member.m_stoppedFor.store(stoppedFor);
    if (m_stopper.load()) {
        Locker locker { m_lock };
        m_threadDidStop.notifyOne();
    }
}

void VMGroup::willRun(VMGroupMember& member)
{
    if (member.m_isRunning)
        return;
    uint8_t stoppedFor = member.m_stoppedFor.exchange(0);
    if (m_stopper.load() && !currentThreadHasStoppedOthers()) {
        Locker locker { m_lock };
        member.m_stoppedFor.store(stoppedFor);
        m_threadDidStop.notifyOne();
        ++m_numberOfThreadsToResume;
        while (m_stopper.load() && (m_purposeOfStop.load() & stoppedFor))
            m_stopDidEnd.wait(m_lock);
        member.m_stoppedFor.store(0);
        if (!--m_numberOfThreadsToResume)
            m_collectorMayStop.notifyOne();
    }
    member.m_isRunning = true;
}

// Only for a thread that is stopped and will not return to any frame that uses a cell.
void VMGroup::forgetStack(VM& vm)
{
    VMGroupMember& member = *vm.groupMember();
    Locker locker { m_lock };
    while (m_stopper.load())
        m_stopDidEnd.wait(m_lock);
    member.m_conservativeRoots.clear();
}

void VMGroup::forEachStoppedStack(const ScopedLambda<void(std::span<uintptr_t>)>& function)
{
    for (VMGroupMember* member : m_members) {
        if (!member->m_conservativeRoots.isEmpty())
            function(member->m_conservativeRoots.mutableSpan());
    }
}

static bool mayCollectHere(VM& vm)
{
    return vm.heap.isSafeToCollect() && !vm.heap.isDeferred() && !ThreadLocks::holdsAny()
        && (vm.heap.mutatorState() == MutatorState::Running || vm.heap.mutatorState() == MutatorState::Allocating);
}

void VMGroup::releaseAccess(VM& vm)
{
    uint8_t stoppedFor = (mayCollectHere(vm) ? forCollection : 0) | (ThreadLocks::holdsAny() ? 0 : forAnyChange);
    vm.heap.setHasAccessInGroup(false);
    didStop(*vm.groupMember(), stoppedFor);
}

void VMGroup::acquireAccess(VM& vm)
{
    willRun(*vm.groupMember());
    vm.heap.setHasAccessInGroup(true);
    runEpilogueIfNeeded(vm);
}

void VMGroup::runEpilogueIfNeeded(VM& vm)
{
    // If the next collection has begun, it has counted the precise allocations, and its epilogue does for both.
    if (!vm.heap.objectSpace().isMarking() && std::exchange(vm.groupMember()->m_needsEpilogue, false))
        vm.heap.runCollectionEpilogueOfOwnThread();
}

void VMGroup::stopUntilResumed(VM& vm, uint8_t stoppedFor)
{
    sanitizeStackForVM(vm);
    vm.heap.setHasAccessInGroup(false);
    didStop(*vm.groupMember(), stoppedFor);
    for (unsigned i = 0; i < 64 && m_stopper.load(std::memory_order_relaxed); ++i)
        spinLoopPause(16);
    acquireAccess(vm);
}

bool VMGroup::stopAtPoll(VM& vm)
{
    if (currentThreadHasStoppedOthers())
        return true;
    if (ThreadLocks::holdsAny())
        return false;
    uint8_t stoppedFor = forAnyChange | (mayCollectHere(vm) ? forCollection : 0);
    if (stoppedFor & forCollection)
        vm.groupMember()->m_hasBeenInReach.store(true, std::memory_order_relaxed);
    if (m_stopper.load() && (m_purposeOfStop.load() & stoppedFor))
        stopUntilResumed(vm, stoppedFor);
    return !m_stopper.load();
}

void VMGroup::stopForCollectionIfNecessary(VM& vm)
{
    if (!m_stopper.load(std::memory_order_relaxed) || m_purposeOfStop.load() != forCollection)
        return;
    if (!currentThreadHasStoppedOthers() && isRunning(vm) && mayCollectHere(vm))
        stopUntilResumed(vm, forCollection);
}

void VMGroup::beginStop(uint8_t purpose)
{
    RELEASE_ASSERT(!m_stopper.load());
    m_purposeOfStop.store(purpose);
    m_stopper.store(&Thread::currentSingleton());
    for (VMGroupMember* member : m_members) {
        if (&member->m_vm != s_currentVM && member->m_isConstructed && !(member->m_stoppedFor.load() & purpose))
            member->m_vm.traps().fireTrap(VMTraps::NeedSafepoint);
    }
}

VMGroupMember* VMGroup::waitForOtherThreads(Seconds patience)
{
    // A thread that has been seen stopped does not run again before the stop ends, whatever its word says in between.
    uint8_t purpose = m_purposeOfStop.load();
    size_t index = 0;
    auto allAreStopped = [&] {
        while (index < m_members.size() && (&m_members[index]->m_vm == s_currentVM || (m_members[index]->m_stoppedFor.load() & purpose)))
            ++index;
        return index == m_members.size();
    };
    for (unsigned i = 0; i < 128; ++i) {
        if (allAreStopped())
            return nullptr;
        spinLoopPause(16);
    }
    Locker locker { m_lock };
    return m_threadDidStop.waitFor(m_lock, patience, allAreStopped) ? nullptr : m_members[index];
}

void VMGroup::resumeOtherThreads()
{
    {
        Locker locker { m_lock };
        m_stopper.store(nullptr);
    }
    m_stopDidEnd.notifyAll();
    m_collectorMayStop.notifyOne();
}

void VMGroup::runWithOtherThreadsStopped(VM& vm, const ScopedLambda<void()>& function)
{
    ASSERT(&vm == s_currentVM);
    if (currentThreadHasStoppedOthers() || m_isBeingDestroyed) {
        function();
        return;
    }

    SuspendLocksScope suspendLocks;
    for (Seconds patience = initialPatienceOfStop; ; patience = std::min(patience * 2, maximumPatienceOfStop)) {
        {
            BlockingScope blocking;
            Locker locker { m_lock };
            while (m_stopper.load() || m_collectorWaitsToStop)
                m_stopDidEnd.wait(m_lock);
            beginStop(forAnyChange);
        }
        if (!waitForOtherThreads(patience))
            break;
        resumeOtherThreads();
        BlockingScope blocking;
        sleep(patience);
    }
    {
        DeferGCForAWhile deferGC(vm);
        function();
    }
    resumeOtherThreads();
}

void VMGroup::actAsEachVM(const ScopedLambda<void(VM&)>& function)
{
    RELEASE_ASSERT(currentThreadHasStoppedOthers());
    VM* self = s_currentVM;
    for (VMGroupMember* member : m_members) {
        VM& vm = member->m_vm;
        SetForScope actAsVM { s_currentVM, &vm };
        if (&vm != self)
            vm.heap.setHasAccessInGroup(true);
        {
            DeferGCForAWhile deferGC(vm);
            function(vm);
        }
        if (&vm != self)
            vm.heap.setHasAccessInGroup(false);
    }
}

// Returns whether the thread is asked to stop.
bool VMGroup::reportAllocation(VM& vm)
{
    VMGroupMember& member = *vm.groupMember();
    size_t allowed = bytesAllowedPerCycle();
    size_t bytes = vm.heap.totalBytesAllocatedThisCycle() - member.m_bytesReported;
    if (bytes >= std::min<size_t>(128 * KB, allowed / 8) && !m_isBeingDestroyed) {
        member.m_bytesReported += bytes;
        size_t total = m_bytesAllocated.fetch_add(bytes, std::memory_order_relaxed) + bytes;
        if (total > allowed && !m_didRequestCollection.load(std::memory_order_relaxed) && !m_didRequestCollection.exchange(true)) {
            Collector& collector = vm.heap.collector();
            if (!collector.hasPendingGCRequest())
                collector.requestCollection(vm.heap, GCRequest());
        }
        // The collector thread may be waiting for a core.
        if (total > 2 * allowed && !m_collectorHasResponded.load(std::memory_order_relaxed))
            sleep(100_us);
    }
    return m_stopper.load(std::memory_order_relaxed);
}

void VMGroup::waitForCollector(VM& vm, const ScopedLambda<bool()>& isDone)
{
    if (isDone())
        return;
    RELEASE_ASSERT(!currentThreadHasStoppedOthers());

    SuspendLocksScope suspendLocks;
    sanitizeStackForVM(vm);
    vm.heap.setHasAccessInGroup(false);
    didStop(*vm.groupMember(), forCollection | forAnyChange);
    {
        // A change of membership ends no stop, so nothing announces it.
        Locker locker { m_lock };
        while (!isDone())
            m_stopDidEnd.waitFor(m_lock, 1_ms);
    }
    acquireAccess(vm);
}

void VMGroup::stopForPause(bool beginsCollection)
{
    m_collectorHasResponded.store(true, std::memory_order_relaxed);
    for (Seconds patience = initialPatienceOfStop; ; patience = std::min(patience * 2, maximumPatienceOfStop)) {
        {
            Locker locker { m_lock };
            m_collectorWaitsToStop = true;
            while (m_stopper.load() || (beginsCollection && (m_numberOfVMsToAdd || m_numberOfThreadsToResume)))
                m_collectorMayStop.wait(m_lock);
            m_collectorWaitsToStop = false;
            beginStop(forCollection);
        }
        VMGroupMember* straggler = waitForOtherThreads(patience);
        if (!straggler)
            break;

        // The others run until it turns up. If they allocate, they are held up more and more.
        straggler->m_hasBeenInReach.store(false);
        size_t limit = m_bytesAllocated.load() + bytesAllowedPerCycle();
        resumeOtherThreads();
        MonotonicTime deadline = MonotonicTime::now() + patience * 20;
        for (Seconds interval = 100_us; MonotonicTime::now() < deadline; interval = std::min(interval * 2, 20_ms)) {
            if (straggler->m_hasBeenInReach.load() || (straggler->m_stoppedFor.load() & forCollection) || m_bytesAllocated.load() > limit)
                break;
            sleep(interval);
        }
    }

    Locker locker { m_lock };
    m_isCollecting = true;
    for (VMGroupMember* member : m_members)
        member->m_vm.heap.setIsStoppedInGroup(true);
}

void VMGroup::resumeAfterPause(bool endsCollection)
{
    for (VMGroupMember* member : m_members)
        member->m_vm.heap.setIsStoppedInGroup(false);
    if (endsCollection)
        didFinishCollection();
    resumeOtherThreads();
}

bool VMGroup::needsFullCollection()
{
    return m_sizeAfterLastCollection > m_sizeThatCallsForFullCollection || m_rootVM.heap.overCriticalMemoryThreshold();
}

void VMGroup::didFinishCollection()
{
    JSC::Heap& rootHeap = m_rootVM.heap;
    bool wasFull = rootHeap.lastCollectionScope() == CollectionScope::Full;

    AtomStringTable* ownAtomStringTable = Thread::currentSingleton().setCurrentAtomStringTable(m_rootVM.atomStringTable());
    actAsEachVM([&](VM& vm) {
        vm.heap.runCollectionEpilogueWithThreadsStopped();
    });
    m_rootVM.atomStringTable()->removeUnusedSharedAtoms(wasFull);
    Thread::currentSingleton().setCurrentAtomStringTable(ownAtomStringTable);

    size_t size = 0;
    size_t allocatingThreads = 0;
    for (VMGroupMember* member : m_members) {
        size += member->m_vm.heap.m_sizeAfterLastCollect;
        allocatingThreads += !!std::exchange(member->m_bytesReported, 0);
        member->m_vm.heap.m_stringsFoundOnStack.clear();
        member->m_needsEpilogue = true;
    }

    m_sizeAfterLastCollection = size;
    if (wasFull) {
        m_sizeThatCallsForFullCollection = std::max<size_t>(size + Options::largeHeapSize(), rootHeap.proportionalSizeOfGroup(size));
        m_scheduler->didFinishFullCollection();
    }
    if (!Options::gcMaxHeapSize()) {
        size_t bytesForThreads = std::min<size_t>(allocatingThreads, WTF::numberOfProcessorCores()) * Options::edenSizePerJSThread();
        m_bytesAllowed.store(std::max<size_t>({ Options::largeHeapSize(), bytesForThreads, size / 2 }));
    }
    m_bytesAllocated.store(0);
    m_didRequestCollection.store(false);
    m_collectorHasResponded.store(false);

    Locker locker { m_lock };
    m_isCollecting = false;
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
}

void VMGroup::beginDestruction() WTF_IGNORES_THREAD_SAFETY_ANALYSIS
{
    m_destructionLock.lock();
}

void VMGroup::waitForOtherVMsToGetHere() WTF_IGNORES_THREAD_SAFETY_ANALYSIS
{
    unsigned count = m_members.size();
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

    // Another thread's initialization can be seen only while its initializer runs JavaScript.
    while (auto* initialization = findLazyInitialization(group, &property)) {
        for (auto* awaited = initialization; awaited; awaited = findLazyInitialization(group, awaited->vm->groupMember()->awaitedLazyProperty)) {
            if (awaited->vm == &vm)
                return initialization->value;
        }
        SetForScope awaiting { vm.groupMember()->awaitedLazyProperty, &property };
        BlockingScope blocking;
        sleep(100_us);
    }
    if (!(property & lazyTag))
        return property;

    DeferTerminationForAWhile deferTermination { vm };
    VMGroup::LazyInitialization initialization { &property, &vm, 0, s_innermostLazyInitialization };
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

VM* BlockingScope::enter()
{
    VM* vm = s_currentVM;
    if (!vm || !vm->group()->isRunning(*vm) || vm->group()->currentThreadHasStoppedOthers())
        return nullptr;
    vm->heap.releaseAccess();
    return vm;
}

void BlockingScope::leave(VM& vm)
{
    vm.heap.acquireAccess();
}

bool VMGroup::isRunning(const VM& vm) const
{
    return vm.groupMember()->m_isRunning;
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
