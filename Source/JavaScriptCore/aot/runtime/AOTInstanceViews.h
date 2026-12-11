/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTState.h"

// Compiled code addresses everything relative to the Instance, so with useJSThreads each thread has one: a view of the
// realm's own, the home. What the program can observe (module variables, the cells of constants, the method table) is the
// same pages, mapped into each of them. Caches, allocators and the words of the running thread are the view's own.

namespace JSC { namespace AOT {

// Zeroed memory around the result. Without a home, the shared regions are new.
Instance* mapInstanceWithSharedRegions(const ProgramTables&, size_t below, size_t above, Instance* home);
void unmapInstanceWithSharedRegions(Instance*, size_t below, size_t above);

// Meanwhile the view is the current thread's instance of its realm. Afterwards other threads find it too.
class ViewCreationScope {
    WTF_MAKE_NONCOPYABLE(ViewCreationScope);
public:
    explicit ViewCreationScope(Instance& view);
    ~ViewCreationScope();

private:
    Instance& m_view;
    EngineLocker m_locker { EngineLock::Code };
};

void removeFromListOfViews(State&);

void releaseMemoryOfIdleViews(VM&);

// Before a thread runs anything. What reports a change to compiled code looks only at the instances of its own VM.
void ensureViewForCurrentThread(JSGlobalObject*);

// For stubs that start out with a cell, which leads to the VM of the thread that allocated it.
VM* JIT_OPERATION_ATTRIBUTES findVMOfCurrentThread(VM*);
Instance* JIT_OPERATION_ATTRIBUTES findInstanceToEnter(JSCell* callee);

// Fills the words of a view that the constructors of the shared parts of State filled in the home.
void attachThreadToSharedParts(State& view);

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
