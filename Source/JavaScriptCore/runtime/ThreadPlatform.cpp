/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadPlatform.h"

#include "CPU.h"
#include <algorithm>
#include <cerrno>
#include <wtf/InlineASM.h>
#include <wtf/PageBlock.h>
#include <wtf/RAMSize.h>
#include <wtf/Threading.h>
#include <wtf/Vector.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringToIntegerConversion.h>

#if OS(WINDOWS)
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

#if OS(LINUX)
#include <sched.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/uio.h>
#elif OS(DARWIN)
#include <mach/mach.h>
extern "C" { // This header has no __BEGIN_DECLS.
#include <mach/thread_state.h>
}
extern "C" int __ulock_wait(uint32_t operation, void* address, uint64_t value, uint32_t microseconds);
extern "C" int __ulock_wake(uint32_t operation, void* address, uint64_t value);
#elif OS(FREEBSD)
#include <sys/umtx.h>
#endif

#if OS(ANDROID)
#include <android/api-level.h>
#endif

#if ASAN_ENABLED
#include <sanitizer/asan_interface.h>
#endif

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

#if OS(WINDOWS)
#define UNWIND(dwarf, windows) windows "\n"
#define SYMBOL_TYPE(name) ".def " #name "\n.scl 2\n.type 32\n.endef\n"
#define SYMBOL_SIZE(name)
#elif OS(DARWIN)
#define UNWIND(dwarf, windows) dwarf "\n"
#define SYMBOL_TYPE(name)
#define SYMBOL_SIZE(name)
#else
#define UNWIND(dwarf, windows) dwarf "\n"
#define SYMBOL_TYPE(name) ".type " #name ", %function\n"
#define SYMBOL_SIZE(name) ".size " #name ", . - " #name "\n"
#endif

#define BEGIN_FUNCTION(name) ".globl " SYMBOL_STRING(name) "\n" HIDE_SYMBOL(name) "\n" SYMBOL_TYPE(name) SYMBOL_STRING(name) ":\n" UNWIND(".cfi_startproc", ".seh_proc " #name)
#define END_FUNCTION(name) UNWIND(".cfi_endproc", ".seh_endproc") SYMBOL_SIZE(name)

// Calls general[0](general[1], general[2]).
extern "C" void jscBeginStack();

// Both stacks have SavedRegisters at their stack pointers, so one description of the frame holds on either side of the switch.
#if CPU(X86_64)

#define SAVE(name) "pushq " name "\n" UNWIND(".cfi_adjust_cfa_offset 8\n.cfi_rel_offset " name ", 0", ".seh_pushreg " name)
#define RESTORE(name) "popq " name "\n" UNWIND(".cfi_adjust_cfa_offset -8", "")

__asm__(
    ".text\n"
    ".balign 64\n"
    BEGIN_FUNCTION(jscSwitchStacks)
    SAVE("%rbp") SAVE("%rbx") SAVE("%r12") SAVE("%r13") SAVE("%r14") SAVE("%r15")
#if OS(WINDOWS)
    "pushq $0\n"
    ".seh_stackalloc 8\n"
    ".seh_endprologue\n"
#endif
    "movq %rsp, (%rdi)\n"
    "movq %rsi, %rsp\n"
    UNWIND(".cfi_remember_state\n.cfi_undefined %rip", "")
    "testq %rdx, %rdx\n"
    "jz 1f\n"
    "xorl %ebp, %ebp\n"
    "movq %rcx, %rdi\n"
    "callq *%rdx\n"
    "movq %rax, %rsp\n"
    "1:\n"
    UNWIND(".cfi_restore_state", "")
#if OS(WINDOWS)
    "addq $8, %rsp\n"
#endif
    RESTORE("%r15") RESTORE("%r14") RESTORE("%r13") RESTORE("%r12") RESTORE("%rbx") RESTORE("%rbp")
    "retq\n"
    END_FUNCTION(jscSwitchStacks)

    BEGIN_FUNCTION(jscBeginStack)
#if OS(WINDOWS)
    // The first is the return address at which unwinding ends.
    "pushq $0\n"
    "pushq $0\n"
    ".seh_stackalloc 8\n"
#endif
    UNWIND(".cfi_undefined %rip", ".seh_endprologue")
    "movq %r14, %rdi\n"
    "movq %r13, %rsi\n"
    "callq *%r15\n"
    "ud2\n"
    END_FUNCTION(jscBeginStack)
);

