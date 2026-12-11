/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTBursts.h"
#include "AOTOperationEmitter.h"

namespace JSC { namespace AOT { namespace Typed {

class BurstEmitter final : public OperationEmitter {
public:
    // The longest that a collection or a thread that reshapes a list waits, and that a write goes unseen.
    static constexpr int32_t turnsBetweenPauses = 2048;

    explicit BurstEmitter(CodeGenerator& generator)
        : OperationEmitter(generator)
    {
    }

    static const Bursts::Part* partOf(const Code& code, ValueID id) { return id && code.bursts() ? code.bursts()->find(id) : nullptr; }

    void setTurnsLeft(int32_t);
    void checkCall(const OperationContext&, std::optional<AOT::Entry>, bool mayCollect);
    void generateGuard(const ValueContext&);
    void generateEnd(const ValueContext&);
    void generateAccess(const ValueContext&, const Bursts::Part&);
    // Unrolled turns do not stop. They leave, with all still held, and the guard of the next turn as written does.
    void askBetweenStretches(const ValueContext& guard, LBasicBlock writtenTurn);

private:
    TypedPointer turnsLeft();
    LValue addressOfSlots();
    Machine::PatchOperation* barrier(LType);
    void pause(const ValueContext& guard, bool mayStop, BlockEdge ended);
    void hold(const ValueContext&, const Bursts::Part&, BlockEdge failed);
    void generateTestThatHolds(const ValueContext&, const Bursts::Part&);
    void defineTestWithFailures(const ValueContext&, const ScopedLambda<Condition(BlockEdge failed)>&);
};

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
