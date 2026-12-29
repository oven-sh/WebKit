/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(DFG_JIT)

namespace JSC::DFG {

class Graph;
struct Node;

// What both tiers do with a node if Graph::usesThreads(). See "The table of nodes" in docs/ThreadsJIT.md.
enum class ThreadSupport : uint8_t {
    Safe, // It has the code that it has without threads.
    HasForm, // It has other code.
    Generic, // It calls an operation that assumes nothing about the state of its operands.
    Refused, // The function stays in the tier below.
};

// Only after fixup, which chooses the use kinds and the array modes.
ThreadSupport threadSupportOf(Graph&, Node*);

bool isRefusedForThreads(Graph&);

// These two are for code from before the first Thread. This one comes right behind the injection of invalidation points.
bool usesHeapBeforeInvalidationPoint(Graph&);
bool tryFinishCodeBeforeFirstThread(Graph&);

} // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
