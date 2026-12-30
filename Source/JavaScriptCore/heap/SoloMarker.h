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

    // Returns about how many bytes of cells and their storage it visited. The rest of what SlotVisitor counts is in its m_nonCellVisitCount.
    static size_t drain(SlotVisitor&, MarkStackArray&, size_t bytes, MonotonicTime timeout);

    // In a VMGroup it also works in company: with atomic marks if others mark, and a fence for each batch if others mutate.
    static bool tryDrainInCompany(SlotVisitor&, MarkStackArray&, MonotonicTime timeout);

private:
    template<bool hasCompany> class Appender;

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

    static bool isEnabledFor(SlotVisitor&);
    template<bool hasCompany> bool drainUntil(MarkStackArray&, size_t bytesVisited);
    template<bool hasCompany> void visitWithoutPlans(std::span<JSCell*>);
    PRESERVE_MOST void makePlan(Plan&, JSCell*);
    PRESERVE_MOST void prepareBlockOf(HeapCell*);
    PRESERVE_MOST void spill(size_t count);
    void flushBytes();

    SlotVisitor& m_visitor;
    VM* m_vm { nullptr };
    size_t m_bytesMarkedInVM { 0 };
    // With what the cells refer to, for how long that takes.
    size_t m_bytesVisited { 0 };
    size_t m_bytesOfCellsVisited { 0 };
    JSCell** m_top;
    // These are marked, but not grey. To a mutator, one that is black from the last collection looks visited.
    // A store then has it visited twice, and extra memory that it gains counts twice until the next full collection.
    std::array<JSCell*, capacity + maxFieldsOfPlan> m_stack;
    std::array<JSCell*, batchSize> m_batch;
    std::array<Plan, 128> m_plans;
    // Only set in company.
    bool m_othersMark;
};

} // namespace JSC
