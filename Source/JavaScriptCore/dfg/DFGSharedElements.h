/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(DFG_JIT)

#include "DFGArrayMode.h"
#include "ExitKind.h"
#include "GPRInfo.h"
#include "IndexingType.h"
#include "JITOperations.h"
#include "MacroAssembler.h"
#include "SpeculatedType.h"
#include "StructureSet.h"

namespace JSC {
class AssemblyHelpers;
}

namespace JSC::DFG {

class Graph;
struct Node;

// What an AccessSharedElements node does. Its children are the object, then the index and the value as far as it has those.
// It rests only on a test that the object has had its shape, if it names one ("Arrays and views" in docs/ThreadsJIT.md).
struct SharedElementAccess {
    enum class Kind : uint8_t {
        Length,
        Get,
        Has,
        Put,
        PutDirect,
        // Of the value, from the index on, in an array of ContiguousShape with an original structure.
        IndexOf,
        Includes,
        // JSArrayIterator::tryAdvance(), from the index to the value. Also for the iterator of a string.
        Advance,
        Push,
        Pop,
        // JSArray::fastShift()
        Shift,
        // The object is an array iterator. Gives its next value, or VM::fastArraySentinel() if it has ended.
        Next,
    };

    // What it does unless there is an element, or a place for one, of the expected shape.
    enum class Miss : uint8_t {
        Exits,
        // Of an array with an original structure. Otherwise it exits. Has gives false.
        GivesUndefined,
        DoesAnything,
    };

    static SharedElementAccess of(Node*);
    uint32_t asWord() const { return std::bit_cast<uint32_t>(*this); }

    bool hasIndex() const { return kind >= Kind::Get && kind <= Kind::Advance; }
    bool hasValue() const { return kind >= Kind::Put && kind <= Kind::Push; }
    bool doesAnything() const { return miss == Miss::DoesAnything; }
    // Then its exit, which is behind the access, is of a form that has no fuzzing.
    bool mayHaveEffect() const { return doesAnything() || kind == Kind::Put || kind == Kind::PutDirect || kind >= Kind::Advance; }
    // No prototype of an object with one of these shapes intercepts an index.
    bool mayRunJavaScript() const { return doesAnything() && (shape == NoIndexingShape || !(appends || kind == Kind::Push || kind == Kind::Pop)); }
    SpeculatedType resultType() const;
    ExitKind exitKind() const;
    void dump(PrintStream&) const;

    // Gives a JSValue, or jumps to where operationAccessSharedElements() is called. See ElementAssembler.h for the registers.
    [[nodiscard]] MacroAssembler::JumpList emit(AssemblyHelpers&, JSGlobalObject*, GPRReg object, GPRReg index, GPRReg bits, GPRReg result, GPRReg scratch1, GPRReg scratch2) const;

    Kind kind;
    Miss miss;
    // NoIndexingShape unless it is Int32Shape, DoubleShape or ContiguousShape.
    IndexingType shape { NoIndexingShape };
    bool isStrict : 1 { false };
    // The JSValue is encoded as a double, and is NaN for undefined.
    bool givesDouble : 1 { false };
    // Of a store: any index within the vector is a place, and a negative one exits.
    bool appends : 1 { false };
    bool isPrivate : 1 { false };
    // Of either kind. It has no shape then, and its code is a write that looks only at the vector.
    bool isOfArrayStorage : 1 { false };
    // Of a Get that gives undefined.
    bool isOfUndecided : 1 { false };
    // Of a read with a shape. It tries again in a shared write, which elementsMayMove() does not stop.
    bool expectsMovingElements : 1 { false };
    uint8_t unused : 1 { 0 };
};

// Gives the empty value if it has done nothing and the node has to exit.
JSC_DECLARE_JIT_OPERATION(operationAccessSharedElements, EncodedJSValue, (JSGlobalObject*, JSObject*, int32_t index, int64_t bits, uint32_t access));

// Null if the object no longer has the shape, or its elements may move.
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationGetValidatedButterfly, Butterfly*, (JSObject*, uint32_t shape));
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationTryHoldElements, size_t, (VM*, JSObject*, Butterfly*, uint32_t slotAndShape));
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationWaitForChangeOfElements, void, (JSObject*));

// For a store that has found no hold. Gives ExitKindUnset if it has stored, and otherwise OutOfBounds or UnstableButterfly.
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationHoldAndOverwriteElement, size_t, (VM*, JSObject*, Butterfly*, uint32_t index, int64_t bits, uint32_t slotAndShape));

JSCellButterfly* trySpreadShortArray(JSGlobalObject*, VM&, JSCell* iterable);

// ArraySortCompact and ArraySortCommit, each as one step. Below two elements they do not look at the array.
// Otherwise, if the array's structure or length is another, they give the sentinel and false.
JSC_DECLARE_JIT_OPERATION(operationSortCompactWithThreads, JSCell*, (JSGlobalObject*, JSObject*, uint32_t length, uint32_t shape));
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationSortCommitWithThreads, size_t, (JSGlobalObject*, JSObject*, JSCell* scratch, uint32_t length, uint32_t shape));

// Whether the node is a store of the program into a butterfly that was kept. It tests the current length itself.
bool overwritesElement(Graph&, Node*);

StructureSet originalStructuresOf(JSGlobalObject*, ArrayMode);

// Whether the node is one of the stores that follow the allocation of an array, before anything else has seen that.
bool initializesNewArray(Node*);

// Whether a read needs ElementAssembler::branchIfNotYetAppended().
bool mayFindUnfinishedAppend(Graph&, Node*);

// Whether a read has to test for an int32, since another thread converts that shape in place.
bool mayFindConvertedElement(Graph&, Node*);

// Gives each node that uses a butterfly's elements a GetValidatedButterfly, or turns it into an AccessSharedElements.
// It runs right behind Fixup, so that no optimization has seen them.
bool performSharedElementsLowering(Graph&);

// Puts a CheckButterfly in front of a read from a butterfly that another thread may be changing or may have replaced, where that could show: the thread
// may have seen a part of the change or the new butterfly, or a collection may have freed the cells of the old. No node may be moved or merged afterwards.
bool performButterflyCheckInsertion(Graph&);

// Folds the length of each literal that is only read and overwritten. CSE cannot, since it knows a length by its butterfly.
bool performLiteralLengthFolding(Graph&);

} // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
