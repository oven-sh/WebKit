/*
 *  Copyright (C) 1999-2001, 2004 Harri Porten (porten@kde.org)
 *  Copyright (c) 2007, 2008, 2016 Apple Inc. All rights reserved.
 *  Copyright (C) 2009 Torch Mobile, Inc.
 *  Copyright (C) 2010 Peter Varga (pvarga@inf.u-szeged.hu), University of Szeged
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation; either
 *  version 2 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Lesser General Public License for more details.
 *
 *  You should have received a copy of the GNU Lesser General Public
 *  License along with this library; if not, write to the Free Software
 *  Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 */

#pragma once

#include "RegExp.h"
#include "JSCInlines.h"
#include "Yarr.h"
#include "YarrInterpreter.h"
#include "YarrJIT.h"
#include "YarrMatchingContext.h"

#define REGEXP_FUNC_TEST_DATA_GEN 0

#if REGEXP_FUNC_TEST_DATA_GEN
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#endif

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

#if REGEXP_FUNC_TEST_DATA_GEN
class RegExpFunctionalTestCollector {
    // This class is not thread safe.
protected:
    static const char* const s_fileName;

public:
    static RegExpFunctionalTestCollector* get();

    ~RegExpFunctionalTestCollector();

    void outputOneTest(RegExp*, StringView, int, int*, int);
    void clearRegExp(RegExp* regExp)
    {
        if (regExp == m_lastRegExp)
            m_lastRegExp = 0;
    }

private:
    RegExpFunctionalTestCollector();

    void outputEscapedString(StringView, bool escapeSlash = false);

    static RegExpFunctionalTestCollector* s_instance;
    FILE* m_file;
    RegExp* m_lastRegExp;
};
#endif // REGEXP_FUNC_TEST_DATA_GEN

template<typename CellType, SubspaceAccess mode>
inline GCClient::IsoSubspace* RegExp::subspaceFor(VM& vm)
{
    return &vm.regExpSpace();
}

inline Structure* RegExp::createStructure(VM& vm, JSGlobalObject* globalObject, JSValue prototype)
{
    return Structure::create(vm, globalObject, prototype, TypeInfo(CellType, StructureFlags), info());
}

template<Yarr::MatchFrom matchFrom>
ALWAYS_INLINE bool RegExp::hasCodeFor(Yarr::CharSize charSize)
{
#if ENABLE(YARR_JIT)
    if (stateFor<matchFrom>() == JITCode) {
        ASSERT(m_regExpJITCode);
        return charSize == Yarr::CharSize::Char8 ? m_regExpJITCode->has8BitCode() : m_regExpJITCode->has16BitCode();
    }
#else
    UNUSED_PARAM(charSize);
#endif
    return hasCode(stateFor<matchFrom>());
}

// The low bits of the heap's marking version: one per full collection.
ALWAYS_INLINE uint8_t RegExp::currentUseEpoch(VM& vm)
{
    return static_cast<uint8_t>(vm.heap.objectSpace().markingVersion());
}

// Only the VM's thread notes the use. A compiler thread (matchConcurrently()) runs code that is already there, and writes nothing here.
template<Yarr::MatchFrom matchFrom>
ALWAYS_INLINE void RegExp::noteUse(VM& vm)
{
    if constexpr (matchFrom == Yarr::MatchFrom::VMThread)
        m_lastUseEpoch = currentUseEpoch(vm);
}

ALWAYS_INLINE void RegExp::compileIfNecessary(VM& vm, Yarr::CharSize charSize, std::optional<StringView> sampleString)
{
    if (hasCodeFor(charSize))
        return;

    if (m_state == ParseError)
        return;

    compile(&vm, charSize, sampleString);
}

template<Yarr::MatchFrom matchFrom>
NEVER_INLINE int RegExp::matchInlineAtCodePointBoundaries(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned startOffset, int* offsetVector, JSString* string)
{
    if (splitsSurrogatePair(s, startOffset))
        --startOffset;
    int result = matchInlineOnce<matchFrom>(nullOrGlobalObject, vm, s, startOffset, offsetVector, string);
    while (result > static_cast<int>(startOffset) && splitsSurrogatePair(s, result)) {
        startOffset = result + 1;
        result = matchInlineOnce<matchFrom>(nullOrGlobalObject, vm, s, startOffset, offsetVector, string);
    }
    return result;
}

template<Yarr::MatchFrom matchFrom>
ALWAYS_INLINE int RegExp::matchInline(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned startOffset, std::span<int> ovector, JSString* string)
{
    ASSERT(ovector.size() >= static_cast<size_t>(offsetVectorSize()));

    // Two separate predictable branches keep the common paths to a flag test plus a
    // tail call; only a unicode pattern on a 16-bit subject needs the boundary fixup.
    if (!eitherUnicode()) [[likely]]
        return matchInlineOnce<matchFrom>(nullOrGlobalObject, vm, s, startOffset, ovector.data(), string);
    if (s.is8Bit()) [[likely]]
        return matchInlineOnce<matchFrom>(nullOrGlobalObject, vm, s, startOffset, ovector.data(), string);
    return matchInlineAtCodePointBoundaries<matchFrom>(nullOrGlobalObject, vm, s, startOffset, ovector.data(), string);
}

