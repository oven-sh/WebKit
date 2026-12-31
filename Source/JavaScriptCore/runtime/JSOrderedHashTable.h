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

#pragma once

#include <JavaScriptCore/JSOrderedHashTableHelper.h>

namespace JSC {

// With useJSThreads, the lock of this object guards its storage, and the obsolete ones that iterators still point to.
template<typename Traits>
class JSOrderedHashTable : public JSNonFinalObject {
    using Base = JSNonFinalObject;

public:
    using HashTable = JSOrderedHashTable<Traits>;
    using Helper = JSOrderedHashTableHelper<Traits>;
    using Storage = JSCellButterfly;
    using TableIndex = typename Helper::TableIndex;

    DECLARE_VISIT_CHILDREN;

    template<typename Visitor>
    ALWAYS_INLINE static void visitFields(JSOrderedHashTable* thisObject, Visitor& visitor)
    {
        visitor.append(thisObject->m_storage);
    }

    JSOrderedHashTable(VM& vm, Structure* structure)
        : Base(vm, structure)
    {
    }

    static ptrdiff_t offsetOfStorage() { return OBJECT_OFFSETOF(JSOrderedHashTable, m_storage); }
#if ENABLE(AOT)
    static ptrdiff_t offsetOfDeletedPrefix() { return OBJECT_OFFSETOF(JSOrderedHashTable, m_deletedPrefix); }
#endif

    void copyWithThreads(JSGlobalObject*, HashTable* base);
    void finishCreation(VM& vm) { Base::finishCreation(vm); }
    void finishCreation(JSGlobalObject* globalObject, VM& vm, HashTable* base)
    {
        auto scope = DECLARE_THROW_SCOPE(vm);
        Base::finishCreation(vm);

        if (threadsEnabled()) [[unlikely]]
            RELEASE_AND_RETURN(scope, copyWithThreads(globalObject, base));
        if (base->m_storage) {
#if ENABLE(AOT)
            if (Helper::isCompact(*base->m_storage.get())) [[unlikely]] {
                JSCell* storage = AOT::CompactStorage::copy(globalObject, base->m_storage.get());
                RETURN_IF_EXCEPTION(scope, void());
                m_storage.set(vm, this, storage);
                return;
            }
#endif
            Storage* storage = Helper::copy(globalObject, base->storageRef());
            RETURN_IF_EXCEPTION(scope, void());
            m_storage.set(vm, this, storage);
        }
    }

    ALWAYS_INLINE bool hasCompactStorage() const
    {
        JSCell* storage = m_storage.get();
        return storage && Helper::isCompact(*storage);
    }

    ALWAYS_INLINE JSValue* getKeySlot(JSGlobalObject* globalObject, JSValue key, uint32_t hash)
    {
        if (m_storage)
            return threadsEnabled() ? findKeySlotWithThreads(globalObject, key, hash) : Helper::find(globalObject, storageRef(), key, hash).entryKeySlot;
        return nullptr;
    }

    // Empty if the key is not there. Otherwise, in a map, its value.
    JS_EXPORT_PRIVATE JSValue findWithThreads(JSGlobalObject*, JSValue key);
    // Only for an ordinary storage. The entry can be deleted at any time.
    JSValue* findKeySlotWithThreads(JSGlobalObject*, JSValue normalizedKey, uint32_t hash);
    JS_EXPORT_PRIVATE void addWithThreads(JSGlobalObject*, JSValue key, JSValue value);
    JS_EXPORT_PRIVATE bool removeWithThreads(JSGlobalObject*, JSValue key);
    JS_EXPORT_PRIVATE void clearWithThreads(JSGlobalObject*);
    JS_EXPORT_PRIVATE JSValue findOrAddWithThreads(JSGlobalObject*, JSValue key, JSValue value);

