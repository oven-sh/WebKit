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
#include <wtf/OverflowPolicy.h>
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

    // The most characters that the parser writes for URL::tryParse(), and that a try setter of URL gives the parser.
    // String::MaxLength, unless a test lowers it. The functions of URL that crash for a URL that does not fit in a
    // String do not read it.
    WTF_EXPORT_PRIVATE static void setMaximumOutputLengthForTesting(size_t);

    NODELETE WTF_EXPORT_PRIVATE static bool isSpecialScheme(StringView);
    WTF_EXPORT_PRIVATE static std::optional<String> maybeCanonicalizeScheme(StringView scheme);

    static const UIDNA& internationalDomainNameTranscoder();
    NODELETE static bool isInUserInfoEncodeSet(char16_t);
    NODELETE static bool isSpecialCharacterForFragmentDirective(char16_t);

    NODELETE static std::optional<uint16_t> defaultPortForProtocol(StringView);
    WTF_EXPORT_PRIVATE static std::optional<String> formURLDecode(StringView input);

private:
    // Parses into `result`, which must be a default-constructed URL. Crashes for a URL that does not fit in a String,
    // or that there is no memory for.
    URLParser(URL& result, String&&, const URL& base = { }, const URLTextEncoding* = nullptr);
    // The same for a caller that asked. False for such a URL, and `result` is then the null URL.
    [[nodiscard]] static bool tryParse(URL& result, String&&, const URL& base = { }, const URLTextEncoding* = nullptr);
    // For the try functions of URL that make a string: parses it and gives `url` the result. False, and `url` as it
    // was, for a null string, which is parts that are too long together, and for a URL that tryParse() reports.
    [[nodiscard]] static bool tryReparse(URL&, String&&, const URLTextEncoding* = nullptr);
    URLParser(OverflowPolicy, URL& result, String&&, const URL& base, const URLTextEncoding*);

    friend class URL;

    // The URL as the parser writes it after its first syntax violation. It holds at most as many characters as a
    // String. With OverflowPolicy::CrashOnOverflow it crashes when a character does not fit or there is no memory for
    // it, as a Vector does. With RecordOverflow it drops that character and every later one, and tryParse() reports
    // the parse. After a character is dropped, a position that the parser worked out from what it wrote can be past
    // the end, so the reads take any position then. They have the names that Vector has for them.
    class OutputBuffer {
    public:
        explicit OutputBuffer(OverflowPolicy policy)
            : m_policy(policy)
        {
        }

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

        Latin1Character operator[](size_t position) const
        {
            if (position < m_characters.size()) [[likely]]
                return m_characters[position];
            RELEASE_ASSERT(m_hasOverflowed);
            return 0;
        }
        Latin1Character last() const { return m_characters.last(); }
        // Empty if not all of it is in the buffer.
        std::span<const Latin1Character> subspan(size_t start, size_t length) const;
        void shrink(size_t);
        void removeAt(size_t position, size_t length);
        // The null string if there is no memory for the String. The caller then calls didOverflow().
        String takeString();
        // The output does not fit, or there is no memory for it.
        void didOverflow();
        // The most characters of a URL: String::MaxLength, or less in a test of tryParse().
        size_t limit() const;

    private:
        bool hasRoomFor(size_t length) const { return m_characters.size() + length <= m_characters.capacity(); }
        bool reserveWhenFull(size_t);
        void reserveCapacitySlow(size_t);
        void appendWhenFull(Latin1Character);
        void appendWhenFull(Latin1Character, Latin1Character, Latin1Character);
        void appendWhenFull(std::span<const Latin1Character>);

        Vector<Latin1Character, 256> m_characters;
        bool m_hasOverflowed { false };
        const OverflowPolicy m_policy;
    };

    URL& m_url;
    OutputBuffer m_asciiBuffer;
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
