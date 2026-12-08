/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include <wtf/URL.h>

#include "Helpers/Test.h"
#include <wtf/OSAllocator.h>
#include <wtf/RAMSize.h>
#include <wtf/URLParser.h>
#include <wtf/Vector.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringBuilder.h>

// The URL functions at the lengths where a step of their work is more than a Vector holds, for a result that fits in a
// String. The tests of long strings take gigabytes, so a machine with less memory skips them.

namespace TestWebKitAPI {

// A Vector holds as many characters as the longest String. With the step of FastMalloc, a Vector that has to grow from
// 1,431,655,766 characters asks for more than that and crashes. The output buffer of the URL parser and the buffer of
// URLParser::serialize() have a step that stops at the longest String. URLParser.cpp has a static_assert of that
// beside each of the two.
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

} // namespace TestWebKitAPI