    ALWAYS_INLINE bool has(JSGlobalObject* globalObject, JSValue key)
    {
        if (threadsEnabled()) [[unlikely]]
            return !!findWithThreads(globalObject, key);
        if (m_storage) {
#if ENABLE(AOT)
            if (Helper::isCompact(*m_storage.get())) [[unlikely]]
                return AOT::CompactStorage::has(globalObject, m_storage.get(), key);
#endif
            auto result = Helper::find(globalObject, storageRef(), key);
            return result.entryKeyIndex != Helper::InvalidTableIndex;
        }
        return false;
    }

    ALWAYS_INLINE void add(JSGlobalObject* globalObject, JSValue key, JSValue value = { })
    {
        if (threadsEnabled()) [[unlikely]]
            return addWithThreads(globalObject, key, value);
        addWithoutLocking(globalObject, key, value, MayHaveReaders::No);
    }
    ALWAYS_INLINE void addWithoutLocking(JSGlobalObject* globalObject, JSValue key, JSValue value, MayHaveReaders mayHaveReaders)
    {
        VM& vm = getVM(globalObject);
        auto scope = DECLARE_THROW_SCOPE(vm);

#if ENABLE(AOT)
        if (!m_storage && vm.hasCompiledCode()) [[unlikely]] {
            JSCell* storage = AOT::CompactStorage::tryCreateForFirstEntry(globalObject, this, Traits::hasValueData, key, value);
            RETURN_IF_EXCEPTION(scope, void());
            m_storage.set(vm, this, storage);
        }
#endif
        materializeIfNeeded(globalObject);
        RETURN_IF_EXCEPTION(scope, void());

#if ENABLE(AOT)
        if (Helper::isCompact(*m_storage.get())) [[unlikely]]
            RELEASE_AND_RETURN(scope, AOT::CompactStorage::add(globalObject, this, m_storage.get(), key, value));
#endif

        RELEASE_AND_RETURN(scope, Helper::add(globalObject, this, storageRef(), key, value, mayHaveReaders));
    }
    ALWAYS_INLINE void addNormalized(JSGlobalObject* globalObject, JSValue key, JSValue value, uint32_t hash)
    {
        if (threadsEnabled()) [[unlikely]]
            return addWithThreads(globalObject, key, value);
        VM& vm = getVM(globalObject);
        auto scope = DECLARE_THROW_SCOPE(vm);

        materializeIfNeeded(globalObject);
        RETURN_IF_EXCEPTION(scope, void());

        RELEASE_AND_RETURN(scope, Helper::addNormalized(globalObject, this, storageRef(), key, value, hash));
    }

    ALWAYS_INLINE bool remove(JSGlobalObject* globalObject, JSValue key)
    {
        if (threadsEnabled()) [[unlikely]]
            return removeWithThreads(globalObject, key);
        return removeWithoutLocking(globalObject, key);
    }
    ALWAYS_INLINE bool removeWithoutLocking(JSGlobalObject* globalObject, JSValue key)
    {
        if (m_storage) {
#if ENABLE(AOT)
            if (Helper::isCompact(*m_storage.get())) [[unlikely]]
                return AOT::CompactStorage::remove(globalObject, this, m_storage.get(), key);
#endif
            return Helper::remove(globalObject, this, storageRef(), key);
        }
        return false;
    }
    ALWAYS_INLINE bool removeNormalized(JSGlobalObject* globalObject, JSValue key, uint32_t hash)
    {
        if (threadsEnabled()) [[unlikely]]
            return removeWithThreads(globalObject, key);
        if (m_storage)
            return Helper::removeNormalized(globalObject, this, storageRef(), key, hash);
        return false;
    }

    ALWAYS_INLINE uint32_t size()
    {
        SharedCellLocker threadLocker { this };
        if (m_storage) {
#if ENABLE(AOT)
            if (Helper::isCompact(*m_storage.get())) [[unlikely]]
                return AOT::CompactStorage::aliveEntryCount(m_storage.get());
#endif
            return Helper::aliveEntryCount(storageRef());
        }
        return 0;
    }

