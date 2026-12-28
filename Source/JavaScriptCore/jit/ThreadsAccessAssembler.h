/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(JIT)

#include "AssemblyHelpers.h"
#include "CellLockAssembler.h"

// Named properties for the JITs, as in "Named properties" of docs/Threads.md. The registers of one call must all differ, unless
// it says otherwise. The object is kept when an access fails.
namespace JSC::ThreadsAccess {

using Address = MacroAssembler::Address;
using JumpList = MacroAssembler::JumpList;

[[nodiscard]] inline JumpList validateProperty(AssemblyHelpers& jit, GPRReg object, GPRReg structureID, GPRReg value)
{
    JumpList failed = jit.branchIfEmpty(value);
    failed.append(CellLockAssembler::branchIfLockedOrStructureChanged(jit, object, structureID, value));
    return failed;
}

// For these two, structureID has been loaded from the object by load32(), and has the property at that offset.
[[nodiscard]] inline JumpList loadProperty(AssemblyHelpers& jit, GPRReg object, GPRReg structureID, PropertyOffset offset, GPRReg result)
{
    ASSERT(noOverlap(object, structureID, result));
    Ordering::makeDependent32(jit, object, structureID);
    if (!isInlineOffset(offset))
        jit.loadPtr(Address(object, JSObject::butterflyOffset()), result);
    jit.load64(Address(isInlineOffset(offset) ? object : result, offsetRelativeToBase(offset)), result);
    return validateProperty(jit, object, structureID, result);
}

// The offset is an indexRelativeToBase(), extended to 64 bits.
[[nodiscard]] inline JumpList loadPropertyWithEncodedOffset(AssemblyHelpers& jit, GPRReg object, GPRReg structureID, GPRReg encodedOffset, GPRReg result)
{
    ASSERT(noOverlap(object, structureID, encodedOffset, result));
    Ordering::makeDependent32(jit, object, structureID);
    jit.loadPropertyWithEncodedOffset(object, encodedOffset, result);
    return validateProperty(jit, object, structureID, result);
}

// Between its construction and end() the object has the given structure, and the code may store its properties, its butterfly and
// its structure. That code makes no call and keeps `object` and `state`. The write barrier comes after end().
class Write {
    WTF_MAKE_NONCOPYABLE(Write);
public:
    // The structure ID is in a register, an immediate or at an address. On x86-64 this is shortest with rax for `state`.
    Write(AssemblyHelpers& jit, GPRReg object, auto structureID, GPRReg state, GPRReg scratch)
        : m_jit(jit)
        , m_object(object)
        , m_state(state)
    {
        ASSERT(noOverlap(object, state, scratch));
        if constexpr (std::is_same_v<decltype(structureID), GPRReg>)
            ASSERT(noOverlap(structureID, state, scratch));
        if constexpr (std::is_same_v<decltype(structureID), Address>)
            ASSERT(noOverlap(structureID.base, state, scratch));
        m_didNotBegin = CellLockAssembler::tryLock(jit, object, state, scratch);
        jit.load32(Address(object, JSCell::structureIDOffset()), scratch);
        giveUp(jit.branch32(MacroAssembler::NotEqual, scratch, structureID));
    }

    // Only before the first store.
    void giveUp(const JumpList& jumps) { m_gaveUp.append(jumps); }

    void storeStructureID(GPRReg structureID) { Ordering::storeRelease32(m_jit, structureID, Address(m_object, JSCell::structureIDOffset())); }

    void end() { Ordering::storeRelease8(m_jit, m_state, CellLockAssembler::addressOfLock(m_object)); }

    // Goes behind a jump or a return. Falls through, with the object unchanged.
    void linkFailures()
    {
        m_gaveUp.link(&m_jit);
        end();
        m_didNotBegin.link(&m_jit);
    }

private:
    AssemblyHelpers& m_jit;
    GPRReg m_object;
    GPRReg m_state;
    JumpList m_didNotBegin;
    JumpList m_gaveUp;
};

} // namespace JSC::ThreadsAccess

#endif
