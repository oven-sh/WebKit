/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/JSExportMacros.h>

namespace JSC {

class JSCell;
struct ClassInfo;

// Thread.restrict() gives an object a subclass of its class, whose method table checks the thread, and the structure flags of
// an exotic object. That keeps it off the fast paths, so no other object pays for a check.
JS_EXPORT_PRIVATE bool isClassOfRestrictedObjects(const ClassInfo*);
JS_EXPORT_PRIVATE bool isRestrictedToThread(const JSCell*);

} // namespace JSC
