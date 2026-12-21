/*
 *  Copyright (C) 1999-2002 Harri Porten (porten@kde.org)
 *  Copyright (C) 2001 Peter Kelly (pmk@post.com)
 *  Copyright (C) 2003-2025 Apple Inc. All rights reserved.
 *  Copyright (C) 2007 Cameron Zwarich (cwzwarich@uwaterloo.ca)
 *  Copyright (C) 2007 Maks Orlovich
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Library General Public
 *  License as published by the Free Software Foundation; either
 *  version 2 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Library General Public License for more details.
 *
 *  You should have received a copy of the GNU Library General Public License
 *  along with this library; see the file COPYING.LIB.  If not, write to
 *  the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 *  Boston, MA 02110-1301, USA.
 *
 */

#include "config.h"
#include "JSGlobalObjectFunctions.h"

#include "AOTRuntimeHooks.h"
#include "CallFrame.h"
#include "DecimalNumberScanner.h"
#include "GlobalObjectMethodTable.h"
#include "ImportMap.h"
#include "IndirectEvalExecutable.h"
#include "InlineCallFrame.h"
#include "Interpreter.h"
#include "IntlDateTimeFormat.h"
#include "JSCInlines.h"
#include "JSModuleLoader.h"
#include "JSPromise.h"
#include "JSSet.h"
#include "LiteralParser.h"
#include "ObjectConstructorInlines.h"
#include "ParseInt.h"
#include "SourceCharacters.h"
#include "SourceProfiler.h"
#include <stdio.h>
#include <wtf/ASCIICType.h>
#include <wtf/Assertions.h>
#include <wtf/FastFloat.h>
#include <wtf/dtoa.h>
#include <wtf/text/ASCIIFastPath.h>
#include <wtf/text/ParsingUtilities.h>
#include <wtf/text/StringBuilder.h>
#include "ObjectConstructorInlines.h"

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

// The number of code units that encodeURI(), encodeURIComponent() or escape() makes of each code unit below 0x100: one
// where the function leaves it as it is.
using EncodedLengths = std::array<uint8_t, 256>;

static consteval EncodedLengths lengthsEncoded(std::string_view unescapedCharacters, uint8_t lengthBelow0x80, uint8_t lengthFrom0x80)
{
    EncodedLengths lengths { };
    for (unsigned character = 0; character < lengths.size(); ++character)
        lengths[character] = character < 0x80 ? lengthBelow0x80 : lengthFrom0x80;
    for (char character : unescapedCharacters)
        lengths[static_cast<uint8_t>(character)] = 1;
    return lengths;
}

// Each octet of the UTF-8 transformation of a code unit that is escaped becomes the three code units "%XY".
static constexpr auto lengthsEncodedAsURI = lengthsEncoded("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789!#$&'()*+,-./:;=?@_~", 3, 6);
static constexpr auto lengthsEncodedAsURIComponent = lengthsEncoded("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789!'()*-._~", 3, 6);
// escape() makes "%XY" of a code unit below 0x100, and "%uWXYZ" of any other.
static constexpr auto lengthsEscaped = lengthsEncoded("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789*+-./@_", 3, 3);

// The number of code units at the start that the function leaves as they are.
template<typename CharacterType>
static ALWAYS_INLINE size_t lengthOfUnchangedPrefix(std::span<const CharacterType> characters, const EncodedLengths& lengths)
{
    const CharacterType* data = characters.data();
    size_t size = characters.size();
    auto isUnchanged = [&](size_t index) ALWAYS_INLINE_LAMBDA {
        char32_t character = data[index];
        return character < lengths.size() && lengths[character] == 1;
    };

    // Most strings are short, or have their first escaped code unit near the start.
    size_t index = 0;
    size_t endOfStart = std::min<size_t>(size, 8);
    while (index < endOfStart && isUnchanged(index))
        ++index;
    if (index < endOfStart || index == size)
        return index;

    // Behind that, sixteen code units that all stay make sixteen code units: the sum takes no branch for each of them.
    constexpr size_t stride = 16;
    for (; size - index >= stride; index += stride) {
        unsigned total = 0;
        for (size_t place = 0; place < stride; ++place) {
            char32_t character = data[index + place];
            total += character < lengths.size() ? lengths[character] : 2;
        }
        if (total != stride)
            break;
    }
    while (index < size && isUnchanged(index))
        ++index;
    return index;
}

// Null without memory.
template<typename CharacterType>
static NEVER_INLINE JSString* tryCopyIn8Bits(VM& vm, std::span<const CharacterType> characters)
{
    if (characters.empty())
        return jsEmptyString(vm);
    if (characters.size() == 1)
        return jsSingleCharacterString(vm, static_cast<Latin1Character>(characters[0]));
    std::span<Latin1Character> copy;
    RefPtr<StringImpl> impl = StringImpl::tryCreateUninitialized(characters.size(), copy);
    if (!impl) [[unlikely]]
        return nullptr;
    StringImpl::copyCharacters(copy, characters);
    return jsNontrivialString(vm, String { impl.releaseNonNull() });
}

// characters are those of string, and all of them are below 0x100. Null without memory.
template<typename CharacterType>
static ALWAYS_INLINE JSString* tryUnchangedArgument(VM& vm, JSString* string, std::span<const CharacterType> characters)
{
    if constexpr (sizeof(CharacterType) == 1) {
        // A substring and a string of the embedder's keep more alive than their own characters, and the caller may keep
        // the result for longer than the argument. Every other rope is resolved by now.
        if (!string->isRope()) [[likely]] {
            if (auto* impl = string->tryGetValueImpl(); !impl->isSubString() && !impl->isExternal()) [[likely]]
                return string;
        }
    } else
        UNUSED_PARAM(string);
    return tryCopyIn8Bits(vm, characters);
}

JSString* tryUnchangedURIArgument(VM& vm, JSString* string, std::span<const Latin1Character> characters)
{
    return tryUnchangedArgument(vm, string, characters);
}

enum class URIEncodingFailure : bool { LoneSurrogate, OutOfMemory };

