/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTExitOfStub.h"

#if ENABLE(AOT) && CPU(X86_64)

#include "StackAlignment.h"
#include "X86Assembler.h"
#include <algorithm>
#include <array>
#include <wtf/UnalignedAccess.h>
#include <wtf/Vector.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC { namespace AOT {

namespace {

// What follows an opcode.
enum class InstructionTail : uint8_t { Nothing, Byte, Word, ModRM, ModRMAndByte, ModRMAndWord, IsNotKnown };

constexpr InstructionTail tailOfOneByteOpcode(uint8_t opcode)
{
    using enum InstructionTail;
    if (opcode < 0x40) {
        constexpr std::array tails { ModRM, ModRM, ModRM, ModRM, Byte, Word, IsNotKnown, IsNotKnown };
        return tails[opcode & 7];
    }
    if (opcode >> 4 == 0x5 || (opcode >= 0x90 && opcode <= 0x99) || opcode >> 2 == 0xa4 >> 2 || (opcode >= 0xaa && opcode <= 0xaf))
        return Nothing;
    if (opcode >> 4 == 0x7 || opcode >> 3 == 0xb0 >> 3)
        return Byte;
    if (opcode >> 3 == 0xb8 >> 3)
        return Word;
    if ((opcode >= 0x84 && opcode <= 0x8b) || opcode >> 2 == 0xd0 >> 2)
        return ModRM;
    switch (opcode) {
    case 0xc3:
    case 0xc9:
    case 0xcc:
    case 0xf5:
    case 0xf8:
    case 0xf9:
    case 0xfc:
    case 0xfd:
        return Nothing;
    case 0x6a:
    case 0xa8:
    case 0xeb:
        return Byte;
    case 0x68:
    case 0xa9:
    case 0xe8:
    case 0xe9:
        return Word;
    case 0x63:
    case 0x8d:
    case 0xf6:
    case 0xf7:
    case 0xfe:
    case 0xff:
        return ModRM;
    case 0x6b:
    case 0x80:
    case 0x83:
    case 0xc0:
    case 0xc1:
    case 0xc6:
        return ModRMAndByte;
    case 0x69:
    case 0x81:
    case 0xc7:
        return ModRMAndWord;
    default:
        return IsNotKnown;
    }
}

constexpr InstructionTail tailOfOpcodeInFirstMap(uint8_t opcode)
{
    using enum InstructionTail;
    if (opcode == 0x31 || opcode == 0x77 || opcode == 0xa2 || opcode >> 3 == 0xc8 >> 3)
        return Nothing;
    if (opcode >> 2 == 0x70 >> 2 || opcode == 0xa4 || opcode == 0xac || opcode == 0xba || opcode == 0xc2 || (opcode >= 0xc4 && opcode <= 0xc6))
        return ModRMAndByte;
    if (opcode == 0x0d || (opcode >= 0x10 && opcode <= 0x1f) || opcode >> 3 == 0x28 >> 3 || (opcode >= 0x40 && opcode <= 0x7f) || opcode >> 4 == 0x9 || opcode == 0xa3 || opcode == 0xa5 || opcode >= 0xab)
        return ModRM;
    return IsNotKnown;
}

template<InstructionTail (*tailOf)(uint8_t)>
constexpr auto instructionTails = [] {
    std::array<InstructionTail, 256> tails;
    for (unsigned opcode = 0; opcode < tails.size(); ++opcode)
        tails[opcode] = tailOf(opcode);
    return tails;
}();

class StubInstructionDecoder {
public:
    using Kind = StubInstruction::Kind;

    static constexpr unsigned maxNumberOfPrefixes = 3;
    static constexpr size_t maxBytesRead = maxNumberOfPrefixes + 12;

    explicit StubInstructionDecoder(const uint8_t* code)
        : m_start(code)
        , m_next(code)
    {
    }

