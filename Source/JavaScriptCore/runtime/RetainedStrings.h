/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <wtf/HashMap.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/Vector.h>
#include <wtf/text/AtomStringImpl.h>

namespace JSC {

class Heap;
class JSString;
class MarkedBlockSet;

// With useJSThreads. StringImpls that a thread keeps alive for as long as a JSString that does not point to them. Code that
// runs no JavaScript takes the characters of a live JSString to stay where they are, whatever other threads do with it.
class RetainedStrings {
    WTF_MAKE_NONCOPYABLE(RetainedStrings);
    WTF_MAKE_TZONE_ALLOCATED(RetainedStrings);
public:
    RetainedStrings() = default;

    void addReplacedImpl(const JSString* owner, Ref<StringImpl>&& impl) { m_entries.append({ owner, WTF::move(impl) }); }
    void addAtomOfOtherWidth(const JSString* owner, AtomStringImpl&);
    AtomStringImpl* atomOfOtherWidth(const JSString* owner) const { return m_atomsOfOtherWidth.get(owner); }

    void removeDeadOwners(Heap&);
    // Outside the pause.
    void releaseUnused() { m_unused.clear(); }

    // A substring on a stack keeps its base alive even when it has been resolved, because there can be a view of it.
    static JSString* formerSubstringBase(const MarkedBlockSet&, const JSString* stringOnStack);

private:
    struct Entry {
        const JSString* owner;
        Ref<StringImpl> impl;
    };
    Vector<Entry> m_entries;
    size_t m_numberOfOldEntries { 0 };
    HashMap<const JSString*, AtomStringImpl*> m_atomsOfOtherWidth;
    Vector<Ref<StringImpl>> m_unused;
};

} // namespace JSC
