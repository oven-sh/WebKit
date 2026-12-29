/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTStubHelpers.h"
#include "AOTStubRegisters.h"
#include <optional>

namespace JSC { namespace AOT {

enum class KeyComparison : uint8_t;

struct HashTableRegisterPlan {
    PerCPU<StubRegister> hash;
    PerCPU<StubRegister> table;
    PerCPU<StubRegister> cursor;
    PerCPU<StubRegister> keys;
    PerCPU<StubRegister> entry;
    PerCPU<StubRegister> candidate;
};

inline constexpr HashTableRegisterPlan hashTableRegisterPlan {
    .hash { StubRegister::R0, StubRegister::T13 },
    .table { StubRegister::T9, StubRegister::T11 },
    .cursor { StubRegister::A3, StubRegister::T12 },
    .keys { StubRegister::T13, StubRegister::T15 },
    .entry { StubRegister::T11, StubRegister::T14 },
    .candidate { StubRegister::A2, StubRegister::T9 },
};

inline constexpr StubRegister ownerOfHashTableOnX86_64 = StubRegister::T10;
inline constexpr PerCPUGPR ownerOfHashTableGPR { gprOf(ownerOfHashTableOnX86_64).onX86_64, thisGPR.onARM64 };

struct HashTableRegisters {
    GPRReg owner;
    GPRReg key;
    GPRReg hash;
    GPRReg table;
    GPRReg cursor;
    GPRReg keys;
    GPRReg entry;
    GPRReg candidate;

    static HashTableRegisters take(StubAssembler&);
};

struct HashTableLookup {
    KeyComparison comparison;
    bool findsInsertionPoint { false };
    bool keepsSlot { false };
    bool searchesTablesInImage { false };
    bool asksForPresenceAlone { false };
    bool findsHashedSubstrings { false };
    bool keyIsSubstring { false };
};

struct InsertionPointExits {
    JumpList amongTags;
    JumpList atSlot;
};

struct HashTableExits {
    JumpList foundInCompactTable;
    JumpList foundAmongNarrowKeys;
    JumpList foundAmongWideKeys;
    JumpList foundInImage;
    JumpList absent;
    JumpList hasNoStorage;
    InsertionPointExits insertionPoints;
    JumpList unknown;
    const ScopedLambda<void()>* emitFoundAmongNarrowKeys { nullptr };
    const ScopedLambda<void()>* emitAbsent { nullptr };
};

ptrdiff_t offsetOfHashTableStorage();
void emitFindInHashTable(StubAssembler&, const HashTableRegisters&, HashTableLookup, HashTableExits&);
void emitFindLatin1CharactersInHashTable(StubAssembler&, const HashTableRegisters&, GPRReg length, HashTableExits&);
void emitLoadTagOfSlot(StubAssembler&, GPRReg hash);
void emitMarkThatKeyLeftHomeSlot(StubAssembler&, BaseIndex tagAtHome);
void emitHashOfBits(StubAssembler&, GPRReg key, GPRReg hash, GPRReg scratch, GPRReg scratch2);
void emitHashOfKeyBits(StubAssembler&, GPRReg key, GPRReg hash, GPRReg scratch);
void emitLoadKeysOfCompactTable(StubAssembler&, const HashTableRegisters&);
void emitLoadValuesOfCompactTable(StubAssembler&, const HashTableRegisters&, GPRReg values, JumpList* keysAreNarrow = nullptr, JumpList* keysAreWide = nullptr, bool everyoneKnowsTheWidth = false);

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
