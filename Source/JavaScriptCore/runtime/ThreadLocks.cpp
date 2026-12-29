/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadLocks.h"

#include "AOTOwnership.h"
#include "AOTSharingCheck.h"
#include "AOTStripedTable.h"
#include "AOTVMState.h"
#include "CellLockOrderValidation.h"
#include "EnsureStillAliveHere.h"
#include "JSCInlines.h"
#include "LoopHolds.h"
#include "ThreadCarrier.h"
#include "ThreadPlatform.h"
#include "VMGroup.h"
#include <thread>
#include <wtf/CompilationThread.h>
#include <wtf/CryptographicallyRandomNumber.h>
#include <wtf/DoublyLinkedList.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/ThreadSpecific.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

static_assert(ThreadLocks::heldBit == IndexingTypeLockIsHeld && ThreadLocks::sharedBit == IndexingTypeLockHasParked);
static_assert(ThreadLocks::offsetOfWordInCell == JSCell::indexingTypeAndMiscOffset());

static bool isInLoopWithHolds()
{
#if ENABLE(AOT)
    LoopHolds* holds = AOT::Ownership::s_wordsOfThread->loopHolds;
    return holds && holds->holdsAny();
#else
    return false;
#endif
}

namespace ThreadLocksInternal {

namespace Ownership = AOT::Ownership;

using Kind = ThreadLocks::Kind;
using Slot = ThreadLocks::Slot;
using Word = ThreadLocks::Word;
static constexpr uint8_t heldBit = ThreadLocks::heldBit;
static constexpr uint8_t sharedBit = ThreadLocks::sharedBit;
static constexpr uint8_t lockBits = heldBit | sharedBit;

// Of the entries of one word, the outermost has the hold and the others have None.
enum class Hold : uint8_t { None, Bit, Slot, Borrowed };

// The lockers of the same cell that need no entry right above this one.
enum class Coverage : uint8_t { None, Shared, All };
static constexpr Coverage coverageOf(Kind kind) { return kind == Kind::Cell ? Coverage::All : Coverage::Shared; }

// An entry without a word is a boundary. What lies below it is suspended.
struct Entry {
    Word* word;
    Kind kind;
    Hold hold;
    bool isOfCell { false };
    bool hasLoans { false };
    uint8_t slot { 0 };
    bool isOfTable { false };
    Coverage covers { Coverage::None };
    uint8_t padding { 0 };

    // With one store for all but the word.
    ALWAYS_INLINE void setForCell(Word& wordOfCell, Kind newKind, Hold newHold)
    {
        word = &wordOfCell;
        WTF::unalignedStore(&kind, std::bit_cast<std::array<uint64_t, 2>>(Entry { nullptr, newKind, newHold, true, false, 0, false, coverageOf(newKind) })[1]);
    }

    bool keepsOthersOut() const { return hold == Hold::Bit || hold == Hold::Borrowed; }
    bool isOfEngine() const { return kind == Kind::Engine || kind == Kind::Group; }
};

// The list of these only grows. That of a thread which has ended goes to the next one.
struct alignas(128) ThreadRecord {
    bool keepsSlotFor(Word& word)
    {
        return std::ranges::any_of(slots, [&](auto& slot) { return slot.load() == &word; });
    }

    static constexpr unsigned numberOfSlotsOfLockers = 6;
    Slot slots[numberOfSlotsOfLockers + 1] { };
    uint8_t keysUntilSample { 0 };
    alignas(64) ThreadRecord* next { nullptr };
    std::atomic<bool> isInUse { true };
    Vector<Entry> entries;
    // What the thread has had to give up for the lock that it is taking. It only grows, so two threads cannot take turns for ever.
    Vector<Word*> wordsInTheWay;
    MonotonicTime timeWhenUnsharingIsPaid;
    // As the first waiter for a cell, since it last got a turn.
    Seconds timeWaited;
};

struct CurrentThread {
    Entry* top;
    Entry* limit;
    ThreadRecord* record;
    int sharedLocksUntilSample;
};

static constinit Entry s_noEntries[1] { };
static constexpr CurrentThread noCurrentThread { s_noEntries + 1, s_noEntries + 1, nullptr, 0 };
static constinit thread_local CurrentThread s_current = noCurrentThread;
static constinit std::atomic<ThreadRecord*> s_firstRecord;
static constinit std::atomic<unsigned> s_numberOfRecords;
static constinit std::atomic<unsigned> s_numberOfFreeRecords;

static ThreadRecord& takeRecord()
{
    for (ThreadRecord* record = s_firstRecord.load(); record && s_numberOfFreeRecords.load(); record = record->next) {
        if (!record->isInUse.load() && !record->isInUse.exchange(true)) {
            --s_numberOfFreeRecords;
            return *record;
        }
    }
    auto* record = new (NotNull, fastAlignedMalloc(alignof(ThreadRecord), sizeof(ThreadRecord))) ThreadRecord;
    record->entries.fill({ }, 32);
    ++s_numberOfRecords;
    while (!s_firstRecord.compare_exchange_weak(record->next, record)) { }
    return *record;
}

static ThreadRecord& currentRecord()
{
    if (s_current.record) [[likely]]
        return *s_current.record;

    // Darwin has freed the thread's thread_local variables by the time this is destroyed, and makes new ones.
    struct Returner {
        ~Returner()
        {
            s_current = noCurrentThread;
            ++s_numberOfFreeRecords;
            record->isInUse.store(false);
        }

        ThreadRecord* record { nullptr };
    };
    static LazyNeverDestroyed<ThreadSpecific<Returner, WTF::CanBeGCThread::True>> returner;
    static std::once_flag once;
    std::call_once(once, [] {
        returner.construct();
    });
    ThreadRecord*& record = returner.get()->record;
    if (!record)
        record = &takeRecord();
    s_current = { record->entries.begin() + 1, record->entries.end(), record, 0 };
    return *record;
}

static Entry& push(Word* word, Kind kind, bool isOfCell)
{
    auto& entries = currentRecord().entries;
    if (s_current.top == s_current.limit) [[unlikely]] {
        size_t size = entries.size();
        entries.grow(size * 2);
        s_current.top = entries.begin() + size;
        s_current.limit = entries.end();
    }
    return *s_current.top++ = { word, kind, Hold::None, isOfCell };
}

static std::span<Entry> entriesBelow(Entry* end)
{
    Entry* begin = end;
    while (begin[-1].word)
        --begin;
    return { begin, end };
}

static Entry* outermostEntryOf(std::span<Entry> entries, Word& word)
{
    for (auto& entry : entries) {
        if (entry.word == &word)
            return &entry;
    }
    return nullptr;
}

static bool hasExclusiveEntryOf(std::span<Entry> entries, Word& word)
{
    return std::ranges::any_of(entries, [&](auto& entry) {
        return entry.word == &word && entry.kind != Kind::SharedCell;
    });
}

// Whoever took these did not choose what is locked inside them, and counts on keeping them.
static std::span<Entry> entriesUpToLastOfEngine(std::span<Entry> entries)
{
    while (!entries.empty() && !entries.back().isOfEngine())
        dropLast(entries);
    return entries;
}

static bool areAllOfCells(std::span<Entry> entries)
{
    return entriesUpToLastOfEngine(entries).empty();
}

static ALWAYS_INLINE bool trySetHeldBit(Word& word, uint8_t bits)
{
    if (!word.compare_exchange_strong(bits, bits | heldBit))
        return false;
    // Code that reads without the lock takes a clear heldBit to mean that it has seen none of the holder's stores.
    WTF::storeStoreFence();
    return true;
}

#if ENABLE(AOT)
// As in trySetHeldBit(). A reader changes nothing that such code has to be told of, until it wants the lock for itself.
static ALWAYS_INLINE void fenceBehindHeldBit(Kind kind)
{
    if (kind == Kind::SharedCell)
        WTF::compilerFence();
    else
        WTF::storeStoreFence();
}

// For a cell that had the thread's tag a moment ago.
static ALWAYS_INLINE bool trySetHeldBitAsOwner(AOT::OwnershipWords& words, Word& word, Kind kind)
{
    Ownership::beginSection(words, Ownership::cellOf(word));
    int tag = Ownership::tagOf(Ownership::cellOf(word), std::memory_order_relaxed);
    if (tag != Ownership::tagIn(WTF::atomicLoad<MemoryOrder::Relaxed>(&words.owned)) || (word.load(std::memory_order_relaxed) & lockBits)) [[unlikely]] {
        Ownership::endSection(words);
        return false;
    }
    word.store(word.load(std::memory_order_relaxed) | heldBit, std::memory_order_relaxed);
    Ownership::endSection(words);
    fenceBehindHeldBit(kind);
    return true;
}

static ALWAYS_INLINE bool trySetHeldBitWithTag(Word& word, uint8_t bits, int tag, int newTag, Kind kind)
{
    // In pieces, since a load of the whole would wait for the store of the last unlock.
    uint32_t header = bits | WTF::unalignedLoad<uint16_t>(&word + 1) << 8 | static_cast<uint32_t>(tag) << Ownership::tagShift;
    if (!Ownership::headerOf(word).compare_exchange_strong(header, (header | heldBit) ^ static_cast<uint32_t>(tag ^ newTag) << Ownership::tagShift))
        return false;
    fenceBehindHeldBit(kind);
    return true;
}
#endif

// Fails for a cell whose tag asks for more than that.
static ALWAYS_INLINE bool trySetHeldBitOfCell(Word& word, uint8_t bits, [[maybe_unused]] Ownership::Tag firstInTheWay)
{
#if !ENABLE(AOT)
    return trySetHeldBit(word, bits);
#else
    const Kind kind = firstInTheWay == Ownership::SharedRead ? Kind::Cell : Kind::SharedCell;
    int tag = Ownership::tagOf(Ownership::cellOf(word), std::memory_order_relaxed);
    if (tag >= firstInTheWay) {
        AOT::OwnershipWords& words = *Ownership::s_wordsOfThread;
        if (tag != static_cast<int>(words.tag))
            return false;
        if (trySetHeldBitAsOwner(words, word, kind)) [[likely]]
            return true;
    }
    return trySetHeldBitWithTag(word, bits, tag, tag, kind);
#endif
}

static bool trySetBit(Word& word, uint8_t bits, uint8_t bit, bool isOfCell)
{
    if (!isOfCell)
        return bit == heldBit ? trySetHeldBit(word, bits) : word.compare_exchange_strong(bits, bits | bit);
    for (;;) {
        uint32_t header = Ownership::takeFromOtherOwner(Ownership::cellOf(word));
        if (static_cast<uint8_t>(header) != bits)
            return false;
        if (Ownership::headerOf(word).compare_exchange_strong(header, header | bit)) {
            WTF::storeStoreFence();
            return true;
        }
    }
}

static bool trySetHeldBit(Word& word, Kind kind)
{
    uint8_t bits = word.load(std::memory_order_relaxed);
    return !(bits & heldBit) && trySetBit(word, bits, heldBit, kind <= Kind::Cell);
}

// In one load: an array that another thread is closing has lost its tag before the last append is over, and then only heldBit tells.
static ALWAYS_INLINE uint32_t loadBitsAndTag(const Entry& entry)
{
    return entry.isOfCell ? Ownership::headerOf(*entry.word).load() : entry.word->load();
}

static ALWAYS_INLINE bool isWrittenByAll(uint32_t bitsAndTag)
{
    return Ownership::isWrittenByAll(Ownership::tagIn(bitsAndTag)) && !Ownership::s_lockerLetsOthersAppend;
}

static ALWAYS_INLINE bool tryTakeSlot(Word& word, Entry& entry)
{
    auto& slots = s_current.record->slots;
    for (unsigned i = 0; i < ThreadRecord::numberOfSlotsOfLockers; ++i) {
        if (slots[i].load(std::memory_order_relaxed))
            continue;
        slots[i].store(&word);
        if (uint32_t bits = loadBitsAndTag(entry); (bits & lockBits) != sharedBit || isWrittenByAll(bits)) [[unlikely]] {
            slots[i].store(nullptr, std::memory_order_release);
            return false;
        }
        entry.hold = Hold::Slot;
        entry.slot = i;
        return true;
    }
    return false;
}

static ThreadRecord* nextRecordWithSlotFor(ThreadRecord* record, Word& word)
{
    while (record && !record->keepsSlotFor(word))
        record = record->next;
    return record;
}

enum class Awaited : uint8_t { HeldBit, EmptySlots };
enum class Outcome : uint8_t { Acquired, Borrowed, MustBackOff };
enum class MayStayAway : bool { No, Yes };

static constexpr bool isTakenInTurns(Kind kind) { return kind == Kind::SharedCell || kind == Kind::Cell; }

// On Windows, WTF::Condition spins through a wait of up to a millisecond, on a core that the holder may need.
// This one is notified under the lock, and can wake up for no reason.
class ConditionOfOneWaiter {
public:
    void waitFor(Lock& lock, Seconds timeout) WTF_REQUIRES_LOCK(lock)
    {
        ThreadPlatform::KeepLastErrorScope keepLastError;
        m_isNotified.store(0);
        lock.unlock();
        m_isNotified.sleepIf(0, timeout);
        lock.lock();
    }

