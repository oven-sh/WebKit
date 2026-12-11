/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTRecordList.h"

#if ENABLE(AOT)

#include "AOTAllocationCounts.h"
#include "AOTInstance.h"
#include "AOTOperationScope.h"
#include "AOTSchemaRuntimeOperations.h"
#include "GCDeferralContextInlines.h"
#include "JSArrayInlines.h"
#include "JSCInlines.h"

namespace JSC { namespace AOT { namespace RecordList {

static std::span<EncodedJSValue> wordsOf(Butterfly* storage)
{
    return unsafeMakeSpan(storage->indexingPayload<EncodedJSValue>(), storage->vectorLength());
}

static JSArray* spilledRecordsOf(JSCell* list)
{
    Butterfly* storage = asArray(list)->butterfly();
    // A list of numbers may hold one word too, but it has room for more.
    return storage->publicLength() == sizeWhenSpilled && storage->vectorLength() == sizeWhenSpilled + wordsOfOwner ? asArray(JSValue::decode(wordsOf(storage)[0])) : nullptr;
}

static std::optional<uint32_t> indexOf(JSValue key)
{
    if (!key.isNumber() || !(key.asNumber() >= 0 && key.asNumber() <= MAX_ARRAY_INDEX) || key.asNumber() != std::trunc(key.asNumber()))
        return std::nullopt;
    return static_cast<uint32_t>(key.asNumber());
}

static Identifier nameOfKey(VM& vm, JSValue key)
{
    RELEASE_ASSERT(key.isNumber() || key.isUndefined());
    return key.isNumber() ? Identifier::from(vm, key.asNumber()) : vm.propertyNames->undefinedKeyword;
}

// The old storage stays as it is, for the marker and for readers on other threads.
static bool tryReplaceStorage(VM& vm, GCDeferralContext& deferralContext, JSArray* list, std::span<const EncodedJSValue> words, unsigned capacity)
{
    Butterfly* storage = Butterfly::tryCreateUninitialized(vm, list, 0, 0, true, capacity * sizeof(EncodedJSValue), &deferralContext);
    if (!storage) [[unlikely]]
        return false;
    storage->setVectorLength(capacity);
    storage->setPublicLength(words.size());
    memcpySpan(wordsOf(storage), words);
    zeroSpan(wordsOf(storage).subspan(words.size()));
    wordsOf(storage).back() = wordsOf(list->butterfly()).back();
    WTF::storeStoreFence();
    list->setButterfly(vm, storage);
    return true;
}

static JSArray* tryBox(JSGlobalObject* globalObject, std::span<const EncodedJSValue> words, unsigned capacity)
{
    VM& vm = globalObject->vm();
    JSArray* array = JSArray::tryCreate(vm, globalObject->originalArrayStructureForIndexingType(ArrayWithContiguous), words.size(), capacity);
    for (size_t index = 0; array && index < words.size(); ++index)
        array->butterfly()->contiguous().at(array, index).set(vm, array, JSValue::decode(words[index]));
    return array;
}

// Zero if there is no memory, and otherwise the new length.
static size_t tryPutInPlace(VM& vm, JSArray* list, std::optional<uint32_t> index, std::span<const EncodedJSValue> record)
{
    GCDeferralContext deferralContext(vm);
    CellLocker locker { list };
    size_t size = list->butterfly()->publicLength();
    size_t start = index ? *index * record.size() : size;
    size_t end = start + record.size();
    if (end + wordsOfOwner > list->butterfly()->vectorLength()) {
        if (end + wordsOfOwner > MAX_STORAGE_VECTOR_LENGTH) [[unlikely]]
            return 0;
        static constexpr size_t fewestWordsOutsideCell = 24;
        size_t capacity = std::clamp<size_t>(std::max(2 * size, fewestWordsOutsideCell) + wordsOfOwner, end + wordsOfOwner, MAX_STORAGE_VECTOR_LENGTH);
        if (!tryReplaceStorage(vm, deferralContext, list, wordsOf(list->butterfly()).first(size), Butterfly::optimalContiguousVectorLength(static_cast<size_t>(0), capacity))) [[unlikely]]
            return 0;
    }
    Butterfly* storage = list->butterfly();
    for (size_t word = std::min(size, start); word < end; ++word)
        storage->contiguous().atUnsafe(word).setWithoutWriteBarrier(word < start ? jsUndefined() : JSValue::decode(record[word - start]));
    WTF::storeStoreFence();
    storage->setPublicLength(std::max(size, end));
    for (EncodedJSValue word : record)
        vm.writeBarrier(list, JSValue::decode(word));
    return std::max(size, end) / record.size();
}

} // namespace RecordList

JSC_DEFINE_JIT_OPERATION(operationAOTNewRecordList, JSCell*, (Instance* instance, uint32_t numberOfWords))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTNewRecordList);
    JSArray* list = RecordList::tryBox(globalObject, { }, numberOfWords);
    if (!list) [[unlikely]]
        throwOutOfMemoryError(globalObject, scope);
    OPERATION_RETURN(scope, list);
}

