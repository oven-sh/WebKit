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
#include <wtf/ThreadSafeRefCounted.h>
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
struct Inherits : ThreadSafeRefCounted<Inherits> { };
struct alignas(256) Aligned : ThreadSafeRefCounted<Aligned> { };
struct Destroys {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Destroys);
    WTF_TYPE_AWARE_OPERATOR_NEW_AND_DELETE(FastMalloc)
    explicit Destroys(bool& wasDestroyed)
        : wasDestroyed(wasDestroyed)
    {
    }
    void operator delete(Destroys* object, std::destroying_delete_t)
    {
        object->wasDestroyed = true;
        freeAfterDestruction(object);
    }
    bool& wasDestroyed;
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
    static_assert(std::is_same_v<MallocForArray<Other, char>, Other> && std::is_same_v<MallocForObject<Other, Owner>, Other>);
    static_assert(std::is_same_v<MallocForArray<FastMalloc, Wide>, FastMalloc>);
#if USE(MALLOC_CONTENT)
    static_assert(std::is_same_v<MallocForArray<FastMalloc, char>, WTF::FastMallocWithContent<Bytes>>);
    static_assert(std::is_same_v<MallocForObject<FastMalloc, const Owner>, WTF::FastMallocForType<WTF::mallocTypeHash<Owner>()>>);
    static_assert(!std::is_same_v<MallocForObject<FastMalloc, Vector<Owner>>, MallocForObject<FastMalloc, Vector<Wide>>>);
    static_assert(std::is_same_v<MallocForObject<FastMalloc, Vector<char, 32>>, WTF::FastMallocWithContent<Mixed>>);
#else
    static_assert(std::is_same_v<MallocForArray<FastMalloc, char>, FastMalloc>);
#endif
}

TEST(WTF_MallocContent, OperatorNew)
{
#if USE(MALLOC_CONTENT) && COMPILER_HAS_CLANG_EXTENSION(cxx_type_aware_allocators)
    static_assert(requires { Inherits::operator new(std::type_identity<Inherits> { }, sizeof(Inherits), std::align_val_t { alignof(Inherits) }); });
#endif
    EXPECT_TRUE(adoptRef(*new Inherits)->hasOneRef());

    Vector<Ref<Aligned>> aligned;
    for (unsigned i = 0; i < 16; ++i) {
        aligned.append(adoptRef(*new Aligned));
        EXPECT_FALSE(std::bit_cast<uintptr_t>(aligned.last().ptr()) % alignof(Aligned));
    }

    bool wasDestroyed = false;
    delete new Destroys(wasDestroyed);
    EXPECT_TRUE(wasDestroyed);
}

} // namespace TestWebKitAPI
