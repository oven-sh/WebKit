/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <atomic>
#include <span>
#include <wtf/Forward.h>
#include <wtf/Seconds.h>
#include <wtf/StdLibExtras.h>

namespace WTF {
class Thread;
}

// A return address that is signed is only good at its place on one stack.
#if !ENABLE(RETURN_ADDRESS_SIGNING) && !CPU(ARM64E) && !TSAN_ENABLED && ENABLE(AOT)
#define HAVE_JS_THREAD_MIGRATION 1
#endif

extern "C" void SYSV_ABI jscSwitchStacks(void** savedStackPointer, void* stackPointer, void* (SYSV_ABI *)(void*), void* argument);

// All that threads need to know of the processor and the system. See "Platforms" in docs/Threads.md.
namespace JSC::ThreadPlatform {

#if OS(LINUX)
// One may end the process at a call that it does not list. systemd's @system-service has no mincore(), an older one has no
// process_madvise(), and ~@resources takes sched_setaffinity() away.
bool hasSystemCallFilter();
#endif

// Stacks.

constexpr size_t sizeOfStackGuard = 64 * KB;

struct Stack {
    uint8_t* origin { nullptr };
    uint8_t* end { nullptr };
#if OS(WINDOWS)
    uint8_t* endOfReservation { nullptr };
#endif
};

// Before the thread makes its VM.
Stack adoptNativeStack();
// One of those in a mapping. It begins with the room for its guard.
Stack stackIn(std::span<uint8_t>);

std::span<uint8_t> tryMapStacks(size_t);
void unmapStacks(std::span<uint8_t>);
bool tryGuard(const Stack&);
// For one of many stacks in a mapping. Before Linux 6.13 there can be only so many, and a stack beyond those gets none.
class PassingGuard {
public:
    ~PassingGuard();
    void install(const Stack&);
    void remove(const Stack&);

private:
    enum class Kind : uint8_t { None, InPageTable, Mapping };
    [[maybe_unused]] Kind m_kind { Kind::None };
};
// Their frames are lost. Each begins with the room for its guard, and they may be put in another order.
void releaseStacks(std::span<std::span<uint8_t>>);
bool hasLimitOnData();
// So many leave the program most of its memory, descriptors and native threads. The result includes the existing ones.
size_t numberOfAffordableCarriers(size_t existing);

#if OS(WINDOWS)
// Generated code does not probe its frames, so a stack that is entered is committed in full. That counts as memory in use.
constexpr bool commitsStacks = true;
bool tryCommit(const Stack&);
void decommitBelow(const Stack&, void* stackPointer);
#else
constexpr bool commitsStacks = false;
inline bool tryCommit(const Stack&) { return true; }
inline void decommitBelow(const Stack&, void*) { }
#endif

// What a saved stack pointer points to.
struct SavedRegisters {
#if CPU(X86_64)
#if OS(WINDOWS)
    void* padding;
#endif
    void* general[5]; // r15 to r12, and rbx.
    void*& instance() { return general[15 - 13]; }
#elif CPU(ARM64)
    void* general[10]; // x19 to x28.
    double floatingPoint[8];
    void*& instance() { return general[26 - 19]; }
#else
#error "Threads switch stacks only on x86-64 and ARM64"
#endif
    void* framePointer;
    void* returnAddress;
};

// Gives a stack pointer to go on at. The function does not return.
void* makeFirstFrame(const Stack&, void (*function)(void*), void* argument);

// Runs at the stack pointer that is switched to, which lies in this stack, and returns the one to go on at.
struct Detour {
    const Stack* stack { nullptr };
    void* (*function)(void*) { nullptr };
    void* argument { nullptr };
};

ALWAYS_INLINE void* stackPointerForDetour(void* savedStackPointer)
{
    return std::bit_cast<void*>(std::bit_cast<uintptr_t>(savedStackPointer) & ~uintptr_t { 15 });
}

// Without a place for the stack pointer it does not return.
#if OS(WINDOWS) || ASAN_ENABLED
void switchStacks(void** savedStackPointer, const Stack& destination, void* stackPointer, Detour = { });
#else
ALWAYS_INLINE void switchStacks(void** savedStackPointer, const Stack&, void* stackPointer, Detour detour = { })
{
    void* unused;
    jscSwitchStacks(savedStackPointer ? savedStackPointer : &unused, stackPointer, detour.function, detour.argument);
}
#endif

// In front of copying the frames away from a stack that is not running.
#if ASAN_ENABLED
void willCopyFrames(const Stack&, void* stackPointer);
#else
inline void willCopyFrames(const Stack&, void*) { }
#endif

// Waiting.

// If false, carriers sleep without a time limit, and the monitor ends their timed waits. With the long time slices of Windows, dozing may add latency.
#if OS(WINDOWS)
constexpr bool monitorMayDoze = false;
#else
constexpr bool monitorMayDoze = true;
#endif

// A program may wait between an FFI call and its look at errno, or on Windows at GetLastError(). Even the guard of a static variable can set errno.
class KeepLastErrorScope {
public:
    KeepLastErrorScope();
    ~KeepLastErrorScope();

private:
    int m_error;
};

// For one waiter, which can wake up for no reason.
class Futex : public std::atomic<uint32_t> {
public:
    explicit Futex(uint32_t value)
        : std::atomic<uint32_t>(value)
    {
    }

    void sleepIf(uint32_t expected, Seconds timeout);
    void wake();

#if OS(WINDOWS)
    ~Futex();

private:
    std::atomic<void*> m_event { nullptr };
    void* m_timer { nullptr };
#endif
};

// As if every thread had made a full fence between two of its instructions. It interrupts their cores, and to prepare for it takes milliseconds.
bool tryPrepareToFenceAllThreads();
bool tryFenceAllThreads();
// For a process that has prepared for it. Tries again if a thread has ended meanwhile, or the kernel is out of memory.
void fenceAllThreads();
// Whether the system lets this process do that. This does not prepare for it. On macOS the first call tries it, with a thread made for that, and says no for good if there is room for none.
bool mayFenceAllThreads();

#if OS(DARWIN)
constexpr bool fencesThreadsOneByOne = true;
#else
constexpr bool fencesThreadsOneByOne = false;
#endif
// For a thread that cannot end meanwhile. It fences all, unless that is done one by one.
bool tryFenceThread(WTF::Thread&);

// Cores.

// Negative if the system is left to itself.
int currentCore();
// The thread stays free to run wherever it could before.
void moveToCoreOtherThan(std::span<const int>);

// Moving Threads.

#if HAVE(JS_THREAD_MIGRATION)
constexpr bool mayMoveThreads = true;
#else
constexpr bool mayMoveThreads = false;
#endif

#if OS(WINDOWS) || ASAN_ENABLED
// For a caller of jscSwitchStacks(). Nothing that probes the stack or raises an exception may run between this and the switch.
void willRunOn(const Stack&, void** fakeStack);
void didArriveOnStack(void* fakeStack);
#endif

#if OS(WINDOWS)
#define JSC_ASM_ON_WINDOWS(text) text "\n"
// Moved frames have left the first frame of their stack behind. This handler stands in for its own, and unwinding ends at zeros.
int handleExceptionOfMovedFrames(void* record, void* frame, void* context, void* dispatcher);
constexpr size_t zerosAboveMovedFrames = 32;
#else
#define JSC_ASM_ON_WINDOWS(text)
constexpr size_t zerosAboveMovedFrames = 0;
#endif

} // namespace JSC::ThreadPlatform
