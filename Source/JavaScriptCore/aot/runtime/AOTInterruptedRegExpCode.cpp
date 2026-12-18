/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTInterruptedRegExpCode.h"

#if ENABLE(AOT)

#include "AOTImage.h"
#include "AOTInstance.h"
#include "AOTRegExpRecords.h"
#include "AOTSchemaRuntimeOperations.h"
#include "AOTState.h"
#include "AOTStubBlob.h"
#include "AOTStubsRegExp.h"
#include "AOTStubsRegExpFrames.h"
#include "AOTVMState.h"
#include "JSCInlines.h"
#include "MachineContext.h"
#include "RegExpObject.h"
#include <algorithm>
#include <atomic>
#include <wtf/FixedVector.h>
#include <wtf/UnalignedAccess.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC::AOT {

std::span<const ImageRegExpCodePart> regExpCodePartsOf(const Image& image)
{
    auto words = spanReinterpretCast<const uint32_t>(image.section<uint8_t>(ImageSection::RegExpDetails));
    return spanReinterpretCast<const ImageRegExpCodePart>(words.last(words.back() + 1).first(words.back()));
}

struct RegExpSectionWithoutImage {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(RegExpSectionWithoutImage);

    std::span<const uint8_t> code;
    FixedVector<ImageRegExpCodePart> parts;
    const RegExpSectionWithoutImage* previous;
};

static std::atomic<const RegExpSectionWithoutImage*> lastRegExpSectionWithoutImage { nullptr };

void InterruptedRegExpCode::addSection(std::span<const uint8_t> code, std::span<const ImageRegExpCodePart> parts)
{
    auto* section = new RegExpSectionWithoutImage { code, { parts.begin(), parts.end() }, nullptr };
    while (!lastRegExpSectionWithoutImage.compare_exchange_weak(section->previous, section)) { }
}

static const uint8_t* interruptedInstruction(PlatformRegisters& registers)
{
    auto instructionPointer = MachineContext::instructionPointer(registers);
    return instructionPointer ? instructionPointer->untaggedPtr<const uint8_t*>() : nullptr;
}

std::optional<InterruptedRegExpCode> InterruptedRegExpCode::find(PlatformRegisters& registers)
{
    const uint8_t* pc = interruptedInstruction(registers);
    auto isIn = [&](std::span<const uint8_t> code) {
        return std::bit_cast<uintptr_t>(pc) - std::bit_cast<uintptr_t>(code.data()) < code.size();
    };

    if (const Image* image = Image::findByCodeAddress(pc); image && isIn(image->regExpCode()))
        return InterruptedRegExpCode(registers, image, image->regExpCode().data(), regExpCodePartsOf(*image), pc);
    for (auto* section = lastRegExpSectionWithoutImage.load(); section; section = section->previous) {
        if (isIn(section->code))
            return InterruptedRegExpCode(registers, nullptr, section->code.data(), section->parts.span(), pc);
    }
    return std::nullopt;
}

InterruptedRegExpCode::InterruptedRegExpCode(PlatformRegisters& registers, const Image* image, const uint8_t* code, std::span<const ImageRegExpCodePart> parts, const uint8_t* pc)
    : m_registers(registers)
    , m_code(code)
{
    uintptr_t stackPointer = MachineContext::gpr(registers, MacroAssembler::stackPointerRegister);
    auto takeReturnAddress = [&] {
#if CPU(ARM64)
        return removeCodePtrTag<const uint8_t*>(std::bit_cast<void*>(MachineContext::gpr(registers, ARM64Registers::lr)));
#else
        return *std::bit_cast<const uint8_t**>(std::exchange(stackPointer, stackPointer + sizeof(void*)));
#endif
    };

    RegExpCodeState state = findBody(parts, pc);
    // With its frame, the caller drops the call of a routine.
    if (state == RegExpCodeState::Routine && findBody(parts, takeReturnAddress()) == RegExpCodeState::Frame)
        state = RegExpCodeState::Frame;

    switch (state) {
    case RegExpCodeState::Entry:
    case RegExpCodeState::Unknown:
    case RegExpCodeState::Routine:
    case RegExpCodeState::Return:
    case RegExpCodeState::ReturnOfMatch:
        return;
    case RegExpCodeState::Frame:
        if (image) {
            auto* frame = MachineContext::framePointer<CallerFrameAndPC*>(registers);
            readFrameOfStub(*image, removeCodePtrTag(frame->returnPC), std::bit_cast<uintptr_t>(frame + 1));
        }
        break;
    case RegExpCodeState::NoFrame:
        if (image) {
            const void* returnAddress = takeReturnAddress();
            readFrameOfStub(*image, returnAddress, stackPointer);
        }
        break;
    case RegExpCodeState::MatcherWithLength:
    case RegExpCodeState::MatcherWithStart:
        readRegistersOfMatcher(*image, state);
        break;
    }
    m_canReturn = true;
}

