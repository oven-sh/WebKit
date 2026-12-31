/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "RetainedStrings.h"

#include "Collector.h"
#include "JSCInlines.h"
#include "MarkedBlockInlines.h"
#include <wtf/TZoneMallocInlines.h>

namespace JSC {

WTF_MAKE_TZONE_ALLOCATED_IMPL(RetainedStrings);

void RetainedStrings::rehash()
{
    unsigned size = std::bit_ceil(3 * m_numberOfLiveSlots + 4);
    auto oldSlots = std::exchange(m_slots, MallocSpan<Slot>::zeroedMalloc(size * sizeof(Slot)));
    m_table.slots = m_slots.span().data();
    m_table.mask = size - 1;
    m_numberOfDeadSlots = 0;
    for (Slot slot : oldSlots.span()) {
        if (slot.atom)
            slotFor(slot.owner) = slot;
    }
}

void RetainedStrings::addAtomOfOtherWidth(const JSString* owner, AtomStringImpl& atom)
{
    Slot& slot = slotFor(owner);
    if (slot.owner)
        return;
    slot = { owner, &atom };
    m_entries.append({ owner, atom });
    if (2 * (++m_numberOfLiveSlots + m_numberOfDeadSlots) > m_slots.span().size())
        rehash();
}

AtomStringImpl* RetainedStrings::addAtomOfOtherWidthAtFirstUse(const JSString* owner, Ref<AtomStringImpl>&& atom)
{
    m_table.latest = { owner, atom.ptr() };
    // A key that comes again gets a second entry, and a Vector has room for 2^27.
    if (m_entries.size() < 1 << 24) [[likely]]
        m_entries.append({ owner, WTF::move(atom) });
    else
        addAtomOfOtherWidth(owner, atom.get());
    return m_table.latest.atom;
}

void RetainedStrings::removeDeadOwners(JSC::Heap& heap)
{
    size_t kept = heap.collectionScope() == CollectionScope::Eden ? m_numberOfOldEntries : 0;
    for (auto& entry : m_entries.mutableSubspan(kept)) {
        Entry taken = WTF::move(entry);
        if (heap.isMarked(taken.owner))
            m_entries[kept++] = WTF::move(taken);
        else {
            if (Slot* slot = m_numberOfLiveSlots ? &slotFor(taken.owner) : nullptr; slot && slot->owner) {
                *slot = { std::bit_cast<const JSString*>(uintptr_t { 1 }), nullptr };
                --m_numberOfLiveSlots;
                ++m_numberOfDeadSlots;
            }
            m_unused.append(WTF::move(taken.impl));
        }
    }
    m_entries.shrink(kept);
    if (heap.collectionScope() == CollectionScope::Full)
        m_entries.shrinkToFit();
    m_numberOfOldEntries = kept;
    m_table.latest = { };
    if (m_numberOfDeadSlots > m_numberOfLiveSlots)
        rehash();
}

JSString* RetainedStrings::formerSubstringBase(JSC::Heap& heap, const JSString* string)
{
    if (string->isRope() || string->cellSize() < sizeof(JSRopeString))
        return nullptr;

    // It has died if the string was on no stack in some collection, so this is as uncertain as a word of a stack.
    JSString* candidate = static_cast<const JSRopeString*>(string)->substringBase();
    MarkedBlock* block = MarkedBlock::blockFor(candidate);
    if (!block)
        return nullptr;
    if (!heap.objectSpace().spaceForConservativeScan().blocksForConservativeScan().set().contains(block))
        return nullptr;
    JSC::Heap& owner = block->vm().heap;
    Subspace* subspace = block->handle().subspace();
    bool isLiveString = (subspace == &owner.stringSpace || subspace == &owner.ropeStringSpace) && block->handle().isLiveCell(candidate);
    // A shorter one was the second part of a concatenation.
    return isLiveString && candidate->length() >= string->length() ? candidate : nullptr;
}

} // namespace JSC
