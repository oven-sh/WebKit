/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/JSExportMacros.h>
#include <optional>
#include <wtf/ForbidHeapAllocation.h>
#include <wtf/Noncopyable.h>
#include <wtf/Vector.h>

namespace JSC {

class VM;

namespace DFG {
class SharedCode;
}

// How code that all VMs of a group run gets at something that each of them has. See "Shared code" in docs/ThreadsJIT.md.
struct VMRelativeAddress {
    JS_EXPORT_PRIVATE static std::optional<VMRelativeAddress> of(VM&, const void*);
    JS_EXPORT_PRIVATE static bool exists(VM&, const void*);

    // What VM::scratchBufferForSize() returns for shared code. Nothing is mapped there.
    static constexpr uintptr_t scratchBuffer = 0x00c5'0000'0000'0000;

    // Begin with this register or else with the VM, follow the pointers in the fields, and add the offset.
    std::optional<int8_t> base;
    Vector<int32_t, 3> fields;
    int32_t offset { 0 };
};

// A thread-local word with VMGroup::currentVM() in it, at the same distance from the thread register on every thread.
class CurrentVMSlot {
public:
    [[nodiscard]] static bool tryInitialize();
    static void set(VM*);
    JS_EXPORT_PRIVATE static int32_t offset();
};

// With threads, the AssemblyHelpers that are made in this scope emit the addresses of this VM as VMRelativeAddresses.
class SharedCodeScope {
    WTF_MAKE_NONCOPYABLE(SharedCodeScope);
    WTF_FORBID_HEAP_ALLOCATION_ALLOWING_PLACEMENT_NEW;
public:
    explicit SharedCodeScope(VM&, DFG::SharedCode* = nullptr);
    ~SharedCodeScope();

    JS_EXPORT_PRIVATE static VM* vm();
    static DFG::SharedCode* optimizedCode();
    // The code has something in it that only its own VM can use. Only optimized code may.
    JS_EXPORT_PRIVATE static void keepToOneVM();
    // A crossModifyingCodeFence(), if a scope has ended since this thread's last. So code is published behind its scope.
    static void willRunSharedCode();

private:
    VM& m_vm;
    DFG::SharedCode* m_optimizedCode;
    SharedCodeScope* m_outer { nullptr };
};

} // namespace JSC
