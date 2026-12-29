/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if USE(BUN_JSC_ADDITIONS)

namespace JSC {

class VM;

// Interpreter::withEvalOrigin() caches the location that VM::onComputeErrorInfo() returned for the last eval call site.
// The host calls this when that location may have changed.
JS_EXPORT_PRIVATE void invalidateEvalOriginCache(VM&);

} // namespace JSC

#endif // USE(BUN_JSC_ADDITIONS)
