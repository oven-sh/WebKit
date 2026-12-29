/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTOwnership.h"

#if ENABLE(AOT)

#include "AOTGenerator.h"
#include "AOTSavedFrame.h"
#include "ButterflyInlines.h"
#include "JSCInlines.h"
#include "LoopHolds.h"
#include "MachineStackMarker.h"
#include "ThreadPlatform.h"
#include "VMGroup.h"
#include <wtf/Scope.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC::AOT::Ownership {

static bool canFenceAllCores()
{
    static const bool hasBarrier = ThreadPlatform::tryPrepareToFenceAllThreads();
    return hasBarrier;
}

static constinit std::atomic<uint64_t> s_numberOfLocksOfStubs;
static constinit std::atomic<uint64_t> s_numberOfCellsTaken;
static constinit std::atomic<uint64_t> s_numberOfFences;

static void countForLog(std::atomic<uint64_t>& number, unsigned added = 1)
{
    if (Options::logJSThreadScheduler()) [[unlikely]]
        number += added;
}

void dumpCounts(PrintStream& out)
{
    out.print(", about ", s_numberOfLocksOfStubs.load(), " locks by stubs, ", s_numberOfCellsTaken.load(), " cells taken from owners, ", s_numberOfFences.load(), " fences of other threads");
}

// While it is set, threads enter sections with no fence, and whoever takes a cell from them pays with a barrier on all cores.
// It fires when those have cost too much. Then they lock, and a cell is taken with no more than a change of its tag.
struct DataWatchpoint {
    static constexpr Seconds credit = 20_ms;
    static constexpr double timePerCost = 400;

    bool isInDebt(MonotonicTime now) const { return now < timeWhenPaid.load(); }
    bool maySetAgain() const { return !isInDebt(MonotonicTime::now() - credit / 2); }
    void charge(MonotonicTime start)
    {
        MonotonicTime now = MonotonicTime::now();
        timeWhenPaid = std::min(std::max(timeWhenPaid.load(), now - credit) + (now - start) * timePerCost, now + 50_ms);
    }

    // These two are called under the lock. The fences that are paid for this way take a sixteenth of one thread's time at most, over all owners.
    void didFire(MonotonicTime startOfFence, unsigned numberOfCarriers)
    {
        constexpr unsigned fencesOfFiring = hasWeakMemoryOrder ? 2 : 1;
        Seconds price = (MonotonicTime::now() - startOfFence) * fencesOfFiring * 16 * numberOfCarriers;
        timeEarned = std::max(std::min(timeEarned + (startOfFence - timeWhenSet), price * 8) - price, 0_s);
        reviewsSinceTake = 0;
    }
    void setAgain()
    {
        timeWhenSet = MonotonicTime::now();
        isQuiet = false;
        hasFired = false;
    }

    Lock lock;
    std::atomic<bool> hasFired { false };
    // And no section that began before that is left.
    std::atomic<bool> isQuiet { false };
    std::atomic<MonotonicTime> timeWhenPaid { };

    MonotonicTime timeWhenSet;
    // By staying set, less the price of each firing.
    Seconds timeEarned;
    std::atomic<unsigned> reviewsSinceTake { 0 };
};

struct alignas(128) Carrier {
    OwnershipWords* words { nullptr };
    // Null with the JIT.
    Instance* instance { nullptr };
    std::atomic<VM*> vm { nullptr };
    std::atomic<LoopHolds*> loopHolds { nullptr };
    std::atomic<bool> isMarking { false };
    std::atomic<bool> handsOverPromises { false };
    DataWatchpoint ownersAreAlone;
    // With the JIT. See reviewBirths().
    std::atomic<bool> birthsAreUntagged { false };
    MonotonicTime endOfUntaggedBirths;
    Seconds lengthOfUntaggedBirths;
};

