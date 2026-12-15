#include "config.h"
#include "YarrLinearPattern.h"

#include "Options.h"
#include <numeric>
#include <wtf/HashMap.h>
#include <wtf/HashSet.h>
#include <wtf/Hasher.h>
#include <wtf/SetForScope.h>
#include <wtf/StackCheck.h>
#include <wtf/TZoneMallocInlines.h>

namespace JSC { namespace Yarr {

WTF_MAKE_TZONE_ALLOCATED_IMPL(LinearPattern);

void LinearSet::normalize()
{
    std::ranges::sort(m_ranges, { }, &CharacterRange::begin);
    size_t size = 0;
    for (auto range : m_ranges) {
        if (size && range.begin <= m_ranges[size - 1].end + 1)
            m_ranges[size - 1].end = std::max(m_ranges[size - 1].end, range.end);
        else
            m_ranges[size++] = range;
    }
    m_ranges.shrink(size);
    m_ranges.shrinkToFit();
}

LinearSet LinearSet::inverted() const
{
    LinearSet result;
    char32_t begin = 0;
    for (auto range : m_ranges) {
        if (begin < range.begin)
            result.add(begin, range.begin - 1);
        begin = range.end + 1;
    }
    if (begin <= UCHAR_MAX_VALUE)
        result.add(begin, UCHAR_MAX_VALUE);
    return result;
}

bool LinearSet::contains(char32_t character) const
{
    auto range = std::ranges::lower_bound(m_ranges, character, { }, &CharacterRange::end);
    return range != m_ranges.end() && range->begin <= character;
}

namespace {

// Splits elements into the fewest blocks such that each subset it is shown is a union of blocks.
class Partition {
public:
    explicit Partition(size_t size)
        : m_blockOfElement(FillWith { }, size, 0U)
        , m_splitOfBlock({ 0U })
    {
    }

    void beginSubset() { m_firstBlockOfSubset = m_splitOfBlock.size(); }

    void addToSubset(unsigned element)
    {
        unsigned block = m_blockOfElement[element];
        if (m_splitOfBlock[block] < m_firstBlockOfSubset) {
            m_splitOfBlock[block] = m_splitOfBlock.size();
            m_splitOfBlock.append(0);
        }
        m_blockOfElement[element] = m_splitOfBlock[block];
    }

    // For each element, the lowest element of its block.
    Vector<unsigned> takeLeaders()
    {
        for (unsigned element = m_blockOfElement.size(); element--;)
            m_splitOfBlock[m_blockOfElement[element]] = element;
        for (auto& block : m_blockOfElement)
            block = m_splitOfBlock[block];
        return WTF::move(m_blockOfElement);
    }

private:
    Vector<unsigned> m_blockOfElement;
    Vector<unsigned> m_splitOfBlock;
    unsigned m_firstBlockOfSubset { 0 };
};

// Emits back to front: each function takes the instruction to go on with and returns its own entry.
class LinearCompiler {
    using Op = LinearInstruction::Op;
    using Kind = LinearProgram::Kind;

    static constexpr unsigned stepsPerWork = 2;
    static constexpr unsigned workPerInstruction = 16;
    // Nothing but the size of its source lets a pattern have so many.
    static constexpr unsigned maxInstructions = 1 << 22;
    // For what only makes matching faster.
    static constexpr uint64_t maxOptionalWork = 1 << 23;

    // Beyond these the table does without the automata.
    static constexpr unsigned maxSymbolsOfAutomata = 1 << 14;
    static constexpr unsigned maxLookaroundsOfAutomata = 256;
    // They recurse this deep without checking the stack.
    static constexpr unsigned maxLookaroundDepthOfAutomata = 8;

public:
    LinearCompiler(const YarrPattern& tree, LinearPattern& pattern, unsigned lengthOfSubject, uint64_t maxSteps)
        : m_tree(tree)
        , m_pattern(pattern)
        , m_lengthOfSubject(lengthOfSubject)
        , m_maxWork(maxSteps / stepsPerWork)
    {
    }

    std::optional<LinearCompileFailure> compile(LinearPattern::Form form)
    {
        m_pattern.isUnicode = m_tree.eitherUnicode();
        m_pattern.tagCount = m_tree.offsetVectorBaseForNamedCaptures();
        m_pattern.offsetVectorSize = m_tree.offsetsSize();
        m_pattern.duplicateNamedGroupForSubpatternId = m_tree.m_duplicateNamedGroupForSubpatternId;

        LinearSet edge;
        edge.add(LinearSet::edge);
        m_edgeSet = intern(WTF::move(edge));

        planRepetitions(form);
        if (!require(m_work + m_unrolledInstructions * workPerInstruction <= m_maxWork, LinearCompileFailure::OutOfSteps))
            return m_failure;
        m_pattern.body = compileProgram(*m_tree.m_body, Forward);
        if (!m_failure && m_tree.m_containsBackreferences)
            computeSetsOfTexts();
        if (!m_failure)
            computeAlphabet();
        if (m_failure)
            return m_failure;

        m_pattern.triesOneStart = m_tree.sticky() || isAnchoredAtStart();
        m_pattern.suitsAutomata &= !m_pattern.needsBacktracker() && m_pattern.alphabet.size() <= maxSymbolsOfAutomata && m_pattern.lookarounds.size() <= maxLookaroundsOfAutomata;
        forEachProgram([&](LinearProgram& program) {
            m_pattern.instructionCount += program.instructions.size();
            computePredecessors(program);
            if (m_pattern.suitsAutomata) {
                computeFactsAboutPaths(program);
                computeContexts(program);
            }
        });
        if (m_pattern.needsBacktracker())
            computeWhatIsReferenced();
        if (m_pattern.suitsAutomata && !m_pattern.triesOneStart)
            computeMaxDistanceFromEnd();
        if (m_pattern.stepsToUnroll)
            m_pattern.stepsToUnroll += m_work * stepsPerWork - stepsOfUnrolledInstructions();
        return m_failure;
    }

    int64_t stepsOfUnrolledInstructions() const { return m_unrolledInstructions * workPerInstruction * stepsPerWork; }

private:
    bool require(bool isWithinLimit, LinearCompileFailure failure)
    {
        if (!isWithinLimit && !m_failure)
            m_failure = failure;
        return !m_failure;
    }

