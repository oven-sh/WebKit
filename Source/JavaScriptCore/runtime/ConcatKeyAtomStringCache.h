/*
 * Copyright (C) 2025 Apple Inc. All rights reserved.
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
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS ``AS IS''
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR ITS CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#pragma once

#include "JSString.h"
#include <wtf/TZoneMalloc.h>
#include <wtf/text/AtomStringImpl.h>

namespace JSC {

class VM;

class ConcatKeyAtomStringCache {
    WTF_MAKE_TZONE_ALLOCATED(ConcatKeyAtomStringCache);
    WTF_MAKE_NONCOPYABLE(ConcatKeyAtomStringCache);
public:
    enum class Mode : uint8_t {
        Variable0,
        Variable1,
        Variable2,
        Megamorphic,
    };

    static constexpr auto maxCapacity = 64;
    static constexpr auto maxStringLengthForCache = 64;

    ConcatKeyAtomStringCache(CodeBlock* owner, Mode mode)
        : m_owner(owner)
        , m_mode(mode)
    { }

    template<typename Func>
    JSString* getOrInsert(VM&, JSString*, JSString*, JSString*, NOESCAPE const Func&);

    struct CacheEntry {
        static constexpr ptrdiff_t offsetOfKey()
        {
            return OBJECT_OFFSETOF(CacheEntry, m_key);
        }

        static constexpr ptrdiff_t offsetOfValue()
        {
            return OBJECT_OFFSETOF(CacheEntry, m_value);
        }

        WriteBarrier<JSString> m_key { };
        WriteBarrier<JSString> m_value { };
    };

    static constexpr ptrdiff_t offsetOfQuickCache0()
    {
        return OBJECT_OFFSETOF(ConcatKeyAtomStringCache, m_quickCache);
    }

    static constexpr ptrdiff_t offsetOfQuickCache1()
    {
        return OBJECT_OFFSETOF(ConcatKeyAtomStringCache, m_quickCache) + sizeof(CacheEntry);
    }



    DECLARE_VISIT_AGGREGATE;

    size_t size() const { return m_cache.size(); }

#if USE(BUN_JSC_ADDITIONS)
    // An atom that is made only to be missed enters and leaves the atom table, which all threads share. So a site whose
    // keys are only read with, and keep being new atoms, makes ropes for a while. The slow path of a read gives its key
    // to isAbsentKey(), which looks such a rope up by its characters, and resolves it to an atom unless it is absent.
    void allowRopes() { m_allowsRopes = true; }
    JSString* makeKey(JSGlobalObject*, VM&, std::same_as<JSString> auto*... fibers);
    enum class Lookup : bool { PrototypeChain, OwnProperties };
    static bool isAbsentKey(VM&, JSValue base, JSValue key, Lookup = Lookup::PrototypeChain);
#endif

private:
#if USE(BUN_JSC_ADDITIONS)
    // The score grows while more than three of four keys are new atoms.
    static constexpr unsigned penaltyOfExistingAtom = 3;
    static constexpr unsigned scoreForRopes = 1024;
    static constexpr unsigned ropesInARow = 64 * scoreForRopes;
    static constexpr unsigned penaltyOfWastedRope = ropesInARow / 32;
    // A key that is read with more often than this is better off with an atom, which the inline caches work with.
    static constexpr unsigned maxReadsOfRope = 4;

    static bool isLastRopeKeyAbsent(VM&, JSValue base, Lookup);
    template<typename CharacterType> static bool isLastRopeKeyAbsent(VM&, JSValue base, Lookup);
    void didWasteRope() { m_ropesLeft -= std::min(m_ropesLeft, penaltyOfWastedRope); }
#endif

    CodeBlock* m_owner { nullptr };
    std::array<CacheEntry, 2> m_quickCache { };
    HashMap<Ref<AtomStringImpl>, JSString*> m_cache;
    Mode m_mode { Mode::Megamorphic };
    Lock m_lock;
#if USE(BUN_JSC_ADDITIONS)
    bool m_allowsRopes { false };
    unsigned m_score { 0 };
    unsigned m_ropesLeft { 0 };
#endif
};

} // namespace JSC
