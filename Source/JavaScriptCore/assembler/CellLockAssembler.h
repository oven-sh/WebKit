/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(ASSEMBLER) && (CPU(X86_64) || CPU(ARM64))

#include "OrderingAssembler.h"
#include "ThreadLocks.h"

// The lock of a cell, for generated code. docs/Threads.md says what may be done under it. The registers of one call must all
// differ. No other is changed but, on ARM64, the macro assembler's own.
namespace JSC::CellLockAssembler {

using RegisterID = MacroAssembler::RegisterID;

inline MacroAssembler::Address addressOfLock(RegisterID cell)
{
    return MacroAssembler::Address(cell, ThreadLocks::offsetOfWordInCell);
}

inline constexpr MacroAssembler::TrustedImm32 heldBit { ThreadLocks::heldBit };
inline constexpr MacroAssembler::TrustedImm32 sharedBit { ThreadLocks::sharedBit };
inline constexpr MacroAssembler::TrustedImm32 bothBits { ThreadLocks::heldBit | ThreadLocks::sharedBit };

// For a cell that can have no owner. Leaves the indexing byte, without the lock's bits, in `bits`. On x86-64 it is shortest with rax for that.
[[nodiscard]] inline MacroAssembler::JumpList tryLock(MacroAssembler& jit, RegisterID cell, RegisterID bits, RegisterID scratch)
{
    MacroAssembler::JumpList failed;
#if CPU(X86_64)
    jit.load8(addressOfLock(cell), bits);
    failed.append(jit.branchTest32(MacroAssembler::NonZero, bits, bothBits));
    jit.add32(heldBit, bits, scratch);
    failed.append(jit.branchAtomicStrongCAS8(MacroAssembler::Failure, bits, scratch, addressOfLock(cell)));
#else
    // The exclusive instructions take no offset, and the cell's header is the aligned word that has the byte.
    constexpr unsigned shift = 8 * ThreadLocks::offsetOfWordInCell;
    jit.loadLinkAcq64(MacroAssembler::Address(cell), bits);
    failed.append(jit.branchTest64(MacroAssembler::NonZero, bits, MacroAssembler::TrustedImm64(static_cast<int64_t>(bothBits.m_value) << shift)));
    jit.or64(MacroAssembler::TrustedImm64(static_cast<int64_t>(heldBit.m_value) << shift), bits);
    jit.storeCondRel64(bits, MacroAssembler::Address(cell), scratch);
    failed.append(jit.branchTest32(MacroAssembler::NonZero, scratch));
    jit.extractUnsignedBitfield64(bits, MacroAssembler::TrustedImm32(shift), MacroAssembler::TrustedImm32(std::countr_zero(ThreadLocks::heldBit)), bits);
    jit.storeFence();
#endif
    return failed;
}

inline void unlockWithoutBits(MacroAssembler& jit, RegisterID cell, RegisterID)
{
#if CPU(X86_64)
    jit.and8(MacroAssembler::TrustedImm32(~heldBit.m_value), addressOfLock(cell));
#else
    const RegisterID bits = jit.scratchRegister();
    jit.load8(addressOfLock(cell), bits);
    jit.and32(MacroAssembler::TrustedImm32(~heldBit.m_value), bits);
    Ordering::storeRelease8(jit, bits, addressOfLock(cell));
#endif
}

// Between the steps of a read without the lock.
inline void acquireFence([[maybe_unused]] MacroAssembler& jit)
{
#if CPU(ARM64)
    jit.acquireFence();
#endif
}

// After a load without the lock, and before the structure or the indexing byte is checked again.
[[nodiscard]] inline MacroAssembler::Jump branchIfLocked(MacroAssembler& jit, RegisterID cell, [[maybe_unused]] RegisterID scratch)
{
#if CPU(X86_64)
    return jit.branchTest8(MacroAssembler::NonZero, addressOfLock(cell), heldBit);
#else
    jit.acquireFence();
    jit.addPtr(MacroAssembler::TrustedImm32(ThreadLocks::offsetOfWordInCell), cell, scratch);
    jit.loadAcq8(MacroAssembler::Address(scratch), scratch);
    return jit.branchTest32(MacroAssembler::NonZero, scratch, heldBit);
#endif
}

// Ends a read without the lock. The value may have been made under the lock, so loads through it come after the header's.
[[nodiscard]] inline MacroAssembler::JumpList branchIfLockedOrStructureChanged(MacroAssembler& jit, RegisterID cell, RegisterID structureID, [[maybe_unused]] RegisterID value)
{
    MacroAssembler::JumpList failed;
#if CPU(X86_64)
    failed.append(jit.branchTest8(MacroAssembler::NonZero, addressOfLock(cell), heldBit));
    failed.append(jit.branch32(MacroAssembler::NotEqual, structureID, MacroAssembler::Address(cell)));
#else
    const RegisterID header = jit.getCachedMemoryTempRegisterIDAndInvalidate();
    jit.depend64(value, header);
    jit.load64(MacroAssembler::BaseIndex(cell, header, MacroAssembler::TimesOne), header);
    failed.append(jit.branchTest64(MacroAssembler::NonZero, header, MacroAssembler::TrustedImm64(static_cast<int64_t>(heldBit.m_value) << 8 * ThreadLocks::offsetOfWordInCell)));
    jit.xor32(structureID, header);
    failed.append(jit.branchTest32(MacroAssembler::NonZero, header));
    jit.add64(header, value);
#endif
    return failed;
}

// `slot` has ThreadLocks::slotOfMachineCode(). Leaves the indexing byte, without the lock's bits, in `bits`.
// unlockShared() has to follow even if it fails.
[[nodiscard]] inline MacroAssembler::Jump tryLockShared(MacroAssembler& jit, RegisterID cell, RegisterID slot, RegisterID bits)
{
    jit.addPtr(MacroAssembler::TrustedImm32(ThreadLocks::offsetOfWordInCell), cell, bits);
#if CPU(X86_64)
    jit.atomicXchg64(bits, MacroAssembler::Address(slot));
    jit.load8(addressOfLock(cell), bits);
#else
    jit.storeRel64(bits, MacroAssembler::Address(slot));
    jit.loadAcq8(MacroAssembler::Address(bits), bits);
#endif
    jit.xor32(sharedBit, bits);
    return jit.branchTest32(MacroAssembler::NonZero, bits, bothBits);
}

inline void unlockShared(MacroAssembler& jit, RegisterID slot)
{
#if CPU(X86_64)
    jit.store64(MacroAssembler::TrustedImm32(0), MacroAssembler::Address(slot));
#else
    jit.storeRel64(ARM64Registers::zr, MacroAssembler::Address(slot));
#endif
}

} // namespace JSC::CellLockAssembler

#endif
