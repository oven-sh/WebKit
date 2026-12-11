/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTSharedElementEmitter.h"

#if ENABLE(AOT)

#include "AOTArrayBuiltinEmitter.h"
#include "AOTBuiltinCallEmitter.h"
#include "AOTBurstEmitter.h"
#include "AOTClosuresLent.h"
#include "AOTConstantEmitter.h"
#include "AOTConversionEmitter.h"
#include "AOTElementAccessEmitter.h"
#include "AOTElementEmitterAllocation.h"
#include "AOTInlineCall.h"
#include "AOTRuntimeCallEmitter.h"
#include "AOTSharedFields.h"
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
    if (!isX86_64())
        load->clobber(RegisterSet::macroClobberedGPRs());
    m_out.m_block->setSuccessors(normalEdge(isLoaded), isRare ? rareEdge(otherwise) : normalEdge(otherwise));
    load->setGenerator([emit](CCallHelpers& jit, const Machine::PatchParameters& params) {
        std::optional<AllowMacroScratchRegisterUsage> allowScratch;
        if (!isX86_64())
            allowScratch.emplace(jit);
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
    return Ownership::isOn() && m_code.at(context.block()).frequency != BlockFrequency::Rare;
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
        jit.addPtr(CCallHelpers::TrustedImm32(Ownership::sectionUsesOtherCells), params[1].gpr(), params[0].gpr());
        Ownership::emitBeginSection(jit, params[0].gpr());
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

Ownership::Owned SharedElementEmitter::vectorThatTakes(std::span<const ValueID> stored)
{
    return std::ranges::all_of(stored, [&](ValueID id) { return typeOf(id).primitives & Primitive::Integer; }) ? Ownership::Owned::Int32OrContiguous : Ownership::Owned::Contiguous;
}

// With what branchUnlessOwned() has left of the header.
static void requireThatOwnedVectorTakes(CCallHelpers& jit, Ownership::Owned kind, const Machine::PatchParameters& params, unsigned firstValue, CCallHelpers::JumpList& failed)
{
    if (kind != Ownership::Owned::Int32OrContiguous)
        return;
    CCallHelpers::Jump takesAnyValue = jit.branchTest32(CCallHelpers::NonZero, params[0].gpr(), CCallHelpers::TrustedImm32(ContiguousShape - Int32Shape));
    for (unsigned index = firstValue; index < params.size(); ++index)
        failed.append(jit.branch64(CCallHelpers::Below, params[index].gpr(), CCallHelpers::Address(instanceGPR, AOT_INSTANCE_OFFSET(numberTag))));
    takesAnyValue.link(&jit);
}

Integer SharedElementEmitter::appendOrElse(CellPointer array, Ownership::Owned kind, std::span<const Boxed> values, LBasicBlock otherwise)
{
    Vector<LValue, 5> operands { array.value() };
    for (Boxed value : values)
        operands.append(value.value());
    return Integer(inSectionOfOwner(kind, operands.span(), otherwise, [kind, count = static_cast<int32_t>(values.size())](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        const GPRReg length = params[0].gpr();
        const GPRReg butterfly = params.gpScratch(0);
        requireThatOwnedVectorTakes(jit, kind, params, 2, failed);
        jit.loadPtr(CCallHelpers::Address(params[1].gpr(), JSObject::butterflyOffset()), butterfly);
        jit.load32(CCallHelpers::Address(butterfly, Butterfly::offsetOfPublicLength()), length);
        jit.add32(CCallHelpers::TrustedImm32(count), length);
        failed.append(jit.branch32(CCallHelpers::Above, length, CCallHelpers::Address(butterfly, Butterfly::offsetOfVectorLength())));
        for (int32_t index = 0; index < count; ++index)
            jit.store64(params[2 + index].gpr(), CCallHelpers::BaseIndex(butterfly, length, CCallHelpers::TimesEight, 8 * (index - count)));
        jit.store32(length, CCallHelpers::Address(butterfly, Butterfly::offsetOfPublicLength()));
        Ownership::emitEndSection(jit);
    }));
}

void SharedElementEmitter::storeElementOrElse(const ValueContext& value, ValueID base, ValueID position, Ownership::Owned kind, LValue word, LBasicBlock otherwise)
{
    auto [cell, index] = cellAndIndexOrElse(value, base, position, otherwise);
    inSectionOfOwner(kind, std::array { cell.value(), index.value(), word }, otherwise, [kind, isInLoop = generator().paysForCodeInLine(value.block())](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        const GPRReg length = params[0].gpr();
        const GPRReg index = params[2].gpr();
        const GPRReg butterfly = params.gpScratch(0);
        CCallHelpers::JumpList isNotOwned = isInLoop ? std::exchange(failed, { }) : CCallHelpers::JumpList();
        requireThatOwnedVectorTakes(jit, kind, params, 3, failed);
        jit.loadPtr(CCallHelpers::Address(params[1].gpr(), JSObject::butterflyOffset()), butterfly);
        failed.append(jit.branch32(CCallHelpers::AboveOrEqual, index, CCallHelpers::Address(butterfly, Butterfly::offsetOfVectorLength())));
        jit.store64(params[3].gpr(), CCallHelpers::BaseIndex(butterfly, index, CCallHelpers::TimesEight));
        CCallHelpers::Jump isInside = jit.branch32(CCallHelpers::Below, index, CCallHelpers::Address(butterfly, Butterfly::offsetOfPublicLength()));
        jit.add32(CCallHelpers::TrustedImm32(1), index, length);
        jit.store32(length, CCallHelpers::Address(butterfly, Butterfly::offsetOfPublicLength()));
        if (isInLoop) {
            CCallHelpers::Jump isAppended = jit.jump();
            isNotOwned.link(&jit);
            failed.append(Ownership::loadButterflyIfWrittenByAll(jit, kind, params[1].gpr(), length, butterfly));
            requireThatOwnedVectorTakes(jit, kind, params, 3, failed);
            failed.append(jit.branch32(CCallHelpers::AboveOrEqual, index, CCallHelpers::Address(butterfly, Butterfly::offsetOfPublicLength())));
            jit.store64(params[3].gpr(), CCallHelpers::BaseIndex(butterfly, index, CCallHelpers::TimesEight));
            isAppended.link(&jit);
        }
        isInside.link(&jit);
        Ownership::emitEndSection(jit);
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
        storeElementOrElse(value, base, position, Ownership::Owned::Doubles, word, needsBox);
        m_out.jump(done);
    });
    Boxed boxed = storedValue(value, stored);
    storeElementOrElse(value, base, position, vectorThatTakes(singleElementSpan(stored)), boxed.value(), asksStub);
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
            storeElementOrElse(value, value->arrayOperand(), position, Ownership::Owned::Doubles, word, needsBox);
            join.add(boolean(true));
        });
    }
    Boxed stored = storedValue(value, value->valueOperand());
    if (isInLine) {
        LBasicBlock asksStub = newBlock();
        storeElementOrElse(value, value->arrayOperand(), position, vectorThatTakes(std::array { value->valueOperand() }), stored.value(), asksStub);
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

Boxed SharedElementEmitter::findLength(const OperationContext& context, Boxed receiver)
{
    auto askStub = [&] { return Boxed(callStub(context, findSharedLength(), { receiver.value() }).first); };
    if (!generator().paysForCodeInLine(context.block()) || !readsInLine(context))
        return askStub();
    LBasicBlock asksStub = newBlock();
    Join<Boxed> join(m_out);
    branchUnless(isCell(receiver), asksStub);
    join.add(boxInt32(low32(Integer(loadWithoutLock({ receiver.value() }, asksStub, false, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        emitLoadLengthIfSharedArray(jit, params[1].gpr(), params.gpScratch(0), params[0].gpr(), failed);
    })))));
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
        index = representationOf(position) == Representation::Int64 ? get(position).as<Integer>() : emitter<ElementAccessEmitter>().indexOrElse(position, false, otherwise);
        branchUnless(below(index, integer(INT32_MAX)), otherwise);
    }
    return { unboxCell(object), index };
}