    StubInstruction decode()
    {
        constexpr std::array<uint8_t, 6> prefixes { 0x64, 0x65, 0x66, 0xf0, 0xf2, 0xf3 };
        for (unsigned count = 0; count < maxNumberOfPrefixes && std::ranges::contains(prefixes, *m_next); ++count)
            m_hasShortOperands |= *m_next++ == 0x66;
        if (*m_next >> 4 == 0x4)
            m_rex = *m_next++;
        uint8_t opcode = *m_next++;
        switch (opcode) {
        case 0x0f:
            return decodeBehindEscape(*m_next++);
        case 0xc5:
            ++m_next;
            return decodeInMap(1);
        case 0xc4:
            m_next += 2;
            return decodeInMap(m_next[-2] & 0x1f);
        default:
            return decodeOneByteOpcode(opcode);
        }
    }

private:
    static constexpr uint8_t rexB = 1;
    static constexpr uint8_t rexR = 4;
    static constexpr uint8_t rexW = 8;

    StubInstruction end(Kind kind, int32_t operand = 0) const { return { kind, static_cast<uint8_t>(m_next - m_start), operand }; }
    unsigned registerNumber(unsigned lowBits, uint8_t rexBit) const { return (lowBits & 7) | (m_rex & rexBit ? 8 : 0); }
    unsigned mode() const { return m_modRM >> 6; }
    unsigned extensionOfOpcode() const { return m_modRM >> 3 & 7; }
    unsigned regField() const { return registerNumber(m_modRM >> 3, rexR); }
    std::optional<unsigned> registerInRMField() const { return mode() == 3 ? std::optional { registerNumber(m_modRM, rexB) } : std::nullopt; }

    template<typename Integer>
    int32_t take()
    {
        m_next += sizeof(Integer);
        return WTF::unalignedLoad<Integer>(m_next - sizeof(Integer));
    }

    int32_t takeWord() { return m_hasShortOperands && !(m_rex & rexW) ? take<int16_t>() : take<int32_t>(); }

    void takeModRM()
    {
        m_modRM = *m_next++;
        if (mode() == 3)
            return;
        bool hasScaleIndexBase = (m_modRM & 7) == X86Registers::esp;
        unsigned base = (hasScaleIndexBase ? *m_next++ : m_modRM) & 7;
        if (mode() == 1)
            m_displacement = take<int8_t>();
        else if (mode() == 2 || base == X86Registers::ebp)
            m_displacement = take<int32_t>();
    }

    bool takeTail(InstructionTail tail)
    {
        using enum InstructionTail;
        if (tail == ModRM || tail == ModRMAndByte || tail == ModRMAndWord)
            takeModRM();
        if (tail == Byte || tail == ModRMAndByte)
            m_immediate = take<int8_t>();
        if (tail == Word || tail == ModRMAndWord)
            m_immediate = takeWord();
        return tail != IsNotKnown;
    }

    // None of these is used on the stack pointer or on the frame pointer.
    StubInstruction decodeInMap(unsigned map)
    {
        using enum InstructionTail;
        uint8_t opcode = *m_next++;
        return end(takeTail(map == 1 ? instructionTails<tailOfOpcodeInFirstMap>[opcode] : map == 2 ? ModRM : map == 3 ? ModRMAndByte : IsNotKnown) ? Kind::Other : Kind::Unknown);
    }

    StubInstruction decodeBehindEscape(uint8_t opcode)
    {
        if (opcode == 0x0b)
            return end(Kind::Trap);
        if (opcode >> 4 == 0x8) {
            int32_t distance = take<int32_t>();
            return end(Kind::Branch, distance);
        }
        if (opcode == 0x38 || opcode == 0x3a)
            return decodeInMap(opcode == 0x38 ? 2 : 3);
        --m_next;
        return decodeInMap(1);
    }