static constinit Lock s_lock;
static constinit std::array<Carrier, LastOwner + 1> s_carriers { };
static constinit std::atomic<unsigned> s_numberOfCarriers { 0 };
alignas(128) static constinit DataWatchpoint s_openCellsStayOpen { };
static constinit OwnershipWords s_wordsOfNoThread = [] {
    OwnershipWords words { };
    words.tag = NoTag;
    return words;
}();
constinit thread_local OwnershipWords* s_wordsOfThread = &s_wordsOfNoThread;
constinit thread_local bool s_lockerLetsOthersAppend;

void forgetWordsOfThread()
{
    s_wordsOfThread = &s_wordsOfNoThread;
}

bool wordsOfThreadAreOfCurrentVM()
{
    return s_wordsOfThread->tag == NoTag || s_carriers[s_wordsOfThread->tag].vm == VMGroup::currentVM();
}

static uint64_t bitsOfBirthFor(uint32_t tag)
{
    return static_cast<uint64_t>(tag ^ static_cast<uint8_t>(CellState::DefinitelyWhite)) << 56;
}

// Machine code loads a header before the word that it compares it with, and the cell may have been taken in between. So a word begins
// to match only by the hand of its own thread, or while that is stopped.
enum class MayBeginToMatch : bool { No, Yes };

static void updateWords(Carrier& carrier, MayBeginToMatch mayBeginToMatch = MayBeginToMatch::Yes)
{
    OwnershipWords& words = *carrier.words;
    auto expect = [&](uint32_t& word, const DataWatchpoint& watchpoint, uint32_t tag, IndexingType shape = NoIndexingShape) {
        bool isSet = !carrier.isMarking && !watchpoint.hasFired && words.tag != NoTag;
        if (!isSet || mayBeginToMatch == MayBeginToMatch::Yes)
            WTF::atomicStore<MemoryOrder::Relaxed>(&word, (isSet ? tag : NoTag) << tagShift | shape);
    };
    expect(words.owned, carrier.ownersAreAlone, words.tag);
    expect(words.ownedInt32, carrier.ownersAreAlone, words.tag, Int32Shape);
    expect(words.ownedDouble, carrier.ownersAreAlone, words.tag, DoubleShape);
    expect(words.ownedContiguous, carrier.ownersAreAlone, words.tag, ContiguousShape);
    expect(words.sharedRead, s_openCellsStayOpen, SharedRead);
    expect(words.sharedWrite, s_openCellsStayOpen, SharedWrite);
    if (!carrier.instance && words.tag != NoTag)
        WTF::atomicStore<MemoryOrder::Relaxed>(&words.bitsOfBirth, carrier.ownersAreAlone.hasFired || carrier.birthsAreUntagged ? 0 : bitsOfBirthFor(words.tag));
}

static void clearWordsThatHaveFired(std::span<Carrier> carriers)
{
    Locker locker { s_lock };
    for (Carrier& carrier : carriers) {
        if (carrier.words)
            updateWords(carrier, MayBeginToMatch::No);
    }
}

static uintptr_t sectionOf(OwnershipWords& words)
{
    return std::bit_cast<uintptr_t>(WTF::atomicLoad<MemoryOrder::Acquire>(&words.section));
}

// If the second word is from a later section than the first, the earlier section has ended.
static bool sectionNames(OwnershipWords& words, JSCell* cell)
{
    uintptr_t section = sectionOf(words);
    if ((section & ~sectionHasSecondCell) == std::bit_cast<uintptr_t>(cell))
        return true;
    return section & sectionHasSecondCell && WTF::atomicLoad<MemoryOrder::Acquire>(&words.secondCellOfSection) == cell;
}

static std::span<Carrier> fromFirstThatMatches(std::span<Carrier> carriers, NOESCAPE const Invocable<bool(OwnershipWords&)> auto& matches)
{
    Locker locker { s_lock };
    auto first = std::ranges::find_if(carriers, [&](Carrier& carrier) { return carrier.words && matches(*carrier.words); });
    return carriers.subspan(first - carriers.begin());
}

