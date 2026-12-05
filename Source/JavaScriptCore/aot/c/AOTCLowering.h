/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTCGraph.h"
#include "AOTMachineBuilder.h"
#include "CCallHelpers.h"
#include <wtf/Box.h>
#include <wtf/HashMap.h>

namespace JSC { namespace AOT {

class RelocationRecorder;

namespace C {

// Turns the trees of a function into operations in SSA form, in one walk of the dominator tree.
class Lowering {
    WTF_MAKE_NONCOPYABLE(Lowering);
public:
    Lowering(const Input&, const Graph&, Machine::Procedure&, Machine::AbstractHeap memory);

    bool run();
    bool isSupported() const { return m_isSupported; }

    void setRecorder(RelocationRecorder& recorder) { m_recorder = &recorder; }

    // What a CodeSymbol in SymbolSpace::Function stands for. Zero is the function itself.
    struct Target {
        uint32_t symbol;
        int32_t addend;
        bool isWord { false };
    };
    Target targetOfSymbol(uint32_t index) const { return m_targets[index]; }

    struct TransferThroughWord {
        CCallHelpers::Label instruction;
        uint32_t symbol;
    };
    const Vector<TransferThroughWord>& transfersThroughWords() const LIFETIME_BOUND { return m_transfersThroughWords; }

    struct ReferenceToWhatIsNear {
        CCallHelpers::Label code;
        uint32_t placeOfDistance;
        uint32_t size;
        int32_t target;
    };
    const Vector<ReferenceToWhatIsNear>& referencesToWhatIsNear() const LIFETIME_BOUND { return m_referencesToWhatIsNear; }

    // By successor of the dispatch block. Empty if no computed goto is reached.
    const Vector<Box<CCallHelpers::Label>>& targetsOfDispatch() const LIFETIME_BOUND { return m_targetsOfDispatch; }

private:
    using Value = Machine::Operation*;

    // An edge waits for the block that it leads to, so that the block gets the phis that it needs and no more.
    struct WaitingEdge {
        Machine::Block* holder;
        uint32_t firstValue;
        bool holderHasOperations;
        Machine::ScopeFork fork;
    };
    struct BlockState {
        Machine::Block* head { nullptr };
        Machine::ScopeFork forkAtEnd;
        bool isEntered { false };
        Vector<Value, 4> phis;
        Vector<WaitingEdge, 2> waitingEdges;
    };
    struct Arguments {
        Vector<std::pair<Value, Reg>, 8> inRegisters;
        Vector<std::pair<Value, unsigned>, 2> onStack;
        unsigned bytesOfLastOnStack { 0 };
        unsigned bytesOnStack { 0 };
    };
    enum class PureFunction : uint8_t {
        TruncateFloat,
        TruncateFloatToUnsigned,
        CountTrailingZeros,
        SwapBytes,
        RotateLeft,
        RotateRight,
        SignedToFloat,
        UnsignedToFloat,
        LowFloat,
        NoBits,
        AllBits,
        FirstPattern,
    };
    enum class IsTail : bool { No, Yes };

    bool movesStackPointer() const { return m_input.function.flags & Function::movesStackPointer; }

    bool followsWindowsOnX86() const { return isX86_64() && m_input.followsWindows; }
    // What a caller leaves free ahead of the arguments on the stack.
    unsigned bytesOfHome() const { return followsWindowsOnX86() ? 32 : 0; }
    std::span<const GPRReg> argumentGPRs() const;
    Reg registerOfArgument(uint32_t place) const;

    bool hasVEX() const { return m_input.function.flags & Function::hasVEX; }
    bool clearsUpperHalves() const { return hasVEX() && m_input.function.flags & (Function::holds256Bits | Function::holds512Bits); }

    void layOutVariablesInMemory();
    void receiveArguments();
    void storeWholeRegister(Reg, Value address);

