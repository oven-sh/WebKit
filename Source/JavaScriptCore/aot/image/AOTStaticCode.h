/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "JSExportMacros.h"
#include <span>
#include <string_view>
#include <wtf/Vector.h>

namespace JSC {

class VM;

namespace AOT {

// Machine code for the static tier, whose functions use the C calling convention and know nothing of cells or of a VM.
// A function is one operation per line. The result has to be mapped at `address`, below 2 GB, and begins with the
// 32-bit address of each function. The text is trusted like the rest of the compiler: a malformed one crashes.
JS_EXPORT_PRIVATE WTF::Vector<uint8_t> compileStaticCode(std::span<const std::string_view> functions, uint32_t address);

// The same, for a caller that links and unwinds the code itself. For each function the result has these 32-bit words:
// its size, its alignment, and the numbers of its saved registers and of its calls; for each register, its number (from 32 if it is
// a floating-point one) and its distance below the frame pointer; for each call, where it ends, its callee or 0,
// its note, and the offset of its handler or 0. The bytes follow, padded to a word.
JS_EXPORT_PRIVATE WTF::Vector<uint8_t> compileUnlinkedStaticCode(std::span<const std::string_view> functions);

// Static code cannot poll a VM. While `vm` is asked to terminate, `limit` is the highest address, and otherwise what it is now.
// There is one of these for the process.
JS_EXPORT_PRIVATE void setStaticStackLimit(VM&, uintptr_t& limit);

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
