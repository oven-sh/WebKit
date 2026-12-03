/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <array>
#include <atomic>
#include <bmalloc/MallocContent.h>
#include <cstdint>
#include <limits>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <wtf/GetPtr.h>
#include <wtf/Variant.h>
#include <wtf/text/Latin1Character.h>

namespace WTF {

using bmalloc::MallocContent;

// Of a block that has a length, a reference count or pointers beside elements of this content.
constexpr MallocContent mallocContentWithHeader(MallocContent elements)
{
    return elements == MallocContent::Bytes || elements == MallocContent::Numbers ? MallocContent::Mixed : elements;
}

template<typename T>
concept HasFastMallocOperatorNew = requires { typename T::WTFIsFastMallocAllocated; } || requires { typename T::WTFIsMallocAllocated; };

// As far as the compiler sees: it misses what is packed or compressed. Where it cannot be asked, a class that is meant for the heap is taken to have one.
#if __has_builtin(__builtin_infer_alloc_token)
template<typename T>
inline constexpr bool holdsPointer = __builtin_infer_alloc_token(sizeof(T)) > std::numeric_limits<size_t>::max() / 2;
static_assert(holdsPointer<std::pair<int, void*>> && !holdsPointer<std::pair<int, int>>);
#else
template<typename T>
inline constexpr bool holdsPointer = HasFastMallocOperatorNew<T>;
#endif

// Of an array of T. Specialize it next to the definition of T.
template<typename T>
struct MallocContentOf {
    static constexpr MallocContent value = [] {
        if constexpr (std::is_same_v<T, char> || std::is_same_v<T, char8_t> || std::is_same_v<T, char16_t> || std::is_same_v<T, char32_t> || std::is_same_v<T, Latin1Character> || std::is_floating_point_v<T>)
            return MallocContent::Bytes;
        else if constexpr (std::is_same_v<T, std::byte>)
            return MallocContent::Unknown;
        else if constexpr (std::is_integral_v<T> || std::is_enum_v<T>)
            return MallocContent::Numbers;
        else if constexpr (std::is_pointer_v<T> || IsSmartPtrV<T> || holdsPointer<T> || !std::is_trivially_destructible_v<T>)
            return MallocContent::Objects;
        else
            return MallocContent::Unknown;
    }();
};

template<typename T>
inline constexpr MallocContent mallocContentOf = MallocContentOf<std::remove_cv_t<T>>::value;

// Of what operator new allocates for a T.
template<typename T>
inline constexpr MallocContent mallocContentOfObject = mallocContentOf<T> == MallocContent::Unknown ? MallocContent::Objects : mallocContentOf<T>;

// For the allocator to keep objects of one type from the addresses of another. T may be incomplete.
template<typename T>
consteval uint32_t mallocTypeHash()
{
    uint32_t hash = 2166136261u;
    for (char character : __PRETTY_FUNCTION__)
        hash = (hash ^ static_cast<uint8_t>(character)) * 16777619u;
    return hash;
}
static_assert(mallocTypeHash<int>() != mallocTypeHash<char>());

// Of an array of records with these fields. A number that cannot fill a pointer is a field like those of any object.
template<typename... Fields>
inline constexpr MallocContent mallocContentOfRecord = [] {
    using enum MallocContent;
    constexpr auto any = [](MallocContent content) {
        return ((mallocContentOf<Fields> == content) || ...);
    };
    constexpr auto all = [](MallocContent content) {
        return ((mallocContentOf<Fields> == content) && ...);
    };
    if (((mallocContentOf<Fields> == Unknown && (sizeof(Fields) > sizeof(uint32_t) || !any(Objects))) || ...))
        return Unknown;
    if (all(Bytes) || all(JSValues))
        return all(Bytes) ? Bytes : JSValues;
    if (any(Mixed))
        return Mixed;
    if (!any(Objects) && !any(JSValues))
        return Numbers;
    constexpr bool fillsPointer = (((mallocContentOf<Fields> == Bytes || mallocContentOf<Fields> == Numbers) && sizeof(Fields) >= sizeof(void*)) || ...);
    return fillsPointer ? Mixed : Objects;
}();

template<MallocContent content>
using MallocContentIs = std::integral_constant<MallocContent, content>;

template<typename, typename> struct KeyValuePair;

template<typename T, typename U> struct MallocContentOf<KeyValuePair<T, U>> : MallocContentIs<mallocContentOfRecord<T, U>> { };
template<typename T, typename U> struct MallocContentOf<std::pair<T, U>> : MallocContentIs<mallocContentOfRecord<T, U>> { };
template<typename... Types> struct MallocContentOf<std::tuple<Types...>> : MallocContentIs<mallocContentOfRecord<Types...>> { };
template<typename... Types> struct MallocContentOf<Variant<Types...>> : MallocContentIs<mallocContentOfRecord<uint8_t, Types...>> { };
template<typename T> struct MallocContentOf<std::optional<T>> : MallocContentIs<mallocContentOfRecord<bool, T>> { };
template<typename T> struct MallocContentOf<std::atomic<T>> : MallocContentOf<T> { };
template<typename T, size_t size> struct MallocContentOf<std::array<T, size>> : MallocContentOf<std::remove_cv_t<T>> { };

} // namespace WTF

using WTF::MallocContent;
