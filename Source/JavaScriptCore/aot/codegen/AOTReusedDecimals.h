/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTDecimalRuns.h"
#include <wtf/ScopedLambda.h>

namespace JSC { namespace AOT { namespace Typed {

// Results of runs, and the parameters that they are passed to, of which no two are alive at once: a total that goes around a loop. They
// take turns in one object, which is named by a word of the frame and keeps its trailing zeros. Whatever is no run gets the object for
// good: see DecimalEmitter::letGo().
//
// So do results that are stored in one field or variable, and what is read from there. That object is whole after each write, and the
// trailing zeros are in the frame. It is forgotten in front of whatever may find it. The callback of a watchdog may find it wherever
// traps are handled, so nothing is named once there is one: see DecimalWords. A result that is not sure to be stored waits: it names the
// object, which is written in front of the store.
//
// So do the objects that a loop makes to hold them. What is laid in one of these, and what is read from it, keeps its own object, which is
// let go with the holder. If that is stored, so is what it holds.
class ReusedDecimals {
public:
    struct Inputs {
        const Program& program;
        const Plan& plan;
        const TypeArena& types;
        const Code& code;
        const DecimalRuns& runs;
        std::span<const BlockID> order;
        const ScopedLambda<bool(BlockID home, BlockID user)>& dominates;
        const ScopedLambda<Effects(ValueID)>& effectsOf;
        bool collectorMayFindValuesAnyTime;
    };

    ReusedDecimals() = default;
    explicit ReusedDecimals(const Inputs&);

    unsigned numberOfObjects() const { return m_numberOfObjects; }
    bool contains(ValueID value) const { return m_values.get(value.index()); }
    unsigned objectOf(ValueID value) const { return std::ranges::find(m_objects, value, &std::pair<ValueID, unsigned>::first)->second; }
    bool shareObject(ValueID value, ValueID other) const { return contains(value) && contains(other) && objectOf(value) == objectOf(other); }
    // The result of the sum comes back as the operand, by itself or through other sums.
    bool isTotal(ValueID operand, ValueID sum) const { return m_totals.contains(std::pair { operand, sum }); }
    bool leavesObjectOfOperand(ValueID reader) const { return m_readersThatLeaveObject.get(reader.index()); }
    bool leavesObjectOf(ValueID operand, ValueID reader) const { return leavesObjectOfOperand(reader) || m_operandsLeftByReaders.contains(std::pair { reader, operand }); }

    bool isHolder(unsigned object) const { return m_holders.get(object); }
    const BitVector& objectsHeldBy(unsigned holder) const LIFETIME_BOUND { return find(m_heldByHolders, holder); }

    bool hasStoredObjects() const { return !m_storedObjects.isEmpty(); }
    bool isStored(unsigned object) const { return m_storedObjects.get(object); }
    bool waitsForStore(ValueID value) const { return m_valuesThatWait.get(value.index()); }
    bool endsWait(ValueID operation) const { return m_endsOfWaits.get(operation.index()); }
    // The object may only be written behind it.
    ValueID lastThatSeesObjectBehind(ValueID result) const
    {
        auto found = std::ranges::find(m_lastThatSeeBehindResults, result, &std::pair<ValueID, ValueID>::first);
        return found == m_lastThatSeeBehindResults.end() ? ValueID() : found->second;
    }
    const BitVector& objectsFoundBy(ValueID operation) const LIFETIME_BOUND { return find(m_foundByOperations, operation.index()); }
    const BitVector& objectsFoundByOtherCodeIn(BlockID block) const LIFETIME_BOUND { return find(m_foundByOtherCode, block.index()); }
    const BitVector& objectsFoundAtHeadOf(BlockID block) const LIFETIME_BOUND { return find(m_foundAtHeads, block.index()); }
    const BitVector& objectsFoundAtEndOf(BlockID block) const LIFETIME_BOUND { return find(m_foundAtEnds, block.index()); }

private:
    using ObjectsByIndex = HashMap<uint32_t, BitVector, DefaultHash<uint32_t>, WTF::UnsignedWithZeroKeyHashTraits<uint32_t>>;
    const BitVector& find(const ObjectsByIndex& objects LIFETIME_BOUND, uint32_t index) const LIFETIME_BOUND
    {
        auto found = objects.find(index);
        return found == objects.end() ? m_noObjects : found->value;
    }

    BitVector m_values;
    Vector<std::pair<ValueID, ValueID>> m_totals;
    BitVector m_readersThatLeaveObject;
    BitVector m_holders;
    ObjectsByIndex m_heldByHolders;
    Vector<std::pair<ValueID, ValueID>> m_operandsLeftByReaders;
    Vector<std::pair<ValueID, ValueID>> m_lastThatSeeBehindResults;
    BitVector m_storedObjects;
    BitVector m_valuesThatWait;
    BitVector m_endsOfWaits;
    BitVector m_noObjects;
    ObjectsByIndex m_foundByOperations;
    ObjectsByIndex m_foundByOtherCode;
    ObjectsByIndex m_foundAtHeads;
    ObjectsByIndex m_foundAtEnds;
    Vector<std::pair<ValueID, unsigned>> m_objects;
    unsigned m_numberOfObjects { 0 };
};

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