    Value unary(Machine::Opcode opcode, Value value) { return m_out.unary(opcode, value); }
    Value binary(Machine::Opcode opcode, Value left, Value right) { return m_out.binary(opcode, left, right); }
    Value plus(Value, int64_t);
    Value valueOf(uint32_t variable);
    void setValueOf(uint32_t variable, Value);
    Value read(uint32_t variable);
    void write(uint32_t variable, Value);
    void writeBits(uint32_t variable, Value);
    Value addressOf(uint32_t variable, int32_t offset);
    uint32_t symbolFor(Target);
    Value addressOfSymbol(uint32_t symbol, int64_t addend);

    template<typename Generator> Value pure(Machine::Type, PureFunction, Value operand, const Generator&, unsigned numberOfScratchGPRs = 0);
    Machine::PatchOperation* orderedPatch(Machine::Type);
    Machine::PatchOperation* patchOfStackPointer(Machine::Type);

    Value extend(Type, Value);
    Value baseOfAccess(Value address, int32_t offset, unsigned bytes);
    Value load(Type, Value address, int32_t offset = 0, bool isVolatile = false);
    void store(Type, Value, Value address, int32_t offset = 0, bool isVolatile = false);
    Value truncate(Value, Machine::Type);
    Value rotateByVariable(Op, Value, Value amount);
    Value arithmetic(Op, Value, Value);
    Value compare(const Node&);
    Value atomic(Op, Type, Value operand, Value address, Value expected);
    Value loadAcquiring(Type, Value address);
    void storeReleasing(Type, Value, Value address);
    void copyOrFill(const Node&);
    void passOnStack(Arguments&, Value, unsigned offset, unsigned bytes);
    void passCopy(Arguments&, const Node&, unsigned offset);
    Value call(uint32_t symbol, bool goesThroughWord, Value callee, const Arguments&, std::span<const Machine::Type> results, IsTail);
    Value call(const Node&, IsTail);
    Value vectorOfSameBits(Machine::Type, bool bit);
    Value lowerInstruction(const Node&);
    Value lowerUnary(const Node&);
    Value lower(uint32_t node);

    void finishEdge(Machine::Block* holder, uint32_t to, const Value* values);
    void letEdgeWait(Machine::Block* holder, uint32_t to, bool holderHasOperations);
    Machine::Block* holderOfEdgeTo(uint32_t);
    Machine::Block* edgeTo(uint32_t);
    void finishBackEdges();
    void jumpTo(uint32_t);
    bool enter(uint32_t block);
    void lowerBranch(uint32_t block, const Statement&);
    void lowerSwitch(uint32_t block, const Statement&);
    void lowerReturn(const Statement&);
    void lowerDispatch();
    void lowerBlock(uint32_t);

    const Input& m_input;
    const Graph& m_graph;
    Machine::Procedure& m_proc;
    Machine::Builder m_out;
    Machine::AbstractHeap m_memory;
    RelocationRecorder* m_recorder { nullptr };
    Machine::RegisterMask m_registersLostInCalls;

    Vector<BlockState> m_blocks;
    Vector<Value> m_values;
    Vector<std::pair<uint32_t, Value>> m_formerValues;
    Vector<Value> m_valuesOnWaitingEdges;
    Vector<std::pair<Machine::Block*, uint32_t>, 4> m_backEdges;

    enum class Home : uint8_t { StackSlot, IncomingArguments };
    Vector<std::pair<Home, int32_t>> m_homes;
    Machine::StackSlot* m_stackSlot { nullptr };

    Vector<Target> m_targets { Target { } };
    HashMap<uint64_t, uint32_t, IntHash<uint64_t>, WTF::UnsignedWithZeroKeyHashTraits<uint64_t>> m_symbolOfTarget;
    Vector<TransferThroughWord> m_transfersThroughWords;
    Vector<ReferenceToWhatIsNear> m_referencesToWhatIsNear;
    Vector<Box<CCallHelpers::Label>> m_targetsOfDispatch;
    bool m_isSupported { true };
};

} } } // namespace JSC::AOT::C

#endif // ENABLE(AOT)