// 18.2.6.1.1 Runtime Semantics: Encode ( string, unescapedSet )
// https://tc39.github.io/ecma262/#sec-encode
// Null where Encode throws, and failure says what.
template<typename CharacterType>
static JSString* tryEncodeURI(VM& vm, JSString* string, std::span<const CharacterType> characters, const EncodedLengths& lengths, URIEncodingFailure& failure)
{
    failure = URIEncodingFailure::OutOfMemory;

    // 4-c. A code unit in unescapedSet is one code unit of R. Where all are, R has the code units of the string.
    size_t prefixLength = lengthOfUnchangedPrefix(characters, lengths);
    if (prefixLength == characters.size())
        return tryUnchangedArgument(vm, string, characters);

    // The length of R, with the checks of step 4-d.
    const CharacterType* end = std::to_address(characters.end());
    const CharacterType* firstEscaped = characters.data() + prefixLength;
    uint64_t length = prefixLength;
    for (const CharacterType* cursor = firstEscaped; cursor != end; ++cursor) {
        char32_t character = *cursor;
        if (character < lengths.size())
            length += lengths[character];
        else if (character < 0x800)
            length += 6;
        else if (!U16_IS_SURROGATE(character))
            length += 9;
        else if (U16_IS_LEAD(character) && cursor + 1 != end && U16_IS_TRAIL(cursor[1])) {
            length += 12;
            ++cursor;
        } else {
            failure = URIEncodingFailure::LoneSurrogate;
            return nullptr;
        }
    }
    if (length > String::MaxLength) [[unlikely]]
        return nullptr;

    std::span<Latin1Character> encoded;
    RefPtr<StringImpl> impl = StringImpl::tryCreateUninitialized(static_cast<size_t>(length), encoded);
    if (!impl) [[unlikely]]
        return nullptr;

    StringImpl::copyCharacters(encoded.first(prefixLength), characters.first(prefixLength));
    Latin1Character* to = encoded.data() + prefixLength;
    for (const CharacterType* cursor = firstEscaped; cursor != end; ++cursor) {
        char32_t character = *cursor;
        if (character < lengths.size() && lengths[character] == 1) {
            *to++ = static_cast<Latin1Character>(character);
            continue;
        }
        if (U16_IS_LEAD(character))
            character = U16_GET_SUPPLEMENTARY(character, *++cursor);
        std::array<uint8_t, U8_MAX_LENGTH> octets;
        unsigned numberOfOctets = 0;
        U8_APPEND_UNSAFE(octets, numberOfOctets, character);
        for (unsigned place = 0; place < numberOfOctets; ++place) {
            uint8_t octet = octets[place];
            *to++ = '%';
            *to++ = upperNibbleToASCIIHexDigit(octet);
            *to++ = lowerNibbleToASCIIHexDigit(octet);
        }
    }
    RELEASE_ASSERT(to == std::to_address(encoded.end()));
    return jsNontrivialString(vm, String { impl.releaseNonNull() });
}

JSString* tryEncodeURI(VM& vm, JSString* string, StringView characters, URIEncoding encoding)
{
    const auto& lengths = encoding == URIEncoding::URI ? lengthsEncodedAsURI : lengthsEncodedAsURIComponent;
    URIEncodingFailure failure;
    return characters.is8Bit() ? tryEncodeURI(vm, string, characters.span8(), lengths, failure) : tryEncodeURI(vm, string, characters.span16(), lengths, failure);
}

// Reads the argument of encodeURI(), encodeURIComponent() or escape() as a string. The function gets the JSString beside
// its characters, so that it can return the argument.
static ALWAYS_INLINE JSValue withStringArgument(JSGlobalObject* globalObject, JSValue argument, const auto& function)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    JSString* string = argument.toStringOrNull(globalObject);
    EXCEPTION_ASSERT(!!scope.exception() == !string);
    if (!string) [[unlikely]]
        return { };
    auto view = string->view(globalObject);
    RETURN_IF_EXCEPTION(scope, { });
    if (view->is8Bit())
        RELEASE_AND_RETURN(scope, function(string, view->span8()));
    RELEASE_AND_RETURN(scope, function(string, view->span16()));
}

static JSValue encode(JSGlobalObject* globalObject, JSValue argument, const EncodedLengths& lengths)
{
    return withStringArgument(globalObject, argument, [&](JSString* string, auto characters) -> JSValue {
        VM& vm = globalObject->vm();
        auto scope = DECLARE_THROW_SCOPE(vm);
        URIEncodingFailure failure;
        if (JSString* encoded = tryEncodeURI(vm, string, characters, lengths, failure)) [[likely]]
            return encoded;
        if (failure == URIEncodingFailure::LoneSurrogate)
            return throwException(globalObject, scope, createURIError(globalObject, "String contained an illegal UTF-16 sequence."_s));
        return throwOutOfMemoryError(globalObject, scope);
    });
}

template <typename CharType>
ALWAYS_INLINE
static JSValue decode(JSGlobalObject* globalObject, std::span<const CharType> characters, const WTF::BitSet<256>& doNotUnescape, bool strict)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    StringBuilder builder(OverflowPolicy::RecordOverflow);
    size_t k = 0;
    char16_t u = 0;
    while (k < characters.size()) {
        const CharType* p = characters.data() + k;
        CharType c = *p;
        if (c == '%') {
            size_t charLen = 0;
            if (k + 3 <= characters.size() && isASCIIHexDigit(p[1]) && isASCIIHexDigit(p[2])) {
                const char b0 = convertHex(p[1], p[2]);
                const int sequenceLen = 1 + U8_COUNT_TRAIL_BYTES(b0);
                if ((k + sequenceLen * 3) <= characters.size()) {
                    charLen = sequenceLen * 3;
                    uint8_t sequence[U8_MAX_LENGTH];
                    sequence[0] = b0;
                    for (int i = 1; i < sequenceLen; ++i) {
                        const CharType* q = p + i * 3;
                        if (q[0] == '%' && isASCIIHexDigit(q[1]) && isASCIIHexDigit(q[2]))
                            sequence[i] = convertHex(q[1], q[2]);
                        else {
                            charLen = 0;
                            break;
                        }
                    }
                    if (charLen != 0) {
                        char32_t character;
                        int32_t offset = 0;
                        U8_NEXT(sequence, offset, sequenceLen, character);
                        if (character == static_cast<char32_t>(U_SENTINEL))
                            charLen = 0;
                        else if (!U_IS_BMP(character)) {
                            // Convert to surrogate pair.
                            ASSERT(U_IS_SUPPLEMENTARY(character));
                            builder.append(U16_LEAD(character));
                            u = U16_TRAIL(character);
                        } else {
                            ASSERT(!U_IS_SURROGATE(character));
                            u = static_cast<char16_t>(character);
                        }
                    }
                }
            }
            if (charLen == 0) {
                if (strict)
                    return throwException(globalObject, scope, createURIError(globalObject, "URI error"_s));
                // The only case where we don't use "strict" mode is the "unescape" function.
                // For that, it's good to support the wonky "%u" syntax for compatibility with WinIE.
                if (k + 6 <= characters.size() && p[1] == 'u'
                        && isASCIIHexDigit(p[2]) && isASCIIHexDigit(p[3])
                        && isASCIIHexDigit(p[4]) && isASCIIHexDigit(p[5])) {
                    charLen = 6;
                    u = convertUnicode(p[2], p[3], p[4], p[5]);
                }
            }
            if (charLen && (u >= 128 || !doNotUnescape.get(static_cast<Latin1Character>(u)))) {
                builder.append(u);
                k += charLen;
                continue;
            }
        }
        ++k;
        builder.append(c);
    }
    if (builder.hasOverflowed()) [[unlikely]]
        return throwOutOfMemoryError(globalObject, scope);
    RELEASE_AND_RETURN(scope, jsString(vm, WTF::move(builder).toString()));
}

