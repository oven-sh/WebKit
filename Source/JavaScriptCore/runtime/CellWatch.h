/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/JSCJSValue.h>
#include <JavaScriptCore/PropertyName.h>
#include <JavaScriptCore/ThreadsEnabled.h>

namespace JSC {

class JSObject;

// Notes which properties of an object other Threads delete or give other attributes.
// To look at the object again would not tell that from what this Thread's own getters and traps have done.
// Used with useJSThreads only. See "Freezing and sealing" in docs/Threads.md.
class CellWatch {
    WTF_MAKE_NONCOPYABLE(CellWatch);
public:
    // Inside a CellLocker of the object. The name is for ownReplacement().
    CellWatch(VM&, JSObject*, UniquedStringImpl* name = nullptr);
    ~CellWatch();

    // What this Thread has last put in place of that property, with other attributes. Empty if it has deleted it.
    // Only for comparing, since the collector does not see it.
    std::optional<JSValue> ownReplacement() const;

    // About the innermost watch of this Thread. False if there is a call to JavaScript in between.
    JSC_THREADS_CALL static bool hasSeenChange(VM&, PropertyName);
    JS_EXPORT_PRIVATE JSC_THREADS_CALL static bool hasSeenChange(VM&, uint32_t index);
    // Whether a key that the object lacks can be skipped.
    JSC_THREADS_CALL static bool explainsAbsence(VM&, PropertyName);
    JSC_THREADS_CALL static bool explainsAbsence(VM&, uint32_t index);
    // A trap has defined the property, so nothing was fitted. What checks its work must not allow for a change either.
    JSC_THREADS_CALL static void ignoreChangesOf(VM&, PropertyName);

    // A store through a proxy uses its watch only to hear that the definition in which it ends has found it out of date.
    void markAsStore();
    bool mustStartOver() const;
    static bool tryStartStoreOver(VM&, JSObject*, PropertyName);

    // For whoever deletes a property or changes its attributes, under the same hold of the object's lock. These do not let go of it.
    enum class Change : bool { Redefinition, Deletion };
    JSC_THREADS_CALL static void note(Change, JSObject*, PropertyName);
    JS_EXPORT_PRIVATE JSC_THREADS_CALL static void note(Change, JSObject*, uint32_t index);
    // Before the structure changes. The first read of a lazy property comes here too, so this notes no more than a watch needs.
    static void noteReplacement(JSObject*, PropertyName, JSValue, unsigned newAttributes);
    // All properties are sealed or frozen at once.
    JSC_THREADS_CALL static void noteSealing(JSObject*);
    static bool isWatched(JSObject*);

    // An object that passes definitions on to another, and is no proxy, calls this before it lists the other's keys.
    // This Thread's watches of the first then cover both. They explain no absence any more, since the first may still show the key.
    ALWAYS_INLINE static void extend(JSObject* from, JSObject* to)
    {
        if (threadsEnabled()) [[unlikely]]
            extendSlow(from, to);
    }

    struct Record;

private:
    JS_EXPORT_PRIVATE JSC_THREADS_CALL static void extendSlow(JSObject* from, JSObject* to);

    // Not on the stack, whose frames can be copied elsewhere while the Thread waits.
    const std::unique_ptr<Record> m_record;
};

} // namespace JSC
