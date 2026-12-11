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
#include "ThreadWait.h"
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
        return JSValue::encode(uncheckedDowncast<JSWeakSet>(collection)->findWithThreads(key.asCell()));
    return JSValue::encode(cellArgument<JSWeakMap>(collection, Entry::operationAOTFindInSharedWeakCollection)->findWithThreads(key.asCell()));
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

#if HAVE(JS_THREAD_MIGRATION)
template<auto begin, typename Operand>
static Exception* beginWaitingOperation(Instance* instance, Operand first, Operand second, ThreadWait& wait)
{
    VM& vm = *instance->vm;
    vm.topCallFrame = wait.frameRecord();
    begin(instance->globalObject, vm, first, second, wait);
    return vm.exceptionForInspection();
}

#define AOT_DEFINE_WAITING_OPERATION(name, Operand, begin) \
    JSC_WAITING_FUNCTION OperationReturnType<void> JIT_OPERATION_ATTRIBUTES name(Instance*, Operand, Operand) { JSC_WAIT((beginWaitingOperation<begin, Operand>)); }
#else
#define AOT_DEFINE_WAITING_OPERATION(name, Operand, begin) \
    JSC_DEFINE_JIT_OPERATION(name, void, (Instance* instance, Operand first, Operand second)) \
    { \
        AOT_OPERATION_BEGIN(instance, Entry::name); \
        ThreadWait wait; \
        wait.continuation = nullptr; \
        begin(globalObject, vm, first, second, wait); \
        if (wait.continuation) \
            wait.finish(); \
        OPERATION_RETURN(scope); \
    }
#endif

static void beginAcquireOfCompiledCode(JSGlobalObject* globalObject, VM& vm, EncodedJSValue receiver, EncodedJSValue isCallable, ThreadWait& wait)
{
    auto scope = DECLARE_THROW_SCOPE(vm);
    auto* lock = dynamicDowncast<JSThreadLock>(JSValue::decode(receiver));
    if (!lock || !JSValue::decode(isCallable).isTrue()) [[unlikely]] {
        throwTypeError(globalObject, scope, lock ? "Lock.prototype.hold requires a function"_s : "Lock.prototype.hold called on an incompatible receiver"_s);
        return;
    }
    lock->acquireAfterFailedAttempt(globalObject, &wait);
    if (!scope.exception() && !wait.continuation)
        vm.synchronizationState().innermostHold->lock = lock;
}

AOT_DEFINE_WAITING_OPERATION(operationAOTAcquireLock, EncodedJSValue, beginAcquireOfCompiledCode)

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTDidReleaseLock, size_t, (Instance* instance, JSCell* lock))
{
    uncheckedDowncast<JSThreadLock>(lock)->didReleaseWithoutFence(*instance->vm);
    return true;
}

static void beginWaitOfCompiledCode(JSGlobalObject* globalObject, VM& vm, JSCell* condition, JSCell* lock, ThreadWait& wait)
{
    uncheckedDowncast<JSThreadCondition>(condition)->beginWait(globalObject, vm, uncheckedDowncast<JSThreadLock>(lock), wait, JSThreadCondition::endWait);
}

AOT_DEFINE_WAITING_OPERATION(operationAOTWaitOnCondition, JSCell*, beginWaitOfCompiledCode)

#undef AOT_DEFINE_WAITING_OPERATION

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
