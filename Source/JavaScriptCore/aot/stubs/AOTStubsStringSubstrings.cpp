/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTStubsStrings.h"

#if ENABLE(AOT)

#include "AOTInstance.h"
#include "AOTStubHelpers.h"
#include "AOTStubRegisters.h"
#include "JSString.h"
#include "RegisterSet.h"
#include "SmallStrings.h"
#include <wtf/Vector.h>
#include <wtf/text/StringImpl.h>

namespace JSC { namespace AOT {

static_assert(StringImpl::flagIs8Bit() == JSRopeString::is8BitInPointer);
static constexpr int32_t emptyPairBits = static_cast<int32_t>(0xff80ff80);
static_assert(JSRopeString::offsetOfFiber0() == sizeof(EncodedJSValue) && JSRopeString::offsetOfLength() == 2 * sizeof(EncodedJSValue));
static_assert(maxSingleCharacterString == 0xff);

// For a substring that is shorter than JSRopeString::minLengthOfSubstringOfLongBase: jumps unless the base is short and in a
// buffer of its own, which makes the substring a rope. JSRopeString::shouldMakeSubstringRope() says what the rest is, and an
// operation asks it. `impl` is the StringImpl of the base.
static JumpList branchIfShortSubstringIsLeftToOperation(StubAssembler& jit, GPRReg impl, GPRReg scratch)
{
    JumpList isLeftToOperation;
    isLeftToOperation.append(jit.branch32(CCallHelpers::Above, Address(impl, StringImpl::lengthMemoryOffset()), TrustedImm32(JSRopeString::maxBaseLengthForShortSubstring)));
    jit.load32(Address(impl, StringImpl::flagsOffset()), scratch);
    jit.and32(TrustedImm32(StringImpl::maskBufferOwnership()), scratch);
    isLeftToOperation.append(jit.branch32(CCallHelpers::Equal, scratch, TrustedImm32(StringImpl::BufferSubstring)));
    return isLeftToOperation;
}

AssemblyHelpers::FreeListRefill makeSubstringOfFlatString(StubAssembler& jit, const FlatSubstringRegisters& registers, JumpList& fails)
{
    const auto [string, start, length, result, firstScratch, secondScratch, alsoKept] = registers;
    RELEASE_ASSERT(noOverlap(string, start, length, result, firstScratch, secondScratch, instanceGPR) && result == GPRInfo::returnValueGPR);
    RegisterSet lostToLeaf = registersClobberedByPreserveMostLeaves();
    lostToLeaf.add(leafArgumentGPR(0), IgnoreVectors);
    lostToLeaf.add(leafArgumentGPR(1), IgnoreVectors);
    RegisterSet kept = alsoKept;
    kept.merge(RegisterSet(string, start, length));
    kept.filter(lostToLeaf);
    Vector<GPRReg, 8> savedAroundLeaf;
    kept.forEach([&](Reg reg) {
        savedAroundLeaf.append(reg.gpr());
    });

    jit.loadPtr(Address(string, JSString::offsetOfValue()), firstScratch);
    Jump isWhole = jit.branch32(CCallHelpers::Equal, length, Address(firstScratch, StringImpl::lengthMemoryOffset()));
    Jump isAtMostTwo = jit.branch32(CCallHelpers::BelowOrEqual, length, TrustedImm32(2));
    Jump isShort = jit.branch32(CCallHelpers::Below, length, TrustedImm32(JSRopeString::minLengthOfSubstringOfLongBase));

    Label makesRope = jit.label();
    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_PREFIX_OFFSET(ropeStringAllocator)), firstScratch);
    Label hasAllocator = jit.label();
    fails.append(jit.branchTestPtr(CCallHelpers::Zero, firstScratch));
    AssemblyHelpers::FreeListRefill refill = allocateCellWithLateRefill(jit, result, firstScratch, secondScratch, fails);
    jit.loadPtr(Address(string, JSString::offsetOfValue()), firstScratch);
    jit.load32(Address(firstScratch, StringImpl::flagsOffset()), firstScratch);
    jit.and32(TrustedImm32(JSRopeString::is8BitInPointer), firstScratch);
    jit.or64(TrustedImm32(JSString::isRopeInPointer | JSRopeString::isSubstringInPointer), firstScratch);
    jit.load64(Address(instanceGPR, AOT_INSTANCE_PREFIX_OFFSET(stringHeader)), secondScratch);
    jit.storePair64(secondScratch, firstScratch, result, TrustedImm32(0));
    jit.move(string, firstScratch);
    packSubstringFibers(jit, firstScratch, start, length, secondScratch);
    jit.storePair64(secondScratch, firstScratch, result, TrustedImm32(2 * sizeof(EncodedJSValue)));
    Label isMade = jit.label();

