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

static std::span<std::atomic<uint64_t>> wordsOfVector(JSArray& array, uint32_t count)
{
    return unsafeMakeSpan(std::bit_cast<std::atomic<uint64_t>*>(array.butterfly()), count);
}

// No other thread has the target. It is contiguous, with room for `count` and no length yet.
JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTTryCopyFilledSharedElements, size_t, (Instance* instance, JSCell* targetCell, JSCell* sourceCell, uint32_t count))
{
    JSArray& target = *cellArgument<JSArray>(targetCell, Entry::operationAOTTryCopyFilledSharedElements);
    JSArray& source = *cellArgument<JSArray>(sourceCell, Entry::operationAOTTryCopyFilledSharedElements);
    RELEASE_ASSERT(target.indexingMode() == ArrayWithContiguous && count <= target.butterfly()->vectorLength());
    SharedCellLocker locker { &source };
    IndexingType type = source.indexingType();
    if (!(hasInt32(type) || hasDouble(type) || hasContiguous(type)) || count > source.butterfly()->publicLength())
        return false;
    auto from = wordsOfVector(source, count);
    auto to = wordsOfVector(target, count);
    for (uint32_t index = 0; index < count; ++index) {
        uint64_t word = from[index].load(std::memory_order_relaxed);
        JSValue value = JSValue::decode(word);
        if (hasDouble(type))
            value = std::isnan(std::bit_cast<double>(word)) ? JSValue() : jsNumber(std::bit_cast<double>(word));
        if (!value || value.isUndefined())
            return false;
        to[index].store(JSValue::encode(value), std::memory_order_relaxed);
    }
    // Also for fenceAfterSubscription(): the lock lets others overwrite elements, and the caller takes the copies for its own.
    std::atomic_thread_fence(std::memory_order_acq_rel);
    target.butterfly()->setPublicLength(count);
    instance->vm->writeBarrier(&target);
    return true;
}

// No other thread has the source. It may fail with some of the values stored.
JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTTryPutSharedElements, size_t, (Instance* instance, JSCell* targetCell, JSCell* sourceCell, uint32_t count))
{
    JSArray& target = *cellArgument<JSArray>(targetCell, Entry::operationAOTTryPutSharedElements);
    JSArray& source = *cellArgument<JSArray>(sourceCell, Entry::operationAOTTryPutSharedElements);
    RELEASE_ASSERT(hasContiguous(source.indexingType()) && count <= source.butterfly()->publicLength());
    CellLocker locker { &target };
    IndexingType mode = target.indexingMode();
    if ((mode != ArrayWithInt32 && mode != ArrayWithDouble && mode != ArrayWithContiguous) || count > target.butterfly()->publicLength())
        return false;
    auto from = wordsOfVector(source, count);
    auto to = wordsOfVector(target, count);
    for (uint32_t index = 0; index < count; ++index) {
        uint64_t word = from[index].load(std::memory_order_relaxed);
        JSValue value = JSValue::decode(word);
        if (mode == ArrayWithDouble) {
            if (!value.isNumber() || std::isnan(value.asNumber()))
                return false;
            word = std::bit_cast<uint64_t>(value.asNumber());
        } else if (mode == ArrayWithInt32 && !value.isInt32())
            return false;
        to[index].store(word, std::memory_order_relaxed);
    }
    instance->vm->writeBarrier(&target);
    return true;
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTSizeOfSharedCollection, size_t, (Instance*, JSCell* collection))
{
    // Code for one thread passes the table that it has found striped.
    if (!collection->isObject()) [[unlikely]] {
        auto* table = uncheckedDowncast<CompactTable>(collection);
        StripedTable* stripes = table->stripes();
        if (std::optional<uint32_t> size = stripes ? stripes->tryCount() : std::nullopt)
            return *size;
        return table->sizeWhenSettled();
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
static Exception* SYSV_ABI beginWaitingOperation(Instance* instance, Operand first, Operand second, ThreadWait& wait)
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

JSC_DEFINE_JIT_OPERATION(operationAOTLockForLibrary, void, (Instance* instance, EncodedJSValue object))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTLockForLibrary);
    LibraryLock::lock(vm, JSValue::decode(object));
    OPERATION_RETURN(scope);
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTUnlockForLibrary, size_t, (Instance* instance, EncodedJSValue object))
{
    LibraryLock::unlock(*instance->vm, JSValue::decode(object));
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

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTSetThreadLocal, size_t, (Instance* instance, JSCell* local, EncodedJSValue value))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTSetThreadLocal);
    uncheckedDowncast<JSThreadLocal>(local)->setValue(vm, JSValue::decode(value));
    OPERATION_RETURN(scope, true);
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTGetThreadLocal, EncodedJSValue, (Instance* instance, JSCell* local))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTGetThreadLocal);
    OPERATION_RETURN(scope, JSValue::encode(uncheckedDowncast<JSThreadLocal>(local)->value(vm)));
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