RegExpCodeState InterruptedRegExpCode::findBody(std::span<const ImageRegExpCodePart> parts, const uint8_t* pc)
{
    size_t index = std::ranges::upper_bound(parts, static_cast<uint32_t>(pc - m_code), { }, &ImageRegExpCodePart::offset) - parts.begin();
    if (!index--)
        return RegExpCodeState::Unknown;
    RegExpCodeState state = parts[index].state();
    while (parts[index].state() != RegExpCodeState::Entry)
        --index;
    m_partsFromEntry = parts.subspan(index);
    return state;
}

// The string is resolved or a substring. Unlike a view of its StringImpl, this has no lifetime checks, which lock.
static StringView viewOfSubjectOfStub(JSString* string)
{
    auto* substring = string->isSubstring() ? static_cast<JSRopeString*>(string) : nullptr;
    const StringImpl& impl = *(substring ? substring->substringBase() : string)->tryGetValueImpl();
    auto viewIn = [&](auto characters) { return StringView(characters.subspan(substring ? substring->substringOffset() : 0, string->length())); };
    return impl.is8Bit() ? viewIn(impl.span8()) : viewIn(impl.span16());
}

static Yarr::MatchRequest matchOfRegExpRecord(const Image& image, uint32_t number, StringView subject, unsigned start, bool needsCaptures)
{
    const ImageRegExp& record = RegExpRecords(image).at(RegExpRecordID(number));
    ASSERT(!image.text().isCoded(StringID(record.pattern)));
    return { image.text().view(StringID(record.pattern)), record.flags(), subject, start, needsCaptures };
}

static Yarr::SampledMatch matchInFrameOfStub(SavedRegExpOperands kind, uintptr_t frame)
{
    const bool stringIsInFront = kind == SavedRegExpOperands::StringAndObject || kind == SavedRegExpOperands::StringAndRecord;
    auto* operands = std::bit_cast<const uintptr_t*>(frame + offsetOfSavedOperandsOfMatch);
    auto* string = std::bit_cast<JSString*>(operands[!stringIsInFront]);
    if (kind == SavedRegExpOperands::StringAndRecord)
        return { matchOfRegExpRecord(*string->vm().aotState().image, static_cast<uint32_t>(operands[1]), viewOfSubjectOfStub(string), 0, true), nullptr, string };

    auto* object = std::bit_cast<const RegExpObject*>(operands[stringIsInFront]);
    const unsigned start = kind == SavedRegExpOperands::ObjectAndStringFromLastIndex ? object->getLastIndex().asInt32() : 0;
    return { Yarr::MatchRequest::create(*object->regExp(), viewOfSubjectOfStub(string), start, true), object->regExp(), string };
}

void announceMatchOnFlatProgram(VM& vm)
{
    Yarr::RunningMatch& running = vm.m_runningMatch;
    if (!running.framePointerOfStub() || running.regExp())
        return;
    auto match = matchInFrameOfStub(SavedRegExpOperands::ObjectAndString, running.framePointerOfStub() - sizeOfMatchFrame);
    running.setString(match.string);
    running.beginInInterpreter(match.regExp, match.request.subject, 0, Yarr::RunningMatch::Goal::Captures);
}

// The stub sets both words for each match. The code does not mind a byte more of its stack limit, and a matcher does not read the length.
static constexpr uintptr_t markInStackLimit = 1;
static constexpr uintptr_t markInLengthOfMatcher = uintptr_t(1) << 32;

void InterruptedRegExpCode::readFrameOfStub(const Image& image, const void* returnAddress, uintptr_t stackPointer)
{
    CodeLocation caller = image.locate(returnAddress);
    if (caller.kind != CodeKind::Stub)
        return;
    std::span sites = image.stubReturnSites();
    auto site = std::ranges::lower_bound(sites, caller.offset, { }, &StubReturnSite::offset);
    RELEASE_ASSERT(site != sites.end() && site->offset == caller.offset && site->regExpOperands != SavedRegExpOperands::None);
    m_matchOfStub = matchInFrameOfStub(site->regExpOperands, stackPointer);
    m_wordWithMark = std::bit_cast<uintptr_t*>(stackPointer + Yarr::MatchingContext::offsetOfStackLimit());
}

void InterruptedRegExpCode::readRegistersOfMatcher(const Image& image, RegExpCodeState state)
{
    m_isMatcher = true;
    if (state == RegExpCodeState::MatcherWithLength)
        m_wordWithMark = &MachineContext::gpr(m_registers, gprOf(registerOfMatcherLength));
    uintptr_t end = MachineContext::gpr(m_registers, gprOf(registerOfMatcherEnd));
    size_t length = m_wordWithMark ? *m_wordWithMark & ~markInLengthOfMatcher : end - MachineContext::gpr(m_registers, gprOf(registerOfMatcherCharacters));
    auto record = WTF::unalignedLoad<uint32_t>(m_code + m_partsFromEntry.front().offset() + sizeOfMatcherHeader + offsetOfRecordOfMatcher);
    m_matchOfStub = Yarr::SampledMatch { matchOfRegExpRecord(image, record, std::span { std::bit_cast<const Latin1Character*>(end - length), length }, 0, false) };
}

