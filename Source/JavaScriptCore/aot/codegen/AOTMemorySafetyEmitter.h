/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTBuiltinTable.h"
#include "AOTMachineGuardProver.h"
#include "AOTOperationEmitter.h"
#include "TypedArrayType.h"
#include <wtf/HashMap.h>
#include <wtf/HashSet.h>
#include <wtf/SetForScope.h>

namespace JSC { namespace AOT { namespace Typed {

// Puts a guard in front of each access to a cell, made of what the access needs and not of what the optimizer knows. Only Machine::proveGuards() takes one away.
// See "Memory safety" in aot/README.md.
class MemorySafetyEmitter final : public OperationEmitter, public Machine::AccessObserver {
public:
    explicit MemorySafetyEmitter(CodeGenerator&);

    // These are not believed: a wrong one makes a guard fail.
    void hintOwnerOfStorage(LValue storage, LValue owner, TypedArrayType = NotTypedArray);

    // These are believed. They say what an emitter has just computed.
    void didComputeLengthOfView(CellPointer, Integer);
    void didComputeLengthOfString(CellPointer, Word32);
    void didFlattenString(LValue string, LValue flat);

    void beginOperation(const ValueContext&);
    void endOperation(bool continues);
    void guardArgumentOfRuntimeCall(LValue);
    void guardShape(CellPointer, LayoutSetID);
    void guardUnboxing(Boxed, Representation);
    void guardBoxedDouble(Boxed, bool mayBeMarker);
    void guardLengthOfArrayIs(Pointer butterfly, Integer);
    void guardPositionInString(ValueID string, Integer position, Word32 length);
    void guardRangeInString(Word32 start, Word32 end, Word32 length);
    void require(MemoryGuardKind, LValue condition, LValue sufficientCondition = nullptr, LValue tested = nullptr);

    enum class ElementUse : uint8_t {
        Plain, // A box, unless its heap is that of doubles.
        Appended, // The same, and the emitter raises the length over what it has stored.
        RawNumbers, // The emitter tells int32s from doubles by itself.
        RawWords, // The emitter does not interpret the word.
    };
    class ElementScope {
        WTF_MAKE_NONCOPYABLE(ElementScope);
    public:
        ElementScope(CodeGenerator& generator, ElementUse use)
        {
            if (MemorySafetyEmitter* safety = generator.memorySafety()) [[unlikely]]
                m_scope.emplace(safety->m_elementUse, use);
        }

    private:
        std::optional<SetForScope<ElementUse>> m_scope;
    };

    void finish();

private:
    struct Owner {
        LValue cell { nullptr };
        TypedArrayType type { NotTypedArray };
    };
    // It speaks of its own block and of its own operation. On another way the storage may be reached through another owner, or as another type.
    struct Hint {
        Owner owner;
        LBasicBlock block { nullptr };
        unsigned operation { 0 };
    };
    struct Position {
        Owner owner;
        LValue storage { nullptr };
        Vector<LValue, 3> addends;
        uint64_t constant { 0 };
    };
    struct CellTypes {
        JSType first;
        JSType last;
    };
    struct Site {
        MemoryGuardKind kind { };
        TypedArrayType typeOfView { NotTypedArray };
    };

    void observe(const Machine::Access&) final;
    void didTakeBoxAsPointer(LValue box) final { m_boxesTakenAsPointers.add(box); }
    void guardPointer(LValue);
    bool isIn(const Machine::Access&, const Machine::AbstractHeap&) const;
    std::optional<CellTypes> typesThatHaveField(const Machine::Access&) const;
    Position positionOf(const Machine::Access&, const Machine::AbstractHeap& storageField);
    Vector<LValue, 2> guardStorageAndFindIndexes(const Machine::Access&, Position&, LValue currentStorage, unsigned logElementSize);
    void guardElementOfView(const Machine::Access&);
    void guardElementOfArray(const Machine::Access&);
    void guardLengthOfArray(const Machine::Access&);
    void guardCellType(LValue cell, CellTypes);
    void guardTypeOfView(LValue view, TypedArrayType);
    const BuiltinClass* onlyClassOf(const Type&);

    LValue read(Machine::Opcode, Machine::Type, LValue base, const Machine::AbstractHeap&);
    LValue extentOfView(LValue view);
    void add(Site, LValue condition, LValue sufficientCondition, NOESCAPE const Invocable<Machine::PatchOperation*()> auto& appendCheck);
    void assume(LValue condition);

    HashMap<LValue, Hint> m_hints;
    LValue m_storageHintedLast { nullptr };
    unsigned m_operationsBegun { 0 };
    HashSet<LValue> m_boxesTakenAsPointers;
    Vector<Machine::Guard> m_guards;
    Vector<Site> m_sites;
    Vector<LValue> m_reads;
    Vector<const ValueContext*, 2> m_operations;
    ElementUse m_elementUse { ElementUse::Plain };
};

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
