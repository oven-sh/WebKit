#include "config.h"
#include "YarrLinearJIT.h"

#if ENABLE(YARR_LINEAR_JIT)

#include "CCallHelpers.h"
#include "LinkBuffer.h"
#include "Options.h"
#include "YarrLinearMatcher.h"
#include <wtf/BitSet.h>
#include <wtf/BitVector.h>
#include <wtf/Deque.h>

namespace JSC { namespace Yarr {

JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationTestLinearLookaround, int32_t, (LinearMatcher*, unsigned, unsigned));
JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationTestLinearLookaround, int32_t, (LinearMatcher* matcher, unsigned position, unsigned lookaround))
{
    return static_cast<int32_t>(matcher->testLookaround(lookaround, position));
}

// Turns each state of a forward automaton into a block that reads a character and branches, laid out by the interpreter's profile.
class LinearGenerator : private CCallHelpers {
    using Action = LinearAutomaton::Action;
    using AutomatonEdge = LinearAutomaton::Edge;
    using Goal = LinearAutomaton::Goal;
    using Move = LinearAutomaton::Move;

    // All caller-saved. The upper halves of the 32-bit values are always zero.
    static constexpr GPRReg subjectGPR = GPRInfo::argumentGPR0;
    static constexpr GPRReg positionGPR = GPRInfo::argumentGPR1;
    static constexpr GPRReg lengthGPR = GPRInfo::argumentGPR2;
    static constexpr GPRReg outputGPR = GPRInfo::argumentGPR3;
    static constexpr GPRReg dataGPR = GPRInfo::argumentGPR4;
    static constexpr GPRReg nextPositionGPR = GPRInfo::argumentGPR5; // Only with m_decodesPairs.
    static constexpr GPRReg tempGPR = GPRInfo::nonArgGPR0;
    static constexpr GPRReg characterGPR = GPRInfo::nonArgGPR1;
    static constexpr std::array liveAcrossCall { subjectGPR, positionGPR, lengthGPR, outputGPR, dataGPR, nextPositionGPR };

    static constexpr unsigned maxRegisters = 128;
    static constexpr unsigned offsetOfSpills = maxRegisters * sizeof(int);
    static constexpr unsigned frameSize = WTF::roundUpToMultipleOf<stackAlignmentBytes()>(offsetOfSpills + liveAcrossCall.size() * sizeof(void*));
    static constexpr size_t maxCodeSize = 512 * KB;

    static constexpr unsigned vectorLength = 16;
    static constexpr unsigned maxProbes = 4;
    static constexpr unsigned maxProbeOffset = 15;
    // A scan that stops at more of the positions than this is slower than the automaton.
    static constexpr double maxStopRate = 1.0 / 8;

    struct Target {
        enum class Kind : uint8_t {
            // Of a row. Each falls into the next.
            Advance = 1,
            Scan,
            Read,
            // The same where the rest of the subject is too short for a scan.
            AdvanceNearEnd,
            ReadNearEnd,
            Action,
            Reject,
            GiveUp,
            OutOfCredit,
        };

        uint64_t key() const { return static_cast<uint64_t>(kind) << 32 | index; }
        friend bool operator==(const Target&, const Target&) = default;

        Kind kind;
        unsigned index { 0 };
    };

    struct Block {
        Label label;
        JumpList jumps;
        bool isQueued { false };
    };

    struct Case {
        Target target;
        uint64_t weight { 0 };
    };

    // A branch on the value in characterGPR. The cases are distinct, heaviest first.
    struct Switch {
        Vector<Case> cases;
        Vector<uint16_t> caseOfValue;
        bool hasLoadedCase { false };
    };

    // Holds at least where the code unit at this offset is one of some symbols.
    struct Probe {
        unsigned offset { 0 };
        WTF::BitSet<256> bytes;
        // How a 16-bit unit becomes a byte: its low byte, or else 0 or 0xff if it is not Latin-1.
        bool truncates { false };
        double rate { 0 };
    };

    // Skips to the next position where all probes hold.
    struct Scan {
        Vector<Probe, maxProbes> probes;
        double rate { 1 };
        bool changesContext { false };
    };

public:
    LinearGenerator(LinearAutomaton& automaton, CharSize charSize)
        : m_automaton(automaton)
        , m_pattern(automaton.m_pattern)
        , m_alphabet(m_pattern.alphabet)
        , m_is8Bit(charSize == CharSize::Char8)
        , m_decodesPairs(!m_is8Bit && m_pattern.isUnicode)
    {
    }

