/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTBitVector.h"
#include "AOTLayout.h"
#include "AOTObservedValue.h"
#include <wtf/BitVector.h>
#include <wtf/HashMap.h>
#include <wtf/OptionSet.h>
#include <wtf/Vector.h>

namespace JSC { namespace AOT { namespace Typed {

class BodyIndexTable;
class Families;
class TypeArena;
struct LinkTables;

// What a run saw in the objects of a layout (runtime/AOTLayoutRecorder.h), or what DeclareExactLayout says of them. Like a written type it
// is a speculation: a value that does not fit its slot, and a name that has none, go among the extra properties of that one object.
struct ObservedLayout {
    struct Name {
        PropertyKeyID key;
        OptionSet<ObservedValue> values;
        // Of the objects, in thousandths. A value is anything but undefined.
        uint32_t shareWithName { 0 };
        uint32_t shareWithValue { 0 };
        bool mayBeAppended { false };
        PropertyKeyID embeddedAs { };
    };

    LayoutID layout;
    uint32_t mostSurvivors { 0 };
    Vector<Name> names;
    bool isExact { false };
    // Of the first declaration.
    FunctionID function { };
    ValueID site { };
};

struct ObservedLayouts {
    WTF::BitVector keysOfEmbeddedValues() const;

    Vector<ObservedLayout> layouts;
    bool leftOutProfileOfOtherProgram { false };
};

// A profile knows a layout by its number, which a change to the program shifts.
uint32_t fingerprintOfLayouts(const Program&);
ObservedLayouts readObservedLayouts(const Program&, const BodyIndexTable&, std::span<const uint8_t> orderFiles, uint32_t fingerprint);

class LayoutAdvice {
public:
    enum class Place : uint8_t { Unadvised, InCell, OutOfLine };

    LayoutAdvice() = default;
    LayoutAdvice(const Program&, const BodyIndexTable&, const Families&, const LinkTables& linked, const LinkTables& held);

    bool isEmpty() const { return m_packedLayouts.isEmpty(); }
    // So many of its objects were alive at once that their size counts for more than the cost of a narrow slot.
    bool packs(LayoutID layout) const { return m_packedLayouts.get(layout.index()); }
    std::span<const PropertyKeyID> keysToAppendTo(LayoutID) const LIFETIME_BOUND;
    Place placeOf(LayoutID, PropertyKeyID) const;
    // Empty unless a packed layout has a field that this one may share its slot with.
    OptionSet<ObservedValue> valuesOf(LayoutID, PropertyKeyID) const;
    // Otherwise valuesOf() is a guess from other layouts.
    bool sawValuesOf(LayoutID layout, PropertyKeyID key) const { return m_valuesByLayout.contains(pairOf(layout.index(), key)); }
    bool isKeyOfPackedLayout(PropertyKeyID key) const { return key && m_keysOfPackedLayouts.get(key.index()); }
    // A field of an exact layout takes its form with the fields that are declared like it, whatever else its group holds under the name.
    static constexpr size_t numberOfKindsOfUnits = 5;
    size_t kindOfUnit(LayoutID, PropertyKeyID) const;
    bool isExact(LayoutID layout) const { return m_exactLayouts.get(layout.index()); }
    // An exact layout that a generator makes. The straight form fills narrow slots behind the allocation.
    bool mayBeBornEmpty(LayoutID layout) const { return m_layoutsThatMayBeBornEmpty.get(layout.index()); }

    // Null for values that no narrow slot holds.
    static TypeID typeOfSlotFor(TypeArena&, OptionSet<ObservedValue>);

private:
    template<typename Value> using Map = HashMap<uint64_t, Value, DefaultHash<uint64_t>, WTF::UnsignedWithZeroKeyHashTraits<uint64_t>>;
    static uint64_t pairOf(uint32_t number, PropertyKeyID key) { return static_cast<uint64_t>(number) << 32 | key.bits(); }

    void place(const Program&, const LinkTables& linked, const LinkTables& held, const ObservedLayout&, bool listedFieldsStayInCell);
    void placeLikeTwin(const Program&, LayoutID, LayoutID packed);

    BitVector m_packedLayouts;
    BitVector m_exactLayouts;
    BitVector m_layoutsThatMayBeBornEmpty;
    BitVector m_keysOfPackedLayouts;
    Vector<uint32_t> m_groupOfLayout;
    Map<OptionSet<ObservedValue>> m_valuesByLayout;
    Map<OptionSet<ObservedValue>> m_valuesByGroup;
    Map<Place> m_places;
    Map<Vector<PropertyKeyID>> m_keysToAppend;
};

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