std::optional<Yarr::SampledMatch> InterruptedRegExpCode::markMatchOfStub()
{
    if (m_wordWithMark) {
        const uintptr_t mark = m_isMatcher ? markInLengthOfMatcher : markInStackLimit;
        m_matchOfStub->isSameAsLast = triState(std::exchange(*m_wordWithMark, *m_wordWithMark | mark) & mark);
    }
    return m_matchOfStub;
}

void InterruptedRegExpCode::jumpTo(RegExpCodeState exit)
{
    RELEASE_ASSERT(std::exchange(m_canReturn, false));
    size_t index = 1;
    for (; m_partsFromEntry[index].state() != exit; ++index)
        RELEASE_ASSERT(m_partsFromEntry[index].state() != RegExpCodeState::Entry);
    MachineContext::setInstructionPointer(m_registers, const_cast<uint8_t*>(m_code) + m_partsFromEntry[index].offset());
}

void InterruptedRegExpCode::returnFromMatcher(std::span<const int, 2> bounds)
{
    ASSERT(m_isMatcher);
    auto characters = std::bit_cast<uintptr_t>(m_matchOfStub->request.subject.span8().data());
    MachineContext::gpr(m_registers, gprOf(registerOfMatchedStart)) = characters + bounds[0];
    MachineContext::gpr(m_registers, gprOf(registerOfMatchedEnd)) = characters + bounds[1];
    jumpTo(bounds[0] < 0 ? RegExpCodeState::Return : RegExpCodeState::ReturnOfMatch);
}

void InterruptedRegExpCode::returnWithoutAnswer()
{
    ASSERT(!m_isMatcher);
    MachineContext::gpr(m_registers, GPRInfo::returnValueGPR) = static_cast<intptr_t>(m_matchOfStub ? Yarr::JSRegExpResult::ErrorInternal : Yarr::JSRegExpResult::ErrorNoMatch);
    MachineContext::gpr(m_registers, GPRInfo::returnValueGPR2) = 0;
    jumpTo(RegExpCodeState::Return);
}

// It has the arguments of the code, whose place it takes. See CallsWithoutAnswer.
JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTFinishRegExpCode, int64_t, (uint32_t savedOperands, uint32_t, int32_t result, uint32_t* output, void* frameOfStub))
{
    Yarr::SampledMatch match = matchInFrameOfStub(static_cast<SavedRegExpOperands>(savedOperands), std::bit_cast<uintptr_t>(frameOfStub));
    const std::span offsets { std::bit_cast<int*>(output), match.regExp ? match.regExp->offsetVectorSize() : match.string->vm().aotState().sizeOfRegExpMatchOutput };
    Yarr::LinearFallback& fallback = Yarr::LinearFallback::forCurrentThread();
    if (static_cast<Yarr::JSRegExpResult>(result) == Yarr::JSRegExpResult::ErrorHitLimit)
        return fallback.didGiveUpUnannounced(match, offsets) ? offsets[0] : noMatch;
    // There is no answer if a sample on the way here has taken the match to have ended.
    match.isSameAsLast = TriState::True;
    return fallback.pollUnannounced(match, offsets) ? offsets[0] : static_cast<int64_t>(Yarr::JSRegExpResult::JITCodeFailure);
}

bool askMatchInPlaceToPoll(VM& vm, PlatformRegisters& registers)
{
    // The list does not change while the thread runs compiled code.
    auto* instance = std::bit_cast<Instance*>(MachineContext::gpr(registers, instanceGPR));
    if (!vm.hasCompiledCode() || !Image::findByCodeAddress(interruptedInstruction(registers)) || !vm.aotState().instances.contains(instance))
        return false;
    instance->regExpMatchMustPoll = true;
    return true;
}

// Returns null if the match goes on, and else the addresses of its bounds.
JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTPollInRegExpMatch, void*, (Instance* instance, uint32_t record, JSCell* owner, const Latin1Character* charactersUnlessAll, const Latin1Character* end, uint32_t start))
{
    instance->regExpMatchMustPoll = false;
    const Image& image = *instance->vm->aotState().image;
    JSString* string = asString(owner);
    const std::span subject { charactersUnlessAll ? charactersUnlessAll : end - string->length(), end };
    Vector<int, 32> offsets(2 * (RegExpRecords(image).at(RegExpRecordID(record)).numSubpatterns + 1));
    if (!Yarr::LinearFallback::forCurrentThread().pollUnannounced({ matchOfRegExpRecord(image, record, subject, start, true), nullptr, string }, offsets.mutableSpan()))
        return nullptr;
    auto& bounds = instance->state->boundsOfPolledRegExpMatch;
    bounds = offsets.map([&](int offset) { return offset < 0 ? nullptr : subject.data() + offset; });
    return bounds.mutableSpan().data();
}

} // namespace JSC::AOT

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

#endif // ENABLE(AOT)
