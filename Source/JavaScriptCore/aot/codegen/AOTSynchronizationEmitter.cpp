/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTSynchronizationEmitter.h"

#if ENABLE(AOT)

#include "AOTBarrierEmitter.h"
#include "AOTBuiltinCallEmitter.h"
#include "AOTConversionEmitter.h"
#include "AOTRuntimeCallEmitter.h"
#include "AOTRuntimeIntrinsicEmitter.h"
#include "AOTShapeTestEmitter.h"
#include "AOTSharedElementEmitter.h"
#include "AOTSharedFields.h"
#include "AOTTypedArrayKinds.h"
#include "AllowMacroScratchRegisterUsage.h"
#include "OrderingAssembler.h"
#include "RecentThreadLocals.h"
#include "ThreadSynchronization.h"

namespace JSC { namespace AOT { namespace Typed {

void RuntimeIntrinsicEmitter::generateBeginHold(const ValueContext&) { SynchronizationEmitter(generator()).generateBeginHold(); }
void RuntimeIntrinsicEmitter::generateAcquireLock(const ValueContext& value) { SynchronizationEmitter(generator()).generateAcquireLock(value); }
void RuntimeIntrinsicEmitter::generateEndHold(const ValueContext&) { SynchronizationEmitter(generator()).generateEndHold(); }

void RuntimeIntrinsicEmitter::generateLockForLibrary(const ValueContext& value)
{
    callVoidOperation(value, RuntimeOperation::LockForLibrary, { boxedOperand(value, value->valueOperand()) });
}

void RuntimeIntrinsicEmitter::generateUnlockForLibrary(const ValueContext& value)
{
    callWithoutSite<Condition>(RuntimeOperation::UnlockForLibrary, { boxedOperand(value, value->valueOperand()) });
}

namespace SynchronizationCode {

using Address = CCallHelpers::Address;
using JumpList = CCallHelpers::JumpList;

static Address lockHolder(GPRReg vm) { return Address(vm, VM::offsetOfSynchronizationState() + OBJECT_OFFSETOF(ThreadSynchronizationState, lockHolder)); }
static Address innermostHold(GPRReg vm) { return Address(vm, VM::offsetOfSynchronizationState() + OBJECT_OFFSETOF(ThreadSynchronizationState, innermostHold)); }
static Address previousOf(GPRReg hold) { return Address(hold, OBJECT_OFFSETOF(CompiledHold, previous)); }
static Address lockOf(GPRReg hold) { return Address(hold, OBJECT_OFFSETOF(CompiledHold, lock)); }

static void load(CCallHelpers& jit, Address place, unsigned width, GPRReg result)
{
#if CPU(X86_64)
    width == 8 ? jit.load64(place, result) : jit.load8(place, result);
#else
    width == 8 ? jit.loadAcq64(place, result) : jit.loadAcq8(place, result);
#endif
}

#if CPU(ARM64)
static void exchange(CCallHelpers& jit, Address place, unsigned width, GPRReg stored, GPRReg found, GPRReg status)
{
    place = Ordering::withoutOffset(jit, place);
    Ordering::withLSEOrElse(jit, status, [&] {
        width == 8 ? jit.atomicXchg64(stored, place, found) : jit.atomicXchg8(stored, place, found);
    }, [&] {
        CCallHelpers::Label retry = jit.label();
        width == 8 ? jit.loadLinkAcq64(place, found) : jit.loadLinkAcq8(place, found);
        width == 8 ? jit.storeCondRel64(stored, place, status) : jit.storeCondRel8(stored, place, status);
        jit.branchTest32(CCallHelpers::NonZero, status).linkTo(retry, &jit);
    });
}
#endif

} // namespace SynchronizationCode

// Instructions that no access to memory is moved across. The register of the result is free from the start.
template<typename Emit>
LValue SynchronizationEmitter::sequence(std::initializer_list<LValue> operands, LBasicBlock otherwise, unsigned numberOfScratchRegisters, Emit emit)
{
    Machine::DeclaredAccessesSuspension suspension(m_out);
    LBasicBlock next = otherwise ? newBlock() : nullptr;
    Machine::PatchOperation* patch = m_out.patchpoint(Machine::Int64);
    patch->effects = Machine::Effects::none();
    patch->effects.terminal = !!otherwise;
    m_heaps.decoratePatchpointRead(&m_heaps.root, patch);
    m_heaps.decoratePatchpointWrite(&m_heaps.root, patch);
    patch->setRunsWithoutFrame(true);
    patch->resultConstraints = { Machine::ValueRep::SomeEarlyRegister };
    Machine::ValueRep ofOperands = Machine::ValueRep::SomeRegister;
#if CPU(X86_64)
    if (numberOfScratchRegisters == needsAccumulator) {
        patch->resultConstraints = { Machine::ValueRep::reg(X86Registers::eax) };
        patch->clobberEarly(Machine::maskOf(Reg(X86Registers::eax)));
        ofOperands = Machine::ValueRep::SomeLateRegister;
        numberOfScratchRegisters = 0;
    }
#else
    patch->clobber(RegisterSet::macroClobberedGPRs());
#endif
    for (LValue operand : operands)
        patch->append(operand, ofOperands);
    patch->numGPScratchRegisters = numberOfScratchRegisters;
    if (otherwise)
        m_out.m_block->setSuccessors(normalEdge(next), rareEdge(otherwise));
    patch->setGenerator([emit, branches = !!otherwise](CCallHelpers& jit, const Machine::PatchParameters& params) {
        std::optional<AllowMacroScratchRegisterUsage> allowScratch;
        if (!isX86_64())
            allowScratch.emplace(jit);
        CCallHelpers::JumpList failed;
        emit(jit, params, failed);
        if (!branches)
            return;
        CCallHelpers::JumpList done;
        if (!params.fallsThroughToSuccessor(0))
            done.append(jit.jump());
        params.addLatePath([done, failed, next = params.successorLabels()[0], otherwise = params.successorLabels()[1]](CCallHelpers& jit) {
            done.linkTo(*next, &jit);
            failed.linkTo(*otherwise, &jit);
        });
    });
    if (otherwise)
        m_out.appendToContinuation(next);
    return patch;
}

LValue SynchronizationEmitter::atomicLoad(CellPointer cell, ptrdiff_t offset, unsigned width)
{
    return sequence({ cell.value() }, nullptr, 0, [=](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList&) {
        SynchronizationCode::load(jit, CCallHelpers::Address(params[1].gpr(), offset), width, params[0].gpr());
    });
}

LValue SynchronizationEmitter::atomicExchange(CellPointer cell, ptrdiff_t offset, unsigned width, LValue stored)
{
    return sequence({ cell.value(), stored }, nullptr, !isX86_64(), [=](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList&) {
        CCallHelpers::Address place(params[1].gpr(), offset);
        GPRReg result = params[0].gpr();
#if CPU(X86_64)
        jit.move(params[2].gpr(), result);
        width == 8 ? jit.atomicXchg64(result, place) : jit.atomicXchg8(result, place);
#else
        SynchronizationCode::exchange(jit, place, width, params[2].gpr(), result, params.gpScratch(0));
#endif
    });
}

void SynchronizationEmitter::compareAndSwapOrElse(CellPointer cell, ptrdiff_t offset, unsigned width, LValue expected, LValue stored, LBasicBlock otherwise)
{
    sequence({ cell.value(), expected, stored }, otherwise, isX86_64() ? needsAccumulator : 0, [=](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& differs) {
        CCallHelpers::Address place(params[1].gpr(), offset);
        GPRReg expected = params[2].gpr();
        GPRReg next = params[3].gpr();
        constexpr auto fails = CCallHelpers::Failure;
#if CPU(X86_64)
        GPRReg found = params[0].gpr();
        jit.move(expected, found);
        differs.append(width == 8 ? jit.branchAtomicStrongCAS64(fails, found, next, place) : jit.branchAtomicStrongCAS8(fails, found, next, place));
#else
        differs.append(width == 8 ? Ordering::branchCompareAndSwap<64>(jit, fails, expected, next, place) : Ordering::branchCompareAndSwap<8>(jit, fails, expected, next, place));
#endif
    });
}

void SynchronizationEmitter::requireType(ValueID operand, TypeID type, LBasicBlock otherwise)
{
    if (!types().isSubset(typeIDOf(operand), type))
        branchUnless(hasType(get(operand), typeTestPlanFor(typeIDOf(operand), representationOf(operand), type)), otherwise);
}

void SynchronizationEmitter::didSynchronize()
{
    SharedElementEmitter(generator()).didSynchronizeWithOtherThreads();
}

void SynchronizationEmitter::generateBeginHold()
{
    using namespace SynchronizationCode;
    Machine::StackSlot* slot = m_proc.addStackSlot(sizeof(CompiledHold));
    slot->setIsDeadAtSuspensions(true);
    slot->setMayChangeAddress();
    sequence({ vm().value(), m_out.slotBase(slot) }, nullptr, 0, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList&) {
        GPRReg hold = params[2].gpr();
        jit.loadPtr(innermostHold(params[1].gpr()), params[0].gpr());
        jit.storePtr(params[0].gpr(), previousOf(hold));
        jit.store64(CCallHelpers::TrustedImm32(0), lockOf(hold));
        jit.storePtr(hold, innermostHold(params[1].gpr()));
    });
}

void SynchronizationEmitter::generateAcquireLock(const ValueContext& value)
{
    using namespace SynchronizationCode;
    LBasicBlock callsOperation = newBlock();
    LBasicBlock hasLock = newBlock();
    Boxed receiver = boxedOperand(value, value->objectOperand());
    Boxed isCallable = boxedOperand(value, value->valueOperand());
    requireType(value->objectOperand(), types().builtinClass(BuiltinClasses::Lock), callsOperation);
    branchUnless(Condition(m_out.equal(isCallable.value(), boxedConstant(jsBoolean(true)).value())), callsOperation);

    LValue ownVM = vm().value();
    LValue holder = sequence({ ownVM }, nullptr, 0, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList&) {
        jit.load64(lockHolder(params[1].gpr()), params[0].gpr());
    });
    compareAndSwapOrElse(unboxCell(receiver), JSThreadLock::offsetOfHolder(), sizeof(uint64_t), m_out.constInt64(0), holder, callsOperation);
    sequence({ ownVM, receiver.value() }, nullptr, 0, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList&) {
        jit.loadPtr(innermostHold(params[1].gpr()), params[0].gpr());
        jit.storePtr(params[2].gpr(), lockOf(params[0].gpr()));
    });
    m_out.jump(hasLock);

