/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <array>
#include <atomic>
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

// What a block is going to hold. With USE(MALLOC_CONTENT) the embedder's allocator is told, and can keep the addresses
// of one content from being reused for another. A value is "trusted" if code acts on it without a check.
enum class MallocContent : uint8_t {
    Bytes, // Characters, the content of array buffers. Nothing trusted.
    Numbers, // No pointer and no header. The type does not say whether it is input or a table of the engine.
    Strings, // A StringImpl and what is allocated behind it.
    Mixed, // A header or pointers beside characters or wide numbers.
    JSValues,
    Objects, // C++ objects, arrays of pointers, tables of the engine.
    GCCells,
    GCAuxiliary, // Butterflies and their like.
    GCBytes, // The content of small typed arrays.
    Unknown,
};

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

#if USE(MALLOC_CONTENT)
// The embedder defines these. They return null on failure. mi_free() frees their blocks too, and mi_realloc() keeps the content.
extern "C" {
void* WTFEmbedderMalloc(WTF::MallocContent, size_t) noexcept;
void* WTFEmbedderZeroedMalloc(WTF::MallocContent, size_t) noexcept;
void* WTFEmbedderAlignedMalloc(WTF::MallocContent, size_t alignment, size_t) noexcept;
// Whole pages. They are not to take memory before they are touched.
void* WTFEmbedderZeroedAlignedMalloc(WTF::MallocContent, size_t alignment, size_t) noexcept;
// The content is that of the new block if there is no old one.
void* WTFEmbedderRealloc(WTF::MallocContent, void*, size_t) noexcept;
// The block was allocated for this content.
void WTFEmbedderFree(WTF::MallocContent, void*) noexcept;
}
#endif

using WTF::MallocContent;
