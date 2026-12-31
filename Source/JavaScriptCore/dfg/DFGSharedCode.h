/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(DFG_JIT)

#include "BytecodeIndex.h"
#include "CallLinkInfo.h"
#include "CodeInvalidation.h"
#include "CompilationResult.h"
#include "ExitKind.h"
#include "JITCompilationMode.h"
#include "VMRelativeAddress.h"
#include <wtf/Bag.h>
#include <wtf/HashMap.h>

namespace JSC::DFG {

class CommonData;
class JITData;

// Part of optimized code that any VM of the group can run, each through a CodeBlock of its own: an instance.
// See "Shared optimized code" in docs/ThreadsJIT.md.
class SharedCode {
    WTF_MAKE_TZONE_ALLOCATED(SharedCode);
    WTF_MAKE_NONCOPYABLE(SharedCode);
public:
    SharedCode(JITCompilationMode, BytecodeIndex entry);
    ~SharedCode();

    enum class Advice : uint8_t { CompileForOneVM, CompileForAll, Wait, Take };
    static Advice adviceFor(CodeBlock& baseline, JITCompilationMode, BytecodeIndex);
    static bool mayBeDueToCachesOfOtherVM(ExitKind kind) { return kind == BadConstantValue || kind == BadExecutable || kind == BadCache || kind == BadIdent; }
    // The same, acted on. After CompileForAll the other VMs wait. After Take the replacement is ready to be installed.
    static Advice takeOrClaim(CodeBlock& replacement, JITCompilationMode, BytecodeIndex);

    // While compiling. Each instance gets a copy of these, and that is what the code finds in place of their addresses.
    void add(OptimizingCallLinkInfo* info) { addSlot(Kind::Call, info); }
    void add(DirectCallLinkInfo* info) { addSlot(Kind::DirectCall, info); }
    void addTrigger(void* trigger) { addSlot(Kind::Trigger, trigger); }
    std::optional<VMRelativeAddress> addressOf(const void*) const;
    void needScratchBuffer(size_t size) { m_sizeOfScratchBuffer = std::max(m_sizeOfScratchBuffer, size); }
    // For code that has something of the compiling VM in it, or data that only one thread may change.
    void keepToOneVM() { m_isForOneVM = true; }
    // A VM makes that on demand.
    bool usesHasOwnPropertyCache { false };

    void didCompile(CodeBlock& original);
    void willCancel(CodeBlock& original);
    void setOriginal(CodeBlock&, CommonData&);
    void didFinalize(CodeBlock& original, CompilationResult);
    // No further VM takes it. False if it was not on offer.
    bool withdraw();
    // For all VMs.
    static void invalidate(CodeBlock& instance, Profiler::JettisonReason, ReoptimizationMode);
    void willJettison(CodeBlock& instance, Profiler::JettisonReason, ReoptimizationMode&);
    void willDestroy(CodeBlock& instance);

    unsigned numberOfSlots() const { return m_slots.size(); }
    void instantiate(CodeBlock&, JITData&);
    // The instance that was compiled. It owns the watchpoints, and the others keep it alive.
    CodeBlock* original() const { return m_original; }
    // Under EngineLock::Watchpoints. Also those that are jettisoned, whose frames may go on.
    std::span<CodeBlock* const> instances() const LIFETIME_BOUND { return m_instances.span(); }

private:
    enum class Kind : uint8_t { Call, DirectCall, Trigger };
    struct Slot {
        Kind kind;
        void* model;
    };
    void addSlot(Kind, void*);
    bool tryTake(CodeBlock& replacement);
    bool isForOtherClassesThan(CodeBlock& baseline) const;

    Vector<Slot> m_slots;
    HashMap<const void*, unsigned> m_indicesOfSlots;
    Bag<OptimizingCallLinkInfo> m_modelsOfCalls;
    Bag<DirectCallLinkInfo> m_modelsOfDirectCalls;
    CodeBlock* m_original { nullptr };
    Vector<CodeBlock*> m_instances;
    size_t m_sizeOfScratchBuffer { 0 };
    const BytecodeIndex m_entry;
    const JITCompilationMode m_mode;
    bool m_isForOneVM { false };
    bool m_triesToTierUp { false };
};

} // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
