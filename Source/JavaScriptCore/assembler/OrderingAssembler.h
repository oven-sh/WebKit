/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(ASSEMBLER) && (CPU(X86_64) || CPU(ARM64))

#include "MacroAssembler.h"
#include "ThreadLocks.h"

// The order of two accesses, for generated code that other threads race with ("Memory order" in docs/Threads.md).
// On x86-64 each of these is the plain access, or nothing, except under "Store, then load". A branch on a loaded value orders later stores, but no later load.
namespace JSC::Ordering {

using RegisterID = MacroAssembler::RegisterID;

// Load, then load. The cheapest is first.

// For the next instruction only, whose load then comes after the one that gave the value.
[[nodiscard]] inline MacroAssembler::Address behind([[maybe_unused]] MacroAssembler& jit, [[maybe_unused]] RegisterID loaded, MacroAssembler::Address address)
{
#if CPU(ARM64)
    const RegisterID base = jit.getCachedMemoryTempRegisterIDAndInvalidate();
    RELEASE_ASSERT(address.base != base && ARM64Assembler::canEncodeSImmOffset(address.offset));
    jit.depend64(loaded, base);
    jit.add64(address.base, base);
    address.base = base;
#endif
    return address;
}

// All later loads through the pointer, and through what they give, come after the load that gave the value. No register ends up changed.
inline void makeDependent([[maybe_unused]] MacroAssembler& jit, RegisterID pointer, RegisterID loaded)
{
    RELEASE_ASSERT(pointer != loaded);
#if CPU(ARM64)
    const RegisterID zero = jit.getCachedMemoryTempRegisterIDAndInvalidate();
    jit.depend64(loaded, zero);
    jit.add64(zero, pointer);
#endif
}

// These two take one instruction, for a value whose upper half is zero.
[[nodiscard]] inline MacroAssembler::Address behind32([[maybe_unused]] MacroAssembler& jit, [[maybe_unused]] RegisterID loaded, MacroAssembler::Address address)
{
#if CPU(ARM64)
    const RegisterID base = jit.getCachedMemoryTempRegisterIDAndInvalidate();
    RELEASE_ASSERT(ARM64Assembler::canEncodeSImmOffset(address.offset));
    jit.addUnsignedRightShift64(address.base, loaded, MacroAssembler::TrustedImm32(32), base);
    address.base = base;
#endif
    return address;
}

inline void makeDependent32([[maybe_unused]] MacroAssembler& jit, [[maybe_unused]] RegisterID pointer, [[maybe_unused]] RegisterID loaded)
{
#if CPU(ARM64)
    jit.addUnsignedRightShift64(pointer, loaded, MacroAssembler::TrustedImm32(32), pointer);
#endif
}

// For four bytes whose value has not been kept. A second load of them finds nothing older than the first.
inline void makeDependent32([[maybe_unused]] MacroAssembler& jit, [[maybe_unused]] RegisterID pointer, [[maybe_unused]] MacroAssembler::Address loadedFrom)
{
#if CPU(ARM64)
    const RegisterID loaded = jit.getCachedMemoryTempRegisterIDAndInvalidate();
    jit.load32(loadedFrom, loaded);
    makeDependent32(jit, pointer, loaded);
#endif
}

// branch32(), after which the pointer depends on what it has loaded, unless it jumps.
[[nodiscard]] inline MacroAssembler::Jump branch32AndMakeDependent(MacroAssembler& jit, MacroAssembler::RelationalCondition condition, RegisterID left, MacroAssembler::Address right, [[maybe_unused]] RegisterID pointer)
{
#if CPU(ARM64)
    const RegisterID loaded = jit.getCachedMemoryTempRegisterIDAndInvalidate();
    jit.load32(right, loaded);
    MacroAssembler::Jump jump = jit.branch32(condition, left, loaded);
    makeDependent32(jit, pointer, loaded);
    return jump;
#else
    return jit.branch32(condition, left, right);
#endif
}

// For a byte that was loaded behind the value on which its address has since been made to depend. On x86-64 that load stands.
inline void loadAgain8(MacroAssembler& jit, MacroAssembler::Address address, RegisterID loaded)
{
    if (hasWeakMemoryOrder)
        jit.load8(address, loaded);
}

// A zero that depends on the load that gave the value. On x86-64 it is only a zero.
inline void zeroThatDepends(MacroAssembler& jit, [[maybe_unused]] RegisterID loaded, RegisterID zero)
{
#if CPU(ARM64)
    jit.depend64(loaded, zero);
#else
    jit.move(MacroAssembler::TrustedImm32(0), zero);
#endif
}

// All earlier loads come before all later loads and stores. MacroAssembler::loadFence() is a full barrier on ARM64.
inline void fenceLoads([[maybe_unused]] MacroAssembler& jit)
{
#if CPU(ARM64)
    jit.acquireFence();
#endif
}

// Store, then store.

#if CPU(ARM64)
inline MacroAssembler::Address withoutOffset(MacroAssembler& jit, MacroAssembler::Address address)
{
    if (!address.offset)
        return address;
    const RegisterID base = jit.getCachedMemoryTempRegisterIDAndInvalidate();
    if (isUInt12(std::abs(address.offset)))
        jit.add64(MacroAssembler::TrustedImm32(address.offset), address.base, base);
    else {
        jit.move(MacroAssembler::TrustedImm64(address.offset), base);
        jit.add64(address.base, base);
    }
    return MacroAssembler::Address(base);
}

inline MacroAssembler::Address withoutOffset(MacroAssembler& jit, MacroAssembler::BaseIndex address)
{
    const RegisterID base = jit.getCachedMemoryTempRegisterIDAndInvalidate();
    RELEASE_ASSERT(isUInt12(std::abs(address.offset)));
    jit.getEffectiveAddress(address, base);
    return MacroAssembler::Address(base);
}
#endif

// This store comes after all earlier loads and stores. Later stores can still pass it.
inline void storeRelease8(MacroAssembler& jit, RegisterID value, auto address)
{
#if CPU(ARM64)
    jit.storeRel8(value, withoutOffset(jit, address));
#else
    jit.store8(value, address);
#endif
}

inline void storeRelease32(MacroAssembler& jit, RegisterID value, auto address)
{
#if CPU(ARM64)
    jit.storeRel32(value, withoutOffset(jit, address));
#else
    jit.store32(value, address);
#endif
}

inline void storeRelease64(MacroAssembler& jit, RegisterID value, auto address)
{
#if CPU(ARM64)
    jit.storeRel64(value, withoutOffset(jit, address));
#else
    jit.store64(value, address);
#endif
}

inline void storeZeroRelease8(MacroAssembler& jit, auto address)
{
#if CPU(ARM64)
    storeRelease8(jit, ARM64Registers::zr, address);
#else
    jit.store8(MacroAssembler::TrustedImm32(0), address);
#endif
}

inline void storeZeroRelease64(MacroAssembler& jit, auto address)
{
#if CPU(ARM64)
    storeRelease64(jit, ARM64Registers::zr, address);
#else
    jit.store64(MacroAssembler::TrustedImm32(0), address);
#endif
}

// All earlier stores come before all later stores.
inline void fenceStores(MacroAssembler& jit)
{
    jit.storeFence();
}

// Store, then load.

// It may change the flags.
inline void fenceFully(MacroAssembler& jit)
{
#if CPU(X86_64)
    // In a stub memoryFence() would write the return address, which holds up the return. This changes no value, so it needs no red zone.
    constexpr int32_t cacheLineBelow = -64;
    jit.atomicOr32(MacroAssembler::TrustedImm32(0), MacroAssembler::Address(MacroAssembler::stackPointerRegister, cacheLineBelow));
#else
    jit.memoryFence();
#endif
}

inline void store64ThenLoad8SignedExtendTo32(MacroAssembler& jit, RegisterID value, MacroAssembler::Address stored, MacroAssembler::Address loaded, RegisterID result)
{
#if CPU(ARM64)
    storeRelease64(jit, value, stored);
    jit.loadAcq8SignedExtendTo32(withoutOffset(jit, loaded), result);
#else
    jit.move(value, result);
    jit.atomicXchg64(result, stored);
    jit.load8SignedExtendTo32(loaded, result);
#endif
}

#if CPU(ARM64)
// Only in compiled code of a program with threads: it reads a word of the instance. It changes no flag, and no other register.
[[nodiscard]] MacroAssembler::Jump branchIfProcessorHasLSE(MacroAssembler&, RegisterID scratch);

// A store-exclusive fails whenever another core has stored to its cache line, so a thread that keeps doing that can hold a loop around one up
// for as long as it likes. The instructions of ARMv8.1 cannot fail in that way. Such a loop is left only for processors that lack them.
void withLSEOrElse(MacroAssembler& jit, RegisterID scratch, NOESCAPE const Invocable<void()> auto& emitInstruction, NOESCAPE const Invocable<void()> auto& emitLoop)
{
    if (jit.supportsLSE())
        return emitInstruction();
    MacroAssembler::Jump hasLSE = branchIfProcessorHasLSE(jit, scratch);
    emitLoop();
    MacroAssembler::Jump done = jit.jump();
    hasLSE.link(&jit);
    jit.assumingLSE(emitInstruction);
    done.link(&jit);
}
#endif

// A compare-and-swap that orders nothing.
inline void store8IfZero(MacroAssembler& jit, MacroAssembler::TrustedImm32 value, MacroAssembler::Address address, RegisterID found, RegisterID replacement)
{
#if CPU(ARM64)
    address = withoutOffset(jit, address);
    jit.move(value, replacement);
    withLSEOrElse(jit, found, [&] {
        jit.move(MacroAssembler::TrustedImm32(0), found);
        jit.m_assembler.cas<8>(found, replacement, address.base);
    }, [&] {
        MacroAssembler::Label retry = jit.label();
        jit.loadLink8(address, found);
        MacroAssembler::Jump differs = jit.branchTest32(MacroAssembler::NonZero, found);
        jit.storeCond8(replacement, address, found);
        jit.branchTest32(MacroAssembler::NonZero, found).linkTo(retry, &jit);
        differs.link(&jit);
    });
#else
    jit.move(MacroAssembler::TrustedImm32(0), found);
    jit.move(value, replacement);
    jit.atomicStrongCAS8(found, replacement, address);
#endif
}

// Compare-and-swap. It acquires and releases, but on ARM64 a later plain access can pass its store. `expected` is lost if it fails.
// Behind it the flags say Equal if it has swapped, and NotEqual if not.
template<unsigned bits> [[nodiscard]] MacroAssembler::Jump branchCompareAndSwap(MacroAssembler& jit, MacroAssembler::StatusCondition condition, RegisterID expected, RegisterID replacement, auto address)
{
    static_assert(bits == 32 || bits == 64 || (bits == 8 && isARM64()));
#if CPU(ARM64)
    const RegisterID place = withoutOffset(jit, address).base;
    const RegisterID found = jit.scratchRegister();
    RELEASE_ASSERT(found != expected && found != replacement && found != place);
    auto compare = [&] { jit.m_assembler.cmp<bits == 64 ? 64 : 32>(found, expected); };
    withLSEOrElse(jit, found, [&] {
        jit.move(expected, found);
        jit.m_assembler.casal<bits>(found, replacement, place);
        compare();
    }, [&] {
        MacroAssembler::Label retry = jit.label();
        jit.m_assembler.ldaxr<bits>(found, place);
        compare();
        MacroAssembler::Jump differs = jit.branchOnFlags(MacroAssembler::NotEqual);
        jit.m_assembler.stlxr<bits>(found, replacement, place);
        jit.branchTest32(MacroAssembler::NonZero, found).linkTo(retry, &jit);
        differs.link(&jit);
    });
    return jit.branchOnFlags(condition == MacroAssembler::Failure ? MacroAssembler::NotEqual : MacroAssembler::Equal);
#else
    return bits == 32 ? jit.branchAtomicStrongCAS32(condition, expected, replacement, address) : jit.branchAtomicStrongCAS64(condition, expected, replacement, address);
#endif
}

inline void compareAndSwap32(MacroAssembler& jit, RegisterID expected, RegisterID replacement, MacroAssembler::Address address)
{
#if CPU(ARM64)
    branchCompareAndSwap<32>(jit, MacroAssembler::Failure, expected, replacement, address).link(&jit);
#else
    jit.atomicStrongCAS32(expected, replacement, address);
#endif
}

// Replaces the 16 bytes at `base` if their first word is `expectedFirst`. Their second word is compared too, with what was there a moment before.
// No register changes but, on ARM64, the macro assembler's own. There it makes one attempt, which can fail though nothing differs.
[[nodiscard]] inline MacroAssembler::JumpList tryCompareAndSwapPair(MacroAssembler& jit, RegisterID base, RegisterID expectedFirst, RegisterID first, RegisterID second)
{
#if CPU(ARM64)
    const RegisterID found = jit.getCachedDataTempRegisterIDAndInvalidate();
    const RegisterID secondFound = jit.getCachedMemoryTempRegisterIDAndInvalidate();
    RELEASE_ASSERT(base != found && base != secondFound);
    jit.loadLinkAcqPair64(MacroAssembler::Address(base), found, secondFound);
    MacroAssembler::JumpList failed = jit.branch64(MacroAssembler::NotEqual, found, expectedFirst);
    jit.storeCondRelPair64(first, second, MacroAssembler::Address(base), found);
    failed.append(jit.branchTest32(MacroAssembler::NonZero, found));
    return failed;
#else
    using namespace X86Registers;
    // The instruction takes these registers, so their values wait on the stack.
    for (RegisterID saved : { eax, ebx, ecx, edx, esi })
        jit.push(saved);
    for (RegisterID moved : { base, expectedFirst, first, second })
        jit.push(moved);
    for (RegisterID taken : { ecx, ebx, eax, esi })
        jit.pop(taken);
    jit.load64(MacroAssembler::Address(esi, sizeof(uint64_t)), edx);
    jit.m_assembler.lock();
    jit.m_assembler.cmpxchg16b_m(0, esi);
    for (RegisterID saved : { esi, edx, ecx, ebx, eax })
        jit.pop(saved);
    return jit.branchOnFlags(MacroAssembler::NotEqual);
#endif
}

} // namespace JSC::Ordering

#endif
