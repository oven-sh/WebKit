/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTWalk.h"

namespace JSC { namespace AOT { namespace Typed {

// The walk of a program with threads. An input operation that meets other threads (Sharing::Shared) is walked as if it stood
// between two calls that write what it touches: it finds nothing known of that, leaves nothing known, and the loops around
// it count it as written. Every other operation is left alone.
//
// That does not reach what looks ahead in the input. So the walk also keeps a ledger, and a unit in which a shared access has
// turned out not to stand alone is walked again, more plainly at the place that was at fault.
class SharedAccesses {
public:
    static void beginUnit(Walker&);
    static SharingLedger* ledgerOf(const Walker& walker) { return walker.m_sharing.ledger.get(); }
    static bool walkThroughChain(Walker&, const BodyValue&);
    static void enterLoopHead(Walker&, BlockID inputHead);

    // What didPass() takes to tell an operation that was walked from one that was settled along with another.
    static uint32_t beginStretch(Walker&);
    static void didPass(Walker&, ValueID input, uint32_t stretch);

    // Takes out of an access to a shared list what has been found out about its storage, or gives the constant that stands for it.
    static Reference simplifyAccessToElements(Walker&, Draft&);
    // For a list that the walk has made to keep state in.
    static Reference buildAccessToPrivateList(Walker&, Draft&&);
    // The guards that the look has asked hold until the operation being walked is over.
    static Reference readMethodForLook(Walker&, Draft&&, const Effects&);
    // Outside of loops, for tests that can settle a shared read before which nothing else is loaded or stored. They stand alone, as the read does.
    static bool testAheadOfRead(Walker&, const BodyValue& read, NOESCAPE const ScopedLambda<bool()>& build);
    static void willBuild(Walker&, Draft&, const Effects&);
    static void willBuild(Walker&, TerminatorDraft&, const Effects&);
    static void didBuild(Walker&, const Draft&, const Effects&);

    // Another thread may do a first store while this one is in a loop. Gives the read if it has left the loops behind a test for that store.
    static Reference tryHoistReadOfLateBinding(Walker&, Draft&, const Effects&, TypeID proven);
    // The outermost loop, no further out than the one given, in front of which the draft reads what it would read where it stands.
    static std::optional<uint32_t> limitHoisting(Walker&, const Draft&, TypeID proven, uint32_t loop);
    // In front of a loop whose turns may call another function or none, an access of the callee, or to what it hands back, would be made to
    // an object or on a thread for which the analysis has not followed the call. So from here on, no access leaves such a loop.
    static void willInline(Walker&, const BodyValue& call, FunctionID callee);
    // Likewise for an object that the walk may get back from a holder or a built-in which the analysis has not seen it go to.
    static void noteObjectsHandedOn(Walker&, const BodyValue&);
    // Whether accesses may be built for a call in the loop that is about to be entered.
    static bool mayLookAheadInto(Walker&, const BodyValue& call, FunctionID callee);
    // Of the open loops, from the outermost.
    static uint32_t numberOfLoopsThatChooseCallee(Walker&, const BodyValue& call, FunctionID callee);

    // An object keeps its layout, so outside a burst a shared operation may ask for that in front of its loop, but for no more.
    static bool mayAskOnlyForLayoutHere(Walker&);

    static bool mayTryLoop(Walker&, BlockID inputHead);
    static bool mayBuildLoopSeveralTimes(Walker&, BlockID inputHead);

    // AOTBursts.h. The first stands in for Walker::tryVersionLoop(), which it calls, unless it gives nothing.
    static std::optional<bool> tryVersionLoopAsBurst(Walker&, BlockID inputHead, const LoopPreview&, std::span<const Reference> entering);
    static bool burstPaysByItself(Walker&);
    static void beginFrontOfBurst(Walker&);
    static void walkTypedCopyOfLoop(Walker&, BlockID inputHead, std::span<const Reference> entering);
    static void beginBlock(Walker&, BlockID input);
    // For reads that stand alone, and whose answer counts only where a burst has made them again and got the same.
    static Reference readForGuessOfBurst(Walker&, const ScopedLambda<Reference()>&);
    static void didConfirmGuessOfBurst(Walker&, Reference);
    // For the capacity of another list, which is reserved before any is held.
    static Reference guessAtLengthInFrontOfBurst(Walker&, Reference list, Origin);
    static void holdListForItsLength(Walker&, Reference list);

