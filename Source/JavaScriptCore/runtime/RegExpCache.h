/*
 * Copyright (C) 2010 University of Szeged
 * Copyright (C) 2010 Renata Hodovan (hodovan@inf.u-szeged.hu)
 * All rights reserved.
 * Copyright (C) 2019-2023 Apple Inc. All rights reserved.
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
 * THIS SOFTWARE IS PROVIDED BY UNIVERSITY OF SZEGED ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL UNIVERSITY OF SZEGED OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#pragma once

#include "CollectionScope.h"
#include "RegExp.h"
#include "RegExpKey.h"
#include "Strong.h"
#include "Weak.h"
#include <array>
#include <wtf/RobinHoodHashMap.h>
#include <wtf/TZoneMalloc.h>

namespace JSC {

namespace Yarr {
class LinearFallback;
enum class Flags : uint16_t;
}

// Matches of a VM that the non-backtracking engine (yarr/LinearEngine.md) was needed for. An embedder can report them at any time, from the
// thread of the VM: they are always counted, and only on slow paths.
struct RegExpFallbackCounts {
    // Matches that have polled.
    uint64_t overBudget { 0 };
    // The work of backtracking in those, in slices.
    uint64_t slicesOfBacktracking { 0 };
    uint64_t answeredByLinearEngine { 0 };
    // With "no match", right or not.
    uint64_t givenUp { 0 };
    uint64_t stepsOfLinearEngine { 0 };
    Seconds timeOfLinearEngine;
};

class RegExpCache final : private WeakHandleOwner {
    WTF_MAKE_TZONE_ALLOCATED(RegExpCache);

    friend class RegExp;
    typedef MemoryCompactRobinHoodHashMap<RegExpKey, Weak<RegExp>> RegExpCacheMap;

public:
    RegExpCache();
    ~RegExpCache() final;
    void deleteAllCode();
    void deleteCodeNotUsedInCurrentFullCollectionCycle(VM&);

    RegExp* ensureEmptyRegExp(VM& vm)
    {
        if (m_emptyRegExp) [[likely]]
            return m_emptyRegExp;
        return ensureEmptyRegExpSlow(vm);
    }

    DECLARE_VISIT_AGGREGATE;

    const RegExpFallbackCounts& fallbackCounts() const LIFETIME_BOUND { return m_fallbackCounts; }
    RegExpFallbackCounts& fallbackCounts() LIFETIME_BOUND { return m_fallbackCounts; }
    Yarr::LinearFallback* linearFallback() const { return m_linearFallback.get(); }
    Yarr::LinearFallback& ensureLinearFallback();
    void didCollectGarbage(CollectionScope);
#if ENABLE(YARR_JIT)
    // For the code of an image, which cannot hold the address of Yarr::operationPollLinearFallback().
    static constexpr ptrdiff_t offsetOfPollOperation() { return OBJECT_OFFSETOF(RegExpCache, m_pollOperation); }
#endif

    RegExp* lookup(VM&, const WTF::String& patternString, OptionSet<Yarr::Flags>);
    RegExp* lookup(VM&, StringImpl* patternString, OptionSet<Yarr::Flags>);
#if ENABLE(AOT)
    RegExp* lookup(StringView pattern, unsigned hashOfPattern, OptionSet<Yarr::Flags>);
#endif

private:
    static constexpr unsigned maxStrongCacheablePatternLength = 256;

    static constexpr int maxStrongCacheableEntries = 64;

    FinalizeResult finalize(Handle<Unknown>, void* context) final;

    RegExp* ensureEmptyRegExpSlow(VM&);

    RegExp* lookupOrCreate(VM&, const WTF::String& patternString, OptionSet<Yarr::Flags>);
    template<typename Create> RegExp* lookupOrCreate(VM&, const WTF::String& patternString, OptionSet<Yarr::Flags>, const Create&);
    void addToStrongCache(RegExp*);
#if ENABLE(AOT)
    // A compiled program carries the metadata and the code of the patterns that its build knows. A pattern whose source is assembled at run time is parsed when it is created, which is
    // the whole cost of creating it, and a program creates the same few hundred patterns again and again: `new RegExp(escape(name))` in a function that runs for every line.
    // The weak cache drops them at every collection, and the ring buffer below accepts neither a long pattern nor one that has not matched yet. Whatever a ring buffer holds stays alive, with its source and its bytecode, so this one limits the total number of pattern characters to what it would hold if every pattern were short.
    static constexpr unsigned maxParsedPatternsKept = 1024;
    static constexpr size_t maxParsedPatternCharactersKept = maxParsedPatternsKept * maxStrongCacheablePatternLength;
    using ParsedPatterns = std::array<RegExp*, maxParsedPatternsKept>;
    void keepParsedPattern(RegExp*);

    std::unique_ptr<ParsedPatterns> m_parsedPatterns;
    unsigned m_nextParsedPattern { 0 };
    size_t m_parsedPatternCharacters { 0 };
#endif

    unsigned m_nextEntryInStrongCache { 0 };
    Lock m_lock;
    RegExpCacheMap m_weakCache WTF_GUARDED_BY_LOCK(m_lock); // Holds all regular expressions currently live.
    std::array<RegExp*, maxStrongCacheableEntries> m_strongCache { }; // Holds a select few regular expressions that have compiled and executed
    std::unique_ptr<Yarr::LinearFallback> m_linearFallback;
    RegExpFallbackCounts m_fallbackCounts;
    RegExp* m_emptyRegExp { nullptr };
#if ENABLE(YARR_JIT)
    void* const m_pollOperation;
#endif
};

} // namespace JSC