#elif CPU(ARM64)

#define SAVE(first, second, offset, windows) "stp " first ", " second ", [sp, #" offset "]\n" \
    UNWIND(".cfi_rel_offset " first ", " offset "\n.cfi_rel_offset " second ", " offset " + 8", windows " " offset)
#define RESTORE(first, second, offset, windows) "ldp " first ", " second ", [sp, #" offset "]\n" UNWIND("", windows " " offset)
#define FOR_EACH_PAIR(macro) \
    macro("x19", "x20", "0", ".seh_save_regp x19,") \
    macro("x21", "x22", "16", ".seh_save_regp x21,") \
    macro("x23", "x24", "32", ".seh_save_regp x23,") \
    macro("x25", "x26", "48", ".seh_save_regp x25,") \
    macro("x27", "x28", "64", ".seh_save_regp x27,") \
    macro("d8", "d9", "80", ".seh_save_fregp d8,") \
    macro("d10", "d11", "96", ".seh_save_fregp d10,") \
    macro("d12", "d13", "112", ".seh_save_fregp d12,") \
    macro("d14", "d15", "128", ".seh_save_fregp d14,") \
    macro("x29", "x30", "144", ".seh_save_fplr")

static_assert(sizeof(JSC::ThreadPlatform::SavedRegisters) == 160);

__asm__(
    ".text\n"
    ".balign 64\n"
    BEGIN_FUNCTION(jscSwitchStacks)
#if ENABLE(RETURN_ADDRESS_SIGNING)
    "paciasp\n"
    ".cfi_negate_ra_state\n"
#endif
    "sub sp, sp, #160\n"
    UNWIND(".cfi_def_cfa_offset 160", ".seh_stackalloc 160")
    FOR_EACH_PAIR(SAVE)
    UNWIND("", ".seh_endprologue")
    "mov x9, sp\n"
    "str x9, [x0]\n"
    "mov sp, x1\n"
    UNWIND(".cfi_remember_state\n.cfi_undefined x30", "")
    "cbz x2, 1f\n"
    "mov x29, #0\n"
    "mov x0, x3\n"
    "blr x2\n"
    "mov sp, x0\n"
    "1:\n"
    UNWIND(".cfi_restore_state", ".seh_startepilogue")
    FOR_EACH_PAIR(RESTORE)
    "add sp, sp, #160\n"
    UNWIND(".cfi_def_cfa_offset 0\n.cfi_restore x30", ".seh_stackalloc 160\n.seh_endepilogue")
#if ENABLE(RETURN_ADDRESS_SIGNING)
    "autiasp\n"
    ".cfi_negate_ra_state\n"
#endif
    "ret\n"
    END_FUNCTION(jscSwitchStacks)

    BEGIN_FUNCTION(jscBeginStack)
#if OS(WINDOWS)
    "stp xzr, xzr, [sp, #-16]!\n"
    ".seh_save_fplr_x 16\n"
#endif
    UNWIND(".cfi_undefined x30", ".seh_endprologue")
    "mov x0, x20\n"
    "mov x1, x21\n"
    "blr x19\n"
    "brk #1\n"
    END_FUNCTION(jscBeginStack)
);

#endif

namespace JSC::ThreadPlatform {

// The memory of stacks.

Stack stackIn(std::span<uint8_t> bytes)
{
    Stack stack;
    stack.origin = std::to_address(bytes.end());
    stack.end = bytes.data() + sizeOfStackGuard;
#if OS(WINDOWS)
    stack.endOfReservation = bytes.data();
#endif
    return stack;
}

#if OS(WINDOWS)

// The system grows, probes and unwinds a stack only within these bounds.
struct ThreadEnvironmentBlock {
    SUPPRESS_ASAN static ALWAYS_INLINE volatile ThreadEnvironmentBlock& current() { return *reinterpret_cast<ThreadEnvironmentBlock*>(NtCurrentTeb()); }

