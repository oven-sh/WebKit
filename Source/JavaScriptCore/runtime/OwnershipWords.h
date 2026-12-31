/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <array>
#include <cstdint>

namespace JSC {

class JSCell;
class Butterfly;
class LoopHolds;
class VM;
struct AtomsOfOtherWidth;

namespace AOT {

struct AtomicField;

// See AOTOwnership.h. A compiled program has these in each Instance. With threadsUseJIT() they are in the VM.
struct OwnershipWords {
    // The cell that the thread is using without its lock.
    JSCell* section;
    // What the second half of a header is compared with. No cell matches once the watchpoint has fired, or while the collector marks.
    uint32_t owned;
    uint32_t ownedInt32;
    uint32_t ownedDouble;
    uint32_t ownedContiguous;
    uint32_t sharedRead;
    uint32_t sharedWrite;
    uint32_t tag;
    int32_t locksUntilReview;
    uint32_t random;
    uint32_t processorHasLSE;
    uint64_t bitsOfBirth;
    uintptr_t cellAndUseToReview;
    LoopHolds* loopHolds;
    int32_t turnsLeftInBurst;
    uint32_t pausesOfBurst;
    // Where a stub keeps operands that it has no register for, as long as it has its cell. The collector does not look here.
    uint64_t operandsSetAside[16];
    int32_t substringHitsUntilOneIsResolved;
    // Other threads have taken too many of its promises or frames, so those get no more tags.
    uint32_t handsOverPromises;
    AtomicField* atomicFields;
    // By tag, a byte that is set while no cell with that tag can be in a section. That of BeingTaken is never set.
    static constexpr unsigned shiftOfQuietOwners = 7;
    const void* quietOwners;
    // By the low byte of the shape word. Set with the other threads stopped, and for good. See AOTSharedFields.h.
    std::array<uint8_t, 256> fieldsLeaveSlotsUnderLock;
    // Stale unless the section has Ownership::sectionHasSecondCell.
    JSCell* secondCellOfSection;
    VM* vm;
    // Of a write of the JIT that is no section. See ThreadsAccessAssembler.cpp.
    uintptr_t lockedCellAndHow;
    // Only in an Instance.
    const AtomsOfOtherWidth* atomsOfOtherWidth;
};

} // namespace AOT

// What a strip of the FTL may overwrite, since it has the array in the same slot of its LoopHolds. The length is 0 if it has none.
struct HeldVector {
    static constexpr unsigned count = 8;

    Butterfly* butterfly;
    uint32_t length;
};

} // namespace JSC