static void fenceThreadsOf(std::span<Carrier> carriers)
{
    countForLog(s_numberOfFences);
    if (!ThreadPlatform::fencesThreadsOneByOne) {
        ThreadPlatform::fenceAllThreads();
        return;
    }
    Locker locker { s_lock };
    for (Carrier& carrier : carriers) {
        if (!carrier.words)
            continue;
        // A native thread takes this lock before it first enters the VM, and before it ends.
        MachineThreads& threads = carrier.vm.load()->heap.machineThreads();
        Locker threadsLocker { threads.getLock() };
        for (auto& thread : threads.threads(threadsLocker))
            RELEASE_ASSERT(ThreadPlatform::tryFenceThread(thread));
    }
}

// What a fence costs depends on the system and on the number of threads.
static constinit std::atomic<MonotonicTime> s_timeWhenFenceForLoopsIsPaid { };

bool mayLoopWithoutFences()
{
    return canFenceAllCores() && (!ThreadPlatform::fencesThreadsOneByOne || s_wordsOfThread->tag != NoTag) && MonotonicTime::now() >= s_timeWhenFenceForLoopsIsPaid.load();
}

void fenceAllCoresForLoops()
{
    MonotonicTime start = MonotonicTime::now();
    fenceThreadsOf(s_carriers);
    MonotonicTime end = MonotonicTime::now();
    s_timeWhenFenceForLoopsIsPaid = end + (end - start) * 20;
}

// A section ends with a plain store, which on ARM64 can be seen before its other accesses have been made. Under the watchpoint's lock.
static void fenceBehindSections(DataWatchpoint& watchpoint, std::span<Carrier> carriers)
{
    if (!hasWeakMemoryOrder || watchpoint.isQuiet)
        return;
    MonotonicTime start = MonotonicTime::now();
    fenceThreadsOf(carriers);
    watchpoint.charge(start);
    watchpoint.reviewsSinceTake = 0;
}

// The cell's tag has been changed, with a fence. A section waits for nothing, so this is in no cycle of waiters.
static void waitUntilSeen(DataWatchpoint& watchpoint, std::span<Carrier> carriers, JSCell* cell)
{
    if (watchpoint.isQuiet)
        return;
    RELEASE_ASSERT(!s_wordsOfThread->section);
    {
        Locker locker { watchpoint.lock };
        if (!watchpoint.hasFired) {
            MonotonicTime start = MonotonicTime::now();
            if (watchpoint.isInDebt(start)) {
                watchpoint.hasFired = true;
                clearWordsThatHaveFired(carriers);
            }
            fenceThreadsOf(carriers);
            watchpoint.charge(start);
            if (watchpoint.hasFired)
                watchpoint.didFire(start, s_numberOfCarriers);
        }
        if (watchpoint.hasFired && fromFirstThatMatches(carriers, [](OwnershipWords& words) { return !!sectionOf(words); }).empty()) {
            fenceBehindSections(watchpoint, carriers);
            watchpoint.isQuiet = true;
            return;
        }
    }
    // A section that names the cell after the fence fails its test, so each carrier has to be seen without the cell only once.
    std::span<Carrier> remaining = carriers;
    for (unsigned round = 0;; ++round) {
        remaining = fromFirstThatMatches(remaining, [&](OwnershipWords& words) { return sectionNames(words, cell); });
        if (remaining.empty())
            break;
        if (round < 100)
            spinLoopPause(4);
        else
            Thread::yield();
    }
    if (hasWeakMemoryOrder) {
        Locker locker { watchpoint.lock };
        fenceBehindSections(watchpoint, carriers);
    }
}

static void setAgainIfPaid(DataWatchpoint& watchpoint)
{
    if (!watchpoint.hasFired || !watchpoint.maySetAgain())
        return;
    Locker locker { watchpoint.lock };
    watchpoint.setAgain();
}

