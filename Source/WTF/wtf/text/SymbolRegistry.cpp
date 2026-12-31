/*
 * Copyright (C) 2015 Yusuke Suzuki <utatane.tea@gmail.com>.
 * Copyright (C) 2022 Apple Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS ``AS IS''
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR ITS CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include <wtf/text/SymbolRegistry.h>

#include <atomic>
#include <wtf/NeverDestroyed.h>
#include <wtf/text/SymbolImpl.h>
#include <wtf/text/UniquedStringTable.h>
#include <wtf/text/WTFString.h>

namespace WTF {

using SymbolRegistryTable = UniquedStringTable<RegisteredSymbolImpl>;

static ALWAYS_INLINE SymbolRegistryTable& symbolTable(SymbolRegistry::Type type)
{
    if (type == SymbolRegistry::Type::Private) {
        static NeverDestroyed<SymbolRegistryTable> privateTable;
        return privateTable;
    }
    static NeverDestroyed<SymbolRegistryTable> publicTable;
    return publicTable;
}

#if USE(BUN_JSC_ADDITIONS)
// Threads that call Symbol.for() would wait for each other at the lock of one table, so they have 16. A program without
// threads has one, so that the address of its lock does not wait for the hash of the key.
using StripedSymbolRegistryTable = StripedUniquedStringTable<RegisteredSymbolImpl, 4>;
static constinit std::atomic<StripedSymbolRegistryTable*> stripedPublicTable { nullptr };

void SymbolRegistry::willBeUsedByThreads()
{
    ASSERT(symbolTable(Type::Public).isEmpty());
    static NeverDestroyed<StripedSymbolRegistryTable> table;
    stripedPublicTable.store(&table.get(), std::memory_order_relaxed);
}

// Out of line, so that symbolForKey() stays small enough to be inlined for a program without threads.
static NEVER_INLINE decltype(auto) withStripedTable(StripedSymbolRegistryTable& table, auto functor)
{
    return functor(table);
}
#endif

static ALWAYS_INLINE decltype(auto) withPublicTable(NOESCAPE const auto& functor)
{
#if USE(BUN_JSC_ADDITIONS)
    if (auto* table = stripedPublicTable.load(std::memory_order_relaxed)) [[unlikely]]
        return withStripedTable(*table, functor);
#endif
    return functor(symbolTable(SymbolRegistry::Type::Public));
}

Ref<RegisteredSymbolImpl> SymbolRegistry::createSymbol(StringImpl& key, unsigned hash, SymbolImpl::Flags flags)
{
    return RegisteredSymbolImpl::create(key, hash, flags);
}

template<SymbolRegistry::Type type>
struct RegisteredSymbolTranslator {
    static unsigned hash(const StringImpl* key) { return key->hash(); }
    NODELETE static bool equal(const SymbolRegistryTable::StringEntry& entry, const StringImpl* key)
    {
        return WTF::equal(entry.get(), key);
    }
    static void translate(SymbolRegistryTable::StringEntry* location, const StringImpl* key, unsigned hash)
    {
        Ref symbol = SymbolRegistry::createSymbol(*const_cast<StringImpl*>(key), hash, static_cast<SymbolImpl::Flags>(type));
        std::construct_at(location, &symbol.leakRef());
    }
};

Ref<RegisteredSymbolImpl> SymbolRegistry::symbolForKey(StringImpl& rep)
{
    return withPublicTable([&](auto& table) {
        return table.template add<const StringImpl*, RegisteredSymbolTranslator<Type::Public>>(&rep);
    });
}

Ref<RegisteredSymbolImpl> SymbolRegistry::privateSymbolForKey(StringImpl& rep)
{
    return symbolTable(Type::Private).add<const StringImpl*, RegisteredSymbolTranslator<Type::Private>>(&rep);
}

RefPtr<RegisteredSymbolImpl> SymbolRegistry::lookUp(StringImpl& rep)
{
    return withPublicTable([&](auto& table) {
        return table.lookUp(rep);
    });
}

RefPtr<RegisteredSymbolImpl> SymbolRegistry::lookUpPrivate(StringImpl& rep)
{
    return symbolTable(Type::Private).lookUp(rep);
}

void SymbolRegistry::remove(RegisteredSymbolImpl& uid)
{
    ASSERT(uid.isRegistered());
    if (uid.isPrivate()) {
        symbolTable(Type::Private).remove(&uid);
        return;
    }
    withPublicTable([&](auto& table) {
        table.remove(&uid);
    });
}

} // namespace WTF
