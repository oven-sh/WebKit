/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(DFG_JIT) && ASSERT_ENABLED

namespace JSC::DFG {

class Graph;

// For validateSharedAccesses. See "Validation" in docs/ThreadsJIT.md.
bool performSharedAccessMarking(Graph&);
bool performSharedAccessValidation(Graph&);

} // namespace JSC::DFG

#endif // ENABLE(DFG_JIT) && ASSERT_ENABLED