static void catchUpWithWatchpoints(OwnershipWords& words)
{
    if (words.tag == NoTag)
        return;
    Carrier& carrier = s_carriers[words.tag];
    auto isBehind = [](uint32_t& word, const DataWatchpoint& watchpoint) {
        return WTF::atomicLoad<MemoryOrder::Relaxed>(&word) >> tagShift == NoTag && !watchpoint.hasFired;
    };
    if (carrier.isMarking || (!isBehind(words.owned, carrier.ownersAreAlone) && !isBehind(words.sharedWrite, s_openCellsStayOpen)))
        return;
    Locker locker { s_lock };
    updateWords(carrier);
}

static bool tryChangeTag(JSCell* cell, int from, int to)
{
    return cell->atomicCompareExchangeCellStateStrong(static_cast<CellState>(from), static_cast<CellState>(to)) == static_cast<CellState>(from);
}

// A thread that hands its promises to others would otherwise keep its watchpoint fired, and so lock all of its cells.
// It may go on using the headers with the tag for any time.
static void stopTaggingPromisesIfOneIsTaken(Carrier& owner, JSCell* cell)
{
    if (owner.handsOverPromises || (cell->type() != JSPromiseType && !cell->inherits<SavedFrame>()))
        return;
    Locker locker { s_lock };
    if (!owner.words || owner.handsOverPromises.exchange(true))
        return;
    WTF::atomicStore<MemoryOrder::Relaxed>(&owner.words->handsOverPromises, 1u);
    Instance* instance = owner.instance;
    if (!instance)
        return;
    for (uint64_t* header : { &instance->allocation.inlineAllocations[static_cast<unsigned>(InlineAllocation::Promise)].header, &instance->coroutines.savedFrameHeader })
        WTF::atomicStore<MemoryOrder::Relaxed>(std::bit_cast<uint8_t*>(header) + JSCell::cellStateOffset(), static_cast<uint8_t>(CellState::DefinitelyWhite));
}

uint32_t takeFromOtherOwner(JSCell* cell)
{
    ASSERT(wordsOfThreadAreOfCurrentVM());
    for (unsigned round = 0;; ++round) {
        uint32_t header = headerOf(ThreadLocks::wordOf(cell)).load();
        int tag = tagIn(header);
        if (tag < BeingTaken)
            return header;
        if (tag == BeingTaken) {
            if (round < 200)
                spinLoopPause(8);
            else
                Thread::yield();
            continue;
        }
        Carrier& owner = s_carriers[tag];
        if (VM* vm = VMGroup::currentVM(); vm && owner.vm == vm) {
            s_wordsOfThread = owner.words;
            return header;
        }
        if (!tryChangeTag(cell, tag, BeingTaken))
            continue;
        countForLog(s_numberOfCellsTaken);
        if (owner.ownersAreAlone.reviewsSinceTake)
            owner.ownersAreAlone.reviewsSinceTake = 0;
        if (!owner.isMarking)
            waitUntilSeen(owner.ownersAreAlone, singleElementSpan(owner), cell);
        owner.loopHolds.load()->keepHoldWithoutTag(cell);
        tryChangeTag(cell, BeingTaken, Unowned);
        if (owner.ownersAreAlone.hasFired)
            stopTaggingPromisesIfOneIsTaken(owner, cell);
    }
}

static uint64_t* vectorOf(Butterfly* butterfly)
{
    return std::bit_cast<uint64_t*>(butterfly);
}

void close(JSCell* cell)
{
    int tag = tagOf(cell);
    // A waiter that has been handed the lock has taken no tag off.
    if (tag >= BeingTaken)
        takeFromOtherOwner(cell);
    if (tag < SharedRead || tag > SharedWrite || !tryChangeTag(cell, tag, Closed))
        return;
    if (!cell->heap()->mutatorShouldBeFenced())
        waitUntilSeen(s_openCellsStayOpen, s_carriers, cell);
    if (isWrittenByAll(tag) && ThreadLocks::wordOf(cell).load() & ThreadLocks::sharedBit)
        LoopHolds::tellHoldersThatListMayHaveGrown(cell);
}

void tryCloseForLoop(JSCell* cell)
{
    ThreadLocks::Word& word = ThreadLocks::wordOf(cell);
    if (ThreadLocks::tryLock(word, ThreadLocks::Kind::Cell))
        ThreadLocks::unlock(word);
}

