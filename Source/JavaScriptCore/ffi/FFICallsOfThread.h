/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(FFI)

#include "FFIContext.h"
#include "JSThread.h"

namespace JSC::FFI {

class Helper;

// What a Thread has from its first native call until it ends.
//
// A native function may wait for any other Thread, and may count on being called on the same native thread each time. So the Thread keeps
// others off its carrier. If it cannot, it gets a native thread of its own that makes all its calls.
class CallsOfThread final : public ThreadMailbox::Attachment {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(CallsOfThread);
public:
    // Null on the root's thread.
    static CallsOfThread* current();

    explicit CallsOfThread(VM&);
    ~CallsOfThread() final;

    StringArena& arena() { return m_arena; }
    // What a callback has returned lasts until it returns again on this Thread.
    const char* keepReturnedCString(const void* callback, Vector<char>&& characters) { return m_returnedCStrings.set(callback, WTF::move(characters)).iterator->value.begin(); }

    // False if the caller is to make the call. The other Threads of the carrier only run meanwhile if they may change anything.
    // That is read again after each callback.
    bool tryCallOnHelper(const WhileBlocked&, const ScopedLambda<void()>&);
    static bool isOnHelper();
    static void callBackOnThread(const ScopedLambda<void()>&);

private:
    VM& m_vm;
    StringArena m_arena;
    HashMap<const void*, Vector<char>> m_returnedCStrings;
    RefPtr<Helper> m_helper;
    const bool m_hasReservedCarrier;
};

} // namespace JSC::FFI

#endif // ENABLE(FFI)
