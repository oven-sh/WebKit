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

#include <algorithm>
#include <cstdint>
#include <span>

namespace JSC {

// What the embedder wants counted in the text of a SourceProvider, and where the counts go. The text is not changed, and
// neither is what it does. A place is read like a token without width.
struct CoverageCounters {
    enum class Event : uint8_t {
        // Control gets there. Before a statement, an AssignmentExpression, the right operand of && || ??, a key without
        // brackets in an object pattern, or the token that ends a list of statements. Not before a reference or a call
        // that is alone in parentheses or the target of a loop.
        Reached,
        // At an `if` without `else`: the condition is false.
        Skipped,
    };

    struct Place {
        static constexpr unsigned eventShift = 30;

        unsigned counter() const { return counterAndEvent & ((1u << eventShift) - 1); }
        Event event() const { return static_cast<Event>(counterAndEvent >> eventShift); }

        friend bool operator==(const Place&, const Place&) = default;

        uint32_t offset;
        uint32_t counterAndEvent;
    };
    using Places = std::span<const Place>;

    Places placesAt(unsigned offset, Event event) const
    {
        auto rest = places.subspan(std::ranges::lower_bound(places, offset, { }, &Place::offset) - places.begin());
        rest = rest.subspan(std::ranges::find_if(rest, [&](auto& place) { return place.offset != offset || place.event() == event; }) - rest.begin());
        return rest.first(std::ranges::find_if(rest, [&](auto& place) { return place.offset != offset || place.event() != event; }) - rest.begin());
    }

    static bool canShareLinkedCode(const CoverageCounters* a, const CoverageCounters* b)
    {
        return a == b || (a && b && a->counts.data() == b->counts.data() && std::ranges::equal(a->places, b->places));
    }

    Places places; // Sorted by offset and event.
    std::span<uint64_t> counts; // Added to without synchronization, so code of one thread only.
};

} // namespace JSC
