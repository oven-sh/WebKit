/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(WEBASSEMBLY)

#include "JSCellInlines.h"
#include "ThreadAPI.h"
#include "ThreadScheduler.h"
#include "ThrowScope.h"

namespace JSC::Wasm {

// With useJSThreads, an instance runs only on the thread that made it, because its code finds the VM, the stack limit and the
// allocators through it. Tables and unshared memories, whose addresses instances cache, belong to a thread too. Modules, shared
// memories, globals, tags and references are for any thread. A function reference is checked where it is called.
// It is not enough to have the same VM: code that is preempted, or waits, keeps those addresses while the VM's other Threads run.
template<typename CellType>
ALWAYS_INLINE bool belongsToAnotherThread(VM& vm, const CellType* cell)
{
    return threadsEnabled() && !ThreadScheduler::isCurrentOwner(vm, cell->owningThread());
}

ALWAYS_INLINE uint64_t willBelongToCurrentThread(VM& vm)
{
    if (threadsEnabled()) [[unlikely]]
        return ThreadScheduler::becomeOwner(vm);
    return 0;
}

inline Exception* throwBelongsToAnotherThread(JSGlobalObject* globalObject, ThrowScope& scope)
{
    throwConcurrentAccessError(globalObject, scope, "A WebAssembly instance, table or unshared memory can only be used by the thread that created it"_s);
    return scope.exception();
}

} // namespace JSC::Wasm

#endif // ENABLE(WEBASSEMBLY)
