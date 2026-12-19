/*
 *  Copyright (C) 1999-2000 Harri Porten (porten@kde.org)
 *  Copyright (C) 2007-2022 Apple Inc. All rights reserved.
 *  Copyright (C) 2009 Torch Mobile, Inc.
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

#include "ConcurrentJSLock.h"
#include "MatchResult.h"
#include "RegExpKey.h"
#include "Structure.h"
#include "Weak.h"
#include "Yarr.h"
#include <JavaScriptCore/YarrErrorCode.h>
#include <wtf/Atomics.h>
#include <wtf/BitSet.h>
#include <wtf/FixedVector.h>
#include <wtf/Forward.h>
#include <wtf/ThreadSafeLazyUniquePtr.h>
#include <wtf/text/WTFString.h>

#if ENABLE(YARR_JIT)
#include "YarrJIT.h"
#endif

namespace JSC {

namespace AOT {
struct ImageRegExp;
}

namespace Yarr {
class CharacterSetView;
struct CharacterSetWithRanges;
struct YarrPattern;
}

struct RegExpRepresentation;
class VM;

// Where a first-character fast-fail filter reads the byte it tests.
enum class FirstCharacterFilterPosition : uint8_t {
    // Reads input[0]. Sound only when every match must begin at index 0.
    AtStart,
    // Reads input[lastIndex]. Sound only for a sticky pattern.
    AtLastIndex,
};

class RegExp final : public JSCell {
    friend class CachedRegExp;

public:
    using Base = JSCell;
    static constexpr unsigned StructureFlags = Base::StructureFlags | StructureIsImmortal;
    static constexpr DestructionMode needsDestruction = NeedsDestruction;

    template<typename CellType, SubspaceAccess mode>
    static GCClient::IsoSubspace* subspaceFor(VM&); // Defined in RegExpInlines.h

    JS_EXPORT_PRIVATE static RegExp* create(VM&, const String& pattern, OptionSet<Yarr::Flags>);
#if ENABLE(AOT)
    JS_EXPORT_PRIVATE static RegExp* createFromImage(VM&, const String& pattern, OptionSet<Yarr::Flags>, const AOT::ImageRegExp&);
    JS_EXPORT_PRIVATE const AOT::ImageRegExp* imageRecord() const;
#endif
    // A pattern already known to be valid, with what finishCreation would have computed by parsing it (bytecode cache).
    static RegExp* createFromCache(VM&, const String& pattern, OptionSet<Yarr::Flags>, unsigned numSubpatterns, String&& atom, Yarr::SpecificPattern);
    static void destroy(JSCell*);
    static size_t estimatedSize(JSCell*, VM&);
    DECLARE_VISIT_CHILDREN;
    JS_EXPORT_PRIVATE static void dumpToStream(const JSCell*, PrintStream&);
    void dumpSimpleName(PrintStream&) const;

    static constexpr ptrdiff_t offsetOfFlags() { return OBJECT_OFFSETOF(RegExp, m_flags); }
    static constexpr ptrdiff_t offsetOfMinimumSize() { return OBJECT_OFFSETOF(RegExp, m_minimumSize); }
    // For tests: how many searches the interpreter has finished with a table of failed searches, because they took too many steps without one.
    unsigned searchesLeftToTable() const;
#if ENABLE(YARR_JIT)
    // For tests: how many matches the JIT's code has left because it had read too much.
    unsigned matchesBehindReadLimit() const { return m_regExpJITCode ? m_regExpJITCode->matchesBehindReadLimit() : 0; }
#endif
    static constexpr ptrdiff_t offsetOfState() { return OBJECT_OFFSETOF(RegExp, m_state); }
#if ENABLE(AOT)
    static constexpr uint8_t stateWithImageCode() { return ImageCode; }
    static constexpr uint8_t stateWithBytecode() { return ByteCode; }
    static constexpr ptrdiff_t offsetOfRegExpBytecode() { return OBJECT_OFFSETOF(RegExp, m_regExpBytecode); }
    static constexpr ptrdiff_t offsetOfImageRecordNumber() { return OBJECT_OFFSETOF(RegExp, m_imageRecordNumber); }
#endif
    static constexpr ptrdiff_t offsetOfNumSubpatterns() { return OBJECT_OFFSETOF(RegExp, m_numSubpatterns); }
    static constexpr ptrdiff_t offsetOfAtom() { return OBJECT_OFFSETOF(RegExp, m_atom); }
    static constexpr ptrdiff_t offsetOfRareData() { return OBJECT_OFFSETOF(RegExp, m_rareData); }
#if ENABLE(YARR_JIT)
    static constexpr ptrdiff_t offsetOfRegExpJITCode() { return OBJECT_OFFSETOF(RegExp, m_regExpJITCode); }
#endif
    static constexpr uint16_t globalOrStickyFlagsMask = OptionSet<Yarr::Flags> { Yarr::Flags::Global, Yarr::Flags::Sticky }.toRaw();

    OptionSet<Yarr::Flags> flags() const { return m_flags; }
    unsigned minimumSize() const { return m_minimumSize; }
#define JSC_DEFINE_REGEXP_FLAG_ACCESSOR(key, name, lowerCaseName, index) bool lowerCaseName() const { return m_flags.contains(Yarr::Flags::name); }
    JSC_REGEXP_FLAGS(JSC_DEFINE_REGEXP_FLAG_ACCESSOR)
#undef JSC_DEFINE_REGEXP_FLAG_ACCESSOR
    bool globalOrSticky() const { return global() || sticky(); }
    bool eitherUnicode() const { return unicode() || unicodeSets(); }

    const String& pattern() const LIFETIME_BOUND { return m_patternString; }

    bool isValid() const { return !Yarr::hasError(m_constructionErrorCode); }
    ASCIILiteral errorMessage() const { return Yarr::errorMessage(m_constructionErrorCode); }
    JSObject* errorToThrow(JSGlobalObject* globalObject) { return Yarr::errorToThrow(globalObject, m_constructionErrorCode); }
    void reset()
    {
        m_state = NotCompiled;
        m_minimumSize = 0;
        m_constructionErrorCode = Yarr::ErrorCode::NoError;
    }

    JS_EXPORT_PRIVATE int match(JSGlobalObject*, StringView, unsigned startOffset, std::span<int> ovector);

    // Returns false if we couldn't run the regular expression for any reason.
    bool matchConcurrently(VM&, StringView, unsigned startOffset, int& position, std::span<int> ovector);
    
    JS_EXPORT_PRIVATE MatchResult match(JSGlobalObject*, StringView, unsigned startOffset);

    bool matchConcurrently(VM&, StringView, unsigned startOffset, MatchResult&);

    // Call these versions of the match functions if you're desperate for performance.
    template<Yarr::MatchFrom thread = Yarr::MatchFrom::VMThread>
    int matchInline(JSGlobalObject* nullOrGlobalObject, VM&, StringView, unsigned startOffset, std::span<int> ovector);
    template<Yarr::MatchFrom thread = Yarr::MatchFrom::VMThread>
    MatchResult matchInline(JSGlobalObject* nullOrGlobalObject, VM&, StringView, unsigned startOffset);

    static bool splitsSurrogatePair(StringView s, unsigned offset)
    {
        return offset && offset < s.length() && U16_IS_TRAIL(s[offset]) && U16_IS_LEAD(s[offset - 1]);
    }
    
    unsigned numSubpatterns() const { return m_numSubpatterns; }

    unsigned offsetVectorBaseForNamedCaptures() const
    {
        return (numSubpatterns() + 1) * 2;
    }

    int offsetVectorSize() const { return m_ovector.size(); }

    std::span<int> ovectorSpan() { return m_ovector.mutableSpan(); }

    bool hasNamedCaptures() const
    {
        return m_rareData && !m_rareData->m_captureGroupNames.isEmpty();
    }

    bool hasDuplicateNamedCaptureGroups() const
    {
        return m_rareData && m_rareData->m_numDuplicateNamedCaptureGroups;
    }

    const AtomString& getCaptureGroupNameForSubpatternId(unsigned i) const
    {
        if (!i || !m_rareData || m_rareData->m_captureGroupNames.isEmpty())
            return nullAtom();
        ASSERT(m_rareData);
        return m_rareData->m_captureGroupNames[i];
    }

    Structure* ensureGroupsStructure(VM&, JSGlobalObject*);

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN
    template <typename Offsets>
    unsigned subpatternIdForGroupName(StringView groupName, const Offsets ovector) const
    {
        if (!m_rareData)
            return 0;
        auto it = m_rareData->m_namedGroupToParenIndices.find<StringViewHashTranslator>(groupName);
        if (it == m_rareData->m_namedGroupToParenIndices.end())
            return 0;
        if (it->value.size() == 1)
            return it->value[0];

        return ovector[offsetVectorBaseForNamedCaptures() + it->value[0] - 1];
    }
WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

    // Whether this has matched since the last full collection began.
    bool wasUsedInCurrentFullCollectionCycle(VM&) const;

#if ENABLE(AOT)
    // Runs a global search for a pattern that is one character class, or a repetition of one, in a single pass. Returns false if the caller has to search match by match.
    bool collectMatchesOfOneSetOrRun(VM&, StringView, Vector<unsigned, 128>& matches);
    bool hasImageCodeFor(bool subjectIs8Bit) const { return m_state == ImageCode && (subjectIs8Bit || m_regExpJITCode->has16BitCode()); }
    // The start of the result is -1 where there is no match, and less than that where the code has given the search back. Then the caller falls back to match() with a SearchBehindImageCode.
    template<typename CharacterType>
    MatchResult executeImageCode(std::span<const CharacterType> subject, unsigned start, Yarr::MatchingContext& context) { return m_regExpJITCode->execute(subject, start, m_ovector.mutableSpan().data(), &context); }
    class SearchBehindImageCode {
        WTF_MAKE_NONCOPYABLE(SearchBehindImageCode);
        WTF_FORBID_HEAP_ALLOCATION;
    public:
        // Every attempt in front of the last one has failed. The end is 0 where the code doesn't say where that began.
        SearchBehindImageCode(RegExp* regExp, unsigned start, MatchResult result)
            : m_regExp(regExp)
            , m_start(std::max(start, static_cast<unsigned>(result.end)))
        {
            m_regExp->m_regExpJITCode->setPlacesPassedByCaller(m_start - start);
        }
        ~SearchBehindImageCode() { m_regExp->m_regExpJITCode->setPlacesPassedByCaller(0); }
        unsigned start() const { return m_start; }

    private:
        RegExp* m_regExp;
        unsigned m_start;
    };
#endif

#if ENABLE(AOT)
    bool isFromImage() const { return m_state == ImageCode || m_state == ImageCodeBehindLimit || m_state == ImageAtom; }
#endif

    // True in the states that a match seldom meets.
    bool isBehindLimitOrHasImageCode() const
    {
#if ENABLE(AOT)
        return m_state >= ImageCode && m_state <= ImageCodeBehindLimit;
#else
        return m_state == JITCodeBehindLimit;
#endif
    }

    bool hasCode() const { return m_state > ParseError && m_state < NotCompiled; }

    bool hasCodeFor(Yarr::CharSize);
    bool hasMatchOnlyCodeFor(Yarr::CharSize);

    void deleteCode();

#if ENABLE(REGEXP_TRACING)
    constexpr static unsigned SameLineFormatedRegExpnWidth = 74;
    static void printTraceHeader();
    void printTraceData();
#endif

    inline static Structure* createStructure(VM&, JSGlobalObject*, JSValue);

    DECLARE_INFO;

    RegExpKey key() { return RegExpKey(m_flags, m_patternString); }

    String escapedPattern() const;
    JS_EXPORT_PRIVATE static String escapedPattern(const String& pattern);

    String toSourceString() const;

#if ENABLE(YARR_JIT)
    Yarr::YarrCodeBlock* getRegExpJITCodeBlock()
    {
        if (m_state != JITCode)
            return nullptr;

        return m_regExpJITCode.get();
    }

    Yarr::YarrCodeBlock* getRegExpJITCodeBlockConcurrently()
    {
        return m_regExpJITCode.get();
    }
#endif

    bool hasValidAtom() const { return !m_atom.isNull(); }
    const String& atom() const LIFETIME_BOUND { return m_atom; }
    Yarr::SpecificPattern specificPattern() const { return m_specificPattern; }
    std::optional<Yarr::CharacterSetView> specificCharacterClass() const;

    void setIsComingFromLiteral() { m_isComingFromLiteral = true; }

    const WTF::BitSet<256>* firstCharacterBitmap(FirstCharacterFilterPosition);

private:
    template<Yarr::MatchFrom thread>
    int matchInlineOnce(JSGlobalObject* nullOrGlobalObject, VM&, StringView, unsigned startOffset, std::span<int> ovector);
    template<Yarr::MatchFrom thread>
    MatchResult matchInlineOnce(JSGlobalObject* nullOrGlobalObject, VM&, StringView, unsigned startOffset);
    template<Yarr::MatchFrom thread>
    int matchInlineAtCodePointBoundaries(JSGlobalObject* nullOrGlobalObject, VM&, StringView, unsigned startOffset, std::span<int> ovector);
    template<Yarr::MatchFrom thread>
    MatchResult matchInlineAtCodePointBoundaries(JSGlobalObject* nullOrGlobalObject, VM&, StringView, unsigned startOffset);

    friend class RegExpCache;
    RegExp(VM&, const String&, OptionSet<Yarr::Flags>);
    void finishCreation(VM&);

    void updateMetadataFromPattern(Yarr::YarrPattern&);

    static RegExp* createWithoutCaching(VM&, const String&, OptionSet<Yarr::Flags>);
    void finishCreationFromCache(VM&, unsigned numSubpatterns, String&& atom, Yarr::SpecificPattern);
    enum class BytecodeIsFor : bool { Interpreter, LongSearch };
#if ENABLE(AOT)
    void finishCreationFromImage(VM&, const AOT::ImageRegExp&);
    bool takeCodeFromImage(VM&);
    int matchWithImageCode(JSGlobalObject* nullOrGlobalObject, VM&, StringView, unsigned startOffset, int* offsetVector);
    int matchInStateBehindLimitOfImageCode(JSGlobalObject*, VM&, StringView, unsigned startOffset, int* offsetVector);
    std::optional<int> interpretBehindLimitOfImageCode(JSGlobalObject*, VM&, StringView, unsigned startOffset, int* offsetVector, bool& hasUsedUpSteps, unsigned startOfLastAttempt = 0);
    int interpretWithoutLimit(JSGlobalObject*, VM&, StringView, unsigned startOffset, int* offsetVector, bool hasUsedUpSteps);
    static void countInterpretedMatch(VM&);
    void countBytecodeCompilation(VM&, BytecodeIsFor) const;
    void crashIfLiteralIsInterpreted() const;
#endif

    // The states with code stand together, and so do those of isBehindLimitOrHasImageCode(). A match compares with ImageCode once to tell it from those in front of it and behind it.
    enum RegExpState : uint8_t {
        ParseError,
        JITCode,
        ByteCode,
#if ENABLE(AOT)
        ImageCode,
#endif
        JITCodeBehindLimit, // Has the code too, but the interpreter had to finish the last search: see YarrCodeBlock::startsInInterpreter().
#if ENABLE(AOT)
        ImageCodeBehindLimit, // The same for code from an image. Compiled code only looks for ImageCode, and calls match() here.
        ImageAtom,
#endif
        NotCompiled
    };

    void byteCodeCompileIfNecessary(VM*, BytecodeIsFor = BytecodeIsFor::Interpreter);
    // For a search that has stopped with JSRegExpResult::Interrupted. Where the VM terminates, the exception is thrown and there is no match. Else these go on with the search.
    static bool terminateIfRequested(JSGlobalObject*, VM&);
    int interpretInterruptedSearch(JSGlobalObject*, VM&, StringView, unsigned startOffset, int* offsetVector);
#if ENABLE(YARR_JIT)
    // May return JSRegExpResult::JITCodeFailure. The offsets are null for code that only matches.
    // Code that writes offsets has kept the place where its last attempt began in the first one. So a match needs nothing but the start from the result of the code.
    static MatchResult interruptedResult(const int* offsetVector) { return MatchResult(static_cast<size_t>(Yarr::JSRegExpResult::Interrupted), static_cast<unsigned>(offsetVector[0])); }
    MatchResult continueInterruptedSearch(JSGlobalObject*, VM&, StringView, unsigned startOffset, int* offsetVector, MatchResult interrupted);
    MatchResult matchBehindLongSearch(JSGlobalObject*, VM&, StringView, unsigned startOffset, int* offsetVector);
    // For a match that the JIT has given up with JSRegExpResult::ErrorHitLimit, once there is bytecode.
    int matchBehindMatchLimit(JSGlobalObject*, VM&, StringView, unsigned startOffset, int* offsetVector);
    MatchResult matchBehindMatchLimit(JSGlobalObject*, VM&, StringView, unsigned startOffset);
    // For a match that the JIT has given up because it reads the same characters again and again, once there is bytecode.
    // startOfLastAttempt: of the search that has come to the limit, 0 if the code does not know it.
    int matchBehindReadLimit(JSGlobalObject*, VM&, StringView, unsigned startOffset, int* offsetVector, unsigned startOfLastAttempt = 0);
    MatchResult matchBehindReadLimit(JSGlobalObject*, VM&, StringView, unsigned startOffset, unsigned startOfLastAttempt = 0);
    // Of a search that compiled code makes in slices.
    struct PaceOfCode {
        uint64_t turnsForEachPlace() const { return places ? turns / places : 0; }

        uint64_t turns { 0 };
        uint64_t places { 0 };
    };
    std::optional<MatchResult> matchInSlices(JSGlobalObject*, VM&, StringView, unsigned& startOffset, int* offsetVector, PaceOfCode&, std::optional<uint64_t> mostTurns = std::nullopt);
    std::optional<MatchResult> matchBeforeTableIsMade(JSGlobalObject*, VM&, StringView, unsigned& startOffset, int* offsetVector, unsigned startOfLastAttempt, PaceOfCode&);
    std::optional<int> interpretInStateBehindLimit(JSGlobalObject*, VM&, StringView, unsigned startOffset, int* offsetVector);
    int matchInStateBehindLimit(JSGlobalObject*, VM&, StringView, unsigned startOffset, std::span<int> ovector);
    MatchResult matchInStateBehindLimit(JSGlobalObject*, VM&, StringView, unsigned startOffset);
    void didInterpretBehindReadLimit(unsigned subjectLength, uint64_t work);
    void setIsBehindLimit(bool);
    Yarr::YarrCodeBlock* codeWithoutReadLimit(VM&, StringView, Yarr::ExecutionMode);
#endif

    void compile(VM*, Yarr::CharSize, std::optional<StringView> sampleString);
    void compileIfNecessary(VM&, Yarr::CharSize, std::optional<StringView> sampleString);

    void compileMatchOnly(VM*, Yarr::CharSize, std::optional<StringView> sampleString);
    void compileIfNecessaryMatchOnly(VM&, Yarr::CharSize, std::optional<StringView> sampleString);

    static uint8_t currentUseEpoch(VM&);
    template<Yarr::MatchFrom> void noteUse(VM&);

#if ENABLE(YARR_JIT_DEBUG)
    void matchCompareWithInterpreter(StringView, int startOffset, int* offsetVector, int jitResult);
#endif

#if ENABLE(YARR_JIT)
    Yarr::YarrCodeBlock& ensureRegExpJITCode();
    bool compileWithJIT(VM*, Yarr::YarrPattern&, Yarr::CharSize, std::optional<StringView> sampleString, Yarr::ExecutionMode);
#endif

    struct RareData {
        WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(RareData);
        unsigned m_numDuplicateNamedCaptureGroups;
        FixedVector<AtomString> m_captureGroupNames;

        // This first element of the RHS vector is the subpatternId in the non-duplicate case.
        // For the duplicate case, the first element is the namedCaptureGroupId.
        // The remaining elements are the subpatternIds for each of the duplicate groups.
        HashMap<String, Vector<unsigned>> m_namedGroupToParenIndices;
#if USE(BUN_JSC_ADDITIONS)
        // Weak: the VM's cache hands one RegExp to every realm that writes the same pattern, and a Structure keeps its whole realm alive.
        Weak<Structure> m_cachedGroupsStructure;
#else
        WriteBarrierStructureID m_cachedGroupsStructureID;
#endif
        std::unique_ptr<const Yarr::CharacterSetWithRanges> m_specificCharacterClass;
    };

    String m_patternString;
    String m_atom;
    RegExpState m_state { NotCompiled };
    // Bun: upstream's two flags share the byte of m_specificPattern. Behind m_imageRecordNumber they began a ninth byte, and the cell took 96 bytes in place of 80.
    Yarr::SpecificPattern m_specificPattern : 6 { Yarr::SpecificPattern::None };
    bool m_isComingFromLiteral : 1 { false };
    mutable bool m_sourceIsKnownToBePattern : 1 { false };
    OptionSet<Yarr::Flags> m_flags;
    Yarr::ErrorCode m_constructionErrorCode { Yarr::ErrorCode::NoError };
    uint8_t m_lastUseEpoch { 0 }; // The low bits of the heap's marking version (one per full collection) at the last match.
#if ENABLE(AOT)
    uint16_t m_imageRecordNumber { 0 };
#endif
    unsigned m_numSubpatterns { 0 };
    unsigned m_minimumSize { 0 };
    std::unique_ptr<Yarr::BytecodePattern> m_regExpBytecode;
#if ENABLE(YARR_JIT)
    std::unique_ptr<Yarr::YarrCodeBlock> m_regExpJITCode;
#endif
    std::unique_ptr<RareData> m_rareData;
    FixedVector<int> m_ovector;
    mutable ThreadSafeLazyUniquePtr<const WTF::BitSet<256>> m_firstCharacterBitmap;
#if ENABLE(REGEXP_TRACING)
    double m_rtMatchOnlyTotalSubjectStringLen { 0.0 };
    double m_rtMatchTotalSubjectStringLen { 0.0 };
    unsigned m_rtMatchOnlyCallCount { 0 };
    unsigned m_rtMatchOnlyFoundCount { 0 };
    unsigned m_rtMatchCallCount { 0 };
    unsigned m_rtMatchFoundCount { 0 };
#endif
};

#if CPU(ADDRESS64) && ENABLE(YARR_JIT) && !ENABLE(REGEXP_TRACING)
static_assert(sizeof(RegExp) <= 80);
#endif

} // namespace JSC
