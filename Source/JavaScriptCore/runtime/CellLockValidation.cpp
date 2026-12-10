/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "CellLockValidation.h"

#if ASSERT_ENABLED

#include "JSCInlines.h"
#include "VMGroup.h"
#include <wtf/Hasher.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/StringPrintStream.h>
#include <wtf/ThreadSpecific.h>

namespace JSC { namespace CellLockValidation {

struct StateOfThread {
    HashMap<const JSCell*, unsigned> operationThatCreated;
    HashSet<unsigned, AlreadyHashed> reportedSites;
    int exemptions { 0 };
};

static StateOfThread& stateOfThread()
{
    static LazyNeverDestroyed<ThreadSpecific<StateOfThread, WTF::CanBeGCThread::True>> state;
    static std::once_flag once;
    std::call_once(once, [] {
        state.construct();
    });
    return *state.get();
}

// Names the host function or slow path that is running by where it was called from.
static SUPPRESS_ASAN unsigned currentOperation(VM& vm)
{
    CallFrame* frame = vm.topCallFrame;
    if (!frame || std::bit_cast<void*>(frame) == vm.topEntryFrame || std::bit_cast<void*>(frame) < currentStackPointer())
        return computeHash(vm.outermostEntryCount());
    auto* caller = static_cast<CallFrame*>(frame->unsafeCallerFrameOrEntryFrame());
    bool hasCaller = std::bit_cast<void*>(caller) != vm.topEntryFrame && Thread::currentSingleton().stack().contains(caller);
    return computeHash(std::bit_cast<uintptr_t>(frame), std::bit_cast<uintptr_t>(frame->unsafeCallee().rawPtr()), frame->unsafeCallSiteAsRawBits(), hasCaller ? caller->unsafeCallSiteAsRawBits() : 0);
}

// Compiled code allocates by itself, and takes no lock where the compiler has proven that none is needed.
static VM* validatedVM()
{
    VM* vm = VMGroup::currentVM();
    return vm && !vm->hasCompiledCode() ? vm : nullptr;
}

void didCreateSlow(const JSCell* cell)
{
    if (VM* vm = validatedVM())
        stateOfThread().operationThatCreated.set(cell, currentOperation(*vm));
}

void addExemptions(int count)
{
    stateOfThread().exemptions += count;
}

// WTFGetBacktrace() finds nothing in a build without unwind tables.
static NEVER_INLINE SUPPRESS_ASAN std::array<const void*, 7> returnAddresses()
{
    std::array<const void*, 7> addresses { };
    auto* frame = static_cast<CallerFrameAndPC*>(__builtin_frame_address(0));
    for (auto& address : addresses) {
        if (!Thread::currentSingleton().stack().contains(frame))
            break;
        address = frame->returnPC;
        frame = std::bit_cast<CallerFrameAndPC*>(frame->callerFrame);
    }
    return addresses;
}

NEVER_INLINE void willAccessSlow(const JSCell* cell, Access access)
{
    VM* vm = validatedVM();
    if (!vm || vm->heap.currentThreadIsDoingGCWork() || vm->group()->currentThreadHasStoppedOthers())
        return;
    auto& word = ThreadLocks::wordOf(cell);
    if (access == Access::Write ? ThreadLocks::holdsExclusively(word) : ThreadLocks::holds(word))
        return;
    StateOfThread& state = stateOfThread();
    if (state.exemptions || state.operationThatCreated.get(cell) == currentOperation(*vm))
        return;

    auto frames = returnAddresses();
    Hasher site;
    for (const void* frame : frames)
        add(site, std::bit_cast<uintptr_t>(frame));
    if (!state.reportedSites.add(AlreadyHashed::avoidDeletedValue(site.hash())).isNewEntry)
        return;

    StringPrintStream line;
    line.print(access == Access::Write ? "UNLOCKED write " : "UNLOCKED read ", cell->type());
    for (const void* frame : frames)
        line.print(" ", RawPointer(frame));
    dataLogLn(line.toString());
    RELEASE_ASSERT(Options::validateCellLocks() < 2);
}

} } // namespace JSC::CellLockValidation

#endif // ASSERT_ENABLED
