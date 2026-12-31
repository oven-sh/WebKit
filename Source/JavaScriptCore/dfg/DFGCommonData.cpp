/*
 * Copyright (C) 2013-2018 Apple Inc. All rights reserved.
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

#include "config.h"
#include "DFGCommonData.h"

#if ENABLE(DFG_JIT)

#include "CodeBlock.h"
#include "DFGNode.h"
#include "DFGPlan.h"
#include "InlineCallFrame.h"
#include "JSCJSValueInlines.h"
#include "TrackedReferences.h"
#include <wtf/Lock.h>
#include <wtf/NeverDestroyed.h>

namespace JSC::DFG {

void CommonData::shrinkToFit()
{
    codeOrigins->shrinkToFit();
}

static Lock pcCodeBlockMapLock;
inline HashMap<void*, CodeBlock*>& pcCodeBlockMap() WTF_REQUIRES_LOCK(pcCodeBlockMapLock)
{
    static NeverDestroyed<HashMap<void*, CodeBlock*>> pcCodeBlockMap;
    return pcCodeBlockMap;
}

bool CommonData::invalidateLinkedCode(Profiler::JettisonReason reason)
{
    if (m_isUnlinked) {
        ASSERT(m_jumpReplacements.isEmpty());
        return true;
    }

    if (!m_isStillValid)
        return false;

    if (m_hasVMTrapsBreakpointsInstalled) [[unlikely]] {
        Locker locker { pcCodeBlockMapLock };
        auto& map = pcCodeBlockMap();
        for (auto& jumpReplacement : m_jumpReplacements)
            map.remove(jumpReplacement.dataLocation());
        m_hasVMTrapsBreakpointsInstalled = false;
    }

    // The GC jettisons for a dead weak reference only once it has found the CodeBlock unreachable,
    // so it is on no stack and can no longer be entered. Debug builds verify that by crashing on entry.
    if (reason == Profiler::JettisonDueToWeakReference) {
#if ASSERT_ENABLED
        for (auto& jumpReplacement : m_jumpReplacements)
            jumpReplacement.installCrash();
#endif
    } else {
        for (unsigned i = m_jumpReplacements.size(); i--;)
            m_jumpReplacements[i].fire();
    }

    m_isStillValid = false;
    return true;
}

// Each call tests the flag of its function. Side by side, they stay in the cache. The first is not used.
namespace DenseFlags {
static std::array<std::atomic<bool>, 1 << 16> all;
static Lock lock;
static uint16_t lastUsed WTF_GUARDED_BY_LOCK(lock);

static Vector<uint16_t>& freed() WTF_REQUIRES_LOCK(lock)
{
    static NeverDestroyed<Vector<uint16_t>> indices;
    return indices;
}
}

std::atomic<bool>& CommonData::flagOfExit() const
{
    return m_indexOfDenseFlag ? DenseFlags::all[m_indexOfDenseFlag] : m_shouldExit;
}

MacroAssembler::Jump CommonData::branchIfShouldExit(MacroAssembler& jit)
{
    if (!std::exchange(m_hasTestOfFlag, true)) {
        RELEASE_ASSERT(!shouldExit());
        Locker locker { DenseFlags::lock };
        if (!DenseFlags::freed().isEmpty())
            m_indexOfDenseFlag = DenseFlags::freed().takeLast();
        else if (DenseFlags::lastUsed < DenseFlags::all.size() - 1)
            m_indexOfDenseFlag = ++DenseFlags::lastUsed;
    }
#if CPU(X86_64)
    if (auto address = std::bit_cast<uintptr_t>(&flagOfExit()); address <= INT32_MAX)
        return jit.branchIfByteIsSetAtLowAddress(address);
#endif
    return jit.branchTest8(MacroAssembler::NonZero, MacroAssembler::AbsoluteAddress(&flagOfExit()));
}

CommonData::~CommonData()
{
    if (m_indexOfDenseFlag) {
        Locker locker { DenseFlags::lock };
        flagOfExit().store(false, std::memory_order_relaxed);
        DenseFlags::freed().append(m_indexOfDenseFlag);
    }
    if (m_isUnlinked)
        return;
    if (m_hasVMTrapsBreakpointsInstalled) [[unlikely]] {
        Locker locker { pcCodeBlockMapLock };
        auto& map = pcCodeBlockMap();
        for (auto& jumpReplacement : m_jumpReplacements)
            map.remove(jumpReplacement.dataLocation());
    }
}

void CommonData::installVMTrapBreakpoints(CodeBlock* owner)
{
    ASSERT(!m_isUnlinked);
    Locker locker { pcCodeBlockMapLock };
    if (!m_isStillValid || m_hasVMTrapsBreakpointsInstalled)
        return;
    m_hasVMTrapsBreakpointsInstalled = true;

    auto& map = pcCodeBlockMap();
#if !defined(NDEBUG)
    // We need to be able to handle more than one invalidation point at the same pc
    // but we want to make sure we don't forget to remove a pc from the map.
    HashSet<void*> newReplacements;
#endif
    for (auto& jumpReplacement : m_jumpReplacements) {
        jumpReplacement.installVMTrapBreakpoint();
        void* source = jumpReplacement.dataLocation();
        auto result = map.add(source, owner);
        UNUSED_PARAM(result);
#if !defined(NDEBUG)
        ASSERT(result.isNewEntry || newReplacements.contains(source));
        newReplacements.add(source);
#endif
    }
}

CodeBlock* codeBlockForVMTrapPC(void* pc)
{
    ASSERT(isJITPC(pc));
    Locker locker { pcCodeBlockMapLock };
    auto& map = pcCodeBlockMap();
    auto result = map.find(pc);
    if (result == map.end())
        return nullptr;
    return result->value;
}

void CommonData::validateReferences(const TrackedReferences& trackedReferences)
{
    if (InlineCallFrameSet* set = inlineCallFrames.get()) {
        for (InlineCallFrame* inlineCallFrame : *set) {
            for (ValueRecovery& recovery : inlineCallFrame->m_argumentsWithFixup) {
                if (recovery.isConstant())
                    trackedReferences.check(recovery.constant());
            }
            
            if (CodeBlock* baselineCodeBlock = inlineCallFrame->baselineCodeBlock.get())
                trackedReferences.check(baselineCodeBlock);
            
            if (inlineCallFrame->calleeRecovery.isConstant())
                trackedReferences.check(inlineCallFrame->calleeRecovery.constant());
        }
    }
    
    for (auto& watchpoint : m_adaptiveStructureWatchpoints)
        watchpoint.key().validateReferences(trackedReferences);
}

void CommonData::finalizeCatchEntrypoints(Vector<CatchEntrypointData>&& catchEntrypoints)
{
    std::ranges::sort(catchEntrypoints, { }, &CatchEntrypointData::bytecodeIndex);
    ASSERT(m_catchEntrypoints.isEmpty());
    m_catchEntrypoints = WTF::move(catchEntrypoints);

#if ASSERT_ENABLED
    for (unsigned i = 0; i + 1 < m_catchEntrypoints.size(); ++i)
        ASSERT(m_catchEntrypoints[i].bytecodeIndex <= m_catchEntrypoints[i + 1].bytecodeIndex);
#endif
}

void CommonData::clearWatchpoints()
{
    EngineLocker locker { EngineLock::Watchpoints };
    m_watchpoints = FixedVector<CodeBlockJettisoningWatchpoint>();
    m_adaptiveStructureWatchpoints = FixedVector<AdaptiveStructureWatchpoint>();
    m_adaptiveInferredPropertyValueWatchpoints = FixedVector<AdaptiveInferredPropertyValueWatchpoint>();
}

OptimizingCallLinkInfo* CommonData::addCallLinkInfo(CodeOrigin codeOrigin, CodeBlock* owner)
{
    auto* info = m_callLinkInfos.add(codeOrigin, owner);
    if (auto* code = threadsEnabled() ? SharedCodeScope::optimizedCode() : nullptr)
        code->add(info);
    return info;
}

DirectCallLinkInfo* CommonData::addDirectCallLinkInfo(CodeOrigin codeOrigin, CodeBlock* owner, ExecutableBase* executable)
{
    auto* code = threadsEnabled() ? SharedCodeScope::optimizedCode() : nullptr;
    auto* info = m_directCallLinkInfos.add(codeOrigin, code ? CallLinkInfo::UseDataIC::Yes : CallLinkInfo::UseDataIC::No, owner, executable);
    if (code)
        code->add(info);
    return info;
}

void CommonData::clearDirectCallLinkInfos()
{
    for (auto* callLinkInfo : m_directCallLinkInfos) {
        callLinkInfo->unlinkWithoutRepatching();
        callLinkInfo->clearOwner();
    }
}

} // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)

