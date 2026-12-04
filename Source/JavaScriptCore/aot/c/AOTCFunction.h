/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "JSExportMacros.h"
#include <cstdint>

// One C function as the front end in oven-sh/bun leaves it. src/cc/ir.rs there declares the same.
namespace JSC { namespace AOT { namespace C {

// How a value lies in memory. From I32 on these are also the types of values.
#define AOT_C_TYPES I8, U8, I16, U16, I32, I64, F32, F64, F80, V128, V256, V512, Agg, Void

#define AOT_C_OPS \
    Nop, Const, FConst, Var, LAddr, GAddr, LabelAddr, Load, Store, SetVar, PostSet, RMW, \
    Add, Sub, Mul, Div, UDiv, Mod, UMod, And, Or, Xor, Shl, Shr, Sar, Rol, Ror, MulHi, UMulHi, \
    Neg, Not, FAbs, Sqrt, Clz, Ctz, PopCnt, BSwap, Cmp, Ext, SExt, ZExt, Trunc, I2F, U2F, F2I, F2U, F2F, BitCast, \
    Select, Comma, Call, Copy, Zero, Alloca, SPSave, SPRestore, FrameAddr, Atomic, CmpXchg, Fence, Trap, Prefetch, Asm, Insn, Opaque

#define AOT_C_CONDITIONS Eq, Ne, Lt, Ge, Le, Gt, B, Ae, Be, A, Unord, Ord

#define AOT_C_STATEMENTS Nop, Eval, Label, Jmp, Brt, Brf, Ret, Ret2, Switch, IJmp, Scope

#define AOT_C_PLACES_OF_OPERANDS Register, Number, Memory, Near

#define AOT_C_KINDS_OF_REFERENCES Near32, Branch26, Page21, OffsetInPage

#define AOT_C_TARGETS_OF_REFERENCES Symbol, WordWithAddress, WordWithCode

// Beyond SSE4.2 and POPCNT, or ARMv8.0.
#define AOT_C_FEATURES Avx, Avx2, Lzcnt, Bmi, F16c, Lse, Fp16, Frintts, Sha3, DotProd

enum class Type : uint8_t { AOT_C_TYPES };
enum class Op : uint8_t { AOT_C_OPS };
enum class Condition : uint8_t { AOT_C_CONDITIONS };
enum class StatementKind : uint8_t { AOT_C_STATEMENTS };
enum class PlaceOfOperand : uint8_t { AOT_C_PLACES_OF_OPERANDS };
enum class KindOfReference : uint8_t { AOT_C_KINDS_OF_REFERENCES };
enum class TargetOfReference : uint8_t { AOT_C_TARGETS_OF_REFERENCES };
enum class Feature : uint8_t { AOT_C_FEATURES };

struct Node {
    static constexpr uint8_t isVolatile = 8;
    // Of RMW, which is never volatile.
    static constexpr uint8_t yieldsOldValue = 8;
    static constexpr uint8_t negatesCondition = 16;
    // In c, of a volatile Load that acquires or Store that releases.
    static constexpr uint32_t isOrdered = 1;
    // In c, of the Load of a vector from a multiple of its size.
    static constexpr uint32_t isAligned = 2;

    static constexpr uint8_t callIsVariadic = 1;
    static constexpr uint8_t callReturnsTwice = 2;
    static constexpr uint8_t callNeverReturns = 4;
    static constexpr uint8_t callReturnsAggregate = 8;
    static constexpr uint8_t callIsDirect = 16;
    static constexpr uint8_t callSetsTwoVariables = 32;
    // In x, of GAddr and of a direct Call: the symbol is out of reach, or its code may change.
    static constexpr uint8_t goesThroughWord = 64;

    int64_t immediate() const { return static_cast<int64_t>(b | static_cast<uint64_t>(c) << 32); }
    Type memoryType() const { return static_cast<Type>(x); }

    Op op;
    Type type;
    uint8_t flags;
    uint8_t x;
    uint32_t a;
    uint32_t b;
    uint32_t c;
};

struct Statement {
    static constexpr uint8_t isLikelyTaken = 1;
    static constexpr uint8_t isUnlikelyTaken = 2;

    StatementKind kind;
    uint8_t x;
    uint16_t weight;
    uint32_t a;
    uint32_t b;
    uint32_t c;
};

struct Variable {
    static constexpr uint8_t hasAddress = 1;
    static constexpr uint8_t isVolatile = 4;
    static constexpr uint8_t liesInFrameThatIsLeft = 64;

    Type type;
    uint8_t flags;
    uint8_t reg;
    uint8_t hint;
    uint32_t size;
    uint32_t alignment;
    uint32_t scope;
    uint32_t weight;
    int32_t offset;
    uint32_t same;
    uint32_t addresses;
};

struct Scope {
    uint32_t parent;
    uint32_t forBaseline[7];
};

// The registers in which a call returns an aggregate. Below `floats`: two bits for each half, which say none, a general register or a floating point register.
struct Parts {
    // Plus four times the distance of the type from F32, plus their number less one.
    static constexpr uint8_t floats = 0x20;
    static constexpr uint8_t x87Register = 0x41;

