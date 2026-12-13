#include "config.h"

#include "CodeBlockSet.h"
#include "LLIntPCRanges.h"
#include "WaiterListManager.h"
#include "MachineStackMarker.h"
#include "PyCAPI.h"
#include "PreventCollectionScope.h"
#include "PyRemoteDebugging.h"
#include "SetForScopeOfThread.h"
#if ENABLE(AOT)
#include "AOTFaultHandler.h"
#pragma push_macro("ID")
#undef ID
#include "AOTImage.h"
#pragma pop_macro("ID")
#endif

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <wtf/Condition.h>
#include <wtf/MainThread.h>
#if USE(MIMALLOC)
#include <bmalloc/mimalloc.h>
#elif BUSE(LIBPAS)
#include <bmalloc/pas_heap_lock.h>
#endif
#if OS(LINUX)
#include <linux/futex.h>
#elif OS(FREEBSD)
#include <pthread_np.h>
#include <sys/umtx.h>
#define MAP_NORESERVE 0
#else
#include <mach/mach.h>
#include <mach/mach_vm.h>
extern "C" int __ulock_wait(uint32_t operation, void* address, uint64_t value, uint32_t microseconds);
extern "C" int __ulock_wake(uint32_t operation, void* address, uint64_t value);
#endif

namespace JSC::Py {

// What the runtime and the VM know of a thread, while it does not hold the lock.
struct ThreadForC {
    RefPtr<Runtime> runtime { currentRuntime };
    uint64_t ident { 0 };
    uint64_t serialNumber { ++count };
    int gilStateCount { 1 };
    unsigned status { 0 };
    static inline std::atomic<uint64_t> count;
};
struct Identity {
    void swap(bool isOwn = false)
    {
        std::swap(sequence, Thread::currentSingleton().sequence()), std::swap(runLoop, RunLoop::borrowed()), std::swap(runtime, current);
#if ENABLE(AOT)
        AOT::Image::swapCurrentOfThread(image);
#endif
        embedder.swapIdentity(ofEmbedder, isOwn);
    }
    uint32_t sequence { 0 };
    RunLoop* runLoop { nullptr };
    Runtime* runtime { nullptr };
#if ENABLE(AOT)
    std::pair<const AOT::Image*, bool> image { };
#endif
    std::array<uintptr_t, 8> ofEmbedder { };
    static inline thread_local Runtime* current;
};
static void setRunningThread(Thread* thread) { vm().heap.machineThreads().onlyThreadToSuspend = rt().hasMovedFrames ? std::nullopt : std::optional(thread); }
static Lock allThreadsLock;
static auto& allThreads()
{
    static NeverDestroyed<UncheckedKeyHashSet<PyThread*>> result;
    return result.get();
}
struct PyThread : ThreadForC, ThreadState {
    ~PyThread() { (Locker { allThreadsLock }, allThreads().remove(this)), fastFree(suspendedPool.cells), fastFree(suspendedPool.firstToRelease); }
    void leaveScopes()
    {
        static constexpr auto save = [](void* address, size_t size, const void* valueOutsideScopes) {
            TRY_VOID(memcmp(address, valueOutsideScopes, size));
            rt().lastThread->variables.append({ address, size });
            memcpy(rt().lastThread->variables.last().value, address, size), memcpy(address, valueOutsideScopes, size);
        };
        scopes = this == rt().thread ? scopes : ScopeOfThread::swapAll(scopes);
        moduleQueue = std::exchange(vm().m_synchronousModuleQueue, nullptr);
        visitedObjects.swap(vm().stringRecursionCheckVisitedObjects);
        vm().saveVariablesOfPythonThread(save), embedder.saveVariablesOfThread(global(), save);
    }
    void enterScopes()
    {
        for (auto& variable : variables)
            memcpy(variable.address, variable.value, variable.size);
        variables.shrink(0);
        vm().m_synchronousModuleQueue = std::exchange(moduleQueue, nullptr);
        visitedObjects.swap(vm().stringRecursionCheckVisitedObjects);
        scopes = ScopeOfThread::swapAll(scopes);
        vm().didSwitchPythonThreads(), embedder.didSwitchThreads(global());
        if (rt().hasSeenTermination && !vm().hasTerminationRequest() && (mustEnd() || isCutShort()))
            vm().notifyNeedTermination();
    }
    void swapState()
    {
        ++swapCount, WTF::compilerFence();
        std::ranges::swap_ranges(asMutableByteSpan<ThreadState>(*this), asMutableByteSpan<ThreadState>(rt()));
        auto move = [](auto& from, auto& to) {
            auto old = std::exchange(to, from);
            WTF::compilerFence(), from = old;
        };
        swapCount & 2 ? (move(vm().topCallFrame, topCallFrame), move(vm().topEntryFrame, topEntryFrame)) : (move(topCallFrame, vm().topCallFrame), move(topEntryFrame, vm().topEntryFrame));
        std::swap(entryScope, vm().entryScope);
        std::swap(frameKey, vm().pythonFrameKey);
#if ENABLE(EXCEPTION_SCOPE_VERIFICATION)
        std::swap(topExceptionScope, rt().topExceptionScope(vm()));
#endif
        WTF::compilerFence(), ++swapCount;
    }
    // Only the frames after the last reentry can change without the lock.
    NEVER_INLINE SUPPRESS_ASAN void describeStack()
    {
        SPILL_REGISTERS();
        auto* top = static_cast<uintptr_t*>(currentStackPointer());
        auto& bounds = (ownerOfStack = &Thread::currentSingleton())->stack();
        restOfStack = !bounds.contains(top) ? std::max<void*>(top, std::bit_cast<void*>(rt().topOfForeignStack)) : bounds.contains(rt().life.reentry) ? std::max<void*>(top, rt().life.reentry) : bounds.origin();
        topOfStack.resize(static_cast<uintptr_t*>(restOfStack) - top);
        for (uintptr_t& word : topOfStack)
            word = *const_cast<volatile uintptr_t*>(top++);
        setRunningThread(nullptr);
    }
    void park(Nanoseconds timeout)
    {
        [[maybe_unused]] timespec time { timeout / 1'000'000'000, timeout % 1'000'000'000 };
#if OS(LINUX)
        syscall(SYS_futex, &wasWoken, FUTEX_WAIT_PRIVATE, 0, timeout < 0 ? nullptr : &time);
#elif OS(FREEBSD)
        _umtx_op(&wasWoken, UMTX_OP_WAIT_UINT_PRIVATE, 0, nullptr, timeout < 0 ? nullptr : &time);
#else
        __ulock_wait(1, &wasWoken, 0, timeout < 0 ? 0 : std::min<Nanoseconds>(timeout / 1000 + 1, UINT32_MAX));
#endif
        wasWoken = 0;
    }
    void wake()
    {
        wasWoken = 1;
#if OS(LINUX)
        syscall(SYS_futex, &wasWoken, FUTEX_WAKE_PRIVATE, 1);
#elif OS(FREEBSD)
        _umtx_op(&wasWoken, UMTX_OP_WAKE_PRIVATE, 1, nullptr, nullptr);
#else
        __ulock_wake(1, &wasWoken, 0);
#endif
    }
    struct Variable {
        void* address;
        size_t size;
        uint64_t value[2] { };
    };
    Vector<Variable> variables;
    UncheckedKeyHashSet<JSObject*> visitedObjects;
    Vector<uintptr_t, 64> topOfStack;
    void* restOfStack { nullptr };
    Thread* ownerOfStack { nullptr };
    ScopeOfThread* scopes { nullptr }; // While it runs, those further out on the stack.
    VM::SynchronousModuleQueue* moduleQueue { nullptr };
    std::optional<Identity> ownIdentity;
    bool keepsIdentityOfVM { false };
    Pool suspendedPool { };
    CallFrame* topCallFrame { nullptr };
    EntryFrame* topEntryFrame { nullptr };
    VMEntryScope* entryScope { nullptr };
    ExceptionScope* topExceptionScope { nullptr };
    Exception* exception { nullptr };
    uintptr_t frameKey { UINTPTR_MAX };
    void* stackPointerAtVMEntry { nullptr };
    unsigned lockCount { 1 };
    uint64_t switchCountAtSuspension { UINT64_MAX };
    uint64_t nativeID { 0 };
    uint8_t swapCount { 0 }; // Of halves.
    bool isDaemon { true }, isListed { true }, wantsLock { false };
    std::span<char> stack { };
    std::atomic<uint32_t> wasWoken { 0 };
    bool hasToHear() { return heard != runtime->root->terminationRequests && (runtime->root->isStopping || mayBeCutShort); }
    std::atomic<unsigned> heard { 0 };
    std::atomic<bool> isBlocking { false }, mayBeCutShort { false };
    Waiter* waiter { nullptr };
    bool isKnown { (Locker { allThreadsLock }, allThreads().add(this).isNewEntry) };
};

// Decides which thread takes the JSLock.
struct Runtime::GlobalLock {
    Lock lock;
    Condition condition, didSwitch;
    Runtime* holder { nullptr };
    uint64_t switchCount { 0 }, lastHolder { 0 };
    std::atomic<bool> isWanted { false };
};
void Runtime::destroyThreads() { delete (config.ownsLock ? globalLock : nullptr), delete identity; }
void gatherRootsOfThreads(VM& vm, Thread* conductor, const ScopedLambda<void(void*, void*)>& add)
{
    auto& machineThreads = vm.heap.machineThreads();
    Locker locker { machineThreads.getLock() };
    UncheckedKeyHashMap<Thread*, void*> unchanged;
    for (PyThread* thread : vm.pythonRuntime->threads) {
        add(thread->variables.begin(), thread->variables.end());
        Thread* owner = thread->ownerOfStack;
        if (!owner || owner == conductor || owner == machineThreads.onlyThreadToSuspend.value_or(owner) || !machineThreads.threads(locker).contains(owner))
            continue;
        add(thread->topOfStack.begin(), thread->topOfStack.end());
        if (void*& rest = unchanged.add(owner, owner->stack().origin()).iterator->value; owner->stack().contains(thread->restOfStack))
            rest = std::min(rest, thread->restOfStack);
    }
    for (auto [owner, rest] : unchanged)
        add(rest, owner->stack().origin());
}

// An interrupt waits for JavaScript to return. The next one does not.
static PyThread* interrupter;
static std::atomic<bool> isUrgent;
void insistOnInterrupt(bool insists) { interrupter && (isUrgent = insists) ? interrupter->wake() : void(); }
void watchForInterrupts()
{
    TRY_VOID(rt().config.ownsProcess && currentRuntime == mainRuntime);
    vm().ensureTerminationException();
    sigset_t all, previous;
    sigfillset(&all), pthread_sigmask(SIG_BLOCK, &all, &previous); // The new thread unblocks the signal that suspends it.
    Thread::create("Interrupter"_s, [&vm = vm(), thread = interrupter = new PyThread] {
        for (;;)
            thread->park(-1), isUrgent ? vm.notifyNeedTermination() : void();
    })->detach();
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);
}
static bool isInterrupted(VM& vm) { return isUrgent && &vm == &mainRuntime->vm && currentThreadIdent() == mainRuntime->identOfMainThread; }
bool mustStopBlocking(VM& vm) { return isInterrupted(vm) || mustEnd() || isCutShort(); }

