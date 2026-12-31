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

#include "AOTStripedTable.h"
#include "JSCInlines.h"
#include "VMGroup.h"
#include <wtf/Scope.h>

namespace JSC {

// The tables of compiled programs are read under a lock, a tag or a version, which orders them already. That a table has no storage is read without.
static ALWAYS_INLINE void fenceBehindChangeOfMapOrSet(VM& vm, bool madeStorage = false)
{
    if (!vm.hasCompiledCode() || madeStorage)
        vm.group()->fenceBehindChangeOfTable();
}

// One step on one key: in the stripes, if the table has any and they answer, and otherwise under the lock.
template<typename Traits, typename InStripes, typename UnderLock>
static ALWAYS_INLINE auto stepOnSharedTable(VM& vm, JSOrderedHashTable<Traits>* owner, ThreadLocks::Kind kind, [[maybe_unused]] const InStripes& inStripes, const UnderLock& underLock) -> decltype(underLock())
{
    auto scope = DECLARE_THROW_SCOPE(vm);
    for (;;) {
#if ENABLE(AOT)
        AOT::StripedTable* stripes = vm.hasCompiledCode() ? AOT::StripedTable::findOrStripe(vm, owner, kind == ThreadLocks::Kind::Cell) : nullptr;
        if (stripes) {
            auto answer = inStripes(*stripes);
            RETURN_IF_EXCEPTION(scope, { });
            if (answer)
                return *answer;
        }
        if (vm.hasCompiledCode() && !stripes && kind == ThreadLocks::Kind::Cell)
            AOT::StripedTable::lockForWriting(vm, owner);
        else
#endif
            ThreadLocks::lockTableAsItIs(owner, kind);
        const bool hadStorage = owner->storage();
        auto unlock = makeScopeExit([&] ALWAYS_INLINE_LAMBDA {
            const bool madeStorage = !hadStorage && owner->storage();
            ThreadLocks::unlock(ThreadLocks::wordOf(owner));
            if (kind == ThreadLocks::Kind::Cell)
                fenceBehindChangeOfMapOrSet(vm, madeStorage);
        });
#if ENABLE(AOT)
        // Those who were waiting for the lock while the table was striped do not undo that.
        if (stripes)
            AOT::StripedTable::settle(owner);
        else if (AOT::StripedTable::of(owner))
            continue;
#endif
        RELEASE_AND_RETURN(scope, underLock());
    }
}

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
NEVER_INLINE JSValue* JSOrderedHashTable<Traits>::findKeySlotWithThreads(JSGlobalObject* globalObject, JSValue key, uint32_t hash)
{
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

    while (link) {
        TableIndex index = Helper::toNumber(link);
        if (areKeysEqual(globalObject, key, load(storage, index)))
            return Helper::slot(storage, index);
        link = Helper::get(storage, index + Helper::ChainOffset);
    }
    return nullptr;
}

template<typename Traits>
NEVER_INLINE JSValue JSOrderedHashTable<Traits>::findWithThreads(JSGlobalObject* globalObject, JSValue key)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    if (!m_storage) {
        // The thread may have changed another table as its owner, with plain stores.
        if (vm.hasCompiledCode())
            vm.group()->fenceBehindChangeOfTable();
        if (!WTF::atomicLoad<MemoryOrder::SeqCst>(std::bit_cast<JSCell**>(&m_storage)))
            return { };
    }

#if ENABLE(AOT)
    if (hasCompactStorage()) {
        scope.release();
        return stepOnSharedTable(vm, this, ThreadLocks::Kind::SharedCell, [&](auto& stripes) { return stripes.tryFind(globalObject, key); }, [&] {
            if constexpr (Traits::hasValueData)
                return AOT::CompactStorage::find(globalObject, storage(), key);
            return AOT::CompactStorage::has(globalObject, storage(), key) ? key : JSValue();
        });
    }
#endif

