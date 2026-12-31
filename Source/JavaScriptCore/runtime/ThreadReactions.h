/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "AOTRemovableFeature.h"
#include "JSPromise.h"
#include "VM.h"
#include "VMGroup.h"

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

    // For a promise that has mayHaveUndeliveredReactionsFlag. True if a reaction that this thread adds now would overtake one that it was sent
    // no later than the promise was settled.
    static bool mustFollowDeliveries(VM&, JSPromise*);
    static void deliverToSelf(VM&, JSPromise*, JSPromise* holderOfReaction);
    // Under the lock of a promise that this thread settles, and whose reactions are its own. Returns a flag to add.
    static ALWAYS_INLINE uint16_t noteOwnSettlement(VM& vm, JSPromise* promise)
    {
        if (!vm.synchronizationState().untakenDeliveries->load(std::memory_order_relaxed)) [[likely]]
            return 0;
        callRemovable<RemovableFeature::Threads, RemovedFeatureStub::Abort, noteSettlement>(vm, promise);
        return JSPromise::mayHaveUndeliveredReactionsFlag;
    }
    // For a promise that was made fulfilled, before another thread can know it.
    static void noteFulfilledPromise(VM& vm, JSPromise* promise) { promise->setFlags(promise->flags() | noteOwnSettlement(vm, promise)); }
    // For a settled promise. Afterwards this thread has been sent all its reactions.
    static void waitUntilSent(JSPromise*);
    static void queueJobs(VM&, JSCell* delivery);
    // From 1. Compared by 32 bits, of which the half behind a number counts as later.
    static uint64_t numberOf(JSCell* delivery);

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
    // In a promise with that flag, the word has the number of the last delivery at that time, and above that who has settled it.
    static std::atomic<uint64_t>& settlement(JSPromise* promise) { return *std::bit_cast<std::atomic<uint64_t>*>(&promise->registrant()); }
    static constexpr uint64_t isBeingSent = 1ull << 63;
    static constexpr unsigned bitsOfNumber = 32;
    // Two threads that live at the same time would have to be 2^21 enlisted ones of a carrier apart, or 1024 carriers.
    static constexpr uint64_t shortened(Registrant settler) { return (settler >> bitsOfSerialNumber & 0x3ff) << 21 | (settler & 0x1fffff); }
    static void noteSettlement(VM&, JSPromise*);

    static JSCell* newDelivery(VM&, JSPromise*, JSPromiseReaction*);
    static void send(VM&, Registrant, JSPromise*, JSPromiseReaction*);
};

} // namespace JSC
