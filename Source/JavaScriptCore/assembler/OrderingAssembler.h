/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(ASSEMBLER) && (CPU(X86_64) || CPU(ARM64))

#include "MacroAssembler.h"

// The order of two accesses, for generated code that other threads race with ("Memory order" in docs/Threads.md).
// On x86-64 each of these is the plain access, or nothing. A branch on a loaded value orders later stores, but no later load.
namespace JSC::Ordering {

using RegisterID = MacroAssembler::RegisterID;

// Load, then load. The cheapest is first.

// For the next instruction only, whose load then comes after the one that gave the value.
[[nodiscard]] inline MacroAssembler::Address behind([[maybe_unused]] MacroAssembler& jit, [[maybe_unused]] RegisterID loaded, MacroAssembler::Address address)
{
#if CPU(ARM64)
    const RegisterID base = jit.getCachedMemoryTempRegisterIDAndInvalidate();
    RELEASE_ASSERT(address.base != base && ARM64Assembler::canEncodeSImmOffset(address.offset));
    jit.m_assembler.eor<64>(base, loaded, loaded);
    jit.m_assembler.add<64>(base, address.base, base);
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
    jit.m_assembler.eor<64>(zero, loaded, loaded);
    jit.m_assembler.add<64>(pointer, pointer, zero);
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
    RELEASE_ASSERT(isUInt12(std::abs(address.offset)));
    jit.add64(MacroAssembler::TrustedImm32(address.offset), address.base, base);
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

// All earlier stores come before all later stores.
inline void fenceStores(MacroAssembler& jit)
{
    jit.storeFence();
}

// Compare-and-swap. It acquires and releases, but on ARM64 a later plain access can pass its store. `expected` is lost if it fails.
// MacroAssembler::atomicStrongCAS32() and its like need ARMv8.1.
template<unsigned bits> [[nodiscard]] MacroAssembler::Jump branchCompareAndSwap(MacroAssembler& jit, MacroAssembler::StatusCondition condition, RegisterID expected, RegisterID replacement, auto address)
{
    static_assert(bits == 32 || bits == 64);
#if CPU(ARM64)
    const RegisterID place = withoutOffset(jit, address).base;
    const RegisterID found = jit.scratchRegister();
    RELEASE_ASSERT(found != expected && found != replacement && found != place);
    MacroAssembler::Label retry = jit.label();
    jit.m_assembler.ldaxr<bits>(found, place);
    MacroAssembler::Jump differs = bits == 32 ? jit.branch32(MacroAssembler::NotEqual, found, expected) : jit.branch64(MacroAssembler::NotEqual, found, expected);
    jit.m_assembler.stlxr<bits>(found, replacement, place);
    jit.branchTest32(MacroAssembler::NonZero, found).linkTo(retry, &jit);
    if (condition == MacroAssembler::Failure)
        return differs;
    MacroAssembler::Jump isSwapped = jit.jump();
    differs.link(&jit);
    return isSwapped;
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

} // namespace JSC::Ordering

#endif