    ALWAYS_INLINE void clear(JSGlobalObject* globalObject)
    {
        if (threadsEnabled()) [[unlikely]]
            return clearWithThreads(globalObject);
        clearWithoutLocking(globalObject);
    }
    ALWAYS_INLINE void clearWithoutLocking(JSGlobalObject* globalObject)
    {
        if (m_storage) {
#if ENABLE(AOT)
            if (Helper::isCompact(*m_storage.get())) [[unlikely]] {
                AOT::CompactStorage::clear(globalObject, this, m_storage.get());
                return;
            }
#endif
            Helper::clear(globalObject, this, storageRef());
        }
    }

    ALWAYS_INLINE void materializeIfNeeded(JSGlobalObject* globalObject)
    {
        VM& vm = getVM(globalObject);
        auto scope = DECLARE_THROW_SCOPE(vm);

        if (m_storage)
            return;

        CellLocker threadLocker { this };
        if (threadsEnabled() && m_storage) [[unlikely]]
            return;

#if ENABLE(AOT)
        if (vm.hasCompiledCode()) [[unlikely]] {
            JSCell* storage = AOT::CompactStorage::tryCreate(globalObject, Traits::hasValueData);
            RETURN_IF_EXCEPTION(scope, void());
            m_storage.set(vm, this, storage);
            m_deletedPrefix = 0;
            return;
        }
#endif
        Storage* storage = Helper::tryCreate(globalObject);
        RETURN_IF_EXCEPTION(scope, void());
        publicationFence();
        m_storage.set(vm, this, storage);
    }

    ALWAYS_INLINE JSCell* tryGetStorage(JSGlobalObject* globalObject)
    {
        materializeIfNeeded(globalObject);
        return m_storage.get();
    }

    ALWAYS_INLINE JSCell* storage()
    {
        return m_storage.get();
    }

    ALWAYS_INLINE JSCell* storageOrSentinel(VM& vm)
    {
        if (m_storage)
            return m_storage.get();
        return vm.orderedHashTableSentinel();
    }

    // One step of an iteration, from a storage that this table has or has had.
    template<typename StorageType>
    ALWAYS_INLINE auto transitAndNext(VM& vm, StorageType& storage, typename Helper::Entry from)
    {
        SharedCellLocker threadLocker { this };
        return Helper::transitAndNext(vm, storage, from);
    }

    // With the held bit set. It tells readers how busy the writers are.
    ALWAYS_INLINE void countChange() { WTF::atomicStore<MemoryOrder::Relaxed>(&m_numberOfChanges, m_numberOfChanges + 1); }

    ALWAYS_INLINE Storage& storageRef()
    {
        ASSERT(m_storage && !hasCompactStorage());
        ASSERT(!threadsEnabled() || ThreadLocks::holds(ThreadLocks::wordOf(this)));
        return *uncheckedDowncast<Storage>(m_storage.get());
    }

    WriteBarrier<JSCell> m_storage;
#if ENABLE(AOT)
    uint32_t m_deletedPrefix { 0 };
#endif
    // Only differences mean anything, so machine code need not initialize it.
    uint32_t m_numberOfChanges { 0 };
};

class JSOrderedHashMap : public JSOrderedHashTable<MapTraits> {
    using Base = JSOrderedHashTable<MapTraits>;

public:
    JSOrderedHashMap(VM& vm, Structure* structure)
        : Base(vm, structure)
    {
    }