    void* exceptionList;
    uint8_t* stackBase;
    uint8_t* stackLimit;
    uint8_t others[0x1460];
    uint8_t* deallocationStack;
};
static_assert(offsetof(ThreadEnvironmentBlock, stackBase) == offsetof(NT_TIB, StackBase) && offsetof(ThreadEnvironmentBlock, stackLimit) == offsetof(NT_TIB, StackLimit));

Stack adoptNativeStack()
{
    auto& block = ThreadEnvironmentBlock::current();
    Stack stack { block.stackBase, block.stackLimit, block.deallocationStack };
    Thread& thread = Thread::currentSingleton();
    // No header has deallocationStack, but GetCurrentThreadStackLimits() reads it.
    RELEASE_ASSERT(stack.endOfReservation == thread.stack().end());
    thread.setStack(stack.origin, stack.end);
    return stack;
}

std::span<uint8_t> tryMapStacks(size_t size)
{
    auto* pages = static_cast<uint8_t*>(VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_READWRITE));
    return { pages, pages ? size : 0 };
}

void unmapStacks(std::span<uint8_t> mapping)
{
    VirtualFree(mapping.data(), 0, MEM_RELEASE);
}

bool tryGuard(const Stack&)
{
    return true;
}

PassingGuard::~PassingGuard() = default;
void PassingGuard::install(const Stack&) { }
void PassingGuard::remove(const Stack&) { }

// The guard page makes an overflow an exception that has room to be reported.
bool tryCommit(const Stack& stack)
{
    return VirtualAlloc(stack.end - pageSize(), pageSize(), MEM_COMMIT, PAGE_READWRITE | PAGE_GUARD) && VirtualAlloc(stack.end, stack.origin - stack.end, MEM_COMMIT, PAGE_READWRITE);
}

void decommitBelow(const Stack& stack, void* stackPointer)
{
    size_t size = static_cast<uint8_t*>(stackPointer) - stack.endOfReservation;
    VirtualFree(stack.endOfReservation, size - size % pageSize(), MEM_DECOMMIT);
}

void releaseStacks(std::span<std::span<uint8_t>> stacks)
{
    for (auto stack : stacks)
        VirtualFree(stack.data(), stack.size(), MEM_DECOMMIT);
}

bool hasLimitOnData()
{
    return false;
}

#else // OS(WINDOWS)

Stack adoptNativeStack()
{
    const StackBounds& bounds = Thread::currentSingleton().stack();
    return { static_cast<uint8_t*>(bounds.origin()), static_cast<uint8_t*>(bounds.end()) };
}

std::span<uint8_t> tryMapStacks(size_t size)
{
    int flags = MAP_PRIVATE | MAP_ANON;
#if OS(LINUX)
    // On FreeBSD MAP_STACK is for one stack, which grows.
    flags |= MAP_NORESERVE | MAP_STACK;
#endif
    void* pages = mmap(nullptr, size, PROT_READ | PROT_WRITE, flags, -1, 0);
    if (pages == MAP_FAILED)
        return { };
#if OS(LINUX)
    madvise(pages, size, MADV_NOHUGEPAGE);
#endif
    return { static_cast<uint8_t*>(pages), size };
}

void unmapStacks(std::span<uint8_t> mapping)
{
    munmap(mapping.data(), mapping.size());
}

bool tryGuard(const Stack& stack)
{
    return !mprotect(stack.end - sizeOfStackGuard, sizeOfStackGuard, PROT_NONE);
}

static constinit std::atomic<unsigned> s_numberOfGuardMappings;
static constexpr int adviceToInstallGuard = 102;
static constexpr int adviceToRemoveGuard = 103;

PassingGuard::~PassingGuard()
{
    if (m_kind == Kind::Mapping)
        --s_numberOfGuardMappings;
}

void PassingGuard::install(const Stack& stack)
{
#if OS(LINUX)
    constexpr bool isLinux = true;
#else
    constexpr bool isLinux = false;
#endif
    // Each takes two of vm.max_map_count, which is 65530 by default.
    constexpr unsigned mostMappings = isLinux ? 8192 : UINT_MAX;
    if (isLinux && !madvise(stack.end - sizeOfStackGuard, sizeOfStackGuard, adviceToInstallGuard))
        m_kind = Kind::InPageTable;
    else if (s_numberOfGuardMappings.load() < mostMappings && tryGuard(stack)) {
        ++s_numberOfGuardMappings;
        m_kind = Kind::Mapping;
    }
}

