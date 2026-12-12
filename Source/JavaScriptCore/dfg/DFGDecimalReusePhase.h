/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(DFG_JIT)

namespace JSC { namespace DFG {

class Graph;

// A NewDecimal in a loop writes into the object that it made in an earlier turn, if nothing can get at that any more. This is for what
// has to be an object in each turn, as a sum in a property. No code may move afterwards.

bool performDecimalReuse(Graph&);

} } // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