    m_out.appendTo(callsOperation);
    callVoidOperation(value, RuntimeOperation::AcquireLock, { receiver, isCallable }, { .isOnRarePath = true });
    m_out.jump(hasLock);
    m_out.appendTo(hasLock);
    didSynchronize();
}

void SynchronizationEmitter::generateEndHold()
{
    using namespace SynchronizationCode;
    LBasicBlock hasWaiters = newBlock();
    LBasicBlock isReleased = newBlock();
    LValue lock = sequence({ vm().value() }, nullptr, 1, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList&) {
        GPRReg hold = params.gpScratch(0);
        jit.loadPtr(innermostHold(params[1].gpr()), hold);
        jit.loadPtr(lockOf(hold), params[0].gpr());
        jit.loadPtr(previousOf(hold), hold);
        jit.storePtr(hold, innermostHold(params[1].gpr()));
    });
    sequence({ lock }, hasWaiters, 0, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& hasFlags) {
        CCallHelpers::Address holder(params[1].gpr(), JSThreadLock::offsetOfHolder());
        CCallHelpers::Address flags(params[1].gpr(), JSThreadLock::offsetOfFlags());
        CCallHelpers::Jump isNotHeld = jit.branchTestPtr(CCallHelpers::Zero, params[1].gpr());
#if CPU(X86_64)
        jit.store64(CCallHelpers::TrustedImm32(0), holder);
        hasFlags.append(jit.branchTest8(CCallHelpers::NonZero, flags, CCallHelpers::TrustedImm32(JSThreadLock::allFlags)));
#else
        GPRReg scratch = params[0].gpr();
        jit.move(CCallHelpers::TrustedImm32(0), scratch);
        jit.storeRel64(scratch, holder);
        jit.loadAcq64(flags, scratch);
        hasFlags.append(jit.branchTest32(CCallHelpers::NonZero, scratch, CCallHelpers::TrustedImm32(JSThreadLock::allFlags)));
#endif
        isNotHeld.link(&jit);
    });
    m_out.jump(isReleased);

    m_out.appendTo(hasWaiters);
    callWithoutSite<Condition>(RuntimeOperation::DidReleaseLock, { CellPointer(lock) }, { .isOnRarePath = true });
    m_out.jump(isReleased);
    m_out.appendTo(isReleased);
    SharedElementEmitter(generator()).didReachSynchronizationPoint();
}

