#include "config.h"
#include "YarrBacktrackingBudget.h"

#include "AOTRemovableFeature.h"
#include "CCallHelpers.h"
#include "HeapCellInlines.h"
#include "Options.h"
#include "RegExpCache.h"
#include "YarrJITRegisters.h"
#include "YarrLinearFallback.h"
#include "YarrMatchingContextHolder.h"
#include "YarrPattern.h"

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC { namespace Yarr {

#if ENABLE(YARR_JIT)

Arrivals::Arrivals(double atOnePlace, unsigned maxCount)
    : m_atOnePlace(atOnePlace)
    , m_maxCount(maxCount)
{
    m_last.setAll();
    m_beforeLast.setAll();
}

ALWAYS_INLINE double Arrivals::numberOfEnds(unsigned count) const
{
    count = std::min(count, m_maxCount);
    return count == quantifyInfinite ? unbounded : count + 1;
}

ALWAYS_INLINE auto Arrivals::charactersOf(const PatternTerm& term, CharSize charSize) -> Characters
{
    Characters characters;
    if (term.type == PatternTerm::Type::PatternCharacter) {
        characters.set(std::min<char32_t>(term.patternCharacter, 0xff));
        if (term.ignoreCase() && isASCIIAlpha(term.patternCharacter))
            characters.set(term.patternCharacter ^ 0x20);
        return characters;
    }

    const CharacterClass& members = *term.characterClass;
    if (members.m_anyCharacter || !members.hasSingleCharacters()) {
        characters.setAll();
        return characters;
    }
    for (char32_t character : members.m_matches8)
        characters.set(character);
    for (auto [begin, end] : members.m_ranges8) {
        for (; begin <= end; begin = (begin | 63) + 1)
            characters.storage()[begin / 64] |= ~0ULL >> (63 - std::min<unsigned>(end - begin, 63)) << begin % 64;
    }
    if (term.invert())
        characters.invert();
    if (charSize == CharSize::Char16 && (term.invert() || !members.m_matches32.isEmpty() || !members.m_ranges32.isEmpty()))
        characters.set(0xff);
    return characters;
}

void Arrivals::pass(const PatternTerm& term, CharSize charSize, bool isForward)
{
    bool wasInText = std::exchange(m_isInText, false);
    switch (term.type) {
    case PatternTerm::Type::PatternCharacter:
        // A run can read each character of a text either always or never.
        m_isInText = term.quantityType == QuantifierType::FixedCount && !term.ignoreCase();
        if (m_isInText && wasInText) {
            m_last = charactersOf(term, charSize);
            return;
        }
        [[fallthrough]];
    case PatternTerm::Type::CharacterClass: {
        Characters characters = charactersOf(term, charSize);
        auto canRead = [&](Characters others) {
            others.filter(characters);
            return !others.isEmpty();
        };
        if (canRead(m_unread))
            m_inAll = unbounded;
        if (term.quantityType == QuantifierType::FixedCount) {
            m_atOnePlace = std::min(m_atOnePlace, m_inAll);
            m_unread.clearAll();
            if (!characters.subsumes(m_last))
                m_beforeLast = m_last;
            m_last = characters;
            return;
        }
        // Behind a character that it cannot read, a run has only one place to begin at for each that it ends at.
        if (canRead(m_last) && (canRead(m_beforeLast) || !characters.subsumes(m_last)))
            m_atOnePlace = std::min(m_atOnePlace * numberOfEnds(term.quantityMaxCount), m_atOnePlace + m_inAll);
        m_unread.merge(characters);
        m_last.merge(characters);
        m_beforeLast.setAll();
        return;
    }
    case PatternTerm::Type::AssertionBOL:
    case PatternTerm::Type::AssertionEOL:
        if (!term.multiline()) {
            m_inAll = m_atOnePlace;
            m_unread.clearAll();
        }
        if (term.type == PatternTerm::Type::AssertionBOL && isForward) {
            m_last.clearAll();
            if (term.multiline()) {
                m_last.set('\n');
                m_last.set('\r');
                m_last.set(0xff, charSize == CharSize::Char16);
            }
            m_beforeLast = m_last;
        }
        return;
    case PatternTerm::Type::AssertionWordBoundary:
        // As far as a run of word characters is concerned, which can also begin where it ends.
        if (!term.invert() && m_last.isFull()) {
            static constexpr Characters wordCharacters = [] {
                Characters characters;
                for (char character = '0'; character <= 'z'; ++character)
                    characters.set(character, isASCIIAlphanumeric(character) || character == '_');
                return characters;
            }();
            m_atOnePlace *= 2;
            m_last.exclude(wordCharacters);
            m_beforeLast.setAll();
        }
        return;
    default:
        passAnything(quantifyInfinite);
    }
}

void Arrivals::passOnce(const PatternTerm& term, CharSize charSize)
{
    double atOnePlace = m_atOnePlace;
    pass(term, charSize, true);
    m_atOnePlace = atOnePlace;
}

void Arrivals::passAnything(unsigned count)
{
    *this = Arrivals(m_atOnePlace * numberOfEnds(count), m_maxCount);
}

void Arrivals::enterLoop()
{
    *this = Arrivals(std::min(m_atOnePlace * numberOfEnds(quantifyInfinite), m_unread.isEmpty() ? m_atOnePlace + m_inAll : unbounded), m_maxCount);
}

void Arrivals::turnAround()
{
    if (!m_unread.isEmpty())
        m_inAll = unbounded;
    m_last.setAll();
    m_beforeLast.setAll();
}

void Arrivals::add(const Arrivals& other)
{
    m_atOnePlace += other.m_atOnePlace;
    m_inAll += other.m_inAll;
    m_unread.merge(other.m_unread);
    m_last.merge(other.m_last);
    m_beforeLast.merge(other.m_beforeLast);
    m_isInText &= other.m_isInText;
}

static constexpr unsigned stepsPerSlice = 4096;
// The turns between two polls have to fit into their bits.
static constexpr unsigned maxSlices = StepCounter::hasPolledBit / (stepsPerSlice / StepCounter::stepsPerTurn) - 1;

static unsigned slicesOverrun(uint64_t counter)
{
    unsigned stepsForTesting = Options::regExpStepsPerSliceForTesting();
    uint64_t steps = -counter / StepCounter::step;
    return stepsForTesting ? steps / stepsForTesting : steps / stepsPerSlice;
}

int64_t StepCounter::slice()
{
    unsigned stepsForTesting = Options::regExpStepsPerSliceForTesting();
    return static_cast<int64_t>(stepsForTesting ? std::min(stepsForTesting, stepsPerSlice) - 1 : stepsPerSlice) * step;
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationPollLinearFallback, void, (uintptr_t* registers, CharSize charSize, bool handsLongSearchesOver, bool isOfImage))
{
    JSC_REMOVABLE_DEFINITION(RegExp, operationPollLinearFallback);
    using Registers = YarrJITDefaultRegisters;
    auto& context = *std::bit_cast<MatchingContextHolder*>(registers[Registers::matchingContext]);
    StringView subject { std::bit_cast<const void*>(registers[Registers::input]), static_cast<unsigned>(registers[Registers::length]), charSize == CharSize::Char8 };
    uintptr_t& counter = registers[Registers::remainingMatchCount];

    unsigned turns = counter % StepCounter::hasPolledBit;
    if (auto* fallback = LinearFallback::of(context)) {
        unsigned& allTurns = fallback->turnsOfGeneratedCode();
        if (counter & StepCounter::hasPolledBit)
            turns += allTurns;
        allTurns = turns;
    }

    unsigned maxTurns = matchLimit;
    if (handsLongSearchesOver) {
        maxTurns = std::min<uint64_t>(65537 + 9ULL * subject.length(), matchLimit);
        if (turns >= maxTurns) {
            registers[Registers::returnRegister] = static_cast<uintptr_t>(JSRegExpResult::JITCodeFailure);
            return;
        }
    }

    if (turns >= maxTurns)
        LinearFallback::giveUp(context, subject);
    else if (unsigned slices = LinearFallback::poll(context, subject, slicesOverrun(counter))) {
        int64_t slice = StepCounter::slice();
        int64_t untilLastTurn = static_cast<int64_t>(maxTurns - turns - 1) * StepCounter::stepsPerTurn * StepCounter::step;
        counter = std::clamp(untilLastTurn, slice, std::min(slices, maxSlices) * slice) | StepCounter::hasPolledBit;
        return;
    }
    // Only the JIT has code for matches that need no captures, which has another use for the register.
    bool hasOutput = context.needsCaptures() || isOfImage;
    MatchResult answer = LinearFallback::takeAnswer(context, hasOutput ? std::bit_cast<int*>(registers[Registers::output]) : nullptr);
    registers[Registers::returnRegister] = answer.start;
    registers[Registers::returnRegister2] = answer.end;
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationPollLinearFallbackFromInlinedTest, void, (InlinedTest* test))
{
    auto& fallback = test->regExp->vm().regExpCache()->ensureLinearFallback();
    StringView subject { std::span { test->input, static_cast<unsigned>(test->length) } };
    if (unsigned slices = fallback.poll({ *test->regExp, subject, nullptr, 0, false }, !(test->counter & StepCounter::hasPolledBit), slicesOverrun(test->counter))) {
        test->counter = slices * StepCounter::slice() | StepCounter::hasPolledBit;
        return;
    }
    MatchResult answer = fallback.takeAnswer(nullptr);
    test->counter = ~answer.end << 32 | static_cast<uint32_t>(answer.start);
}

void emitPoll(CCallHelpers& jit, NOESCAPE const Function<void()>& callOperation)
{
    RegisterSet saved = RegisterSet::allRegisters();
    saved.exclude(RegisterSet::calleeSaveRegisters().includeWholeRegisterWidth()).exclude(RegisterSet::specialRegisters()).exclude(RegisterSet::macroClobberedGPRs());
    saved.add(YarrJITDefaultRegisters::matchingContext, IgnoreVectors);
    saved.add(YarrJITDefaultRegisters::remainingMatchCount, IgnoreVectors);
    constexpr unsigned sizeOfGPRs = MacroAssembler::numberOfRegisters() * sizeof(uintptr_t);
    auto addressOf = [&](Reg reg) {
        return MacroAssembler::Address(MacroAssembler::stackPointerRegister, reg.isGPR() ? reg.gpr() * sizeof(uintptr_t) : sizeOfGPRs + reg.fpr() * sizeof(v128_t));
    };

    jit.emitFunctionPrologue();
    jit.subPtr(MacroAssembler::TrustedImm32(sizeOfGPRs + MacroAssembler::numberOfFPRegisters() * sizeof(v128_t)), MacroAssembler::stackPointerRegister);
    // The caller may have no frame.
    if (isX86_64())
        jit.andPtr(MacroAssembler::TrustedImm32(-static_cast<int32_t>(stackAlignmentBytes())), MacroAssembler::stackPointerRegister);
    saved.forEach([&](Reg reg) {
        if (reg.isGPR())
            jit.storePtr(reg.gpr(), addressOf(reg));
        else
            jit.storeVector(reg.fpr(), addressOf(reg));
    });
    jit.move(MacroAssembler::stackPointerRegister, GPRInfo::argumentGPR0);
    callOperation();
    saved.forEach([&](Reg reg) {
        if (reg.isGPR())
            jit.loadPtr(addressOf(reg), reg.gpr());
        else
            jit.loadVector(addressOf(reg), reg.fpr());
    });
    jit.emitFunctionEpilogue();
    jit.ret();
}

#endif

} } // namespace JSC::Yarr

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