static bool mayBeWrittenByAll(JSCell* cell)
{
    constexpr unsigned shortestWorthClosing = 64;
    IndexingType mode = cell->indexingMode();
    return cell->type() == ArrayType && (mode == ArrayWithInt32 || mode == ArrayWithDouble || mode == ArrayWithContiguous) && !cell->perCellBit()
        && asObject(cell)->butterflyWithoutLock()->vectorLength() >= shortestWorthClosing;
}

// A tagged cell needs no write barrier, so an old one is visited by the next collection.
static bool paysToRemember(OwnershipWords& words, JSCell* cell)
{
    constexpr unsigned elementsPaidForBySample = 512;
    if (!hasContiguous(cell->indexingType()) && !hasAnyArrayStorage(cell->indexingType()))
        return true;
    // Another thread may have just given the object its first elements.
    if constexpr (hasWeakMemoryOrder)
        WTF::loadLoadFence();
    return words.random % (asObject(cell)->butterflyWithoutLock()->vectorLength() + 1) < elementsPaidForBySample;
}

static bool tryTag(Instance& instance, JSCell* cell, Use use)
{
    OwnershipWords& words = instance.ownership;
    int tag = tagOf(cell);
    // A loop has left the bit, which keeps the owner out of its sections.
    if (tag == static_cast<int>(words.tag) && cell->type() == ArrayType && ThreadLocks::wordOf(cell).load() & ThreadLocks::sharedBit
        && !instance.mutatorShouldBeFenced && !s_carriers[tag].ownersAreAlone.hasFired && !words.loopHolds->hasPreemptedLoop()) {
        CellLocker takesBitBack { cell };
        return true;
    }
    if (tag < 0 || tag > Closed || instance.mutatorShouldBeFenced || words.tag == NoTag || !(mayHaveOwner(cell->type()) || cell->inherits<Generator>()))
        return false;
    int wanted = words.tag;
    if (tag >= Unowned || &cell->owningVM() != instance.vm) {
        if (use == Use::Write || (use == Use::StoreElement && !mayBeWrittenByAll(cell))) {
            if (tag && tag < Unowned)
                tryChangeTag(cell, tag, Unowned);
            return false;
        }
        if (s_openCellsStayOpen.hasFired || (tag == Closed && !s_openCellsStayOpen.maySetAgain()))
            return false;
        wanted = onlyReads(use) ? SharedRead : SharedWrite;
    } else if (s_carriers[words.tag].ownersAreAlone.hasFired)
        return false;
    if (!tag && !paysToRemember(words, cell))
        return false;

    // The lock of a second thread that is here for the same cell would take the tag off again, at the price of a fence on all cores.
    static std::array<std::atomic<bool>, 64> isBeingOpened;
    std::atomic<bool>* claim = wanted == static_cast<int>(words.tag) ? nullptr : &isBeingOpened[PtrHash<JSCell*>::hash(cell) % isBeingOpened.size()];
    if (claim && claim->exchange(true, std::memory_order_acquire))
        return false;
    auto endClaim = makeScopeExit([&] {
        if (claim)
            claim->store(false, std::memory_order_release);
    });
    if (tagOf(cell) != tag)
        return false;

    CellLocker locker { cell };
    if (tagOf(cell) != tag || (wanted == SharedWrite && !mayBeWrittenByAll(cell)))
        return false;
    instance.vm->writeBarrier(cell);
    return tryChangeTag(cell, tag ? tag : static_cast<int>(CellState::PossiblyGrey), wanted);
}

