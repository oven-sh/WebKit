/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTSharedElementEmitter.h"

#if ENABLE(AOT)

#include "AOTConstantEmitter.h"
#include "AOTConversionEmitter.h"
#include "AOTElementAccessEmitter.h"
#include "AOTRuntimeCallEmitter.h"
#include "AOTStubsSharedArrays.h"

namespace JSC { namespace AOT { namespace Typed {

Boxed SharedElementEmitter::positionOf(const ValueContext& value)
{
    return emitter<ElementAccessEmitter>().boxedPosition(value->positionOperand());
}

Boxed SharedElementEmitter::storedValueOf(const ValueContext& value)
{
    ValueID stored = value->valueOperand();
    if (representationOf(stored) == Representation::JSValue)
        return emitter<ConversionEmitter>().inFormOfType(get(stored), typeOf(stored)).as<Boxed>();
    return boxedOperand(value, stored);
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

CellPointer SharedElementEmitter::listToSpread(const ValueContext& value, ValueID list)
{
    if (!value->isShared() || operationAt(list).opcode == Opcode::NewArgumentList)
        return in<CellPointer>(list);
    return callOperation<CellPointer>(value, RuntimeOperation::NewArgumentList, { boxCell(in<CellPointer>(list)) });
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
    Boxed element(callStub(value, getSharedElement(), { boxedOperand(value, value->arrayOperand()).value(), positionOf(value).value() }).first);
    define(value, emitter<ConversionEmitter>().unbox(element, typeOf(value.id()), value.representation()));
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
    auto array = [&] { return in<CellPointer>(value->arrayOperand()); };
    auto appendSource = [&](RuntimeOperation operation) { callVoidOperation(value, operation, { array(), in<CellPointer>(value->sourceOperand()) }); };

    if (hints.contains(opcode))
        return;
    if (testsThatFail.contains(opcode))
        defineTest(value, boolean(false));
    else if (countsThatAreZero.contains(opcode))
        define(value, emitter<ConstantEmitter>().constantOf(jsNumber(0), value.representation()));
    else if (opcode == Opcode::GetDoubleIndex)
        define(value, emitter<ConstantEmitter>().constantOf(jsNaN(), value.representation()));
    else if (opcode == Opcode::GetArrayLength)
        define(value, Integer(callStub(value, getSharedArrayLength(), { array().value() }).first));
    else if (opcode == Opcode::SetArrayLength)
        callVoidOperation(value, value->mode() == ECMAMode::Sloppy ? RuntimeOperation::SetArrayLengthInSloppyCode : RuntimeOperation::SetArrayLength, { array(), low32(integerOperand(value->lengthOperand())) });
    else if (opcode == Opcode::GetArrayElement)
        generateRead(value);
    else if (opcode == Opcode::PutArrayElement)
        callStub(value, putSharedElement(value->mode() != ECMAMode::Sloppy), { boxedOperand(value, value->arrayOperand()).value(), positionOf(value).value(), storedValueOf(value).value() });
    else if (opcode == Opcode::HasArrayElement) {
        defineTest(value, either<Condition>(isNotEmpty(findElement(value, value->arrayOperand())), [&] { return boolean(true); }, [&] {
            return callOperation<Condition>(value, RuntimeOperation::InByValAndCache, { boxedOperand(value, value->arrayOperand()), positionOf(value) }, { .isOnRarePath = true });
        }));
    } else if (opcode == Opcode::IsElementInStorage)
        defineTest(value, isNotEmpty(findElement(value, value->objectOperand())));
    else if (opcode == Opcode::GetElementInStorageOrAbsent)
        define(value, findElement(value, value->objectOperand()));
    else if (opcode == Opcode::AppendElement)
        callStub(value, pushToSharedArray(), { array().value(), storedValueOf(value).value() });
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

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
