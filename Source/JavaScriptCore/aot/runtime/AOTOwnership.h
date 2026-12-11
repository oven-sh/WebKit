/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTInstance.h"
#include "ThreadLocks.h"

#if OS(LINUX) && CPU(X86_64) && !defined(BUN_HARDENED)
#define AOT_HAS_OWNERS 1
#else
#define AOT_HAS_OWNERS 0
#endif

// Which thread may use a cell without its lock (docs/Threads.md, "Owners").
namespace JSC::AOT::Ownership {

// Further values of the cell state. To the collector they are all "not black", and it drops them when it visits the cell.
enum Tag : uint8_t {
    Unowned = 3, // A thread other than its maker has locked it.
    Closed, // It has had one of the next three tags, and a locker took that back.
    SharedRead, // Any thread does without the lock what it could do under a shared one.
    SharedWrite, // An array. Any thread reads, overwrites and appends without the lock.
    Segmented, // The same, after it has grown.
    BeingTaken,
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

// The letters of the variable TTL, which the compiler and the program both read.
enum class Switch : char {
    Off = 'o',
    NoWatchpoints = 'f', // A section begins with a fence, so that nobody needs a barrier.
    FireOnce = '1', // A watchpoint is not set again.
    Segments = 's', // Otherwise a SharedWrite array is closed and copied when it grows.
    NoInlineForms = 'i',
    Counts = 'c',
    Stress = 'x',
    UnsoundNoSections = 'H',
    UnsoundNoValidation = 'V',
    UnsoundNoWaiting = 'W',
};
JS_EXPORT_PRIVATE bool has(Switch);
inline bool isOn() { return AOT_HAS_OWNERS && !has(Switch::Off); }
inline bool hasInlineForms() { return isOn() && !has(Switch::NoInlineForms); }

enum class Counter : uint8_t { Sections, Locks, LocksWhileUnwatched, Reviews, Claims, Takes, TakesByReaders, OpenedForReading, OpenedForWriting, Closes, Segmentations, Fragments, Barriers, Firings };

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
        m_word = &ThreadLocks::wordOf(cell);
        s_lockerLetsOthersAppend = true;
        ThreadLocks::lockShared(*m_word, cell);
        s_lockerLetsOthersAppend = false;
    }
};

void didCreateInstance(Instance&);
void willDestroyInstance(Instance&);
void willBeginMarking(VM&);
void setIsMarking(Instance&, bool);

constexpr bool mayHaveOwner(JSType type)
{
    return type == CompiledObjectType || type == ArrayType || type == FinalObjectType || type == JSMapType || type == JSSetType || type == JSWeakMapType || type == JSWeakSetType;
}

ALWAYS_INLINE std::atomic<uint32_t>& headerOf(ThreadLocks::Word& word) { return *std::bit_cast<std::atomic<uint32_t>*>(&word); }
ALWAYS_INLINE JSCell* cellOf(ThreadLocks::Word& word) { return std::bit_cast<JSCell*>(std::bit_cast<uintptr_t>(&word) - ThreadLocks::offsetOfWordInCell); }

// Negative for a cell in a frame.
ALWAYS_INLINE int tagIn(uint32_t header) { return static_cast<int32_t>(header) >> tagShift; }
ALWAYS_INLINE int tagOf(const JSCell* cell) { return static_cast<int8_t>(std::bit_cast<const std::atomic<uint8_t>*>(cell)[JSCell::cellStateOffset()].load(std::memory_order_acquire)); }
ALWAYS_INLINE bool isWrittenByAll(int tag) { return tag == SharedWrite || tag == Segmented; }

ALWAYS_INLINE void beginSection(OwnershipWords& words, JSCell* cell)
{
    WTF::atomicStore<MemoryOrder::Relaxed>(&words.section, cell);
    if (words.sectionsAreFenced) [[unlikely]]
        WTF::storeLoadFence();
    WTF::compilerFence();
}

ALWAYS_INLINE void endSection(OwnershipWords& words)
{
    WTF::atomicStore<MemoryOrder::Release>(&words.section, static_cast<JSCell*>(nullptr));
}

// No lock bit may be set on a cell that another thread owns. Gives a header in which none does.
uint32_t takeFromOtherOwner(JSCell*, Use);

// With the held bit. Takes back what all threads may do without the lock.
void close(JSCell*);
void tryCloseForLoop(JSCell*);

// For a push that the stub could not do. Zero if the array has to be locked for it, or else the new length.
uint32_t tryAppendWithoutLock(Instance&, JSArray*, JSValue);

// Behind the vector of a segmented array's butterfly is the butterfly that has the elements below its own vector length.
constexpr uintptr_t isFirstFragment = 1;

} // namespace JSC::AOT::Ownership

#endif // ENABLE(AOT)
