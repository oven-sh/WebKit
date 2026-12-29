/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(DFG_JIT)

#include "ExposureSimulation.h"

namespace JSC {
class CodeBlock;
}

namespace JSC::DFG {

class Graph;

bool usesWhatIsExposed(CodeBlock*);

bool performExposureCheckInsertion(Graph&);

} // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
