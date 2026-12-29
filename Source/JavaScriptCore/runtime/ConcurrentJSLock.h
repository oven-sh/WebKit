/*
 * Copyright (C) 2013-2021 Apple Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE. 
 */

#pragma once

#include "DeferGC.h"
#include "ThreadLocks.h"
#include <wtf/Lock.h>
#include <wtf/Locker.h>

namespace JSC {

// With useJSThreads it is one of the ThreadLocks, because it is taken both inside and around them.
class WTF_CAPABILITY_LOCK ConcurrentJSLock {
    WTF_MAKE_NONCOPYABLE(ConcurrentJSLock);
public:
    constexpr ConcurrentJSLock() = default;

    ALWAYS_INLINE void lock() WTF_IGNORES_THREAD_SAFETY_ANALYSIS
    {
        if (threadsEnabled()) [[unlikely]]
            return ThreadLocks::lock(word(), ThreadLocks::Kind::Engine);
        m_lock.lock();
    }

    bool tryLock() WTF_IGNORES_THREAD_SAFETY_ANALYSIS
    {
        if (threadsEnabled()) [[unlikely]]
            return ThreadLocks::tryLock(word(), ThreadLocks::Kind::Engine);
        return m_lock.tryLock();
    }

    ALWAYS_INLINE void unlock() WTF_IGNORES_THREAD_SAFETY_ANALYSIS
    {
        if (threadsEnabled()) [[unlikely]]
            return ThreadLocks::unlock(word());
        m_lock.unlock();
    }

    bool isHeld() const { return threadsEnabled() ? word().load() & ThreadLocks::heldBit : m_lock.isHeld(); }
    bool isLocked() const { return isHeld(); }

    // For SharedStateLocker, which takes it with useJSThreads only.
    const SharedStateLock& forThreads() const { return *std::bit_cast<const SharedStateLock*>(&m_lock); }

private:
    ThreadLocks::Word& word() const { return forThreads().word(); }

    Lock m_lock;
};

inline void assertIsHeld(const ConcurrentJSLock& lock) WTF_ASSERTS_ACQUIRED_LOCK(lock) { ASSERT_UNUSED(lock, lock.isHeld()); }

static_assert(sizeof(ConcurrentJSLock) == 1, "Regardless of status of concurrent JS flag, size of ConurrentJSLock is always one byte.");

class ConcurrentJSLockerBase : public AbstractLocker {
    WTF_MAKE_NONCOPYABLE(ConcurrentJSLockerBase);
public:
    explicit ConcurrentJSLockerBase(ConcurrentJSLock& lockable)
    {
        lock(lockable);
    }
    explicit ConcurrentJSLockerBase(ConcurrentJSLock* lockable)
    {
        if (lockable)
            lock(*lockable);
    }

    explicit ConcurrentJSLockerBase(NoLockingNecessaryTag)
    {
    }

    ~ConcurrentJSLockerBase()
    {
        unlockEarly();
    }
    
    void unlockEarly() WTF_IGNORES_THREAD_SAFETY_ANALYSIS
    {
        if (auto* heldLock = std::exchange(m_heldLock, nullptr))
            release(*heldLock);
    }

private:
    friend class InlineConcurrentJSLocker;

    static ALWAYS_INLINE void acquire(ConcurrentJSLock& lockable)
    {
        lockable.lock();
        TSAN_ANNOTATE_HAPPENS_AFTER(&lockable);
    }

    static ALWAYS_INLINE void release(ConcurrentJSLock& lockable)
    {
        TSAN_ANNOTATE_HAPPENS_BEFORE(&lockable);
        lockable.unlock();
    }

    void lock(ConcurrentJSLock& lockable) WTF_IGNORES_THREAD_SAFETY_ANALYSIS
    {
        m_heldLock = &lockable;
        acquire(lockable);
    }

    ConcurrentJSLock* m_heldLock { nullptr };
};

class GCSafeConcurrentJSLocker : public ConcurrentJSLockerBase {
public:
    GCSafeConcurrentJSLocker(ConcurrentJSLock& lockable, VM& vm)
        : ConcurrentJSLockerBase(lockable)
        , m_deferGC(vm)
    {
    }

    GCSafeConcurrentJSLocker(ConcurrentJSLock* lockable, VM& vm)
        : ConcurrentJSLockerBase(lockable)
        , m_deferGC(vm)
    {
    }

    ALWAYS_INLINE ~GCSafeConcurrentJSLocker()
    {
        // We have to unlock early due to the destruction order of base
        // vs. derived classes. If we didn't, then we would destroy the 
        // DeferGC object before unlocking the lock which could cause a GC
        // and resulting deadlock.
        unlockEarly();
    }

private:
    DeferGC m_deferGC;
};

class ConcurrentJSLocker : public ConcurrentJSLockerBase {
public:
    ConcurrentJSLocker(ConcurrentJSLock& lockable)
        : ConcurrentJSLockerBase(lockable)
#if !defined(NDEBUG)
        , m_assertNoGC(std::in_place)
#endif
    {
    }

    ConcurrentJSLocker(ConcurrentJSLock* lockable)
        : ConcurrentJSLockerBase(lockable)
#if !defined(NDEBUG)
        , m_assertNoGC(std::in_place)
#endif
    {
    }

    ConcurrentJSLocker(NoLockingNecessaryTag)
        : ConcurrentJSLockerBase(NoLockingNecessary)
#if !defined(NDEBUG)
        , m_assertNoGC(std::nullopt)
#endif
    {
    }
    
    ConcurrentJSLocker(int) = delete;

#if !defined(NDEBUG)
private:
    std::optional<AssertNoGC> m_assertNoGC;
#endif
};

// For a hot function that knows threadsEnabled(). A ConcurrentJSLocker is inlined too late for its tests to fold, or not at all.
class InlineConcurrentJSLocker : public AbstractLocker {
    WTF_MAKE_NONCOPYABLE(InlineConcurrentJSLocker);
public:
    ALWAYS_INLINE explicit InlineConcurrentJSLocker(ConcurrentJSLock& lock)
        : m_lock(lock)
    {
        ConcurrentJSLockerBase::acquire(m_lock);
    }

    ALWAYS_INLINE ~InlineConcurrentJSLocker()
    {
        ConcurrentJSLockerBase::release(m_lock);
    }

private:
    ConcurrentJSLock& m_lock;
#if !defined(NDEBUG)
    AssertNoGC m_assertNoGC;
#endif
};

} // namespace JSC