    void compile(LinearCode& result)
    {
        mergeEqualQueries();
        planScans();

        emitFunctionPrologue();
        subPtr(TrustedImm32(frameSize), stackPointerRegister);
        emitBranchToStartState(Target::Kind::Scan);
        while (true) {
            if (m_assembler.codeSize() > maxCodeSize)
                return;
            if (m_fallThrough)
                emitBlock(*std::exchange(m_fallThrough, std::nullopt));
            else if (!m_deferred.isEmpty())
                m_deferred.takeFirst()();
            else
                break;
        }
        for (auto& block : m_blocks.values())
            block.jumps.linkTo(block.label, this);

        LinkBuffer linkBuffer(*this, nullptr, LinkBuffer::Profile::YarrJIT, JITCompilationCanFail);
        if (linkBuffer.didFailToAllocate())
            return;
        for (auto [offset, target] : m_jumpTableEntries) {
            void* address = linkBuffer.locationOf<JSSwitchPtrTag>(blockOf(target).label).taggedPtr();
            memcpySpan(m_data.mutableSpan().subspan(offset), asByteSpan(address));
        }
        dataLogLnIf(Options::verboseRegExpLinearEngine(), "Linear engine: ", m_automaton.m_states.size(), " states in ", linkBuffer.size(), " bytes of code");
        result.code = FINALIZE_REGEXP_CODE(linkBuffer, YarrEntryPtrTag, "YarrLinear"_s, "Non-backtracking regular expression");
        m_data.shrinkToFit();
        result.data = WTF::move(m_data);
    }

private:
    Block& blockOf(Target target) { return m_blocks.add(target.key(), Block { }).iterator->value; }
    bool isEmitted(Target target) { return blockOf(target).label.isSet(); }

    void enqueue(Target target)
    {
        if (std::exchange(blockOf(target).isQueued, true))
            return;
        m_deferred.append([this, target] {
            if (!isEmitted(target))
                emitBlock(target);
        });
    }

    void linkTo(Jump from, Target target)
    {
        enqueue(target);
        blockOf(target).jumps.append(from);
    }

    // Ends the block.
    void goTo(Target target)
    {
        if (isEmitted(target))
            linkTo(jump(), target);
        else
            m_fallThrough = target;
    }

    unsigned addData(std::span<const uint8_t> bytes)
    {
        uint64_t hash = StringHasher::computeHashAndMaskTop8Bits(byteCast<Latin1Character>(bytes)) | static_cast<uint64_t>(bytes.size()) << 32;
        if (auto offset = m_offsetOfData.getOptional(hash); offset && equalSpans(m_data.subspan(*offset, bytes.size()), bytes))
            return *offset;
        unsigned offset = allocateData(bytes.size());
        memcpySpan(m_data.mutableSpan().subspan(offset), bytes);
        m_offsetOfData.set(hash, offset);
        return offset;
    }

    unsigned allocateData(size_t size)
    {
        unsigned offset = m_data.size();
        m_data.grow(offset + WTF::roundUpToMultipleOf<vectorLength>(size));
        return offset;
    }

    // The automaton has a tree of queries for each symbol. A query is always older than those behind it.
    void mergeEqualQueries()
    {
        HashMap<std::pair<uint64_t, uint64_t>, unsigned> queries;
        m_mergedAction.grow(m_automaton.m_actions.size());
        for (unsigned i = m_mergedAction.size(); i--;) {
            auto& action = m_automaton.m_actions[i];
            if (action.kind == Action::Kind::Query)
                m_mergedAction[i] = queries.add({ targetOf(action.edgeForAnswer[0]).key() | static_cast<uint64_t>(action.operand) << 40, targetOf(action.edgeForAnswer[1]).key() }, i).iterator->value;
        }
    }

    Target targetOf(AutomatonEdge edge)
    {
        if (edge == LinearAutomaton::unknownEdge)
            return { Target::Kind::GiveUp };
        if (edge < LinearAutomaton::firstAction)
            return { Target::Kind::Advance, edge };
        unsigned index = edge - LinearAutomaton::firstAction;
        auto kind = m_automaton.m_actions[index].kind;
        if (kind == Action::Kind::Reject)
            return { Target::Kind::Reject };
        return { Target::Kind::Action, kind == Action::Kind::Query ? m_mergedAction[index] : index };
    }

