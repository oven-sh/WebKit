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

#include "config.h"
#include <wtf/text/AtomStringTable.h>

#include <wtf/Threading.h>
#include <wtf/text/AtomStringImpl.h>
#include <wtf/text/StringView.h>

namespace WTF {

#if USE(BUN_JSC_ADDITIONS)
constinit std::atomic<AtomStringTable::ReadOnlyAtomLookup> AtomStringTable::s_readOnlyAtomLookup { nullptr };

void AtomStringTable::setReadOnlyAtomLookup(ReadOnlyAtomLookup lookup)
{
    if (readOnlyAtomLookup() == lookup)
        return;
    if (lookup) {
        StringTableImpl& table = Thread::currentSingleton().atomStringTable()->table();
        auto isReplaced = [&](const StringEntry& entry) {
            SUPPRESS_UNCOUNTED_LOCAL StringImpl* string = entry.get();
            return !string->isStatic() && lookup(StringView(*string), string->existingHash());
        };
        bool replacesAny = false;
        for (const StringEntry& entry : table)
            replacesAny |= isReplaced(entry);
        if (replacesAny) {
            table.removeIf([&](const StringEntry& entry) {
                if (!isReplaced(entry))
                    return false;
                SUPPRESS_UNCOUNTED_LOCAL StringImpl* string = entry.get();
                string->setIsAtom(false);
                return true;
            });
        }
    }
    s_readOnlyAtomLookup.store(lookup, std::memory_order_release);
}
#endif

void AtomStringTable::startSharing()
{
    if (!m_shared)
        m_shared = makeUnique<Shared>();
    ++m_shared->numberOfSharers;
    StringImpl::willShareReferencesBetweenThreads();
    for (auto& string : std::exchange(m_table, { })) {
        string->ref();
        m_shared->shardFor(string->existingHash()).table.add(string);
    }
}

void AtomStringTable::stopSharing()
{
    if (--m_shared->numberOfSharers)
        return;
    Vector<Ref<StringImpl>> references;
    auto shared = WTF::move(m_shared);
    for (auto& shard : shared->shards) {
        for (auto& string : shard.table) {
            m_table.add(string);
            references.append(adoptRef(*string.get()));
        }
    }
    AtomStringTable* previous = Thread::currentSingleton().setCurrentAtomStringTable(this);
    references.clear();
    Thread::currentSingleton().setCurrentAtomStringTable(previous);
}

void AtomStringTable::willBeUsedInParallel()
{
    static constinit std::atomic<int> budget { 256 * 1024 };
    m_shared->isUsedInParallel.store(true, std::memory_order_relaxed);
    for (auto& shard : m_shared->shards) {
        Locker locker { shard.lock };
        for (auto& string : shard.table)
            string->tryMakeImmortal(budget);
    }
}

size_t AtomStringTable::approximateSizeOf(const StringImpl& atom)
{
    return sizeof(StringImpl) + atom.length();
}

// If the table has the only reference, the only way to another is a lookup, which takes the lock.
Vector<Ref<StringImpl>> AtomStringTable::Shard::takeUnusedAtoms()
{
    Vector<Ref<StringImpl>> unused;
    bytesUntilRemoval = minimumBytesBetweenRemovals;
    table.removeIf([&](const StringEntry& string) {
        if (!string->hasOneRef()) {
            bytesUntilRemoval += approximateSizeOf(*string.get());
            return false;
        }
        string->setIsAtom(false);
        unused.append(adoptRef(*string.get()));
        return true;
    });
    return unused;
}

void AtomStringTable::removeUnusedSharedAtoms(bool evenIfFewWereAdded)
{
    // A shard keeps its last atoms until it gets more, however large they are.
    if (!evenIfFewWereAdded && m_shared->bytesOfNewLargeAtoms.load(std::memory_order_relaxed) < 16 * MB)
        return;
    m_shared->bytesOfNewLargeAtoms.store(0, std::memory_order_relaxed);
    for (auto& shard : m_shared->shards) {
        Vector<Ref<StringImpl>> unused;
        Locker locker { shard.lock };
        unused = shard.takeUnusedAtoms();
    }
}

unsigned AtomStringTable::lengthOfLongestAtom()
{
    unsigned result = 0;
    auto measure = [&](StringTableImpl& table) {
        for (auto& string : table)
            result = std::max(result, string->length());
    };
    measure(m_table);
    if (m_shared) {
        for (auto& shard : m_shared->shards) {
            Locker locker { shard.lock };
            measure(shard.table);
        }
    }
    return result;
}

AtomStringTable::~AtomStringTable()
{
    for (const auto& string : m_table) {
        // Static strings are immortal and their atom flag was set at construction
        // time (via StringImpl::StringAtom), not by setIsAtom(). Skip them here
        // since setIsAtom() asserts !isStatic().
        if (!string->isStatic())
            string->setIsAtom(false);
    }
}

}