    bool spend(uint64_t work)
    {
        m_work += work;
        return require(m_work <= m_maxWork, LinearCompileFailure::OutOfSteps);
    }

    // Each comes before those that ask for it.
    void forEachProgram(const Invocable<void(LinearProgram&)> auto& functor)
    {
        for (auto& lookaround : m_pattern.lookarounds)
            functor(lookaround.body);
        functor(m_pattern.body);
    }

    unsigned intern(LinearSet&& set)
    {
        spend(set.ranges().size());
        set.normalize();
        Hasher hasher;
        for (auto range : set.ranges())
            add(hasher, static_cast<uint32_t>(range.begin), static_cast<uint32_t>(range.end));
        auto result = m_setOfHash.add(static_cast<uint64_t>(hasher.hash()) + 1, m_pattern.sets.size());
        if (!result.isNewEntry && m_pattern.sets[result.iterator->value] == set)
            return result.iterator->value;
        m_pattern.sets.append(WTF::move(set));
        return m_pattern.sets.size() - 1;
    }

    static LinearSet membersOf(const CharacterClass& characterClass)
    {
        LinearSet set;
        if (characterClass.m_anyCharacter)
            set.add(0, UCHAR_MAX_VALUE);
        for (auto* matches : { &characterClass.m_matches8, &characterClass.m_matches32 }) {
            for (char32_t character : *matches)
                set.add(character);
        }
        for (auto* ranges : { &characterClass.m_ranges8, &characterClass.m_ranges32 }) {
            for (auto range : *ranges)
                set.add(range.begin, range.end);
        }
        set.normalize();
        return set;
    }

    unsigned setOf(const PatternTerm& term)
    {
        return m_setOfTerm.ensure(&term, [&] {
            LinearSet set;
            switch (term.type) {
            case PatternTerm::Type::PatternCharacter:
                set.add(term.patternCharacter);
                // The parser has made a class of every other character that has cases.
                if (term.ignoreCase() && isASCIIAlpha(term.patternCharacter))
                    set.add(term.patternCharacter ^ 0x20);
                break;
            case PatternTerm::Type::CharacterClass:
                set = membersOf(*term.characterClass);
                if (term.invert())
                    set = set.inverted();
                break;
            case PatternTerm::Type::AssertionWordBoundary:
                set = membersOf(m_pattern.isUnicode && term.ignoreCase() ? *m_tree.wordUnicodeIgnoreCaseCharCharacterClass() : *m_tree.wordcharCharacterClass());
                break;
            case PatternTerm::Type::AssertionBOL:
            case PatternTerm::Type::AssertionEOL:
                if (term.multiline())
                    set = membersOf(*m_tree.newlineCharacterClass());
                set.add(LinearSet::edge);
                break;
            default:
                RELEASE_ASSERT_NOT_REACHED();
            }
            return intern(WTF::move(set));
        }).iterator->value;
    }

    unsigned emit(Op op, unsigned next, unsigned operand = 0, bool invert = false)
    {
        spend(workPerInstruction);
        require(++m_instructionCount <= maxInstructions, LinearCompileFailure::OutOfMemory);
        unsigned pc = m_program->instructions.size();
        m_program->instructions.append(LinearInstruction { .op = op, .invert = invert, .next = next, .operand = operand, .family = pc });
        return pc;
    }

    unsigned emitWithSecondOperand(Op op, unsigned next, unsigned operand, unsigned secondOperand)
    {
        unsigned pc = emit(op, next, operand);
        m_program->instructions[pc].secondOperand = secondOperand;
        return pc;
    }

    void raiseKind(Kind kind) { m_program->kind = std::max(m_program->kind, kind); }

    unsigned emitPeek(MatchDirection side, unsigned next, unsigned set, bool invert = false)
    {
        return emit(side == m_program->direction ? Op::PeekAhead : Op::PeekBehind, next, set, invert);
    }

    LinearProgram compileProgram(const PatternDisjunction& disjunction, MatchDirection direction)
    {
        LinearProgram program;
        program.direction = direction;
        SetForScope programScope(m_program, &program);
        SetForScope countScope(m_isInCount, false);
        SetForScope tagsScope(m_firstTagsOfCapturingLookarounds, HashSet<unsigned> { });
        unsigned next = emit(Op::Match, LinearProgram::matchPC);
        if (&disjunction == m_tree.m_body)
            next = emit(Op::Save, next, 1);
        program.start = emitDisjunction(disjunction, next);
        program.instructions.shrinkToFit();
        computeAlwaysMatches(program);
        return program;
    }

    bool isSafeToRecurse() { return require(m_stackCheck.isSafeToRecurse(), LinearCompileFailure::OutOfStack); }

    unsigned emitDisjunction(const PatternDisjunction& disjunction, unsigned next)
    {
        std::optional<unsigned> entry;
        for (size_t i = disjunction.m_alternatives.size(); i-- && isSafeToRecurse();) {
            auto& terms = disjunction.m_alternatives[i]->m_terms;
            unsigned pc = next;
            for (size_t j = 0; j < terms.size() && !m_failure; ++j)
                pc = emitTerm(terms[m_program->direction == Forward ? terms.size() - 1 - j : j], pc);
            entry = entry ? emit(Op::Split, pc, *entry) : pc;
        }
        return entry.value_or(next);
    }

    struct Repetition {
        enum class Form : uint8_t { Unrolled, Impossible, Run, Count };

        unsigned min { 0 };
        unsigned max { 0 };
        bool mayBeEmpty { false };
        Form form { Form::Unrolled };
    };

    // Of a part of the pattern. The numbers of instructions are rough.
    struct Extent {
        void add(const Extent& other)
        {
            instructions += other.instructions;
            unrolledInstructions += other.unrolledInstructions;
            depthOfCounts = std::max(depthOfCounts, other.depthOfCounts);
        }

        // Without the bodies of lookarounds, which all copies share.
        uint64_t instructions { 0 };
        uint64_t unrolledInstructions { 0 };
        unsigned depthOfCounts { 0 };
        bool mayBeEmpty { false };
    };

