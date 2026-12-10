/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadLocks.h"

#include "JSCInlines.h"
#include "VMGroup.h"
#include <wtf/NeverDestroyed.h>
#include <wtf/ThreadSpecific.h>

namespace JSC {

static_assert(ThreadLocks::heldBit == IndexingTypeLockIsHeld && ThreadLocks::sharedBit == IndexingTypeLockHasParked);
static_assert(ThreadLocks::offsetOfWordInCell == JSCell::indexingTypeAndMiscOffset());

static constinit thread_local ThreadLocks* s_currentThreadLocks;
// Only grows. The record of a thread that has ended goes to the next one.
static constinit std::atomic<ThreadLocks*> s_firstThreadLocks;
static constinit Lock s_lockOfWaiters;

ALWAYS_INLINE ThreadLocks& ThreadLocks::current()
{
    if (ThreadLocks* locks = s_currentThreadLocks) [[likely]]
        return *locks;
    return createForCurrentThread();
}

NEVER_INLINE ThreadLocks& ThreadLocks::createForCurrentThread()
{
    struct Returner {
        ~Returner() { std::exchange(s_currentThreadLocks, nullptr)->m_isInUse.store(false); }
    };
    static LazyNeverDestroyed<ThreadSpecific<Returner, WTF::CanBeGCThread::True>> returner;
    static std::once_flag once;
    std::call_once(once, [] {
        returner.construct();
    });
    static_cast<void>(*returner.get());

    ThreadLocks* locks = s_firstThreadLocks.load();
    while (locks && (locks->m_isInUse.load() || locks->m_isInUse.exchange(true)))
        locks = locks->m_next;
    if (!locks) {
        locks = new (NotNull, fastAlignedMalloc(alignof(ThreadLocks), sizeof(ThreadLocks))) ThreadLocks;
        while (!s_firstThreadLocks.compare_exchange_weak(locks->m_next, locks)) { }
    }
    s_currentThreadLocks = locks;
    return *locks;
}

static ALWAYS_INLINE bool trySetHeldBit(ThreadLocks::Word& word, uint8_t unless)
{
    uint8_t bits = word.load(std::memory_order_relaxed);
    return !(bits & unless) && word.compare_exchange_strong(bits, bits | ThreadLocks::heldBit);
}

// Code that reads without the lock takes a clear heldBit to mean that it has seen none of the holder's stores.
static ALWAYS_INLINE void didSetHeldBit()
{
    WTF::storeStoreFence();
}

ALWAYS_INLINE bool ThreadLocks::excludesOthersFrom(Word& word) const
{
    for (auto& entry : activeEntries()) {
        if (entry.word == &word && (entry.hold == Hold::Bit || entry.hold == Hold::Borrowed))
            return true;
    }
    return false;
}

bool ThreadLocks::hasSlotFor(Word& word) const
{
    for (auto& slot : m_sharedWords) {
        if (slot.load() == &word)
            return true;
    }
    return false;
}

ALWAYS_INLINE bool ThreadLocks::tryTakeSlot(Word& word)
{
    if ((word.load(std::memory_order_relaxed) & (heldBit | sharedBit)) != sharedBit)
        return false;
    for (auto& slot : m_sharedWords) {
        if (slot.load(std::memory_order_relaxed))
            continue;
        slot.store(&word);
        if ((word.load() & (heldBit | sharedBit)) == sharedBit)
            return true;
        slot.store(nullptr, std::memory_order_relaxed);
        break;
    }
    return false;
}

void ThreadLocks::lock(Word& word, Kind kind)
{
    ThreadLocks& locks = current();
    if (trySetHeldBit(word, heldBit | sharedBit)) [[likely]] {
        didSetHeldBit();
        locks.m_entries.append({ &word, kind, Hold::Bit });
        return;
    }
    bool isNested = !(word.load(std::memory_order_relaxed) & sharedBit) && locks.excludesOthersFrom(word);
    locks.m_entries.append({ &word, kind, Hold::None });
    if (!isNested)
        locks.acquireSlow(locks.m_entries.last());
}

bool ThreadLocks::tryLock(Word& word, Kind kind)
{
    if (!trySetHeldBit(word, heldBit | sharedBit))
        return false;
    didSetHeldBit();
    current().m_entries.append({ &word, kind, Hold::Bit });
    return true;
}

void ThreadLocks::lockShared(Word& word, const JSCell* cell)
{
    ThreadLocks& locks = current();
    if (locks.tryTakeSlot(word)) {
        locks.m_entries.append({ &word, Kind::SharedCell, Hold::Slot });
        return;
    }

    // The next writer pays for sharedBit with a look at every thread, so it is set for a sample of the reads only.
    // The period is prime so that a loop over a few cells gets to each of them.
    constexpr unsigned samplingPeriod = 61;
    if (++locks.m_sharedAcquisitionsSinceSample >= samplingPeriod) [[unlikely]] {
        uint8_t bits = word.load(std::memory_order_relaxed);
        bool isOwnCell = cell && &cell->owningVM() == VMGroup::currentVM();
        if (isOwnCell || (!(bits & heldBit) && word.compare_exchange_strong(bits, bits | sharedBit)))
            locks.m_sharedAcquisitionsSinceSample = 0;
    }
    if (trySetHeldBit(word, heldBit | sharedBit)) [[likely]] {
        didSetHeldBit();
        locks.m_entries.append({ &word, Kind::SharedCell, Hold::Bit });
        return;
    }
    locks.m_entries.append({ &word, Kind::SharedCell, Hold::None });
    locks.acquireSlow(locks.m_entries.last());
}

NEVER_INLINE void ThreadLocks::acquireSlow(Entry& entry)
{
    Word& word = *entry.word;
    bool isShared = entry.kind == Kind::SharedCell;
    bool isNested = excludesOthersFrom(word);
    if (isShared && (isNested || hasSlotFor(word)))
        return;

    if (!isNested) {
        bool didAcquire = waitOrBorrow(entry, Awaited::Holder, [&] {
            if (isShared && tryTakeSlot(word))
                entry.hold = Hold::Slot;
            else if (trySetHeldBit(word, heldBit))
                entry.hold = Hold::Bit;
            return entry.hold != Hold::None;
        });
        if (!didAcquire)
            entry.hold = Hold::Borrowed;
        didSetHeldBit();
    }
    if (isShared || !(word.load(std::memory_order_relaxed) & sharedBit))
        return;

    ThreadLocks* other = s_firstThreadLocks.load();
    bool didDrain = waitOrBorrow(entry, Awaited::SharedHolders, [&] {
        while (other && (other == this || !other->hasSlotFor(word)))
            other = other->m_next;
        return !other;
    });
    if (didDrain && !hasSlotFor(word))
        word.fetch_and(static_cast<uint8_t>(~sharedBit));
}

template<typename Attempt>
bool ThreadLocks::waitOrBorrow(Entry& entry, Awaited awaited, const Attempt& attempt)
{
    for (unsigned round = 0; round < 40; ++round) {
        if (attempt())
            return true;
        if (round < 24)
            spinLoopPause(std::min(1u << round, 32u));
        else
            Thread::yield();
    }

    auto backOff = [](unsigned round) {
        sleep(Seconds::fromMicroseconds(std::min(10u * (round + 1), 500u)));
    };

    // A thread that holds nothing is in no cycle.
    if (activeEntries().size() == 1 && awaited == Awaited::Holder) {
        for (unsigned round = 0; !attempt(); ++round)
            backOff(round);
        return true;
    }

    unsigned roundsBeforeBorrowing = entry.kind == Kind::SharedCell || Thread::mayBeGCThread() ? 0 : entry.kind == Kind::Engine ? 200 : 4;
    for (unsigned round = 0; ; ++round) {
        {
            Locker locker { s_lockOfWaiters };
            m_awaitedWord = entry.word;
            m_awaited = awaited;
            if (!m_numberOfBorrowers) {
                bool didAcquire = attempt();
                if (didAcquire || (round >= roundsBeforeBorrowing && tryBorrow(entry))) {
                    m_awaitedWord = nullptr;
                    return didAcquire;
                }
            }
        }
        backOff(round);
    }
}

// Both are waiting.
bool ThreadLocks::isBlockedBy(const ThreadLocks& other) const
{
    if (m_awaited == Awaited::Holder ? other.excludesOthersFrom(*m_awaitedWord) : other.hasSlotFor(*m_awaitedWord))
        return true;
    return other.m_loans.containsIf([&](auto& loan) {
        return loan.lender == this;
    });
}

// If everything in this thread's way is itself waiting for this thread, this thread goes ahead, and the others stay where
// they are until it unlocks. To them it is as if taking their inner lock had called a function that used the outer cell.
bool ThreadLocks::tryBorrow(Entry& entry)
{
    Word& word = *entry.word;
    Vector<ThreadLocks*, 8> stuck { this };
    for (size_t i = 0; i < stuck.size(); ++i) {
        for (ThreadLocks* other = s_firstThreadLocks.load(); other; other = other->m_next) {
            if (other->m_awaitedWord && !stuck.contains(other) && other->isBlockedBy(*stuck[i]))
                stuck.append(other);
        }
    }

    Vector<ThreadLocks*, 4> lenders;
    for (ThreadLocks* other = s_firstThreadLocks.load(); other; other = other->m_next) {
        if (other == this)
            continue;
        bool isInTheWay = other->m_loans.containsIf([&](auto& loan) {
            return loan.word == &word;
        });
        isInTheWay |= m_awaited == Awaited::Holder ? other->m_awaitedWord && other->excludesOthersFrom(word) : other->hasSlotFor(word);
        if (!isInTheWay)
            continue;
        if (!stuck.contains(other))
            return false;
        lenders.append(other);
    }

    for (ThreadLocks* lender : lenders) {
        ++lender->m_numberOfBorrowers;
        m_loans.append({ lender, &word, static_cast<unsigned>(&entry - m_entries.begin()) });
    }
    return !lenders.isEmpty();
}

NEVER_INLINE void ThreadLocks::repayLoans(Entry& entry)
{
    Locker locker { s_lockOfWaiters };
    m_loans.removeAllMatching([&](auto& loan) {
        if (&m_entries[loan.entryIndex] != &entry)
            return false;
        --loan.lender->m_numberOfBorrowers;
        return true;
    });
}

ALWAYS_INLINE void ThreadLocks::release(Entry& entry)
{
    Hold hold = std::exchange(entry.hold, Hold::None);
    if (hold == Hold::Bit && entry.kind == Kind::CellForCollector)
        entry.word->fetch_and(static_cast<uint8_t>(~heldBit), std::memory_order_release);
    else if (hold == Hold::Bit)
        entry.word->store(entry.word->load(std::memory_order_relaxed) & ~heldBit, std::memory_order_release);
    else if (hold == Hold::Slot) {
        for (auto& slot : m_sharedWords) {
            if (slot.load(std::memory_order_relaxed) == entry.word) {
                slot.store(nullptr, std::memory_order_release);
                break;
            }
        }
    }
    if (!m_loans.isEmpty()) [[unlikely]]
        repayLoans(entry);
}

void ThreadLocks::unlock(Word& word)
{
    ThreadLocks& locks = *s_currentThreadLocks;
    size_t index = locks.m_entries.size() - 1;
    while (locks.m_entries[index].word != &word) [[unlikely]]
        --index;
    ASSERT(index >= locks.m_firstActiveEntry);
    locks.release(locks.m_entries[index]);
    // An entry that is unlocked out of order stays in its place, because loans name entries by index.
    locks.m_entries[index].word = nullptr;
    while (locks.m_entries.size() > locks.m_firstActiveEntry && !locks.m_entries.last().word)
        locks.m_entries.removeLast();
}

bool ThreadLocks::holdsAny()
{
    ThreadLocks* locks = s_currentThreadLocks;
    return locks && locks->m_entries.size() != locks->m_firstActiveEntry;
}

bool ThreadLocks::holds(Word& word)
{
    return std::ranges::any_of(current().activeEntries(), [&](auto& entry) {
        return entry.word == &word;
    });
}

bool ThreadLocks::holdsExclusively(Word& word)
{
    return std::ranges::any_of(current().activeEntries(), [&](auto& entry) {
        return entry.word == &word && entry.kind != Kind::SharedCell;
    });
}

unsigned ThreadLocks::suspend()
{
    if (!holdsAny()) [[likely]]
        return 0;
    ThreadLocks& locks = *s_currentThreadLocks;
    for (size_t index = locks.m_entries.size(); index-- > locks.m_firstActiveEntry;)
        locks.release(locks.m_entries[index]);
    return std::exchange(locks.m_firstActiveEntry, locks.m_entries.size()) + 1;
}

void ThreadLocks::resume(unsigned token)
{
    ASSERT(!holdsAny());
    ThreadLocks& locks = *s_currentThreadLocks;
    locks.m_firstActiveEntry = token - 1;
    for (auto& entry : locks.m_entries.mutableSubspan(locks.m_firstActiveEntry)) {
        if (entry.word)
            locks.acquireSlow(entry);
    }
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
    ThreadLocks::Word& word = (vm ? vm->group()->engineLock(which) : lockOfThreadsWithoutVM).word();
    ThreadLocks::lock(word, ThreadLocks::Kind::Engine);
    return &word;
}

} // namespace JSC
