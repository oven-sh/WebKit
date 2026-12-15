/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTSharedElementEmitter.h"

#if ENABLE(AOT)

#include "AOTArrayBuiltinEmitter.h"
#include "AOTBarrierEmitter.h"
#include "AOTBuiltinCallEmitter.h"
#include "AOTBurstEmitter.h"
#include "AOTClosuresLent.h"
#include "AOTCompactTable.h"
#include "AOTConstantEmitter.h"
#include "AOTConversionEmitter.h"
#include "AOTElementAccessEmitter.h"
#include "AOTElementEmitterAllocation.h"
#include "AOTInlineCall.h"
#include "AOTRuntimeCallEmitter.h"
#include "AOTShapeTestEmitter.h"
#include "AOTSharedFields.h"
#include "AOTStringEmitter.h"
#include "AOTStubCatalog.h"
#include "AOTStubDescriptor.h"
#include "AOTStubsArrays.h"
#include "AOTStubsCollections.h"
#include "AOTStubsOwnership.h"
#include "AOTStubsRegExp.h"
#include "AOTStubsSharedArrays.h"
#include "AOTStubsSharedProperties.h"
#include "AOTSweep.h"
#include "AllowMacroScratchRegisterUsage.h"
#include "JSMap.h"
#include "RegExpObject.h"
#include "VMGroup.h"
#include <wtf/text/MakeString.h>

