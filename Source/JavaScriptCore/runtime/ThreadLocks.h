/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/ThreadsEnabled.h>
#include <array>
#include <atomic>
#include <wtf/ForbidHeapAllocation.h>
#include <wtf/Noncopyable.h>
#include <wtf/Vector.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

class JSCell;

// The locks that one thread holds on cells and on the engine's shared state. Used with useJSThreads only.
// docs/Threads.md has the rules. A lock is two bits of a byte, whose other bits only the holder changes.
class alignas(64) ThreadLocks {
    WTF_MAKE_NONCOPYABLE(ThreadLocks);
public:
    using Word = std::atomic<uint8_t>;
    static constexpr uint8_t heldBit = 0x40;
    // Shared holders may have named the word in their m_sharedWords instead of setting heldBit.
    static constexpr uint8_t sharedBit = 0x80;

    static constexpr ptrdiff_t offsetOfWordInCell = 4;
    static Word& wordOf(const JSCell* cell) { return *std::bit_cast<Word*>(std::bit_cast<uintptr_t>(cell) + offsetOfWordInCell); }

    // In a cycle of waiting threads, the one with the lowest of these borrows the lock that it waits for.
    enum class Kind : uint8_t {
        SharedCell,
        // JSCell::cellLock(). The collector takes it on cells that no other thread can reach, whose header changes without it.
        CellForCollector,
        Cell,
        Engine,
    };

    JS_EXPORT_PRIVATE JSC_THREADS_CALL static void lock(Word&, Kind);
    JS_EXPORT_PRIVATE static bool tryLock(Word&, Kind);
    JS_EXPORT_PRIVATE JSC_THREADS_CALL static void lockShared(Word&, const JSCell*);
    JS_EXPORT_PRIVATE JSC_THREADS_CALL static void unlock(Word&);

    JS_EXPORT_PRIVATE static bool holdsAny();
    JS_EXPORT_PRIVATE static bool holds(Word&);
    JS_EXPORT_PRIVATE static bool holdsExclusively(Word&);

    // Returns what resume() takes, or zero if nothing was held.
    JS_EXPORT_PRIVATE JSC_THREADS_CALL static unsigned suspend();
    JS_EXPORT_PRIVATE JSC_THREADS_CALL static void resume(unsigned);

private:
    ThreadLocks() = default;

    enum class Hold : uint8_t { None, Bit, Slot, Borrowed };
    struct Entry {
        Word* word;
        Kind kind;
        Hold hold;
    };
    struct Loan {
        ThreadLocks* lender;
        Word* word;
        unsigned entryIndex;
    };
    enum class Awaited : uint8_t { Holder, SharedHolders };

    static ThreadLocks& current();
    static ThreadLocks& createForCurrentThread();

    std::span<const Entry> activeEntries() const { return m_entries.subspan(m_firstActiveEntry); }
    bool excludesOthersFrom(Word&) const;
    bool hasSlotFor(Word&) const;
    bool tryTakeSlot(Word&);
    void acquireSlow(Entry&);
    void release(Entry&);
    void repayLoans(Entry&);
    template<typename Attempt> bool waitOrBorrow(Entry&, Awaited, const Attempt&);
    bool tryBorrow(Entry&);
    bool isBlockedBy(const ThreadLocks&) const;

    Vector<Entry, 16> m_entries;
    unsigned m_firstActiveEntry { 0 };
    unsigned m_sharedAcquisitionsSinceSample { 0 };

    // While m_awaitedWord is set, other threads read these and the entries, under the lock of waiters.
    Word* m_awaitedWord { nullptr };
    Awaited m_awaited { Awaited::Holder };
    unsigned m_numberOfBorrowers { 0 };
    Vector<Loan> m_loans;

    alignas(64) std::array<std::atomic<Word*>, 6> m_sharedWords { };
    ThreadLocks* m_next { nullptr };
    std::atomic<bool> m_isInUse { true };
};

class ThreadLocker {
    WTF_MAKE_NONCOPYABLE(ThreadLocker);
public:
    ALWAYS_INLINE ~ThreadLocker() { unlockEarly(); }

    ALWAYS_INLINE void unlockEarly()
    {
        if (m_word) [[unlikely]]
            ThreadLocks::unlock(*std::exchange(m_word, nullptr));
    }

protected:
    ThreadLocker() = default;

    ThreadLocks::Word* m_word { nullptr };
};