template<Yarr::MatchFrom matchFrom>
ALWAYS_INLINE int RegExp::matchInlineOnce(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned startOffset, int* offsetVector, JSString* string)
{
#if ENABLE(REGEXP_TRACING)
    m_rtMatchCallCount++;
    m_rtMatchTotalSubjectStringLen += (double)(s.length() - startOffset);
#endif

    if (s.length() - startOffset < m_minimumSize)
        return -1;

    noteUse<matchFrom>(vm);

    if constexpr (matchFrom == Yarr::MatchFrom::VMThread) {
        if (hasValidAtom() && hasCodeFor(s.is8Bit() ? Yarr::CharSize::Char8 : Yarr::CharSize::Char16)) {
            size_t found = StringView(s).find(vm.adaptiveStringSearcherTables(), atom(), startOffset);
            if (found == notFound)
                return -1;
            offsetVector[0] = found;
            offsetVector[1] = found + atom().length();
            return found;
        }
    }

    constexpr auto goal = Yarr::RunningMatch::Goal::Captures;
    auto& match = matchFrom == Yarr::MatchFrom::VMThread ? vm.m_runningMatch : Yarr::RunningMatch::outsideVM();
    match.setString(string);
    RegExpState state = stateFor<matchFrom>();
    int result;
#if ENABLE(YARR_JIT)
    if (state == JITCode) {
        ASSERT(m_regExpJITCode);
        auto execute = [&, code = m_regExpJITCode.get()](auto subject) ALWAYS_INLINE_LAMBDA {
            match.beginInMachineCode(this, subject, startOffset, goal);
            return code->execute(subject, startOffset, offsetVector, &match);
        };
        if (s.is8Bit() ? !m_regExpJITCode->has8BitCode() : !m_regExpJITCode->has16BitCode()) [[unlikely]]
            return matchSlow(nullOrGlobalObject, s, startOffset, offsetVector).start;
        result = (s.is8Bit() ? execute(s.span8()) : execute(s.span16())).start;
        if (match.end(result)) [[unlikely]]
            return finishMatch(nullOrGlobalObject, match, offsetVector, MatchResult(result, 0)).start;

#if ENABLE(YARR_JIT_DEBUG)
        if (m_state == JITCode) {
            byteCodeCompileIfNecessary(&vm);
            if (m_state == ParseError)
                return throwConstructionError(nullOrGlobalObject).start;
            matchCompareWithInterpreter(s, startOffset, offsetVector, result);
        }
#endif
    } else
#endif
#if ENABLE(AOT)
    if (state == ImageCode) [[unlikely]]
        result = matchWithImageCode(nullOrGlobalObject, vm, s, startOffset, offsetVector);
    else
#endif
    {
        if (state != ByteCode) [[unlikely]]
            return matchSlow(nullOrGlobalObject, s, startOffset, offsetVector).start;
#if ENABLE(AOT)
        if (vm.hasCompiledCode()) [[unlikely]]
            countInterpretedMatch(vm);
#endif
        match.beginInInterpreter(this, s, startOffset, goal);
        result = Yarr::interpret(m_regExpBytecode.get(), s, startOffset, reinterpret_cast<unsigned*>(offsetVector));
        if (match.end()) [[unlikely]]
            return finishMatch(nullptr, match, offsetVector, MatchResult(result, 0)).start;
    }

    ASSERT(result >= -1);

#if REGEXP_FUNC_TEST_DATA_GEN
    RegExpFunctionalTestCollector::get()->outputOneTest(this, s, startOffset, offsetVector, result);
#endif

#if ENABLE(REGEXP_TRACING)
    if (result != -1)
        m_rtMatchFoundCount++;
#endif

    return result;
}

template<Yarr::MatchFrom matchFrom>
ALWAYS_INLINE bool RegExp::hasMatchOnlyCodeFor(Yarr::CharSize charSize)
{
#if ENABLE(YARR_JIT)
    if (stateFor<matchFrom>() == JITCode) {
        ASSERT(m_regExpJITCode);
        return charSize == Yarr::CharSize::Char8 ? m_regExpJITCode->has8BitCodeMatchOnly() : m_regExpJITCode->has16BitCodeMatchOnly();
    }
#else
    UNUSED_PARAM(charSize);
#endif
    return hasCode(stateFor<matchFrom>());
}

template<Yarr::MatchFrom matchFrom>
NEVER_INLINE MatchResult RegExp::matchInlineAtCodePointBoundaries(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned startOffset, JSString* string)
{
    if (splitsSurrogatePair(s, startOffset))
        --startOffset;
    MatchResult result = matchInlineOnce<matchFrom>(nullOrGlobalObject, vm, s, startOffset, string);
    while (result && result.start > startOffset && splitsSurrogatePair(s, result.start)) {
        startOffset = result.start + 1;
        result = matchInlineOnce<matchFrom>(nullOrGlobalObject, vm, s, startOffset, string);
    }
    return result;
}