    void emitBlock(Target target)
    {
        using Kind = Target::Kind;

        // So that a loop is one backward branch, whichever of its blocks is entered first.
        if (target.kind == Kind::Scan || target.kind == Kind::ReadNearEnd) {
            Target advance { target.kind == Kind::Scan ? Kind::Advance : Kind::AdvanceNearEnd, target.index };
            if (!isEmitted(advance) && std::ranges::contains(transitionsOf(target.index), target.index, &LinearAutomaton::Transition::edge)) {
                linkTo(jump(), target);
                target = advance;
            }
        }

        blockOf(target).label = label();
        switch (target.kind) {
        case Kind::Advance:
        case Kind::AdvanceNearEnd:
            if (m_decodesPairs)
                move(nextPositionGPR, positionGPR);
            else
                add32(TrustedImm32(1), positionGPR);
            return goTo({ target.kind == Kind::Advance ? Kind::Scan : Kind::ReadNearEnd, target.index });
        case Kind::Scan:
            return emitScan(target.index);
        case Kind::Read:
        case Kind::ReadNearEnd:
            return emitRead(target.index, target.kind == Kind::ReadNearEnd);
        case Kind::Action:
            return emitAction(m_automaton.m_actions[target.index]);
        case Kind::Reject:
            return emitReturn(JSRegExpResult::ErrorNoMatch);
        case Kind::GiveUp:
            return emitReturn(JSRegExpResult::JITCodeFailure);
        case Kind::OutOfCredit:
            return emitReturn(JSRegExpResult::ErrorHitLimit);
        }
    }

    void emitStoreEndOfSearch()
    {
        move(TrustedImmPtr(&m_automaton.m_matcher.endOfSearch()), tempGPR);
        store32(positionGPR, Address(tempGPR));
    }

    void emitReturn(auto start)
    {
        if (m_automaton.m_goal == Goal::Search) {
            emitStoreEndOfSearch();
            // The end of a failed search becomes lastIndex.
            move(TrustedImm32(0), GPRInfo::returnValueGPR2);
        } else
            move(positionGPR, GPRInfo::returnValueGPR2);
        move(TrustedImm64(static_cast<int64_t>(start)), GPRInfo::returnValueGPR);
        emitFunctionEpilogue();
        ret();
    }

    void emitAction(const Action& action)
    {
        if (action.kind == Action::Kind::Query)
            return emitQuery(action);

        auto moves = m_automaton.movesOf(action);
        for (auto& move : moves) {
            if ((!move.isToOutput && move.destination >= maxRegisters) || (move.from == Move::From::Register && move.source >= maxRegisters))
                return goTo({ Target::Kind::GiveUp });
        }
        for (auto& move : moves) {
            Address destination(move.isToOutput ? outputGPR : stackPointerRegister, move.destination * sizeof(int));
            if (move.from == Move::From::Unset)
                store32(TrustedImm32(-1), destination);
            else if (move.from == Move::From::Register)
                transfer32(Address(stackPointerRegister, move.source * sizeof(int)), destination);
            else if (move.source) {
                sub32(positionGPR, TrustedImm32(move.source), tempGPR);
                store32(tempGPR, destination);
            } else
                store32(positionGPR, destination);
        }

        if (action.kind == Action::Kind::Step)
            return goTo({ Target::Kind::Advance, action.operand });
        if (m_automaton.m_goal != Goal::Search)
            return emitReturn(0);
        emitStoreEndOfSearch();
        load32(Address(outputGPR), GPRInfo::returnValueGPR);
        load32(Address(outputGPR, sizeof(int)), GPRInfo::returnValueGPR2);
        emitFunctionEpilogue();
        ret();
    }

    void emitQuery(const Action& action)
    {
        for (unsigned i = 0; i < liveAcrossCall.size(); ++i)
            storePtr(liveAcrossCall[i], Address(stackPointerRegister, offsetOfSpills + i * sizeof(void*)));
        setupArguments<decltype(operationTestLinearLookaround)>(TrustedImmPtr(&m_automaton.m_matcher), positionGPR, TrustedImm32(action.operand));
        callOperation<OperationPtrTag>(operationTestLinearLookaround);
        move(GPRInfo::returnValueGPR, characterGPR);
        for (unsigned i = 0; i < liveAcrossCall.size(); ++i)
            loadPtr(Address(stackPointerRegister, offsetOfSpills + i * sizeof(void*)), liveAcrossCall[i]);
        linkTo(branchTest32(Signed, characterGPR), { Target::Kind::OutOfCredit });
        linkTo(branchTest32(Zero, characterGPR), targetOf(action.edgeForAnswer[0]));
        goTo(targetOf(action.edgeForAnswer[1]));
    }

    std::span<const LinearAutomaton::Transition> transitionsOf(unsigned row) const { return m_automaton.m_transitions.subspan(row, m_alphabet.size()); }
    const Scan& scanOf(unsigned row) const { return m_scans[row / m_alphabet.size()]; }

    BaseIndex unitAddress(int offset, unsigned unitsRead = 1)
    {
        if (Options::verifyRegExpJITReads()) [[unlikely]] {
            add32(TrustedImm32(offset), positionGPR);
            Jump isInFront = branchTest32(Signed, positionGPR);
            add32(TrustedImm32(unitsRead), positionGPR);
            Jump isInside = branch32(BelowOrEqual, positionGPR, lengthGPR);
            isInFront.link(this);
            breakpoint();
            isInside.link(this);
            sub32(TrustedImm32(offset + unitsRead), positionGPR);
        }
        return m_is8Bit ? BaseIndex(subjectGPR, positionGPR, TimesOne, offset) : BaseIndex(subjectGPR, positionGPR, TimesTwo, 2 * offset);
    }