// No other thread changes the cell, except while this one runs JavaScript or blocks. The cell may be null.
class CellLocker : public ThreadLocker {
public:
    ALWAYS_INLINE explicit CellLocker(const JSCell* cell)
    {
        if (threadsEnabled() && cell) [[unlikely]] {
            m_word = &ThreadLocks::wordOf(cell);
            ThreadLocks::lock(*m_word, ThreadLocks::Kind::Cell);
        }
    }
};

// Like CellLocker, for code that changes nothing. Several threads can hold it at once. One change is made under it:
// an element or a hole of an array is overwritten with a value that fits the array's shape. So read each element once.
class SharedCellLocker : public ThreadLocker {
public:
    ALWAYS_INLINE explicit SharedCellLocker(const JSCell* cell)
    {
        if (threadsEnabled() && cell) [[unlikely]] {
            m_word = &ThreadLocks::wordOf(cell);
            ThreadLocks::lockShared(*m_word, cell);
        }
    }
};

// The same lock, for shared state that is not a cell.
class SharedStateLock {
    WTF_MAKE_NONCOPYABLE(SharedStateLock);
public:
    constexpr SharedStateLock() = default;
    ThreadLocks::Word& word() const { return m_word; }

private:
    mutable ThreadLocks::Word m_word { 0 };
};

class SharedStateLocker : public ThreadLocker {
public:
    ALWAYS_INLINE explicit SharedStateLocker(const SharedStateLock& lock)
    {
        if (threadsEnabled()) [[unlikely]] {
            m_word = &lock.word();
            ThreadLocks::lock(*m_word, ThreadLocks::Kind::Engine);
        }
    }
};

class SharedStateReadLocker : public ThreadLocker {
public:
    ALWAYS_INLINE explicit SharedStateReadLocker(const SharedStateLock& lock)
    {
        if (threadsEnabled()) [[unlikely]] {
            m_word = &lock.word();
            ThreadLocks::lockShared(*m_word, nullptr);
        }
    }
};

// The locks of the current thread's VMGroup.
enum class EngineLock : uint8_t {
    Modules, // The registries of modules and the statuses of their records.
    Code, // Parsing, generating and linking bytecode, and initializing a LazyProperty.
    Watchpoints, // Changing the state of a set. Whoever adds a watchpoint holds it from the test of the state on.
};
static constexpr unsigned numberOfEngineLocks = 3;

class EngineLocker : public ThreadLocker {
public:
    ALWAYS_INLINE explicit EngineLocker(EngineLock which)
    {
        if (threadsEnabled()) [[unlikely]]
            m_word = lock(which);
    }

    // For assertions. True where the lock is not needed.
    JS_EXPORT_PRIVATE static bool isHeld(EngineLock);

private:
    JS_EXPORT_PRIVATE JSC_THREADS_CALL static ThreadLocks::Word* lock(EngineLock);
};

// Lets go of all of the above. Around every entry into JavaScript and every wait for another thread.
class SuspendLocksScope {
    WTF_MAKE_NONCOPYABLE(SuspendLocksScope);
    WTF_FORBID_HEAP_ALLOCATION;
public:
    ALWAYS_INLINE SuspendLocksScope()
    {
        if (threadsEnabled()) [[unlikely]]
            m_token = ThreadLocks::suspend();
    }

    ALWAYS_INLINE ~SuspendLocksScope()
    {
        if (m_token) [[unlikely]]
            ThreadLocks::resume(m_token);
    }

private:
    unsigned m_token { 0 };
};

ALWAYS_INLINE void spinLoopPause(unsigned count)
{
    while (count--) {
#if CPU(X86_64)
        __builtin_ia32_pause();
#elif CPU(ARM64)
        __asm__ volatile("isb");
#endif
    }
}

// Between initializing something and storing the pointer by which other threads find it.
ALWAYS_INLINE void publicationFence()
{
#if CPU(X86_64)
    WTF::compilerFence();
#else
    if (threadsEnabled()) [[unlikely]]
        WTF::storeStoreFence();
#endif
}

// Between seeing that something has been published and reading it through anything but the published pointer.
ALWAYS_INLINE void subscriptionFence()
{
#if CPU(X86_64)
    WTF::compilerFence();
#else
    if (threadsEnabled()) [[unlikely]]
        WTF::loadLoadFence();
#endif
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
