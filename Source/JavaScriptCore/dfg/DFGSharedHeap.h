/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(DFG_JIT)

#include "CodeOrigin.h"
#include "DFGAbstractHeap.h"
#include "DFGEdge.h"
#include "DFGNodeFlags.h"
#include "DFGNodeType.h"
#include "ExitKind.h"
#include "Opcode.h"
#include "Options.h"
#include "PropertyOffset.h"
#include <wtf/BitVector.h>
#include <wtf/HashMap.h>
#include <wtf/HashSet.h>
#include <wtf/Vector.h>

namespace JSC {

class MacroAssembler;
class PutByVariant;
class Structure;

namespace DFG {

class BasicBlock;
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

struct Hold {
    unsigned slot { 0 };
    bool butterflyMayVary { false };
};

struct State {
    // Fixup leaves them in bounds, whatever exits other threads have taken since they were parsed.
    HashSet<Node*> readsThatMayBeRepeated;
    HashSet<Node*> readsOfNewArrays;
    HashMap<Node*, Hold> holdsOfStores;
    HashMap<Node*, unsigned> slotsOfHeldReads;
    // See DFGReadsInFront.h. By the origin of the LoopHint, and with the block that has the reads.
    HashMap<CodeOrigin, SpeculatedType> elementsThatSteerLoops;
    HashMap<BasicBlock*, BasicBlock*> blocksBehindReads;
    // The loads that CSE has replaced by a node, with what their profiles said.
    HashMap<Node*, Vector<std::pair<CodeOrigin, SpeculatedType>>> replacedLoads;
    // For validation: the object and structures of each retest that a point stands for.
    HashMap<Node*, std::pair<Node*, const RegisteredStructureSet*>> watchedRetests;
    // A butterfly that is only kept because of a reload says nothing against the site that finds another.
    ExitKind exitForOtherButterfly { UnstableButterfly };
};

// A check goes by the profile of the load that it was made for, so its exit has to tell that profile even if the load is gone.
void didReplaceLoad(Graph&, Node* load, Node* replacement);
CodeOrigin originOfReplacedLoad(Graph&, Node* check, Node* operand);

// Only the common ones are listed.
constexpr bool concludesNothingFromHeader(NodeType op)
{
    switch (op) {
    case AssertNotEmpty:
    case Branch:
    case Call:
    case Check:
    case CheckIsConstant:
    case Construct:
    case DirectCall:
    case DirectConstruct:
    case DirectTailCallInlinedCaller:
    case ExitOK:
    case FencedStoreBarrier:
    case FilterCallLinkStatus:
    case FilterGetByStatus:
    case FilterPutByStatus:
    case Flush:
    case GetButterfly:
    case GetByOffset:
    case GetClosureVar:
    case GetExecutable:
    case GetLocal:
    case GetScope:
    case InvalidationPoint:
    case JSConstant:
    case Jump:
    case KillStack:
    case MovHint:
    case Phantom:
    case PhantomLocal:
    case PutByOffset:
    case PutClosureVar:
    case PutHint:
    case PutStack:
    case PutStructure:
    case RetestStructure:
    case Return:
    case SetLocal:
    case SkipScope:
    case TailCallInlinedCaller:
    case Upsilon:
    case ZombieHint:
        return true;
    default:
        return false;
    }
}

// A node that is executed finds the heap as it is. So the abstract interpreter concludes nothing about it from what may be stale.
void forgetStructureIfReadAgain(Graph&, Node*, Edge, AbstractValue&);
void forgetValueIfLoaded(Graph&, Node*, AbstractValue&);
bool mayHaveKnownValue(Graph&, Node*);
bool tryFoldLoad(Graph&, InPlaceAbstractState&, InsertionSet&, unsigned index, Node*);
// False for a few common bytecodes that fold nothing.
bool hasPlaceOfPoint(OpcodeID);

// Whoever lets a proof stand for a node's look at an operand's header puts a RetestStructure in its place.
bool needsRetest(Graph&, Node*, Edge);
inline NodeFlags flagsOfTestForElements() { return Options::keepProofsOfElementsWithThreads() ? NodeNeedsNoRetest : 0; }
Node* createRetest(Graph&, NodeOrigin, Node* object, const RegisteredStructureSet&, UseKind);

// What never changes, or only while the other threads are stopped.
inline AbstractHeap fixedMiscFields() { return AbstractHeap(MiscFields, static_cast<int64_t>(0)); }

// If the node stays in the code, no older value of these may be used behind it.
using Heaps = Vector<AbstractHeap, 32>;
Heaps heapsObservedBy(Graph&, Node*);

// An object that has been loaded before can be used again, with all that is known of it, if a second load finds the same.
bool usesReloads(Graph&);
bool mayCompareWithOlderValue(Graph&, Node*);
void insertReload(Graph&, InsertionSet&, unsigned index, NodeOrigin, Node* load, Node* olderValue);

void describeStore(Graph&, StorageAccessData&, const PutByVariant&);

// See $vm.meetBetweenNodes().
bool meetsBefore(Graph&, Node*);
void emitMeeting(MacroAssembler&);

// For takeEveryNthExitOfThreads. The code adds the step to the counter, and exits if that is then at most the limit, which is 0 for no such exit.
extern uint32_t counterOfExits;
constexpr int32_t stepOfExits = 0x61c88647;
uint32_t limitOfExitBefore(Node*);

} // namespace SharedHeap

// Takes the poll out of each innermost loop that calls nothing, into a new loop around it.
bool performStripMining(Graph&);

// The blocks with a CheckTraps, and the first if the prologue polls.
BitVector blocksWithPoll(Graph&);

// Behind the last phase that changes loops. Each cycle polls or counts towards a poll, and no count begins before a first poll.
bool pollsOnEveryPath(Graph&);

// Behind all phases that move or remove accesses. False if the graph has a store that cannot be made safe.
[[nodiscard]] bool tryLowerSharedAccesses(Graph&);

} // namespace DFG

} // namespace JSC

#endif // ENABLE(DFG_JIT)
