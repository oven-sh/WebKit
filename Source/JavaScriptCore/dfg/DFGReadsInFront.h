/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(DFG_JIT)

namespace JSC::DFG {

class Graph;

// See "Reads in front of a strip" in docs/Threads.md. Only the last of these steps changes what a program can see.

// Before a speculation has removed any branch.
void findElementsThatSteerLoops(Graph&);

// Lets CSE and LICM guess the values of a loop's invariant reads, which leaves a CheckReload for each.
bool performInvariantReadMarking(Graph&);

// Moves those in front of a strip in which only elements are accessed otherwise.
bool performReloadHoisting(Graph&);

} // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