    void emitRead(unsigned row, bool isNearEnd)
    {
        emitBranchOnSymbol(Forward, WTF::map(transitionsOf(row), [&](const auto& transition) {
            Target target = targetOf(transition.edge);
            if (isNearEnd && target.kind == Target::Kind::Advance && !scanOf(target.index).probes.isEmpty())
                target.kind = Target::Kind::AdvanceNearEnd;
            return Case { target, transition.count };
        }));
    }

    void emitBranchToStartState(Target::Kind kind)
    {
        emitBranchOnSymbol(Backward, Vector<Case>(m_alphabet.size(), [&](size_t symbol) {
            AutomatonEdge row = m_automaton.m_startRowOfContext[m_automaton.m_program.contextOfSymbol[symbol]];
            if (row == LinearAutomaton::unknownEdge)
                return Case { { Target::Kind::GiveUp } };
            return Case { { kind, row }, m_visitsOfState[row / m_alphabet.size()] };
        }));
    }

    static bool haveOneTarget(std::span<const Case> cases)
    {
        return std::ranges::all_of(cases, [&](auto& other) { return other.target == cases[0].target; });
    }

    // On the symbol at the position, or on the one in front of it.
    void emitBranchOnSymbol(MatchDirection side, Vector<Case>&& caseOfSymbol)
    {
        Case atEdge = caseOfSymbol.takeLast();
        if (m_is8Bit)
            caseOfSymbol.shrink(m_alphabet.firstWideSymbol);
        bool hasOneTarget = haveOneTarget(caseOfSymbol.span());
        // The target at the edge never advances, so it needs neither a bounds check nor a next position.
        if (hasOneTarget && atEdge.target == caseOfSymbol[0].target)
            return goTo(atEdge.target);
        if (hasOneTarget && side == Backward && atEdge.weight >= caseOfSymbol[0].weight) {
            linkTo(branchTest32(NonZero, positionGPR), caseOfSymbol[0].target);
            return goTo(atEdge.target);
        }

        linkTo(side == Forward ? branch32(AboveOrEqual, positionGPR, lengthGPR) : branchTest32(Zero, positionGPR), atEdge.target);
        if (hasOneTarget && !m_decodesPairs)
            return goTo(caseOfSymbol[0].target);

        Switch latin1 = makeSwitch(caseOfSymbol.span().first(m_alphabet.firstWideSymbol));
        latin1.caseOfValue = WTF::map(m_alphabet.latin1Symbols, [&](uint8_t symbol) { return latin1.caseOfValue[symbol]; });
        if (m_is8Bit) {
            load8(unitAddress(side == Forward ? 0 : -1), characterGPR);
            return emitSwitch(WTF::move(latin1));
        }

        load16(unitAddress(side == Forward ? 0 : -1), characterGPR);
        if (m_decodesPairs)
            add32(TrustedImm32(1), positionGPR, nextPositionGPR);
        Switch wide = makeSwitch(caseOfSymbol.subspan(m_alphabet.firstWideSymbol));
        bool wideIsHeavier = wide.cases[0].weight > latin1.cases[0].weight;
        if (wide.cases.size() == 1 && !m_decodesPairs) {
            linkTo(branch32(Above, characterGPR, TrustedImm32(0xff)), wide.cases[0].target);
            return emitSwitch(WTF::move(latin1));
        }

        Function<void()> first = [this, latin1 = WTF::move(latin1)] mutable {
            emitSwitch(WTF::move(latin1));
        };
        Function<void()> second = [this, side, wide = WTF::move(wide)] mutable {
            if (m_decodesPairs)
                emitDecodePair(side);
            if (wide.cases.size() > 1)
                emitLoadWideSymbol();
            emitSwitch(WTF::move(wide));
        };
        if (wideIsHeavier)
            std::swap(first, second);
        defer(branch32(wideIsHeavier ? BelowOrEqual : Above, characterGPR, TrustedImm32(0xff)), WTF::move(second));
        first();
    }

    void defer(Jump from, Function<void()>&& emit)
    {
        m_deferred.append([this, from, emit = WTF::move(emit)] {
            from.link(this);
            emit();
        });
    }

    // Leaves the ten bits of the surrogate in tempGPR.
    Jump branchOnSurrogate(bool isSurrogate, GPRReg unit, char16_t firstSurrogate)
    {
        sub32(unit, TrustedImm32(firstSurrogate), tempGPR);
        return branch32(isSurrogate ? Below : AboveOrEqual, tempGPR, TrustedImm32(0x400));
    }

