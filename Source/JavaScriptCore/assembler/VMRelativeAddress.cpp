/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "VMRelativeAddress.h"

#include "DFGSharedCode.h"
#include "HasOwnPropertyCache.h"
#include "MicrotaskCall.h"
#include "ShadowChicken.h"
#include "ThreadsEnabled.h"
#include "VM.h"
#include "VMGroup.h"

#if OS(WINDOWS)
#include <windows.h>
#else
#include <pthread.h>
#endif

#if OS(ANDROID)
#include <android/api-level.h>
#endif

namespace JSC {

std::optional<VMRelativeAddress> VMRelativeAddress::of(VM& vm, const void* pointer)
{
    auto distance = [](const void* from, const void* to) {
        return std::bit_cast<uintptr_t>(to) - std::bit_cast<uintptr_t>(from);
    };
    if (distance(&vm, pointer) < sizeof(VM))
        return VMRelativeAddress { std::nullopt, { }, static_cast<int32_t>(distance(&vm, pointer)) };
    // The same code would come out differently if the root compiled it.
    RELEASE_ASSERT(distance(&vm.rootVM(), pointer) >= sizeof(VM));

    auto isIn = [&](const auto* object) {
        return object && distance(object, pointer) < sizeof(*object);
    };
    if (isIn(vm.groupMember()) || isIn(vm.groupMember()->realmState.get()))
        SharedCodeScope::keepToOneVM();

#if ENABLE(DFG_JIT)
    if (auto* code = SharedCodeScope::optimizedCode()) {
        if (auto address = code->addressOf(pointer))
            return address;
        code->usesHasOwnPropertyCache |= isIn(vm.hasOwnPropertyCache());
    }
#endif

    std::optional<VMRelativeAddress> result;
    auto lookIn = [&](const auto& field, const void* object, size_t size) {
        static_assert(sizeof(field) == sizeof(void*));
        if (object && distance(object, pointer) < size)
            result = { std::nullopt, { static_cast<int32_t>(distance(&vm, std::addressof(field))) }, static_cast<int32_t>(distance(object, pointer)) };
    };
    // A VM has made these before it runs code that uses them.
    lookIn(vm.m_hasOwnPropertyCache, vm.hasOwnPropertyCache(), sizeof(HasOwnPropertyCache));
    lookIn(vm.m_syncResumeCallCache, &vm.syncResumeCallCache(), sizeof(MicrotaskCallCache));
    lookIn(vm.m_shadowChicken, vm.shadowChicken(), sizeof(ShadowChicken));
    lookIn(vm.m_scratchBufferOfSharedCode, std::bit_cast<const void*>(scratchBuffer), std::numeric_limits<int32_t>::max());
    return result;
}

NEVER_INLINE bool VMRelativeAddress::exists(VM& vm, const void* pointer)
{
    return !!of(vm, pointer);
}

static constinit thread_local SharedCodeScope* s_innermostSharedCodeScope;
static std::atomic<uint64_t> s_versionOfSharedCode;
static constinit thread_local uint64_t s_fencedVersionOfSharedCode;

SharedCodeScope::SharedCodeScope(VM& vm, DFG::SharedCode* optimizedCode)
    : m_vm(vm)
    , m_optimizedCode(optimizedCode)
{
    if (threadsUseJIT()) [[unlikely]]
        m_outer = std::exchange(s_innermostSharedCodeScope, this);
}

SharedCodeScope::~SharedCodeScope()
{
    if (!threadsUseJIT()) [[likely]]
        return;
    s_innermostSharedCodeScope = m_outer;
    s_versionOfSharedCode.fetch_add(1, std::memory_order_release);
}

void SharedCodeScope::willRunSharedCode()
{
    uint64_t version = s_versionOfSharedCode.load(std::memory_order_acquire);
    if (std::exchange(s_fencedVersionOfSharedCode, version) != version)
        WTF::crossModifyingCodeFence();
}

VM* SharedCodeScope::vm()
{
    return s_innermostSharedCodeScope ? &s_innermostSharedCodeScope->m_vm : nullptr;
}

DFG::SharedCode* SharedCodeScope::optimizedCode()
{
    return s_innermostSharedCodeScope ? s_innermostSharedCodeScope->m_optimizedCode : nullptr;
}

void SharedCodeScope::keepToOneVM()
{
    RELEASE_ASSERT(optimizedCode() || !vm());
#if ENABLE(DFG_JIT)
    if (auto* code = optimizedCode())
        code->keepToOneVM();
#endif
}

static int32_t s_offsetOfCurrentVMSlot;

int32_t CurrentVMSlot::offset()
{
    ASSERT(threadsUseJIT());
    return s_offsetOfCurrentVMSlot;
}

// As MacroAssembler::loadCurrentVM() does.
static uintptr_t loadFromThreadRegister(intptr_t offset)
{
    uintptr_t result = 0;
#if CPU(X86_64) && (OS(DARWIN) || OS(WINDOWS))
    asm volatile("movq %%gs:(%1), %0" : "=r"(result) : "r"(offset) : "memory");
#elif CPU(X86_64)
    asm volatile("movq %%fs:(%1), %0" : "=r"(result) : "r"(offset) : "memory");
#elif CPU(ARM64) && OS(WINDOWS)
    asm volatile("ldr %0, [x18, %1]" : "=r"(result) : "r"(offset) : "memory");
#elif CPU(ARM64) && OS(DARWIN)
    asm volatile("mrs %0, tpidrro_el0\n and %0, %0, #-8\n ldr %0, [%0, %1]" : "=&r"(result) : "r"(offset) : "memory");
#elif CPU(ARM64)
    asm volatile("mrs %0, tpidr_el0\n ldr %0, [%0, %1]" : "=&r"(result) : "r"(offset) : "memory");
#else
    UNUSED_PARAM(offset);
#endif
    return result;
}

#if OS(WINDOWS)
static DWORD s_keyOfCurrentVMSlot;
#elif OS(DARWIN) || OS(ANDROID)
static pthread_key_t s_keyOfCurrentVMSlot;
#else
[[gnu::tls_model("initial-exec")]] static constinit thread_local VM* volatile s_currentVMSlot;
#endif

void CurrentVMSlot::set(VM* vm)
{
#if OS(WINDOWS)
    TlsSetValue(s_keyOfCurrentVMSlot, vm);
#elif OS(DARWIN) || OS(ANDROID)
    pthread_setspecific(s_keyOfCurrentVMSlot, vm);
#else
    s_currentVMSlot = vm;
#endif
}

bool CurrentVMSlot::tryInitialize()
{
    intptr_t offset = 0;
    unsigned wordsToSearch = 1;
#if OS(WINDOWS)
    constexpr intptr_t offsetOfTlsSlotsInTEB = 0x1480;
    s_keyOfCurrentVMSlot = TlsAlloc();
    if (s_keyOfCurrentVMSlot >= TLS_MINIMUM_AVAILABLE)
        return false;
    offset = offsetOfTlsSlotsInTEB + s_keyOfCurrentVMSlot * sizeof(void*);
#elif OS(DARWIN)
    if (pthread_key_create(&s_keyOfCurrentVMSlot, nullptr))
        return false;
    offset = s_keyOfCurrentVMSlot * sizeof(void*);
#elif OS(ANDROID)
    // thread_local is emulated. The values of keys follow the fixed slots, or since Android 10 begin what TLS_SLOT_BIONIC_TLS points to.
    if (pthread_key_create(&s_keyOfCurrentVMSlot, nullptr))
        return false;
    if (android_get_device_api_level() >= 29)
        offset = loadFromThreadRegister(isARM64() ? -8 : 72) - std::bit_cast<uintptr_t>(__builtin_thread_pointer());
    wordsToSearch = 2 * PTHREAD_KEYS_MAX + 16;
#else
    offset = std::bit_cast<intptr_t>(&s_currentVMSlot) - std::bit_cast<intptr_t>(__builtin_thread_pointer());
#endif

    auto mark = std::bit_cast<uintptr_t>(&s_offsetOfCurrentVMSlot);
    set(std::bit_cast<VM*>(mark));
    for (; wordsToSearch && loadFromThreadRegister(offset) != mark; --wordsToSearch)
        offset += sizeof(void*);
    set(nullptr);
    s_offsetOfCurrentVMSlot = offset;
    // What ARM64 can add without a second register.
    return wordsToSearch && std::abs(offset) < 1 << 24;
}

} // namespace JSC
