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

void RetainedStrings::addAtomOfOtherWidth(const JSString* owner, AtomStringImpl& atom)
{
    if (m_atomsOfOtherWidth.add(owner, &atom).isNewEntry)
        m_entries.append({ owner, atom });
}

void RetainedStrings::removeDeadOwners(JSC::Heap& heap)
{
    size_t kept = heap.collectionScope() == CollectionScope::Eden ? m_numberOfOldEntries : 0;
    for (auto& entry : m_entries.mutableSubspan(kept)) {
        Entry taken = WTF::move(entry);
        if (heap.isMarked(taken.owner))
            m_entries[kept++] = WTF::move(taken);
        else {
            m_atomsOfOtherWidth.remove(taken.owner);
            m_unused.append(WTF::move(taken.impl));
        }
    }
    m_entries.shrink(kept);
    if (heap.collectionScope() == CollectionScope::Full)
        m_entries.shrinkToFit();
    m_numberOfOldEntries = kept;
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
    bool isLiveString = false;
    heap.collector().forEachHeap([&](JSC::Heap& each) {
        if (!each.objectSpace().blocks().set().contains(block))
            return;
        Subspace* subspace = block->handle().subspace();
        isLiveString = (subspace == &each.stringSpace || subspace == &each.ropeStringSpace) && block->handle().isLiveCell(candidate);
    });
    return isLiveString ? candidate : nullptr;
}

} // namespace JSC
