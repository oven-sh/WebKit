/*
 * Copyright (C) 2017-2023 Apple Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS ``AS IS''
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR ITS CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#pragma once

#include "MarkingConstraint.h"
#include "MarkingConstraintExecutorPair.h"
#include <wtf/BitVector.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/Vector.h>

namespace JSC {

class MarkingConstraintSolver;

class MarkingConstraintSet {
    WTF_MAKE_TZONE_ALLOCATED(MarkingConstraintSet);
    WTF_MAKE_NONCOPYABLE(MarkingConstraintSet);
public:
    MarkingConstraintSet();
    ~MarkingConstraintSet();
    
    void didStartMarking();
    
    void add(Heap&, std::unique_ptr<MarkingConstraint>);

    // Removes every constraint the heap added.
    void remove(Heap&);

    // The following functions are only used by the real GC via the MarkingConstraintSolver.
    // Hence, we only need the SlotVisitor version.

    // Assuming that the mark stacks are all empty, this will give you a guess as to whether or
    // not the wavefront is advancing.
    bool isWavefrontAdvancing(SlotVisitor&);
    bool isWavefrontRetreating(SlotVisitor& visitor) { return !isWavefrontAdvancing(visitor); }

    // Returns true if this executed all constraints and none of them produced new work. This
    // assumes that you've alraedy visited roots and drained from there.
    bool executeConvergence(SlotVisitor&);

    // For HelpingThreads. The first leaves the concurrent constraints of some threads, by VMGroupMember::index(), to the second,
    // which can run at the same time and is given what iteration() was before.
    bool executeConvergenceExceptForThreads(SlotVisitor&, const BitVector&);
    void executeConstraintsOfThread(Heap&, unsigned iteration, SlotVisitor&);
    unsigned iteration() const { return m_iteration; }
    // The next iteration executes all roots, whatever the first of them finds, and the one after that can converge.
    void executeRootsNext();

    // This function is only used by the verifier GC via Heap::verifyGC().
    // Hence, we only need the AbstractSlotVisitor version.

    // Simply runs all constraints without any shenanigans.
    void executeAllSynchronously(AbstractSlotVisitor&);

private:
    friend class MarkingConstraintSolver;
    class ConstraintOfThreads;

    bool executeConvergenceImpl(SlotVisitor&);
    
    BitVector m_unexecutedRoots;
    BitVector m_unexecutedOutgrowths;
    Vector<std::unique_ptr<MarkingConstraint>> m_set;
    Vector<MarkingConstraint*> m_ordered;
    Vector<MarkingConstraint*> m_outgrowths;
    Vector<ConstraintOfThreads*> m_constraintsOfThreads;
    Vector<Vector<MarkingConstraint*>> m_concurrentConstraintsByThread;
    const BitVector* m_threadsLeftOut { nullptr };
    unsigned m_iteration { 1 };
    bool m_skipsSecondIteration { false };
};

} // namespace JSC

