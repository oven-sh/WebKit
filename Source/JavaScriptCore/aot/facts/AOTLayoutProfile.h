/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTIRProgram.h"
#include "AOTLayoutRecorder.h"
#include <wtf/OptionSet.h>

namespace JSC { namespace AOT { namespace Typed {

// What the objects of each layout held in a recorded run (AOTLayoutRecorder.h), and the smallest cell for that.
//
// It proves nothing. A value that does not fit a slot chosen by it moves the field to the extra properties, as it does where a
// written type is wrong, so a profile of another run or another program costs time and memory only.
class LayoutProfile {
public:
    struct Property {
        PropertyKeyID key;
        OptionSet<RecordedValue> values;
        uint64_t numberPresent { 0 };
        uint64_t numberWithValue { 0 };
        bool isField { false };
        bool liesInCell { false };
    };

    struct Entry {
        const Property* find(PropertyKeyID) const;
        bool wantsField(PropertyKeyID) const;
        bool wantsInCell(PropertyKeyID) const;

        uint64_t numberKept { 0 };
        uint64_t bytesKept { 0 };
        // The others only say what a slot that they share with one of these has to hold.
        bool isPacked { false };
        bool hadExtraProperties { false };
        // So many of the declared fields keep the place and the type that they have without a profile.
        size_t numberOfFieldsLeftAlone { 0 };
        Vector<Property> properties;
    };

    // Null if the order files have nothing about the layouts of this program.
    static std::unique_ptr<LayoutProfile> tryCreate(const Program&, std::span<const uint8_t> orderFiles);

    std::span<const Entry> entries() const LIFETIME_BOUND { return m_entries.span(); }
    bool leavesAlone(FieldReference) const;

    // Null for values that need all eight bytes.
    static TypeID typeOfNarrowSlot(TypeArena&, OptionSet<RecordedValue>);

private:
    void findWhatIsLeftAlone(const Program&);
    void makeUpForTesting(const Program&, unsigned seed);

    Vector<Entry> m_entries;
};

const LayoutProfile::Entry* findPackedLayout(const Program&, LayoutID);

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
