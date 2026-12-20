/*
 *  Copyright (C) 1999-2001, 2004 Harri Porten (porten@kde.org)
 *  Copyright (c) 2007-2021 Apple Inc. All rights reserved.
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

#include "config.h"
#include "RegExp.h"

#include "AOTRemovableFeature.h"
#include "Lexer.h"
#include "RegExpCache.h"
#include "RegExpInlines.h"
#include "SourceCharacters.h"
#include "TopExceptionScope.h"
#include "WeakInlines.h"
#include "YarrCharacterSetBits.h"
#include "YarrJIT.h"
#include "YarrPattern.h"
#include "YarrSyntaxChecker.h"
#include <bit>
#include <wtf/Assertions.h>
#include <wtf/Atomics.h>
#include <wtf/DataLog.h>
#include <wtf/SetForScope.h>
#include <wtf/text/MakeString.h>

#include "AOTRegExpInProcessLoader.h"
#include "AOTRegExpRecords.h"
#include "AOTRuntimeReporter.h"

namespace JSC {

const ClassInfo RegExp::s_info = { "RegExp"_s, nullptr, nullptr, nullptr, CREATE_METHOD_TABLE(RegExp) };

#if REGEXP_FUNC_TEST_DATA_GEN
const char* const RegExpFunctionalTestCollector::s_fileName = "/tmp/RegExpTestsData";
RegExpFunctionalTestCollector* RegExpFunctionalTestCollector::s_instance = 0;

RegExpFunctionalTestCollector* RegExpFunctionalTestCollector::get()
{
    if (!s_instance)
        s_instance = new RegExpFunctionalTestCollector();

    return s_instance;
}

void RegExpFunctionalTestCollector::outputOneTest(RegExp* regExp, StringView s, int startOffset, int* ovector, int result)
{
    if ((!m_lastRegExp) || (m_lastRegExp != regExp)) {
        m_lastRegExp = regExp;
        fputc('/', m_file);
        outputEscapedString(regExp->pattern(), true);
        fputc('/', m_file);
        SAFE_FPRINTF(m_file, "%s\n", Yarr::flagsString(regExp->flags()));
    }

    fprintf(m_file, " \"");
    outputEscapedString(s);
    fprintf(m_file, "\", %d, %d, (", startOffset, result);
    for (unsigned i = 0; i <= regExp->numSubpatterns(); i++) {
        int subpatternBegin = ovector[i * 2];
        int subpatternEnd = ovector[i * 2 + 1];
        if (subpatternBegin == -1 || subpatternEnd < subpatternBegin) {
            subpatternBegin = -1;
            subpatternEnd = -1;
        }
        fprintf(m_file, "%d, %d", subpatternBegin, subpatternEnd);
        if (i < regExp->numSubpatterns())
            fputs(", ", m_file);
    }

    fprintf(m_file, ")\n");
    fflush(m_file);
}

RegExpFunctionalTestCollector::RegExpFunctionalTestCollector()
{
    m_file = fopen(s_fileName, "r+");
    if  (!m_file)
        m_file = fopen(s_fileName, "w+");

    fseek(m_file, 0L, SEEK_END);
}

RegExpFunctionalTestCollector::~RegExpFunctionalTestCollector()
{
    fclose(m_file);
    s_instance = 0;
}

void RegExpFunctionalTestCollector::outputEscapedString(StringView s, bool escapeSlash)
{
    int len = s.length();
    
    for (int i = 0; i < len; ++i) {
        char16_t c = s[i];

        switch (c) {
        case '\0':
            fputs("\\0", m_file);
            break;
        case '\a':
            fputs("\\a", m_file);
            break;
        case '\b':
            fputs("\\b", m_file);
            break;
        case '\f':
            fputs("\\f", m_file);
            break;
        case '\n':
            fputs("\\n", m_file);
            break;
        case '\r':
            fputs("\\r", m_file);
            break;
        case '\t':
            fputs("\\t", m_file);
            break;
        case '\v':
            fputs("\\v", m_file);
            break;
        case '/':
            if (escapeSlash)
                fputs("\\/", m_file);
            else
                fputs("/", m_file);
            break;
        case '\"':
            fputs("\\\"", m_file);
            break;
        case '\\':
            fputs("\\\\", m_file);
            break;
        case '\?':
            fputs("\?", m_file);
            break;
        default:
            if (c > 0x7f)
                fprintf(m_file, "\\u%04x", c);
            else 
                fputc(c, m_file);
            break;
        }
    }
}
#endif

RegExp::RegExp(VM& vm, const String& patternString, OptionSet<Yarr::Flags> flags)
    : JSCell(vm, vm.regExpStructure.get())
    , m_patternString(patternString)
    , m_flags(flags)
{
    ASSERT(m_flags != Yarr::Flags::DeletedValue);
}

// Shorter patterns are built eagerly: that is cheap and is what recognizes the m_specificPattern shapes.
static constexpr unsigned maxEagerlyConstructedPatternLength = 64;
// Deeper patterns are built eagerly so that YarrPatternConstructor's recursion limit still reports at construction.
static constexpr unsigned maxLazilyConstructedParenthesesDepth = 64;

static void countParsedPattern(VM& vm)
{
#if ENABLE(AOT)
    if (vm.hasCompiledCode()) [[unlikely]]
        AOT::countEvent(vm, AOT::RuntimeCounterID::RegExpPatternsParsed);
#else
    UNUSED_PARAM(vm);
#endif
}

void RegExp::finishCreation(VM& vm)
{
    Base::finishCreation(vm);
#if ENABLE(AOT)
    if (vm.hasCompiledCode()) [[unlikely]] {
        if (const AOT::ImageRegExp* record = AOT::findRegExpRecord(vm, m_patternString, m_flags)) {
            finishCreationFromImage(vm, *record);
            if (record->form() != AOT::RegExpRecordForm::NoMetadata)
                return;
        }
    }
#endif
    // Four of five patterns that a compiled program makes out of text are never matched.
    unsigned maxEagerLength = vm.hasCompiledCode() ? 0 : maxEagerlyConstructedPatternLength;
    if (Options::useLazyRegExpPatternConstruction() && m_patternString.length() > maxEagerLength) {
        countParsedPattern(vm);
        Yarr::SyntaxSummary summary = Yarr::checkSyntax(m_patternString, m_flags);
        m_constructionErrorCode = summary.error;
        if (!isValid()) {
            m_state = ParseError;
            return;
        }
        bool reportsConstructionErrors = summary.hasCountedQuantifier && m_patternString.length() <= maxEagerlyConstructedPatternLength;
        if (!summary.hasNamedCaptureGroups && !summary.isOnlyPatternCharacters && summary.maxParenthesesDepth <= maxLazilyConstructedParenthesesDepth && !reportsConstructionErrors) {
            m_numSubpatterns = summary.numSubpatterns;
            m_ovector = FixedVector<int>(offsetVectorBaseForNamedCaptures());
            return;
        }
    }

    countParsedPattern(vm);
    Yarr::YarrPattern pattern(m_patternString, m_flags, m_constructionErrorCode, Yarr::ExecutionMode::IncludeSubpatterns, vm.hasCompiledCode() ? Yarr::PatternAnalysis::CharacterClassForms : Yarr::PatternAnalysis::Skipped);
    if (!isValid()) {
        m_state = ParseError;
        return;
    }

    updateMetadataFromPattern(pattern);

    unsigned offsetVectorSize = offsetVectorBaseForNamedCaptures();
    if (hasNamedCaptures())
        offsetVectorSize += m_rareData->m_numDuplicateNamedCaptureGroups;
    m_ovector = FixedVector<int>(offsetVectorSize);
}

#if ENABLE(AOT)
static constexpr uint16_t imageRecordIsFoundByPattern = std::numeric_limits<uint16_t>::max();

const AOT::ImageRegExp* RegExp::imageRecord() const
{
    if (!m_imageRecordNumber)
        return nullptr;
    VM& vm = this->vm();
    if (m_imageRecordNumber == imageRecordIsFoundByPattern) [[unlikely]]
        return AOT::findRegExpRecord(vm, m_patternString, m_flags);
    return &AOT::RegExpRecords(*vm.aotState().image).at(AOT::RegExpRecordID(static_cast<uint32_t>(m_imageRecordNumber - 1)));
}

void RegExp::finishCreationFromImage(VM& vm, const AOT::ImageRegExp& record)
{
    uint32_t index = AOT::RegExpRecords(*vm.aotState().image).idOf(record).index();
    m_imageRecordNumber = index + 1 < imageRecordIsFoundByPattern ? index + 1 : imageRecordIsFoundByPattern;
    if (!record.isLiteral)
        AOT::countEvent(vm, AOT::RuntimeCounterID::PredictedRegExpsCreated);
    if (record.form() == AOT::RegExpRecordForm::NoMetadata)
        return;

    m_numSubpatterns = record.numSubpatterns;
    // Without code the first use compiles the pattern to bytecode, which can fail. compile() sets the minimum size once that has succeeded, so no subject is rejected before.
    if (record.form() != AOT::RegExpRecordForm::NoCode)
        m_minimumSize = record.minimumSize;
    m_specificPattern = record.specificPattern();
    if (record.form() == AOT::RegExpRecordForm::Atom) {
        m_atom = AOT::regExpAtomOf(vm, record);
        m_state = ImageAtom;
    }
    if (record.hasNamedGroups) {
        auto groups = AOT::decodeRegExpNamedGroups(vm, record);
        auto rareData = makeUnique<RareData>();
        rareData->m_numDuplicateNamedCaptureGroups = groups.numDuplicateNamedCaptureGroups;
        rareData->m_captureGroupNames = WTF::move(groups.captureGroupNames);
        rareData->m_namedGroupToParenIndices = WTF::move(groups.namedGroupToParenIndices);
        WTF::storeStoreFence();
        m_rareData = WTF::move(rareData);
    }
    m_ovector = FixedVector<int>(offsetVectorBaseForNamedCaptures() + (m_rareData ? m_rareData->m_numDuplicateNamedCaptureGroups : 0));
}
#endif

void RegExp::updateMetadataFromPattern(Yarr::YarrPattern& pattern)
{
    m_atom = WTF::move(pattern.m_atom);
    m_specificPattern = pattern.m_specificPattern;

    m_numSubpatterns = pattern.m_numSubpatterns;
#if USE(BUN_JSC_ADDITIONS)
    // The compile paths call this again for a RegExp whose RareData finishCreation already built (the callers
    // RELEASE_ASSERT that the pattern parsed to the same subpattern count). Replacing it would free a RareData
    // the concurrent marker may be reading in visitChildren and drop the cached Structure of the groups.
    if (m_rareData)
        return;
#endif
    if (!pattern.m_captureGroupNames.isEmpty() || !pattern.m_namedGroupToParenIndices.isEmpty() || pattern.m_specificCharacterClass) {
        auto rareData = makeUnique<RareData>();
        rareData->m_numDuplicateNamedCaptureGroups = pattern.m_numDuplicateNamedCaptureGroups;
        rareData->m_captureGroupNames = FixedVector<AtomString>::map(pattern.m_captureGroupNames, [](auto& name) {
            return AtomString { name };
        });
        rareData->m_namedGroupToParenIndices.swap(pattern.m_namedGroupToParenIndices);
        rareData->m_specificCharacterClass = WTF::move(pattern.m_specificCharacterClass);
        // The concurrent GC thread reads m_rareData in visitChildren, so it must observe a fully initialized RareData.
        WTF::storeStoreFence();
        m_rareData = WTF::move(rareData);
    }
}

NEVER_INLINE void RegExp::destroy(JSCell* cell)
{
    RegExp* thisObject = static_cast<RegExp*>(cell);
#if REGEXP_FUNC_TEST_DATA_GEN
    RegExpFunctionalTestCollector::get()->clearRegExp(this);
#endif
    JSC_REMOVABLE_DEFINITION(RegExp, &RegExp::destroy);
    thisObject->RegExp::~RegExp();
}

size_t RegExp::estimatedSize(JSCell* cell, VM& vm)
{
    RegExp* thisObject = static_cast<RegExp*>(cell);
    size_t regexDataSize = thisObject->m_regExpBytecode ? thisObject->m_regExpBytecode->estimatedSizeInBytes() : 0;
#if ENABLE(YARR_JIT)
    if (auto* jitCode = thisObject->m_regExpJITCode.get())
        regexDataSize += jitCode->size();
#endif
    regexDataSize += thisObject->m_ovector.byteSize();
    if (thisObject->m_firstCharacterBitmap.get())
        regexDataSize += sizeof(WTF::BitSet<256>);
    return Base::estimatedSize(cell, vm) + regexDataSize;
}

unsigned RegExp::searchesLeftToTable() const
{
    return m_regExpBytecode && m_regExpBytecode->m_flatProgram ? m_regExpBytecode->m_flatProgram->searchesLeftToTable : 0;
}

template<typename Visitor>
void RegExp::visitChildrenImpl(JSCell* cell, Visitor& visitor)
{
    auto* thisObject = uncheckedDowncast<RegExp>(cell);
    ASSERT_GC_OBJECT_INHERITS(thisObject, info());
    Base::visitChildren(thisObject, visitor);
#if !USE(BUN_JSC_ADDITIONS)
    if (thisObject->m_rareData)
        visitor.append(thisObject->m_rareData->m_cachedGroupsStructureID);
#endif
}

DEFINE_VISIT_CHILDREN(RegExp);

Structure* RegExp::ensureGroupsStructure(VM& vm, JSGlobalObject* globalObject)
{
    ASSERT(hasNamedCaptures());
#if USE(BUN_JSC_ADDITIONS)
    if (Structure* cached = m_rareData->m_cachedGroupsStructure.get()) {
#else
    if (Structure* cached = m_rareData->m_cachedGroupsStructureID.get()) {
#endif
        if (cached->realm() == globalObject)
            return cached;
    }

    Structure* baseStructure = globalObject->nullPrototypeObjectStructure();
    if (m_rareData->m_namedGroupToParenIndices.size() > baseStructure->inlineCapacity())
        return nullptr;

    Structure* structure = baseStructure;
    PropertyOffset offset = invalidOffset;
    PropertyOffset expectedOffset = 0;
    for (auto& name : m_rareData->m_captureGroupNames) {
        if (name.isEmpty())
            continue;
        structure = Structure::addPropertyTransition(vm, structure, Identifier::fromString(vm, name), 0, offset);
        // Callers store via putDirectOffset assuming sequential inline offsets.
        if (offset != expectedOffset || structure->isDictionary())
            return nullptr;
        expectedOffset++;
    }
    ASSERT(!structure->outOfLineCapacity());
#if USE(BUN_JSC_ADDITIONS)
    m_rareData->m_cachedGroupsStructure = Weak<Structure>(structure);
#else
    m_rareData->m_cachedGroupsStructureID.set(vm, this, structure);
#endif
    return structure;
}

RegExp* RegExp::createWithoutCaching(VM& vm, const String& patternString, OptionSet<Yarr::Flags> flags)
{
    RegExp* regExp = new (NotNull, allocateCell<RegExp>(vm)) RegExp(vm, patternString, flags);
    regExp->finishCreation(vm);
    return regExp;
}

#if ENABLE(AOT)
NEVER_INLINE RegExp* RegExp::createFromImage(VM& vm, const String& pattern, OptionSet<Yarr::Flags> flags, const AOT::ImageRegExp& record)
{
    JSC_REMOVABLE_DEFINITION(RegExp, &RegExp::createFromImage);
    ASSERT(AOT::ImageRegExp::significantFlags(flags) == record.flags());
    if (record.form() == AOT::RegExpRecordForm::NoMetadata)
        return RegExp::create(vm, pattern, flags);
    RegExp* regExp = new (NotNull, allocateCell<RegExp>(vm)) RegExp(vm, pattern, flags);
    regExp->Base::finishCreation(vm);
    regExp->finishCreationFromImage(vm, record);
    return regExp;
}
#endif

RegExp* RegExp::create(VM& vm, const String& patternString, OptionSet<Yarr::Flags> flags)
{
    return vm.regExpCache()->lookupOrCreate(vm, patternString, flags);
}

void RegExp::finishCreationFromCache(VM& vm, unsigned numSubpatterns, String&& atom, Yarr::SpecificPattern specificPattern)
{
    Base::finishCreation(vm);
    m_atom = WTF::move(atom);
    // The bytecode cache carries no character set: the first compile finds a class form again.
    bool needsCharacterSet = specificPattern == Yarr::SpecificPattern::CharacterClass || specificPattern == Yarr::SpecificPattern::CharacterClassPlus;
    m_specificPattern = needsCharacterSet ? Yarr::SpecificPattern::None : specificPattern;
    m_numSubpatterns = numSubpatterns;
    m_ovector = FixedVector<int>(offsetVectorBaseForNamedCaptures());
}

std::optional<Yarr::CharacterSetView> RegExp::specificCharacterClass() const
{
    switch (m_specificPattern) {
    case Yarr::SpecificPattern::None:
    case Yarr::SpecificPattern::Atom:
    case Yarr::SpecificPattern::LeadingSpacesStar:
    case Yarr::SpecificPattern::LeadingSpacesPlus:
    case Yarr::SpecificPattern::TrailingSpacesStar:
    case Yarr::SpecificPattern::TrailingSpacesPlus:
    case Yarr::SpecificPattern::LeadingOrTrailingSpacesStar:
    case Yarr::SpecificPattern::LeadingOrTrailingSpacesPlus:
    case Yarr::SpecificPattern::Newlines:
    case Yarr::SpecificPattern::OptionalCRThenLF:
        return std::nullopt;
    case Yarr::SpecificPattern::CharacterClass:
    case Yarr::SpecificPattern::CharacterClassPlus:
        if (m_rareData && m_rareData->m_specificCharacterClass)
            return Yarr::CharacterSetView(*m_rareData->m_specificCharacterClass);
#if ENABLE(AOT)
        return AOT::regExpCharacterSetOf(vm(), *imageRecord());
#else
        break;
#endif
    }
    RELEASE_ASSERT_NOT_REACHED();
}


static bool matchesAsCompiledProgram(VM& vm)
{
    // validateRegExpFlatProgram lets a shell that runs no compiled program test the flat program.
    bool result = vm.hasCompiledCode() || Options::validateRegExpFlatProgram();
#if ENABLE(AOT)
    result |= Options::useRegExpImageMode();
#endif
    return result;
}

static Yarr::PatternAnalysis patternAnalysisFor(VM& vm)
{
    return matchesAsCompiledProgram(vm) || !Options::useRegExpJIT() ? Yarr::PatternAnalysis::Performed : Yarr::PatternAnalysis::Skipped;
}

static std::unique_ptr<Yarr::BytecodePattern> byteCodeCompilePattern(VM* vm, Yarr::YarrPattern& pattern, const String& source, Yarr::ErrorCode& errorCode)
{
    auto bytecode = Yarr::byteCompile(pattern, &vm->m_regExpAllocator, errorCode, &vm->m_regExpAllocatorLock, source, matchesAsCompiledProgram(*vm));
    if (bytecode)
        bytecode->setVM(vm);
#if ENABLE(AOT)
    if (bytecode && bytecode->m_flatProgram && bytecode->m_flatProgram->precedingUnits)
        AOT::countEvent(*vm, AOT::RuntimeCounterID::RegExpsSearchedByPrecedingUnit);
#endif
    return bytecode;
}

static std::unique_ptr<Yarr::BytecodePattern> byteCodeCompileAnalyzedPattern(VM* vm, const String& source, OptionSet<Yarr::Flags> flags, Yarr::ErrorCode& errorCode)
{
    Yarr::YarrPattern pattern(source, flags, errorCode, Yarr::ExecutionMode::IncludeSubpatterns, Yarr::PatternAnalysis::Performed);
    if (hasError(errorCode))
        return nullptr;
    return byteCodeCompilePattern(vm, pattern, source, errorCode);
}

#if ENABLE(AOT)
void RegExp::crashIfLiteralIsInterpreted() const
{
    if (!Options::crashIfInterpreterIsUsed() || !m_imageRecordNumber || !imageRecord()->isLiteral || hasValidAtom()) [[likely]]
        return;
    dataLogLn("crashIfInterpreterIsUsed: regular expression /", m_patternString, "/", StringView { Yarr::flagsString(m_flags).span() });
    CRASH();
}
#endif

#if ENABLE(AOT)
void RegExp::countBytecodeCompilation(VM& vm, BytecodeIsFor purpose) const
{
    if (!vm.hasCompiledCode()) [[likely]]
        return;
    if (purpose == BytecodeIsFor::LongSearch) {
        AOT::countEvent(vm, AOT::RuntimeCounterID::RegExpsCompiledForLongSearches);
        return;
    }
    AOT::countEvent(vm, AOT::RuntimeCounterID::RegExpsCompiledToBytecode);
    if (const AOT::ImageRegExp* record = imageRecord())
        AOT::countEvent(vm, record->isLiteral ? AOT::RuntimeCounterID::RegExpLiteralsCompiledToBytecode : AOT::RuntimeCounterID::PredictedRegExpsCompiledToBytecode);
}
#endif

void RegExp::byteCodeCompileIfNecessary(VM* vm, BytecodeIsFor purpose)
{
    JSC_REMOVABLE_DEFINITION(RegExp, &RegExp::byteCodeCompileIfNecessary);
#if ENABLE(AOT)
    if (purpose == BytecodeIsFor::Interpreter)
        crashIfLiteralIsInterpreted();
#endif
    Locker locker { cellLock() };

    if (m_regExpBytecode)
        return;

    countParsedPattern(*vm);
    Yarr::YarrPattern pattern(m_patternString, m_flags, m_constructionErrorCode, Yarr::ExecutionMode::IncludeSubpatterns, Yarr::PatternAnalysis::Performed);
    if (hasError(m_constructionErrorCode)) {
        m_state = ParseError;
        return;
    }
    RELEASE_ASSERT(m_numSubpatterns == pattern.m_numSubpatterns); // came from the bytecode cache or Yarr::checkSyntax, not from a YarrPattern
    if (m_state != JITCode)
        updateMetadataFromPattern(pattern);

#if ENABLE(AOT)
    countBytecodeCompilation(*vm, purpose);
#endif
    m_regExpBytecode = byteCodeCompilePattern(vm, pattern, m_patternString, m_constructionErrorCode);
    if (!m_regExpBytecode) {
        m_state = ParseError;
        return;
    }
}

#if ENABLE(AOT)
bool RegExp::takeCodeFromImage(VM& vm)
{
    if (hasValidAtom() && vm.hasCompiledCode()) {
        m_state = ImageAtom;
        return true;
    }
    const AOT::ImageRegExp* record = imageRecord();
    if (!record || record->form() != AOT::RegExpRecordForm::Code)
        return false;
    if (!hasCode() && !m_isComingFromLiteral)
        vm.regExpCache()->addToStrongCache(this);
    AOT::countEvent(vm, record->isLiteral ? AOT::RuntimeCounterID::RegExpLiteralsGivenCode : AOT::RuntimeCounterID::PredictedRegExpsGivenCode);
    auto entrypoints = AOT::regExpEntrypointsOf(vm, *record);
    ensureRegExpJITCode().setCodeFromImage(entrypoints.for8Bit, record->hasCodeFor8BitSubjectsAlone ? nullptr : entrypoints.for16Bit);
    m_state = ImageCode;
    m_minimumSize = record->minimumSize;
    return true;
}

std::optional<int> RegExp::interpretBehindLimitOfImageCode(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned startOffset, int* offsetVector, bool& hasUsedUpSteps, unsigned startOfLastAttempt)
{
    PaceOfCode pace;
    Yarr::PlacesPassedBefore placesPassed(*m_regExpBytecode, startOffset);
    if (startOfLastAttempt) {
        if (auto result = matchBeforeTableIsMade(nullOrGlobalObject, vm, s, startOffset, offsetVector, startOfLastAttempt, pace))
            return static_cast<int>(result->start);
        placesPassed.goOnFrom(startOffset);
    }
    Yarr::MatchingContextHolder regExpContext(vm, this, Yarr::MatchFrom::VMThread);
    uint64_t work { 0 };
    std::optional<unsigned> startForCode;
    auto start = m_state == ImageCodeBehindLimit
        ? Yarr::interpretBeginningWithTable(m_regExpBytecode.get(), s, startOffset, reinterpret_cast<unsigned*>(offsetVector), work, hasUsedUpSteps)
        : Yarr::interpretBehindReadLimit(m_regExpBytecode.get(), s, startOffset, reinterpret_cast<unsigned*>(offsetVector), work, hasUsedUpSteps, pace.turnsForEachPlace(), startForCode);
    if (startForCode) {
        // Every attempt in front of this one has failed.
        startOffset = *startForCode;
        if (auto result = matchInSlices(nullOrGlobalObject, vm, s, startOffset, offsetVector, pace))
            return static_cast<int>(result->start);
        placesPassed.goOnFrom(startOffset);
        start = Yarr::interpretBehindReadLimit(m_regExpBytecode.get(), s, startOffset, reinterpret_cast<unsigned*>(offsetVector), work, hasUsedUpSteps);
    }
    if (m_state == ImageCodeBehindLimit)
        m_regExpJITCode->didInterpret(work);
    else
        m_regExpJITCode->didReachReadLimit(s.length());
    {
        Locker locker { cellLock() };
        m_state = start ? ImageCodeBehindLimit : ImageCode;
    }
    if (!start) {
        m_regExpJITCode->clearWorkForInterpreter();
        return std::nullopt;
    }
    AOT::countEvent(vm, AOT::RuntimeCounterID::RegExpLongSearchesInterpreted);
    if (*start == Yarr::offsetInterrupted) [[unlikely]]
        return interpretInterruptedSearch(nullOrGlobalObject, vm, s, startOffset, offsetVector);
    return static_cast<int>(*start);
}

NEVER_INLINE int RegExp::matchInStateBehindLimitOfImageCode(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned startOffset, int* offsetVector)
{
    ASSERT(m_state == ImageCodeBehindLimit);
    if (startOffset > s.length())
        return -1;
    if (m_regExpJITCode->startsInInterpreter(s.length())) {
        bool hasUsedUpSteps { false };
        if (auto start = interpretBehindLimitOfImageCode(nullOrGlobalObject, vm, s, startOffset, offsetVector, hasUsedUpSteps))
            return *start;
        // As in interpretInStateBehindLimit().
    }
    {
        Locker locker { cellLock() };
        m_state = ImageCode;
    }
    return matchWithImageCode(nullOrGlobalObject, vm, s, startOffset, offsetVector);
}

int RegExp::matchWithImageCode(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned startOffset, int* offsetVector)
{
    JSC_REMOVABLE_DEFINITION(RegExp, &RegExp::matchWithImageCode);
    ASSERT(m_state == ImageCode);
    if (startOffset > s.length())
        return -1;

    auto execute = [&](auto subject) -> MatchResult {
        Yarr::ExecutingRegExpScope<Yarr::MatchFrom::VMThread> executing(vm, this);
        Yarr::MatchingContext regExpContext(vm, Yarr::MatchFrom::VMThread);
        return m_regExpJITCode->execute(subject, startOffset, offsetVector, &regExpContext);
    };

    // To narrow a subject costs its length, and the match may be decided after one unit.
    constexpr unsigned maxLengthNarrowed = 1024;
    const bool isTooLongToNarrow = !s.is8Bit() && !m_regExpJITCode->has16BitCode() && s.length() > maxLengthNarrowed;

    MatchResult resultOfCode;
    if (s.is8Bit())
        resultOfCode = execute(s.span8());
    else if (m_regExpJITCode->has16BitCode())
        resultOfCode = execute(s.span16());
    else if (isTooLongToNarrow)
        resultOfCode = MatchResult(static_cast<size_t>(Yarr::JSRegExpResult::JITCodeFailure), 0);
    else {
        RELEASE_ASSERT(imageRecord()->hasCodeFor8BitSubjectsAlone);
        std::span<const char16_t> wide = s.span16();
        if (!WTF::charactersAreAllLatin1(wide)) {
            AOT::countEvent(vm, AOT::RuntimeCounterID::RegExp16BitSubjectsRejected);
            return -1;
        }
        AOT::countEvent(vm, AOT::RuntimeCounterID::RegExpSubjectsNarrowed);
        Vector<Latin1Character, 256> narrow(wide.size());
        StringImpl::copyCharacters(narrow.mutableSpan(), wide);
        resultOfCode = execute(narrow.span());
    }
    int result = static_cast<int>(resultOfCode.start);
    if (result >= static_cast<int>(Yarr::JSRegExpResult::ErrorNoMatch)) [[likely]]
        return result;
    // Where the code has come to its limit, if the code can go on with this subject.
    const bool isLimitOfCode = result == static_cast<int>(Yarr::JSRegExpResult::JITCodeFailure) && (s.is8Bit() || m_regExpJITCode->has16BitCode());
    const unsigned startOfLastAttempt = isLimitOfCode ? static_cast<unsigned>(resultOfCode.end) : 0;
    // The interpreter finishes the search of a subject that was narrowed.
    if (result == static_cast<int>(Yarr::JSRegExpResult::Interrupted) && (s.is8Bit() || m_regExpJITCode->has16BitCode())) {
        result = static_cast<int>(continueInterruptedSearch(nullOrGlobalObject, vm, s, startOffset, offsetVector, interruptedResult(offsetVector)).start);
        if (result >= static_cast<int>(Yarr::JSRegExpResult::ErrorNoMatch))
            return result;
    }

    const AOT::ImageRegExp* record = imageRecord();
    // Only useRegExpImageMode has no record. Nothing says there why the code gave up.
    bool isLongSearch = isTooLongToNarrow || !record || record->handsLongSearchesOver;
    byteCodeCompileIfNecessary(&vm, isLongSearch ? BytecodeIsFor::LongSearch : BytecodeIsFor::Interpreter);
    if (m_state == ParseError) {
        if (nullOrGlobalObject) {
            auto throwScope = DECLARE_THROW_SCOPE(vm);
            throwScope.throwException(nullOrGlobalObject, errorToThrow(nullOrGlobalObject));
        }
        if (!hasHardError(m_constructionErrorCode))
            reset();
        return -1;
    }
    Yarr::PlacesPassedBefore placesPassed(*m_regExpBytecode, startOffset, m_regExpJITCode->placesPassedByCaller());
    bool hasUsedUpSteps { false };
    if (isLongSearch && !isTooLongToNarrow) {
        if (auto start = interpretBehindLimitOfImageCode(nullOrGlobalObject, vm, s, startOffset, offsetVector, hasUsedUpSteps, startOfLastAttempt))
            return *start;
    }
    if (isLongSearch)
        AOT::countEvent(vm, AOT::RuntimeCounterID::RegExpLongSearchesInterpreted);
    else {
        AOT::countEvent(vm, AOT::RuntimeCounterID::RegExpCompiledCodeFailures);
        countInterpretedMatch(vm);
    }
    return interpretWithoutLimit(nullOrGlobalObject, vm, s, startOffset, offsetVector, hasUsedUpSteps);
}

int RegExp::interpretWithoutLimit(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned startOffset, int* offsetVector, bool hasUsedUpSteps)
{
    unsigned start;
    {
        Yarr::MatchingContextHolder regExpContext(vm, this, Yarr::MatchFrom::VMThread);
        auto search = hasUsedUpSteps ? Yarr::interpretBehindSearchWithTable : Yarr::interpret;
        start = search(m_regExpBytecode.get(), s, startOffset, reinterpret_cast<unsigned*>(offsetVector));
    }
    if (start == Yarr::offsetInterrupted) [[unlikely]]
        return interpretInterruptedSearch(nullOrGlobalObject, vm, s, startOffset, offsetVector);
    return static_cast<int>(start);
}

bool RegExp::collectMatchesOfOneSetOrRun(VM& vm, StringView subject, Vector<unsigned, 128>& matches)
{
    if (m_state != NotCompiled && m_state != ByteCode)
        return false;
    compileIfNecessary(vm, subject.is8Bit() ? Yarr::CharSize::Char8 : Yarr::CharSize::Char16, subject);
    if (m_state != ByteCode || !m_regExpBytecode)
        return false;
    return Yarr::collectMatchesOfOneSetOrRun(m_regExpBytecode.get(), subject, matches);
}

void RegExp::countInterpretedMatch(VM& vm)
{
    AOT::countEvent(vm, AOT::RuntimeCounterID::RegExpMatchesInterpreted);
}
#endif

#if ENABLE(YARR_JIT)
MatchResult RegExp::continueInterruptedSearch(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned startOffset, int* offsetVector, MatchResult interrupted)
{
    JSC_REMOVABLE_DEFINITION(RegExp, &RegExp::continueInterruptedSearch);
#if ENABLE(AOT)
    const bool isCodeFromImage = isFromImage();
#else
    constexpr bool isCodeFromImage = false;
#endif
    uint64_t turnsTaken = 0;
    unsigned placesTried = 0;
    unsigned timesInterrupted = 0;
    do {
        if (terminateIfRequested(nullOrGlobalObject, vm))
            return MatchResult::failed();
        // Every attempt in front of this one has failed.
        unsigned startOfLastAttempt = static_cast<unsigned>(interrupted.end);
        if (startOfLastAttempt <= startOffset) {
            // One attempt takes all that time, and would begin anew each time.
            return MatchResult(static_cast<size_t>(Yarr::JSRegExpResult::JITCodeFailure), 0);
        }
        // By now a search for the texts that every match holds is worth its time. The code looks only for those that a short search gains by.
        byteCodeCompileIfNecessary(&vm, BytecodeIsFor::LongSearch);
        if (m_state == ParseError)
            return MatchResult(static_cast<size_t>(Yarr::JSRegExpResult::JITCodeFailure), 0);
        turnsTaken += isCodeFromImage ? m_regExpBytecode->m_turnsOfInterruptibleImageCode : Yarr::turnsBetweenInterruptions;
        placesTried += startOfLastAttempt - std::exchange(startOffset, startOfLastAttempt);
        const bool isTimeToDecide = !(turnsTaken % Yarr::turnsBetweenInterruptions);
        // The texts may stand far behind, so a search that is interrupted often doesn't look for them each time.
        if (isTimeToDecide || std::has_single_bit(++timesInterrupted)) {
            startOffset = Yarr::nextStartBehindFailedAttempts(*m_regExpBytecode, s, startOfLastAttempt);
            if (startOffset > s.length())
                return MatchResult::failed();
        }
        if (isTimeToDecide && !Yarr::canFinishWithin(Yarr::mostTurnsOfLongSearch, turnsTaken, placesTried, s.length() - startOffset))
            return matchBehindLongSearch(nullOrGlobalObject, vm, s, startOffset, offsetVector);
        Yarr::MatchingContextHolder regExpContext(vm, this, Yarr::MatchFrom::VMThread);
        if (offsetVector)
            interrupted = s.is8Bit() ? m_regExpJITCode->execute(s.span8(), startOffset, offsetVector, &regExpContext) : m_regExpJITCode->execute(s.span16(), startOffset, offsetVector, &regExpContext);
        else
            interrupted = s.is8Bit() ? m_regExpJITCode->execute(s.span8(), startOffset, &regExpContext) : m_regExpJITCode->execute(s.span16(), startOffset, &regExpContext);
    } while (static_cast<int>(interrupted.start) == static_cast<int>(Yarr::JSRegExpResult::Interrupted));
    return interrupted;
}

// The interpreter would give up the same search later than the code has. What is left is the table, as behind matchLimit.
NEVER_INLINE MatchResult RegExp::matchBehindLongSearch(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned startOffset, int* offsetVector)
{
    Vector<int, 32> offsets;
    if (!offsetVector) {
        offsets.grow(offsetVectorSize());
        offsetVector = offsets.mutableSpan().data();
    }
    unsigned start;
    {
        Yarr::MatchingContextHolder regExpContext(vm, this, Yarr::MatchFrom::VMThread);
        start = Yarr::interpretBehindLongSearch(*m_regExpBytecode, s, startOffset, reinterpret_cast<unsigned*>(offsetVector));
    }
    if (start == Yarr::offsetInterrupted) [[unlikely]]
        start = static_cast<unsigned>(interpretInterruptedSearch(nullOrGlobalObject, vm, s, startOffset, offsetVector));
    return start == Yarr::offsetNoMatch ? MatchResult::failed() : MatchResult(start, static_cast<size_t>(offsetVector[1]));
}

NEVER_INLINE int RegExp::matchBehindMatchLimit(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned startOffset, int* offsetVector)
{
    JSC_REMOVABLE_DEFINITION(RegExp, static_cast<int (RegExp::*)(JSGlobalObject*, VM&, StringView, unsigned, int*)>(&RegExp::matchBehindMatchLimit));
    // split() makes a match at every position, and each would spend the JIT's hundred million turns first. The JIT's code stays, for the optimized code that calls it.
    if (Yarr::remembersFailedSearches(*m_regExpBytecode)) {
        Locker locker { cellLock() };
        if (m_state == JITCode)
            m_state = ByteCode;
    }
    unsigned start;
    {
        Yarr::MatchingContextHolder regExpContext(vm, this, Yarr::MatchFrom::VMThread);
        start = Yarr::interpretBehindMatchLimit(m_regExpBytecode.get(), s, startOffset, reinterpret_cast<unsigned*>(offsetVector));
    }
    if (start == Yarr::offsetInterrupted) [[unlikely]]
        return interpretInterruptedSearch(nullOrGlobalObject, vm, s, startOffset, offsetVector);
    return static_cast<int>(start);
}

NEVER_INLINE MatchResult RegExp::matchBehindMatchLimit(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned startOffset)
{
    JSC_REMOVABLE_DEFINITION(RegExp, static_cast<MatchResult (RegExp::*)(JSGlobalObject*, VM&, StringView, unsigned)>(&RegExp::matchBehindMatchLimit));
    Vector<int, 32> offsetVector;
    offsetVector.grow(offsetVectorSize());
    int result = matchBehindMatchLimit(nullOrGlobalObject, vm, s, startOffset, offsetVector.mutableSpan().data());
    return result >= 0 ? MatchResult(result, offsetVector[1]) : MatchResult::failed();
}

// Null where the JIT makes none.
Yarr::YarrCodeBlock* RegExp::codeWithoutReadLimit(VM& vm, StringView s, Yarr::ExecutionMode mode)
{
    Yarr::YarrCodeBlock& code = m_regExpJITCode->ensureCodeWithoutReadLimit();
    auto hasCode = [&] {
        if (mode == Yarr::ExecutionMode::MatchOnly)
            return s.is8Bit() ? code.has8BitCodeMatchOnly() : code.has16BitCodeMatchOnly();
        return s.is8Bit() ? code.has8BitCode() : code.has16BitCode();
    };
#if ENABLE(JIT)
    if (!hasCode() && !code.failureReason()) {
        Locker locker { cellLock() };
        Yarr::ErrorCode errorCode { Yarr::ErrorCode::NoError };
        Yarr::YarrPattern pattern(m_patternString, m_flags, errorCode, mode, Yarr::PatternAnalysis::Performed);
        if (hasError(errorCode))
            return nullptr;
        callRemovable<RemovableFeature::JIT, RemovedFeatureStub::Abort, &Yarr::jitCompile>(pattern, StringView(m_patternString), s.is8Bit() ? Yarr::CharSize::Char8 : Yarr::CharSize::Char16, s, &vm, code, mode);
    }
#endif
    return hasCode() ? &code : nullptr;
}

void RegExp::didInterpretBehindReadLimit(unsigned subjectLength, uint64_t work)
{
    if (m_state == JITCodeBehindLimit)
        m_regExpJITCode->didInterpret(work);
    else
        m_regExpJITCode->didReachReadLimit(subjectLength);
}

void RegExp::setIsBehindLimit(bool isBehindLimit)
{
    if (m_state != (isBehindLimit ? JITCode : JITCodeBehindLimit))
        return;
    Locker locker { cellLock() };
    m_state = isBehindLimit ? JITCodeBehindLimit : JITCode;
}

// Null where the table has given up. Then the search is made as if none had been made before, so that the same search has the same answer.
std::optional<int> RegExp::interpretInStateBehindLimit(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned startOffset, int* offsetVector)
{
    ASSERT(m_state == JITCodeBehindLimit);
    m_regExpJITCode->didMatchBehindReadLimit();
    Yarr::MatchingContextHolder regExpContext(vm, this, Yarr::MatchFrom::VMThread);
    uint64_t work { 0 };
    bool hasUsedUpSteps { false };
    auto start = Yarr::interpretBeginningWithTable(m_regExpBytecode.get(), s, startOffset, reinterpret_cast<unsigned*>(offsetVector), work, hasUsedUpSteps);
    m_regExpJITCode->didInterpret(work);
    if (!start) {
        m_regExpJITCode->clearWorkForInterpreter();
        return std::nullopt;
    }
    if (*start == Yarr::offsetInterrupted) [[unlikely]]
        return interpretInterruptedSearch(nullOrGlobalObject, vm, s, startOffset, offsetVector);
    return static_cast<int>(*start);
}

NEVER_INLINE int RegExp::matchInStateBehindLimit(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned startOffset, std::span<int> ovector)
{
    JSC_REMOVABLE_DEFINITION(RegExp, static_cast<int (RegExp::*)(JSGlobalObject*, VM&, StringView, unsigned, std::span<int>)>(&RegExp::matchInStateBehindLimit));
#if ENABLE(AOT)
    if (m_state == ImageCodeBehindLimit)
        return matchInStateBehindLimitOfImageCode(nullOrGlobalObject, vm, s, startOffset, ovector.data());
#endif
    ASSERT(m_state == JITCodeBehindLimit);
    if (m_regExpJITCode->startsInInterpreter(s.length())) {
        if (!Yarr::canFinishSearchBehindReadLimit(*m_regExpBytecode))
            return matchBehindReadLimit(nullOrGlobalObject, vm, s, startOffset, ovector.data());
        if (auto start = interpretInStateBehindLimit(nullOrGlobalObject, vm, s, startOffset, ovector.data()))
            return *start;
    }
    setIsBehindLimit(false);
    return matchInlineOnce<Yarr::MatchFrom::VMThread>(nullOrGlobalObject, vm, s, startOffset, ovector);
}

NEVER_INLINE MatchResult RegExp::matchInStateBehindLimit(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned startOffset)
{
    JSC_REMOVABLE_DEFINITION(RegExp, static_cast<MatchResult (RegExp::*)(JSGlobalObject*, VM&, StringView, unsigned)>(&RegExp::matchInStateBehindLimit));
#if ENABLE(AOT)
    if (m_state == ImageCodeBehindLimit) {
        Vector<int, 32> offsetVector;
        offsetVector.grow(offsetVectorSize());
        int result = matchInStateBehindLimitOfImageCode(nullOrGlobalObject, vm, s, startOffset, offsetVector.mutableSpan().data());
        return result >= 0 ? MatchResult(result, offsetVector[1]) : MatchResult::failed();
    }
#endif
    ASSERT(m_state == JITCodeBehindLimit);
    if (m_regExpJITCode->startsInInterpreter(s.length())) {
        if (!Yarr::canFinishSearchBehindReadLimit(*m_regExpBytecode))
            return matchBehindReadLimit(nullOrGlobalObject, vm, s, startOffset);
        Vector<int, 32> offsetVector;
        offsetVector.grow(offsetVectorSize());
        if (auto start = interpretInStateBehindLimit(nullOrGlobalObject, vm, s, startOffset, offsetVector.mutableSpan().data()))
            return *start >= 0 ? MatchResult(*start, offsetVector[1]) : MatchResult::failed();
    }
    setIsBehindLimit(false);
    return matchInlineOnce<Yarr::MatchFrom::VMThread>(nullOrGlobalObject, vm, s, startOffset);
}

// The turns that compiled code makes before its read limit: see YarrGenerator::planReadLimit().
static uint64_t turnsOfSliceOfCode(unsigned subjectLength)
{
    return Yarr::YarrCodeBlock::leastReadsBeforeHandingOver + 9 * static_cast<uint64_t>(subjectLength);
}

// Where the table of the interpreter answers nothing, this code is several times as fast. It goes on from slice to slice, each as long as its read limit, for as long as each gets on. Where one doesn't,
// the table may help: then this answers nothing, and every attempt in front of startOffset has failed. With mostTurns it does so too where the search can't be expected to end within these.
NEVER_INLINE std::optional<MatchResult> RegExp::matchInSlices(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned& startOffset, int* offsetVector, PaceOfCode& pace, std::optional<uint64_t> mostTurns)
{
    JSC_REMOVABLE_DEFINITION(RegExp, &RegExp::matchInSlices);
    ASSERT(offsetVector ? (s.is8Bit() ? m_regExpJITCode->has8BitCode() : m_regExpJITCode->has16BitCode()) : (s.is8Bit() ? m_regExpJITCode->has8BitCodeMatchOnly() : m_regExpJITCode->has16BitCodeMatchOnly()));
    const uint64_t turnsOfSlice = turnsOfSliceOfCode(s.length());
    unsigned leastPlacesOfSlice = s.length() / 1024 + 1;
    // The table has been slower than code of this pace, so half of it will do.
    if (!mostTurns && pace.places)
        leastPlacesOfSlice = std::min<uint64_t>(leastPlacesOfSlice, turnsOfSlice * pace.places / pace.turns / 2);
    uint64_t turnsTaken = turnsOfSlice; // By the search that has come to the limit.
    auto canEndInTime = [&] {
        if (!mostTurns)
            return true;
        if (turnsTaken > *mostTurns)
            return false;
        // Before its pace is known, it needs one slice more.
        return pace.places ? pace.turns * (s.length() - startOffset) <= (*mostTurns - turnsTaken) * pace.places : turnsTaken + turnsOfSlice <= *mostTurns;
    };
    if (!canEndInTime())
        return std::nullopt;
    for (;;) {
        if (terminateIfRequested(nullOrGlobalObject, vm))
            return MatchResult::failed();
        MatchResult result;
        {
            // The caller may have said so already, and goes on executing it.
            SetForScope executing(vm.m_executingRegExp, this);
            Yarr::MatchingContext regExpContext(vm, Yarr::MatchFrom::VMThread);
            if (offsetVector)
                result = s.is8Bit() ? m_regExpJITCode->execute(s.span8(), startOffset, offsetVector, &regExpContext) : m_regExpJITCode->execute(s.span16(), startOffset, offsetVector, &regExpContext);
            else
                result = s.is8Bit() ? m_regExpJITCode->execute(s.span8(), startOffset, &regExpContext) : m_regExpJITCode->execute(s.span16(), startOffset, &regExpContext);
        }
        if (static_cast<int>(result.start) >= static_cast<int>(Yarr::JSRegExpResult::ErrorNoMatch))
            return result;
        // 0 if the code does not know it, as where every match has the same size, or if it has ended for another reason than its limit.
        unsigned startOfLastAttempt = static_cast<unsigned>(result.end);
        if (startOfLastAttempt <= startOffset)
            return std::nullopt;
        unsigned places = startOfLastAttempt - std::exchange(startOffset, startOfLastAttempt);
        pace.turns += turnsOfSlice;
        pace.places += places;
        if (places < leastPlacesOfSlice)
            return std::nullopt;
        turnsTaken += turnsOfSlice;
        if (!canEndInTime())
            return std::nullopt;
    }
}

// The code has just come to its limit. It may be through before the interpreter has made its table.
NEVER_INLINE std::optional<MatchResult> RegExp::matchBeforeTableIsMade(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned& startOffset, int* offsetVector, unsigned startOfLastAttempt, PaceOfCode& pace)
{
    JSC_REMOVABLE_DEFINITION(RegExp, &RegExp::matchBeforeTableIsMade);
    const unsigned firstStart = startOffset;
    const unsigned nextStart = Yarr::nextStartBehindReadLimit(*m_regExpBytecode, s, startOffset, startOfLastAttempt);
    // The interpreter sees that at once too, and so the next searches of this subject begin with it.
    if (nextStart >= s.length())
        return std::nullopt;
    startOffset = nextStart;
    if (startOfLastAttempt > firstStart && startOffset >= startOfLastAttempt)
        pace = { turnsOfSliceOfCode(s.length()), startOfLastAttempt - firstStart };
    return matchInSlices(nullOrGlobalObject, vm, s, startOffset, offsetVector, pace, Yarr::turnsInTimeOfMakingTable(*m_regExpBytecode, s.length()));
}

NEVER_INLINE int RegExp::matchBehindReadLimit(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned startOffset, int* offsetVector, unsigned startOfLastAttempt)
{
    JSC_REMOVABLE_DEFINITION(RegExp, static_cast<int (RegExp::*)(JSGlobalObject*, VM&, StringView, unsigned, int*, unsigned)>(&RegExp::matchBehindReadLimit));
    // Only known where code for the size of these characters and for what is asked has just run. Else the table is not given up for that code.
    PaceOfCode pace;
    const unsigned firstStart = startOffset;
    Yarr::PlacesPassedBefore placesPassed(*m_regExpBytecode, startOffset);
    if (m_state == JITCode) {
        if (auto result = matchBeforeTableIsMade(nullOrGlobalObject, vm, s, startOffset, offsetVector, startOfLastAttempt, pace))
            return static_cast<int>(result->start);
        placesPassed.goOnFrom(startOffset);
    }
    m_regExpJITCode->didMatchBehindReadLimit();
    Yarr::MatchingContextHolder regExpContext(vm, this, Yarr::MatchFrom::VMThread);
    uint64_t work { 0 };
    bool hasUsedUpSteps { false };
    std::optional<unsigned> startForCode;
    auto start = Yarr::interpretBehindReadLimit(m_regExpBytecode.get(), s, startOffset, reinterpret_cast<unsigned*>(offsetVector), work, hasUsedUpSteps, pace.turnsForEachPlace(), startForCode);
    didInterpretBehindReadLimit(s.length(), work);
    if (startForCode) {
        // Every attempt in front of this one has failed.
        startOffset = *startForCode;
        if (auto result = matchInSlices(nullOrGlobalObject, vm, s, startOffset, offsetVector, pace)) {
            setIsBehindLimit(false);
            m_regExpJITCode->clearWorkForInterpreter();
            return static_cast<int>(result->start);
        }
        placesPassed.goOnFrom(startOffset);
        start = Yarr::interpretBehindReadLimit(m_regExpBytecode.get(), s, startOffset, reinterpret_cast<unsigned*>(offsetVector), work, hasUsedUpSteps);
    }
    if (start == Yarr::offsetInterrupted) [[unlikely]]
        return interpretInterruptedSearch(nullOrGlobalObject, vm, s, startOffset, offsetVector);
    if (start) {
        setIsBehindLimit(true);
        return static_cast<int>(*start);
    }
    bool canInterpreterFinish = Yarr::canFinishSearchBehindReadLimit(*m_regExpBytecode);
    setIsBehindLimit(!canInterpreterFinish);
    if (canInterpreterFinish)
        m_regExpJITCode->clearWorkForInterpreter();
    else {
        m_regExpJITCode->leavesSearchesToCodeWithoutReadLimit(s.length());
        // That code has a limit too, and makes the next searches of this subject from their start. This one has their answer if it begins there as well.
        startOffset = firstStart;
        placesPassed.goOnFrom(startOffset);
    }

    // Without its table the interpreter would only be slower.
    if (auto* code = codeWithoutReadLimit(vm, s, Yarr::ExecutionMode::IncludeSubpatterns)) {
        MatchResult result = s.is8Bit() ? code->execute(s.span8(), startOffset, offsetVector, &regExpContext) : code->execute(s.span16(), startOffset, offsetVector, &regExpContext);
        int start = static_cast<int>(result.start);
        if (start == static_cast<int>(Yarr::JSRegExpResult::ErrorHitLimit))
            return matchBehindMatchLimit(nullOrGlobalObject, vm, s, startOffset, offsetVector);
        if (start >= static_cast<int>(Yarr::JSRegExpResult::ErrorNoMatch))
            return start;
    }
    auto search = hasUsedUpSteps ? Yarr::interpretBehindSearchWithTable : Yarr::interpret;
    int result = static_cast<int>(search(m_regExpBytecode.get(), s, startOffset, reinterpret_cast<unsigned*>(offsetVector)));
    return result == static_cast<int>(Yarr::JSRegExpResult::Interrupted) ? interpretInterruptedSearch(nullOrGlobalObject, vm, s, startOffset, offsetVector) : result;
}

NEVER_INLINE MatchResult RegExp::matchBehindReadLimit(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned startOffset, unsigned startOfLastAttempt)
{
    JSC_REMOVABLE_DEFINITION(RegExp, static_cast<MatchResult (RegExp::*)(JSGlobalObject*, VM&, StringView, unsigned, unsigned)>(&RegExp::matchBehindReadLimit));
    // Only known where code for the size of these characters and for what is asked has just run. Else the table is not given up for that code.
    PaceOfCode pace;
    const unsigned firstStart = startOffset;
    Yarr::PlacesPassedBefore placesPassed(*m_regExpBytecode, startOffset);
    if (m_state == JITCode) {
        if (auto result = matchBeforeTableIsMade(nullOrGlobalObject, vm, s, startOffset, nullptr, startOfLastAttempt, pace))
            return *result;
        placesPassed.goOnFrom(startOffset);
    }
    m_regExpJITCode->didMatchBehindReadLimit();
    Vector<int, 32> offsetVector;
    offsetVector.grow(offsetVectorSize());
    unsigned* offsets = reinterpret_cast<unsigned*>(offsetVector.mutableSpan().data());
    auto resultFrom = [&](unsigned start) {
        return start == Yarr::offsetNoMatch ? MatchResult::failed() : MatchResult(start, offsetVector[1]);
    };
    Yarr::MatchingContextHolder regExpContext(vm, this, Yarr::MatchFrom::VMThread);
    uint64_t work { 0 };
    bool hasUsedUpSteps { false };
    std::optional<unsigned> startForCode;
    auto start = Yarr::interpretBehindReadLimit(m_regExpBytecode.get(), s, startOffset, offsets, work, hasUsedUpSteps, pace.turnsForEachPlace(), startForCode);
    didInterpretBehindReadLimit(s.length(), work);
    if (startForCode) {
        // Every attempt in front of this one has failed.
        startOffset = *startForCode;
        if (auto result = matchInSlices(nullOrGlobalObject, vm, s, startOffset, nullptr, pace)) {
            setIsBehindLimit(false);
            m_regExpJITCode->clearWorkForInterpreter();
            return *result;
        }
        placesPassed.goOnFrom(startOffset);
        start = Yarr::interpretBehindReadLimit(m_regExpBytecode.get(), s, startOffset, offsets, work, hasUsedUpSteps);
    }
    if (start == Yarr::offsetInterrupted) [[unlikely]]
        return resultFrom(static_cast<unsigned>(interpretInterruptedSearch(nullOrGlobalObject, vm, s, startOffset, offsetVector.mutableSpan().data())));
    if (start) {
        setIsBehindLimit(true);
        return resultFrom(*start);
    }
    bool canInterpreterFinish = Yarr::canFinishSearchBehindReadLimit(*m_regExpBytecode);
    setIsBehindLimit(!canInterpreterFinish);
    if (canInterpreterFinish)
        m_regExpJITCode->clearWorkForInterpreter();
    else {
        m_regExpJITCode->leavesSearchesToCodeWithoutReadLimit(s.length());
        // That code has a limit too, and makes the next searches of this subject from their start. This one has their answer if it begins there as well.
        startOffset = firstStart;
        placesPassed.goOnFrom(startOffset);
    }

    // Code that records the subpatterns needs more stack, and may run out of it where this doesn't.
    if (auto* code = codeWithoutReadLimit(vm, s, Yarr::ExecutionMode::MatchOnly)) {
        MatchResult result = s.is8Bit() ? code->execute(s.span8(), startOffset, &regExpContext) : code->execute(s.span16(), startOffset, &regExpContext);
        if (result.start == static_cast<size_t>(Yarr::JSRegExpResult::ErrorHitLimit))
            return matchBehindMatchLimit(nullOrGlobalObject, vm, s, startOffset);
        if (static_cast<int64_t>(result.start) >= static_cast<int64_t>(Yarr::JSRegExpResult::ErrorNoMatch))
            return result;
    }
    auto search = hasUsedUpSteps ? Yarr::interpretBehindSearchWithTable : Yarr::interpret;
    unsigned result = search(m_regExpBytecode.get(), s, startOffset, offsets);
    if (result == Yarr::offsetInterrupted) [[unlikely]]
        result = static_cast<unsigned>(interpretInterruptedSearch(nullOrGlobalObject, vm, s, startOffset, offsetVector.mutableSpan().data()));
    return resultFrom(result);
}

bool RegExp::compileWithJIT(VM* vm, Yarr::YarrPattern& pattern, Yarr::CharSize charSize, std::optional<StringView> sampleString, Yarr::ExecutionMode mode)
{
#if ENABLE(JIT)
    auto& jitCode = ensureRegExpJITCode();
    RegExpState stateWithCode = JITCode;
#if ENABLE(AOT)
    if (Options::useRegExpImageMode()) [[unlikely]] {
        callRemovable<RemovableFeature::ImageCompiler, RemovedFeatureStub::Abort, &AOT::jitCompileThroughImage>(StringView(m_patternString), m_flags, jitCode);
        stateWithCode = ImageCode;
    } else
#endif
        callRemovable<RemovableFeature::JIT, RemovedFeatureStub::Abort, &Yarr::jitCompile>(pattern, StringView(m_patternString), charSize, sampleString, vm, jitCode, mode);
    if (jitCode.failureReason())
        return false;
    m_state = stateWithCode;
    m_minimumSize = pattern.m_body->m_minimumSize;
    return true;
#else
    UNUSED_PARAM(vm);
    UNUSED_PARAM(pattern);
    UNUSED_PARAM(charSize);
    UNUSED_PARAM(sampleString);
    UNUSED_PARAM(mode);
    return false;
#endif
}
#endif

void RegExp::compile(VM* vm, Yarr::CharSize charSize, std::optional<StringView> sampleString)
{
    JSC_REMOVABLE_DEFINITION(RegExp, &RegExp::compile);
    Locker locker { cellLock() };

#if ENABLE(AOT)
    if (takeCodeFromImage(*vm))
        return;
#endif
    countParsedPattern(*vm);
    Yarr::YarrPattern pattern(m_patternString, m_flags, m_constructionErrorCode, Yarr::ExecutionMode::IncludeSubpatterns, patternAnalysisFor(*vm));
    if (hasError(m_constructionErrorCode)) {
        m_state = ParseError;
        return;
    }
    RELEASE_ASSERT(m_numSubpatterns == pattern.m_numSubpatterns); // came from the bytecode cache or Yarr::checkSyntax, not from a YarrPattern
    updateMetadataFromPattern(pattern);

    if (!hasCode()) {
        ASSERT(m_state == NotCompiled);
        if (!m_isComingFromLiteral)
            vm->regExpCache()->addToStrongCache(this);
        m_state = ByteCode;
    }

#if ENABLE(YARR_JIT)
#if ENABLE(AOT)
    crashIfLiteralIsInterpreted();
#endif
    if (!pattern.containsUnsignedLengthPattern() && Options::useRegExpJIT()
#if !ENABLE(YARR_JIT_BACKREFERENCES)
        && !pattern.m_containsBackreferences
#endif
        && (!pattern.m_containsLookbehinds || Options::useRegExpLookbehindJIT())
        ) {
        if (compileWithJIT(vm, pattern, charSize, sampleString, Yarr::ExecutionMode::IncludeSubpatterns))
            return;
    }
#else
    UNUSED_PARAM(charSize);
    UNUSED_PARAM(sampleString);
#endif

    dataLogLnIf(Options::dumpCompiledRegExpPatterns(), "Can't JIT this regular expression: \"/", m_patternString, "/\"");

    m_state = ByteCode;
    // It depends on the pattern and its flags alone. Compiled code may have left a search to the interpreter before.
    if (m_regExpBytecode) {
        m_minimumSize = pattern.m_body->m_minimumSize;
        return;
    }
#if ENABLE(AOT)
    countBytecodeCompilation(*vm, BytecodeIsFor::Interpreter);
#endif
    if (pattern.m_analysis == Yarr::PatternAnalysis::Performed)
        m_regExpBytecode = byteCodeCompilePattern(vm, pattern, m_patternString, m_constructionErrorCode);
    else
        m_regExpBytecode = byteCodeCompileAnalyzedPattern(vm, m_patternString, m_flags, m_constructionErrorCode);
    if (!m_regExpBytecode) {
        m_state = ParseError;
        return;
    }
    m_minimumSize = pattern.m_body->m_minimumSize;
}

const WTF::BitSet<256>* RegExp::firstCharacterBitmap(FirstCharacterFilterPosition position)
{
    ASSERT_UNUSED(position, position == FirstCharacterFilterPosition::AtStart ? !globalOrSticky() : sticky());
    const auto& result = m_firstCharacterBitmap.ensure([&] {
        auto bitmap = Yarr::computeFirstCharacterBitmap(m_patternString, m_flags);
        if (!bitmap || bitmap->isFull()) {
            WTF::BitSet<256> full;
            full.setAll();
            return makeUnique<WTF::BitSet<256>>(WTF::move(full));
        }
        return makeUnique<WTF::BitSet<256>>(*bitmap);
    });

    if (result.isFull())
        return nullptr;
    return &result;
}

int RegExp::match(JSGlobalObject* globalObject, StringView s, unsigned startOffset, std::span<int> ovector)
{
    return matchInline(globalObject, globalObject->vm(), s, startOffset, ovector);
}

bool RegExp::terminateIfRequested(JSGlobalObject* nullOrGlobalObject, VM& vm)
{
    if (!nullOrGlobalObject || !vm.entryScope || !Yarr::shouldStopSearch(&vm))
        return false;
    // This looks for the exception itself, and may be called again before the caller has looked.
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
    // That may search with this RegExp again. Such a search has passed no places yet.
    const Yarr::FlatProgram* program = m_regExpBytecode ? m_regExpBytecode->m_flatProgram.get() : nullptr;
    unsigned placesPassed = program ? std::exchange(program->placesPassedBefore, 0) : 0;
    unsigned placesPassedByCaller = m_regExpJITCode ? m_regExpJITCode->placesPassedByCaller() : 0;
    if (placesPassedByCaller)
        m_regExpJITCode->setPlacesPassedByCaller(0);
    vm.traps().handleTraps(VMTraps::NeedTermination | VMTraps::NeedWatchdogCheck);
    if (program)
        program->placesPassedBefore = placesPassed;
    if (placesPassedByCaller)
        m_regExpJITCode->setPlacesPassedByCaller(placesPassedByCaller);
    RETURN_IF_EXCEPTION(scope, true);
    return false;
}

NEVER_INLINE int RegExp::interpretInterruptedSearch(JSGlobalObject* nullOrGlobalObject, VM& vm, StringView s, unsigned startOffset, int* offsetVector)
{
    JSC_REMOVABLE_DEFINITION(RegExp, &RegExp::interpretInterruptedSearch);
    int result;
    unsigned timesLeftOut = 0;
    do {
        if (terminateIfRequested(nullOrGlobalObject, vm))
            return -1;
        // A termination that is deferred stays requested, and must not stop the search again and again.
        // A time limit may be checked again and again and let the program go on. The search begins anew each time, so each time it gets twice as far before it looks again.
        *m_regExpBytecode->m_interruptionCheck = { Yarr::shouldStopSearch(&vm) ? nullptr : &vm, timesLeftOut };
        timesLeftOut = timesLeftOut ? std::min(timesLeftOut * 2, 1u << 30) : 1;
        {
            Yarr::MatchingContextHolder regExpContext(vm, this, Yarr::MatchFrom::VMThread);
            result = static_cast<int>(Yarr::interpret(m_regExpBytecode.get(), s, startOffset, reinterpret_cast<unsigned*>(offsetVector)));
        }
        *m_regExpBytecode->m_interruptionCheck = { &vm, 0 };
    } while (result == static_cast<int>(Yarr::JSRegExpResult::Interrupted));
    return result;
}

bool RegExp::matchConcurrently(
    VM& vm, StringView s, unsigned startOffset, int& position, std::span<int> ovector)
{
    Locker locker { cellLock() };

    if (m_state == JITCodeBehindLimit)
        return false;
#if ENABLE(AOT)
    if (isFromImage())
        return false;
#endif
    if (!hasCodeFor(s.is8Bit() ? Yarr::CharSize::Char8 : Yarr::CharSize::Char16))
        return false;
    if (m_state == ByteCode && m_regExpBytecode && m_regExpBytecode->m_flatProgram)
        return false;

    position = matchInline<Yarr::MatchFrom::CompilerThread>(nullptr, vm, s, startOffset, ovector);
    if (position == static_cast<int>(Yarr::JSRegExpResult::JITCodeFailure))
        return false;
    if (m_state == ParseError)
        return false;
    return true;
}

void RegExp::compileMatchOnly(VM* vm, Yarr::CharSize charSize, std::optional<StringView> sampleString)
{
    JSC_REMOVABLE_DEFINITION(RegExp, &RegExp::compileMatchOnly);
    Locker locker { cellLock() };

#if ENABLE(AOT)
    if (takeCodeFromImage(*vm))
        return;
#endif
    bool willUseInterpreter = vm->hasCompiledCode() && !Options::useRegExpJIT();
    countParsedPattern(*vm);
    Yarr::YarrPattern pattern(m_patternString, m_flags, m_constructionErrorCode, willUseInterpreter ? Yarr::ExecutionMode::IncludeSubpatterns : Yarr::ExecutionMode::MatchOnly, patternAnalysisFor(*vm));
    if (hasError(m_constructionErrorCode)) {
        m_state = ParseError;
        return;
    }
    RELEASE_ASSERT(m_numSubpatterns == pattern.m_numSubpatterns); // came from the bytecode cache or Yarr::checkSyntax, not from a YarrPattern
    updateMetadataFromPattern(pattern);

    if (!hasCode()) {
        ASSERT(m_state == NotCompiled);
        if (!m_isComingFromLiteral)
            vm->regExpCache()->addToStrongCache(this);
        m_state = ByteCode;
    }

#if ENABLE(YARR_JIT)
#if ENABLE(AOT)
    crashIfLiteralIsInterpreted();
#endif
    if (!pattern.containsUnsignedLengthPattern() && Options::useRegExpJIT()
#if !ENABLE(YARR_JIT_BACKREFERENCES)
        && !pattern.m_containsBackreferences
#endif
        && (!pattern.m_containsLookbehinds || Options::useRegExpLookbehindJIT())
        ) {
        if (compileWithJIT(vm, pattern, charSize, sampleString, Yarr::ExecutionMode::MatchOnly))
            return;
    }
#else
    UNUSED_PARAM(charSize);
    UNUSED_PARAM(sampleString);
#endif

    dataLogLnIf(Options::dumpCompiledRegExpPatterns(), "Can't JIT this regular expression: \"/", m_patternString, "/\"");

    m_state = ByteCode;
    // It depends on the pattern and its flags alone. Compiled code may have left a search to the interpreter before.
    if (m_regExpBytecode) {
        m_minimumSize = pattern.m_body->m_minimumSize;
        return;
    }
    // m_regExpBytecode is shared with capture-observing operations (exec/match) and the Yarr
    // interpreter has no StringList fast path, so compile it from a capture-complete pattern rather
    // than the match-only one above, whose capturing fixed-string alternations may have been
    // flattened (dropping their subpatterns) for the JIT.
    if (willUseInterpreter) {
#if ENABLE(AOT)
        countBytecodeCompilation(*vm, BytecodeIsFor::Interpreter);
#endif
        m_regExpBytecode = byteCodeCompilePattern(vm, pattern, m_patternString, m_constructionErrorCode);
        if (!m_regExpBytecode) {
            m_state = ParseError;
            return;
        }
        m_minimumSize = pattern.m_body->m_minimumSize;
        return;
    }
    countParsedPattern(*vm);
    Yarr::YarrPattern bytecodePattern(m_patternString, m_flags, m_constructionErrorCode, Yarr::ExecutionMode::IncludeSubpatterns, Yarr::PatternAnalysis::Performed);
    if (hasError(m_constructionErrorCode)) {
        m_state = ParseError;
        return;
    }
#if ENABLE(AOT)
    countBytecodeCompilation(*vm, BytecodeIsFor::Interpreter);
#endif
    m_regExpBytecode = byteCodeCompilePattern(vm, bytecodePattern, m_patternString, m_constructionErrorCode);
    if (!m_regExpBytecode) {
        m_state = ParseError;
        return;
    }
    m_minimumSize = bytecodePattern.m_body->m_minimumSize;
}

MatchResult RegExp::match(JSGlobalObject* globalObject, StringView s, unsigned startOffset)
{
    return matchInline(globalObject, globalObject->vm(), s, startOffset);
}

bool RegExp::matchConcurrently(VM& vm, StringView s, unsigned startOffset, MatchResult& result)
{
    Locker locker { cellLock() };

    if (m_state == JITCodeBehindLimit)
        return false;
#if ENABLE(AOT)
    if (isFromImage())
        return false;
#endif
    if (!hasMatchOnlyCodeFor(s.is8Bit() ? Yarr::CharSize::Char8 : Yarr::CharSize::Char16))
        return false;
    if (m_state == ByteCode && m_regExpBytecode && m_regExpBytecode->m_flatProgram)
        return false;

    result = matchInline<Yarr::MatchFrom::CompilerThread>(nullptr, vm, s, startOffset);
    if (result.start == static_cast<size_t>(Yarr::JSRegExpResult::JITCodeFailure))
        return false;
    return true;
}

bool RegExp::wasUsedInCurrentFullCollectionCycle(VM& vm) const
{
    return m_lastUseEpoch == currentUseEpoch(vm);
}

NEVER_INLINE void RegExp::deleteCode()
{
    JSC_REMOVABLE_DEFINITION(RegExp, &RegExp::deleteCode);
    Locker locker { cellLock() };
    
    if (!hasCode())
        return;
    m_state = NotCompiled;
    m_minimumSize = 0;
    // m_atom and m_specificPattern stay: they describe the pattern (every compile sets them to the same values), the fast paths that
    // use them never run the code, and RegExpCachedResult needs the atom of a one-character match it has yet to reify.
#if ENABLE(YARR_JIT)
    if (m_regExpJITCode)
        m_regExpJITCode->clear(locker);
#endif
    m_regExpBytecode = nullptr;
}

#if ENABLE(YARR_JIT)
Yarr::YarrCodeBlock& RegExp::ensureRegExpJITCode()
{
    if (!m_regExpJITCode) {
        auto result = makeUnique<Yarr::YarrCodeBlock>(this);
        WTF::storeStoreFence();
        m_regExpJITCode = WTF::move(result);
    }
    return *m_regExpJITCode.get();
}
#endif

#if ENABLE(YARR_JIT_DEBUG)
void RegExp::matchCompareWithInterpreter(StringView s, int startOffset, int* offsetVector, int jitResult)
{
    int offsetVectorSize = (m_numSubpatterns + 1) * 2;
    Vector<int> interpreterOvector(offsetVectorSize);
    int* interpreterOffsetVector = interpreterOvector.data();
    int interpreterResult = 0;
    int differences = 0;

    // Initialize interpreterOffsetVector with the return value (index 0) and the 
    // first subpattern start indices (even index values) set to -1.
    // No need to init the subpattern end indices.
    for (unsigned j = 0, i = 0; i < m_numSubpatterns + 1; j += 2, i++)
        interpreterOffsetVector[j] = -1;

    interpreterResult = Yarr::interpret(m_regExpBytecode.get(), s, startOffset, reinterpret_cast<unsigned*>(interpreterOffsetVector));

    if (jitResult != interpreterResult)
        differences++;

    for (unsigned j = 2, i = 0; i < m_numSubpatterns; j +=2, i++)
        if ((offsetVector[j] != interpreterOffsetVector[j])
            || ((offsetVector[j] >= 0) && (offsetVector[j+1] != interpreterOffsetVector[j+1])))
            differences++;

    if (differences) {
        dataLog("RegExp Discrepency for ", toSourceString(), "\n    string input ");
        unsigned segmentLen = s.length() - static_cast<unsigned>(startOffset);

        SAFE_DATALOGF((segmentLen < 150) ? "\"%s\"\n" : "\"%148s...\"\n", makeUTF8CString(s) + startOffset);

        if (jitResult != interpreterResult) {
            dataLogF("    JIT result = %d, interpreted result = %d\n", jitResult, interpreterResult);
            differences--;
        } else {
            dataLogF("    Correct result = %d\n", jitResult);
        }

        if (differences) {
            for (unsigned j = 2, i = 0; i < m_numSubpatterns; j +=2, i++) {
                if (offsetVector[j] != interpreterOffsetVector[j])
                    dataLogF("    JIT offset[%d] = %d, interpreted offset[%d] = %d\n", j, offsetVector[j], j, interpreterOffsetVector[j]);
                if ((offsetVector[j] >= 0) && (offsetVector[j+1] != interpreterOffsetVector[j+1]))
                    dataLogF("    JIT offset[%d] = %d, interpreted offset[%d] = %d\n", j+1, offsetVector[j+1], j+1, interpreterOffsetVector[j+1]);
            }
        }
    }
}
#endif

#if ENABLE(REGEXP_TRACING)
void RegExp::printTraceHeader()
{
    dataLogF("\nRegExp Tracing\n");
    dataLogF("Regular Expression");
    for (unsigned i = 0; i < SameLineFormatedRegExpnWidth - 16; ++i)
        dataLogF(" ");
    dataLogF("    8 Bit       16 Bit     match()    Matches    Average\n");
    dataLogF(" <Match only / Match>");
    for (unsigned i = 0; i < RegExp::SameLineFormatedRegExpnWidth - 21; ++i)
        dataLogF(" ");
    dataLogF("    JIT Addr     JIT Addr     calls      found   String len\n");
    for (unsigned i = 0; i < RegExp::SameLineFormatedRegExpnWidth; ++i)
        dataLogF("-");

    dataLogF("+------------+------------+----------+----------+-----------\n");
}

void RegExp::printTraceData()
{
    UTF8CString formattedRegExp = ""_s;
    char rawPatternBuffer[SameLineFormatedRegExpnWidth + 1];
    String rawPattern;

    auto patternCStr = makeUTF8CString(pattern()); // Hold a reference so it doesn't get destroyed.
    auto patternStr = patternCStr.legacyCStringPointer();
    auto patternLength = pattern().length();

    auto appendRawPatternBuffer = [&] (size_t& index) {
        if (!index)
            return;

        rawPatternBuffer[index] = '\0';

        rawPattern = makeString(rawPattern, rawPatternBuffer);

        index = 0;
    };

    // Escape literal TAB characters.
    size_t dstIdx = 0;
    for (size_t srcIdx = 0; srcIdx < patternLength; ++srcIdx) {
        auto c = patternStr[srcIdx];
        if (c == '\t') {
            rawPatternBuffer[dstIdx++] = '\\';
            if (dstIdx >= SameLineFormatedRegExpnWidth)
                appendRawPatternBuffer(dstIdx);
            c = 't';
        }

        rawPatternBuffer[dstIdx++] = c;
        if (dstIdx >= SameLineFormatedRegExpnWidth)
            appendRawPatternBuffer(dstIdx);
    }

    appendRawPatternBuffer(dstIdx);

    if (rawPattern.length() + Yarr::flagsString(flags()).span().size() + 2 <= SameLineFormatedRegExpnWidth)
        formattedRegExp = makeUTF8CString(makeString('/', rawPattern, '/', Yarr::flagsString(flags()).span()));
    else
        SAFE_DATALOGF("/%s/%s\n", makeUTF8CString(rawPattern), Yarr::flagsString(flags()));

    constexpr int addrWidth = 12;
#if ENABLE(YARR_JIT)
    constexpr char hexDigits[] = "0123456789abcdef";
    constexpr char fallback[] = "fallback  ";
    constexpr char dashes[] = "----    ";

    String jit8BitMatchOnlyAddr;
    String jit16BitMatchOnlyAddr;
    String jit8BitMatchAddr;
    String jit16BitMatchAddr;

    auto formatAddress = [&] (void* addr) {
        constexpr int jitAddrSignificantWidth = addrWidth - 2;
        uintptr_t addrAsUint = reinterpret_cast<uintptr_t>(addr);

        String formatResult;
        for (int digit = jitAddrSignificantWidth; digit; --digit) {
            auto nibble = (addrAsUint >> ((digit - 1) * 4)) & 0xf;
            if (!formatResult.length()) {
                if (!nibble && digit > 8)
                    continue;

                formatResult = makeString("0x");
            }
            formatResult = makeString(formatResult, hexDigits[nibble]);
        }

        return formatResult;
    };

    switch (m_state) {
    case ParseError:
    case NotCompiled:
#if ENABLE(AOT)
    case ImageCode:
    case ImageCodeBehindLimit:
    case ImageAtom:
#endif
        break;
    case ByteCode:
        jit8BitMatchOnlyAddr = makeString(fallback);
        jit16BitMatchOnlyAddr = makeString(dashes);
        jit8BitMatchAddr = makeString(fallback);
        jit16BitMatchAddr = makeString(dashes);
        break;
    case JITCode:
    case JITCodeBehindLimit: {
        Yarr::YarrCodeBlock& codeBlock = *m_regExpJITCode.get();
        jit8BitMatchOnlyAddr = formatAddress(codeBlock.get8BitMatchOnlyAddr());
        jit16BitMatchOnlyAddr = formatAddress(codeBlock.get16BitMatchOnlyAddr());
        jit8BitMatchAddr = formatAddress(codeBlock.get8BitMatchAddr());
        jit16BitMatchAddr = formatAddress(codeBlock.get16BitMatchAddr());
        break;
    }
    }
#else
    constexpr char jitOff[] = "JIT Off";
    String jit8BitMatchOnlyAddr = makeString(jitOff);
    String jit16BitMatchOnlyAddr;
    String jit8BitMatchAddr = makeString(jitOff);
    String jit16BitMatchAddr;
#endif
    unsigned averageMatchOnlyStringLen = (unsigned)(m_rtMatchOnlyTotalSubjectStringLen / m_rtMatchOnlyCallCount);
    unsigned averageMatchStringLen = (unsigned)(m_rtMatchTotalSubjectStringLen / m_rtMatchCallCount);

    SAFE_DATALOGF("%-*.*s %*.*s %*.*s %10d %10d %10u\n", SameLineFormatedRegExpnWidth, SameLineFormatedRegExpnWidth, formattedRegExp, addrWidth, addrWidth, makeUTF8CString(jit8BitMatchOnlyAddr), addrWidth, addrWidth, makeUTF8CString(jit16BitMatchOnlyAddr), m_rtMatchOnlyCallCount, m_rtMatchOnlyFoundCount, averageMatchOnlyStringLen);
    for (unsigned i = 0; i < SameLineFormatedRegExpnWidth; ++i)
        dataLog(" ");
    SAFE_DATALOGF(" %*.*s %*.*s %10d %10d %10u\n", addrWidth, addrWidth, makeUTF8CString(jit8BitMatchAddr), addrWidth, addrWidth, makeUTF8CString(jit16BitMatchAddr), m_rtMatchCallCount, m_rtMatchFoundCount, averageMatchStringLen);
}
#endif

void RegExp::dumpToStream(const JSCell* cell, PrintStream& out)
{
    // This function can be called concurrently. So we must not ref m_pattern.
    auto* regExp = uncheckedDowncast<RegExp>(cell);
    out.print(toUTF8CString("/", regExp->pattern().impl(), "/", StringView { Yarr::flagsString(regExp->flags()).span() }));
}

template <typename CharacterType>
static inline void appendLineTerminatorEscape(StringBuilder&, CharacterType);

template <>
inline void appendLineTerminatorEscape<Latin1Character>(StringBuilder& builder, Latin1Character lineTerminator)
{
    if (lineTerminator == '\n')
        builder.append('n');
    else
        builder.append('r');
}

template <>
inline void appendLineTerminatorEscape<char16_t>(StringBuilder& builder, char16_t lineTerminator)
{
    if (lineTerminator == '\n')
        builder.append('n');
    else if (lineTerminator == '\r')
        builder.append('r');
    else if (lineTerminator == 0x2028)
        builder.append("u2028"_s);
    else
        builder.append("u2029"_s);
}

template <typename CharacterType>
static inline String escapePattern(const String& pattern, std::span<const CharacterType> characters)
{
    bool previousCharacterWasBackslash = false;
    bool inBrackets = false;
    bool shouldEscape = false;

    // 15.10.6.4 specifies that RegExp.prototype.toString must return '/' + source + '/',
    // and also states that the result must be a valid RegularExpressionLiteral. '//' is
    // not a valid RegularExpressionLiteral (since it is a single line comment), and hence
    // source cannot ever validly be "". If the source is empty, return a different Pattern
    // that would match the same thing.
    if (characters.empty())
        return "(?:)"_s;

    auto contains = [&](CharacterType character) {
        return WTF::find(characters, character) != notFound;
    };
    bool hasCharacterToEscape = contains('/') || contains('\n') || contains('\r');
    if constexpr (sizeof(CharacterType) > 1)
        hasCharacterToEscape = hasCharacterToEscape || contains(0x2028) || contains(0x2029);
    if (!hasCharacterToEscape)
        return pattern;

    // early return for strings that don't contain a forwards slash and LineTerminator
    for (auto ch : characters) {
        if (!previousCharacterWasBackslash) {
            if (inBrackets) {
                if (ch == ']')
                    inBrackets = false;
            } else {
                if (ch == '/') {
                    shouldEscape = true;
                    break;
                }
                if (ch == '[')
                    inBrackets = true;
            }
        }

        if (isLineTerminator<CharacterType>(ch)) {
            shouldEscape = true;
            break;
        }

        if (previousCharacterWasBackslash)
            previousCharacterWasBackslash = false;
        else
            previousCharacterWasBackslash = ch == '\\';
    }

    if (!shouldEscape)
        return pattern;

    previousCharacterWasBackslash = false;
    inBrackets = false;
    StringBuilder result;
    for (auto ch : characters) {
        if (!previousCharacterWasBackslash) {
            if (inBrackets) {
                if (ch == ']')
                    inBrackets = false;
            } else {
                if (ch == '/')
                    result.append('\\');
                else if (ch == '[')
                    inBrackets = true;
            }
        }

        // escape LineTerminator
        if (isLineTerminator<CharacterType>(ch)) {
            if (!previousCharacterWasBackslash)
                result.append('\\');

            appendLineTerminatorEscape<CharacterType>(result, ch);
        } else
            result.append(ch);

        if (previousCharacterWasBackslash)
            previousCharacterWasBackslash = false;
        else
            previousCharacterWasBackslash = ch == '\\';
    }

    return WTF::move(result).toString();
}

String RegExp::escapedPattern(const String& pattern)
{
    return pattern.is8Bit() ? escapePattern(pattern, pattern.span8()) : escapePattern(pattern, pattern.span16());
}

String RegExp::escapedPattern() const
{
    if (m_sourceIsKnownToBePattern)
        return m_patternString;
#if ENABLE(AOT)
    if (m_imageRecordNumber && imageRecord()->sourceIsPattern)
        return m_patternString;
#endif
    String source = escapedPattern(m_patternString);
    if (source.impl() == m_patternString.impl())
        m_sourceIsKnownToBePattern = true;
    return source;
}

String RegExp::toSourceString() const
{
    return makeString('/', escapedPattern(), '/', Yarr::flagsString(flags()).span());
}

} // namespace JSC
