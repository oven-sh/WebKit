/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTSchemaRuntimeOperations.h"

#if ENABLE(AOT)

#include "AOTInstance.h"
#include "AOTOperationArguments.h"
#include "AOTOperationScope.h"
#include "AOTStripedTable.h"
#include "JSArrayIteratorInlines.h"
#include "JSCInlines.h"
#include "JSMapInlines.h"
#include "JSMapIterator.h"
#include "JSSetInlines.h"
#include "ThreadSynchronization.h"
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
    // Code for one thread passes the table that it has found striped. If that is being settled, the code was wrong to count on one thread.
    if (!collection->isObject()) [[unlikely]] {
        StripedTable* stripes = uncheckedDowncast<CompactTable>(collection)->stripes();
        std::optional<uint32_t> size = stripes ? stripes->tryCount() : std::nullopt;
        RELEASE_ASSERT(size);
        return *size;
    }
    if (std::optional<uint32_t> size = StripedTable::trySize(collection))
        return *size;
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

JSC_DEFINE_JIT_OPERATION(operationAOTAcquireLock, void, (Instance* instance, EncodedJSValue receiver, EncodedJSValue isCallable))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTAcquireLock);
    auto* lock = dynamicDowncast<JSThreadLock>(JSValue::decode(receiver));
    if (!lock || !JSValue::decode(isCallable).isTrue()) [[unlikely]] {
        throwTypeError(globalObject, scope, lock ? "Lock.prototype.hold requires a function"_s : "Lock.prototype.hold called on an incompatible receiver"_s);
        OPERATION_RETURN(scope);
    }
    lock->acquireAfterFailedAttempt(globalObject);
    if (!scope.exception())
        vm.synchronizationState().innermostHold->lock = lock;
    OPERATION_RETURN(scope);
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTDidReleaseLock, size_t, (Instance* instance, JSCell* lock))
{
    uncheckedDowncast<JSThreadLock>(lock)->didReleaseWithoutFence(*instance->vm);
    return true;
}

JSC_DEFINE_JIT_OPERATION(operationAOTWaitOnCondition, void, (Instance* instance, JSCell* condition, JSCell* lock))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTWaitOnCondition);
    uncheckedDowncast<JSThreadCondition>(condition)->wait(globalObject, uncheckedDowncast<JSThreadLock>(lock));
    OPERATION_RETURN(scope);
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTNotifyCondition, size_t, (Instance* instance, JSCell* condition, uint32_t count))
{
    return uncheckedDowncast<JSThreadCondition>(condition)->notify(*instance->vm, count);
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTBackOff, size_t, (Instance* instance))
{
    instance->vm->synchronizationState().backOff();
    return true;
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTGetThreadLocal, EncodedJSValue, (Instance* instance, JSCell* local))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTGetThreadLocal);
    OPERATION_RETURN(scope, JSValue::encode(uncheckedDowncast<JSThreadLocal>(local)->value(vm)));
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
