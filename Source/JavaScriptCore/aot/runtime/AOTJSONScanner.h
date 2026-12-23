/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTInstance.h"
#include "AOTJSONSource.h"
#include "AOTSchemaEnums.h"
#include "JSCJSValue.h"
#include "JSONCacheInlines.h"
#include "VM.h"
#include <optional>
#include <wtf/ASCIICType.h>
#include <wtf/SIMDHelpers.h>
#include <wtf/UnalignedAccess.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC { namespace AOT {

struct ParsedJSONNumber {
    double number { 0 };
    const uint8_t* end { nullptr };
};

struct ParsedJSONString {
    JSString* string;
    const uint8_t* end { nullptr };
};

struct ParsedJSONValue {
    JSValue value { jsUndefined() };
    const uint8_t* end { nullptr };
};

ParsedJSONString makeDecodedJSONString(Instance&, VM&, const uint8_t* afterQuote);
ParsedJSONString makeUncachedJSONString(Instance&, VM&, const uint8_t* afterQuote);
static constexpr unsigned maxLengthOfJSONStringOfEitherWidth = 16;

ALWAYS_INLINE const uint8_t* skipJSONWhitespaceCharacters(const uint8_t* cursor)
{
    while (*cursor == ' ' || *cursor == '\n' || *cursor == '\r' || *cursor == '\t')
        ++cursor;
    return cursor;
}

// In UTF-8 only ASCII is plain.
template<JSONSourceEncoding encoding>
ALWAYS_INLINE uint64_t lanesOfSpecialJSONCharacters(simde_uint8x16_t input)
{
    constexpr auto quotes = SIMD::splat<uint8_t>('"');
    constexpr auto escapes = SIMD::splat<uint8_t>('\\');
    constexpr auto spaces = SIMD::splat<uint8_t>(' ');
    auto others = encoding == JSONSourceEncoding::UTF8 ? simde_vcltq_s8(simde_vreinterpretq_s8_u8(input), simde_vreinterpretq_s8_u8(spaces)) : SIMD::lessThan(input, spaces);
    return SIMD::laneMask(SIMD::bitOr(SIMD::equal(input, quotes), SIMD::equal(input, escapes), others));
}

template<JSONSourceEncoding encoding = JSONSourceEncoding::Latin1>
ALWAYS_INLINE const uint8_t* findEndOfPlainJSONCharacters(const uint8_t* cursor, const uint8_t* sourceEnd)
{
    do {
#pragma clang loop unroll(full)
        for (size_t offset = 0; offset < jsonSourcePadding; offset += SIMD::stride<uint8_t>) {
            if (uint64_t lanes = lanesOfSpecialJSONCharacters<encoding>(SIMD::load(cursor + offset)))
                return cursor + offset + std::countr_zero(lanes) / SIMD::bitsPerLaneInMask<uint8_t>;
        }
        cursor += jsonSourcePadding;
    } while (cursor < sourceEnd);
    return cursor;
}

ALWAYS_INLINE bool isShortTextLatin1AfterDecoding(const uint8_t* text, unsigned length)
{
    constexpr size_t stride = SIMD::stride<uint8_t>;
    static_assert(2 * stride <= jsonSourcePadding);
    ASSERT(length <= 2 * stride);
    constexpr simde_uint8x16_t lowIndices { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
    constexpr simde_uint8x16_t highIndices { 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31 };
    auto lengths = SIMD::splat<uint8_t>(length);
    auto largestUnchanged = SIMD::splat<uint8_t>(saturatedJSONCharacter - 1);
    auto low = SIMD::bitAnd(SIMD::lessThan(largestUnchanged, SIMD::load(text)), SIMD::lessThan(lowIndices, lengths));
    auto high = SIMD::bitAnd(SIMD::lessThan(largestUnchanged, SIMD::load(text + stride)), SIMD::lessThan(highIndices, lengths));
    return !SIMD::isNonZero(SIMD::bitOr(low, high));
}

ALWAYS_INLINE std::optional<ParsedJSONString> findCachedJSONString(const JSONWords& words, VM& vm, const uint8_t* quote)
{
    static_assert(JSONCache::maxNameTextLength <= 2 * SIMD::stride<uint8_t> && JSONCache::maxNameTextLength <= jsonSourcePadding);
    auto* entry = vm.jsonCache().findString(std::span<const Latin1Character> { byteCast<Latin1Character>(quote), jsonSourcePadding });
    if (!entry)
        return std::nullopt;
    if (words.sourceEncoding != JSONSourceEncoding::Latin1) {
        constexpr unsigned quotes = 2;
        if (entry->textLength() > maxLengthOfJSONStringOfEitherWidth + quotes || (!entry->textIsASCII() && !isShortTextLatin1AfterDecoding(quote, entry->textLength())))
            return std::nullopt;
    }
    return ParsedJSONString { entry->string(), quote + entry->textLength() };
}

} } // namespace JSC::AOT

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

#endif // ENABLE(AOT)