namespace JSC { namespace AOT { namespace Typed {

static SharedBase sharedBaseOf(const ValueContext& access)
{
    return access->level() == KnowledgeLevel::Proven ? SharedBase::Array : SharedBase::AnyValue;
}

Boxed SharedElementEmitter::positionOf(const ValueContext& value)
{
    ValueID position = value->positionOperand();
    if (representationOf(position) == Representation::Double)
        return emitter<ElementAccessEmitter>().boxedPosition(position);
    return boxedOperand(value, position);
}

Boxed SharedElementEmitter::storedValue(const OperationContext& context, ValueID stored)
{
    if (representationOf(stored) == Representation::JSValue)
        return emitter<ConversionEmitter>().inFormOfType(get(stored), typeOf(stored)).as<Boxed>();
    return boxedOperand(context, stored);
}

Boxed SharedElementEmitter::findElement(const ValueContext& value, ValueID base)
{
    Boxed object = boxedOperand(value, base);
    if (typeOf(base).primitives & Primitive::Absent)
        object = select(isNotEmpty(object), object, undefined());
    return Boxed(callStub(value, findSharedElement(), { object.value(), positionOf(value).value() }).first);
}

Boxed SharedElementEmitter::resultInBuffer(Pointer buffer, unsigned index)
{
    return Boxed(m_out.load64(m_out.address(m_heaps.argumentBuffer, buffer.value(), index * sizeof(EncodedJSValue))));
}

void SharedElementEmitter::defineAnswer(const ValueContext& value, Condition answer)
{
    if (value.isBranchCondition() || value.representation() == Representation::Boolean)
        defineTest(value, answer);
    else
        define(value, boxBoolean(answer));
}

void SharedElementEmitter::defineElement(const ValueContext& value, Boxed element)
{
    define(value, emitter<ConversionEmitter>().unbox(element, typeOf(value.id()), value.representation()));
}

bool SharedElementEmitter::readsInLine(const OperationContext& context)
{
    // The generic copy of a loop counts as rare, and has these in line without threads too.
    if (m_code.opcodesOfValues().contains(Opcode::LoopHint) && !m_facts.isTakenToRunOnce(m_unit.function) && context.valueID() && OpcodeSet { Opcode::GetArrayElement, Opcode::GetArrayLength }.contains(operationAt(context.valueID()).opcode))
        return true;
    return (generator().paysForCodeInLine(context.block()) || !m_facts.isTakenToRunOnce(m_unit.function)) && m_code.at(context.block()).frequency != BlockFrequency::Rare;
}

// One patch, so that the back end can neither merge nor reorder its loads.
template<typename Emit>
LValue SharedElementEmitter::loadWithoutLock(std::initializer_list<LValue> operands, LBasicBlock otherwise, bool isRare, Emit emit)
{
    Machine::DeclaredAccessesSuspension suspension(m_out);
    LBasicBlock isLoaded = newBlock();
    Machine::PatchOperation* load = m_out.patchpoint(Machine::Int64);
    load->effects = Machine::Effects::none();
    load->effects.terminal = true;
    m_heaps.decoratePatchpointRead(&m_heaps.root, load);
    load->setRunsWithoutFrame(true);
    for (LValue operand : operands)
        load->appendSomeRegister(operand);
    load->numGPScratchRegisters = 1;
    load->resultConstraints = { Machine::ValueRep::SomeEarlyRegister };
    load->clobber(RegisterSet::macroClobberedGPRs());
    m_out.m_block->setSuccessors(normalEdge(isLoaded), isRare ? rareEdge(otherwise) : normalEdge(otherwise));
    load->setGenerator([emit](CCallHelpers& jit, const Machine::PatchParameters& params) {
        AllowMacroScratchRegisterUsage allowScratch(jit);
        CCallHelpers::JumpList failed;
        emit(jit, params, failed);
        CCallHelpers::JumpList done;
        if (!params.fallsThroughToSuccessor(0))
            done.append(jit.jump());
        params.addLatePath([done, failed, isLoaded = params.successorLabels()[0], otherwise = params.successorLabels()[1]](CCallHelpers& jit) {
            done.linkTo(*isLoaded, &jit);
            failed.linkTo(*otherwise, &jit);
        });
    });
    m_out.appendToContinuation(isLoaded);
    return load;
}

static constinit thread_local bool s_isGeneratingSection;

bool SharedElementEmitter::hasFormOfOwner(const OperationContext& context)
{
    return m_code.at(context.block()).frequency != BlockFrequency::Rare;
}

// The function finds the array behind the result, and ends the section unless it fails.
template<typename Emit>
LValue SharedElementEmitter::inSectionOfOwner(Ownership::Owned kind, std::span<const LValue> operands, LBasicBlock otherwise, Emit emit)
{
    Machine::DeclaredAccessesSuspension suspension(m_out);
    LBasicBlock passed = newBlock();
    Machine::PatchOperation* section = m_out.patchpoint(Machine::Int64);
    section->effects = Machine::Effects::forCall();
    section->effects.exitsSideways = false;
    section->effects.mayCollect = false;
    section->effects.terminal = true;
    // The section of asOwner() goes on behind this, where a frame that is set up late would poll.
    const bool endsHere = kind != Ownership::Owned::Cell && kind != Ownership::Owned::ReadableCell;
    section->setRunsWithoutFrame(endsHere);
    for (LValue operand : operands)
        section->appendSomeRegister(operand);
    section->clobber(RegisterSet::macroClobberedGPRs());
    section->numGPScratchRegisters = endsHere;
    section->resultConstraints = { Machine::ValueRep::SomeEarlyRegister };
    m_out.m_block->setSuccessors(normalEdge(passed), unlikelyEdge(otherwise));
    section->setGenerator([kind, emit](CCallHelpers& jit, const Machine::PatchParameters& params) {
        AllowMacroScratchRegisterUsage allowScratch(jit);
        Ownership::emitBeginSection(jit, params[1].gpr());
        CCallHelpers::JumpList failed = Ownership::branchUnlessOwned(jit, kind, params[1].gpr(), params[0].gpr());
        emit(jit, params, failed);
        CCallHelpers::JumpList done;
        if (!params.fallsThroughToSuccessor(0))
            done.append(jit.jump());
        params.addLatePath([done, failed, passed = params.successorLabels()[0], otherwise = params.successorLabels()[1]](CCallHelpers& jit) {
            done.linkTo(*passed, &jit);
            failed.linkTo(*otherwise, &jit);
        });
    });
    m_out.appendToContinuation(passed);
    m_out.forgetLoadsFrom(m_heaps.root);
    return section;
}

void SharedElementEmitter::endSection()
{
    Machine::DeclaredAccessesSuspension suspension(m_out);
    Machine::PatchOperation* end = m_out.patchpoint(Machine::Void);
    end->effects = Machine::Effects::forCall();
    end->effects.exitsSideways = false;
    end->effects.mayCollect = false;
    end->setRunsWithoutFrame(true);
    end->setGenerator([](CCallHelpers& jit, const Machine::PatchParameters&) { Ownership::emitEndSection(jit); });
    m_out.forgetLoadsFrom(m_heaps.root);
}

void SharedElementEmitter::asOwner(CellPointer cell, Ownership::Owned kind, LBasicBlock done, NOESCAPE const ScopedLambda<void(LBasicBlock)>& generate, std::optional<CellPointer> alsoOwned)
{
    LBasicBlock givesUp = newBlock();
    Vector<LValue, 2> cells { cell.value() };
    if (alsoOwned)
        cells.append(alsoOwned->value());
    inSectionOfOwner(kind, cells.span(), givesUp, [hasSecond = !!alsoOwned](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        if (!hasSecond)
            return;
        Ownership::emitBeginSection(jit, params[1].gpr(), params[2].gpr(), params[0].gpr());
        failed.append(Ownership::branchUnlessOwned(jit, Ownership::Owned::Cell, params[2].gpr(), params[0].gpr()));
    });
    {
        SetForScope isInSection(s_isGeneratingSection, true);
        generate(givesUp);
    }
    endSection();
    m_out.jump(done);
    m_out.appendTo(givesUp);
    endSection();
}

void SharedElementEmitter::leaveUnlessKeysAreSettled(CellPointer object, Word32 structureID, Word32 orderWord, LBasicBlock otherwise, KeyChanges changes)
{
    loadWithoutLock({ object.value(), structureID.value(), orderWord.value() }, otherwise, true, [changes](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        const GPRReg header = params[0].gpr();
        const GPRReg cell = params[1].gpr();
        CellLockAssembler::acquireFence(jit);
        jit.load32(CellLockAssembler::addressOfLock(cell), header);
        failed.append(jit.branchTest32(CCallHelpers::NonZero, header, CellLockAssembler::heldBit));
        // Another owner adds a key in a section, which does not show in the header.
        if (changes == KeyChanges::Any) {
            jit.rshift32(CCallHelpers::TrustedImm32(Ownership::tagShift), header);
            CCallHelpers::JumpList hasNoOtherOwner { jit.branch32(CCallHelpers::LessThan, header, CCallHelpers::TrustedImm32(Ownership::BeingTaken)) };
            hasNoOtherOwner.append(jit.branch32(CCallHelpers::Equal, header, AOT_OWNERSHIP_WORD(tag)));
            jit.lshift32(CCallHelpers::TrustedImm32(OwnershipWords::shiftOfQuietOwners), header);
            jit.addPtr(AOT_OWNERSHIP_WORD(quietOwners), header);
            failed.append(jit.branchTest8(CCallHelpers::Zero, CCallHelpers::Address(header)));
            hasNoOtherOwner.link(&jit);
        }
        CellLockAssembler::acquireFence(jit);
        failed.append(jit.branch32(CCallHelpers::NotEqual, params[2].gpr(), CCallHelpers::Address(cell, JSCell::structureIDOffset())));
        failed.append(jit.branch32(CCallHelpers::NotEqual, params[3].gpr(), CCallHelpers::Address(cell, offsetOfOrderWord)));
    });
}

void SharedElementEmitter::askForTagOf(const OperationContext& context, CellPointer cell, bool writes)
{
    LBasicBlock asks = newBlock();
    LBasicBlock done = newBlock();
    loadWithoutLock({ cell.value() }, asks, true, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        jit.load8(CCallHelpers::Address(params[1].gpr(), JSCell::cellStateOffset()), params[0].gpr());
        failed.append(jit.branch32(CCallHelpers::NotEqual, params[0].gpr(), AOT_OWNERSHIP_WORD(tag)));
    });
    m_out.jump(done);
    m_out.appendTo(asks);
    callStub(context, askForTag(writes), { cell.value() }, { .isOnRarePath = true });
    m_out.jump(done);
    m_out.appendTo(done);
}

auto SharedElementEmitter::vectorsThatTake(const OperationContext& context, std::span<const ValueID> stored) -> VectorsToTry
{
    auto all = [&](auto predicate) { return std::ranges::all_of(stored, [&](ValueID id) { return predicate(typeOf(id)); }); };
    VectorsToTry vectors { all([](const Type& type) { return !!(type.primitives & Primitive::Integer); }) ? Ownership::Owned::Int32OrContiguous : Ownership::Owned::Contiguous };
    vectors.storesInt32s = std::ranges::all_of(stored, [&](ValueID id) { return representationOf(id) == Representation::Int32; });
    if (vectors.first == Ownership::Owned::Int32OrContiguous && stored.size() == 1 && representationOf(stored[0]) != Representation::Double)
        vectors.thenDoubles = typeOf(stored[0]).isNumber() || generator().paysForCodeInLine(context.block());
    return vectors;
}

Integer SharedElementEmitter::appendOrElse(CellPointer array, VectorsToTry vectors, std::span<const Boxed> boxed, LBasicBlock otherwise)
{
    Vector<LValue, 5> operands { array.value() };
    for (Boxed value : boxed)
        operands.append(value.value());
    return Integer(inSectionOfOwner(vectors.first, operands.span(), otherwise, [vectors, count = boxed.size()](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        const GPRReg length = params[0].gpr();
        const GPRReg array = params[1].gpr();
        const GPRReg butterfly = params.gpScratch(0);
        const Vector<GPRReg, 4> values(count, [&](size_t index) { return params[2 + index].gpr(); });
        CCallHelpers::JumpList isOther = vectors.thenDoubles ? std::exchange(failed, { }) : CCallHelpers::JumpList();
        CCallHelpers::Label isStored = Ownership::emitAppend(jit, vectors, array, values.span(), butterfly, length, failed);
        if (isOther.empty())
            return;

        params.addLatePath([=, value = values[0], otherwise = params.successorLabels()[1]](CCallHelpers& jit) {
            AllowMacroScratchRegisterUsage allowScratch(jit);
            CCallHelpers::JumpList failed;
            isOther.link(&jit);
            Ownership::emitAppendToDoubles(jit, vectors, array, value, butterfly, length, isStored, failed);
            failed.linkTo(*otherwise, &jit);
        });
    }));
}

void SharedElementEmitter::storeElementOrElse(const ValueContext& value, ValueID base, ValueID position, VectorsToTry vectors, LValue word, LBasicBlock otherwise)
{
    auto [cell, index] = cellAndIndexOrElse(value, base, position, otherwise);
    inSectionOfOwner(vectors.first, std::array { cell.value(), index.value(), word }, otherwise, [vectors, isInLoop = generator().usesLoopForms(value.block())](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        const GPRReg scratch = params[0].gpr();
        const GPRReg array = params[1].gpr();
        const GPRReg index = params[2].gpr();
        const GPRReg word = params[3].gpr();
        const GPRReg butterfly = params.gpScratch(0);
        const CCallHelpers::Address length(butterfly, Butterfly::offsetOfPublicLength());
        const CCallHelpers::BaseIndex place(butterfly, index, CCallHelpers::TimesEight);
        auto branchUnlessHasRoom = [=](CCallHelpers& jit) {
            jit.loadPtr(CCallHelpers::Address(array, JSObject::butterflyOffset()), butterfly);
            return jit.branch32(CCallHelpers::AboveOrEqual, index, CCallHelpers::Address(butterfly, Butterfly::offsetOfVectorLength()));
        };
        CCallHelpers::JumpList isOther = isInLoop || vectors.thenDoubles ? std::exchange(failed, { }) : CCallHelpers::JumpList();
        Ownership::requireThatVectorTakes(jit, vectors, scratch, singleElementSpan(word), failed);
        failed.append(branchUnlessHasRoom(jit));
        jit.store64(word, place);
        CCallHelpers::Jump isInside = jit.branch32(CCallHelpers::Below, index, length);
        CCallHelpers::Label isOutside = jit.label();
        jit.add32(CCallHelpers::TrustedImm32(1), index, scratch);
        Ordering::storeRelease32(jit, scratch, length);
        isInside.link(&jit);
        CCallHelpers::Label isDone = jit.label();
        Ownership::emitEndSection(jit);
        if (isOther.empty())
            return;

        params.addLatePath([=, otherwise = params.successorLabels()[1]](CCallHelpers& jit) {
            AllowMacroScratchRegisterUsage allowScratch(jit);
            CCallHelpers::JumpList failed;
            isOther.link(&jit);
            if (vectors.thenDoubles) {
                CCallHelpers::Jump isNotOwned = Ownership::branchUnlessVectorHoldsDoubles(jit, scratch);
                Ownership::unboxForVectorOfDoubles(jit, vectors, word, scratch, failed);
                failed.append(branchUnlessHasRoom(jit));
                jit.storeDouble(CCallHelpers::fpTempRegister, place);
                jit.branch32(CCallHelpers::Below, index, length).linkTo(isDone, &jit);
                jit.jump().linkTo(isOutside, &jit);
                isNotOwned.linkTo(isInLoop ? jit.label() : *otherwise, &jit);
            }
            if (isInLoop) {
                failed.append(Ownership::loadButterflyIfWrittenByAll(jit, vectors.first, array, scratch, butterfly));
                Ownership::requireThatVectorTakes(jit, vectors, scratch, singleElementSpan(word), failed);
                failed.append(jit.branch32(CCallHelpers::AboveOrEqual, index, length));
                jit.store64(word, place);
                jit.jump().linkTo(isDone, &jit);
            }
            failed.linkTo(*otherwise, &jit);
        });
    });
}

static bool mayBeIndexOfOwnedVector(Representation representation, const Type& type)
{
    if (representation == Representation::JSValue || representation == Representation::Double)
        return !!(type.primitives & Primitive::Integer);
    return representation == Representation::Int32 || representation == Representation::Int64;
}

// The function ends its block. What follows is for a number that it has not stored, and for any other value.
void SharedElementEmitter::tryWithRawDouble(ValueID stored, NOESCAPE const ScopedLambda<void(LValue, LBasicBlock)>& store)
{
    if (representationOf(stored) != Representation::Double)
        return;
    LBasicBlock needsBox = newBlock();
    Number number = get(stored).as<Number>();
    branchUnless(equal(number, number), needsBox);
    store(m_out.bitCast(number.value(), Machine::Int64), needsBox);
    m_out.appendTo(needsBox);
    endSection();
}

void SharedElementEmitter::storeElement(const ValueContext& value, ValueID base, ValueID position, ValueID stored, NOESCAPE const ScopedLambda<void(Boxed)>& otherwise)
{
    if (!hasFormOfOwner(value) || !mayBeIndexOfOwnedVector(representationOf(position), typeOf(position)) || !typeOf(base).hasObjects())
        return otherwise(storedValue(value, stored));
    LBasicBlock asksStub = newBlock();
    LBasicBlock done = newBlock();
    tryWithRawDouble(stored, [&](LValue word, LBasicBlock needsBox) {
        storeElementOrElse(value, base, position, { Ownership::Owned::Doubles }, word, needsBox);
        m_out.jump(done);
    });
    Boxed boxed = storedValue(value, stored);
    storeElementOrElse(value, base, position, vectorsThatTake(value, singleElementSpan(stored)), boxed.value(), asksStub);
    m_out.jump(done);
    m_out.appendTo(asksStub);
    endSection();
    otherwise(boxed);
    m_out.jump(done);
    m_out.appendTo(done);
}

Condition SharedElementEmitter::tryStoreElement(const ValueContext& value, CellPointer array)
{
    Join<Condition> join(m_out);
    const ValueID position = value->positionOperand();
    const bool isInLine = hasFormOfOwner(value) && mayBeIndexOfOwnedVector(representationOf(position), typeOf(position));
    if (isInLine) {
        tryWithRawDouble(value->valueOperand(), [&](LValue word, LBasicBlock needsBox) {
            storeElementOrElse(value, value->arrayOperand(), position, { Ownership::Owned::Doubles }, word, needsBox);
            join.add(boolean(true));
        });
    }
    Boxed stored = storedValue(value, value->valueOperand());
    if (isInLine) {
        LBasicBlock asksStub = newBlock();
        storeElementOrElse(value, value->arrayOperand(), position, vectorsThatTake(value, std::array { value->valueOperand() }), stored.value(), asksStub);
        join.add(boolean(true));
        m_out.appendTo(asksStub);
        endSection();
    }
    join.add(Condition(m_out.notZero64(callStub(value, tryPutSharedElement(), { array.value(), positionOf(value).value(), stored.value() }).first)));
    return join.finish();
}

// The empty value where it is left to the function.
Boxed SharedElementEmitter::pop(const OperationContext& context, CellPointer array)
{
    auto askStub = [&] { return Boxed(callStub(context, popFromSharedArray(), { array.value() }).first); };
    if (!hasFormOfOwner(context))
        return askStub();
    LBasicBlock asksStub = newBlock();
    Join<Boxed> join(m_out);
    join.add(Boxed(inSectionOfOwner(Ownership::Owned::Int32OrContiguous, std::array { array.value() }, asksStub, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        Ownership::emitPop(jit, params[1].gpr(), params.gpScratch(0), jit.scratchRegister(), params[0].gpr(), failed);
    })));
    m_out.appendTo(asksStub);
    endSection();
    join.add(askStub());
    return join.finish();
}

Integer SharedElementEmitter::lengthOf(const OperationContext& context, CellPointer array)
{
    if (!readsInLine(context))
        return Integer(callStub(context, getSharedArrayLength(), { array.value() }).first);
    LBasicBlock asksStub = newBlock();
    Join<Integer> join(m_out);
    join.add(Integer(loadWithoutLock({ array.value() }, asksStub, true, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        emitLoadSharedLength(jit, params[1].gpr(), params.gpScratch(0), params[0].gpr(), failed);
    })));
    m_out.appendTo(asksStub);
    join.add(Integer(callStub(context, getSharedArrayLength(), { array.value() }, { .isOnRarePath = true }).first));
    return join.finish();
}

