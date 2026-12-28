/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(JIT)

#include "PropertyInlineCache.h"

namespace JSC {

// What a PropertyInlineCache calls with threads, in all of its states. The ordinary operations assume that there are none.
CodePtr<CFunctionPtrTag> slowOperationWithThreads(AccessType);

// The same, given the operation that a cache otherwise starts with. Any other function is returned as it is.
CodePtr<CFunctionPtrTag> replaceSlowOperationWithThreads(CodePtr<CFunctionPtrTag>);

// Generic accesses, from JITOperations.cpp. The profile may be null.
JSValue getByValWithThreads(JSGlobalObject*, JSValue base, JSValue receiver, JSValue key, ArrayProfile*);
void putByValWithThreads(JSGlobalObject*, JSValue base, JSValue key, JSValue, ArrayProfile*, ECMAMode, bool isDirect);
bool deleteByValWithThreads(JSGlobalObject*, JSValue base, JSValue key, ECMAMode);

} // namespace JSC

#endif
