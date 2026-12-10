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

namespace JSC { namespace AOT {

// Machine code for the static tier, whose functions use the C calling convention and know nothing of cells or of a VM.
// A function is one B3 value per line. The result has to be mapped at `address`, below 2 GB, and begins with the
// 32-bit address of each function. The text is trusted like the rest of the compiler: a malformed one crashes.
JS_EXPORT_PRIVATE WTF::Vector<uint8_t> compileStaticCode(std::span<const std::string_view> functions, uint32_t address);

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
