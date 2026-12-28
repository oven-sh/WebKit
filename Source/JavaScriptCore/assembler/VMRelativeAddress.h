/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/JSExportMacros.h>
#include <optional>
#include <wtf/ForbidHeapAllocation.h>
#include <wtf/Noncopyable.h>

namespace JSC {

class VM;

// How code that all VMs of a group run gets at something that each of them has. See "Shared code" in docs/ThreadsJIT.md.
struct VMRelativeAddress {
    JS_EXPORT_PRIVATE static std::optional<VMRelativeAddress> of(VM&, const void*);
    JS_EXPORT_PRIVATE static bool exists(VM&, const void*);

    // If set, the VM has a pointer here, and the offset is from that.
    std::optional<int32_t> field;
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
    WTF_FORBID_HEAP_ALLOCATION;
public:
    explicit SharedCodeScope(VM&);
    ~SharedCodeScope();

    JS_EXPORT_PRIVATE static VM* vm();
    // A crossModifyingCodeFence(), if a scope has ended since this thread's last. So code is published behind its scope.
    static void willRunSharedCode();

private:
    VM* m_outer { nullptr };
};

} // namespace JSC
