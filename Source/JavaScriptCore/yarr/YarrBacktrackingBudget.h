/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

namespace JSC { namespace Yarr {

struct PatternTerm;
struct YarrPattern;

// Where an engine searches in another way than the JIT.
struct SearchStrategy {
    // A run that is not read again from a later start once it has failed at all its ends.
    const PatternTerm* runReadOnce { nullptr };
    // If there are other alternatives, the once-through ones are tried in their place from every start.
    bool repeatsOnceThroughAlternatives { false };
};

// Whether the backtracking engines count their steps for this pattern, so that they can hand a match to the
// non-backtracking one. Not where its shape alone bounds the steps, nor where there is nothing to hand it to. See LinearEngine.md.
bool needsBacktrackingBudget(const YarrPattern&, const SearchStrategy& = { });

} } // namespace JSC::Yarr
