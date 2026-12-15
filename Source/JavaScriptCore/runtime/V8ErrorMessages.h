/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "ErrorType.h"
#include "JSCJSValue.h"
#include "Options.h"
#include "PropertyName.h"

namespace JSC {

class ThrowScope;

// What Options::useV8ErrorMessages() makes the engine's errors say.

enum class RejectedPropertyOperation : uint8_t { Put, Define, Delete };
enum class NullishAccess : uint8_t { Read, Write };

ALWAYS_INLINE bool usesV8ErrorMessages()
{
#if USE(BUN_JSC_ADDITIONS)
    return Options::useV8ErrorMessages();
#else
    return false;
#endif
}

// Object::NoSideEffectsToString
JS_EXPORT_PRIVATE String describeAsV8(JSGlobalObject*, JSValue);

// For "<value> is not a function" and the like, `valueDescription` is what the message said of the value before source text was added.
JSObject* rewordAsV8(JSGlobalObject*, JSObject* newError, std::optional<StringView> valueDescription = std::nullopt);
// Uses `message` as is. A null message means that it was too long to build.
JS_EXPORT_PRIVATE JSObject* createErrorWithV8Message(JSGlobalObject*, ErrorType, const String& message);
String v8SyntaxErrorMessage(const String& message, StringView source, unsigned tokenStart, unsigned tokenEnd);
String v8JSONSyntaxErrorMessage(StringView source);
String v8RegExpErrorMessage(ASCIILiteral message, StringView pattern, StringView flags);

JS_EXPORT_PRIVATE JSObject* createRejectedPropertyError(JSGlobalObject*, ASCIILiteral message, RejectedPropertyOperation, JSValue receiver, PropertyName);
JS_EXPORT_PRIVATE JSObject* createRejectedPropertyError(JSGlobalObject*, ASCIILiteral message, RejectedPropertyOperation, JSValue receiver, JSValue key);
JS_EXPORT_PRIVATE bool rejectProperty(JSGlobalObject*, ThrowScope&, bool shouldThrow, ASCIILiteral message, RejectedPropertyOperation, JSValue receiver, PropertyName);
JS_EXPORT_PRIVATE bool rejectProperty(JSGlobalObject*, ThrowScope&, bool shouldThrow, ASCIILiteral message, RejectedPropertyOperation, JSValue receiver, uint64_t index);
JS_EXPORT_PRIVATE JSObject* createV8NotIterableError(JSGlobalObject*, JSValue);
JS_EXPORT_PRIVATE JSObject* createNullishAccessError(JSGlobalObject*, JSValue base, NullishAccess, JSValue key);
JS_EXPORT_PRIVATE JSObject* createNullishAccessError(JSGlobalObject*, JSValue base, NullishAccess, PropertyName);

} // namespace JSC