// A VM that stops runs no more code. A run that is cut short is a KeyboardInterrupt, again and again until Python has left it.
static bool isToEnd() { return rt().root->identOfFinalizingThread == currentThreadIdent() ? rt().root->isStoppedByForce : rt().root->isStopping || (!rt().root->ownsVM && embedder.isStopping(rt().root->global)); }
static bool isToBeCutShort() { return rt().seesJavaScript && !rt().finalizingThread && embedder.isCutShort() == TriState::True; }
bool mustEnd() { return isToEnd() && rt().isInitialized && !vm().traps().isDeferringTermination(); }
bool isCutShort() { return isToBeCutShort() && !vm().traps().isDeferringTermination(); }
bool belongsToPython(CallFrame* callFrame) { return callFrame && !mayBeCompiled() && isPython(callFrame->isNativeCalleeFrame() || callFrame->codeBlock() || callFrame->callerFrameOrEntryFrame() == vm().topEntryFrame ? callFrame : callFrame->callerFrame()); }
static bool isTidyingUp() { return rt().interruptOfRun || rt().finalizesAfterInterrupt; }
bool isRunningPython() { return attached && !Departure::current() && (!vm().topCallFrame || vm().topCallFrame > static_cast<void*>(rt().life.reentry) || belongsToPython(vm().topJSCallFrame())); }
bool seemsToBeRunning(VM& vm)
{
    TRY_KEEPING(attached && vm.pythonRuntime == currentRuntime && !Departure::current());
    CallFrame* frame = vm.topCallFrame;
    if (!frame || frame > static_cast<void*>(rt().life.reentry))
        return true;
    if (void* caller = frame->unsafeCallerFrameOrEntryFrame(); !frame->unsafeCodeBlock() && Thread::currentSingleton().stack().contains(caller))
        frame = static_cast<CallFrame*>(caller);
    CodeBlock* codeBlock = frame->unsafeCodeBlock();
    Locker locker { vm.heap.codeBlockSet().getLock() };
    return vm.heap.codeBlockSet().contains(locker, codeBlock) && codeBlock->isPython();
}
bool defersTermination() { return !rt().isInitialized || (isTidyingUp() && isRunningPython() && !mustEnd()); }
bool isTerminationForThisThread()
{
    if (rt().hasSeenTermination = true; mustEnd() || isCutShort())
        return true;
    TRY(isInterrupted(vm()) && isUrgent.exchange(false) && takeInterrupt());
    if (rt().life.reentry == rt().reentryOfEventLoop)
        signal(SIGINT, SIG_DFL), ::raise(SIGINT);
    return rt().interruptsJS = true;
}
bool finishInterruptOfJS()
{
    TRY((std::exchange(rt().interruptsJS, false) || isCutShort()) && !mustEnd());
    vm().cancelTermination();
    raiseObject(ty().KeyboardInterrupt);
    if (isCutShort())
        isTidyingUp() ? void() : reportDeath(rt().interruptOfRun = currentError()), rt().wasCutShort = true, vm().notifyNeedTermination();
    return true;
}
bool checkTerminationSlow()
{
    if (unsigned count = rt().root->terminationRequests; !mustEnd())
        rt().thread->heard = count;
    TRY_OR(return true, isTerminationRequested());
    if (vm().traps().isDeferringTermination() && (isToEnd() || isToBeCutShort()))
        vm().setHasTerminationRequest();
    return vm().traps().handleTraps(VMTraps::NeedTermination), !vm().hasPendingTerminationException();
}
void didCutShort(VM& vm) { vm.pythonRuntime && (rt().interruptOfRun = nullptr, rt().wasCutShort = false); }
NEVER_INLINE bool interruptIfNewPlace()
{
    static NeverDestroyed<UncheckedKeyHashSet<uint64_t>> places;
    uint64_t place = 1;
    auto** frame = static_cast<void**>(__builtin_frame_address(0));
    for (unsigned i = 0; i < Options::stressPythonInterrupts() && !isJITPC(frame[1]) && !LLInt::isLLIntPC(frame[1]) && *frame > frame; ++i, frame = static_cast<void**>(*frame))
        place = place * 1000003 + std::bit_cast<uintptr_t>(frame[1]);
    TRY_OR(return true, rt().attempt == Runtime::Attempt::None && !rt().isFindingType && !rt().isUnobserved && !hasError() && places->add(place / 2 + 1).isNewEntry);
    return rt().expectsInterrupt = false, raiseObject(ty().KeyboardInterrupt);
}

