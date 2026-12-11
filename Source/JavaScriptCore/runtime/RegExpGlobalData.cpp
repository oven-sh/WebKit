/*
 * Copyright (C) 2019-2021 Apple Inc. All rights reserved.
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
#include "RegExpGlobalData.h"

#include "AOTImage.h"
#include "AOTRemovableFeature.h"
#include "JSCInlines.h"
#include "LocalCollector.h"
#include "RegExpGlobalDataInlines.h"
#include "VMGroup.h"

namespace JSC {

template<typename Visitor>
void RegExpGlobalData::visitAggregateImpl(Visitor& visitor)
{
    m_cachedResult.visitAggregate(visitor);
    m_substringGlobalAtomCache.visitAggregate(visitor);
}

DEFINE_VISIT_AGGREGATE(RegExpGlobalData);

void RegExpGlobalData::reset(VM& vm, JSGlobalObject* owner)
{
    m_cachedResult.record(vm, owner, nullptr, jsEmptyString(vm), MatchResult(0, 0), /* oneCharacterMatch */ false);
    m_substringGlobalAtomCache.clear();
    m_multiline = false;
}

RegExpGlobalData& RegExpGlobalDataOfThreads::ensure(VM& vm, JSGlobalObject* owner)
{
    unsigned index = vm.groupMember()->index();
    RegExpGlobalData* data;
    {
        Locker locker { m_lock };
        if (index >= m_data.size())
            m_data.grow(index + 1);
        if (m_data[index])
            return *m_data[index];
        m_data[index] = makeUnique<RegExpGlobalData>();
        data = m_data[index].get();
    }
#if ENABLE(AOT)
    // A local collection finds the last match through the realm's instance.
    if (auto* local = vm.heap.localCollectorEvenIfSuspended(); local && !owner->aotHomeInstance())
        local->leaveToGlobalCollector();
#endif
    data->reset(vm, owner);
    return *data;
}

template<typename Visitor>
void RegExpGlobalDataOfThreads::visitAggregateImpl(Visitor& visitor)
{
    if (!threadsEnabled())
        return;
    Locker locker { m_lock };
    for (auto& data : m_data) {
        if (data)
            data->visitAggregate(visitor);
    }
}

DEFINE_VISIT_AGGREGATE(RegExpGlobalDataOfThreads);

void RegExpGlobalData::willReadLegacyStatics(VM& vm)
{
#if ENABLE(AOT)
    const AOT::Image* image = vm.aotState().image;
    RELEASE_ASSERT(!image || !(image->programTables().flags & AOT::ProgramTables::neverReadsLegacyRegExpStatics));
#else
    UNUSED_PARAM(vm);
#endif
}

NEVER_INLINE JSValue RegExpGlobalData::getBackref(JSGlobalObject* globalObject, unsigned i)
{
    JSC_REMOVABLE_DEFINITION(RegExp, &RegExpGlobalData::getBackref);
    willReadLegacyStatics(globalObject->vm());
    if (!i)
        return m_cachedResult.lastMatch(globalObject, globalObject);

    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    JSArray* array = m_cachedResult.lastResult(globalObject, globalObject);
    RETURN_IF_EXCEPTION(scope, { });

    if (i < array->length()) {
        JSValue result = JSValue(array).get(globalObject, i);
        RETURN_IF_EXCEPTION(scope, { });
        ASSERT(result.isString() || result.isUndefined());
        if (!result.isUndefined())
            return result;
    }
    return jsEmptyString(vm);
}

NEVER_INLINE JSValue RegExpGlobalData::getLastParen(JSGlobalObject* globalObject)
{
    JSC_REMOVABLE_DEFINITION(RegExp, &RegExpGlobalData::getLastParen);
    willReadLegacyStatics(globalObject->vm());
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    JSArray* array = m_cachedResult.lastResult(globalObject, globalObject);
    RETURN_IF_EXCEPTION(scope, { });

    unsigned length = array->length();
    if (length > 1) {
        JSValue result = JSValue(array).get(globalObject, length - 1);
        RETURN_IF_EXCEPTION(scope, { });
        ASSERT(result.isString() || result.isUndefined());
        if (!result.isUndefined())
            return result;
    }
    return jsEmptyString(vm);
}

NEVER_INLINE JSValue RegExpGlobalData::getLeftContext(JSGlobalObject* globalObject)
{
    JSC_REMOVABLE_DEFINITION(RegExp, &RegExpGlobalData::getLeftContext);
    willReadLegacyStatics(globalObject->vm());
    return m_cachedResult.leftContext(globalObject, globalObject);
}

NEVER_INLINE JSValue RegExpGlobalData::getRightContext(JSGlobalObject* globalObject)
{
    JSC_REMOVABLE_DEFINITION(RegExp, &RegExpGlobalData::getRightContext);
    willReadLegacyStatics(globalObject->vm());
    return m_cachedResult.rightContext(globalObject, globalObject);
}

} // namespace JSC
