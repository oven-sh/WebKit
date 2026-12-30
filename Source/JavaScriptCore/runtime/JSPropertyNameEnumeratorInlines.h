/*
 * Copyright (C) 2014-2022 Apple Inc. All rights reserved.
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

#pragma once

#include "JSPropertyNameEnumerator.h"
#include "StructureCreateInlines.h"
#include "VMGroup.h"
#include "VMInlines.h"

#if ENABLE(AOT)
#include "AOTObject.h"
#endif

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

inline Structure* JSPropertyNameEnumerator::createStructure(VM& vm, JSGlobalObject* globalObject, JSValue prototype)
{
    return Structure::create(vm, globalObject, prototype, TypeInfo(CellType, StructureFlags), info());
}

// Null if the names of the base or of one of its prototypes can change while its structure stays the same.
JS_EXPORT_PRIVATE StructureChain* prototypeChainThatDeterminesPropertyNames(VM&, JSGlobalObject*, JSObject* base);
// A hash that changes when a poly proto prototype gets another prototype and then its old one back, which the structures do not show.
JS_EXPORT_PRIVATE uintptr_t versionOfPolyProtosAbove(JSObject* base);
// A read without the lock can have given the new value of a prototype's property before the prototype has the structure with the property's new attributes.
JS_EXPORT_PRIVATE JSC_THREADS_CALL void waitForAttributeChangesAbove(JSObject* base);

inline JSPropertyNameEnumerator* propertyNameEnumerator(JSGlobalObject* globalObject, JSObject* base)
{
    VM& vm = getVM(globalObject);
    auto scope = DECLARE_THROW_SCOPE(vm);

    SharedCellLocker threadLocker { base };
    uint32_t indexedLength = base->getEnumerableLength();

    Structure* structure = base->structure();
    if (!indexedLength) {
        uintptr_t enumeratorAndFlag = structure->cachedPropertyNameEnumeratorAndFlag();
        if (enumeratorAndFlag) {
            if (!(enumeratorAndFlag & StructureRareData::cachedPropertyNameEnumeratorIsValidatedViaTraversingFlag))
                return std::bit_cast<JSPropertyNameEnumerator*>(enumeratorAndFlag);
            StructureChain* chain = structure->prototypeChain(vm, globalObject, base); // Refresh cached structure chain.
            subscriptionFence();
            if (auto* enumerator = structure->cachedPropertyNameEnumerator()) {
                if (!threadsEnabled()) [[likely]]
                    return enumerator;
                // The count before the structures: a change that is over has left its structure.
                WTF::loadLoadFence();
                if (vm.group()->numberOfAttributeChangesOfPrototypes.load(std::memory_order_acquire)) [[unlikely]]
                    waitForAttributeChangesAbove(base);
                // Another thread may have replaced both in between.
                if (structure->prototypeChain(vm, globalObject, base) == chain)
                    return enumerator;
            }
        }
    }

#if ENABLE(AOT)
    if (AOT::Object* compiledObject = AOT::compiledObjectOrNull(base))
        RELEASE_AND_RETURN(scope, compiledObject->propertyNameEnumerator(globalObject));
#endif

    // Only the base is locked. Names are cached if its prototypes have the same structures before and after they are listed.
    StructureChain* chainBeforeGettingPropertyNames = nullptr;
    uintptr_t versionOfPolyProtos = 0;
    uint32_t numberOwnProperties = 0;
    uint32_t* ownPropertyCount = &numberOwnProperties;
    if (threadsEnabled()) [[unlikely]] {
        // While its prototypes are listed, a dictionary can lose a key and be flattened, all with one structure.
        if (structure->isDictionary())
            ownPropertyCount = nullptr;
        if (structure->canCacheOwnPropertyNames())
            versionOfPolyProtos = versionOfPolyProtosAbove(base);
        chainBeforeGettingPropertyNames = prototypeChainThatDeterminesPropertyNames(vm, globalObject, base);
    }

    uint32_t numberStructureProperties = 0;
    PropertyNameArrayBuilder propertyNames(vm, PropertyNameMode::Strings, PrivateSymbolMode::Exclude);
    getEnumerablePropertyNames(globalObject, base, propertyNames, indexedLength, numberStructureProperties, ownPropertyCount);
    RETURN_IF_EXCEPTION(scope, nullptr);

    ASSERT(propertyNames.size() < UINT32_MAX);

    bool sawPolyProto;
    bool successfullyNormalizedChain = normalizePrototypeChain(globalObject, base, sawPolyProto) != InvalidPrototypeChain;

    Structure* structureAfterGettingPropertyNames = base->structure();
    if (structureAfterGettingPropertyNames != structure)
        numberStructureProperties = 0;
    // Asking any other kind of object whether it has a property may make the property, as a static table does, and whoever walks the names is seen to ask.
    if (structureAfterGettingPropertyNames != structure || base->type() != FinalObjectType || !structure->canCacheOwnPropertyNames())
        numberOwnProperties = 0;

    JSPropertyNameEnumerator* enumerator = nullptr;
    if (!indexedLength && !propertyNames.size())
        enumerator = vm.emptyPropertyNameEnumerator();
    else {
        enumerator = JSPropertyNameEnumerator::tryCreate(vm, structureAfterGettingPropertyNames, indexedLength, numberStructureProperties, WTF::move(propertyNames), 0, 0, numberOwnProperties);
        if (!enumerator) [[unlikely]] {
            throwOutOfMemoryError(globalObject, scope);
            return nullptr;
        }
    }
    if (!indexedLength && successfullyNormalizedChain && structureAfterGettingPropertyNames == structure) {
        if (threadsEnabled() && !chainBeforeGettingPropertyNames) [[unlikely]]
            return enumerator;
        EngineLocker watchpointsLocker { EngineLock::Watchpoints };
        StructureChain* chain = structure->prototypeChain(vm, globalObject, base);
        if (threadsEnabled() && (chain != chainBeforeGettingPropertyNames || versionOfPolyProtosAbove(base) != versionOfPolyProtos)) [[unlikely]]
            return enumerator;
        publicationFence();
        if (structure->canCachePropertyNameEnumerator(vm))
            structure->setCachedPropertyNameEnumerator(vm, enumerator, chain);
    }
    return enumerator;
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