static bool isInterruptingCalls;
static struct sigaction formerAction;
static void didInterruptCall(int signal, siginfo_t* info, void* context)
{
    TRY_VOID(info->si_pid != getpid() && formerAction.sa_handler != SIG_DFL && formerAction.sa_handler != SIG_IGN);
    formerAction.sa_flags & SA_SIGINFO ? formerAction.sa_sigaction(signal, info, context) : formerAction.sa_handler(signal);
}
static void stopInterruptingCalls()
{
    if (struct sigaction current; !sigaction(SIGURG, &formerAction, &current) && current.sa_sigaction != didInterruptCall)
        sigaction(SIGURG, &current, nullptr);
    isInterruptingCalls = false;
}
static void interruptCalls()
{
    Locker locker { allThreadsLock };
    TRY_VOID(!std::exchange(isInterruptingCalls, true));
    struct sigaction action { };
    action.sa_sigaction = didInterruptCall, action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGURG, &action, &formerAction);
    pthread_t helper;
    pthread_create(&helper, nullptr, [](void*) -> void* {
        for (int interval = 100;; usleep(interval = std::min(interval * 2, 50'000))) { // The signal may come before the call.
            Locker locker { allThreadsLock };
            auto blocked = allThreads() | std::views::filter([](PyThread* thread) { return thread->isBlocking && thread->hasToHear(); });
            if (blocked.begin() == blocked.end())
                return stopInterruptingCalls(), nullptr;
            for (PyThread* thread : blocked) {
                thread->waiter ? thread->waiter->notifyOfTerminationRequest() : thread->wake();
#if OS(LINUX)
                syscall(SYS_tgkill, getpid(), thread->nativeID, SIGURG);
#else
                pthread_kill(std::bit_cast<pthread_t>(thread->ident), SIGURG);
#endif
            }
        }
    }, nullptr) ? stopInterruptingCalls() : void(pthread_detach(helper));
}
void setBlocking(PyThread* thread, bool isBlocking)
{
    if (!isBlocking)
        return thread->isBlocking.store(false, std::memory_order_relaxed);
    thread->mayBeCutShort.store(rt().seesJavaScript && embedder.isCutShort() != TriState::False, std::memory_order_relaxed);
    if (thread->isBlocking = true; thread->hasToHear()) [[unlikely]]
        SetForScope(errno, 0), interruptCalls();
}
static void stop(Runtime& root)
{
    TRY_VOID(!root.isStopping.exchange(true));
    for (auto& interpreter : allInterpreters())
        interpreter->isSubinterpreter && interpreter->root == &root ? interpreter->vm.notifyNeedTermination() : void();
    ++root.terminationRequests, interruptCalls();
}
void didRequestTermination(VM& vm)
{
    Runtime& runtime = *vm.pythonRuntime;
    if (!runtime.ownsVM && embedder.isStopping(runtime.global))
        stop(runtime);
    else if (!runtime.ownsVM && !(attached && currentRuntime == &runtime) && !isUrgent)
        ++runtime.terminationRequests, interruptCalls();
    runtime.requestPendingWork();
}
void interruptThreads() { stop(rt()); }
void endOtherThreads()
{
    vm().ensureTerminationException();
    for (rt().hasSeenTermination = true, stop(rt()); rt().threads.containsIf([](PyThread* thread) { return !thread->stack.empty() || (thread->life.reentry && thread->ident != currentThreadIdent()); });)
        parkThread(-1);
}
void willUnwindForTermination(CallFrame* callFrame) { belongsToPython(callFrame) && finishInterruptOfJS(); }

template<typename Visitor> void Runtime::visitThreads(Visitor& visitor)
{
    for (PyThread* other : threads) {
        visitor.appendValues(reinterpret_cast<WriteBarrier<Unknown>*>(other->threadRoots().data()), other->threadRoots().size());
        other->life.forEachCounted([&](JSCell* cell) { visitor.appendUnbarriered(cell); });
        visitor.appendUnbarriered(other->exception);
        VM::SynchronousModuleQueue::visit(visitor, other->moduleQueue);
    }
}
template void Runtime::visitThreads(SlotVisitor&);
template void Runtime::visitThreads(AbstractSlotVisitor&);

// Stacks

static void unmap(std::span<char> memory) { memory.empty() || munmap(memory.data(), memory.size()); }
static std::span<char> reserve(size_t size, char* start = nullptr, int flags = 0)
{
    std::span result { static_cast<char*>(mmap(start, size, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE | flags, -1, 0)), size };
    return result.data() == MAP_FAILED ? result.first(0) : !start || start == result.data() ? result : (unmap(result), result.first(0));
}
static thread_local std::span<char> ownReservation;
static thread_local char* initialEndOfStack;
static char* endOfStack() { return std::bit_cast<char*>(roundUpToMultipleOf(pageSize(), std::bit_cast<uintptr_t>(Thread::currentSingleton().stack().end()))); }
static bool growStackTo(char* target)
{
    char* end = endOfStack();
    TRY_OR(return true, target < end);
    target = std::bit_cast<char*>(roundDownToMultipleOf(pageSize(), std::bit_cast<uintptr_t>(target)));
#if OS(LINUX)
    // The kernel extends the stack when it is written to, but not up to accessible memory.
    if (char* start = ownReservation.data() ?: end; target - MB < start && WTF::isMainThread() && !syscall(SYS_clock_gettime, CLOCK_MONOTONIC, end) && !reserve(start - target + 16 * MB, target - 16 * MB, MAP_FIXED_NOREPLACE).empty())
        ownReservation = { target - 16 * MB, end };
#elif OS(DARWIN)
    if (rlimit limit; WTF::isMainThread() && !getrlimit(RLIMIT_STACK, &limit) && limit.rlim_max != RLIM_INFINITY)
        ownReservation = { static_cast<char*>(Thread::currentSingleton().stack().origin()) - limit.rlim_max, end };
#endif
    TRY(!ownReservation.empty() && target - MB >= ownReservation.data() && !mprotect(target, end - target, PROT_READ | PROT_WRITE));
    Thread::currentSingleton().didGrowStack(target);
    return embedder.didGrowStack(), true;
}
static char* endOfUsableStack(size_t forPython) { return static_cast<char*>(vm().stackPointerAtVMEntry()) - rt().stackForNativeCode - forPython; }
static void updateStackLimit() { vm().setExtraStackUsage(rt().stackForNativeCode + rt().stackForPython - Options::maxPerThreadStackUsage()); }
bool setStackForPython(size_t size)
{
    TRY(growStackTo(endOfUsableStack(size)));
    rt().peakOfStackForPython = std::max(rt().peakOfStackForPython, rt().stackForPython = size);
    return rt().isStackExhausted = false, updateStackLimit(), true;
}
// It has larger frames than that of CPython.
bool growStackForNativeCode()
{
    TRY(!rt().topOfForeignStack && !std::exchange(rt().hasGrownStackForNativeCode, true) && growStackTo(endOfUsableStack(rt().stackForPython + 3 * rt().stackForNativeCode)));
    return rt().stackForNativeCode *= 4, updateStackLimit(), true;
}
static void discardStackBelow(char* address) { madvise(endOfStack(), roundDownToMultipleOf<size_t>(pageSize(), address - endOfStack()), MADV_DONTNEED); }
void shrinkStack() { sanitizeStackForVM(vm()), discardStackBelow(endOfUsableStack(rt().peakOfStackForPython = rt().stackForPython)); }
static void measureStack(size_t limit = SIZE_MAX)
{
    initialEndOfStack = initialEndOfStack ?: endOfStack();
    char* start = static_cast<char*>(vm().stackPointerAtVMEntry());
    rt().hasGrownStackForNativeCode = false;
    rt().stackForNativeCode = std::min<size_t>(start - (start > initialEndOfStack + 256 * KB ? initialEndOfStack : growStackTo(start - 8 * MB) ? start - 8 * MB : endOfStack()), limit);
}
API(PyUnstable_ThreadState_ResetStackProtection)() { rt().topOfForeignStack = 0, updateStackLimit(); }
API(PyUnstable_ThreadState_SetStackProtection)(void*, char* start, size_t size) -> bool
{
    TRY(size >= 3 * stackMargin || valueError("stack_size must be at least %zu bytes", 3 * stackMargin));
    rt().topOfForeignStack = std::bit_cast<uintptr_t>(start + size);
    return vm().setExtraStackUsage(static_cast<char*>(vm().stackPointerAtVMEntry()) - start - Options::maxPerThreadStackUsage()), true;
}

// That of the last thread to end.
static Lock spareStackLock;
static std::pair<std::span<char>, pthread_t> spareStack;
static std::span<char> exchangeSpareStack(decltype(spareStack) stack)
{
    if (Locker locker { spareStackLock }; std::swap(stack, spareStack), stack.first.empty())
        return { };
    return pthread_join(stack.second, nullptr), stack.first;
}
static std::span<char> takeStack(size_t size)
{
    rlimit limit;
    bool hasAddressesToSpare = std::bit_cast<uintptr_t>(&limit) >> 44 && !getrlimit(RLIMIT_AS, &limit) && limit.rlim_cur == RLIM_INFINITY;
    size_t room = std::bit_ceil(std::clamp<size_t>(rt().recursionLimit * KB, hasAddressesToSpare ? GB + 3 * size : MB, 64 * GB + 3 * size));
    auto result = exchangeSpareStack({ });
    if (result.size() < size + room || mprotect(result.data(), result.size() - size, PROT_NONE))
        unmap(std::exchange(result, { }));
    for (; result.empty() && room >= pageSize(); room /= 4)
        result = reserve(size + room);
    return result.empty() || !mprotect(result.last(size).data(), size, PROT_READ | PROT_WRITE) ? result : (unmap(result), result.first(0));
}

static thread_local PyThread* lastAttached;
static thread_local uint64_t ownNativeID;
static void takeGlobalLock(PyThread* thread)
{
    auto& global = *rt().globalLock;
    auto isExcludedBy = [&](Runtime* runtime) { return runtime->isFinalizing && thread != runtime->finalizingThread && runtime->identOfFinalizingThread != currentThreadIdent(); };
    auto mustHang = [&] { return isExcludedBy(currentRuntime) || isExcludedBy(rt().root); };
    thread->nativeID = nativeThreadID(), thread->wantsLock = true;
    Locker locker { global.lock };
    while (global.holder && !mustHang()) {
        uint64_t count = global.switchCount;
        if (!global.condition.waitFor(global.lock, Seconds::fromMicroseconds(rt().switchIntervalInMicroseconds)) && global.holder && count == global.switchCount)
            global.isWanted = true, global.holder->requestPendingWork();
    }
    bool hangs = mustHang();
    if (global.isWanted = false; !hangs)
        global.lastHolder = thread->nativeID, global.holder = currentRuntime, thread->wantsLock = false, WTF::storeStoreFence();
    ++global.switchCount;
    global.didSwitch.notifyAll();
    if (hangs) {
        global.condition.notifyOne();
        for (locker.unlockEarly();;)
            pause();
    }
}

void initializeThreads()
{
    rt().globalLock = rt().config.ownsLock ? new Runtime::GlobalLock : rt().root->globalLock;
    rt().threads.append(attached = lastAttached = rt().thread = new PyThread);
    takeGlobalLock(attached);
    if (Identity own; !rt().ownsVM) {
        Identity::current = currentRuntime;
        own.swap(true), rt().identity = new Identity(own), own.swap(true);
        rt().identity->runLoop = &vm().runLoop();
        rt().lastThread = attached;
        rt().isInEventLoop = !rt().config.ownsProcess;
    }
    attached->swapCount = 2;
    rt().life.pool = &pool;
    Thread::setSurvivesFailedCreation(), keepToInheritedLimits();
    rt().thread->ident = currentThreadIdent();
    rt().identOfMainThread = rt().isSubinterpreter ? rt().root->identOfMainThread : currentThreadIdent();
    rt().life.stackOrigin = std::bit_cast<uintptr_t>(Thread::currentSingleton().stack().origin());
    if (rlimit limit; rt().config.ownsProcess && !initialEndOfStack && WTF::isMainThread() && !getrlimit(RLIMIT_STACK, &limit) && limit.rlim_cur == RLIM_INFINITY)
        growStackTo(endOfStack() - GB);
    measureStack(rt().config.ownsProcess ? SIZE_MAX : Options::maxPerThreadStackUsage());
    updateStackLimit();
}

bool isMainThread() { return !rt().isSubinterpreter && currentThreadIdent() == rt().identOfMainThread; }
void parkThread(Nanoseconds timeout) { runWithoutLock([timeout, thread = rt().thread] { thread->park(timeout); }); }
void wakeThread(PyThread* thread) { thread->wake(); }
PyThread* threadWithSerialNumber(uint64_t number)
{
    auto found = std::ranges::find(rt().threads, number, &PyThread::serialNumber);
    return found == rt().threads.end() ? nullptr : *found;
}
void wakeMainThread(Runtime& runtime)
{
    runtime.threads[0]->wake();
    if (!runtime.ownsVM)
        embedder.wakeEventLoop(runtime.global);
}

PyThread* suspendThread()
{
    if (rt().seesJavaScript)
        isMainThread() ? void(rt().mustWakeEventLoop = true) : rt().depthBelowJS ? didCallJS() : void();
    if (vm().heap.isObservedByPython && isTracingAllocations()) [[unlikely]]
        rememberOriginOfThread();
    PyThread* thread = std::exchange(rt().thread, attached = nullptr);
    if ((thread->exception = vm().exceptionForInspection()))
        rt().clearException();
    rt().suspendedAsyncContext = exchangeAsyncContext(None), rt().hasPutOffYielding = false;
    thread->stackPointerAtVMEntry = vm().stackPointerAtVMEntry();
    rt().life.suspendedAt = std::bit_cast<uintptr_t>(&thread);
    thread->describeStack();
    Thread::currentSingleton().setSavedLastStackTop(vm().lastStackTop());
    rt().life.pool = &(thread->suspendedPool = std::exchange(pool, { }));
    thread->swapState();
    std::swap(thread->scopes, ScopeOfThread::innermost());
    thread->lockCount = vm().apiLock().releaseForPythonThread();
    if (thread->ownIdentity && !thread->keepsIdentityOfVM)
        thread->ownIdentity->swap(), thread->ownIdentity.reset();
    auto& global = *rt().globalLock;
    setBlocking(thread, true);
    if (rt().isStopping && rt().finalizingThread && !thread->life.reentry)
        rt().finalizingThread->wake();
    Locker locker { global.lock };
    global.holder = nullptr;
    thread->switchCountAtSuspension = global.switchCount;
    global.condition.notifyOne();
    if (global.isWanted)
        global.didSwitch.wait(global.lock, [&, count = global.switchCount] { return count != global.switchCount; });
    return thread;
}

void resumeThread(PyThread* thread)
{
    SetForScope preserveErrno(errno, 0);
    makeCurrent(thread->runtime.get());
    setBlocking(thread, false);
    takeGlobalLock(thread);
    if (Identity::current != currentRuntime && rt().identity) [[unlikely]] {
        thread->ownIdentity.emplace(*rt().identity).swap();
#if ENABLE(AOT)
        if (vm().hasCompiledCode())
            AOT::takeFaultsOfThisThreadOnAnotherStack();
#endif
    }
    vm().apiLock().acquireForPythonThread(thread->lockCount);
    rt().hasMovedFrames |= std::exchange(thread->ownerOfStack, nullptr) != &Thread::currentSingleton() && thread->life.reentry;
    setRunningThread(&Thread::currentSingleton());
    thread->swapState();
    if (rt().lastThread != thread && rt().identity) {
        if (rt().lastThread)
            rt().lastThread->leaveScopes();
        (rt().lastThread = thread)->enterScopes();
    }
    std::swap(thread->scopes, ScopeOfThread::innermost());
    rt().life.pool = &(pool = std::exchange(thread->suspendedPool, { }));
    rt().life.reentry || (!rt().ownsVM && thread->isListed && thread == rt().threads[0]) ? vm().setStackPointerAtVMEntry(thread->stackPointerAtVMEntry) : measureStack();
    attached = lastAttached = rt().thread = thread;
    exchangeAsyncContext(rt().suspendedAsyncContext);
    rt().life.stackOrigin = std::bit_cast<uintptr_t>(Thread::currentSingleton().stack().origin());
    if (thread->exception)
        rt().setException(std::exchange(thread->exception, nullptr));
    if (thread->switchCountAtSuspension + 1 != rt().globalLock->switchCount || !rt().life.reentry)
        updateStackLimit(), rt().requestPendingWork();
    if (rt().mustWakeEventLoop && isMainThread())
        rt().mustWakeEventLoop = rt().isEventLoopGuest;
}

void runWithoutLock(const ScopedLambda<void()>& function)
{
    int error;
    reenter([&] {
        PyThread* thread = suspendThread();
        function();
        error = errno;
        resumeThread(thread);
    });
    errno = error;
}

bool mayHaveThreads(VM& vm) { return vm.pythonRuntime && attached && rt().mayHaveThreads() && !rt().isFinalizing && !vm.heap.isDeferred(); }
bool mindsBlocking(VM& vm) { return vm.pythonRuntime && (interrupter || mayHaveThreads(vm)); }
void whileOtherThreadsRun(VM& vm, const ScopedLambda<void()>& blockingCall, Waiter* waiter)
{
    if (!mayHaveThreads(vm))
        return attached ? (BlockingCall(), blockingCall()) : blockingCall();
    auto forgetWaiter = makeScopeExit([] { Locker { allThreadsLock }, attached->waiter = nullptr; });
    attached->waiter = waiter;
    InOrder inOrder;
    SetForScope depth(rt().depthBelowJS, rt().depthBelowJS + 1);
    runWithoutLock(blockingCall);
}

void yieldToOtherThreads()
{
    // JavaScript counts on calls to end in the reverse order of their start.
    auto wouldUpsetOrder = [] { return rt().depthBelowJS && rt().threads.containsIf([](PyThread* thread) { return thread != rt().thread && thread->depthBelowJS; }); };
    if (rt().globalLock->isWanted && !vm().heap.isDeferred() && !(rt().hasPutOffYielding = !rt().hasPutOffYielding && wouldUpsetOrder())) {
        runWithoutLock([] { });
        rt().hasPendingWork &= Runtime::Collection | rt().globalLock->isWanted.load();
    }
}

Exception* exceptionOf(PyThread* thread) { return thread == rt().thread ? vm().exceptionForInspection() : thread->exception; }
void inEachThread(const ScopedLambda<void(PyThread*)>& function)
{
    rt().thread ? rt().thread->swapState() : void();
    for (PyThread* thread : rt().threads)
        thread->swapState(), function(thread), thread->swapState();
    rt().thread ? rt().thread->swapState() : void();
}

PyDict* mapThreads(const ScopedLambda<JSValue()>& function)
{
    DeferGC deferGC(vm());
    PyDict* result = newDict();
    inEachThread([&](PyThread* thread) {
        if (JSValue value = function())
            result->set(pyInt(thread->ident), value);
    });
    return result;
}

void visitStacks(const StackVisitor& visitor)
{
    for (PyThread* thread : rt().threads | std::views::reverse) {
        auto frame = !visitor.thread(thread->ident) ? std::nullopt : thread == rt().thread ? frameInfoAt() : firstFrom(thread->topCallFrame, thread->topEntryFrame);
        while (frame && visitor.frame(view(asStr(frame->code->filename)), frame->code->lineAt(frame->lasti), view(asStr(frame->code->name))))
            frame = frame->caller();
    }
}

int64_t holderOfLock(Runtime& runtime) { return runtime.globalLock->holder ? runtime.globalLock->lastHolder : 0; }
RemoteLock lockOf(Process& process, Runtime* runtime)
{
    auto* lock = TRY(process(runtime->globalLock));
    return { process(lock->switchCount), process(lock->lastHolder), !!process(lock->holder) };
}
std::optional<Copies<RemoteThread>> threadsOf(Process& process, Runtime* runtime, bool wantsOnlyStacks)
{
    Copies<RemoteThread> result;
    VM* vm = process(runtime->addressOfVM);
    auto* lock = process(runtime->globalLock);
    for (PyThread* thread : process.items(runtime->threads) | std::views::reverse) {
        if (process(thread->swapCount) & 1) {
            TRY(wantsOnlyStacks), result.append({ .ident = process(thread->ident), .topCallFrame = process(thread->topCallFrame) ?: process(vm->topCallFrame), .topEntryFrame = process(thread->topEntryFrame) ?: process(vm->topEntryFrame) });
            continue;
        }
        bool isSwapped = process(thread->swapCount) & 2, holdsLock = process(lock->holder) == runtime && process(lock->lastHolder) == process(thread->nativeID);
        ThreadState* state = isSwapped ? runtime : static_cast<ThreadState*>(thread);
        result.append({ process(thread->nativeID), process(thread->serialNumber), process(thread->ident), state, process(isSwapped ? vm->topCallFrame : thread->topCallFrame), process(isSwapped ? vm->topEntryFrame : thread->topEntryFrame), isSwapped && holdsLock, holdsLock,
            process(thread->wantsLock), process(runtime->isSubinterpreter) ? process(runtime->threadRunningMain) == thread : process(thread->ident) == process(runtime->identOfMainThread),
            process(thread->exception) || (isSwapped && process(*vm->addressOfException())) || unlessNone(process(state->handledException)) });
    }
    return result;
}

void forEachThreadState(const ScopedLambda<void(ThreadState&)>& function)
{
    for (PyThread* thread : rt().threads)
        thread == rt().thread ? function(rt()) : function(*thread);
}

// Locks

struct Mutex::Waiter {
    PyThread* thread;
    Nanoseconds timeToBeFair;
    Waiter* next { nullptr };
    bool wasHandedLock { false };
};

Truth Mutex::lockSlow(Nanoseconds timeout, Signals signals)
{
    TRY(signals >= IgnoreSignals || checkTermination());
    if (timeout < 0 && signals < IgnoreSignals && (rt().isFinalizing || (rt().isStopping && rt().threads.size() == 1)))
        return raise(ty().PythonFinalizationError, "cannot acquire lock at interpreter finalization");
    Deadline deadline(timeout);
    Waiter waiter { rt().thread, monotonicTime() + 1'000'000 };
    auto linkTo = [&](Waiter* target) {
        Waiter** link = &firstWaiter;
        while (*link && *link != target)
            link = &(*link)->next;
        return link;
    };
    for (; isLocked && !(signals == IgnoreSignals && rt().root->isStopping); timeout = deadline.remaining()) {
        if (!timeout)
            return false;
        *linkTo(nullptr) = &waiter;
        if (parkThread(timeout); waiter.wasHandedLock)
            return true;
        if (Waiter** link = linkTo(&waiter); *link)
            *link = std::exchange(waiter.next, nullptr);
        if (signals < IgnoreSignals && !checkSignals()) {
            if (!isLocked)
                unlock();
            return { };
        }
    }
    return isLocked = true;
}

void Mutex::unlockSlow()
{
    Waiter* waiter = firstWaiter;
    firstWaiter = std::exchange(waiter->next, nullptr);
    isLocked = waiter->wasHandedLock = monotonicTime() > waiter->timeToBeFair;
    waiter->thread->wake();
}

Truth RecursiveMutex::lock(Nanoseconds timeout, Mutex::Signals signals)
{
    if (!isOwned() && !TRY(mutex.lock(timeout, signals)))
        return false;
    owner = currentThreadIdent();
    return !!++count;
}

bool RecursiveMutex::tryUnlock()
{
    TRY(isOwned());
    if (!--count) {
        owner = 0;
        mutex.unlock();
    }
    return true;
}

static std::optional<Nanoseconds> parseTimeout(bool isBlocking, JSValue value)
{
    constexpr Nanoseconds unset = -1'000'000'000;
    Nanoseconds timeout = value ? TRY(timeFromSeconds(value)) : unset;
    if (timeout != unset && (!isBlocking || timeout < 0))
        return valueError(isBlocking ? "timeout value must be a non-negative number" : "can't specify a timeout for a non-blocking call");
    return divideTime(timeout, 1000, Round::Up) > INT64_MAX / 1000 ? overflowError("timeout value is too large") : std::optional(isBlocking ? timeout : 0);
}

struct PyLock : PyObject {
    PY_CELL(PyLock, PyObject)
    const char* state() { return lock.mutex.isLocked ? "locked" : "unlocked"; }
    JSValue acquire(Nanoseconds timeout) { return pyBool(lock.mutex.lock(timeout)); }
    RecursiveMutex lock;
};

PY_TYPE(lock, "_thread.lock", PyLock, object)
NEW(lock, "()")(PyType* type) { return type->allocate(); }
SLOT(lock, tp_repr)(PyLock* self) { return format("<%s %s object at %p>", self->state(), self, self); }
DEF(lock, acquire)(PyLock* self, bool isBlocking, JSValue timeout = { }) { return self->acquire(TRY(parseTimeout(isBlocking, timeout))); }
DEF(lock, release)(PyLock* self)
{
    if (!self->lock.mutex.isLocked)
        return runtimeError("release unlocked lock");
    self->lock.mutex.unlock();
    return None;
}
DEF(lock, locked)(PyLock* self) { return pyBool(self->lock.mutex.isLocked); }
DEF(lock, __enter__)(PyLock* self) { return self->acquire(-1); }
DEF(lock, __exit__)(PyLock* self, JSValue, JSValue, JSValue) { return lock_release(self); }
DEF(lock, _at_fork_reinit)(PyLock* self)
{
    self->lock = { };
    return None;
}
ALIAS(lock, acquire_lock, lock, acquire)
ALIAS(lock, release_lock, lock, release)
ALIAS(lock, locked_lock, lock, locked)

PY_TYPE(RLock, "_thread.RLock", PyLock, object)
SHARE(RLock, lock, __new__, locked, _at_fork_reinit)
SLOT(RLock, tp_repr)(PyLock* self) { return format("<%s %s object owner=%zu count=%zu at %p>", self->state(), self, self->lock.owner, self->lock.count, self); }
DEF(RLock, acquire)(PyLock* self, bool isBlocking, JSValue timeout = { }) { return pyBool(self->lock.lock(TRY(parseTimeout(isBlocking, timeout)))); }
DEF(RLock, release)(PyLock* self) { return self->lock.tryUnlock() ? None : runtimeError("cannot release un-acquired lock"); }
DEF(RLock, __enter__)(PyLock* self) { return pyBool(self->lock.lock()); }
DEF(RLock, __exit__)(PyLock* self, JSValue, JSValue, JSValue) { return RLock_release(self); }
DEF(RLock, _is_owned)(PyLock* self) { return pyBool(self->lock.isOwned()); }
DEF(RLock, _recursion_count)(PyLock* self) { return pyInt(self->lock.isOwned() ? self->lock.count : 0); }
DEF(RLock, _acquire_restore)(PyLock* self, JSValue given)
{
    if (!isSequence(given) || isStr(given) || isBytes(given) || isByteArray(given))
        return typeError("_acquire_restore() argument must be 2-item tuple, not %.50s", nameOfTypeOrNone(given));
    if (ssize size = isTuple(given) ? 2 : TRY(sequenceLength(given)); size != 2)
        return typeError("_acquire_restore() argument must be sequence of length 2, not %zd", size);
    PyTuple* state = TRY(isTuple(given) ? asTuple(given) : toTuple(given));
    ssize count;
    Masked<uint64_t> owner;
    TRY(state->size() == 2 || typeError("_acquire_restore() argument must be tuple of length 2, not %zd", state->size()));
    TRY(parseTuple("_acquire_restore", state->span(), 2, count, owner) && self->lock.lock(-1, Mutex::IgnoreSignals));
    self->lock.owner = owner;
    self->lock.count = count;
    return None;
}
DEF(RLock, _release_save)(PyLock* self)
{
    PyTuple* state = tupleOf(pyInt(self->lock.count), pyInt(self->lock.owner));
    if (self->lock.isOwned())
        self->lock.count = 1;
    return RLock_release(self) ? state : nullptr;
}

// _local

struct PyLocal : PyObject {
    PY_CELL(PyLocal, PyObject)
    PY_FIELDS(PyTuple*, args, PyDict*, keywords, PyDict*, dicts)
    static JSValue keyOf(PyThread* thread) { return pyInt(std::bit_cast<uintptr_t>(thread)); }
    PyDict* addDict()
    {
        PyDict* dict = newDict();
        TRY(dicts->set(keyOf(rt().thread), dict) && (isMainThread() || (rt().threadLocals = rt().threadLocals ?: newList())->append(newWeakRef(this))));
        return dict;
    }
    PyDict* currentDict()
    {
        if (JSValue existing = TRY(dicts->find(keyOf(rt().thread))))
            return asDict(existing);
        PyDict* dict = TRY(addDict());
        if (ArgsBuffer buffer; typeOf(this)->tp_init == objectInit || (buffer.initialize(args->span(), keywords) && typeOf(this)->tp_init(this, buffer.args)))
            return dict;
        dicts->pop(keyOf(rt().thread));
        return nullptr;
    }
};

PY_TYPE(local, "_thread._local", PyLocal, object)
NEW(local)(PyType* type, const Args& args)
{
    if (type->tp_init == objectInit && !args.isEmpty())
        return typeError("Initialization arguments are not supported");
    auto* self = make<PyLocal>(type);
    self->args = newTuple(args.positional());
    self->keywords = TRY(args.keywordsAsDict());
    self->dicts = newDict();
    return self->addDict() ? self : nullptr;
}
SLOT(local, tp_getattro)(PyLocal* self, JSValue name)
{
    PyDict* dict = TRY(self->currentDict());
    if (TRY(equals(name, ID(__dict__))))
        return dict;
    return (isExactly(self, TYPE(local)) ? TRY(dict->find(name)) : JSValue()) ?: genericGetAttrWithDict(self, name, dict, false);
}
SLOT(local, tp_setattro)(PyLocal* self, JSValue name, JSValue value)
{
    PyDict* dict = TRY(self->currentDict());
    return TRY(equals(name, ID(__dict__))) ? attributeError("'%.100s' object attribute %R is read-only", self, name) : genericSetAttrWithDict(self, name, value, dict);
}

// Threads

struct PyThreadHandle : PyObject {
    PY_CELL(PyThreadHandle, PyObject)
    PY_FIELDS(JSValue, function, PyTuple*, args, PyDict*, keywords)
    bool checkStarted() { return wasStarted || runtimeError("thread not started"); }
    void start() { wasStarted = running.isLocked = true; }
    void finish()
    {
        if (!std::exchange(isDone, true))
            running.unlock();
    }
    bool join(Nanoseconds timeout)
    {
        if (TRY(checkStarted()) && isDone)
            return true;
        if (ident == currentThreadIdent() || rt().isFinalizing)
            return ident == currentThreadIdent() ? runtimeError("Cannot join current thread") : raise(ty().PythonFinalizationError, "cannot join thread at interpreter shutdown");
        Deadline deadline(timeout);
        if (TRY(runEventLoopAtExitUntil(isDone, deadline)) && TRY(running.lock(deadline.remaining())))
            running.unlock();
        return true;
    }
    Mutex running;
    uint64_t ident { 0 };
    bool wasStarted { false };
    bool isDone { false };
};

PY_TYPE(ThreadHandle, "_thread._ThreadHandle", PyThreadHandle, object)
SLOT(ThreadHandle, tp_repr)(PyThreadHandle* self) { return format("<%s object: ident=%zu>", self, self->ident); }
GETTER(ThreadHandle, ident)(PyThreadHandle* self) { return pyInt(self->ident); }
DEF(ThreadHandle, join)(PyThreadHandle* self, const Args& args)
{
    TRY(checkParseTuple("join", args, 0, 1));
    Nanoseconds timeout = unlessNone(args.get(0)) ? TRY(timeFromSeconds(args[0])) : -1;
    return noneIf(self->join(timeout < -1 ? 0 : timeout));
}
DEF(ThreadHandle, is_done)(PyThreadHandle* self) { return pyBool(self->isDone); }
DEF(ThreadHandle, _set_done)(PyThreadHandle* self)
{
    TRY(self->checkStarted());
    self->finish();
    return None;
}

// What is on its stack has to be recorded.
static void forget(PyThread* thread, ThreadState& state)
{
    while (PyList* locals = state.threadLocals.take()) {
        for (JSValue ref : *locals->toTuple()) {
            if (PoolScope scope; JSValue local = weakRefTarget(ref))
                as<PyLocal>(local)->dicts->pop(PyLocal::keyOf(thread));
        }
        settle();
    }
    for (JSValue& root : state.threadRoots().subspan(1))
        root == state.threadHandle ? void() : (release(std::exchange(root, { })), settle());
    thread->isDaemon = true;
    if (JSValue handle = state.threadHandle.take())
        as<PyThreadHandle>(handle)->finish();
    if (thread == rt().thread)
        drainPool(), settle();
    state.life.forEachCounted([](JSCell* cell) { rt().leaked.append(cell); });
    state.topFrame ? rt().leaked.append(state.topFrame) : void();
    if (rt().isWaitingToExit)
        wakeMainThread(rt());
    if (thread == rt().lastThread)
        thread->leaveScopes(), rt().lastThread = nullptr;
    rt().threads.removeFirst(thread);
    if (!(vm().hasOtherPythonThreads = rt().threads.size() > 1))
        vm().didEndOtherPythonThreads();
}

PyThread* newThread(Runtime* runtime)
{
    auto* thread = new PyThread { { runtime, currentThreadIdent() } };
    return thread->isListed = false, thread;
}
int& gilStateCountOf(PyThread* thread) { return thread->gilStateCount; }
PyThread* ownThread() { return lastAttached; }
void attachThread(PyThread* thread)
{
    resumeThread(thread);
    if (thread->ident = currentThreadIdent(); !std::exchange(thread->isListed, true))
        rt().threads.append(thread), vm().hasOtherPythonThreads = true;
}
ThreadState& stateOf(PyThread* thread) { return thread == rt().thread ? rt() : static_cast<ThreadState&>(*thread); }
void forgetThread(PyThread* thread) { forget(thread, stateOf(thread)); }
void deleteThread(PyThread* thread) { delete (thread == lastAttached ? std::exchange(lastAttached, nullptr) : thread); }
Runtime* runtimeOf(PyThread* thread) { return thread->runtime.get(); }
uint64_t serialNumberOf(PyThread* thread) { return thread->serialNumber; }
uint64_t identOf(PyThread* thread) { return thread ? thread->ident : 0; }
PyFrame* frameOfThread(PyThread* thread) { return asOrNull<PyFrame>(*mapThreads([] { return JSValue(currentFrame()); })->find(pyInt(thread->ident))); }
int raiseInThread(uint64_t ident, JSValue error)
{
    auto found = std::ranges::find(rt().threads, ident, &PyThread::ident);
    stateOf(*TRY(found != rt().threads.end() ? found : nullptr)).asynchronousError = error;
    return rt().requestPendingWork(), 1;
}

static void* runThread(void* argument)
{
    auto* thread = static_cast<PyThread*>(argument);
    ownReservation = thread->stack;
    resumeThread(thread);
    ++rt().startedThreadCount, thread->keepsIdentityOfVM = true;
    auto* handle = as<PyThreadHandle>(rt().threadHandle);
    if (JSValue function = handle->function.take(); !apply(function, handle->args.take()->span(), handle->keywords.take()) && !swallow(ty().SystemExit))
        reportUnraisable("Exception ignored in thread started by %R", function);
    drainPool(), settle();
    --rt().startedThreadCount, thread->keepsIdentityOfVM = false;
    forget(thread, rt());
    if (rt().threads.isEmpty() && !rt().ownsVM)
        _exit(0); // Forked from this thread, and threads of the engine would keep the process alive.
    vm().derefSuppressingSaferCPPChecking();
    deleteThread(suspendThread());
    discardStackBelow(static_cast<char*>(currentStackPointer()) - 16 * KB);
    return unmap(exchangeSpareStack({ ownReservation, pthread_self() })), nullptr;
}

static PyThreadHandle* startThread(PyThreadHandle* handle, JSValue function, PyTuple* args, PyDict* keywords, bool isDaemon)
{
    TRY(rt().config.allowsThreads || runtimeError("thread is not supported for isolated subinterpreters"));
    if (rt().isFinalizing || rt().isStopping || handle->wasStarted)
        return !handle->wasStarted || rt().isFinalizing ? raise(ty().PythonFinalizationError, "can't create new thread at interpreter shutdown") : runtimeError("thread already started");
    handle->start();
    handle->function = function;
    handle->args = args;
    handle->keywords = keywords;
    auto* thread = new PyThread;
    thread->threadHandle = handle;
    thread->isDaemon = isDaemon;
    rt().threads.append(thread), vm().hasOtherPythonThreads = true;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    size_t size = rt().stackSizeOfThreads ? roundUpToMultipleOf(pageSize(), rt().stackSizeOfThreads + 512 * KB) : 8 * MB;
    pthread_t identifier;
    bool failed = (thread->stack = takeStack(size)).empty() || pthread_attr_setstack(&attributes, thread->stack.last(size).data(), size) || pthread_create(&identifier, &attributes, runThread, thread);
    pthread_attr_destroy(&attributes);
    if (failed) {
        unmap(thread->stack);
        forget(thread, *thread);
        delete thread;
        return runtimeError("can't start new thread");
    }
    vm().refSuppressingSaferCPPChecking();
    handle->ident = thread->ident = std::bit_cast<uint64_t>(identifier);
    return handle;
}

PY_STATIC(mainThreadHandle)

bool hasForeignThreads()
{
#if OS(LINUX)
    DIR* tasks = TRY(opendir("/proc/self/task"));
    bool result = false;
    while (dirent* task = readdir(tasks)) {
        int id = atoi(task->d_name);
        result |= id && id != static_cast<int>(nativeThreadID()) && !embedder.isOwnThread(id);
    }
    return closedir(tasks), result;
#elif OS(DARWIN)
    // All threads of the engine and of the embedder have names.
    thread_act_array_t threads;
    mach_msg_type_number_t count;
    TRY(rt().extensions && !task_threads(mach_task_self(), &threads, &count));
    bool result = std::ranges::count_if(std::span(threads, count), [](mach_port_t port) {
        char name[64];
        pthread_t thread = pthread_from_mach_thread_np(port);
        return mach_port_deallocate(mach_task_self(), port), thread && thread != pthread_self() && !pthread_getname_np(thread, name, sizeof(name)) && !*name;
    });
    return vm_deallocate(mach_task_self(), std::bit_cast<vm_address_t>(threads), count * sizeof(*threads)), result;
#else
    return false;
#endif
}

static thread_local bool isForking;
static void holdHeapLockDuringForks() // Handlers that are registered later can allocate.
{
#if BUSE(LIBPAS)
    static std::once_flag once;
    std::call_once(once, pthread_atfork, pas_heap_lock_lock, pas_heap_lock_unlock, pas_heap_lock_unlock);
#endif
}
void engineWillFork() WTF_IGNORES_THREAD_SAFETY_ANALYSIS
{
    TRY_VOID(!std::exchange(isForking, true));
    static std::once_flag once;
    std::call_once(once, WTF::fastDisableScavenger); // In a child, it would wait for the threads of the parent.
    holdHeapLockDuringForks();
    vm().willFork();
    if (!vm().orderedScopeCount)
        embedder.holdLocks(true);
    StringView::lockOfUnderlyingStrings().lock(), allThreadsLock.lock();
    // OSAllocator keeps its reservations from child processes.
#if OS(LINUX)
    madvise(startOfFixedExecutableMemoryPool(), endOfFixedExecutableMemoryPool<uintptr_t>() - startOfFixedExecutableMemoryPool<uintptr_t>(), MADV_DOFORK);
    madvise(std::bit_cast<void*>(g_jscConfig.startOfStructureHeap), g_jscConfig.sizeOfStructureHeap, MADV_DOFORK);
    FILE* maps = TRY_VOID(rt().seesJavaScript || Options::runsCompiledImage() || Options::compilePythonStatically() ? fopen("/proc/self/maps", "re") : nullptr);
    for (uintptr_t start, end; fscanf(maps, "%lx-%lx%*[^\n]", &start, &end) == 2;)
        madvise(std::bit_cast<void*>(start), end - start, MADV_DOFORK);
    fclose(maps);
#elif OS(DARWIN)
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object;
    for (mach_vm_address_t start = 0, size; !mach_vm_region(mach_task_self(), &start, &size, VM_REGION_BASIC_INFO_64, reinterpret_cast<vm_region_info_t>(&info), &count, &object); start += size) {
        if (info.inheritance == VM_INHERIT_NONE)
            mach_vm_inherit(mach_task_self(), start, size, VM_INHERIT_COPY);
    }
#endif
}

void engineDidFork(bool isChild) WTF_IGNORES_THREAD_SAFETY_ANALYSIS
{
    TRY_VOID(std::exchange(isForking, false));
    vm().didFork(isChild);
    isChild && isInterruptingCalls ? stopInterruptingCalls() : void();
    StringView::lockOfUnderlyingStrings().unlock(), allThreadsLock.unlock();
    if (!vm().orderedScopeCount)
        embedder.holdLocks(false);
}

void prepareForForksByLibraries()
{
    static thread_local enum { Nothing, Prepared, Resumed } done;
    static constexpr auto undo = [](bool isChild) {
        ownNativeID *= !isChild;
        done ? engineDidFork(isChild) : void();
        std::exchange(done, Nothing) == Resumed && suspendThread();
    };
    static std::once_flag once;
    holdHeapLockDuringForks();
    std::call_once(once, pthread_atfork, [] {
        TRY_VOID(!isForking && lastAttached && (attached || lastAttached->runtime->threads.size() == 1));
        (done = attached ? Prepared : Resumed) == Resumed ? resumeThread(lastAttached) : void();
        engineWillFork();
    }, [] { undo(false); }, [] { undo(true); });
}

int withoutHelpers(const ScopedLambda<int()>& function)
{
    int result = function();
    TRY_OR(return result, result && (errno == EINVAL || errno == EUSERS) && lastAttached && lastAttached->runtime->threads.size() == 1 && !hasForeignThreads());
    auto detach = makeScopeExit([wasDetached = !attached] { SetForScope(errno, 0), wasDetached && suspendThread(); });
    attached ? void() : resumeThread(lastAttached);
    vm().heap.completeAllJITPlans();
    PreventCollectionScope noCollection(vm().heap);
    AutomaticThread::endIdleThreads(), unmap(exchangeSpareStack({ }));
#if USE(MIMALLOC)
    mi_scavenger_stop();
#endif
    // They take a moment to leave the kernel.
    struct stat tasks;
    for (int i = 0; i < 1000 && !rt().seesJavaScript && (stat("/proc/self/task", &tasks) || tasks.st_nlink > 3); ++i)
        usleep(20);
    return function();
}

void threadsDidFork()
{
    if (rt().isSubinterpreter)
        fatalError("_PyInterpreterState_DeleteExceptMain: not main interpreter");
    ownNativeID = 0;
    rt().globalLock = new Runtime::GlobalLock { .holder = currentRuntime, .lastHolder = rt().thread->nativeID = nativeThreadID() };
    new (&spareStackLock) Lock, new (&staticResultLock) RecursiveLock, spareStack = { };
    for (RecursiveMutex* lock : { rt().importLock, rt().warningsLock })
        lock->isOwned() ? void(lock->mutex.firstWaiter = nullptr) : void(*lock = { });
    setInEventLoop(false), rt().runningTask.clear();
    vm().orderedScopeCount = vm().orderedScopeOfThread;
    if (std::exchange(rt().identOfMainThread, currentThreadIdent()) != currentThreadIdent())
        rt().threads[0]->threadHandle = mainThreadHandle();
    forEachValueOnStacks([origin = rt().life.stackOrigin](JSValue value) { isCounting(value) && rt().life.stackOrigin != origin ? rt().leaked.append(value.asCell()) : void(); }, [](std::span<const uintptr_t>, CallFrame*) { });
    for (PyThread* thread : Vector(rt().threads)) {
        if (thread == rt().thread)
            continue;
        if (thread->threadHandle)
            as<PyThreadHandle>(thread->threadHandle)->running = { };
        forget(thread, *thread);
    }
    renewEventLoop();
}

PY_STRUCT(ExceptHookArgs, "_thread._ExceptHookArgs", exc_type, exc_value, exc_traceback, thread)
#if OS(DARWIN)
constexpr size_t maxNameLength = 63;
#elif OS(FREEBSD)
constexpr size_t maxNameLength = 19;
#else
constexpr size_t maxNameLength = 15;
#endif

PY_MODULE(thread, "_thread")(PyModule* module)
{
    rt().threads.reserveCapacity(16384);
    return module->add(TYPE(ThreadHandle)) && module->add(TYPE(lock)) && module->add("LockType", TYPE(lock)) && module->add(TYPE(RLock)) && module->add(TYPE(local)) && module->add("error", ty().RuntimeError)
        && module->add(TYPE(ExceptHookArgs)) && module->add("TIMEOUT_MAX", pyFloat(9223372036.0)) && module->add("_NAME_MAXLEN", maxNameLength);
}
DEF(thread, start_new_thread)(const Args& args)
{
    TRY(checkPositional("start_new_thread", args.size(), 2, 3));
    if (!isCallable(args[0]) || !isTuple(args[1]) || (args.size() == 3 && !isDict(args[2])))
        return typeError(!isCallable(args[0]) ? "first arg must be callable" : !isTuple(args[1]) ? "2nd arg must be a tuple" : "optional 3rd arg must be a dictionary");
    TRY(AUDIT("_thread.start_new_thread", args[0], args[1], orNone(args.get(2))));
    return pyInt(TRY(startThread(make<PyThreadHandle>(TYPE(ThreadHandle)), args[0], asTuple(args[1]), asOrNull<PyDict>(args.get(2)), true))->ident);
}
ALIAS(thread, start_new, thread, start_new_thread)
DEF(thread, start_joinable_thread)(JSValue function, JSValue handle, bool isDaemon)
{
    if (!isCallable(function) || (!isNone(handle) && !isExactly(handle, TYPE(ThreadHandle))))
        return typeError(isCallable(function) ? "'handle' must be a _ThreadHandle" : "thread function must be callable");
    TRY(AUDIT("_thread.start_joinable_thread", function, pyInt(isDaemon), handle));
    return startThread(asOrNull<PyThreadHandle>(handle) ?: make<PyThreadHandle>(TYPE(ThreadHandle)), function, emptyTuple(), nullptr, isDaemon);
}
DEF(thread, daemon_threads_allowed)() { return pyBool(rt().config.allowsDaemonThreads); }
DEF(thread, _is_main_interpreter)() { return pyBool(!rt().isSubinterpreter); }
DEF(thread, allocate_lock)() { return TYPE(lock)->allocate(); }
ALIAS(thread, allocate, thread, allocate_lock)
DEF(thread, exit)() { return raiseObject(ty().SystemExit); }
ALIAS(thread, exit_thread, thread, exit)
DEF(thread, interrupt_main)(const Args& args)
{
    int signal = SIGINT;
    TRY(parseTuple("signum", args, 0, signal));
    if (ASSERT_ENABLED && Options::stressPythonInterrupts() && signal <= 0)
        return pyBool(std::exchange(rt().expectsInterrupt, !!signal));
    return tripSignal(signal) ? noneIf(checkSignals()) : valueError("signal number out of range");
}
DEF(thread, get_ident)() { return pyInt(currentThreadIdent()); }
DEF(thread, get_native_id)() { return pyInt(nativeThreadID()); }
int64_t nativeThreadID()
{
#if OS(DARWIN)
    return pthread_threadid_np(nullptr, &ownNativeID), ownNativeID;
#elif OS(FREEBSD)
    return ownNativeID = ownNativeID ?: pthread_getthreadid_np();
#else
    return ownNativeID = ownNativeID ?: syscall(SYS_gettid);
#endif
}
DEF(thread, _count)() { return pyInt(rt().startedThreadCount); }
DEF(thread, stack_size)(const Args& args)
{
    constexpr ssize minSize = 48 * KB + 4 * KB;
    ssize size = 0;
    TRY(parseTuple("stack_size", args, 0, size));
    return size && size < minSize ? valueError("size must be at least %zd bytes", minSize) : pyInt(std::exchange(rt().stackSizeOfThreads, size));
}
DEF(thread, _excepthook)(JSValue args)
{
    if (!isExactly(args, TYPE(ExceptHookArgs)))
        return typeError("_thread.excepthook argument type must be ExceptHookArgs");
    JSValue error = asTuple(args)->at(1);
    JSValue thread = asTuple(args)->at(3);
    JSValue file = unlessNone(rt().sys->get(ID(stderr)));
    if (asTuple(args)->at(0) == ty().SystemExit || (!file && (isNone(thread) || isNone(file = TRY(getAttr(thread, ID(_stderr)))))))
        return None;
    TRY(writeToFile(file, STR("Exception in thread ")));
    TRY(writeObject(file, TRY(getOptionalAttr(thread, ID(name))) ?: pyInt(currentThreadIdent())) && writeToFile(file, STR(":\n")));
    if (isException(error) && isExactly(asTuple(args)->at(2), ty().traceback) && !as<PyException>(error)->traceback)
        as<PyException>(error)->traceback = as<PyTraceback>(asTuple(args)->at(2));
    displayException(error, file);
    return noneIf(!!callMethod(file, ID(flush)));
}
void abandonThreads() { std::ranges::for_each(rt().threads, [](PyThread* thread) { thread->isDaemon = true; }); }
static bool isWaitedFor(PyThread* thread) { return !thread->isDaemon && thread != rt().thread && !as<PyThreadHandle>(thread->threadHandle)->isDone; }
bool hasThreadsToWaitFor() { return rt().threads.containsIf(isWaitedFor); }
DEF(thread, _shutdown)()
{
    for (size_t i; (i = rt().threads.findIf(isWaitedFor)) != notFound;)
        TRY(as<PyThreadHandle>(rt().threads[i]->threadHandle)->join(-1));
    return None;
}
DEF(thread, _make_thread_handle)(JSValue ident)
{
    auto* handle = make<PyThreadHandle>(TYPE(ThreadHandle));
    handle->ident = TRY(isInt(ident) ? toUInt64(ident, "unsigned long long") : typeError("ident must be an integer"));
    handle->start();
    if (handle->ident == rt().identOfMainThread)
        mainThreadHandle() = handle;
    return handle;
}
DEF(thread, _get_main_thread_ident)() { return pyInt(rt().identOfMainThread); }
DEF(thread, _get_name)()
{
    char name[100];
    return (errno = pthread_getname_np(pthread_self(), name, sizeof(name))) ? osError() : fsDecode(name);
}
DEF(thread, set_name)(StrObject name)
{
    CString text = textOf(TRY(encode(name, rt().config.filesystemEncoding, "replace"))->span()).substr(0, maxNameLength);
#if OS(DARWIN)
    return (errno = pthread_setname_np(text)) ? osError() : None;
#else
    return (errno = pthread_setname_np(pthread_self(), text)) ? osError() : None;
#endif
}

#include "PyThread.inc"

} // namespace JSC::Py
