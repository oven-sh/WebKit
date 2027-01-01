/*
 * Copyright (C) 2025 Apple Inc. All rights reserved.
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
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "ConcatKeyAtomStringCache.h"

#include "SlotVisitorInlines.h"
#include <wtf/TZoneMallocInlines.h>

#if USE(BUN_JSC_ADDITIONS)
#include "JSCInlines.h"
#endif

namespace JSC {

WTF_MAKE_TZONE_ALLOCATED_IMPL(ConcatKeyAtomStringCache);

template<typename Visitor>
void ConcatKeyAtomStringCache::visitAggregateImpl(Visitor& visitor)
{
    {
        Locker locker { m_lock };
        for (auto& entry : m_cache)
            visitor.appendUnbarriered(entry.value);
    }
    for (auto& entry : m_quickCache) {
        visitor.append(entry.m_key);
        visitor.append(entry.m_value);
    }
}

DEFINE_VISIT_AGGREGATE(ConcatKeyAtomStringCache);

#if USE(BUN_JSC_ADDITIONS)
template<typename CharacterType>
bool ConcatKeyAtomStringCache::isLastRopeKeyAbsent(VM& vm, JSValue base, Lookup lookup)
{
    auto* key = static_cast<JSRopeString*>(vm.lastRopeKey.string);
    std::array<CharacterType, JSString::maxLengthForOnStackResolve> buffer;
    auto characters = std::span { buffer }.first(key->length());
    key->JSString::resolveToBuffer(characters);
    WTF::HashTranslatorCharBuffer<CharacterType> name { characters };

    RefPtr<AtomStringImpl> atom;
    if (base.isObject() && ++vm.lastRopeKey.readCount <= maxReadsOfRope && !parseIndex(name.characters)) {
        JSObject* object = asObject(base);
        while (true) {
            Structure* structure = object->structure();
            if (structure->typeInfo().overridesGetOwnPropertySlot() || structure->typeInfo().overridesGetPrototype() || structure->hasNonReifiedStaticProperties() || structure->isCompiledStructure())
                break;
            atom = structure->findPropertyName(vm, name);
            if (atom)
                break;
            JSValue prototype = structure->storedPrototype(object);
            if (lookup == Lookup::OwnProperties || !prototype.isObject())
                return true;
            object = asObject(prototype);
        }
    }

    if (!atom) {
        vm.lastRopeKey.site->didWasteRope();
        atom = AtomStringImpl::add(name);
    }
    vm.lastRopeKey = { };
    size_t sizeToReport = atom->hasOneRef() ? atom->cost() : 0;
    key->convertToNonRope(WTF::move(atom));
    vm.heap.reportExtraMemoryAllocated(key, sizeToReport);
    return false;
}

bool ConcatKeyAtomStringCache::isLastRopeKeyAbsent(VM& vm, JSValue base, Lookup lookup)
{
    JSString* key = vm.lastRopeKey.string;
    if (!key->isRope())
        return false;
    // A property table may have to be made, and a collection would clear lastRopeKey.
    DeferGC deferGC(vm);
    return key->is8Bit() ? isLastRopeKeyAbsent<Latin1Character>(vm, base, lookup) : isLastRopeKeyAbsent<char16_t>(vm, base, lookup);
}
#endif

}
