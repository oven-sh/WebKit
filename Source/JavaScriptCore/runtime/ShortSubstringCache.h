/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <array>
#include <cstring>
#include <span>
#include <wtf/text/Latin1Character.h>

namespace JSC {

class JSString;

// The copies that JSRopeString::createCopyOfSubstring() made of 8-bit characters since the last collection. A text has the
// same short substrings many times over (its names, its keywords): each is one string, and one allocation. The key of a
// string is its characters themselves, so that nothing is hashed and no string is read to compare.
class ShortSubstringCache {
public:
    static constexpr unsigned maxLength = 12;
    static constexpr unsigned capacity = 512;

    template<typename Func>
    ALWAYS_INLINE JSString* make(std::span<const Latin1Character> characters, NOESCAPE const Func& create)
    {
        Key key = keyOf(characters);
        Entry& entry = m_entries[indexOf(key)];
        // No key is zero, which an empty entry has: its last byte is a length.
        if (entry.key == key)
            return entry.string;
        JSString* string = create();
        entry = { key, string };
        return string;
    }

    ALWAYS_INLINE void clear()
    {
        m_entries.fill({ });
    }

    // The heap hears of no single allocation as small as a copy (Heap::reportExtraMemoryAllocated()), so the bytes of the
    // copies are added up here and reported together. Without that, a loop that makes copies and drops them would have the
    // collector run half as often as one that makes ropes, and leave several times the memory in use until it runs.
    ALWAYS_INLINE size_t addBytesOfCopy(size_t bytes) { return m_bytesOfCopiesNotReported += bytes; }
    ALWAYS_INLINE void didReportBytesOfCopies() { m_bytesOfCopiesNotReported = 0; }

private:
    struct Key {
        uint64_t low { 0 };
        uint64_t high { 0 };
        bool operator==(const Key&) const = default;
    };
    struct Entry {
        Key key;
        JSString* string { nullptr };
    };

    static ALWAYS_INLINE Key keyOf(std::span<const Latin1Character> characters)
    {
        ASSERT(characters.size() && characters.size() <= maxLength);
        std::array<uint8_t, sizeof(Key)> bytes { };
        memcpy(bytes.data(), characters.data(), characters.size());
        bytes[sizeof(Key) - 1] = static_cast<uint8_t>(characters.size());
        Key key;
        memcpy(&key, bytes.data(), sizeof(Key));
        return key;
    }

    static ALWAYS_INLINE unsigned indexOf(Key key)
    {
        constexpr uint64_t multiplier = 0x9e3779b97f4a7c15ULL;
        static_assert(capacity == 1 << 9);
        return static_cast<unsigned>(((key.low * multiplier ^ key.high) * multiplier) >> (64 - 9));
    }

    std::array<Entry, capacity> m_entries;
    size_t m_bytesOfCopiesNotReported { 0 };
};

} // namespace JSC
