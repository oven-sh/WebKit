/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTMachine.h"
#include <span>

namespace JSC { namespace AOT { namespace Machine {

// Says that `condition` is not zero behind the first `position` operations of `block`.
struct Guard {
    Block* block { nullptr };
    uint32_t position { 0 };
    Operation* condition { nullptr };
    // Stops the program unless the condition holds. Without one the condition is an axiom.
    PatchOperation* check { nullptr };
    // Optional. Implies the condition.
    Operation* sufficientCondition { nullptr };
    bool isProven { false };
};

// Two loads of such a field through the same base read the same, unless something in between may write a field of the same group.
struct TrackedField {
    static constexpr uint8_t numberOfGroups = 3;
    static constexpr uint8_t neverWritten = numberOfGroups;

    HeapIndex heap;
    Opcode load;
    int32_t offset;
    uint8_t group;
    // These may differ between any two loads.
    int32_t unstableBits { 0 };
};

// Sets isProven on the guards whose check cannot be the first to fail. Guards of one block are given in their order.
// It reads nothing but its arguments, and must never learn of the types, ranges or effects that the optimizer has inferred. See "Memory safety" in aot/README.md.
JS_EXPORT_PRIVATE void proveGuards(const Procedure&, std::span<const TrackedField>, std::span<Guard>);

} } } // namespace JSC::AOT::Machine

#endif // ENABLE(AOT)