// The `list[i]` that `i < list.length` leads to, with no other access of memory and no poll in between.
ValueID SharedElementEmitter::readRightBehindLength(const ValueContext& length)
{
    auto matters = [&](ValueID id) { return !operationAt(id).traits().isPure(); };
    auto behindNames = [&](ValueID id) { return m_code.valueBehindNames<valuePreservingOpcodes>(id); };
    auto backwards = m_code.valuesOf(length.block()) | std::views::reverse;
    const Terminator& end = m_code.at(length.block()).terminator;
    if (auto last = std::ranges::find_if(backwards, matters); last == backwards.end() || *last != length.id() || end.kind != TerminatorKind::Branch)
        return { };
    const Operation& test = operationAt(end.conditionOperand());
    if (test.opcode != Opcode::Less || test.form() != OperatorForm::Integers || behindNames(test.rightOperand()) != length.id())
        return { };

    const Block& inside = m_code.at(m_code.at(end.taken()).to);
    std::span<const ValueID> values = m_code.valuesOf(inside);
    auto first = std::ranges::find_if(values, matters);
    if (inside.isEntry || inside.isHandlerBlock() || m_code.at(inside.firstEdgeIn()).nextInto() || first == values.end())
        return { };
    const Operation& read = operationAt(*first);
    if (read.opcode != Opcode::GetArrayElement || !read.isShared() || underlyingCellOf(m_code, read.arrayOperand()) != underlyingCellOf(m_code, length->arrayOperand()))
        return { };
    const Type position = typeOf(read.positionOperand());
    return behindNames(read.positionOperand()) == behindNames(test.leftOperand()) && position.isInteger() && position.integers.minimum >= 0 ? *first : ValueID();
}

void SharedElementEmitter::generateLength(const ValueContext& value)
{
    CellPointer array = in<CellPointer>(value->arrayOperand());
    ValueID read = generator().usesLoopForms(value.block()) ? readRightBehindLength(value) : ValueID();
    if (!read)
        return define(value, lengthOf(value, array));

    LBasicBlock asksStub = newBlock();
    LBasicBlock done = newBlock();
    LValue header = loadWithoutLock({ array.value() }, asksStub, true, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        emitLoadHeaderOfSharedVector(jit, params[1].gpr(), params[0].gpr(), params.gpScratch(0), failed);
    });
    BarrierEmitter& barriers = emitter<BarrierEmitter>();
    LValue butterfly = loadWithoutLock({ barriers.dependentOn(header, array.value()) }, asksStub, true, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList&) {
        jit.loadPtr(CCallHelpers::Address(params[1].gpr(), JSObject::butterflyOffset()), params[0].gpr());
    });
    LValue length = loadWithoutLock({ array.value(), header, butterfly }, asksStub, true, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        emitLoadLengthOfSharedVector(jit, params[1].gpr(), params[2].gpr(), params[3].gpr(), params[0].gpr(), failed);
    });
    const std::array inLine { m_out.anchor(length), m_out.anchor(header), m_out.anchor(barriers.dependentOn(length, butterfly)) };
    m_out.jump(done);

    m_out.appendTo(asksStub);
    length = callStub(value, getSharedArrayLength(), { array.value() }, { .isOnRarePath = true }).first;
    const std::array byStub { m_out.anchor(length), m_out.anchor(m_out.constInt64(UndecidedShape)), m_out.anchor(m_out.constInt64(0)) };
    m_out.jump(done);

    m_out.appendTo(done);
    auto joined = [&](unsigned index) { return m_out.phi(Machine::Int64, inLine[index], byStub[index]); };
    generator().m_vectorsLoadedForLengths.append({ read, joined(1), joined(2) });
    define(value, Integer(joined(0)));
}

Boxed SharedElementEmitter::findLength(const OperationContext& context, Boxed receiver)
{
    auto askStub = [&] { return Boxed(callStub(context, findSharedLength(), { receiver.value() }).first); };
    if (!generator().paysForCodeInLine(context.block()) || !readsInLine(context))
        return askStub();
    LBasicBlock asksStub = newBlock();
    Join<Boxed> join(m_out);
    LBasicBlock isNoArray = newBlock();
    branchUnless(isCell(receiver), asksStub);
    join.add(boxInt32(low32(Integer(loadWithoutLock({ receiver.value() }, isNoArray, false, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        emitLoadLengthIfSharedArray(jit, params[1].gpr(), params.gpScratch(0), params[0].gpr(), failed);
    })))));
    m_out.appendTo(isNoArray);
    LBasicBlock isString = newBlock();
    branch(hasCellType(unboxCell(receiver), StringType), { normalEdge(isString), normalEdge(asksStub) });
    m_out.appendTo(isString);
    join.add(boxInt32(emitter<StringEmitter>().lengthOf(unboxCell(receiver))));
    m_out.appendTo(asksStub);
    join.add(askStub());
    return join.finish();
}

bool SharedElementEmitter::readsElementInLine(const ValueContext& value, ValueID base, ValueID position)
{
    return readsInLine(value) && mayBeIndexOfOwnedVector(representationOf(position), typeOf(position)) && typeOf(base).hasObjects();
}

std::pair<CellPointer, Integer> SharedElementEmitter::cellAndIndexOrElse(const ValueContext& value, ValueID base, ValueID position, LBasicBlock otherwise)
{
    Boxed object = boxedOperand(value, base);
    if (typeOf(base).primitives & Primitive::Absent)
        branchUnless(isNotEmpty(object), otherwise);
    if (typeOf(base).primitives)
        branchUnless(isCell(object), otherwise);
    Integer index;
    if (representationOf(position) == Representation::JSValue) {
        Boxed key = get(position).as<Boxed>();
        branchUnless(isInt32(key), otherwise);
        index = zeroExtended(unboxInt32(key));
    } else if (representationOf(position) == Representation::Int32)
        index = zeroExtended(get(position).as<Word32>());
    else {
        const Type type = typeOf(position);
        index = representationOf(position) == Representation::Int64 ? get(position).as<Integer>() : emitter<ElementAccessEmitter>().indexOrElse(position, type.isNumberWithoutFraction(), otherwise);
        // Only its low half is compared with the length.
        if (!type.isInteger() || !type.integers.isSubsetOf({ INT32_MIN, UINT32_MAX }))
            branchUnless(below(index, integer(INT32_MAX)), otherwise);
    }
    return { unboxCell(object), index };
}

LValue SharedElementEmitter::loadElementOrElse(SharedVector elements, std::pair<CellPointer, Integer> place, LBasicBlock otherwise, bool isRare)
{
    return loadWithoutLock({ place.first.value(), place.second.value() }, otherwise, isRare, [elements](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        // On ARM64 the assembler needs its own registers here.
        std::optional<GPRReg> spare = isX86_64() ? std::optional(jit.scratchRegister()) : std::nullopt;
        emitLoadSharedElement(jit, elements, params[1].gpr(), params[2].gpr(), params.gpScratch(0), params[0].gpr(), failed, failed, spare);
    });
}

Boxed SharedElementEmitter::findElementInLine(const ValueContext& value, ValueID base)
{
    if (!readsElementInLine(value, base, value->positionOperand()))
        return findElement(value, base);
    LBasicBlock asksStub = newBlock();
    Join<Boxed> join(m_out);
    Boxed element(loadElementOrElse(SharedVector::Boxed, cellAndIndexOrElse(value, base, value->positionOperand(), asksStub), asksStub, false));
    branchUnless(isNotEmpty(element), asksStub);
    join.add(element);
    m_out.appendTo(asksStub);
    join.add(findElement(value, base));
    return join.finish();
}

void SharedElementEmitter::defineElement(const ValueContext& value, ValueID base, ValueID position, NOESCAPE const ScopedLambda<Boxed()>& askStub)
{
    const Representation representation = value.representation();
    if (!readsElementInLine(value, base, position) || representation == Representation::Void)
        return defineElement(value, askStub());

    ConversionEmitter& conversions = emitter<ConversionEmitter>();
    const Type type = typeOf(value.id());
    LBasicBlock asksStub = newBlock();
    const auto place = cellAndIndexOrElse(value, base, position, asksStub);

    OperandJoin join(m_out, representation);
    auto load = [&](SharedVector elements, LBasicBlock otherwise) {
        auto& loaded = generator().m_vectorsLoadedForLengths;
        size_t index = elements == SharedVector::Boxed ? loaded.reverseFindIf([&](const auto& vector) { return vector.read == value.id(); }) : notFound;
        if (index == notFound)
            return loadElementOrElse(elements, place, otherwise, otherwise == asksStub);
        const auto vector = loaded[index];
        loaded.removeAt(index);
        return loadWithoutLock({ place.first.value(), place.second.value(), vector.header, vector.butterfly }, otherwise, otherwise == asksStub, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
            static_assert(DoubleShape & UndecidedShape && !((Int32Shape | ContiguousShape) & UndecidedShape));
            failed.append(jit.branchTest32(CCallHelpers::NonZero, params[3].gpr(), CCallHelpers::TrustedImm32(UndecidedShape)));
            emitLoadSharedElementBelowLength(jit, params[1].gpr(), params[2].gpr(), params[3].gpr(), params[4].gpr(), params[0].gpr(), failed);
        });
    };
    auto read = [&](SharedVector elements, LBasicBlock otherwise) {
        LValue word = load(elements, otherwise);
        if (elements == SharedVector::Boxed) {
            branchUnless(isNotEmpty(Boxed(word)), asksStub);
            join.add(conversions.unbox(Boxed(word), type, representation));
        } else {
            Number element(m_out.bitCast(word, Machine::Double));
            branchUnless(equal(element, element), asksStub);
            join.add(representation == Representation::JSValue ? Operand(conversions.boxNumber(element)) : Operand(representation, element.value()));
        }
        m_out.appendTo(otherwise);
    };
    const bool readsDoublesLast = generator().usesLoopForms(value.block()) && representation == Representation::JSValue && type.primitives & Primitive::Integer;
    if (representation == Representation::Double || representation == Representation::OptionalDouble)
        read(SharedVector::Doubles, newBlock());
    read(SharedVector::Boxed, readsDoublesLast ? newBlock() : asksStub);
    if (readsDoublesLast)
        read(SharedVector::Doubles, asksStub);
    join.add(conversions.unbox(askStub(), type, representation));
    define(value, join.finish());
}

