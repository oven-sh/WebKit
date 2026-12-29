/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/ProfilerJettisonReason.h>
#include <JavaScriptCore/ThreadLocks.h>
#include <atomic>
#include <wtf/Lock.h>
#include <wtf/Noncopyable.h>
#include <wtf/Vector.h>

namespace JSC {

class CodeBlock;
class FireDetail;
class Heap;
class VM;
enum ReoptimizationMode : uint8_t;

// Code of one VM, compiled from facts that have changed, or only slow. The former exits at its next invalidation point already.
// The VM's own thread does the rest. See "Invalidation" in docs/ThreadsJIT.md.
class CodeToJettison {
    WTF_MAKE_NONCOPYABLE(CodeToJettison);
public:
    CodeToJettison() = default;

    // From any thread. This alone does not make the code exit, which is enough for code that is only slow.
    static void post(CodeBlock&, Profiler::JettisonReason, ReoptimizationMode);

    // Where the VM's thread may run JavaScript, or is about to enter or compile code. Has to wait if the thread holds a lock.
    ALWAYS_INLINE void jettison(VM& vm)
    {
        if (!m_isEmpty.load(std::memory_order_relaxed)) [[unlikely]]
            jettisonSlow(vm);
    }

    // For code that has not been installed, or dies.
    void forget(CodeBlock*);

    // While marking: Baseline code whose optimized version is not known to be live yet.
    void addUnproven(CodeBlock*);
    template<typename Visitor> void visitUnproven(Visitor&);

    // In the last pause of a collection.
    void jettisonUnproven(Heap&);
    void removeDead(Heap&);

private:
    struct Entry {
        CodeBlock* codeBlock;
        Profiler::JettisonReason reason;
        ReoptimizationMode mode;
    };

    void jettisonSlow(VM&);

    std::atomic<bool> m_isEmpty { true };
    Lock m_lock;
    Vector<Entry> m_entries WTF_GUARDED_BY_LOCK(m_lock);
    Vector<CodeBlock*> m_unproven WTF_GUARDED_BY_LOCK(m_lock);
};

class CodeInvalidation {
public:
    CodeInvalidation() = delete;

    // From a watchpoint that fires, on any thread. Without threads this is CodeBlock::jettison().
    static void invalidate(CodeBlock&, Profiler::JettisonReason, ReoptimizationMode, const FireDetail&);
    // The same with threads, for a caller that cannot take the lock. The VM has to be the only one.
    static void requestExit(CodeBlock&, Profiler::JettisonReason, ReoptimizationMode);

    // For the thread of the VM: does what invalidate() has left to it.
    ALWAYS_INLINE static void finish(VM& vm)
    {
        if (threadsEnabled()) [[unlikely]]
            finishWithThreads(vm);
    }

    // After setting a flag that code of this VM tests.
    ALWAYS_INLINE static void didSetFlagOf(VM& vm)
    {
        if (threadsEnabled() && (hasWeakMemoryOrder || s_patchesCode))
            didSetFlagOfSlow(vm);
    }

    // Before the change becomes visible, and after the last flag: a thread that loads what is stored next sees all of them.
    ALWAYS_INLINE static void publishFlags()
    {
        publicationFence();
        if (threadsEnabled() && (hasWeakMemoryOrder || s_patchesCode))
            fenceThreadsIfNeeded();
    }

    // If not, an invalidation point has to keep the load of its flag behind all earlier loads.
    static bool fencesOtherThreads();
    // Whether an invalidation point is a patched instruction, and not a test of the flag.
    static bool patchesCode();

private:
    // Set before any such code can be installed.
    static std::atomic<bool> s_patchesCode;

    static void finishWithThreads(VM&);
    static void didSetFlagOfSlow(VM&);
    static void fenceThreadsIfNeeded();
};

} // namespace JSC