    template<typename FindKeyFunctor>
    ALWAYS_INLINE JSValue getImpl(JSGlobalObject* globalObject, NOESCAPE const FindKeyFunctor& findKeyFunctor)
    {
        VM& vm = getVM(globalObject);
        auto scope = DECLARE_THROW_SCOPE(vm);

        if (m_storage) {
            Storage& storage = storageRef();
            auto result = findKeyFunctor(storage);
            RETURN_IF_EXCEPTION(scope, { });

            if (!Helper::isValidTableIndex(result.entryKeyIndex))
                return { };
            return Helper::get(storage, result.entryKeyIndex + 1);
        }
        return { };
    }
    ALWAYS_INLINE JSValue get(JSGlobalObject* globalObject, JSValue key)
    {
        if (threadsEnabled()) [[unlikely]] {
            JSValue result = findWithThreads(globalObject, key);
            return result.isEmpty() ? jsUndefined() : result;
        }
#if ENABLE(AOT)
        if (hasCompactStorage()) [[unlikely]] {
            JSValue result = AOT::CompactStorage::find(globalObject, m_storage.get(), key);
            return result.isEmpty() ? jsUndefined() : result;
        }
#endif
        JSValue result = getImpl(globalObject, [&](Storage& storage) ALWAYS_INLINE_LAMBDA {
            return Helper::find(globalObject, storage, key);
        });
        return result.isEmpty() ? jsUndefined() : result;
    }
    ALWAYS_INLINE JSValue get(JSGlobalObject* globalObject, JSValue key, uint32_t hash)
    {
        JSValue result = getImpl(globalObject, [&](Storage& storage) ALWAYS_INLINE_LAMBDA {
            return Helper::find(globalObject, storage, key, hash);
        });
        return result.isEmpty() ? jsUndefined() : result;
    }
    ALWAYS_INLINE JSValue get(TableIndex keyIndex)
    {
        ASSERT(m_storage);
        return Helper::get(storageRef(), keyIndex + 1);
    }

    template<bool functorRunsCode = true, typename GetValueFunctor>
    ALWAYS_INLINE JSValue getOrInsert(JSGlobalObject* globalObject, JSValue key, NOESCAPE const GetValueFunctor& getValueFunctor)
    {
        VM& vm = getVM(globalObject);
        auto scope = DECLARE_THROW_SCOPE(vm);

        // Threads that find their keys do not take turns.
        if (threadsEnabled()) [[unlikely]] {
            JSValue value = findWithThreads(globalObject, key);
            RETURN_IF_EXCEPTION(scope, { });
            if (value)
                return value;
            value = getValueFunctor();
            RETURN_IF_EXCEPTION(scope, { });
            scope.release();
            if (!functorRunsCode)
                return findOrAddWithThreads(globalObject, key, value);
            addWithThreads(globalObject, key, value);
            return value;
        }

        materializeIfNeeded(globalObject);
        RETURN_IF_EXCEPTION(scope, { });

#if ENABLE(AOT)
        if (Helper::isCompact(*m_storage.get())) [[unlikely]] {
            JSValue value = AOT::CompactStorage::find(globalObject, m_storage.get(), key);
            RETURN_IF_EXCEPTION(scope, { });
            if (value)
                return value;
        } else
#endif
        {
            Storage& storage = storageRef();

            auto result = Helper::find(globalObject, storage, key);
            RETURN_IF_EXCEPTION(scope, { });

            if (Helper::isValidTableIndex(result.entryKeyIndex))
                return Helper::get(storage, result.entryKeyIndex + 1);
        }

        JSValue value = getValueFunctor();
        RETURN_IF_EXCEPTION(scope, { });

        // Call to getValueFunctor can modify our state, so we need to re-check the index
        // There is a chance that callback inserts an entry for this |key|.
        add(globalObject, key, value);
        RETURN_IF_EXCEPTION(scope, { });

        return value;
    }

    static JSCell* createSentinel(VM& vm) { return Helper::tryCreate(vm, 0); }
    static Symbol* createDeletedValue(VM& vm) { return Symbol::create(vm); }
};

class JSOrderedHashSet : public JSOrderedHashTable<SetTraits> {
    using Base = JSOrderedHashTable<SetTraits>;

public:
    JSOrderedHashSet(VM& vm, Structure* structure)
        : Base(vm, structure)
    {
    }
};

} // namespace JSC
