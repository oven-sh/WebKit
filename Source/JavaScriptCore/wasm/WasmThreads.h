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

namespace JSC {
struct ProtoCallFrame;
}

namespace JSC::Wasm {

// With useJSThreads, an instance runs only on the thread that made it, because its code finds the VM, the stack limit and the
// allocators through it. Tables and unshared memories, whose addresses instances cache, belong to a thread too. Modules, shared
// memories, globals, tags and references are for any thread. A function reference is checked where it is called.
ALWAYS_INLINE bool belongsToAnotherThread(VM& vm, const auto* cell)
{
    return threadsEnabled() && (&cell->owningVM() != &vm || (cell->ownerThread() != vm.synchronizationState().lockHolder && !ThreadScheduler::actsForOwner(vm, cell->ownerThread())));
}

// It adds no frame, which JSPI could not suspend.
JSValue callFunctionWithThreads(VM&, ProtoCallFrame&);

// Without threads it stays uninitialized.
ALWAYS_INLINE void willBelongToCurrentThread(VM& vm, uint64_t& ownerThread)
{
    if (threadsEnabled()) [[unlikely]]
        ownerThread = ThreadScheduler::becomeOwner(vm);
}

inline Exception* throwBelongsToAnotherThread(JSGlobalObject* globalObject, ThrowScope& scope)
{
    throwConcurrentAccessError(globalObject, scope, "A WebAssembly instance, table or unshared memory can only be used by the thread that created it"_s);
    return scope.exception();
}

} // namespace JSC::Wasm

#endif // ENABLE(WEBASSEMBLY)