void SharedElementEmitter::generateRead(const ValueContext& value)
{
    // The type of the result rests on each of these.
    if (value->isPresent() || value->isInBounds() || value->readsHoleAsNaN() || (value->level() == KnowledgeLevel::Proven && value->arrayStorage() != ArrayStorage::Other) || value.isBranchCondition()) {
        fail(value, InternalErrorKind::OpcodeWithoutCode);
        define(value, emitter<ConstantEmitter>().zeroOf(value.representation()));
        return;
    }
    generator().forgetBoxed(value.id());
    defineElement(value, value->arrayOperand(), value->positionOperand(), [&] {
        return Boxed(callStub(value, getSharedElement(sharedBaseOf(value)), { boxedOperand(value, value->arrayOperand()).value(), positionOf(value).value() }).first);
    });
}

void SharedElementEmitter::generateDestructuring(const ValueContext& value)
{
    Boxed iterable = in<Boxed>(value->iterableOperand());
    constexpr uint32_t mostElementsInLine = 4;
    const uint32_t count = value->count();
    LBasicBlock done = newBlock();
    Vector<Vector<ValueFromBlock, 2>, 8> taken(count);
    if (value->readsListsByIndex() && count && count <= mostElementsInLine && readsInLine(value)) {
        LBasicBlock outOfLine = newBlock();
        branchUnless(isCell(iterable), outOfLine);
        CellPointer list = unboxCell(iterable);
        branchUnless(hasCellType(list, ArrayType), outOfLine);
        branchUnless(emitter<ElementAccessEmitter>().isPristineArray(list, { PristineAspects::Storage, PristineAspects::Names }), outOfLine);
        Vector<LValue, mostElementsInLine> loaded;
        for (uint32_t i = 0; i < count; ++i) {
            loaded.append(loadElementOrElse(SharedVector::Boxed, { list, integer(i) }, outOfLine, false));
            branchUnless(isNotEmpty(Boxed(loaded.last())), outOfLine);
        }
        for (uint32_t i = 0; i < count; ++i)
            taken[i].append(m_out.anchor(loaded[i]));
        m_out.jump(done);
        m_out.appendTo(outOfLine);
    }

    Pointer buffer = emitter<RuntimeCallEmitter>().uninitializedArgumentBuffer(count);
    if (value->readsListsByIndex())
        callStub(value, destructureIterable(LockedOperand::Source), { iterable.value(), m_out.constInt32(count), buffer.value() }, { .writesArgumentBuffer = true });
    else
        callVoidOperation(value, RuntimeOperation::DestructureIterable, { iterable, word32(count), buffer });
    for (uint32_t i = 0; i < count; ++i)
        taken[i].append(m_out.anchor(resultInBuffer(buffer, i).value()));
    m_out.jump(done);

    m_out.appendTo(done);
    Vector<Operand, 8> results;
    for (const auto& arms : taken)
        results.append(Boxed(m_out.phi(Machine::Int64, arms)));
    defineResults(value, results.span());
}

Boxed SharedElementEmitter::tableOf(const ValueContext& value)
{
    CellPointer collection = in<CellPointer>(value->collectionOperand());
    LBasicBlock callsOperation = newBlock();
    Join<Boxed> join(m_out);
    join.add(Boxed(loadWithoutLock({ vm().value(), collection.value() }, callsOperation, true, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        CCallHelpers::Address lastStep(params[1].gpr(), VM::offsetOfAOTState() + OBJECT_OFFSETOF(VMState, lastSharedStep));
        failed.append(jit.branchPtr(CCallHelpers::NotEqual, params[2].gpr(), lastStep.withOffset(OBJECT_OFFSETOF(VMState::SharedStep, collection))));
        jit.loadPtr(lastStep.withOffset(OBJECT_OFFSETOF(VMState::SharedStep, table)), params[0].gpr());
        failed.append(jit.branchTestPtr(CCallHelpers::Zero, params[0].gpr()));
    })));
    m_out.appendTo(callsOperation);
    join.add(callOperation<Boxed>(value, RuntimeOperation::TableOfSharedCollection, { collection }));
    return join.finish();
}

// What CompactTable::reserveForAdditions() does to a collection without a table. Once it has one, the same word counts deleted entries.
void SharedElementEmitter::reserveTableCapacity(const ValueContext& value)
{
    if (!hasFormOfOwner(value))
        return;
    Machine::DeclaredAccessesSuspension suspension(m_out);
    CellPointer collection = in<CellPointer>(value->tableOperand());
    Boxed source = in<Boxed>(value->sourceOperand());
    LBasicBlock done = newBlock();
    branchUnless(isCellAndNotEmpty(source), done);
    LValue capacity = loadWithoutLock({ source.value() }, done, false, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        const GPRReg length = params[0].gpr();
        const CCallHelpers::TrustedImm32 largest(CompactTable::minUsedToShrink * CompactTable::largestStepInLoop);
        emitLoadLengthIfSharedArray(jit, params[1].gpr(), params.gpScratch(0), length, failed);
        failed.append(jit.branch32(CCallHelpers::BelowOrEqual, length, CCallHelpers::TrustedImm32(CompactTable::initialCapacity)));
        CCallHelpers::Jump isShort = jit.branch32(CCallHelpers::BelowOrEqual, length, largest);
        jit.move(largest, length);
        isShort.link(&jit);
    });
    LBasicBlock leaves = newBlock();
    inSectionOfOwner(Ownership::Owned::Cell, std::array { collection.value(), capacity }, leaves, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        const GPRReg collection = params[1].gpr();
        failed.append(jit.branchIfNotType(collection, JSTypeRange { JSMapType, JSSetType }));
        failed.append(jit.branchTestPtr(CCallHelpers::NonZero, CCallHelpers::Address(collection, JSMap::offsetOfStorage())));
        jit.store32(params[2].gpr(), CCallHelpers::Address(collection, JSMap::offsetOfDeletedPrefix()));
    });
    m_out.jump(leaves);
    m_out.appendTo(leaves);
    endSection();
    m_out.jump(done);
    m_out.appendTo(done);
}

bool SharedElementEmitter::sharesRegExpMadeBy(const OperationContext& context) const
{
    Origin origin = context.origin();
    return m_facts.sharing().sharesRegExpMadeAt(m_code.inlineFrames()[origin.inlineFrame].callee, origin.position);
}

Boxed SharedElementEmitter::loadRecentLastIndexOrElse(Boxed receiver, LBasicBlock otherwise)
{
    return Boxed(loadWithoutLock({ receiver.value() }, otherwise, false, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        failed.append(tryLoadRecentLastIndex(jit, params[1].gpr(), params[0].gpr()));
    }));
}

void SharedElementEmitter::storeRecentLastIndexOrElse(Boxed receiver, Boxed number, LBasicBlock otherwise)
{
    LBasicBlock isNotRecent = newBlock();
    LBasicBlock done = newBlock();
    LValue store = loadWithoutLock({ receiver.value(), number.value() }, isNotRecent, false, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        failed.append(tryStoreRecentLastIndex(jit, params[1].gpr(), params[2].gpr(), params[0].gpr(), params.gpScratch(0)));
    });
    m_heaps.decoratePatchpointWrite(&m_heaps.entire(AbstractHeap::RegExpState), store->as<Machine::PatchOperation>());
    m_out.jump(done);

    m_out.appendTo(isNotRecent);
    branchUnless(isCellAndNotEmpty(receiver), otherwise);
    branchUnless(hasCellType(unboxCell(receiver), RegExpObjectType), otherwise);
    branchUnless(isNotZero(callLeaf<Integer>(RuntimeOperation::TryStoreSharedLastIndex, { unboxCell(receiver), number, Pointer(m_instance) })), otherwise);
    m_out.jump(done);
    m_out.appendTo(done);
}

Boxed SharedElementEmitter::loadLastIndexForMatchOrElse(CellPointer regExpObject, LBasicBlock otherwise)
{
    return Boxed(loadWithoutLock({ regExpObject.value() }, otherwise, true, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        failed.append(tryLoadLastIndexForMatch(jit, params[1].gpr(), params[0].gpr()));
    }));
}

void SharedElementEmitter::storeLastIndexBehindMatch(CellPointer regExpObject, Boxed number)
{
    LBasicBlock isContended = newBlock();
    LBasicBlock done = newBlock();
    LValue store = loadWithoutLock({ regExpObject.value(), number.value() }, isContended, true, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        failed.append(tryStoreLastIndexBehindMatch(jit, params[1].gpr(), params[2].gpr(), params[0].gpr(), params.gpScratch(0)));
    });
    m_heaps.decoratePatchpointWrite(&m_heaps.entire(AbstractHeap::RegExpState), store->as<Machine::PatchOperation>());
    m_out.jump(done);

    m_out.appendTo(isContended);
    callLeaf<Integer>(RuntimeOperation::TryStoreSharedLastIndex, { regExpObject, number, Pointer(m_instance) });
    m_out.jump(done);
    m_out.appendTo(done);
}

void SharedElementEmitter::setRegExpIsShared(CellPointer unseen, bool isShared)
{
    Machine::DeclaredAccessesSuspension suspension(m_out);
    TypedPointer word = m_out.address(m_heaps.entire(AbstractHeap::RegExpState), unseen.value(), RegExpObject::offsetOfRegExpAndFlags());
    LValue bits = m_out.load64(word);
    m_out.store64(isShared ? m_out.bitOr(bits, m_out.constInt64(RegExpObject::sharedByThreadsFlags)) : m_out.bitAnd(bits, m_out.constInt64(~RegExpObject::sharedByThreadsFlags)), word);
}

CellPointer SharedElementEmitter::markRegExpIfShared(const OperationContext& context, CellPointer created)
{
    if (!sharesRegExpMadeBy(context))
        return created;
    auto mark = [&] {
        setRegExpIsShared(created, true);
        return created;
    };
    ValueID receiver = context.valueID() ? receiverThatAloneGetsPattern(context.valueID()) : ValueID();
    if (!receiver)
        return mark();
    Boxed text = in<Boxed>(receiver);
    LBasicBlock isNoString = newBlock();
    Join<CellPointer> join(m_out);
    branchUnless(isCell(text), isNoString);
    branchUnless(hasCellType(unboxCell(text), StringType), isNoString);
    join.add(created);
    m_out.appendTo(isNoString);
    join.add(mark());
    return join.finish();
}