    void waitUntil(Lock& lock, MonotonicTime time) WTF_REQUIRES_LOCK(lock) { waitFor(lock, time - MonotonicTime::now()); }

    void notifyOne()
    {
        if (!m_isNotified.exchange(1))
            m_isNotified.wake();
    }

private:
    ThreadPlatform::Futex m_isNotified { 0 };
};

// A thread that has given up spinning. Its entries do not change while it is on the list, but under the list's lock.
struct Waiter : DoublyLinkedListNode<Waiter> {
    Waiter(Entry& entry, Kind kind, Awaited awaited)
        : entry(entry)
        , kind(kind)
        , awaited(awaited)
    {
    }

    Word& word() const { return *entry.word; }
    bool wantsToChangeCell() const { return (kind == Kind::Cell || kind == Kind::CellForCollector) && !isCollector; }
    bool takesTurns() const { return isTakenInTurns(kind) && !isCollector; }

    Entry& entry;
    const Kind kind;
    const Awaited awaited;
    ThreadRecord* const thread { s_current.record };
    const std::span<Entry> entries { entriesBelow(s_current.top) };
    const bool isCollector { Thread::mayBeGCThread() };
    bool asksToBeWoken { false };
    bool asksForHandOver { false };
    bool hasMissedUnlock { false };
    bool hasTurn { false };
    MonotonicTime endOfOtherTurn;
    unsigned numberOfBorrowers { 0 };
    ConditionOfOneWaiter condition;
    Waiter* m_prev { nullptr };
    Waiter* m_next { nullptr };
};

struct Loan {
    ThreadRecord* borrower;
    Waiter* lender;
    Word* word;
};

// Whoever unlocks looks here with no fence, and machine code does not look at all. So waiters also wake up by themselves.
alignas(128) static constinit std::array<std::atomic<uint16_t>, 128> s_requestsToBeWoken { };

static ALWAYS_INLINE std::atomic<uint16_t>& requestsToBeWoken(Word& word)
{
    return s_requestsToBeWoken[(std::bit_cast<uintptr_t>(&word) >> 4) % s_requestsToBeWoken.size()];
}

// Machine code never hands a lock over, so a loop in it could keep a sleeping thread out for good. It leaves a lock with sharedBit to
// C++. An unlock can overwrite the bit, which is harmless: no slot is taken while heldBit is set.
static void keepMachineCodeOut(Word& word)
{
    for (unsigned round = 1; round <= 16; ++round) {
        uint32_t header = Ownership::headerOf(word).load();
        do {
            // Its owner may be in a section, and with the bit a reader would take a slot without waiting for that.
            if (Ownership::tagIn(header) >= Ownership::BeingTaken)
                return;
        } while (!Ownership::headerOf(word).compare_exchange_weak(header, header | sharedBit));
        // While the lock is held, the store of such an unlock may still be on its way.
        if (!(header & heldBit))
            return;
        spinLoopPause(round);
    }
}

class WaitingRoom {
public:
    static WaitingRoom& singleton()
    {
        static LazyNeverDestroyed<WaitingRoom> room;
        static std::once_flag once;
        std::call_once(once, [] {
            room.construct();
        });
        return room;
    }

