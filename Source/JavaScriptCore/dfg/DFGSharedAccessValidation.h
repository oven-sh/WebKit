/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(DFG_JIT) && ASSERT_ENABLED

namespace JSC::DFG {

class Graph;
struct AbstractValue;

// For validateSharedAccesses. See "Validation" in docs/ThreadsJIT.md.
void validateOrderOfParsedTests(Graph&);
bool performSharedAccessMarking(Graph&);
bool performSharedAccessValidation(Graph&);
// In front of a test that this value may fail.
void validateThatProofIsForgotten(Graph&, const AbstractValue&);

} // namespace JSC::DFG

#endif // ENABLE(DFG_JIT) && ASSERT_ENABLED
