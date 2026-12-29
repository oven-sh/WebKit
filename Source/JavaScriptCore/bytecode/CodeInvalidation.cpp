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

bool CodeInvalidation::s_patchesCode;

bool CodeInvalidation::patchesCode()
{
    static std::once_flag flag;
    std::call_once(flag, [] {
        s_patchesCode = (isX86_64() || isARM64()) && Options::usePatchedInvalidationPoints() && ThreadPlatform::tryPrepareToFenceInstructions();
    });
    return s_patchesCode;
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
    if (!std::exchange(s_didSetFlagOfOtherVM, false))
        return;
    if (s_patchesCode)
        ThreadPlatform::fenceInstructionsOfAllThreads();
    else if (fencesOtherThreads())
        ThreadPlatform::fenceAllThreads();
}

void CodeInvalidation::invalidate(CodeBlock& codeBlock, Profiler::JettisonReason reason, ReoptimizationMode mode, const FireDetail& detail)
{
    if (!threadsEnabled()) {
        codeBlock.jettison(reason, mode, &detail);
        return;
    }
    ASSERT(EngineLocker::isHeld(EngineLock::Watchpoints));
    requestExit(codeBlock, reason, mode);
}

void CodeInvalidation::requestExit([[maybe_unused]] CodeBlock& codeBlock, [[maybe_unused]] Profiler::JettisonReason reason, [[maybe_unused]] ReoptimizationMode mode)
{
#if ENABLE(DFG_JIT)
    // Code has either these or tests of the flag. Other threads may be running it, unless it is from before the first Thread.
    for (auto& jumpReplacement : codeBlock.jitCode()->dfgCommon()->m_jumpReplacements | std::views::reverse)
        jumpReplacement.fire();
    if (!codeBlock.jitCode()->dfgCommon()->tryRequestExit())
        return;
    CodeBlock* only = &codeBlock;
    auto& shared = codeBlock.jitCode()->dfgCommon()->shared;
    for (CodeBlock* instance : shared ? shared->instances() : std::span<CodeBlock* const> { singleElementSpan(only) }) {
        if (instance != &codeBlock && instance->isPendingDestruction())
            continue;
        didSetFlagOf(instance->vmThatRunsIt());
        CodeToJettison::post(*instance, reason, mode);
    }
#endif
}

void CodeToJettison::post(CodeBlock& codeBlock, Profiler::JettisonReason reason, ReoptimizationMode mode)
{
    VM& vm = codeBlock.vmThatRunsIt();
    CodeToJettison& posted = vm.groupMember()->codeToJettison;
    {
        Locker locker { posted.m_lock };
        posted.m_entries.append({ &codeBlock, reason, mode });
        posted.m_isEmpty.store(false, std::memory_order_relaxed);
    }
    vm.traps().fireTrap(VMTraps::NeedSafepoint);
}

NEVER_INLINE void CodeToJettison::jettisonSlow(VM& vm)
{
    ASSERT(&vm == VMGroup::currentVM());
    if (ThreadLocks::holdsAny()) {
        if (!vm.traps().needHandling(VMTraps::NeedSafepoint))
            vm.traps().fireTrap(VMTraps::NeedSafepoint);
        return;
    }
    DeferGCForAWhile deferGC(vm);
    Vector<Entry> entries;
    {
        Locker locker { m_lock };
        entries = std::exchange(m_entries, { });
        m_isEmpty.store(true, std::memory_order_relaxed);
    }
    // The thread that has posted one could not tell.
    entries.removeAllMatching([](Entry& entry) {
        return entry.codeBlock->isPendingDestruction();
    });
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

void CodeToJettison::addUnproven(CodeBlock* baseline)
{
    Locker locker { m_lock };
    m_unproven.append(baseline);
}

template<typename Visitor>
void CodeToJettison::visitUnproven(Visitor& visitor)
{
    Locker locker { m_lock };
    for (CodeBlock* baseline : m_unproven) {
        if (visitor.isMarked(baseline))
            baseline->tryProveOptimizedCodeLive(visitor);
    }
}

template void CodeToJettison::visitUnproven(AbstractSlotVisitor&);
template void CodeToJettison::visitUnproven(SlotVisitor&);

void CodeToJettison::jettisonUnproven(Heap& heap)
{
    Vector<CodeBlock*> unproven;
    {
        Locker locker { m_lock };
        unproven = std::exchange(m_unproven, { });
    }
    for (CodeBlock* baseline : unproven) {
        if (CodeBlock* optimized = baseline->replacement(); !heap.isMarked(optimized)) {
            bool agedOut = optimized->agedOut();
            bool counts = !agedOut && baseline->reoptimizationRetryCounter() < Options::weakReferenceJettisonReoptimizationLimit();
            optimized->jettison(agedOut ? Profiler::JettisonDueToOldAge : Profiler::JettisonDueToWeakReference, counts ? CountReoptimization : DontCountReoptimization);
            RELEASE_ASSERT(baseline->replacement() == baseline);
        }
        baseline->withdrawDeadOffersAtGCEnd(heap);
    }
}

void CodeToJettison::removeDead(Heap& heap)
{
    Locker locker { m_lock };
    m_entries.removeAllMatching([&](Entry& entry) {
        return !heap.isMarked(entry.codeBlock);
    });
}

} // namespace JSC