    Outcome wait(Waiter& waiter, const ScopedLambda<bool()>& attempt)
    {
        constexpr Seconds timeUntilHandOver = 4_ms;
        constexpr Seconds shortestSleep = 50_us;
        MonotonicTime isFirstSince;
        Seconds timeout = shortestSleep;
        std::optional<Outcome> outcomeOfDeadlock;
        bool hasLeftLockFree = false;
        auto hasWaitedForTurn = [&](MonotonicTime now) {
            return waiter.takesTurns() && waiter.thread->timeWaited + (now - isFirstSince) >= 2 * lengthOfTurn;
        };

        Locker locker { m_lock };
        m_waiters.append(&waiter);
        ++m_numberOfWaiters;
        for (;;) {
            const bool wasHandedLock = waiter.awaited == Awaited::HeldBit && waiter.entry.hold == Hold::Bit;
            if (!wasHandedLock && waiter.endOfOtherTurn && MonotonicTime::now() < waiter.endOfOtherTurn) {
                waiter.condition.waitUntil(m_lock, waiter.endOfOtherTurn);
                continue;
            }
            if (!waiter.numberOfBorrowers) {
                if (wasHandedLock || attempt())
                    break;
                if ((outcomeOfDeadlock = tryBreakDeadlock(waiter)))
                    break;
            }
            if (waiter.awaited == Awaited::HeldBit) {
                if (firstWaiterFor(waiter.word()) != &waiter) {
                    waiter.asksForHandOver = false;
                    setAsksToBeWoken(waiter, false);
                    waiter.condition.waitFor(m_lock, 5_ms + 200_us * m_numberOfWaiters);
                    continue;
                }
                MonotonicTime now = MonotonicTime::now();
                if (!isFirstSince)
                    isFirstSince = now;
                const bool isOwedTurn = waiter.hasMissedUnlock && hasWaitedForTurn(now);
                waiter.asksForHandOver = isOwedTurn || now - isFirstSince >= timeUntilHandOver;
                setAsksToBeWoken(waiter, true);
            }
            waiter.condition.waitFor(m_lock, timeout);
            timeout = std::min(timeout * 1.5, 1_ms);
            if (!waiter.asksToBeWoken || !waiter.entry.isOfCell || waiter.kind == Kind::CellForCollector)
                continue;
            keepMachineCodeOut(waiter.word());
            // Machine code has unlocked. To take the lock now would let this thread in once. If that code comes back, it is through C++, which gives a turn.
            if ((waiter.word().load() & lockBits) == sharedBit && hasWaitedForTurn(MonotonicTime::now()) && !std::exchange(hasLeftLockFree, true)) {
                waiter.hasMissedUnlock = true;
                waiter.asksForHandOver = true;
                waiter.condition.waitFor(m_lock, shortestSleep);
            }
        }
        if (isFirstSince && waiter.takesTurns())
            waiter.thread->timeWaited = waiter.hasTurn || hasLeftLockFree ? 0_s : waiter.thread->timeWaited + (MonotonicTime::now() - isFirstSince);
        setAsksToBeWoken(waiter, false);
        m_waiters.remove(&waiter);
        --m_numberOfWaiters;
        if (Waiter* next = firstWaiterFor(waiter.word()))
            next->condition.notifyOne();
        return outcomeOfDeadlock.value_or(Outcome::Acquired);
    }

    // A thread that locks the same cell again and again would keep a sleeping one out for good. To hand the lock over lets that one
    // in once, and its next access waits as long again. So it also gets a turn, for which this thread and the other sleepers stay away.
    void unlockAndWake(Word& word, MayStayAway mayStayAway)
    {
        Locker locker { m_lock };
        Waiter* waiter = firstWaiterFor(word);
        if (waiter && waiter->asksForHandOver)
            waiter->entry.hold = Hold::Bit;
        else
            word.fetch_and(static_cast<uint8_t>(~heldBit));
        if (!waiter)
            return;
        setAsksToBeWoken(*waiter, false);
        waiter->condition.notifyOne();
        const bool wasOvertaken = std::exchange(waiter->hasMissedUnlock, true);
        if (!wasOvertaken || !waiter->asksForHandOver || !waiter->takesTurns())
            return;

        waiter->hasTurn = true;
        const MonotonicTime end = MonotonicTime::now() + lengthOfTurn;
        for (Waiter* other = waiter->next(); other; other = other->next()) {
            if (&other->word() == &word && other->takesTurns() && other->entries.size() == 1)
                other->endOfOtherTurn = end;
        }
        if (mayStayAway == MayStayAway::Yes && !Thread::mayBeGCThread() && !isInLoopWithHolds())
            ConditionOfOneWaiter().waitUntil(m_lock, end);
    }

    void repayLoans(Word& word)
    {
        Locker locker { m_lock };
        m_loans.removeAllMatching([&](auto& loan) {
            if (loan.borrower != s_current.record || loan.word != &word)
                return false;
            --loan.lender->numberOfBorrowers;
            loan.lender->condition.notifyOne();
            return true;
        });
    }

private:
    using Waiters = Vector<Waiter*, 4>;

    // A thread that stays away cannot be stopped.
    static constexpr Seconds lengthOfTurn = 1_ms;

    static void setAsksToBeWoken(Waiter& waiter, bool asks)
    {
        if (std::exchange(waiter.asksToBeWoken, asks) != asks)
            requestsToBeWoken(waiter.word()).fetch_add(static_cast<uint16_t>(asks ? 1 : -1));
    }

    Waiter* findWaiter(NOESCAPE const Invocable<bool(Waiter&)> auto& matches) const
    {
        Waiter* waiter = m_waiters.head();
        while (waiter && !matches(*waiter))
            waiter = waiter->next();
        return waiter;
    }

    Waiter* firstWaiterFor(Word& word) const
    {
        return findWaiter([&](Waiter& waiter) {
            return &waiter.word() == &word && waiter.awaited == Awaited::HeldBit && !waiter.numberOfBorrowers;
        });
    }

    // The threads that the waiter cannot go on without. Empty unless all of them are waiting too.
    Waiters stuckBlockersOf(Waiter& waiter) const
    {
        Waiters blockers;
        bool allAreWaiting = true;
        auto add = [&](ThreadRecord* thread) {
            Waiter* blocker = findWaiter([&](Waiter& each) {
                return each.thread == thread;
            });
            allAreWaiting &= !!blocker;
            if (blocker && blocker != &waiter)
                blockers.appendIfNotContains(blocker);
        };

        Word& word = waiter.word();
        if (waiter.numberOfBorrowers) {
            for (auto& loan : m_loans) {
                if (loan.lender == &waiter)
                    add(loan.borrower);
            }
        } else if (waiter.awaited == Awaited::EmptySlots) {
            for (ThreadRecord* thread = s_firstRecord.load(); (thread = nextRecordWithSlotFor(thread, word)); thread = thread->next)
                add(thread);
        } else {
            for (Waiter* other = m_waiters.head(); other; other = other->next()) {
                if (Entry* entry = outermostEntryOf(other->entries, word); entry && entry->keepsOthersOut())
                    add(other->thread);
            }
            for (auto& loan : m_loans) {
                if (loan.word == &word)
                    add(loan.borrower);
            }
        }
        return allAreWaiting ? blockers : Waiters { };
    }

    // The ways out of a deadlock, best first. docs/Threads.md turns them into rules for callers.
    enum class WayOut : uint8_t {
        ReadFromHolderOfCells,
        Read,
        // Not on a par with a cell: its holder may be about to note down what it has read of the cell that the reader has changed.
        ReadState,
        BackOffFromCells,
        BorrowGroupLockAtChangeOfCell,
        BorrowStateAtGroupLock,
        BorrowEarlierGroupLock,
        BorrowGroupLock,
        BorrowState,
        BackOffInsideEngine,
        BackOffFromCellAroundEngine,
    };

    bool isInTheWay(Waiter& holder, Entry& entry, const Waiters& cycle) const
    {
        return entry.hold != Hold::None && cycle.containsIf([&](Waiter* other) {
            if (!other->numberOfBorrowers)
                return &other->word() == entry.word;
            return m_loans.containsIf([&](auto& loan) {
                return loan.borrower == holder.thread && loan.lender == other && loan.word == entry.word;
            });
        });
    }

    WayOut wayOut(Waiter& waiter, Waiter& blocker, const Waiters& cycle) const
    {
        // What is locked inside a lock of the engine is not up to whoever locked the cell around it.
        if (waiter.kind == Kind::SharedCell || waiter.isCollector)
            return areAllOfCells(blocker.entries) ? WayOut::ReadFromHolderOfCells : waiter.entry.isOfCell || waiter.isCollector ? WayOut::Read : WayOut::ReadState;
        if (waiter.kind == Kind::Group) {
            if (blocker.wantsToChangeCell())
                return WayOut::BorrowGroupLockAtChangeOfCell;
            return blocker.kind == Kind::Group && &waiter.word() < &blocker.word() ? WayOut::BorrowEarlierGroupLock : WayOut::BorrowGroupLock;
        }
        if (waiter.kind == Kind::Engine)
            return blocker.kind == Kind::Group ? WayOut::BorrowStateAtGroupLock : WayOut::BorrowState;
        if (areAllOfCells(waiter.entries))
            return WayOut::BackOffFromCells;
        bool losesOuterCell = std::ranges::any_of(entriesUpToLastOfEngine(waiter.entries), [&](auto& entry) {
            return !entry.isOfEngine() && isInTheWay(waiter, entry, cycle);
        });
        return losesOuterCell ? WayOut::BackOffFromCellAroundEngine : WayOut::BackOffInsideEngine;
    }