void PassingGuard::remove(const Stack& stack)
{
    Kind kind = std::exchange(m_kind, Kind::None);
    if (kind == Kind::InPageTable)
        madvise(stack.end - sizeOfStackGuard, sizeOfStackGuard, adviceToRemoveGuard);
    else if (kind == Kind::Mapping) {
        mprotect(stack.end - sizeOfStackGuard, sizeOfStackGuard, PROT_READ | PROT_WRITE);
        --s_numberOfGuardMappings;
    }
}

#if OS(LINUX)
bool hasSystemCallFilter()
{
#if OS(ANDROID)
    return true;
#else
    return prctl(PR_GET_SECCOMP);
#endif
}

// Each call interrupts the other cores. Since Linux 6.15 one can do many ranges, of less than 2 GB together.
static long tryReleaseAtOnce(std::span<iovec> ranges)
{
    if (hasSystemCallFilter())
        return -1;
    constexpr int pidfdOfSelf = -10000;
    constexpr long processMadvise = 440;
    return syscall(processMadvise, pidfdOfSelf, ranges.data(), std::min<size_t>(ranges.size(), 256), MADV_DONTNEED, 0);
}

void releaseStacks(std::span<std::span<uint8_t>> stacks)
{
    std::ranges::sort(stacks, { }, [](auto stack) { return stack.data(); });
    Vector<iovec, 64> ranges;
    for (auto stack : stacks) {
        if (!ranges.isEmpty() && static_cast<uint8_t*>(ranges.last().iov_base) + ranges.last().iov_len == stack.data() && ranges.last().iov_len < 1 * GB)
            ranges.last().iov_len += stack.size();
        else
            ranges.append({ stack.data(), stack.size() });
    }
    for (auto rest = ranges.mutableSpan(); !rest.empty();) {
        long done = rest.size() > 1 ? tryReleaseAtOnce(rest) : -1;
        if (done < static_cast<long>(rest[0].iov_len))
            madvise(rest[0].iov_base, done = rest[0].iov_len, MADV_DONTNEED);
        for (; !rest.empty() && done >= static_cast<long>(rest[0].iov_len); rest = rest.subspan(1))
            done -= rest[0].iov_len;
    }
}
#else
// Here madvise() leaves the pages until memory is short.
void releaseStacks(std::span<std::span<uint8_t>> stacks)
{
    for (auto stack : stacks) {
        auto pages = stack.subspan(sizeOfStackGuard);
        void* result = mmap(pages.data(), pages.size(), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
        RELEASE_ASSERT(result == pages.data());
    }
}
#endif

bool hasLimitOnData()
{
#if OS(LINUX) || OS(DARWIN)
    rlimit limit;
    return !getrlimit(RLIMIT_DATA, &limit) && limit.rlim_cur != RLIM_INFINITY;
#else
    // FreeBSD always has one, which does not count mappings.
    return false;
#endif
}

#endif // OS(WINDOWS)

#if OS(LINUX)
static String readSmallFile(const String& path)
{
    FILE* file = fopen(makeUTF8CString(path).legacyCStringPointer(), "re");
    if (!file)
        return emptyString();
    std::array<char8_t, 4096> buffer;
    size_t size = fread(buffer.data(), 1, buffer.size(), file);
    fclose(file);
    return String::fromUTF8ReplacingInvalidSequences(std::span { buffer }.first(size));
}
#endif

size_t numberOfAffordableCarriers([[maybe_unused]] size_t existing)
{
    uint64_t count = WTF::ramSize() / 8 / (commitsStacks ? 8 * MB : MB / 2);
#if !OS(WINDOWS)
    auto respect = [&](uint64_t limit, uint64_t used) {
        uint64_t usedByOthers = used - std::min<uint64_t>(used, existing);
        count = std::min({ count, limit / 4, (limit - std::min(limit, usedByOthers)) / 2 });
    };
    // Two descriptors each. All below a new one are in use.
    if (rlimit limit; !getrlimit(RLIMIT_NOFILE, &limit)) {
        int descriptor = open("/dev/null", O_RDONLY | O_CLOEXEC);
        respect(limit.rlim_cur / 2, std::max(descriptor, 0) / 2);
        if (descriptor >= 0)
            close(descriptor);
    }
#endif
#if OS(LINUX)
    // The user has at most as many threads as the system.
    struct sysinfo system;
    if (rlimit limit; !getrlimit(RLIMIT_NPROC, &limit))
        respect(limit.rlim_cur, sysinfo(&system) ? 0 : system.procs);
    // Those of a container or a service. A line is "number:controllers:path", and version 2 names no controller.
    for (const String& line : readSmallFile("/proc/self/cgroup"_s).split('\n')) {
        bool isVersion2 = line.startsWith("0::"_s);
        if (!isVersion2 && !line.contains(":pids:"_s))
            continue;
        for (String path = line.substring(line.find('/')); ; path = path.left(path.reverseFind('/'))) {
            auto read = [&](ASCIILiteral name) {
                return parseIntegerAllowingTrailingJunk<uint64_t>(readSmallFile(makeString(isVersion2 ? "/sys/fs/cgroup"_s : "/sys/fs/cgroup/pids"_s, path, name)));
            };
            if (auto limit = read("/pids.max"_s))
                respect(*limit, read("/pids.current"_s).value_or(0));
            if (path.isEmpty())
                break;
        }
    }
#endif
    return count;
}

// Switching.

#if OS(WINDOWS) || ASAN_ENABLED

// Nothing that probes the stack or raises an exception may run between this and the switch.
SUPPRESS_ASAN static ALWAYS_INLINE void willSwitchTo(const Stack& stack, [[maybe_unused]] void** fakeStack)
{
#if ASAN_ENABLED
    __sanitizer_start_switch_fiber(fakeStack, stack.end, stack.origin - stack.end);
#endif
#if OS(WINDOWS)
    auto& block = ThreadEnvironmentBlock::current();
    block.stackBase = stack.origin;
    block.stackLimit = stack.end;
    block.deallocationStack = stack.endOfReservation;
#endif
}

SUPPRESS_ASAN static ALWAYS_INLINE void didSwitch([[maybe_unused]] void* fakeStack)
{
#if ASAN_ENABLED
    __sanitizer_finish_switch_fiber(fakeStack, nullptr, nullptr);
#endif
}

struct Route {
    const Detour& detour;
    const Stack& destination;
};

SUPPRESS_ASAN static void* SYSV_ABI takeDetour(void* argument)
{
    didSwitch(nullptr);
    // The function can overwrite the stack that the route is on.
    auto& route = *static_cast<Route*>(argument);
    const Stack& destination = route.destination;
    void* stackPointer = route.detour.function(route.detour.argument);
    willSwitchTo(destination, nullptr);
    return stackPointer;
}

// On x86-64 this frame has the registers that only Windows keeps across a call.
SUPPRESS_ASAN NEVER_INLINE void switchStacks(void** savedStackPointer, const Stack& destination, void* stackPointer, Detour detour)
{
#if ASAN_ENABLED
    if (!savedStackPointer)
        __asan_handle_no_return();
#endif
    Route route { detour, destination };
    void* fakeStack = nullptr;
    void* unused;
    willSwitchTo(detour.function ? *detour.stack : destination, savedStackPointer ? &fakeStack : nullptr);
    jscSwitchStacks(savedStackPointer ? savedStackPointer : &unused, stackPointer, detour.function ? takeDetour : nullptr, &route);
    didSwitch(fakeStack);
}

static NEVER_INLINE void callFirstFunction(void (*function)(void*), void* argument)
{
#if OS(WINDOWS)
    // The filter of the process is called by a handler in the first frame of each stack.
    __try {
        function(argument);
    } __except (UnhandledExceptionFilter(GetExceptionInformation())) {
        TerminateProcess(GetCurrentProcess(), GetExceptionCode());
    }
#else
    function(argument);
#endif
}

SUPPRESS_ASAN static void SYSV_ABI beginStack(void* argument, void (*function)(void*))
{
    didSwitch(nullptr);
    callFirstFunction(function, argument);
}

SUPPRESS_ASAN void willRunOn(const Stack& stack, void** fakeStack)
{
    willSwitchTo(stack, fakeStack);
}

SUPPRESS_ASAN void didArriveOnStack(void* fakeStack)
{
    didSwitch(fakeStack);
}

#endif // OS(WINDOWS) || ASAN_ENABLED

#if OS(WINDOWS) && HAVE(JS_THREAD_MIGRATION)
int handleExceptionOfMovedFrames(void* record, void*, void* context, void*)
{
    EXCEPTION_POINTERS pointers { static_cast<EXCEPTION_RECORD*>(record), static_cast<CONTEXT*>(context) };
    LONG result = UnhandledExceptionFilter(&pointers);
    if (result == EXCEPTION_EXECUTE_HANDLER)
        TerminateProcess(GetCurrentProcess(), pointers.ExceptionRecord->ExceptionCode);
    return result == EXCEPTION_CONTINUE_EXECUTION ? ExceptionContinueExecution : ExceptionContinueSearch;
}
#endif

#if ASAN_ENABLED
// Frames that have been copied go on without their red zones.
void willCopyFrames(const Stack& stack, void* stackPointer)
{
    __asan_unpoison_memory_region(stackPointer, stack.origin - static_cast<uint8_t*>(stackPointer));
}
#endif

void* makeFirstFrame(const Stack& stack, void (*function)(void*), void* argument)
{
    auto* frame = new (NotNull, stack.origin - sizeof(SavedRegisters)) SavedRegisters { };
    frame->general[0] = std::bit_cast<void*>(function);
    frame->general[1] = argument;
#if OS(WINDOWS) || ASAN_ENABLED
    frame->general[2] = std::exchange(frame->general[0], reinterpret_cast<void*>(beginStack));
#endif
    frame->returnAddress = reinterpret_cast<void*>(jscBeginStack);
#if ENABLE(RETURN_ADDRESS_SIGNING)
    __asm__("mov x17, %0\nmov x16, %1\npacia1716\nmov %0, x17" : "+r"(frame->returnAddress) : "r"(stack.origin) : "x16", "x17");
#endif
    return frame;
}

// Waiting.

KeepLastErrorScope::KeepLastErrorScope()
#if OS(WINDOWS)
    : m_error(static_cast<int>(GetLastError()))
#else
    : m_error(errno)
#endif
{
}

KeepLastErrorScope::~KeepLastErrorScope()
{
#if OS(WINDOWS)
    SetLastError(static_cast<DWORD>(m_error));
#else
    errno = m_error;
#endif
}

static int64_t nanosecondsToSleep(Seconds timeout)
{
    return std::clamp(timeout, 0_s, 1800_s).nanoseconds();
}

#if OS(LINUX)

static void futex(void* word, int operation, uint32_t value, timespec* timeout)
{
    syscall(SYS_futex, word, operation, value, timeout);
}

void Futex::sleepIf(uint32_t expected, Seconds timeout)
{
    constexpr int waitPrivate = 128;
    int64_t nanoseconds = nanosecondsToSleep(timeout);
    timespec time { nanoseconds / 1'000'000'000, nanoseconds % 1'000'000'000 };
    futex(this, waitPrivate, expected, timeout.isInfinity() ? nullptr : &time);
}

void Futex::wake()
{
    constexpr int wakePrivate = 129;
    futex(this, wakePrivate, 1, nullptr);
}

#elif OS(DARWIN)

static constexpr uint32_t compareAndWaitWithoutErrno = 0x1000001;

void Futex::sleepIf(uint32_t expected, Seconds timeout)
{
    // Zero is for ever.
    __ulock_wait(compareAndWaitWithoutErrno, this, expected, timeout.isInfinity() ? 0 : nanosecondsToSleep(timeout) / 1000 + 1);
}

void Futex::wake()
{
    while (__ulock_wake(compareAndWaitWithoutErrno, this, 0) == -EINTR) { }
}

#elif OS(FREEBSD)

void Futex::sleepIf(uint32_t expected, Seconds timeout)
{
    int64_t nanoseconds = nanosecondsToSleep(timeout);
    _umtx_time time { { nanoseconds / 1'000'000'000, nanoseconds % 1'000'000'000 }, 0, CLOCK_MONOTONIC };
    _umtx_op(this, UMTX_OP_WAIT_UINT_PRIVATE, expected, std::bit_cast<void*>(sizeof(time)), timeout.isInfinity() ? nullptr : &time);
}

void Futex::wake()
{
    _umtx_op(this, UMTX_OP_WAKE_PRIVATE, 1, nullptr, nullptr);
}

#elif OS(WINDOWS)

// The timeout of a wait, WaitOnAddress() included, ends at a tick of the clock: up to 15.6 ms late.
void Futex::sleepIf(uint32_t expected, Seconds timeout)
{
    constexpr DWORD highResolution = 2;
    if (!m_event.load())
        m_event.store(CreateEventW(nullptr, false, false, nullptr));
    if (load() != expected || timeout <= 0_s)
        return;
    if (!m_timer && !timeout.isInfinity())
        m_timer = CreateWaitableTimerExW(nullptr, nullptr, highResolution, TIMER_ALL_ACCESS);

    HANDLE handles[] { m_event.load(), m_timer };
    LARGE_INTEGER dueTime;
    dueTime.QuadPart = -(nanosecondsToSleep(timeout) / 100 + 1);
    if (!handles[0])
        Sleep(1);
    else if (timeout.isInfinity())
        WaitForSingleObject(handles[0], INFINITE);
    else if (m_timer && SetWaitableTimer(m_timer, &dueTime, 0, nullptr, nullptr, false))
        WaitForMultipleObjects(2, handles, false, INFINITE);
    else
        WaitForSingleObject(handles[0], nanosecondsToSleep(timeout) / 1'000'000 + 1);
}

void Futex::wake()
{
    if (HANDLE event = m_event.load())
        SetEvent(event);
}

Futex::~Futex()
{
    for (HANDLE handle : { m_event.load(), m_timer }) {
        if (handle)
            CloseHandle(handle);
    }
}

#endif

#if OS(DARWIN)

// The kernel takes a thread off its core to read its registers. This is how .NET does FlushProcessWriteBuffers().
static kern_return_t interrupt(thread_t thread)
{
    std::array<uintptr_t, 128> registers;
    kern_return_t result;
    std::atomic_thread_fence(std::memory_order_seq_cst);
    do {
        uintptr_t stackPointer;
        size_t count = registers.size();
        result = thread_get_register_pointer_values(thread, &stackPointer, &count, registers.data());
    } while (result == KERN_ABORTED);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    return result;
}

// Two threads must not wait for each other to stop.
static constinit Lock s_lockOfInterrupts;

bool mayFenceAllThreads()
{
    return true;
}

// fenceAllThreads() tries until it succeeds. A sandbox can refuse for good.
bool tryPrepareToFenceAllThreads()
{
    return tryFenceAllThreads();
}

bool tryFenceThread(Thread& thread)
{
    if (&thread == &Thread::currentSingleton()) {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return true;
    }
    Locker locker { s_lockOfInterrupts };
    return interrupt(thread.machThread()) == KERN_SUCCESS;
}

bool tryFenceAllThreads()
{
    thread_act_array_t threads;
    mach_msg_type_number_t count;
    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS)
        return false;
    Locker locker { s_lockOfInterrupts };
    bool hasFenced = true;
    for (thread_t thread : std::span { threads, count }) {
        if (thread != Thread::currentSingleton().machThread()) {
            kern_return_t result = interrupt(thread);
            // One that has ended runs no more code.
            bool hasEnded = result == KERN_TERMINATED || result == KERN_INVALID_ARGUMENT || result == MACH_SEND_INVALID_DEST;
            hasFenced &= result == KERN_SUCCESS || hasEnded;
        }
        mach_port_deallocate(mach_task_self(), thread);
    }
    vm_deallocate(mach_task_self(), std::bit_cast<vm_address_t>(threads), count * sizeof(thread_t));
    return hasFenced;
}