    void emitDecodePair(MatchDirection side)
    {
        Jump mayBePair = branchOnSurrogate(true, characterGPR, side == Forward ? 0xd800 : 0xdc00);
        defer(mayBePair, [this, side, resume = label()] {
            JumpList done;
            done.append(side == Forward ? branch32(Equal, nextPositionGPR, lengthGPR) : branch32(Equal, positionGPR, TrustedImm32(1)));
            load16(unitAddress(side == Forward ? 1 : -2), tempGPR);
            done.append(branchOnSurrogate(false, tempGPR, side == Forward ? 0xdc00 : 0xd800));
            and32(TrustedImm32(0x3ff), characterGPR);
            lshift32(TrustedImm32(10), side == Forward ? characterGPR : tempGPR);
            add32(tempGPR, characterGPR);
            add32(TrustedImm32(0x10000), characterGPR);
            add32(TrustedImm32(1), nextPositionGPR);
            done.append(jump());
            done.linkTo(resume, this);
        });
    }

    // Counted from the first wide symbol.
    void emitLoadWideSymbol()
    {
        if (!m_offsetsOfPages) {
            auto pages = m_alphabet.pages.map([&](uint16_t symbol) -> uint16_t { return symbol - m_alphabet.firstWideSymbol; });
            m_offsetsOfPages = { addData(asByteSpan(m_alphabet.pageIndices.span())), addData(asByteSpan(pages.span())) };
        }
        urshift32(characterGPR, TrustedImm32(LinearAlphabet::pageShift), tempGPR);
        load16(BaseIndex(dataGPR, tempGPR, TimesTwo, m_offsetsOfPages->first), tempGPR);
        lshift32(TrustedImm32(LinearAlphabet::pageShift), tempGPR);
        and32(TrustedImm32(LinearAlphabet::pageSize - 1), characterGPR);
        add32(tempGPR, characterGPR);
        load16(BaseIndex(dataGPR, characterGPR, TimesTwo, m_offsetsOfPages->second), characterGPR);
    }

    static Switch makeSwitch(std::span<const Case> caseOfValue)
    {
        Switch result;
        HashMap<uint64_t, uint16_t> indexOfTarget;
        for (auto& value : caseOfValue) {
            auto entry = indexOfTarget.add(value.target.key(), result.cases.size());
            if (entry.isNewEntry)
                result.cases.append(value);
            else
                result.cases[entry.iterator->value].weight += value.weight;
        }
        std::ranges::stable_sort(result.cases, std::greater { }, &Case::weight);
        for (unsigned i = 0; i < result.cases.size(); ++i)
            indexOfTarget.set(result.cases[i].target.key(), i);
        result.caseOfValue = WTF::map(caseOfValue, [&](auto& value) { return indexOfTarget.get(value.target.key()); });
        return result;
    }

    void emitLoadCase(Switch& table)
    {
        if (!std::exchange(table.hasLoadedCase, true))
            load16(BaseIndex(dataGPR, characterGPR, TimesTwo, addData(asByteSpan(table.caseOfValue.span()))), characterGPR);
    }

    // The cases in front of this one have been ruled out.
    Jump branchOnCase(Switch& table, unsigned index, bool isCase)
    {
        for (bool rangeIsCase : { true, false }) {
            if (table.hasLoadedCase)
                break;
            auto isInside = [&](unsigned other) { return rangeIsCase ? other == index : other > index; };
            size_t first = table.caseOfValue.findIf(isInside);
            size_t last = table.caseOfValue.reverseFindIf(isInside);
            if (!std::ranges::all_of(table.caseOfValue.subspan(first, last - first + 1), [&](unsigned other) { return other < index || isInside(other); }))
                continue;
            if (first == last)
                return branch32(rangeIsCase == isCase ? Equal : NotEqual, characterGPR, TrustedImm32(first));
            sub32(characterGPR, TrustedImm32(first), tempGPR);
            return branch32(rangeIsCase == isCase ? BelowOrEqual : Above, tempGPR, TrustedImm32(last - first));
        }
        emitLoadCase(table);
        return branch32(isCase ? Equal : NotEqual, characterGPR, TrustedImm32(index));
    }

    void emitSwitch(Switch&& table, unsigned index = 0)
    {
        constexpr unsigned maxCasesCompared = 4;

        for (; index + 1 < table.cases.size(); ++index) {
            auto rest = table.cases.subspan(index + 1);
            uint64_t weightOfRest = 0;
            for (auto& other : rest)
                weightOfRest += other.weight;
            if (rest.size() >= maxCasesCompared && 2 * table.cases[index].weight <= weightOfRest)
                return emitJumpTable(table);

            Target target = table.cases[index].target;
            if (isEmitted(target)) {
                linkTo(branchOnCase(table, index, true), target);
                continue;
            }
            Jump isOther = branchOnCase(table, index, false);
            if (rest.size() == 1)
                linkTo(isOther, rest[0].target);
            else {
                defer(isOther, [this, index, table = WTF::move(table)] mutable {
                    emitSwitch(WTF::move(table), index + 1);
                });
            }
            return goTo(target);
        }
        goTo(table.cases[index].target);
    }