void review(Instance* instance)
{
    OwnershipWords& words = instance->ownership;
    const uintptr_t cellAndUse = words.cellAndUseToReview;
    JSCell* cell = std::bit_cast<JSCell*>(cellAndUse & ~static_cast<uintptr_t>(7));
    Use use = static_cast<Use>(cellAndUse & 7);
    ASSERT(wordsOfThreadAreOfCurrentVM());
    s_wordsOfThread = &words;
    if (words.locksUntilReview < 0 && words.tag != NoTag) {
        setAgainIfPaid(s_carriers[words.tag].ownersAreAlone);
        setAgainIfPaid(s_openCellsStayOpen);
    }
    catchUpWithWatchpoints(words);
    if (words.locksUntilReview < 0) {
        words.random = words.random * 1664525 + 1013904223;
        words.locksUntilReview = 1 + (words.random >> (tryTag(*instance, cell, use) ? 26 : 23));
        countForLog(s_numberOfLocksOfStubs, words.locksUntilReview);
        return;
    }
    int tag = tagIn(takeFromOtherOwner(cell));
    if (isWrittenByAll(tag) && (use == Use::ReadElement || use == Use::StoreElement) && tagIn(WTF::atomicLoad<MemoryOrder::Relaxed>(&words.sharedWrite)) == SharedWrite)
        return;
    s_wordsOfThread = &words;
    // Of another realm of this thread.
    if (tag >= FirstOwner && tag != static_cast<int>(words.tag))
        tryChangeTag(cell, tag, Unowned);
    else if (tag >= (onlyReads(use) ? SharedWrite : SharedRead) && tag <= SharedWrite)
        CellLocker closes { cell };
}

static bool tryEnterSectionOfAll(OwnershipWords& words, JSArray* array)
{
    beginSection(words, array);
    if (WTF::atomicLoad<MemoryOrder::Acquire>(&words.sharedWrite) >> tagShift == SharedWrite && isWrittenByAll(tagOf(array)))
        return true;
    endSection(words);
    return false;
}

static uint64_t holeOf(JSArray* array)
{
    return hasDouble(array->indexingType()) ? std::bit_cast<uint64_t>(PNaN) : 0;
}

uint32_t tryAppendWithoutLock(Instance& instance, JSArray* array, JSValue value)
{
    OwnershipWords& words = instance.ownership;
    if (ThreadLocks::holdsAny())
        return 0;
    if (ThreadLocks::wordOf(array).load() & ThreadLocks::sharedBit) {
        setAgainIfPaid(s_openCellsStayOpen);
        catchUpWithWatchpoints(words);
        words.random = words.random * 1664525 + 1013904223;
        tryTag(instance, array, Use::StoreElement);
    }
    while (tryEnterSectionOfAll(words, array)) {
        uint64_t hole = holeOf(array);
        if (hole ? !value.isNumber() || std::isnan(value.asNumber()) : hasInt32(array->indexingType()) && !value.isInt32()) {
            endSection(words);
            break;
        }
        Butterfly* butterfly = array->butterflyWithoutLock();
        auto* lengthWord = std::bit_cast<uint32_t*>(std::bit_cast<uintptr_t>(butterfly) + Butterfly::offsetOfPublicLength());
        uint32_t length = WTF::atomicLoad<MemoryOrder::Acquire>(lengthWord);
        if (length == butterfly->vectorLength()) {
            endSection(words);
            break;
        }
        uint64_t bits = hole ? std::bit_cast<uint64_t>(value.asNumber()) : JSValue::encode(value);
        bool hasPlace = WTF::atomicCompareExchangeStrong(vectorOf(butterfly) + length, hole, bits) == hole;
        WTF::atomicCompareExchangeStrong(lengthWord, length, length + 1);
        endSection(words);
        if (hasPlace)
            return length + 1;
    }
    return 0;
}

