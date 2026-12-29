/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "AOTInstance.h"
#include "JSCell.h"
#include "ThreadLocks.h"

// Which thread may use a cell without its lock (docs/Threads.md, "Owners").
namespace JSC::AOT::Ownership {

// Further values of the cell state. To the collector they are all "not black", and it drops them when it visits the cell.
enum Tag : uint8_t {
    Unowned = 3, // A thread other than its maker has locked it.
    Closed, // It has had one of the next two tags, and a locker took that back.
    SharedRead, // Any thread does without the lock what it could do under a shared one.
    SharedWrite, // An array. Any thread reads, overwrites and appends without the lock. With the JITs, a plain object that any thread uses Atomics on.
    BeingTaken = 8,
    FirstOwner,
    LastOwner = tautologicalThreshold,
    NoTag = 0xfe,
};

// In the second half of a cell's header.
constexpr unsigned tagShift = 24;
constexpr uint32_t tagMask = 0xffu << tagShift;
constexpr uint32_t lockBits = ThreadLocks::heldBit | ThreadLocks::sharedBit;

enum class Use : uint8_t { Read, ReadElement, Write, StoreElement };
constexpr bool onlyReads(Use use) { return use <= Use::ReadElement; }

// Added to the cell of a section that also uses OwnershipWords::secondCellOfSection.
constexpr uintptr_t sectionHasSecondCell = 1;

ALWAYS_INLINE std::atomic<uint32_t>& headerOf(ThreadLocks::Word& word) { return *std::bit_cast<std::atomic<uint32_t>*>(&word); }
ALWAYS_INLINE JSCell* cellOf(ThreadLocks::Word& word) { return std::bit_cast<JSCell*>(std::bit_cast<uintptr_t>(&word) - ThreadLocks::offsetOfWordInCell); }

// Negative for a cell in a frame.
ALWAYS_INLINE int tagIn(uint32_t header) { return static_cast<int32_t>(header) >> tagShift; }
ALWAYS_INLINE int tagOf(const JSCell* cell, std::memory_order order = std::memory_order_acquire) { return static_cast<int8_t>(std::bit_cast<const std::atomic<uint8_t>*>(cell)[JSCell::cellStateOffset()].load(order)); }
ALWAYS_INLINE bool isWrittenByAll(int tag) { return tag == SharedWrite; }

#if ENABLE(AOT)

extern constinit thread_local OwnershipWords* s_wordsOfThread;
void forgetWordsOfThread();
bool wordsOfThreadAreOfCurrentVM();

// A SharedCellLocker for one element or one look at the length, which leaves an array SharedWrite.
extern constinit thread_local bool s_lockerLetsOthersAppend;
class OneElementLocker : public ThreadLocker {
public:
    explicit OneElementLocker(const JSCell* cell)
    {
        if (!threadsEnabled())
            return;
        s_lockerLetsOthersAppend = true;
        lockCellWith<ThreadLocks::lockCellSharedUnlessHeld>(cell);
        s_lockerLetsOthersAppend = false;
    }
};

void didCreateInstance(Instance&);
void willDestroyInstance(Instance&);
void setIsMarking(Instance&, bool);

// The same with threadsUseJIT().
void didCreateVM(VM&);
void willDestroyVM(VM&);
void didChangeBarrier(VM&);
void useWordsOf(VM&);

// For a sample of the locks that the JIT's code takes, before it takes one.
void reviewWrite(VM&, JSCell*, bool isShared);
// Gives an array the thread's tag if it can. Otherwise the loop is going to set the shared bit.
void adoptForLoop(VM&, JSCell*);

constexpr bool mayHaveOwner(JSType type)
{
    return type == CompiledObjectType || type == ArrayType || type == FinalObjectType || type == JSMapType || type == JSSetType || type == JSWeakMapType || type == JSWeakSetType
        || type == JSArrayIteratorType || type == JSMapIteratorType || type == JSSetIteratorType
        || type == JSAsyncGeneratorType;
}

ALWAYS_INLINE void beginSection(OwnershipWords& words, JSCell* cell)
{
    ASSERT(wordsOfThreadAreOfCurrentVM());
    WTF::atomicStore<MemoryOrder::Relaxed>(&words.section, cell);
    WTF::compilerFence();
}

// Whoever waits for this orders it behind the rest of the section (fenceBehindSections()).
ALWAYS_INLINE void endSection(OwnershipWords& words)
{
    WTF::compilerFence();
    WTF::atomicStore<MemoryOrder::Relaxed>(&words.section, static_cast<JSCell*>(nullptr));
}

// In place of a CellLocker, for code that takes no lock and allocates no cell. Null unless the thread owns the cell.
ALWAYS_INLINE OwnershipWords* tryBeginSectionAsOwner(JSCell* cell)
{
    OwnershipWords& words = *s_wordsOfThread;
    if (tagOf(cell) != static_cast<int>(words.tag))
        return nullptr;
    beginSection(words, cell);
    int tag = tagOf(cell);
    if (tag == tagIn(WTF::atomicLoad<MemoryOrder::Acquire>(&words.owned)) && !(ThreadLocks::wordOf(cell).load(std::memory_order_relaxed) & lockBits)) [[likely]]
        return &words;
    endSection(words);
    return nullptr;
}

// What a cell that has this tag gets together with the held bit, as in adopt() of the stubs.
ALWAYS_INLINE int tagForLocker(JSCell* cell, int tag)
{
    OwnershipWords& words = *s_wordsOfThread;
    int own = tagIn(WTF::atomicLoad<MemoryOrder::Relaxed>(&words.owned));
    if (tag != static_cast<int>(CellState::DefinitelyWhite) || own < FirstOwner || cell->isPreciseAllocation())
        return tag;
    JSType type = cell->type();
    if (type == JSPromiseType ? WTF::atomicLoad<MemoryOrder::Relaxed>(&words.handsOverPromises) : type != ArrayType && type != FinalObjectType)
        return tag;
    return &cell->owningVM() == words.vm ? own : tag;
}

// In place of a SharedCellLocker, for code that takes no lock and allocates no cell.
ALWAYS_INLINE bool tryBeginSectionToRead(OwnershipWords& words, JSCell* cell)
{
    beginSection(words, cell);
    int tag = tagOf(cell);
    if (tag == tagIn(WTF::atomicLoad<MemoryOrder::Acquire>(&words.owned)) || tag == tagIn(WTF::atomicLoad<MemoryOrder::Acquire>(&words.sharedRead))) [[likely]]
        return true;
    endSection(words);
    return false;
}

// The same in place of a CellLocker.
ALWAYS_INLINE bool tryBeginSectionAsOwner(OwnershipWords& words, JSCell* cell)
{
    beginSection(words, cell);
    uint32_t header = headerOf(ThreadLocks::wordOf(cell)).load(std::memory_order_relaxed);
    if ((header & (tagMask | lockBits)) == WTF::atomicLoad<MemoryOrder::Relaxed>(&words.owned)) [[likely]]
        return true;
    endSection(words);
    return false;
}

// A stub calls this, with no lock and outside of any section, if the tag keeps it from locking, and for a sample of its other locks.
void review(Instance*);

// No lock bit may be set on a cell that another thread owns. Gives a header in which none does.
uint32_t takeFromOtherOwner(JSCell*);

// With the held bit. Takes back what all threads may do without the lock.
void close(JSCell*);

// With the JITs, for a plain object at whose lock Atomics have met another thread. Now and then this makes it SharedWrite.
bool tryOpenForAtomics(VM&, JSCell*);

ALWAYS_INLINE bool tryBeginSectionOfAtomics(OwnershipWords& words, JSCell* cell)
{
    beginSection(words, cell);
    if (int tag = tagOf(cell); tag == SharedWrite && tag == tagIn(WTF::atomicLoad<MemoryOrder::Acquire>(&words.sharedWrite)))
        return true;
    endSection(words);
    return false;
}
void tryCloseForLoop(JSCell*);

// The second fences the threads for which the first is true.
bool mayLoopWithoutFences();
void fenceAllCoresForLoops();

// For logJSThreadScheduler.
void dumpCounts(PrintStream&);

// For a push that the stub could not do. Zero if the array has to be locked for it, or else the new length.
uint32_t tryAppendWithoutLock(Instance&, JSArray*, JSValue);

#else // ENABLE(AOT)

using OneElementLocker = SharedCellLocker;
constexpr bool s_lockerLetsOthersAppend = false;
inline void forgetWordsOfThread() { }
inline void didCreateVM(VM&) { }
inline void willDestroyVM(VM&) { }
inline void didChangeBarrier(VM&) { }
inline void useWordsOf(VM&) { }
inline void reviewWrite(VM&, JSCell*, bool) { }
inline void adoptForLoop(VM&, JSCell*) { }
inline uint32_t takeFromOtherOwner(JSCell* cell) { return headerOf(ThreadLocks::wordOf(cell)).load(); }
inline void close(JSCell*) { }
inline void tryCloseForLoop(JSCell*) { }
inline void dumpCounts(PrintStream&) { }
inline bool mayLoopWithoutFences() { return false; }
inline void fenceAllCoresForLoops() { }

#endif // ENABLE(AOT)

} // namespace JSC::AOT::Ownership
