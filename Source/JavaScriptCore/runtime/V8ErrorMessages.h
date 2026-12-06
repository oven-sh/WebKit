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

// For "<value> is not a function" and the like, `descriptionOfValue` is what the message said of the value before source text was added.
JSObject* rewordAsV8(JSGlobalObject*, JSObject* newError, std::optional<StringView> descriptionOfValue = std::nullopt);
// Not reworded. Null is a message that was too long to make.
JS_EXPORT_PRIVATE JSObject* createErrorWithV8Message(JSGlobalObject*, ErrorType, const String& message);
String syntaxErrorMessageOfV8(const String& message, StringView source, unsigned tokenStart, unsigned tokenEnd);
String jsonSyntaxErrorMessageOfV8(StringView source);
String regExpErrorMessageOfV8(ASCIILiteral message, StringView pattern, StringView flags);

JS_EXPORT_PRIVATE JSObject* createRejectedPropertyError(JSGlobalObject*, ASCIILiteral message, RejectedPropertyOperation, JSValue receiver, PropertyName);
JS_EXPORT_PRIVATE JSObject* createRejectedPropertyError(JSGlobalObject*, ASCIILiteral message, RejectedPropertyOperation, JSValue receiver, JSValue key);
JS_EXPORT_PRIVATE bool rejectProperty(JSGlobalObject*, ThrowScope&, bool shouldThrow, ASCIILiteral message, RejectedPropertyOperation, JSValue receiver, PropertyName);
JS_EXPORT_PRIVATE bool rejectProperty(JSGlobalObject*, ThrowScope&, bool shouldThrow, ASCIILiteral message, RejectedPropertyOperation, JSValue receiver, uint64_t index);
JS_EXPORT_PRIVATE JSObject* createNotIterableErrorOfV8(JSGlobalObject*, JSValue);
JS_EXPORT_PRIVATE JSObject* createNullishAccessError(JSGlobalObject*, JSValue base, NullishAccess, JSValue key);
JS_EXPORT_PRIVATE JSObject* createNullishAccessError(JSGlobalObject*, JSValue base, NullishAccess, PropertyName);

} // namespace JSC
