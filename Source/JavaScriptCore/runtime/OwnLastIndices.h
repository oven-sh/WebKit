/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "JSCJSValue.h"
#include "ThreadsEnabled.h"
#include <wtf/DoublyLinkedList.h>
#include <wtf/HashMap.h>
#include <wtf/Lock.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/Vector.h>

namespace JSC {

class Heap;

// The lastIndex that the running Thread has for each RegExpObject that isSharedByThreads(). Without an entry it is 0. The keys are weak.
class OwnLastIndices {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(OwnLastIndices);
public:
    // Null for the root itself.
    explicit OwnLastIndices(OwnLastIndices* ofRoot);
    ~OwnLastIndices();

    // These come before the map, and hold numbers. Compiled code reads and overwrites the value of one that it finds.
    struct Recent {
        // Compiled code compares the key with any value, even the empty one.
        static constexpr uintptr_t neverUsed = 1;
        static constexpr uintptr_t removed = 3;
        const JSCell* regExp() const { return key & 1 ? nullptr : std::bit_cast<const JSCell*>(key); }

        uintptr_t key { neverUsed };
        EncodedJSValue value { 0 };
    };
    static constexpr unsigned numberOfRecent = 256;
    static constexpr unsigned shiftOfAddress = 1;
    static constexpr unsigned maskOfOffset = (numberOfRecent - 1) * sizeof(Recent);
    Recent* recentEntries() LIFETIME_BOUND { return m_recent.data(); }

    bool isEmpty() const { return !m_numberOfUsedIndices && !m_map; }

    JSValue get(const JSCell* regExp) const
    {
        if (const Recent& place = m_recent[indexOf(regExp)]; place.key == std::bit_cast<uintptr_t>(regExp))
            return JSValue::decode(place.value);
        return m_map ? getFromMap(regExp) : jsNumber(0);
    }

    void setRecent(const JSCell* regExp, JSValue number)
    {
        ASSERT(number.isNumber());
        // Or the map would keep the old value alive.
        if (m_map && !m_map->cells.isEmpty()) [[unlikely]]
            setInMap(regExp, jsNumber(0));
        Recent& place = m_recent[indexOf(regExp)];
        if (place.key == Recent::neverUsed)
            m_usedIndices[m_numberOfUsedIndices++] = indexOf(regExp);
        else if (place.regExp() && place.regExp() != regExp)
            setInMap(place.regExp(), JSValue::decode(place.value));
        place = { std::bit_cast<uintptr_t>(regExp), JSValue::encode(number) };
    }

    void setInMap(const JSCell* regExp, JSValue);
    void clear();

    // ThreadFiber::wordsSetAside. Another VM of the group may take them back.
    using Words = Vector<uint64_t, 0, CrashOnOverflow, 1>;
    void setAside(Words&);
    void takeBack(Words&);

    template<typename Visitor> void visitValuesOfMarkedKeys(Visitor& visitor)
    {
        if (!m_map)
            return;
        for (auto& [regExp, value] : m_map->cells) {
            if (visitor.isMarked(regExp))
                visitor.appendUnbarriered(JSValue::decode(value));
        }
    }

    void removeDeadKeys(JSC::Heap&);
    // Of the whole group.
    void removeDeadKeysOfMapsSetAside(JSC::Heap&);

private:
    // It belongs to a Thread, and holds no zeros.
    struct Map : DoublyLinkedListNode<Map> {
        WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Map);
        size_t size() const { return cells.size() + others.size(); }
        void remove(const JSCell*);
        void removeDeadKeys(JSC::Heap&);

        Map* m_prev { nullptr };
        Map* m_next { nullptr };
        // By the kind of value. A key is in one of them at most.
        HashMap<const JSCell*, EncodedJSValue> cells;
        HashMap<const JSCell*, EncodedJSValue> others;
        // Those added since the last collection, unless it is as cheap to look at all.
        Vector<const JSCell*> newKeys;
        bool hasManyNewKeys { false };
        bool isSetAside { false };
    };
    struct MapsOfGroup : ThreadSafeRefCounted<MapsOfGroup> {
        Lock lock;
        DoublyLinkedList<Map> list WTF_GUARDED_BY_LOCK(lock);
    };

    static unsigned indexOf(const JSCell* regExp) { return (std::bit_cast<uintptr_t>(regExp) >> shiftOfAddress & maskOfOffset) / sizeof(Recent); }
    std::span<const uint8_t> usedIndices() const LIFETIME_BOUND { return std::span { m_usedIndices }.first(m_numberOfUsedIndices); }
    JSC_THREADS_CALL JSValue getFromMap(const JSCell*) const;

    const Ref<MapsOfGroup> m_mapsOfGroup;
    std::unique_ptr<Map> m_map;
    unsigned m_numberOfUsedIndices { 0 };
    static_assert(numberOfRecent <= 256);
    std::array<uint8_t, numberOfRecent> m_usedIndices;
    alignas(sizeof(Recent)) std::array<Recent, numberOfRecent> m_recent;
};

} // namespace JSC
