/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTSchemaRuntimeOperations.h"

#if ENABLE(AOT)

#include "AOTCompactTable.h"
#include "AOTInstance.h"
#include "AOTOperationArguments.h"
#include "AOTOperationScope.h"
#include "JSArrayIteratorInlines.h"
#include "JSCInlines.h"
#include "JSMapInlines.h"
#include "JSMapIterator.h"
#include "JSSetInlines.h"
#include "JSSetIterator.h"
#include "JSWeakMapInlines.h"
#include "JSWeakSet.h"
#include "WeakMapImplInlines.h"

namespace JSC { namespace AOT {

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTLengthOfSharedArray, size_t, (Instance*, JSCell* array))
{
    return cellArgument<JSArray>(array, Entry::operationAOTLengthOfSharedArray)->length();
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTFindSharedElement, EncodedJSValue, (Instance*, EncodedJSValue base, EncodedJSValue position))
{
    JSObject* object = asObject(JSValue::decode(base));
    std::optional<uint32_t> index = JSValue::decode(position).tryGetAsUint32Index();
    JSValue element = index ? object->tryGetIndexQuickly(*index) : JSValue();
    return JSValue::encode(element && element.isDouble() ? jsNumber(element.asDouble()) : element);
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTSizeOfSharedCollection, size_t, (Instance*, JSCell* collection))
{
    if (collection->type() == JSMapType)
        return uncheckedDowncast<JSMap>(collection)->size();
    return cellArgument<JSSet>(collection, Entry::operationAOTSizeOfSharedCollection)->size();
}

// The value in a WeakMap, any value for a member of a WeakSet, or else the empty value.
JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTFindInSharedWeakCollection, EncodedJSValue, (Instance*, JSCell* collection, EncodedJSValue lookupKey))
{
    JSValue key = JSValue::decode(lookupKey);
    if (!key.isCell())
        return encodedJSValue();
    if (collection->type() == JSWeakSetType)
        return uncheckedDowncast<JSWeakSet>(collection)->has(key.asCell()) ? lookupKey : encodedJSValue();
    auto* map = cellArgument<JSWeakMap>(collection, Entry::operationAOTFindInSharedWeakCollection);
    SharedCellLocker locker { map };
    JSValue value = map->get(key.asCell());
    return !value.isUndefined() || map->has(key.asCell()) ? JSValue::encode(value) : encodedJSValue();
}

// Threads that step one iterator of the engine get each value once. The mark of a closed iterator stands for the end.
JSC_DEFINE_JIT_OPERATION(operationAOTStepSharedIterator, EncodedJSValue, (Instance* instance, EncodedJSValue encodedIterator))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTStepSharedIterator);
    JSCell* iterator = JSValue::decode(encodedIterator).asCell();
    JSValue value;
    bool hasValue;
    if (iterator->type() == JSMapIteratorType)
        hasValue = uncheckedDowncast<JSMapIterator>(iterator)->next(globalObject, value);
    else if (iterator->type() == JSSetIteratorType)
        hasValue = uncheckedDowncast<JSSetIterator>(iterator)->next(globalObject, value);
    else
        hasValue = cellArgument<JSArrayIterator>(iterator, Entry::operationAOTStepSharedIterator)->nextOfArrayLike(globalObject, value);
    OPERATION_RETURN(scope, JSValue::encode(hasValue ? value : JSValue(vm.orderedHashTableSentinel())));
}

template<typename Functor>
static ALWAYS_INLINE EncodedJSValue findInSharedTable(JSGlobalObject* globalObject, JSCell* collection, JSValue key, const Functor& answer)
{
    SharedCellLocker locker { collection };
    CompactTable* table = CompactTable::tableOf(asObject(collection));
    return JSValue::encode(answer(table, table ? table->find(globalObject, key) : std::nullopt));
}

JSC_DEFINE_JIT_OPERATION(operationAOTSharedMapGet, EncodedJSValue, (Instance* instance, JSCell* map, EncodedJSValue lookupKey))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTSharedMapGet);
    OPERATION_RETURN(scope, findInSharedTable(globalObject, map, JSValue::decode(lookupKey), [](CompactTable* table, std::optional<uint32_t> entry) {
        return entry ? table->valueAt(*entry) : jsUndefined();
    }));
}

JSC_DEFINE_JIT_OPERATION(operationAOTSharedMapHas, EncodedJSValue, (Instance* instance, JSCell* collection, EncodedJSValue lookupKey))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTSharedMapHas);
    OPERATION_RETURN(scope, findInSharedTable(globalObject, collection, JSValue::decode(lookupKey), [](CompactTable*, std::optional<uint32_t> entry) {
        return jsBoolean(!!entry);
    }));
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
