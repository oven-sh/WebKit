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
#include "ThreadPlatform.h"
#include "VMGroup.h"
#include <wtf/Scope.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC::AOT::Ownership {

bool canFenceAllCores()
{
    static const bool hasBarrier = isOn() && ThreadPlatform::tryPrepareToFenceAllThreads();
    return hasBarrier;
}

void fenceAllCoresForLoops() { RELEASE_ASSERT(ThreadPlatform::tryFenceAllThreads()); }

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

    Lock lock;
    std::atomic<bool> hasFired { false };
    // And no section that began before that is left.
    std::atomic<bool> isQuiet { false };
    std::atomic<MonotonicTime> timeWhenPaid { };
};

struct alignas(128) Carrier {
    Instance* instance { nullptr };
    std::atomic<VM*> vm { nullptr };
    std::atomic<LoopHolds*> loopHolds { nullptr };
    std::atomic<bool> isMarking { false };
    std::atomic<bool> handsOverPromises { false };
    DataWatchpoint ownersAreAlone;
};

static constinit Lock s_lock;
static constinit std::array<Carrier, LastOwner + 1> s_carriers { };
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

// Machine code loads a header before the word that it compares it with, and the cell may have been taken in between. So a word begins
// to match only by the hand of its own thread, or while that is stopped.
enum class MayBeginToMatch : bool { No, Yes };

static void updateWords(Carrier& carrier, MayBeginToMatch mayBeginToMatch = MayBeginToMatch::Yes)
{
    OwnershipWords& words = carrier.instance->ownership;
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
}

static void clearWordsThatHaveFired(std::span<Carrier> carriers)
{
    Locker locker { s_lock };
    for (Carrier& carrier : carriers) {
        if (carrier.instance)
            updateWords(carrier, MayBeginToMatch::No);
    }
}

static bool anySection(std::span<Carrier> carriers, NOESCAPE const Invocable<bool(uintptr_t)> auto& matches)
{
    Locker locker { s_lock };
    return std::ranges::any_of(carriers, [&](Carrier& carrier) {
        return carrier.instance && matches(std::bit_cast<uintptr_t>(WTF::atomicLoad<MemoryOrder::Acquire>(&carrier.instance->ownership.section)));
    });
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
            RELEASE_ASSERT(ThreadPlatform::tryFenceAllThreads());
            watchpoint.charge(start);
        }
        if (watchpoint.hasFired && !anySection(carriers, [](uintptr_t section) { return !!section; })) {
            watchpoint.isQuiet = true;
            return;
        }
    }
    auto mayUseCell = [&](uintptr_t section) { return section == std::bit_cast<uintptr_t>(cell) || section & sectionUsesOtherCells; };
    for (unsigned round = 0; anySection(carriers, mayUseCell); ++round) {
        if (round < 100)
            spinLoopPause(4);
        else
            Thread::yield();
    }
}

static void setAgainIfPaid(DataWatchpoint& watchpoint)
{
    if (!watchpoint.hasFired || !watchpoint.maySetAgain())
        return;
    Locker locker { watchpoint.lock };
    watchpoint.isQuiet = false;
    watchpoint.hasFired = false;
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
    Instance* instance = owner.instance;
    if (!instance || owner.handsOverPromises.exchange(true))
        return;
    WTF::atomicStore<MemoryOrder::Relaxed>(&instance->ownership.handsOverPromises, 1u);
    for (uint64_t* header : { &instance->allocation.inlineAllocations[static_cast<unsigned>(InlineAllocation::Promise)].header, &instance->coroutines.savedFrameHeader })
        WTF::atomicStore<MemoryOrder::Relaxed>(std::bit_cast<uint8_t*>(header) + JSCell::cellStateOffset(), static_cast<uint8_t>(CellState::DefinitelyWhite));
}

uint32_t takeFromOtherOwner(JSCell* cell)
{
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
            s_wordsOfThread = &owner.instance->ownership;
            return header;
        }
        if (!tryChangeTag(cell, tag, BeingTaken))
            continue;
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
    return words.random % (asObject(cell)->butterflyWithoutLock()->vectorLength() + 1) < elementsPaidForBySample;
}

