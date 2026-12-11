/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTStubAssembler.h"

namespace JSC { namespace AOT {

// For a stub that would give the cell new storage, or a value that its caller has not published. C++ does both with a barrier.
[[nodiscard]] CCallHelpers::JumpList branchIfPublished(StubAssembler&, GPRReg cell);
[[nodiscard]] CCallHelpers::JumpList branchUnlessWhite(StubAssembler&, GPRReg cell);

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
