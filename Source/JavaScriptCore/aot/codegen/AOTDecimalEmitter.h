/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTDecimalRuns.h"
#include "AOTOperationEmitter.h"
#include "AOTReusedDecimals.h"
#include "DecimalFastPaths.h"

namespace JSC { namespace AOT { namespace Typed {

class DecimalEmitter final : public OperationEmitter {
public:
    explicit DecimalEmitter(CodeGenerator&);

    std::optional<DecimalRun> findRun(BlockID, std::span<const ValueID>);

    void beginRun(const DecimalRun&, BlockID, LBasicBlock asWritten);
    void generate(const ValueContext&, const DecimalRun::Part&);
    void makeObject(const ValueContext&);
    void endRun() { m_run = nullptr; }

    // What is left to do while a run is generated the second time.
    struct RunAsWritten {
        LBasicBlock continuation { nullptr };
        Vector<ValueID> madeAhead;
        Vector<std::pair<ValueID, ValueFromBlock>> results;
    };
    RunAsWritten& runAsWritten() LIFETIME_BOUND { return m_runAsWritten; }
    BlockID& blockThatRunReturnedFrom() LIFETIME_BOUND { return m_blockThatRunReturnedFrom; }

    const ReusedDecimals& findReusedDecimals(std::span<const BlockID> order, const ScopedLambda<bool(BlockID home, BlockID user)>& dominates, const ScopedLambda<Effects(ValueID)>& effectsOf) LIFETIME_BOUND;
    void beginWithoutReusedObjects();
    CellPointer olderCellOr(const ValueContext& birth, const MentionedAllocation&, NOESCAPE const ScopedLambda<CellPointer()>& allocate);
    void forgetAheadOfOtherCode(const OperationContext&);
    ValueID& valueThatHasWaited() LIFETIME_BOUND { return m_valueThatHasWaited; }
    // Gives what is to be stored.
    Boxed endWait(const ValueContext& store);
    // Without a branch it is a call, which can stand wherever a value is read.
    enum class MayBranch : bool { No, Yes };
    void letGo(unsigned object, MayBranch);
    void letGoOfAllAheadOf(ValueID suspension, MayBranch);
    // In front of an operation of the block, so for the rest of it.
    BitVector& objectsLetGoForRestOfBlock() LIFETIME_BOUND { return m_objectsLetGoForRestOfBlock; }

private:
    struct FastPathGenerator {
        using Value = LValue;
        using Block = LBasicBlock;

        Output& out() { return emitter.m_out; }
        LType int64Type() { return Machine::Int64; }
        Block newBlock();
        void appendTo(Block);
        void continueIf(Value condition, Block otherwise) { emitter.branchUnless(Condition(condition), otherwise); }
        void branch(Value condition, Block taken, Block notTaken) { out().branch(condition, normalEdge(taken), normalEdge(notTaken)); }
        Value addressInTables(ptrdiff_t offset, Value index);
        Value loadFromTables(Value address, ptrdiff_t offset);
        Value countLeadingZeros64(Value value) { return out().ctlz32(value); }

        DecimalEmitter& emitter;
        Vector<std::pair<Block, ScopeFork>> scopesOfBlocksToCome { };
    };
    using FastPaths = DecimalFastPaths<FastPathGenerator>;
    using Words = FastPaths::Words;
    using TrailingZeros = FastPaths::TrailingZeros;

    struct KnownDecimal {
        ValueID origin;
        Words words;
        TrailingZeros trailingZeros;
        // What the words are yet to be divided by.
        std::optional<Words> divisor { };
    };

    void leaveUnless(Condition);
    void requireClassAsMade();
    void requireWordOfClass(Boxed, ptrdiff_t offsetInInstance);
    KnownDecimal decimalIn(ValueID);
    void stripTrailingZerosOf(ValueID);
    TypedPointer wordThatNamesObjectOf(unsigned object);
    TypedPointer wordOfReusedObject(CellPointer, ptrdiff_t offset);
    // They lie as in an object at this address.
    CellPointer wordsOfStoredObject(unsigned object);
    CellPointer allocate(const ValueContext&, Words);
    Operand argument(ValueID);
    Boxed boxedArgument(const ValueContext&, ValueID);

    Words callForWords(const ValueContext&, RuntimeOperation, std::initializer_list<Operand>);
    LValue areOfDecimal(Words);
    Words wordsOrLeave(Words);
    // The first functor goes on in the block where it has no answer.
    Words wordsOfEither(NOESCAPE const ScopedLambda<Words(LBasicBlock)>&, NOESCAPE const ScopedLambda<Words()>& otherwise);
    Words wordsInLineOr(NOESCAPE const ScopedLambda<Words(LBasicBlock)>& inLine, NOESCAPE const ScopedLambda<Words()>& byCall);

    Words construct(const ValueContext&, TrailingZeros);
    Words decimalOfInteger(const ValueContext&, Integer, bool mayBeNegative, TrailingZeros);
    Words decimalOfAnyValue(const ValueContext&, Boxed, const Type&);
    Words compute(const ValueContext&, const DecimalCall&, TrailingZeros);
    Words scale(const ValueContext&, const DecimalCall&, TrailingZeros);
    template<typename T> T compare(const DecimalCall&, NOESCAPE const ScopedLambda<T(LValue, LValue)>& ofIntegers, NOESCAPE const ScopedLambda<T(Integer)>& ofOrder);
    Condition test(DecimalOperation, const DecimalCall&);
    Boxed answer(const ValueContext&, const DecimalCall&);
    void call(const ValueContext&, const DecimalRun::Part&);

    DecimalRuns m_runs;
    ReusedDecimals m_reused;
    Machine::StackSlot* m_reusedObjects { nullptr };
    FastPathGenerator m_fastPathGenerator { *this };
    FastPaths m_fastPaths { m_fastPathGenerator };

    const DecimalRun* m_run { nullptr };
    LBasicBlock m_asWritten { nullptr };
    bool m_computesInLine { false };
    bool m_classIsKnownToBeAsMade { false };
    Vector<KnownDecimal> m_decimals;
    Vector<std::pair<ValueID, Condition>> m_truths;
    RunAsWritten m_runAsWritten;
    ValueID m_valueThatHasWaited;
    BlockID m_blockThatRunReturnedFrom;
    BitVector m_objectsLetGoForRestOfBlock;
};

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