    enum class Unrolling : uint8_t { Everything, Groups, InnermostGroups };

    static bool isRepeated(const PatternTerm& term) { return term.quantityMinCount != 1U || term.quantityMaxCount != 1U; }
    static bool isOneCharacter(const PatternTerm& term) { return term.type == PatternTerm::Type::PatternCharacter || term.type == PatternTerm::Type::CharacterClass; }
    static bool canBeRun(uint64_t count) { return count > std::min(4U, Options::regExpLinearUnrollingLimit()) && count != quantifyInfinite; }
    static bool keepsCaptures(const PatternTerm& lookaround) { return !lookaround.invert() && lookaround.containsAnyCaptures(); }

    // Automata need all counts unrolled. The table counts single characters itself, and is exact for the groups that it has room for.
    void planRepetitions(LinearPattern::Form form)
    {
        const uint64_t limit = Options::regExpLinearUnrollingLimit();
        m_isRelaxed = m_tree.m_containsBackreferences;
        auto unrolledInstructionsWith = [&](bool prefersRuns) {
            m_prefersRuns = prefersRuns || m_tree.m_containsBackreferences;
            return planBody().unrolledInstructions;
        };
        const uint64_t all = unrolledInstructionsWith(false);
        if (all <= limit / 16 || form == LinearPattern::Form::Unrolled)
            return;
        if (unrolledInstructionsWith(true) > all / 4 && all <= limit) {
            unrolledInstructionsWith(false);
            return;
        }

        serveNoSubjectLongerThan(m_lengthOfSubject);
        if (all <= 24 * limit && !m_tree.m_containsBackreferences)
            m_pattern.stepsToUnroll = all * workPerInstruction * stepsPerWork;
        if (all <= limit)
            return;

        // The table has a bit for each instruction and 64 characters, and up to 96 for the four instructions that a run counts as.
        const uint64_t roomInTable = (uint64_t { 1 } << (m_hasRunInGroup ? 31 : 35)) / (m_lengthOfSubject + 1);
        auto depthOfCountsWith = [&](Unrolling unrolling, uint64_t instructions) {
            m_unrolling = unrolling;
            instructions = std::min(instructions, roomInTable);
            for (m_maxUnrolledOfTerm = instructions; ; m_maxUnrolledOfTerm /= 2) {
                if (Extent extent = planBody(); extent.unrolledInstructions <= instructions)
                    return extent.depthOfCounts;
            }
        };
        if (!depthOfCountsWith(Unrolling::Groups, 24 * limit))
            return;
        // LinearBacktracker goes through the copies in a count for each iteration, and in a nested one for each position too.
        m_isRelaxed = true;
        if (depthOfCountsWith(Unrolling::Groups, limit) > 1)
            depthOfCountsWith(Unrolling::InnermostGroups, limit);
    }

    void serveNoSubjectLongerThan(unsigned length) { m_pattern.maxLengthOfSubject = std::min(m_pattern.maxLengthOfSubject, length); }

    Extent planBody()
    {
        Extent extent = plan(*m_tree.m_body);
        m_unrolledInstructions = extent.unrolledInstructions;
        return extent;
    }

    Extent plan(const PatternDisjunction& disjunction)
    {
        Extent result { .instructions = disjunction.m_alternatives.size() };
        for (auto& alternative : disjunction.m_alternatives) {
            if (!isSafeToRecurse() || !spend(alternative->m_terms.size() + 1))
                return { };
            bool mayBeEmpty = true;
            for (auto& term : alternative->m_terms) {
                Extent extent { .instructions = 1, .mayBeEmpty = !isOneCharacter(term) };
                if (term.type == PatternTerm::Type::ParenthesesSubpattern) {
                    extent = plan(*term.parentheses.disjunction);
                    extent.instructions += 2 * term.capture();
                } else if (term.type == PatternTerm::Type::ParentheticalAssertion) {
                    // The table finds the captures of a plain one without reading the same text again and again.
                    SetForScope runsScope(m_prefersRuns, m_prefersRuns && !(keepsCaptures(term) && m_unrolling == Unrolling::Everything));
                    extent.add(plan(*term.parentheses.disjunction));
                    extent.instructions = 1;
                }
                if (isRepeated(term))
                    planRepetition(term, extent);
                m_hasRunInGroup |= disjunction.m_parent && isOneCharacter(term) && canBeRun(term.quantityMaxCount);
                result.add(extent);
                mayBeEmpty &= extent.mayBeEmpty;
            }
            result.mayBeEmpty |= mayBeEmpty;
        }
        return result;
    }

    // Turns the extent of the atom into that of the term.
    NEVER_INLINE void planRepetition(const PatternTerm& term, Extent& extent)
    {
        unsigned min = term.quantityMinCount;
        unsigned max = term.quantityMaxCount;
        auto form = Repetition::Form::Unrolled;
        // There is no room for more iterations than characters, unless they are empty, which an optional one never is.
        if (max != quantifyInfinite && max - min > m_lengthOfSubject) {
            serveNoSubjectLongerThan(max - min);
            max = quantifyInfinite;
        }
        if (min > m_lengthOfSubject && !extent.mayBeEmpty) {
            serveNoSubjectLongerThan(min - 1);
            form = Repetition::Form::Impossible;
        } else if (min > m_lengthOfSubject) {
            // One of them has to be empty, and any more would be the same.
            serveNoSubjectLongerThan(m_lengthOfSubject);
            unsigned surplus = min - m_lengthOfSubject - 1;
            max -= max == quantifyInfinite && term.quantityType != QuantifierType::FixedCount ? 0 : surplus;
            min -= surplus;
        }

        extent.instructions += min == max ? 0 : 1 + 2 * extent.mayBeEmpty;
        uint64_t copies = max == quantifyInfinite ? min + (!min || extent.mayBeEmpty) : max;
        if (copies > 1 && form == Repetition::Form::Unrolled) {
            uint64_t added = std::min<uint64_t>((copies - 1) * std::min<uint64_t>(extent.instructions, maxInstructions), maxInstructions);
            bool fits = extent.unrolledInstructions + added <= m_maxUnrolledOfTerm && !(m_unrolling == Unrolling::InnermostGroups && (extent.unrolledInstructions || extent.depthOfCounts));
            if (isOneCharacter(term) && (!fits || (m_prefersRuns && canBeRun(copies))))
                form = Repetition::Form::Run;
            else if (fits)
                extent.unrolledInstructions += added;
            else {
                form = Repetition::Form::Count;
                ++extent.depthOfCounts;
            }
            extent.instructions += form == Repetition::Form::Unrolled ? added : 3;
        }
        spend(workPerInstruction / 4);
        m_repetitionOfTerm.set(&term, Repetition { min, max, extent.mayBeEmpty, form });
        extent.mayBeEmpty |= !min;
    }