static JSValue decode(JSGlobalObject* globalObject, JSValue argument, const WTF::BitSet<256>& doNotUnescape, bool strict)
{
    return toStringView(globalObject, argument, [&] (StringView view) {
        if (view.is8Bit())
            return decode(globalObject, view.span8(), doNotUnescape, strict);
        return decode(globalObject, view.span16(), doNotUnescape, strict);
    });
}

static const int SizeOfInfinity = 8;

template <typename CharType>
NODELETE static bool isInfinity(std::span<const CharType> data)
{
    return data.size() >= SizeOfInfinity
        && data[0] == 'I'
        && data[1] == 'n'
        && data[2] == 'f'
        && data[3] == 'i'
        && data[4] == 'n'
        && data[5] == 'i'
        && data[6] == 't'
        && data[7] == 'y';
}

// See ecma-262 6th 11.8.3
template <typename CharType>
NODELETE static double jsBinaryIntegerLiteral(std::span<const CharType>& data)
{
    // Binary number.
    skip(data, 2);
    auto firstDigitPosition = data;
    double number = 0;
    while (true) {
        number = number * 2 + (consume(data) - '0');
        if (data.empty())
            break;
        if (!isASCIIBinaryDigit(data.front()))
            break;
    }
    if (number >= mantissaOverflowLowerBound)
        number = parseIntOverflow(firstDigitPosition.first(data.data() - firstDigitPosition.data()), 2);

    return number;
}

// See ecma-262 6th 11.8.3
template <typename CharType>
NODELETE static double jsOctalIntegerLiteral(std::span<const CharType>& data)
{
    // Octal number.
    skip(data, 2);
    auto firstDigitPosition = data;
    double number = 0;
    while (true) {
        number = number * 8 + (consume(data) - '0');
        if (data.empty())
            break;
        if (!isASCIIOctalDigit(data.front()))
            break;
    }
    if (number >= mantissaOverflowLowerBound)
        number = parseIntOverflow(firstDigitPosition.first(data.data() - firstDigitPosition.data()), 8);

    return number;
}

// See ecma-262 6th 11.8.3
template <typename CharType>
NODELETE static double jsHexIntegerLiteral(std::span<const CharType>& data)
{
    // Hex number.
    skip(data, 2);
    auto firstDigitPosition = data;
    double number = 0;
    while (true) {
        number = number * 16 + toASCIIHexValue(consume(data));
        if (data.empty())
            break;
        if (!isASCIIHexDigit(data.front()))
            break;
    }
    if (number >= mantissaOverflowLowerBound)
        number = parseIntOverflow(firstDigitPosition.first(data.data() - firstDigitPosition.data()), 16);

    return number;
}

// See ecma-262 6th 11.8.3
template <typename CharType>
static double jsStrDecimalLiteral(std::span<const CharType>& data)
{
    RELEASE_ASSERT(!data.empty());

    size_t parsedLength;
    double number = parseDouble(data, parsedLength);
    if (parsedLength) {
        skip(data, parsedLength);
        return number;
    }

    // Check for [+-]?Infinity
    switch (data.front()) {
    case 'I':
        if (isInfinity(data)) {
            skip(data, SizeOfInfinity);
            return std::numeric_limits<double>::infinity();
        }
        break;

    case '+':
        if (isInfinity(data.subspan(1))) {
            skip(data, SizeOfInfinity + 1);
            return std::numeric_limits<double>::infinity();
        }
        break;

    case '-':
        if (isInfinity(data.subspan(1))) {
            skip(data, SizeOfInfinity + 1);
            return -std::numeric_limits<double>::infinity();
        }
        break;
    }

    // Not a number.
    return PNaN;
}

template <typename CharacterType>
static double toDouble(std::span<const CharacterType> characters)
{
    // Skip leading white space.
    skipWhile<isStrWhiteSpace>(characters);

    // Empty string.
    if (characters.empty())
        return 0.0;

    // Only these characters can start a StrNumericLiteral once white space is skipped.
    auto first = characters.front();
    if (!isASCIIDigit(first) && first != '.' && first != '+' && first != '-' && first != 'I')
        return PNaN;

    double number;
    if (characters.front() == '0' && characters.size() > 2) {
        if ((characters[1] | 0x20) == 'x' && isASCIIHexDigit(characters[2]))
            number = jsHexIntegerLiteral(characters);
        else if ((characters[1] | 0x20) == 'o' && isASCIIOctalDigit(characters[2]))
            number = jsOctalIntegerLiteral(characters);
        else if ((characters[1] | 0x20) == 'b' && isASCIIBinaryDigit(characters[2]))
            number = jsBinaryIntegerLiteral(characters);
        else
            number = jsStrDecimalLiteral(characters);
    } else
        number = jsStrDecimalLiteral(characters);

    // Allow trailing white space.
    skipWhile<isStrWhiteSpace>(characters);

    if (!characters.empty())
        return PNaN;

    return number;
}

// Continues after the digits at the start of unsignedCharacters, rather than having the double parser scan them again.
template<typename CharacterType>
static NEVER_INLINE double toDoubleAfterInteger(std::span<const CharacterType> characters, std::span<const CharacterType> unsignedCharacters, size_t integerLength, uint64_t integer)
{
    auto rest = unsignedCharacters.subspan(integerLength);
    auto decimal = scanDecimalNumber<DecimalFractionSyntax::AllowsEmpty>(unsignedCharacters.data(), rest.data(), std::to_address(rest.end()), integer);
    if (!decimal)
        return toDouble(characters);

    skip(rest, decimal->end - rest.data());
    skipWhile<isStrWhiteSpace>(rest);
    if (!rest.empty())
        return PNaN;

    double number = WTF::parseDoubleFromDecimalDigits(decimal->mantissa, decimal->exponent, decimal->digitCount);
    return unsignedCharacters.size() == characters.size() ? number : -number;
}

template<typename CharacterType>
static ALWAYS_INLINE bool canScanAsDecimal(std::span<const CharacterType> characters)
{
    // This many characters cannot have too many digits for uint64_t or scanDecimalNumber.
    if (characters.size() < 2 || characters.size() > maxMantissaDigitsForDecimalNumber)
        return false;
    auto first = characters.front();
    if (first == '-')
        return isASCIIDigit(characters[1]);
    // "0x", "0o" and "0b" are not decimal.
    return isASCIIDigit(first) && !(first == '0' && isASCIIAlpha(characters[1]));
}

