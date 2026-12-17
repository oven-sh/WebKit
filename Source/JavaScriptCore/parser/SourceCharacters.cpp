/*
 * Copyright (C) 2026 Anthropic PBC.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "SourceCharacters.h"

#include <wtf/text/StringBuilder.h>

namespace JSC {

constinit const WTF::BitSet<256> whiteSpaceTable = makeLatin1CharacterBitSet(
    [](Latin1Character ch) {
        return ch == ' ' || ch == '\t' || ch == 0xB || ch == 0xC || ch == 0xA0;
    });

#if USE(BUN_JSC_ADDITIONS)
String decodeSourceCharacters(StringView text)
{
    StringBuilder decoded;
    unsigned copiedUpTo = 0;
    for (size_t start = text.find('\\'); start != notFound; start = text.find('\\', start + 2)) {
        if (!text.substring(start).startsWith("\\u{0"_s))
            continue;
        unsigned firstDigit = start + 3;
        unsigned close = firstDigit;
        while (close < text.length() && isASCIIHexDigit(text[close]))
            ++close;
        if (close == text.length() || text[close] != '}')
            continue;

        size_t length = close + 1 - start;
        if (length > lengthOfEncodedEscapedCharacter) {
            if (!text.substring(firstDigit).startsWith("000"_s))
                continue;
            decoded.append(text.substring(copiedUpTo, firstDigit - copiedUpTo));
            copiedUpTo = firstDigit + 3;
            continue;
        }
        if (length != lengthOfEncodedCharacter && length != lengthOfEncodedEscapedCharacter)
            continue;

        // The first digit is a zero, so this takes 32 bits at most.
        char32_t character = 0;
        for (unsigned i = firstDigit; i < close; ++i)
            character = (character << 4) | toASCIIHexValue(text[i]);
        if (isASCII(character) || character > UCHAR_MAX_VALUE)
            continue;
        decoded.append(text.substring(copiedUpTo, start + (length == lengthOfEncodedEscapedCharacter) - copiedUpTo), character);
        copiedUpTo = close + 1;
    }
    if (!copiedUpTo)
        return { };
    decoded.append(text.substring(copiedUpTo));
    return decoded.toString();
}
#endif

} // namespace JSC