// Without a key it reads the last record.
JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTGetRecordWord, EncodedJSValue, (Instance* instance, JSCell* list, EncodedJSValue encodedKey, uint32_t count, uint32_t stride, uint32_t word))
{
    VM& vm = *instance->vm;
    LeafOperationScope leaf(vm);
    JSArray* spilled = RecordList::spilledRecordsOf(list);
    JSValue key = JSValue::decode(encodedKey);
    std::optional<uint32_t> index = RecordList::indexOf(key ? key : jsNumber((spilled ? spilled->length() : count) - 1.0));
    if (!spilled) {
        Butterfly* storage = asArray(list)->butterfly();
        RELEASE_ASSERT(count <= storage->publicLength() / stride);
        return index && *index < count ? RecordList::wordsOf(storage)[*index * stride + word] : encodedJSUndefined();
    }

    JSValue record = index ? spilled->getDirectIndex(instance->globalObject, *index) : key ? spilled->getDirect(vm, RecordList::nameOfKey(vm, key)) : JSValue();
    return record ? RecordList::wordsOf(asArray(record)->butterfly())[word] : encodedJSUndefined();
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTGetSpilledRecordListLength, size_t, (Instance* instance, JSCell* list))
{
    LeafOperationScope leaf(*instance->vm);
    return RecordList::spilledRecordsOf(list)->length();
}

// Without a key it appends. Only that is done to a list that other threads can reach, so such a list never spills.
JSC_DEFINE_JIT_OPERATION(operationAOTPutRecord, size_t, (Instance* instance, JSCell* cell, EncodedJSValue encodedKey, uint32_t stride, const EncodedJSValue* values))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTPutRecord);
    JSArray* list = asArray(cell);
    RELEASE_ASSERT(list->indexingMode() == ArrayWithContiguous);
    std::span<const EncodedJSValue> record = unsafeMakeSpan(values, stride);
    JSValue key = JSValue::decode(encodedKey);
    std::optional<uint32_t> index = key ? RecordList::indexOf(key) : std::nullopt;
    auto requireMemory = [&](auto result) {
        if (!result) [[unlikely]]
            throwOutOfMemoryError(globalObject, scope);
        return result;
    };

    JSArray* spilled = RecordList::spilledRecordsOf(list);
    if (!spilled) {
        unsigned count = list->butterfly()->publicLength() / stride;
        if (!key || (index && (*index < MIN_SPARSE_ARRAY_INDEX || isDenseEnoughForVector(*index, count)) && *index < (MAX_STORAGE_VECTOR_LENGTH - RecordList::wordsOfOwner) / stride))
            OPERATION_RETURN(scope, requireMemory(RecordList::tryPutInPlace(vm, list, index, record)));

        spilled = constructEmptyArray(globalObject, nullptr);
        OPERATION_RETURN_IF_EXCEPTION(scope, 0);
        for (unsigned moved = 0; moved < count; ++moved) {
            JSArray* boxed = requireMemory(RecordList::tryBox(globalObject, RecordList::wordsOf(list->butterfly()).subspan(moved * stride, stride), stride));
            OPERATION_RETURN_IF_EXCEPTION(scope, 0);
            spilled->putDirectIndex(globalObject, moved, boxed);
            OPERATION_RETURN_IF_EXCEPTION(scope, 0);
        }
        GCDeferralContext deferralContext(vm);
        EncodedJSValue word = JSValue::encode(spilled);
        requireMemory(RecordList::tryReplaceStorage(vm, deferralContext, list, singleElementSpan(word), RecordList::sizeWhenSpilled + RecordList::wordsOfOwner));
        OPERATION_RETURN_IF_EXCEPTION(scope, 0);
    }

    JSArray* boxed = requireMemory(RecordList::tryBox(globalObject, record, stride));
    OPERATION_RETURN_IF_EXCEPTION(scope, 0);
    if (!key)
        spilled->push(globalObject, boxed);
    else if (index)
        spilled->putDirectIndex(globalObject, *index, boxed);
    else
        spilled->putDirect(vm, RecordList::nameOfKey(vm, key), boxed);
    OPERATION_RETURN(scope, spilled->length());
}

JSC_DEFINE_JIT_OPERATION(operationAOTRemoveRecords, void, (Instance* instance, JSCell* list, uint32_t removal))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTRemoveRecords);
    bool removesAll = static_cast<RecordList::Removal>(removal) != RecordList::Removal::Last;
    if (JSArray* spilled = RecordList::spilledRecordsOf(list); spilled && static_cast<RecordList::Removal>(removal) != RecordList::Removal::Everything)
        spilled->setLength(globalObject, removesAll || !spilled->length() ? 0 : spilled->length() - 1);
    else if (removesAll) {
        Butterfly* storage = asArray(list)->butterfly();
        gcSafeZeroMemory(RecordList::wordsOf(storage).data(), storage->publicLength() * sizeof(EncodedJSValue));
        storage->setPublicLength(0);
    }
    OPERATION_RETURN(scope);
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
