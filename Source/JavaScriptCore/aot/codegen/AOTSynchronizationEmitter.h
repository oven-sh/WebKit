/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTBuiltinFamilyEmitter.h"

namespace JSC { namespace AOT { namespace Typed {

// Lock, Condition, ThreadLocal, and Atomics on a field whose place is known.
class SynchronizationEmitter final : public BuiltinFamilyEmitter {
public:
    explicit SynchronizationEmitter(CodeGenerator& generator)
        : BuiltinFamilyEmitter(generator)
    {
    }

    void generateBeginHold();
    void generateAcquireLock(const ValueContext&);
    void generateEndHold();
    // For a CallBuiltin. False if it has emitted nothing.
    bool tryGenerateCall(const ValueContext&);

private:
    struct AtomicField;
    std::optional<AtomicField> findAtomicField(const ValueContext&, bool stores);
    bool tryGenerateAtomic(const ValueContext&, AtomicsOperation);

    static constexpr unsigned needsAccumulator = UINT_MAX;
    template<typename Emit> LValue sequence(std::initializer_list<LValue> operands, LBasicBlock otherwise, unsigned numberOfScratchRegisters, Emit);
    LValue atomicLoad(CellPointer, ptrdiff_t offset, unsigned width);
    LValue atomicExchange(CellPointer, ptrdiff_t offset, unsigned width, LValue bits);
    void compareAndSwapOrElse(CellPointer, ptrdiff_t offset, unsigned width, LValue expected, LValue bits, LBasicBlock);
    void requireType(ValueID, TypeID, LBasicBlock otherwise);
    void didSynchronize();

    struct PlaceOfThreadLocal {
        LValue recent;
        TypedPointer value;
    };
    PlaceOfThreadLocal findThreadLocal(CellPointer local, LBasicBlock isNotFound);
    Boxed getThreadLocal(const ValueContext&, CellPointer local);
    void setThreadLocal(const ValueContext&, CellPointer local, ValueID operand);
};

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
