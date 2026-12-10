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

// Before anything has been written to the instance.
void makeSharedRegions(Instance& home);
void mapSharedRegions(Instance& view, Instance& home);
void releaseSharedRegions(Instance&);

// Fills the words of a view that the constructors of the shared parts of State filled in the home.
void attachThreadToSharedParts(State& view);

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