    // A thread that wants to change a cell backs off: it lets go of its cells and starts again. Any other borrows: it goes
    // ahead without the lock, and the holders stay where they are until it unlocks.
    std::optional<Outcome> tryBreakDeadlock(Waiter& self)
    {
        if (self.awaited == Awaited::HeldBit && self.entries.size() == 1)
            return std::nullopt;

        Waiters cycle { &self };
        Vector<Waiters, 4> blockers;
        for (size_t i = 0; i < cycle.size(); ++i) {
            blockers.append(stuckBlockersOf(*cycle[i]));
            if (blockers.last().isEmpty())
                return std::nullopt;
            for (Waiter* blocker : blockers.last())
                cycle.appendIfNotContains(blocker);
        }

        Waiters blockedBySelf { &self };
        for (size_t i = 0; i < blockedBySelf.size(); ++i) {
            for (size_t j = 0; j < cycle.size(); ++j) {
                if (blockers[j].contains(blockedBySelf[i]))
                    blockedBySelf.appendIfNotContains(cycle[j]);
            }
        }
        if (blockedBySelf.size() != cycle.size())
            return std::nullopt;

        Waiter* best = nullptr;
        WayOut bestWay { };
        for (size_t i = 0; i < cycle.size(); ++i) {
            if (cycle[i]->numberOfBorrowers)
                continue;
            WayOut way { };
            for (Waiter* blocker : blockers[i])
                way = std::max(way, wayOut(*cycle[i], *blocker, cycle));
            if (!best || way < bestWay) {
                best = cycle[i];
                bestWay = way;
            }
        }
        if (best != &self) {
            best->condition.notifyOne();
            return std::nullopt;
        }
        if (self.wantsToChangeCell()) {
            self.thread->wordsInTheWay.appendIfNotContains(&self.word());
            for (Entry& entry : entriesUpToLastOfEngine(self.entries)) {
                if (isInTheWay(self, entry, cycle))
                    self.thread->wordsInTheWay.appendIfNotContains(entry.word);
            }
            return Outcome::MustBackOff;
        }

        for (Waiter* lender : blockers.first()) {
            ++lender->numberOfBorrowers;
            setAsksToBeWoken(*lender, false);
            m_loans.append({ self.thread, lender, &self.word() });
        }
        self.entry.hasLoans = true;
        return Outcome::Borrowed;
    }

    Lock m_lock;
    DoublyLinkedList<Waiter> m_waiters;
    unsigned m_numberOfWaiters { 0 };
    Vector<Loan> m_loans;
};

static constinit thread_local bool s_spinsLong;
static constinit std::array<std::atomic<uint16_t>, 61> s_sleepersThatSpinLong;

static Outcome waitFor(Entry& entry, Kind kind, Awaited awaited, NOESCAPE const Invocable<bool()> auto& attempt)
{
    // Threads that spin with Atomics outlast the wake of one of them. If they queued behind it, they would keep each other asleep.
    auto* sleepers = s_spinsLong ? &s_sleepersThatSpinLong[(std::bit_cast<uintptr_t>(entry.word) >> 4) % s_sleepersThatSpinLong.size()] : nullptr;
    for (unsigned round = 0, yields = 0; round < 16; ++round) {
        if (attempt())
            return Outcome::Acquired;
        spinLoopPause(std::min(1u << round, 64u));
        if (sleepers && sleepers->load(std::memory_order_relaxed) && ++yields < 300) [[unlikely]] {
            Thread::yield();
            round = 0;
        }
    }
    Waiter waiter { entry, kind, awaited };
    if (sleepers)
        ++*sleepers;
    Outcome outcome = WaitingRoom::singleton().wait(waiter, attempt);
    if (sleepers)
        --*sleepers;
    return outcome;
}

static void release(Entry& entry, MayStayAway mayStayAway = MayStayAway::No)
{
    Word& word = *entry.word;
    Hold hold = std::exchange(entry.hold, Hold::None);
    if (hold == Hold::Slot)
        s_current.record->slots[entry.slot].store(nullptr, std::memory_order_release);
    else if (hold == Hold::Bit) {
        if (requestsToBeWoken(word).load(std::memory_order_relaxed)) [[unlikely]]
            WaitingRoom::singleton().unlockAndWake(word, mayStayAway);
        else
            word.fetch_and(static_cast<uint8_t>(~heldBit), std::memory_order_release);
    }
    if (std::exchange(entry.hasLoans, false)) [[unlikely]]
        WaitingRoom::singleton().repayLoans(word);
}

static bool isCellOfCurrentThread(const JSCell* cell)
{
    // Compiled code has cells in its frames.
    return Thread::currentSingleton().stack().contains(const_cast<JSCell*>(cell)) || &cell->owningVM() == VMGroup::currentVM();
}

// The next writer pays for sharedBit with a look at every thread, so it is set for a sample of the readers only: sooner for
// one that has to wait, and not for one that has its own cell to itself.
static void acquireShared(Entry& entry, const JSCell* cell)
{
    Word& word = *entry.word;
    unsigned failures = 0;
    Outcome outcome = waitFor(entry, Kind::SharedCell, Awaited::HeldBit, [&] {
        uint8_t bits = word.load(std::memory_order_relaxed);
        if (!(bits & lockBits) && s_current.sharedLocksUntilSample <= 0) {
            // The period varies, so that a loop over a few cells gets to each of them.
            static constinit thread_local uint8_t jitter;
            s_current.sharedLocksUntilSample = 128 + 8 * s_numberOfRecords.load(std::memory_order_relaxed) + (++jitter % 23);
            if ((failures || !cell || !isCellOfCurrentThread(cell)) && trySetBit(word, bits, sharedBit, entry.isOfCell))
                bits |= sharedBit;
        }
        if ((bits & lockBits) == sharedBit && tryTakeSlot(word, entry))
            return true;
        if (!(bits & heldBit) && trySetBit(word, bits, heldBit, entry.isOfCell)) {
            entry.hold = Hold::Bit;
            return true;
        }
        s_current.sharedLocksUntilSample = std::max(0, s_current.sharedLocksUntilSample - (4 << std::min(failures++, 12u)));
        return false;
    });
    if (outcome == Outcome::Borrowed)
        entry.hold = Hold::Borrowed;
    // A reader that has been handed the lock has taken no tag off. It may store an element, and an owner's loads acquire nothing.
    if (uint32_t bits = loadBitsAndTag(entry); isWrittenByAll(bits))
        Ownership::close(Ownership::cellOf(word));
    else if (Ownership::tagIn(bits) >= Ownership::BeingTaken && entry.hold == Hold::Bit)
        Ownership::takeFromOtherOwner(Ownership::cellOf(word));
}

// Loops do not set sharedBit where taking it back has been costing more than a small part of the time: not on a word whose writers
// have waited, and not in a thread that keeps taking it back itself. A race only loses a charge.
struct alignas(64) CostOfUnsharing {
    static void charge(Word& word, MonotonicTime start)
    {
        MonotonicTime now = MonotonicTime::now();
        auto add = [&](MonotonicTime paid, Seconds cost) { return std::min(std::max(paid, now - 1_ms) + cost * 20, now + 100_ms); };
        constexpr Seconds costOfSlowPaths = 0.5_us;
        CostOfUnsharing& cost = of(word);
        MonotonicTime paid = cost.word.exchange(&word) == &word ? cost.timeWhenPaid.load() : MonotonicTime();
        cost.timeWhenPaid.store(add(paid, now - start + costOfSlowPaths), std::memory_order_relaxed);
        s_current.record->timeWhenUnsharingIsPaid = add(s_current.record->timeWhenUnsharingIsPaid, costOfSlowPaths);
    }

    static bool isOwed(Word& word)
    {
        CostOfUnsharing& cost = of(word);
        MonotonicTime& paidByThread = currentRecord().timeWhenUnsharingIsPaid;
        MonotonicTime paid = std::max(paidByThread, cost.word.load() == &word ? cost.timeWhenPaid.load() : MonotonicTime());
        if (!paid)
            return false;
        MonotonicTime now = MonotonicTime::now();
        if (paidByThread < now - 1_ms)
            paidByThread = { };
        return now < paid;
    }

    static CostOfUnsharing& of(Word& word)
    {
        static constinit std::array<CostOfUnsharing, 64> table { };
        return table[PtrHash<Word*>::hash(&word) % table.size()];
    }

