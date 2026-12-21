#include "config.h"
#include "YarrLinearBacktracker.h"

#include "Options.h"
#include "YarrCanonicalize.h"
#include <wtf/TZoneMallocInlines.h>

namespace JSC { namespace Yarr {

WTF_MAKE_TZONE_ALLOCATED_IMPL(LinearBacktracker);

static constexpr unsigned stepsPerInstruction = 2;
static constexpr unsigned stepsPerLookup = 4;
static constexpr unsigned stepsPerNewEntry = 16;
static constexpr unsigned noEntry = std::numeric_limits<unsigned>::max();
static constexpr unsigned maxLengthOfKey = 64;

// The words of a key, unless it is of a text. The tags that are read later follow.
namespace KeyWord {
enum : unsigned { KindAndPart, PC, Place, Count, Call, FirstTag };
constexpr unsigned partShift = 3;
}

static uint64_t maxSizeOfBacktracker()
{
    return static_cast<uint64_t>(Options::maxRegExpStackSize()) + Options::regExpLinearMemoryLimit();
}

static size_t bucketsForEntries(size_t entries)
{
    return std::bit_ceil(std::max<size_t>(4 * entries, 16));
}

LinearMemo::LinearMemo()
{
    rehash(bucketsForEntries(0));
}

static ALWAYS_INLINE unsigned hashOf(std::span<const unsigned> key)
{
    uint64_t hash = 0;
    for (unsigned word : key)
        hash = (hash + word) * 0x9e3779b97f4a7c15ULL;
    return hash >> 32;
}

ALWAYS_INLINE std::optional<unsigned> LinearMemo::find(std::span<const unsigned> key) const
{
    unsigned hash = hashOf(key);
    for (unsigned entry = m_lastEntryOfBucket[hash & (m_lastEntryOfBucket.size() - 1)]; entry != noEntry; entry = m_entries[entry].previousInBucket) {
        if (m_entries[entry].hash == hash && std::ranges::mismatch(key, wordsOf(entry)).in1 == key.end())
            return entry;
    }
    return std::nullopt;
}

std::optional<unsigned> LinearMemo::tryAdd(std::span<const unsigned> key, std::span<const unsigned> moreWords)
{
    auto tryReserve = [&](auto& vector, size_t needed) {
        if (needed <= vector.capacity() || !size()) [[likely]]
            return true;
        // What it has is there twice for a moment. The rest of its capacity is not touched.
        return sizeInBytes() + vector.sizeInBytes() <= maxSizeOfBacktracker() && vector.tryReserveCapacity(std::max(needed, 2 * vector.capacity()));
    };
    if (!tryReserve(m_entries, size() + 1) || !tryReserve(m_words, m_words.size() + key.size() + moreWords.size()))
        return std::nullopt;
    if (size() == m_lastEntryOfBucket.size()) {
        if (!tryReserve(m_lastEntryOfBucket, bucketsForEntries(size())))
            return std::nullopt;
        rehash(bucketsForEntries(size()));
    }
    m_entries.append({ { }, static_cast<unsigned>(m_words.size()), static_cast<unsigned>(key.size() + moreWords.size()), hashOf(key), noEntry });
    m_words.append(key);
    m_words.append(moreWords);
    link(size() - 1);
    return size() - 1;
}

void LinearMemo::link(unsigned entry)
{
    m_entries[entry].previousInBucket = std::exchange(m_lastEntryOfBucket[m_entries[entry].hash & (m_lastEntryOfBucket.size() - 1)], entry);
}

void LinearMemo::rehash(size_t buckets)
{
    m_lastEntryOfBucket.fill(noEntry, buckets);
    for (unsigned entry = 0; entry < size(); ++entry)
        link(entry);
}

Vector<unsigned> LinearMemo::keepOnly(const BitVector& entries)
{
    Vector<unsigned> numbers(FillWith { }, size(), noEntry);
    unsigned entryCount = 0;
    unsigned wordCount = 0;
    for (size_t entry : entries) {
        memmoveSpan(m_words.mutableSpan().subspan(wordCount), wordsOf(entry));
        m_entries[entry].firstWord = wordCount;
        wordCount += m_entries[entry].wordCount;
        m_entries[entryCount] = m_entries[entry];
        numbers[entry] = entryCount++;
    }
    m_entries.shrink(entryCount);
    m_words.shrink(wordCount);
    rehash(std::min(bucketsForEntries(size()), m_lastEntryOfBucket.size()));
    return numbers;
}

LinearBacktracker::LinearBacktracker(const LinearPattern& pattern, LinearTable& table)
    : m_pattern(pattern)
    , m_table(table)
    , m_maxSizeOfMemo(Options::regExpLinearMemoryLimit() / 2)
{
    for (unsigned group : pattern.referencedGroups)
        m_referencedGroups.append({ 2 * group });
    m_key.grow(KeyWord::FirstTag + 2 * m_referencedGroups.size());
}

size_t LinearBacktracker::estimatedSizeInBytes() const
{
    return sizeof(*this) + m_memo.estimatedSizeInBytes() + capacityInBytes(m_referencedGroups, m_key, m_outerCalls, m_results, m_tags, m_tagsOfLookaround, m_jobs);
}

ALWAYS_INLINE void LinearBacktracker::push(Job job)
{
    if (m_jobs.size() == m_jobs.capacity()) [[unlikely]] {
        size_t capacity = std::min<size_t>(2 * m_jobs.capacity(), Options::maxRegExpStackSize() / sizeof(Job));
        m_isOutOfMemory |= capacity <= m_jobs.size() || !m_jobs.tryReserveCapacity(capacity);
        if (m_isOutOfMemory)
            return;
    }
    m_jobs.append(job);
}

ALWAYS_INLINE void LinearBacktracker::push(const Thread& thread)
{
    push({ Job::Kind::Visit, thread.isInEmptyIteration, thread.pc, thread.position, thread.count });
}

ALWAYS_INLINE void LinearBacktracker::setTag(unsigned tag, int value)
{
    if (m_tags[tag] != value)
        push({ .kind = Job::Kind::RestoreTag, .index = tag, .value = static_cast<unsigned>(std::exchange(m_tags[tag], value)) });
}

unsigned LinearBacktracker::addEntry(std::span<const unsigned> key, std::span<const unsigned> moreWords)
{
    m_table.addSteps(stepsPerNewEntry);
    if (auto entry = m_memo.tryAdd(key, moreWords)) [[likely]] {
        m_needsRoom = m_memo.sizeInBytes() > m_maxSizeOfMemo;
        return *entry;
    }

    // This is the last instruction that runs, so any entry without outcomes will do.
    m_isOutOfMemory = true;
    m_memo[0] = { };
    return 0;
}

ALWAYS_INLINE unsigned LinearBacktracker::ensureEntry(std::span<const unsigned> key)
{
    m_table.addSteps(stepsPerLookup + key.size() / 2);
    if (auto entry = m_memo.find(key))
        return *entry;
    return addEntry(key);
}

// Its outcomes tell where the text was met first, and that it was. Long ones share an entry if they have the same length and the same ends.
unsigned LinearBacktracker::entryOfText(unsigned begin, unsigned length)
{
    constexpr unsigned lengthOfEnd = 4;
    std::array<unsigned, 2 + maxLengthOfKey / 2> key { static_cast<unsigned>(KeyKind::Text), length };
    unsigned units = length <= maxLengthOfKey ? length : 2 * lengthOfEnd;
    for (unsigned i = 0; i < units; ++i) {
        char16_t unit = m_subject[begin + i + (i < lengthOfEnd ? 0 : length - units)];
        key[2 + i / 2] = key[2 + i / 2] << 16 | (m_pattern.allBackReferencesIgnoreCase ? toASCIILower(unit) : unit);
    }
    unsigned entry = ensureEntry(std::span { key }.first(2 + (units + 1) / 2));
    if (!m_memo[entry].matched)
        m_memo[entry] = { begin, true };
    return entry;
}

// To a reference an empty text is as none.
ALWAYS_INLINE void LinearBacktracker::findFirstBounds(ReferencedGroup& group)
{
    int begin = m_tags[group.firstTag];
    int end = m_tags[group.firstTag + 1];
    if (group.bounds[0] == begin && group.bounds[1] == end)
        return;
    group.bounds = { begin, end };
    group.firstBounds = group.bounds;
    if (begin == end)
        group.firstBounds = { -1, -1 };
    else if (begin >= 0 && end > begin) {
        unsigned length = end - begin;
        int firstBegin = m_memo[entryOfText(begin, length)].failed;
        if (firstBegin != begin && !m_isOutOfMemory && (length <= maxLengthOfKey || hasSameText(begin, firstBegin, length, false)))
            group.firstBounds = { firstBegin, firstBegin + (end - begin) };
    }
}

// The same values mean the same texts. A group that is about to change is told by the bound that stays.
ALWAYS_INLINE void LinearBacktracker::forEachTagReadLater(unsigned part, unsigned pc, const Invocable<void(unsigned, int)> auto& functor)
{
    uint64_t tags = m_pattern.program(part).tagsReadLater[pc];
    for (auto& group : m_referencedGroups) {
        if ((tags & 3) == 3) {
            findFirstBounds(group);
            functor(group.firstTag, group.firstBounds[0]);
            functor(group.firstTag + 1, group.firstBounds[1]);
        } else if (tags & 3) {
            unsigned tag = group.firstTag + !(tags & 1);
            functor(tag, m_tags[tag]);
        }
        tags = tags >> 2 | 3ULL << 62;
    }
}

ALWAYS_INLINE std::span<const unsigned> LinearBacktracker::makeKey(KeyKind kind, unsigned part, unsigned pc, unsigned place, unsigned count, unsigned call)
{
    auto key = m_key.mutableSpan();
    key[KeyWord::KindAndPart] = static_cast<unsigned>(kind) | part << KeyWord::partShift;
    key[KeyWord::PC] = pc;
    key[KeyWord::Place] = place;
    key[KeyWord::Count] = count;
    key[KeyWord::Call] = call;
    size_t size = KeyWord::FirstTag;
    forEachTagReadLater(part, pc, [&](unsigned, int value) ALWAYS_INLINE_LAMBDA { key[size++] = value; });
    return key.first(size);
}

unsigned LinearBacktracker::ensureEntry(KeyKind kind, unsigned pc, unsigned place, unsigned count)
{
    return ensureEntry(makeKey(kind, m_call.part, pc, place, count, m_call.number));
}

// Forgets what it has learned with other texts than the thread has now, or had before it set more groups. Each iteration clears the groups
// in it, so a thread cannot go round a loop without coming back to those. That is why the time stays polynomial.
NEVER_INLINE void LinearBacktracker::makeRoom()
{
    BitVector kept(m_memo.size());
    for (auto& group : m_referencedGroups) {
        findFirstBounds(group);
        if (auto [begin, end] = group.firstBounds; begin >= 0 && end > begin)
            kept.set(entryOfText(begin, end - begin));
    }
    for (auto& job : m_jobs) {
        if (job.hasEntry())
            kept.set(job.index);
    }
    auto calls = m_outerCalls.map([](auto& call) { return call.number; });
    calls.append(m_call.number);
    std::ranges::sort(calls);

    // It also forgets what lies before the attempt, but only once: a lookbehind can be at work there.
    unsigned start = std::exchange(m_startWhenRoomWasMade, m_tags[0]) == m_tags[0] ? 0 : m_tags[0];
    for (unsigned entry = 0; entry < m_memo.size(); ++entry) {
        auto key = m_memo.wordsOf(entry);
        auto kind = static_cast<KeyKind>(key[KeyWord::KindAndPart] % (1 << KeyWord::partShift));
        if (kind == KeyKind::Text)
            continue;
        unsigned part = key[KeyWord::KindAndPart] >> KeyWord::partShift;
        unsigned position = kind == KeyKind::Rank || kind == KeyKind::Results ? key[KeyWord::Place] : m_table.indexOf(part, key[KeyWord::Place] * LinearTable::blockSize);
        bool isCurrent = position + LinearTable::blockSize > start && std::ranges::binary_search(calls, key[KeyWord::Call]);
        size_t word = KeyWord::FirstTag;
        forEachTagReadLater(part, key[KeyWord::PC], [&](unsigned tag, int value) {
            int valueInKey = key[word++];
            isCurrent &= valueInKey == value || valueInKey == m_tags[tag] || valueInKey < 0;
        });
        if (isCurrent)
            kept.set(entry);
    }

    auto numbers = m_memo.keepOnly(kept);
    for (auto& job : m_jobs) {
        if (job.hasEntry())
            job.index = numbers[job.index];
    }
    m_needsRoom = false;
    m_maxSizeOfMemo = std::max<size_t>(Options::regExpLinearMemoryLimit() / 2, 2 * m_memo.sizeInBytes() + m_jobs.size());
}

// If it is not, it ends as the one before it did.
ALWAYS_INLINE bool LinearBacktracker::isNewThread()
{
    // Where the table is exact nothing fails but an empty iteration, so it needs no way back from here.
    if (m_pattern.body.kind != LinearProgram::Kind::Relaxed && !m_thread.isInEmptyIteration && m_outerCalls.isEmpty()) {
        m_jobs.shrink(0);
        return true;
    }

    unsigned index = m_table.indexOf(m_call.part, m_thread.position);
    uint64_t bit = 1ULL << (index % LinearTable::blockSize);
    unsigned entry = ensureEntry(m_thread.isInEmptyIteration ? KeyKind::PositionsInEmptyIteration : KeyKind::Positions, m_thread.pc, index / LinearTable::blockSize, m_thread.count);
    if (m_memo[entry].failed & bit)
        return false;
    if ((m_memo[entry].matched & bit) && m_call.results == Results::None) {
        m_call.hasMatched = true;
        return false;
    }
    // A loop that has no choice to make takes one job for all the positions of an entry.
    if (m_jobs.size() > m_call.firstJob && m_jobs.last().kind == Job::Kind::RememberPositions && m_jobs.last().index == entry)
        m_jobs.last().value |= bit;
    else
        push({ .kind = Job::Kind::RememberPositions, .index = entry, .value = bit });
    return true;
}

// Leaves jobs for the live ends of a run in the block of the thread, and for the rest of the run.
void LinearBacktracker::scanRun(unsigned pc, unsigned limit)
{
    auto& split = m_call.program->instructions[pc];
    unsigned index = m_table.indexOf(m_call.part, m_thread.position);
    unsigned block = index / LinearTable::blockSize;
    uint64_t bit = 1ULL << (index % LinearTable::blockSize);
    auto words = m_table.wordsOf(m_subject, m_call.part, block);
    auto positionOf = [&](uint64_t bits) { return m_table.indexOf(m_call.part, block * LinearTable::blockSize + std::countr_zero(bits)); };

    uint64_t stops = ~words[split.bodyOfRun()] & (2 * bit - 1);
    uint64_t reached = (2 * bit - std::bit_floor(stops | 1)) & words[LinearProgram::matchPC];
    unsigned length = std::popcount(reached);
    for (unsigned i = length - 1; i > limit; --i)
        reached &= reached - 1;
    uint64_t ends = reached & words[split.exitOfRun()];

    size_t firstJob = m_jobs.size();
    if (m_thread.isInEmptyIteration && (ends & bit)) {
        push(Thread { split.exitOfRun(), m_thread.position, m_thread.count, true });
        ends &= ~bit;
    }
    if (hasOneBitSet(ends))
        push(Thread { split.exitOfRun(), positionOf(ends), m_thread.count });
    else if (ends)
        push({ .kind = Job::Kind::TakeEndOfRun, .pc = pc, .index = ensureEntry(KeyKind::Positions, split.exitOfRun(), block, m_thread.count), .value = ends });
    if (!stops && length <= limit) {
        unsigned position = m_pattern.advance(m_call.program->direction, m_subject, positionOf(reached));
        if (limit == quantifyInfinite)
            push(Thread { pc, position, m_thread.count });
        else
            push({ .kind = Job::Kind::ContinueRun, .pc = pc, .index = position, .value = static_cast<uint64_t>(limit - length) << 32 | m_thread.count });
    }
    if (split.next == split.exitOfRun())
        std::ranges::reverse(m_jobs.mutableSpan().subspan(firstJob));
    m_table.addSteps(2 * stepsPerInstruction);
}

// An optional iteration that has failed with some iterations left fails with fewer, and its rank grows with their number.
bool LinearBacktracker::beginRankedIteration(unsigned rank, const Thread& highest, unsigned countAround)
{
    unsigned entry = ensureEntry(KeyKind::Rank, highest.pc, m_thread.position, countAround);
    auto& [highestRankFailed, hasHadTrial] = m_memo[entry];
    if (highestRankFailed >= rank)
        return false;
    push({ .kind = Job::Kind::RememberRank, .index = entry, .value = rank });
    bool isHighest = m_thread.pc == highest.pc && m_thread.count == highest.count;
    m_thread.pc = m_call.program->instructions[m_thread.pc].next;
    // It could come back with one more each time. So it tries with all, and goes on only if that matches.
    constexpr size_t maxDepthOfEarlyTrials = 1 << 16;
    bool expectsToFail = highestRankFailed || (m_lastTrialHasFailed && !countAround && m_outerCalls.size() < maxDepthOfEarlyTrials);
    if (expectsToFail && !isHighest && !m_call.number && !std::exchange(hasHadTrial, true))
        enter(m_call.part, 0, Results::None, highest);
    return true;
}

bool LinearBacktracker::repeat(const LinearInstruction& instruction)
{
    auto& loop = m_call.program->counts[instruction.secondOperand];
    auto [pc, position, count, isInEmptyIteration] = m_thread;
    if (count > loop.min && isInEmptyIteration)
        return false;

    Thread iteration { instruction.next, position, count + (loop.max != quantifyInfinite || count <= loop.min), isInEmptyIteration };
    Thread exit { instruction.operand, position, 0, isInEmptyIteration };
    bool canIterate = count < loop.max && isLive(iteration.pc, position);
    bool canExit = count >= loop.min && isLive(exit.pc, position);
    if (canIterate && canExit)
        push(loop.isGreedy ? exit : iteration);
    m_thread = canIterate && (loop.isGreedy || !canExit) ? iteration : exit;
    return canIterate || canExit;
}

bool LinearBacktracker::hasSameText(unsigned first, unsigned second, unsigned length, bool ignoresCase)
{
    auto characterAt = [&](unsigned index) -> char32_t {
        return m_pattern.splitsPair(m_subject, index + 1) ? U16_GET_SUPPLEMENTARY(m_subject[index], m_subject[index + 1]) : m_subject[index];
    };
    if (length && !ignoresCase && m_subject[first] != m_subject[second])
        return false;
    for (unsigned i = 0; i < length;) {
        // It pays for what it may read, which is not much more than it has to.
        unsigned end = i + std::min(length - i, 256 + i);
        end += m_pattern.splitsPair(m_subject, first + end);
        m_table.addSteps(2 + (end - i) / 64);
        auto hasSameUnits = [&](auto units) { return equalSpans(units.subspan(first + i, end - i), units.subspan(second + i, end - i)); };
        if (m_subject.is8Bit() ? hasSameUnits(m_subject.span8()) : hasSameUnits(m_subject.span16()))
            i = end;
        else if (!ignoresCase)
            return false;
        while (i < end) {
            m_table.addSteps(2);
            char32_t expected = characterAt(first + i);
            char32_t actual = characterAt(second + i);
            if (expected != actual && !areCanonicallyEquivalent(expected, actual, m_pattern.isUnicode ? CanonicalMode::Unicode : CanonicalMode::UCS2))
                return false;
            i += U16_LENGTH(expected);
        }
    }
    return true;
}

ALWAYS_INLINE bool LinearBacktracker::consumeBackReference(const LinearInstruction& instruction)
{
    bool isForward = m_call.program->direction == Forward;
    unsigned position = m_thread.position;
    int begin = m_tags[instruction.operand];
    int end = m_tags[instruction.operand + 1];
    unsigned length = begin < 0 || end < 0 ? 0 : end - begin;
    if (length > (isForward ? m_subject.length() - position : position))
        return false;
    m_thread.position = isForward ? position + length : position - length;
    m_thread.isInEmptyIteration &= !length;
    return !m_pattern.splitsPair(m_subject, m_thread.position) && isLive(instruction.next, m_thread.position) && hasSameText(begin, std::min(position, m_thread.position), length, instruction.ignoresCase);
}

// For a plain lookaround that holds. The table remembers where its paths meet, so that the same text is not read again for each attempt.
bool LinearBacktracker::captureInLookaround(unsigned index)
{
    auto& lookaround = m_pattern.lookarounds[index];
    m_tagsOfLookaround.grow(m_pattern.tagCount);
    if (m_capturesOfLookaround.isEmpty())
        m_capturesOfLookaround.add(index, m_thread.position);
    if (!m_table.retrace(m_subject, m_capturesOfLookaround, m_tagsOfLookaround.mutableSpan(), m_maxSteps))
        return false;
    m_table.addSteps(lookaround.endTag - lookaround.firstTag);
    for (unsigned tag = lookaround.firstTag; tag < lookaround.endTag; ++tag)
        setTag(tag, m_tagsOfLookaround[tag]);
    return true;
}

std::pair<unsigned, unsigned> LinearBacktracker::tagsOfResults(const LinearInstruction& instruction, const LinearProgram& program) const
{
    auto tagsOf = [](auto& callee) { return std::pair { callee.firstTag, callee.endTag }; };
    return instruction.op == LinearInstruction::Op::Lookaround ? tagsOf(m_pattern.lookarounds[instruction.operand]) : tagsOf(program.counts[instruction.secondOperand]);
}

std::span<const unsigned> LinearBacktracker::keyOfResults(const LinearInstruction& instruction, Results results)
{
    m_table.addSteps(2 * stepsPerLookup + m_referencedGroups.size());
    bool isLookaround = instruction.op == LinearInstruction::Op::Lookaround;
    return makeKey(KeyKind::Results, isLookaround ? instruction.operand : m_call.part, isLookaround ? m_pattern.program(instruction.operand).start : m_thread.pc, m_thread.position, results == Results::All, 0);
}

void LinearBacktracker::enter(unsigned part, unsigned number, Results results, const Thread& thread)
{
    m_isOutOfMemory |= !m_outerCalls.tryAppend(m_call);
    m_call = { &m_pattern.program(part), part, number, static_cast<unsigned>(m_jobs.size()), static_cast<unsigned>(m_results.size()), std::exchange(m_thread, thread), results };
}

bool LinearBacktracker::call(const LinearInstruction& instruction, Results results)
{
    if (results != Results::None) {
        auto key = keyOfResults(instruction, results);
        if (auto entry = m_memo.find(key))
            return takeResult(*entry, key.size());
    }

    if (instruction.op == LinearInstruction::Op::BeginCount) {
        m_isOutOfMemory |= !++m_numberOfLastCall;
        enter(m_call.part, m_numberOfLastCall, results, { instruction.next, m_thread.position, 1 });
    } else
        enter(instruction.operand, 0, results, { m_pattern.program(instruction.operand).start, m_thread.position });
    return true;
}

void LinearBacktracker::addResult()
{
    auto& program = *m_outerCalls.last().program;
    auto [firstTag, endTag] = tagsOfResults(program.instructions[m_call.caller.pc], program);
    m_table.addSteps(endTag - firstTag);
    m_isOutOfMemory |= !m_results.tryAppend(m_thread.position) || !m_results.tryAppend(m_tags.subspan(firstTag, endTag - firstTag));
}

// No job of the call is left, so the tags are as they were.
bool LinearBacktracker::returnFromCall()
{
    Call callee = std::exchange(m_call, m_outerCalls.takeLast());
    m_thread = callee.caller;
    if (callee.results == Results::None && callee.part == m_call.part) {
        m_lastTrialHasFailed = !callee.hasMatched;
        return callee.hasMatched;
    }
    auto& instruction = m_call.program->instructions[m_thread.pc];
    if (callee.results == Results::None) {
        m_thread.pc = instruction.next;
        return callee.hasMatched != instruction.invert;
    }

    auto key = keyOfResults(instruction, callee.results);
    unsigned entry = addEntry(key, m_results.subspan(callee.firstResult));
    m_results.shrink(callee.firstResult);
    return !m_isOutOfMemory && takeResult(entry, key.size());
}

// For a thread at the instruction that calls.
bool LinearBacktracker::takeResult(unsigned entry, unsigned offset)
{
    auto words = m_memo.wordsOf(entry);
    if (offset == words.size())
        return false;
    auto& instruction = m_call.program->instructions[m_thread.pc];
    auto [firstTag, endTag] = tagsOfResults(instruction, *m_call.program);
    if (uint64_t nextOffset = offset + 1 + endTag - firstTag; nextOffset < words.size())
        push({ Job::Kind::TakeResult, m_thread.isInEmptyIteration, m_thread.pc, entry, nextOffset << 32 | m_thread.count });
    m_table.addSteps(endTag - firstTag);
    for (unsigned tag = firstTag; tag < endTag; ++tag)
        setTag(tag, words[offset + 1 + tag - firstTag]);

    m_thread.pc = instruction.next;
    if (instruction.op == LinearInstruction::Op::BeginCount) {
        m_thread.pc = m_call.program->instructions[m_call.program->counts[instruction.secondOperand].endPC].next;
        m_thread.position = words[offset];
        m_thread.isInEmptyIteration &= words[offset] == words[KeyWord::Place];
    }
    return true;
}

// Does the last job, and tells whether there is a thread to go on with.
ALWAYS_INLINE bool LinearBacktracker::resume()
{
    Job job = m_jobs.takeLast();
    if (job.kind == Job::Kind::RestoreTag) {
        m_tags[job.index] = job.value;
        return false;
    }
    if (job.kind == Job::Kind::RememberPositions) {
        (m_call.hasMatched ? m_memo[job.index].matched : m_memo[job.index].failed) |= job.value;
        return false;
    }
    if (m_call.hasMatched)
        return false;

    m_thread = { job.pc, job.index, static_cast<unsigned>(job.value), !!job.isInEmptyIteration };
    switch (job.kind) {
    case Job::Kind::Visit:
        return true;
    case Job::Kind::CallForAllEnds:
        return call(m_call.program->instructions[job.pc], Results::All);
    case Job::Kind::ContinueRun:
        scanRun(job.pc, job.value >> 32);
        return false;
    case Job::Kind::TakeEndOfRun: {
        job.value &= ~m_memo[job.index].failed;
        if (!job.value)
            return false;
        auto& split = m_call.program->instructions[job.pc];
        unsigned bit = split.next == split.bodyOfRun() ? std::countr_zero(job.value) : 63 - std::countl_zero(job.value);
        auto key = m_memo.wordsOf(job.index);
        m_thread = { split.exitOfRun(), m_table.indexOf(m_call.part, key[KeyWord::Place] * LinearTable::blockSize + bit), key[KeyWord::Count] };
        if (job.value &= ~(1ULL << bit))
            push(job);
        return true;
    }
    case Job::Kind::TakeResult:
        return takeResult(job.index, job.value >> 32);
    case Job::Kind::RememberRank:
        m_memo[job.index].failed = std::max(m_memo[job.index].failed, job.value);
        return false;
    case Job::Kind::RestoreTag:
    case Job::Kind::RememberPositions:
        break;
    }
    RELEASE_ASSERT_NOT_REACHED();
}

// Whether the thread goes on. It is always live, so what the table knows for certain is not tested again.
ALWAYS_INLINE bool LinearBacktracker::execute()
{
    using Op = LinearInstruction::Op;

    auto& program = *m_call.program;
    auto& [pc, position, count, isInEmptyIteration] = m_thread;
    auto& instruction = program.instructions[pc];
    if (instruction.isRemembered && m_capturesOfLookaround.isEmpty() && !isNewThread())
        return false;

    switch (instruction.op) {
    case Op::Match:
        if (m_call.results != Results::None && !m_outerCalls.isEmpty())
            addResult();
        m_call.hasMatched = true;
        return false;
    case Op::Consume:
        position = m_pattern.advance(program.direction, m_subject, position);
        isInEmptyIteration = false;
        break;
    case Op::FixedRun:
        position = m_table.advance(m_subject, m_call.part, position, program.lengthsOfRuns[instruction.secondOperand]);
        isInEmptyIteration = false;
        break;
    case Op::BackReference:
        if (!consumeBackReference(instruction))
            return false;
        break;
    case Op::Split:
        if (instruction.isRun) {
            scanRun(pc, quantifyInfinite);
            return false;
        }
        if (!isLive(instruction.next, position)) {
            pc = instruction.operand;
            return true;
        }
        if (isLive(instruction.operand, position))
            push(Thread { instruction.operand, position, count, isInEmptyIteration });
        break;
    case Op::LimitRun:
        scanRun(instruction.next, program.limitsOfRuns[instruction.secondOperand]);
        return false;
    case Op::Save:
        setTag(instruction.operand, position);
        break;
    case Op::Clear:
        m_table.addSteps((instruction.secondOperand - instruction.operand) / 2);
        for (unsigned tag = instruction.operand; tag < instruction.secondOperand; ++tag)
            setTag(tag, -1);
        break;
    case Op::BeginIteration:
        isInEmptyIteration = true;
        if (instruction.operand)
            return beginRankedIteration(pc, { instruction.operand, position, count }, count);
        break;
    case Op::EndIteration:
        if (isInEmptyIteration)
            return false;
        break;
    case Op::BeginCount:
        if (program.counts[instruction.secondOperand].isNested) {
            // The first end is often the right one, and the others can take far longer to find.
            push({ Job::Kind::CallForAllEnds, isInEmptyIteration, pc, position, count });
            return m_call.results != Results::All && call(instruction, Results::First);
        }
        count = 1;
        break;
    case Op::CountIteration: {
        auto& loop = program.counts[instruction.secondOperand];
        isInEmptyIteration |= count > loop.min;
        if (count > loop.min && loop.max != quantifyInfinite)
            return beginRankedIteration(loop.max - count + 1, { pc, position, loop.min + 1 }, 0);
        break;
    }
    case Op::Repeat:
        return repeat(instruction);
    case Op::EndCount:
        if (!m_call.number)
            break;
        addResult();
        m_call.hasMatched = m_call.results == Results::First;
        return false;
    case Op::PeekAhead:
    case Op::PeekBehind:
    case Op::WordBoundary:
        break;
    case Op::Lookaround: {
        auto& lookaround = m_pattern.lookarounds[instruction.operand];
        if (lookaround.body.kind == LinearProgram::Kind::Plain) {
            // If that is out of steps, the thread goes on by beginning this instruction again.
            if (lookaround.endTag && !lookaround.canCaptureLast && !captureInLookaround(instruction.operand))
                return true;
        } else if ((lookaround.endTag || lookaround.body.kind == LinearProgram::Kind::Relaxed) && m_table.isStart(instruction.operand, position))
            return call(instruction, lookaround.endTag ? Results::First : Results::None);
        break;
    }
    }
    pc = instruction.next;
    return true;
}

JSRegExpResult LinearBacktracker::run()
{
    for (; ; m_table.addSteps(stepsPerInstruction)) {
        if (m_needsRoom && !m_isOutOfMemory) [[unlikely]]
            makeRoom();
        if (m_isOutOfMemory) [[unlikely]]
            return JSRegExpResult::ErrorNoMemory;
        if (m_table.steps() >= m_maxSteps) [[unlikely]]
            return JSRegExpResult::ErrorHitLimit;

        if (m_goesOn)
            m_goesOn = execute();
        else if (m_call.hasMatched && m_outerCalls.isEmpty())
            return JSRegExpResult::Match;
        else if (m_jobs.size() > m_call.firstJob)
            m_goesOn = resume();
        else if (!m_outerCalls.isEmpty())
            m_goesOn = returnFromCall();
        else
            return JSRegExpResult::NoMatch;
    }
}

JSRegExpResult LinearBacktracker::search(StringView subject, std::optional<unsigned> start, std::span<int> output, int64_t maxSteps)
{
    auto beginAttempt = [&](unsigned from) {
        auto position = m_table.findStartOfMatch(from);
        if (!position)
            return false;
        m_tags[0] = *position;
        m_thread = { m_pattern.body.start, *position };
        m_goesOn = true;
        return true;
    };
    if (start) {
        m_tags.fill(-1, m_pattern.tagCount);
        m_capturesOfLookaround.clear();
        m_jobs.clear();
        m_results.clear();
        m_outerCalls.shrink(0);
        m_call = { &m_pattern.body, m_pattern.indexOfBody() };
        if (!beginAttempt(*start))
            return JSRegExpResult::NoMatch;
    }

    m_subject = subject;
    m_maxSteps = maxSteps;
    m_isOutOfMemory |= m_memo.sizeInBytes() + capacityInBytes(m_outerCalls, m_results, m_jobs) > maxSizeOfBacktracker();
    JSRegExpResult result;
    do
        result = run();
    while (result == JSRegExpResult::NoMatch && !m_pattern.triesOneStart && beginAttempt(m_tags[0] + 1));
    m_subject = { };

    if (result == JSRegExpResult::Match)
        memcpySpan(output, m_tags.subspan(0, std::min(m_tags.size(), output.size())));
    if (result != JSRegExpResult::ErrorHitLimit)
        m_jobs.clear();
    return result;
}

} } // namespace JSC::Yarr
