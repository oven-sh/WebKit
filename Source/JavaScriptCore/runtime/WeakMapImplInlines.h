/*
 * Copyright (C) 2017 Yusuke Suzuki <utatane.tea@gmail.com>.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#pragma once

#include "HashMapHelper.h"
#include "JSCJSValueBigInt.h"
#include "JSCJSValueInlines.h"
#include "Symbol.h"
#include "WeakMapImpl.h"

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

JS_EXPORT_PRIVATE void willAddWeakEntry(VM&, JSCell* table, JSCell* key, JSValue);

ALWAYS_INLINE uint32_t jsWeakMapHash(JSCell* key)
{
    return rapidHashMix64(JSValue::encode(key));
}

ALWAYS_INLINE uint32_t nextCapacityAfterBatchRemoval(uint32_t capacity, uint32_t keyCount)
{
    while (shouldShrink(capacity, keyCount))
        capacity = nextCapacity(capacity, keyCount);
    return capacity;
}

static ALWAYS_INLINE bool canBeHeldWeakly(JSValue value)
{
    // https://tc39.es/proposal-symbols-as-weakmap-keys/#sec-canbeheldweakly-abstract-operation
    if (value.isObject())
        return true;
    if (!value.isSymbol())
        return false;
    return !asSymbol(value)->uid().isRegistered();
}

template <typename WeakMapBucket>
ALWAYS_INLINE void WeakMapImpl<WeakMapBucket>::add(VM& vm, JSCell* key, JSValue value)
{
    AssertNoGC assertNoGC;
    add(vm, key, value, jsWeakMapHash(key));
}

template <typename WeakMapBucket>
ALWAYS_INLINE void WeakMapImpl<WeakMapBucket>::add(VM& vm, JSCell* key, JSValue value, uint32_t hash)
{
    if (threadsEnabled()) [[unlikely]]
        return addWithThreads(vm, key, value, hash);
    addWithoutLocking(vm, key, value, hash);
}

template <typename WeakMapBucket>
NEVER_INLINE void WeakMapImpl<WeakMapBucket>::addWithThreads(VM& vm, JSCell* key, JSValue value, uint32_t hash)
{
    willAddWeakEntry(vm, this, key, value);
    CellLocker threadLocker { this };
    if (m_buffer == emptyBuffer()) [[unlikely]]
        rehashWithThreads(initialCapacity, RehashMode::Normal);
    publicationFence();
    addWithoutLocking(vm, key, value, hash);
}

// The table does not shrink: the threads are about to fill it again.
template <typename WeakMapBucket>
void WeakMapImpl<WeakMapBucket>::removeDeadKeys(std::span<JSCell* const> keys)
{
    while (!keys.empty()) {
        auto some = keys.first(std::min<size_t>(keys.size(), 32));
        keys = keys.subspan(some.size());
        CellLocker threadLocker { this };
        for (JSCell* key : some)
            __builtin_prefetch(buffer() + (jsWeakMapHash(key) & (m_capacity - 1)), 1);
        for (JSCell* key : some) {
            if (WeakMapBucket* bucket = findBucket(key)) {
                bucket->makeDeleted();
                ++m_deleteCount;
                --m_keyCount;
            }
        }
    }
}

template <typename WeakMapBucket>
ALWAYS_INLINE void WeakMapImpl<WeakMapBucket>::addWithoutLocking(VM& vm, JSCell* key, JSValue value, uint32_t hash)
{
    AssertNoGC assertNoGC;
    ASSERT_WITH_MESSAGE(jsWeakMapHash(key) == hash, "We expect hash value is what we expect.");

    if (m_buffer == emptyBuffer()) [[unlikely]]
        makeAndSetNewBuffer(initialCapacity);

    addInternal(vm, key, value, hash);
    if (shouldRehashAfterAdd())
        rehash();
}

template <typename WeakMapBucket>
ALWAYS_INLINE void WeakMapImpl<WeakMapBucket>::addBucket(VM& vm, JSCell* key, JSValue value, uint32_t hash, size_t index)
{
    if (m_buffer == emptyBuffer()) [[unlikely]] {
        // index was computed against the shared empty buffer, so it is meaningless for a real
        // buffer. Fall back to add(), which allocates and re-probes from scratch.
        add(vm, key, value, hash);
        return;
    }

    UNUSED_PARAM(hash);
    ASSERT(jsWeakMapHash(key) == hash);
    ASSERT(!findBucket(key, hash));

    if (threadsEnabled()) [[unlikely]]
        willAddWeakEntry(vm, this, key, value);
    WeakMapBucket* newEntry = buffer() + index;
    ASSERT(newEntry);
    ASSERT(newEntry->isEmpty());

    newEntry->setValue(vm, this, value);
    publicationFence();
    newEntry->setKey(vm, this, key);
    ++m_keyCount;

    if (shouldRehashAfterAdd())
        rehash();
}

// Note that this function can be executed in parallel as long as the mutator stops.
template<typename WeakMapBucket>
void WeakMapImpl<WeakMapBucket>::reconcileWeakReferencesAtGCEnd(VM& vm, CollectionScope)
{
    auto* buffer = this->buffer();
    for (uint32_t index = 0; index < m_capacity; ++index) {
        auto* bucket = buffer + index;
        if (bucket->isEmpty() || bucket->isDeleted())
            continue;

        if (vm.heap.isMarked(bucket->key()))
            continue;

        bucket->makeDeleted();
        ++m_deleteCount;
        RELEASE_ASSERT(m_keyCount > 0);
        --m_keyCount;
    }

    shrinkAndReportBufferAtGCEnd();
}

template<typename WeakMapBucket>
void WeakMapImpl<WeakMapBucket>::didDeleteDeadBuckets(uint32_t count)
{
    RELEASE_ASSERT(m_keyCount >= count);
    m_keyCount -= count;
    m_deleteCount += count;
    shrinkAndReportBufferAtGCEnd();
}

template<typename WeakMapBucket>
ALWAYS_INLINE void WeakMapImpl<WeakMapBucket>::shrinkAndReportBufferAtGCEnd()
{
    if (shouldShrink())
        rehash(RehashMode::RemoveBatching);
    destroyOutgrownBuffers();

    // The heap counts the buffer as it is now that the dead keys went, also of an old table, which no visit came by.
    // Its count only ever goes up. An eden collection only collects what was allocated since the last collection, and the
    // heap expects its size not to go below what that one left (see Heap::updateAllocationLimits()). So the buffer of an old
    // table that has shrunk since stays counted as it was until the next full collection.
    if (m_buffer == emptyBuffer())
        return;
    uint32_t capacity = hasOutOfLineBuffer() ? m_capacity : 0;
    if (capacity > m_capacityCountedByHeap) {
        heap()->reportExtraMemoryVisited(static_cast<size_t>(capacity - m_capacityCountedByHeap) * sizeof(WeakMapBucket));
        m_capacityCountedByHeap = capacity;
    }
}

template<typename WeakMapBucket>
void WeakMapImpl<WeakMapBucket>::rehash(RehashMode mode)
{
    // Since shrinking is done just after GC runs (reconcileWeakReferencesAtGCEnd), WeakMapImpl::rehash()
    // function must not touch any GC related features. This is why we do not allocate WeakMapBuffer
    // in auxiliary buffer.

    uint32_t oldCapacity = m_capacity;
    WeakMapBufferType* oldBuffer = m_buffer;

    uint32_t capacity = m_capacity;
    if (mode == RehashMode::RemoveBatching) {
        ASSERT(shouldShrink());
        capacity = nextCapacityAfterBatchRemoval(capacity, m_keyCount);
    } else
        capacity = nextCapacity(capacity, m_keyCount);
    if (threadsEnabled()) [[unlikely]]
        return rehashWithThreads(capacity, mode);
    makeAndSetNewBuffer(capacity);

    auto* buffer = this->buffer();
    const uint32_t mask = m_capacity - 1;
    for (uint32_t oldIndex = 0; oldIndex < oldCapacity; ++oldIndex) {
        auto* entry = oldBuffer->buffer() + oldIndex;
        if (entry->isEmpty() || entry->isDeleted())
            continue;

        uint32_t index = jsWeakMapHash(entry->key()) & mask;
        WeakMapBucket* bucket = buffer + index;
        while (!bucket->isEmpty()) {
            index = (index + 1) & mask;
            bucket = buffer + index;
        }
        bucket->copyFrom(*entry);
    }

    m_deleteCount = 0;

    checkConsistency();

    // rehash() only runs once a real buffer has been allocated, so the shared empty buffer is never freed here.
    ASSERT(oldBuffer != emptyBuffer());
    ASSERT(oldBuffer != m_buffer);
    if (oldBuffer != inlineBuffer())
        WeakMapBufferType::destroy(oldBuffer);
}

template<typename WeakMapBucket>
NEVER_INLINE void WeakMapImpl<WeakMapBucket>::rehashWithThreads(uint32_t capacity, RehashMode mode)
{
    // A reader uses the capacity that it has loaded with any later buffer.
    if (mode != RehashMode::RemoveBatching)
        capacity = std::max(capacity, m_capacity);
    WeakMapBufferType* filled = WeakMapBufferType::create(capacity + sizeof(OutgrownBuffer) / sizeof(WeakMapBucket)).leakPtr();
    for (WeakMapBucket& entry : std::span { buffer(), m_capacity }) {
        if (entry.isEmpty() || entry.isDeleted())
            continue;
        uint32_t index = jsWeakMapHash(entry.key());
        while (!filled->buffer()[index & (capacity - 1)].isEmpty())
            ++index;
        filled->buffer()[index & (capacity - 1)].copyFrom(entry);
    }

    WTF::atomicStore<MemoryOrder::Relaxed>(&m_version, m_version + versionBitOfRehash);
    WTF::storeStoreFence();
    WeakMapBufferType* next = capacity == m_capacity ? m_buffer : capacity == initialCapacity ? inlineBuffer() : filled;
    if (next != filled) {
        memcpy(static_cast<void*>(next), filled, WeakMapBufferType::allocationSize(capacity));
        WeakMapBufferType::destroy(filled);
    }
    if (next != m_buffer && hasOutOfLineBuffer()) {
        if (mode == RehashMode::RemoveBatching) {
            destroyOutgrownBuffers();
            WeakMapBufferType::destroy(m_buffer);
        } else
            outgrownBy(next, capacity) = { m_buffer, m_capacity };
    }
    WTF::atomicStore<MemoryOrder::Release>(&m_buffer, next);
    WTF::atomicStore<MemoryOrder::Release>(&m_capacity, capacity);
    WTF::atomicStore<MemoryOrder::Release>(&m_version, m_version + versionBitOfRehash);
    m_deleteCount = 0;
    checkConsistency();
}

template<typename WeakMapBucket>
ALWAYS_INLINE uint32_t WeakMapImpl<WeakMapBucket>::shouldRehashAfterAdd() const
{
    return JSC::shouldRehash(m_capacity, m_keyCount, m_deleteCount);
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
