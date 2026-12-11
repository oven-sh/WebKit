/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTInstance.h"
#include "AOTState.h"
#include "ThreadLocks.h"

// With useJSThreads, what an instance makes at first use and all its threads must agree on (classes and their guards, the
// one closure of a function, built-in cells, global bindings) is under one lock for the VMGroup. The members of those tables
// take it themselves. What compiled code reads of them is single words, each stored after what it points to.

namespace JSC { namespace AOT {

class TablesLocker : public ThreadLocker {
public:
    template<typename StateOrVM>
    ALWAYS_INLINE explicit TablesLocker(StateOrVM& owner)
    {
        if (threadsEnabled()) [[unlikely]] {
            m_word = &wordOf(owner);
            ThreadLocks::lock(*m_word, ThreadLocks::Kind::Engine);
            willChange(owner);
        }
    }

    static void willChange(VM& vm) { vm.rootVM().aotState().tablesArePublished = false; }
    static void willChange(const State& state) { willChange(*state.instance.vm); }
    static ThreadLocks::Word& wordOf(VM& vm) { return vm.rootVM().aotState().tablesLock.word(); }
    static ThreadLocks::Word& wordOf(const State& state) { return wordOf(*state.instance.vm); }
};

class TablesReadLocker : public ThreadLocker {
public:
    template<typename StateOrVM>
    ALWAYS_INLINE explicit TablesReadLocker(StateOrVM& owner)
    {
        if (threadsEnabled()) [[unlikely]] {
            m_word = &TablesLocker::wordOf(owner);
            ThreadLocks::lockShared(*m_word, nullptr);
        }
    }
};

// The State of a shared table is the home's, whichever thread runs.
ALWAYS_INLINE VM& runningVM(const State& state)
{
    return vmOfCurrentThread(*state.instance.vm);
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