// The `text` of `text.replace(/a/g, b)` and its like. If that is a string, the program never sees the RegExp.
ValueID SharedElementEmitter::receiverThatAloneGetsPattern(ValueID made) const
{
    ValueID boxed = operationAt(made).opcode == Opcode::NewRegExp && !m_program.admitsReplacedBuiltins ? m_code.onlyUserOf(made) : ValueID();
    ValueID user = boxed && operationAt(boxed).opcode == Opcode::Box ? m_code.onlyUserOf(boxed) : ValueID();
    if (!user || operationAt(user).opcode != Opcode::Call)
        return { };
    const Operation& call = operationAt(user);
    std::span<const ValueID> arguments = call.argumentsOperands();
    const BuiltinID methods[] = { Builtins::StringPrototypeMatch, Builtins::StringPrototypeMatchAll, Builtins::StringPrototypeReplace, Builtins::StringPrototypeReplaceAll, Builtins::StringPrototypeSearch, Builtins::StringPrototypeSplit };
    const bool takesPattern = call.calleeKey() && std::ranges::any_of(methods, [&](BuiltinID method) {
        return call.calleeKey() == m_program.keyOf(m_program.builtins().at(method).name) && !m_program.isUnlocked(method);
    });
    if (!takesPattern || arguments.empty() || arguments[0] != boxed || std::ranges::contains(arguments.subspan(1), boxed) || call.thisValueOperand() == boxed)
        return { };
    const Operation& read = operationAt(call.calleeOperand());
    if (read.opcode != Opcode::PropGet || read.isFreeName() || read.key() != call.calleeKey() || m_code.blockOf(call.calleeOperand()) != m_code.blockOf(made))
        return { };
    std::span<const ValueID> values = m_code.valuesOf(m_code.blockOf(made));
    return std::ranges::find(values, call.calleeOperand()) < std::ranges::find(values, made) ? read.objectOperand() : ValueID();
}

void SharedElementEmitter::didReachSynchronizationPoint()
{
    if (m_facts.sharing().ofKind(SharedKind::RegExp) != Sharing::Shared)
        return;
    LBasicBlock forgets = newBlock();
    LBasicBlock done = newBlock();
    loadWithoutLock({ vm().value() }, forgets, true, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        failed.append(jit.branchTest8(CCallHelpers::NonZero, CCallHelpers::Address(params[1].gpr(), VM::offsetOfAOTState() + OBJECT_OFFSETOF(VMState, hasOwnLastIndices))));
    });
    m_out.jump(done);
    m_out.appendTo(forgets);
    callWithoutSite<Condition>(RuntimeOperation::ForgetOwnLastIndices, { }, { .isOnRarePath = true });
    m_out.jump(done);
    m_out.appendTo(done);
}

void SharedElementEmitter::didSynchronizeWithOtherThreads()
{
    didReachSynchronizationPoint();
    LBasicBlock hasChanges = newBlock();
    LBasicBlock done = newBlock();
    loadWithoutLock({ vm().value() }, hasChanges, true, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        failed.append(jit.branchTest8(CCallHelpers::NonZero, CCallHelpers::Address(params[1].gpr(), VM::offsetOfAOTState() + OBJECT_OFFSETOF(VMState, hasPostedChainChanges))));
    });
    m_out.jump(done);
    m_out.appendTo(hasChanges);
    callWithoutSite<Condition>(RuntimeOperation::TakePostedChainChanges, { }, { .isOnRarePath = true });
    m_out.jump(done);
    m_out.appendTo(done);
}

std::optional<Boxed> SharedElementEmitter::tryCallAtomics(const ValueContext& value, BuiltinID builtin, std::span<const Boxed> arguments, NOESCAPE const ScopedLambda<Boxed()>& callFunction)
{
    const std::array<std::pair<BuiltinID, AtomicOnField>, 6> operations { {
        { Builtins::AtomicsLoad, AtomicOnField::Load }, { Builtins::AtomicsStore, AtomicOnField::Store },
        { Builtins::AtomicsExchange, AtomicOnField::Exchange }, { Builtins::AtomicsCompareExchange, AtomicOnField::CompareExchange },
        { Builtins::AtomicsAdd, AtomicOnField::Add }, { Builtins::AtomicsSub, AtomicOnField::Sub },
    } };
    auto found = std::ranges::find(operations, builtin, &std::pair<BuiltinID, AtomicOnField>::first);
    if (found == operations.end() || arguments.size() != numberOfArgumentsOf(found->second) || typeOf(value->argumentsOperands()[1]).isNumber())
        return std::nullopt;

    Vector<LValue, 4> operands;
    for (Boxed argument : arguments)
        operands.append(argument.value());
    LBasicBlock callsFunction = newBlock();
    Join<Boxed> join(m_out);
    Boxed answer(emitter<RuntimeCallEmitter>().callStub(value, tryAtomicOnField(found->second), operands.span()).first);
    branchUnless(isNotEmpty(answer), callsFunction);
    didSynchronizeWithOtherThreads();
    join.add(answer);
    m_out.appendTo(callsFunction);
    join.add(callFunction());
    return join.finish();
}

static constexpr OpcodeSet appendsOfSharedSources { Opcode::AppendElements, Opcode::AppendIterable, Opcode::AppendMembers, Opcode::AppendValuesOfMap };

bool SharedElementEmitter::isUnpublishedAt(const OperationContext& use, ValueID operand) const
{
    static constexpr OpcodeSet makers { Opcode::NewObject, Opcode::NewDictionary, Opcode::NewArray };
    static constexpr OpcodeSet keepFirstOperand = appendsOfSharedSources | OpcodeSet { Opcode::AppendElement, Opcode::AppendHole, Opcode::GetArrayLength, Opcode::CopyDataProperties };
    const ValueID object = underlyingCellOf(m_code, operand);
    if (!makers.contains(operationAt(object).opcode))
        return false;
    auto countUsesBy = [&](const Instruction& user) {
        unsigned count = 0;
        user.forEachChild([&](ValueID child) { count += underlyingCellOf(m_code, child) == object; });
        return count;
    };

    BlockID block = use.valueID() ? m_code.blockOf(use.valueID()) : use.block();
    std::span<const ValueID> values = m_code.valuesOf(block);
    values = values.first(std::ranges::find(values, use.valueID()) - values.begin());
    constexpr unsigned mostBlocks = 8;
    for (unsigned count = 0; count < mostBlocks; ++count) {
        for (ValueID id : values | std::views::reverse) {
            if (id == object)
                return true;
            const Operation& earlier = operationAt(id);
            const unsigned harmlessUses = keepFirstOperand.contains(earlier.opcode) && underlyingCellOf(m_code, earlier.operand(0)) == object;
            if (countUsesBy(earlier) > harmlessUses && underlyingCellOf(m_code, id) != object)
                return false;
        }
        const Block& current = m_code.at(block);
        if (current.isEntry || current.isHandlerBlock() || !current.parameters().empty() || !current.firstEdgeIn() || m_code.at(current.firstEdgeIn()).nextInto())
            return false;
        block = m_code.at(current.firstEdgeIn()).from;
        // A call in line that has missed has handed out nothing.
        const Terminator& terminator = m_code.at(block).terminator;
        if (countUsesBy(terminator) && (terminator.kind != TerminatorKind::TryCallInline || terminator.edge(0) == current.firstEdgeIn()))
            return false;
        values = m_code.valuesOf(block);
    }
    return false;
}

std::optional<Boxed> SharedElementEmitter::tryAssignSourceBySource(const ValueContext& call, BuiltinID builtin, std::span<Boxed> arguments, NOESCAPE const ScopedLambda<Boxed()>& callFunction)
{
    if (!builtin || m_program.builtins().canonicalID(builtin) != Builtins::ObjectAssign || arguments.size() < 2)
        return std::nullopt;
    const ValueID target = call->argumentsOperands()[0];
    const bool isUnpublished = isUnpublishedAt(call, target);
    if (!isUnpublished && !(call.isShared() && arguments.size() > 2 && typeOf(target).isObject()))
        return std::nullopt;
    Join<Boxed> join(m_out);
    Join<Word32> givesUpAt(m_out);
    for (unsigned index = 1; index < arguments.size(); ++index) {
        LBasicBlock isCopied = newBlock();
        LBasicBlock givesUp = newBlock();
        branch(callOperation<Condition>(call, isUnpublished ? RuntimeOperation::ObjectAssignToUnpublished : RuntimeOperation::ObjectAssignWithoutGetters, { unboxCell(arguments[0]), arguments[index] }, { .calledBuiltin = Builtins::ObjectAssign }), { normalEdge(isCopied), unlikelyEdge(givesUp) });
        m_out.appendTo(givesUp);
        givesUpAt.add(word32(index));
        m_out.appendTo(isCopied);
    }
    join.add(arguments[0]);
    // No code has run, so the function can start over. But a source that has been copied may have other keys by now.
    Word32 firstLeft = givesUpAt.finish();
    for (unsigned index = 1; call.isShared() && index + 1 < arguments.size(); ++index)
        arguments[index] = select(belowOrEqual(firstLeft, word32(index)), arguments[index], undefined());
    join.add(callFunction());
    return join.finish();
}

void SharedElementEmitter::generateStep(const ValueContext& value)
{
    RuntimeCallEmitter& calls = emitter<RuntimeCallEmitter>();
    CellPointer owner = in<CellPointer>(value.opcode() == Opcode::MapNext ? value->mapOperand() : value->setOperand());
    Boxed table = boxedOperand(value, value->tableOperand());
    Word32 entry = low32(integerOperand(value->entryOperand()));
    Pointer buffer = calls.uninitializedArgumentBuffer(2);
    std::array<Operand, 4> arguments { owner, table, entry, buffer };
    LBasicBlock callsOperation = newBlock();
    LBasicBlock hasStepped = newBlock();
    StubCallResult stepByStub = callStub(value, tryStepSharedTable(value.opcode() != Opcode::MapNext), { owner.value(), table.value(), entry.value(), buffer.value() });
    Integer answer(stepByStub.first);
    static_assert(!static_cast<int>(SharedTableStep::Unknown));
    branchUnless(isNotZero(answer), callsOperation);
    auto hasEntryByStub = m_out.anchor(equal(answer, integer(static_cast<int>(SharedTableStep::HasThatEntry))).value());
    auto entryByStub = m_out.anchor(m_out.castToInt32(stepByStub.second));
    m_out.jump(hasStepped);

    m_out.appendTo(callsOperation);
    StubCallResult step = calls.callOperationReturningPair(value, RuntimeOperation::StepSharedCollection, arguments);
    auto hasEntryByOperation = m_out.anchor(m_out.notZero64(step.first));
    auto entryByOperation = m_out.anchor(m_out.castToInt32(step.second));
    m_out.jump(hasStepped);

    m_out.appendTo(hasStepped);
    Vector<Operand, 4> results { Condition(m_out.phi(Machine::Int32, hasEntryByStub, hasEntryByOperation)), Word32(m_out.phi(Machine::Int32, entryByStub, entryByOperation)), resultInBuffer(buffer, 0) };
    if (value.opcode() == Opcode::MapNext)
        results.append(resultInBuffer(buffer, 1));
    defineResults(value, results.span());
}