    std::optional<unsigned> registerWrittenBy(uint8_t opcode) const
    {
        constexpr unsigned extensionOfCompare = 7;
        bool isArithmetic = opcode < 0x38;
        if ((isArithmetic && (opcode & 7) == 3) || opcode == 0x63 || opcode == 0x8b || opcode == 0x8d)
            return regField();
        if ((isArithmetic && (opcode & 7) == 1) || opcode == 0x89 || opcode == 0xc7 || ((opcode == 0x81 || opcode == 0x83) && extensionOfOpcode() != extensionOfCompare))
            return registerInRMField();
        if (opcode >> 3 == 0xb8 >> 3)
            return registerNumber(opcode, rexB);
        return std::nullopt;
    }

    StubInstruction decodeOneByteOpcode(uint8_t opcode)
    {
        constexpr int32_t noRegister = -1;
        if (!takeTail(instructionTails<tailOfOneByteOpcode>[opcode]))
            return end(Kind::Unknown);
        if (opcode >> 3 == 0xb8 >> 3 && (m_rex & rexW))
            take<int32_t>();
        if (opcode == 0xf6 && extensionOfOpcode() < 2)
            take<int8_t>();
        if (opcode == 0xf7 && extensionOfOpcode() < 2)
            takeWord();

        if (opcode >> 4 == 0x5)
            return end(opcode & 8 ? Kind::Pop : Kind::Push, registerNumber(opcode, rexB));
        if (opcode >> 4 == 0x7)
            return end(Kind::Branch, m_immediate);
        switch (opcode) {
        case 0x68:
        case 0x6a:
            return end(Kind::Push, noRegister);
        case 0xc3:
            return end(Kind::Return);
        case 0xc9:
            return end(Kind::Leave);
        case 0xcc:
            return end(Kind::Trap);
        case 0xe9:
        case 0xeb:
            return end(Kind::Jump, m_immediate);
        case 0xff:
            if (extensionOfOpcode() == 4)
                return end(Kind::IndirectJump);
            if (extensionOfOpcode() == 6)
                return end(Kind::Push, noRegister);
            return end(extensionOfOpcode() <= 2 ? Kind::Other : Kind::Unknown);
        default:
            break;
        }

        std::optional<unsigned> written = registerWrittenBy(opcode);
        std::optional<unsigned> moved = opcode == 0x89 ? std::optional { regField() } : opcode == 0x8b ? registerInRMField() : std::nullopt;
        if (written == X86Registers::ebp)
            return end(moved == X86Registers::esp ? Kind::MoveStackPointerToFramePointer : Kind::SetFramePointerOtherwise);
        if (written != X86Registers::esp)
            return end(Kind::Other);
        if (moved == X86Registers::ebp)
            return end(Kind::SetStackPointerOffFramePointer);
        if (opcode == 0x8d && mode() && registerNumber(m_modRM, rexB) == X86Registers::ebp)
            return end(Kind::SetStackPointerOffFramePointer, m_displacement);
        constexpr unsigned extensionOfAdd = 0;
        constexpr unsigned extensionOfSubtract = 5;
        if ((opcode == 0x81 || opcode == 0x83) && (extensionOfOpcode() == extensionOfAdd || extensionOfOpcode() == extensionOfSubtract))
            return end(Kind::AddToStackPointer, extensionOfOpcode() == extensionOfAdd ? m_immediate : -m_immediate);
        return end(Kind::SetStackPointerOtherwise);
    }

    const uint8_t* m_start;
    const uint8_t* m_next;
    bool m_hasShortOperands { false };
    uint8_t m_rex { 0 };
    uint8_t m_modRM { 0 };
    int32_t m_displacement { 0 };
    int32_t m_immediate { 0 };
};

class WayThroughStubs {
public:
    using Word = void* const;

    WayThroughStubs(std::span<const uint8_t> sharedCode, const SampledRegisters& registers)
        : offset(static_cast<const uint8_t*>(registers.pc) - sharedCode.data())
        , m_stackPointer(static_cast<Word*>(registers.stackPointer))
        , m_framePointer(static_cast<Word*>(registers.framePointer))
        , m_endOfWordsPushed(m_stackPointer)
        , m_valueOfScratchRegister(&registers.macroScratchRegister)
    {
        constexpr uint8_t pushOfFramePointer = 0x55;
        if (offset && sharedCode[offset - 1] == pushOfFramePointer && decodeStubInstruction(sharedCode.subspan(offset)).kind == StubInstruction::Kind::MoveStackPointerToFramePointer) {
            --offset;
            ++m_stackPointer;
        }
    }

