/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include <JavaScriptCore/PropertyName.h>

namespace JSC {

class JSObject;
class VM;

namespace AOT {

// Under the object's lock. Whether defining a value in place of this accessor stops the other threads, which lets go of the lock.
JS_EXPORT_PRIVATE bool replacingAccessorStopsOtherThreads(VM&, JSObject*, PropertyName);

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