static bool tryTag(Instance& instance, JSCell* cell, Use use)
{
    OwnershipWords& words = instance.ownership;
    int tag = tagOf(cell);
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

// A stub calls this, with no lock and outside of any section, if the tag keeps it from locking, and for a sample of its other locks.
extern "C" void SYSV_ABI aotReviewOwnership(Instance*, uintptr_t cellAndUse) REFERENCED_FROM_ASM WTF_INTERNAL;
extern "C" void SYSV_ABI aotReviewOwnership(Instance* instance, uintptr_t cellAndUse)
{
    OwnershipWords& words = instance->ownership;
    JSCell* cell = std::bit_cast<JSCell*>(cellAndUse & ~static_cast<uintptr_t>(7));
    Use use = static_cast<Use>(cellAndUse & 7);
    s_wordsOfThread = &words;
    if (words.locksUntilReview < 0 && words.tag != NoTag) {
        setAgainIfPaid(s_carriers[words.tag].ownersAreAlone);
        setAgainIfPaid(s_openCellsStayOpen);
    }
    catchUpWithWatchpoints(words);
    if (words.locksUntilReview < 0) {
        words.random = words.random * 1664525 + 1013904223;
        words.locksUntilReview = 1 + (words.random >> (tryTag(*instance, cell, use) ? 26 : 23));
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

#if AOT_HAS_OWNERS
extern "C" void aotReviewOwnershipKeepingRegisters();
__asm__(
    ".text\n"
    ".p2align 4\n"
    "aotReviewOwnershipKeepingRegisters:\n"
    "push %rbp\n"
    "mov %rsp, %rbp\n"
    ".irp r, rax, rcx, rdx, rsi, rdi, r8, r9, r10, r11\n" "push %\\r\n" ".endr\n"
    "sub $256, %rsp\n"
    "and $-16, %rsp\n"
    ".irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15\n" "movaps %xmm\\n, 16 * \\n(%rsp)\n" ".endr\n"
    "mov %r13, %rdi\n"
    "mov 16(%rbp), %rsi\n"
    "call aotReviewOwnership\n"
    ".irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15\n" "movaps 16 * \\n(%rsp), %xmm\\n\n" ".endr\n"
    "lea -72(%rbp), %rsp\n"
    ".irp r, r11, r10, r9, r8, rdi, rsi, rdx, rcx, rax\n" "pop %\\r\n" ".endr\n"
    "pop %rbp\n"
    "ret\n"
);
static_assert(GPRInfo::jitDataRegister == X86Registers::r13);
#else
static void aotReviewOwnershipKeepingRegisters() { }
#endif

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

void didCreateInstance(Instance& instance)
{
    OwnershipWords& words = instance.ownership;
    words.tag = NoTag;
    words.review = aotReviewOwnershipKeepingRegisters;
    words.loopHolds = &LoopHolds::take();
    Carrier withoutTag;
    withoutTag.instance = &instance;
    updateWords(withoutTag);
    if (!canFenceAllCores())
        return;

    Locker locker { s_lock };
    for (uint32_t tag = FirstOwner; tag <= LastOwner; ++tag) {
        Carrier& carrier = s_carriers[tag];
        if (carrier.instance)
            continue;
        words.tag = tag;
        carrier.handsOverPromises = false;
        words.bitsOfBirth = static_cast<uint64_t>(tag ^ static_cast<uint8_t>(CellState::DefinitelyWhite)) << 56;
        carrier.instance = &instance;
        carrier.vm = instance.vm;
        carrier.loopHolds = words.loopHolds;
        carrier.isMarking = true;
        return;
    }
}

void willDestroyInstance(Instance& instance)
{
    forgetWordsOfThread();
    if (LoopHolds* holds = std::exchange(instance.ownership.loopHolds, nullptr))
        holds->giveBack();
    if (instance.ownership.tag == NoTag || !instance.ownership.review)
        return;
    Locker locker { s_lock };
    s_carriers[instance.ownership.tag].vm = nullptr;
    s_carriers[instance.ownership.tag].instance = nullptr;
}

void setIsMarking(Instance& instance, bool isMarking)
{
    if (instance.ownership.tag == NoTag || !instance.ownership.review)
        return;
    RELEASE_ASSERT(!instance.ownership.section);
    Locker locker { s_lock };
    Carrier& carrier = s_carriers[instance.ownership.tag];
    carrier.isMarking = isMarking;
    updateWords(carrier);
}

} // namespace JSC::AOT::Ownership

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

#endif // ENABLE(AOT)
