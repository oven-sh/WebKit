/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTID.h"
#include <wtf/BitVector.h>
#include <wtf/Vector.h>

namespace JSC { namespace AOT { namespace Typed {

// Finds the caught values that a function does nothing with but throw them again.
class CaughtValues {
    WTF_MAKE_NONCOPYABLE(CaughtValues);
public:
    CaughtValues() = default;

    void noteUse(ValueID value) { m_used.set(value.index()); }
    void noteThrowOutOfFunction(ValueID value) { m_leaving.set(value.index()); }
    void noteFlow(ValueID from, ValueID to) { m_flows.append({ from, to }); }

    void finish()
    {
        bool changed;
        do {
            changed = false;
            for (auto [from, to] : m_flows) {
                if (m_used.get(to.index()) && !m_used.set(from.index()))
                    changed = true;
                if (m_leaving.get(to.index()) && !m_leaving.set(from.index()))
                    changed = true;
            }
        } while (changed);
    }

    bool isOnlyThrownAgain(ValueID value) const { return !m_used.get(value.index()); }
    bool isThrownOutOfFunction(ValueID value) const { return m_leaving.get(value.index()); }

private:
    struct Flow {
        ValueID from;
        ValueID to;
    };

    BitVector m_used;
    BitVector m_leaving;
    Vector<Flow, 16> m_flows;
};

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