void fenceAllThreads()
{
    while (!tryFenceAllThreads())
        Thread::yield();
}

// On ARM64 the return from the kernel does that, which Thread::barrierInstructionCache() relies on too. SYSRET and Rosetta promise nothing.
bool tryPrepareToFenceInstructions()
{
    return isARM64() && tryFenceAllThreads();
}

void fenceInstructionsOfAllThreads()
{
    fenceAllThreads();
}

#else // OS(DARWIN)

#if OS(WINDOWS)

bool mayFenceAllThreads()
{
    return true;
}

bool tryPrepareToFenceAllThreads()
{
    return true;
}

bool tryFenceAllThreads()
{
    std::atomic_thread_fence(std::memory_order_seq_cst);
    FlushProcessWriteBuffers();
    std::atomic_thread_fence(std::memory_order_seq_cst);
    return true;
}

// It is not documented whether FlushProcessWriteBuffers() does that.
bool tryPrepareToFenceInstructions()
{
    return false;
}

void fenceInstructionsOfAllThreads()
{
    RELEASE_ASSERT_NOT_REACHED();
}

#else

// An older Android or FreeBSD ends a process that makes this call.
static long callMembarrier(int command)
{
#if OS(FREEBSD)
    constexpr int number = 584;
    static const bool isKnown = getosreldate() >= 1401000;
#elif OS(ANDROID)
    constexpr int number = SYS_membarrier;
    static const bool isKnown = android_get_device_api_level() >= 29;
#else
    constexpr int number = SYS_membarrier;
    constexpr bool isKnown = true;
#endif
    return isKnown ? syscall(number, command, 0, 0) : -1;
}

