/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "JSCJSValue.h"
#include "StripedLastIndices.h"
#include "ThreadsEnabled.h"
#include <wtf/DoublyLinkedList.h>
#include <wtf/HashMap.h>
#include <wtf/Vector.h>

namespace JSC {

// What a thread has stored in the lastIndex of each RegExpObject since VM::didReachSynchronizationPoint(). The keys are weak.
class OwnLastIndices {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(OwnLastIndices);
public:
    explicit OwnLastIndices(Ref<StripedLastIndices>&& ofGroup)
        : striped(WTF::move(ofGroup))
    {
    }
    ~OwnLastIndices();

    const Ref<StripedLastIndices> striped;
    StripedLastIndices::Contention contention;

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
    static constexpr ptrdiff_t offsetOfRecent() { return OBJECT_OFFSETOF(OwnLastIndices, m_recent); }
    static constexpr ptrdiff_t offsetOfMayHaveOthers() { return OBJECT_OFFSETOF(OwnLastIndices, m_mayHaveOthers); }
    static constexpr ptrdiff_t offsetOfMayHoldCells() { return OBJECT_OFFSETOF(OwnLastIndices, m_mayHoldCells); }
    bool mayHoldCells() const { return m_mayHoldCells; }

    Recent* findRecent(const JSCell* regExp) LIFETIME_BOUND
    {
        Recent& place = m_recent[indexOf(regExp)];
        return place.key == std::bit_cast<uintptr_t>(regExp) ? &place : nullptr;
    }

    // Empty if the thread has stored nothing.
    JSValue get(const JSCell* regExp)
    {
        if (Recent* place = findRecent(regExp))
            return JSValue::decode(place->value);
        return m_others.isEmpty() ? JSValue() : getFromMap(regExp);
    }

    void setRecent(const JSCell* regExp, JSValue number)
    {
        ASSERT(number.isNumber());
        Recent& place = m_recent[indexOf(regExp)];
        if (place.key == Recent::neverUsed)
            m_usedIndices[m_numberOfUsedIndices++] = indexOf(regExp);
        else if (place.regExp() && place.regExp() != regExp)
            setInMap(place.regExp(), JSValue::decode(place.value));
        place = { std::bit_cast<uintptr_t>(regExp), JSValue::encode(number) };
    }

    void setInMap(const JSCell* regExp, JSValue);

    void remove(const JSCell* regExp)
    {
        removeRecent(regExp);
        m_others.remove(regExp);
    }

    void removeIf(NOESCAPE const Invocable<bool(const JSCell*)> auto& predicate)
    {
        for (uint8_t index : usedIndices()) {
            if (const JSCell* regExp = m_recent[index].regExp(); regExp && predicate(regExp))
                m_recent[index].key = Recent::removed;
        }
        m_others.removeIf([&](auto& entry) { return predicate(entry.key); });
        for (SetAside* entries = m_setAside.head(); entries; entries = entries->next()) {
            entries->recent.removeAllMatching([&](auto& place) { return predicate(place.regExp()); });
            entries->others.removeIf([&](auto& entry) { return predicate(entry.key); });
        }
    }

    void clear();

    template<typename Visitor> void visitValues(Visitor& visitor)
    {
        auto visit = [&](auto& others) {
            for (EncodedJSValue value : others.values())
                visitor.appendUnbarriered(JSValue::decode(value));
        };
        if (m_mayHoldCells)
            visit(m_others);
        for (SetAside* entries = m_setAside.head(); entries; entries = entries->next()) {
            if (entries->mayHoldCells)
                visit(entries->others);
        }
    }

    // The entries of a Thread that is not running. They are in a list of this object, so that a collection finds them.
    struct SetAside : public DoublyLinkedListNode<SetAside> {
        WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(SetAside);

        Vector<Recent> recent;
        HashMap<const JSCell*, EncodedJSValue> others;
        bool mayHoldCells { false };
        SetAside* m_prev { nullptr };
        SetAside* m_next { nullptr };
    };
    // Null if there are none.
    SetAside* setAside();
    void takeBack(SetAside*);
    bool hasSetAside() const { return !m_setAside.isEmpty(); }

private:
    static unsigned indexOf(const JSCell* regExp) { return (std::bit_cast<uintptr_t>(regExp) >> shiftOfAddress & maskOfOffset) / sizeof(Recent); }
    std::span<const uint8_t> usedIndices() const LIFETIME_BOUND { return std::span { m_usedIndices }.first(m_numberOfUsedIndices); }
    JSC_THREADS_CALL JSValue getFromMap(const JSCell*) const;

    void removeRecent(const JSCell* regExp)
    {
        if (Recent* place = findRecent(regExp))
            place->key = Recent::removed;
    }

    alignas(sizeof(Recent)) std::array<Recent, numberOfRecent> m_recent;
    HashMap<const JSCell*, EncodedJSValue> m_others;
    bool m_mayHaveOthers { false };
    bool m_mayHoldCells { false };
    unsigned m_numberOfUsedIndices { 0 };
    static_assert(numberOfRecent <= 256);
    std::array<uint8_t, numberOfRecent> m_usedIndices;
    DoublyLinkedList<SetAside> m_setAside;
};

} // namespace JSC
