/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/ThreadsEnabled.h>

namespace JSC {

class JSCell;
class VM;
struct ClassInfo;

// Thread.restrict() gives an object a subclass of its class, whose method table checks the thread, and the structure flags of
// an exotic object. That keeps it off the fast paths, so no other object pays for a check.
JS_EXPORT_PRIVATE bool isClassOfRestrictedObjects(const ClassInfo*);
JS_EXPORT_PRIVATE JSC_THREADS_CALL bool isRestrictedToThreadSlow(const JSCell*);

// For the fast paths that go by an object's type and prototype alone.
ALWAYS_INLINE bool isRestrictedToThread(const JSCell* cell)
{
    if (threadsEnabled()) [[unlikely]]
        return isRestrictedToThreadSlow(cell);
    return false;
}

// True for any restricted object of a compiled class.
bool isRestrictedToOtherThread(VM&, JSCell*);

} // namespace JSC
