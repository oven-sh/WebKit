/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTRaceAssumptions.h"

#if ENABLE(AOT)

#include "AOTFacts.h"

namespace JSC { namespace AOT { namespace Typed {

static bool refutesNoRace(const SharingFacts& sharing, FunctionID function, const BodyIndex& body, ValueID operation)
{
    return !sharing.isNeverCalled(function) && sharing.ofOperation(function, body, operation) == Sharing::Shared;
}

static bool refutesMainThreadOnly(const SharingFacts& sharing, FunctionID function)
{
    return !sharing.isNeverCalled(function) && sharing.mayRunOffMainThread(function);
}

bool RaceAssumptions::assumeNoRace(FunctionID function, std::span<const ValueID> operations)
{
    const BodyIndex* body = m_bodies.find(function);
    auto isKnownToRace = [&](ValueID operation) {
        return !operation || std::ranges::any_of(m_earlierRounds, [&](const SharingFacts& sharing) { return refutesNoRace(sharing, function, *body, operation); });
    };
    if (!body || std::ranges::any_of(operations, isKnownToRace))
        return false;
    Locker locker { m_lock };
    for (ValueID operation : operations)
        m_operations.add(static_cast<uint64_t>(function.index()) << 32 | operation.index());
    return true;
}

bool RaceAssumptions::assumeMainThreadOnly(FunctionID function)
{
    if (std::ranges::any_of(m_earlierRounds, [&](const SharingFacts& sharing) { return refutesMainThreadOnly(sharing, function); }))
        return false;
    Locker locker { m_lock };
    m_functionsOfMainThread.set(function.index());
    return true;
}

// The scan also reads the functions that never run, of which the analysis says the worst.
bool RaceAssumptions::holdIn(const Facts& facts) const
{
    Locker locker { m_lock };
    for (uint64_t word : m_operations) {
        FunctionID function(static_cast<uint32_t>(word >> 32));
        if (facts.mayBeReached(function) && refutesNoRace(facts.sharing(), function, m_bodies.at(function), ValueID(static_cast<uint32_t>(word))))
            return false;
    }
    for (size_t index : m_functionsOfMainThread) {
        FunctionID function(static_cast<uint32_t>(index));
        if (facts.mayBeReached(function) && refutesMainThreadOnly(facts.sharing(), function))
            return false;
    }
    return true;
}

void RaceAssumptions::startOver(SharingFacts&& sharing)
{
    m_earlierRounds.append(WTF::move(sharing));
    Locker locker { m_lock };
    m_operations.clear();
    m_functionsOfMainThread.clearAll();
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