// See ecma-262 6th 11.8.3
template<typename CharacterType>
static ALWAYS_INLINE double jsToNumber(std::span<const CharacterType> characters)
{
    if (characters.size() == 1) {
        auto c = characters.front();
        if (isASCIIDigit(c))
            return c - '0';
        if (isStrWhiteSpace(c))
            return 0;
        return PNaN;
    }

    if (characters.size() == 2 && characters.front() == '-') {
        auto c = characters[1];
        if (c == '0')
            return -0.0;
        if (isASCIIDigit(c))
            return -static_cast<int32_t>(c - '0');
        return PNaN;
    }

    if (characters.empty())
        return 0;

    if (canScanAsDecimal(characters)) {
        auto unsignedCharacters = characters;
        if (characters.front() == '-')
            skip(unsignedCharacters, 1);

        size_t length = 0;
        uint64_t integer = 0;
        while (length < unsignedCharacters.size() && isASCIIDigit(unsignedCharacters[length]))
            integer = integer * 10 + (unsignedCharacters[length++] - '0');
        if (length < unsignedCharacters.size())
            return toDoubleAfterInteger(characters, unsignedCharacters, length, integer);
        double number = static_cast<double>(integer);
        return unsignedCharacters.size() == characters.size() ? number : -number;
    }

    // Infinity is the only StrNumericLiteral that starts with a letter.
    if (isASCIIAlpha(characters.front()) && characters.front() != 'I')
        return PNaN;

    return toDouble(characters);
}

double jsToNumber(StringView s)
{
    if (s.is8Bit())
        return jsToNumber(s.span8());
    return jsToNumber(s.span16());
}

static double parseFloat(StringView s)
{
    if (s.length() == 1) {
        char16_t c = s[0];
        if (isASCIIDigit(c))
            return c - '0';
        return PNaN;
    }

    if (s.is8Bit()) {
        auto data = s.span8();

        // Skip leading white space.
        skipWhile<isStrWhiteSpace>(data);

        // Empty string.
        if (data.empty())
            return PNaN;

        return jsStrDecimalLiteral(data);
    }

    auto data = s.span16();

    // Skip leading white space.
    skipWhile<isStrWhiteSpace>(data);

    // Empty string.
    if (data.empty())
        return PNaN;

    return jsStrDecimalLiteral(data);
}

JSC_DEFINE_HOST_FUNCTION(globalFuncEval, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    JSValue x = callFrame->argument(0);
    String programSource;
    bool isTrusted = false;
    if (x.isString()) [[likely]] {
        programSource = x.toWTFString(globalObject);
        RETURN_IF_EXCEPTION(scope, { });
    } else if (Options::useTrustedTypes() && x.isObject()) {
        auto* structure = globalObject->trustedScriptStructure();
        if (structure == asObject(x)->structure()) {
            programSource = x.toWTFString(globalObject);
            RETURN_IF_EXCEPTION(scope, { });
            isTrusted = true;
        } else {
            auto code = globalObject->globalObjectMethodTable()->codeForEval(globalObject, x);
            RETURN_IF_EXCEPTION(scope, { });
            if (!code.isNull()) {
                programSource = code;
                isTrusted = true;
            }
        }
    }

    if (programSource.isNull())
        return JSValue::encode(x);

    if (globalObject->trustedTypesEnforcement() != TrustedTypesEnforcement::None && !isTrusted) {
        bool canCompileStrings = globalObject->globalObjectMethodTable()->canCompileStrings(globalObject, CompilationType::IndirectEval, programSource, *vm.emptyList);
        RETURN_IF_EXCEPTION(scope, { });
        if (!canCompileStrings) {
            throwException(globalObject, scope, createEvalError(globalObject, "Refused to evaluate a string as JavaScript because this document requires a 'Trusted Type' assignment."_s));
            return { };
        }
    }

    if (!globalObject->evalEnabled() && globalObject->trustedTypesEnforcement() != TrustedTypesEnforcement::EnforcedWithEvalEnabled) {
        globalObject->globalObjectMethodTable()->reportViolationForUnsafeEval(globalObject, programSource);
        throwException(globalObject, scope, createEvalError(globalObject, globalObject->evalDisabledErrorMessage()));
        return JSValue::encode(jsUndefined());
    }

    if (SourceProfiler::g_profilerHook) [[unlikely]] {
        SourceOrigin sourceOrigin = callFrame->callerSourceOrigin(vm);
        SourceTaintedness sourceTaintedOrigin = computeNewSourceTaintednessFromStack(vm, callFrame);
        auto source = makeSource(programSource, sourceOrigin, sourceTaintedOrigin);
        SourceProfiler::profile(SourceProfiler::Type::Eval, source);
    }

    JSValue parsedValue = tryEvalAsJSON(globalObject, programSource, nullptr);
    RETURN_IF_EXCEPTION(scope, { });
    if (parsedValue)
        return JSValue::encode(parsedValue);

    SourceOrigin sourceOrigin = callFrame->callerSourceOrigin(vm);
    SourceTaintedness sourceTaintedOrigin = computeNewSourceTaintednessFromStack(vm, callFrame);
    LexicallyScopedFeatures lexicallyScopedFeatures = globalObject->globalScopeExtension() ? TaintedByWithScopeLexicallyScopedFeature : NoLexicallyScopedFeatures;
    EvalExecutable* eval = IndirectEvalExecutable::tryCreate(globalObject, makeSource(programSource, sourceOrigin, sourceTaintedOrigin), lexicallyScopedFeatures, DerivedContextType::None, false, EvalContextType::None);
    EXCEPTION_ASSERT(!!scope.exception() == !eval);
    if (!eval)
        return encodedJSValue();

    RELEASE_AND_RETURN(scope, JSValue::encode(vm.interpreter.executeEval(eval, globalObject->globalThis(), globalObject->globalScope())));
}

JSC_DEFINE_HOST_FUNCTION(globalFuncParseInt, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    VM& vm = getVM(globalObject);
    auto scope = DECLARE_THROW_SCOPE(vm);

    JSValue value = callFrame->argument(0);
    JSValue radixValue = callFrame->argument(1);

    if (value.isNumber()) {
        if (radixValue.isUndefinedOrNull() || (radixValue.isInt32() && radixValue.asInt32() == 10)) {
            if (value.isInt32())
                return JSValue::encode(value);
            if (auto result = parseIntDouble(value.asDouble()))
                return JSValue::encode(jsNumber(result.value()));
        }
    }

    JSString* string = value.toString(globalObject);
    RETURN_IF_EXCEPTION(scope, { });

    int32_t radix = radixValue.toInt32(globalObject);
    RETURN_IF_EXCEPTION(scope, { });

    RELEASE_AND_RETURN(scope, JSValue::encode(jsNumber(parseIntString(globalObject, string, radix))));
}

