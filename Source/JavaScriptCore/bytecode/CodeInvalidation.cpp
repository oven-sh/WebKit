/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "CodeInvalidation.h"

#include "CodeBlockInlines.h"
#include "DFGCommonData.h"
#include "HeapInlines.h"
#include "ThreadPlatform.h"
#include "VMGroup.h"

namespace JSC {

static constinit thread_local bool s_didSetFlagOfOtherVM;

bool CodeInvalidation::fencesOtherThreads()
{
    if constexpr (!hasWeakMemoryOrder)
        return true;
    static const bool isPrepared = ThreadPlatform::mayFenceAllThreads() && ThreadPlatform::tryPrepareToFenceAllThreads();
    return isPrepared;
}

void CodeInvalidation::finishWithThreads(VM& vm)
{
    vm.groupMember()->codeToJettison.jettison(vm);
}

void CodeInvalidation::didSetFlagOfSlow(VM& vm)
{
    if (&vm != VMGroup::currentVM())
        s_didSetFlagOfOtherVM = true;
}

void CodeInvalidation::fenceThreadsIfNeeded()
{
    if (!std::exchange(s_didSetFlagOfOtherVM, false) || !fencesOtherThreads())
        return;
    // Where threads are fenced one by one, this fails if one of them, of whatever kind, ends meanwhile.
    for (unsigned attempts = ThreadPlatform::fencesThreadsOneByOne ? 1000 : 1; attempts--;) {
        if (ThreadPlatform::tryFenceAllThreads())
            return;
        Thread::yield();
    }
    RELEASE_ASSERT_NOT_REACHED();
}

void CodeInvalidation::invalidate(CodeBlock& codeBlock, Profiler::JettisonReason reason, ReoptimizationMode mode, const FireDetail& detail)
{
    if (!threadsEnabled()) {
        codeBlock.jettison(reason, mode, &detail);
        return;
    }
#if ENABLE(DFG_JIT)
    ASSERT(EngineLocker::isHeld(EngineLock::Watchpoints));
    if (!codeBlock.jitCode()->dfgCommon()->tryRequestExit())
        return;
    for (auto& replacement : codeBlock.jitCode()->dfgCommon()->m_jumpReplacements)
        replacement.fire();
    VM& vm = codeBlock.vmThatRunsIt();
    didSetFlagOf(vm);
    CodeToJettison& posted = vm.groupMember()->codeToJettison;
    {
        Locker locker { posted.m_lock };
        posted.m_entries.append({ &codeBlock, reason, mode });
        posted.m_isEmpty.store(false, std::memory_order_relaxed);
    }
    vm.traps().fireTrap(VMTraps::NeedSafepoint);
#endif
}

NEVER_INLINE void CodeToJettison::jettisonSlow(VM& vm)
{
    ASSERT(&vm == VMGroup::currentVM());
    if (ThreadLocks::holdsAny())
        return;
    DeferGCForAWhile deferGC(vm);
    Vector<Entry> entries;
    {
        Locker locker { m_lock };
        entries = std::exchange(m_entries, { });
        m_isEmpty.store(true, std::memory_order_relaxed);
    }
    for (Entry& entry : entries) {
        if (!entry.codeBlock->isJettisoned())
            entry.codeBlock->jettison(entry.reason, entry.mode);
    }
}

void CodeToJettison::forget(CodeBlock* codeBlock)
{
    Locker locker { m_lock };
    m_entries.removeAllMatching([&](Entry& entry) {
        return entry.codeBlock == codeBlock;
    });
}

void CodeToJettison::removeDead(Heap& heap)
{
    Locker locker { m_lock };
    m_entries.removeAllMatching([&](Entry& entry) {
        return !heap.isMarked(entry.codeBlock);
    });
}

} // namespace JSC
