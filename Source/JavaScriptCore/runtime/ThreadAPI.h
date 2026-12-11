/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/RegExpGlobalData.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/WeakRandom.h>

namespace JSC {

class CallFrame;
class Exception;
class InternalFieldTuple;
class ThrowScope;

enum class ThreadClass : uint8_t { Thread, Lock, Condition, ThreadLocal, ConcurrentAccessError };
static constexpr unsigned numberOfThreadClasses = 5;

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

// The compiled program counts on it. See "Threads without hooks" in docs/Threads.md.
JS_EXPORT_PRIVATE bool threadsRunNoHooks();
JS_EXPORT_PRIVATE bool isThreadWithoutHooksSlow(VM&);
ALWAYS_INLINE bool isThreadWithoutHooks(VM& vm) { return threadsEnabled() && isThreadWithoutHooksSlow(vm); }
// Copies errors, arrays and plain objects, up to a limit. Any other object becomes the name of its class.
JS_EXPORT_PRIVATE JSValue copyOfFailure(JSGlobalObject*, JSValue, bool hasPrototype = true);

JS_EXPORT_PRIVATE Exception* throwConcurrentAccessError(JSGlobalObject*, ThrowScope&, const String& message);

// Atomics.<operation>(object, key, ...) for an object that is no typed array.
enum class PropertyAtomic : uint8_t { Add, And, CompareExchange, Exchange, Load, Notify, Or, Store, Sub, Wait, WaitAsync, Xor };
EncodedJSValue performPropertyAtomic(JSGlobalObject*, CallFrame*, PropertyAtomic);

} // namespace JSC
