/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(DFG_JIT)

#include "ExitKind.h"
#include "GPRInfo.h"
#include "IndexingType.h"
#include "JITOperations.h"
#include "MacroAssembler.h"
#include "SpeculatedType.h"

namespace JSC::DFG {

class Graph;
struct Node;

// What an AccessSharedElements node does. Its children are the object, then the index and the value as far as it has those.
// It rests on nothing that has been checked of the object's structure or storage ("Arrays and views" in docs/ThreadsJIT.md).
struct SharedElementAccess {
    enum class Kind : uint8_t {
        Length,
        Get,
        Has,
        Put,
        PutDirect,
        Push,
        Pop,
        // The object is an array iterator. Gives its next value, or VM::fastArraySentinel() if it has ended.
        Next,
    };

    // What it does unless there is an element, or a place for one, of the expected shape.
    enum class Miss : uint8_t {
        Exits,
        // Of an array with an original structure. Otherwise it exits.
        GivesUndefined,
        DoesAnything,
    };

    static SharedElementAccess of(Node*);
    uint32_t asWord() const { return std::bit_cast<uint32_t>(*this); }

    bool hasIndex() const { return kind >= Kind::Get && kind <= Kind::PutDirect; }
    bool hasValue() const { return kind >= Kind::Put && kind <= Kind::Push; }
    bool doesAnything() const { return miss == Miss::DoesAnything; }
    SpeculatedType resultType() const;
    ExitKind exitKind() const;
    void dump(PrintStream&) const;

    // Gives a JSValue, or jumps to where operationAccessSharedElements() is called. See ElementAssembler.h for the registers.
    [[nodiscard]] MacroAssembler::JumpList emit(MacroAssembler&, VM&, GPRReg object, GPRReg index, GPRReg bits, GPRReg result, GPRReg scratch1, GPRReg scratch2) const;

    Kind kind;
    Miss miss;
    // NoIndexingShape for any that ElementAssembler does not take.
    IndexingType shape { NoIndexingShape };
    bool isStrict : 1 { false };
    // The JSValue is encoded as a double, and is NaN for undefined.
    bool givesDouble : 1 { false };
    uint8_t unused : 6 { 0 };
};

// Gives the empty value if it has done nothing and the node has to exit.
JSC_DECLARE_JIT_OPERATION(operationAccessSharedElements, EncodedJSValue, (JSGlobalObject*, JSObject*, int32_t index, int64_t bits, uint32_t access));

// Turns the nodes that use a butterfly's elements into AccessSharedElements. It runs right behind Fixup, so that no optimization has seen them.
bool performSharedElementsLowering(Graph&);

} // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
