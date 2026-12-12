/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "AOTInstance.h"
#include "JSCell.h"
#include "ThreadLocks.h"

// "Memory order" in docs/Threads.md says what other platforms would need.
#if ENABLE(AOT) && OS(LINUX) && !OS(ANDROID) && CPU(X86_64) && !defined(BUN_HARDENED)
#define AOT_HAS_OWNERS 1
#else
#define AOT_HAS_OWNERS 0
#endif

// Which thread may use a cell without its lock (docs/Threads.md, "Owners").
namespace JSC::AOT::Ownership {

// Further values of the cell state. To the collector they are all "not black", and it drops them when it visits the cell.
enum Tag : uint8_t {
    Unowned = 3, // A thread other than its maker has locked it.
    Closed, // It has had one of the next two tags, and a locker took that back.
    SharedRead, // Any thread does without the lock what it could do under a shared one.
    SharedWrite, // An array. Any thread reads, overwrites and appends without the lock.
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

// Added to the cell of a section. The others are the thread's own.
constexpr uintptr_t sectionUsesOtherCells = 1;

constexpr bool isOn() { return AOT_HAS_OWNERS; }

ALWAYS_INLINE std::atomic<uint32_t>& headerOf(ThreadLocks::Word& word) { return *std::bit_cast<std::atomic<uint32_t>*>(&word); }
ALWAYS_INLINE JSCell* cellOf(ThreadLocks::Word& word) { return std::bit_cast<JSCell*>(std::bit_cast<uintptr_t>(&word) - ThreadLocks::offsetOfWordInCell); }

// Negative for a cell in a frame.
ALWAYS_INLINE int tagIn(uint32_t header) { return static_cast<int32_t>(header) >> tagShift; }
ALWAYS_INLINE int tagOf(const JSCell* cell) { return static_cast<int8_t>(std::bit_cast<const std::atomic<uint8_t>*>(cell)[JSCell::cellStateOffset()].load(std::memory_order_acquire)); }
ALWAYS_INLINE bool isWrittenByAll(int tag) { return tag == SharedWrite; }

#if ENABLE(AOT)

extern constinit thread_local OwnershipWords* s_wordsOfThread;
void forgetWordsOfThread();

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

constexpr bool mayHaveOwner(JSType type)
{
    return type == CompiledObjectType || type == ArrayType || type == FinalObjectType || type == JSMapType || type == JSSetType || type == JSWeakMapType || type == JSWeakSetType
        || type == JSArrayIteratorType || type == JSMapIteratorType || type == JSSetIteratorType
        || type == JSGeneratorType || type == JSAsyncGeneratorType;
}

ALWAYS_INLINE void beginSection(OwnershipWords& words, JSCell* cell)
{
    WTF::atomicStore<MemoryOrder::Relaxed>(&words.section, cell);
    WTF::compilerFence();
}

ALWAYS_INLINE void endSection(OwnershipWords& words)
{
    WTF::atomicStore<MemoryOrder::Release>(&words.section, static_cast<JSCell*>(nullptr));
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
    auto* instance = std::bit_cast<Instance*>(std::bit_cast<uintptr_t>(&words) - AOT_INSTANCE_OFFSET(ownership));
    return &cell->owningVM() == instance->vm ? own : tag;
}

// In place of a SharedCellLocker, for code that takes no lock and allocates no cell.
ALWAYS_INLINE bool tryBeginSectionToRead(OwnershipWords& words, JSCell* cell)
{
    if (!AOT_HAS_OWNERS)
        return false;
    beginSection(words, cell);
    int tag = tagOf(cell);
    if (tag == tagIn(WTF::atomicLoad<MemoryOrder::Acquire>(&words.owned)) || tag == tagIn(WTF::atomicLoad<MemoryOrder::Acquire>(&words.sharedRead))) [[likely]]
        return true;
    endSection(words);
    return false;
}

// No lock bit may be set on a cell that another thread owns. Gives a header in which none does.
uint32_t takeFromOtherOwner(JSCell*);

// With the held bit. Takes back what all threads may do without the lock.
void close(JSCell*);
void tryCloseForLoop(JSCell*);

bool canFenceAllCores();
void fenceAllCoresForLoops();

// For a push that the stub could not do. Zero if the array has to be locked for it, or else the new length.
uint32_t tryAppendWithoutLock(Instance&, JSArray*, JSValue);

#else // ENABLE(AOT)

using OneElementLocker = SharedCellLocker;
constexpr bool s_lockerLetsOthersAppend = false;
inline void forgetWordsOfThread() { }
inline uint32_t takeFromOtherOwner(JSCell* cell) { return headerOf(ThreadLocks::wordOf(cell)).load(); }
inline void close(JSCell*) { }
inline void tryCloseForLoop(JSCell*) { }
inline bool canFenceAllCores() { return false; }
inline void fenceAllCoresForLoops() { }

#endif // ENABLE(AOT)

} // namespace JSC::AOT::Ownership
