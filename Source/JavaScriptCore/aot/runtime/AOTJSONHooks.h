/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include <JavaScriptCore/JSCJSValue.h>
#include <JavaScriptCore/JSExportMacros.h>
#include <JavaScriptCore/MarkedVector.h>
#include <optional>
#include <span>
#include <wtf/text/StringView.h>
#include <wtf/text/WTFString.h>

namespace JSC {

class JSGlobalObject;

namespace AOT {

enum class JSONTextMemory : bool { Constant, MayChange };

JSValue tryParseJSON(JSGlobalObject*, StringView, JSONTextMemory = JSONTextMemory::Constant);
// Appends the value of each line, and returns the offset of the end of the last one. The bytes may change meanwhile.
// Where it returns nothing it has appended nothing, and streamingJSONParse() says what the text is.
JS_EXPORT_PRIVATE std::optional<size_t> tryParseJSONLines(JSGlobalObject*, std::span<const char8_t> utf8, MarkedArgumentBuffer& values);
[[noreturn]] void crashOnJSONOutputMismatch(const String& written, const String& genericOutput);

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
