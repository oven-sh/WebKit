/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTIRProgram.h"
#include "AOTSharing.h"
#include <wtf/HashSet.h>
#include <wtf/Lock.h>

namespace JSC { namespace AOT { namespace Typed {

// The scan and Link run before the sharing analysis, so they assume what it will say. computeFacts() starts over if it says otherwise.
// See "What Link assumes of races" in docs/Threads.md.
class RaceAssumptions {
    WTF_MAKE_NONCOPYABLE(RaceAssumptions);
public:
    explicit RaceAssumptions(const BodyIndexTable& bodies)
        : m_bodies(bodies)
    {
    }

    // On any thread. The answers depend on earlier rounds alone, not on who has asked what in this one.
    bool assumeNoRace(FunctionID, std::span<const ValueID> operations);
    bool assumeMainThreadOnly(FunctionID);

    bool holdIn(const Facts&) const;
    void startOver(SharingFacts&&);

private:
    const BodyIndexTable& m_bodies;
    Vector<SharingFacts> m_earlierRounds;
    mutable Lock m_lock;
    HashSet<uint64_t, DefaultHash<uint64_t>, WTF::UnsignedWithZeroKeyHashTraits<uint64_t>> m_operations WTF_GUARDED_BY_LOCK(m_lock);
    BitVector m_functionsOfMainThread WTF_GUARDED_BY_LOCK(m_lock);
};

// Whether the caller may rely on none of the operations being Sharing::Shared. Ask last: a yes that turns out wrong costs another Link.
inline bool assumeNoRace(const Program& program, FunctionID function, std::span<const ValueID> operations)
{
    return !program.usesThreads || (program.raceAssumptions && program.raceAssumptions->assumeNoRace(function, operations));
}

inline bool assumeNoRace(const Program& program, FunctionID function, std::initializer_list<ValueID> operations)
{
    return assumeNoRace(program, function, std::span<const ValueID>(operations));
}

// The same for SharingFacts::mayRunOffMainThread().
inline bool assumeMainThreadOnly(const Program& program, FunctionID function)
{
    return !program.usesThreads || (program.raceAssumptions && program.raceAssumptions->assumeMainThreadOnly(function));
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