struct SynchronizationEmitter::AtomicField {
    PlacedSlot slot;
    Vector<LayoutID, 4> layouts;
    bool mayBeFrozen { false };
};

// The same fields as in tryAtomicOnSlotWithoutLock(). Where the operand's type does not tell, the layouts that have the name are a guess.
auto SynchronizationEmitter::findAtomicField(const ValueContext& value, bool stores) -> std::optional<AtomicField>
{
    StringID name = singleStringLiteralOf(typeOf(value->argumentsOperands()[1]));
    std::optional<PropertyKeyID> key = name && !liesInThread(name) ? m_program.types.find(PropertyKey { .kind = PropertyKeyKind::Text, .text = name }) : std::nullopt;
    if (!key)
        return std::nullopt;

    constexpr size_t mostLayouts = 4;
    std::optional<AtomicField> found;
    auto consider = [&](LayoutID layout) {
        std::optional<FieldIndex> field = m_plan.slots().holdsCompiledObjects(layout) ? m_plan.slots().findField(m_program, layout, *key) : std::nullopt;
        if (!field || *field >= m_program.at(layout).fields.size() || m_facts.sharing().ofLayout(layout) == Sharing::Confined)
            return;
        const FieldReference reference { layout, *field };
        const PlacedSlot& slot = m_plan.slots().slot(layout, *field);
        // The operand of Atomics escapes, which leaves its fields these two.
        if (slot.representation != SlotRepresentation::JSValue && slot.representation != SlotRepresentation::OptionalBoolean)
            return;
        if (slot.storage != SlotStorage::Inline || slot.holdsAccessor || slot.deferredFunction || slot.typeOfRawValue || slot.isLeftOutByMakers)
            return;
        if (m_plan.layout(layout).holdsRawValueFromBirth(*field) || sharedAccessGoesByName(m_program, m_facts, reference, *key, stores))
            return;
        if (fieldAt(m_program, reference).form || m_facts.field(reference).formOfValue || !types().overlap(typeIDOf(value->argumentsOperands()[0]), types().forLayout(layout)))
            return;
        const auto& known = m_facts.linked().field(reference);
        if (stores && (!known.isStoredInto || !known.isWrittenAfterConstruction || m_facts.sharing().ofField(reference) != Sharing::Shared))
            return;
        if (!found)
            found = AtomicField { slot, { } };
        if (found->layouts.size() < mostLayouts && found->slot.hasLocationOf(slot) && found->slot.type == slot.type && found->slot.provenType == slot.provenType) {
            found->layouts.append(layout);
            found->mayBeFrozen |= m_facts.linked().layout(layout).possibleChanges.contains(LayoutChange::IsFrozen);
        }
    };
    if (const Type object = typeOf(value->argumentsOperands()[0]); object.hasOnlyLayouts())
        std::ranges::for_each(membersOf(types(), object), consider);
    else
        m_facts.layoutsByNames().forEachHolder(*key, consider);
    return found;
}