    jit.addOutOfLinePart([registers, savedAroundLeaf, isAtMostTwo, isShort, isWhole, makesRope, hasAllocator, isMade](StubAssembler& part) {
        const auto [string, start, length, result, characters, codeUnit, alsoKept] = registers;
        JumpList isShortOfBase;
        JumpList isShortOfLoadedBase;
        isWhole.link(&part);
        part.move(string, result);
        part.jump().linkTo(isMade, &part);

        isAtMostTwo.link(&part);
        Jump isAtMostOne = part.branch32(CCallHelpers::BelowOrEqual, length, TrustedImm32(1));
        isShortOfLoadedBase.append(part.branchTest32(CCallHelpers::NonZero, Address(characters, StringImpl::flagsOffset()), TrustedImm32(StringImpl::flagIs8Bit())));
        part.loadPtr(Address(characters, StringImpl::dataOffset()), characters);
        part.load32(BaseIndex(characters, start, CCallHelpers::TimesTwo), codeUnit);
        isShortOfBase.append(part.branchTest32(CCallHelpers::NonZero, codeUnit, TrustedImm32(emptyPairBits)));
        part.preserving(savedAroundLeaf.span(), [&] {
            part.recordClobbers(RegisterSet { leafArgumentGPR(0), leafArgumentGPR(1) });
            part.move(codeUnit, leafFunctionGPR);
            part.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(vm)), leafArgumentGPR(0));
            part.move(leafFunctionGPR, leafArgumentGPR(1));
            part.callLeaf(Entry::operationAOTFindKeptStringOfTwoCharacters, WTF::roundUpToMultipleOf<stackAlignmentBytes()>(savedAroundLeaf.size() * sizeof(CPURegister)));
        });
        part.branchTestPtr(CCallHelpers::NonZero, result).linkTo(isMade, &part);
        Label isLeftToCaller = part.label();
        part.move(TrustedImm32(0), characters);
        part.jump().linkTo(hasAllocator, &part);

        isAtMostOne.link(&part);
        part.loadPtr(Address(instanceGPR, AOT_INSTANCE_PREFIX_OFFSET(emptyString)), result);
        part.branchTest32(CCallHelpers::Zero, length).linkTo(isMade, &part);
        part.load32(Address(characters, StringImpl::flagsOffset()), codeUnit);
        part.loadPtr(Address(characters, StringImpl::dataOffset()), characters);
        Jump isWide = part.branchTest32(CCallHelpers::Zero, codeUnit, TrustedImm32(StringImpl::flagIs8Bit()));
        part.load8(BaseIndex(characters, start, CCallHelpers::TimesOne), codeUnit);
        Jump hasCodeUnit = part.jump();
        isWide.link(&part);
        part.load16(BaseIndex(characters, start, CCallHelpers::TimesTwo), codeUnit);
        isShortOfBase.append(part.branch32(CCallHelpers::Above, codeUnit, TrustedImm32(maxSingleCharacterString)));
        hasCodeUnit.link(&part);
        part.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(singleCharacterStrings)), characters);
        part.loadPtr(BaseIndex(characters, codeUnit, CCallHelpers::TimesEight), result);
        part.jump().linkTo(isMade, &part);

        // The caller's operation makes what this stub does not know to be a rope.
        isShortOfBase.link(&part);
        part.loadPtr(Address(string, JSString::offsetOfValue()), characters);
        isShort.link(&part);
        isShortOfLoadedBase.link(&part);
        branchIfShortSubstringIsLeftToOperation(part, characters, codeUnit).linkTo(isLeftToCaller, &part);
        part.jump().linkTo(makesRope, &part);
    });
    return refill;
}

