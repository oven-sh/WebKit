/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTBurstEmitter.h"

#if ENABLE(AOT)

#include "AOTAccessEmitter.h"
#include "AOTBarrierEmitter.h"
#include "AOTConstantEmitter.h"
#include "AOTElementAccessEmitter.h"
#include "AOTHintEmitter.h"
#include "AOTOwnership.h"
#include "AOTRuntimeCallEmitter.h"
#include "AOTSharedElementEmitter.h"
#include "AOTStubsOwnership.h"
#include "AOTStubsSharedProperties.h"
#include "AOTTypeTestEmitter.h"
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

int32_t BurstEmitter::turnsUntilPause(int32_t turns)
{
    // So that short loops pause too.
    return build().options().speculationFailurePeriod ? std::min(turns, 3) : turns;
}

void BurstEmitter::setTurnsLeft(int32_t turns, bool clearsPauses)
{
    Machine::DeclaredAccessesSuspension suspension(m_out);
    turns = turnsUntilPause(turns);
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
void BurstEmitter::checkCall(BlockID block, std::optional<AOT::Entry> operation, StubFamily stub, bool branches)
{
    // But for the pause, none of these takes a lock of ThreadLocks, allocates a cell or polls.
    static constexpr std::array operations {
        AOT::Entry::operationAOTPauseBurst, AOT::Entry::operationAOTTryHoldListForBurst, AOT::Entry::operationAOTTypedArrayPut, AOT::Entry::operationAOTTypedArrayLength,
        AOT::Entry::operationAOTIsCallable, AOT::Entry::operationAOTRefreshViewMirror, AOT::Entry::operationAOTStoreFirstObject, AOT::Entry::operationAOTStringEqualsLiteral,
    };
    static constexpr std::array stubs {
        StubFamily::WriteBarrier, StubFamily::RememberElement, StubFamily::ToBoolean, StubFamily::ValueIsTruthy, StubFamily::IsCallableCell, StubFamily::TypeOf,
    };
    if (!block || !m_code.bursts()->mayHoldListsIn(block) || generator().m_looksUpForBurst)
        return;
    // These call an operation only for cells, and BurstChecker admits no comparison that looks into one.
    bool isComparison = branches && (stub == StubFamily::Equal || stub == StubFamily::BinaryOperation);
    if (operation ? !std::ranges::contains(operations, *operation) : !isComparison && !std::ranges::contains(stubs, stub))
        generator().m_hasFailed = true;
}

// The same for what is made at its first use, which locks the tables.
void BurstEmitter::checkPureCall(const Machine::PureFunction& function)
{
    using enum PureOperation;
    static constexpr std::array makeCells { StringConstant, KeyConstant, BigIntConstant, BuiltinCell, ModuleNamespace, ModuleBuiltinCell, SingletonClosure };
    BlockID block = generator().blockBeingGenerated();
    if (!block || !m_code.bursts()->mayHoldListsIn(block) || generator().m_cellsMadeInFrontOfBursts.contains(function))
        return;
    if (std::ranges::any_of(makeCells, [&](PureOperation maker) { return function.id >> 32 == std::to_underlying(maker); }))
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
LValue BurstEmitter::lookUp(ValueID id, Boxed receiver)
{
    ValueContext read = generator().contextOf(m_code.blockOf(id), id);
    SetForScope<const OperationContext*> whileReading(generator().m_operation, &read);
    SetForScope whileLookingUp(generator().m_looksUpForBurst, true);
    Machine::DeclaredAccessesSuspension suspension(m_out);
    m_out.forgetLoadsFrom(m_heaps.root);
    return emitter<AccessEmitter>().readSharedProperty(read, receiver, read->key(), findSharedById()).value();
}

// Two entries, since a pause could not load the receiver from a saved frame.
void BurstEmitter::makeLookup(ValueID lookup, ValueID holder)
{
    Boxed receiver = representationOf(holder) == Representation::Cell ? boxCell(in<CellPointer>(holder)) : in<Boxed>(holder);
    LValue answer = lookUp(lookup, receiver);
    generator().m_loadsInFrontOfBursts.append({ lookup, receiver.value() });
    generator().m_loadsInFrontOfBursts.append({ lookup, answer });
}

auto BurstEmitter::lastMade(ValueID lookup) -> MadeLookup
{
    auto& loads = generator().m_loadsInFrontOfBursts;
    size_t index = loads.reverseFindIf([&](const auto& load) { return load.first == lookup; });
    return { Boxed(loads[index - 1].second), loads[index].second };
}

void BurstEmitter::makeCellsOf(ValueID id)
{
    Machine::DeclaredAccessesSuspension suspension(m_out);
    auto make = [&](BuiltinID builtin) {
        BuiltinCellKey key = BuiltinCellKey::object(builtin);
        if (!key.hasCell(m_program.builtins()))
            return;
        emitter<ConstantEmitter>().builtinCell(builtin);
        generator().m_cellsMadeInFrontOfBursts.append(pureFunction(PureOperation::BuiltinCell, key.encoded()));
    };
    const Operation& use = m_code.at(id);
    if (use.opcode == Opcode::Builtin)
        return make(m_program.builtins().canonicalID(use.builtin()));
    const ValueID tested = use.valueOperand();
    const TypeTestPlan& plan = use.asksInFull() ? typeTestPlanFor(TypeTable::anything, Representation::JSValue, use.testedType()) : typeTestPlanFor(typeIDOf(tested), representationOf(tested), use.testedType());
    for (const CellTest& test : plan.cellTests) {
        if (test.kind == CellTestKind::IsBuiltinCell)
            make(test.builtin);
        if (test.kind == CellTestKind::IsSymbol) {
            emitter<ConstantEmitter>().keyConstant(test.symbol);
            generator().m_cellsMadeInFrontOfBursts.append(pureFunction(PureOperation::KeyConstant, test.symbol.index()));
        }
    }
}

void BurstEmitter::generateBegin(const ValueContext& value)
{
    if (const Bursts::Part* part = partOf(m_code, value.id())) {
        for (ValueID use : part->usesOfLazyCells)
            makeCellsOf(use);
    }
    m_out.forgetLoadsFrom(m_heaps.root);
    setTurnsLeft(turnsBetweenPauses, true);
    if (const Bursts::Part* part = partOf(m_code, value.id())) {
        markIsInBurst(part->hasBlocks);
        for (ValueID lookup : part->lookups)
            makeLookup(lookup, partOf(m_code, lookup)->holderAtBegin);
        // No operand has these bits: they are an impure NaN, or no safe integer.
        for (ValueID id : part->remembered) {
            Machine::DeclaredAccessesSuspension suspension(m_out);
            m_out.store64(m_out.constInt64(machineTypeOf(representationOf(keysOf(id)[0])) == Machine::Double ? -1 : std::numeric_limits<int64_t>::min()), rememberedWord(id, 1));
        }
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
    for (ValueID id : partOf(m_code, guard.id())->askedAgain) {
        const Operation& test = m_code.at(id);
        if (!generator().dominates(test.block(), guard.block()))
            return require(m_out.opaque(m_out.booleanFalse));
        size_t kept = partOf(m_code, id)->isWatched ? notFound : loads.reverseFindIf([&](const auto& load) { return load.first == id; });
        CellPointer view(kept == notFound ? get(test.valueOperand()).value : loads[kept].second);
        require(emitter<TypeTestEmitter>().isPristine(view, test.builtinClass(), test.aspects()).value());
    }
    auto bitsOf = [&](LValue value) { return value->type() == Machine::Double ? m_out.bitCast(value, Machine::Int64) : value; };
    if (watched.containsIf(isLookup)) {
        LValue areUnchanged = ask(LoopHolds::Pause::LendLists);
        for (ValueID read : watched) {
            if (isLookup(read))
                areUnchanged = m_out.bitAnd(areUnchanged, m_out.equal(lookUp(read, lastMade(read).receiver), lastMade(read).answer));
        }
        require(m_out.bitAnd(ask(LoopHolds::Pause::TakeListsBack), areUnchanged));
        m_out.forgetLoadsFrom(m_heaps.root);
    }
    for (auto [read, load] : loads) {
        if (watched.contains(read) && !isLookup(read))
            require(m_out.equal(bitsOf(load), bitsOf(m_out.Machine::Builder::load(load->opcode(), load->type(), load->child(0), load->offset(), m_heaps.root))));
    }
}

// One way leads to it from the head, and that can be gone a second time.
ValueID BurstEmitter::guardAtStartOfTurn(size_t positionOfHead)
{
    const auto& order = generator().m_order;
    const BlockID head = order[positionOfHead];
    for (size_t position = positionOfHead; position < order.size() && (position == positionOfHead || !m_code.at(order[position]).isLoopHead); ++position) {
        const Terminator& end = m_code.at(order[position]).terminator;
        if (end.kind != TerminatorKind::Branch || operationAt(end.conditionOperand()).opcode != Opcode::BurstGoesOn)
            continue;
        auto hasEffect = [&](ValueID id) { return id != end.conditionOperand() && operationAt(id).traits().mayWriteObservableState(); };
        for (BlockID block = order[position]; std::ranges::none_of(m_code.valuesOf(block), hasEffect);) {
            if (block == head)
                return end.conditionOperand();
            EdgeID edge = m_code.at(block).firstEdgeIn();
            if (!edge || m_code.at(edge).nextInto())
                break;
            block = m_code.at(edge).from;
        }
        break;
    }
    return { };
}

// What every turn adds to it, or 0.
int32_t BurstEmitter::stepOf(BlockID head, size_t indexOfParameter)
{
    static constexpr OpcodeSet steps { Opcode::Increment, Opcode::Decrement };
    static constexpr OpcodeSet sums { Opcode::Add, Opcode::Sub };
    // At 2 ** 53 a number stops counting.
    static constexpr Range countable { -(int64_t { 1 } << 52), int64_t { 1 } << 52 };
    static constexpr int32_t longestStep = INT32_MAX / turnsBetweenPauses;
    const ValueID counter = m_code.at(head).parameters()[indexOfParameter];
    if (!generator().m_values[counter.index()] || (representationOf(counter) != Representation::Int32 && representationOf(counter) != Representation::Int64))
        return 0;
    if (!typeOf(counter).isInteger() || !typeOf(counter).integers.isSubsetOf(countable))
        return 0;
    int64_t common = 0;
    for (EdgeID edge = m_code.at(head).firstEdgeIn(); edge; edge = m_code.at(edge).nextInto()) {
        if (!generator().dominates(head, m_code.at(edge).from))
            continue;
        const Operation& next = operationAt(m_code.valueBehindNames<valuePreservingOpcodes>(m_code.at(edge).arguments()[indexOfParameter]));
        bool addsConstant = steps.contains(next.opcode) || (sums.contains(next.opcode) && operationAt(next.operand(1)).opcode == Opcode::Integer);
        if (!addsConstant || next.form() != OperatorForm::Integers || m_code.valueBehindNames<valuePreservingOpcodes>(next.operand(0)) != counter)
            return 0;
        int64_t step = steps.contains(next.opcode) ? 1 : operationAt(next.operand(1)).integer();
        if (next.opcode == Opcode::Decrement || next.opcode == Opcode::Sub)
            step = -step;
        if (!step || std::abs(step) > longestStep || (common && step != common))
            return 0;
        common = step;
    }
    return static_cast<int32_t>(common);
}

// The `n` of a head that asks `counter < n`, if nothing has code between that and the guard.
ValueID BurstEmitter::boundRightInFrontOf(ValueID guard, BlockID head, ValueID counter, int32_t step)
{
    const Terminator& end = m_code.at(head).terminator;
    if (end.kind != TerminatorKind::Branch || m_code.at(end.taken()).to != m_code.blockOf(guard) || !m_code.at(end.taken()).arguments().empty() || generator().testOfBranch(head) != end.conditionOperand())
        return { };
    auto isOnlyName = [&](ValueID id) { return id == guard || (operationAt(id).opcode == Opcode::Narrowed && representationOf(id) == representationOf(operationAt(id).valueOperand())); };
    if (!std::ranges::all_of(m_code.valuesOf(m_code.blockOf(guard)), isOnlyName) || !m_code.at(m_code.at(m_code.blockOf(guard)).terminator.notTaken()).arguments().empty())
        return { };
    const Operation& test = operationAt(end.conditionOperand());
    const OpcodeSet relations = step > 0 ? OpcodeSet { Opcode::Less, Opcode::LessEq } : OpcodeSet { Opcode::Greater, Opcode::GreaterEq };
    if (!relations.contains(test.opcode) || test.form() != OperatorForm::Integers || m_code.valueBehindNames<valuePreservingOpcodes>(test.leftOperand()) != counter)
        return { };
    const ValueID bound = test.rightOperand();
    bool isInteger = m_code.isConstant(bound) ? typeOf(bound).integers.isSingleValue() : (m_code.blockOf(bound) != head && (representationOf(bound) == Representation::Int32 || representationOf(bound) == Representation::Int64));
    if (!isInteger || !typeOf(bound).isInteger())
        return { };
    auto isInt32 = [&](ValueID id) { return typeOf(id).integers.isSubsetOf({ INT32_MIN, INT32_MAX }); };
    bool fits = generator().m_values[counter.index()]->type() == Machine::Int32 ? isInt32(counter) && isInt32(bound) : m_code.isConstant(bound) || representationOf(bound) == Representation::Int64 || isInt32(bound);
    return fits ? bound : ValueID();
}

void BurstEmitter::askLimit(const TerminatorContext& terminator)
{
    auto& entry = *generator().m_entryOfBurst;
    const Opcode relation = operationAt(m_code.at(entry.headWithLimit).terminator.conditionOperand()).opcode;
    BranchTargets targets { generator().edgeTo(terminator, 0), generator().edgeTo(terminator, 1) };
    LBasicBlock head = m_out.m_block;
    LBasicBlock limitIsReached = newBlock();
    entry.pauses = newBlock();
    m_out.appendTo(limitIsReached);
    m_out.branch(generator().askCounter(relation, entry.counter, entry.bound), rareEdge(entry.pauses), targets.notTaken);
    m_out.appendTo(head);
    m_out.branch(generator().askCounter(relation, entry.counter, entry.limit), targets.taken, normalEdge(limitIsReached));
}

void BurstEmitter::layOutEntry(size_t positionOfHead)
{
    CodeGenerator& generator = this->generator();
    const BlockID head = generator.m_order[positionOfHead];
    const ValueID guard = guardAtStartOfTurn(positionOfHead);
    unsigned numberOfEntries = 0;
    unsigned numberOfWaysBack = 0;
    for (EdgeID edge = m_code.at(head).firstEdgeIn(); guard && edge; edge = m_code.at(edge).nextInto())
        ++(generator.dominates(head, m_code.at(edge).from) ? numberOfWaysBack : numberOfEntries);
    // A head that nothing comes back to may have no machine block of its own.
    if (numberOfEntries != 1 || !numberOfWaysBack)
        return;

    auto& entry = generator.m_entryOfBurst.emplace(CodeGenerator::EntryOfBurst { guard });
    const int32_t turns = turnsUntilPause(turnsBetweenPauses);
    std::span<const ValueID> parameters = m_code.at(head).parameters();
    ValueID counter;
    ValueID bound;
    int32_t distance = 0;
    for (size_t index = 0; index < parameters.size(); ++index) {
        int32_t step = stepOf(head, index);
        if (!step)
            continue;
        if (const Range range = typeOf(parameters[index]).integers; range.maximum - range.minimum < std::abs(step * turns))
            return;
        if (bound)
            continue;
        counter = parameters[index];
        bound = boundRightInFrontOf(guard, head, counter, step);
        distance = step * turns;
    }

    entry.block = generator.blockFor(head);
    m_out.appendTo(entry.block);
    m_out.setOrigin(Machine::Origin());
    LValue first = counter ? generator.m_values[counter.index()] : nullptr;
    if (bound) {
        ValueContext context = generator.contextOf(m_code.blockOf(guard), guard);
        SetForScope<const OperationContext*> whileEntering(generator.m_operation, &context);
        auto wide = [&](LValue value) { return value->type() == Machine::Int32 ? m_out.signExt32To64(value) : value; };
        auto likeCounter = [&](LValue value) { return first->type() == Machine::Int32 ? low32(Integer(value)).value() : value; };
        LValue last = m_code.isConstant(bound) ? m_out.constInt64(typeOf(bound).integers.minimum) : wide(get(bound).value);
        LValue due = m_out.add(wide(first), m_out.constInt64(distance));
        entry.headWithLimit = head;
        entry.bound = likeCounter(last);
        entry.limit = likeCounter(m_out.select(distance > 0 ? m_out.lessThan(due, last) : m_out.greaterThan(due, last), due, last));
    } else if (counter) {
        // The word then holds the counter of the next pause, which a turn only has to load.
        Machine::DeclaredAccessesSuspension suspension(m_out);
        LValue due = m_out.add(first->type() == Machine::Int64 ? low32(Integer(first)).value() : first, m_out.constInt32(distance));
        Machine::PatchOperation* patch = patchOfCounter();
        patch->appendSomeRegister(due);
        patch->setGenerator([](CCallHelpers& jit, const Machine::PatchParameters& params) {
            AllowMacroScratchRegisterUsage allowScratch(jit);
            jit.store32(params[0].gpr(), AOT_OWNERSHIP_WORD(turnsLeftInBurst));
        });
    }
    LBasicBlock turn = newBlock();
    for (ValueID parameter : parameters) {
        LValue& phi = generator.m_values[parameter.index()];
        if (!phi)
            continue;
        LValue ofTurn = m_out.phiIn(turn, phi->type());
        m_out.upsilon(phi, ofTurn);
        entry.phisOfTurnAndEntry.append({ ofTurn, std::exchange(phi, ofTurn) });
    }
    m_out.jump(normalEdge(turn));
    generator.m_blocks[head.index()] = turn;
    entry.counter = counter ? generator.m_values[counter.index()] : nullptr;
}

void BurstEmitter::countTurn(LValue counter, LBasicBlock goesOn, LBasicBlock pauses)
{
    Machine::PatchOperation* count = patchOfCounter();
    count->effects.terminal = true;
    if (counter)
        count->appendSomeRegister(counter);
    m_out.m_block->setSuccessors(normalEdge(goesOn), rareEdge(pauses));
    count->setGenerator([goesByCounter = !!counter](CCallHelpers& jit, const Machine::PatchParameters& params) {
        AllowMacroScratchRegisterUsage allowScratch(jit);
        CCallHelpers::Jump isDue = goesByCounter
            ? jit.branch32(CCallHelpers::Equal, params[0].gpr(), AOT_OWNERSHIP_WORD(turnsLeftInBurst))
            : jit.branchAdd32(CCallHelpers::Zero, CCallHelpers::TrustedImm32(-1), AOT_OWNERSHIP_WORD(turnsLeftInBurst));
        CCallHelpers::Jump isNotDue = params.fallsThroughToSuccessor(0) ? CCallHelpers::Jump() : jit.jump();
        params.addLatePath([isDue, isNotDue, turn = params.successorLabels()[0], pause = params.successorLabels()[1]](CCallHelpers& jit) {
            isDue.linkTo(*pause, &jit);
            if (isNotDue.isSet())
                isNotDue.linkTo(*turn, &jit);
        });
    });
}

void BurstEmitter::generateGuard(const ValueContext& value)
{
    const auto* entry = generator().m_entryOfBurst && generator().m_entryOfBurst->guard == value.id() ? &*generator().m_entryOfBurst : nullptr;
    if (generator().isLayingOutTurns() || (entry && !entry->block))
        return defineTest(value, boolean(true));
    defineTestWithFailures(value, [&](BlockEdge ended) {
        LBasicBlock pauses = entry && entry->pauses ? entry->pauses : newBlock();
        LBasicBlock goesOn = newBlock();
        if (entry && entry->pauses)
            m_out.jump(normalEdge(goesOn));
        else
            countTurn(entry ? entry->counter : nullptr, goesOn, pauses);
        m_out.appendTo(pauses);
        pause(value, true, ended);
        if (!entry || !entry->counter)
            setTurnsLeft(turnsBetweenPauses);
        if (entry) {
            for (auto [ofTurn, ofEntry] : entry->phisOfTurnAndEntry)
                m_out.upsilon(ofTurn, ofEntry);
        }
        m_out.jump(normalEdge(entry ? entry->block : goesOn));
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

void BurstEmitter::markIsInBurst(bool isInBurst)
{
    if (!ASSERT_ENABLED)
        return;
    Machine::DeclaredAccessesSuspension suspension(m_out);
    Machine::PatchOperation* mark = patchOfCounter();
    mark->numGPScratchRegisters = scratchesForLoopHolds;
    mark->setGenerator([isInBurst](CCallHelpers& jit, const Machine::PatchParameters& params) {
        AllowMacroScratchRegisterUsage allowScratch(jit);
        jit.store8(CCallHelpers::TrustedImm32(isInBurst), CCallHelpers::Address(loadLoopHolds(jit, params), LoopHolds::offsetOfIsInBurst()));
    });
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

bool BurstEmitter::remembersResult(const Code& code, ValueID id)
{
    const Bursts::Part* part = partOf(code, id);
    return part && part->remembersResult;
}

Vector<ValueID, 2> BurstEmitter::keysOf(ValueID remembered)
{
    Vector<ValueID, 2> keys;
    m_code.at(remembered).forEachChild([&](ValueID operand) {
        if (!m_code.isConstant(operand))
            keys.append(operand);
    });
    return keys;
}

// The result, then the keys.
TypedPointer BurstEmitter::rememberedWord(ValueID id, unsigned index)
{
    auto& slots = generator().m_rememberedResults;
    auto find = [&] { return slots.findIf([&](const auto& slot) { return slot.first == id; }); };
    if (find() == notFound) {
        Machine::StackSlot* slot = generator().m_proc.addStackSlot((1 + keysOf(id).size()) * sizeof(uint64_t));
        slot->setIsDeadAtSuspensions(true);
        slot->setMayChangeAddress();
        slots.append({ id, slot });
    }
    return m_out.address(m_heaps.frameSlots, m_out.slotBase(slots[find()].second), index * sizeof(uint64_t));
}

void BurstEmitter::generateRemembered(const ValueContext& value)
{
    auto load = [&](unsigned index, LType type) {
        Machine::DeclaredAccessesSuspension suspension(m_out);
        return m_out.load(rememberedWord(value.id(), index), type);
    };
    auto store = [&](unsigned index, LValue word) {
        Machine::DeclaredAccessesSuspension suspension(m_out);
        m_out.store(word, rememberedWord(value.id(), index));
    };
    m_out.forgetLoadsFrom(m_heaps.frameSlots);
    Vector<LValue, 2> keys;
    LValue difference = nullptr;
    for (ValueID operand : keysOf(value.id())) {
        LValue key = get(operand).value;
        keys.append(key->type() == Machine::Double ? m_out.bitCast(key, Machine::Int64) : key->type() == Machine::Int32 ? m_out.signExt32To64(key) : key);
        LValue bits = m_out.bitXor(keys.last(), load(keys.size(), Machine::Int64));
        difference = difference ? m_out.bitOr(difference, bits) : bits;
    }
    auto compute = [&] {
        for (unsigned index = 0; index < keys.size(); ++index)
            store(1 + index, keys[index]);
        Operand result = Number(m_out.constDouble(PNaN));
        SetForScope<Operand*> takesDefinition(generator().m_definitionTaken, &result);
        CodeGenerator::operationDispatchers()[static_cast<size_t>(value.opcode())](generator(), value);
        RELEASE_ASSERT(!generator().m_values[value.id().index()]);
        if (generator().holdsAnyNaN(value.id()))
            result = generator().settledNaN(result.as<Number>());
        store(0, result.value);
        return result.as<Number>();
    };
    define(value, selectByBranch<Number>(Condition(m_out.notZero64(difference)), compute, [&] { return Number(load(0, Machine::Double)); }, Machine::EdgeClass::Unlikely));
}

// The turns would go back and forth between two values of one place.
void BurstEmitter::takeValueOfAliases(const ValueContext& read, const Bursts::Part& part)
{
    auto& reads = generator().m_readsWithAliases;
    LValue value = generator().m_hasFailed || !generator().m_values[read.id().index()] ? nullptr : get(read.id()).value;
    auto find = [&](ValueID alias) { return reads.reverseFindIf([&](const auto& earlier) { return earlier.read == alias; }); };
    if (!value || part.aliases.containsIf([&](ValueID alias) { return find(alias) == notFound; })) {
        // As in checkCall().
        generator().m_hasFailed = true;
        return;
    }
    LValue holder = get(read->operand(0)).value;
    LValue position = Bursts::loadsOfElements.contains(read.opcode()) ? get(read->positionOperand()).value : m_out.constInt64(0);
    auto wide = [&](LValue integer) { return integer->type() == Machine::Int32 ? m_out.signExt32To64(integer) : integer; };
    for (ValueID alias : part.aliases) {
        const auto& earlier = reads[find(alias)];
        auto atSamePosition = [&] { return m_out.equal(wide(position), wide(earlier.position)); };
        if (!part.isInTurn || holder == earlier.holder) {
            value = m_out.select(m_out.bitAnd(m_out.equal(holder, earlier.holder), atSamePosition()), earlier.value, value);
            continue;
        }
        // A turn over another list pays one comparison.
        auto ofSameList = [&] { return Boxed(m_out.select(atSamePosition(), earlier.value, value)); };
        value = selectByBranch<Boxed>(Condition(m_out.equal(holder, earlier.holder)), ofSameList, [&] { return Boxed(value); }, Machine::EdgeClass::Unlikely).value();
    }
    generator().m_values[read.id().index()] = value;
    if (part.givesValueToAliases)
        reads.append({ read.id(), holder, position, value });
}

void BurstEmitter::generateAccess(const ValueContext& value, const Bursts::Part& part)
{
    if (part.slotTaken)
        return generateTestThatHolds(value, part);
    if (value.opcode() == Opcode::GetValueAtSiteOrAbsent) {
        if (!part.holderAtBegin)
            makeLookup(value.id(), value->objectOperand());
        return define(value, Boxed(lastMade(value.id()).answer));
    }
    // A pause that asks again could not load the view from a saved frame.
    if (value.opcode() == Opcode::IsPristine && !part.isWatched && generator().m_keepsValuesInHeapFrame)
        generator().m_loadsInFrontOfBursts.append({ value.id(), get(value->valueOperand()).value });
    if (SharedElementEmitter shared(generator()); shared.slotLoadedByTestOf(value)) {
        ValueID test = shared.testInFrontOfSlotRead(value.id());
        auto& loads = generator().m_loadsInFrontOfBursts;
        for (size_t index = part.isWatched ? loads.size() : 0; index--;) {
            if (loads[index].first == test)
                loads.append({ value.id(), loads[index].second });
        }
    } else if (part.isWatched)
        m_out.forgetLoadsFrom(m_heaps.root);
    else if ((Bursts::loadsOfPlaces | Bursts::testsOfPlaces).contains(value.opcode()) && !part.followsTestOfItsPlace) {
        // A load under another name may have found a later value since.
        bool isOfList = Bursts::accessesOfHeldLists.contains(value.opcode());
        m_out.forgetLoadsFrom(isOfList ? m_heaps.elementsOfArrays : m_heaps.entire(value.opcode() == Opcode::GetEnvironmentField ? AbstractHeap::EnvironmentFields : AbstractHeap::ObjectFields));
    }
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
    if (part.givesValueToAliases || !part.aliases.isEmpty())
        takeValueOfAliases(value, part);
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
