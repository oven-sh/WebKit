/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTCodeGenerator.h"

#if ENABLE(AOT)

#include "AOTCallEmitter.h"
#include "AOTDecimalEmitter.h"
#include "AOTSavedFrameEmitter.h"
#include <wtf/Scope.h>
#include <wtf/SetForScope.h>

namespace JSC { namespace AOT { namespace Typed {

bool CodeGenerator::mayComputeWithDecimals() const
{
    return !m_checksEffects && !m_interleaving && !m_headOfTurnsLaidOut && !m_rotatingIteration && !m_rows && !m_lanes;
}

void CodeGenerator::findReusedDecimals()
{
    m_reusedDecimals = nullptr;
    if (!code().hasLoops() || m_checksEffects || m_rows || build().options().admitsUnseenCode())
        return;
    const ReusedDecimals& reused = emitter<DecimalEmitter>().findReusedDecimals(order(), scopedLambda<bool(BlockID, BlockID)>([&](BlockID home, BlockID user) {
        return dominates(home, user);
    }), scopedLambda<Effects(ValueID)>([&](ValueID value) {
        return effectsOf(contextOf(code().blockOf(value), value));
    }));
    if (!reused.numberOfObjects())
        return;
    build().statistics().count(StatisticID::DecimalsReused);
    m_reusedDecimals = &reused;
}

Boxed CodeGenerator::getReusedDecimal(ValueID value)
{
    SetForScope withoutLettingGo(m_reusedDecimals, nullptr);
    return get(value).as<Boxed>();
}

Operand CodeGenerator::getReusedDecimalToPass(const Edge& edge, ValueID argument, ValueID parameter)
{
    if (!m_reusedDecimals->shareObject(argument, parameter))
        letGoOfDecimal(argument, !m_isPassingHandlerArguments && letsGoOfDecimalsInLine(edge.from) && letsGoOfDecimalsInLine(edge.to));
    SetForScope withoutLettingGo(m_reusedDecimals, nullptr);
    return getIn(argument, carriedRepresentationOf(parameter));
}

bool CodeGenerator::isReusedDecimal(ValueID value) const
{
    return m_reusedDecimals->contains(value);
}

// Turns that are laid out behind one another would let them go.
bool CodeGenerator::carriesReusedDecimals(const Block& head) const
{
    return std::ranges::any_of(head.parameters(), [&](ValueID parameter) { return isReusedDecimal(parameter); });
}

void CodeGenerator::letGoOfDecimal(ValueID value, bool inLine)
{
    DecimalEmitter& decimals = emitter<DecimalEmitter>();
    unsigned object = m_reusedDecimals->objectOf(value);
    ValueID reader = m_operation ? m_operation->valueID() : ValueID();
    if (m_reusedDecimals->waitsForStore(value)) {
        RELEASE_ASSERT(!reader || value == reader || value == decimals.valueThatHasWaited());
        return;
    }
    if (reader && !m_isPassingHandlerArguments && m_reusedDecimals->leavesObjectOf(value, reader))
        return;
    // A landing pad serves the whole block.
    if (m_isPassingHandlerArguments || !decimals.objectsLetGoForRestOfBlock().get(object))
        decimals.letGo(object, static_cast<DecimalEmitter::MayBranch>(inLine));
}

bool CodeGenerator::letsGoOfDecimalsInLine(BlockID block)
{
    return isInLoop(block) && code().at(block).frequency == BlockFrequency::Normal && mayComputeWithDecimals() && !emitter<DecimalEmitter>().runAsWritten().continuation;
}

void CodeGenerator::letGoOfDecimalForRestOfBlock(BlockID block, ValueID operand)
{
    if (!isReusedDecimal(operand) || m_reusedDecimals->waitsForStore(operand))
        return;
    DecimalEmitter& decimals = emitter<DecimalEmitter>();
    if (unsigned object = m_reusedDecimals->objectOf(operand); !decimals.objectsLetGoForRestOfBlock().set(object))
        decimals.letGo(object, static_cast<DecimalEmitter::MayBranch>(letsGoOfDecimalsInLine(block)));
}

void CodeGenerator::forgetDecimals(const BitVector& objects)
{
    DecimalEmitter& decimals = emitter<DecimalEmitter>();
    for (size_t object : objects) {
        if (!decimals.objectsLetGoForRestOfBlock().get(object))
            decimals.letGo(object, DecimalEmitter::MayBranch::No);
    }
}

void CodeGenerator::forgetDecimalsAtCall(const OperationContext* context)
{
    if (m_reusedDecimals && context && context->block() && effectsOf(*context).mayRunOtherCode())
        emitter<DecimalEmitter>().forgetAheadOfOtherCode(*context);
}

bool CodeGenerator::wouldForgetDecimalsAtCallSlow(const OperationContext& context)
{
    DecimalEmitter& decimals = emitter<DecimalEmitter>();
    if (!context.valueID() || !(usesLoopForms(context.block()) || code().at(context.block()).keepsSitesThoughRare) || decimals.runAsWritten().continuation || !effectsOf(context).mayRunOtherCode())
        return false;
    BitVector objects = m_reusedDecimals->objectsFoundByOtherCodeIn(context.block());
    objects.exclude(decimals.objectsLetGoForRestOfBlock());
    return !objects.isEmpty();
}

bool CodeGenerator::generateEndOfWaitOrForgetDecimals(const ValueContext& context)
{
    DecimalEmitter& decimals = emitter<DecimalEmitter>();
    if (!m_reusedDecimals->endsWait(context.id()) || decimals.valueThatHasWaited()) {
        forgetDecimals(m_reusedDecimals->objectsFoundBy(context.id()));
        return false;
    }

    ValueID value = context->valueOperand();
    SetForScope hasWaited(decimals.valueThatHasWaited(), value);
    SetForScope word(m_values[value.index()], m_values[value.index()]);
    if (mayComputeWithDecimals() && !m_hasFailed) {
        SetForScope<const OperationContext*> operation(m_operation, &context);
        Machine::Origin origin = m_out.origin();
        m_out.setOrigin(machineOriginOf(context.id()));
        m_out.clearDeclaredAccesses();
        m_values[value.index()] = decimals.endWait(context).value();
        m_out.setOrigin(origin);
    }
    generateWatched(context);
    return true;
}

void CodeGenerator::beginBlockWithReusedDecimals(BlockID id, const Block& block)
{
    DecimalEmitter& decimals = emitter<DecimalEmitter>();
    if (block.isEntry)
        decimals.beginWithoutReusedObjects();
    for (size_t object : m_reusedDecimals->objectsFoundAtHeadOf(id))
        decimals.letGo(object, DecimalEmitter::MayBranch::No);
}

void CodeGenerator::letGoOfDecimalsReadBy(ValueID reader)
{
    // It may be left to another operation.
    if (!m_reusedDecimals->endsWait(reader)) {
        forgetDecimals(m_reusedDecimals->objectsFoundBy(reader));
        emitter<DecimalEmitter>().objectsLetGoForRestOfBlock().merge(m_reusedDecimals->objectsFoundBy(reader));
    }
    code().at(reader).forEachChild([&](ValueID operand) {
        if (!m_reusedDecimals->leavesObjectOf(operand, reader))
            letGoOfDecimalForRestOfBlock(code().blockOf(reader), operand);
    });
    if (code().at(reader).opcode == Opcode::NewObject && isReusedDecimal(reader))
        emitter<DecimalEmitter>().objectsLetGoForRestOfBlock().clear(m_reusedDecimals->objectOf(reader));
}

void CodeGenerator::letGoOfDecimalsAheadOf(std::span<const ValueID> values, size_t index)
{
    const Operation& operation = code().at(values[index]);
    if (operation.traits().maySuspend()) {
        letGoOfDecimalsAheadOfSuspension(values[index]);
        return;
    }
    letGoOfDecimalsReadBy(values[index]);
    // A callee looks for the suspension right behind its call.
    if (isAwaitedAtOnce(operation, values, index))
        letGoOfDecimalsAheadOfSuspension(values[index + 1]);
}

void CodeGenerator::letGoOfDecimalsAheadOfSuspension(ValueID suspension)
{
    emitter<DecimalEmitter>().letGoOfAllAheadOf(suspension, static_cast<DecimalEmitter::MayBranch>(letsGoOfDecimalsInLine(code().blockOf(suspension))));
}

bool CodeGenerator::mayNameReusedDecimals()
{
    return m_reusedDecimals && emitter<DecimalEmitter>().objectsLetGoForRestOfBlock().bitCount() != m_reusedDecimals->numberOfObjects();
}

void CodeGenerator::resumeWithoutReusedDecimals()
{
    if (m_reusedDecimals)
        emitter<DecimalEmitter>().beginWithoutReusedObjects();
}

void CodeGenerator::finishWithDecimalsAheadOfTerminator(BlockID id, size_t numberOfValuesLeftToTerminator)
{
    const Block& block = code().at(id);
    // What stands between the read of the method and its call may have ended the run.
    if (block.terminator.kind == TerminatorKind::ReturnCall && mayComputeWithDecimals() && emitter<DecimalEmitter>().blockThatRunReturnedFrom() != id)
        beginDecimalRun(id, { }, 0);
    if (!m_reusedDecimals || m_hasFailed)
        return;
    for (ValueID value : code().valuesOf(block).last(numberOfValuesLeftToTerminator))
        letGoOfDecimalsReadBy(value);
    block.terminator.forEachChild([&](ValueID operand) {
        letGoOfDecimalForRestOfBlock(id, operand);
    });
    for (size_t object : m_reusedDecimals->objectsFoundAtEndOf(id))
        emitter<DecimalEmitter>().letGo(object, DecimalEmitter::MayBranch::No);
}

void CodeGenerator::forgetDecimalsLetGo()
{
    emitter<DecimalEmitter>().objectsLetGoForRestOfBlock().clearAll();
}

size_t CodeGenerator::beginDecimalRun(BlockID block, std::span<const ValueID> values, size_t first)
{
    using Step = DecimalRun::Step;
    if (!mayComputeWithDecimals())
        return notFound;
    DecimalEmitter& decimals = emitter<DecimalEmitter>();
    std::optional<DecimalRun> run = decimals.findRun(block, values.subspan(first));
    if (!run)
        return notFound;
    build().statistics().count(StatisticID::DecimalRuns);

    DecimalEmitter::RunAsWritten& end = decimals.runAsWritten();
    end = { };
    for (const DecimalRun::Part& part : run->parts) {
        if (m_keepsValuesInHeapFrame)
            emitter<SavedFrameEmitter>().nameHeapFrameInFrontOfFork(block, part.value);
        if (part.step != Step::IsMadeAhead)
            continue;
        end.madeAhead.append(part.value);
        generateValue(block, part.value, code().at(part.value), false, { });
    }

    auto generateFor = [&](ValueID value, NOESCAPE const Invocable<void(const ValueContext&)> auto& functor) {
        ValueContext context(block, value, code().at(value), handlerOf(block));
        SetForScope<const OperationContext*> operation(m_operation, &context);
        m_out.setOrigin(machineOriginOf(value));
        m_out.clearDeclaredAccesses();
        functor(context);
        m_out.setOrigin(Machine::Origin());
    };
    m_isAheadOfWhatMayThrow = false;
    LBasicBlock asWritten = m_out.newBlock();
    ScopeFork scope = m_out.forkScope();
    BitVector objectsLetGoInFront = decimals.objectsLetGoForRestOfBlock();
    decimals.beginRun(*run, block, asWritten);
    auto endRun = makeScopeExit([&] { decimals.endRun(); });
    for (const DecimalRun::Part& part : run->parts) {
        if (m_hasFailed)
            return notFound;
        if (part.step == Step::IsMadeTwice) {
            if (m_reusedDecimals)
                letGoOfDecimalsReadBy(part.value);
            generateValue(block, part.value, code().at(part.value), false, { });
        } else if (part.step != Step::IsMadeAhead)
            generateFor(part.value, [&](const ValueContext& context) { decimals.generate(context, part); });
    }
    for (const DecimalRun::Part& part : run->parts) {
        if (!part.isReadBehindRun)
            continue;
        generateFor(part.value, [&](const ValueContext& context) {
            decimals.makeObject(context);
            if (m_keepsValuesInHeapFrame && part.step < Step::IsReadThrough)
                emitter<SavedFrameEmitter>().keepInHeapFrame(context);
        });
    }

    if (run->endsInReturnedCall) {
        decimals.blockThatRunReturnedFrom() = block;
        generateFor(run->parts.last().value, [&](const ValueContext& context) {
            Operand result = get(context.id());
            emitter<CallEmitter>().returnValues(singleElementSpan(result));
        });
    } else
        end.continuation = m_out.newBlock();
    for (const DecimalRun::Part& part : run->parts) {
        if (part.step == Step::IsMadeAhead)
            continue;
        LValue made = std::exchange(m_values[part.value.index()], nullptr);
        forgetBoxed(part.value);
        if (made && part.isReadBehindRun && end.continuation)
            end.results.append({ part.value, m_out.anchor(made) });
    }
    if (end.continuation)
        m_out.jump(normalEdge(end.continuation));
    decimals.objectsLetGoForRestOfBlock() = WTF::move(objectsLetGoInFront);
    m_out.appendToJoin(asWritten, scope);
    return first + run->parts.size() - run->endsInReturnedCall;
}

bool CodeGenerator::isMadeAheadOfDecimalRun(ValueID value)
{
    return emitter<DecimalEmitter>().runAsWritten().madeAhead.contains(value);
}

void CodeGenerator::endDecimalRun()
{
    DecimalEmitter::RunAsWritten run = std::exchange(emitter<DecimalEmitter>().runAsWritten(), { });
    if (!run.continuation)
        return;
    Vector<ValueFromBlock, 4> asWritten = run.results.map<Vector<ValueFromBlock, 4>>([&](auto& result) {
        return m_out.anchor(m_values[result.first.index()]);
    });
    m_out.jump(normalEdge(run.continuation));
    m_out.appendTo(run.continuation);
    for (size_t index = 0; index < asWritten.size(); ++index) {
        auto [value, forDecimals] = run.results[index];
        LValue& word = m_values[value.index()];
        word = Operand(representationOf(value), m_out.phi(word->type(), forDecimals, asWritten[index])).value;
    }
}

void CodeGenerator::endElementMovesOrDecimalRun(std::optional<ElementMoves>& moves)
{
    if (moves)
        endElementMoves(moves);
    else
        endDecimalRun();
    if (m_reusedDecimals)
        forgetDecimalsLetGo();
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