static constexpr int privateExpeditedMembarrier = 1 << 3;

bool mayFenceAllThreads()
{
    constexpr int query = 0;
    static const long commands = callMembarrier(query);
    return commands > 0 && (commands & privateExpeditedMembarrier);
}

bool tryPrepareToFenceAllThreads()
{
    constexpr int registerPrivateExpedited = 1 << 4;
    return !callMembarrier(registerPrivateExpedited);
}

bool tryFenceAllThreads()
{
    return !callMembarrier(privateExpeditedMembarrier) || (tryPrepareToFenceAllThreads() && !callMembarrier(privateExpeditedMembarrier));
}

static constexpr int privateExpeditedSyncCoreMembarrier = 1 << 5;

bool tryPrepareToFenceInstructions()
{
    constexpr int query = 0;
    constexpr int registerPrivateExpeditedSyncCore = 1 << 6;
    long commands = callMembarrier(query);
    return commands > 0 && (commands & privateExpeditedSyncCoreMembarrier) && !callMembarrier(registerPrivateExpeditedSyncCore);
}

// Also does what fenceAllThreads() does.
void fenceInstructionsOfAllThreads()
{
    while (callMembarrier(privateExpeditedSyncCoreMembarrier) && (!tryPrepareToFenceInstructions() || callMembarrier(privateExpeditedSyncCoreMembarrier))) {
        RELEASE_ASSERT(errno == ENOMEM || errno == EAGAIN);
        Thread::yield();
    }
}

