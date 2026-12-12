/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "ThreadParker.h"
#include "ThreadPlatform.h"

namespace JSC {

class JSThread;

// A wait without a deadline that has no frame of C++ below it, so that the Thread can go on with another VM. This is all of its frame.
//
// JSC_WAIT(begin, a, b, c) is the body of a function with those parameters. It calls begin() with them and a ThreadWait&, and returns what that
// does unless it has called parkAndThen(). Then it does what ThreadParker::park() would, and likewise calls the continuation.
struct ThreadWait {
    using Continuation = uintptr_t (*)(VM&, ThreadWait&);

    void parkAndThen(ThreadParker& current, Continuation function)
    {
        parker = &current;
        continuation = function;
    }
    // Not by alignas(), since a copy of the frames is only aligned to words.
    static constexpr size_t sizeInFrame() { return roundUpToMultipleOf<16>(sizeof(ThreadWait)); }
    CallFrame* frameRecord() { return std::bit_cast<CallFrame*>(std::bit_cast<uintptr_t>(this) + sizeInFrame()); }
#if !HAVE(JS_THREAD_MIGRATION)
    uintptr_t finish();
#endif

    Continuation continuation;
    ThreadParker* parker;
    // For the continuation.
    JSCell* cells[2];
    uintptr_t words[2];

    // What ThreadCarrier::setThreadAside() has in its locals.
    JSThread* thread;
    CallFrame* topCallFrame;
    EntryFrame* topEntryFrame;
    VMEntryScope* entryScope;
    CompiledHold* innermostHold;
    JSValue asyncContext;
    JSValue stateOfLibrary;
    // That of the VM that has let go of it.
    uint64_t movesOfEntriesInCollections;
    unsigned numberOfMovableCalls;
    bool hasRegExpStatics;
    // The frames are looked at once at most while it is parked, and before they leave their stack.
    bool knowsFreedom;
    bool mayChangeVM;
    bool mayChangeAddress;
    // For the continuation. Otherwise there is an exception, but a Thread that was woken can find that of a termination too.
    bool wasWoken;
#if ASAN_ENABLED
    void* fakeStack;
    void** placeForFakeStack() { return &fakeStack; }
#elif OS(WINDOWS)
    void** placeForFakeStack() { return nullptr; }
#endif
#if ENABLE(EXCEPTION_SCOPE_VERIFICATION)
    ExceptionScope* topExceptionScope;
#endif
};

void enterThreadWait();

#if HAVE(JS_THREAD_MIGRATION)
// The function that JSC_WAIT() is given has to be SYSV_ABI.
#define JSC_WAITING_FUNCTION __attribute__((naked, noinline))
#if CPU(X86_64)
#define JSC_WAIT(begin, ...) __asm__("leaq %P0(%%rip), %%r11\njmp %P1" : : "X"(begin), "X"(JSC::enterThreadWait))
#elif OS(DARWIN)
#define JSC_WAIT(begin, ...) __asm__("adrp x9, %0@PAGE\nadd x9, x9, %0@PAGEOFF\nb %1" : : "S"(begin), "S"(JSC::enterThreadWait))
#else
#define JSC_WAIT(begin, ...) __asm__("adrp x9, %0\nadd x9, x9, :lo12:%0\nb %1" : : "S"(begin), "S"(JSC::enterThreadWait))
#endif
#else
#define JSC_WAITING_FUNCTION NEVER_INLINE
#define JSC_WAIT(begin, ...) \
    ThreadWait wait; \
    wait.continuation = nullptr; \
    auto result = begin(__VA_ARGS__, wait); \
    return wait.continuation ? std::bit_cast<decltype(result)>(wait.finish()) : result
#endif

} // namespace JSC
