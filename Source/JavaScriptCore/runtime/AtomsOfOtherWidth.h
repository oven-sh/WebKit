/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <bit>
#include <wtf/Forward.h>

namespace JSC {

class JSString;

struct AtomOfOtherWidth {
    const JSString* owner { nullptr };
    AtomStringImpl* atom { nullptr };
};

// The hash table of RetainedStrings, which machine code probes too: linearly, up to a slot without an owner.
// The slot of a dead string has an owner that is no cell.
struct AtomsOfOtherWidth {
    static constexpr uint64_t hashMultiplier = 0x9e3779b97f4a7c15;
    // Leaves out the bits that are zero for all cells, and goes by the top bits of the product.
    uint32_t firstIndexFor(const JSString* owner) const { return ((std::bit_cast<uintptr_t>(owner) >> 4) * hashMultiplier >> 32) * mask >> 32; }

    const AtomOfOtherWidth* slots { nullptr };
    uint32_t mask { 0 };
    // Need not be in a slot.
    AtomOfOtherWidth latest;
};

} // namespace JSC
