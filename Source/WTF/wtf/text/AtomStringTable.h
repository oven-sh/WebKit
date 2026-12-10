/*
 * Copyright (C) 2004, 2005, 2006, 2007, 2008, 2013 Apple Inc. All rights reserved.
 * Copyright (C) 2010 Patrick Gansterer <paroga@paroga.com>
 * Copyright (C) 2012 Google Inc. All rights reserved.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Library General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Library General Public License for more details.
 *
 * You should have received a copy of the GNU Library General Public License
 * along with this library; see the file COPYING.LIB.  If not, write to
 * the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301, USA.
 *
 */

#pragma once

#include <atomic>
#include <wtf/CompactPtr.h>
#include <wtf/FixedVector.h>
#include <wtf/HashSet.h>
#include <wtf/Lock.h>
#include <wtf/Packed.h>
#include <wtf/Vector.h>
#include <wtf/text/StringHash.h>
#include <wtf/text/StringImpl.h>

namespace WTF {

class AtomStringImpl;
class StringImpl;
class StringView;

class AtomStringTable {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(AtomStringTable);
public:
    // If CompactPtr is 32bit, it is more efficient than PackedPtr (6 bytes).
    // We select underlying implementation based on CompactPtr's efficacy.
    using StringEntry = std::conditional_t<CompactPtrTraits<StringImpl>::is32Bit, CompactPtr<StringImpl>, PackedPtr<StringImpl>>;
    using StringTableImpl = HashSet<StringEntry>;

    WTF_EXPORT_PRIVATE ~AtomStringTable();

    // Empty while the table is shared.
    StringTableImpl& table() LIFETIME_BOUND { return m_table; }

    // Between these calls the table can be the current one of several threads. It then holds a reference to each atom, so that
    // no thread can find one that another is destroying.
    WTF_EXPORT_PRIVATE void startSharing();
    WTF_EXPORT_PRIVATE void stopSharing();
    // No other thread may be using an atom that it holds no reference to.
    WTF_EXPORT_PRIVATE void removeUnusedSharedAtoms(bool evenIfFewWereAdded);
    void holdAtomOfStaticString(StringImpl& atom)
    {
        Locker locker { m_atomsOfStaticStringsLock };
        m_atomsOfStaticStrings.append(atom);
    }

#if USE(BUN_JSC_ADDITIONS)
    // Static atoms in read-only memory are in no table, and every thread has the same ones. A table that has no atom with the characters
    // asks this function for one before it makes its own. Null in a process without such atoms.
    using ReadOnlyAtomLookup = AtomStringImpl* (*)(StringView, unsigned hash);
    static ReadOnlyAtomLookup readOnlyAtomLookup() { return s_readOnlyAtomLookup.load(std::memory_order_relaxed); }
    // What the table of the calling thread made earlier with the characters of a read-only atom stops being an atom, as it does when its table dies.
    WTF_EXPORT_PRIVATE static void setReadOnlyAtomLookup(ReadOnlyAtomLookup);
#endif

private:
#if USE(BUN_JSC_ADDITIONS)
    WTF_EXPORT_PRIVATE static std::atomic<ReadOnlyAtomLookup> s_readOnlyAtomLookup;
#endif

    friend class AtomStringTableLocker;

    struct Shard {
        StringTableImpl table;
        unsigned sizeAfterLastRemoval { 0 };
        Lock lock;
        std::array<uint8_t, 48> padding;
    };
    static constexpr unsigned numberOfShards = 256;
    // A string's hash has 24 bits, and a table uses the low ones.
    Shard& shardFor(unsigned hash) { return m_shards[(hash >> 16) % numberOfShards]; }

    StringTableImpl m_table;
    FixedVector<Shard> m_shards;
    unsigned m_numberOfSharers { 0 };
    Lock m_atomsOfStaticStringsLock;
    Vector<Ref<StringImpl>> m_atomsOfStaticStrings;
};

}
using WTF::AtomStringTable;
