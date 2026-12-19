/*
 * Copyright (C) 2009-2021 Apple Inc. All rights reserved.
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

#include "VM.h"
#include "Yarr.h"
#include "YarrJIT.h"

namespace JSC {

class VM;
class ExecutablePool;
class RegExp;

namespace Yarr {

class MatchingContextHolder {
    WTF_FORBID_HEAP_ALLOCATION;
public:
    MatchingContextHolder(VM&, RegExp*, MatchFrom);
    ~MatchingContextHolder();

    // Code that polls the VM's traps reads the VM from here (YarrGenerator::loadTrapBitsAddress).
    static constexpr ptrdiff_t offsetOfVM() { return OBJECT_OFFSETOF(MatchingContextHolder, m_vm); }
    static constexpr ptrdiff_t offsetOfStackLimit() { return OBJECT_OFFSETOF(MatchingContextHolder, m_stackLimit); }
    static constexpr ptrdiff_t offsetOfFreeList() { return OBJECT_OFFSETOF(MatchingContextHolder, m_freeList); }

    void* stackLimit() const { return m_stackLimit; }
    void* freeList() const { return m_freeList; }

private:
    VM* m_vm;
    void* m_stackLimit;
    void* m_freeList { nullptr };
    MatchFrom m_matchFrom;
};

// For a matcher that is written in C++: whether a trap waits for the VM. The matcher asks where the JIT's code polls (YarrGenerator::pollTraps() in
// YarrJIT.cpp), and gives the match up with no result when the answer is yes. It holds locks then, so it does not handle the trap: whoever made this
// does, and makes the match again without it (RegExp::interpretPollingTraps()).
class TrapPoll {
    WTF_FORBID_HEAP_ALLOCATION;
    WTF_MAKE_NONCOPYABLE(TrapPoll);
public:
    explicit TrapPoll(VM& vm)
        : m_trapBits(static_cast<const Atomic<VMTraps::BitField>*>(vm.traps().trapBitsAddress()))
    {
    }

    // For a match that nothing stops. It never says yes, so every thread can ask it.
    static TrapPoll& none() { return s_none; }

    ALWAYS_INLINE bool shouldStop()
    {
        if (!(m_trapBits->loadRelaxed() & VMTraps::NonDebuggerAsyncEvents)) [[likely]]
            return false;
        m_hasStopped = true;
        return true;
    }
    bool hasStopped() const { return m_hasStopped; }

private:
    constexpr TrapPoll() = default;

    static inline constinit const Atomic<VMTraps::BitField> s_noTrapBits { 0 };
    static TrapPoll s_none;

    const Atomic<VMTraps::BitField>* const m_trapBits { &s_noTrapBits };
    bool m_hasStopped { false };
};

inline constinit TrapPoll TrapPoll::s_none;

inline MatchingContextHolder::MatchingContextHolder(VM& vm, RegExp* regExp, MatchFrom matchFrom)
    : m_vm(&vm)
    , m_matchFrom(matchFrom)
{
    if (matchFrom == MatchFrom::VMThread) {
        m_stackLimit = vm.softStackLimit();
        vm.m_executingRegExp = regExp;
    } else {
        StackBounds stack = Thread::currentSingleton().stack();
        m_stackLimit = stack.recursionLimit(Options::reservedZoneSize());
    }
}

inline MatchingContextHolder::~MatchingContextHolder()
{
    if (m_matchFrom == MatchFrom::VMThread)
        m_vm->m_executingRegExp = nullptr;
}

} } // namespace JSC::Yarr