#endif

void fenceAllThreads()
{
    while (!tryFenceAllThreads()) {
        // The kernel needs memory for it.
        RELEASE_ASSERT(errno == ENOMEM || errno == EAGAIN);
        Thread::yield();
    }
}

bool tryFenceThread(Thread&)
{
    return tryFenceAllThreads();
}

#endif // OS(DARWIN)

#if OS(LINUX) && !OS(ANDROID)

int currentCore()
{
    static const bool hadFilter = hasSystemCallFilter();
    return hadFilter ? -1 : sched_getcpu();
}

void moveToCoreOtherThan(std::span<const int> cores)
{
    cpu_set_t allowed;
    if (hasSystemCallFilter() || sched_getaffinity(0, sizeof(allowed), &allowed))
        return;
    cpu_set_t others = allowed;
    for (int core : cores)
        CPU_CLR(core, &others);
    if (sched_setaffinity(0, sizeof(others), &others))
        return;
    // The kernel keeps what was asked for when a cpuset changes. So a thread that only its cpuset has confined asks for all cores.
    static constinit thread_local bool hasOwnAffinity = false;
    if (!hasOwnAffinity) {
        cpu_set_t all;
        memset(&all, 0xff, sizeof(all));
        hasOwnAffinity = sched_setaffinity(0, sizeof(all), &all) || sched_getaffinity(0, sizeof(all), &all) || !CPU_EQUAL(&all, &allowed);
    }
    if (hasOwnAffinity)
        sched_setaffinity(0, sizeof(allowed), &allowed);
}

#else

int currentCore() { return -1; }
void moveToCoreOtherThan(std::span<const int>) { }

#endif

} // namespace JSC::ThreadPlatform

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