bool SynchronizationEmitter::tryGenerateAtomic(const ValueContext& value, AtomicsOperation operation)
{
    using enum AtomicsOperation;
    std::span<const ValueID> arguments = value->argumentsOperands();
    const bool calculates = operation != Load && operation != Store && operation != Exchange && operation != CompareExchange;
    if (arguments.size() != 2 + numberOfValuesTakenBy(operation) || m_code.at(value.block()).frequency == BlockFrequency::Rare)
        return false;
    std::optional<AtomicField> field = findAtomicField(value, operation != Load);
    if (!field)
        return false;

    const PlacedSlot& slot = field->slot;
    // The byte of a Boolean is its boxed value.
    if (!slot.type && slot.representation != SlotRepresentation::JSValue)
        return false;
    const TypeID held = slot.type ? types().withoutPrimitives(slot.type, Primitive::Absent) : TypeID(TypeTable::anything);
    TypeID accepted = slot.provenType ? types().intersectionOf(held, slot.provenType) : held;
    // A guessed slot's type can name a function that this unit may not test for. Objects are then left to the call.
    const bool namesWhatIsOutOfReach = m_facts.testMentionsWhatIsOutOfReach(types(), accepted, scopedLambda<bool(FunctionID)>([&](FunctionID named) {
        return m_facts.linked().mayBeMentionedBy(generator().unit(), named);
    }));
    if (namesWhatIsOutOfReach)
        accepted = types().withoutObjects(accepted);
    if (calculates && (!types().isSubset(TypeTable::number, accepted) || !(typeOf(arguments[2]).primitives & Primitive::Number)))
        return false;
    if (!calculates && operation != Load && !types().overlap(typeIDOf(arguments.back()), accepted))
        return false;

    LBasicBlock callsFunction = newBlock();
    requireType(arguments[0], types().forLayouts(field->layouts.span()), callsFunction);
    CellPointer object = unboxCell(boxedOperand(value, arguments[0]));
    if (operation != Load && field->mayBeFrozen)
        branchUnless(hasNoBits(emitter<ShapeTestEmitter>().orderWordOf(object), orderWordIsFrozen), callsFunction);

    if ((operation == Store || operation == Exchange) && std::ranges::any_of(field->layouts, [&](LayoutID layout) { return mayLeaveSlotUnderLock(m_program, m_plan.layout(layout), slot); }))
        branchUnless(SharedElementEmitter(generator()).emptyingSlotStopsThreads(object), callsFunction);

    // What can call the runtime comes before the slot is read.
    LValue stored = nullptr;
    std::optional<Boxed> operand;
    if (operation != Load)
        operand = boxedOperand(value, arguments[2]);
    if (!calculates && operation != Load) {
        requireType(arguments.back(), accepted, callsFunction);
        const Type type = types().at(types().intersectionOf(typeIDOf(arguments.back()), accepted));
        stored = emitter<ConversionEmitter>().inFormOfType(boxedOperand(value, arguments.back()), type).value;
    } else if (calculates)
        branchUnless(isInt32(*operand), callsFunction);

    LBasicBlock attempt = newBlock();
    Join<Boxed> previous(m_out);
    LBasicBlock hasLostRace = calculates || operation == CompareExchange ? newBlock() : nullptr;
    m_out.jump(attempt);
    m_out.appendTo(attempt);
    // An operation that only loads must not pass this thread's earlier stores either.
    auto loadBehindFence = [&] {
        sequence({ }, nullptr, 0, [](CCallHelpers& jit, const Machine::PatchParameters&, CCallHelpers::JumpList&) { jit.memoryFence(); });
        return atomicLoad(object, slot.offset, slot.width());
    };
    LValue bits = operation == Load ? loadBehindFence() : atomicLoad(object, slot.offset, slot.width());
    static_assert(!bitsBeforeCreation(SlotRepresentation::JSValue) && !bitsBeforeCreation(SlotRepresentation::OptionalBoolean));
    if (!calculates)
        branchUnless(isNotEmpty(Boxed(bits)), callsFunction);

    if (calculates) {
        branchUnless(isInt32(Boxed(bits)), callsFunction);
        if (operation == Add || operation == Sub) {
            // The sum of the boxed words is right if the sign has not changed, and is ready a cycle sooner.
            LValue change = m_out.signExt32To64(unboxInt32(*operand).value());
            stored = operation == Add ? m_out.add(bits, change) : m_out.sub(bits, change);
            branchUnless(Condition(m_out.isZero64(m_out.lShr(m_out.bitXor(stored, bits), m_out.constInt32(31)))), callsFunction);
        } else if (operation == Xor)
            stored = m_out.bitXor(bits, zeroExtended(unboxInt32(*operand)).value());
        else
            stored = operation == And ? m_out.bitAnd(bits, operand->value()) : m_out.bitOr(bits, operand->value());
    } else if (operation == CompareExchange) {
        // Other words can be the same value too: numbers that are not both int32s, strings and BigInts.
        LBasicBlock differs = newBlock();
        LBasicBlock isExpected = newBlock();
        branch(Condition(m_out.equal(bits, operand->value())), { normalEdge(isExpected), unlikelyEdge(differs) });
        m_out.appendTo(differs);
        Boxed current(loadBehindFence());
        branchUnless(isNotEmpty(current), callsFunction);
        branchUnless(Condition(m_out.notEqual(current.value(), operand->value())), hasLostRace);
        LBasicBlock asksForType = newBlock();
        LBasicBlock fails = newBlock();
        branch(logicalAnd(isInt32(current), isInt32(*operand)), { normalEdge(fails), normalEdge(asksForType) });
        m_out.appendTo(asksForType);
        requireType(arguments[2], types().withoutPrimitives(TypeTable::anything, Primitive::Number | Primitive::String | Primitive::BigInt), callsFunction);
        m_out.jump(fails);
        m_out.appendTo(fails);
        previous.add(current);
        m_out.appendTo(isExpected);
    }

    if (hasLostRace)
        compareAndSwapOrElse(object, slot.offset, slot.width(), bits, stored, hasLostRace);
    else if (stored)
        bits = atomicExchange(object, slot.offset, slot.width(), stored);
    if (stored && !calculates && typeOf(arguments.back()).hasCells())
        emitter<BarrierEmitter>().barrier(value, object);
    previous.add(Boxed(bits));

    if (hasLostRace) {
        m_out.appendTo(hasLostRace);
        callWithoutSite<Condition>(RuntimeOperation::BackOff, { }, { .isOnRarePath = true });
        m_out.jump(attempt);
    }

    const Boxed found = previous.finish();
    didSynchronize();
    Join<Boxed> join(m_out);
    join.add(operation == Store ? *operand : found);

    m_out.appendTo(callsFunction);
    Vector<Boxed, 4> boxedArguments;
    for (ValueID argument : arguments)
        boxedArguments.append(boxedOperand(value, argument));
    auto callNative = [&] { return emitter<BuiltinCallEmitter>().callBuiltinFunction(value, value->overload(), std::nullopt, boxedArguments.span()); };
    std::optional<Boxed> answer = SharedElementEmitter(generator()).tryCallAtomics(value, m_builtins.canonicalID(m_builtins.at(value->overload()).builtin), boxedArguments.span(), callNative);
    join.add(answer ? *answer : callNative());
    defineAs(value, join.finish(), typeOf(value.id()));
    return true;
}

