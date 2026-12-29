/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(DFG_JIT)

#include "DFGAbstractHeap.h"
#include "DFGEdge.h"
#include "PropertyOffset.h"
#include <wtf/Function.h>
#include <wtf/HashMap.h>
#include <wtf/HashSet.h>
#include <wtf/Vector.h>

namespace JSC {

class MacroAssembler;
class PutByVariant;
class Structure;

namespace DFG {

class Graph;
struct AbstractValue;
struct StorageAccessData;

// What the phases do differently if Graph::usesThreads(). See "The heap" in docs/ThreadsJIT.md.
namespace SharedHeap {

constexpr int32_t turnsOfStrip = 1024;
constexpr bool ownReadsKeepProofs = true;

struct Hold {
    unsigned slot { 0 };
    bool butterflyMayVary { false };
};

struct State {
    // A node that is executed finds the heap as it is, and not as the abstract interpreter knows it. So that concludes from what
    // may be stale only for constant folding, which takes the conclusion back unless it replaces the node.
    bool mayConclude { false };
    bool didConclude { false };
    bool tryConclude()
    {
        didConclude |= mayConclude;
        return mayConclude;
    }

    // A read whose answer can change is only folded where it can have an invalidation point. CSE removes that unless a load lies in front.
    Function<bool()> tryAddInvalidationPoint;

    // Fixup leaves them in bounds, whatever exits other threads have taken since they were parsed.
    HashSet<Node*> readsThatMayBeRepeated;
    HashMap<Node*, Hold> holdsOfStores;
};

void forgetStructureIfReadAgain(Graph&, Node*, Edge, AbstractValue&);
void forgetValueIfLoaded(Graph&, Node*, AbstractValue&);

// Whoever lets a proof stand for a node's look at an operand's header puts a RetestStructure in its place.
bool needsRetest(Graph&, Node*, Edge);
Node* createRetest(Graph&, NodeOrigin, Node* object, const RegisteredStructureSet&, UseKind);

// If the node stays in the code, no older value of these may be used behind it.
using Heaps = Vector<AbstractHeap, 24>;
Heaps heapsObservedBy(Graph&, Node*);

bool tryFoldProperty(Graph&, Structure*, PropertyOffset);
void describeStore(Graph&, StorageAccessData&, const PutByVariant&);

// See $vm.meetBetweenNodes().
bool meetsBetweenNodes(Graph&);
void emitMeeting(MacroAssembler&);

} // namespace SharedHeap

// Takes the poll out of each innermost loop that calls nothing, into a new loop around it.
bool performStripMining(Graph&);

// Behind all phases that move or remove accesses. False if the graph has a store that cannot be made safe.
[[nodiscard]] bool tryLowerSharedAccesses(Graph&);

} // namespace DFG

} // namespace JSC

#endif // ENABLE(DFG_JIT)
