/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTSharedElementEmitter.h"

#if ENABLE(AOT)

#include "AOTBuiltinCallEmitter.h"
#include "AOTConstantEmitter.h"
#include "AOTConversionEmitter.h"
#include "AOTElementAccessEmitter.h"
#include "AOTInlineCall.h"
#include "AOTRuntimeCallEmitter.h"
#include "AOTStubCatalog.h"
#include "AOTStubDescriptor.h"
#include "AOTStubsCollections.h"
#include "AOTStubsSharedArrays.h"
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

void SharedElementEmitter::generateRead(const ValueContext& value)
{
    // The type of the result rests on each of these.
    if (value->isPresent() || value->isInBounds() || value->readsHoleAsNaN() || (value->level() == KnowledgeLevel::Proven && value->arrayStorage() != ArrayStorage::Other) || value.isBranchCondition()) {
        fail(value, InternalErrorKind::OpcodeWithoutCode);
        define(value, emitter<ConstantEmitter>().zeroOf(value.representation()));
        return;
    }
    generator().forgetBoxed(value.id());
    defineElement(value, Boxed(callStub(value, getSharedElement(sharedBaseOf(value)), { boxedOperand(value, value->arrayOperand()).value(), positionOf(value).value() }).first));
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

void SharedElementEmitter::generateStep(const ValueContext& value)
{
    RuntimeCallEmitter& calls = emitter<RuntimeCallEmitter>();
    CellPointer owner = in<CellPointer>(value.opcode() == Opcode::MapNext ? value->mapOperand() : value->setOperand());
    Boxed table = boxedOperand(value, value->tableOperand());
    Word32 entry = low32(integerOperand(value->entryOperand()));
    Pointer buffer = calls.uninitializedArgumentBuffer(2);
    std::array<Operand, 4> arguments { owner, table, entry, buffer };
    StubCallResult step = calls.callOperationReturningPair(value, RuntimeOperation::StepSharedCollection, arguments);
    Vector<Operand, 4> results { Condition(m_out.notZero64(step.first)), Word32(m_out.castToInt32(step.second)), resultInBuffer(buffer, 0) };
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
        Boxed element = findElement(value, value->arrayOperand());
        defineElement(value, select(isNotEmpty(element), element, undefined()));
    } else if (opcode == Opcode::GetDoubleIndex) {
        Boxed element = findElement(value, value->arrayOperand());
        defineElement(value, select(isNumber(element), element, boxedConstant(jsNaN())));
    } else if (opcode == Opcode::GetArrayLength)
        define(value, Integer(callStub(value, getSharedArrayLength(), { array().value() }).first));
    else if (opcode == Opcode::SetArrayLength)
        callVoidOperation(value, value->mode() == ECMAMode::Sloppy ? RuntimeOperation::SetArrayLengthInSloppyCode : RuntimeOperation::SetArrayLength, { array(), low32(integerOperand(value->lengthOperand())) });
    else if (opcode == Opcode::GetArrayElement)
        generateRead(value);
    else if (opcode == Opcode::PutArrayElement)
        callStub(value, putSharedElement(value->mode() != ECMAMode::Sloppy, sharedBaseOf(value)), { boxedOperand(value, value->arrayOperand()).value(), positionOf(value).value(), storedValue(value, value->valueOperand()).value() });
    else if (opcode == Opcode::TryPutByValDirect || opcode == Opcode::TryPutIndex)
        defineAnswer(value, Condition(m_out.notZero64(callStub(value, tryPutSharedElement(), { array().value(), positionOf(value).value(), storedValue(value, value->valueOperand()).value() }).first)));
    else if (opcode == Opcode::HasArrayElement) {
        defineAnswer(value, either<Condition>(isNotEmpty(findElement(value, value->arrayOperand())), [&] { return boolean(true); }, [&] {
            return callOperation<Condition>(value, RuntimeOperation::InByValAndCache, { boxedOperand(value, value->arrayOperand()), positionOf(value) }, { .isOnRarePath = true });
        }));
    } else if (opcode == Opcode::IsElementInStorage)
        defineAnswer(value, isNotEmpty(findElement(value, value->objectOperand())));
    else if (opcode == Opcode::GetElementInStorageOrAbsent)
        define(value, findElement(value, value->objectOperand()));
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
        define(value, callOperation<Boxed>(value, RuntimeOperation::TableOfSharedCollection, { in<CellPointer>(value->collectionOperand()) }));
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
        finish(call, Integer(callStub(context, getSharedArrayLength(), { receiver().value() }).first), Range::uint32());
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

void SharedElementEmitter::checkCall(const OperationContext& context, StubKey key, std::optional<AOT::Entry> operation)
{
    const StubCatalog& catalog = inputs().stubCatalog;
    if (operation ? needsUnsharedOperand(*operation, catalog.options()) : catalog.summaryOf(key).needsUnsharedOperand)
        reportUnsafeSharedAccess(generator(), context, operation ? nameOf(*operation) : descriptorOf(key.family()).name);
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