    // False if it leads nowhere.
    SUPPRESS_ASAN bool execute(const StubInstruction& instruction, const SampledRegisters& registers, const SuspendedThreadStack& stack)
    {
        using enum StubInstruction::Kind;
        bool frameIsThatOfCaller = !m_recordMade && m_framePointer != registers.framePointer;
        switch (instruction.kind) {
        case Push:
            return push(instruction.operand);
        case Leave:
            m_stackPointer = m_framePointer;
            return !frameIsThatOfCaller && pop(X86Registers::ebp, stack);
        case Pop:
            return pop(instruction.operand, stack);
        case AddToStackPointer:
            // It drops the return address of a function, whose frame it has taken down.
            if (instruction.operand > 0 && m_stackPointer == static_cast<Word*>(registers.framePointer) + 1)
                return false;
            if (m_stackPointer)
                m_stackPointer += instruction.operand / static_cast<int32_t>(sizeof(Word));
            return true;
        case SetStackPointerOffFramePointer:
            if (frameIsThatOfCaller)
                return false;
            m_stackPointer = m_framePointer + instruction.operand / static_cast<int32_t>(sizeof(Word));
            return true;
        case SetStackPointerOtherwise:
            m_stackPointer = nullptr;
            return true;
        case MoveStackPointerToFramePointer:
            m_framePointer = m_stackPointer;
            return m_stackPointer == m_recordMade;
        case Other:
            m_valueOfScratchRegister = nullptr;
            return true;
        case Branch:
        case Jump:
            return true;
        case SetFramePointerOtherwise:
        case IndirectJump:
        case Return:
        case Trap:
        case Unknown:
            return false;
        }
        RELEASE_ASSERT_NOT_REACHED();
    }

    SUPPRESS_ASAN std::optional<ExitOfStub> exitWithReturnAddressOnTop(const SuspendedThreadStack& stack, bool mayBeBelowSpilledArguments) const
    {
        Word* returnAddress = m_stackPointer && !m_recordMade ? findValueOf(m_stackPointer, stack) : nullptr;
        if (!returnAddress)
            return std::nullopt;
        return ExitOfStub { *returnAddress, m_stackPointer + 1, std::bit_cast<CallFrame*>(m_framePointer), mayBeBelowSpilledArguments };
    }

    bool isAlignedForCall() const { return !(std::bit_cast<uintptr_t>(m_stackPointer) % stackAlignmentBytes()); }

    size_t offset;

private:
    // See emitSpillArgumentRegisters().
    static constexpr int32_t scratchRegister = X86Registers::r11;

    // Where it is now. Null if that is not known.
    Word* findValueOf(Word* word, const SuspendedThreadStack& stack) const
    {
        if (word == m_wordPushedFromScratchRegister)
            return m_valuePushedFromScratchRegister;
        return word >= m_endOfWordsPushed && stack.contains(word) ? word : nullptr;
    }

    bool push(int32_t reg)
    {
        if (!m_stackPointer)
            return true;
        m_endOfWordsPushed = std::max(m_endOfWordsPushed, m_stackPointer--);
        if (reg == scratchRegister || m_stackPointer == m_wordPushedFromScratchRegister) {
            m_wordPushedFromScratchRegister = m_stackPointer;
            m_valuePushedFromScratchRegister = reg == scratchRegister ? m_valueOfScratchRegister : nullptr;
        }
        if (reg != X86Registers::ebp)
            return true;
        m_framePointerInRecordMade = m_framePointer;
        return !std::exchange(m_recordMade, m_stackPointer);
    }