static void enroll(OwnershipWords& words, VM* vm, Instance* instance)
{
    words.vm = vm;
    words.tag = NoTag;
    words.processorHasLSE = isARM64_LSE();
    words.loopHolds = &LoopHolds::take();
    static_assert(sizeof(Carrier) == 1 << OwnershipWords::shiftOfQuietOwners);
    words.quietOwners = &s_carriers[0].ownersAreAlone.isQuiet;
    Carrier withoutTag;
    withoutTag.words = &words;
    updateWords(withoutTag);
    if (!canFenceAllCores())
        return;

    Locker locker { s_lock };
    for (uint32_t tag = FirstOwner; tag <= LastOwner; ++tag) {
        Carrier& carrier = s_carriers[tag];
        if (carrier.words)
            continue;
        words.tag = tag;
        carrier.handsOverPromises = false;
        words.bitsOfBirth = bitsOfBirthFor(tag);
        carrier.words = &words;
        carrier.instance = instance;
        carrier.vm = vm;
        carrier.loopHolds = words.loopHolds;
        carrier.isMarking = true;
        ++s_numberOfCarriers;
        return;
    }
}

static void withdraw(OwnershipWords& words)
{
    forgetWordsOfThread();
    if (LoopHolds* holds = std::exchange(words.loopHolds, nullptr))
        holds->giveBack();
    if (words.tag == NoTag || !words.tag)
        return;
    Locker locker { s_lock };
    s_carriers[words.tag].vm = nullptr;
    s_carriers[words.tag].words = nullptr;
    s_carriers[words.tag].instance = nullptr;
    --s_numberOfCarriers;
}

static void setIsMarking(OwnershipWords& words, bool isMarking)
{
    if (words.tag == NoTag || !words.tag)
        return;
    RELEASE_ASSERT(!words.section);
    Locker locker { s_lock };
    Carrier& carrier = s_carriers[words.tag];
    carrier.isMarking = isMarking;
    updateWords(carrier);
}

void didCreateInstance(Instance& instance)
{
    enroll(instance.ownership, instance.vm, &instance);
}

void willDestroyInstance(Instance& instance)
{
    withdraw(instance.ownership);
}

void setIsMarking(Instance& instance, bool isMarking)
{
    setIsMarking(instance.ownership, isMarking);
}

void didCreateVM(VM& vm)
{
    enroll(vm.ownership(), &vm, nullptr);
    didChangeBarrier(vm);
}

void willDestroyVM(VM& vm)
{
    withdraw(vm.ownership());
    vm.ownership().tag = NoTag;
}

void didChangeBarrier(VM& vm)
{
    setIsMarking(vm.ownership(), vm.heap.mutatorShouldBeFenced());
}

void useWordsOf(VM& vm)
{
    if (OwnershipWords& words = vm.ownership(); words.tag && words.tag != NoTag)
        s_wordsOfThread = &words;
}

// Otherwise a thread whose results are taken in batches would lock all the time.
static void setAgainBetweenBatches(DataWatchpoint& watchpoint)
{
    constexpr unsigned reviewsThatEndBatch = 4;
    if (++watchpoint.reviewsSinceTake != reviewsThatEndBatch)
        return;
    Locker locker { watchpoint.lock };
    if (watchpoint.hasFired && watchpoint.reviewsSinceTake >= reviewsThatEndBatch && watchpoint.timeEarned > 0_s)
        watchpoint.setAgain();
}

// A thread whose watchpoint fires again as soon as it is set hands new cells over all the time. For a while those get no tag, so that its others can keep theirs.
static void reviewBirths(Carrier& carrier, bool wasJustSet)
{
    if (!wasJustSet && !carrier.birthsAreUntagged)
        return;
    const MonotonicTime now = MonotonicTime::now();
    if (wasJustSet) {
        carrier.lengthOfUntaggedBirths = now - carrier.endOfUntaggedBirths < 100_ms ? std::clamp(carrier.lengthOfUntaggedBirths * 2, 60_ms, 500_ms) : 0_s;
        carrier.endOfUntaggedBirths = now + carrier.lengthOfUntaggedBirths;
    }
    if (bool areUntagged = now < carrier.endOfUntaggedBirths; carrier.birthsAreUntagged.exchange(areUntagged) != areUntagged) {
        Locker locker { s_lock };
        updateWords(carrier);
    }
}

