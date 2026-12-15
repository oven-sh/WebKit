/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTInstance.h"
#include "AOTRegExpRecord.h"
#include "AOTStubHelpers.h"
#include "AOTStubRegisters.h"
#include "AOTVMState.h"
#include "JSCJSValueInlines.h"
#include "RegExpObject.h"
#include "StackManager.h"
#include "VM.h"
#include "YarrFlags.h"
#include "YarrJIT.h"
#include "YarrMatchingContextHolder.h"
#include <array>
#include <bit>
#include <memory>
#include <optional>
#include <span>
#include <wtf/MathExtras.h>
#include <wtf/NotFound.h>
#include <wtf/text/WTFString.h>

namespace JSC { namespace AOT {

static_assert(sizeof(std::unique_ptr<Yarr::YarrCodeBlock>) == sizeof(void*));
static_assert(sizeof(Yarr::MatchingContextHolder) == Yarr::MatchingContextHolder::offsetOfString() + sizeof(void*));
static_assert(sizeof(String) == sizeof(void*));

// The first is the string, which ends the context. The second is the RegExpObject or else the number of the record: see regExpOfStub().
inline constexpr unsigned maxSavedOperandsOfMatch = 3;
inline constexpr unsigned offsetOfSavedOperandsOfMatch = Yarr::MatchingContextHolder::offsetOfString();
inline constexpr unsigned sizeOfMatchFrame = roundUpToMultipleOf<stackAlignmentBytes()>(offsetOfSavedOperandsOfMatch + maxSavedOperandsOfMatch * sizeof(void*));
inline constexpr unsigned bytesPushedInMatchFrame = sizeOfMatchFrame + (isX86_64() ? 1 : 2) * sizeof(CPURegister);

inline constexpr int64_t noMatch = static_cast<int64_t>(notFound);

inline constexpr int32_t globalFlag = static_cast<int32_t>(Yarr::Flags::Global);
inline constexpr int32_t stickyFlag = static_cast<int32_t>(Yarr::Flags::Sticky);
inline constexpr int32_t hasIndicesFlag = static_cast<int32_t>(Yarr::Flags::HasIndices);
inline constexpr int32_t unicodeFlags = static_cast<int32_t>(Yarr::Flags::Unicode) | static_cast<int32_t>(Yarr::Flags::UnicodeSets);

inline constexpr ptrdiff_t offsetOfRegExpRecordBitFields = OBJECT_OFFSETOF(ImageRegExp, rawFlags) + sizeof(ImageRegExp::rawFlags);
static_assert(offsetOfRegExpRecordBitFields + 1 == OBJECT_OFFSETOF(ImageRegExp, rawSpecificPattern));

inline uint8_t regExpRecordBitFields(const ImageRegExp& record)
{
    return std::bit_cast<std::array<uint8_t, sizeof(ImageRegExp)>>(record)[offsetOfRegExpRecordBitFields];
}

[[nodiscard]] inline Jump branchIfHasNoFirstCharacters(StubAssembler& jit, GPRReg record)
{
    ImageRegExp recordWithBit { };
    recordWithBit.hasFirstCharacters = 1;
    return jit.branchTest8(CCallHelpers::Zero, Address(record, offsetOfRegExpRecordBitFields), TrustedImm32(regExpRecordBitFields(recordWithBit)));
}

inline void branchUnlessMatchCanBegin(StubAssembler& jit, GPRReg record, GPRReg characters, GPRReg distance, GPRReg span, MacroAssembler::JumpList& cannotMatch)
{
    RELEASE_ASSERT(noOverlap(record, characters, distance, span));
    auto loadDistanceAndSpan = [&](ptrdiff_t offset) {
        jit.load8(Address(characters), distance);
        jit.load8(Address(record, OBJECT_OFFSETOF(ImageRegExp, details) + offset), span);
        jit.sub32(span, distance);
        jit.load8(Address(record, OBJECT_OFFSETOF(ImageRegExp, details) + offset + 1), span);
    };
    loadDistanceAndSpan(0);
    Jump canBegin = jit.branch32(CCallHelpers::BelowOrEqual, distance, span);
    loadDistanceAndSpan(2);
    cannotMatch.append(jit.branch32(CCallHelpers::Above, distance, span));
    canBegin.link(&jit);
}

inline Address savedOperandOfMatch(size_t index)
{
    return Address(CCallHelpers::stackPointerRegister, offsetOfSavedOperandsOfMatch + index * sizeof(void*));
}

inline void pushMatchFrame(StubAssembler& jit, std::span<const GPRReg> savedOperands)
{
    RELEASE_ASSERT(savedOperands.size() <= maxSavedOperandsOfMatch);
    jit.emitFunctionPrologue();
    jit.subPtr(TrustedImm32(sizeOfMatchFrame), CCallHelpers::stackPointerRegister);
    jit.storePair64(savedOperands[0], savedOperands[1], savedOperandOfMatch(0));
    for (size_t index = 2; index < savedOperands.size(); ++index)
        jit.storePtr(savedOperands[index], savedOperandOfMatch(index));
}

inline void popMatchFrame(StubAssembler& jit, GPRReg answer, std::span<const GPRReg> savedOperands)
{
    jit.move(GPRInfo::returnValueGPR, answer);
    jit.loadPair64(savedOperandOfMatch(0), savedOperands[0], savedOperands[1]);
    for (size_t index = 2; index < savedOperands.size(); ++index)
        jit.loadPtr(savedOperandOfMatch(index), savedOperands[index]);
#if CPU(X86_64)
    jit.m_assembler.leave();
#else
    jit.emitFunctionEpilogue();
#endif
}

using ContextKind = Yarr::MatchingContextHolder::Kind;

// Leaves the VM in its register. Without a register for the stack limit, the context has none.
inline void storeMatchingContext(StubAssembler& jit, ContextKind kind, std::optional<GPRReg> start, GPRReg vm, std::optional<GPRReg> stackLimit)
{
    static_assert(Yarr::MatchingContextHolder::offsetOfStackLimit() == Yarr::MatchingContextHolder::offsetOfVM() + sizeof(void*));
    static_assert(Yarr::MatchingContextHolder::offsetOfStart() == Yarr::MatchingContextHolder::offsetOfKind() + sizeof(uint32_t));
    constexpr GPRReg sp = CCallHelpers::stackPointerRegister;
    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(vm)), vm);
    if (stackLimit) {
        jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(stackMirror) + StackManager::Mirror::offsetOfSoftStackLimit()), *stackLimit);
        jit.storePair64(vm, *stackLimit, Address(sp, Yarr::MatchingContextHolder::offsetOfVM()));
    } else
        jit.storePtr(vm, Address(sp, Yarr::MatchingContextHolder::offsetOfVM()));
    jit.store64(TrustedImm32(static_cast<int32_t>(kind)), Address(sp, Yarr::MatchingContextHolder::offsetOfKind()));
    if (start)
        jit.store32(*start, Address(sp, Yarr::MatchingContextHolder::offsetOfStart()));
}