    static constexpr Type typeOfFloats(uint8_t parts) { return static_cast<Type>(static_cast<unsigned>(Type::F32) + (parts >> 2 & 7)); }
};

// Where an argument goes: the kind in the upper four bits, a number or an offset below them.
struct Place {
    static constexpr uint32_t fpr = 1u << 28;
    static constexpr uint32_t stack = 2u << 28;
    static constexpr uint32_t copyOnStack = 3u << 28;
    // Times the size of what takes one or two bytes on the stack.
    static constexpr uint32_t byte = 1u << 26;
    static constexpr uint32_t numberMask = byte - 1;
};

// Instructions that the front end encodes once their registers are known. Insn names one in a. In extra at b: c operands, and the variables for all results but the first.
struct Pattern {
    static constexpr uint32_t numberOfWords = 6;

    static constexpr uint32_t reads = 1;
    static constexpr uint32_t writes = 2;
    static constexpr uint32_t stays = 4;
    static constexpr uint32_t commutes = 8;
    static constexpr uint32_t takesScratch = 16;
    static constexpr uint32_t keepsBits = 32;

    // Of a result or an operand. The lowest byte is the index of a Reg.
    static constexpr uint32_t anyRegister = 255;
    static constexpr uint32_t isNumber = 1 << 8;
    static constexpr uint32_t orRegister = 1 << 9;
    static constexpr uint32_t isAddress = 1 << 10;
    static constexpr uint32_t orMemory = 1 << 11;
    static constexpr uint32_t staysApart = 1 << 12;
    static constexpr uint32_t continues = 1 << 13;
    static constexpr uint32_t unlessVEX = 1 << 14;

    uint32_t text[2];
    uint32_t effects;
    uint16_t numberOfResults;
    uint16_t numberOfOperands;
    uint32_t clobbered[2];
};
static_assert(sizeof(Pattern) == Pattern::numberOfWords * sizeof(uint32_t));

struct Bound {
    PlaceOfOperand place;
    Type type;
    uint8_t registerOrBase;
    uint8_t index;
    // Zero if there is no index.
    uint8_t shiftPlusOne;
    int64_t value;
};

struct Manner {
    bool hasVEX;
    uint8_t scratchFPR;
    uint8_t scratchGPR;
};

struct Function {
    static constexpr uint32_t isVariadic = 1;
    static constexpr uint32_t movesStackPointer = 4;
    static constexpr uint32_t namesItsFrame = 16;
    static constexpr uint32_t isEntryPoint = 1 << 12;
    static constexpr uint32_t hasVEX = 1 << 16;
    static constexpr uint32_t holds256Bits = 1 << 17;
    static constexpr uint32_t holds512Bits = 1 << 18;

    uint32_t endOfStatements;
    uint32_t endOfVariables;
    uint32_t firstScope;
    uint32_t endOfScopes;
    uint32_t endOfLabels;
    uint32_t endOfNodes;
    uint32_t parameters;
    uint32_t numberOfParameters;
    uint32_t flags;
    uint32_t namedGPRs;
    uint32_t saveArea;
    uint32_t outgoingBytes;
    uint32_t symbol;
};

// Four bytes of the code that are to be filled in, as in an object file. The targets lie within 1.5 GB behind symbol zero, and so does the code.
struct Reference {
    uint32_t offset;
    KindOfReference kind;
    TargetOfReference target;
    uint32_t symbol;
    int32_t addend;
};

struct Save {
    // The index of a Reg.
    uint32_t reg;
    int32_t offsetFromFramePointer;
};

struct Output {
    const uint8_t* code;
    const Reference* references;
    // As many as Input has labels.
    const uint32_t* offsetsOfLabels;
    // By ascending register and offset.
    const Save* saves;
    uint32_t size;
    uint32_t alignment;
    uint32_t numberOfReferences;
    uint32_t numberOfSaves;
    // If Input follows Windows. The code begins with it, unless this is zero.
    uint32_t endOfFrameSetup;
};

struct Input {
    const Node* nodes;
    const Statement* statements;
    const Variable* variables;
    const Scope* scopes;
    const uint32_t* extra;
    const uint32_t* aliasOfLabel;
    const uint32_t* patterns;
    Function function;

    // The labels that IJmp can reach.
    const uint32_t* labels;
    uint32_t numberOfLabels;

    // For code that takes over in the middle of a call: the variable that holds the frame pointer of the code that it replaces.
    uint32_t frameThatIsLeft;

    uint32_t symbolOfMemcpy;
    uint32_t symbolOfMemset;

    // A bit for each Feature.
    uint32_t features;
    bool followsWindows;
    bool validates;

    void* context;
    // Valid until the next call, and null if there is no such instruction. What is Near lies at the distance from the end that is to be added at placeOfDistance.
    const uint8_t* (*encode)(void* context, uint32_t pattern, const Bound*, uint32_t count, const Manner*, uint32_t* size, uint32_t* placeOfDistance);
    void (*take)(void* context, const Output*);
};

// Does not call take() for a function that only the front end's own code generator compiles.
JS_EXPORT_PRIVATE void compile(const Input&);

// Of the names in the lists above, in lower case, the sizes of the structures and the constants in them.
JS_EXPORT_PRIVATE uint32_t hashOfDeclarations();

} } } // namespace JSC::AOT::C

#endif // ENABLE(AOT)