JSC_DEFINE_HOST_FUNCTION(globalFuncParseFloat, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    JSValue value = callFrame->argument(0);
    if (value.isNumber()) {
        if (value.isInt32())
            return JSValue::encode(value);
        if (value.asDouble() == 0.0) // Makes -0.0 to 0.0 too.
            return JSValue::encode(jsNumber(0.0));
        return JSValue::encode(value);
    }

    auto* jsString = value.toString(globalObject);
    RETURN_IF_EXCEPTION(scope, { });
    auto view = jsString->view(globalObject);
    RETURN_IF_EXCEPTION(scope, { });
    return JSValue::encode(jsNumber(parseFloat(view)));
}

JSC_DEFINE_HOST_FUNCTION(globalFuncDecodeURI, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    static constexpr auto doNotUnescapeWhenDecodingURI = makeLatin1CharacterBitSet(
        "#$&+,/:;=?@"_s
    );

    return JSValue::encode(decode(globalObject, callFrame->argument(0), doNotUnescapeWhenDecodingURI, true));
}

JSC_DEFINE_HOST_FUNCTION(globalFuncDecodeURIComponent, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    static constexpr WTF::BitSet<256> emptyBitmap;
    return JSValue::encode(decode(globalObject, callFrame->argument(0), emptyBitmap, true));
}

JSC_DEFINE_HOST_FUNCTION(globalFuncEncodeURI, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    return JSValue::encode(encode(globalObject, callFrame->argument(0), lengthsEncodedAsURI));
}

JSC_DEFINE_HOST_FUNCTION(globalFuncEncodeURIComponent, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    return JSValue::encode(encode(globalObject, callFrame->argument(0), lengthsEncodedAsURIComponent));
}

// Null without memory.
template<typename CharacterType>
static JSString* tryEscape(VM& vm, JSString* string, std::span<const CharacterType> characters)
{
    const auto& lengths = lengthsEscaped;
    size_t prefixLength = lengthOfUnchangedPrefix(characters, lengths);
    if (prefixLength == characters.size())
        return tryUnchangedArgument(vm, string, characters);

    const CharacterType* end = std::to_address(characters.end());
    const CharacterType* firstEscaped = characters.data() + prefixLength;
    uint64_t length = prefixLength;
    for (const CharacterType* cursor = firstEscaped; cursor != end; ++cursor) {
        char32_t character = *cursor;
        length += character < lengths.size() ? lengths[character] : 6;
    }
    if (length > String::MaxLength) [[unlikely]]
        return nullptr;

    std::span<Latin1Character> escaped;
    RefPtr<StringImpl> impl = StringImpl::tryCreateUninitialized(static_cast<size_t>(length), escaped);
    if (!impl) [[unlikely]]
        return nullptr;

    StringImpl::copyCharacters(escaped.first(prefixLength), characters.first(prefixLength));
    Latin1Character* to = escaped.data() + prefixLength;
    for (const CharacterType* cursor = firstEscaped; cursor != end; ++cursor) {
        char32_t character = *cursor;
        if (character < lengths.size() && lengths[character] == 1) {
            *to++ = static_cast<Latin1Character>(character);
            continue;
        }
        *to++ = '%';
        if (character >= 0x100) {
            *to++ = 'u';
            *to++ = upperNibbleToASCIIHexDigit(static_cast<uint8_t>(character >> 8));
            *to++ = lowerNibbleToASCIIHexDigit(static_cast<uint8_t>(character >> 8));
        }
        *to++ = upperNibbleToASCIIHexDigit(static_cast<uint8_t>(character));
        *to++ = lowerNibbleToASCIIHexDigit(static_cast<uint8_t>(character));
    }
    RELEASE_ASSERT(to == std::to_address(escaped.end()));
    return jsNontrivialString(vm, String { impl.releaseNonNull() });
}

JSC_DEFINE_HOST_FUNCTION(globalFuncEscape, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    return JSValue::encode(withStringArgument(globalObject, callFrame->argument(0), [&](JSString* string, auto characters) -> JSValue {
        VM& vm = globalObject->vm();
        auto scope = DECLARE_THROW_SCOPE(vm);
        if (JSString* escaped = tryEscape(vm, string, characters)) [[likely]]
            return escaped;
        return throwOutOfMemoryError(globalObject, scope);
    }));
}

JSC_DEFINE_HOST_FUNCTION(globalFuncUnescape, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    return JSValue::encode(toStringView(globalObject, callFrame->argument(0), [&] (StringView view) -> JSString* {
        // We use int for k and length intentionally since we would like to evaluate
        // the condition `k <= length -6` even if length is less than 6.
        int k = 0;
        int length = view.length();

        VM& vm = globalObject->vm();
        auto scope = DECLARE_THROW_SCOPE(vm);

        StringBuilder builder(OverflowPolicy::RecordOverflow);
        builder.reserveCapacity(length);

        if (view.is8Bit()) {
            auto characters = view.span8();
            Latin1Character converted;
            while (k < length) {
                auto c = characters.subspan(k);
                if (c[0] == '%' && k <= length - 6 && c[1] == 'u') {
                    if (isASCIIHexDigit(c[2]) && isASCIIHexDigit(c[3]) && isASCIIHexDigit(c[4]) && isASCIIHexDigit(c[5])) {
                        builder.append(convertUnicode(c[2], c[3], c[4], c[5]));
                        k += 6;
                        continue;
                    }
                } else if (c[0] == '%' && k <= length - 3 && isASCIIHexDigit(c[1]) && isASCIIHexDigit(c[2])) {
                    converted = Latin1Character(convertHex(c[1], c[2]));
                    c = span(converted);
                    k += 2;
                }
                builder.append(c.front());
                ++k;
            }
        } else {
            auto characters = view.span16();

            while (k < length) {
                auto c = characters.subspan(k);
                char16_t converted;
                if (c[0] == '%' && k <= length - 6 && c[1] == 'u') {
                    if (isASCIIHexDigit(c[2]) && isASCIIHexDigit(c[3]) && isASCIIHexDigit(c[4]) && isASCIIHexDigit(c[5])) {
                        converted = convertUnicode(c[2], c[3], c[4], c[5]);
                        c = span(converted);
                        k += 5;
                    }
                } else if (c[0] == '%' && k <= length - 3 && isASCIIHexDigit(c[1]) && isASCIIHexDigit(c[2])) {
                    converted = char16_t(convertHex(c[1], c[2]));
                    c = span(converted);
                    k += 2;
                }
                ++k;
                builder.append(c.front());
            }
        }

        if (builder.hasOverflowed()) [[unlikely]] {
            throwOutOfMemoryError(globalObject, scope);
            return { };
        }
        return jsString(vm, WTF::move(builder).toString());
    }));
}

JSC_DEFINE_HOST_FUNCTION(globalFuncThrowTypeError, (JSGlobalObject* globalObject, CallFrame*))
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    return throwVMTypeError(globalObject, scope);
}

