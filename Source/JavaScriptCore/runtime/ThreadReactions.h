/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "JSPromise.h"

namespace JSC {

class JSFullPromiseReaction;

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
    // In a promise that a job in the queue of a blocked thread leads to.
    static constexpr Registrant isWatched = 1ull << 53;
    static constexpr Registrant flags = followsOthers | isWatched;

    // These two are for a pending promise, under its lock.
    static void willAdd(VM&, JSPromise*);
    // False if all reactions are this thread's. Otherwise it has let go of the lock.
    static bool trySettleForOthers(VM&, JSPromise*, JSPromise::Status, JSValue, CellLocker&);
    // For resolving another thread's promise with a promise, since this thread may block before it gets to that job.
    static bool tryAdoptAtOnce(VM&, JSPromise*, JSPromise* resolution);

    // In front of adding a reaction to a promise that has mayHaveUndeliveredReactionsFlag.
    static void queueEarlierReactions(VM&, JSPromise*);

    // Some reactions, the settled promise, and the step that has settled that.
    using Delivery = JSFullPromiseReaction;
    static void queueJobs(VM&, Delivery*);

    // For a blocked thread. Runs the jobs of its queue that call no script and that another thread waits for. False if there was none.
    static bool takeQueuedSteps(VM&);
    static bool mayHaveQueuedSteps(VM&);

    // For native reactions that must not wait for this thread. No script runs in it.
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
    // In a promise with that flag, the word counts its deliveries and steps that are not done, and the promises which those steps have left so.
    static std::atomic<uint64_t>& undelivered(JSPromise* promise) { return *std::bit_cast<std::atomic<uint64_t>*>(&promise->registrant()); }
    static constexpr uint64_t isBeingSent = 1ull << 62;
    static Delivery* createDelivery(VM&, JSPromise*, JSPromiseReaction*, Delivery* cause);
    static void countDown(JSPromise*, Delivery* cause);

    static void send(VM&, Registrant, JSPromise*, JSPromiseReaction*, Delivery* cause);
    using QueuedAdopters = HashMap<JSPromise*, Vector<JSPromise*, 1>>;
    static bool leadsToOtherThread(VM&, JSPromise*, const QueuedAdopters&, HashMap<JSPromise*, bool>& known);
};

} // namespace JSC
