/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTHeaps.h"
#include "AOTMachine.h"

namespace JSC { namespace AOT { namespace Typed {

// Whether any call may return with the Instance of another thread in its register. For a procedure that is ready to be encoded.
// The values of the program are good on any thread, even if they came out of a cache of one.
bool frameMayChangeVM(const Machine::Procedure&, const AOTHeaps&, std::span<const Machine::Operation* const> valuesOfProgram);
// Likewise, with the frame copied to another stack.
bool frameMayChangeAddress(const Machine::Procedure&);

// A word that is missing here only keeps some frames from moving.
bool isFixedForOneThread(ptrdiff_t offsetInInstance);

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