JSC_DEFINE_HOST_FUNCTION(globalFuncThrowTypeErrorArgumentsCalleeAndCaller, (JSGlobalObject* globalObject, CallFrame*))
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    return throwVMTypeError(globalObject, scope, RestrictedPropertyAccessError);
}

JSC_DEFINE_HOST_FUNCTION(globalFuncMakeTypeError, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    Structure* errorStructure = globalObject->errorStructure(ErrorType::TypeError);
    return JSValue::encode(ErrorInstance::create(globalObject, errorStructure, callFrame->argument(0), jsUndefined(), nullptr, TypeNothing, ErrorType::TypeError, false));
}

JSC_DEFINE_HOST_FUNCTION(globalFuncProtoGetter, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    JSValue thisValue = callFrame->thisValue().toThis(globalObject, ECMAMode::strict());
    return JSValue::encode(thisValue.getPrototype(globalObject));
}

JSC_DEFINE_HOST_FUNCTION(globalFuncProtoSetter, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    JSValue thisValue = callFrame->thisValue().toThis(globalObject, ECMAMode::strict());
    if (thisValue.isUndefinedOrNull())
        return throwVMTypeError(globalObject, scope, ObjectProtoCalledOnNullOrUndefinedError);

    JSValue value = callFrame->argument(0);

    JSObject* thisObject = dynamicDowncast<JSObject>(thisValue);

    // Setting __proto__ of a primitive should have no effect.
    if (!thisObject)
        return JSValue::encode(jsUndefined());

    // Setting __proto__ to a non-object, non-null value is silently ignored to match Mozilla.
    if (!value.isObject() && !value.isNull())
        return JSValue::encode(jsUndefined());

    scope.release();
    bool shouldThrowIfCantSet = true;
    thisObject->setPrototype(vm, globalObject, value, shouldThrowIfCantSet);
    return JSValue::encode(jsUndefined());
}

JSC_DEFINE_HOST_FUNCTION(globalFuncSetPrototypeDirect, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    VM& vm = globalObject->vm();

    JSValue value = callFrame->uncheckedArgument(0);
    if (value.isObject() || value.isNull()) {
        JSObject* object = asObject(callFrame->thisValue());
        object->setPrototypeDirect(vm, value);
    }

    return JSValue::encode(jsUndefined());
}

JSC_DEFINE_HOST_FUNCTION(globalFuncSetPrototypeDirectOrThrow, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    JSValue value = callFrame->uncheckedArgument(0);
    if (!value.isObject() && !value.isNull())
        return throwVMError(globalObject, scope, createInvalidPrototypeError(globalObject, value));

    JSObject* object = asObject(callFrame->thisValue());
    object->setPrototypeDirect(vm, value);

    return JSValue::encode(jsUndefined());
}

JSC_DEFINE_HOST_FUNCTION(globalFuncBuiltinLog, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    dataLog(callFrame->argument(0).toWTFString(globalObject), "\n");
    return JSValue::encode(jsUndefined());
}

JSC_DEFINE_HOST_FUNCTION(globalFuncBuiltinDescribe, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    return JSValue::encode(jsString(globalObject->vm(), toString(callFrame->argument(0))));
}

JSC_DEFINE_HOST_FUNCTION(globalFuncImportModule, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    VM& vm = globalObject->vm();

    auto scope = DECLARE_THROW_SCOPE(vm);

    auto rejectWithCaughtException = [&]() -> EncodedJSValue {
        auto* promise = JSPromise::create(vm, globalObject->promiseStructure());
        return JSValue::encode(promise->rejectWithCaughtException(vm, scope));
    };

    auto sourceOrigin = callFrame->callerSourceOrigin(vm);
    RELEASE_ASSERT(callFrame->argumentCount() >= 1);

    auto* specifier = callFrame->uncheckedArgument(0).toString(globalObject);
    if (scope.exception()) [[unlikely]]
        return rejectWithCaughtException();

    // We always specify parameters as undefined. Once dynamic import() starts accepting fetching parameters,
    // we should retrieve this from the arguments.
    JSValue parameters = callFrame->argument(1);
    auto phase = ModulePhase::Evaluation;
    if (JSValue phaseValue = callFrame->argument(2); phaseValue.isInt32())
        phase = static_cast<ModulePhase>(phaseValue.asInt32());
    auto* loader = uncheckedDowncast<JSModuleLoader>(callFrame->argument(3));
    auto* importPromise = loader->importModule(globalObject, specifier, parameters, sourceOrigin, phase);
    if (scope.exception()) [[unlikely]]
        return rejectWithCaughtException();

#if USE(BUN_JSC_ADDITIONS)
    scope.release();
    auto* promise = JSPromise::create(vm, globalObject->promiseStructure());

    if (importPromise->status() == JSPromise::Status::Fulfilled) {
        auto result = importPromise->result();
        promise->fulfill(vm, result);
    } else {
        promise->resolve(globalObject, vm, importPromise);
    }

    return JSValue::encode(promise);
#else
    return JSValue::encode(importPromise);
#endif
}

NODELETE static bool canPerformFastPropertyEnumerationForCopyDataProperties(VM& vm, JSObject* source)
{
    Structure* structure = source->structure();
    if (auto* function = dynamicDowncast<JSFunction>(source)) {
        if (!function->canPerformFastEnumerablePropertyEnumeration(vm))
            return false;
    } else if (!structure->canPerformFastPropertyEnumerationCommon())
        return false;
    // FIXME: Indexed properties can be handled.
    // https://bugs.webkit.org/show_bug.cgi?id=185358
    if (hasIndexedProperties(structure->indexingType()))
        return false;
    return true;
};

static CodeBlock* getCallerCodeBlock(CallFrame* callFrame)
{
    CallFrame* callerFrame = callFrame->callerFrame();
    CodeOrigin codeOrigin = callerFrame->codeOrigin();
    if (codeOrigin && codeOrigin.inlineCallFrame())
        return baselineCodeBlockForInlineCallFrame(codeOrigin.inlineCallFrame());
    if (callerFrame->isNativeCalleeFrame())
        return nullptr;
    return callerFrame->codeBlock();
}

#if ENABLE(AOT)
// Returns false without copying anything if listing the compiled object's own properties may run code, or if one of them is named __proto__.
static bool tryCopyDataPropertiesOfCompiledObject(VM& vm, JSObject* target, JSObject* source, const Invocable<bool(PropertyName)> auto& isExcluded)
{
    Vector<UniquedStringImpl*, 8> properties;
    MarkedArgumentBuffer values;
    EnsureStillAliveScope sourceScope(source);
    auto result = AOT::PropertyWalk::forEachOwnPropertyAsCreatedInline(vm, source, [&](const AOT::PropertyWalk::OwnProperty& property) {
        PropertyName propertyName(property.name);
        if (propertyName == vm.propertyNames->underscoreProto)
            return IterationStatus::Done;
        if (!(property.attributes & PropertyAttribute::DontEnum) && !propertyName.isPrivateName() && !isExcluded(propertyName)) {
            properties.append(property.name);
            values.appendWithCrashOnOverflow(property.value);
        }
        return IterationStatus::Continue;
    });
    if (result != AOT::PropertyWalk::Result::Completed)
        return false;
    if (target->inherits<JSFinalObject>() && target->canPerformFastPutInlineExcludingProto() && target->isStructureExtensible()) [[likely]]
        target->putOwnDataPropertyBatching(vm, properties.mutableSpan().data(), values.data(), properties.size());
    else {
        for (size_t i = 0; i < properties.size(); ++i)
            target->putDirect(vm, properties[i], values.at(i));
    }
    return true;
}
#endif

