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
#include <wtf/MonotonicTime.h>
#include <wtf/Scope.h>

namespace JSC {

// The tables of compiled programs are read under a lock, a tag or a version, which orders them already.
static ALWAYS_INLINE void fenceBehindChangeOfMapOrSet(VM& vm)
{
    if (!vm.hasCompiledCode())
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
        auto unlock = makeScopeExit([&] ALWAYS_INLINE_LAMBDA {
            ThreadLocks::unlock(ThreadLocks::wordOf(owner));
            if (kind == ThreadLocks::Kind::Cell)
                fenceBehindChangeOfMapOrSet(vm);
        });
#if ENABLE(AOT)
        // Those who were waiting for the lock while the table was striped do not undo that.
        if (stripes)
            AOT::StripedTable::settle(owner);
        else if (AOT::StripedTable::of(owner))
            continue;
#endif
        if (kind == ThreadLocks::Kind::Cell)
            owner->countChange();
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

// Each lookup takes cache lines from a writer. So a reader that meets one change after another stays away for a moment, and does so
// again a few changes later if the writers have used the time. One long change, such as a rehash, is one meeting.
static NEVER_INLINE void makeWayForBusyWriters(JSGlobalObject* globalObject, uint32_t* numberOfChanges)
{
    // The debt runs down with time, so a reader whose meetings are further apart than this never pauses.
    constexpr Seconds debtForMeeting = 4_us;
    constexpr Seconds largestDebt = 256_us;
    constexpr Seconds lengthOfPause = 50_us;
    constexpr uint32_t changesInUsefulPause = 32;
    static thread_local struct {
        const uint32_t* counter { nullptr };
        uint32_t change { 0 };
        MonotonicTime endOfDebt;
    } last;

    const uint32_t change = WTF::atomicLoad<MemoryOrder::Relaxed>(numberOfChanges);
    const bool isSameTable = std::exchange(last.counter, numberOfChanges) == numberOfChanges;
    if (std::exchange(last.change, change) == change || !isSameTable)
        return;
    // Others may be waiting for this thread.
    if (ThreadLocks::holdsAny() || globalObject->vm().synchronizationState().innermostHold)
        return;
    MonotonicTime now = MonotonicTime::now();
    last.endOfDebt = std::max(last.endOfDebt, now) + debtForMeeting;
    if (last.endOfDebt - now <= largestDebt)
        return;
    for (const MonotonicTime end = now + lengthOfPause; now < end; now = MonotonicTime::now())
        spinLoopPause(64);
    const bool wasUseful = WTF::atomicLoad<MemoryOrder::Relaxed>(numberOfChanges) - change >= changesInUsefulPause;
    last.endOfDebt = wasUseful ? now + largestDebt - 2 * debtForMeeting : now;
}

// Readers of a table that is written now and then would queue at its lock, so they go ahead whoever has it. An entry that is in a
// chain is complete and stays there, also in an obsolete storage, and changes only by single stores of a value or of the deleted mark.
template<typename Traits>
NEVER_INLINE JSValue* JSOrderedHashTable<Traits>::findKeySlotWithThreads(JSGlobalObject* globalObject, JSValue key, uint32_t hash)
{
    auto load = [](Storage& storage, TableIndex index) {
        return JSValue::decode(WTF::atomicLoad<MemoryOrder::Acquire>(std::bit_cast<EncodedJSValue*>(Helper::slot(storage, index))));
    };

    if (ThreadLocks::wordOf(this).load(std::memory_order_relaxed) & ThreadLocks::heldBit) [[unlikely]]
        makeWayForBusyWriters(globalObject, &m_numberOfChanges);

    // A rehash lists the deleted entries of the old storage in place of its capacity and its first buckets. Their numbers are below any link.
    static_assert([] {
        for (uint32_t capacity = Helper::InitialCapacity; Helper::tableSizeSlow(capacity) <= IndexingHeader::maximumLength; capacity *= 2) {
            if (Helper::capacityForTableSize(Helper::tableSizeSlow(capacity)) != capacity || Helper::deletedEntriesStartIndex() + Helper::dataCapacity(capacity) > Helper::dataTableStartIndex(capacity))
                return false;
        }
        return true;
    }());
    auto [storage, link] = [&] -> std::pair<Storage&, JSValue> {
        for (unsigned pause = 1; pause <= 32; pause *= 2) {
            Storage& storage = Helper::ordinary(*m_storage.get());
            WTF::loadLoadFence();
            const uint32_t capacity = Helper::capacityForTableSize(storage.length());
            JSValue link = load(storage, Helper::bucketIndex(capacity, hash));
            if ((!link || Helper::toNumber(link) >= Helper::dataTableStartIndex(capacity)) && !Helper::isObsolete(storage)) [[likely]]
                return { storage, link };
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
        // In a compiled program the first insertion has no fence behind it either.
        SharedCellLocker threadLocker { vm.hasCompiledCode() ? this : nullptr };
        if (!m_storage)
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
        addWithoutLocking(globalObject, key, value, MayHaveReaders::Yes);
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
        addWithoutLocking(globalObject, key, value, MayHaveReaders::Yes);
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
        countChange();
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
