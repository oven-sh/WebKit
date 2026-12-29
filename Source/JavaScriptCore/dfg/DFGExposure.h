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
struct Node;

bool usesWhatIsExposed(CodeBlock*);

bool performExposureCheckInsertion(Graph&);

bool makesLocalObject(Node*);

// Puts a CheckLocal in front of each access to an object that is likely to be local, and a Publish in front of each other store.
// A cell never becomes local again, so one that passes has been local since any earlier access. That is why the access can move and the check stay.
bool performLocalitySpeculation(Graph&);

} // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
