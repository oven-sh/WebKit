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
class ThreadLocks {
public:
    ThreadLocks() = delete;

    using Word = std::atomic<uint8_t>;
    static constexpr uint8_t heldBit = 0x40;
    // Shared holders may have put the address of the word into a slot of their own instead of setting heldBit.
    // It stays set until the next exclusive holder has seen all of them leave.
    static constexpr uint8_t sharedBit = 0x80;

    static constexpr ptrdiff_t offsetOfWordInCell = 4;
    static Word& wordOf(const JSCell* cell) { return *std::bit_cast<Word*>(std::bit_cast<uintptr_t>(cell) + offsetOfWordInCell); }

    enum class Kind : uint8_t {
        SharedCell,
        // JSCell::cellLock(). The collector takes it on cells that no other thread can reach, whose header changes without it.
        CellForCollector,
        Cell,
        // Of one table or other piece of state.
        Engine,
        // An EngineLock.
        Group,
    };

    JS_EXPORT_PRIVATE JSC_THREADS_CALL static void lock(Word&, Kind);
    JS_EXPORT_PRIVATE static bool tryLock(Word&, Kind);
    // Threads that take a lock in a loop, while they wait for each other, would keep each other asleep at it.
    static void setSpinsLong(bool);
    JS_EXPORT_PRIVATE JSC_THREADS_CALL static void lockCell(Word&);
    JS_EXPORT_PRIVATE JSC_THREADS_CALL static void lockCellShared(Word&);
    // These give the word to unlock, or null if the thread's last lock will do. That one must then be the later to be let go.
    JS_EXPORT_PRIVATE JSC_THREADS_CALL static Word* lockCellUnlessHeld(Word&);
    JS_EXPORT_PRIVATE JSC_THREADS_CALL static Word* lockCellSharedUnlessHeld(Word&);
    // Not of a cell.
    JS_EXPORT_PRIVATE JSC_THREADS_CALL static void lockShared(Word&);
    // The others leave no Map or Set striped (AOTStripedTable.h). This one does.
    static void lockTableAsItIs(const JSCell*, Kind);
    JS_EXPORT_PRIVATE JSC_THREADS_CALL static void unlock(Word&);

    JS_EXPORT_PRIVATE static bool holdsAny();
    JS_EXPORT_PRIVATE static bool holds(Word&);
    JS_EXPORT_PRIVATE static bool holdsExclusively(Word&);
    // Null unless the last lock that the thread has taken, of those that it holds, is a cell's.
    static JSCell* innermostCell();
    // Steps through the cells of the thread's CellLockers, from position zero until it gives null.
    static JSCell* nextExclusiveCell(size_t& position);

    // Returns what resume() takes, or zero if nothing was held.
    JS_EXPORT_PRIVATE JSC_THREADS_CALL static unsigned suspend();
    JS_EXPORT_PRIVATE JSC_THREADS_CALL static void resume(unsigned);
    // Calls the function as a thread that has no suspended locks. Such calls need not return in order.
    static void setSuspendedAside(void (*)(const void*), const void*);

    // True if a thread that is stuck has lent this one its lock, and counts on the cell staying as it is.
    JS_EXPORT_PRIVATE static bool isBorrowedForReading(Word&);

    // The calling thread's slot for the shared holds of machine code, which do not nest.
    using Slot = std::atomic<Word*>;
    JS_EXPORT_PRIVATE static Slot* slotOfMachineCode();
};

class ThreadLocker {
    WTF_MAKE_NONCOPYABLE(ThreadLocker);
public:
    ALWAYS_INLINE ~ThreadLocker() { unlockEarly(); }

    // Not while a later locker may have the same cell.
    ALWAYS_INLINE void unlockEarly()
    {
#if ASSERT_ENABLED
        if (auto* word = std::exchange(m_wordOfOuterLocker, nullptr))
            ASSERT(m_isExclusive ? ThreadLocks::holdsExclusively(*word) : ThreadLocks::holds(*word));
#endif
        if (m_word) [[unlikely]]
            ThreadLocks::unlock(*std::exchange(m_word, nullptr));
    }

protected:
    ThreadLocker() = default;

    template<auto lock>
    ALWAYS_INLINE void lockCellWith(const JSCell* cell)
    {
        m_word = lock(ThreadLocks::wordOf(cell));
#if ASSERT_ENABLED
        m_isExclusive = lock == ThreadLocks::lockCellUnlessHeld;
        if (!m_word)
            m_wordOfOuterLocker = &ThreadLocks::wordOf(cell);
#endif
    }

    ThreadLocks::Word* m_word { nullptr };
#if ASSERT_ENABLED
    ThreadLocks::Word* m_wordOfOuterLocker { nullptr };
    bool m_isExclusive { false };
#endif
};

// No other thread changes the cell, except while this one runs JavaScript, blocks, or waits in the constructor of another
// CellLocker. So lock what is written before what is read. The cell may be null.
class CellLocker : public ThreadLocker {
public:
    ALWAYS_INLINE explicit CellLocker(const JSCell* cell)
    {
        if (threadsEnabled()) [[unlikely]] {
            if (!cell)
                return;
            lockCellWith<ThreadLocks::lockCellUnlessHeld>(cell);
        }
    }
};

// Like CellLocker, for code that changes nothing. Several threads can hold it at once. Two changes are made under it: a RegExp's
// lastIndex is stored, and an element or a hole of an array is overwritten with a value that fits the array's shape. So read each once.
// The second can also happen while no other thread holds it, if the cell is SharedRead.
// The structure of a compiled module's namespace can be replaced too: see "Named properties" in docs/Threads.md.
// A CellLocker of the same cell inside it can let other threads change the cell before it has the lock.
class SharedCellLocker : public ThreadLocker {
public:
    ALWAYS_INLINE explicit SharedCellLocker(const JSCell* cell)
    {
        if (threadsEnabled()) [[unlikely]] {
            if (!cell)
                return;
            lockCellWith<ThreadLocks::lockCellSharedUnlessHeld>(cell);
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
            ThreadLocks::lockShared(*m_word);
        }
    }
};

// The locks of the current thread's VMGroup.
enum class EngineLock : uint8_t {
    Modules, // The registries of modules and the statuses of their records.
    Code, // Decoding, linking and installing bytecode, and initializing a LazyProperty.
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

// Whether plain loads may pass loads, and plain stores pass stores, as other cores see them.
constexpr bool hasWeakMemoryOrder = !isX86();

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
