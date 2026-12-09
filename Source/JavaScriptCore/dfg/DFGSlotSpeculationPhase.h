/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(DFG_JIT)

namespace JSC::DFG {

class Graph;

// Marks the loads from a compressed slot whose result has its type checked later in the same block. The FTL checks the
// compressed bits at such a load, which takes the place of both the decompression and that check.
// The loads can exit from then on, so this runs before the phases that rely on nodes not exiting.
bool performSlotSpeculation(Graph&);

} // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
