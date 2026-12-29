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

namespace JSC {
class AssemblyHelpers;
}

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
        // JSArrayIterator::tryAdvance(), from the index to the value.
        Advance,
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

    bool hasIndex() const { return kind >= Kind::Get && kind <= Kind::Advance; }
    bool hasValue() const { return kind >= Kind::Put && kind <= Kind::Push; }
    bool doesAnything() const { return miss == Miss::DoesAnything; }
    SpeculatedType resultType() const;
    ExitKind exitKind() const;
    void dump(PrintStream&) const;

    // Gives a JSValue, or jumps to where operationAccessSharedElements() is called. See ElementAssembler.h for the registers.
    [[nodiscard]] MacroAssembler::JumpList emit(AssemblyHelpers&, JSGlobalObject*, GPRReg object, GPRReg index, GPRReg bits, GPRReg result, GPRReg scratch1, GPRReg scratch2) const;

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

// Null if the object no longer has the shape, or its elements may move.
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationGetValidatedButterfly, Butterfly*, (JSObject*, uint32_t shape));

// For a store that has found no hold. Gives ExitKindUnset if it has stored, and otherwise OutOfBounds or UnstableButterfly.
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationHoldAndOverwriteElement, size_t, (VM*, JSObject*, Butterfly*, uint32_t index, int64_t bits, uint32_t slotAndShape));

// Whether the node is a store of the program into a butterfly that was kept. It tests the current length itself.
bool overwritesElement(Graph&, Node*);

// Whether the node is one of the stores that follow the allocation of an array, before anything else has seen that.
bool initializesNewArray(Node*);

// Whether a read has to test for an int32, since another thread converts that shape in place.
bool mayFindConvertedElement(Graph&, Node*);

// Gives each node that uses a butterfly's elements a GetValidatedButterfly, or turns it into an AccessSharedElements.
// It runs right behind Fixup, so that no optimization has seen them.
bool performSharedElementsLowering(Graph&);

// Puts a CheckButterfly in front of a read from a butterfly that another thread may have replaced, where that could show: the thread may have
// seen the new one, or a collection may have freed the cells of the old. No node may be moved or merged afterwards.
bool performButterflyCheckInsertion(Graph&);

} // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
