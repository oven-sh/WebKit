/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTHintEmitter.h"

#if ENABLE(AOT)

#include "AOTAccessEmitter.h"
#include "AOTCodeRecords.h"
#include "AOTCodeSites.h"
#include "AOTCompileUnit.h"
#include "AOTConstantEmitter.h"
#include "AOTConversionEmitter.h"
#include "AOTElementAccessEmitter.h"
#include "AOTExceptionEmitter.h"
#include "AOTInstance.h"
#include "AOTPoisonedCell.h"
#include "AOTPrefetchStep.h"
#include "AOTRuntimeCallEmitter.h"
#include "AOTStaleAnswers.h"
#include "AOTStubCatalog.h"
#include "AOTStubRegisters.h"
#include "AOTStubsOperations.h"
#include "AOTThrowEmitter.h"
#include "AllowMacroScratchRegisterUsage.h"
#include "LinkBuffer.h"
#include "StackManager.h"

namespace JSC { namespace AOT { namespace Typed {

static constexpr ptrdiff_t offsetOfTrapAwareSoftStackLimit = AOT_INSTANCE_OFFSET(stackMirror) + StackManager::Mirror::offsetOfTrapAwareSoftStackLimit();
static_assert(static_cast<int64_t>(StackManager::StopRequestMarkerValue) < 0);

static constexpr StubKey pollSlowKey = callOperationPreservingRegisters({ .returns = OperationCall::Returns::Void, .saves = OperationCall::Saves::CallerSavedRegisters });

static void emitFaultingLoad(CCallHelpers& jit, const Machine::PatchParameters& params, CodeRecords* records, uint32_t site, bool leavesOwedError)
{
    AllowMacroScratchRegisterUsage allowScratch(jit);
    bool isFrameless = !params.frameIsSetUp();
    CCallHelpers::Label label = jit.labelIgnoringWatchpoints();
    size_t start = jit.m_assembler.codeSize();
    ptrdiff_t offset = InstanceLayout::offsetOfLoopPollPage() + (isFrameless ? offsetOfLeafPollInLoopPollPage : 0) + (leavesOwedError ? offsetOfPollLeavingOwedErrorInLoopPollPage : 0);
#if CPU(ARM64)
    static_assert(sizeOfWordLoadedByLoopPoll == sizeof(uint64_t));
    RELEASE_ASSERT(ARM64Assembler::canEncodePImmOffset<64>(static_cast<int32_t>(offset)));
    jit.m_assembler.ldr<64>(ARM64Registers::zr, instanceGPR, static_cast<unsigned>(offset));
#else
    jit.load32(CCallHelpers::Address(instanceGPR, offset), jit.scratchRegister());
#endif
    RELEASE_ASSERT(jit.m_assembler.codeSize() - start == sizeOfLoopPoll);
    jit.addLinkTask([=](LinkBuffer& linkBuffer) {
        records->traps.pollSites.append(PollSite { linkBuffer.offsetOf(label), isFrameless, OptionalIndex { site } });
    });
}

CCallHelpers::Jump branchIfStopRequest(CCallHelpers& jit, StopRequest request)
{
    return jit.branch64(request == StopRequest::IsPending ? CCallHelpers::LessThan : CCallHelpers::GreaterThanOrEqual, CCallHelpers::Address(instanceGPR, offsetOfTrapAwareSoftStackLimit), CCallHelpers::TrustedImm32(0));
}

static void emitCompareAndCall(CCallHelpers& jit, const Machine::PatchParameters& params, CodeRecords* records, uint32_t site, bool leavesOwedError)
{
    AllowMacroScratchRegisterUsage allowScratch(jit);
    RELEASE_ASSERT(params.frameIsSetUp());
    CCallHelpers::Jump isInterrupted = branchIfStopRequest(jit, StopRequest::IsPending);
    CCallHelpers::Label done = jit.label();
    params.addLatePath([=](CCallHelpers& jit) {
        AllowMacroScratchRegisterUsage allowScratch(jit);
        isInterrupted.link(&jit);
        if (leavesOwedError)
            jit.store32(CCallHelpers::TrustedImm32(1), CCallHelpers::Address(instanceGPR, AOT_INSTANCE_OFFSET(runtime.exceptions.pollLeavesOwedError)));
        records->stubCalls.call(jit, pollSlowKey, offsetInRuntimeTable(AOT::Entry::operationAOTPollSlow), OptionalIndex { site });
        jit.jump().linkTo(done, &jit);
    });
}

void HintEmitter::generateLoopHint(const ValueContext& value)
{
    emitPoll(value);
}

void HintEmitter::generateEndCellLifetime(const ValueContext& value)
{
    emitLifetimeEnd(value, value->cellOperand());
}

void HintEmitter::generateReleaseArray(const ValueContext& value)
{
    m_out.store64(generator().wordOf(value->arrayOperand()), instanceField(m_heaps.entire(AbstractHeap::AllocatorState), AOT_INSTANCE_OFFSET(arrays.releasedArray)));
}

void HintEmitter::generateReleaseList(const ValueContext& value)
{
    Boxed list = in<Boxed>(value->listOperand());
    bool mayBeNoCell = typeOf(value->listOperand()).primitives;
    if (shouldEmitLifetimeEnds()) {
        LBasicBlock isCellHere = newBlock();
        LBasicBlock goesOn = newBlock();
        branch(isCell(list), { normalEdge(isCellHere), normalEdge(goesOn) });
        m_out.appendTo(isCellHere);
        m_out.suspendDeclaredAccesses();
        callVoidOperation(value, RuntimeOperation::PoisonCell, { unboxCell(list), word32(static_cast<int32_t>(generator().code().inlineFrames()[value->inlineFrame].callee.index())) });
        m_out.resumeDeclaredAccesses();
        m_out.jump(goesOn);
        m_out.appendTo(goesOn);
        return;
    }
    Integer released(list.value());
    if (mayBeNoCell)
        released = select(isCell(list), released, integer(0));
    ptrdiff_t place = value->isCopy() ? AOT_INSTANCE_OFFSET(arrays.releasedCopy) : AOT_INSTANCE_OFFSET(arrays.releasedArray);
    m_out.store64(released.value(), instanceField(m_heaps.entire(AbstractHeap::AllocatorState), place));
}

static ValueID behindPreservingOperationsForHints(const Code& code, ValueID value)
{
    while (valuePreservingOpcodes.contains(code.at(value).opcode))
        value = code.at(value).operand(0);
    return value;
}

// A parameter of a loop's head that some turns increment and the others leave alone.
static bool isCursorOfMerge(CodeGenerator& generator, ValueID cursor)
{
    const Code& code = generator.code();
    constexpr size_t maxValues = 12;
    if (code.at(cursor).opcode != Opcode::Parameter || !code.at(code.blockOf(cursor)).isLoopHead)
        return false;
    bool stays = false;
    bool steps = false;
    Vector<ValueID, maxValues> values { cursor };
    for (size_t next = 0; next < values.size(); ++next) {
        const Operation& operation = code.at(values[next]);
        if (operation.opcode == Opcode::Increment || (operation.opcode == Opcode::Add && code.isConstant(operation.operand(1)) && code.at(operation.operand(1)).opcode == Opcode::Integer && code.at(operation.operand(1)).integer() == 1)) {
            if (behindPreservingOperationsForHints(code, operation.operand(0)) != cursor)
                return false;
            steps = true;
            continue;
        }
        if (operation.opcode != Opcode::Parameter || values.size() > maxValues)
            return false;
        std::span<const ValueID> parameters = code.at(operation.block()).parameters();
        size_t place = std::ranges::find(parameters, values[next]) - parameters.begin();
        code.forEachIncomingEdgeUnsealed(operation.block(), [&](const Edge& edge) {
            if (place >= edge.arguments().size() || !edge.arguments()[place] || !generator.blockDominates(code.blockOf(cursor), edge.from))
                return;
            ValueID argument = behindPreservingOperationsForHints(code, edge.arguments()[place]);
            stays |= argument == cursor;
            values.appendIfNotContains(argument);
        });
    }
    return stays && steps;
}

// `a[i] <= b[j]` in a merge. The characters of an element are up to four dependent loads away, and the next turn depends on the answer.
void HintEmitter::prefetchMergedStrings(const ValueContext& comparison)
{
    constexpr int64_t minLengthOfRun = 1024;
    // It slows a merge of strings that lie in order.
    if (!m_program.usesThreads || !generator().usesLoopForms(comparison.block()) || generator().keepsValuesInHeapFrame() || generator().isLayingOutTurns())
        return;
    std::array<ValueID, 2> lists;
    std::array<ValueID, 2> cursors;
    for (unsigned side : { 0, 1 }) {
        ValueID element = comparison->operand(side);
        const Operation& read = m_code.at(behindPreservingOperationsForHints(m_code, element));
        if (!(typeOf(element).primitives & Primitive::AnyString) || (read.opcode != Opcode::GetArrayElement && read.opcode != Opcode::ElemGet))
            return;
        lists[side] = read.operand(0);
        cursors[side] = behindPreservingOperationsForHints(m_code, read.operand(1));
        if (representationOf(lists[side]) != Representation::JSValue && representationOf(lists[side]) != Representation::Cell)
            return;
        if ((representationOf(cursors[side]) != Representation::Int32 && representationOf(cursors[side]) != Representation::Int64) || !isCursorOfMerge(generator(), cursors[side]))
            return;
    }
    if (cursors[0] == cursors[1] || m_code.blockOf(cursors[0]) != m_code.blockOf(cursors[1]))
        return;

    Machine::DeclaredAccessesSuspension suspension(m_out);
    const std::array positions { integerOf(cursors[0]), integerOf(cursors[1]) };
    LBasicBlock continuation = newBlock();
    auto goOnIf = [&](Condition condition, bool isSeldom) {
        LBasicBlock next = newBlock();
        branch(condition, { isSeldom ? rareEdge(next) : normalEdge(next), normalEdge(continuation) });
        m_out.appendTo(next);
    };
    ScopeFork fork = m_out.forkScope();
    if (behindPreservingOperationsForHints(m_code, lists[0]) == behindPreservingOperationsForHints(m_code, lists[1]))
        goOnIf(aboveOrEqual(sub(positions[1], positions[0]), integer(minLengthOfRun)), false);
    else
        goOnIf(aboveOrEqual(add(positions[0], positions[1]), integer(minLengthOfRun)), false);
    goOnIf(hasNoBits(low32(add(positions[0], positions[1])), PrefetchStep::turnsOfMergePerRequest - 1), true);
    for (uint8_t side : { 0, 1 }) {
        Boxed list = emitter<ConversionEmitter>().box(comparison, get(lists[side]), typeOf(lists[side]));
        if (typeOf(lists[side]).primitives & ~cellPrimitives)
            goOnIf(isCell(list), false);
        const std::array<uint32_t, 2> words { 0, PrefetchStep { PrefetchStep::Kind::Characters, 0, side, 0 }.encoded() };
        callLeaf<Integer>(RuntimeOperation::PrefetchElements, { unboxCell(list), positions[side], numberOf(m_mentions.request(RequestKind::Prefetch, std::span<const uint32_t> { words })), Pointer(m_instance) });
    }
    m_out.jump(continuation);
    m_out.appendToJoin(continuation, fork);
    build().statistics().count(StatisticID::ArraysPrefetchedByLoops);
}

void HintEmitter::generatePrefetchElements(const ValueContext& value)
{
    Type listType = typeOf(value->listOperand());
    Boxed list = emitter<ConversionEmitter>().box(value, get(value->listOperand()), listType);
    LBasicBlock continuation = newBlock();
    if (listType.primitives & ~cellPrimitives) {
        LBasicBlock listIsCell = newBlock();
        branch(isCell(list), { normalEdge(listIsCell), rareEdge(continuation) });
        m_out.appendTo(listIsCell);
    }
    CellPointer array = unboxCell(list);
    LBasicBlock isArray = newBlock();
    LBasicBlock holdsBoxed = newBlock();
    LBasicBlock isLong = newBlock();
    branch(hasCellType(array, ArrayType), { normalEdge(isArray), rareEdge(continuation) });
    m_out.appendTo(isArray);
    ElementAccessEmitter& elements = emitter<ElementAccessEmitter>();
    branch(equal(elements.indexingMode(array, IndexingShapeMask), word32(ContiguousShape)), { normalEdge(holdsBoxed), rareEdge(continuation) });
    m_out.appendTo(holdsBoxed);
    branch(aboveOrEqual(elements.arrayLength(array), integer(value->minLength())), { rareEdge(isLong), normalEdge(continuation) });
    m_out.appendTo(isLong);
    Integer position = emitter<ConversionEmitter>().inRepresentation(value, get(value->positionOperand()), typeOf(value->positionOperand()), Representation::Int64).as<Integer>();
    callLeaf<Integer>(RuntimeOperation::PrefetchElements, { array, position, numberOf(m_mentions.request(RequestKind::Prefetch, value->steps())), Pointer(m_instance) });
    m_out.jump(continuation);
    m_out.appendTo(continuation);
}

void HintEmitter::generateAskObjectAgain(const ValueContext& value)
{
    if (value->isShared())
        return;
    if (!emitter<AccessEmitter>().verifiesFastPathAnswers(value->key()))
        return;
    ConversionEmitter& conversions = emitter<ConversionEmitter>();
    ValueID object = value->objectOperand();
    if (FunctionID function = value->function()) {
        if (!conventions().exists(conventions().closureEntryOf(function)))
            return;
        LBasicBlock goesOn = nullptr;
        if (ValueID onlyWhere = value->onlyWhereOperand()) {
            LBasicBlock asks = newBlock();
            goesOn = newBlock();
            branch(in<Condition>(onlyWhere), { normalEdge(asks), normalEdge(goesOn) });
            m_out.appendTo(asks);
        }
        int32_t kindAndStub = static_cast<int32_t>(kindAndStubOfAnswer(value->functionIsGetter() ? KindOfAnswer::Accessor : KindOfAnswer::Value, value->asksChainAbovePrototype() ? StubThatAnswers::ChainAbovePrototype : StubThatAnswers::FunctionThatNameFinds));
        callVoidOperation(value, RuntimeOperation::StopAtStaleAnswer, { conversions.box(value, get(object), typeOf(object)), boxInt32(numberOf(m_mentions.add(NumberSpace::ClosureFunction, function))), identifierNumber(value->key()), word32(kindAndStub) });
        if (goesOn) {
            m_out.jump(goesOn);
            m_out.appendTo(goesOn);
        }
        return;
    }
    ValueID answered = value->answeredOperand();
    int32_t kindAndStub = static_cast<int32_t>(kindAndStubOfAnswer(KindOfAnswer::Value, StubThatAnswers::StateOfWalk) | (value->answerIsMethod() ? accessorIsNoAnswerOfWalk : 0));
    callVoidOperation(value, RuntimeOperation::StopAtStaleAnswer, { conversions.box(value, get(object), typeOf(object)), conversions.box(value, get(answered), typeOf(answered)), identifierNumber(value->key()), word32(kindAndStub) });
}

void HintEmitter::generateCheckSharing(const ValueContext& value)
{
    auto box = [&](ValueID operand) { return operand ? emitter<ConversionEmitter>().box(value, get(operand), typeOf(operand)) : undefined(); };
    auto pair = [&](uint64_t high, uint32_t low) { return integer(static_cast<int64_t>(high << 32 | low)); };
    LineColumn place = m_program.lineColumnFor(ModuleID(value->sharingModule()), value->sharingPosition());
    Word32 name = value->key() ? identifierNumber(value->key()) : word32(static_cast<int32_t>(value->sharingName()));
    callVoidOperation(value, RuntimeOperation::CheckSharing, { box(value->objectOperand()), box(value->valueOperand()), name, pair(value->sharingModule(), value->sharingEvent()), pair(place.line, place.column) });
}

void HintEmitter::generateGuessFailsUnasked(const ValueContext& value)
{
    uint32_t period = build().options().speculationFailurePeriod;
    RELEASE_ASSERT(period);
    int32_t step = static_cast<int32_t>(drawBySeed(build().options().shuffleSeed, DrawnFor::StepOfGuessesThatFail, 0, 0) | 1);
    Machine::PatchOperation* drawn = m_out.patchpoint(Machine::Int64);
    drawn->effects = Machine::Effects::none();
    drawn->effects.writesLocalState = true;
    drawn->setRunsWithoutFrame(true);
    drawn->clobber(RegisterSet::macroClobberedGPRs());
    drawn->setGenerator([step](CCallHelpers& jit, const Machine::PatchParameters& params) {
        AllowMacroScratchRegisterUsage allowScratch(jit);
        CCallHelpers::Address state(instanceGPR, AOT_INSTANCE_OFFSET(runtime.exceptions.stateOfGuessesThatFail));
        jit.load32(state, params[0].gpr());
        jit.add32(CCallHelpers::TrustedImm32(step), params[0].gpr());
        jit.store32(params[0].gpr(), state);
    });
    defineTest(value, belowOrEqual(Integer(drawn), integer(UINT32_MAX / period)));
}

void HintEmitter::generateBeginEffectsCheck(const ValueContext& value)
{
    emitter<RuntimeCallEmitter>().beginWatchOfWhatMayRunAgain(value);
    defineTest(value, belowOrEqual(integer(1), integer(0)));
}

void HintEmitter::generateCheckIterationRestart(const ValueContext& value)
{
    emitter<RuntimeCallEmitter>().endWatchOfWhatRunsAgain(value, definitionOf(value->beginningOperand()));
}

void HintEmitter::generateCheckInlineeFallback(const ValueContext& value)
{
    emitter<RuntimeCallEmitter>().endWatchOfWhatRunsAgain(value, definitionOf(value->beginningOperand()));
}

void HintEmitter::generateCheckReloadBypass(const ValueContext& value)
{
    emitter<RuntimeCallEmitter>().endWatchOfWhatRunsAgain(value, definitionOf(value->beginningOperand()));
}

bool HintEmitter::shouldEmitLifetimeEnds()
{
    return sourcesOfProofsCheckedUnder(build().options().testing) & bitOfSourceOfProofs(ProofSource::Lifetime);
}

void HintEmitter::emitLifetimeEnd(const OperationContext& context, ValueID cell)
{
    const Operation& made = operationAt(definitionOf(cell));
    if ((made.opcode == Opcode::NewObject && made.storage() == AllocationStorage::Frame) || emitter<ConstantEmitter>().closureLentLiesInFrame(definitionOf(cell)))
        return;
    FunctionID madeIn = generator().code().inlineFrames()[made.inlineFrame].callee;
    m_out.suspendDeclaredAccesses();
    callVoidOperation(context, RuntimeOperation::PoisonCell, { in<CellPointer>(cell), word32(static_cast<int32_t>(madeIn.index())) });
    m_out.resumeDeclaredAccesses();
}

void HintEmitter::noteThatCellIsLent(const ValueContext& made, CellPointer cell)
{
    FunctionID madeIn = generator().code().inlineFrames()[made->inlineFrame].callee;
    m_out.suspendDeclaredAccesses();
    callVoidOperation(made, RuntimeOperation::PoisonCell, { cell, word32(static_cast<int32_t>(madeIn.index() | PoisonedCell::isLentForCallAhead)) });
    m_out.resumeDeclaredAccesses();
}

void HintEmitter::crashIfLifetimeEnded(const OperationContext& context, CellPointer cell)
{
    if (!shouldEmitLifetimeEnds())
        return;
    Word32 type(m_out.load8ZeroExt32(m_out.address(m_heaps.collectorState, cell.value(), JSCell::typeInfoTypeOffset())));
    emitter<ThrowEmitter>().requireOrCrash(context, notEqual(type, word32(ObjectType)), boxCell(cell), ProofSource::Lifetime);
}

void HintEmitter::pollWhereNoFrameIsSetUp(const OperationContext& context)
{
    RELEASE_ASSERT(hasFaultingLoopPolls);
    Machine::PatchOperation* patchpoint = m_out.patchpoint(Machine::Void);
    patchpoint->clobber(RegisterSet::macroClobberedGPRs());
    patchpoint->setRunsWithoutFrame(true);
    patchpoint->setShowsRegistersToCollector(true);
    uint32_t site = emitter<RuntimeCallEmitter>().addSite(context);
    patchpoint->setGenerator([records = &m_records, site](CCallHelpers& jit, const Machine::PatchParameters& params) {
        if (!params.frameIsSetUp())
            emitFaultingLoad(jit, params, records, site, false);
    });
}

void HintEmitter::emitPoll(const ValueContext& value)
{
    Machine::PatchOperation* patchpoint = m_out.patchpoint(Machine::Void);
    Effects effects = effectsOf(value);
    RELEASE_ASSERT(effects.mayBeTerminated && effects.mayThrow.isDeclaredOnlyForLackOfMemory());
    effects.writes.remove(AbstractHeapSet { AbstractHeap::RuntimeState });
    emitter<RuntimeCallEmitter>().applyEffects(patchpoint, effects, ArgumentBufferAccess::None, false, RuntimeCallEmitter::CellConversions::None);
    patchpoint->clobber(RegisterSet::macroClobberedGPRs());
    m_out.procedure().noteLoopPoll(patchpoint);
    uint32_t site = emitter<RuntimeCallEmitter>().addSite(value);

    bool leavesOwedError = m_code.marksOf(value.id()).contains(SweepMark::LeavesOwedError);
    if (hasFaultingLoopPolls) {
        patchpoint->setRunsWithoutFrame(!isARM64());
        patchpoint->setShowsRegistersToCollector(true);
        patchpoint->setGenerator([records = &m_records, site, leavesOwedError](CCallHelpers& jit, const Machine::PatchParameters& params) {
            emitFaultingLoad(jit, params, records, site, leavesOwedError);
        });
        emitter<ExceptionEmitter>().attachLandingPad(value, patchpoint, site, true);
        return;
    }

    patchpoint->clobberLate(inputs().stubCatalog.summaryOf(pollSlowKey).clobbered);
    m_records.totals.entriesUsed.set(static_cast<unsigned>(AOT::Entry::operationAOTPollSlow));
    patchpoint->setGenerator([records = &m_records, site, leavesOwedError](CCallHelpers& jit, const Machine::PatchParameters& params) {
        emitCompareAndCall(jit, params, records, site, leavesOwedError);
    });
    emitter<ExceptionEmitter>().attachLandingPad(value, patchpoint, site, true);
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
