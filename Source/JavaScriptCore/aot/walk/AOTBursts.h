/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTCode.h"
#include "CPU.h"
#include "ThreadLocks.h"
#include <wtf/BitVector.h>
#include <wtf/HashMap.h>

namespace JSC { namespace AOT { namespace Typed {

class Plan;

// The typed copies of loops that treat shared state as their own for a bounded number of turns (docs/Threads.md, "Bursts").
// The walk builds one on trust. This finds from the code alone whether it is safe, and what the emitters have to do for it.
class Bursts {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Bursts);
public:
    // They use the storage of the list that is their first operand.
    // Otherwise a turn could find the length that another thread has just stored, and a hole below it.
    static constexpr bool loadsOfTurnStayInOrder = !hasWeakMemoryOrder;

    static constexpr OpcodeSet accessesOfHeldLists {
        Opcode::HoldListForBurst, Opcode::HasArrayStorage, Opcode::GetArrayLength, Opcode::GetArrayStorage, Opcode::IsElementPresent, Opcode::GetArrayElement, Opcode::PutArrayElement,
        Opcode::PutContiguousIndex, Opcode::PutDoubleIndex, Opcode::GetOwnDoubleIndex, Opcode::GetOwnInt32Index, Opcode::PutOwnDoubleIndex, Opcode::PutOwnInt32Index,
    };
    // A burst has these only for lists that no other thread uses.
    static constexpr OpcodeSet accessesOfOwnLists {
        Opcode::GetArrayCapacity, Opcode::ReserveArrayCapacity, Opcode::ExtendArrayLength, Opcode::ShortenArray, Opcode::RestoreArrayStore, Opcode::GetElementWord, Opcode::RestoreElementWord,
    };
    // For a shared list these have no code while any list is held.
    static constexpr OpcodeSet hints { Opcode::ConvertToDoubleStorage, Opcode::PrefetchElements };

    // All but the thread's own state, the forms of one string, and the bytes of views, which race as in a SharedArrayBuffer.
    static constexpr AbstractHeapSet heapsThatThreadsChange = allHeaps - bookkeepingHeaps - AbstractHeapSet { AbstractHeap::StringStorage, AbstractHeap::StringBuilderContents, AbstractHeap::TypedArrayElements };

    // What they read of their first operand may be read under another name too.
    static constexpr OpcodeSet loadsOfElements { Opcode::GetArrayElement, Opcode::GetOwnDoubleIndex, Opcode::GetOwnInt32Index };
    static constexpr OpcodeSet loadsOfNames { Opcode::GetSlot, Opcode::GetSlotOrUndefined, Opcode::GetValueAtSiteOrAbsent };
    static constexpr OpcodeSet loadsOfPlaces = loadsOfElements | loadsOfNames | OpcodeSet { Opcode::GetEnvironmentField };
    static constexpr OpcodeSet testsOfPlaces { Opcode::IsElementPresent, Opcode::IsSlotFilled };
    static constexpr AbstractHeapSet heapsOfPlaces { AbstractHeap::Elements, AbstractHeap::ObjectFields, AbstractHeap::EnvironmentFields };

    static bool looksUpDataProperty(const Program&, const Operation&);
    static bool mayPublish(const Code&, ValueID user, ValueID list);
    // Whether nothing can have given the list to other code on any way from where it is made to the end of those blocks.
    static bool isUnpublishedUpTo(const Code&, ValueID list, Vector<BlockID>);

    struct Part {
        std::optional<uint8_t> slotTaken; // By a test, which fails if it cannot.
        uint16_t slotsOfOtherLists { 0 }; // It also fails if one of these has the same list.
        bool listMayGrow { false }; // The burst stays right if another thread appends within the vector.
        bool isInTurn { false };
        bool isWatched { false };
        bool followsTestOfItsPlace { false }; // No other load lies between, so it may take the word of that test.
        bool remembersResult { false }; // It is computed again only if an operand differs from the last one.
        bool hasBlocks { false }; // Of a BeginBurst. One that nothing relies on has no EndBurst.
        Vector<ValueID> remembered; // Of a BeginBurst.
        bool givesValueToAliases { false };
        Vector<ValueID> aliases; // Earlier reads whose values are still in use. If one is of the same place, this one takes its value.
        uint8_t numberOfSlots { 0 }; // Of an EndBurst.
        Vector<ValueID> watched; // Of a BurstGoesOn: what was read in front of the loop, and other threads may write.
        Vector<ValueID> askedAgain; // Of a BurstGoesOn: tests of views that have passed in front of the loop.
        Vector<ValueID> lookups; // Of a BeginBurst: they are made there, since they may lock.
        Vector<ValueID> usesOfBuiltins; // Of a BeginBurst: constants and type tests. Their cells are made in front of it, since that may stop the thread.
        ValueID holderAtBegin; // Of such a lookup. The BeginBurst reads it, although it is not its operand.
    };
    // A shared operation that has one gets the code that it has without threads.
    const Part* find(ValueID) const;
    bool mayHoldListsIn(BlockID block) const { return m_blocksThatHoldLists.get(block.index()); }

    // A read of the input. It has a load that gave the answer, a place, or both.
    struct Read {
        ValueID load { };
        LocationMasks locations { };
        ValueID holder { };
        ValueID position { };
        bool followsOwnStore { false };
    };

    struct Burst {
        ValueID begin;
        Vector<BlockID> blocksThatRelyOnIt { };
        BitVector blocks { };
        Vector<ValueID> ends { };
        Vector<ValueID, 2> unpublishedLists { };
        Vector<BlockID> blocksThatUseUnpublishedLists { };
        Vector<ValueID> undoingStores { };
        Vector<std::pair<ValueID, ValueID>> listsThatMustDiffer { };
        Vector<Read> readsOfTurn { }; // As the program orders them.
        bool loadsInPlace { false };
        bool tellsListsApart { false }; // Loading its numbers in place has made no burst.
    };

    // In this order, with the sweep in front of findFault(). If one fails, the unit has to be walked again.
    void noteAccess(ValueID, const LocationMasks& reads, const LocationMasks& writes);
    static bool findBlocks(const Code&, Burst&);
    static bool contains(const Code&, const Burst&, ValueID);
    static void addEnds(Code&, Burst&);
    bool delayUndoableStores(Code&, Burst&);
    // `aliased` gets the places that could show an older value after a newer one, if that is the only fault.
    String findFault(const Program&, const Plan&, TypeArena&, const Code&, const Burst&, LocationMasks& aliased);
    void countAddedUses(Code&) const;

private:
    friend class BurstChecker;

    struct Access {
        LocationMasks reads;
        LocationMasks writes;
    };
    template<typename T> using ByIndex = HashMap<uint32_t, T, DefaultHash<uint32_t>, WTF::UnsignedWithZeroKeyHashTraits<uint32_t>>;
    ByIndex<Access> m_accesses;
    ByIndex<ValueID> m_storesBeforeDelay;
    ByIndex<Part> m_parts;
    BitVector m_blocksThatHoldLists;
};

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
