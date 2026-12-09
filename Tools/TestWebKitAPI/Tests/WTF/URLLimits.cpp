/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include <wtf/URL.h>

#include "Helpers/Test.h"
#include <wtf/Function.h>
#include <wtf/OSAllocator.h>
#include <wtf/RAMSize.h>
#include <wtf/URLParser.h>
#include <wtf/Vector.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringBuilder.h>

// The URL functions at the lengths where a step of their work is more than a Vector holds, for a result that fits in a
// String, and what they answer for a URL that does not fit. The tests of long strings take gigabytes, so a machine with
// less memory skips them.

namespace TestWebKitAPI {

// A Vector holds as many characters as the longest String. With the step of FastMalloc, a Vector that has to grow from
// 1,431,655,766 characters asks for more than that and crashes. The output buffer of the URL parser and the buffer of
// URLParser::serialize() have a step that stops at the longest String. URLParser.cpp has a static_assert of that
// beside the buffer of serialize(), and the parser asks for each capacity of its buffer itself.
static_assert(WTF::isValidCapacityForVector<Latin1Character>(String::MaxLength));
static_assert(!WTF::isValidCapacityForVector<Latin1Character>(static_cast<size_t>(String::MaxLength) + 1));
#if !ENABLE(MALLOC_HEAP_BREAKDOWN)
static constexpr size_t firstCapacityWithAStepThatIsTooLong = 1431655766;
static_assert(WTF::isValidCapacityForVector<Latin1Character>(WTF::VectorBufferMalloc::nextCapacity(firstCapacityWithAStepThatIsTooLong - 1)));
static_assert(!WTF::isValidCapacityForVector<Latin1Character>(WTF::VectorBufferMalloc::nextCapacity(firstCapacityWithAStepThatIsTooLong)));
#endif

static String repeated(StringView string, unsigned count)
{
    StringBuilder builder;
    for (unsigned i = 0; i < count; ++i)
        builder.append(string);
    return builder.toString();
}

TEST(WTF_URLLimits, ParserBufferGrowsPastItsFirstRequest)
{
    // The parser writes a URL that it has to change to a buffer. The buffer holds 256 characters without an allocation,
    // and the parser first asks for the length of the input and eight characters. Percent-encoding makes these URLs
    // longer than both.
    String eAcute = String::fromLatin1("\xE9");
    EXPECT_TRUE(eAcute.is8Bit());
    URL url { makeString("http://host/"_s, repeated(eAcute, 500), "?"_s, repeated(eAcute, 500), "#"_s, repeated(eAcute, 500)) };
    EXPECT_TRUE(url.isValid());
    EXPECT_EQ(url.string(), makeString("http://host/"_s, repeated("%C3%A9"_s, 500), "?"_s, repeated("%C3%A9"_s, 500), "#"_s, repeated("%C3%A9"_s, 500)));

    String han = String::fromUTF8("\xE4\xB8\xAD");
    EXPECT_FALSE(han.is8Bit());
    url = URL { makeString("http://user"_s, repeated(han, 200), "@host/"_s, repeated(han, 200)) };
    EXPECT_TRUE(url.isValid());
    EXPECT_EQ(url.string(), makeString("http://user"_s, repeated("%E4%B8%AD"_s, 200), "@host/"_s, repeated("%E4%B8%AD"_s, 200)));

    url = URL { URL { makeString("http://host/"_s, repeated("a"_s, 2000), "/b"_s) }, makeString("../"_s, repeated(eAcute, 500)) };
    EXPECT_TRUE(url.isValid());
    EXPECT_EQ(url.string(), makeString("http://host/"_s, repeated("%C3%A9"_s, 500)));

    // One character at a time past the 256 characters.
    url = URL { makeString("http://h/"_s, repeated(eAcute, 41), "a?b#c"_s) };
    EXPECT_EQ(url.string(), makeString("http://h/"_s, repeated("%C3%A9"_s, 41), "a?b#c"_s));

    // URLParser::serialize() writes a character at a time to a buffer with no first request.
    WTF::URLParser::URLEncodedForm form;
    form.append(KeyValuePair<String, String> { "a"_s, repeated(eAcute, 500) });
    form.append(KeyValuePair<String, String> { repeated(han, 200), " "_s });
    EXPECT_EQ(WTF::URLParser::serialize(form), makeString("a="_s, repeated("%C3%A9"_s, 500), "&"_s, repeated("%E4%B8%AD"_s, 200), "=+"_s));
}

TEST(WTF_URLLimits, FirstRequestOfTheParserBuffer)
{
    // The parser asks for a buffer of the length of its input and eight characters when it first changes the input.
    // This input is as long as a String can be, so that request is for more than a Vector holds. The parser takes the
    // NUL characters at the end of a URL away. These are on pages that are not written, so they take no memory.
    size_t length = String::MaxLength;
    auto* pages = static_cast<Latin1Character*>(OSAllocator::tryReserveAndCommit(length));
    ASSERT_TRUE(pages);
    std::span<Latin1Character> characters { pages, length };
    memcpySpan(characters, "http://a/"_span8);
    {
        URL url { String { StringImpl::createWithoutCopying(std::span<const Latin1Character> { characters }) } };
        EXPECT_TRUE(url.isValid());
        EXPECT_EQ(url.string(), "http://a/"_s);
    }
    OSAllocator::decommitAndRelease(pages, length);
}

#if !ENABLE(MALLOC_HEAP_BREAKDOWN)
TEST(WTF_URLLimits, ParserBufferGrowsFromALongCapacity)
{
    if (ramSize() < 8 * GB)
        GTEST_SKIP() << "needs 4 GB";

    // The first request of the parser's buffer is for the length of the input and eight characters. The two characters at
    // the end of this input are six each in the URL, so the buffer has to grow from that capacity. It is the first one
    // from which the step of FastMalloc is more than a Vector holds.
    size_t length = firstCapacityWithAStepThatIsTooLong - 8;
    std::span<Latin1Character> characters;
    String input = String::createUninitialized(length, characters);
    memsetSpan(characters, 'b');
    memcpySpan(characters, "http://a/"_span8);
    memsetSpan(characters.last(2), 0xE9);

    {
        URL url { WTF::move(input) };
        EXPECT_TRUE(url.isValid());
        EXPECT_EQ(url.string().length(), length + 10);
        EXPECT_TRUE(url.string().startsWith("http://a/bb"_s));
        EXPECT_TRUE(url.string().endsWith("bb%C3%A9%C3%A9"_s));
    }

    // For a relative URL the parser copies a part of the base to its buffer, which then has the capacity of that part.
    length = firstCapacityWithAStepThatIsTooLong;
    String baseString = String::createUninitialized(length, characters);
    memsetSpan(characters, 'b');
    memcpySpan(characters, "http://a/"_span8);
    URL base { WTF::move(baseString) };
    EXPECT_TRUE(base.isValid());
    URL relative { base, "?x"_s };
    EXPECT_TRUE(relative.isValid());
    EXPECT_EQ(relative.string().length(), length + 2);
    EXPECT_TRUE(relative.string().endsWith("bb?x"_s));
}
#endif

TEST(WTF_URLLimits, PercentEncodeALongLatin1String)
{
    if (ramSize() < 8 * GB)
        GTEST_SKIP() << "needs 4 GB";

    // setUser(), setPassword(), setPath() and fileURLWithFileSystemPath() percent-encode the UTF-8 form of a string.
    // tryGetUTF8() takes two bytes for each Latin-1 character from the first one that is not ASCII as the size of its
    // buffer. For this string that is more than a Vector holds, and the encoded form is ten characters longer than it.
    size_t length = (static_cast<size_t>(1) << 30) + 16;
    std::span<Latin1Character> characters;
    String input = String::createUninitialized(length, characters);
    memsetSpan(characters, 'a');
    characters[3] = 0xE9;
    characters[length - 2] = 0xFF;

    String encoded = encodeWithURLEscapeSequences(input);
    input = { };
    EXPECT_EQ(encoded.length(), length + 10);
    EXPECT_TRUE(encoded.startsWith("aaa%C3%A9aa"_s));
    EXPECT_TRUE(encoded.endsWith("aa%C3%BFa"_s));
}

// A URL that does not fit in a String is not valid, and URL::isTooLong() says why. The parser writes a URL that it has to
// change to a buffer, which holds as many characters as a String, or as many as this sets for a test.
class OutputLimit {
public:
    explicit OutputLimit(size_t length) { WTF::URLParser::setMaximumOutputLengthForTesting(length); }
    ~OutputLimit() { WTF::URLParser::setMaximumOutputLengthForTesting(String::MaxLength); }
};

static void expectTooLong(const URL& url, const String& input)
{
    EXPECT_FALSE(url.isValid());
    EXPECT_TRUE(url.isTooLong());
    EXPECT_EQ(url.string(), input);
    EXPECT_TRUE(WTF::URLParser::internalValuesConsistent(url));
}

static void expectValid(const URL& url, unsigned length)
{
    EXPECT_TRUE(url.isValid());
    EXPECT_FALSE(url.isTooLong());
    EXPECT_EQ(url.string().length(), length);
}

TEST(WTF_URLLimits, URLThatDoesNotFitIsNotValid)
{
    OutputLimit limit { 1000 };
    String eAcute = String::fromLatin1("\xE9");
    String han = String::fromUTF8("\xE4\xB8\xAD");

    // "http://h/?" and 165 times "%C3%A9" are 1,000 characters.
    auto query8 = [&](unsigned count) { return makeString("http://h/?"_s, repeated(eAcute, count)); };
    expectValid(URL { query8(165) }, 1000);
    expectTooLong(URL { query8(166) }, query8(166));

    // "http://h/" and 110 times "%E4%B8%AD" are 999 characters.
    auto path16 = [&](unsigned count) { return makeString("http://h/"_s, repeated(han, count)); };
    expectValid(URL { path16(110) }, 999);
    expectTooLong(URL { path16(111) }, path16(111));

    // The characters that the parser takes from a base count.
    URL base { makeString("http://h/"_s, repeated("a"_s, 500), "?q"_s) };
    auto fragment = [&](unsigned count) { return makeString("#"_s, repeated(eAcute, count)); };
    expectValid(URL { base, fragment(81) }, 998);
    expectTooLong(URL { base, fragment(82) }, fragment(82));

    // The buffer asks for room for its last character, with all of a base in it.
    URL longBase { makeString("http://h/"_s, repeated("a"_s, 990)) };
    expectValid(URL { longBase, "?"_s }, 1000);
    URL longerBase { makeString("http://h/"_s, repeated("a"_s, 991)) };
    expectTooLong(URL { longerBase, "?"_s }, "?"_s);

    // A part that ".." takes away was in the buffer before that.
    auto dots = makeString("http://h/"_s, repeated(eAcute, 200), "/.."_s);
    expectTooLong(URL { dots }, dots);

    // "/." goes before a path that starts with "//" in a URL with no host, after the parser has written the URL.
    auto dotSlash = [&](unsigned count) { return makeString("foo:/..//"_s, repeated("a"_s, count)); };
    expectValid(URL { dotSlash(992) }, 1000);
    EXPECT_TRUE(URL { dotSlash(992) }.string().startsWith("foo:/.//a"_s));
    expectTooLong(URL { dotSlash(993) }, dotSlash(993));

    // The parser starts its buffer with the text before the first syntax violation, and has worked out positions from
    // that text. These texts are too long at that moment: at a port with a zero before it, at a tab after a ":", and
    // at "..".
    for (auto& text : { makeString("http://"_s, repeated("a"_s, 2000), ":0080/"_s), makeString("http://"_s, repeated("a"_s, 2000), ":\t/"_s), makeString("http://h/"_s, repeated("a"_s, 2000), "/b/.."_s) })
        expectTooLong(URL { text }, text);

    // A text that the parser does not change is the URL, and the parser has no buffer for it.
    auto canonical = makeString("http://h/"_s, repeated("a"_s, 5000));
    expectValid(URL { canonical }, 5009);
    // "scheme://host" gets its "/" without the buffer.
    expectValid(URL { makeString("http://"_s, repeated("a"_s, 5000)) }, 5008);

    // A URL that is not valid for another reason has no mark, before and after the part that is too long.
    for (auto& text : { makeString("http://exa mple/?"_s, repeated(eAcute, 500)), makeString("http://"_s, repeated(eAcute, 500), "@exa mple/"_s), makeString("http://h:99999/"_s, repeated(eAcute, 500)) }) {
        URL url { text };
        EXPECT_FALSE(url.isValid());
        EXPECT_FALSE(url.isTooLong());
        EXPECT_EQ(url.string(), text);
    }
    // The parser reads from its buffer whether a host ends in a number. The buffer has the first 1,000 characters of
    // this host, which end in a number. The host does not.
    auto host = makeString("http://"_s, repeated("a"_s, 500), '\t', repeated("a"_s, 491), ".1c/"_s);
    expectTooLong(URL { host }, host);
    {
        OutputLimit noLimit { String::MaxLength };
        expectValid(URL { host }, 1002);
    }
    EXPECT_FALSE(URL { }.isTooLong());
    EXPECT_FALSE(URL { "no URL"_s }.isTooLong());
    EXPECT_FALSE(URL { query8(165) }.isTooLong());
}

TEST(WTF_URLLimits, MarkOfAURLThatDoesNotFit)
{
    OutputLimit limit { 1000 };
    auto input = makeString("http://h/?"_s, repeated(String::fromLatin1("\xE9"), 200));
    URL tooLong { input };
    expectTooLong(tooLong, input);

    // The parts are those of a URL that is not valid.
    EXPECT_TRUE(tooLong.protocol().isEmpty());
    EXPECT_TRUE(tooLong.host().isEmpty());
    EXPECT_TRUE(tooLong.path().isEmpty());
    EXPECT_TRUE(tooLong.query().isEmpty());
    EXPECT_FALSE(tooLong.port());
    EXPECT_FALSE(tooLong.hasOpaquePath());
    EXPECT_FALSE(tooLong.protocolIsInHTTPFamily());
    EXPECT_TRUE(tooLong.fileSystemPath().isNull());
    // JavaScriptCore gives the name of a script to this for a stack trace.
    EXPECT_EQ(tooLong.strippedForUseAsReport(), input);

    // A copy has the mark. A URL that another one was moved from does not.
    URL copy { tooLong };
    expectTooLong(copy, input);
    expectTooLong(tooLong.isolatedCopy(), input);
    URL moved { WTF::move(copy) };
    expectTooLong(moved, input);
    EXPECT_FALSE(copy.isTooLong());
    URL assigned;
    assigned = WTF::move(moved);
    expectTooLong(assigned, input);
    EXPECT_FALSE(moved.isTooLong());
    assigned = URL { "http://h/"_s };
    EXPECT_FALSE(assigned.isTooLong());
    EXPECT_TRUE(assigned.isValid());

    // It is a base as every URL that is not valid is.
    URL absolute { tooLong, "http://g/"_s };
    EXPECT_TRUE(absolute.isValid());
    URL relative { tooLong, "x"_s };
    EXPECT_FALSE(relative.isValid());
    EXPECT_FALSE(relative.isTooLong());

    // A setter does nothing to it, as to every URL that is not valid.
    EXPECT_TRUE(tooLong.setQuery("q"_s));
    EXPECT_TRUE(tooLong.setUser("u"_s));
    EXPECT_EQ(tooLong.setHost("g"_s), URL::SetterResult::Refused);
    expectTooLong(tooLong, input);
}

TEST(WTF_URLLimits, SetterKeepsAURLThatDoesNotFitWithItsValue)
{
    OutputLimit limit { 1000 };
    String eAcute = String::fromLatin1("\xE9");
    const URL before { "http://u:p@h:8/p?q#f"_s };

    // The parser writes a value that it has to change to its buffer: three characters for a '{' in a path, a lower
    // case letter for a letter of a host.
    struct { ASCIILiteral name; Function<bool(URL&)> set; Function<bool(URL&)> setShort; } setters[] = {
        { "setQuery"_s, [&](URL& url) { return url.setQuery(repeated(eAcute, 200)); }, [](URL& url) { return url.setQuery("r"_s); } },
        { "setFragmentIdentifier"_s, [&](URL& url) { return url.setFragmentIdentifier(repeated(eAcute, 200)); }, [](URL& url) { return url.setFragmentIdentifier("g"_s); } },
        { "setPath"_s, [&](URL& url) { return url.setPath(repeated("{"_s, 400)); }, [](URL& url) { return url.setPath("/r"_s); } },
        { "setHost"_s, [&](URL& url) { return url.setHost(repeated("A"_s, 1200)) != URL::SetterResult::TooLong; }, [](URL& url) { return url.setHost("g"_s) == URL::SetterResult::Done; } },
        { "setHostAndPort"_s, [&](URL& url) { return url.setHostAndPort(makeString(repeated("A"_s, 1200), ":9"_s)) != URL::SetterResult::TooLong; }, [](URL& url) { return url.setHostAndPort("g:9"_s) == URL::SetterResult::Done; } },
    };
    for (auto& setter : setters) {
        SCOPED_TRACE(setter.name.characters());
        URL url { before };
        EXPECT_FALSE(setter.set(url));
        EXPECT_TRUE(url.isValid());
        EXPECT_TRUE(WTF::URLParser::allValuesEqual(url, before));
        // The next setter works.
        EXPECT_TRUE(setter.setShort(url));
        EXPECT_TRUE(url.isValid());
        EXPECT_FALSE(WTF::URLParser::allValuesEqual(url, before));
    }

    // A value that fits gives what it gave.
    URL url { before };
    EXPECT_TRUE(url.setQuery(repeated(eAcute, 100)));
    EXPECT_EQ(url.string(), makeString("http://u:p@h:8/p?"_s, repeated("%C3%A9"_s, 100), "#f"_s));
    EXPECT_EQ(url.setProtocol("https"_s), URL::SetterResult::Done);
    EXPECT_EQ(url.setProtocol("1"_s), URL::SetterResult::Refused);
    EXPECT_EQ(url.setHost("a b"_s), URL::SetterResult::Refused);
    EXPECT_FALSE(url.isValid());
    EXPECT_FALSE(url.isTooLong());
}

TEST(WTF_URLLimits, FileURLOfAPathThatDoesNotFit)
{
    OutputLimit limit { 1000 };
    // The parser writes three characters for a '{' of a file path.
    expectValid(URL::fileURLWithFileSystemPath(makeString("/"_s, repeated("{"_s, 330))), 998);
    auto path = makeString("/"_s, repeated("{"_s, 400));
    URL tooLong = URL::fileURLWithFileSystemPath(path);
    EXPECT_FALSE(tooLong.isValid());
    EXPECT_TRUE(tooLong.isTooLong());
    EXPECT_NE(tooLong.string(), "file:///"_s);
    EXPECT_TRUE(tooLong.fileSystemPath().isNull());
}

// A string of NUL characters on pages that are not written, so that it takes no memory. A URL function writes "%00"
// for a NUL character.
template<typename CharacterType>
class UnwrittenString {
public:
    explicit UnwrittenString(size_t length)
        : m_pages(static_cast<CharacterType*>(OSAllocator::tryReserveAndCommit(length * sizeof(CharacterType))))
        , m_length(length)
    {
    }
    ~UnwrittenString() { OSAllocator::decommitAndRelease(m_pages, m_length * sizeof(CharacterType)); }