    void emitJumpTable(Switch& table)
    {
        emitLoadCase(table);
        unsigned offset = allocateData(table.cases.size() * sizeof(void*));
        loadPtr(BaseIndex(dataGPR, characterGPR, TimesEight, offset), tempGPR);
        farJump(tempGPR, JSSwitchPtrTag);
        for (auto& entry : table.cases) {
            enqueue(entry.target);
            m_jumpTableEntries.append({ offset, entry.target });
            offset += sizeof(void*);
        }
    }

    Probe makeProbe(unsigned offset, const BitVector& symbols, std::span<const uint64_t> countOfSymbol) const
    {
        constexpr unsigned maxWideCharactersTruncated = 32;

        double total = 1;
        double wide = 0;
        double stops = 1;
        for (unsigned symbol = 0; symbol < m_alphabet.edgeSymbol(); ++symbol) {
            total += countOfSymbol[symbol];
            if (symbol >= m_alphabet.firstWideSymbol)
                wide += countOfSymbol[symbol];
            else if (symbols.get(symbol))
                stops += countOfSymbol[symbol];
        }
        // The end of the subject stops a scan too.
        stops += countOfSymbol[m_alphabet.edgeSymbol()];

        Probe probe;
        probe.offset = offset;
        for (unsigned character = 0; character < 256; ++character)
            probe.bytes.set(character, symbols.get(m_alphabet.latin1Symbols[character]));
        if (!m_is8Bit) {
            auto lowBytes = probe.bytes;
            unsigned wideCharacters = 0;
            for (auto& interval : m_alphabet.intervals) {
                if (interval.symbol < m_alphabet.firstWideSymbol || interval.symbol == m_alphabet.edgeSymbol() || !symbols.get(interval.symbol))
                    continue;
                for (char32_t character = interval.begin; character <= interval.end && ++wideCharacters <= maxWideCharactersTruncated; ++character)
                    lowBytes.set((U_IS_BMP(character) ? character : U16_LEAD(character)) & 0xff);
            }
            probe.truncates = wideCharacters && wideCharacters <= maxWideCharactersTruncated && wide > total / 32;
            if (probe.truncates) {
                probe.bytes = lowBytes;
                stops += wide * lowBytes.count() / 128;
            } else if (wideCharacters) {
                probe.bytes.set(0);
                probe.bytes.set(0xff);
                stops += wide;
            }
        }
        probe.rate = stops / total;
        return probe;
    }

    // For a state without threads: looks for the rarest of the first characters of a match.
    Scan planScanForStart(std::span<const uint64_t> countOfSymbol) const
    {
        using Op = LinearInstruction::Op;

        Vector<Probe> probes;
        Vector<unsigned> worklist { m_automaton.m_program.start };
        bool hasFixedOffset = true;
        for (unsigned offset = 0; offset <= maxProbeOffset && hasFixedOffset; ++offset) {
            BitVector visited;
            BitVector sets;
            Vector<unsigned> nextWorklist;
            while (!worklist.isEmpty()) {
                unsigned pc = worklist.takeLast();
                if (visited.set(pc))
                    continue;
                auto& instruction = m_automaton.m_program.instructions[pc];
                (instruction.op == Op::Consume ? nextWorklist : worklist).append(instruction.next);
                if (instruction.op == Op::Consume)
                    sets.set(instruction.operand);
                else if (instruction.op == Op::Split)
                    worklist.append(instruction.operand);
            }
            if (visited.get(LinearProgram::matchPC))
                break;

            LinearSet members;
            for (size_t set : sets)
                members.add(m_pattern.sets[set]);
            members.normalize();
            BitVector symbols;
            for (unsigned symbol = 0; symbol < m_alphabet.size(); ++symbol)
                symbols.set(symbol, members.contains(m_alphabet.representatives[symbol]));
            probes.append(makeProbe(offset, symbols, countOfSymbol));
            hasFixedOffset = !m_decodesPairs || !members.hasNonBMPCharacters();
            worklist = WTF::move(nextWorklist);
        }

        Scan scan;
        scan.changesContext = true;
        std::ranges::stable_sort(probes, { }, &Probe::rate);
        for (auto& probe : probes) {
            if (scan.probes.size() == maxProbes || scan.rate < 1.0 / 1024 || probe.rate > 0.6)
                break;
            scan.probes.append(probe);
            scan.rate *= probe.rate;
        }
        return scan;
    }

