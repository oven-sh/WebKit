/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include <array>
#include <bit>
#include <optional>
#include <span>
#include <wtf/StackBounds.h>

namespace JSC {

class CallFrame;

namespace AOT {

// On Windows on x64 the frame pointer of native code points at its variables. Each module says where the frames of its functions end.
// https://learn.microsoft.com/en-us/cpp/build/exception-handling-x64
struct UnwindTable {
    struct Function {
        uint32_t begin;
        uint32_t end;
        uint32_t unwindInfo;
    };
    struct Section {
        static constexpr uint32_t isReadable = 0x40000000;

        std::array<char, 8> name;
        uint32_t size;
        uint32_t begin;
        std::array<uint32_t, 5> placeInFile;
        uint32_t characteristics;
    };

    bool contains(const void* pc) const { return std::bit_cast<uintptr_t>(pc) - std::bit_cast<uintptr_t>(module.data()) < module.size(); }
    // What was cut out of a program is still in its table.
    JS_EXPORT_PRIVATE bool canRead(uint32_t offset, size_t) const;
    JS_EXPORT_PRIVATE const Function* findFunction(const void* pc) const;
    std::span<const uint8_t> codeOf(const Function& function) const { return module.subspan(function.begin, function.end - function.begin); }

    std::span<const uint8_t> module;
    std::span<const Section> sections;
    std::span<const Function> functions;
};

struct SuspendedThreadStack {
    // Two words from there on.
    bool contains(const void* frame) const { return !(std::bit_cast<uintptr_t>(frame) % sizeof(void*)) && bounds.contains(frame) && bounds.contains(static_cast<void* const*>(frame) + 2); }
    bool containsRecordOf(const CallFrame* frame) const { return contains(frame); }

    StackBounds bounds;
    std::span<const UnwindTable> unwindTables { };
};

struct NativeFrame {
    const void* pc;
    const void* stackPointer;
    const void* framePointer;
    bool wasInterrupted { false };
};

// Those of modules that stay loaded. None on other systems. The first call takes the lock of the loader.
JS_EXPORT_PRIVATE std::span<const UnwindTable> unwindTablesOfProcess();
// The unwinder of the system takes locks that the suspended thread may hold, and does not check what it reads.
JS_EXPORT_PRIVATE std::optional<NativeFrame> findCallerOfNativeFrame(const UnwindTable&, const NativeFrame&, const SuspendedThreadStack&);

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