    void linkSplit(const PatternTerm& term, unsigned split, unsigned iteration)
    {
        auto& instruction = m_program->instructions[split];
        (term.quantityType == QuantifierType::Greedy ? instruction.next : instruction.operand) = iteration;
        instruction.isRun = m_program->instructions[iteration].op == Op::Consume && m_program->instructions[iteration].next == split;
    }

    // The parser has made two terms of one that has mandatory and optional characters.
    NEVER_INLINE unsigned emitRun(const PatternTerm& term, const Repetition& repetition, unsigned exit)
    {
        raiseKind(Kind::HasRuns);
        if (repetition.min) {
            RELEASE_ASSERT(repetition.min == repetition.max);
            m_program->lengthsOfRuns.append(repetition.min);
            return emitWithSecondOperand(Op::FixedRun, exit, setOf(term), m_program->lengthsOfRuns.size() - 1);
        }
        unsigned split = emit(Op::Split, exit, exit);
        linkSplit(term, split, emitAtom(term, split));
        m_program->limitsOfRuns.append(repetition.max);
        return emitWithSecondOperand(Op::LimitRun, split, exit, m_program->limitsOfRuns.size() - 1);
    }

    unsigned emitCount(const PatternTerm& term, const Repetition& repetition, unsigned exit)
    {
        raiseKind(Kind::Relaxed);
        unsigned index = m_program->counts.size();
        unsigned end = emitWithSecondOperand(Op::EndCount, exit, 0, index);
        bool captures = term.type == PatternTerm::Type::ParenthesesSubpattern && term.containsAnyCaptures();
        unsigned firstTag = captures ? 2 * term.parentheses.subpatternId : 0;
        unsigned endTag = captures ? 2 * (term.parentheses.lastSubpatternId + 1) : 0;
        m_program->counts.append({ repetition.min, repetition.max, end, firstTag, endTag, term.quantityType == QuantifierType::Greedy, m_isInCount });

        SetForScope countScope(m_isInCount, true);
        unsigned repeat = emitWithSecondOperand(Op::Repeat, end, end, index);
        unsigned iteration = emitWithSecondOperand(Op::CountIteration, emitAtom(term, repeat), 0, index);
        m_program->instructions[repeat].next = iteration;
        unsigned begin = emitWithSecondOperand(Op::BeginCount, iteration, 0, index);
        if (repetition.min)
            return begin;
        unsigned split = emit(Op::Split, exit, exit);
        linkSplit(term, split, begin);
        return split;
    }

    unsigned emitTerm(const PatternTerm& term, unsigned exit)
    {
        if (!isRepeated(term))
            return emitAtom(term, exit);

        const Repetition& repetition = m_repetitionOfTerm.find(&term)->value;
        auto [min, max, mayBeEmpty, form] = repetition;
        switch (form) {
        case Repetition::Form::Impossible:
            return emitAtom(term, emit(Op::Consume, exit, intern({ })));
        case Repetition::Form::Run:
            return emitRun(term, repetition, exit);
        case Repetition::Form::Count:
            return emitCount(term, repetition, exit);
        case Repetition::Form::Unrolled:
            break;
        }

        bool ranksCopies = m_isRelaxed && max != quantifyInfinite && max - min > 1 && !isOneCharacter(term);
        auto emitOptionalIteration = [&](unsigned next) {
            unsigned atom = emitAtom(term, mayBeEmpty ? emit(Op::EndIteration, next) : next);
            return mayBeEmpty || ranksCopies ? emit(Op::BeginIteration, atom) : atom;
        };
        unsigned entry = exit;
        if (max == quantifyInfinite) {
            entry = emit(Op::Split, exit, exit);
            unsigned iteration = emitOptionalIteration(entry);
            linkSplit(term, entry, iteration);
            // A mandatory iteration differs from an optional one only in that it may be empty.
            if (min && !mayBeEmpty) {
                entry = iteration;
                --min;
            }
        } else {
            unsigned firstPC = m_program->instructions.size();
            for (unsigned i = min; i < max && !m_failure; ++i) {
                unsigned iteration = emitOptionalIteration(entry);
                entry = emit(Op::Split, exit, exit);
                linkSplit(term, entry, iteration);
            }
            if (max - min > 1 && !m_failure) {
                auto copies = m_program->instructions.mutableSpan().subspan(firstPC);
                size_t sizeOfCopy = copies.size() / (max - min);
                for (size_t i = 0; i < copies.size(); ++i)
                    copies[i].family = firstPC + i % sizeOfCopy;
                // Each ends with its BeginIteration and its Split.
                for (size_t end = sizeOfCopy; end <= copies.size() && ranksCopies; end += sizeOfCopy)
                    copies[end - 2].operand = entry - 1;
            }
        }
        for (unsigned i = 0; i < min && spend(1); ++i)
            entry = emitAtom(term, entry);
        return entry;
    }

    unsigned emitAtom(const PatternTerm& term, unsigned next)
    {
        switch (term.type) {
        case PatternTerm::Type::PatternCharacter:
        case PatternTerm::Type::CharacterClass:
            return emit(Op::Consume, next, setOf(term));
        case PatternTerm::Type::AssertionBOL:
            return emitPeek(Backward, next, setOf(term));
        case PatternTerm::Type::AssertionEOL:
            return emitPeek(Forward, next, setOf(term));
        case PatternTerm::Type::AssertionWordBoundary:
            return emit(Op::WordBoundary, next, setOf(term), term.invert());
        case PatternTerm::Type::ParenthesesSubpattern:
            return emitGroup(term, next);
        case PatternTerm::Type::ParentheticalAssertion:
            return emitLookaround(term, next);
        case PatternTerm::Type::NumberedForwardReference:
        case PatternTerm::Type::NamedForwardReference:
            return next;
        case PatternTerm::Type::NumberedBackReference:
        case PatternTerm::Type::NamedBackReference:
            return emitBackReference(term, next);
        case PatternTerm::Type::DotStarEnclosure:
            break;
        }
        RELEASE_ASSERT_NOT_REACHED();
    }

