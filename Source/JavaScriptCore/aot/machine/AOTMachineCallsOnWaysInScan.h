/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTMachineLiveness.h"
#include <algorithm>

#include "TargetCPUBegin.h"

namespace JSC { namespace AOT { namespace Machine { namespace ON_TARGET_CPU {

inline void BackwardScan::noteWaysOnFrom(const Block* block, Position end)
{
    ArenaVector<Position>& ends = m_liveness.m_endsOfWhatWaysLeadTo;
    for (const Edge& edge : block->successors())
        end = std::max(end, ends[edge.block()->index()]);
    ends[block->index()] = end;
}

} } } } // namespace JSC::AOT::Machine::ON_TARGET_CPU

#include "TargetCPUEnd.h"

#endif // ENABLE(AOT)
