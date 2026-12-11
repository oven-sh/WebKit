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
    static constexpr int32_t turnsOfVectorsBetweenPauses = 16384;

    explicit BurstEmitter(CodeGenerator& generator)
        : OperationEmitter(generator)
    {
    }

    static const Bursts::Part* partOf(const Code& code, ValueID id) { return id && code.bursts() ? code.bursts()->find(id) : nullptr; }

    void setTurnsLeft(int32_t, bool clearsPauses = false);
    void checkCall(const OperationContext&, std::optional<AOT::Entry>, bool mayCollect);
    void generateBegin(const ValueContext&);
    void generateGuard(const ValueContext&);
    void generateEnd(const ValueContext&);
    void generateAccess(const ValueContext&, const Bursts::Part&);
    // Unrolled turns do not stop. They leave, with all still held, and the guard of the next turn as written does.
    void askBetweenStretches(ValueID guard, LBasicBlock writtenTurn);
    // For any value but the empty one. It passes only if it can be held at once, and the second half of its header is as given.
    void holdRow(LValue, unsigned slot, uint32_t mask, uint32_t header, BlockEdge otherwise);
    void release(unsigned numberOfSlots);

private:
    Machine::PatchOperation* patchOfCounter();
    Machine::PatchOperation* barrier(LType);
    void pause(const ValueContext& guard, bool mayStop, BlockEdge ended);
    LValue lookUp(ValueID);
    LValue lastAnswerOf(ValueID lookup);
    void tryHoldInLine(CellPointer list, const Bursts::Part&, LBasicBlock otherwise);
    LValue isWorthAskingToHold(CellPointer list, const Bursts::Part&);
    void hold(const ValueContext&, const Bursts::Part&, BlockEdge failed);
    void generateTestThatHolds(const ValueContext&, const Bursts::Part&);
    void defineTestWithFailures(const ValueContext&, const ScopedLambda<Condition(BlockEdge failed)>&);
};

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