    std::atomic<Word*> word;
    std::atomic<MonotonicTime> timeWhenPaid;
};

[[maybe_unused]] static bool hasOtherOwner([[maybe_unused]] Word& word)
{
#if ENABLE(AOT)
    int tag = Ownership::tagOf(Ownership::cellOf(word));
    return tag >= Ownership::FirstOwner && tag != static_cast<int>(Ownership::s_wordsOfThread->tag);
#else
    return false;
#endif
}

// The entry may have a shared hold. That is given up if another thread has heldBit, since it may be waiting for this one.
static bool tryAcquireExclusive(Entry& entry, Kind kind)
{
    Word& word = *entry.word;
    if (entry.hold != Hold::Bit) {
        bool hasBit = trySetHeldBit(word, kind);
        release(entry);
        Outcome outcome = hasBit ? Outcome::Acquired : waitFor(entry, kind, Awaited::HeldBit, [&] {
            return trySetHeldBit(word, kind);
        });
        if (outcome == Outcome::MustBackOff)
            return false;
        entry.hold = outcome == Outcome::Acquired ? Hold::Bit : Hold::Borrowed;
    }
    if (entry.isOfCell) {
        // The bit may have been set for reading.
        WTF::storeStoreFence();
        Ownership::close(Ownership::cellOf(word));
        ASSERT(!hasOtherOwner(word));
    }
    if (!(word.load(std::memory_order_relaxed) & sharedBit))
        return true;

    MonotonicTime start = MonotonicTime::now();
    ThreadRecord* reader = s_firstRecord.load();
    LoopHolds* loop = entry.isOfCell ? LoopHolds::firstHolderOf(Ownership::cellOf(word)) : nullptr;
    Outcome outcome = waitFor(entry, kind, Awaited::EmptySlots, [&] {
        reader = nextRecordWithSlotFor(reader, word);
        if (loop)
            loop = loop->thisOrNextHolderOf(Ownership::cellOf(word));
        return !reader && !loop;
    });
    CostOfUnsharing::charge(word, start);
    if (outcome == Outcome::Acquired)
        word.fetch_and(static_cast<uint8_t>(~sharedBit));
    return outcome != Outcome::MustBackOff;
}

static void releaseAll()
{
    for (Entry* entry = s_current.top - 1; entry->word; --entry)
        release(*entry);
}

static void backOff(Entry& wanted, Kind kind)
{
    auto entries = entriesBelow(s_current.top);
    size_t numberOfOuterEntries = entriesUpToLastOfEngine(entries).size();
    do {
        for (size_t i = entries.size(); i--;) {
            if (i >= numberOfOuterEntries || s_current.record->wordsInTheWay.contains(entries[i].word))
                release(entries[i]);
        }
        // The others have got past the deadlock when the lock can be had.
    } while (!tryAcquireExclusive(wanted, kind));
    release(wanted);
}

// That entry and those above it.
static std::span<Entry> activeEntries()
{
    return entriesBelow(s_current.top);
}

static JSCell* cellOf(Word& word)
{
    return std::bit_cast<JSCell*>(std::bit_cast<uintptr_t>(&word) - ThreadLocks::offsetOfWordInCell);
}

// To settle takes a lock, which can move the entries.
static NEVER_INLINE void settleTables()
{
#if ENABLE(AOT)
    for (size_t index = 0; index < activeEntries().size(); ++index) {
        if (activeEntries()[index].isOfTable)
            AOT::StripedTable::settle(cellOf(*activeEntries()[index].word));
    }
#endif
}

static ALWAYS_INLINE void didLockCell(JSCell* cell)
{
#if ENABLE(AOT)
    if (cell->type() == JSMapType || cell->type() == JSSetType) [[unlikely]] {
        // To settle allocates. These only look at its properties.
        if (!VMGroup::currentVM() || isCompilationThread())
            return;
        s_current.top[-1].isOfTable = true;
        if (AOT::StripedTable::of(cell)) [[unlikely]]
            AOT::StripedTable::settle(cell);
    }
#else
    UNUSED_PARAM(cell);
#endif
}

static void acquireFrom(Entry* entry, const JSCell* cell)
{
    bool hasLetGo = false;
    ASSERT(threadsEnabled());
    s_current.record->wordsInTheWay.shrink(0);
    while (entry != s_current.top) {
        if (entry->hold != Hold::None) {
            ++entry;
            continue;
        }
        Word& word = *entry->word;
        // A recursion can have many entries, and none of them holds a word that has neither bit.
        auto outerEntries = word.load(std::memory_order_relaxed) & lockBits ? entriesBelow(entry) : std::span<Entry> { };
        Entry* outermost = outermostEntryOf(outerEntries, word);
        if (entry->kind == Kind::SharedCell) {
            if (!outermost)
                acquireShared(*entry, cell);
        } else if (!hasExclusiveEntryOf(outerEntries, word) && !tryAcquireExclusive(outermost ? *outermost : *entry, entry->kind)) {
            backOff(outermost ? *outermost : *entry, entry->kind);
            hasLetGo = true;
            entry = entriesBelow(entry).data();
            continue;
        }
        ++entry;
    }
    if (hasLetGo)
        settleTables();
}

// With the convention of their callers, which then save few registers.
static JSC_THREADS_CALL void lockSlow(Word& word, Kind kind)
{
    acquireFrom(&push(&word, kind, kind <= Kind::Cell), nullptr);
}

static JSC_THREADS_CALL void lockSharedSlow(Word& word, const JSCell* cell)
{
    acquireFrom(&push(&word, Kind::SharedCell, cell), cell);
}

static JSC_THREADS_CALL void unlockSlow(Word& word)
{
    Entry* entry = s_current.top - 1;
    for (; entry->word != &word; --entry)
        RELEASE_ASSERT(entry->word);
    const bool isOnlyLock = entry + 1 == s_current.top && !entry[-1].word && !entry->hasLoans;
    release(*entry, isOnlyLock && isTakenInTurns(entry->kind) ? MayStayAway::Yes : MayStayAway::No);
    s_current.top = std::copy(entry + 1, s_current.top, entry);
}

static JSC_THREADS_CALL unsigned suspendSlow()
{
    releaseAll();
    push(nullptr, Kind::Cell, false);
    return 1;
}

static ALWAYS_INLINE void lock(Word& word, Kind kind)
{
    Entry* top = s_current.top;
    if (top == s_current.limit) [[unlikely]]
        return lockSlow(word, kind);
    uint8_t bits = word.load(std::memory_order_relaxed);
    bool isOfCell = kind <= Kind::Cell;
    if (!(bits & lockBits) && (isOfCell ? trySetHeldBitOfCell(word, bits, Ownership::SharedRead) : trySetHeldBit(word, bits))) [[likely]]
        *top = { &word, kind, Hold::Bit, isOfCell };
    else if (top[-1].word == &word && top[-1].kind != Kind::SharedCell)
        *top = { &word, kind, Hold::None, isOfCell };
    else
        return lockSlow(word, kind);
    s_current.top = top + 1;
}

static ALWAYS_INLINE void lockShared(Word& word, const JSCell* cell)
{
    Entry* top = s_current.top;
    if (top == s_current.limit) [[unlikely]]
        return lockSharedSlow(word, cell);
    uint8_t bits = word.load(std::memory_order_relaxed);
    if (!(bits & lockBits)) {
        if (--s_current.sharedLocksUntilSample < 0 || !(cell ? trySetHeldBitOfCell(word, bits, Ownership::SharedWrite) : trySetHeldBit(word, bits))) [[unlikely]]
            return lockSharedSlow(word, cell);
        *top = { &word, Kind::SharedCell, Hold::Bit, !!cell };
    } else {
        *top = { &word, Kind::SharedCell, Hold::None, !!cell };
        Entry* outer = top - 1;
        while (outer->word && outer->word != &word)
            --outer;
        if (!outer->word && ((bits & heldBit) || !tryTakeSlot(word, *top))) [[unlikely]]
            return lockSharedSlow(word, cell);
    }
    s_current.top = top + 1;
}

static JSC_THREADS_CALL void unlockWithoutBit()
{
    Entry* entry = --s_current.top;
    if (entry->hold == Hold::Slot)
        s_current.record->slots[entry->slot].store(nullptr, std::memory_order_release);
}

// The fences in this function and in lockCell() keep the compiler to the registers that it need not save.
static ALWAYS_INLINE void unlock(Word& word)
{
    Entry* entry = s_current.top - 1;
    if (entry->word != &word || entry->hasLoans) [[unlikely]]
        return unlockSlow(word);
    if (entry->hold != Hold::Bit) [[unlikely]]
        return unlockWithoutBit();
    if (entry->kind == Kind::CellForCollector || requestsToBeWoken(word).load(std::memory_order_relaxed)) [[unlikely]]
        return unlockSlow(word);
    word.store(word.load(std::memory_order_relaxed) & ~heldBit, std::memory_order_release);
    WTF::compilerFence();
    --s_current.top;
}

template<Kind kind>
static JSC_THREADS_CALL Word* lockAnyCell(Word& word)
{
    if constexpr (kind == Kind::Cell)
        lock(word, kind);
    else
        lockShared(word, cellOf(word));
    didLockCell(cellOf(word));
    // A table can be striped under its lock, so each of its lockers has to look.
    if (Entry& entry = s_current.top[-1]; !entry.isOfTable)
        entry.covers = coverageOf(kind);
    return &word;
}

template<Kind kind>
static ALWAYS_INLINE Word* lockCellWithoutOwning(Word& word)
{
    constexpr bool isShared = kind == Kind::SharedCell;
    uint8_t bits = word.load(std::memory_order_relaxed);
    if ((bits & lockBits) || (isShared && --s_current.sharedLocksUntilSample < 0)) [[unlikely]]
        return lockAnyCell<kind>(word);
#if ENABLE(AOT)
    int tag = Ownership::tagOf(cellOf(word), std::memory_order_relaxed);
    if (tag >= (isShared ? Ownership::SharedWrite : Ownership::SharedRead) || !trySetHeldBitWithTag(word, bits, tag, isShared ? tag : Ownership::tagForLocker(cellOf(word), tag), kind)) [[unlikely]]
#else
    if (!trySetHeldBit(word, bits)) [[unlikely]]
#endif
        return lockAnyCell<kind>(word);
    (s_current.top++)->setForCell(word, kind, Hold::Bit);
    return &word;
}

template<Kind kind>
static ALWAYS_INLINE Word* lockCell(Word& word)
{
    JSType type = cellOf(word)->type();
    if (s_current.top == s_current.limit || type == JSMapType || type == JSSetType) [[unlikely]]
        return lockAnyCell<kind>(word);
#if ENABLE(AOT)
    if (AOT::OwnershipWords& words = *Ownership::s_wordsOfThread; static_cast<uint8_t>(Ownership::tagOf(cellOf(word), std::memory_order_relaxed)) == static_cast<uint8_t>(words.tag)) [[likely]] {
        if (!trySetHeldBitAsOwner(words, word, kind)) [[unlikely]] {
            uint8_t bits = word.load(std::memory_order_relaxed);
            if ((bits & lockBits) || !trySetHeldBitWithTag(word, bits, words.tag, words.tag, kind))
                return lockAnyCell<kind>(word);
        }
        s_current.top->setForCell(word, kind, Hold::Bit);
        WTF::compilerFence();
        ++s_current.top;
        return &word;
    }
#endif
    return lockCellWithoutOwning<kind>(word);
}

static bool tryLock(Word& word, Kind kind)
{
    if (!trySetHeldBit(word, kind))
        return false;
    if (kind <= Kind::Cell)
        Ownership::close(Ownership::cellOf(word));
    bool hasReaders = (word.load(std::memory_order_relaxed) & sharedBit) && (nextRecordWithSlotFor(s_firstRecord.load(), word) || (kind <= Kind::Cell && LoopHolds::firstHolderOf(cellOf(word))));
    word.fetch_and(static_cast<uint8_t>(hasReaders ? ~heldBit : ~sharedBit));
    if (!hasReaders)
        push(&word, kind, kind <= Kind::Cell).hold = Hold::Bit;
    return !hasReaders;
}

static void resume()
{
    ASSERT(activeEntries().empty());
    --s_current.top;
    acquireFrom(activeEntries().data(), nullptr);
    settleTables();
}

static ALWAYS_INLINE void sleepForTesting()
{
#if ASSERT_ENABLED
    static constinit thread_local unsigned callsUntilSleep;
    if (unsigned period = Options::sleepAroundThreadLocks(); period && !callsUntilSleep--) [[unlikely]] {
        callsUntilSleep = cryptographicallyRandomNumber<unsigned>() % (2ull * period);
        if (VM* vm = VMGroup::currentVM(); vm && vm->group()->hasThreads() && !Thread::mayBeGCThread())
            std::this_thread::sleep_for(std::chrono::microseconds(1));
    }
#endif
}

template<typename Functor>
static ALWAYS_INLINE void tellSharingCheck([[maybe_unused]] Word& word, [[maybe_unused]] const Functor& functor)
{
#if ASSERT_ENABLED && ENABLE(AOT)
    if (auto* check = AOT::SharingCheck::ifRunning()) [[unlikely]]
        functor(*check, cellOf(word));
#endif
}

// Between a cell's lock and this one lies a lock of the engine, so the object has to be new or locked already: rule 7.
static ALWAYS_INLINE void validateOrder([[maybe_unused]] Word& word, [[maybe_unused]] Kind kind)
{
#if ASSERT_ENABLED
    if (!Options::validateCellLocks())
        return;
    if (activeEntries().empty())
        CellLockValidation::willTakeOutermostLock();
    auto* cell = std::bit_cast<JSCell*>(std::bit_cast<uintptr_t>(&word) - ThreadLocks::offsetOfWordInCell);
    if (kind == Kind::Cell && cell->isObject() && !std::ranges::all_of(entriesUpToLastOfEngine(activeEntries()), &Entry::isOfEngine))
        CellLockValidation::willLockInsideEngineLock(cell);
#endif
}

template<Kind kind>
static ALWAYS_INLINE Word* lockCellUnlessHeld(Word& word)
{
    // The caller may store a value that it has made under this lock. JIT code reads that without waiting for the lock's end.
    if (hasWeakMemoryOrder && kind == Kind::Cell && threadsUseJIT() && word.load(std::memory_order_relaxed) & ThreadLocks::heldBit)
        WTF::storeStoreFence();
    bool isHeld = s_current.top[-1].word == &word && s_current.top[-1].covers >= coverageOf(kind);
    tellSharingCheck(word, [&](auto&, JSCell*) { isHeld = false; });
    if (isHeld) {
        sleepForTesting();
        return nullptr;
    }
#if ASSERT_ENABLED
    kind == Kind::Cell ? ThreadLocks::lockCell(word) : ThreadLocks::lockCellShared(word);
    return &word;
#else
    return lockCell<kind>(word);
#endif
}

} // namespace ThreadLocksInternal

