/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include <wtf/MallocContent.h>

#include <wtf/CompactPtr.h>
#include <wtf/FixedVector.h>
#include <wtf/HashMap.h>
#include <wtf/Packed.h>
#include <wtf/Vector.h>
#include <wtf/text/WTFString.h>

namespace TestWebKitAPI {

using WTF::mallocContentOf;
using WTF::mallocContentOfObject;
using WTF::mallocContentWithHeader;
using enum MallocContent;

namespace {
enum class Enum : uint8_t { };
struct Narrow {
    uint16_t number;
};
struct Wide {
    uint64_t number;
};
struct Owner {
    String string;
};
}

TEST(WTF_MallocContent, Scalars)
{
    static_assert(mallocContentOf<char> == Bytes && mallocContentOf<const char16_t> == Bytes && mallocContentOf<Latin1Character> == Bytes && mallocContentOf<double> == Bytes);
    static_assert(mallocContentOf<uint8_t> == Numbers && mallocContentOf<size_t> == Numbers && mallocContentOf<Enum> == Numbers && mallocContentOf<std::atomic<unsigned>> == Numbers);
    static_assert(mallocContentOf<std::byte> == Unknown);
}

TEST(WTF_MallocContent, Pointers)
{
    static_assert(mallocContentOf<char*> == Objects && mallocContentOf<void (*)()> == Objects);
    static_assert(mallocContentOf<RefPtr<StringImpl>> == Objects && mallocContentOf<std::unique_ptr<char>> == Objects);
    static_assert(mallocContentOf<PackedPtr<StringImpl>> == Objects && mallocContentOf<CompactPtr<StringImpl>> == Objects);
    static_assert(mallocContentOf<String> == Objects && mallocContentOf<Owner> == Objects && mallocContentOf<FixedVector<char>> == Objects);
}

TEST(WTF_MallocContent, Records)
{
    static_assert(mallocContentOf<Wide> == Unknown && mallocContentOfObject<Wide> == Objects);
    static_assert(mallocContentOf<KeyValuePair<String, unsigned>> == Objects && mallocContentOf<KeyValuePair<String, Narrow>> == Objects);
    static_assert(mallocContentOf<KeyValuePair<String, uint64_t>> == Mixed && mallocContentOf<std::pair<double, void*>> == Mixed);
    static_assert(mallocContentOf<KeyValuePair<String, Wide>> == Unknown && mallocContentOf<std::pair<unsigned, Narrow>> == Unknown);
    static_assert(mallocContentOf<std::pair<unsigned, char>> == Numbers && mallocContentOf<std::pair<char, char>> == Bytes);
    static_assert(mallocContentOf<std::optional<double>> == Numbers && mallocContentOf<Variant<String, double>> == Mixed);
    static_assert(mallocContentOf<Vector<char>> == Objects && mallocContentOf<Vector<char, 32>> == Mixed && mallocContentOf<Vector<void*, 32>> == Objects);
}

TEST(WTF_MallocContent, Headers)
{
    static_assert(mallocContentWithHeader(Bytes) == Mixed && mallocContentWithHeader(Numbers) == Mixed);
    static_assert(mallocContentWithHeader(Objects) == Objects && mallocContentWithHeader(JSValues) == JSValues && mallocContentWithHeader(Unknown) == Unknown);
}

TEST(WTF_MallocContent, MallocFor)
{
    struct Other : FastMalloc { };
    static_assert(std::is_same_v<MallocForArray<Other, char>, Other>);
    static_assert(std::is_same_v<MallocForArray<FastMalloc, Wide>, FastMalloc>);
#if USE(MALLOC_CONTENT)
    static_assert(std::is_same_v<MallocForArray<FastMalloc, char>, WTF::FastMallocWithContent<Bytes>>);
#else
    static_assert(std::is_same_v<MallocForArray<FastMalloc, char>, FastMalloc>);
#endif
}

} // namespace TestWebKitAPI