    unsigned emitBackReference(const PatternTerm& term, unsigned next)
    {
        RELEASE_ASSERT(m_tree.m_containsBackreferences);
        raiseKind(Kind::Relaxed);
        m_pattern.allBackReferencesIgnoreCase &= term.ignoreCase();
        auto emitFor = [&](unsigned group) {
            m_pattern.referencedGroups.set(group);
            next = emit(Op::BackReference, next, 2 * group);
            m_program->instructions[next].ignoresCase = term.ignoreCase();
        };

        auto& names = m_pattern.duplicateNamedGroupForSubpatternId;
        unsigned name = term.type == PatternTerm::Type::NamedBackReference && !names.isEmpty() ? names[term.backReferenceSubpatternId] : 0;
        if (!name)
            emitFor(term.backReferenceSubpatternId);
        // At most one of the groups of a name is set, and a reference to any other is empty.
        for (unsigned group = 0; name && group < names.size() && spend(1); ++group) {
            if (names[group] == name)
                emitFor(group);
        }
        return next;
    }

    unsigned emitGroup(const PatternTerm& term, unsigned next)
    {
        unsigned firstTag = 2 * term.parentheses.subpatternId;
        bool isForward = m_program->direction == Forward;
        if (term.capture())
            next = emit(Op::Save, next, firstTag + isForward);
        next = emitDisjunction(*term.parentheses.disjunction, next);
        if (term.capture()) {
            next = emit(Op::Save, next, firstTag + !isForward);
            // Only a backreference can see the group between its two Saves.
            if (!m_tree.m_containsBackreferences)
                firstTag += 2;
        }

        unsigned endTag = 2 * (term.parentheses.lastSubpatternId + 1);
        if (firstTag < endTag && (term.quantityMaxCount > 1 || term.parentheses.isCopy))
            next = emitWithSecondOperand(Op::Clear, next, firstTag, endTag);
        return next;
    }

    unsigned emitLookaround(const PatternTerm& term, unsigned next)
    {
        bool captures = keepsCaptures(term);
        if (!m_lookaroundOfTerm.contains(&term) && !m_setOfTerm.contains(&term))
            compileLookaround(term, captures);
        if (m_failure)
            return next;
        if (auto set = m_setOfTerm.getOptional(&term))
            return emitPeek(term.matchDirection(), next, *set, term.invert());

        unsigned index = m_lookaroundOfTerm.get(&term);
        raiseKind(m_pattern.lookarounds[index].body.kind);
        next = emit(Op::Lookaround, next, index, term.invert());
        if (!captures)
            return next;
        if (m_pattern.lookarounds[index].body.kind != Kind::Plain) {
            // They are added together, and only the first time: a counted group can have very many copies of the term.
            for (unsigned inner : m_pattern.lookarounds[index].body.capturingLookarounds) {
                if (!addCapturingLookaround(inner))
                    break;
            }
            return next;
        }
        addCapturingLookaround(index);
        return emit(Op::Save, next, m_pattern.lookarounds[index].firstTag);
    }

    bool addCapturingLookaround(unsigned index)
    {
        // Compares tags because the parser copies the terms of a quantified group in a lookbehind.
        if (!spend(4) || !m_firstTagsOfCapturingLookarounds.add(m_pattern.lookarounds[index].firstTag).isNewEntry)
            return false;
        m_program->capturingLookarounds.append(index);
        return true;
    }

    void compileLookaround(const PatternTerm& term, bool captures)
    {
        SetForScope depthScope(m_lookaroundDepth, m_lookaroundDepth + 1);
        m_pattern.suitsAutomata &= m_lookaroundDepth <= maxLookaroundDepthOfAutomata;

        LinearLookaround lookaround;
        lookaround.body = compileProgram(*term.parentheses.disjunction, term.matchDirection());
        if (m_failure)
            return;
        lookaround.possibleSet = firstSetOf(lookaround.body, Certainty::Possible);
        lookaround.certainSet = firstSetOf(lookaround.body, Certainty::Certain);
        if (!captures && lookaround.possibleSet == lookaround.certainSet) {
            m_setOfTerm.add(&term, lookaround.certainSet);
            return;
        }

        if (captures) {
            lookaround.firstTag = 2 * term.parentheses.subpatternId;
            lookaround.endTag = 2 * (term.parentheses.lastSubpatternId + 1);
        }
        m_lookaroundOfTerm.add(&term, m_pattern.lookarounds.size());
        m_pattern.lookarounds.append(WTF::move(lookaround));
    }

    static void forEachSuccessor(const LinearInstruction& instruction, const Invocable<void(unsigned)> auto& functor)
    {
        if (instruction.op != Op::Match)
            functor(instruction.next);
        if (instruction.op == Op::Split || instruction.op == Op::LimitRun || instruction.op == Op::Repeat)
            functor(instruction.operand);
    }

    // Goes on behind the instructions for which the functor returns true.
    static void walkFromStart(const LinearProgram& program, const Invocable<bool(const LinearInstruction&)> auto& functor)
    {
        BitVector visited;
        Vector<unsigned, 16> worklist { program.start };
        while (!worklist.isEmpty()) {
            unsigned pc = worklist.takeLast();
            if (!visited.set(pc) && functor(program.instructions[pc]))
                forEachSuccessor(program.instructions[pc], [&](unsigned successor) { worklist.append(successor); });
        }
    }