static constinit std::atomic<LoopHolds*> s_firstLoopHolds;

// A preempted loop has no slots. It makes the version of each of its lists odd, and whoever locks such a list moves that on.
static std::atomic<uint64_t>& versionForPreemptedLoops(JSCell* list)
{
    static constinit std::array<std::atomic<uint64_t>, 1024> versions { };
    return versions[PtrHash<JSCell*>::hash(list) % versions.size()];
}

// What a slot has while its thread is stopped. Whoever wants the lock takes it out.
static JSCell* revocableHoldOf(JSCell* cell)
{
    return std::bit_cast<JSCell*>(std::bit_cast<uintptr_t>(cell) | 1);
}

LoopHolds& LoopHolds::take()
{
    for (LoopHolds* holds = s_firstLoopHolds.load(); holds; holds = holds->m_next) {
        if (!holds->m_isInUse.load() && !holds->m_isInUse.exchange(true))
            return *holds;
    }
    auto* holds = new (NotNull, fastAlignedMalloc(alignof(LoopHolds), sizeof(LoopHolds))) LoopHolds;
    while (!s_firstLoopHolds.compare_exchange_weak(holds->m_next, holds)) { }
    return *holds;
}

void LoopHolds::giveBack()
{
    RELEASE_ASSERT(!holdsAny());
    m_isInUse = false;
}

bool LoopHolds::tryHold(JSCell* cell, unsigned index, OptionSet<Request> request)
{
    using namespace ThreadLocksInternal;
    ASSERT(!ThreadLocks::holdsAny());
    Word& word = ThreadLocks::wordOf(cell);
    Slot& slot = m_slots[index];
    slot.store(nullptr, std::memory_order_release);
    if (m_fencesLeft < 0) {
        m_fencesLeft = fencesWorthFencingAllCores;
        if (int32_t expected = fences; Ownership::mayLoopWithoutFences())
            m_limitWithoutFence.compare_exchange_strong(expected, limitOfSharedWords);
        // The next look at a lock is a plain load.
        if (hasWeakMemoryOrder)
            WTF::storeLoadFence();
    }
    const bool wasShared = (word.load(std::memory_order_relaxed) & lockBits) == sharedBit;
    if (!wasShared && CostOfUnsharing::isOwed(word)) {
        m_refusals = 32;
        return false;
    }
    // The holder may be waiting for another slot of this thread, so this gives up soon.
    for (unsigned round = 0; round < 10; ++round) {
        uint8_t bits = word.load(std::memory_order_relaxed);
        if (bits & heldBit) {
            spinLoopPause(std::min(1u << round, 64u));
            continue;
        }
        if (!(bits & sharedBit) && !trySetBit(word, bits, sharedBit, true))
            continue;
        slot.store(cell);
        if ((word.load() & lockBits) == sharedBit) {
            // In this order: a list that another thread is closing has lost its tag before the last append is over.
            if (request.contains(Request::StableLength) && (Ownership::isWrittenByAll(Ownership::tagOf(cell)) || word.load() & heldBit)) {
                slot.store(nullptr, std::memory_order_release);
                Ownership::tryCloseForLoop(cell);
                return false;
            }
            // One loop over a short list does not pay for this call, so only those that are looped over often get the bit.
            if (!wasShared && !request.contains(Request::Row) && hasIndexedProperties(cell->indexingType()) && asObject(cell)->butterflyWithoutLock()->publicLength() < shortestListNeverRefused)
                m_refusalsOfShortLists = 16 + ++m_jitter % 23;
            return true;
        }
        slot.store(nullptr, std::memory_order_release);
    }
    return false;
}

