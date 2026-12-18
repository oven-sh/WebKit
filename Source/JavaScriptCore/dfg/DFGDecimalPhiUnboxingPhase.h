/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(DFG_JIT)

namespace JSC { namespace DFG {

class Graph;

// Turns a Phi of Decimals into Phis of their words and a NewDecimal, for allocation sinking to remove. A sum that is carried around a loop
// is then in registers.

bool performDecimalPhiUnboxing(Graph&);

// The same for a Phi of ordinary objects that hold Decimals: Phis of their properties and a NewObject. Answers whether there are such objects.

bool performDecimalHolderPhiUnboxing(Graph&);

} } // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
