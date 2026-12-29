/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(JIT)

#include "Instruction.h"

namespace JSC {

class CCallHelpers;
class CodeBlock;
class JSCell;

// See "Counts" in docs/Exposure.md. It knows cells by their addresses, so it needs --useGC=0.
namespace ExposureCensus {

void emitCount(CCallHelpers&, CodeBlock*, const JSInstruction*, unsigned bytecodeOffset);
void emitCountBehind(CCallHelpers&, const JSInstruction*);
void countLock(JSCell*);

} } // namespace JSC::ExposureCensus

#endif // ENABLE(JIT)
