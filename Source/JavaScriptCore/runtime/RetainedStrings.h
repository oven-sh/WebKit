/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "AtomsOfOtherWidth.h"
#include "HeapCellInlines.h"
#include "JSString.h"
#include <wtf/MallocSpan.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/Vector.h>
#include <wtf/text/AtomStringImpl.h>

namespace JSC {

class Heap;

// With useJSThreads. StringImpls that a thread keeps alive for as long as a JSString that does not point to them. Code that
// runs no JavaScript takes the characters of a live JSString to stay where they are, whatever other threads do with it.
class RetainedStrings {
    WTF_MAKE_NONCOPYABLE(RetainedStrings);
    WTF_MAKE_TZONE_ALLOCATED(RetainedStrings);
public:
    RetainedStrings() { rehash(); }

    void addReplacedImpl(const JSString* owner, Ref<StringImpl>&& impl) { m_entries.append({ owner, WTF::move(impl) }); }
    void addAtomOfOtherWidth(const JSString* owner, AtomStringImpl&);
    // Most strings are a key only for a moment, so this one is found only until the next. Only once for an owner.
    AtomStringImpl* addAtomOfOtherWidthAtFirstUse(const JSString* owner, Ref<AtomStringImpl>&&);
    AtomStringImpl* atomOfOtherWidth(const JSString* owner);
    // The atom that the string holds, or the one of the other width that this thread knows.
    static AtomStringImpl* knownAtom(const JSString*);
    const AtomsOfOtherWidth& table() const LIFETIME_BOUND { return m_table; }

    void removeDeadOwners(Heap&);
    // Outside the pause.
    void releaseUnused() { m_unused.clear(); }

    // A substring on a stack keeps its base alive even when it has been resolved, because there can be a view of it.
    static JSString* formerSubstringBase(Heap&, const JSString* stringOnStack);

private:
    using Slot = AtomOfOtherWidth;

    Slot& slotFor(const JSString* owner)
    {
        for (uint32_t index = m_table.firstIndexFor(owner);; ++index) {
            Slot& slot = m_slots[index & m_table.mask];
            if (slot.owner == owner || !slot.owner)
                return slot;
        }
    }
    void rehash();

    struct Entry {
        const JSString* owner;
        Ref<StringImpl> impl;
    };
    Vector<Entry> m_entries;
    size_t m_numberOfOldEntries { 0 };
    MallocSpan<Slot> m_slots;
    AtomsOfOtherWidth m_table;
    unsigned m_numberOfLiveSlots { 0 };
    unsigned m_numberOfDeadSlots { 0 };
    Vector<Ref<StringImpl>> m_unused;
};

inline AtomStringImpl* RetainedStrings::atomOfOtherWidth(const JSString* owner)
{
    if (owner == m_table.latest.owner)
        return m_table.latest.atom;
    return m_numberOfLiveSlots ? slotFor(owner).atom : nullptr;
}

ALWAYS_INLINE AtomStringImpl* RetainedStrings::knownAtom(const JSString* string)
{
    SUPPRESS_UNCOUNTED_LOCAL StringImpl* impl = string->tryGetValueImpl();
    if (!impl || impl->isAtom()) [[likely]]
        return static_cast<AtomStringImpl*>(impl);
    return string->vm().retainedStrings().atomOfOtherWidth(string);
}

} // namespace JSC