static bool tryTagForJIT(VM& vm, JSCell* cell, bool isShared)
{
    OwnershipWords& words = vm.ownership();
    if (words.tag == NoTag)
        return false;
    DataWatchpoint& ownersAreAlone = s_carriers[words.tag].ownersAreAlone;
    const bool hadFired = ownersAreAlone.hasFired;
    setAgainIfPaid(ownersAreAlone);
    reviewBirths(s_carriers[words.tag], hadFired && !ownersAreAlone.hasFired);
    setAgainIfPaid(s_openCellsStayOpen);
    catchUpWithWatchpoints(words);

    int tag = tagOf(cell);
    bool hasOtherUsers = ThreadLocks::wordOf(cell).load() & lockBits;
    if (vm.heap.mutatorShouldBeFenced() || (tag > Closed && tag != static_cast<int>(words.tag)) || (hasOtherUsers && !isShared))
        return false;
    bool isOwn = tag < Unowned && &cell->owningVM() == &vm && !hasOtherUsers;
    bool opens = isShared && !isOwn && (tag < Closed || hasOtherUsers);
    // If another thread may want the tag off again, that must not be what fires the watchpoint.
    DataWatchpoint& watchpoint = opens ? s_openCellsStayOpen : ownersAreAlone;
    if (watchpoint.hasFired || (!isOwn && !watchpoint.maySetAgain()))
        return false;

    if (!tag) {
        SharedCellLocker locker { cell };
        if (!paysToRemember(words, cell))
            return false;
    }
    CellLocker locker { cell };
    vm.writeBarrier(cell);
    tag = tagOf(cell);
    return tag != BeingTaken && tryChangeTag(cell, tag, opens ? static_cast<uint32_t>(SharedRead) : words.tag);
}

void adoptForLoop(VM& vm, JSCell* array)
{
    OwnershipWords& words = vm.ownership();
    auto& word = headerOf(ThreadLocks::wordOf(array));
    uint32_t header = word.load();
    uint32_t owned = WTF::atomicLoad<MemoryOrder::Relaxed>(&words.owned);
    int tag = tagIn(header);
    if (header & lockBits || (header & tagMask) == owned)
        return;
    if (tag > 0 && tag < Unowned && owned >> tagShift != NoTag && &array->owningVM() == &vm && word.compare_exchange_strong(header, (header & ~tagMask) | owned))
        return;
    LoopHolds::releaseVectors(vm);
    tryTagForJIT(vm, array, false);
}

bool tryOpenForAtomics(VM& vm, JSCell* cell)
{
    OwnershipWords& words = vm.ownership();
    words.random = words.random * 1664525 + 1013904223;
    if (words.tag == NoTag || words.random >> 28)
        return false;
    setAgainIfPaid(s_openCellsStayOpen);
    catchUpWithWatchpoints(words);
    if (vm.heap.mutatorShouldBeFenced() || s_openCellsStayOpen.hasFired || !s_openCellsStayOpen.maySetAgain() || tagOf(cell) == SharedWrite)
        return false;

    CellLocker locker { cell };
    // A loop could hold its elements.
    if (hasIndexedProperties(cell->indexingType()))
        return false;
    vm.writeBarrier(cell);
    int tag = tagOf(cell);
    return tag != BeingTaken && tryChangeTag(cell, tag, SharedWrite);
}

void reviewWrite(VM& vm, JSCell* cell, bool isShared)
{
    OwnershipWords& words = vm.ownership();
    if (words.tag != NoTag && s_carriers[words.tag].ownersAreAlone.hasFired && !vm.heap.mutatorShouldBeFenced()) {
        if (int tag = tagOf(cell); tag == static_cast<int>(words.tag) || (tag < Unowned && &cell->owningVM() == &vm))
            setAgainBetweenBatches(s_carriers[words.tag].ownersAreAlone);
    }
    words.random = words.random * 1664525 + 1013904223;
    words.locksUntilReview = 1 + (words.random >> (tryTagForJIT(vm, cell, isShared) ? 26 : 23));
    countForLog(s_numberOfLocksOfStubs, words.locksUntilReview);
}

} // namespace JSC::AOT::Ownership

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

#endif // ENABLE(AOT)