    void planScans()
    {
        Vector<uint64_t> countOfSymbol(FillWith { }, m_alphabet.size(), 0);
        m_visitsOfState.fill(0, m_automaton.m_states.size());
        for (unsigned i = 0; i < m_automaton.m_transitions.size(); ++i) {
            countOfSymbol[i % m_alphabet.size()] += m_automaton.m_transitions[i].count;
            m_visitsOfState[i / m_alphabet.size()] += m_automaton.m_transitions[i].count;
        }

        m_scans.grow(m_automaton.m_states.size());
#if CPU(X86_64)
        if (!supportsAVX())
            return;
#endif
        std::optional<Scan> scanForStart;
        for (unsigned index = 0; index < m_scans.size(); ++index) {
            if (!m_visitsOfState[index])
                continue;

            unsigned row = index * m_alphabet.size();
            auto transitions = transitionsOf(row);
            BitVector exits;
            for (unsigned symbol = 0; symbol < m_alphabet.size(); ++symbol)
                exits.set(symbol, transitions[symbol].edge != row);
            Probe probe = makeProbe(0, exits, WTF::map(transitions, [](auto& transition) -> uint64_t { return transition.count; }).span());
            Scan scan { { probe }, probe.rate };

            auto& state = m_automaton.m_states[index];
            if (!state.wordCount && state.starts == LinearAutomaton::Starts::Always) {
                if (!scanForStart)
                    scanForStart = planScanForStart(countOfSymbol.span());
                if (scanForStart->rate < scan.rate)
                    scan = *scanForStart;
            }
            if (scan.rate <= maxStopRate)
                m_scans[index] = WTF::move(scan);
        }
    }

    // Caller-saved, and not the MacroAssembler's scratch.
    static constexpr FPRReg vectorRegister(unsigned index)
    {
        ASSERT_UNDER_CONSTEXPR_CONTEXT(index < 14);
#if CPU(X86_64)
        return static_cast<FPRReg>(X86Registers::xmm0 + index);
#else
        return static_cast<FPRReg>(ARM64Registers::q16 + index);
#endif
    }

    using VectorBytes = std::array<uint8_t, vectorLength>;

    void loadConstant(const VectorBytes& bytes, FPRReg destination) { loadVector(Address(dataGPR, addData(bytes)), destination); }

    static VectorBytes repeated(uint8_t even, uint8_t odd)
    {
        VectorBytes bytes;
        for (unsigned i = 0; i < vectorLength; ++i)
            bytes[i] = i % 2 ? odd : even;
        return bytes;
    }

    static bool comparesBytes(const Probe& probe) { return probe.bytes.count() == 1 || probe.bytes.count() == 2; }

    // The bytes to compare with, or two tables: a byte is a member if the entry of its low half has the one bit of the entry of its high half.
    static Vector<VectorBytes, 2> constantsOf(const Probe& probe)
    {
        Vector<VectorBytes, 2> result;
        if (comparesBytes(probe)) {
            for (size_t byte : probe.bytes)
                result.append(repeated(byte, byte));
            return result;
        }

        std::array<uint16_t, 16> rows { };
        for (size_t byte : probe.bytes)
            rows[byte >> 4] |= 1 << (byte & 15);
        result.fill({ }, 2);
        Vector<uint16_t, 16> distinctRows;
        for (unsigned high = 0; high < 16; ++high) {
            distinctRows.appendIfNotContains(rows[high]);
            // Rows beyond the eighth share a bit, which only makes the scan stop more often.
            result[1][high] = 1 << std::min<size_t>(distinctRows.find(rows[high]), 7);
        }
        for (size_t byte : probe.bytes)
            result[0][byte & 15] |= result[1][byte >> 4];
        return result;
    }

