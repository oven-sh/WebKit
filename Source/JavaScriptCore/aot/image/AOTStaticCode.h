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
// Then come as many words as the alignment has above its low byte. If any, they are the size of the frame plus one, and a row for each call, C calls too:
// where it ends, and two sets of a bit for each four bytes from the frame pointer down. They say what those hold during that call:
// - neither: something that is not read again.
// - the first: anything.
// - both: a number.
// - the second: the low half of a whole value, which is no address unless it is within 2^48 of zero.
// The type of a parameter, a load or a call may be followed by "N" or "V" for those two, as in "Load iV". See StaticContents for the rest.
// "Slot <size> <is list> <wholes> <numbers>" says the same by a bit for each word. If pairs of a first moment and an end follow,
// it is only in use during the calls whose moment is in one of those ranges. The moment of a call follows
// its type, as in "Call i@3", or else is its note. One that has none may use any slot.
// At the place of a saved register, the bits are about what the function itself has in that register.
JS_EXPORT_PRIVATE WTF::Vector<uint8_t> compileUnlinkedStaticCode(std::span<const std::string_view> functions);

// "Site <note>" in front of a load or a store of 64 bits makes it one of only 32, which the caller may replace with a jump to code that
// does it in another way. So nothing is assumed about the high half of its value, nor about the flags behind it. It is listed like a
// call without a callee, whose note has the size of the instruction added. On x86-64, that has a REX, a SIB and a displacement.
// The note is a multiple of 16, and not 0. Only unlinked code may have sites.
#define JSC_STATIC_CODE_HAS_SITES 1

// Static code cannot poll a VM. While `vm` is asked to terminate, `limit` is the highest address, and otherwise what it is now.
// There is one of these for the process.
JS_EXPORT_PRIVATE void setStaticStackLimit(VM&, uintptr_t& limit);

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
