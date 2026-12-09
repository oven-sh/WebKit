/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include <JavaScriptCore/JSExportMacros.h>
#include <wtf/text/ASCIILiteral.h>

namespace JSC {

class VM;

namespace AOT {

// From here on, every object is looked at before collections, and the file at `path` is kept up to date with what they held
// (object/AOTObservedValue.h). It gets no values, and no name that the program does not spell. Call it before any Worker starts.
// Returns why nothing is recorded, or null.
JS_EXPORT_PRIVATE ASCIILiteral startLayoutRecording(const char* path);

// Null unless layouts are recorded. A pointer, so that an executable that does not record can be trimmed of the recorder.
extern void (*recordLayoutsBeforeCollection)(VM&);

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
