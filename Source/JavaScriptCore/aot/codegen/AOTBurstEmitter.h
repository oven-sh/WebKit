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
    void checkPureCall(const Machine::PureFunction&);
    void generateBegin(const ValueContext&);
    // For a loop that is not unrolled. Its pause enters it anew, since a way back into the middle would keep the values of the head alive through the whole turn.
    void layOutEntry(size_t positionOfHead);
    void askLimit(const TerminatorContext&);
    void generateGuard(const ValueContext&);
    void generateEnd(const ValueContext&);
    // For LoopHolds::checkMayStop().
    void markIsInBurst(bool);
    static bool remembersResult(const Code&, ValueID);
    void generateRemembered(const ValueContext&);
    void generateAccess(const ValueContext&, const Bursts::Part&);
    // Unrolled turns do not stop. They leave, with all still held, and the guard of the next turn as written does.
    void askBetweenStretches(ValueID guard, LBasicBlock writtenTurn);
    // For any value but the empty one. It passes only if it can be held at once, and the second half of its header is as given.
    void holdRow(LValue, unsigned slot, uint32_t mask, uint32_t header, BlockEdge otherwise);
    void release(unsigned numberOfSlots);

private:
    ValueID guardAtStartOfTurn(size_t positionOfHead);
    int32_t stepOf(BlockID head, size_t indexOfParameter);
    ValueID boundRightInFrontOf(ValueID guard, BlockID head, ValueID counter, int32_t step);
    int32_t turnsUntilPause(int32_t);
    void countTurn(LValue counter, LBasicBlock goesOn, LBasicBlock pauses);
    Machine::PatchOperation* patchOfCounter();
    Machine::PatchOperation* barrier(LType);
    void pause(const ValueContext& guard, bool mayStop, BlockEdge ended);
    struct MadeLookup {
        Boxed receiver;
        LValue answer;
    };
    LValue lookUp(ValueID, Boxed receiver);
    Vector<ValueID, 2> keysOf(ValueID remembered);
    TypedPointer rememberedWord(ValueID, unsigned index);
    void takeValueOfAliases(const ValueContext&, const Bursts::Part&);
    void makeCellsOf(ValueID);
    void makeLookup(ValueID, ValueID holder);
    MadeLookup lastMade(ValueID lookup);
    void tryHoldInLine(CellPointer list, const Bursts::Part&, LBasicBlock otherwise);
    LValue isWorthAskingToHold(CellPointer list, const Bursts::Part&);
    void hold(const ValueContext&, const Bursts::Part&, BlockEdge failed);
    void generateTestThatHolds(const ValueContext&, const Bursts::Part&);
    void defineTestWithFailures(const ValueContext&, const ScopedLambda<Condition(BlockEdge failed)>&);
};

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
