/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTSharedElementEmitter.h"

#if ENABLE(AOT)

#include "AOTBuiltinCallEmitter.h"
#include "AOTBurstEmitter.h"
#include "AOTClosuresLent.h"
#include "AOTConstantEmitter.h"
#include "AOTConversionEmitter.h"
#include "AOTElementAccessEmitter.h"
#include "AOTInlineCall.h"
#include "AOTRuntimeCallEmitter.h"
#include "AOTSharedFields.h"
#include "AOTStubCatalog.h"
#include "AOTStubDescriptor.h"
#include "AOTStubsCollections.h"
#include "AOTStubsSharedArrays.h"
#include "AOTStubsSharedProperties.h"
#include "AOTSweep.h"
#include "AllowMacroScratchRegisterUsage.h"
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

bool SharedElementEmitter::readsElementInLine(const ValueContext& value, ValueID base, ValueID position)
{
    const Representation ofPosition = representationOf(position);
    const bool mayBeIndex = ofPosition == Representation::Int32 || ofPosition == Representation::Int64 || (ofPosition == Representation::JSValue && typeOf(position).primitives & Primitive::Integer);
    return readsInLine(value) && mayBeIndex && typeOf(base).hasObjects();
}

std::pair<CellPointer, Integer> SharedElementEmitter::cellAndIndexOrElse(const ValueContext& value, ValueID base, ValueID position, LBasicBlock otherwise)
{
    Boxed object = boxedOperand(value, base);
    Operand key = get(position);
    if (typeOf(base).primitives & Primitive::Absent)
        branchUnless(isNotEmpty(object), otherwise);
    if (typeOf(base).primitives)
        branchUnless(isCell(object), otherwise);
    Integer index;
    if (representationOf(position) == Representation::JSValue) {
        branchUnless(isInt32(key.as<Boxed>()), otherwise);
        index = zeroExtended(unboxInt32(key.as<Boxed>()));
    } else if (representationOf(position) == Representation::Int64) {
        index = key.as<Integer>();
        branchUnless(below(index, integer(INT32_MAX)), otherwise);
    } else
        index = zeroExtended(key.as<Word32>());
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
    Pointer buffer = emitter<RuntimeCallEmitter>().uninitializedArgumentBuffer(value->count());
    callVoidOperation(value, RuntimeOperation::DestructureIterable, { iterable, word32(value->count()), buffer });
    Vector<Operand, 8> results;
    for (uint32_t i = 0; i < value->count(); ++i)
        results.append(resultInBuffer(buffer, i));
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

CellPointer SharedElementEmitter::markRegExpIfShared(const OperationContext& context, CellPointer created)
{
    return sharesRegExpMadeBy(context) ? callWithoutSite<CellPointer>(RuntimeOperation::MarkRegExpAsShared, { created }) : created;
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
    LBasicBlock hasChanges = newBlock();
    Join<Boxed> join(m_out);
    Boxed answer(emitter<RuntimeCallEmitter>().callStub(value, tryAtomicOnField(found->second), operands.span()).first);
    branchUnless(isNotEmpty(answer), callsFunction);
    didReachSynchronizationPoint();
    // VM::didSynchronizeWithOtherThreads().
    loadWithoutLock({ vm().value() }, hasChanges, true, [](CCallHelpers& jit, const Machine::PatchParameters& params, CCallHelpers::JumpList& failed) {
        failed.append(jit.branchTest8(CCallHelpers::NonZero, CCallHelpers::Address(params[1].gpr(), VM::offsetOfAOTState() + OBJECT_OFFSETOF(VMState, hasPostedChainChanges))));
    });
    join.add(answer);
    m_out.appendTo(hasChanges);
    callWithoutSite<Condition>(RuntimeOperation::TakePostedChainChanges, { }, { .isOnRarePath = true });
    join.add(answer);
    m_out.appendTo(callsFunction);
    join.add(callFunction());
    return join.finish();
}

bool SharedElementEmitter::isFirstUseOfNewObject(const Code& code, ValueID use, ValueID operand)
{
    const ValueID object = underlyingCellOf(code, operand);
    if (!use || code.at(object).opcode != Opcode::NewObject)
        return false;
    BlockID block = code.blockOf(use);
    std::span<const ValueID> values = code.valuesOf(block);
    values = values.first(std::ranges::find(values, use) - values.begin());
    constexpr unsigned mostBlocks = 8;
    for (unsigned count = 0; count < mostBlocks; ++count) {
        for (ValueID earlier : values | std::views::reverse) {
            if (earlier == object)
                return true;
            bool takesObject = false;
            code.at(earlier).forEachChild([&](ValueID child) { takesObject |= underlyingCellOf(code, child) == object; });
            if (takesObject && underlyingCellOf(code, earlier) != object)
                return false;
        }
        const Block& current = code.at(block);
        if (current.isEntry || current.isHandlerBlock() || !current.parameters().empty() || !current.firstEdgeIn() || code.at(current.firstEdgeIn()).nextInto())
            return false;
        block = code.at(current.firstEdgeIn()).from;
        values = code.valuesOf(block);
    }
    return false;
}

std::optional<Boxed> SharedElementEmitter::tryAssignToNewObject(const ValueContext& call, std::span<const Boxed> arguments, NOESCAPE const ScopedLambda<Boxed()>& callFunction)
{
    const Type callee = typeOf(call->calleeOperand());
    const BuiltinID builtin = callee.isObject() ? singleBuiltinOf(types(), callee) : BuiltinID();
    if (!builtin || m_program.builtins().canonicalID(builtin) != Builtins::ObjectAssign || arguments.size() < 2 || argumentsLentBy(m_code, call.value()) || !isFirstUseOfNewObject(m_code, call.id(), call->argumentsOperands()[0]))
        return std::nullopt;
    // No code has run where the operation gives up, so the function can start over.
    LBasicBlock callsFunction = newBlock();
    Join<Boxed> join(m_out);
    for (Boxed source : arguments.subspan(1))
        branchUnless(callOperation<Condition>(call, RuntimeOperation::ObjectAssignToUnpublished, { unboxCell(arguments[0]), source }, { .calledBuiltin = Builtins::ObjectAssign }), callsFunction);
    join.add(arguments[0]);
    m_out.appendTo(callsFunction);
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
    branchUnless(Condition(m_out.notZero64(callStub(value, tryStepSharedTable(value.opcode() != Opcode::MapNext), { owner.value(), table.value(), entry.value(), buffer.value() }).first)), callsOperation);
    auto hasEntryByStub = m_out.anchor(boolean(true).value());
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

void SharedElementEmitter::generate(const ValueContext& value)
{
    const Opcode opcode = value.opcode();
    ElementAccessEmitter& elements = emitter<ElementAccessEmitter>();
    auto array = [&] { return in<CellPointer>(value->arrayOperand()); };
    auto appendSource = [&](RuntimeOperation operation) { callVoidOperation(value, operation, { array(), in<CellPointer>(value->sourceOperand()) }); };

    if (hints.contains(opcode))
        return;
    // The list that was to take the copies is a new one.
    if (opcode == Opcode::TryCopyFilledElements)
        elements.setPublicLength(elements.elementsOf(array()), integer(0));
    if (testsThatFail.contains(opcode))
        defineAnswer(value, boolean(false));
    else if (countsThatAreZero.contains(opcode))
        define(value, emitter<ConstantEmitter>().constantOf(jsNumber(0), value.representation()));
    else if (opcode == Opcode::GetContiguousIndex) {
        Boxed element = findElementInLine(value, value->arrayOperand());
        defineElement(value, select(isNotEmpty(element), element, undefined()));
    } else if (opcode == Opcode::GetDoubleIndex) {
        Boxed element = findElementInLine(value, value->arrayOperand());
        defineElement(value, select(isNumber(element), element, boxedConstant(jsNaN())));
    } else if (opcode == Opcode::GetArrayLength)
        define(value, lengthOf(value, array()));
    else if (opcode == Opcode::SetArrayLength)
        callVoidOperation(value, value->mode() == ECMAMode::Sloppy ? RuntimeOperation::SetArrayLengthInSloppyCode : RuntimeOperation::SetArrayLength, { array(), low32(integerOperand(value->lengthOperand())) });
    else if (opcode == Opcode::GetArrayElement)
        generateRead(value);
    else if (opcode == Opcode::PutArrayElement)
        callStub(value, putSharedElement(value->mode() != ECMAMode::Sloppy, sharedBaseOf(value)), { boxedOperand(value, value->arrayOperand()).value(), positionOf(value).value(), storedValue(value, value->valueOperand()).value() });
    else if (opcode == Opcode::TryPutByValDirect || opcode == Opcode::TryPutIndex)
        defineAnswer(value, Condition(m_out.notZero64(callStub(value, tryPutSharedElement(), { array().value(), positionOf(value).value(), storedValue(value, value->valueOperand()).value() }).first)));
    else if (opcode == Opcode::HasArrayElement) {
        defineAnswer(value, either<Condition>(isNotEmpty(findElementInLine(value, value->arrayOperand())), [&] { return boolean(true); }, [&] {
            return callOperation<Condition>(value, RuntimeOperation::InByValAndCache, { boxedOperand(value, value->arrayOperand()), positionOf(value) }, { .isOnRarePath = true });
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
        define(value, callOperation<Boxed>(value, RuntimeOperation::NextSetElement, { in<Boxed>(value->iteratorOperand()) }));
    else {
        RELEASE_ASSERT(opcode == Opcode::MapNext || opcode == Opcode::SetNext);
        generateStep(value);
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
    if (call.numberOfArguments() != 1)
        return leaveToFunction(call);
    CellPointer array = cellOperand(call.receiver());
    if (call.canMiss())
        missUnless(call, belowOrEqual(emitter<ElementAccessEmitter>().indexingMode(array, IndexingShapeMask), word32(ContiguousShape)));
    finish(call, Boxed(callStub(call.context(), pushToSharedArray(), { array.value(), storedValue(call.context(), call.argument(0)).value() }).first));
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
    auto findWeakly = [&] { return callOperation<Boxed>(context, RuntimeOperation::FindInSharedWeakCollection, { receiver(), argument(0) }); };

    if (builtin == ArrayPop && call.canMiss()) {
        Boxed popped(callStub(context, popFromSharedArray(), { receiver().value() }).first);
        missUnless(call, isNotEmpty(popped));
        finish(call, popped);
    } else if (isOneOf(ArrayAt, ArrayIndexOf, ArrayIncludes, ArrayConcat, ArrayShift, ArrayPop, ArraySlice, ArraySplice, ArrayUnshift, ArrayWith, ArrayToReversed, ArrayToSpliced))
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
    } else if (isOneOf(MapSize, SetSize))
        finish(call, callOperation<Integer>(context, RuntimeOperation::SizeOfSharedCollection, { receiver() }), Range::length());
    else if (isOneOf(MapClear, SetClear)) {
        callVoidOperation(context, builtin == MapClear ? RuntimeOperation::MapClear : RuntimeOperation::SetClear, { receiver() });
        finishWithUndefined(call);
    } else if (isOneOf(MapIterator, SetIterator))
        finish(call, callOperation<CellPointer>(context, builtin == MapIterator ? RuntimeOperation::NewMapIterator : RuntimeOperation::NewSetIterator, { receiver(), word32(call.parameterWord(0)) }));
    else if (builtin == WeakMapGet) {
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
    if (operation == AOT::Entry::operationAOTConvertToDoubleStorage)
        return;
    const StubCatalog& catalog = inputs().stubCatalog;
    if (operation ? needsUnsharedOperand(*operation, catalog.options()) : catalog.summaryOf(key).needsUnsharedOperand)
        reportUnsafeSharedAccess(generator(), context, operation ? nameOf(*operation) : descriptorOf(key.family()).name);
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