template<Yarr::MatchFrom matchFrom>
ALWAYS_INLINE MatchResult RegExp::matchInline(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned startOffset, JSString* string)
{
    if (!eitherUnicode()) [[likely]]
        return matchInlineOnce<matchFrom>(nullOrGlobalObject, vm, s, startOffset, string);
    if (s.is8Bit()) [[likely]]
        return matchInlineOnce<matchFrom>(nullOrGlobalObject, vm, s, startOffset, string);
    return matchInlineAtCodePointBoundaries<matchFrom>(nullOrGlobalObject, vm, s, startOffset, string);
}

template<Yarr::MatchFrom matchFrom>
ALWAYS_INLINE MatchResult RegExp::matchInlineOnce(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned startOffset, JSString* string)
{
#if ENABLE(REGEXP_TRACING)
    m_rtMatchOnlyCallCount++;
    m_rtMatchOnlyTotalSubjectStringLen += (double)(s.length() - startOffset);
#endif

    if (s.length() - startOffset < m_minimumSize)
        return MatchResult::failed();

    noteUse<matchFrom>(vm);

    if constexpr (matchFrom == Yarr::MatchFrom::VMThread) {
        if (hasValidAtom() && hasMatchOnlyCodeFor(s.is8Bit() ? Yarr::CharSize::Char8 : Yarr::CharSize::Char16)) {
            size_t found = StringView(s).find(vm.adaptiveStringSearcherTables(), atom(), startOffset);
            if (found == notFound)
                return MatchResult::failed();
            return MatchResult { found, found + atom().length() };
        }
    }

    constexpr auto goal = Yarr::RunningMatch::Goal::Bounds;
    auto& match = matchFrom == Yarr::MatchFrom::VMThread ? vm.m_runningMatch : Yarr::RunningMatch::outsideVM();
    match.setString(string);
    RegExpState state = stateFor<matchFrom>();
#if ENABLE(YARR_JIT)
    if (state == JITCode) {
        ASSERT(m_regExpJITCode);
        auto execute = [&, code = m_regExpJITCode.get()](auto subject) ALWAYS_INLINE_LAMBDA {
            match.beginInMachineCode(this, subject, startOffset, goal);
            return code->execute(subject, startOffset, &match);
        };
        if (s.is8Bit() ? !m_regExpJITCode->has8BitCodeMatchOnly() : !m_regExpJITCode->has16BitCodeMatchOnly()) [[unlikely]]
            return matchSlow(nullOrGlobalObject, s, startOffset, nullptr);
        MatchResult result = s.is8Bit() ? execute(s.span8()) : execute(s.span16());

#if ENABLE(REGEXP_TRACING)
        if (!result)
            m_rtMatchOnlyFoundCount++;
#endif
        if (match.end(result.start)) [[unlikely]]
            return finishMatch(nullOrGlobalObject, match, nullptr, result);
        return result;
    }
#endif

    if (!hasCode(state)) [[unlikely]]
        return matchSlow(nullOrGlobalObject, s, startOffset, nullptr);

    // A Vector would take as many stores as announcing the match, and the shortest matches notice those.
    // Inner loops store to it, and some take almost twice as long if it is not aligned.
    alignas(16) std::array<int, 32> smallOvector;
    std::unique_ptr<int, WTF::FastFree<int>> largeOvector;
    int* offsetVector = smallOvector.data();
    if (m_ovector.size() > smallOvector.size()) [[unlikely]] {
        offsetVector = static_cast<int*>(fastMalloc(m_ovector.byteSize()));
        largeOvector.reset(offsetVector);
    }
    int result;
#if ENABLE(AOT)
    if (m_state == ImageCode) [[unlikely]]
        result = matchWithImageCode(nullOrGlobalObject, vm, s, startOffset, offsetVector);
    else
#endif
    {
#if ENABLE(AOT)
        if (vm.hasCompiledCode()) [[unlikely]]
            countInterpretedMatch(vm);
#endif
        match.beginInInterpreter(this, s, startOffset, goal);
        result = Yarr::interpret(m_regExpBytecode.get(), s, startOffset, reinterpret_cast<unsigned*>(offsetVector));
        if (match.end()) [[unlikely]]
            return finishMatch(nullptr, match, nullptr, result >= 0 ? MatchResult(result, offsetVector[1]) : MatchResult::failed());
    }
#if REGEXP_FUNC_TEST_DATA_GEN
    RegExpFunctionalTestCollector::get()->outputOneTest(this, s, startOffset, offsetVector, result);
#endif

    if (result >= 0) {
#if ENABLE(REGEXP_TRACING)
        m_rtMatchOnlyFoundCount++;
#endif
        return MatchResult(result, reinterpret_cast<unsigned*>(offsetVector)[1]);
    }

    return MatchResult::failed();
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
