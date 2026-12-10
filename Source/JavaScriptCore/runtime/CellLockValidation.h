/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/ThreadsEnabled.h>
#include <wtf/ForbidHeapAllocation.h>
#include <wtf/Noncopyable.h>

namespace JSC {

class JSCell;

// With validateCellLocks, a build with assertions reports each place that uses the storage of an object without its lock.
// No second thread is needed. An object that the running host function or slow path has made itself is exempt.
namespace CellLockValidation {

enum class Access : bool { Read, Write };

#if ASSERT_ENABLED
JS_EXPORT_PRIVATE void didCreateSlow(const JSCell*);
JS_EXPORT_PRIVATE void willAccessSlow(const JSCell*, Access);
JS_EXPORT_PRIVATE void addExemptions(int);
#endif

ALWAYS_INLINE void didCreate([[maybe_unused]] const JSCell* cell)
{
#if ASSERT_ENABLED
    if (Options::validateCellLocks()) [[unlikely]]
        didCreateSlow(cell);
#endif
}

SUPPRESS_NODELETE ALWAYS_INLINE void willAccess([[maybe_unused]] const JSCell* cell, [[maybe_unused]] Access access)
{
#if ASSERT_ENABLED
    if (Options::validateCellLocks()) [[unlikely]]
        willAccessSlow(cell, access);
#endif
}

ALWAYS_INLINE void willRead(const JSCell* cell) { willAccess(cell, Access::Read); }
ALWAYS_INLINE void willWrite(const JSCell* cell) { willAccess(cell, Access::Write); }

} // namespace CellLockValidation

// Around code that is right without the lock: it checks the header afterwards, or no other thread can reach the object.
class UnlockedCellAccessScope {
    WTF_MAKE_NONCOPYABLE(UnlockedCellAccessScope);
    WTF_FORBID_HEAP_ALLOCATION;
public:
    ALWAYS_INLINE UnlockedCellAccessScope() { add(1); }
    ALWAYS_INLINE ~UnlockedCellAccessScope() { add(-1); }

private:
    ALWAYS_INLINE static void add([[maybe_unused]] int count)
    {
#if ASSERT_ENABLED
        if (Options::validateCellLocks()) [[unlikely]]
            CellLockValidation::addExemptions(count);
#endif
    }
};

} // namespace JSC