    SUPPRESS_ASAN bool pop(int32_t reg, const SuspendedThreadStack& stack)
    {
        if (!m_stackPointer)
            return reg != X86Registers::ebp;
        Word* word = m_stackPointer++;
        if (reg == scratchRegister)
            m_valueOfScratchRegister = findValueOf(word, stack);
        if (reg != X86Registers::ebp)
            return true;
        if (word != m_framePointer || !stack.contains(word))
            return false;
        m_framePointer = std::exchange(m_recordMade, nullptr) ? m_framePointerInRecordMade : static_cast<Word*>(*word);
        return true;
    }

    Word* m_stackPointer;
    Word* m_framePointer;
    Word* m_endOfWordsPushed;
    Word* m_recordMade { nullptr };
    Word* m_framePointerInRecordMade { nullptr };
    Word* m_valueOfScratchRegister;
    Word* m_wordPushedFromScratchRegister { nullptr };
    Word* m_valuePushedFromScratchRegister { nullptr };
};

} // anonymous namespace

StubInstruction decodeStubInstruction(std::span<const uint8_t> code)
{
    if (code.size() >= StubInstructionDecoder::maxBytesRead) [[likely]]
        return StubInstructionDecoder(code.data()).decode();
    std::array<uint8_t, StubInstructionDecoder::maxBytesRead> padded { };
    std::ranges::copy(code, padded.begin());
    return StubInstructionDecoder(padded.data()).decode();
}

std::optional<ExitOfStub> findExitOfStub(std::span<const uint8_t> sharedCode, const SampledRegisters& registers, const SuspendedThreadStack& stack)
{
    using enum StubInstruction::Kind;
    // The thread is suspended, and may hold the lock of the allocator.
    constexpr unsigned maxInstructions = 1024;
    constexpr size_t maxWaysToTry = 32;
    constexpr size_t maxTargetsSeen = 96;
    Vector<WayThroughStubs, maxWaysToTry> waysToTry;
    Vector<size_t, maxTargetsSeen> targetsSeen;
    // What throws does not take down the frame record that it makes.
    std::optional<ExitOfStub> aboveFirstRecordMade;

    waysToTry.constructAndAppend(sharedCode, registers);
    unsigned numberOfInstructions = 0;
    while (!waysToTry.isEmpty()) {
        WayThroughStubs way = waysToTry.takeLast();
        while (way.offset < sharedCode.size()) {
            if (++numberOfInstructions > maxInstructions)
                return aboveFirstRecordMade;
            StubInstruction instruction = decodeStubInstruction(sharedCode.subspan(way.offset));
            way.offset += instruction.size;
            size_t target = way.offset + instruction.operand;
            bool jumpsOut = instruction.kind == IndirectJump || (instruction.kind == Jump && target >= sharedCode.size());
            // What a function is resumed with has no return address on top.
            if (instruction.kind == Return || (jumpsOut && !way.isAlignedForCall())) {
                if (auto exit = way.exitWithReturnAddressOnTop(stack, false))
                    return exit;
            }
            if (!aboveFirstRecordMade && instruction.kind == Push && instruction.operand == X86Registers::ebp)
                aboveFirstRecordMade = way.exitWithReturnAddressOnTop(stack, true);
            if (!way.execute(instruction, registers, stack))
                break;
            if (instruction.kind != Branch && instruction.kind != Jump)
                continue;
            bool hasBeenSeen = targetsSeen.contains(target);
            if (instruction.kind == Jump) {
                if (hasBeenSeen)
                    break;
                way.offset = target;
            } else {
                if (hasBeenSeen || waysToTry.size() == maxWaysToTry)
                    continue;
                waysToTry.append(way);
                waysToTry.last().offset = target;
            }
            if (targetsSeen.size() < maxTargetsSeen)
                targetsSeen.append(target);
        }
    }
    return aboveFirstRecordMade;
}

} } // namespace JSC::AOT

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

#endif // ENABLE(AOT) && CPU(X86_64)
