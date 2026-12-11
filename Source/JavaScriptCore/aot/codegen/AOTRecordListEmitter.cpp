/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTRecordListEmitter.h"

#if ENABLE(AOT)

#include "AOTArrayStorageForms.h"
#include "AOTBarrierEmitter.h"
#include "AOTConversionEmitter.h"
#include "AOTElementAccessEmitter.h"
#include "AOTElementEmitterAllocation.h"
#include "AOTFacts.h"
#include "AOTIRProgram.h"
#include "AOTInstance.h"
#include "AOTPlan.h"
#include "AOTRecordList.h"
#include "AOTRecordLists.h"
#include "AOTSlotEmitter.h"
#include "AOTThrowEmitter.h"

namespace JSC { namespace AOT { namespace Typed {

unsigned RecordListEmitter::strideOf(const ValueContext& value) const
{
    return m_program.at(value->recordLayout()).fields.size();
}

Type RecordListEmitter::typeOfField(LayoutID layout, uint32_t field)
{
    TypeID proven = generator().facts().linked().provenOfField({ layout, field });
    return types().at(proven ? proven : TypeID(TypeTable::anything));
}

Boxed RecordListEmitter::box(const ValueContext& value, ValueID operand)
{
    return emitter<ConversionEmitter>().box(value, get(operand), typeOf(operand));
}

auto RecordListEmitter::wordsOf(const ValueContext& value) -> Words
{
    return Words(strideOf(value), [&](size_t field) { return box(value, value->valuesOperands()[field]); });
}

Integer RecordListEmitter::countOf(const ValueContext& value)
{
    Type count = types().at(types().integer(Range { 0, Range::int32().maximum }));
    return emitter<ConversionEmitter>().inRepresentation(value, get(value->countOperand()), count, Representation::Int64).as<Integer>();
}

CellPointer RecordListEmitter::listOf(const ValueContext& value)
{
    ElementAccessEmitter& elements = emitter<ElementAccessEmitter>();
    Boxed list = box(value, value->listOperand());
    if (elements.checksBounds()) {
        Machine::DeclaredAccessesSuspension suspension(m_out);
        elements.stopUnlessInside(value, isCell(list));
        elements.stopUnlessInside(value, equal(elements.indexingMode(unboxCell(list), AllArrayTypes), word32(ArrayWithContiguous)));
    }
    return unboxCell(list);
}

Integer RecordListEmitter::indexOrElse(const ValueContext& value, LBasicBlock isNoIndex)
{
    ValueID key = value->propertyOperand();
    Representation form = representationOf(key);
    if (form == Representation::Int32 || form == Representation::Int64)
        return emitter<ConversionEmitter>().inRepresentation(value, get(key), typeOf(key), Representation::Int64).as<Integer>();
    if (form == Representation::Double)
        return emitter<ElementAccessEmitter>().indexOrElse(key, false, isNoIndex);
    Boxed boxedKey = box(value, key);
    branchUnless(isInt32(boxedKey), isNoIndex);
    return signExtended(unboxInt32(boxedKey));
}

Integer RecordListEmitter::indexInside(const ValueContext& value, Pointer storage)
{
    Operand key = get(value->propertyOperand());
    Type inside = types().at(types().integer(Range::length()));
    Integer index = key.is<Word32>() ? zeroExtended(key.as<Word32>()) : emitter<ConversionEmitter>().inRepresentation(value, key, inside, Representation::Int64).as<Integer>();
    // The sibling in a heap is then a displacement away, and not behind a truncation.
    if (const Operation& sum = operationAt(definitionOf(value->propertyOperand())); sum.opcode == Opcode::Add && sum.form() == OperatorForm::Integers && key.is<Word32>() && opcodeOf(sum.rightOperand()) == Opcode::Integer) {
        int64_t step = operationAt(sum.rightOperand()).integer();
        if (isInBounds<uint16_t>(step) && representationOf(sum.leftOperand()) == Representation::Int32 && typeOf(sum.leftOperand()).integers.minimum >= 0 && generator().isGenerated(sum.leftOperand()))
            index = add(emitter<ElementAccessEmitter>().indexInsideLength(sum.leftOperand()), integer(step));
    }
    if (ElementAccessEmitter& elements = emitter<ElementAccessEmitter>(); elements.checksBounds())
        elements.stopUnlessInside(value, below(index, recordsIn(sizeOf(storage), strideOf(value))));
    return index;
}

Integer RecordListEmitter::sizeOf(Pointer storage)
{
    return zeroExtended(loadField<Word32>(storage, m_heaps.RecordList_size));
}

Integer RecordListEmitter::recordsIn(Integer size, unsigned stride)
{
    if (hasOneBitSet(stride))
        return Integer(m_out.lShr(size.value(), m_out.constInt32(std::countr_zero(stride))));
    static_assert(uint64_t { MAX_STORAGE_VECTOR_LENGTH } * RecordList::maxFields < uint64_t { 1 } << 32);
    return Integer(m_out.lShr(mul(size, integer((uint64_t { 1 } << 32) / stride + 1)).value(), m_out.constInt32(32)));
}

TypedPointer RecordListEmitter::addressOfWord(Pointer storage, Integer first, int field)
{
    return m_out.address(m_heaps.RecordList_words, m_out.add(storage.value(), m_out.shl(first.value(), m_out.constInt32(3))), field * static_cast<ptrdiff_t>(sizeof(EncodedJSValue)));
}

TypedPointer RecordListEmitter::addressOfOwner(CellPointer list)
{
    Pointer storage = loadField<Pointer>(list, m_heaps.RecordList_storage);
    return addressOfWord(storage, zeroExtended(loadField<Word32>(storage, m_heaps.RecordList_capacity)), -1);
}

// It has to differ between any two threads whose code can interleave.
LValue RecordListEmitter::currentOwner()
{
    return m_instance;
}

void RecordListEmitter::storeWords(Pointer storage, Integer first, const Words& words)
{
    for (unsigned field = 0; field < words.size(); ++field)
        m_out.store64(words[field].value(), addressOfWord(storage, first, field));
}

void RecordListEmitter::barrierAfterWords(const ValueContext& value, CellPointer list, const Words& words)
{
    Words cells;
    for (unsigned field = 0; field < words.size(); ++field) {
        if (typeOfField(value->recordLayout(), field).hasCells())
            cells.append(words[field]);
    }
    if (!cells.isEmpty())
        emitter<BarrierEmitter>().elementBarrierAfterStore(value, list, cells.span());
}

Integer RecordListEmitter::callPut(const ValueContext& value, CellPointer list, Boxed key, const Words& words, bool isRare)
{
    return callOperation<Integer>(value, RuntimeOperation::PutRecord, { list, key, word32(words.size()), argumentBuffer(words.span()) }, { .isOnRarePath = isRare });
}

void RecordListEmitter::defineAs(const ValueContext& value, Operand result)
{
    define(value, emitter<ConversionEmitter>().inRepresentation(value, result, typeOf(value.id()), value.representation()));
}

void RecordListEmitter::generateEncodeRecordField(const ValueContext& value)
{
    ValueID field = value->valueOperand();
    if (Type held = typeOfField(value->layout(), value->field()); isStoredAsDoubleInRecord(held)) {
        Operand number = typeOf(field).isNumber() ? get(field) : Operand(box(value, field));
        ConversionEmitter& conversions = emitter<ConversionEmitter>();
        return define(value, conversions.boxDouble(conversions.inRepresentation(value, number, typeOf(field).isNumber() ? typeOf(field) : held, Representation::Double).as<Number>()));
    }
    Boxed word = emitter<ConversionEmitter>().inFormOfType(box(value, field), typeOfField(value->layout(), value->field())).as<Boxed>();
    if (typeOf(field).primitives & (Primitive::Undefined | Primitive::Null))
        word = either<Boxed>(logicalNot(isUndefinedOrNull(word, typeOf(field).primitives)), [&] { return word; }, [&] { return Boxed(m_out.bitOr(word.value(), m_out.constInt64(RecordList::nullishFieldBit))); });
    define(value, word);
}

void RecordListEmitter::generateDecodeRecordField(const ValueContext& value)
{
    Boxed word = box(value, value->encodedOperand());
    if (isStoredAsDoubleInRecord(typeOfField(value->layout(), value->field())))
        return defineAs(value, unboxDouble(word));
    if (typeOfField(value->layout(), value->field()).primitives & (Primitive::Undefined | Primitive::Null)) {
        Condition isAsStored(m_out.above(word.value(), m_out.constInt64(JSValue::ValueUndefined | RecordList::nullishFieldBit)));
        word = either<Boxed>(isAsStored, [&] { return word; }, [&] { return Boxed(m_out.bitAnd(word.value(), m_out.constInt64(~RecordList::nullishFieldBit))); });
    }
    defineAs(value, word);
}

void RecordListEmitter::generateNewRecordList(const ValueContext& value)
{
    unsigned numberOfWords = std::max(value->initialCapacity(), 1u) * strideOf(value) + RecordList::wordsOfOwner;
    LBasicBlock slowPath = newBlock();
    Join<CellPointer> join(m_out);
    join.add(ArrayAllocationEmitter(generator()).allocateEmptyArrayWithRoom(value, integer(numberOfWords), arrayStorageFormOf(ArrayStorage::Contiguous), slowPath));
    m_out.appendTo(slowPath);
    join.add(callOperation<CellPointer>(value, RuntimeOperation::NewRecordList, { word32(numberOfWords) }, { .isOnRarePath = true }));
    CellPointer list = join.finish();
    if (m_program.usesThreads) {
        Machine::DeclaredAccessesSuspension suspension(m_out);
        m_out.store64(currentOwner(), addressOfOwner(list));
    }
    defineAs(value, list);
}

void RecordListEmitter::generateCheckRecordListOwner(const ValueContext& value)
{
    Condition isOwner(m_out.equal(m_out.load64(addressOfOwner(listOf(value))), currentOwner()));
    emitter<ThrowEmitter>().requireOrCrash(value, isOwner, std::nullopt, ProofSource::OtherOperation);
}

void RecordListEmitter::generateCountRecords(const ValueContext& value)
{
    Pointer storage = loadField<Pointer>(listOf(value), m_heaps.RecordList_storage);
    Integer size = sizeOf(storage);
    if (value->mayBeShared() && !isX86_64())
        emitter<BarrierEmitter>().fenceAfterSubscription();
    Operand count = emitter<ConversionEmitter>().inRepresentation(value, recordsIn(size, strideOf(value)), typeOf(value.id()), value.representation());
    if (value->mayBeShared() && !count.value->isConstant())
        m_storagesOfCounts.set(count.value, storage.value());
    define(value, count);
}

void RecordListEmitter::generateHasRecordsInPlace(const ValueContext& value)
{
    defineAs(value, notEqual(sizeOf(loadField<Pointer>(listOf(value), m_heaps.RecordList_storage)), integer(RecordList::sizeWhenSpilled)));
}

void RecordListEmitter::generateGetRecordListLength(const ValueContext& value)
{
    CellPointer list = listOf(value);
    Integer count = countOf(value);
    Integer size = sizeOf(loadField<Pointer>(list, m_heaps.RecordList_storage));
    defineAs(value, either<Integer>(notEqual(size, integer(RecordList::sizeWhenSpilled)), [&] { return count; }, [&] {
        return callOperation<Integer>(value, RuntimeOperation::GetSpilledRecordListLength, { list }, { .isOnRarePath = true });
    }));
}

void RecordListEmitter::generateGetRecordWord(const ValueContext& value)
{
    CellPointer list = listOf(value);
    Integer count = countOf(value);
    ValueID key = value->propertyOperand();
    LValue counted = m_storagesOfCounts.get(get(value->countOperand()).value);
    Pointer storage = counted ? Pointer(counted) : loadField<Pointer>(list, m_heaps.RecordList_storage);
    bool countMayBeOfOtherStorage = value->mayBeShared() && !counted;
    if (value->isKnownInside() && !countMayBeOfOtherStorage) {
        define(value, Boxed(m_out.load64(addressOfWord(storage, mul(indexInside(value, storage), integer(strideOf(value))), value->index()))));
        ensureStillAliveHere(list);
        return;
    }

    LBasicBlock isOutside = newBlock();
    ScopeFork fork = m_out.forkScope();
    Join<Boxed> join(m_out);

    Integer index = key ? indexOrElse(value, isOutside) : sub(count, integer(1));
    bool keyIsInteger = !isOutside->numberOfIncomingEdges();
    if (!value->isKnownInside())
        branchUnless(key ? below(index, count) : isNotZero(count), isOutside);
    // Nothing keeps the load of the storage behind the one that gave the count, and another thread may have appended in between.
    if (countMayBeOfOtherStorage)
        branchUnless(below(index, recordsIn(sizeOf(storage), strideOf(value))), isOutside);
    join.add(Boxed(m_out.load64(addressOfWord(storage, mul(index, integer(strideOf(value))), value->index()))));

    m_out.appendTo(isOutside);
    if (keyIsInteger && !value->maySpill() && !countMayBeOfOtherStorage)
        join.add(undefined());
    else
        join.add(callOperation<Boxed>(value, RuntimeOperation::GetRecordWord, { list, key ? box(value, key) : boxedConstant(JSValue()), low32(count), word32(strideOf(value)), word32(value->index()) }, { .isOnRarePath = true }));
    define(value, join.finishBehind(fork));
    ensureStillAliveHere(list);
}

void RecordListEmitter::generatePutRecord(const ValueContext& value)
{
    CellPointer list = listOf(value);
    Words words = wordsOf(value);
    LBasicBlock isOutside = newBlock();
    LBasicBlock continuation = newBlock();

    Integer index = indexOrElse(value, isOutside);
    Pointer storage = loadField<Pointer>(list, m_heaps.RecordList_storage);
    branchUnless(below(index, recordsIn(sizeOf(storage), words.size())), isOutside);
    storeWords(storage, mul(index, integer(words.size())), words);
    barrierAfterWords(value, list, words);
    m_out.jump(continuation);

    m_out.appendTo(isOutside);
    callPut(value, list, box(value, value->propertyOperand()), words, true);
    m_out.jump(continuation);
    m_out.appendTo(continuation);
}

void RecordListEmitter::generateOverwriteRecord(const ValueContext& value)
{
    CellPointer list = listOf(value);
    Words words = wordsOf(value);
    Pointer storage = loadField<Pointer>(list, m_heaps.RecordList_storage);
    storeWords(storage, mul(indexInside(value, storage), integer(words.size())), words);
    barrierAfterWords(value, list, words);
    ensureStillAliveHere(list);
}

void RecordListEmitter::generateAppendRecord(const ValueContext& value)
{
    CellPointer list = listOf(value);
    Words words = wordsOf(value);
    if (value->mayBeShared())
        return defineAs(value, callPut(value, list, boxedConstant(JSValue()), words, false));

    LBasicBlock isFull = newBlock();
    Join<Integer> join(m_out);
    Pointer storage = loadField<Pointer>(list, m_heaps.RecordList_storage);
    Integer size = sizeOf(storage);
    Integer newSize = add(size, integer(words.size()));
    static_assert(RecordList::wordsOfOwner == 1);
    branchUnless(below(low32(newSize), loadField<Word32>(storage, m_heaps.RecordList_capacity)), isFull);
    storeWords(storage, size, words);
    m_out.store32(low32(newSize).value(), m_out.address(storage.value(), m_heaps.RecordList_size));
    barrierAfterWords(value, list, words);
    join.add(recordsIn(newSize, words.size()));

    m_out.appendTo(isFull);
    join.add(callPut(value, list, boxedConstant(JSValue()), words, true));
    defineAs(value, join.finish());
}

void RecordListEmitter::generateRemoveRecords(const ValueContext& value)
{
    CellPointer list = listOf(value);
    auto call = [&](RecordList::Removal removal) {
        callVoidOperation(value, RuntimeOperation::RemoveRecords, { list, word32(static_cast<uint32_t>(removal)) }, { .isOnRarePath = removal == RecordList::Removal::Last });
    };
    if (value->removesAll()) {
        if (value->maySpill())
            return call(RecordList::Removal::AllElements);
        for (unsigned field = 0; field < strideOf(value); ++field) {
            if (typeOfField(value->recordLayout(), field).hasCells())
                return call(RecordList::Removal::Everything);
        }
        m_out.store32(m_out.int32Zero, m_out.address(loadField<Pointer>(list, m_heaps.RecordList_storage).value(), m_heaps.RecordList_size));
        return;
    }

    LBasicBlock holdsNone = newBlock();
    LBasicBlock continuation = newBlock();
    Pointer storage = loadField<Pointer>(list, m_heaps.RecordList_storage);
    Integer size = sizeOf(storage);
    int stride = strideOf(value);
    branchUnless(aboveOrEqual(size, integer(stride)), holdsNone);
    // The marker may see the size of the next append before its words.
    for (int field = 0; field < stride; ++field) {
        if (typeOfField(value->recordLayout(), field).hasCells())
            m_out.store64(m_out.int64Zero, addressOfWord(storage, size, field - stride));
    }
    m_out.store32(low32(sub(size, integer(stride))).value(), m_out.address(storage.value(), m_heaps.RecordList_size));
    m_out.jump(continuation);

    m_out.appendTo(holdsNone);
    if (value->maySpill())
        call(RecordList::Removal::Last);
    m_out.jump(continuation);
    m_out.appendTo(continuation);
}

void RecordListEmitter::generatePrefetchField(const ValueContext& value)
{
#if CPU(X86_64)
    // A record that goes in asks for the cell of the list, and one that is about to come out for its storage.
    const Operation& word = operationAt(definitionOf(value->valueOperand()));
    bool comesOut = word.opcode == Opcode::GetRecordWord;
    Type holder = comesOut ? typeOfField(word.recordLayout(), word.index()) : typeOf(value->valueOperand());
    bool mayBeNullish = comesOut || holder.primitives;
    holder.primitives &= ~(Primitive::UndefinedOrNull | (comesOut ? Primitive::Absent : 0));
    if (holder.primitives || !holder.hasOnlyLayouts() || types().listOf(holder.layouts).size() != 1)
        return;
    LayoutID layout = types().listOf(holder.layouts)[0];
    std::optional<FieldIndex> field = m_program.at(layout).findField(value->key());
    if (!field)
        return;
    const PlacedSlot& slot = generator().plan().slot(layout, *field);
    if (slot.storage != SlotStorage::Inline || (slot.representation != SlotRepresentation::JSValue && slot.representation != SlotRepresentation::Cell && slot.representation != SlotRepresentation::Cell32))
        return;

    Machine::DeclaredAccessesSuspension suspension(m_out);
    LBasicBlock continuation = newBlock();
    ScopeFork fork = m_out.forkScope();
    Boxed object = box(value, value->valueOperand());
    if (mayBeNullish)
        branchUnless(isCell(object), continuation);
    LValue address = emitter<SlotEmitter>().load(m_out.address(m_heaps.RecordList_words, object.value(), slot.offset), slot.representation).value;
    if (comesOut) {
        branchUnless(Condition(m_out.above(address, m_out.constInt64(JSValue::ValueUndefined))), continuation);
        address = m_out.add(loadField<Pointer>(CellPointer(address), m_heaps.RecordList_storage).value(), m_out.constInt64(Butterfly::offsetOfPublicLength()));
    }
    Machine::PatchOperation* prefetch = m_out.patchpoint(Machine::Void);
    prefetch->effects = Machine::Effects::none();
    prefetch->effects.writesLocalState = true;
    prefetch->appendSomeRegister(address);
    prefetch->setRunsWithoutFrame(true);
    prefetch->setGenerator([](CCallHelpers& jit, const Machine::PatchParameters& params) {
        for (int32_t offset : { 0, 64 })
            jit.prefetch(CCallHelpers::Address(params[0].gpr(), offset));
    });
    m_out.jump(continuation);
    m_out.appendToJoin(continuation, fork);
#else
    UNUSED_PARAM(value);
#endif
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
