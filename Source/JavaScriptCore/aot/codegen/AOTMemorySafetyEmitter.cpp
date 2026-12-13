/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTMemorySafetyEmitter.h"

#if ENABLE(AOT)

#include "AOTCellFormat.h"
#include "AOTGuessedAccessEmitter.h"
#include "AOTInstance.h"
#include "AOTRuntimeCallEmitter.h"
#include "AOTShapeTestEmitter.h"
#include "AllowMacroScratchRegisterUsage.h"
#include "ArrayBuffer.h"
#include "Butterfly.h"
#include "JSArrayBufferView.h"
#include <ranges>

namespace JSC { namespace AOT { namespace Typed {

MemorySafetyEmitter::MemorySafetyEmitter(CodeGenerator& generator)
    : OperationEmitter(generator)
{
}

LValue MemorySafetyEmitter::read(Machine::Opcode opcode, Machine::Type type, LValue base, const Machine::AbstractHeap& field)
{
    m_reads.append(m_out.loadForGuard(opcode, type, base, field));
    return m_reads.last();
}

void MemorySafetyEmitter::add(Site site, LValue condition, LValue sufficientCondition, NOESCAPE const Invocable<Machine::PatchOperation*()> auto& appendCheck)
{
    Machine::PatchOperation* check = appendCheck();
    if (check->hasNoPosition())
        return;
    check->effects = Machine::Effects::none();
    // A patch that exits sideways counts as a call, which no vector may live across.
    (check->opcode() == Machine::Check ? check->effects.exitsSideways : check->effects.writesLocalState) = true;
    check->setRunsWithoutFrame(true);
    m_guards.append({ check->owner(), check->indexInBlock(), condition, check, sufficientCondition });
    m_sites.append(site);
}

// `tested` implies `condition`, and is cheaper to run.
void MemorySafetyEmitter::require(MemoryGuardKind kind, LValue condition, LValue sufficientCondition, LValue tested)
{
    add({ kind }, condition, sufficientCondition, [&] { return m_out.check(m_out.isZero32(tested ? tested : condition)); });
}

void MemorySafetyEmitter::assume(LValue condition)
{
    m_guards.append({ m_out.m_block, m_out.m_block->size(), condition });
    m_sites.append({ });
}

// Cells

bool MemorySafetyEmitter::isIn(const Machine::Access& access, const Machine::AbstractHeap& heap) const
{
    return m_heaps.tree().isSameOrAbove(heap.index(), access.heap);
}

auto MemorySafetyEmitter::typesThatHaveField(const Machine::Access& access) const -> std::optional<CellTypes>
{
    auto isOneOf = [&](const auto&... heaps) { return (isIn(access, heaps) || ...); };
    auto only = [](JSType type) { return CellTypes { type, type }; };
    const AOTHeaps& heaps = m_heaps;
    if (isOneOf(heaps.JSArrayBufferView_length, heaps.JSArrayBufferView_vector, heaps.JSArrayBufferView_mode, heaps.JSArrayBufferView_byteOffset, heaps.JSArrayBufferView_sharingOfMemory))
        return CellTypes { static_cast<JSType>(FirstTypedArrayType), static_cast<JSType>(LastTypedArrayType) };
    if (isOneOf(heaps.JSRopeString_fiber0, heaps.JSRopeString_fiber1, heaps.JSRopeString_fiber2))
        return only(StringType);
    if (isOneOf(heaps.JSArrayBuffer_impl))
        return only(ArrayBufferType);
    if (isOneOf(heaps.JSMap_storage))
        return only(JSMapType);
    if (isOneOf(heaps.JSSet_storage))
        return only(JSSetType);
    if (isOneOf(heaps.JSPromise_packed, heaps.JSPromise_slot))
        return only(JSPromiseType);
    if (isOneOf(heaps.RegExpObject_regExpAndFlags, heaps.RegExpObject_lastIndex))
        return only(RegExpObjectType);
    if (isOneOf(heaps.DateInstance_internalNumber, heaps.DateInstance_cachedGregorianDateTime, heaps.DateInstance_cachedGregorianDateTimeUTC))
        return only(JSDateType);
    if (isOneOf(heaps.JSBigInt_length))
        return only(HeapBigIntType);
    return std::nullopt;
}

// Emitters take a box as a pointer ahead of their own test of it, so the guard stands where the pointer is followed.
void MemorySafetyEmitter::guardPointer(LValue pointer)
{
    if (m_boxesTakenAsPointers.contains(pointer))
        guardUnboxing(Boxed(pointer), Representation::Cell);
}

void MemorySafetyEmitter::guardCellType(LValue cell, CellTypes types)
{
    guardPointer(cell);
    LValue type = read(Machine::Load8Z, Machine::Int32, cell, m_heaps.JSCell_typeInfoType);
    LValue first = m_out.constInt32(types.first);
    require(MemoryGuardKind::CellType, types.first == types.last ? m_out.equal(type, first) : m_out.below(m_out.sub(type, first), m_out.constInt32(types.last - types.first + 1)));
}

void MemorySafetyEmitter::guardShape(CellPointer cell, LayoutSetID layouts)
{
    ShapeTestEmitter& shapes = emitter<ShapeTestEmitter>();
    Machine::DeclaredAccessesSuspension suspension(m_out);
    guardPointer(cell.value());
    Word32 word(read(Machine::Load, Machine::Int32, cell.value(), m_heaps.AOTObject_shapeNumber));
    Condition condition = shapes.isWordOfShapeIn(bitOr(word, word32(static_cast<int32_t>(shapeWordIsUnmarked))), layouts);
    require(MemoryGuardKind::Shape, condition.value(), nullptr, shapes.mayBearMark(layouts) ? nullptr : shapes.isWordOfShapeIn(word, layouts).value());
}

void MemorySafetyEmitter::beginOperation(const ValueContext& value)
{
    m_operationsBegun += m_operations.isEmpty();
    m_operations.append(&value);
    for (uint32_t index = 0; index < value->numberOfOperands(); ++index) {
        ValueID operand = value->operand(index);
        if (!operand || m_code.isConstant(operand) || representationOf(operand) != Representation::Cell || !generator().isGenerated(operand))
            continue;
        // A box becomes a value of this representation only past a guard: see endOperation().
        if (LValue cell = generator().wordOf(operand); !generator().keepsValuesInHeapFrame() && cell->type() == Machine::Int64)
            assume(isCell(Boxed(cell)).value());
        if (operandInfoOf(value.opcode(), index).kind == OperandKind::String)
            guardCellType(in<CellPointer>(operand).value(), { StringType, StringType });
    }

    // These stand in front of loops, where the guard that the accesses need costs least.
    if (value.opcode() == Opcode::GetTypedArrayLength || value.opcode() == Opcode::GetTypedArrayVector) {
        const BuiltinClass* only = onlyClassOf(typeOf(value->viewOperand()));
        if (TypedArrayType kind = only ? m_program.builtins().typedArrayTypeOf(only->id) : NotTypedArray; isTypedView(kind))
            guardTypeOfView(in<CellPointer>(value->viewOperand()).value(), kind);
    }

    static constexpr OpcodeSet slotAccesses {
        Opcode::IsSlotFilled, Opcode::GetSlot, Opcode::GetSlotOrUndefined, Opcode::GetSlotGetter, Opcode::GetSlotSetter,
        Opcode::GetDeferredClosureSlot, Opcode::GetDeferredClosureSlotOrUndefined, Opcode::PutSlot, Opcode::PutSlotOrAdd,
    };
    if (slotAccesses.contains(value.opcode()) && !GuessedAccessEmitter::testsForItself(value))
        guardShape(in<CellPointer>(value->objectOperand()), value->receivers());
}

void MemorySafetyEmitter::endOperation(bool continues)
{
    const ValueContext& value = *m_operations.takeLast();
    if (continues && value.representation() == Representation::Cell && generator().isGenerated(value.id()))
        guardPointer(generator().wordOf(value.id()));
}

// What a stub or an operation of the runtime needs is not in sight. The emitter has chosen it by the type of the operand, so that type is what is guarded.
void MemorySafetyEmitter::guardArgumentOfRuntimeCall(LValue argument)
{
    if (m_operations.isEmpty() || argument->hasNoPosition() || generator().isInitializingCell())
        return;
    const ValueContext& value = *m_operations.last();
    for (uint32_t index = 0; index < value->numberOfOperands(); ++index) {
        ValueID operand = value->operand(index);
        if (!operand || m_code.isConstant(operand) || generator().wordOf(operand) != argument)
            continue;
        Type type = typeOf(operand);
        if (!RepresentationSet { Representation::Cell, Representation::JSValue }.contains(representationOf(operand)) || (!type.isString() && !type.isObject()))
            continue;
        guardUnboxing(Boxed(argument), Representation::Cell);
        if (type.isString())
            return guardCellType(argument, { StringType, StringType });
        if (const BuiltinClass* only = onlyClassOf(type); only && only->instanceTest == BuiltinInstanceTest::JSTypeEquals)
            return guardCellType(argument, { only->type, only->type == ArrayType ? DerivedArrayType : only->type });
        return require(MemoryGuardKind::CellType, m_out.aboveOrEqual(read(Machine::Load8Z, Machine::Int32, argument, m_heaps.JSCell_typeInfoType), m_out.constInt32(ObjectType)));
    }
}

const BuiltinClass* MemorySafetyEmitter::onlyClassOf(const Type& type)
{
    if (!type.isObject() || !type.hasOnlyClassObjects())
        return nullptr;
    auto parts = classPartsOf(types(), type);
    return parts.size() == 1 ? &m_program.builtins().at(parts[0].builtinClass) : nullptr;
}

void MemorySafetyEmitter::guardUnboxing(Boxed value, Representation to)
{
    if (to == Representation::Cell)
        require(MemoryGuardKind::Tag, isCell(value).value());
    else if (to == Representation::Cell32)
        require(MemoryGuardKind::Tag, logicalNot(isNumber(value)).value(), isCell(value).value());
    else if (to == Representation::Double)
        require(MemoryGuardKind::Tag, isNumber(value).value(), isInt32(value).value());
    else {
        RELEASE_ASSERT(to == Representation::Void);
        require(MemoryGuardKind::Tag, logicalNot(above(value, undefined())).value());
    }
}

// The box of a NaN that nobody has purified can be any pointer.
void MemorySafetyEmitter::guardBoxedDouble(Boxed box, bool mayBeMarker)
{
    require(MemoryGuardKind::Tag, (mayBeMarker ? logicalOr(isNumber(box), logicalNot(above(box, undefined()))) : isNumber(box)).value());
}

// Strings

void MemorySafetyEmitter::didComputeLengthOfString(CellPointer string, Word32 length)
{
    assume(m_out.greaterThanOrEqual(length.value(), m_out.constInt32(0)));
    assume(m_out.equal(length.value(), read(Machine::Load, Machine::Int32, string.value(), m_heaps.ghostLengthOfString)));
}

void MemorySafetyEmitter::didFlattenString(LValue string, LValue flat)
{
    didComputeLengthOfString(CellPointer(flat), Word32(read(Machine::Load, Machine::Int32, string, m_heaps.ghostLengthOfString)));
}

void MemorySafetyEmitter::guardPositionInString(ValueID string, Integer position, Word32 length)
{
    if (!m_code.isConstant(string) && !generator().findCarriedSubstring(string)) {
        Word32 ghostLength(read(Machine::Load, Machine::Int32, in<CellPointer>(string).value(), m_heaps.ghostLengthOfString));
        return require(MemoryGuardKind::StringBounds, below(position, zeroExtended(length)).value(), below(position, zeroExtended(ghostLength)).value());
    }
    require(MemoryGuardKind::StringBounds, below(position, zeroExtended(length)).value());
}

void MemorySafetyEmitter::guardRangeInString(Word32 start, Word32 end, Word32 length)
{
    require(MemoryGuardKind::StringBounds, belowOrEqual(end, length).value());
    require(MemoryGuardKind::StringBounds, belowOrEqual(start, end).value());
}

// Elements

void MemorySafetyEmitter::hintOwnerOfStorage(LValue storage, LValue owner, TypedArrayType type)
{
    if (!owner)
        return;
    m_hints.set(storage, Hint { { owner, type }, m_out.m_block, m_operationsBegun });
    m_storageHintedLast = storage;
}

// The address is storage + addends + constant.
auto MemorySafetyEmitter::positionOf(const Machine::Access& access, const Machine::AbstractHeap& storageField) -> Position
{
    Position position;
    position.constant = access.offset;
    auto visit = [&](this auto& visit, LValue part, unsigned depth) -> bool {
        if (Hint hint = m_hints.get(part); hint.block && (hint.block == m_out.m_block || hint.operation == m_operationsBegun))
            position.owner = hint.owner;
        else if (part->opcode() == Machine::Load && m_heaps.tree().isSameOrAbove(storageField.index(), part->heap()))
            position.owner = { part->child(0) };
        if (position.owner.cell) {
            position.storage = part;
            return true;
        }
        for (unsigned side = 0; side < 2 && depth && part->opcode() == Machine::Add; ++side) {
            if (!visit(part->child(side), depth - 1))
                continue;
            if (LValue other = part->child(1 - side); other->hasInt())
                position.constant += other->asInt();
            else
                position.addends.append(other);
            return true;
        }
        return false;
    };
    // Folding may have left nothing of the storage in the address.
    if (LValue storage = m_storageHintedLast; !visit(access.base, 6) && storage && m_hints.get(storage).block == m_out.m_block && visit(storage, 0))
        position.addends.append(m_out.sub(access.base, storage));
    return position;
}

// The first and the last element that the access touches.
Vector<LValue, 2> MemorySafetyEmitter::guardStorageAndFindIndexes(const Machine::Access& access, Position& position, LValue currentStorage, unsigned logElementSize)
{
    require(MemoryGuardKind::Storage, m_out.equal(position.storage, currentStorage));

    int64_t bytesWithinElement = (1 << logElementSize) - 1;
    LValue index = m_out.constInt64(0);
    for (LValue bytes : position.addends) {
        int64_t shift = bytes->opcode() == Machine::Shl && bytes->child(1)->hasInt() ? bytes->child(1)->asInt() & 63 : 0;
        if (shift && shift >= logElementSize)
            index = m_out.add(index, m_out.shl(bytes->child(0), m_out.constInt32(shift - logElementSize)));
        else {
            require(MemoryGuardKind::Storage, m_out.testIsZero64(bytes, m_out.constInt64(bytesWithinElement)));
            index = m_out.add(index, m_out.aShr(bytes, m_out.constInt32(logElementSize)));
        }
    }
    int64_t first = static_cast<int64_t>(position.constant) >> logElementSize;
    int64_t last = first + (((position.constant & bytesWithinElement) + access.bytes - 1) >> logElementSize);
    Vector<LValue, 2> indexes { m_out.add(index, m_out.constInt64(first)) };
    if (last != first)
        indexes.append(m_out.add(index, m_out.constInt64(last)));
    return indexes;
}

// How many elements from the vector on belong to the buffer. One that has shrunk keeps its addresses, so this is never less than the length field.
LValue MemorySafetyEmitter::extentOfView(LValue view)
{
    return read(Machine::Load, Machine::Int64, view, m_heaps.ghostExtentOfView);
}

void MemorySafetyEmitter::didComputeLengthOfView(CellPointer view, Integer length)
{
    LValue extent = extentOfView(view.value());
    assume(m_out.greaterThanOrEqual(length.value(), m_out.constInt64(0)));
    assume(m_out.lessThanOrEqual(length.value(), extent));
    assume(m_out.lessThanOrEqual(length.value(), m_out.constInt64(MAX_ARRAY_BUFFER_SIZE)));
}

void MemorySafetyEmitter::guardTypeOfView(LValue view, TypedArrayType type)
{
    guardCellType(view, { typeForTypedArrayType(type), typeForTypedArrayType(type) });
    assume(m_out.lessThanOrEqual(extentOfView(view), m_out.constInt64(MAX_ARRAY_BUFFER_SIZE >> logElementSize(type))));
}

void MemorySafetyEmitter::guardElementOfView(const Machine::Access& access)
{
    Position position = positionOf(access, m_heaps.JSArrayBufferView_vector);
    auto [view, type] = position.owner;
    if (!view)
        return m_proc.fail(Machine::FailureKind::UnguardedAccess);
    // Any view has at least as many bytes as elements.
    unsigned logSize = type == NotTypedArray ? 0 : logElementSize(type);
    if (logSize)
        guardTypeOfView(view, type);
    else
        guardCellType(view, { static_cast<JSType>(FirstTypedArrayType), static_cast<JSType>(LastTypedArrayType) });
    for (LValue index : guardStorageAndFindIndexes(access, position, read(Machine::Load, Machine::Int64, view, m_heaps.JSArrayBufferView_vector), logSize)) {
        LValue condition = m_out.bitAnd(m_out.greaterThanOrEqual(index, m_out.constInt64(0)), m_out.lessThan(index, extentOfView(view)));
        add({ MemoryGuardKind::ViewBounds, type }, condition, nullptr, [&] {
            Machine::PatchOperation* check = m_out.patchpoint(Machine::Void);
            check->appendSomeRegister(view);
            check->appendSomeRegister(index);
            check->clobber(RegisterSet::macroClobberedGPRs());
            check->numGPScratchRegisters = !isX86_64();
            return check;
        });
    }
}

void MemorySafetyEmitter::guardElementOfArray(const Machine::Access& access)
{
    Position position = positionOf(access, m_heaps.JSObject_butterfly);
    LValue array = position.owner.cell;
    if (!array)
        return m_proc.fail(Machine::FailureKind::UnguardedAccess);

    // Only an object with a butterfly has an indexing shape, so this is the test of its type too.
    LValue mode = m_out.bitAnd(read(Machine::Load8Z, Machine::Int32, array, m_heaps.JSCell_indexingTypeAndMisc), m_out.constInt32(IndexingShapeMask | (access.stored ? CopyOnWrite : 0)));
    auto is = [&](IndexingType shape) { return m_out.equal(mode, m_out.constInt32(shape)); };
    if (isIn(access, m_heaps.ArrayStorage_vector.atAnyIndex())) {
        require(MemoryGuardKind::ElementKind, m_out.bitOr(is(ArrayStorageShape), is(SlowPutArrayStorageShape)));
        position.constant -= m_heaps.ArrayStorage_vector.offset();
        for (LValue index : guardStorageAndFindIndexes(access, position, read(Machine::Load, Machine::Int64, array, m_heaps.JSObject_butterfly), 3))
            require(MemoryGuardKind::ArrayBounds, m_out.below(index, m_out.zeroExt(read(Machine::Load, Machine::Int32, position.storage, m_heaps.Butterfly_vectorLength), Machine::Int64)));
        return;
    }

    static_assert(DoubleShape == Int32Shape + 2 && ContiguousShape == Int32Shape + 4 && !(IndexingShapeMask & 1));
    LValue distance = m_out.sub(mode, m_out.constInt32(Int32Shape));
    bool isRaw = m_elementUse == ElementUse::RawNumbers || m_elementUse == ElementUse::RawWords;
    bool holdsBoxes = !isRaw && !isIn(access, m_heaps.indexedDoubleProperties.atAnyIndex());
    if (isRaw)
        require(MemoryGuardKind::ElementKind, m_out.belowOrEqual(distance, m_out.constInt32((m_elementUse == ElementUse::RawWords ? ContiguousShape : DoubleShape) - Int32Shape)));
    else
        require(MemoryGuardKind::ElementKind, holdsBoxes ? m_out.testIsZero32(distance, m_out.constInt32(~(ContiguousShape - Int32Shape))) : is(DoubleShape));
    // A part of a word leaves the tag of an int32 as it is. Over any other box it would forge a pointer.
    if (holdsBoxes && access.stored && access.bytes < sizeof(EncodedJSValue))
        require(MemoryGuardKind::ElementKind, is(Int32Shape));
    // The collector does not look into Int32 storage.
    if (holdsBoxes && access.stored && access.stored->type() == Machine::Int64)
        require(MemoryGuardKind::ElementKind, m_out.bitOr(m_out.bitOr(is(ContiguousShape), isInt32(Boxed(access.stored)).value()), m_out.isZero64(access.stored)));

    Vector<LValue, 2> indexes = guardStorageAndFindIndexes(access, position, read(Machine::Load, Machine::Int64, array, m_heaps.JSObject_butterfly), 3);
    LValue length = read(Machine::Load, Machine::Int32, position.storage, m_heaps.Butterfly_publicLength);
    LValue capacity = read(Machine::Load, Machine::Int32, position.storage, m_heaps.Butterfly_vectorLength);
    for (LValue word : { length, capacity })
        assume(m_out.belowOrEqual(word, m_out.constInt32(MAX_STORAGE_VECTOR_LENGTH)));
    // The collector does not look behind the length, where a cell would dangle by the time the array grows over it.
    bool mayStoreCell = access.stored && !access.stored->isConstant() && (m_elementUse == ElementUse::RawWords || (m_elementUse == ElementUse::Plain && holdsBoxes));
    for (LValue index : indexes) {
        LValue isBelowLength = m_out.below(index, m_out.zeroExt(length, Machine::Int64));
        if (mayStoreCell)
            require(MemoryGuardKind::ArrayBounds, isBelowLength);
        else
            require(MemoryGuardKind::ArrayBounds, m_out.below(index, m_out.zeroExt(capacity, Machine::Int64)), isBelowLength);
    }
}

void MemorySafetyEmitter::guardLengthOfArray(const Machine::Access& access)
{
    // A length that is read steers no access past a guard, so all that matters is that the word is a butterfly.
    if (access.base->opcode() == Machine::Load && m_heaps.tree().isSameOrAbove(m_heaps.JSObject_butterfly.index(), access.base->heap())) {
        LValue cell = access.base->child(0);
        LValue hasShape = m_out.testNonZero32(read(Machine::Load8Z, Machine::Int32, cell, m_heaps.JSCell_indexingTypeAndMisc), m_out.constInt32(IndexingShapeMask));
        require(MemoryGuardKind::CellType, hasShape, m_out.equal(read(Machine::Load8Z, Machine::Int32, cell, m_heaps.JSCell_typeInfoType), m_out.constInt32(ArrayType)));
    }
    // This keeps the length within the capacity, which the guards of elements count on.
    if (access.stored)
        require(MemoryGuardKind::ArrayBounds, m_out.belowOrEqual(access.stored, read(Machine::Load, Machine::Int32, access.base, m_heaps.Butterfly_vectorLength)));
}

void MemorySafetyEmitter::guardLengthOfArrayIs(Pointer butterfly, Integer length)
{
    require(MemoryGuardKind::ArrayBounds, m_out.equal(length.value(), m_out.zeroExt(read(Machine::Load, Machine::Int32, butterfly.value(), m_heaps.Butterfly_publicLength), Machine::Int64)));
}

void MemorySafetyEmitter::observe(const Machine::Access& access)
{
    if (access.stored && generator().isInitializingCell())
        return;
    guardPointer(access.base);
    if (isIn(access, m_heaps.entire(AbstractHeap::TypedArrayElements)))
        guardElementOfView(access);
    else if (isIn(access, m_heaps.elementsOfArrays))
        guardElementOfArray(access);
    else if (isIn(access, m_heaps.Butterfly_publicLength) || isIn(access, m_heaps.Butterfly_vectorLength))
        guardLengthOfArray(access);
    else if (std::optional<CellTypes> types = typesThatHaveField(access)) {
        guardCellType(access.base, *types);
        if (!access.stored && isIn(access, m_heaps.JSArrayBufferView_length))
            didComputeLengthOfView(CellPointer(access.base), Integer(read(Machine::Load, Machine::Int64, access.base, m_heaps.JSArrayBufferView_length)));
    }
}

// Checks

// It needs no frame and never returns, so it costs the code around it no register.
static void emitStopAtMemoryGuard(CCallHelpers& jit, uint32_t function, uint32_t description)
{
    AllowMacroScratchRegisterUsage allowScratch(jit);
    jit.move(CCallHelpers::TrustedImm32(function), GPRInfo::argumentGPR1);
    jit.move(CCallHelpers::TrustedImm32(description), GPRInfo::argumentGPR2);
    jit.move(instanceGPR, GPRInfo::argumentGPR0);
#if CPU(X86_64)
    jit.andPtr(CCallHelpers::TrustedImm32(-static_cast<int32_t>(stackAlignmentBytes())), CCallHelpers::stackPointerRegister);
#endif
    jit.loadPtr(CCallHelpers::Address(instanceGPR, AOT_INSTANCE_OFFSET(runtimeTable)), GPRInfo::argumentGPR3);
    jit.call(CCallHelpers::Address(GPRInfo::argumentGPR3, offsetInRuntimeTable(AOT::Entry::operationAOTStopAtMemoryGuard)), OperationPtrTag);
    jit.breakpoint();
}

static void emitGuardOfIndexInView(CCallHelpers& jit, const Machine::PatchParameters& params, unsigned logSize, uint32_t function, uint32_t description)
{
    using Address = CCallHelpers::Address;
    AllowMacroScratchRegisterUsage allowScratch(jit);
    GPRReg view = params[0].gpr();
    GPRReg index = params[1].gpr();
    GPRReg scratch = isX86_64() ? jit.scratchRegister() : params.gpScratch(0);
    CCallHelpers::Jump isNotBelowLength = jit.branch64(CCallHelpers::AboveOrEqual, index, Address(view, JSArrayBufferView::offsetOfLength()));
    CCallHelpers::Label passes = jit.label();
    // The length field of a view that tracks the length of its buffer says nothing.
    params.addLatePath([=](CCallHelpers& jit) {
        AllowMacroScratchRegisterUsage allowScratch(jit);
        isNotBelowLength.link(&jit);
        Address mode(view, JSArrayBufferView::offsetOfMode());
        CCallHelpers::JumpList fails;
        fails.append(jit.branchTest8(CCallHelpers::Zero, mode, CCallHelpers::TrustedImm32(isAutoLengthMode)));
        fails.append(jit.branchIfType(view, DataViewType));
        jit.loadPtr(Address(view, JSObject::butterflyOffset()), scratch);
        jit.loadPtr(Address(scratch, Butterfly::offsetOfArrayBuffer()), scratch);
        CCallHelpers::Jump isShared = jit.branchTest8(CCallHelpers::NonZero, mode, CCallHelpers::TrustedImm32(isGrowableSharedMode));
        jit.load64(Address(scratch, ArrayBuffer::offsetOfSizeInBytes()), scratch);
        CCallHelpers::Jump hasSize = jit.jump();
        isShared.link(&jit);
        jit.loadPtr(Address(scratch, ArrayBuffer::offsetOfShared()), scratch);
        // It only grows, so a plain load finds at least what this thread has seen.
        jit.load64(Address(scratch, SharedArrayBufferContents::offsetOfSizeInBytes()), scratch);
        hasSize.link(&jit);
        Address byteOffset(view, JSArrayBufferView::offsetOfByteOffset());
        fails.append(jit.branch64(CCallHelpers::Below, scratch, byteOffset));
        jit.neg64(scratch);
        jit.add64(byteOffset, scratch);
        jit.neg64(scratch);
        jit.urshift64(CCallHelpers::TrustedImm32(logSize), scratch);
        jit.branch64(CCallHelpers::Below, index, scratch).linkTo(passes, &jit);
        fails.link(&jit);
        emitStopAtMemoryGuard(jit, function, description);
    });
}

void MemorySafetyEmitter::finish()
{
    enum Group : uint8_t { OfViews, OfArrayStorage, OfArrayLengths, Never = Machine::TrackedField::neverWritten };
    auto field = [](const Machine::AbstractHeap& heap, Machine::Opcode load, Group group, int32_t unstableBits = 0) {
        return Machine::TrackedField { heap.index(), load, static_cast<int32_t>(heap.offset()), group, unstableBits };
    };
    const std::array fields {
        field(m_heaps.JSCell_typeInfoType, Machine::Load8Z, Never),
        field(m_heaps.AOTObject_shapeNumber, Machine::Load, Never, shapeWordIsUnmarked),
        field(m_heaps.AOTObject_shapeWord, Machine::Load, Never, shapeWordIsUnmarked),
        field(m_heaps.ghostLengthOfString, Machine::Load, Never),
        field(m_heaps.ghostExtentOfView, Machine::Load, OfViews),
        field(m_heaps.JSArrayBufferView_length, Machine::Load, OfViews),
        field(m_heaps.JSArrayBufferView_vector, Machine::Load, OfViews),
        field(m_heaps.JSCell_indexingTypeAndMisc, Machine::Load8Z, OfArrayStorage),
        field(m_heaps.JSObject_butterfly, Machine::Load, OfArrayStorage),
        field(m_heaps.Butterfly_vectorLength, Machine::Load, OfArrayStorage),
        field(m_heaps.Butterfly_publicLength, Machine::Load, OfArrayLengths),
    };
    Machine::proveGuards(m_proc, fields, m_guards.mutableSpan());

    bool keepsProvenGuards = build().options().keepsProvenGuards;
    uint32_t function = generator().unit().function.index();
    std::array<Machine::PatchGenerator*, numberOfEnumerators<MemoryGuardKind>> stops { };
    for (size_t index = 0; index < m_guards.size(); ++index) {
        const Machine::Guard& guard = m_guards[index];
        const Site& site = m_sites[index];
        if (!guard.check)
            continue;
        build().statistics().count(guard.isProven ? StatisticID::MemoryGuardsProven : StatisticID::MemoryGuardsKept);
        if (guard.isProven && !keepsProvenGuards) {
            m_out.discard(guard.check);
            continue;
        }
        m_records.totals.entriesUsed.set(static_cast<size_t>(AOT::Entry::operationAOTStopAtMemoryGuard));
        uint32_t description = static_cast<uint32_t>(site.kind) << 1 | guard.isProven;
        if (site.kind == MemoryGuardKind::ViewBounds) {
            guard.check->setGenerator([=, logSize = site.typeOfView == NotTypedArray ? 0 : logElementSize(site.typeOfView)](CCallHelpers& jit, const Machine::PatchParameters& params) {
                emitGuardOfIndexInView(jit, params, logSize, function, description);
            });
            continue;
        }
        Machine::PatchGenerator*& stop = stops[static_cast<size_t>(site.kind)];
        if (!stop || keepsProvenGuards)
            stop = m_proc.createGenerator([=](CCallHelpers& jit, const Machine::PatchParameters&) { emitStopAtMemoryGuard(jit, function, description); });
        guard.check->setGenerator(stop);
        guard.check->setSharesLatePath(true);
    }
    for (LValue load : m_reads | std::views::reverse) {
        if (!load->useCount())
            m_out.discard(load);
        else
            RELEASE_ASSERT(load->heap() != m_heaps.ghostExtentOfView.index() && load->heap() != m_heaps.ghostLengthOfString.index());
    }
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