// https://tc39.es/ecma262/#sec-copydataproperties
JSC_DEFINE_HOST_FUNCTION(globalFuncCopyDataProperties, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    // llint_aot_op_new_object may have made a compiled object of the literal's first members.
    JSObject* target = asObject(callFrame->thisValue());
    ASSERT(target->inherits<JSFinalObject>() || target->structure()->isCompiledStructure());
    ASSERT(target->isStructureExtensible());

    JSValue sourceValue = callFrame->uncheckedArgument(0);
    if (sourceValue.isUndefinedOrNull())
        return JSValue::encode(target);

    JSObject* source = sourceValue.toObject(globalObject);
    scope.assertNoException();

    UnlinkedCodeBlock* unlinkedCodeBlock = nullptr;
    const IdentifierSet* excludedSet = nullptr;
    std::optional<IdentifierSet> newlyCreatedSet;
    if (callFrame->argumentCount() > 1) {
        int32_t setIndex = callFrame->uncheckedArgument(1).asUInt32AsAnyInt();
        CodeBlock* codeBlock = getCallerCodeBlock(callFrame);
        ASSERT(codeBlock);
        unlinkedCodeBlock = codeBlock->unlinkedCodeBlock();
        excludedSet = &unlinkedCodeBlock->constantIdentifierSets()[setIndex];
        if (callFrame->argumentCount() > 2) {
            newlyCreatedSet.emplace(*excludedSet);
            for (unsigned index = 2; index < callFrame->argumentCount(); ++index) {
                // This isn't observable since ObjectPatternNode::bindValue() also performs ToPropertyKey.
                auto propertyName = callFrame->uncheckedArgument(index).toPropertyKey(globalObject);
                RETURN_IF_EXCEPTION(scope, { });
                newlyCreatedSet->add(propertyName.impl());
            }
            excludedSet = &newlyCreatedSet.value();
        }
    }

    auto isPropertyNameExcluded = [&] (PropertyName propertyName) -> bool {
        ASSERT(!propertyName.isPrivateName());
        if (!excludedSet)
            return false;
        return excludedSet->contains(propertyName.uid());
    };

    if (!source->staticPropertiesReified()) {
        source->reifyAllStaticProperties(globalObject);
        RETURN_IF_EXCEPTION(scope, { });
    }

    auto sourceStructure = source->structure();
    if (canPerformFastPropertyEnumerationForCopyDataProperties(vm, source)) [[likely]] {
        auto* finalTarget = dynamicDowncast<JSFinalObject>(target);
        if (finalTarget && (!excludedSet || excludedSet->isEmpty()) && sourceStructure->typeInfo().type() == FinalObjectType && objectCloneFast(vm, finalTarget, source))
            return JSValue::encode(target);

        EnsureStillAliveScope sourceStructureScope(sourceStructure);
        Vector<UniquedStringImpl*, 8> properties; // sourceStructure ensures the lifetimes of these strings.
        MarkedArgumentBuffer values;

        // FIXME: It doesn't seem like we should have to do this in two phases, but
        // we're running into crashes where it appears that source is transitioning
        // under us, and even ends up in a state where it has a null butterfly. My
        // leading hypothesis here is that we fire some value replacement watchpoint
        // that ends up transitioning the structure underneath us.
        // https://bugs.webkit.org/show_bug.cgi?id=187837

        sourceStructure->forEachProperty(vm, [&](const PropertyTableEntry& entry) ALWAYS_INLINE_LAMBDA {
            PropertyName propertyName(entry.key());
            if (propertyName.isPrivateName())
                return true;

            if (entry.attributes() & PropertyAttribute::DontEnum)
                return true;

            if (isPropertyNameExcluded(propertyName))
                return true;

            properties.append(entry.key());
            values.appendWithCrashOnOverflow(source->getDirect(entry.offset()));
            return true;
        });
        RETURN_IF_EXCEPTION(scope, { });

        // excludedSet is no longer used.
        ensureStillAliveHere(unlinkedCodeBlock);

        if (finalTarget && target->canPerformFastPutInlineExcludingProto() && target->isStructureExtensible()) [[likely]]
            target->putOwnDataPropertyBatching(vm, properties.mutableSpan().data(), values.data(), properties.size());
        else {
            for (size_t i = 0; i < properties.size(); ++i)
                target->putDirect(vm, properties[i], values.at(i));
        }

        return JSValue::encode(target);
    }

#if ENABLE(AOT)
    if (sourceStructure->isCompiledStructure() && tryCopyDataPropertiesOfCompiledObject(vm, target, source, isPropertyNameExcluded)) {
        ensureStillAliveHere(unlinkedCodeBlock);
        return JSValue::encode(target);
    }
#endif

    PropertyNameArrayBuilder propertyNames(vm, PropertyNameMode::StringsAndSymbols, PrivateSymbolMode::Exclude);
    source->methodTable()->getOwnPropertyNames(source, globalObject, propertyNames, DontEnumPropertiesMode::Include);
    RETURN_IF_EXCEPTION(scope, { });

    for (const auto& propertyName : propertyNames) {
        if (isPropertyNameExcluded(propertyName))
            continue;

        PropertySlot slot(source, PropertySlot::InternalMethodType::GetOwnProperty);
        bool hasProperty = source->methodTable()->getOwnPropertySlot(source, globalObject, propertyName, slot);
        RETURN_IF_EXCEPTION(scope, { });
        if (!hasProperty)
            continue;
        if (slot.attributes() & PropertyAttribute::DontEnum)
            continue;

        JSValue value;
        if (!slot.isTaintedByOpaqueObject()) [[likely]]
            value = slot.getValue(globalObject, propertyName);
        else
            value = source->get(globalObject, propertyName);
        RETURN_IF_EXCEPTION(scope, { });

        target->putDirectMayBeIndex(globalObject, propertyName, value);
        RETURN_IF_EXCEPTION(scope, { });
    }
    ensureStillAliveHere(unlinkedCodeBlock);
    return JSValue::encode(target);
}

