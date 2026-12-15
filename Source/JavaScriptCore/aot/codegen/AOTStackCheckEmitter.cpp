/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTStackCheckEmitter.h"

#if ENABLE(AOT)

#include "AOTConvention.h"
#include "AOTInstance.h"
#include "AOTMachineFrame.h"
#include "AOTMachineLiveness.h"
#include "AOTMachineOrder.h"
#include "AOTSort.h"
#include "AOTStubRegisters.h"
#include "AOTStubsCallFrames.h"
#include "AOTStubsExceptions.h"
#include "AOTStubsPolls.h"
#include "AllowMacroScratchRegisterUsage.h"
#include "LinkBuffer.h"
#include "MinimumReservedZoneSize.h"
#include "StackManager.h"
#include <wtf/BitVector.h>

namespace JSC { namespace AOT { namespace Typed {

static_assert(Machine::maxBytesAllocatedBeforeStackCheck + maxStackUsedWithoutCheck < minimumReservedZoneSize, "the stack pointer of a frame that is allocated and then found not to fit still lies in the reserved zone");

static constexpr bool isMacroScratchGPR(GPRReg reg)
{
#if CPU(X86_64)
    return reg == CCallHelpers::s_scratchRegister;
#else
    return reg == CCallHelpers::dataTempRegister || reg == CCallHelpers::memoryTempRegister;
#endif
}

static_assert([] {
    for (unsigned index = 0; index < numberOfDirectArgumentGPRs; ++index) {
        if (isMacroScratchGPR(directArgumentGPR(index)))
            return false;
    }
    for (GPRReg reg : { thisGPR, countGPR, calleeGPR, valueEntryGPR, instanceGPR, cellCageBaseGPR }) {
        if (isMacroScratchGPR(reg))
            return false;
    }
    return true;
}(), "a frame may be set up at the entry of the function, where the arguments are in their registers, and its check writes the macro scratch registers");

static CCallHelpers::Address wordOfStackLimit(StackLimit limit)
{
    switch (limit) {
    case StackLimit::TrapAwareSoft:
        return CCallHelpers::Address(instanceGPR, AOT_INSTANCE_OFFSET(stackMirror) + StackManager::Mirror::offsetOfTrapAwareSoftStackLimit());
    case StackLimit::Soft:
        return CCallHelpers::Address(instanceGPR, AOT_INSTANCE_OFFSET(stackMirror) + StackManager::Mirror::offsetOfSoftStackLimit());
    }
    RELEASE_ASSERT_NOT_REACHED();
}

static void emitSmallFrameCheck(CCallHelpers& jit, PendingStackCheck& check)
{
    check.limit = StackLimit::TrapAwareSoft;
    check.doesNotFit.append(jit.branchPtr(CCallHelpers::Below, CCallHelpers::stackPointerRegister, wordOfStackLimit(check.limit)));
}

static void emitLargeFrameCheck(CCallHelpers& jit, PendingStackCheck& check, unsigned bytesBelowFrameRecord)
{
    GPRReg endOfFrame = jit.scratchRegister();
    jit.addPtr(CCallHelpers::TrustedImm32(-static_cast<int32_t>(bytesBelowFrameRecord)), GPRInfo::callFrameRegister, endOfFrame);
    check.limit = StackLimit::Soft;
    check.doesNotFit.append(jit.branchPtr(CCallHelpers::Below, GPRInfo::callFrameRegister, endOfFrame));
    check.doesNotFit.append(jit.branchPtr(CCallHelpers::Below, endOfFrame, wordOfStackLimit(check.limit)));
}

static void generateStackCheckAtFrameSetup(void* context, CCallHelpers& jit, const Machine::Frame& frame, const Machine::StackCheckSite& site)
{
    StackCheckState& state = *static_cast<StackCheckState*>(context);
    unsigned frameSize = frame.frameSize();
    bool fitsByProof = (state.stackCheck == StackCheck::CoveredByCallers || site.nothingCountsOnCheck) && frameSize <= maxFrameSizeWithoutStackCheck;
    state.isProvenToFitOnStack |= fitsByProof;
    if (fitsByProof && !state.frame->needsStackCheckForTailCalls)
        return;

    RELEASE_ASSERT(site.isAllocated == (site.bytesBelowFrameRecord <= Machine::maxBytesAllocatedBeforeStackCheck));
    state.isEnteredWithoutStackCheck = false;
    if (site.mustNotStopFunction) {
        // No call behind it counts on the check. The frame and its calls may lie in the reserved zone.
        RELEASE_ASSERT(site.isAllocated);
        return;
    }
    if (state.testAtEntryFails.isSet() && frameSize <= maxFrameSizeWithoutStackCheck)
        return;
    AllowMacroScratchRegisterUsage allowScratch(jit);
    PendingStackCheck check { .isAtEntry = frame.coverage() == Machine::FrameCoverage::WholeFunction || state.lateSetupsAreLikeEntry };
    if (!site.isAllocated) {
        PendingStackCheck room { .isAtEntry = check.isAtEntry };
        emitLargeFrameCheck(jit, room, site.bytesBelowFrameRecord);
        room.resume = jit.label();
        state.pending.append(WTF::move(room));
    }
    emitSmallFrameCheck(jit, check);
    check.resume = jit.label();
    state.pending.append(WTF::move(check));
}

void setStackCheckGenerator(Machine::Procedure& proc, StackCheck stackCheck, const FrameRequirements& frame, StackCheckState& state)
{
    state.stackCheck = stackCheck;
    state.frame = &frame;
    proc.setStackCheckGenerator(generateStackCheckAtFrameSetup, &state);
}

void emitStackTestAheadOfFramedPart(CCallHelpers& jit, const Machine::PatchParameters& params)
{
    RELEASE_ASSERT(!params.frameIsSetUp() && params.frame().hasFrame());
    CCallHelpers::Jump doesNotFit = jit.branchPtr(CCallHelpers::Below, CCallHelpers::stackPointerRegister, wordOfStackLimit(StackLimit::TrapAwareSoft));
    params.addLatePath([doesNotFit, fits = jit.label(), proc = &params.proc()](CCallHelpers& jit) {
        AllowMacroScratchRegisterUsage allowScratch(jit);
        doesNotFit.link(&jit);
        Machine::emitFrameSetup(jit, *proc);
        Machine::emitFrameTeardown(jit, proc->frame());
        jit.jump().linkTo(fits, &jit);
    });
}

static bool onlyComputesWithArguments(const Machine::Operation* operation)
{
    Machine::Opcode opcode = operation->opcode();
    if (Machine::isLoad(opcode) || Machine::isStore(opcode) || opcode == Machine::Patch || opcode == Machine::Check)
        return false;
    return !Machine::isCompressedPointer(operation) && !operation->has(Machine::OperationFlag::IsNarrowReference) && !operation->has(Machine::OperationFlag::IsInnerPointer);
}

static bool onlyComputesWithArgumentsAheadOfFramedPart(Machine::Procedure& proc)
{
    BitVector isReached(proc.numberOfBlocks());
    Vector<const Machine::Block*, 8> blocksToVisit;
    for (const Machine::Block* block : proc.order().blocksInOrder()) {
        if (proc.frame().isSetUpAtHeadOf(block))
            blocksToVisit.append(block);
    }
    while (!blocksToVisit.isEmpty()) {
        for (const Machine::Block* predecessor : proc.order().of(blocksToVisit.takeLast()).predecessors) {
            if (isReached.quickSet(predecessor->index()))
                continue;
            if (!std::ranges::all_of(predecessor->operations(), onlyComputesWithArguments))
                return false;
            blocksToVisit.append(predecessor);
        }
    }
    return true;
}

// A recursion needs no loop and no allocation, so its test of the stack has to let the thread stop for others. That of a late
// frame setup cannot, unless nothing has happened since the entry. Otherwise the test moves to the entry, and the setup stays.
void emitSafepointAtEntry(CCallHelpers& jit, Machine::Procedure& proc, CodeRecords& records, StackCheckState& state)
{
    if (state.stackCheck != StackCheck::Required || proc.traits().fallsIntoWhatLiesBehind)
        return;
    switch (proc.frame().coverage()) {
    case Machine::FrameCoverage::None:
    case Machine::FrameCoverage::WholeFunction:
        return;
    case Machine::FrameCoverage::RareRegions:
        if (!state.frame->callsOwnFunction)
            return;
        break;
    case Machine::FrameCoverage::FramedPart:
        if (!state.frame->entersUnitsWithoutStub)
            return;
        // A tail call ahead of the framed part sets the frame up for its test, wherever it stands.
        state.lateSetupsAreLikeEntry = !state.frame->needsStackCheckForTailCalls && onlyComputesWithArgumentsAheadOfFramedPart(proc);
        if (state.lateSetupsAreLikeEntry)
            return;
        break;
    }
    if (!records.frame.spillsArgumentRegisters) {
        records.entries.append(RecordedEntry { primaryEntry, jit.label() });
        jit.emitIndirectCallTarget();
    }
    AllowMacroScratchRegisterUsage allowScratch(jit);
    state.testAtEntryFails = jit.branchPtr(CCallHelpers::Below, CCallHelpers::stackPointerRegister, wordOfStackLimit(StackLimit::TrapAwareSoft));
    state.behindTestAtEntry = jit.label();
}

void emitSlowPathOfSafepointAtEntry(CCallHelpers& jit, const Machine::Procedure& proc, StackCheckState& state)
{
    RELEASE_ASSERT(!CCallHelpers::differenceBetween(state.behindTestAtEntry, proc.entrypointLabel(0)));
    AllowMacroScratchRegisterUsage allowScratch(jit);
    std::exchange(state.testAtEntryFails, { }).link(&jit);
    state.lateSetupsAreLikeEntry = true;
    Machine::emitFrameSetup(jit, proc);
    Machine::emitFrameTeardown(jit, proc.frame());
    jit.jump().linkTo(state.behindTestAtEntry, &jit);
}

void emitStackOverflowPaths(CCallHelpers& jit, CodeRecords& records, StackCheckState& state)
{
    AllowMacroScratchRegisterUsage allowScratch(jit);
    CCallHelpers::JumpList doesNotFit;
    for (const PendingStackCheck& check : state.pending) {
        RELEASE_ASSERT(!check.doesNotFit.empty() && check.resume.isSet());
        switch (check.limit) {
        case StackLimit::Soft:
            doesNotFit.append(check.doesNotFit);
            break;
        case StackLimit::TrapAwareSoft: {
            check.doesNotFit.link(&jit);
            bool mayCollect = state.functionMayCollect && check.isAtEntry;
            CCallHelpers::Label call = jit.label();
            records.stubCalls.call(jit, pollAtPrologue(mayCollect), OptionalIndex { });
            records.traps.stackChecks.append({ call, check.resume });
            if (pollAtPrologueReturnsBehindItsCall)
                jit.jump().linkTo(check.resume, &jit);
            break;
        }
        }
    }
    if (doesNotFit.empty())
        return;

    doesNotFit.link(&jit);
    if (isX86_64() && records.frame.spillsArgumentRegisters) {
        jit.emitFunctionEpilogue();
        emitDropSpilledArgumentRegisters(jit);
        records.stubCalls.tailCall(jit, throwStackOverflow(false));
        return;
    }
    records.stubCalls.tailCall(jit, throwStackOverflow(true));
}

Vector<PrologueCheck, 1> linkStackChecks(LinkBuffer& linkBuffer, const CodeRecords& records)
{
    Vector<PrologueCheck, 1> checks;
    for (const StackCheckLabels& labels : records.traps.stackChecks) {
        RELEASE_ASSERT(labels.call.isSet() && labels.resume.isSet());
        checks.append(PrologueCheck { .callOffset = linkBuffer.offsetOf(labels.call), .resumeOffset = linkBuffer.offsetOf(labels.resume) });
    }
    AOT::sortInLine(checks, { }, &PrologueCheck::callOffset);
    return checks;
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