bool LoopHolds::tryHoldVector(VM& vm, JSCell* array, unsigned slot)
{
    using namespace ThreadLocksInternal;
    LoopHolds& holds = *vm.ownership().loopHolds;
    Word& word = ThreadLocks::wordOf(array);
    if (word.load(std::memory_order_relaxed) & sharedBit)
        --holds.m_fencesLeft;
    else if (holds.m_refusals) {
        --holds.m_refusals;
        return false;
    } else {
        Ownership::adoptForLoop(vm, array);
        holds.m_slots[slot].store(array, std::memory_order_release);
        WTF::compilerFence();
        uint32_t header = Ownership::headerOf(word).load();
        if ((header & (Ownership::tagMask | lockBits)) == WTF::atomicLoad<MemoryOrder::Relaxed>(&vm.ownership().owned))
            return true;
    }
    return holds.tryHold(array, slot, Request::Row);
}

void LoopHolds::releaseVectors(VM& vm)
{
    static_assert(HeldVector::count <= numberOfSlots);
    LoopHolds& holds = *vm.ownership().loopHolds;
    for (unsigned slot = 0; slot < HeldVector::count; ++slot) {
        if (holds.m_slots[slot].load(std::memory_order_relaxed))
            holds.m_slots[slot].store(nullptr, std::memory_order_release);
        vm.heldVectors()[slot].length = 0;
    }
}

void LoopHolds::releaseAll()
{
    for (Slot& slot : m_slots)
        slot.store(nullptr, std::memory_order_release);
}

bool LoopHolds::holdsAny() const
{
    return std::ranges::any_of(m_slots, [](JSCell* held) { return held && held != revocableHoldOf(held); });
}

#if ASSERT_ENABLED
// Not by Ownership::s_wordsOfThread, which a burst without lists does not set.
LoopHolds* LoopHolds::ofCurrentBurst()
{
#if ENABLE(AOT)
    VM* vm = threadsEnabled() ? VMGroup::currentVM() : nullptr;
    if (!vm || !vm->group()->isRunning(*vm) || !vm->hasCompiledCode())
        return nullptr;
    for (AOT::Instance* instance : vm->aotState().instances) {
        if (LoopHolds* holds = instance->ownership.loopHolds; holds && (holds->m_isInBurst || holds->holdsAny()))
            return holds;
    }
#endif
    return nullptr;
}

void LoopHolds::checkMayStop()
{
    ASSERT_WITH_MESSAGE(!ofCurrentBurst(), "A thread may stop, wait or run JavaScript in a burst, outside its pauses");
}

void LoopHolds::checkMayStopForCollection()
{
    LoopHolds* holds = ofCurrentBurst();
    ASSERT_WITH_MESSAGE(!holds || !holds->holdsAny(), "A thread may stop while a burst holds a list");
}

void LoopHolds::willThrow()
{
    if (LoopHolds* holds = ofCurrentBurst()) {
        ASSERT(!holds->holdsAny());
        holds->m_isInBurst = false;
    }
}
#endif

bool LoopHolds::isAnyWanted() const
{
    return std::ranges::any_of(m_slots, [](JSCell* held) { return held && (ThreadLocks::wordOf(held).load(std::memory_order_relaxed) & ThreadLocks::heldBit); });
}

bool LoopHolds::mayAnyHaveGrown()
{
    if (m_someListWasWrittenByAll.load()) {
        m_someListWasWrittenByAll = false;
        return true;
    }
    return std::ranges::any_of(m_slots, [](JSCell* held) { return held && AOT::Ownership::isWrittenByAll(AOT::Ownership::tagOf(held)); });
}

void LoopHolds::tellHoldersThatListMayHaveGrown(JSCell* cell)
{
    for (LoopHolds* holds = firstHolderOf(cell); holds; holds = holds->m_next ? holds->m_next->thisOrNextHolderOf(cell) : nullptr)
        holds->m_someListWasWrittenByAll = true;
}

void LoopHolds::keepHoldWithoutTag(JSCell* cell)
{
    if (cell->indexingType() & IsArray && std::ranges::any_of(m_slots, [&](JSCell* held) { return revocableHoldOf(held) == revocableHoldOf(cell); }))
        ThreadLocks::wordOf(cell).fetch_or(ThreadLocks::sharedBit);
}

LoopHolds* LoopHolds::firstHolderOf(JSCell* cell)
{
    LoopHolds* first = s_firstLoopHolds.load();
    if (!first || !(cell->indexingType() & IsArray))
        return nullptr;
    auto& version = versionForPreemptedLoops(cell);
    if (uint64_t seen = version.load(); seen & 1)
        version.compare_exchange_strong(seen, seen + 1);
    auto changeLimits = [&](int32_t from, int32_t to) {
        bool hasChanged = false;
        for (LoopHolds* holds = first; holds; holds = holds->m_next) {
            if (int32_t expected = from; holds->m_limitWithoutFence.load() == from)
                hasChanged |= holds->m_limitWithoutFence.compare_exchange_strong(expected, to);
        }
        return hasChanged;
    };
    LoopHolds* unfenced = first;
    while (unfenced && unfenced->m_limitWithoutFence.load() == fences)
        unfenced = unfenced->m_next;
    if (unfenced) {
        // Each thread then fences for itself, until that has cost it several times as much as this.
        static constinit Lock lock;
        Locker locker { lock };
        if (changeLimits(limitOfSharedWords, isToldToFence)) {
            AOT::Ownership::fenceAllCoresForLoops();
            changeLimits(isToldToFence, fences);
        }
    }
    return first->thisOrNextHolderOf(cell);
}

LoopHolds* LoopHolds::thisOrNextHolderOf(JSCell* cell)
{
    auto keepsCell = [&](Slot& slot) {
        JSCell* held = slot.load();
        return held == cell || (held == revocableHoldOf(cell) && !slot.compare_exchange_strong(held, nullptr));
    };
    LoopHolds* holds = this;
    while (holds && std::ranges::none_of(holds->m_slots, keepsCell))
        holds = holds->m_next;
    return holds;
}

static constinit std::atomic<uint64_t> s_numberOfStopsForAnyChange;

void LoopHolds::didStopOtherThreads()
{
    ++s_numberOfStopsForAnyChange;
}

void LoopHolds::lend()
{
    ASSERT(!m_numberOfListsLent);
    for (Slot& slot : m_slots) {
        if (JSCell* cell = slot.load(std::memory_order_relaxed)) {
            // It is held by its tag. The collector drops that, and an unlock by this thread could overwrite the bit of keepHoldWithoutTag().
            if (!(ThreadLocks::wordOf(cell).load() & ThreadLocks::sharedBit))
                ThreadLocks::wordOf(cell).fetch_or(ThreadLocks::sharedBit);
            slot.store(revocableHoldOf(cell));
            ++m_numberOfListsLent;
        }
    }
}

bool LoopHolds::takeBack()
{
    for (Slot& slot : m_slots) {
        if (JSCell* lent = slot.load())
            m_numberOfListsLent -= slot.compare_exchange_strong(lent, std::bit_cast<JSCell*>(std::bit_cast<uintptr_t>(lent) - 1));
    }
    return !std::exchange(m_numberOfListsLent, 0);
}