StubSignature signatureOfCharacterAt(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1), gprOf(StubRegister::A2) }); }

void generateCharacterAt(StubAssembler& jit)
{
    const GPRReg string = jit.operand(0);
    const GPRReg position = jit.operand(1);
    const GPRReg codeUnit = jit.result();
    const GPRReg characters = jit.allocateScratch(StubRegister::T9);
    const GPRReg end = jit.reuseScratch(StubRegister::A3);

    JumpList isOther;
    jit.loadPtr(Address(string, JSString::offsetOfValue()), characters);
    isOther.append(jit.branchIfRopeStringImpl(characters));
    isOther.append(jit.branchTest32(CCallHelpers::Zero, Address(characters, StringImpl::flagsOffset()), TrustedImm32(StringImpl::flagIs8Bit())));
    jit.loadPtr(Address(characters, StringImpl::dataOffset()), characters);
    jit.load8(BaseIndex(characters, position, CCallHelpers::TimesOne), codeUnit);
    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(singleCharacterStrings)), characters);
    jit.loadPtr(BaseIndex(characters, codeUnit, CCallHelpers::TimesEight), jit.result());
    jit.returnToCaller();

    isOther.link(&jit);
    jit.add64(TrustedImm32(1), position, end);
    jit.jumpToStub(substring().withCallerFrame(jit.key().callerFrame()));
}

StubSignature signatureOfSubstring(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1), gprOf(StubRegister::A2), gprOf(StubRegister::A3) }); }