inline void loadMatchOutput(StubAssembler& jit, GPRReg vm, GPRReg output)
{
    jit.loadPtr(Address(vm, VM::offsetOfAOTState() + VMState::offsetOfRegExpMatchOutput()), output);
}

inline void loadMatchOutput(StubAssembler& jit, GPRReg output)
{
    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(vm)), output);
    loadMatchOutput(jit, output, output);
}

inline void callMatchingCodeInFrame(StubAssembler& jit, ContextKind kind, std::span<const GPRReg> savedOperands, GPRReg subjectLength, std::optional<GPRReg> start, GPRReg answer, const auto& loadOutput, const auto& call)
{
    const GPRReg startArgument = jit.reuseScratch(StubRegister::A1);
    const GPRReg lengthArgument = jit.reuseScratch(StubRegister::A2);
    const GPRReg output = jit.reuseScratch(StubRegister::A3);
    const GPRReg context = jit.reuseScratch(StubRegister::A4);
    pushMatchFrame(jit, savedOperands);
    jit.move(subjectLength, lengthArgument);
    if (start)
        jit.move(*start, startArgument);
    else
        jit.move(TrustedImm32(0), startArgument);
    const GPRReg vm = context;
    storeMatchingContext(jit, kind, start, vm, subjectLength);
    loadOutput(vm, output);
    jit.move(CCallHelpers::stackPointerRegister, context);
    call();
    popMatchFrame(jit, answer, savedOperands);
}

inline Address matchOutputEntry(GPRReg output, unsigned index)
{
    return Address(output, index * sizeof(int));
}

[[nodiscard]] inline Jump branchIfReadOnlyLastIndex(StubAssembler& jit, GPRReg regExpObject)
{
    return jit.branchTest8(CCallHelpers::NonZero, Address(regExpObject, RegExpObject::offsetOfRegExpAndFlags()), TrustedImm32(RegExpObject::lastIndexIsNotWritableFlag));
}

inline void resetLastIndex(StubAssembler& jit, GPRReg regExpObject)
{
    jit.store64(TrustedImm64(JSValue::encode(jsNumber(0))), Address(regExpObject, RegExpObject::offsetOfLastIndex()));
}

inline void storeEndOfMatchInLastIndex(StubAssembler& jit, GPRReg regExpObject, GPRReg offsets, GPRReg scratch)
{
    jit.load32(matchOutputEntry(offsets, 1), scratch);
    boxInt32(jit, scratch, scratch);
    jit.store64(scratch, Address(regExpObject, RegExpObject::offsetOfLastIndex()));
}

inline void loadRegExp(StubAssembler& jit, GPRReg regExpObject, GPRReg regExp)
{
    jit.load64(Address(regExpObject, RegExpObject::offsetOfRegExpAndFlags()), regExp);
    jit.and64(TrustedImm32(static_cast<int32_t>(RegExpObject::regExpMask)), regExp);
}

struct MatchRecordRegisters {
    GPRReg regExp;
    GPRReg string;
    GPRReg offsets;
    GPRReg globalObject;
    GPRReg scratch;
};

void recordMatch(StubAssembler&, const MatchRecordRegisters&);

struct WideMatchRegisters {
    GPRReg answer;
    GPRReg string;
    GPRReg impl;
    GPRReg characters;
    GPRReg length;
};

void rejectMatchInsidePair(StubAssembler&, const WideMatchRegisters&, Label isSearched, JumpList& slowCases);

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