bool LoopHolds::letOtherThreadsRun(VM& vm)
{
    auto isOnlyShared = [](JSCell* list) {
        return (ThreadLocks::wordOf(list).load() & (ThreadLocks::sharedBit | ThreadLocks::heldBit)) == ThreadLocks::sharedBit;
    };
    // The loop may have kept only the storage.
    JSCell* volatile lists[numberOfSlots] { };
    std::array<uint64_t, numberOfSlots> versions { };
    for (unsigned i = 0; i < numberOfSlots; ++i) {
        JSCell* list = m_slots[i].load(std::memory_order_relaxed);
        if (!list)
            continue;
        lists[i] = list;
        // The other Threads have the same tag, and would write without a lock.
        ThreadLocks::wordOf(list).fetch_or(ThreadLocks::sharedBit);
        versions[i] = versionForPreemptedLoops(list).fetch_or(1) | 1;
        // A writer sets heldBit and then looks at the version.
        if (!isOnlyShared(list))
            return false;
    }
    bool mayHaveGrown = mayAnyHaveGrown();
    uint64_t numberOfStops = s_numberOfStopsForAnyChange.load();
    releaseAll();

    ++m_numberOfPreemptedLoops;
    ThreadCarrier::preemptIfRequested(vm);
    --m_numberOfPreemptedLoops;

    bool isUnchanged = numberOfStops == s_numberOfStopsForAnyChange.load();
    for (unsigned i = 0; i < numberOfSlots && isUnchanged; ++i) {
        if (JSCell* list = lists[i]) {
            m_slots[i].store(list);
            isUnchanged = isOnlyShared(list) && versionForPreemptedLoops(list).load() == versions[i];
        }
    }
    if (!isUnchanged) {
        releaseAll();
        return false;
    }
    if (mayHaveGrown)
        m_someListWasWrittenByAll = true;
    ThreadCarrier::of(vm).didResumeBurst();
    return true;
}

bool LoopHolds::stopAtSafepoint(VM& vm)
{
    // The collector drops the tags.
    if (mayAnyHaveGrown())
        m_someListWasWrittenByAll = true;

    // The loop may have kept only the storage, and isAnyWanted() reads the cell.
    JSCell* volatile cells[numberOfSlots] { };
    for (unsigned i = 0; i < numberOfSlots; ++i)
        cells[i] = m_slots[i].load(std::memory_order_relaxed);
    lend();

    uint64_t numberOfStops = s_numberOfStopsForAnyChange.load();
    vm.traps().handleTraps(VMTraps::NeedSafepoint);
    bool nothingHasChanged = numberOfStops == s_numberOfStopsForAnyChange.load();

    for (JSCell* cell : cells)
        ensureStillAliveHere(cell);
    return takeBack() && nothingHasChanged;
}

void ThreadLocks::lockCell(Word& word)
{
    ASSERT(!isInLoopWithHolds());
    ThreadLocksInternal::sleepForTesting();
    ThreadLocksInternal::validateOrder(word, Kind::Cell);
    ThreadLocksInternal::lockCell<Kind::Cell>(word);
    ThreadLocksInternal::tellSharingCheck(word, [](auto& check, JSCell* cell) { check.didLock(cell); });
}

void ThreadLocks::lock(Word& word, Kind kind)
{
    if (kind == Kind::Cell) [[unlikely]]
        return lockCell(word);
    ASSERT(!isInLoopWithHolds());
    ThreadLocksInternal::sleepForTesting();
    ThreadLocksInternal::validateOrder(word, kind);
    ThreadLocksInternal::lock(word, kind);
}

void ThreadLocks::setSpinsLong(bool spinsLong)
{
    ThreadLocksInternal::s_spinsLong = spinsLong;
}

bool ThreadLocks::tryLock(Word& word, Kind kind)
{
    return ThreadLocksInternal::tryLock(word, kind);
}

void ThreadLocks::lockShared(Word& word)
{
    ASSERT(!isInLoopWithHolds());
    ThreadLocksInternal::sleepForTesting();
    ThreadLocksInternal::validateOrder(word, Kind::SharedCell);
    ThreadLocksInternal::lockShared(word, nullptr);
}

void ThreadLocks::lockCellShared(Word& word)
{
    ASSERT(!isInLoopWithHolds());
    ThreadLocksInternal::sleepForTesting();
    ThreadLocksInternal::validateOrder(word, Kind::SharedCell);
    ThreadLocksInternal::lockCell<Kind::SharedCell>(word);
    ThreadLocksInternal::tellSharingCheck(word, [](auto& check, JSCell* locked) { check.didLockShared(locked); });
}

auto ThreadLocks::lockCellUnlessHeld(Word& word) -> Word*
{
    return ThreadLocksInternal::lockCellUnlessHeld<Kind::Cell>(word);
}

auto ThreadLocks::lockCellSharedUnlessHeld(Word& word) -> Word*
{
    return ThreadLocksInternal::lockCellUnlessHeld<Kind::SharedCell>(word);
}

void ThreadLocks::lockTableAsItIs(const JSCell* cell, Kind kind)
{
    ASSERT(!isInLoopWithHolds());
    Word& word = wordOf(cell);
    ThreadLocksInternal::sleepForTesting();
    ThreadLocksInternal::validateOrder(word, kind);
    if (kind == Kind::Cell)
        ThreadLocksInternal::lock(word, kind);
    else
        ThreadLocksInternal::lockShared(word, cell);
    ThreadLocksInternal::s_current.top[-1].isOfTable = true;
    ThreadLocksInternal::tellSharingCheck(word, [kind](auto& check, JSCell* locked) { kind == Kind::Cell ? check.didLock(locked) : check.didLockShared(locked); });
}

void ThreadLocks::unlock(Word& word)
{
    ThreadLocksInternal::tellSharingCheck(word, [](auto& check, JSCell* cell) { check.willUnlock(cell); });
    ThreadLocksInternal::unlock(word);
    ThreadLocksInternal::sleepForTesting();
}

bool ThreadLocks::holdsAny()
{
    return ThreadLocksInternal::s_current.top[-1].word;
}

JSCell* ThreadLocks::innermostCell()
{
    auto& entry = ThreadLocksInternal::s_current.top[-1];
    return entry.isOfCell ? ThreadLocksInternal::cellOf(*entry.word) : nullptr;
}

JSCell* ThreadLocks::nextExclusiveCell(size_t& position)
{
    for (auto entries = ThreadLocksInternal::activeEntries(); position < entries.size();) {
        if (auto& entry = entries[position++]; entry.isOfCell && entry.kind == Kind::Cell)
            return ThreadLocksInternal::cellOf(*entry.word);
    }
    return nullptr;
}

NEVER_INLINE bool ThreadLocks::holds(Word& word)
{
    return outermostEntryOf(ThreadLocksInternal::activeEntries(), word);
}

bool ThreadLocks::holdsExclusively(Word& word)
{
    return hasExclusiveEntryOf(ThreadLocksInternal::activeEntries(), word);
}

bool ThreadLocks::isBorrowedForReading(Word& word)
{
    auto* entry = outermostEntryOf(ThreadLocksInternal::activeEntries(), word);
    return entry && entry->hasLoans && !holdsExclusively(word);
}

auto ThreadLocks::slotOfMachineCode() -> Slot*
{
#if ENABLE(AOT)
    using Record = ThreadLocksInternal::ThreadRecord;
    static_assert(OBJECT_OFFSETOF(Record, keysUntilSample) == OBJECT_OFFSETOF(Record, slots) + Record::numberOfSlotsOfLockers * sizeof(Slot) + AOT::StripedTable::offsetOfCountdownFromSlot);
#endif
    return &ThreadLocksInternal::currentRecord().slots[ThreadLocksInternal::ThreadRecord::numberOfSlotsOfLockers];
}

unsigned ThreadLocks::suspend()
{
    LoopHolds::checkMayStop();
    if (!ThreadLocksInternal::s_current.top[-1].word) [[likely]]
        return 0;
    return ThreadLocksInternal::suspendSlow();
}

void ThreadLocks::setSuspendedAside(void (*function)(const void*), const void* argument)
{
    using namespace ThreadLocksInternal;
    ASSERT(!holdsAny());
    Entry* first = currentRecord().entries.begin() + 1;
    Vector<Entry> entries { std::span { first, std::exchange(s_current.top, first) } };
    function(argument);
    for (Entry& entry : entries)
        push(entry.word, entry.kind, entry.isOfCell) = entry;
}

void ThreadLocks::resume(unsigned)
{
    ThreadLocksInternal::resume();
}

bool EngineLocker::isHeld(EngineLock which)
{
    VM* vm = VMGroup::currentVM();
    return !vm || vm->heap.worldIsStopped() || vm->group()->currentThreadHasStoppedOthers() || ThreadLocks::holds(vm->group()->engineLock(which).word());
}

ThreadLocks::Word* EngineLocker::lock(EngineLock which)
{
    // The collector's helpers have no VM.
    static constinit SharedStateLock lockOfThreadsWithoutVM;
    VM* vm = VMGroup::currentVM();
    ASSERT(vm || Thread::mayBeGCThread());
    ThreadLocks::Word& word = (vm ? vm->group()->engineLock(which) : lockOfThreadsWithoutVM).word();
    ThreadLocks::lock(word, ThreadLocks::Kind::Group);
    return &word;
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
