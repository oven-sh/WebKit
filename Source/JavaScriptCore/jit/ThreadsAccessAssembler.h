/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(JIT)

#include "AssemblyHelpers.h"
#include "CellLockAssembler.h"
#include "ExposureSimulation.h"
#include "JITThunks.h"
#include "PolyProtoAccessChain.h"

// Named properties for the JITs, as in "Named properties" of docs/Threads.md. The registers of one call must all differ, unless
// it says otherwise. The object is kept when an access fails.
namespace JSC::ThreadsAccess {

using Address = MacroAssembler::Address;
using JumpList = MacroAssembler::JumpList;

[[nodiscard]] inline JumpList validateProperty(AssemblyHelpers& jit, GPRReg object, GPRReg structureID, GPRReg value)
{
    if (simulates(ExposureSimulation::OrdinaryCaches))
        return { };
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

// Jumps unless the object of that PolyProtoAccessChain::Prototype has its structure. The two results can be in one register.
[[nodiscard]] inline MacroAssembler::Jump checkPrototype(AssemblyHelpers& jit, Address prototype, GPRReg object, GPRReg structureID)
{
    ASSERT(prototype.base != object && prototype.base != structureID);
    jit.loadPtr(prototype.withOffset(OBJECT_OFFSETOF(PolyProtoAccessChain::Prototype, object)), object);
    jit.load32(Address(object, JSCell::structureIDOffset()), structureID);
    return jit.branch32(MacroAssembler::NotEqual, structureID, prototype.withOffset(OBJECT_OFFSETOF(PolyProtoAccessChain::Prototype, structureID)));
}

// "Writes" in docs/ThreadsJIT.md. A thread is in one at a time, and meanwhile does not allocate, poll, call, or change the indexing byte.
enum class WriteMode : uint8_t {
    Exclusive, // As under a CellLocker, except that readers without a lock do not see it.
    Shared, // As under a SharedCellLocker.
};
enum class RunsBarrier : bool { No, Yes };

// Has to be generated behind a jump or a return. It changes only the macro assembler's own registers.
class [[nodiscard]] SlowPath {
public:
    SlowPath(MacroAssembler& jit, MacroAssembler::Jump from, CommonJITThunkID thunk)
        : m_from(from)
        , m_to(jit.label())
        , m_thunk(thunk)
    {
    }

    void generate(MacroAssembler&) const;

private:
    MacroAssembler::Jump m_from;
    MacroAssembler::Label m_to;
    CommonJITThunkID m_thunk;
};

// It cannot fail. Whatever was known of the cell has to be tested again behind it.
SlowPath beginWrite(MacroAssembler&, GPRReg vm, GPRReg cell, GPRReg scratch, WriteMode = WriteMode::Exclusive);
SlowPath endWrite(MacroAssembler&, GPRReg vm, RunsBarrier);
// Shorter and slower. It runs the barrier.
void endWriteOnRarePath(MacroAssembler&);

// Between its construction and end() the object has the given structure, and the code may store its properties, its butterfly and
// its structure. That code makes no call and keeps `object` and `state`. The write barrier comes after end().
class Write {
    WTF_MAKE_NONCOPYABLE(Write);
public:
    // The structure ID is in a register, an immediate or at an address.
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
        if (simulates(ExposureSimulation::OrdinaryCaches))
            giveUp(jit.branch8(MacroAssembler::Equal, Address(object, JSCell::cellStateOffset()), MacroAssembler::TrustedImm32(0x7f)));
        else {
            jit.loadCurrentVM(state);
            m_slowPaths.append(beginWrite(jit, state, object, scratch));
        }
        jit.load32(Address(object, JSCell::structureIDOffset()), scratch);
        giveUp(jit.branch32(MacroAssembler::NotEqual, scratch, structureID));
        // A section has no fence, and the value may be a cell that this thread has just made.
        Ordering::fenceStores(jit);
    }

    // Only before the first store.
    void giveUp(const JumpList& jumps) { m_gaveUp.append(jumps); }

    void storeStructureID(GPRReg structureID) { Ordering::storeRelease32(m_jit, structureID, Address(m_object, JSCell::structureIDOffset())); }

    void end()
    {
        if (!simulates(ExposureSimulation::OrdinaryCaches))
            m_slowPaths.append(endWrite(m_jit, m_state, RunsBarrier::No));
    }

    // Goes behind a jump or a return. Falls through, with the object unchanged.
    void linkFailures()
    {
        for (auto& slowPath : m_slowPaths)
            slowPath.generate(m_jit);
        m_gaveUp.link(&m_jit);
        endWriteOnRarePath(m_jit);
    }

private:
    AssemblyHelpers& m_jit;
    GPRReg m_object;
    GPRReg m_state;
    Vector<SlowPath, 2> m_slowPaths;
    JumpList m_gaveUp;
};

} // namespace JSC::ThreadsAccess

#endif
