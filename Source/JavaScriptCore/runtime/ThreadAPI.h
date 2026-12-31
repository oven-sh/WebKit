/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/RegExpGlobalData.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/WeakRandom.h>

namespace JSC {

class ArgList;
class CallFrame;
class ErrorSettings;
class Exception;
class InternalFieldTuple;
class ThrowScope;

enum class ThreadClass : uint8_t { Thread, Lock, Condition, ThreadLocal, ConcurrentAccessError, LockWaiters };
static constexpr unsigned numberOfThreadClasses = 6;

// The members of JSGlobalObject that a thread started by `new Thread` has its own of.
struct ThreadRealmState {
    WTF_MAKE_STRUCT_TZONE_ALLOCATED(ThreadRealmState);

    explicit ThreadRealmState(JSGlobalObject*);
    void reset(JSGlobalObject*);
    DECLARE_VISIT_AGGREGATE;

    RegExpGlobalData& regExpGlobalDataIn(JSGlobalObject* realm)
    {
        if (realm != realmOfLastRegExpGlobalData) [[unlikely]]
            findRegExpGlobalData(realm);
        return *lastRegExpGlobalData;
    }
    void findRegExpGlobalData(JSGlobalObject*);

    JSGlobalObject* realmOfLastRegExpGlobalData { nullptr };
    RegExpGlobalData* lastRegExpGlobalData { nullptr };
    WeakRandom weakRandom;
    InternalFieldTuple* asyncContextData { nullptr };
};

void installThreadAPI(VM&, JSGlobalObject*);
JS_EXPORT_PRIVATE Exception* throwConcurrentAccessError(JSGlobalObject*, ThrowScope&, const String& message);

// Atomics.<operation>(object, key, ...) for an object that is no typed array.
enum class PropertyAtomic : uint8_t { Add, And, CompareExchange, Exchange, Load, Notify, Or, Store, Sub, Wait, WaitAsync, Xor };
EncodedJSValue performPropertyAtomic(JSGlobalObject*, CallFrame*, PropertyAtomic);
EncodedJSValue performPropertyAtomic(JSGlobalObject*, const ArgList&, PropertyAtomic);
JSC_DECLARE_HOST_FUNCTION(atomicsWaitOnProperty);

} // namespace JSC
