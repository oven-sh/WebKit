#include "config.h"
#include "YarrLinearBacktracker.h"

#include "Options.h"
#include "YarrCanonicalize.h"
#include <wtf/TZoneMallocInlines.h>

namespace JSC { namespace Yarr {

WTF_MAKE_TZONE_ALLOCATED_IMPL(LinearBacktracker);

static constexpr unsigned stepsPerInstruction = 3;
static constexpr unsigned stepsPerLookup = 8;
static constexpr unsigned stepsPerNewEntry = 96;
static constexpr size_t bytesPerEntry = 96;

LinearBacktracker::LinearBacktracker(const LinearPattern& pattern, LinearTable& table)
    : m_pattern(pattern)
    , m_table(table)
{
    for (unsigned part = 0; part < pattern.programCount(); ++part) {
        if (pattern.program(part).hasBackReferences)
            m_splitCount += std::ranges::count(pattern.program(part).instructions, LinearInstruction::Op::Split, &LinearInstruction::op);
    }
    // The copies of a counted repetition are many.
    m_splitCount = std::min<uint64_t>(m_splitCount, 8);
}

size_t LinearBacktracker::estimatedSizeInBytes() const
{
    return sizeof(*this) + m_sizeOfMaps + capacityInBytes(m_tags, m_tagsOfLookaround);
}

JSRegExpResult LinearBacktracker::search(StringView subject, unsigned start, std::span<int> output, int64_t maxSteps)
{
    m_subject = subject;
    m_subjectLength = subject.length();
    m_maxSteps = maxSteps;
    m_tags.fill(-1, m_pattern.tagCount);
    m_numberOfCurrentTexts = std::nullopt;

    JSRegExpResult result = JSRegExpResult::NoMatch;
    for (auto position = m_table.findStartOfMatch(start); position; position = m_table.findStartOfMatch(*position + 1)) {
        m_tags[0] = *position;
        result = run(m_pattern.indexOfBody(), *position);
        if (result != JSRegExpResult::NoMatch || m_pattern.triesOneStart)
            break;
    }

    if (result == JSRegExpResult::Match)
        memcpySpan(output, m_tags.subspan(0, std::min(m_tags.size(), output.size())));
    m_jobs.clear();
    m_subject = { };
    return result;
}

ALWAYS_INLINE void LinearBacktracker::push(Job job)
{
    m_isOutOfMemory |= m_jobs.sizeInBytes() >= Options::maxRegExpStackSize() / 2 || !m_jobs.tryAppend(job);
}

ALWAYS_INLINE int LinearBacktracker::exchangeTag(unsigned tag, int value)
{
    if (m_pattern.referencedGroups.get(tag / 2))
        m_numberOfCurrentTexts = std::nullopt;
    return std::exchange(m_tags[tag], value);
}

ALWAYS_INLINE void LinearBacktracker::setTag(unsigned tag, int value)
{
    if (m_tags[tag] != value)
        push({ Job::Kind::RestoreTag, false, tag, static_cast<unsigned>(exchangeTag(tag, value)) });
}

// For a lookaround that has no backreferences and holds at the position. The table remembers where its paths meet, so that the same text is
// not read again for each attempt.
bool LinearBacktracker::captureInLookaround(unsigned index, unsigned position)
{
    auto& lookaround = m_pattern.lookarounds[index];
    m_tagsOfLookaround.grow(m_pattern.tagCount);
    auto capture = [&](unsigned part, unsigned position) {
        return m_table.retrace(m_subject, part, position, m_tagsOfLookaround.mutableSpan(), m_maxSteps);
    };
    if (!capture(index, position) || !m_pattern.captureInLookarounds(lookaround.body, m_tagsOfLookaround.mutableSpan(), capture))
        return false;
    m_table.addSteps(lookaround.endTag - lookaround.firstTag);
    for (unsigned tag = lookaround.firstTag; tag < lookaround.endTag; ++tag)
        setTag(tag, m_tagsOfLookaround[tag]);
    return true;
}

// The same number means the same texts in all groups that are referenced later. One that is long is told by its bounds, and so is one that is
// about to change, by the bound that stays. For one instruction the tags are always the same.
unsigned LinearBacktracker::numberOfTexts(uint64_t tagsReadLater)
{
    constexpr int maxLengthCompared = 64;

    bool isLong = false;
    Vector<char16_t, 128> texts;
    auto appendBound = [&](int bound) {
        texts.appendList({ static_cast<char16_t>(bound >> 16), static_cast<char16_t>(bound) });
    };
    unsigned groupCount = 0;
    for (size_t group : m_pattern.referencedGroups) {
        unsigned bounds = groupCount < 32 ? (tagsReadLater >> (2 * groupCount)) & 3 : 3;
        ++groupCount;
        int begin = m_tags[2 * group];
        int end = m_tags[2 * group + 1];
        if (bounds != 3) {
            if (bounds)
                appendBound(bounds == 1 ? begin : end);
            continue;
        }
        isLong |= begin >= 0 && end > begin + 1;
        if ((begin < 0) == (end < 0) && end - begin <= maxLengthCompared) {
            texts.append(end - begin);
            for (int i = begin; i < end; ++i)
                texts.append(m_pattern.allBackReferencesIgnoreCase ? toASCIILower(m_subject[i]) : m_subject[i]);
        } else {
            texts.append(maxLengthCompared + 1);
            appendBound(begin);
            appendBound(end);
        }
    }

    if (texts.isEmpty())
        return 0;
    m_table.addSteps(2 * stepsPerLookup + texts.size());
    if (auto entry = m_numberOfTexts.find<StringViewHashTranslator>(StringView(texts.span())); entry != m_numberOfTexts.end())
        return entry->value;
    m_longTextCount += isLong;
    m_table.addSteps(stepsPerNewEntry);
    m_sizeOfMaps += bytesPerEntry + texts.sizeInBytes();
    return m_numberOfTexts.add(String(texts.span()), m_numberOfTexts.size() + 1).iterator->value;
}

auto LinearBacktracker::outcomesOf(unsigned part, const Job& job) -> Outcomes&
{
    if (m_sizeOfMaps > Options::regExpLinearMemoryLimit() / 2) [[unlikely]] {
        m_outcomes.clear();
        m_numberOfTexts.clear();
        m_numberOfCurrentTexts = std::nullopt;
        m_sizeOfMaps = 0;
    }
    uint64_t tagsReadLater = m_pattern.program(part).tagsReadLater[job.index];
    if (!m_numberOfCurrentTexts || m_tagsOfCurrentTexts != tagsReadLater) {
        m_tagsOfCurrentTexts = tagsReadLater;
        m_numberOfCurrentTexts = numberOfTexts(tagsReadLater);
    }
    auto pack = [](uint64_t high, unsigned low) { return high << 32 | low; };
    auto entry = m_outcomes.add({ pack(*m_numberOfCurrentTexts, job.value / 64), pack(part, 2 * job.index + job.isInEmptyIteration) }, Outcomes { });
    m_table.addSteps(entry.isNewEntry ? stepsPerNewEntry : stepsPerLookup);
    if (entry.isNewEntry)
        m_sizeOfMaps += bytesPerEntry;
    return entry.iterator->value;
}

std::optional<unsigned> LinearBacktracker::consumeBackReference(const LinearInstruction& instruction, MatchDirection direction, unsigned position)
{
    int begin = m_tags[instruction.operand];
    int end = m_tags[instruction.operand + 1];
    if (begin < 0 || end < 0)
        return position;
    unsigned length = end - begin;
    if (length > (direction == Forward ? m_subject.length() - position : position))
        return std::nullopt;
    unsigned nextPosition = direction == Forward ? position + length : position - length;
    if (m_pattern.splitsPair(m_subject, nextPosition))
        return std::nullopt;

    auto characterAt = [&](unsigned index) -> char32_t {
        return m_pattern.splitsPair(m_subject, index + 1) ? U16_GET_SUPPLEMENTARY(m_subject[index], m_subject[index + 1]) : m_subject[index];
    };
    for (unsigned i = 0; i < length;) {
        m_table.addSteps(2);
        char32_t expected = characterAt(begin + i);
        char32_t actual = characterAt(std::min(position, nextPosition) + i);
        if (expected != actual && !(instruction.ignoresCase && areCanonicallyEquivalent(expected, actual, m_pattern.isUnicode ? CanonicalMode::Unicode : CanonicalMode::UCS2)))
            return std::nullopt;
        i += U16_LENGTH(expected);
    }
    return nextPosition;
}

// The thread is always live, so what the table knows for certain is not tested again. Of its jobs, a match leaves only those that restore tags.
JSRegExpResult LinearBacktracker::run(unsigned part, unsigned position)
{
    using Op = LinearInstruction::Op;

    const LinearProgram& program = m_pattern.program(part);
    const size_t firstJob = m_jobs.size();
    auto keepsCaptures = [&](unsigned part) { return part == m_pattern.indexOfBody() || m_pattern.lookarounds[part].endTag; };
    auto isLive = [&](unsigned pc) { return m_table.isLive(m_subject, part, pc, position); };
    auto opensReferencedGroup = [&](const LinearInstruction& instruction) {
        return instruction.op == Op::Save && instruction.operand % 2 == (program.direction == Backward) && m_pattern.referencedGroups.get(instruction.operand / 2);
    };
    auto setTags = [&](unsigned begin, unsigned end, int value) {
        m_table.addSteps(end - begin);
        for (unsigned tag = begin; tag < end; ++tag)
            setTag(tag, value);
    };

    unsigned pc = program.start;
    bool goesOn = true;
    bool isInEmptyIteration = false;
    bool hasMatched = false;
    // Only behind an instruction where paths join can a thread repeat another. It looks at the next Split, or before it opens a referenced
    // group: in there each attempt has a text of its own.
    bool hasJoined = false;
    while (true) {
        m_table.addSteps(stepsPerInstruction);
        if (m_isOutOfMemory || m_table.steps() > m_maxSteps) [[unlikely]]
            return m_isOutOfMemory ? JSRegExpResult::ErrorNoMemory : JSRegExpResult::ErrorHitLimit;

        if (!goesOn) {
            if (m_jobs.size() == firstJob)
                return hasMatched ? JSRegExpResult::Match : JSRegExpResult::NoMatch;
            Job job = m_jobs.takeLast();
            if (job.kind == Job::Kind::RestoreTag)
                exchangeTag(job.index, job.value);
            else if (job.kind == Job::Kind::RememberOutcome) {
                auto& outcomes = outcomesOf(part, job);
                outcomes.known |= 1ULL << (job.value % 64);
                outcomes.matched |= static_cast<uint64_t>(hasMatched) << (job.value % 64);
            } else if (!hasMatched) {
                pc = job.index;
                position = job.value;
                isInEmptyIteration = job.isInEmptyIteration;
                hasJoined = false;
                goesOn = true;
            }
            continue;
        }

        auto& instruction = program.instructions[pc];
        unsigned next = instruction.next;
        hasJoined |= program.predecessorsOf(pc).size() + (pc == program.start) > 1;
        if (hasJoined && (instruction.op == Op::Split || opensReferencedGroup(instruction))) {
            hasJoined = false;
            Job job { Job::Kind::RememberOutcome, isInEmptyIteration, pc, position };
            if (auto& outcomes = outcomesOf(part, job); (outcomes.known >> (position % 64)) & 1) {
                ++m_hitCount;
                hasMatched = (outcomes.matched >> (position % 64)) & 1;
                goesOn = false;
                continue;
            }
            ++m_visitCount;
            push(job);
        }

        switch (instruction.op) {
        case Op::Match:
            if (keepsCaptures(part)) {
                m_jobs.removeAllMatching([](const Job& job) { return job.kind != Job::Kind::RestoreTag; }, firstJob);
                return JSRegExpResult::Match;
            }
            hasMatched = true;
            goesOn = false;
            break;
        case Op::Consume:
            position = m_pattern.advance(program.direction, m_subject, position);
            isInEmptyIteration = false;
            break;
        case Op::BackReference: {
            auto nextPosition = consumeBackReference(instruction, program.direction, position);
            isInEmptyIteration &= nextPosition == position;
            position = nextPosition.value_or(position);
            goesOn = nextPosition && isLive(next);
            break;
        }
        case Op::Split:
            if (!isLive(next))
                next = instruction.operand;
            else if (isLive(instruction.operand))
                push({ Job::Kind::Visit, isInEmptyIteration, instruction.operand, position });
            break;
        case Op::Save:
            setTags(instruction.operand, instruction.operand + 1, position);
            break;
        case Op::Clear:
            setTags(instruction.operand, instruction.endTag, -1);
            break;
        case Op::BeginIteration:
            isInEmptyIteration = true;
            break;
        case Op::EndIteration:
            goesOn = !isInEmptyIteration;
            break;
        case Op::PeekAhead:
        case Op::PeekBehind:
        case Op::WordBoundary:
            break;
        case Op::Lookaround:
            if (!m_pattern.program(instruction.operand).hasBackReferences) {
                // The table knows that it holds.
                if (keepsCaptures(instruction.operand) && !m_pattern.lookarounds[instruction.operand].canCaptureLast && !captureInLookaround(instruction.operand, position))
                    return JSRegExpResult::ErrorHitLimit;
            } else if (m_table.isStart(instruction.operand, position)) {
                JSRegExpResult result = run(instruction.operand, position);
                if (result != JSRegExpResult::Match && result != JSRegExpResult::NoMatch)
                    return result;
                goesOn = (result == JSRegExpResult::Match) != instruction.invert;
            }
            break;
        }
        pc = next;
    }
}

} } // namespace JSC::Yarr
