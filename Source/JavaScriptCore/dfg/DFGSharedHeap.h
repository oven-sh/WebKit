/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(DFG_JIT)

#include "DFGAbstractHeap.h"
#include "DFGEdge.h"
#include "PropertyOffset.h"
#include <wtf/HashMap.h>
#include <wtf/HashSet.h>
#include <wtf/Vector.h>

namespace JSC {

class CodeOrigin;
class JSGlobalObject;
class MacroAssembler;
class PutByVariant;
class Structure;
class WatchpointSet;

namespace DFG {

class Graph;
class InPlaceAbstractState;
class InsertionSet;
class RegisteredStructureSet;
struct AbstractValue;
struct NodeOrigin;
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
    // Fixup leaves them in bounds, whatever exits other threads have taken since they were parsed.
    HashSet<Node*> readsThatMayBeRepeated;
    HashMap<Node*, Hold> holdsOfStores;
};

// A node that is executed finds the heap as it is. So the abstract interpreter concludes nothing about it from what may be stale.
void forgetStructureIfReadAgain(Graph&, Node*, Edge, AbstractValue&);
void forgetValueIfLoaded(Graph&, Node*, AbstractValue&);
bool tryFoldLoad(Graph&, InPlaceAbstractState&, InsertionSet&, unsigned index, Node*);

// Whoever lets a proof stand for a node's look at an operand's header puts a RetestStructure in its place.
bool needsRetest(Graph&, Node*, Edge);
Node* createRetest(Graph&, NodeOrigin, Node* object, const RegisteredStructureSet&, UseKind);

// What never changes, or only while the other threads are stopped.
inline AbstractHeap fixedMiscFields() { return AbstractHeap(MiscFields, static_cast<int64_t>(0)); }

// If the node stays in the code, no older value of these may be used behind it.
using Heaps = Vector<AbstractHeap, 32>;
Heaps heapsObservedBy(Graph&, Node*);

// An object that has been loaded before can be used again, with all that is known of it, if a second load finds the same.
bool mayCompareWithOlderValue(Graph&, Node*);
void insertReload(Graph&, InsertionSet&, unsigned index, NodeOrigin, Node* load, Node* olderValue);

void didAskForWatchpoint(Graph&, JSGlobalObject*, WatchpointSet&, const CodeOrigin*);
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
