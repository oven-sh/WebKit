/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTBurstEmitter.h"

#if ENABLE(AOT)

#include "AOTElementAccessEmitter.h"
#include "AOTHintEmitter.h"
#include "AOTOwnership.h"
#include "AOTRuntimeCallEmitter.h"
#include "AOTSharedElementEmitter.h"
#include "AOTSlotEmitter.h"
#include "AllowMacroScratchRegisterUsage.h"
#include "LoopHolds.h"

namespace JSC { namespace AOT { namespace Typed {

void HintEmitter::generateBeginBurst(const ValueContext&)
{
    m_out.forgetLoadsFrom(m_heaps.root);
    BurstEmitter(generator()).setTurnsLeft(BurstEmitter::turnsBetweenPauses);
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

TypedPointer BurstEmitter::turnsLeft()
{
    Machine::StackSlot*& slot = generator().m_turnsLeftInBurst;
    if (!slot)
        slot = m_out.procedure().addStackSlot(sizeof(uint64_t));
    return m_out.address(m_heaps.frameSlots, m_out.slotBase(slot));
}

void BurstEmitter::setTurnsLeft(int32_t turns)
{
    Machine::DeclaredAccessesSuspension suspension(m_out);
    // So that short loops pause too.
    if (build().options().speculationFailurePeriod)
        turns = std::min(turns, 3);
    m_out.store32(m_out.constInt32(turns), turnsLeft());
}

// For a call that Bursts has not foreseen. No error is reported, so CompileWorker::compile() walks the unit closed.
void BurstEmitter::checkCall(const OperationContext& context, std::optional<AOT::Entry> operation, bool mayCollect)
{
    static constexpr std::array waitForNoLock { AOT::Entry::operationAOTPauseBurst, AOT::Entry::operationAOTTryHoldListForBurst, AOT::Entry::operationAOTTypedArrayPut };
    if (m_code.bursts()->mayHoldListsIn(context.block()) && (operation ? !std::ranges::contains(waitForNoLock, *operation) : mayCollect))
        generator().m_hasFailed = true;
}

LValue BurstEmitter::addressOfSlots()
{
    return m_out.loadPtr(m_out.address(m_heaps.entire(AbstractHeap::RuntimeState), vm().value(), VM::offsetOfSlotOfMachineCode()));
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

void BurstEmitter::pause(const ValueContext& guard, bool mayStop, BlockEdge ended)
{
    auto require = [&](LValue condition) {
        LBasicBlock holds = newBlock();
        m_out.branch(condition, normalEdge(holds), ended);
        m_out.appendTo(holds);
    };
    require(callOperation<Condition>(guard, RuntimeOperation::PauseBurst, { word32(mayStop) }, { .isOnRarePath = true }).value());
    m_out.forgetLoadsFrom(m_heaps.root);

    const Vector<ValueID>& watched = partOf(m_code, guard.id())->watched;
    auto& loads = generator().m_loadsInFrontOfBursts;
    auto canBeMadeAgain = [&](ValueID read) {
        using Load = std::pair<ValueID, LValue>;
        return generator().dominates(m_code.blockOf(read), guard.block()) && std::ranges::contains(loads, read, &Load::first) && !loads.contains(Load { read, nullptr });
    };
    if (!std::ranges::all_of(watched, canBeMadeAgain))
        return require(m_out.opaque(m_out.booleanFalse));
    Machine::DeclaredAccessesSuspension suspension(m_out);
    auto bitsOf = [&](LValue value) { return value->type() == Machine::Double ? m_out.bitCast(value, Machine::Int64) : value; };
    for (auto [read, load] : loads) {
        if (!watched.contains(read))
            continue;
        if (emitter<SlotEmitter>().isRotatedLoad(load))
            require(m_out.equal(load, emitter<SlotEmitter>().loadRotatedAgain(load)));
        else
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
        LValue counter = turnsLeft().base();
        std::array<const Machine::AbstractHeap*, 1> heaps { &m_heaps.frameSlots };
        Machine::PatchOperation* count = m_out.patchpoint(Machine::Void);
        count->effects = Machine::Effects::none();
        count->effects.terminal = true;
        m_heaps.decoratePatchpointRead(heaps, count);
        m_heaps.decoratePatchpointWrite(heaps, count);
        count->appendSomeRegister(counter);
        count->clobber(RegisterSet::macroClobberedGPRs());
        m_out.m_block->setSuccessors(normalEdge(goesOn), rareEdge(pauses));
        count->setGenerator([](CCallHelpers& jit, const Machine::PatchParameters& params) {
            AllowMacroScratchRegisterUsage allowScratch(jit);
            CCallHelpers::Jump isDue = jit.branchAdd32(CCallHelpers::Zero, CCallHelpers::TrustedImm32(-1), CCallHelpers::Address(params[0].gpr()));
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

void BurstEmitter::askBetweenStretches(const ValueContext& guard, LBasicBlock writtenTurn)
{
    setTurnsLeft(1);
    pause(guard, false, rareEdge(writtenTurn));
}

void BurstEmitter::generateEnd(const ValueContext& value)
{
    unsigned numberOfSlots = partOf(m_code, value.id())->numberOfSlots;
    if (!numberOfSlots)
        return;
    Machine::DeclaredAccessesSuspension suspension(m_out);
    LValue slots = addressOfSlots();
    Machine::PatchOperation* release = barrier(Machine::Void);
    release->appendSomeRegister(slots);
    release->setGenerator([numberOfSlots](CCallHelpers& jit, const Machine::PatchParameters& params) {
        AllowMacroScratchRegisterUsage allowScratch(jit);
        for (unsigned slot = 0; slot < numberOfSlots; ++slot) {
            CCallHelpers::Address address(params[0].gpr(), LoopHolds::offsetFromSlotOfMachineCode(slot));
#if CPU(X86_64)
            jit.store64(CCallHelpers::TrustedImm32(0), address);
#else
            jit.storeRel64(ARM64Registers::zr, address);
#endif
        }
    });
}

void BurstEmitter::hold(const ValueContext& value, const Bursts::Part& part, BlockEdge failed)
{
    CellPointer list = in<CellPointer>(value->arrayOperand());
    Machine::DeclaredAccessesSuspension suspension(m_out);
    LValue word = m_out.add(list.value(), m_out.constInt64(ThreadLocks::offsetOfWordInCell));
    LValue slots = addressOfSlots();
    int32_t offset = LoopHolds::offsetFromSlotOfMachineCode(*part.slotTaken);
    auto ofThread = [&](ptrdiff_t place) { return m_out.address(m_heaps.entire(AbstractHeap::RuntimeState), slots, place); };
    for (unsigned other = 0; other < LoopHolds::numberOfSlots; ++other) {
        if (!(part.slotsOfOtherLists >> other & 1))
            continue;
        LBasicBlock differs = newBlock();
        m_out.branch(m_out.equal(m_out.loadPtr(ofThread(LoopHolds::offsetFromSlotOfMachineCode(other))), word), failed, normalEdge(differs));
        m_out.appendTo(differs);
    }
    LBasicBlock isHeld = newBlock();
    if (part.isInTurn) {
        LBasicBlock isAnother = newBlock();
        m_out.branch(m_out.equal(m_out.loadPtr(ofThread(offset)), word), normalEdge(isHeld), normalEdge(isAnother));
        m_out.appendTo(isAnother);
    }

    // As CellLockAssembler::tryLockShared().
    Machine::PatchOperation* bits = barrier(Machine::Int32);
    bits->appendSomeRegister(word);
    bits->appendSomeRegister(slots);
    bits->setGenerator([offset](CCallHelpers& jit, const Machine::PatchParameters& params) {
        AllowMacroScratchRegisterUsage allowScratch(jit);
        CCallHelpers::Address slot(params[2].gpr(), offset);
#if CPU(X86_64)
        jit.move(params[1].gpr(), jit.scratchRegister());
        jit.atomicXchg64(jit.scratchRegister(), slot);
        jit.load8SignedExtendTo32(CCallHelpers::Address(params[1].gpr()), params[0].gpr());
#else
        jit.storeRel64(params[1].gpr(), slot);
        jit.loadAcq8(CCallHelpers::Address(params[1].gpr()), params[0].gpr());
        jit.signExtend8To32(params[0].gpr(), params[0].gpr());
#endif
    });
    static_assert(ThreadLocks::sharedBit == 0x80 && ThreadLocks::heldBit == 0x40);
    LValue isSharedAndNotHeld = m_out.lessThan(bits, m_out.constInt32(static_cast<int8_t>(ThreadLocks::sharedBit | ThreadLocks::heldBit)));
    LBasicBlock asks = newBlock();
    LBasicBlock isNotHeld = newBlock();
    LBasicBlock refuses = newBlock();
    m_out.branch(isSharedAndNotHeld, normalEdge(isHeld), rareEdge(isNotHeld));
    m_out.appendTo(isNotHeld);
    LValue refusals = m_out.load32(ofThread(LoopHolds::offsetOfRefusalsFromSlotOfMachineCode));
    m_out.branch(refusals, normalEdge(refuses), rareEdge(asks));
    m_out.appendTo(refuses);
    m_out.store32(m_out.sub(refusals, m_out.constInt32(1)), ofThread(LoopHolds::offsetOfRefusalsFromSlotOfMachineCode));
    m_out.store64(m_out.constInt64(0), ofThread(offset));
    m_out.jump(failed);
    m_out.appendTo(asks);
    m_out.branch(callOperation<Condition>(value, RuntimeOperation::TryHoldListForBurst, { list, word32(*part.slotTaken) }, { .isOnRarePath = true }).value(), normalEdge(isHeld), failed);
    m_out.appendTo(isHeld);
    m_out.forgetLoadsFrom(m_heaps.root);
    if (part.listMayGrow || !Ownership::isOn())
        return;
    LBasicBlock keepsLength = newBlock();
    LBasicBlock closes = newBlock();
    LValue tag = m_out.load8ZeroExt32(m_out.address(m_heaps.collectorState, list.value(), JSCell::cellStateOffset()));
    m_out.branch(m_out.equal(tag, m_out.constInt32(Ownership::SharedWrite)), rareEdge(closes), normalEdge(keepsLength));
    m_out.appendTo(closes);
    m_out.store64(m_out.constInt64(0), ofThread(offset));
    callOperation<Condition>(value, RuntimeOperation::TryHoldListForBurst, { list, word32(LoopHolds::numberOfSlots) }, { .isOnRarePath = true });
    m_out.jump(failed);
    m_out.appendTo(keepsLength);
}

void BurstEmitter::generateTestThatHolds(const ValueContext& value, const Bursts::Part& part)
{
    defineTestWithFailures(value, [&](BlockEdge failed) {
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

    for (unsigned index = first; part.isWatched && index < proc.numberOfOperations(); ++index) {
        LValue load = proc.operationAt(index);
        if (!load || !(Machine::isLoad(load->opcode()) || emitter<SlotEmitter>().isRotatedLoad(load)) || load->has(Machine::OperationFlag::ReadsImmutableHeap))
            continue;
        bool isAlwaysMade = !part.isInTurn && (load->owner() == firstBlock || (load->owner() == m_out.m_block && !value.isBranchCondition()));
        generator().m_loadsInFrontOfBursts.append({ value.id(), isAlwaysMade ? load : nullptr });
    }
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
