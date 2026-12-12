/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTBurstEmitter.h"

#if ENABLE(AOT)

#include "AOTAccessEmitter.h"
#include "AOTBarrierEmitter.h"
#include "AOTElementAccessEmitter.h"
#include "AOTHintEmitter.h"
#include "AOTOwnership.h"
#include "AOTRuntimeCallEmitter.h"
#include "AOTSharedElementEmitter.h"
#include "AOTStubsOwnership.h"
#include "AOTStubsSharedProperties.h"
#include "AOTSweep.h"
#include "AllowMacroScratchRegisterUsage.h"
#include "LoopHolds.h"

namespace JSC { namespace AOT { namespace Typed {

void HintEmitter::generateBeginBurst(const ValueContext& value)
{
    BurstEmitter(generator()).generateBegin(value);
}

void HintEmitter::generateBurstGoesOn(const ValueContext& value)
{
    BurstEmitter(generator()).generateGuard(value);
}

// The list is held already, or not shared.
void HintEmitter::generateHoldListForBurst(const ValueContext& value)
{
    defineTest(value, boolean(true));
}

void HintEmitter::generateEndBurst(const ValueContext& value)
{
    BurstEmitter(generator()).generateEnd(value);
}

// It touches only words that nothing but such patches and operations do.
Machine::PatchOperation* BurstEmitter::patchOfCounter()
{
    std::array<const Machine::AbstractHeap*, 1> heaps { &m_heaps.frameSlots };
    Machine::PatchOperation* patch = m_out.patchpoint(Machine::Void);
    patch->effects = Machine::Effects::none();
    m_heaps.decoratePatchpointRead(heaps, patch);
    m_heaps.decoratePatchpointWrite(heaps, patch);
    patch->setRunsWithoutFrame(true);
    patch->clobber(RegisterSet::macroClobberedGPRs());
    return patch;
}

void BurstEmitter::setTurnsLeft(int32_t turns, bool clearsPauses)
{
    Machine::DeclaredAccessesSuspension suspension(m_out);
    // So that short loops pause too.
    if (build().options().speculationFailurePeriod)
        turns = std::min(turns, 3);
    Machine::PatchOperation* patch = patchOfCounter();
    // The frame is set up before any list is held: its stack check can stop the thread or throw, and would let go of nothing.
    patch->setRunsWithoutFrame(!clearsPauses);
    patch->setGenerator([turns, clearsPauses](CCallHelpers& jit, const Machine::PatchParameters&) {
        AllowMacroScratchRegisterUsage allowScratch(jit);
        static_assert(offsetof(OwnershipWords, pausesOfBurst) == offsetof(OwnershipWords, turnsLeftInBurst) + sizeof(int32_t));
        if (clearsPauses)
            jit.store64(CCallHelpers::TrustedImm32(turns), AOT_OWNERSHIP_WORD(turnsLeftInBurst));
        else
            jit.store32(CCallHelpers::TrustedImm32(turns), AOT_OWNERSHIP_WORD(turnsLeftInBurst));
    });
}

// For a call that Bursts has not foreseen. No error is reported, so CompileWorker::compile() walks the unit closed.
void BurstEmitter::checkCall(const OperationContext& context, std::optional<AOT::Entry> operation, bool mayCollect)
{
    static constexpr std::array waitForNoLock { AOT::Entry::operationAOTPauseBurst, AOT::Entry::operationAOTTryHoldListForBurst, AOT::Entry::operationAOTTypedArrayPut };
    if (m_code.bursts()->mayHoldListsIn(context.block()) && (operation ? !std::ranges::contains(waitForNoLock, *operation) : mayCollect))
        generator().m_hasFailed = true;
}

// No access of memory moves across it.
Machine::PatchOperation* BurstEmitter::barrier(LType type)
{
    Machine::PatchOperation* patchpoint = m_out.patchpoint(type);
    patchpoint->effects = Machine::Effects::forCall();
    patchpoint->effects.exitsSideways = false;
    patchpoint->effects.mayCollect = false;
    patchpoint->setRunsWithoutFrame(true);
    patchpoint->clobber(RegisterSet::macroClobberedGPRs());
    return patchpoint;
}

void BurstEmitter::defineTestWithFailures(const ValueContext& value, const ScopedLambda<Condition(BlockEdge)>& test)
{
    if (value.isBranchCondition() && m_code.useCountOf(value.id()) == 1)
        return defineTest(value, test(rareEdge(value.branchTargets().notTaken.block())));
    LBasicBlock failed = newBlock();
    LBasicBlock done = newBlock();
    LValue answer = m_out.phiIn(done, Machine::Int32);
    m_out.upsilon(test(rareEdge(failed)).value(), answer);
    m_out.jump(normalEdge(done));
    m_out.appendTo(failed);
    m_out.upsilon(m_out.constInt32(0), answer);
    m_out.jump(normalEdge(done));
    m_out.appendTo(done);
    defineTest(value, Condition(answer));
}

// No list may be held.
LValue BurstEmitter::lookUp(ValueID id)
{
    ValueContext read = generator().contextOf(m_code.blockOf(id), id);
    SetForScope<const OperationContext*> whileReading(generator().m_operation, &read);
    Machine::DeclaredAccessesSuspension suspension(m_out);
    ValueID holder = partOf(m_code, id)->isMadeAtBegin ? underlyingCellOf(m_code, read->objectOperand()) : read->objectOperand();
    Boxed receiver = representationOf(holder) == Representation::Cell ? boxCell(in<CellPointer>(holder)) : in<Boxed>(holder);
    m_out.forgetLoadsFrom(m_heaps.root);
    return emitter<AccessEmitter>().readSharedProperty(read, receiver, read->key(), findSharedById()).value();
}

LValue BurstEmitter::lastAnswerOf(ValueID lookup)
{
    auto& loads = generator().m_loadsInFrontOfBursts;
    return loads[loads.reverseFindIf([&](const auto& load) { return load.first == lookup; })].second;
}

void BurstEmitter::generateBegin(const ValueContext& value)
{
    m_out.forgetLoadsFrom(m_heaps.root);
    setTurnsLeft(turnsBetweenPauses, true);
    if (const Bursts::Part* part = partOf(m_code, value.id())) {
        for (ValueID lookup : part->lookups)
            generator().m_loadsInFrontOfBursts.append({ lookup, lookUp(lookup) });
    }
}

void BurstEmitter::pause(const ValueContext& guard, bool mayStop, BlockEdge ended)
{
    auto require = [&](LValue condition) {
        LBasicBlock holds = newBlock();
        m_out.branch(condition, normalEdge(holds), ended);
        m_out.appendTo(holds);
    };
    auto ask = [&](LoopHolds::Pause request) {
        return callOperation<Condition>(guard, RuntimeOperation::PauseBurst, { word32(std::to_underlying(request)) }, { .isOnRarePath = true }).value();
    };
    require(ask(mayStop ? LoopHolds::Pause::MayStop : LoopHolds::Pause::DoesNotStop));
    m_out.forgetLoadsFrom(m_heaps.root);

    const Vector<ValueID>& watched = partOf(m_code, guard.id())->watched;
    auto& loads = generator().m_loadsInFrontOfBursts;
    auto canBeMadeAgain = [&](ValueID read) {
        using Load = std::pair<ValueID, LValue>;
        return generator().dominates(m_code.blockOf(read), guard.block()) && std::ranges::contains(loads, read, &Load::first) && !loads.contains(Load { read, nullptr });
    };
    auto isLookup = [&](ValueID read) { return m_code.at(read).opcode == Opcode::GetValueAtSiteOrAbsent; };
    // A list that is lent may be lost, as at a stop. Between stretches `ended` leads to code that still relies on it.
    if (!std::ranges::all_of(watched, canBeMadeAgain) || (!mayStop && watched.containsIf(isLookup)))
        return require(m_out.opaque(m_out.booleanFalse));
    Machine::DeclaredAccessesSuspension suspension(m_out);
    auto bitsOf = [&](LValue value) { return value->type() == Machine::Double ? m_out.bitCast(value, Machine::Int64) : value; };
    if (watched.containsIf(isLookup)) {
        LValue areUnchanged = ask(LoopHolds::Pause::LendLists);
        for (ValueID read : watched) {
            if (isLookup(read))
                areUnchanged = m_out.bitAnd(areUnchanged, m_out.equal(lookUp(read), lastAnswerOf(read)));
        }
        require(m_out.bitAnd(ask(LoopHolds::Pause::TakeListsBack), areUnchanged));
        m_out.forgetLoadsFrom(m_heaps.root);
    }
    for (auto [read, load] : loads) {
        if (watched.contains(read) && !isLookup(read))
            require(m_out.equal(bitsOf(load), bitsOf(m_out.Machine::Builder::load(load->opcode(), load->type(), load->child(0), load->offset(), m_heaps.root))));
    }
}

void BurstEmitter::generateGuard(const ValueContext& value)
{
    if (generator().isLayingOutTurns())
        return defineTest(value, boolean(true));
    defineTestWithFailures(value, [&](BlockEdge ended) {
        LBasicBlock pauses = newBlock();
        LBasicBlock goesOn = newBlock();
        Machine::PatchOperation* count = patchOfCounter();
        count->effects.terminal = true;
        m_out.m_block->setSuccessors(normalEdge(goesOn), rareEdge(pauses));
        count->setGenerator([](CCallHelpers& jit, const Machine::PatchParameters& params) {
            AllowMacroScratchRegisterUsage allowScratch(jit);
            CCallHelpers::Jump isDue = jit.branchAdd32(CCallHelpers::Zero, CCallHelpers::TrustedImm32(-1), AOT_OWNERSHIP_WORD(turnsLeftInBurst));
            CCallHelpers::Jump isNotDue = params.fallsThroughToSuccessor(0) ? CCallHelpers::Jump() : jit.jump();
            params.addLatePath([isDue, isNotDue, turn = params.successorLabels()[0], pause = params.successorLabels()[1]](CCallHelpers& jit) {
                isDue.linkTo(*pause, &jit);
                if (isNotDue.isSet())
                    isNotDue.linkTo(*turn, &jit);
            });
        });
        m_out.appendTo(pauses);
        pause(value, true, ended);
        setTurnsLeft(turnsBetweenPauses);
        m_out.jump(normalEdge(goesOn));
        m_out.appendTo(goesOn);
        return boolean(true);
    });
}

void BurstEmitter::askBetweenStretches(ValueID id, LBasicBlock writtenTurn)
{
    ValueContext guard = generator().contextOf(m_code.blockOf(id), id);
    SetForScope<const OperationContext*> whileAsking(generator().m_operation, &guard);
    setTurnsLeft(1);
    pause(guard, false, rareEdge(writtenTurn));
}

// x86-64 has few registers, and its macro assembler does not need its own here.
static constexpr unsigned scratchesForLoopHolds = !isX86_64();

static GPRReg loadLoopHolds(CCallHelpers& jit, const Machine::PatchParameters& params)
{
    const GPRReg holds = scratchesForLoopHolds ? params.gpScratch(0) : jit.scratchRegister();
    jit.loadPtr(AOT_OWNERSHIP_WORD(loopHolds), holds);
    return holds;
}

static void emptySlotOfLoopHolds(CCallHelpers& jit, GPRReg holds, unsigned slot)
{
    CCallHelpers::Address address(holds, LoopHolds::offsetOfSlot(slot));
    Ordering::storeZeroRelease64(jit, address);
}

void BurstEmitter::generateEnd(const ValueContext& value)
{
    release(partOf(m_code, value.id())->numberOfSlots);
}

void BurstEmitter::release(unsigned numberOfSlots)
{
    if (!numberOfSlots)
        return;
    Machine::DeclaredAccessesSuspension suspension(m_out);
    Machine::PatchOperation* release = barrier(Machine::Void);
    release->numGPScratchRegisters = scratchesForLoopHolds;
    release->setGenerator([numberOfSlots](CCallHelpers& jit, const Machine::PatchParameters& params) {
        AllowMacroScratchRegisterUsage allowScratch(jit);
        const GPRReg holds = loadLoopHolds(jit, params);
        for (unsigned slot = 0; slot < numberOfSlots; ++slot)
            emptySlotOfLoopHolds(jit, holds, slot);
    });
}

// As CellLockAssembler::tryLockShared().
static CCallHelpers::Jump branchUnlessHeldWithFence(CCallHelpers& jit, GPRReg list, CCallHelpers::Address slot, GPRReg bits)
{
    Ordering::store64ThenLoad8SignedExtendTo32(jit, list, slot, CellLockAssembler::addressOfLock(list), bits);
    return jit.branch32(CCallHelpers::GreaterThanOrEqual, bits, CCallHelpers::TrustedImm32(LoopHolds::limitOfSharedWords));
}

static CCallHelpers::JumpList branchIfInSlotsOfLoopHolds(CCallHelpers& jit, GPRReg list, GPRReg holds, uint16_t slots)
{
    CCallHelpers::JumpList isFound;
    for (unsigned slot = 0; slot < LoopHolds::numberOfSlots; ++slot) {
        if (slots >> slot & 1)
            isFound.append(jit.branchPtr(CCallHelpers::Equal, list, CCallHelpers::Address(holds, LoopHolds::offsetOfSlot(slot))));
    }
    return isFound;
}

// As in LoopHolds::tryHold().
static CCallHelpers::JumpList branchIfHeldListMayGrow(CCallHelpers& jit, GPRReg list)
{
    CCallHelpers::JumpList mayGrow { jit.branch8(CCallHelpers::Equal, CCallHelpers::Address(list, JSCell::cellStateOffset()), CCallHelpers::TrustedImm32(Ownership::SharedWrite)) };
    Ordering::makeDependent32(jit, list, CellLockAssembler::addressOfLock(list));
    mayGrow.append(jit.branchTest8(CCallHelpers::NonZero, CellLockAssembler::addressOfLock(list), CellLockAssembler::heldBit));
    Ordering::fenceLoads(jit);
    return mayGrow;
}

void BurstEmitter::tryHoldInLine(CellPointer list, const Bursts::Part& part, LBasicBlock otherwise)
{
    using Address = CCallHelpers::Address;
    using TrustedImm32 = CCallHelpers::TrustedImm32;

    LBasicBlock isHeld = newBlock();
    Machine::PatchOperation* attempt = barrier(Machine::Void);
    attempt->effects.terminal = true;
    attempt->appendSomeRegister(list.value());
    attempt->numGPScratchRegisters = 1 + scratchesForLoopHolds;
    m_out.m_block->setSuccessors(normalEdge(isHeld), rareEdge(otherwise));
    attempt->setGenerator([taken = *part.slotTaken, others = part.slotsOfOtherLists, listMayGrow = part.listMayGrow](CCallHelpers& jit, const Machine::PatchParameters& params) {
        AllowMacroScratchRegisterUsage allowScratch(jit);
        const GPRReg list = params[0].gpr();
        const GPRReg bits = params.gpScratch(scratchesForLoopHolds);
        const GPRReg holds = loadLoopHolds(jit, params);
        const Address slot(holds, LoopHolds::offsetOfSlot(taken));

        CCallHelpers::JumpList failed = branchIfInSlotsOfLoopHolds(jit, list, holds, others);
        CCallHelpers::JumpList passed;
        // This lets go of the row before.
        Ordering::storeRelease64(jit, list, slot);
        jit.load32(CellLockAssembler::addressOfLock(list), bits);
        jit.sub32(AOT_OWNERSHIP_WORD(owned), bits);
        CCallHelpers::Jump needsMore = jit.branchTest32(CCallHelpers::NonZero, bits, TrustedImm32(Ownership::tagMask | Ownership::lockBits));
        if (!params.fallsThroughToSuccessor(0))
            passed.append(jit.jump());
        params.addLatePath([=, isHeld = params.successorLabels()[0], otherwise = params.successorLabels()[1]](CCallHelpers& jit) {
            passed.linkTo(*isHeld, &jit);
            failed.linkTo(*otherwise, &jit);
            AllowMacroScratchRegisterUsage allowScratch(jit);
            needsMore.link(&jit);
            if (listMayGrow)
                Ordering::fenceLoads(jit);
            jit.signExtend8To32(bits, bits);
            CCallHelpers::JumpList isShared { jit.branch32(CCallHelpers::LessThan, bits, Address(holds, LoopHolds::offsetOfLimitWithoutFence())) };
            jit.branchTest32(CCallHelpers::Zero, bits, TrustedImm32(ThreadLocks::sharedBit)).linkTo(*otherwise, &jit);
            branchUnlessHeldWithFence(jit, list, slot, bits).linkTo(*otherwise, &jit);
            jit.branchAdd32(CCallHelpers::Signed, TrustedImm32(-1), Address(holds, LoopHolds::offsetOfFencesLeft())).linkTo(*otherwise, &jit);
            isShared.linkTo(listMayGrow ? *isHeld : jit.label(), &jit);
            if (!listMayGrow)
                branchIfHeldListMayGrow(jit, list).linkTo(*otherwise, &jit);
            jit.jump().linkTo(*isHeld, &jit);
        });
    });
    m_out.appendTo(isHeld);
}

// Empties the slot.
LValue BurstEmitter::isWorthAskingToHold(CellPointer list, const Bursts::Part& part)
{
    using Address = CCallHelpers::Address;
    using TrustedImm32 = CCallHelpers::TrustedImm32;

    Machine::PatchOperation* answer = barrier(Machine::Int32);
    answer->appendSomeRegister(list.value());
    answer->numGPScratchRegisters = scratchesForLoopHolds;
    answer->resultConstraints = { Machine::ValueRep::SomeEarlyRegister };
    answer->setGenerator([taken = *part.slotTaken, others = part.slotsOfOtherLists, isInTurn = part.isInTurn](CCallHelpers& jit, const Machine::PatchParameters& params) {
        AllowMacroScratchRegisterUsage allowScratch(jit);
        const GPRReg result = params[0].gpr();
        const GPRReg list = params[1].gpr();
        const GPRReg holds = loadLoopHolds(jit, params);
        emptySlotOfLoopHolds(jit, holds, taken);
        CCallHelpers::JumpList refuses = branchIfInSlotsOfLoopHolds(jit, list, holds, others);
        auto countRefusal = [&](ptrdiff_t offset) {
            refuses.append(jit.branchAdd32(CCallHelpers::PositiveOrZero, TrustedImm32(-1), Address(holds, offset)));
            jit.store32(TrustedImm32(0), Address(holds, offset));
        };
        CCallHelpers::JumpList asks;
        jit.load8SignedExtendTo32(CellLockAssembler::addressOfLock(list), result);
        asks.append(jit.branch32(CCallHelpers::LessThan, result, TrustedImm32(LoopHolds::limitOfSharedWords)));
        countRefusal(LoopHolds::offsetOfRefusals());
        if (!isInTurn) {
            // Only a guess at the length, since the header may just have moved.
            asks.append(jit.branchTest32(CCallHelpers::Zero, result, TrustedImm32(IndexingShapeMask)));
            CellLockAssembler::acquireFence(jit);
            jit.loadPtr(Address(list, JSObject::butterflyOffset()), result);
            asks.append(jit.branch32(CCallHelpers::AboveOrEqual, Address(result, Butterfly::offsetOfPublicLength()), TrustedImm32(LoopHolds::shortestListNeverRefused)));
            countRefusal(LoopHolds::offsetOfRefusalsOfShortLists());
        }
        asks.link(&jit);
        jit.move(TrustedImm32(1), result);
        CCallHelpers::Jump done = jit.jump();
        refuses.link(&jit);
        jit.move(TrustedImm32(0), result);
        done.link(&jit);
    });
    return answer;
}

void BurstEmitter::hold(const ValueContext& value, const Bursts::Part& part, BlockEdge failed)
{
    CellPointer list = in<CellPointer>(value->arrayOperand());
    Machine::DeclaredAccessesSuspension suspension(m_out);

    LBasicBlock isNotHeld = newBlock();
    LBasicBlock asks = newBlock();
    LBasicBlock isHeld = newBlock();
    tryHoldInLine(list, part, isNotHeld);
    m_out.jump(normalEdge(isHeld));

    m_out.appendTo(isNotHeld);
    m_out.branch(isWorthAskingToHold(list, part), rareEdge(asks), failed);

    m_out.appendTo(asks);
    OptionSet<LoopHolds::Request> request;
    request.set(LoopHolds::Request::Row, part.isInTurn);
    request.set(LoopHolds::Request::StableLength, !part.listMayGrow);
    m_out.branch(callOperation<Condition>(value, RuntimeOperation::TryHoldListForBurst, { list, word32(*part.slotTaken), word32(request.toRaw()) }, { .isOnRarePath = true }).value(), normalEdge(isHeld), failed);

    m_out.appendTo(isHeld);
    m_out.forgetLoadsFrom(m_heaps.root);
}

void BurstEmitter::holdRow(LValue row, unsigned slot, uint32_t mask, uint32_t header, BlockEdge otherwise)
{
    using Address = CCallHelpers::Address;
    using TrustedImm32 = CCallHelpers::TrustedImm32;

    Machine::DeclaredAccessesSuspension suspension(m_out);
    LBasicBlock isHeld = newBlock();
    LBasicBlock isNotHeld = newBlock();
    Machine::PatchOperation* attempt = barrier(Machine::Void);
    attempt->effects.terminal = true;
    attempt->appendSomeRegister(row);
    attempt->numGPScratchRegisters = 1 + scratchesForLoopHolds;
    m_out.m_block->setSuccessors(normalEdge(isHeld), rareEdge(isNotHeld));
    attempt->setGenerator([=](CCallHelpers& jit, const Machine::PatchParameters& params) {
        AllowMacroScratchRegisterUsage allowScratch(jit);
        const GPRReg row = params[0].gpr();
        const GPRReg bits = params.gpScratch(scratchesForLoopHolds);
        const GPRReg holds = loadLoopHolds(jit, params);
        CCallHelpers::JumpList failed;
        CCallHelpers::JumpList passed;
        failed.append(jit.branchTest64(CCallHelpers::NonZero, Address(instanceGPR, AOT_INSTANCE_OFFSET(notCellMask)), row));
        Ordering::storeRelease64(jit, row, Address(holds, LoopHolds::offsetOfSlot(slot)));
        jit.load32(CellLockAssembler::addressOfLock(row), bits);
        jit.and32(TrustedImm32(mask | Ownership::lockBits | Ownership::tagMask), bits);
        jit.xor32(TrustedImm32(header), bits);
        passed.append(jit.branch32(CCallHelpers::Equal, bits, AOT_OWNERSHIP_WORD(owned)));
        if (!Bursts::loadsOfTurnStayInOrder)
            failed.append(jit.branch32(CCallHelpers::Equal, bits, TrustedImm32(Ownership::SharedWrite << Ownership::tagShift | ThreadLocks::sharedBit)));
        jit.and32(TrustedImm32(~Ownership::tagMask), bits);
        jit.add32(TrustedImm32(LoopHolds::limitOfSharedWords - ThreadLocks::sharedBit), bits);
        failed.append(jit.branch32(CCallHelpers::NotEqual, bits, Address(holds, LoopHolds::offsetOfLimitWithoutFence())));
        Ordering::fenceLoads(jit);
        if (!params.fallsThroughToSuccessor(0))
            passed.append(jit.jump());
        params.addLatePath([=, isHeld = params.successorLabels()[0], isNotHeld = params.successorLabels()[1]](CCallHelpers& jit) {
            passed.linkTo(*isHeld, &jit);
            AllowMacroScratchRegisterUsage allowScratch(jit);
            failed.link(&jit);
            emptySlotOfLoopHolds(jit, holds, slot);
            jit.jump().linkTo(*isNotHeld, &jit);
        });
    });
    ScopeFork fork = m_out.forkScope();
    m_out.appendToArm(isNotHeld, fork);
    m_out.jump(otherwise);
    m_out.appendToArm(isHeld, fork);
    m_out.forgetLoadsFrom(m_heaps.root);
}

void BurstEmitter::generateTestThatHolds(const ValueContext& value, const Bursts::Part& part)
{
    defineTestWithFailures(value, [&](BlockEdge failed) {
        // The turn is done again as written if this fails.
        if (const auto* guard = generator().isLayingOutTurns() ? generator().findCheckingGuard(value.block()) : nullptr) {
            holdRow(in<CellPointer>(value->arrayOperand()).value(), *guard->slotHeld, guard->asked.mask, guard->asked.header, failed);
            return boolean(true);
        }
        hold(value, part, failed);
        if (value.opcode() == Opcode::HoldListForBurst)
            return boolean(true);
        ElementAccessEmitter& elements = emitter<ElementAccessEmitter>();
        CellPointer list = in<CellPointer>(value->arrayOperand());
        ArrayStorage kind = value->arrayStorage();
        if (kind == ArrayStorage::Other && value->isWritable())
            return elements.takesNumbersByKindOfStorage(list, value->admitsInt32Storage());
        if (!value->admitsInt32Storage())
            return elements.hasArrayStorage(list, kind, value->isWritable());
        if (kind == ArrayStorage::Contiguous)
            return value->isWritable() ? elements.holdsWritableBoxedElements(list) : elements.holdsBoxedElements(list);
        return value->isWritable() ? elements.hasWritableNumericStorage(list) : elements.hasDoubleOrInt32Storage(list);
    });
}

void BurstEmitter::generateAccess(const ValueContext& value, const Bursts::Part& part)
{
    if (part.slotTaken)
        return generateTestThatHolds(value, part);
    if (value.opcode() == Opcode::GetValueAtSiteOrAbsent) {
        if (!part.isMadeAtBegin)
            generator().m_loadsInFrontOfBursts.append({ value.id(), lookUp(value.id()) });
        return define(value, Boxed(lastAnswerOf(value.id())));
    }
    if (SharedElementEmitter shared(generator()); shared.slotLoadedByTestOf(value)) {
        ValueID test = shared.testInFrontOfSlotRead(value.id());
        auto& loads = generator().m_loadsInFrontOfBursts;
        for (size_t index = part.isWatched ? loads.size() : 0; index--;) {
            if (loads[index].first == test)
                loads.append({ value.id(), loads[index].second });
        }
    } else if (part.isWatched)
        m_out.forgetLoadsFrom(m_heaps.root);
    const Machine::Procedure& proc = m_out.procedure();
    unsigned first = proc.numberOfOperations();
    LBasicBlock firstBlock = m_out.m_block;
    CodeGenerator::operationDispatchers()[static_cast<size_t>(value.opcode())](generator(), value);
    // Another thread may be appending.
    if (value.opcode() == Opcode::GetArrayLength && !part.isInTurn)
        emitter<BarrierEmitter>().fenceLoads();

    for (unsigned index = first; part.isWatched && index < proc.numberOfOperations(); ++index) {
        LValue load = proc.operationAt(index);
        if (!load || !Machine::isLoad(load->opcode()) || load->has(Machine::OperationFlag::ReadsImmutableHeap))
            continue;
        bool isAlwaysMade = !part.isInTurn && (load->owner() == firstBlock || (load->owner() == m_out.m_block && !value.isBranchCondition()));
        generator().m_loadsInFrontOfBursts.append({ value.id(), isAlwaysMade ? load : nullptr });
    }
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
