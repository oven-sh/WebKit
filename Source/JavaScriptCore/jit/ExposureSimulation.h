/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "Options.h"

namespace JSC {

// The bits of Options::simulateExposure(). See docs/Exposure.md.
enum class ExposureSimulation : unsigned {
    OrdinaryHeap = 1 << 0,
    TestsStores = 1 << 1,
    TestsReadsOfElements = 1 << 2,
    TestsNamedReads = 1 << 3,
    PatchesInvalidationPoints = 1 << 4,
    PollsKeepFacts = 1 << 5,
    ArrayIntrinsics = 1 << 6,
    NoPolls = 1 << 7,
    NoCellLocks = 1 << 8,
    OrdinaryCaches = 1 << 9,
    LoadsInAnyOrder = 1 << 10,
    PlainWrites = 1 << 11,
    TestsOwner = 1 << 12,
    TestsStoredValues = 1 << 13,
    SitesGiveUp = 1 << 14,
    NothingIsLocalInDFG = 1 << 15,
    NothingIsLocalInFTL = 1 << 16,
    TestsSingleReads = 1 << 17,
};

inline bool simulates(ExposureSimulation bit) { return Options::simulateExposure() & static_cast<unsigned>(bit); }

} // namespace JSC