    void emitScan(unsigned row)
    {
        const Scan& scan = scanOf(row);
        if (scan.probes.isEmpty())
            return goTo({ Target::Kind::Read, row });

        constexpr SIMDInfo bits { SIMDLane::v128, SIMDSignMode::None };
        constexpr SIMDInfo bytes { SIMDLane::i8x16, SIMDSignMode::None };
        constexpr SIMDInfo units { SIMDLane::i16x8, SIMDSignMode::Unsigned };
        const FPRReg allHold = vectorRegister(0);
        const FPRReg other = vectorRegister(2);
        const FPRReg scratch = vectorRegister(3);
        const FPRReg lowHalfMask = vectorRegister(4);
        const FPRReg lowByteMask = vectorRegister(5);
        auto constant = [](unsigned probe, unsigned index) { return vectorRegister(6 + 2 * probe + index); };

        // Signed: the last position to scan from is negative in a short subject.
        sub32(lengthGPR, TrustedImm32(vectorLength + std::ranges::max(scan.probes, { }, &Probe::offset).offset), tempGPR);
        linkTo(branch32(GreaterThan, positionGPR, tempGPR), { Target::Kind::ReadNearEnd, row });

        if (!std::ranges::all_of(scan.probes, comparesBytes))
            loadConstant(repeated(0x0f, 0x0f), lowHalfMask);
        if (std::ranges::any_of(scan.probes, &Probe::truncates))
            loadConstant(repeated(0xff, 0), lowByteMask);
        for (unsigned i = 0; i < scan.probes.size(); ++i) {
            auto constants = constantsOf(scan.probes[i]);
            for (unsigned j = 0; j < constants.size(); ++j)
                loadConstant(constants[j], constant(i, j));
        }
        if (m_decodesPairs)
            move(positionGPR, nextPositionGPR);

        Label loop = label();
        for (unsigned i = 0; i < scan.probes.size(); ++i) {
            auto& probe = scan.probes[i];
            FPRReg value = i ? vectorRegister(1) : allHold;
            BaseIndex address = unitAddress(probe.offset, vectorLength);
            loadVector(address, value);
            if (!m_is8Bit) {
                loadVector(address.withOffset(vectorLength), other);
                if (probe.truncates) {
                    vectorAnd(bits, value, lowByteMask, value);
                    vectorAnd(bits, other, lowByteMask, other);
                }
                vectorNarrow(units, value, other, value, scratch);
            }

            if (!comparesBytes(probe)) {
                vectorUshr8(units, value, TrustedImm32(4), other);
                vectorAnd(bits, other, lowHalfMask, other);
                vectorAnd(bits, value, lowHalfMask, value);
                vectorSwizzle(constant(i, 0), value, value);
                vectorSwizzle(constant(i, 1), other, other);
                vectorAnd(bits, value, other, value);
                compareIntegerVector(Equal, bytes, value, other, value);
            } else if (probe.bytes.count() == 2) {
                compareIntegerVector(Equal, bytes, value, constant(i, 1), other);
                compareIntegerVector(Equal, bytes, value, constant(i, 0), value);
                vectorOr(bits, value, other, value);
            } else
                compareIntegerVector(Equal, bytes, value, constant(i, 0), value);
            if (i)
                vectorAnd(bits, allHold, value, allHold);
        }
#if CPU(X86_64)
        vectorBitmask(bytes, allHold, characterGPR, scratch);
#else
        vectorShrnInt8(allHold, 4, allHold);
        moveDoubleTo64(allHold, characterGPR);
#endif
        Jump found = branchTest64(NonZero, characterGPR);
        add32(TrustedImm32(vectorLength), positionGPR);
        branch32(BelowOrEqual, positionGPR, tempGPR).linkTo(loop, this);
        Jump isNearEnd = jump();

        found.link(this);
        countTrailingZeros64(characterGPR, characterGPR);
#if CPU(ARM64)
        urshift32(TrustedImm32(2), characterGPR);
#endif
        add32(characterGPR, positionGPR);
        isNearEnd.link(this);

        // Back to the lead surrogate if the scan stopped inside a pair.
        if (m_decodesPairs) {
            JumpList isOnBoundary;
            isOnBoundary.append(branch32(Equal, positionGPR, nextPositionGPR));
            load16(unitAddress(-1), characterGPR);
            isOnBoundary.append(branchOnSurrogate(false, characterGPR, 0xd800));
            sub32(TrustedImm32(1), positionGPR);
            isOnBoundary.link(this);
        }

        if (scan.changesContext)
            return emitBranchToStartState(Target::Kind::Read);
        goTo({ Target::Kind::Read, row });
    }

    LinearAutomaton& m_automaton;
    const LinearPattern& m_pattern;
    const LinearAlphabet& m_alphabet;
    const bool m_is8Bit;
    const bool m_decodesPairs;

    Vector<unsigned> m_mergedAction;
    Vector<uint64_t> m_visitsOfState;
    Vector<Scan> m_scans;

    HashMap<uint64_t, Block> m_blocks;
    std::optional<Target> m_fallThrough;
    Deque<Function<void()>> m_deferred;

    Vector<uint8_t> m_data;
    HashMap<uint64_t, unsigned> m_offsetOfData;
    std::optional<std::pair<unsigned, unsigned>> m_offsetsOfPages;
    Vector<std::pair<unsigned, Target>> m_jumpTableEntries;
};

void jitCompileLinear(LinearAutomaton& automaton, CharSize charSize, LinearCode& result)
{
    LinearGenerator(automaton, charSize).compile(result);
}

} } // namespace JSC::Yarr

#endif // ENABLE(YARR_LINEAR_JIT)
