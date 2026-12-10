/*
 * Copyright (C) 2024 Apple Inc. All rights reserved.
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

#include "config.h"
#include "JSOrderedHashTable.h"

#include "JSCInlines.h"

namespace JSC {

template<typename Traits>
template<typename Visitor>
void JSOrderedHashTable<Traits>::visitChildrenImpl(JSCell* cell, Visitor& visitor)
{
    JSOrderedHashTable<Traits>* thisObject = uncheckedDowncast<JSOrderedHashTable<Traits>>(cell);
    ASSERT_GC_OBJECT_INHERITS(thisObject, info());
    Base::visitChildren(thisObject, visitor);

    visitFields(thisObject, visitor);
}

DEFINE_VISIT_CHILDREN_WITH_MODIFIER(template<typename Traits>, JSOrderedHashTable<Traits>);

// Readers of a table that is written now and then would take turns at its lock, so they do without. An entry that is in a
// chain stays there, also in an obsolete storage, and changes only by single stores of a value or of the deleted mark.
template<typename Traits>
NEVER_INLINE JSValue JSOrderedHashTable<Traits>::findWithThreads(JSGlobalObject* globalObject, JSValue key)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    if (!m_storage)
        return { };

#if ENABLE(AOT)
    if (hasCompactStorage()) {
        SharedCellLocker threadLocker { this };
        scope.release();
        if constexpr (Traits::hasValueData)
            return AOT::CompactStorage::find(globalObject, storage(), key);
        return AOT::CompactStorage::has(globalObject, storage(), key) ? key : JSValue();
    }
#endif

    key = normalizeMapKey(key);
    uint32_t hash = jsMapHash(globalObject, vm, key);
    RETURN_IF_EXCEPTION(scope, { });

    auto load = [](Storage& storage, TableIndex index) {
        return JSValue::decode(WTF::atomicLoad<MemoryOrder::Acquire>(std::bit_cast<EncodedJSValue*>(Helper::slot(storage, index))));
    };
    auto isLocked = [&] {
        return ThreadLocks::wordOf(this).load(std::memory_order_acquire) & ThreadLocks::heldBit;
    };

    // A writer links an entry before it fills it in, and a rehash overwrites the capacity and the buckets of the old storage.
    auto [storage, link] = [&] -> std::pair<Storage&, JSValue> {
        for (unsigned pause = 1; pause <= 32; pause *= 2) {
            Storage& storage = Helper::ordinary(*m_storage.get());
            WTF::loadLoadFence();
            if (!isLocked()) [[likely]] {
                TableIndex bucket = Helper::bucketIndex(Helper::toNumber(load(storage, Helper::capacityIndex())), hash);
                JSValue link = bucket < storage.length() ? load(storage, bucket) : JSValue();
                if (!isLocked() && !Helper::isObsolete(storage)) [[likely]]
                    return { storage, link };
            }
            if (ThreadLocks::holds(ThreadLocks::wordOf(this)))
                break;
            spinLoopPause(pause);
        }
        SharedCellLocker threadLocker { this };
        Storage& storage = storageRef();
        return { storage, Helper::get(storage, Helper::bucketIndex(Helper::capacity(storage), hash)) };
    }();

    scope.release();
    while (link) {
        TableIndex index = Helper::toNumber(link);
        if (areKeysEqual(globalObject, key, load(storage, index))) {
            JSValue found = Traits::hasValueData ? load(storage, index + 1) : key;
            return Helper::isDeleted(vm, found) ? JSValue() : found;
        }
        link = Helper::get(storage, index + Helper::ChainOffset);
    }
    return { };
}

template<typename Traits>
NEVER_INLINE void JSOrderedHashTable<Traits>::addWithThreads(JSGlobalObject* globalObject, JSValue key, JSValue value)
{
    CellLocker threadLocker { this };
    addWithoutLocking(globalObject, key, value);
}

template<typename Traits>
NEVER_INLINE bool JSOrderedHashTable<Traits>::removeWithThreads(JSGlobalObject* globalObject, JSValue key)
{
    CellLocker threadLocker { this };
    return removeWithoutLocking(globalObject, key);
}

template class JSOrderedHashTable<MapTraits>;
template class JSOrderedHashTable<SetTraits>;

} // namespace JSC