JSC_DEFINE_HOST_FUNCTION(globalFuncCloneObject, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    JSValue sourceValue = callFrame->thisValue();
    if (sourceValue.isUndefinedOrNull())
        RELEASE_AND_RETURN(scope, JSValue::encode(constructEmptyObject(globalObject)));

    JSObject* source = sourceValue.toObject(globalObject);
    RETURN_IF_EXCEPTION(scope, { });

    if (!source->staticPropertiesReified()) {
        source->reifyAllStaticProperties(globalObject);
        RETURN_IF_EXCEPTION(scope, { });
    }

    Structure* sourceStructure = source->structure();
    if (sourceStructure->canPerformFastPropertyEnumerationCommon()) [[likely]] {
        if (auto* cloned = tryCreateObjectViaCloning(vm, globalObject, source))
            return JSValue::encode(cloned);
    }

#if ENABLE(AOT)
    if (vm.hasCompiledCode() && sourceStructure->isCompiledStructure()) {
        if (JSObject* copy = AOT::RuntimeHooks::tryCopyObject(globalObject, source))
            return JSValue::encode(copy);
    }
#endif

    JSObject* target = constructEmptyObject(globalObject);
    RETURN_IF_EXCEPTION(scope, { });

    if (canPerformFastPropertyEnumerationForCopyDataProperties(vm, source)) [[likely]] {
        EnsureStillAliveScope sourceStructureScope(sourceStructure);
        Vector<UniquedStringImpl*, 8> properties; // sourceStructure ensures the lifetimes of these strings.
        MarkedArgumentBuffer values;

        // FIXME: It doesn't seem like we should have to do this in two phases, but
        // we're running into crashes where it appears that source is transitioning
        // under us, and even ends up in a state where it has a null butterfly. My
        // leading hypothesis here is that we fire some value replacement watchpoint
        // that ends up transitioning the structure underneath us.
        // https://bugs.webkit.org/show_bug.cgi?id=187837

        source->structure()->forEachProperty(vm, [&](const PropertyTableEntry& entry) ALWAYS_INLINE_LAMBDA {
            PropertyName propertyName(entry.key());
            if (propertyName.isPrivateName())
                return true;

            if (entry.attributes() & PropertyAttribute::DontEnum)
                return true;

            properties.append(entry.key());
            values.appendWithCrashOnOverflow(source->getDirect(entry.offset()));
            return true;
        });
        RETURN_IF_EXCEPTION(scope, { });

        target->putOwnDataPropertyBatching(vm, properties.mutableSpan().data(), values.data(), properties.size());

        return JSValue::encode(target);
    }

#if ENABLE(AOT)
    if (sourceStructure->isCompiledStructure() && tryCopyDataPropertiesOfCompiledObject(vm, target, source, [](PropertyName) { return false; }))
        return JSValue::encode(target);
#endif

    PropertyNameArrayBuilder propertyNames(vm, PropertyNameMode::StringsAndSymbols, PrivateSymbolMode::Exclude);
    source->methodTable()->getOwnPropertyNames(source, globalObject, propertyNames, DontEnumPropertiesMode::Include);
    RETURN_IF_EXCEPTION(scope, { });

    for (const auto& propertyName : propertyNames) {
        PropertySlot slot(source, PropertySlot::InternalMethodType::GetOwnProperty);
        bool hasProperty = source->methodTable()->getOwnPropertySlot(source, globalObject, propertyName, slot);
        RETURN_IF_EXCEPTION(scope, { });
        if (!hasProperty)
            continue;
        if (slot.attributes() & PropertyAttribute::DontEnum)
            continue;

        JSValue value;
        if (!slot.isTaintedByOpaqueObject()) [[likely]]
            value = slot.getValue(globalObject, propertyName);
        else
            value = source->get(globalObject, propertyName);
        RETURN_IF_EXCEPTION(scope, { });

        target->putDirectMayBeIndex(globalObject, propertyName, value);
        RETURN_IF_EXCEPTION(scope, { });
    }
    return JSValue::encode(target);
}

JSC_DEFINE_HOST_FUNCTION(globalFuncHandleNegativeProxyHasTrapResult, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    JSObject* target = asObject(callFrame->uncheckedArgument(0));

    Identifier propertyName = callFrame->uncheckedArgument(1).toPropertyKey(globalObject);
    RETURN_IF_EXCEPTION(scope, { });

    scope.release();
    ProxyObject::validateNegativeHasTrapResult(globalObject, target, propertyName);

    return JSValue::encode(jsUndefined());
}

JSC_DEFINE_HOST_FUNCTION(globalFuncHandleProxyGetTrapResult, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    JSValue trapResult = callFrame->uncheckedArgument(0);
    JSObject* target = asObject(callFrame->uncheckedArgument(1));

    Identifier propertyName = callFrame->uncheckedArgument(2).toPropertyKey(globalObject);
    RETURN_IF_EXCEPTION(scope, { });

    scope.release();
    ProxyObject::validateGetTrapResult(globalObject, trapResult, target, propertyName);

    return JSValue::encode(jsUndefined());
}

JSC_DEFINE_HOST_FUNCTION(globalFuncHandlePositiveProxySetTrapResult, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    JSObject* target = asObject(callFrame->uncheckedArgument(0));

    Identifier propertyName = callFrame->uncheckedArgument(1).toPropertyKey(globalObject);
    RETURN_IF_EXCEPTION(scope, { });

    JSValue putValue = callFrame->uncheckedArgument(2);

    scope.release();
    ProxyObject::validatePositiveSetTrapResult(globalObject, target, propertyName, putValue);

    return JSValue::encode(jsUndefined());
}

JSC_DEFINE_HOST_FUNCTION(globalFuncIsFinite, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    JSValue argument = callFrame->argument(0);
    return JSValue::encode(jsBoolean(std::isfinite(argument.toNumber(globalObject))));
}

JSC_DEFINE_HOST_FUNCTION(globalFuncIsNaN, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    JSValue argument = callFrame->argument(0);
    return JSValue::encode(jsBoolean(std::isnan(argument.toNumber(globalObject))));
}

JSC_DEFINE_HOST_FUNCTION(globalFuncToIntegerOrInfinity, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    JSValue argument = callFrame->argument(0);
    if (argument.isInt32())
        return JSValue::encode(argument);
    return JSValue::encode(jsNumber(argument.toIntegerOrInfinity(globalObject)));
}

JSC_DEFINE_HOST_FUNCTION(globalFuncToLength, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    JSValue argument = callFrame->argument(0);
    if (argument.isInt32())
        return JSValue::encode(jsNumber(std::max<int32_t>(argument.asInt32(), 0)));
    return JSValue::encode(jsNumber(argument.toLength(globalObject)));
}

JSC_DEFINE_HOST_FUNCTION(globalFuncSpeciesGetter, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    return JSValue::encode(callFrame->thisValue().toThis(globalObject, ECMAMode::strict()));
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
