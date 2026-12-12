/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "JSCJSValue.h"
#include "ThreadsEnabled.h"
#include <wtf/ThreadSafeRefCounted.h>

namespace JSC {

class RegExpObject;

// The lastIndex of each RegExpObject that the threads of a group keep overwriting, until the next collection. Each VM stores to a stripe of
// its own, with the time, and the property has the value of the newest. Such an object has its per-cell bit set. See docs/Threads.md.
class StripedLastIndices : public ThreadSafeRefCounted<StripedLastIndices> {
public:
#if ENABLE(AOT) && OS(LINUX) && CPU(X86_64)
    static constexpr bool isSupported = true;
#else
    static constexpr bool isSupported = false;
#endif

    static Ref<StripedLastIndices> create() { return adoptRef(*new StripedLastIndices); }
    ~StripedLastIndices();

    // Of one VM.
    struct Contention {
        unsigned count { 0 };
        uint64_t since { 0 };
    };
    // The thread has found another's store in place of its own. Neither waits nor collects.
    void noteContention(VM&, RegExpObject&, Contention&);

    // These are for an object that has the bit, and fail if it has that for its elements.
    bool tryStore(VM&, RegExpObject&, JSValue);
    JSC_THREADS_CALL JSValue tryLoad(const RegExpObject&) const;

    // With all threads stopped, before any cell is swept.
    void settle();

private:
    struct Stripe;
    struct Property;

    StripedLastIndices() = default;
    Property* find(const RegExpObject&) const;

    // Probed linearly. Only settle() empties a place.
    std::array<std::atomic<Property*>, 64> m_properties { };
};

} // namespace JSC