    key = normalizeMapKey(key);
    uint32_t hash = jsMapHash(globalObject, vm, key);
    RETURN_IF_EXCEPTION(scope, { });

    scope.release();
WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN
    JSValue* slot = findKeySlotWithThreads(globalObject, key, hash);
    if (!slot)
        return { };
    JSValue found = Traits::hasValueData ? JSValue::decode(WTF::atomicLoad<MemoryOrder::Acquire>(std::bit_cast<EncodedJSValue*>(slot + 1))) : key;
WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
    return Helper::isDeleted(vm, found) ? JSValue() : found;
}

template<typename Traits>
NEVER_INLINE void JSOrderedHashTable<Traits>::addWithThreads(JSGlobalObject* globalObject, JSValue key, JSValue value)
{
    auto inStripes = [&]<typename Stripes>(Stripes& stripes) { return stripes.tryAdd(globalObject, key, Traits::hasValueData ? value : jsUndefined(), Stripes::IfPresent::Replace); };
    stepOnSharedTable(globalObject->vm(), this, ThreadLocks::Kind::Cell, inStripes, [&] {
        addWithoutLocking(globalObject, key, value);
        return value;
    });
}

template<typename Traits>
NEVER_INLINE JSValue JSOrderedHashTable<Traits>::findOrAddWithThreads(JSGlobalObject* globalObject, JSValue key, JSValue value)
{
    VM& vm = globalObject->vm();
    auto inStripes = [&]<typename Stripes>(Stripes& stripes) { return stripes.tryAdd(globalObject, key, value, Stripes::IfPresent::Keep); };
    return stepOnSharedTable(vm, this, ThreadLocks::Kind::Cell, inStripes, [&] -> JSValue {
        auto scope = DECLARE_THROW_SCOPE(vm);
        JSValue found = findWithThreads(globalObject, key);
        RETURN_IF_EXCEPTION(scope, { });
        if (found)
            return found;
        scope.release();
        addWithoutLocking(globalObject, key, value);
        return value;
    });
}

template<typename Traits>
NEVER_INLINE bool JSOrderedHashTable<Traits>::removeWithThreads(JSGlobalObject* globalObject, JSValue key)
{
    return stepOnSharedTable(globalObject->vm(), this, ThreadLocks::Kind::Cell, [&](auto& stripes) { return stripes.tryRemove(globalObject, key); }, [&] {
        return removeWithoutLocking(globalObject, key);
    });
}

template<typename Traits>
NEVER_INLINE void JSOrderedHashTable<Traits>::clearWithThreads(JSGlobalObject* globalObject)
{
    {
        CellLocker threadLocker { this };
        clearWithoutLocking(globalObject);
    }
    fenceBehindChangeOfMapOrSet(globalObject->vm());
}

// A table that has been striped is large however few entries it has. Its copies are not.
template<typename Traits>
NEVER_INLINE void JSOrderedHashTable<Traits>::copyWithThreads(JSGlobalObject* globalObject, HashTable* base)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    SharedCellLocker threadLocker { base };
    if (!base->m_storage)
        return;
    JSCell* copy = [&] -> JSCell* {
#if ENABLE(AOT)
        if (base->hasCompactStorage())
            return uncheckedDowncast<AOT::CompactTable>(base->storage())->tryCopyWithoutExcess(globalObject);
#endif
        auto& storage = base->storageRef();
        const uint32_t enough = std::max<uint32_t>(2 * std::bit_ceil(Helper::aliveEntryCount(storage) + 1), Helper::InitialCapacity);
        return enough < Helper::capacity(storage) / 4 ? Helper::template copyImpl<>(globalObject, storage, enough) : Helper::copy(globalObject, storage);
    }();
    RETURN_IF_EXCEPTION(scope, void());
    m_storage.set(vm, this, copy);
}

template class JSOrderedHashTable<MapTraits>;
template class JSOrderedHashTable<SetTraits>;

} // namespace JSC
