/*
 * Copyright (C) 2019-2021 Apple Inc. All rights reserved.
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

#include "RegExpCachedResult.h"
#include "RegExpSubstringGlobalAtomCache.h"
#include <wtf/Lock.h>
#include <wtf/Vector.h>

namespace JSC {

class JSGlobalObject;

class RegExpGlobalData {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(RegExpGlobalData);
public:
    RegExpCachedResult& cachedResult() LIFETIME_BOUND { return m_cachedResult; }

    void setMultiline(bool multiline) { m_multiline = multiline; }
    bool multiline() const { return m_multiline; }

    void reset(VM&, JSGlobalObject* owner);

    void setInput(JSGlobalObject*, JSString*);
    inline JSString* input(JSGlobalObject* owner) LIFETIME_BOUND;
    // Stops a program whose compiled code leaves no record of a match because nothing was found to read one.
    static void willReadLegacyStatics(VM&);

    DECLARE_VISIT_AGGREGATE;

    JSValue getBackref(JSGlobalObject*, unsigned);
    JSValue getLastParen(JSGlobalObject*);
    JSValue getLeftContext(JSGlobalObject*);
    JSValue getRightContext(JSGlobalObject*);

    MatchResult performMatch(JSGlobalObject*, RegExp*, JSString*, StringView, int startOffset, int** ovector);
    MatchResult performMatch(JSGlobalObject*, RegExp*, JSString*, StringView, int startOffset);
    void recordMatch(VM&, JSGlobalObject*, RegExp*, JSString*, const MatchResult&, bool oneCharacterMatch);

    static constexpr ptrdiff_t offsetOfCachedResult() { return OBJECT_OFFSETOF(RegExpGlobalData, m_cachedResult); }

    inline MatchResult matchResult() const;
    void resetResultFromCache(JSGlobalObject* owner, RegExp*, JSString*, MatchResult, std::span<const int> ovector);

    RegExpSubstringGlobalAtomCache& substringGlobalAtomCache() LIFETIME_BOUND { return m_substringGlobalAtomCache; }

private:
    RegExpCachedResult m_cachedResult;
    RegExpSubstringGlobalAtomCache m_substringGlobalAtomCache;
    bool m_multiline { false };
};

// What the threads started by `new Thread` have in one realm. None of it moves or goes away before the realm does.
class RegExpGlobalDataOfThreads {
public:
    RegExpGlobalData& ensure(VM&, JSGlobalObject* owner);

    DECLARE_VISIT_AGGREGATE;

private:
    Lock m_lock;
    // By VMGroupMember::index().
    Vector<std::unique_ptr<RegExpGlobalData>> m_data WTF_GUARDED_BY_LOCK(m_lock);
};

}
