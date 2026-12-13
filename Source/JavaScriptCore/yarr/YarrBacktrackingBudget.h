/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

namespace JSC { namespace Yarr {

struct YarrPattern;

// Whether the backtracking engines count their steps for this pattern, so that they can hand a match to the
// non-backtracking one. Not where its shape alone bounds the steps, nor where there is nothing to hand it to. See LinearEngine.md.
bool needsBacktrackingBudget(const YarrPattern&);

} } // namespace JSC::Yarr
