/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <array>
#include <span>
#include <wtf/ForbidHeapAllocation.h>
#include <wtf/MonotonicTime.h>
#include <wtf/Noncopyable.h>

namespace JSC {

class HeapCell;
class JSCell;
class MarkStackArray;
class SlotVisitor;
class VM;

// Drains a stack of a SlotVisitor while no other thread marks or mutates, so without atomic instructions and fences.
// It prefetches a cell when it marks it, and visits it a batch later.
class SoloMarker {
    WTF_FORBID_HEAP_ALLOCATION;
    WTF_MAKE_NONCOPYABLE(SoloMarker);
public:
    static bool canDrain(SlotVisitor&);

    // Returns about how many bytes it visited.
    static size_t drain(SlotVisitor&, MarkStackArray&, size_t bytes, MonotonicTime timeout);

private:
    class Appender;

    // What it takes to visit the cells of one Structure.
    struct Plan {
        enum class Kind : uint8_t { Fields, String, Butterfly, Other };

        uint32_t structureID;
        Kind kind;
        // A cell has references besides its fields if the word at this offset has one of these bits.
        uint8_t offsetOfMore;
        uint64_t bitsOfMore;
        // A bit for each word of that width.
        uint64_t wideFields;
        uint64_t narrowFields;
    };

    static constexpr size_t batchSize = 48;
    static constexpr size_t capacity = 512;
    static constexpr size_t maxFieldsOfPlan = 64;
    static constexpr size_t usualCellSize = 32;
    static constexpr size_t bytesBetweenLooksAtClock = 32 * KB;

    explicit SoloMarker(SlotVisitor&);
    ~SoloMarker();

    bool drainUntil(MarkStackArray&, size_t bytesVisited);
    void visitWithoutPlans(std::span<JSCell*>);
    PRESERVE_MOST void makePlan(Plan&, JSCell*);
    PRESERVE_MOST void prepareBlockOf(HeapCell*);
    PRESERVE_MOST void spill(size_t count);
    void flushBytes();

    SlotVisitor& m_visitor;
    VM* m_vm { nullptr };
    size_t m_bytesMarkedInVM { 0 };
    size_t m_bytesVisited { 0 };
    JSCell** m_top;
    std::array<JSCell*, capacity + maxFieldsOfPlan> m_stack;
    std::array<JSCell*, batchSize> m_batch;
    std::array<Plan, 128> m_plans;
};

} // namespace JSC
