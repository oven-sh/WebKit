/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTSchemaRuntimeOperations.h"

#if ENABLE(AOT)

#include "AOTFieldTable.h"
#include "AOTInstance.h"
#include "AOTObject.h"
#include "AOTOperationArguments.h"
#include "AOTOperationData.h"
#include "AOTState.h"
#include "JSArray.h"
#include "JSCJSValueInlines.h"
#include "JSCellInlines.h"

namespace JSC { namespace AOT {

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

static constexpr ptrdiff_t bytesPerCacheLine = 64;

static ALWAYS_INLINE void prefetchLines(const void* start, unsigned lines)
{
    const uint8_t* line = static_cast<const uint8_t*>(start);
    __builtin_prefetch(line);
    while (--lines) [[unlikely]] {
        line += bytesPerCacheLine;
        __builtin_prefetch(line);
    }
}

alignas(16) static constexpr uint64_t wordsOfNoCell[2] { };

static ALWAYS_INLINE const JSCell* noCell() { return reinterpret_cast<const JSCell*>(wordsOfNoCell); }

static ALWAYS_INLINE const JSCell* elementAt(const JSCell* cell, uint64_t position)
{
    if (cell->type() != ArrayType || (cell->indexingType() & IndexingShapeMask) != ContiguousShape)
        return noCell();
    Butterfly* butterfly = const_cast<JSObject*>(uncheckedDowncast<JSObject>(cell))->butterfly();
    if (position >= butterfly->publicLength())
        return noCell();
    JSValue value = butterfly->contiguous().atUnsafe(position).get();
    return value && value.isCell() ? value.asCell() : noCell();
}

static_assert(!static_cast<unsigned>(FieldTableEntry::Form::InlineValue));

static ALWAYS_INLINE void prefetchFields(const JSCell* cell, std::span<const PrefetchRequest::Step> steps, const JSCell** row, const uint32_t* entries, uintptr_t cageBase)
{
    if (!isCompiledObject(cell)) {
        for (const PrefetchRequest::Step& field : steps) {
            if (field.step.slotOrCount != PrefetchStep::noSlot)
                row[field.step.slotOrCount] = noCell();
        }
        return;
    }
    const uint8_t* words = reinterpret_cast<const uint8_t*>(cell);
    const uint32_t* entriesOfShape = entries + entries[static_cast<int32_t>(uncheckedDowncast<Object>(cell)->shapeWord())];
    for (const PrefetchRequest::Step& field : steps) {
        uint32_t entry = entriesOfShape[field.name];
        uint32_t place = entry ^ (field.name << FieldTableEntry::nameShift | static_cast<uint32_t>(FieldTableEntry::Form::InlineNarrowCell) << FieldTableEntry::formShift);
        const JSCell* found;
        if (place <= FieldTableEntry::maxOperand) [[likely]] {
            uint32_t word = *reinterpret_cast<const uint32_t*>(words + place * sizeof(uint32_t));
            found = word > undefinedCell32 ? MarkedBlockCage::decode(cageBase, word) : noCell();
        } else if (uint32_t widePlace = entry ^ field.name << FieldTableEntry::nameShift; widePlace <= FieldTableEntry::maxOperand && field.name) {
            JSValue value = JSValue::decode(*reinterpret_cast<const EncodedJSValue*>(words + widePlace * sizeof(EncodedJSValue)));
            found = value && value.isCell() ? value.asCell() : noCell();
        } else
            found = noCell();
        if (field.step.slotOrCount != PrefetchStep::noSlot)
            row[field.step.slotOrCount] = found;
        prefetchLines(found, field.step.linesOrDistance);
    }
}

// Each call opens the strings whose cells an earlier call has asked for.
template<bool withThreads>
static NEVER_INLINE void prefetchCharactersOfElements(State::PrefetchingLoop& tag, JSCell* array, uint64_t position, uint32_t request)
{
    constexpr uint64_t distanceOfCharacters = PrefetchStep::turnsOfMergePerRequest + 8;
    constexpr uint64_t distanceOfCells = PrefetchStep::turnsOfMergePerRequest;
    constexpr uint64_t minLength = 16384; // The strings of a shorter list stay in the cache.
    std::array<EncodedJSValue, withThreads ? distanceOfCharacters + distanceOfCells : 0> copy;
    uint64_t startOfCopy = 0;
    size_t sizeOfCopy = 0;
    auto willRead = [&](uint64_t start, size_t count) ALWAYS_INLINE_LAMBDA {
        if constexpr (withThreads) {
            startOfCopy = start;
            sizeOfCopy = uncheckedDowncast<JSObject>(array)->tryCopyContiguousElementsWithoutLock(start, std::span { copy }.first(count));
        }
        return start;
    };
    auto cellAt = [&](uint64_t index) ALWAYS_INLINE_LAMBDA {
        if constexpr (withThreads) {
            JSValue value = index - startOfCopy < sizeOfCopy ? JSValue::decode(copy[index - startOfCopy]) : JSValue();
            return value && value.isCell() ? value.asCell() : noCell();
        } else
            return elementAt(array, index);
    };
    if (array->type() != ArrayType || position > std::numeric_limits<int32_t>::max() || !cellAt(willRead(std::max(position, minLength), 1))->isString())
        return;
    uint64_t end = position + distanceOfCharacters;
    bool goesOn = tag.array == array && tag.request == request && tag.nextPosition - position <= distanceOfCharacters;
    uint64_t start = goesOn ? tag.nextPosition : position;
    for (uint64_t index = willRead(start, end - start + distanceOfCells); index < end; ++index) {
        __builtin_prefetch(cellAt(index + distanceOfCells));
        const JSCell* cell = cellAt(index);
        if (!cell->isString())
            continue;
        auto* string = static_cast<const JSString*>(cell);
        if (!string->isSubstring()) {
            prefetchLines(string->tryGetValueImpl(), 1);
            continue;
        }
        auto* substring = static_cast<const JSRopeString*>(string);
        const StringImpl* base = substring->substringBase()->tryGetValueImpl();
        size_t offset = substring->substringOffset();
        auto* characters = base->is8Bit() ? reinterpret_cast<const uint8_t*>(base->span8().data() + offset) : reinterpret_cast<const uint8_t*>(base->span16().data() + offset);
        __builtin_prefetch(characters);
        __builtin_prefetch(characters + bytesPerCacheLine / 2);
    }
    tag = { array, request, end };
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTPrefetchElements, uint64_t, (JSCell* array, uint64_t position, uint32_t request, void* pointer))
{
    using Rows = State::PrefetchedRows;
    Instance* instance = static_cast<Instance*>(pointer);
    State& state = *instance->state;
    const auto& requested = requestAt<PrefetchRequest>(instance, request);
    if (PrefetchStep first = requested.steps[0].step; first.kind == PrefetchStep::Kind::Characters) {
        State::PrefetchingLoop& tag = state.prefetchingLoops[first.slotOrCount];
        if (threadsEnabled()) [[unlikely]]
            prefetchCharactersOfElements<true>(tag, array, position, request);
        else
            prefetchCharactersOfElements<false>(tag, array, position, request);
        return 0;
    }
    unsigned loop = request / sizeof(uint32_t) % State::maxPrefetchingLoops;
    State::PrefetchingLoop& tag = state.prefetchingLoops[loop];
    if (!state.prefetchedRows) [[unlikely]]
        state.prefetchedRows = makeUniqueWithoutFastMallocCheck<std::array<Rows, State::maxPrefetchingLoops>>();
    Rows& rows = (*state.prefetchedRows)[loop];
    if (tag.array != array || tag.request != request || tag.nextPosition != position) [[unlikely]] {
        tag.array = array;
        tag.request = request;
        for (auto& row : rows)
            row.fill(noCell());
    }
    tag.nextPosition = position + 1;
    const uint32_t* entries = instance->image.fieldTableEntries;
    const uintptr_t cageBase = instance->cellCageBase;
    const JSCell** row = nullptr;
    const PrefetchRequest::Step* end = requested.steps + requested.count;
    for (const PrefetchRequest::Step* current = requested.steps; current != end; ++current) {
        PrefetchStep step = current->step;
        switch (step.kind) {
        case PrefetchStep::Kind::Fields:
            prefetchFields(row[step.parent], unsafeMakeSpan(current + 1, step.slotOrCount), row, entries, cageBase);
            current += step.slotOrCount;
            break;
        case PrefetchStep::Kind::Field:
        case PrefetchStep::Kind::Characters:
            RELEASE_ASSERT_NOT_REACHED();
        case PrefetchStep::Kind::Row:
            row = rows[(position + step.linesOrDistance) % PrefetchStep::maxRows].data();
            break;
        case PrefetchStep::Kind::Element: {
            row = rows[(position + step.slotOrCount) % PrefetchStep::maxRows].data();
            const JSCell* element = elementAt(array, position + step.slotOrCount);
            row[0] = element;
            prefetchLines(element, step.linesOrDistance);
            break;
        }
        case PrefetchStep::Kind::FirstElement:
        case PrefetchStep::Kind::SecondElement: {
            const JSCell* element = elementAt(row[step.parent], step.kind == PrefetchStep::Kind::SecondElement);
            row[step.slotOrCount] = element;
            prefetchLines(element, step.linesOrDistance);
            break;
        }
        case PrefetchStep::Kind::Storage:
            if (const JSCell* parent = row[step.parent]; parent->type() == ArrayType)
                prefetchLines(reinterpret_cast<const uint8_t*>(const_cast<JSObject*>(uncheckedDowncast<JSObject>(parent))->butterfly()) - sizeof(IndexingHeader), step.linesOrDistance);
            break;
        }
    }
    return 0;
}

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
