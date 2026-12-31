/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "JSPromise.h"

namespace JSC {

// A reaction to a promise runs on the thread that has added it, its registrant. See "Promises and generators" in docs/Threads.md.
class ThreadReactions {
public:
    // That of a Thread is the index of its carrier above a serial number, and fits in a double.
    using Registrant = uint64_t;
    static constexpr Registrant unknown = 0;
    static constexpr Registrant root = 1;
    static constexpr Registrant whoeverSettles = 2;
    static constexpr unsigned bitsOfSerialNumber = 36;
    // In a promise whose list also has reactions of others. Each run of those lies behind a marker.
    static constexpr Registrant followsOthers = 1ull << 52;

    // These two are for a pending promise, under its lock.
    static void willAdd(VM&, JSPromise*);
    // False if all reactions are this thread's. Otherwise it has let go of the lock.
    static bool trySettleForOthers(VM&, JSPromise*, JSPromise::Status, JSValue, CellLocker&);

    // In front of adding a reaction to a promise that has mayHaveUndeliveredReactionsFlag.
    static void queueEarlierReactions(VM&, JSPromise*);
    // For a settled promise. Afterwards this thread has been sent all its reactions.
    static void waitUntilSent(JSPromise*);
    static void queueJobs(VM&, JSCell* delivery);

    // For the module loader's native reactions, which must not wait for this thread. No script runs in it.
    class WhoeverSettlesScope {
        WTF_MAKE_NONCOPYABLE(WhoeverSettlesScope);
    public:
        explicit WhoeverSettlesScope(VM& vm)
            : m_registrant(vm.synchronizationState().registrant)
        {
            m_registrant = whoeverSettles;
        }
        ~WhoeverSettlesScope() { m_registrant = unknown; }

    private:
        Registrant& m_registrant;
    };

private:
    // In a promise with that flag, the word counts its deliveries whose jobs have not been queued.
    static std::atomic<uint64_t>& undelivered(JSPromise* promise) { return *std::bit_cast<std::atomic<uint64_t>*>(&promise->registrant()); }
    static constexpr uint64_t isBeingSent = 1ull << 62;

    static void send(VM&, Registrant, JSPromise*, JSPromiseReaction*);
};

} // namespace JSC