bool SharedElementEmitter::tryAppendUnderOneLock(const ValueContext& value)
{
    const Opcode opcode = value.opcode();
    if (!appendsOfSharedSources.contains(opcode))
        return false;
    const ValueID target = value->arrayOperand();
    const bool isIterable = opcode == Opcode::AppendIterable;
    auto source = [&] { return isIterable ? in<Boxed>(value->iterableOperand()).value() : in<CellPointer>(value->sourceOperand()).value(); };
    if (const Operation& literal = operationAt(target); literal.opcode == Opcode::NewArray && ArrayAllocationEmitter(generator()).isLeftToListCall(value.block(), target, literal)) {
        if (isIterable)
            generator().nameAgain(target, callStub(value, listOfIterable(), { source() }).first);
        return true;
    }

    // An iterable is only appended to a literal that is still being filled.
    LockedOperand locked = LockedOperand::Source;
    if (!isIterable && !isUnpublishedAt(value, target)) {
        if (opcode != Opcode::AppendElements || !isUnpublishedAt(value, value->sourceOperand()))
            return false;
        locked = LockedOperand::Target;
    }
    StubKey stub = isIterable ? appendIterable(locked) : opcode == Opcode::AppendElements ? appendElements(locked) : opcode == Opcode::AppendMembers ? appendMembers(locked) : appendValuesOfMap(locked);
    callStub(value, stub, { in<CellPointer>(target).value(), source() });
    return true;
}

void SharedElementEmitter::generate(const ValueContext& value)
{
    const Opcode opcode = value.opcode();
    ElementAccessEmitter& elements = emitter<ElementAccessEmitter>();
    auto array = [&] { return in<CellPointer>(value->arrayOperand()); };
    auto appendSource = [&](RuntimeOperation operation) { callVoidOperation(value, operation, { array(), in<CellPointer>(value->sourceOperand()) }); };

    if (opcode == Opcode::ReserveTableCapacity)
        return reserveTableCapacity(value);
    if (hints.contains(opcode) || tryAppendUnderOneLock(value))
        return;

    LBasicBlock done = nullptr;
    if (hasFormOfOwner(value)) {
        using enum Ownership::Owned;
        if (opcode == Opcode::SetArrayLength) {
            Integer length = integerOperand(value->lengthOperand());
            CellPointer list = array();
            askForTagOf(value, list, true);
            asOwner(list, Cell, done = newBlock(), [&](LBasicBlock) { callStub(value, setArrayLength(value->mode() == ECMAMode::Sloppy), { list.value(), length.value() }); });
        } else if (opcode == Opcode::AppendElements) {
            CellPointer source = in<CellPointer>(value->sourceOperand());
            CellPointer list = array();
            askForTagOf(value, source, false);
            askForTagOf(value, list, true);
            asOwner(source, ReadableCell, done = newBlock(), [&](LBasicBlock) { callStub(value, appendElements(), { list.value(), source.value() }); }, list);
        } else if (opcode == Opcode::AppendElement) {
            LBasicBlock asksStub = newBlock();
            appendOrElse(array(), vectorsThatTake(value, std::array { value->valueOperand() }), std::array { storedValue(value, value->valueOperand()) }, asksStub);
            m_out.jump(done = newBlock());
            m_out.appendTo(asksStub);
            endSection();
        }
    }
    // A copy that fails half way has stored elements without a barrier. They stay beyond the length.
    if (opcode == Opcode::TryCopyFilledElements)
        elements.setPublicLength(elements.elementsOf(array()), integer(0));
    if (testsThatFail.contains(opcode))
        defineAnswer(value, boolean(false));
    else if (opcode == Opcode::TryCopyFilledElements || opcode == Opcode::TryPutElements) {
        auto operation = opcode == Opcode::TryPutElements ? RuntimeOperation::TryPutSharedElements : RuntimeOperation::TryCopyFilledSharedElements;
        defineAnswer(value, callOperation<Condition>(value, operation, { array(), in<CellPointer>(value->sourceOperand()), low32(integerOperand(value->countOperand())) }));
    } else if (countsThatAreZero.contains(opcode))
        define(value, emitter<ConstantEmitter>().constantOf(jsNumber(0), value.representation()));
    else if (opcode == Opcode::GetContiguousIndex) {
        defineElement(value, value->arrayOperand(), value->positionOperand(), [&] {
            Boxed element = findElement(value, value->arrayOperand());
            return select(isNotEmpty(element), element, undefined());
        });
    } else if (opcode == Opcode::GetDoubleIndex) {
        OperandJoin join(m_out, value.representation());
        if (value.representation() == Representation::Double && readsElementInLine(value, value->arrayOperand(), value->positionOperand())) {
            LBasicBlock isOther = newBlock();
            LBasicBlock asksStub = newBlock();
            const auto place = cellAndIndexOrElse(value, value->arrayOperand(), value->positionOperand(), asksStub);
            join.add(Operand(Representation::Double, m_out.bitCast(loadElementOrElse(SharedVector::Doubles, place, isOther, true), Machine::Double)));
            m_out.appendTo(isOther);
            Boxed boxed(loadElementOrElse(SharedVector::Boxed, place, asksStub, true));
            branchUnless(isNumber(boxed), asksStub);
            join.add(emitter<ConversionEmitter>().unbox(boxed, typeOf(value.id()), Representation::Double));
            m_out.appendTo(asksStub);
        }
        Boxed element = findElement(value, value->arrayOperand());
        join.add(emitter<ConversionEmitter>().unbox(select(isNumber(element), element, boxedConstant(jsNaN())), typeOf(value.id()), value.representation()));
        define(value, join.finish());
    } else if (opcode == Opcode::GetArrayLength)
        generateLength(value);
    else if (opcode == Opcode::SetArrayLength)
        callVoidOperation(value, value->mode() == ECMAMode::Sloppy ? RuntimeOperation::SetArrayLengthInSloppyCode : RuntimeOperation::SetArrayLength, { array(), low32(integerOperand(value->lengthOperand())) });
    else if (opcode == Opcode::GetArrayElement)
        generateRead(value);
    else if (opcode == Opcode::PutArrayElement) {
        storeElement(value, value->arrayOperand(), value->positionOperand(), value->valueOperand(), [&](Boxed stored) {
            callStub(value, putSharedElement(value->mode() != ECMAMode::Sloppy, sharedBaseOf(value)), { boxedOperand(value, value->arrayOperand()).value(), positionOf(value).value(), stored.value() });
        });
    } else if (opcode == Opcode::TryPutByValDirect || opcode == Opcode::TryPutIndex)
        defineAnswer(value, tryStoreElement(value, array()));
    else if (opcode == Opcode::HasArrayElement) {
        defineAnswer(value, either<Condition>(isNotEmpty(findElementInLine(value, value->arrayOperand())), [&] { return boolean(true); }, [&] {
            return Condition(m_out.castToInt32(callStub(value, hasSharedByVal(PresenceQuestion::In), { boxedOperand(value, value->arrayOperand()).value(), positionOf(value).value() }, { .isOnRarePath = true }).first));
        }));
    } else if (opcode == Opcode::IsElementInStorage)
        defineAnswer(value, isNotEmpty(findElementInLine(value, value->objectOperand())));
    else if (opcode == Opcode::GetElementInStorageOrAbsent)
        defineElement(value, value->objectOperand(), value->positionOperand(), [&] { return findElement(value, value->objectOperand()); });
    else if (opcode == Opcode::AppendElement)
        callStub(value, pushToSharedArray(), { array().value(), storedValue(value, value->valueOperand()).value() });
    else if (opcode == Opcode::AppendElements)
        appendSource(RuntimeOperation::AppendElements);
    else if (opcode == Opcode::AppendMembers)
        appendSource(RuntimeOperation::AppendMembers);
    else if (opcode == Opcode::AppendValuesOfMap)
        appendSource(RuntimeOperation::AppendValuesOfMap);
    else if (opcode == Opcode::AppendIterable)
        callVoidOperation(value, RuntimeOperation::AppendIterable, { array(), in<Boxed>(value->iterableOperand()) });
    else if (opcode == Opcode::DestructureIterable)
        generateDestructuring(value);
    else if (opcode == Opcode::CollectionTable)
        define(value, tableOf(value));
    else if (opcode == Opcode::NextSetElement)
        define(value, Boxed(callStub(value, nextSharedSetElement(), { in<Boxed>(value->iteratorOperand()).value() }).first));
    else {
        RELEASE_ASSERT(opcode == Opcode::MapNext || opcode == Opcode::SetNext);
        generateStep(value);
    }
    if (done) {
        m_out.jump(done);
        m_out.appendTo(done);
    }
}

void SharedElementEmitter::leaveToFunction(const InlineCall& call)
{
    if (call.canMiss()) {
        m_out.jump(missBlockOf(call));
        return;
    }
    Vector<Boxed, 4> arguments;
    for (ValueID argument : call.arguments())
        arguments.append(boxedOperand(call.context(), argument));
    std::optional<Boxed> receiver;
    if (call.receiver())
        receiver = boxedOperand(call.context(), call.receiver());
    finish(call, emitter<BuiltinCallEmitter>().callBuiltinFunction(call.context(), call.overload(), receiver, arguments.span()));
}

void SharedElementEmitter::generatePush(const InlineCall& call)
{
    constexpr unsigned mostValuesInLine = 4;
    const unsigned count = call.numberOfArguments();
    const bool isInLine = hasFormOfOwner(call.context()) && count && count <= (call.canMiss() ? mostValuesInLine : 1);
    if (count != 1 && !isInLine)
        return leaveToFunction(call);
    CellPointer array = cellOperand(call.receiver());
    Join<Boxed> join(m_out);
    if (isInLine && count == 1) {
        tryWithRawDouble(call.argument(0), [&](LValue word, LBasicBlock needsBox) {
            join.add(boxInt32(low32(appendOrElse(array, { Ownership::Owned::Doubles }, std::array { Boxed(word) }, needsBox))));
        });
    }
    Vector<ValueID, mostValuesInLine> arguments;
    Vector<Boxed, mostValuesInLine> values;
    for (ValueID argument : call.arguments()) {
        arguments.append(argument);
        values.append(storedValue(call.context(), argument));
    }
    if (isInLine) {
        LBasicBlock asksStub = newBlock();
        join.add(boxInt32(low32(appendOrElse(array, vectorsThatTake(call.context(), arguments.span()), values.span(), asksStub))));
        m_out.appendTo(asksStub);
        endSection();
    }
    if (count == 1) {
        if (call.canMiss())
            missUnless(call, belowOrEqual(emitter<ElementAccessEmitter>().indexingMode(array, IndexingShapeMask), word32(ContiguousShape)));
        join.add(Boxed(callStub(call.context(), pushToSharedArray(), { array.value(), values[0].value() }).first));
    } else
        m_out.jump(missBlockOf(call));
    finish(call, join.finish());
}