    enum class Certainty : bool { Possible, Certain };
    unsigned firstSetOf(const LinearProgram& program, Certainty certainty)
    {
        LinearSet result;
        BitVector addedSets;
        walkFromStart(program, [&](const LinearInstruction& instruction) {
            if (instruction.op == Op::Match || (instruction.op == Op::BackReference && certainty == Certainty::Possible))
                result.add(0, LinearSet::edge);
            if (instruction.op == Op::Consume || (instruction.op == Op::PeekAhead && !instruction.invert) || (instruction.op == Op::FixedRun && certainty == Certainty::Possible)) {
                auto& set = m_pattern.sets[instruction.operand];
                if ((certainty == Certainty::Possible || program.instructions[instruction.next].alwaysMatches) && !addedSets.set(instruction.operand) && spend(set.ranges().size()))
                    result.add(set);
                return false;
            }
            return certainty == Certainty::Possible || instruction.op == Op::Split || instruction.op == Op::Save || instruction.op == Op::Clear;
        });
        return intern(WTF::move(result));
    }

    bool isPeekAtEdge(const LinearInstruction& instruction, Op op) const
    {
        return instruction.op == op && instruction.operand == m_edgeSet && !instruction.invert;
    }

    bool everyPathPeeksAtEdge(Op op) const
    {
        bool result = true;
        walkFromStart(m_pattern.body, [&](const LinearInstruction& instruction) {
            result &= instruction.op != Op::Match;
            return !isPeekAtEdge(instruction, op);
        });
        return result;
    }

    bool isAnchoredAtStart() const { return everyPathPeeksAtEdge(Op::PeekBehind); }

    bool mayConsumePair(const LinearInstruction& instruction) const
    {
        return m_pattern.isUnicode && m_pattern.sets[instruction.operand].hasNonBMPCharacters();
    }

    void computeMaxDistanceFromEnd()
    {
        if (!everyPathPeeksAtEdge(Op::PeekAhead))
            return;
        Vector<unsigned> maxLengths;
        for (auto& instruction : m_pattern.body.instructions) {
            unsigned length = 0;
            bool loops = false;
            forEachSuccessor(instruction, [&](unsigned successor) {
                if (successor < maxLengths.size())
                    length = std::max(length, maxLengths[successor]);
                else
                    loops = true;
            });
            if (loops)
                return;
            if (instruction.op == Op::Consume)
                length += mayConsumePair(instruction) ? 2 : 1;
            maxLengths.append(length);
        }
        m_pattern.maxDistanceFromEnd = maxLengths[m_pattern.body.start];
    }

    // One pass is enough: only the edge into the body of a loop leads to a later instruction, and the body must consume.
    static void computeAlwaysMatches(LinearProgram& program)
    {
        for (auto& instruction : program.instructions) {
            instruction.alwaysMatches = instruction.op == Op::Match;
            if (instruction.op == Op::Split || instruction.op == Op::Save || instruction.op == Op::Clear || instruction.op == Op::EndIteration)
                forEachSuccessor(instruction, [&](unsigned successor) { instruction.alwaysMatches |= program.instructions[successor].alwaysMatches; });
        }
    }

    void computeFactsAboutPaths(LinearProgram& program) const
    {
        constexpr unsigned variable = LinearInstruction::variableDistance;
        BitVector reached;
        reached.set(program.start);
        program.instructions[program.start].distance = 0;
        Vector<unsigned, 16> worklist { program.start };
        while (!worklist.isEmpty()) {
            auto& instruction = program.instructions[worklist.takeLast()];
            unsigned distance = instruction.distance;
            if (instruction.op == Op::Consume && distance != variable)
                distance = mayConsumePair(instruction) ? variable : distance + 1;
            uint64_t tags = instruction.tagsSavedOnSomePath;
            if (instruction.op == Op::Save)
                tags |= LinearInstruction::bitOfTag(instruction.operand);

            forEachSuccessor(instruction, [&](unsigned pc) {
                auto& successor = program.instructions[pc];
                bool isFirstVisit = !reached.set(pc);
                unsigned merged = isFirstVisit || successor.distance == distance ? distance : variable;
                if (isFirstVisit || merged != successor.distance || (tags & ~successor.tagsSavedOnSomePath))
                    worklist.append(pc);
                successor.distance = merged;
                successor.tagsSavedOnSomePath |= tags;
            });
        }
        // A thread waits at Match while threads of higher priority go on.
        program.instructions[LinearProgram::matchPC].distance = variable;
    }

    // For each interval between the bounds, the first that is in the same sets. Where that is too much work, each stands for itself.
    Vector<unsigned> leadersOfIntervals(const Vector<char32_t>& bounds)
    {
        const uint64_t maxWork = m_work + maxOptionalWork;
        Partition partition(bounds.size() - 1);
        for (auto& set : m_pattern.sets) {
            partition.beginSubset();
            for (auto range : set.ranges()) {
                for (size_t i = std::ranges::lower_bound(bounds, range.begin) - bounds.begin(); bounds[i] <= range.end; ++i) {
                    if (!spend(1) || m_work > maxWork)
                        return Vector<unsigned>(bounds.size() - 1, [](size_t interval) { return interval; });
                    partition.addToSubset(i);
                }
            }
        }
        return partition.takeLeaders();
    }

    void computeAlphabet()
    {
        Vector<char32_t> bounds { U'\0' };
        for (auto& set : m_pattern.sets) {
            for (auto range : set.ranges())
                bounds.appendList({ range.begin, static_cast<char32_t>(range.end + 1) });
        }
        std::ranges::sort(bounds);
        removeRepeatedElements(bounds);

        auto& alphabet = m_pattern.alphabet;
        Vector<unsigned> symbolOfInterval;
        for (unsigned leader : leadersOfIntervals(bounds)) {
            bool isNew = leader == symbolOfInterval.size();
            symbolOfInterval.append(isNew ? alphabet.size() : symbolOfInterval[leader]);
            if (isNew)
                alphabet.representatives.append(bounds[leader]);
        }
        if (m_failure)
            return;

        unsigned interval = 0;
        auto symbolOf = [&](char32_t character) {
            while (bounds[interval + 1] <= character)
                ++interval;
            return symbolOfInterval[interval];
        };
        for (char32_t character = 0; character < LinearAlphabet::pageSize; ++character)
            alphabet.latin1Symbols[character] = symbolOf(character);

        Vector<std::optional<uint16_t>> uniformPageOfSymbol(alphabet.size());
        char32_t limit = m_pattern.isUnicode ? UCHAR_MAX_VALUE + 1 : 0x10000;
        alphabet.pageIndices.fill(0, limit >> LinearAlphabet::pageShift);
        for (char32_t begin = LinearAlphabet::pageSize; begin < limit; begin += LinearAlphabet::pageSize) {
            auto& uniformPage = uniformPageOfSymbol[symbolOf(begin)];
            bool isUniform = bounds[interval + 1] >= begin + LinearAlphabet::pageSize;
            auto& page = alphabet.pageIndices[begin >> LinearAlphabet::pageShift];
            if (isUniform && uniformPage) {
                page = *uniformPage;
                continue;
            }
            page = alphabet.pages.size() >> LinearAlphabet::pageShift;
            if (isUniform)
                uniformPage = page;
            for (unsigned i = 0; i < LinearAlphabet::pageSize; ++i)
                alphabet.pages.append(symbolOf(begin + i));
        }
    }