    explicit operator bool() const { return m_pages; }
    std::span<CharacterType> characters() { return { m_pages, m_length }; }
    String string() { return StringImpl::createWithoutCopying(std::span<const CharacterType> { m_pages, m_length }); }

private:
    CharacterType* m_pages;
    size_t m_length;
};

TEST(WTF_URLLimits, URLThatDoesNotFitInTheLongestString)
{
    if (ramSize() < 8 * GB)
        GTEST_SKIP() << "needs 3 GB";

    // "%00" for each NUL character of this path is three characters more than a String holds. The input is as long as
    // a String can be, so the buffer of the parser has all of its capacity from its first request. The parser takes the
    // NUL characters after the 'x' away before it starts.
    UnwrittenString<Latin1Character> pages { String::MaxLength };
    ASSERT_TRUE(pages);
    memcpySpan(pages.characters(), "http://a/"_span8);
    size_t nulCharacters = (String::MaxLength - 10) / 3 + 1;
    pages.characters()[9 + nulCharacters] = 'x';
    String input = pages.string();
    URL url { String { input } };
    EXPECT_FALSE(url.isValid());
    EXPECT_TRUE(url.isTooLong());
    EXPECT_EQ(url.string().impl(), input.impl());
}

TEST(WTF_URLLimits, SlashAfterAHostAsLongAsAString)
{
    if (ramSize() < 8 * GB)
        GTEST_SKIP() << "needs 3 GB";

    // The parser adds "/" to "scheme://host" without its buffer. This text is as long as a String, so the URL is one
    // character too long.
    std::span<Latin1Character> characters;
    String input = String::createUninitialized(String::MaxLength, characters);
    memsetSpan(characters, 'a');
    memcpySpan(characters, "http://"_span8);
    URL url { String { input } };
    EXPECT_FALSE(url.isValid());
    EXPECT_TRUE(url.isTooLong());
    EXPECT_EQ(url.string().impl(), input.impl());
}

TEST(WTF_URLLimits, PartWithAUTF8FormThatDoesNotFit)
{
    if (ramSize() < 8 * GB)
        GTEST_SKIP() << "needs 2 GB";

    // setUser(), setPassword(), setPath() and fileURLWithFileSystemPath() escape a part before the parser has it, from
    // its UTF-8 form. Three bytes for each character of this part are more than a String holds.
    std::span<char16_t> characters;
    String part = String::createUninitialized(String::MaxLength / 3 + 1, characters);
    std::ranges::fill(characters, static_cast<char16_t>(0x4E2D));

    const URL before { "http://u:p@h/p"_s };
    URL url { before };
    EXPECT_FALSE(url.setUser(part));
    EXPECT_FALSE(url.setPassword(part));
    EXPECT_FALSE(url.setPath(part));
    EXPECT_TRUE(WTF::URLParser::allValuesEqual(url, before));
    EXPECT_EQ(url.string(), "http://u:p@h/p"_s);

    // This was "file:///".
    URL fileURL = URL::fileURLWithFileSystemPath(part);
    EXPECT_FALSE(fileURL.isValid());
    EXPECT_TRUE(fileURL.isTooLong());
    EXPECT_TRUE(fileURL.string().isNull());
}

TEST(WTF_URLLimits, PartThatDoesNotFitWhenItIsEscaped)
{
    if (ramSize() < 8 * GB)
        GTEST_SKIP() << "needs 4 GB";

    // "%00" for each of these characters is more than a String holds. The part has more Latin-1 characters after its
    // first one that is not ASCII than tryGetUTF8() takes, so its characters are escaped one by one.
    UnwrittenString<Latin1Character> pages { (static_cast<size_t>(1) << 30) + 16 };
    ASSERT_TRUE(pages);
    pages.characters().front() = 0xE9;
    URL url { "http://u:p@h/p"_s };
    EXPECT_FALSE(url.setUser(pages.string()));
    EXPECT_EQ(url.string(), "http://u:p@h/p"_s);
}

TEST(WTF_URLLimits, SetterOfAURLAsLongAsAString)
{
    if (ramSize() < 8 * GB)
        GTEST_SKIP() << "needs 3 GB";

    // A URL that is two characters under the longest String. Each setter would make it longer than that, and has no
    // string for the URL that it would make.
    size_t length = String::MaxLength - 2;
    std::span<Latin1Character> characters;
    String longest = String::createUninitialized(length, characters);
    memsetSpan(characters, 'a');
    memcpySpan(characters, "ws://u:p@h:8/p?q#"_span8);
    const URL before { String { longest } };
    ASSERT_TRUE(before.isValid());
    ASSERT_EQ(before.string().impl(), longest.impl());
    URL url { before };
    EXPECT_FALSE(url.setUser("user"_s));
    EXPECT_FALSE(url.setPassword("password"_s));
    EXPECT_FALSE(url.setPath("/path"_s));
    EXPECT_FALSE(url.setQuery("query"_s));
    EXPECT_FALSE(url.setPort(65535));
    EXPECT_EQ(url.setHost("host"_s), URL::SetterResult::TooLong);
    EXPECT_EQ(url.setHostAndPort("host:65535"_s), URL::SetterResult::TooLong);
    EXPECT_EQ(url.setProtocol("https"_s), URL::SetterResult::TooLong);
    EXPECT_EQ(url.string().impl(), longest.impl());
    EXPECT_TRUE(WTF::URLParser::allValuesEqual(url, before));
    // Nearly all of this URL is its fragment, so a short one fits.
    EXPECT_TRUE(url.setFragmentIdentifier("f"_s));
    EXPECT_EQ(url.string(), "ws://u:p@h:8/p?q#f"_s);
}

} // namespace TestWebKitAPI