auto SynchronizationEmitter::findThreadLocal(CellPointer local, LBasicBlock isNotFound) -> PlaceOfThreadLocal
{
    LValue recent = loadImmutablePointer(AOT_INSTANCE_OFFSET(thread.recentThreadLocals)).value();
    LValue offset = m_out.bitAnd(m_out.lShr(local.value(), m_out.constInt32(RecentThreadLocals::shiftOfAddress)), m_out.constInt64(RecentThreadLocals::maskOfOffset));
    LValue entry = m_out.add(recent, offset);
    auto load = [&](ptrdiff_t offsetInEntry) { return m_out.loadPtr(m_out.address(m_heaps.recentThreadLocals, entry, RecentThreadLocals::offsetOfEntries() + offsetInEntry)); };
    branchUnless(Condition(m_out.equal(load(OBJECT_OFFSETOF(RecentThreadLocals::Entry, key)), local.value())), isNotFound);
    return { recent, m_out.address(m_heaps.recentThreadLocals, load(OBJECT_OFFSETOF(RecentThreadLocals::Entry, value)), 0) };
}

Boxed SynchronizationEmitter::getThreadLocal(const ValueContext& value, CellPointer local)
{
    build().statistics().count(StatisticID::ThreadLocalsReadInLine);
    LBasicBlock isNotFound = newBlock();
    Join<Boxed> join(m_out);
    join.add(Boxed(m_out.load64(findThreadLocal(local, isNotFound).value)));
    m_out.appendTo(isNotFound);
    join.add(callOperation<Boxed>(value, RuntimeOperation::GetThreadLocal, { local }, { .isOnRarePath = true }));
    return join.finish();
}