void generateSubstring(StubAssembler& jit)
{
    const GPRReg string = jit.operand(0);
    const GPRReg from = jit.operand(1);
    const GPRReg to = jit.operand(2);
    const GPRReg result = jit.result();
    constexpr StubRegister spanRegister = StubRegister::T9;
#if CPU(ARM64)
    constexpr StubRegister fiberRegister = StubRegister::T11;
    const GPRReg flags = jit.allocateScratch(StubRegister::T12);
    const GPRReg base = jit.allocateScratch(StubRegister::T13);
    const GPRReg start = jit.allocateScratch(StubRegister::T14);
#else
    constexpr StubRegister fiberRegister = StubRegister::T10;
    const GPRReg flags = jit.allocateScratch(StubRegister::T11);
    const GPRReg base = jit.allocateScratch(StubRegister::T12);
    const GPRReg start = jit.allocateScratch(StubRegister::T13);
#endif
    const GPRReg span = jit.allocateScratch(spanRegister);
    const GPRReg fiber = jit.allocateScratch(fiberRegister);
    const GPRReg allocator = jit.reuseScratch(fiberRegister);
    const GPRReg scratch = jit.reuseScratch(spanRegister);

    JumpList fails;
    JumpList isWhole;
    jit.sub64(to, from, span);
    jit.loadPtr(Address(string, JSString::offsetOfValue()), fiber);
    Jump isRope = jit.branchIfRopeStringImpl(fiber);
    isWhole.append(jit.branch32(CCallHelpers::Equal, span, Address(fiber, StringImpl::lengthMemoryOffset())));
    Jump isAtMostTwo = jit.branch64(CCallHelpers::LessThanOrEqual, span, TrustedImm32(2));
    Jump isShort = jit.branch64(CCallHelpers::LessThan, span, TrustedImm32(JSRopeString::minLengthOfSubstringOfLongBase));
    Label makesRope = jit.label();
    jit.load32(Address(fiber, StringImpl::flagsOffset()), flags);
    jit.move(string, base);
    jit.move(from, start);

    Label isReady = jit.label();
    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_PREFIX_OFFSET(ropeStringAllocator)), allocator);
    fails.append(jit.branchTestPtr(CCallHelpers::Zero, allocator));
    AssemblyHelpers::FreeListRefill refill = allocateCellWithLateRefill(jit, result, allocator, scratch, fails);
    jit.load64(Address(instanceGPR, AOT_INSTANCE_PREFIX_OFFSET(stringHeader)), scratch);
    jit.and32(TrustedImm32(JSRopeString::is8BitInPointer), flags);
    jit.or64(TrustedImm32(JSString::isRopeInPointer | JSRopeString::isSubstringInPointer), flags);
    jit.storePair64(scratch, flags, result, TrustedImm32(0));
    jit.sub64(to, from, span);
    const GPRReg lengthWord = flags;
    const GPRReg upperWord = base;
    packSubstringFibers(jit, base, start, span, lengthWord);
    jit.storePair64(lengthWord, upperWord, result, TrustedImm32(2 * sizeof(EncodedJSValue)));
    fenceAfterAllocation(jit);
    jit.returnToCaller();

    isRope.link(&jit);
    isWhole.append(jit.branch32(CCallHelpers::Equal, span, Address(string, JSRopeString::offsetOfLength())));
    Jump isAtMostTwoOfRope = jit.branch64(CCallHelpers::LessThanOrEqual, span, TrustedImm32(2));
    Jump isShortPartOfRope = jit.branch64(CCallHelpers::LessThan, span, TrustedImm32(JSRopeString::minLengthOfSubstringOfLongBase));
    fails.append(jit.branchTestPtr(CCallHelpers::Zero, fiber, TrustedImm32(JSRopeString::isSubstringInPointer)));
    jit.move(fiber, flags);
    loadSubstringBaseAndOffset(jit, string, base, start);
    jit.add64(from, start);
    jit.jump().linkTo(isReady, &jit);

    isWhole.link(&jit);
    returnResult(jit, string);

    // A short substring of a substring is one of the base of that one. `span` is computed again.
    isAtMostTwoOfRope.link(&jit);
    Jump isNotTwoOfRope = jit.branch64(CCallHelpers::NotEqual, span, TrustedImm32(2));
    Jump isTwoNarrowOfRope = jit.branchTestPtr(CCallHelpers::NonZero, fiber, TrustedImm32(JSRopeString::is8BitInPointer));
    fails.append(jit.branchTestPtr(CCallHelpers::Zero, fiber, TrustedImm32(JSRopeString::isSubstringInPointer)));
    jit.move(fiber, flags);
    loadSubstringBaseAndOffset(jit, string, base, start);
    jit.add64(from, start);
    jit.loadPtr(Address(base, JSString::offsetOfValue()), fiber);
    fails.append(jit.branchTest32(CCallHelpers::NonZero, Address(fiber, StringImpl::flagsOffset()), TrustedImm32(StringImpl::flagIs8Bit())));
    fails.append(branchIfShortSubstringIsLeftToOperation(jit, fiber, span));
    jit.loadPtr(Address(fiber, StringImpl::dataOffset()), fiber);
    jit.load32(BaseIndex(fiber, start, CCallHelpers::TimesTwo), span);
    jit.branchTest32(CCallHelpers::NonZero, span, TrustedImm32(emptyPairBits)).linkTo(isReady, &jit);
    fails.append(jit.jump());
    isTwoNarrowOfRope.link(&jit);
    isShortPartOfRope.link(&jit);
    fails.append(jit.branchTestPtr(CCallHelpers::Zero, fiber, TrustedImm32(JSRopeString::isSubstringInPointer)));
    jit.move(fiber, flags);
    loadSubstringBaseAndOffset(jit, string, base, start);
    jit.add64(from, start);
    jit.loadPtr(Address(base, JSString::offsetOfValue()), fiber);
    fails.append(branchIfShortSubstringIsLeftToOperation(jit, fiber, span));
    jit.jump().linkTo(isReady, &jit);
    isNotTwoOfRope.link(&jit);
    Jump isSingleRopeCharacter = jit.branch64(CCallHelpers::Equal, span, TrustedImm32(1));
    Label isEmpty = jit.label();
    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_PREFIX_OFFSET(emptyString)), result);
    jit.returnToCaller();

    isAtMostTwo.link(&jit);
    Jump isOne = jit.branch64(CCallHelpers::Equal, span, TrustedImm32(1));
    jit.branch64(CCallHelpers::LessThan, span, TrustedImm32(1)).linkTo(isEmpty, &jit);
    Jump isTwoNarrow = jit.branchTest32(CCallHelpers::NonZero, Address(fiber, StringImpl::flagsOffset()), TrustedImm32(StringImpl::flagIs8Bit()));
    jit.loadPtr(Address(fiber, StringImpl::dataOffset()), base);
    jit.load32(BaseIndex(base, from, CCallHelpers::TimesTwo), span);
    fails.append(jit.branchTest32(CCallHelpers::Zero, span, TrustedImm32(emptyPairBits)));
    // The operation makes what this stub does not know to be a rope.
    isTwoNarrow.link(&jit);
    isShort.link(&jit);
    fails.append(branchIfShortSubstringIsLeftToOperation(jit, fiber, flags));
    jit.jump().linkTo(makesRope, &jit);

    isSingleRopeCharacter.link(&jit);
    Jump isSingleSubstringCharacter = jit.branchTestPtr(CCallHelpers::NonZero, fiber, TrustedImm32(JSRopeString::isSubstringInPointer));
    jit.move(from, start);
    jit.and64(TrustedImm32(static_cast<int32_t>(JSRopeString::stringMask)), fiber);
    jit.loadPtr(Address(fiber, JSString::offsetOfValue()), fiber);
    fails.append(jit.branchIfRopeStringImpl(fiber));
    jit.load32(Address(fiber, StringImpl::lengthMemoryOffset()), flags);
    Jump isInFirstFiber = jit.branch32(CCallHelpers::Below, start, flags);
    jit.sub32(flags, start);
    loadSubstringBaseAndOffset(jit, string, base, span);
    jit.loadPtr(Address(base, JSString::offsetOfValue()), fiber);
    fails.append(jit.branchIfRopeStringImpl(fiber));
    Jump isInSecondFiber = jit.branch32(CCallHelpers::Below, start, Address(fiber, StringImpl::lengthMemoryOffset()));
    fails.append(jit.jump());

    isSingleSubstringCharacter.link(&jit);
    loadSubstringBaseAndOffset(jit, string, base, start);
    jit.add64(from, start);
    jit.loadPtr(Address(base, JSString::offsetOfValue()), fiber);
    Jump hasBase = jit.jump();

    isOne.link(&jit);
    jit.move(from, start);
    isInFirstFiber.link(&jit);
    isInSecondFiber.link(&jit);
    hasBase.link(&jit);
    jit.load32(Address(fiber, StringImpl::flagsOffset()), flags);
    jit.loadPtr(Address(fiber, StringImpl::dataOffset()), fiber);
    Jump isWide = jit.branchTest32(CCallHelpers::Zero, flags, TrustedImm32(StringImpl::flagIs8Bit()));
    jit.load8(BaseIndex(fiber, start, CCallHelpers::TimesOne), flags);
    Jump hasCodeUnit = jit.jump();
    isWide.link(&jit);
    jit.load16(BaseIndex(fiber, start, CCallHelpers::TimesTwo), flags);
    fails.append(jit.branch32(CCallHelpers::Above, flags, TrustedImm32(maxSingleCharacterString)));
    hasCodeUnit.link(&jit);
    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(singleCharacterStrings)), fiber);
    jit.loadPtr(BaseIndex(fiber, flags, CCallHelpers::TimesEight), result);
    jit.returnToCaller();

    emitLateRefill(jit, refill, fails);
    fails.link(&jit);
    jit.callOperationAndReturn(Entry::operationAOTSubstring, { .returns = OperationCall::Returns::Value, .saves = OperationCall::Saves::CallerSavedRegisters });
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