bool SharedElementEmitter::tryGenerate(const InlineCall& call)
{
    using enum InlineBuiltin;
    const InlineBuiltin builtin = call.builtin();
    const OperationContext& context = call.context();
    auto isOneOf = [&](auto... builtins) { return ((builtin == builtins) || ...); };
    auto receiver = [&] { return cellOperand(call.receiver()); };
    auto argument = [&](unsigned index) { return boxedOperand(context, call.argument(index)); };
    auto callWithKey = [&](TableMethod method) { return Boxed(callStub(context, methodOfSharedTable(method), { receiver().value(), argument(0).value() }).first); };
    // The entry of the function has a stub for that.
    auto splicesOneElement = [&] {
        const int64_t count = call.numberOfArguments();
        return (count == 2 || count == 3) && typeOf(call.argument(1)).isInteger() && typeOf(call.argument(1)).integers.isSubsetOf({ 3 - count, 3 - count });
    };
    auto findWeakly = [&] { return callOperation<Boxed>(context, RuntimeOperation::FindInSharedWeakCollection, { receiver(), argument(0) }); };

    if (builtin == ArrayPop && call.canMiss()) {
        Boxed popped = pop(context, receiver());
        missUnless(call, isNotEmpty(popped));
        finish(call, popped);
    } else if (builtin == ArrayAt && call.canMiss() && call.numberOfArguments() && typeOf(call.argument(0)).isInteger()) {
        Integer index = integerOperand(call.argument(0));
        if (typeOf(call.argument(0)).integers.minimum < 0)
            index = select(lessThan(index, 0), add(index, lengthOf(context, receiver())), index);
        missUnless(call, below(index, integer(INT32_MAX)));
        Boxed element(loadElementOrElse(SharedVector::Boxed, { receiver(), index }, missBlockOf(call), true));
        missUnless(call, isNotEmpty(element));
        finish(call, element);
    } else if ((builtin == ArraySlice || (builtin == ArraySplice && !splicesOneElement())) && call.canMiss())
        return false;
    else if (isOneOf(ArrayAt, ArrayIndexOf, ArrayIncludes, ArrayConcat, ArrayShift, ArrayPop, ArraySlice, ArraySplice, ArrayUnshift, ArrayWith, ArrayToReversed, ArrayToSpliced))
        leaveToFunction(call);
    else if (builtin == ArrayPush)
        generatePush(call);
    else if (builtin == ArrayLength)
        finish(call, lengthOf(context, receiver()), Range::uint32());
    else if (builtin == MapGet)
        finish(call, callWithKey(TableMethod::MapGet));
    else if (isOneOf(MapHas, SetHas))
        finish(call, unboxBoolean(callWithKey(TableMethod::MapHas)));
    else if (isOneOf(MapDelete, SetDelete))
        finish(call, unboxBoolean(callWithKey(builtin == MapDelete ? TableMethod::MapDelete : TableMethod::SetDelete)));
    else if (builtin == MapSet) {
        callStub(context, methodOfSharedTable(TableMethod::MapSet), { receiver().value(), argument(0).value(), argument(1).value() });
        finish(call, receiver());
    } else if (builtin == SetAdd) {
        callWithKey(TableMethod::SetAdd);
        finish(call, receiver());
    } else if (isOneOf(MapSize, SetSize)) {
        CellPointer table = receiver();
        Boxed size(callStub(context, findSharedSize(), { table.value() }).first);
        finish(call, either<Integer>(isNotEmpty(size), [&] { return zeroExtended(unboxInt32(size)); }, [&] {
            return callOperation<Integer>(context, RuntimeOperation::SizeOfSharedCollection, { table }, { .isOnRarePath = true });
        }), Range::length());
    } else if (isOneOf(MapClear, SetClear)) {
        callVoidOperation(context, builtin == MapClear ? RuntimeOperation::MapClear : RuntimeOperation::SetClear, { receiver() });
        finishWithUndefined(call);
    } else if (builtin == WeakMapGet) {
        Boxed found = findWeakly();
        finish(call, select(isNotEmpty(found), found, undefined()));
    } else if (isOneOf(WeakMapHas, WeakSetHas))
        finish(call, isNotEmpty(findWeakly()));
    else
        return false;
    return true;
}

static void reportUnsafeSharedAccess(CodeGenerator& generator, const OperationContext& context, ASCIILiteral what)
{
    generator.fail(context, InternalErrorKind::OpcodeNotInForm, makeString("threads share an operand, and "_s, what, " is used without a lock"_s));
}

void SharedElementEmitter::checkLoads(const OperationContext& context, unsigned firstMachineOperation)
{
    // The library has these for lists of its own, and behind tests that fail for a shared list.
    static constexpr OpcodeSet accessesToOwnLists {
        Opcode::GetOwnContiguousIndex, Opcode::GetOwnDoubleIndex, Opcode::GetOwnInt32Index, Opcode::PutOwnContiguousIndex, Opcode::PutOwnDoubleIndex, Opcode::PutOwnInt32Index,
        Opcode::PutContiguousIndex, Opcode::PutDoubleIndex, Opcode::TryFillNewArray, Opcode::TruncateNewArray,
    };
    if (context.valueID() && accessesToOwnLists.contains(operationAt(context.valueID()).opcode))
        return;
    const Machine::Procedure& proc = generator().procedure();
    const std::array storage { m_heaps.Butterfly_publicLength.index(), m_heaps.Butterfly_vectorLength.index(), m_heaps.elementsOfArrays.index(), m_heaps.entire(AbstractHeap::CollectionStorage).index() };
    for (unsigned index = firstMachineOperation; index < proc.numberOfOperations(); ++index) {
        const Machine::Operation* load = proc.operationAt(index);
        if (!load || !Machine::isLoad(load->opcode()) || load->origin() != m_out.origin())
            continue;
        if (std::ranges::any_of(storage, [&](Machine::HeapIndex heap) { return proc.heapTree().isSameOrAbove(heap, load->heap()); }))
            return reportUnsafeSharedAccess(generator(), context, proc.heapTree().nameOf(load->heap()));
    }
}

ValueID SharedElementEmitter::testInFrontOfSlotRead(ValueID id) const
{
    const Operation& read = m_code.at(id);
    ValueID test = read.opcode == Opcode::GetSlot && !testsItsOwnGuess(read) ? testOfSlotThatLeadsTo(m_code, read.block(), read.objectOperand(), read.key()) : ValueID();
    if (!test || (read.isShared() && !m_code.at(test).isShared()) || (read.holdsDeclaredType() && !m_code.at(test).holdsDeclaredType()))
        return { };
    auto matters = [&](ValueID other) { return other == id || other == test || !m_code.at(other).traits().isPure(); };
    auto backwards = m_code.valuesOf(m_code.blockOf(test)) | std::views::reverse;
    return *std::ranges::find_if(m_code.valuesOf(read.block()), matters) == id && *std::ranges::find_if(backwards, matters) == test ? test : ValueID();
}

bool SharedElementEmitter::slotMayBeEmptiedUnderLock(const Operation& access, LayoutSetID receivers)
{
    return access.hasSharedMark() && emitter<ShapeTestEmitter>().fieldMayLeaveSlotUnderLock(receivers, access.key());
}

bool SharedElementEmitter::failsOnceSlotsAreEmptiedUnderLock(ValueID id)
{
    const Operation& test = m_code.at(id);
    // A burst may leave the tests of a whole object in front of it unmarked.
    if (!test.hasSharedMark() && !m_code.bursts())
        return false;
    if (test.opcode == Opcode::IsSlotFilled)
        return slotMayBeEmptiedUnderLock(test, test.receivers()) && !testKeepsWordForRead(id);
    // Such a test leads to no access, and has no other way to take.
    auto isOfProofCheck = [&] {
        return std::ranges::any_of(m_code.valuesOf(test.block()), [&](ValueID other) {
            const Operation& check = m_code.at(other);
            return check.opcode == Opcode::CheckProof && check.valueOperand() == id && check.source() == ProofSource::RememberedFact;
        });
    };
    if (test.opcode == Opcode::IsPlainInstanceOf || (test.opcode == Opcode::FindsNoMember && !test.asksObjectByInquiry()))
        return emitter<ShapeTestEmitter>().someFieldMayLeaveSlotUnderLock(test.receivers()) && !isOfProofCheck();
    static constexpr OpcodeSet testsForFieldsOutsideSlots { Opcode::HasNoExtraProperties, Opcode::HasNoFieldOutsideSlot, Opcode::HasKeyOrder };
    bool asksThatToo = test.opcode == Opcode::IsNotFrozen ? test.hasNoExtraProperties() || test.hasNoFieldOutsideSlot() : test.opcode == Opcode::HasLayoutPrototype && test.hasNoFieldOutsideSlot();
    if (!asksThatToo && !testsForFieldsOutsideSlots.contains(test.opcode))
        return false;
    const Type object = typeOf(test.objectOperand());
    return (!object.hasOnlyLayouts() || emitter<ShapeTestEmitter>().someFieldMayLeaveSlotUnderLock(object.layouts)) && !isOfProofCheck();
}

// Every way from the last place where the thread can have stopped has to pass such a test.
void SharedElementEmitter::checkSlotStaysFilled(const ValueContext& access)
{
    static constexpr OpcodeSet accessesOfSlots { Opcode::GetSlot, Opcode::GetSlotOrUndefined, Opcode::PutSlot, Opcode::PutSlotOrAdd };
    if (!accessesOfSlots.contains(access.opcode()) || testsItsOwnGuess(access.value()) || !slotMayBeEmptiedUnderLock(access.value(), access->receivers()) || slotLoadedByTestOf(access))
        return;
    auto mayStop = [&](ValueID id) { return m_code.at(id).traits().mayRunOtherCode() || m_code.at(id).opcode == Opcode::CallDirect || m_code.at(id).opcode == Opcode::LoopHint; };
    std::span<const ValueID> own = m_code.valuesOf(access.block());
    bool isUntested = std::any_of(own.begin(), std::ranges::find(own, access.id()), mayStop);
    Vector<BlockID, 16> blocks { access.block() };
    for (size_t next = 0; next < blocks.size() && !isUntested; ++next) {
        const Block& block = m_code.at(blocks[next]);
        isUntested = block.isEntry || block.isHandlerBlock() || (next && std::ranges::any_of(m_code.valuesOf(block), mayStop));
        for (auto edge = block.firstEdgeIn(); edge; edge = m_code.at(edge).nextInto()) {
            BlockID from = m_code.at(edge).from;
            const Terminator& end = m_code.at(from).terminator;
            bool isTested = end.kind == TerminatorKind::Branch && end.taken() == edge && !m_code.isConstant(end.conditionOperand()) && m_code.blockOf(end.conditionOperand()) == from && failsOnceSlotsAreEmptiedUnderLock(end.conditionOperand());
            if (!isTested && !std::ranges::contains(blocks.subspan(1), from))
                blocks.append(from);
        }
    }
    if (isUntested)
        reportUnsafeSharedAccess(generator(), access, "a typed slot"_s);
}

