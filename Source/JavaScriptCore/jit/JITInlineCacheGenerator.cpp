/*
 * Copyright (C) 2013-2019 Apple Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "JITInlineCacheGenerator.h"

#if ENABLE(JIT)

#include "BaselineJITRegisters.h"
#include "CCallHelpers.h"
#include "CacheableIdentifierInlines.h"
#include "CodeBlock.h"
#include "DFGJITCompiler.h"
#include "ElementAssembler.h"
#include "ICStats.h"
#include "InlineAccess.h"
#include "JITInlines.h"
#include "LinkBuffer.h"
#include "MacroAssemblerPrinter.h"
#include "PropertyInlineCache.h"
#include "ThreadsAccessAssembler.h"

namespace JSC {

static void emitICStatsChainFlushProbe(CCallHelpers& jit, GPRReg propertyCacheGPR)
{
    if constexpr (ICStatsInternal::traceHandlerChains) {
        jit.probeDebug([=](Probe::Context& context) {
            auto* propertyCache = context.gpr<PropertyInlineCache*>(propertyCacheGPR);
            unsigned chainLength = 0;
            for (auto* handler = propertyCache->firstHandler(); handler; handler = handler->next())
                chainLength++;
            ICStats::singleton().startNewChain(chainLength);
        });
    }
}

static void emitDataICHandlerDispatch(CCallHelpers& jit, GPRReg propertyCacheGPR)
{
    emitICStatsChainFlushProbe(jit, propertyCacheGPR);
    jit.loadPtr(CCallHelpers::Address(propertyCacheGPR, PropertyInlineCache::offsetOfHandler()), GPRInfo::handlerGPR);
    jit.call(CCallHelpers::Address(GPRInfo::handlerGPR, InlineCacheHandler::offsetOfCallTarget()), JITStubRoutinePtrTag);
}

JITInlineCacheGenerator::JITInlineCacheGenerator(CodeBlock*, CompileTimePropertyInlineCache propertyCache, JITType, CodeOrigin, AccessType accessType)
    : m_accessType(accessType)
{
    WTF::visit(WTF::makeVisitor(
        [&](PropertyInlineCache* propertyCache) {
            m_propertyCache = propertyCache;
        },
        [&](BaselineUnlinkedPropertyInlineCache* propertyCache) {
            m_baselineUnlinkedPropertyCache = propertyCache;
        }
#if ENABLE(DFG_JIT)
        ,
        [&](DFG::UnlinkedPropertyInlineCache*) {
        }
#endif
        ), propertyCache);
}

void JITInlineCacheGenerator::finalize(
    LinkBuffer& fastPath, LinkBuffer& slowPath, CodeLocationLabel<JITStubRoutinePtrTag> start)
{
    ASSERT(m_propertyCache);
    auto& repatchingIC = downcast<RepatchingPropertyInlineCache>(*m_propertyCache);
    repatchingIC.startLocation = start;
    repatchingIC.doneLocation = fastPath.locationOf<JSInternalPtrTag>(m_done);
    repatchingIC.m_slowPathCallLocation = slowPath.locationOf<JSInternalPtrTag>(m_slowPathCall);
    repatchingIC.slowPathStartLocation = slowPath.locationOf<JITStubRoutinePtrTag>(m_slowPathBegin);
}

void JITInlineCacheGenerator::generateDataICFastPath(CCallHelpers& jit, GPRReg propertyCacheGPR)
{
    m_start = jit.label();
    emitDataICHandlerDispatch(jit, propertyCacheGPR);
    m_done = jit.label();
}

JITByIdGenerator::JITByIdGenerator(
    CodeBlock* codeBlock, CompileTimePropertyInlineCache propertyCache, JITType jitType, CodeOrigin codeOrigin, AccessType accessType,
    GPRReg base, GPRReg value)
    : JITInlineCacheGenerator(codeBlock, propertyCache, jitType, codeOrigin, accessType)
    , m_base(base)
    , m_value(value)
{
}

void JITByIdGenerator::finalize(LinkBuffer& fastPath, LinkBuffer& slowPath)
{
    ASSERT(m_propertyCache);
    JITInlineCacheGenerator::finalize(fastPath, slowPath, fastPath.locationOf<JITStubRoutinePtrTag>(m_start));
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
}

void JITByIdGenerator::generateFastCommon(CCallHelpers& jit, size_t inlineICSize)
{
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
    jit.padBeforePatch();
    m_start = jit.label();
    size_t startSize = jit.m_assembler.buffer().codeSize();
    m_slowPathJump = jit.jump();
    size_t jumpSize = jit.m_assembler.buffer().codeSize() - startSize;
    size_t nopsToEmitInBytes = inlineICSize - jumpSize;
    jit.emitNops(nopsToEmitInBytes);
    ASSERT(jit.m_assembler.buffer().codeSize() - startSize == inlineICSize);
    m_done = jit.label();
}

void JITByIdGenerator::emitDataICSlowPath(CCallHelpers& jit, GPRReg propertyCacheGPR)
{
    ASSERT(!m_dataICHandlerCases.empty());
    if (m_linkFailuresOfWrite) [[unlikely]]
        m_linkFailuresOfWrite->run();
    m_dataICHandlerCases.link(&jit);
    emitDataICHandlerDispatch(jit, propertyCacheGPR);
    jit.jump(m_done);
}

JITGetByIdGenerator::JITGetByIdGenerator(
    CodeBlock* codeBlock, CompileTimePropertyInlineCache propertyCache, JITType jitType, CodeOrigin codeOrigin, CallSiteIndex callSite, const RegisterSet& usedRegisters,
    CacheableIdentifier propertyName, GPRReg base, GPRReg value, GPRReg propertyCacheGPR, AccessType accessType, CacheType cacheType)
    : JITByIdGenerator(codeBlock, propertyCache, jitType, codeOrigin, accessType, base, value)
    , m_isLengthAccess(codeBlock && propertyName.uid() == Identifiers::lengthAtom().impl())
    , m_cacheType(cacheType)
    , m_uid(propertyName.uid())
{
    RELEASE_ASSERT(base != InvalidGPRReg);
    WTF::visit([&](auto* propertyCache) {
        setUpPropertyInlineCache(*propertyCache, codeBlock, accessType, cacheType, codeOrigin, callSite, usedRegisters, propertyName, base, value, propertyCacheGPR);
        propertyCache->canBeMegamorphic |= cacheType == CacheType::MegamorphicWithThreads;
    }, propertyCache);
}

// Like a handler, this may change any temporary register, and keeps the operands if it fails.
static void generateGetByIdInlineAccessWithThreads(CCallHelpers& jit, GPRReg propertyCacheGPR, GPRReg baseGPR, GPRReg resultGPR, CacheType cacheType, UniquedStringImpl* uid, CCallHelpers::JumpList& outSlowCases)
{
    using Address = CCallHelpers::Address;
    RegisterSet taken { propertyCacheGPR, baseGPR, resultGPR, BaselineJITRegisters::GetByIdWithThis::thisGPR };
    auto takeRegister = [&] {
        GPRReg gpr = CCallHelpers::selectScratchGPR(taken);
        taken.add(gpr, IgnoreVectors);
        return gpr;
    };
    GPRReg structureIDGPR = takeRegister();
    GPRReg scratchGPR = takeRegister();
    GPRReg valueGPR = resultGPR == baseGPR ? takeRegister() : resultGPR;

    if (cacheType == CacheType::MegamorphicWithThreads) {
        RELEASE_ASSERT(baseGPR == MegamorphicLoad::baseGPR && propertyCacheGPR == GPRInfo::argumentGPR1);
        MegamorphicLoad::emitCall(jit, uid);
        outSlowCases.append(jit.branchIfEmpty(MegamorphicLoad::resultGPR));
        jit.move(MegamorphicLoad::resultGPR, resultGPR);
        return;
    }
    if (cacheType == CacheType::ArrayLength) {
        outSlowCases.append(jit.branchTest8(CCallHelpers::Zero, Address(baseGPR, JSCell::indexingTypeAndMiscOffset()), CCallHelpers::TrustedImm32(IsArray)));
        outSlowCases.append(ElementAssembler::loadLength(jit, baseGPR, valueGPR, scratchGPR));
        jit.boxInt32(valueGPR, resultGPR);
        return;
    }

    jit.load32(Address(baseGPR, JSCell::structureIDOffset()), structureIDGPR);
    outSlowCases.append(jit.branch32(CCallHelpers::NotEqual, structureIDGPR, Address(propertyCacheGPR, PropertyInlineCache::offsetOfInlineAccessBaseStructureID())));
    GPRReg holderGPR = baseGPR;
    if (cacheType == CacheType::GetByIdPrototype) {
        holderGPR = takeRegister();
        jit.loadPtr(Address(propertyCacheGPR, PropertyInlineCache::offsetOfInlineHolder()), scratchGPR);
        Ordering::makeDependent32(jit, scratchGPR, structureIDGPR);
        outSlowCases.append(ThreadsAccess::checkPrototype(jit, Address(scratchGPR), holderGPR, structureIDGPR));
    }
    jit.load32SignedExtendTo64(Address(propertyCacheGPR, PropertyInlineCache::offsetOfByIdSelfEncodedOffset()), scratchGPR);
    outSlowCases.append(ThreadsAccess::loadPropertyWithEncodedOffset(jit, holderGPR, structureIDGPR, scratchGPR, valueGPR));
    jit.move(valueGPR, resultGPR);
}

static void generateGetByIdInlineAccessBaselineDataIC(CCallHelpers& jit, GPRReg propertyCacheGPR, GPRReg baseGPR, GPRReg scratch1GPR, GPRReg resultGPR, CacheType cacheType, CCallHelpers::JumpList& outSlowCases, UniquedStringImpl* uid = nullptr)
{
    if (threadsEnabled()) [[unlikely]]
        return generateGetByIdInlineAccessWithThreads(jit, propertyCacheGPR, baseGPR, resultGPR, cacheType, uid, outSlowCases);

    switch (cacheType) {
    case CacheType::GetByIdSelf: {
        jit.load32(CCallHelpers::Address(baseGPR, JSCell::structureIDOffset()), scratch1GPR);
        outSlowCases.append(jit.branch32(CCallHelpers::NotEqual, scratch1GPR, CCallHelpers::Address(propertyCacheGPR, PropertyInlineCache::offsetOfInlineAccessBaseStructureID())));
        jit.load32SignedExtendTo64(CCallHelpers::Address(propertyCacheGPR, PropertyInlineCache::offsetOfByIdSelfEncodedOffset()), scratch1GPR);
        jit.loadPropertyWithEncodedOffset(baseGPR, scratch1GPR, resultGPR);
        break;
    }
    case CacheType::GetByIdPrototype: {
        jit.load32(CCallHelpers::Address(baseGPR, JSCell::structureIDOffset()), scratch1GPR);
        outSlowCases.append(jit.branch32(CCallHelpers::NotEqual, scratch1GPR, CCallHelpers::Address(propertyCacheGPR, PropertyInlineCache::offsetOfInlineAccessBaseStructureID())));
        jit.load32SignedExtendTo64(CCallHelpers::Address(propertyCacheGPR, PropertyInlineCache::offsetOfByIdSelfEncodedOffset()), scratch1GPR);
        jit.loadPtr(CCallHelpers::Address(propertyCacheGPR, PropertyInlineCache::offsetOfInlineHolder()), resultGPR);
        jit.loadPropertyWithEncodedOffset(resultGPR, scratch1GPR, resultGPR);
        break;
    }
    case CacheType::ArrayLength: {
        jit.load8(CCallHelpers::Address(baseGPR, JSCell::indexingTypeAndMiscOffset()), scratch1GPR);
        outSlowCases.append(jit.branchTest32(CCallHelpers::Zero, scratch1GPR, CCallHelpers::TrustedImm32(IsArray)));
        outSlowCases.append(jit.branchTest32(CCallHelpers::Zero, scratch1GPR, CCallHelpers::TrustedImm32(IndexingShapeMask)));
        jit.loadPtr(CCallHelpers::Address(baseGPR, JSObject::butterflyOffset()), scratch1GPR);
        jit.load32(CCallHelpers::Address(scratch1GPR, ArrayStorage::lengthOffset()), scratch1GPR);
        outSlowCases.append(jit.branch32(CCallHelpers::LessThan, scratch1GPR, CCallHelpers::TrustedImm32(0)));
        jit.boxInt32(scratch1GPR, resultGPR);
        break;
    }
    default:
        RELEASE_ASSERT_NOT_REACHED();
        break;
    }
}

void JITGetByIdGenerator::generateFastPath(CCallHelpers& jit)
{
    ASSERT(m_propertyCache);
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
    generateFastCommon(jit, m_isLengthAccess ? InlineAccess::sizeForLengthAccess() : InlineAccess::sizeForPropertyAccess());
}

void JITGetByIdGenerator::generateDataICFastPath(CCallHelpers& jit)
{
    m_start = jit.label();

    using BaselineJITRegisters::GetById::baseGPR;
    using BaselineJITRegisters::GetById::resultGPR;
    using BaselineJITRegisters::GetById::propertyCacheGPR;
    using BaselineJITRegisters::GetById::scratch1GPR;

    generateGetByIdInlineAccessBaselineDataIC(jit, propertyCacheGPR, baseGPR, scratch1GPR, resultGPR, m_cacheType, m_dataICHandlerCases, m_uid);

    m_done = jit.label();
}

void JITGetByIdGenerator::generateDataICSlowPath(CCallHelpers& jit)
{
    emitDataICSlowPath(jit, BaselineJITRegisters::GetById::propertyCacheGPR);
}

JITGetByIdWithThisGenerator::JITGetByIdWithThisGenerator(
    CodeBlock* codeBlock, CompileTimePropertyInlineCache propertyCache, JITType jitType, CodeOrigin codeOrigin, CallSiteIndex callSite, const RegisterSet& usedRegisters,
    CacheableIdentifier propertyName, GPRReg value, GPRReg base, GPRReg thisGPR, GPRReg propertyCacheGPR)
    : JITByIdGenerator(codeBlock, propertyCache, jitType, codeOrigin, AccessType::GetByIdWithThis, base, value)
{
    RELEASE_ASSERT(thisGPR != InvalidGPRReg);
    WTF::visit([&](auto* propertyCache) {
        setUpPropertyInlineCache(*propertyCache, codeBlock, AccessType::GetByIdWithThis, CacheType::GetByIdSelf, codeOrigin, callSite, usedRegisters, propertyName, value, base, thisGPR, propertyCacheGPR);
    }, propertyCache);
}

void JITGetByIdWithThisGenerator::generateFastPath(CCallHelpers& jit)
{
    ASSERT(m_propertyCache);
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
    generateFastCommon(jit, InlineAccess::sizeForPropertyAccess());
}

void JITGetByIdWithThisGenerator::generateDataICFastPath(CCallHelpers& jit)
{
    m_start = jit.label();

    using BaselineJITRegisters::GetByIdWithThis::baseGPR;
    using BaselineJITRegisters::GetByIdWithThis::resultGPR;
    using BaselineJITRegisters::GetByIdWithThis::propertyCacheGPR;
    using BaselineJITRegisters::GetByIdWithThis::scratch1GPR;

    generateGetByIdInlineAccessBaselineDataIC(jit, propertyCacheGPR, baseGPR, scratch1GPR, resultGPR, CacheType::GetByIdSelf, m_dataICHandlerCases);

    m_done = jit.label();
}

void JITGetByIdWithThisGenerator::generateDataICSlowPath(CCallHelpers& jit)
{
    emitDataICSlowPath(jit, BaselineJITRegisters::GetByIdWithThis::propertyCacheGPR);
}

JITPutByIdGenerator::JITPutByIdGenerator(
    CodeBlock* codeBlock, CompileTimePropertyInlineCache propertyCache, JITType jitType, CodeOrigin codeOrigin, CallSiteIndex callSite, const RegisterSet& usedRegisters, CacheableIdentifier propertyName,
    GPRReg base, GPRReg value, GPRReg propertyCacheGPR, GPRReg scratch,
    AccessType accessType)
        : JITByIdGenerator(codeBlock, propertyCache, jitType, codeOrigin, accessType, base, value)
{
    WTF::visit([&](auto* propertyCache) {
        setUpPropertyInlineCache(*propertyCache, codeBlock, accessType, CacheType::PutByIdReplace, codeOrigin, callSite, usedRegisters, propertyName, base, value, propertyCacheGPR, scratch);
    }, propertyCache);
}

static void generatePutByIdInlineAccessBaselineDataIC(CCallHelpers& jit, GPRReg propertyCacheGPR, GPRReg baseGPR, GPRReg valueGPR, GPRReg scratch1GPR, GPRReg scratch2GPR, CCallHelpers::JumpList& outSlowCases)
{
    jit.load32(CCallHelpers::Address(baseGPR, JSCell::structureIDOffset()), scratch1GPR);
    outSlowCases.append(jit.branch32(CCallHelpers::NotEqual, scratch1GPR, CCallHelpers::Address(propertyCacheGPR, PropertyInlineCache::offsetOfInlineAccessBaseStructureID())));
    jit.load32SignedExtendTo64(CCallHelpers::Address(propertyCacheGPR, PropertyInlineCache::offsetOfByIdSelfEncodedOffset()), scratch1GPR);
    // The second scratch can be the same as baseGPR.
    jit.storePropertyWithEncodedOffset(valueGPR, baseGPR, scratch1GPR, scratch2GPR);
}

void JITPutByIdGenerator::generateDataICFastPath(CCallHelpers& jit)
{
    using BaselineJITRegisters::PutById::baseGPR;
    using BaselineJITRegisters::PutById::valueGPR;
    using BaselineJITRegisters::PutById::propertyCacheGPR;
    using BaselineJITRegisters::PutById::scratch1GPR;

    m_start = jit.label();
    if (threadsEnabled()) [[unlikely]] {
        namespace Registers = BaselineJITRegisters::PutById;
        CCallHelpers::Address structureID(Registers::propertyCacheGPR, PropertyInlineCache::offsetOfInlineAccessBaseStructureID());
        jit.load32(CCallHelpers::Address(Registers::baseGPR, JSCell::structureIDOffset()), Registers::scratch1GPR);
        m_dataICHandlerCases.append(jit.branch32(CCallHelpers::NotEqual, Registers::scratch1GPR, structureID));
        auto write = Box<ThreadsAccess::Write>::create(jit, Registers::baseGPR, structureID, GPRInfo::handlerGPR, Registers::scratch1GPR);
        jit.load32SignedExtendTo64(CCallHelpers::Address(Registers::propertyCacheGPR, PropertyInlineCache::offsetOfByIdSelfEncodedOffset()), Registers::scratch1GPR);
        jit.storePropertyWithEncodedOffset(Registers::valueGPR, Registers::baseGPR, Registers::scratch1GPR, Registers::scratch2GPR);
        write->end();
        m_linkFailuresOfWrite = createSharedTask<void()>([write] {
            write->linkFailures();
        });
        m_done = jit.label();
        return;
    }

    // The second scratch can be the same to baseGPR. In Baseline JIT, we clobber the baseGPR to save registers.
    generatePutByIdInlineAccessBaselineDataIC(jit, propertyCacheGPR, baseGPR, valueGPR, scratch1GPR, baseGPR, m_dataICHandlerCases);
    m_done = jit.label();
}

void JITPutByIdGenerator::generateDataICSlowPath(CCallHelpers& jit)
{
    emitDataICSlowPath(jit, BaselineJITRegisters::PutById::propertyCacheGPR);
}

void JITPutByIdGenerator::generateFastPath(CCallHelpers& jit)
{
    ASSERT(m_propertyCache);
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
    generateFastCommon(jit, InlineAccess::sizeForPropertyReplace());
}

JITDelByValGenerator::JITDelByValGenerator(CodeBlock* codeBlock, CompileTimePropertyInlineCache propertyCache, JITType jitType, CodeOrigin codeOrigin, CallSiteIndex callSiteIndex, AccessType accessType, const RegisterSet& usedRegisters, GPRReg base, GPRReg property, GPRReg result, GPRReg propertyCacheGPR)
    : Base(codeBlock, propertyCache, jitType, codeOrigin, accessType)
{
    WTF::visit([&](auto* propertyCache) {
        setUpPropertyInlineCache(*propertyCache, codeBlock, accessType, CacheType::Unset, codeOrigin, callSiteIndex, usedRegisters, base, property, result, propertyCacheGPR);
    }, propertyCache);
}

void JITDelByValGenerator::generateFastPath(CCallHelpers& jit)
{
    ASSERT(m_propertyCache);
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
    m_start = jit.label();
    m_slowPathJump = jit.patchableJump();
    m_done = jit.label();
}

void JITDelByValGenerator::generateDataICFastPath(CCallHelpers& jit)
{
    using BaselineJITRegisters::DelByVal::propertyCacheGPR;
    JITInlineCacheGenerator::generateDataICFastPath(jit, propertyCacheGPR);
}

void JITDelByValGenerator::finalize(LinkBuffer& fastPath, LinkBuffer& slowPath)
{
    ASSERT(m_propertyCache);
    Base::finalize(fastPath, slowPath, fastPath.locationOf<JITStubRoutinePtrTag>(m_start));
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
}

JITDelByIdGenerator::JITDelByIdGenerator(CodeBlock* codeBlock, CompileTimePropertyInlineCache propertyCache, JITType jitType, CodeOrigin codeOrigin, CallSiteIndex callSiteIndex, AccessType accessType, const RegisterSet& usedRegisters, CacheableIdentifier propertyName, GPRReg base, GPRReg result, GPRReg propertyCacheGPR)
    : Base(codeBlock, propertyCache, jitType, codeOrigin, accessType)
{
    WTF::visit([&](auto* propertyCache) {
        setUpPropertyInlineCache(*propertyCache, codeBlock, accessType, CacheType::Unset, codeOrigin, callSiteIndex, usedRegisters, propertyName, base, result, propertyCacheGPR);
    }, propertyCache);
}

void JITDelByIdGenerator::generateFastPath(CCallHelpers& jit)
{
    ASSERT(m_propertyCache);
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
    m_start = jit.label();
    m_slowPathJump = jit.patchableJump();
    m_done = jit.label();
}

void JITDelByIdGenerator::generateDataICFastPath(CCallHelpers& jit)
{
    using BaselineJITRegisters::DelById::propertyCacheGPR;
    JITInlineCacheGenerator::generateDataICFastPath(jit, propertyCacheGPR);
}

void JITDelByIdGenerator::finalize(LinkBuffer& fastPath, LinkBuffer& slowPath)
{
    ASSERT(m_propertyCache);
    Base::finalize(fastPath, slowPath, fastPath.locationOf<JITStubRoutinePtrTag>(m_start));
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
}

JITInByValGenerator::JITInByValGenerator(CodeBlock* codeBlock, CompileTimePropertyInlineCache propertyCache, JITType jitType, CodeOrigin codeOrigin, CallSiteIndex callSiteIndex, AccessType accessType, const RegisterSet& usedRegisters, GPRReg base, GPRReg property, GPRReg result, GPRReg arrayProfileGPR, GPRReg propertyCacheGPR)
    : Base(codeBlock, propertyCache, jitType, codeOrigin, accessType)
{
    WTF::visit([&](auto* propertyCache) {
        setUpPropertyInlineCache(*propertyCache, codeBlock, accessType, CacheType::Unset, codeOrigin, callSiteIndex, usedRegisters, base, property, result, arrayProfileGPR, propertyCacheGPR);
    }, propertyCache);
}

void JITInByValGenerator::generateFastPath(CCallHelpers& jit)
{
    ASSERT(m_propertyCache);
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
    m_start = jit.label();
    m_slowPathJump = jit.patchableJump();
    m_done = jit.label();
}

void JITInByValGenerator::generateDataICFastPath(CCallHelpers& jit)
{
    using BaselineJITRegisters::InByVal::propertyCacheGPR;
    JITInlineCacheGenerator::generateDataICFastPath(jit, propertyCacheGPR);
}

void JITInByValGenerator::finalize(
    LinkBuffer& fastPath, LinkBuffer& slowPath)
{
    ASSERT(m_start.isSet());
    ASSERT(m_propertyCache);
    Base::finalize(fastPath, slowPath, fastPath.locationOf<JITStubRoutinePtrTag>(m_start));
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
}

JITInByIdGenerator::JITInByIdGenerator(
    CodeBlock* codeBlock, CompileTimePropertyInlineCache propertyCache, JITType jitType, CodeOrigin codeOrigin, CallSiteIndex callSite, const RegisterSet& usedRegisters,
    CacheableIdentifier propertyName, GPRReg base, GPRReg value, GPRReg propertyCacheGPR)
    : JITByIdGenerator(codeBlock, propertyCache, jitType, codeOrigin, AccessType::InById, base, value)
{
    RELEASE_ASSERT(base != InvalidGPRReg);
    WTF::visit([&](auto* propertyCache) {
        setUpPropertyInlineCache(*propertyCache, codeBlock, AccessType::InById, CacheType::InByIdSelf, codeOrigin, callSite, usedRegisters, propertyName, base, value, propertyCacheGPR);
    }, propertyCache);
}

static void generateInByIdInlineAccessBaselineDataIC(CCallHelpers& jit, GPRReg propertyCacheGPR, GPRReg baseGPR, GPRReg scratch1GPR, GPRReg resultGPR, CCallHelpers::JumpList& outSlowCases)
{
    jit.load32(CCallHelpers::Address(baseGPR, JSCell::structureIDOffset()), scratch1GPR);
    outSlowCases.append(jit.branch32(CCallHelpers::NotEqual, scratch1GPR, CCallHelpers::Address(propertyCacheGPR, PropertyInlineCache::offsetOfInlineAccessBaseStructureID())));
    jit.boxBoolean(true, resultGPR);
}

void JITInByIdGenerator::generateFastPath(CCallHelpers& jit)
{
    ASSERT(m_propertyCache);
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
    generateFastCommon(jit, InlineAccess::sizeForPropertyAccess());
}

void JITInByIdGenerator::generateDataICFastPath(CCallHelpers& jit)
{
    using BaselineJITRegisters::InById::baseGPR;
    using BaselineJITRegisters::InById::resultGPR;
    using BaselineJITRegisters::InById::propertyCacheGPR;
    using BaselineJITRegisters::InById::scratch1GPR;

    m_start = jit.label();
    generateInByIdInlineAccessBaselineDataIC(jit, propertyCacheGPR, baseGPR, scratch1GPR, resultGPR, m_dataICHandlerCases);
    m_done = jit.label();
}

void JITInByIdGenerator::generateDataICSlowPath(CCallHelpers& jit)
{
    emitDataICSlowPath(jit, BaselineJITRegisters::InById::propertyCacheGPR);
}

JITInstanceOfGenerator::JITInstanceOfGenerator(
    CodeBlock* codeBlock, CompileTimePropertyInlineCache propertyCache, JITType jitType, CodeOrigin codeOrigin, CallSiteIndex callSiteIndex,
    const RegisterSet& usedRegisters, GPRReg result, GPRReg value, GPRReg prototype, GPRReg propertyCacheGPR,
    bool prototypeIsKnownObject)
    : JITInlineCacheGenerator(codeBlock, propertyCache, jitType, codeOrigin, AccessType::InstanceOf)
{
    WTF::visit([&](auto* propertyCache) {
        setUpPropertyInlineCache(*propertyCache, codeBlock, AccessType::InstanceOf, CacheType::Unset, codeOrigin, callSiteIndex, usedRegisters, result, value, prototype, propertyCacheGPR, prototypeIsKnownObject);
    }, propertyCache);
}

void JITInstanceOfGenerator::generateFastPath(CCallHelpers& jit)
{
    ASSERT(m_propertyCache);
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
    m_start = jit.label();
    m_slowPathJump = jit.patchableJump();
    m_done = jit.label();
}

void JITInstanceOfGenerator::generateDataICFastPath(CCallHelpers& jit)
{
    using BaselineJITRegisters::Instanceof::propertyCacheGPR;
    JITInlineCacheGenerator::generateDataICFastPath(jit, propertyCacheGPR);
}

void JITInstanceOfGenerator::finalize(LinkBuffer& fastPath, LinkBuffer& slowPath)
{
    ASSERT(m_propertyCache);
    Base::finalize(fastPath, slowPath, fastPath.locationOf<JITStubRoutinePtrTag>(m_start));
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
}

JITGetByValGenerator::JITGetByValGenerator(CodeBlock* codeBlock, CompileTimePropertyInlineCache propertyCache, JITType jitType, CodeOrigin codeOrigin, CallSiteIndex callSiteIndex, AccessType accessType, const RegisterSet& usedRegisters, GPRReg base, GPRReg property, GPRReg result, GPRReg arrayProfileGPR, GPRReg propertyCacheGPR)
    : Base(codeBlock, propertyCache, jitType, codeOrigin, accessType)
    , m_base(base)
    , m_result(result)
{
    WTF::visit([&](auto* propertyCache) {
        setUpPropertyInlineCache(*propertyCache, codeBlock, accessType, CacheType::Unset, codeOrigin, callSiteIndex, usedRegisters, base, property, result, arrayProfileGPR, propertyCacheGPR);
    }, propertyCache);
}

void JITGetByValGenerator::generateFastPath(CCallHelpers& jit)
{
    ASSERT(m_propertyCache);
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
    m_start = jit.label();
    m_slowPathJump = jit.patchableJump();
    m_done = jit.label();
}

void JITGetByValGenerator::generateDataICFastPath(CCallHelpers& jit)
{
    using BaselineJITRegisters::GetByVal::propertyCacheGPR;
    JITInlineCacheGenerator::generateDataICFastPath(jit, propertyCacheGPR);
}

void JITGetByValGenerator::generateEmptyPath(CCallHelpers& jit)
{
    m_start = jit.label();
    m_done = jit.label();
}

void JITGetByValGenerator::finalize(LinkBuffer& fastPath, LinkBuffer& slowPath)
{
    ASSERT(m_propertyCache);
    Base::finalize(fastPath, slowPath, fastPath.locationOf<JITStubRoutinePtrTag>(m_start));
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
}

JITGetByValWithThisGenerator::JITGetByValWithThisGenerator(CodeBlock* codeBlock, CompileTimePropertyInlineCache propertyCache, JITType jitType, CodeOrigin codeOrigin, CallSiteIndex callSiteIndex, AccessType accessType, const RegisterSet& usedRegisters, GPRReg base, GPRReg property, GPRReg thisGPR, GPRReg result, GPRReg arrayProfileGPR, GPRReg propertyCacheGPR)
    : Base(codeBlock, propertyCache, jitType, codeOrigin, accessType)
    , m_base(base)
    , m_result(result)
{
    WTF::visit([&](auto* propertyCache) {
        setUpPropertyInlineCache(*propertyCache, codeBlock, accessType, CacheType::Unset, codeOrigin, callSiteIndex, usedRegisters, base, property, thisGPR, result, arrayProfileGPR, propertyCacheGPR);
    }, propertyCache);
}

void JITGetByValWithThisGenerator::generateFastPath(CCallHelpers& jit)
{
    ASSERT(m_propertyCache);
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
    m_start = jit.label();
    m_slowPathJump = jit.patchableJump();
    m_done = jit.label();
}

void JITGetByValWithThisGenerator::generateDataICFastPath(CCallHelpers& jit)
{
    using BaselineJITRegisters::GetByValWithThis::propertyCacheGPR;
    JITInlineCacheGenerator::generateDataICFastPath(jit, propertyCacheGPR);
}

void JITGetByValWithThisGenerator::generateEmptyPath(CCallHelpers& jit)
{
    m_start = jit.label();
    m_done = jit.label();
}

void JITGetByValWithThisGenerator::finalize(LinkBuffer& fastPath, LinkBuffer& slowPath)
{
    ASSERT(m_propertyCache);
    Base::finalize(fastPath, slowPath, fastPath.locationOf<JITStubRoutinePtrTag>(m_start));
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
}

JITPutByValGenerator::JITPutByValGenerator(CodeBlock* codeBlock, CompileTimePropertyInlineCache propertyCache, JITType jitType, CodeOrigin codeOrigin, CallSiteIndex callSiteIndex, AccessType accessType, const RegisterSet& usedRegisters, GPRReg base, GPRReg property, GPRReg value, GPRReg arrayProfileGPR, GPRReg propertyCacheGPR)
    : Base(codeBlock, propertyCache, jitType, codeOrigin, accessType)
    , m_base(base)
    , m_value(value)
{
    WTF::visit([&](auto* propertyCache) {
        setUpPropertyInlineCache(*propertyCache, codeBlock, accessType, CacheType::Unset, codeOrigin, callSiteIndex, usedRegisters, base, property, value, arrayProfileGPR, propertyCacheGPR);
    }, propertyCache);
}

void JITPutByValGenerator::generateFastPath(CCallHelpers& jit)
{
    ASSERT(m_propertyCache);
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
    m_start = jit.label();
    m_slowPathJump = jit.patchableJump();
    m_done = jit.label();
}

void JITPutByValGenerator::generateDataICFastPath(CCallHelpers& jit)
{
    using BaselineJITRegisters::PutByVal::propertyCacheGPR;
    JITInlineCacheGenerator::generateDataICFastPath(jit, propertyCacheGPR);
}

void JITPutByValGenerator::finalize(LinkBuffer& fastPath, LinkBuffer& slowPath)
{
    ASSERT(m_propertyCache);
    Base::finalize(fastPath, slowPath, fastPath.locationOf<JITStubRoutinePtrTag>(m_start));
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
}

JITPrivateBrandAccessGenerator::JITPrivateBrandAccessGenerator(CodeBlock* codeBlock, CompileTimePropertyInlineCache propertyCache, JITType jitType, CodeOrigin codeOrigin, CallSiteIndex callSiteIndex, AccessType accessType, const RegisterSet& usedRegisters, GPRReg base, GPRReg brand, GPRReg propertyCacheGPR)
    : Base(codeBlock, propertyCache, jitType, codeOrigin, accessType)
{
    ASSERT(accessType == AccessType::CheckPrivateBrand || accessType == AccessType::SetPrivateBrand);
    WTF::visit([&](auto* propertyCache) {
        setUpPropertyInlineCache(*propertyCache, codeBlock, accessType, CacheType::Unset, codeOrigin, callSiteIndex, usedRegisters, base, brand, propertyCacheGPR);
    }, propertyCache);
}

void JITPrivateBrandAccessGenerator::generateFastPath(CCallHelpers& jit)
{
    ASSERT(m_propertyCache);
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
    m_start = jit.label();
    m_slowPathJump = jit.patchableJump();
    m_done = jit.label();
}

void JITPrivateBrandAccessGenerator::generateDataICFastPath(CCallHelpers& jit)
{
    using BaselineJITRegisters::PrivateBrand::propertyCacheGPR;
    JITInlineCacheGenerator::generateDataICFastPath(jit, propertyCacheGPR);
}

void JITPrivateBrandAccessGenerator::finalize(LinkBuffer& fastPath, LinkBuffer& slowPath)
{
    ASSERT(m_propertyCache);
    Base::finalize(fastPath, slowPath, fastPath.locationOf<JITStubRoutinePtrTag>(m_start));
    ASSERT(is<RepatchingPropertyInlineCache>(*m_propertyCache));
}

} // namespace JSC

#endif // ENABLE(JIT)