void SynchronizationEmitter::setThreadLocal(const ValueContext& value, CellPointer local, ValueID operand)
{
    build().statistics().count(StatisticID::ThreadLocalsWrittenInLine);
    LBasicBlock isNotFound = newBlock();
    LBasicBlock isDone = newBlock();
    Boxed stored = boxedOperand(value, operand);
    PlaceOfThreadLocal place = findThreadLocal(local, isNotFound);
    if (typeOf(operand).hasCells()) {
        emitter<BarrierEmitter>().storeRelease(stored.value(), place.value);
        LValue map = m_out.loadPtr(m_out.address(m_heaps.recentThreadLocals, place.recent, RecentThreadLocals::offsetOfMap()));
        emitter<BarrierEmitter>().barrier(value, CellPointer(m_out.select(m_out.isNull(map), local.value(), map)));
    } else
        m_out.store64(stored.value(), place.value);
    m_out.jump(isDone);
    m_out.appendTo(isNotFound);
    callOperation<Integer>(value, RuntimeOperation::SetThreadLocal, { local, stored }, { .isOnRarePath = true });
    m_out.jump(isDone);
    m_out.appendTo(isDone);
}

bool SynchronizationEmitter::tryGenerateCall(const ValueContext& value)
{
    const BuiltinOverload& overload = m_builtins.at(value->overload());
    const ValueID receiver = value->receiverOperand();
    std::span<const ValueID> arguments = value->argumentsOperands();
    auto isInstanceOf = [&](ValueID operand, BuiltinClassID builtinClass) { return operand && types().isSubset(typeIDOf(operand), types().builtinClass(builtinClass)); };
    auto cellOf = [&](ValueID operand) { return unboxCell(boxedOperand(value, operand)); };
    auto finishWith = [&](Boxed result) {
        defineAs(value, result, typeOf(value.id()));
        return true;
    };

    const BuiltinID builtin = m_builtins.canonicalID(overload.builtin);
    if (builtin == Builtins::ThreadLocalPrototypeValue && isInstanceOf(receiver, BuiltinClasses::ThreadLocal)) {
        if (overload.mode == BuiltinCallMode::Set) {
            setThreadLocal(value, cellOf(receiver), arguments[0]);
            return finishWith(undefined());
        }
        return finishWith(getThreadLocal(value, cellOf(receiver)));
    }
    if (overload.mode != BuiltinCallMode::Call)
        return false;

    if (builtin == Builtins::PrivateGlobalsAsyncContextOfThisThread)
        return finishWith(boxCell(CellPointer(loadImmutablePointer(AOT_INSTANCE_OFFSET(thread.asyncContextData)).value())));
    const bool waits = builtin == Builtins::ConditionPrototypeWait;
    if ((waits || builtin == Builtins::ConditionPrototypeNotify || builtin == Builtins::ConditionPrototypeNotifyAll) && receiver && arguments.size() == waits) {
        const bool isProven = isInstanceOf(receiver, BuiltinClasses::Condition) && (!waits || isInstanceOf(arguments[0], BuiltinClasses::Lock));
        LBasicBlock callsFunction = isProven ? nullptr : newBlock();
        Join<Boxed> join(m_out);
        requireType(receiver, types().builtinClass(BuiltinClasses::Condition), callsFunction);
        CellPointer condition = cellOf(receiver);
        if (waits) {
            requireType(arguments[0], types().builtinClass(BuiltinClasses::Lock), callsFunction);
            callVoidOperation(value, RuntimeOperation::WaitOnCondition, { condition, cellOf(arguments[0]) }, { .calledBuiltin = builtin });
            join.add(undefined());
        } else {
            LBasicBlock hasWaiters = newBlock();
            branchUnless(Condition(m_out.isZero64(atomicLoad(condition, JSThreadCondition::offsetOfFirstWaiter(), sizeof(void*)))), hasWaiters);
            SharedElementEmitter(generator()).didReachSynchronizationPoint();
            join.add(boxedConstant(jsNumber(0)));
            m_out.appendTo(hasWaiters);
            join.add(boxInt32(low32(callWithoutSite<Integer>(RuntimeOperation::NotifyCondition, { condition, word32(builtin == Builtins::ConditionPrototypeNotify ? 1 : INT32_MAX) }, { .isOnRarePath = true }))));
        }
        if (callsFunction) {
            m_out.appendTo(callsFunction);
            Vector<Boxed, 1> boxedArguments;
            if (waits)
                boxedArguments.append(boxedOperand(value, arguments[0]));
            join.add(emitter<BuiltinCallEmitter>().callBuiltinFunction(value, value->overload(), boxedOperand(value, receiver), boxedArguments.span()));
        }
        return finishWith(join.finish());
    }

    using enum AtomicsOperation;
    const std::array<std::pair<BuiltinID, AtomicsOperation>, 9> atomics { {
        { Builtins::AtomicsLoad, Load }, { Builtins::AtomicsStore, Store }, { Builtins::AtomicsExchange, Exchange }, { Builtins::AtomicsCompareExchange, CompareExchange },
        { Builtins::AtomicsAdd, Add }, { Builtins::AtomicsSub, Sub }, { Builtins::AtomicsAnd, And }, { Builtins::AtomicsOr, Or }, { Builtins::AtomicsXor, Xor },
    } };
    auto found = std::ranges::find(atomics, builtin, &std::pair<BuiltinID, AtomicsOperation>::first);
    return found != atomics.end() && tryGenerateAtomic(value, found->second);
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