    static void computePredecessors(LinearProgram& program)
    {
        auto& first = program.firstPredecessor;
        first.fill(0, program.instructions.size() + 1);
        for (auto& instruction : program.instructions)
            forEachSuccessor(instruction, [&](unsigned successor) { ++first[successor]; });
        std::partial_sum(first.begin(), first.end(), first.begin());
        program.predecessors.grow(first.last());
        for (unsigned pc = 0; pc < program.instructions.size(); ++pc)
            forEachSuccessor(program.instructions[pc], [&](unsigned successor) { program.predecessors[--first[successor]] = pc; });
    }

    // Adds the characters that it can consume to the sets of the referenced groups around it and in it.
    void addCharacters(const PatternDisjunction& disjunction, LinearSet* outer, Vector<LinearSet>& setOfGroup)
    {
        auto add = [&](const LinearSet& set) {
            if (outer && spend(set.ranges().size()))
                outer->add(set);
        };
        for (auto& alternative : disjunction.m_alternatives) {
            for (auto& term : alternative->m_terms) {
                if (isOneCharacter(term))
                    add(m_pattern.sets[setOf(term)]);
                else if (term.type == PatternTerm::Type::NumberedBackReference || term.type == PatternTerm::Type::NamedBackReference)
                    add(LinearSet().inverted());
                else if (term.type == PatternTerm::Type::ParentheticalAssertion && isSafeToRecurse())
                    addCharacters(*term.parentheses.disjunction, nullptr, setOfGroup);
                else if (term.type == PatternTerm::Type::ParenthesesSubpattern && isSafeToRecurse()) {
                    unsigned group = term.parentheses.subpatternId;
                    bool isReferenced = term.capture() && m_pattern.referencedGroups.get(group);
                    addCharacters(*term.parentheses.disjunction, isReferenced ? &setOfGroup[group] : outer, setOfGroup);
                    if (isReferenced) {
                        setOfGroup[group].normalize();
                        add(setOfGroup[group]);
                    }
                }
            }
        }
    }

    void computeSetsOfTexts()
    {
        Vector<LinearSet> setOfGroup(m_pattern.tagCount / 2);
        addCharacters(*m_tree.m_body, nullptr, setOfGroup);
        HashMap<unsigned, unsigned> setOfReference;
        forEachProgram([&](LinearProgram& program) {
            for (auto& instruction : program.instructions) {
                if (instruction.op != Op::BackReference)
                    continue;
                instruction.secondOperand = setOfReference.ensure(instruction.operand + instruction.ignoresCase, [&] {
                    LinearSet set = setOfGroup[instruction.operand / 2];
                    if (instruction.ignoresCase) {
                        set.add('A', 'Z');
                        set.add('a', 'z');
                        set.add(0x80, UCHAR_MAX_VALUE);
                    }
                    return intern(WTF::move(set));
                }).iterator->value;
            }
        });
    }

    void computeWhatIsReferenced()
    {
        // For each tag, the bits of those before it.
        Vector<uint64_t> bitsBefore { 0 };
        unsigned bitCount = 0;
        for (unsigned tag = 0; tag < m_pattern.tagCount; ++tag) {
            bool hasBit = m_pattern.referencedGroups.get(tag / 2) && bitCount < 64;
            bitsBefore.append(bitsBefore.last() | (hasBit ? 1ULL << bitCount++ : 0));
        }

        for (auto& lookaround : m_pattern.lookarounds) {
            lookaround.canCaptureLast = lookaround.body.kind == Kind::Plain;
            for (unsigned tag = lookaround.firstTag; tag < lookaround.endTag; tag += 2)
                lookaround.canCaptureLast &= !m_pattern.referencedGroups.get(tag / 2);
        }
        forEachProgram([&](LinearProgram& program) {
            computeTagsReadLater(program, bitsBefore);
            computeWhatIsRemembered(program);
        });
    }

    void computeTagsReadLater(LinearProgram& program, const Vector<uint64_t>& bitsBefore) const
    {
        auto bitsOf = [&](unsigned begin, unsigned end) { return bitsBefore[end] & ~bitsBefore[begin]; };
        auto& instructions = program.instructions;
        auto& result = program.tagsReadLater;
        result.fill(0, instructions.size());
        Vector<unsigned> worklist;
        for (unsigned pc = instructions.size(); pc--;)
            worklist.append(pc);
        while (!worklist.isEmpty()) {
            unsigned pc = worklist.takeLast();
            auto& instruction = instructions[pc];
            uint64_t tags = 0;
            forEachSuccessor(instruction, [&](unsigned successor) { tags |= result[successor]; });
            if (instruction.op == Op::Save)
                tags &= ~bitsOf(instruction.operand, instruction.operand + 1);
            else if (instruction.op == Op::Clear)
                tags &= ~bitsOf(instruction.operand, instruction.secondOperand);
            else if (instruction.op == Op::BackReference)
                tags |= bitsOf(instruction.operand, instruction.operand + 2);
            else if (instruction.op == Op::Lookaround) {
                auto& body = m_pattern.lookarounds[instruction.operand].body;
                tags |= body.tagsReadLater[body.start];
            }
            if (std::exchange(result[pc], tags) != tags)
                worklist.append(program.predecessorsOf(pc));
        }
    }

