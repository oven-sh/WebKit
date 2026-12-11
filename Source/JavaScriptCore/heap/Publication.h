/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "HeapCell.h"
#include "JSCJSValue.h"

namespace JSC {

class Collector;
class ConservativeRoots;

// A cell is born local to its VM. Before a reference to it is put where another thread can load it, that VM publishes it and all
// that it leads to, for good. This is the barrier that sees to it, and its verifier. See docs/Publication.md.
namespace Publication {

bool isAskedFor();
inline bool isTracked() { return isBuiltWithLocalCollection && isAskedFor(); }

// These allocate no cell, do not poll and run no JavaScript.
ALWAYS_INLINE void willStore(VM& vm, const JSCell* owner, JSValue value)
{
    if (hasLocalStates() && value && value.isCell()) [[unlikely]]
        willStoreSlow(vm, owner, value.asCell());
}

JS_EXPORT_PRIVATE void willStoreAllSlow(VM&, const JSCell* owner, std::span<const EncodedJSValue>);
ALWAYS_INLINE void willStoreAll(VM& vm, const JSCell* owner, std::span<const EncodedJSValue> values)
{
    if (hasLocalStates()) [[unlikely]]
        willStoreAllSlow(vm, owner, values);
}
ALWAYS_INLINE void publish(VM& vm, JSValue value) { willStore(vm, nullptr, value); }

// After stores into a cell that may be shared but that no other thread reads yet, such as the frame of a running generator.
void didFill(VM&, const JSCell*);

// For a barrier that comes after its store. That is too late unless readers wait for the owner's lock, so the verifier reports the caller.
void didStore(Heap&, const JSCell* owner, JSCell* valueIfKnown, void* caller);
extern constinit thread_local bool hasOwnersToScan;
void willUnlock(const void* wordOrNullForAll);

void verifyHeaps(Collector&);
void verifyUse(const HeapCell*);
void verifyStack(Heap&, const ConservativeRoots&);
void willVisitTable(const char* name);
// Until it is called with null, a cell whose mark is asked for is taken for an entry of a weak table of the heap.
void willPruneTable(Heap*, const char* name = nullptr);

} } // namespace JSC::Publication
