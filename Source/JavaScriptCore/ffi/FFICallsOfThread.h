/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(FFI)

#include "FFIContext.h"
#include "JSFFICallback.h"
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
    // What a callback has returned lasts until it returns again on this Thread, or at least until the callback has been collected and no native
    // function runs on this Thread.
    const char* keepReturnedCString(LifeOfCallback& callback, Vector<char>&& characters)
    {
        m_costSincePruning += costOfEntry + characters.size();
        return m_returnedCStrings.set(callback, WTF::move(characters)).iterator->value.begin();
    }

    void willCall()
    {
        if (!m_callDepth++ && m_costSincePruning >= m_costToPruneAt) [[unlikely]]
            pruneReturnedCStrings();
    }
    void didCall() { --m_callDepth; }

    // False if the caller is to make the call. The other Threads of the carrier only run meanwhile if they may change anything.
    bool tryCallOnHelper(WhileBlocked, const ScopedLambda<void()>&);
    static bool isOnHelper();
    static void callBackOnThread(const ScopedLambda<void()>&);

private:
    static constexpr size_t minimumCostToPruneAt = 16 * KB;
    static constexpr size_t costOfEntry = 128;

    void pruneReturnedCStrings();

    VM& m_vm;
    StringArena m_arena;
    HashMap<Ref<LifeOfCallback>, Vector<char>> m_returnedCStrings;
    size_t m_costSincePruning { 0 };
    size_t m_costToPruneAt { minimumCostToPruneAt };
    unsigned m_callDepth { 0 };
    RefPtr<Helper> m_helper;
    const bool m_hasReservedCarrier;
};

} // namespace JSC::FFI

#endif // ENABLE(FFI)