    // A thread can repeat another only where paths have joined, or behind what makes different threads the same. It looks at the next choice,
    // or before it changes a referenced group: from there on each attempt has a text of its own.
    void computeWhatIsRemembered(LinearProgram& program) const
    {
        BitVector visited;
        Vector<std::pair<unsigned, bool>, 16> worklist { { program.start, &program != &m_pattern.body } };
        for (auto& instruction : program.instructions) {
            if (instruction.isRun)
                program.instructions[instruction.exitOfRun()].isRemembered = true;
        }
        while (!worklist.isEmpty()) {
            auto [pc, mayRepeat] = worklist.takeLast();
            if (visited.set(pc))
                continue;
            auto& instruction = program.instructions[pc];
            Op op = instruction.op;
            bool changesText = op == Op::Save && m_pattern.referencedGroups.get(instruction.operand / 2);
            changesText |= op == Op::Lookaround && m_pattern.lookarounds[instruction.operand].endTag && !m_pattern.lookarounds[instruction.operand].canCaptureLast;

            mayRepeat |= program.predecessorsOf(pc).size() + (pc == program.start) > 1;
            instruction.isRemembered |= op == Op::EndCount || (mayRepeat && (changesText || op == Op::Split || op == Op::LimitRun || op == Op::BeginCount || op == Op::Repeat));
            mayRepeat = (mayRepeat && !instruction.isRemembered) || op == Op::Clear || op == Op::EndCount;
            forEachSuccessor(instruction, [&](unsigned successor) {
                worklist.append({ successor, mayRepeat || (program.tagsReadLater[pc] & ~program.tagsReadLater[successor]) });
            });
        }
    }

    void computeContexts(LinearProgram& program)
    {
        BitVector sets;
        Vector<unsigned> worklist;
        for (unsigned pc = 0; pc < program.instructions.size(); ++pc) {
            auto& instruction = program.instructions[pc];
            if (instruction.op == Op::PeekBehind || instruction.op == Op::WordBoundary) {
                sets.set(instruction.operand);
                worklist.append(pc);
            } else if (instruction.op == Op::Lookaround && m_pattern.lookarounds[instruction.operand].body.direction != program.direction) {
                sets.set(m_pattern.lookarounds[instruction.operand].possibleSet);
                sets.set(m_pattern.lookarounds[instruction.operand].certainSet);
                worklist.append(pc);
            }
        }
        while (!worklist.isEmpty()) {
            unsigned pc = worklist.takeLast();
            if (program.instructions[pc].op != Op::Consume && !std::exchange(program.instructions[pc].needsContext, true))
                worklist.append(program.predecessorsOf(pc));
        }

        unsigned symbolCount = m_pattern.alphabet.size();
        Partition partition(symbolCount);
        for (size_t set : sets) {
            m_workOfContexts += symbolCount;
            m_pattern.suitsAutomata &= m_workOfContexts <= maxOptionalWork;
            if (!spend(symbolCount) || !m_pattern.suitsAutomata)
                return;
            partition.beginSubset();
            for (unsigned symbol = 0; symbol < symbolCount; ++symbol) {
                if (m_pattern.setContains(set, symbol))
                    partition.addToSubset(symbol);
            }
        }
        program.contextOfSymbol = partition.takeLeaders().map([](unsigned symbol) { return static_cast<uint16_t>(symbol); });
    }

    const YarrPattern& m_tree;
    LinearPattern& m_pattern;
    const unsigned m_lengthOfSubject;
    const uint64_t m_maxWork;
    LinearProgram* m_program { nullptr };
    HashSet<unsigned> m_firstTagsOfCapturingLookarounds;
    HashMap<uint64_t, unsigned> m_setOfHash;
    HashMap<const PatternTerm*, unsigned> m_setOfTerm;
    HashMap<const PatternTerm*, unsigned> m_lookaroundOfTerm;
    HashMap<const PatternTerm*, Repetition> m_repetitionOfTerm;
    StackCheck m_stackCheck;
    uint64_t m_work { 0 };
    uint64_t m_workOfContexts { 0 };
    uint64_t m_unrolledInstructions { 0 };
    uint64_t m_maxUnrolledOfTerm { std::numeric_limits<uint64_t>::max() };
    unsigned m_edgeSet { 0 };
    unsigned m_instructionCount { 0 };
    unsigned m_lookaroundDepth { 0 };
    Unrolling m_unrolling { Unrolling::Everything };
    bool m_prefersRuns { false };
    bool m_hasRunInGroup { false };
    bool m_isRelaxed { false };
    bool m_isInCount { false };
    std::optional<LinearCompileFailure> m_failure;
};

} // anonymous namespace

std::expected<std::unique_ptr<LinearPattern>, LinearCompileFailure> LinearPattern::compile(StringView source, OptionSet<Flags> flags, Form form, unsigned lengthOfSubject, int64_t& steps)
{
    ErrorCode error = ErrorCode::NoError;
    YarrPattern tree(source, flags, error, ExecutionMode::IncludeSubpatterns, PatternAnalysis::ParseOnly);
    // The source has been parsed before.
    if (hasError(error))
        return std::unexpected(LinearCompileFailure::OutOfStack);

    auto pattern = makeUnique<LinearPattern>();
    LinearCompiler compiler(tree, *pattern, lengthOfSubject, steps);
    auto failure = compiler.compile(form);
    if (!failure)
        return pattern;
    if (*failure == LinearCompileFailure::OutOfSteps)
        steps += std::max(steps, compiler.stepsOfUnrolledInstructions());
    return std::unexpected(*failure);
}

size_t LinearPattern::estimatedSizeInBytes() const
{
    auto sizeOf = [](const LinearProgram& program) { return capacityInBytes(program.instructions, program.predecessors, program.firstPredecessor, program.lengthsOfRuns, program.limitsOfRuns, program.counts, program.contextOfSymbol, program.capturingLookarounds, program.tagsReadLater); };
    size_t size = sizeof(*this) + sizeOf(body) + capacityInBytes(lookarounds, sets, alphabet.pageIndices, alphabet.pages, alphabet.representatives);
    for (auto& lookaround : lookarounds)
        size += sizeOf(lookaround.body);
    for (auto& set : sets)
        size += set.ranges().sizeInBytes();
    return size;
}

} } // namespace JSC::Yarr
