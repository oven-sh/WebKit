#include "config.h"
#include "YarrLinearTable.h"

#include "Options.h"
#include <wtf/MathExtras.h>
#include <wtf/TZoneMallocInlines.h>

namespace JSC { namespace Yarr {

WTF_MAKE_TZONE_ALLOCATED_IMPL(LinearTable);

static size_t wordsForInstructionsOf(const LinearProgram& program)
{
    return (program.instructions.size() + 63) / 64;
}

static uint64_t leastStepsPerBlock(size_t programs, size_t instructions)
{
    return 128 * programs + instructions / 8;
}

int64_t LinearTable::leastStepsToFill(const LinearPattern& pattern, unsigned length)
{
    constexpr int64_t stepsToCreate = 2048;
    return stepsToCreate + (length / blockSize + 1) * leastStepsPerBlock(pattern.programCount(), pattern.instructionCount);
}

LinearTable::LinearTable(const LinearPattern& pattern, unsigned length)
    : m_pattern(pattern)
    , m_blockCount(length / blockSize + 1)
    , m_parts(pattern.programCount(), [&](size_t index) { return Part { pattern.program(index) }; })
    , m_positionsBeforeSymbol(FillWith { }, pattern.alphabet.size(), 0)
    , m_stampAndPositionsOfSet(FillWith { }, pattern.sets.size(), { 0, 0 })
    , m_stampOfInstruction(FillWith { }, pattern.instructionCount, 0)
{
}

void LinearTable::Part::forEachVectorOfCarries(const auto& functor)
{
    functor(carries, wordsForInstructionsOf(program));
    if (!program.limitsOfRuns.isEmpty())
        functor(reachesOfRuns, program.limitsOfRuns.size());
    if (!program.lengthsOfRuns.isEmpty()) {
        functor(membersOfRuns, program.lengthsOfRuns.size());
        functor(endsOfRuns, program.lengthsOfRuns.size());
        functor(boundariesBefore, 1);
    }
}

std::unique_ptr<LinearTable> LinearTable::tryCreate(const LinearPattern& pattern, unsigned length)
{
    std::unique_ptr<LinearTable> table { new LinearTable(pattern, length) };
    size_t blocks = table->m_blockCount;
    uint64_t bytesPerBlock = sizeof(uint64_t) * pattern.programCount();
    for (auto& part : table->m_parts)
        part.forEachVectorOfCarries([&](auto& vector, size_t size) { bytesPerBlock += size * sizeof(vector[0]); });
    if (bytesPerBlock * blocks > std::max<uint64_t>(Options::maxRegExpStackSize(), 2ULL * length))
        return nullptr;

    // LinearBacktracker goes back and forth where the table is not exact.
    size_t sizeOfCache = pattern.body.kind == LinearProgram::Kind::Relaxed ? 8ULL * Options::regExpLinearCacheSize() : Options::regExpLinearCacheSize();
    size_t blocksInCache = std::bit_floor(std::max<size_t>(sizeOfCache / sizeof(uint64_t) / pattern.instructionCount, 2));
    blocksInCache = std::min(blocksInCache, std::bit_ceil(blocks));

    for (auto& part : table->m_parts) {
        bool hasMemory = part.starts.tryReserveCapacity(blocks) && part.cache.tryGrow(blocksInCache * part.program.instructions.size());
        part.forEachVectorOfCarries([&](auto& vector, size_t size) {
            hasMemory = hasMemory && vector.tryReserveCapacity((blocks + 1) * size);
            if (hasMemory)
                vector.insertFill(0, 0, size);
        });
        if (!hasMemory)
            return nullptr;
        part.blockInCache.fill(blocks, blocksInCache);
    }
    return table;
}

size_t LinearTable::estimatedSizeInBytes() const
{
    size_t size = sizeof(*this) + m_sizeOfCrossings + capacityInBytes(m_parts, m_positionsBeforeSymbol, m_stampAndPositionsOfSet, m_path.tags, m_path.newCrossings, m_stampOfInstruction, m_choices, m_writes);
    for (auto& part : m_parts)
        size += capacityInBytes(part.starts, part.carries, part.reachesOfRuns, part.membersOfRuns, part.endsOfRuns, part.boundariesBefore, part.cache, part.blockInCache);
    return size;
}

bool LinearTable::fill(StringView subject, int64_t maxSteps)
{
    // A lookaround comes before the program that asks for it.
    for (auto& part : m_parts) {
        while (part.starts.size() < m_blockCount) {
            if (m_steps >= maxSteps)
                return false;
            part.forEachVectorOfCarries([](auto& vector, size_t size) { vector.insertFill(vector.size(), 0, size); });
            auto words = wordsOf(subject, part, part.starts.size());
            if (!part.boundariesBefore.isEmpty())
                part.boundariesBefore.last() = part.boundariesBefore[part.starts.size()] + std::popcount(m_boundaries);
            part.starts.append(words[part.program.start] & m_boundaries);
        }
    }
    return true;
}

// Both units of a surrogate pair have its symbol.
template<typename CharType>
void LinearTable::readBlock(std::span<const CharType> subject, const Part& part, unsigned block)
{
    ++m_stamp;
    while (!m_symbolsInBlock.isEmpty())
        m_positionsBeforeSymbol[m_symbolsInBlock.takeLast()] = 0;
    m_boundaries = std::numeric_limits<uint64_t>::max();

    const bool isForward = part.program.direction == Forward;
    auto symbolAhead = [&](unsigned position, uint64_t bit) ALWAYS_INLINE_LAMBDA {
        unsigned unit = isForward ? position : position - 1;
        if (unit >= subject.size()) [[unlikely]] {
            if (position > subject.size())
                m_boundaries &= ~bit;
            return m_pattern.alphabet.edgeSymbol();
        }
        char32_t character = subject[unit];
        if (U_IS_SURROGATE(character) && m_pattern.isUnicode) [[unlikely]] {
            U16_GET(subject, 0U, unit, subject.size(), character);
            if (m_pattern.splitsPair(subject, position))
                m_boundaries &= ~bit;
        }
        return m_pattern.alphabet.symbolOf(character);
    };

    unsigned position = indexOf(part, block * blockSize);
    for (uint64_t bit = 1; bit; bit <<= 1, position += isForward ? -1 : 1) {
        unsigned symbol = symbolAhead(position, bit);
        if (!std::exchange(m_positionsBeforeSymbol[symbol], m_positionsBeforeSymbol[symbol] | bit))
            m_symbolsInBlock.append(symbol);
    }
    m_symbolBehindBlock = symbolAhead(position, 0);
}

ALWAYS_INLINE uint64_t LinearTable::positionsBefore(unsigned set)
{
    auto& [stamp, positions] = m_stampAndPositionsOfSet[set];
    if (std::exchange(stamp, m_stamp) != m_stamp) {
        m_steps += 2 * m_symbolsInBlock.size();
        positions = 0;
        for (unsigned symbol : m_symbolsInBlock) {
            if (m_pattern.setContains(set, symbol))
                positions |= m_positionsBeforeSymbol[symbol];
        }
    }
    return positions;
}

uint64_t LinearTable::positionsBehind(unsigned set)
{
    return positionsBefore(set) >> 1 | static_cast<uint64_t>(m_pattern.setContains(set, m_symbolBehindBlock)) << 63;
}

uint64_t LinearTable::positionsOfLookaround(const Part& part, unsigned lookaround, unsigned block) const
{
    auto& other = m_parts[lookaround];
    if (other.program.direction == part.program.direction)
        return other.starts[block];
    uint64_t word = other.starts[m_blockCount - 1 - block];
    return static_cast<uint64_t>(reverseBits32(word)) << 32 | reverseBits32(word >> 32);
}

// Adds to `bits` the runs of `through` that continue one of them upward. The carry of an addition goes through a whole run at once.
static ALWAYS_INLINE uint64_t spread(uint64_t bits, uint64_t through)
{
    uint64_t seeds = (bits << 1) & through;
    return bits | seeds | (((through + seeds) ^ through) & through);
}

static ALWAYS_INLINE uint64_t lowBits(unsigned count)
{
    return count < 64 ? (1ULL << count) - 1 : std::numeric_limits<uint64_t>::max();
}

// Adds to the bits those that are at most a distance above one of them.
static ALWAYS_INLINE uint64_t smear(uint64_t bits, unsigned distance)
{
    if (distance >= 63)
        return bits | -bits;
    for (unsigned done = 0; done < distance; done = 2 * done + 1)
        bits |= bits << std::min(done + 1, distance - done);
    return bits;
}

// Runs count characters, so they leave out the bits that are not at boundaries, and put them back in as zeros.
static ALWAYS_INLINE uint64_t closeGaps(uint64_t bits, uint64_t gaps)
{
    for (; gaps; gaps = (gaps & (gaps - 1)) >> 1) {
        uint64_t below = ~gaps & (gaps - 1);
        bits = (bits & below) | (bits >> 1 & ~below);
    }
    return bits;
}

static ALWAYS_INLINE uint64_t openGaps(uint64_t bits, uint64_t gaps)
{
    for (; gaps; gaps &= gaps - 1) {
        uint64_t below = ~gaps & (gaps - 1);
        bits = (bits & below) | (bits & ~below) << 1;
    }
    return bits;
}

// A run that gets to any of its ends gets to the nearest.
uint64_t LinearTable::positionsWithinLimit(Part& part, unsigned block, unsigned run, uint64_t ends)
{
    const size_t runs = part.program.limitsOfRuns.size();
    const unsigned limit = part.program.limitsOfRuns[run];
    const unsigned size = std::popcount(m_boundaries);
    m_steps += 2 + (blockSize - size) / 2;

    ends = closeGaps(ends, ~m_boundaries);
    unsigned reach = part.reachesOfRuns[block * runs + run];
    part.reachesOfRuns[(block + 1) * runs + run] = std::max<unsigned>(ends ? std::bit_width(ends) + limit : reach, size) - size;
    return openGaps(smear(ends, limit) | lowBits(reach), ~m_boundaries);
}

uint64_t LinearTable::positionsOfFixedRun(Part& part, unsigned block, unsigned run, uint64_t ends, uint64_t members)
{
    const size_t runs = part.program.lengthsOfRuns.size();
    const unsigned length = part.program.lengthsOfRuns[run];
    const unsigned size = std::popcount(m_boundaries);
    m_steps += 4 + (blockSize - size);

    auto wordOfEnds = [&](unsigned boundary) -> uint64_t& { return part.endsOfRuns[boundary / 64 * runs + run]; };
    unsigned first = 64 + part.boundariesBefore[block];
    ends = closeGaps(ends, ~m_boundaries);
    wordOfEnds(first) |= ends << (first % 64);
    wordOfEnds(first + 63) |= ends >> (-first % 64);

    uint64_t others = closeGaps(~members, ~m_boundaries);
    unsigned membersBefore = part.membersOfRuns[block * runs + run];
    part.membersOfRuns[(block + 1) * runs + run] = others ? size - std::bit_width(others) : size + membersBefore;
    uint64_t hasRoom = ~(smear(others, length - 1) | lowBits(length - 1 - std::min(membersBefore, length - 1)));
    if (!hasRoom)
        return 0;
    first -= length;
    return openGaps(hasRoom & (wordOfEnds(first) >> (first % 64) | wordOfEnds(first + 63) << (-first % 64)), ~m_boundaries);
}

unsigned LinearTable::advance(StringView subject, unsigned partIndex, unsigned position, unsigned characters)
{
    auto& part = m_parts[partIndex];
    unsigned index = indexOf(part, position);
    if (part.boundariesBefore.last() > subject.length())
        return indexOf(part, index - characters);

    m_steps += 16;
    auto boundariesOf = [&](unsigned block) { return wordsOf(subject, part, block)[LinearProgram::matchPC]; };
    unsigned boundary = part.boundariesBefore[index / blockSize] + std::popcount(boundariesOf(index / blockSize) & lowBits(index % blockSize)) - characters;
    unsigned block = std::ranges::upper_bound(part.boundariesBefore, boundary) - part.boundariesBefore.begin() - 1;
    return indexOf(part, block * blockSize + std::countr_zero(openGaps(1ULL << (boundary - part.boundariesBefore[block]), ~boundariesOf(block))));
}

// Works back from Match until nothing changes. Whether an iteration is empty makes no difference to whether there is a match.
// A bit inside a surrogate pair means something only for a Consume, which is then halfway through.
void LinearTable::computeBlock(StringView subject, Part& part, unsigned block, std::span<uint64_t> words)
{
    using Op = LinearInstruction::Op;
    constexpr unsigned stepsPerWord = 4;

    if (subject.is8Bit())
        readBlock(subject.span8(), part, block);
    else
        readBlock(subject.span16(), part, block);
    zeroSpan(words);

    auto instructions = part.program.instructions.span();
    size_t size = wordsForInstructionsOf(part.program);
    auto carriesIn = part.carries.subspan(block * size, size);
    auto carriesOut = part.carries.mutableSpan().subspan((block + 1) * size, size);
    m_pendingInstructions.shrink(0);
    m_pendingInstructions.append(carriesIn);
    auto pending = m_pendingInstructions.mutableSpan();
    pending[0] |= 1 << LinearProgram::matchPC;

    const uint64_t boundaries = m_boundaries;
    uint64_t steps = leastStepsPerBlock(1, words.size());
    unsigned highestPC = 0;
    for (size_t i = 0; i < size; ++steps) {
        if (!pending[i]) {
            ++i;
            continue;
        }
        unsigned bit = std::countr_zero(pending[i]);
        pending[i] &= pending[i] - 1;
        unsigned pc = 64 * i + bit;
        auto& instruction = instructions[pc];
        uint64_t inversion = -static_cast<uint64_t>(instruction.invert);
        uint64_t live = words[instruction.next] & boundaries;

        switch (instruction.op) {
        case Op::Match:
            live = boundaries;
            break;
        case Op::Consume: {
            auto& next = instructions[instruction.next];
            bool loops = next.isRun && next.bodyOfRun() == pc;
            uint64_t members = positionsBefore(instruction.operand);
            uint64_t ends = live;
            live = spread((ends << 1 | ((carriesIn[i] >> bit) & 1)) & members, loops ? members : ~boundaries << 1);
            carriesOut[i] |= (ends | (live & ~boundaries)) >> 63 << bit;
            break;
        }
        case Op::BackReference: {
            uint64_t members = positionsBefore(instruction.secondOperand);
            live = spread(live | ((carriesIn[i] >> bit) & 1 & members), members);
            carriesOut[i] |= live >> 63 << bit;
            break;
        }
        case Op::FixedRun: {
            uint64_t members = positionsBefore(instruction.operand);
            carriesOut[i] |= spread(live | ((carriesIn[i] >> bit) & 1 & members), members) >> 63 << bit;
            live = positionsOfFixedRun(part, block, instruction.secondOperand, live, members);
            break;
        }
        case Op::LimitRun:
            live &= positionsWithinLimit(part, block, instruction.secondOperand, words[instruction.operand]);
            break;
        case Op::Split:
        case Op::Repeat:
            live |= words[instruction.operand] & boundaries;
            break;
        case Op::Save:
        case Op::Clear:
        case Op::BeginIteration:
        case Op::EndIteration:
        case Op::BeginCount:
        case Op::CountIteration:
        case Op::EndCount:
            break;
        case Op::PeekAhead:
            live &= positionsBefore(instruction.operand) ^ inversion;
            break;
        case Op::PeekBehind:
            live &= positionsBehind(instruction.operand) ^ inversion;
            break;
        case Op::WordBoundary:
            live &= positionsBefore(instruction.operand) ^ positionsBehind(instruction.operand) ^ inversion;
            break;
        case Op::Lookaround:
            if (!instruction.invert || m_pattern.program(instruction.operand).kind != LinearProgram::Kind::Relaxed)
                live &= positionsOfLookaround(part, instruction.operand, block) ^ inversion;
            break;
        }

        steps += stepsPerWord - 1;
        highestPC = std::max(highestPC, pc);
        uint64_t wasLive = std::exchange(words[pc], live);
        if (wasLive == live)
            continue;
        auto predecessors = part.program.predecessorsOf(pc);
        // A loop can change for each position, and each copy of a counted repetition can lead into it. Those are still pending from the first time.
        if (predecessors.size() > 16 && wasLive) [[unlikely]]
            predecessors = predecessors.subspan(std::ranges::lower_bound(predecessors, highestPC, std::greater { }) - predecessors.begin());
        for (unsigned predecessor : predecessors) {
            pending[predecessor / 64] |= 1ULL << (predecessor % 64);
            i = std::min<size_t>(i, predecessor / 64);
        }
    }
    m_steps += steps;
}

bool LinearTable::isStart(unsigned part, unsigned position) const
{
    unsigned index = indexOf(m_parts[part], position);
    return (m_parts[part].starts[index / blockSize] >> (index % blockSize)) & 1;
}

std::optional<unsigned> LinearTable::findStartOfMatch(unsigned position)
{
    if (m_pattern.triesOneStart)
        return isStart(m_pattern.indexOfBody(), position) ? std::optional { position } : std::nullopt;
    auto& starts = m_parts.last().starts;
    for (; position / blockSize < m_blockCount; position += blockSize - position % blockSize, ++m_steps) {
        if (uint64_t word = starts[m_blockCount - 1 - position / blockSize] << (position % blockSize))
            return position + std::countl_zero(word);
    }
    return std::nullopt;
}

// From a live instruction to the Consume or Match that backtracking would get through, with the Saves and Clears on the way in m_writes.
// It takes only live branches, so nothing fails but an empty iteration.
ALWAYS_INLINE unsigned LinearTable::follow(const LinearProgram& program, unsigned pc, std::span<const uint64_t> words, unsigned bit)
{
    using Op = LinearInstruction::Op;

    ++m_stamp;
    m_choices.shrink(0);
    m_writes.shrink(0);
    bool isInEmptyIteration = false;
    while (true) {
        m_steps += 2;
        auto& instruction = program.instructions[pc];
        if (instruction.op == Op::Consume || instruction.op == Op::Match)
            return pc;
        if (isInEmptyIteration && (instruction.op == Op::EndIteration || std::exchange(m_stampOfInstruction[pc], m_stamp) == m_stamp)) {
            Choice choice = m_choices.takeLast();
            pc = choice.pc;
            m_writes.shrink(choice.writeCount);
            isInEmptyIteration = choice.isInEmptyIteration;
            continue;
        }

        if (instruction.op == Op::Save || instruction.op == Op::Clear)
            m_writes.append(pc);
        isInEmptyIteration |= instruction.op == Op::BeginIteration;
        pc = instruction.next;
        if (instruction.op == Op::Split && ((words[instruction.operand] >> bit) & 1)) {
            if ((words[pc] >> bit) & 1)
                m_choices.append({ instruction.operand, static_cast<unsigned>(m_writes.size()), isInEmptyIteration });
            else
                pc = instruction.operand;
        }
    }
}

// For how many of the positions from a bit down a path stays in a loop over one set, as in .* and .*?.
static unsigned lengthOfRun(const LinearProgram& program, unsigned pc, std::span<const uint64_t> words, unsigned bit)
{
    auto& split = program.instructions[pc];
    if (!split.isRun)
        return 0;
    return std::countl_one((split.next == split.bodyOfRun() ? words[split.next] : ~words[split.next]) << (63 - bit));
}

// The same paths could fill the memory again before any other has met them, so fewer of their crossings count from now on.
void LinearTable::makeRoomForCrossings()
{
    for (auto& part : m_parts) {
        part.outcomeOfCrossing.clear();
        part.outcomes.clear();
    }
    m_sizeOfCrossings = 0;
    m_distanceOfCrossings *= 2;
}

bool LinearTable::retrace(StringView subject, LinearCaptures& captures, std::span<int> output, int64_t maxSteps)
{
    return captures.find(m_pattern, output, [&](unsigned part, std::optional<unsigned> start) {
        return retrace(subject, part, start, output, maxSteps);
    });
}

// A lookaround can cover the same text for every match, as in /\B(?=(\d{3})+$)/g. From where it meets an earlier path it ends as that did.
bool LinearTable::retrace(StringView subject, unsigned partIndex, std::optional<unsigned> start, std::span<int> output, int64_t maxSteps)
{
    constexpr unsigned stepsPerCrossing = 32;
    constexpr size_t bytesPerCrossing = 48;

    auto& part = m_parts[partIndex];
    auto& program = part.program;
    const bool isLookaround = partIndex != m_pattern.indexOfBody();
    const unsigned firstTag = isLookaround ? m_pattern.lookarounds[partIndex].firstTag : 1;
    const unsigned endTag = isLookaround ? m_pattern.lookarounds[partIndex].endTag : std::min<size_t>(m_pattern.tagCount, output.size());
    const size_t maxSizeOfCrossings = std::max<uint64_t>(Options::regExpLinearMemoryLimit(), std::min<uint64_t>(4ULL * subject.length(), Options::maxRegExpStackSize()));
    auto& [pc, position, firstIndex, tags, newCrossings] = m_path;
    if (start) {
        RELEASE_ASSERT(isStart(partIndex, *start));
        pc = program.start;
        position = *start;
        firstIndex = indexOf(part, position);
        tags.fill({ }, endTag - firstTag);
        newCrossings.clear();
    }

    while (true) {
        if (m_steps >= maxSteps)
            return false;
        unsigned index = indexOf(part, position);
        auto words = wordsOf(subject, part, index / blockSize);
        if (unsigned length = lengthOfRun(program, pc, words, index % blockSize); length > 1) {
            index -= length - 1;
            index += m_pattern.splitsPair(subject, indexOf(part, index));
            position = indexOf(part, index);
        }
        pc = follow(program, pc, words, index % blockSize);
        for (unsigned write : m_writes) {
            auto& instruction = program.instructions[write];
            bool saves = instruction.op == LinearInstruction::Op::Save;
            for (unsigned tag = instruction.operand; tag < std::min(saves ? instruction.operand + 1 : instruction.secondOperand, endTag); ++tag, ++m_steps)
                tags[tag - firstTag] = { saves ? static_cast<int>(position) : -1, index };
        }
        if (pc == LinearProgram::matchPC)
            break;
        pc = program.instructions[pc].next;
        position = m_pattern.advance(program.direction, subject, position);

        unsigned nextIndex = indexOf(part, position);
        if (!isLookaround || (nextIndex ^ index) < m_distanceOfCrossings)
            continue;
        m_steps += stepsPerCrossing;
        uint64_t crossing = static_cast<uint64_t>(nextIndex) << 32 | pc;
        if (auto outcome = part.outcomeOfCrossing.getOptional(crossing)) {
            for (size_t i = 0; i < tags.size(); ++i) {
                if (Tag tag = part.outcomes[*outcome + i]; tag.indexOfLastWrite <= nextIndex)
                    tags[i] = tag;
            }
            break;
        }
        if (m_sizeOfCrossings + newCrossings.size() * bytesPerCrossing < maxSizeOfCrossings)
            newCrossings.append(crossing);
        else if (firstIndex - nextIndex > 2 * (program.instructions.size() + m_distanceOfCrossings)) {
            // Only a loop reads this far, and none of the crossings has ended it. Each later path could be as long.
            newCrossings.clear();
            makeRoomForCrossings();
        }
    }

    if (!newCrossings.isEmpty()) {
        for (uint64_t crossing : newCrossings)
            part.outcomeOfCrossing.add(crossing, part.outcomes.size());
        part.outcomes.appendVector(tags);
        m_sizeOfCrossings += newCrossings.size() * bytesPerCrossing + tags.sizeInBytes();
    }
    for (size_t i = 0; i < tags.size(); ++i)
        output[firstTag + i] = tags[i].value;
    return true;
}

} } // namespace JSC::Yarr
