/*
 * Copyright (C) 2016-2018 Apple Inc. All rights reserved.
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
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS ``AS IS''
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR ITS CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#pragma once

#include <unicode/uidna.h>
#include <wtf/Forward.h>
#include <wtf/URL.h>

namespace WTF {

template<typename CharacterType> class CodePointIterator;

class URLParser {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(URLParser);
public:
    constexpr static int allowedNameToASCIIErrors =
        UIDNA_ERROR_EMPTY_LABEL
        | UIDNA_ERROR_LABEL_TOO_LONG
        | UIDNA_ERROR_DOMAIN_NAME_TOO_LONG
        | UIDNA_ERROR_LEADING_HYPHEN
        | UIDNA_ERROR_TRAILING_HYPHEN
        | UIDNA_ERROR_HYPHEN_3_4;

    // Needs to be big enough to hold an IDN-encoded name.
    // For host names bigger than this, we won't do IDN encoding, which is almost certainly OK.
    constexpr static size_t hostnameBufferLength = 2048;

#define URLTextEncodingSentinelAllowingC0AtEnd reinterpret_cast<const URLTextEncoding*>(-1)

    WTF_EXPORT_PRIVATE static bool allValuesEqual(const URL&, const URL&);
    NODELETE WTF_EXPORT_PRIVATE static bool internalValuesConsistent(const URL&);
    
    using URLEncodedForm = Vector<KeyValuePair<String, String>>;
    WTF_EXPORT_PRIVATE static URLEncodedForm parseURLEncodedForm(StringView);
    WTF_EXPORT_PRIVATE static std::optional<KeyValuePair<String, String>> parseQueryNameAndValue(StringView);
    WTF_EXPORT_PRIVATE static String serialize(const URLEncodedForm&);

    // The most characters of a URL that the parser writes: String::MaxLength, unless a test lowers it. The parser reads
    // it only when its output buffer is full. A URL that the parser does not have to change is its input, of any length.
    WTF_EXPORT_PRIVATE static void setMaximumOutputLengthForTesting(size_t);

    NODELETE WTF_EXPORT_PRIVATE static bool isSpecialScheme(StringView);
    WTF_EXPORT_PRIVATE static std::optional<String> maybeCanonicalizeScheme(StringView scheme);

    static const UIDNA& internationalDomainNameTranscoder();
    NODELETE static bool isInUserInfoEncodeSet(char16_t);
    NODELETE static bool isSpecialCharacterForFragmentDirective(char16_t);

    NODELETE static std::optional<uint16_t> defaultPortForProtocol(StringView);
    WTF_EXPORT_PRIVATE static std::optional<String> formURLDecode(StringView input);

private:
    // Parses into `result`, which must be a default-constructed URL. A URL that does not fit in a String is not valid,
    // and URL::isTooLong() is true for it.
    URLParser(URL& result, String&&, const URL& base = { }, const URLTextEncoding* = nullptr);

    friend class URL;

    // How the output buffer of the parser and the buffer of serialize() grow. A Vector crashes when it is asked for
    // more than it can hold, which is the length of the longest String, and the step of VectorBufferMalloc asks for
    // that from a capacity that is still under it (from 1,431,655,766 characters with the step of FastMalloc). This
    // step stops at the longest String.
    struct OutputBufferMalloc : VectorBufferMalloc {
        static constexpr ALWAYS_INLINE size_t nextCapacity(size_t capacity)
        {
            return std::min<size_t>(VectorBufferMalloc::nextCapacity(capacity), String::MaxLength);
        }
    };

    // The URL as the parser writes it after its first syntax violation. It holds at most as many characters as a
    // String. A write that does not fit is dropped, and the buffer has overflowed from then on: the parser reports the
    // URL as too long at its end. The buffer is too long at any moment that its text is: the parser writes a path
    // before ".." takes a part of it away. A buffer that has overflowed does not have all that the parser wrote, and
    // a position that the parser worked out from what it wrote can be past the end. So subspan() is empty then, and
    // the parser decides nothing from it, popPath() does not read it, and shrink() takes any size. The functions have
    // the names that Vector has for them.
    class OutputBuffer {
    public:
        size_t size() const { return m_characters.size(); }
        bool isEmpty() const { return m_characters.isEmpty(); }
        bool hasOverflowed() const { return m_hasOverflowed; }

        void reserveCapacity(size_t);
        void append(Latin1Character);
        void append(Latin1Character, Latin1Character, Latin1Character);
        void append(std::span<const Latin1Character>);
        void append(std::span<const char16_t>);
        // For the caller to write to. Empty if that many characters do not fit.
        std::span<Latin1Character> appendUninitialized(size_t);

        Latin1Character operator[](size_t position) const { return m_characters[position]; }
        Latin1Character last() const { return m_characters.last(); }
        std::span<const Latin1Character> span() const LIFETIME_BOUND { return m_characters.span(); }
        // Empty after an overflow.
        std::span<const Latin1Character> subspan(size_t start, size_t length) const LIFETIME_BOUND;
        // To a size that is not more than the buffer has.
        void shrink(size_t newSize) { m_characters.shrink(std::min(newSize, size())); }
        void removeAt(size_t position, size_t length) { m_characters.removeAt(position, length); }
        String takeString() { return String::adopt(WTF::move(m_characters)); }

    private:
        bool hasRoomFor(size_t length) const { return m_characters.size() + length <= m_characters.capacity(); }
        bool reserveWhenFull(size_t);
        void reserveCapacitySlow(size_t);
        void appendWhenFull(Latin1Character);
        void appendWhenFull(Latin1Character, Latin1Character, Latin1Character);
        void appendWhenFull(std::span<const Latin1Character>);

        Vector<Latin1Character, 256, CrashOnOverflow, 16, OutputBufferMalloc> m_characters;
        // Four bytes, and the four flags of the parser come after them (NO_UNIQUE_ADDRESS), so that the constructor of
        // the parser writes all of them with one store, as it wrote the four flags.
        uint32_t m_hasOverflowed { false };
    };

    URL& m_url;
    NO_UNIQUE_ADDRESS OutputBuffer m_asciiBuffer;
    bool m_urlIsSpecial { false };
    bool m_urlIsFile { false };
    bool m_hostHasPercentOrNonASCII { false };
    bool m_didSeeSyntaxViolation { false };
    String m_inputString;
    const void* m_inputBegin { nullptr };

    static constexpr size_t defaultInlineBufferSize = 2048;
    using Latin1Buffer = Vector<Latin1Character, defaultInlineBufferSize>;

    template<typename CharacterType> void parse(std::span<const CharacterType>, const URL&, const URLTextEncoding*);
    template<typename CharacterType> void parseAuthority(CodePointIterator<CharacterType>);
    enum class HostParsingResult : uint8_t { InvalidHost, IPv6WithPort, IPv6WithoutPort, IPv4WithPort, IPv4WithoutPort, DNSNameWithPort, DNSNameWithoutPort, NonSpecialHostWithoutPort, NonSpecialHostWithPort };
    template<typename CharacterType> HostParsingResult parseHostAndPort(CodePointIterator<CharacterType>);
    template<typename CharacterType> bool parsePort(CodePointIterator<CharacterType>&);

    void failure();
    void tooLong();
    enum class ReportSyntaxViolation : bool { No, Yes };
    template<typename CharacterType, ReportSyntaxViolation reportSyntaxViolation = ReportSyntaxViolation::Yes>
    void advance(CodePointIterator<CharacterType>& iterator) { advance<CharacterType, reportSyntaxViolation>(iterator, iterator); }
    template<typename CharacterType, ReportSyntaxViolation = ReportSyntaxViolation::Yes>
    void advance(CodePointIterator<CharacterType>&, const CodePointIterator<CharacterType>& iteratorForSyntaxViolationPosition);
    template<typename CharacterType> NODELETE bool takesTwoAdvancesUntilEnd(CodePointIterator<CharacterType>);
    template<typename CharacterType> void syntaxViolation(const CodePointIterator<CharacterType>&);
    template<typename CharacterType> void beginSyntaxViolation(const CodePointIterator<CharacterType>&);
    template<typename CharacterType> bool isPercentEncodedDot(CodePointIterator<CharacterType>);
    template<typename CharacterType> bool isWindowsDriveLetter(CodePointIterator<CharacterType>);
    template<typename CharacterType> bool isSingleDotPathSegment(CodePointIterator<CharacterType>);
    template<typename CharacterType> bool isDoubleDotPathSegment(CodePointIterator<CharacterType>);
    template<typename CharacterType> bool shouldCopyFileURL(CodePointIterator<CharacterType>);
    template<typename CharacterType> NODELETE bool checkLocalhostCodePoint(CodePointIterator<CharacterType>&, char32_t);
    template<typename CharacterType> NODELETE bool isAtLocalhost(CodePointIterator<CharacterType>);
    NODELETE bool isLocalhost(StringView);
    template<typename CharacterType> void consumeSingleDotPathSegment(CodePointIterator<CharacterType>&);
    template<typename CharacterType> void consumeDoubleDotPathSegment(CodePointIterator<CharacterType>&);
    template<typename CharacterType> void appendWindowsDriveLetter(CodePointIterator<CharacterType>&);
    template<typename CharacterType> size_t currentPosition(const CodePointIterator<CharacterType>&);
    template<typename CharacterType> size_t currentPosition(const CharacterType*);
    template<typename UnsignedIntegerType> void appendNumberToASCIIBuffer(UnsignedIntegerType);
    template<bool(*isInCodeSet)(char32_t), typename CharacterType> void utf8PercentEncode(const CodePointIterator<CharacterType>&);
    template<typename CharacterType> void utf8QueryEncode(const CodePointIterator<CharacterType>&);
    template<typename CharacterType> std::optional<Latin1Buffer> domainToASCII(StringView, const CodePointIterator<CharacterType>& iteratorForSyntaxViolationPosition);
    template<typename SyntaxViolationHandler> static Latin1Buffer percentDecodeImpl(std::span<const Latin1Character>, NOESCAPE const SyntaxViolationHandler&);
    template<typename CharacterType> Latin1Buffer percentDecode(std::span<const Latin1Character>, const CodePointIterator<CharacterType>& iteratorForSyntaxViolationPosition);
    static Latin1Buffer percentDecode(std::span<const Latin1Character>);
    NODELETE bool hasForbiddenHostCodePoint(const Latin1Buffer&);
    void percentEncodeByte(uint8_t);
    void appendToASCIIBuffer(char32_t);
    void appendToASCIIBuffer(std::span<const Latin1Character>);
    void appendToASCIIBuffer(std::span<const char16_t>);
    template<typename CharacterType> void appendToASCIIBufferLowercased(std::span<const CharacterType>);
    template<typename CharacterType> void encodeNonUTF8Query(const Vector<char16_t>& source, const URLTextEncoding&, CodePointIterator<CharacterType>);
    void copyASCIIStringUntil(const String&, size_t length);
    bool copyBaseWindowsDriveLetter(const URL&);
    StringView parsedDataView(size_t start, size_t length) LIFETIME_BOUND;
    char16_t parsedDataView(size_t position);

    NODELETE bool needsNonSpecialDotSlash() const;
    void addNonSpecialDotSlash();

    using IPv4Address = uint32_t;
    void serializeIPv4(IPv4Address);
    enum class IPv4ParsingError;
    template<typename CharacterTypeForSyntaxViolation, typename CharacterType> std::expected<IPv4Address, IPv4ParsingError> parseIPv4Host(const CodePointIterator<CharacterTypeForSyntaxViolation>&, std::span<const CharacterType>);
    using IPv6Address = std::array<uint16_t, 8>;
    template<typename CharacterType> std::optional<IPv6Address> parseIPv6Host(CodePointIterator<CharacterType> hostBeginForSyntaxViolation, std::span<const CharacterType> address);
    template<typename CharacterType> std::optional<uint32_t> LEGACY_NODELETE parseIPv4PieceInsideIPv6(std::span<const CharacterType>&);
    template<typename CharacterType> std::optional<IPv4Address> LEGACY_NODELETE parseIPv4AddressInsideIPv6(std::span<const CharacterType>);
    void serializeIPv6Piece(uint16_t piece);
    void serializeIPv6(IPv6Address);

    enum class URLPart;
    template<typename CharacterType> void copyURLPartsUntil(const URL& base, URLPart, const CodePointIterator<CharacterType>&, const URLTextEncoding*&);
    template<typename CharacterType> NODELETE bool isForbiddenHostCodePoint(CharacterType);
    template<typename CharacterType> bool isForbiddenDomainCodePoint(CharacterType);
    NODELETE static size_t urlLengthUntilPart(const URL&, URLPart);
    void popPath();
    NODELETE bool shouldPopPath(unsigned);
};

NODELETE WTF_EXPORT_PRIVATE bool isForbiddenHostCodePoint(char16_t);

}
