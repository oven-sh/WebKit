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

class JSString;
class VM;
class ExecutablePool;
class RegExp;

namespace Yarr {

struct ConcurrentLinearFallback;

// A poll finds its RegExp in VM::m_executingRegExp, so no other match may run on the thread of the VM while one of these lives.
class MatchingContextHolder {
    WTF_FORBID_HEAP_ALLOCATION;
public:
    enum class Kind : uint8_t {
        // Filled in by a stub of an image, which needs captures and names the pattern in the next word. See AOT::regExpOfStub().
        StubWithObject,
        StubWithRecord,
        NeedsCaptures,
        NeedsBounds,
    };

    // The last three are for polls. See YarrLinearFallback.h.
    MatchingContextHolder(VM&, RegExp*, MatchFrom, JSString* = nullptr, unsigned start = 0, bool needsCaptures = true);
    ~MatchingContextHolder();

    static constexpr ptrdiff_t offsetOfVM() { return OBJECT_OFFSETOF(MatchingContextHolder, m_vm); }
    static constexpr ptrdiff_t offsetOfStackLimit() { return OBJECT_OFFSETOF(MatchingContextHolder, m_stackLimit); }
    static constexpr ptrdiff_t offsetOfFreeList() { return OBJECT_OFFSETOF(MatchingContextHolder, m_freeList); }
    static constexpr ptrdiff_t offsetOfKind() { return OBJECT_OFFSETOF(MatchingContextHolder, m_kind); }
    static constexpr ptrdiff_t offsetOfStart() { return OBJECT_OFFSETOF(MatchingContextHolder, m_start); }
    static constexpr ptrdiff_t offsetOfString() { return OBJECT_OFFSETOF(MatchingContextHolder, m_string); }

    void* stackLimit() const { return m_stackLimit; }
    void* freeList() const { return m_freeList; }

    // Null on a compiler thread.
    VM* vm() const { return m_vm; }
    JSString* string() const { return m_string; }
    unsigned start() const { return m_start; }
    Kind kind() const { return m_kind; }
    bool isOfStub() const { return m_kind <= Kind::StubWithRecord; }
    bool needsCaptures() const { return m_kind != Kind::NeedsBounds; }
    bool isConcurrent() const { return !m_vm && m_isConcurrent; }
    bool takeIsFirstPoll() { return !std::exchange(m_hasPolled, true); }

    void beginNextMatch(unsigned start)
    {
        m_hasPolled = false;
        m_start = start;
    }

protected:
    VM* m_vm;
    void* m_stackLimit;
    void* m_freeList; // Code that uses it clears it first.
    // A stub stores these four as one word.
    Kind m_kind;
    bool m_hasPolled { false };
    bool m_isConcurrent; // Only set without a VM.
    unsigned m_start;
    JSString* m_string;
};

inline MatchingContextHolder::MatchingContextHolder(VM& vm, RegExp* regExp, MatchFrom matchFrom, JSString* string, unsigned start, bool needsCaptures)
    : m_vm(matchFrom == MatchFrom::VMThread ? &vm : nullptr)
    , m_kind(needsCaptures ? Kind::NeedsCaptures : Kind::NeedsBounds)
    , m_start(start)
    , m_string(string)
{
    if (matchFrom == MatchFrom::VMThread) {
        m_stackLimit = vm.softStackLimit();
        vm.m_executingRegExp = regExp;
    } else {
        StackBounds stack = Thread::currentSingleton().stack();
        m_stackLimit = stack.recursionLimit(Options::reservedZoneSize());
        m_isConcurrent = false;
    }
}

inline MatchingContextHolder::~MatchingContextHolder()
{
    if (m_vm)
        m_vm->m_executingRegExp = nullptr;
}

// A compiler thread cannot use the non-backtracking engine of the VM, so a match that polls there gets one to itself.
class ConcurrentMatchingContextHolder final : public MatchingContextHolder {
public:
    ConcurrentMatchingContextHolder(VM&, RegExp*, MatchFrom, JSString*, unsigned start, bool needsCaptures = true);
    ~ConcurrentMatchingContextHolder();

    RegExp& regExp;
    std::unique_ptr<ConcurrentLinearFallback> fallback;
};

template<MatchFrom matchFrom>
using MatchingContextHolderFor = std::conditional_t<matchFrom == MatchFrom::VMThread, MatchingContextHolder, ConcurrentMatchingContextHolder>;

} } // namespace JSC::Yarr