    // Null if the walk stands. Otherwise the next walker of the unit is given the result.
    static std::shared_ptr<SharingLedger> ledgerForNextWalk(Walker&, WalkMode&);
    static std::shared_ptr<SharingLedger> ledgerForNextWalkBehindSweep(Walker&);
};

// Stands around reads that only ask whether a binding, or a field that is held filled, has had its first store. No thread
// can take that back.
class TestOfFirstStore {
    WTF_MAKE_NONCOPYABLE(TestOfFirstStore);
public:
    explicit TestOfFirstStore(Walker&);
    ~TestOfFirstStore();

private:
    SharingLedger* m_ledger;
};

// Whether the front or a turn of a burst is being built.
bool isInBurst(const Walker&);
// Then no access may call the runtime or append.
bool isInBurstOverLists(const Walker&);
bool burstLoadsElementsInPlace(const Walker&);
// But for such a list, which no other thread has yet.
bool staysUnpublishedInBurst(Walker&, Reference list);

// For what looks ahead in the input, and acts before the operations that it has found are walked.
bool isSharedOperation(const Walker&, ValueID input);
bool isSharedValue(const Walker&, ValueID input);
// By the tests that the operation has built for itself, and not by those of an earlier one. False without threads.
bool wasBuiltForCurrentOperation(Walker&, Reference);
// What a proof check must not ask again, since the access counts as having come before the change that it would find.
bool otherThreadsMayFailRepeatedTest(Walker&, ValueID test);
// Such a read keeps an earlier test of the view's names, of which only `length` still holds: see mayChangeStorageOfSharedViews().
bool readsLengthOfSharedView(Walker&, Reference view);
OptionSet<CellFact> factsFromSharedTestsOfCurrentOperation(Walker&, Reference object);
// The operation looks at nothing of it that another thread changes, so what was once known of it has not been forgotten.
bool isSharedOperandOfUnsharedOperation(Walker&, Reference);
// The IsSlotFilled whose word a read that is built now can take. Anything between the two would keep it from that.
ValueID testOfSlotJustPassed(Walker&, Reference object, PropertyKeyID);
// The operation that is being walked, if what is built for it can be shared.
ValueID currentSharedOperation(Walker&);
// Whether another thread may change the list, collection or iterator under the operation that is being walked.
bool accessesSharedContentsOf(Walker&, Reference);
bool mayBeChangedByAnotherThread(Walker&, const BodyValue& read);
bool readsSharedVariable(Walker&, const BodyValue&);
bool mustReadBindingInEachTurn(const Walker&, VariableID, FieldReference otherwise);
bool callAccessesSharedState(const Walker&, FunctionID callee);
// Whether the function being walked, or one that it calls, may meet other threads at the field.
bool mayMeetThreadsAtSlot(Walker&, std::span<const LayoutID> receivers, PropertyKeyID);
bool sharedAccessGoesByName(Walker&, std::span<const LayoutID> receivers, PropertyKeyID, bool isStore);
// A read that loads the slot once, or a store by the owner. Either tests for itself, and goes by name if that fails.
bool buildAccessToSlotThatGoesByName(Walker&, const BodyValue&, Reference object, TypeID guessed);
bool mayGuessSharedField(Walker&, const BodyValue& read, Reference object);
// By what the visits of the loops around have shown so far.
bool wasAccessedAsSharedList(Walker&, Reference list);
bool loopAccessesSharedState(const Walker&, BlockID inputHead);

// The condition of the branch whose taken edge is the only way into the block being built.
ValueID testThatLeadsToCurrentBlock(Walker&);
// The state has forgotten that at the operation, but nothing has run since the test.
bool wasJustFoundPristine(Walker&, Reference list);
LocationMasks guardsAboveObjectsOf(Walker&, LayoutSetID, PropertyKeyID);

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