LValue SharedElementEmitter::loadElementOrElse(SharedVector elements, std::pair<CellPointer, Integer> place, LBasicBlock otherwise, bool isRare)
{
    return loadWithoutLock({ place.first.value(), place.second.value() }, otherwise, isRare, [elements](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        emitLoadSharedElement(jit, elements, params[1].gpr(), params[2].gpr(), params.gpScratch(0), params[0].gpr(), failed, failed);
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
    auto read = [&](SharedVector elements, LBasicBlock otherwise) {
        LValue word = loadElementOrElse(elements, place, otherwise, otherwise == asksStub);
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
    const bool readsDoublesLast = generator().paysForCodeInLine(value.block()) && representation == Representation::JSValue && type.primitives & Primitive::Integer;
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
    if (value->readsListsByIndex() && Ownership::isOn())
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
    auto storeOrElse = [&](LBasicBlock fails) {
        LValue store = loadWithoutLock({ receiver.value(), number.value() }, fails, false, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
            failed.append(tryStoreRecentLastIndex(jit, params[1].gpr(), params[2].gpr(), params[0].gpr(), params.gpScratch(0)));
        });
        m_heaps.decoratePatchpointWrite(&m_heaps.entire(AbstractHeap::RegExpState), store->as<Machine::PatchOperation>());
        m_out.jump(done);
    };
    storeOrElse(isNotRecent);

    m_out.appendTo(isNotRecent);
    branchUnless(isCellAndNotEmpty(receiver), otherwise);
    branchUnless(hasCellType(unboxCell(receiver), RegExpObjectType), otherwise);
    callLeaf<Integer>(RuntimeOperation::TryMakeLastIndexRecent, { unboxCell(receiver), Pointer(m_instance) });
    storeOrElse(otherwise);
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
    Machine::PatchOperation* store = m_out.patchpoint(Machine::Void);
    store->effects = Machine::Effects::none();
    m_heaps.decoratePatchpointRead(&m_heaps.entire(AbstractHeap::RegExpState), store);
    m_heaps.decoratePatchpointWrite(&m_heaps.entire(AbstractHeap::RegExpState), store);
    store->setRunsWithoutFrame(true);
    store->appendSomeRegister(regExpObject.value());
    store->appendSomeRegister(number.value());
    store->numGPScratchRegisters = 1;
    if (!isX86_64())
        store->clobber(RegisterSet::macroClobberedGPRs());
    store->setGenerator([](CCallHelpers& jit, const Machine::PatchParameters& params) {
        std::optional<AllowMacroScratchRegisterUsage> allowScratch;
        if (!isX86_64())
            allowScratch.emplace(jit);
        AOT::storeLastIndexBehindMatch(jit, params[0].gpr(), params[1].gpr(), params.gpScratch(0));
    });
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
    Integer answer(callStub(value, tryStepSharedTable(value.opcode() != Opcode::MapNext), { owner.value(), table.value(), entry.value(), buffer.value() }).first);
    static_assert(!static_cast<int>(SharedTableStep::Unknown));
    branchUnless(isNotZero(answer), callsOperation);
    auto hasEntryByStub = m_out.anchor(equal(answer, integer(static_cast<int>(SharedTableStep::HasThatEntry))).value());
    auto entryByStub = m_out.anchor(entry.value());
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
    if (!Ownership::isOn() || !appendsOfSharedSources.contains(opcode))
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
            appendOrElse(array(), vectorThatTakes(std::array { value->valueOperand() }), std::array { storedValue(value, value->valueOperand()) }, asksStub);
            m_out.jump(done = newBlock());
            m_out.appendTo(asksStub);
            endSection();
        }
    }
    // The list that is to take the copies is a new one, whose elements may not have been cleared. The collector can see it while this thread waits for the lock.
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
        Boxed element = findElementInLine(value, value->arrayOperand());
        defineElement(value, select(isNumber(element), element, boxedConstant(jsNaN())));
    } else if (opcode == Opcode::GetArrayLength)
        define(value, lengthOf(value, array()));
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
    else if (opcode == Opcode::NextSetElement && Ownership::isOn())
        define(value, Boxed(callStub(value, nextSharedSetElement(), { in<Boxed>(value->iteratorOperand()).value() }).first));
    else if (opcode == Opcode::NextSetElement)
        define(value, callOperation<Boxed>(value, RuntimeOperation::NextSetElement, { in<Boxed>(value->iteratorOperand()) }));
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
            join.add(boxInt32(low32(appendOrElse(array, Ownership::Owned::Doubles, std::array { Boxed(word) }, needsBox))));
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
        join.add(boxInt32(low32(appendOrElse(array, vectorThatTakes(arguments.span()), values.span(), asksStub))));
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
    } else if ((builtin == ArraySlice || (builtin == ArraySplice && !splicesOneElement())) && call.canMiss() && Ownership::isOn())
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

bool SharedElementEmitter::loadsSlotOnce(const ValueContext& value)
{
    if (!generator().procedure().loadsMayRace() || (value.opcode() != Opcode::GetSlot && value.opcode() != Opcode::IsSlotFilled))
        return false;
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