// Code that learns from the header that no field has left its slot has to ask as well whether one can leave at any moment.
// Behind an empty slot, no race shows the lack of that on a processor that keeps loads in order.
void SharedElementEmitter::checkHeaderIsNotTrustedAlone(const ValueContext& value, unsigned firstMachineOperation)
{
    const bool isGuessedRead = (value.opcode() == Opcode::GetSlot || value.opcode() == Opcode::GetSlotOrUndefined) && testsItsOwnGuess(value.value());
    if (isGuessedRead ? !slotMayBeEmptiedUnderLock(value.value(), value->receivers()) : !failsOnceSlotsAreEmptiedUnderLock(value.id()))
        return;
    const Machine::Procedure& proc = generator().procedure();
    bool looksAtHeader = false;
    for (unsigned index = firstMachineOperation; index < proc.numberOfOperations(); ++index) {
        const Machine::Operation* load = proc.operationAt(index);
        if (!load || !Machine::isLoad(load->opcode()))
            continue;
        if (load->heap() == m_heaps.AOTInstance_fieldsChangedInStop.index())
            return;
        looksAtHeader |= load->heap() == m_heaps.JSCell_typeInfoFlags.index() || load->heap() == m_heaps.AOTObject_orderWord.index();
    }
    if (!looksAtHeader)
        return;
    // This is a mistake of an emitter, which compiling the unit closed would hide from the tests.
    RELEASE_ASSERT(!build().options().verifiesCode);
    reportUnsafeSharedAccess(generator(), value, "the header of an object with typed slots"_s);
}

Condition SharedElementEmitter::emptyingSlotStopsThreads(CellPointer object, LayoutSetID layouts)
{
    // No operation declares that it writes the byte, so an earlier load must not stand in.
    m_out.forgetLoadsFrom(m_heaps.AOTInstance_fieldsChangedInStop);
    auto members = layouts ? membersOf(types(), layouts) : std::span<const LayoutID>();
    const ShapeRange shapes = members.size() == 1 ? m_plan.shapes().shapesOf(members[0]) : ShapeRange { };
    const ptrdiff_t table = AOT_INSTANCE_OFFSET(ownership.fieldsLeaveSlotsUnderLock);
    if (shapes.count == 1)
        return isZero(Word32(m_out.load8ZeroExt32(instanceField(m_heaps.AOTInstance_fieldsChangedInStop, table + static_cast<uint8_t>(AOT::shapeWordOf(shapes.first))))));
    Integer index = zeroExtended(loadByte(object, m_heaps.AOTObject_shapeNumber));
    return isZero(Word32(m_out.load8ZeroExt32(m_out.baseIndex(m_heaps.AOTInstance_fieldsChangedInStop, m_instance, index.value(), ScaleOne, table))));
}

bool SharedElementEmitter::slotIsStillFilled(const ValueContext& test, const FieldAccess& access)
{
    if (!test->isShared() || test->holdsDeclaredType() || BurstEmitter::partOf(m_code, test.id()) || generator().isLayingOutTurns())
        return false;
    if (access.slot.representation != SlotRepresentation::JSValue || access.slot.storage != SlotStorage::Inline || slotMayBeEmptiedUnderLock(test.value(), test->receivers()))
        return false;
    for (LayoutID layout : access.membersWithField) {
        std::optional<FieldIndex> field = m_plan.slots().findField(m_program, layout, test->key());
        if (!field || m_facts.sharing().ofLayout(layout) != Sharing::Shared || (sharedAccessGoesByName(m_program, m_facts, { layout, *field }, test->key(), false)))
            return false;
    }

    auto keepsSlots = [&](ValueID id) {
        static constexpr OpcodeSet neverStop {
            Opcode::ShapeTest, Opcode::IsSlotFilled, Opcode::IsNotFrozen, Opcode::HasLayoutPrototype, Opcode::HasNoExtraProperties, Opcode::AreMembersUnchanged,
            Opcode::GetSlot, Opcode::PutSlot, Opcode::GetStringCodeUnit,
        };
        const Operation& operation = m_code.at(id);
        if (neverStop.contains(operation.opcode))
            return !operation.traits().mayRunOtherCode();
        return operation.traits().isPure() && !operation.traits().mayCollect() && operation.opcode != Opcode::CallDirect && operation.opcode != Opcode::CallTable;
    };
    std::span<const ValueID> own = m_code.valuesOf(test.block());
    if (!std::all_of(own.begin(), std::ranges::find(own, test.id()), keepsSlots))
        return false;
    static constexpr size_t mostBlocks = 64;
    Vector<BlockID, mostBlocks> blocks { test.block() };
    for (size_t next = 0; next < blocks.size(); ++next) {
        const Block& block = m_code.at(blocks[next]);
        if (block.isEntry || (block.isLoopHead) || block.isHandlerBlock() || blocks.size() > mostBlocks || (next && !std::ranges::all_of(m_code.valuesOf(block), keepsSlots)))
            return false;
        ValueID earlier = testOfSlotThatLeadsTo(m_code, blocks[next], test->objectOperand(), test->key());
        if (earlier && m_code.valuesOf(m_code.blockOf(earlier)).back() == earlier)
            continue;
        for (auto edge = block.firstEdgeIn(); edge; edge = m_code.at(edge).nextInto()) {
            const TerminatorKind kind = m_code.at(m_code.at(edge).from).terminator.kind;
            if (kind != TerminatorKind::Jump && kind != TerminatorKind::Branch && kind != TerminatorKind::Switch)
                return false;
            blocks.appendIfNotContains(m_code.at(edge).from);
        }
    }
    return true;
}

bool SharedElementEmitter::testKeepsWordForRead(ValueID id)
{
    const Operation& test = m_code.at(id);
    const Terminator& end = m_code.at(test.block()).terminator;
    // In a burst one test stands for many accesses.
    if (end.kind != TerminatorKind::Branch || end.conditionOperand() != id || BurstEmitter::partOf(m_code, id) || !slotMayBeEmptiedUnderLock(test, test.receivers()))
        return false;
    std::span<const ValueID> behind = m_code.valuesOf(m_code.at(end.taken()).to);
    auto read = std::ranges::find_if(behind, [&](ValueID other) { return !m_code.at(other).traits().isPure(); });
    if (read == behind.end() || testInFrontOfSlotRead(*read) != id)
        return false;
    FieldAccess access = fieldAccessFor(test.key(), test.receivers(), false);
    return access.coverage == FieldAccess::Coverage::EveryMember && access.hasLocation && !access.slot.isOutOfLine();
}

bool SharedElementEmitter::loadsSlotOnce(const ValueContext& value)
{
    if (!generator().procedure().loadsMayRace())
        return false;
    bool isRead = value.opcode() == Opcode::GetSlot || value.opcode() == Opcode::GetSlotOrUndefined;
    if (isRead && testsItsOwnGuess(value.value()) && slotMayBeEmptiedUnderLock(value.value(), value->receivers()))
        return true;
    if (value.opcode() != Opcode::GetSlot && value.opcode() != Opcode::IsSlotFilled)
        return false;
    if (ValueID test = isRead ? testInFrontOfSlotRead(value.id()) : value.id(); test && testKeepsWordForRead(test))
        return true;
    if (m_code.bursts() && value->hasSharedMark() && !testsItsOwnGuess(m_code.at(value.id())) && isDeletedInSightAndReadInOneLoad(m_program, m_facts, m_plan, membersOf(types(), value->receivers()), value->key()))
        return true;
    return value->holdsDeclaredType() && isSharedInSomeReceiver(m_program, m_facts, m_plan, membersOf(types(), value->receivers()), value->key());
}

void SharedElementEmitter::keepSlotLoadedByTest(const ValueContext& test, Operand loaded)
{
    generator().m_slotsLoadedByTests.append({ test.id(), loaded });
}

std::optional<Operand> SharedElementEmitter::slotLoadedByTestOf(const ValueContext& read)
{
    ValueID test = loadsSlotOnce(read) ? testInFrontOfSlotRead(read.id()) : ValueID();
    const auto& loaded = generator().m_slotsLoadedByTests;
    size_t index = test ? loaded.reverseFindIf([&](const auto& entry) { return entry.first == test; }) : notFound;
    return index == notFound ? std::nullopt : std::optional(loaded[index].second);
}

void SharedElementEmitter::checkSlotIsLoadedOnce(const ValueContext& value, unsigned firstMachineOperation)
{
    if (!loadsSlotOnce(value))
        return;
    const Machine::Procedure& proc = generator().procedure();
    const Machine::HeapIndex slot = m_heaps.at(m_program, MemoryLocation::objectField(value->key())).index();
    unsigned numberOfLoads = 0;
    for (unsigned index = firstMachineOperation; index < proc.numberOfOperations(); ++index) {
        const Machine::Operation* load = proc.operationAt(index);
        numberOfLoads += load && Machine::isLoad(load->opcode()) && load->heap() == slot;
    }
    bool tests = value.opcode() == Opcode::IsSlotFilled || testsItsOwnGuess(m_code.at(value.id()));
    if (tests ? numberOfLoads > 1 : numberOfLoads || !slotLoadedByTestOf(value))
        reportUnsafeSharedAccess(generator(), value, "an earlier test of its slot"_s);
}

void SharedElementEmitter::checkCall(const OperationContext& context, StubKey key, std::optional<AOT::Entry> operation)
{
    if (operation == AOT::Entry::operationAOTConvertToDoubleStorage || (s_isGeneratingSection && !operation))
        return;
    const StubCatalog& catalog = inputs().stubCatalog;
    if (operation ? needsUnsharedOperand(*operation, catalog.options()) : catalog.summaryOf(key).needsUnsharedOperand)
        reportUnsafeSharedAccess(generator(), context, operation ? nameOf(*operation) : descriptorOf(key.family()).name);
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
