/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTRuntimeIntrinsicEmitter.h"

#if ENABLE(AOT)

#include "AOTConversionEmitter.h"
#include "AOTGuardEmitter.h"
#include "AOTShapeTest.h"
#include "AOTShapeTestEmitter.h"
#include "AOTSlotAccessEmitter.h"
#include "AOTSlotEmitter.h"

namespace JSC { namespace AOT { namespace Typed {

// A table by shapes holds 16 bits: a byte for the slot and one for the leaves, each in words of four bytes.
static constexpr unsigned logOfWordOfEmbeddedValue = 2;
static constexpr unsigned shiftOfOffsetOfEmbeddedLeaves = 8;
static_assert(maxSizeOfCellWithEmbeddedValues >> logOfWordOfEmbeddedValue < UINT8_MAX);

// Answers where in the cell the leaves lie, or 0.
void RuntimeIntrinsicEmitter::locateEmbeddedValue(const ValueContext& value, bool claims)
{
    PropertyKeyID key = value->key();
    Vector<LayoutID, 8> holders;
    Vector<DistanceOfShapes, 8> offsetsOfShapes;
    for (const PlacedEmbeddedValue& placed : m_plan.slots().embeddedValues()) {
        ShapeRange shapes = m_plan.shapes().shapesOf(placed.field.layout);
        if (placed.key != key || placed.description != value->embeddedAs() || shapes.isEmpty())
            continue;
        holders.append(placed.field.layout);
        offsetsOfShapes.append({ shapes, m_plan.slot(placed.field.layout, placed.field.field).offset >> logOfWordOfEmbeddedValue | placed.offsetOfLeaves >> logOfWordOfEmbeddedValue << shiftOfOffsetOfEmbeddedLeaves });
    }
    Type known = typeOf(value->objectOperand());
    if (holders.isEmpty() || !known.hasObjects()) {
        defineAs(value, word32(0), m_program.at(TypeTable::int32));
        return;
    }

    ShapeTestEmitter& shapeTests = emitter<ShapeTestEmitter>();
    Boxed object = boxedOperand(value, value->objectOperand());
    CellPointer cell = unboxCell(object);
    LBasicBlock failure = newBlock();
    LBasicBlock done = newBlock();
    if (known.primitives & ~cellPrimitives)
        branchUnless(known.primitives & Primitive::Absent ? logicalAnd(isCell(object), isNotEmpty(object)) : isCell(object), failure);
    branchUnless(shapeTests.hasShapeIn(cell, types().layoutSets().ofSorted(holders.span()), known), failure);
    if (!hasOneInstance())
        branchUnless(emitter<GuardEmitter>().belongsToInstance(cell), failure);

    LValue offsets = m_out.constInt32(offsetsOfShapes[0].distance);
    if (!std::ranges::all_of(offsetsOfShapes, [&](const DistanceOfShapes& other) { return other.distance == offsetsOfShapes[0].distance; })) {
        DistancesByShape table = distancesByShape(offsetsOfShapes.span());
        uint32_t constant = table.table.isEmpty() ? 0 : m_out.addConstantData(table.table.span(), ConstantKind::OffsetTable);
        offsets = appendDistanceOfShape(m_out, m_heaps.AOTImage_tables, shapeTests.shapeWordOf(cell).value(), table, constant);
    }
    LValue offsetOfSlot = m_out.shl(m_out.bitAnd(offsets, m_out.constInt32(UINT8_MAX)), logOfWordOfEmbeddedValue);
    auto slot = [&] {
        return addressInEmbeddedValue(key, cell, m_out.zeroExt(offsetOfSlot, Machine::Int64), 0);
    };
    Word32 word(m_out.load32(slot()));
    if (!claims)
        branchUnless(equal(word, uncreatedDeferredClosure), failure);
    else {
        branchUnless(hasNoBits(shapeTests.orderWordOf(cell), orderWordIsFrozen), failure);
        branchUnless(either<Condition>(notEqual(word, absentDeferredClosure), [&] {
            m_out.store32(m_out.constInt32(uncreatedDeferredClosure), slot());
            return boolean(true);
        }, [&] {
            return callOperation<Condition>(value, RuntimeOperation::TryCreateEmbeddedValue, { cell, identifierNumber(key) });
        }), failure);
    }
    ValueFromBlock found = m_out.anchor(m_out.shl(m_out.lShr(offsets, shiftOfOffsetOfEmbeddedLeaves), logOfWordOfEmbeddedValue));
    m_out.jump(done);

    m_out.appendTo(failure);
    ValueFromBlock none = m_out.anchor(m_out.constInt32(0));
    m_out.jump(done);

    m_out.appendTo(done);
    defineAs(value, Word32(m_out.phi(Machine::Int32, found, none)), m_program.at(TypeTable::int32));
}

TypedPointer RuntimeIntrinsicEmitter::addressInEmbeddedValue(PropertyKeyID key, CellPointer cell, LValue distance, uint32_t offset)
{
    PlacedSlot place;
    place.storage = SlotStorage::Inline;
    place.offset = offset;
    return emitter<SlotEmitter>().addressOf(CellPointer(m_out.add(cell.value(), distance)), place, MemoryLocation::objectField(key), nullptr);
}

TypedPointer RuntimeIntrinsicEmitter::addressOfEmbeddedLeaf(const ValueContext& value)
{
    return addressInEmbeddedValue(value->key(), unboxCell(boxedOperand(value, value->objectOperand())), integerOperand(value->positionOperand()).value(), value->index());
}

void RuntimeIntrinsicEmitter::generateGetEmbeddedInt32(const ValueContext& value)
{
    defineAs(value, Word32(m_out.load32(addressOfEmbeddedLeaf(value))), m_program.at(TypeTable::int32));
}

void RuntimeIntrinsicEmitter::generateGetEmbeddedNumber(const ValueContext& value)
{
    defineAs(value, Number(m_out.loadDouble(addressOfEmbeddedLeaf(value))), m_program.at(TypeTable::number));
}

void RuntimeIntrinsicEmitter::generatePutEmbeddedInt32(const ValueContext& value)
{
    m_out.store32(low32(integerOperand(value->valueOperand())).value(), addressOfEmbeddedLeaf(value));
}

void RuntimeIntrinsicEmitter::generatePutEmbeddedNumber(const ValueContext& value)
{
    Number number = emitter<ConversionEmitter>().withoutPayload(in<Number>(value->valueOperand()));
    m_out.storeDouble(number.value(), addressOfEmbeddedLeaf(value));
}

void RuntimeIntrinsicEmitter::generateHasOnlyNames(const ValueContext& value)
{
    CellPointer object = unboxCell(boxedOperand(value, value->objectOperand()));
    define(value, callOperation<Condition>(value, RuntimeOperation::HasOnlyNames, { object, identifierNumber(value->joinedNames()) }));
}

void RuntimeIntrinsicEmitter::generateForgetOrigin(const ValueContext& value)
{
    define(value, boxedOperand(value, value->valueOperand()));
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
