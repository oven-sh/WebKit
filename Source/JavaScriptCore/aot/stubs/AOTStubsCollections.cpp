/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTStubsCollections.h"

#if ENABLE(AOT)

#include "AOTCompactTable.h"
#include "AOTConvention.h"
#include "AOTInstance.h"
#include "AOTInstanceLayout.h"
#include "AOTOperationData.h"
#include "AOTPropertyCachesWords.h"
#include "AOTRuntimeTable.h"
#include "AOTSlotRepresentation.h"
#include "AOTStripedTable.h"
#include "AOTStubFrontEnds.h"
#include "AOTStubHelpers.h"
#include "AOTStubRegisters.h"
#include "AOTStubsArrays.h"
#include "AOTStubsBarriers.h"
#include "AOTStubsHashTables.h"
#include "AOTStubsOwnership.h"
#include "AOTStubsSharedArrays.h"
#include "AOTStubsStrings.h"
#include "AOTTrailingZeros.h"
#include "AOTVector.h"
#include "CellLockAssembler.h"
#include "CompleteSubspace.h"
#include "JSArrayBufferView.h"
#include "JSArrayIterator.h"
#include "JSMap.h"
#include "JSMapIterator.h"
#include "JSSet.h"
#include "JSSetIterator.h"
#include "JSWeakMap.h"
#include "JSWeakSet.h"
#include "MarkedBlock.h"
#include "MarkedSpace.h"
#include "PreciseAllocation.h"
#include "WeakMapImpl.h"
#include <optional>

namespace JSC { namespace AOT {

static_assert(static_cast<int32_t>(CompactTable::Width::Wide) == 8 && !(static_cast<int32_t>(CompactTable::Width::Narrow) & 8));
static_assert((MarkedBlock::atomSize - 1) & PreciseAllocation::halfAlignment);
static_assert((1u << cell32Shift) <= MarkedBlock::atomSize);
static_assert(sizeof(JSMap) == 4 * sizeof(uint64_t) && sizeof(JSSet) == sizeof(JSMap) && sizeof(JSMap) == WTF::roundUpToMultipleOf<MarkedBlock::atomSize>(3 * sizeof(uint64_t)));
static_assert(exists(mapGet(KeyComparison::Bits)) && exists(mapHas(KeyComparison::Bits)) && exists(setHas(KeyComparison::Bits)) && exists(mapSet(KeyComparison::Bits)) && exists(setAdd(KeyComparison::Bits)));
static_assert(!exists(mapGet(KeyComparison::Bits).withForm(static_cast<uint8_t>(KeyComparison::Bits) + 1)));
static_assert(exists(mapDelete(KeyComparison::Bits)) && exists(setDelete(KeyComparison::Bits)) && exists(newCompactTable(CompactTableOwner::Set)));
static_assert(!JSValue::ValueEmpty && !absentCell32);

enum class WeakTableLookup : uint8_t { MapGet, MapHas, SetHas };
enum class InsertionPoint : uint8_t { AmongTags, AtSlot };

static StubSignature signatureOfLookup()
{
#if CPU(X86_64)
    return StubSignature::withGPRResult({ ownerOfHashTableGPR, argumentGPR(0) }).fillingOperandInFront(1);
#else
    return StubSignature::withGPRResult({ ownerOfHashTableGPR, argumentGPR(0) });
#endif
}

static KeyComparison keyComparisonOf(const StubAssembler& jit)
{
    return jit.key().family() == StubFamily::MethodOfSharedTable ? KeyComparison::AnyValue : keyComparisonOf(jit.key());
}

template<typename Functor>
static void emitAtExit(StubAssembler& jit, JumpList& exit, const Functor& emitEnd)
{
    if (exit.empty())
        return;
    exit.link(&jit);
    emitEnd();
}

static bool hasFoundExit(const HashTableExits& exits)
{
    return !exits.foundInCompactTable.empty() || !exits.foundAmongNarrowKeys.empty() || !exits.foundAmongWideKeys.empty();
}

// These hold the lock of the owner up to each of their exits.
static bool writesUnderLock(const StubAssembler& jit)
{
    StubKey key = jit.key();
    if (key.family() == StubFamily::MethodOfSharedTable)
        return key != methodOfSharedTable(TableMethod::MapGet) && key != methodOfSharedTable(TableMethod::MapHas) && key != methodOfSharedTable(TableMethod::SetHas);
    return key.family() == StubFamily::NewLockedTable || key.family() == StubFamily::GrowLockedTable;
}

static void unlockAfterWriting(StubAssembler& jit, const HashTableRegisters& registers)
{
    if (writesUnderLock(jit))
        Ownership::leaveOrUnlock(jit, registers.owner, registers.candidate);
}

static void returnConstant(StubAssembler& jit, JSValue value)
{
    jit.move(TrustedImm64(JSValue::encode(value)), jit.result());
    jit.returnToCaller();
}

static void returnOwner(StubAssembler& jit, const HashTableRegisters& registers)
{
    jit.move(registers.owner, jit.result());
    jit.returnToCaller();
}

static void emitCallTableOperation(StubAssembler& jit, GPRReg owner, GPRReg key, Entry entry, std::optional<GPRReg> value)
{
    RELEASE_ASSERT(noOverlap(owner, key, operationArgumentGPR(2), operationArgumentGPR(3)));
    if (value)
        jit.move(*value, operationArgumentGPR(3));
    jit.move(key, operationArgumentGPR(2));
    jit.move(owner, operationArgumentGPR(1));
    jit.callOperationAndReturn(entry, { });
}

static void emitCallTableOperation(StubAssembler& jit, const HashTableRegisters& registers, Entry entry, std::optional<GPRReg> value)
{
    unlockAfterWriting(jit, registers);
    emitCallTableOperation(jit, registers.owner, registers.key, entry, value);
}

// A remembered table is visited as a whole, so one that was given no cell is not remembered. Empty `storedValues` stands for a cell.
static void emitBarrierAndReturnOwner(StubAssembler& jit, const HashTableRegisters& registers, GPRReg cell, std::initializer_list<GPRReg> storedValues = { })
{
    unlockAfterWriting(jit, registers);
    ASSERT(registers.owner != gprOf(StubRegister::T9));
    Jump needsBarrier = branchIfBarrierIsNeeded(jit, cell, registers.candidate);
    returnOwner(jit, registers);

    needsBarrier.link(&jit);
    if (storedValues.size()) {
        JumpList storedCell;
        for (GPRReg value : storedValues)
            storedCell.append(jit.branchIfCell(value));
        returnOwner(jit, registers);
        storedCell.link(&jit);
    }
    jit.emitFunctionPrologue();
    jit.move(cell, gprOf(firstStubOperandRegister));
    jit.callStub(writeBarrier());
    jit.move(registers.owner, jit.result());
    jit.emitFunctionEpilogue();
    jit.ret();
}

static void emitCountMoveOfEntries(StubAssembler& jit, GPRReg scratch)
{
    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(vm)), scratch);
    jit.add64(TrustedImm32(1), Address(scratch, VM::offsetOfAOTState() + OBJECT_OFFSETOF(VMState, movesOfEntriesInCollections)));
}

static Jump branchIfKeysAreWide(StubAssembler& jit, const HashTableRegisters& registers)
{
    return jit.branchTest8(CCallHelpers::NonZero, Address(registers.table, CompactTable::offsetOfKeysShift()), TrustedImm32(CompactTable::keysAreWide));
}

static Jump branchIfValuesAreWide(StubAssembler& jit, const HashTableRegisters& registers)
{
    return jit.branch8(CCallHelpers::NotEqual, Address(registers.table, CompactTable::offsetOfValueWidth()), TrustedImm32(static_cast<int32_t>(CompactTable::Width::Narrow)));
}

using RareParts = Vector<Function<void(StubAssembler&)>, 4>;

static void emitRareParts(StubAssembler& jit, RareParts& rareParts)
{
    for (auto& part : rareParts)
        part(jit);
    rareParts.clear();
}

static void emitBranchUnlessNarrowColumnHolds(StubAssembler& jit, GPRReg value, JumpList& doesNotHold, RareParts* rareParts = nullptr)
{
    if (rareParts) {
        Jump isNotCell = jit.branchIfNotCell(value);
        doesNotHold.append(jit.branchTest64(CCallHelpers::NonZero, value, TrustedImm32(MarkedBlock::atomSize - 1)));
        Label holds = jit.label();
        rareParts->append([=, &doesNotHold](StubAssembler& jit) {
            isNotCell.link(&jit);
            jit.branch64(CCallHelpers::Below, value, TrustedImm32(minCell32)).linkTo(holds, &jit);
            doesNotHold.append(jit.jump());
        });
        return;
    }
    Jump isCell = jit.branchIfCell(value);
    doesNotHold.append(jit.branch64(CCallHelpers::AboveOrEqual, value, TrustedImm32(minCell32)));
    Jump isImmediate = jit.jump();
    isCell.link(&jit);
    doesNotHold.append(jit.branchTest64(CCallHelpers::NonZero, value, TrustedImm32(MarkedBlock::atomSize - 1)));
    isImmediate.link(&jit);
}

static void emitEncodeForNarrowColumn(StubAssembler& jit, GPRReg value, GPRReg word, JumpList* doesNotFit)
{
    jit.move(value, word);
    if (!doesNotFit) {
        Jump isNotCell = jit.branchIfNotCell(word);
        encodeCellOfProgram(jit, word, word);
        isNotCell.link(&jit);
        return;
    }
    Jump isCell = jit.branchIfCell(word);
    doesNotFit->append(jit.branch64(CCallHelpers::AboveOrEqual, word, TrustedImm32(minCell32)));
    Jump isEncoded = jit.jump();
    isCell.link(&jit);
    doesNotFit->append(jit.branchTest64(CCallHelpers::NonZero, word, TrustedImm32(MarkedBlock::atomSize - 1)));
    encodeCellOfProgram(jit, word, word);
    isEncoded.link(&jit);
}

static void emitStoreInColumn(StubAssembler& jit, Jump isWide, GPRReg column, GPRReg entry, GPRReg value, GPRReg word, JumpList* doesNotFit)
{
    emitEncodeForNarrowColumn(jit, value, word, doesNotFit);
    jit.store32(word, BaseIndex(column, entry, CCallHelpers::TimesFour));
    Jump isStored = jit.jump();

    isWide.link(&jit);
    jit.store64(value, BaseIndex(column, entry, CCallHelpers::TimesEight));
    isStored.link(&jit);
}

static void emitClearInColumn(StubAssembler& jit, Jump isWide, GPRReg column, GPRReg entry)
{
    jit.store32(TrustedImm32(0), BaseIndex(column, entry, CCallHelpers::TimesFour));
    Jump isCleared = jit.jump();

    isWide.link(&jit);
    jit.store64(TrustedImm32(0), BaseIndex(column, entry, CCallHelpers::TimesEight));
    isCleared.link(&jit);
}

static void emitReturnValueOfNarrowKey(StubAssembler& jit, const HashTableRegisters& registers, JumpList& valueIsWide, const ScopedLambda<void()>& returnResult)
{
    const GPRReg result = jit.result();
    jit.load32(Address(registers.table, CompactTable::offsetOfCapacity()), registers.cursor);
    jit.getEffectiveAddress(BaseIndex(registers.keys, registers.cursor, CCallHelpers::TimesFour), registers.keys);
    valueIsWide.append(jit.branchTest8(CCallHelpers::NonZero, Address(registers.table, CompactTable::offsetOfValueWidth()), TrustedImm32(static_cast<int32_t>(CompactTable::Width::Wide))));
    jit.load32(BaseIndex(registers.keys, registers.entry, CCallHelpers::TimesFour), result);
    Jump isNotCell = jit.branch32(CCallHelpers::Below, result, TrustedImm32(minCell32));
    decodeCell32(jit, result, result);
    isNotCell.link(&jit);
    returnResult();
}

static Address wordOfLastMapLookup(ptrdiff_t offset)
{
    return Address(instanceGPR, static_cast<int32_t>(AOT_INSTANCE_OFFSET(arrays.lastMapLookup) + offset));
}

static void emitLoadMovesOfEntries(StubAssembler& jit, GPRReg moves)
{
    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(vm)), moves);
    jit.load64(Address(moves, VM::offsetOfAOTState() + OBJECT_OFFSETOF(VMState, movesOfEntriesInCollections)), moves);
}

static bool keepsLastLookup(const StubAssembler& jit)
{
    return keyComparisonOf(jit) == KeyComparison::AnyValue && !jit.options().useWideReferences;
}

static void emitKeepLookup(StubAssembler& jit, const HashTableRegisters& registers)
{
    Jump isNoMap = jit.branchIfNotType(registers.owner, JSMapType);
    emitLoadMovesOfEntries(jit, registers.hash);
    jit.storePtr(registers.owner, wordOfLastMapLookup(OBJECT_OFFSETOF(MapLookup, map)));
    jit.store64(registers.key, wordOfLastMapLookup(OBJECT_OFFSETOF(MapLookup, key)));
    jit.store64(registers.hash, wordOfLastMapLookup(OBJECT_OFFSETOF(MapLookup, movesOfEntries)));
    jit.store64(registers.entry, wordOfLastMapLookup(OBJECT_OFFSETOF(MapLookup, entry)));
    isNoMap.link(&jit);
}

static void emitReturnValueOfLastLookup(StubAssembler& jit, const HashTableRegisters& registers, JumpList& valueIsWide)
{
    JumpList isOther;
    isOther.append(jit.branch64(CCallHelpers::NotEqual, registers.key, wordOfLastMapLookup(OBJECT_OFFSETOF(MapLookup, key))));
    isOther.append(jit.branchPtr(CCallHelpers::NotEqual, registers.owner, wordOfLastMapLookup(OBJECT_OFFSETOF(MapLookup, map))));
    emitLoadMovesOfEntries(jit, registers.hash);
    isOther.append(jit.branch64(CCallHelpers::NotEqual, registers.hash, wordOfLastMapLookup(OBJECT_OFFSETOF(MapLookup, movesOfEntries))));
    jit.load64(wordOfLastMapLookup(OBJECT_OFFSETOF(MapLookup, entry)), registers.entry);
    jit.loadPtr(Address(registers.owner, offsetOfHashTableStorage()), registers.table);
    emitLoadKeysOfCompactTable(jit, registers);
    emitReturnValueOfNarrowKey(jit, registers, valueIsWide, [&] { jit.returnToCaller(); });
    isOther.link(&jit);
}

static void emitLoadValueOfCompactTable(StubAssembler& jit, const HashTableRegisters& registers, HashTableExits& exits, JumpList& valueIsWide, const ScopedLambda<void()>& returnResult)
{
    const GPRReg result = jit.result();
    const Address valueWidth(registers.table, CompactTable::offsetOfValueWidth());
    constexpr int32_t wide = static_cast<int32_t>(CompactTable::Width::Wide);
    auto returnWideValue = [&] {
        jit.load64(BaseIndex(registers.keys, registers.entry, CCallHelpers::TimesEight), result);
        returnResult();
    };
    JumpList keysAreWide = std::exchange(exits.foundAmongWideKeys, { });
    JumpList keysAreNarrow = std::exchange(exits.foundAmongNarrowKeys, { });
    Jump valuesAreNarrow;
    Label loadsWideValue;
    const bool mayHaveWideKeys = !keysAreWide.empty() || !exits.foundInCompactTable.empty();
    if (mayHaveWideKeys) {
        if (!exits.foundInCompactTable.empty()) {
            exits.foundInCompactTable.link(&jit);
            keysAreNarrow.append(jit.branchTest8(CCallHelpers::Zero, Address(registers.table, CompactTable::offsetOfKeysShift()), TrustedImm32(CompactTable::keysAreWide)));
        }
        keysAreWide.link(&jit);
        jit.load32(Address(registers.table, CompactTable::offsetOfCapacity()), registers.cursor);
        jit.getEffectiveAddress(BaseIndex(registers.keys, registers.cursor, CCallHelpers::TimesEight), registers.keys);
        valuesAreNarrow = jit.branchTest8(CCallHelpers::Zero, valueWidth, TrustedImm32(wide));
        loadsWideValue = jit.label();
        valueIsWide.link(&jit);
        returnWideValue();
    }

    keysAreNarrow.link(&jit);
    jit.load32(Address(registers.table, CompactTable::offsetOfCapacity()), registers.cursor);
    jit.getEffectiveAddress(BaseIndex(registers.keys, registers.cursor, CCallHelpers::TimesFour), registers.keys);
    Jump isWide = jit.branchTest8(CCallHelpers::NonZero, valueWidth, TrustedImm32(wide));
    if (mayHaveWideKeys) {
        isWide.linkTo(loadsWideValue, &jit);
        valuesAreNarrow.link(&jit);
    }
    jit.load32(BaseIndex(registers.keys, registers.entry, CCallHelpers::TimesFour), result);
    Jump isNotCell = jit.branch32(CCallHelpers::Below, result, TrustedImm32(minCell32));
    decodeCell32(jit, result, result);
    isNotCell.link(&jit);
    returnResult();

    if (!mayHaveWideKeys) {
        isWide.link(&jit);
        valueIsWide.link(&jit);
        returnWideValue();
    }
}

static void emitStoreValueOfCompactTable(StubAssembler& jit, const HashTableRegisters& registers, GPRReg value, JumpList* doesNotFit, JumpList* keysAreNarrow = nullptr, bool everyoneKnowsTheWidth = false)
{
    const GPRReg values = registers.keys;
    emitLoadValuesOfCompactTable(jit, registers, values, keysAreNarrow, nullptr, everyoneKnowsTheWidth);
    emitStoreInColumn(jit, branchIfValuesAreWide(jit, registers), values, registers.entry, value, registers.candidate, doesNotFit);
}

static void emitStoreInIndex(StubAssembler& jit, const HashTableRegisters& registers, InsertionPoint point)
{
    if (point == InsertionPoint::AmongTags) {
        static_assert(CompactTable::maxCapacityWithTags == sizeof(uint64_t));
        const Address tags(registers.table, CompactTable::offsetOfIndex());
        const GPRReg shift = registers.cursor;
        jit.urshift32(TrustedImm32(CompactTable::tagShiftOfTags), registers.hash);
        jit.zeroExtend8To32(registers.hash, registers.hash);
        jit.lshift32(registers.entry, TrustedImm32(3), shift);
#if CPU(X86_64)
        RELEASE_ASSERT(shift == X86Registers::ecx);
        jit.lshift64(shift, registers.hash);
        jit.or64(registers.hash, tags);
#else
        jit.lshift64(shift, registers.hash);
        jit.load64(tags, registers.candidate);
        jit.or64(registers.hash, registers.candidate);
        jit.store64(registers.candidate, tags);
#endif
        return;
    }
    constexpr int32_t index = CompactTable::offsetOfIndex();
    const GPRReg slot = registers.cursor;
    const GPRReg slots = registers.candidate;
    const GPRReg scratch = registers.hash;
    jit.store8(registers.hash, BaseIndex(registers.table, slot, CCallHelpers::TimesOne, index));
    jit.sub64(registers.keys, registers.table, slots);
    jit.sub64(TrustedImm32(index), slots);
    Jump hasLongSlots = jit.branch32(CCallHelpers::Above, Address(registers.table, CompactTable::offsetOfCapacity()), TrustedImm32(CompactTable::maxCapacityWithShortSlots));
    jit.urshift64(TrustedImm32(1), slots);
    jit.add64(slot, slots);
    jit.store8(registers.entry, BaseIndex(registers.table, slots, CCallHelpers::TimesOne, index));
    Label isStored = jit.label();
    jit.addOutOfLinePart([=](StubAssembler& jit) {
        hasLongSlots.link(&jit);
        Jump hasHugeSlots = jit.branch32(CCallHelpers::Above, Address(registers.table, CompactTable::offsetOfCapacity()), TrustedImm32(CompactTable::maxCapacityWithLongSlots));
        jit.urshift64(TrustedImm32(2), slots);
        jit.getEffectiveAddress(BaseIndex(slot, slot, CCallHelpers::TimesTwo), scratch);
        jit.add64(slots, scratch);
        jit.store16(registers.entry, BaseIndex(registers.table, scratch, CCallHelpers::TimesOne, index));
        jit.urshift32(registers.entry, TrustedImm32(16), slots);
        jit.store8(slots, BaseIndex(registers.table, scratch, CCallHelpers::TimesOne, index + 2));
        jit.jump().linkTo(isStored, &jit);

        hasHugeSlots.link(&jit);
        jit.urshift64(TrustedImm32(3), slots);
        jit.lshift64(slot, TrustedImm32(3), scratch);
        jit.sub64(slot, scratch);
        jit.add64(slots, scratch);
        jit.store32(registers.entry, BaseIndex(registers.table, scratch, CCallHelpers::TimesOne, index));
        jit.jump().linkTo(isStored, &jit);
    });
}

static void emitAppendToCompactTable(StubAssembler& jit, const HashTableRegisters& registers, InsertionPointExits& insertionPoints, std::optional<GPRReg> value, JumpList& isFull, JumpList& cannotAppend, RareParts& rareParts)
{
    const GPRReg table = registers.table;
    const GPRReg entry = registers.entry;
    const bool keyIsString = keyComparisonOf(jit) == KeyComparison::String;
    auto storeKeyAt = [&](InsertionPoint point, JumpList& jumps) {
        jumps.link(&jit);
        jit.load32(Address(table, CompactTable::offsetOfUsed()), entry);
        isFull.append(jit.branch32(CCallHelpers::AboveOrEqual, entry, Address(table, CompactTable::offsetOfCapacity())));
        if (value) {
            Jump valuesAreWide = branchIfValuesAreWide(jit, registers);
            emitBranchUnlessNarrowColumnHolds(jit, *value, cannotAppend, &rareParts);
            valuesAreWide.link(&jit);
        }
        if (keyIsString) {
            encodeCellOfProgram(jit, registers.key, registers.candidate);
            jit.store32(registers.candidate, BaseIndex(registers.keys, entry, CCallHelpers::TimesFour));
        } else
            emitStoreInColumn(jit, branchIfKeysAreWide(jit, registers), registers.keys, entry, registers.key, registers.candidate, &cannotAppend);
        emitStoreInIndex(jit, registers, point);
    };
    auto finish = [=](StubAssembler& jit) {
        fenceAfterAllocation(jit);
        jit.add32(TrustedImm32(1), entry);
        jit.store32(entry, Address(table, CompactTable::offsetOfUsed()));
        jit.add32(TrustedImm32(1), Address(table, CompactTable::offsetOfAliveCount()));
        if (keyIsString)
            emitBarrierAndReturnOwner(jit, registers, table);
        else if (value)
            emitBarrierAndReturnOwner(jit, registers, table, { registers.key, *value });
        else
            emitBarrierAndReturnOwner(jit, registers, table, { registers.key });
    };
    if (insertionPoints.amongTags.empty())
        return;

    JumpList isIndexed;
    storeKeyAt(InsertionPoint::AmongTags, insertionPoints.amongTags);
    isIndexed.append(jit.jump());
    storeKeyAt(InsertionPoint::AtSlot, insertionPoints.atSlot);

    isIndexed.link(&jit);
    if (value) {
        const GPRReg values = registers.keys;
        emitLoadValuesOfCompactTable(jit, registers, values, nullptr, nullptr, keyIsString);
        Jump valuesAreWide = branchIfValuesAreWide(jit, registers);
        emitEncodeForNarrowColumn(jit, *value, registers.candidate, nullptr);
        jit.store32(registers.candidate, BaseIndex(values, entry, CCallHelpers::TimesFour));
        rareParts.append([=, value = *value](StubAssembler& jit) {
            valuesAreWide.link(&jit);
            jit.store64(value, BaseIndex(values, entry, CCallHelpers::TimesEight));
            finish(jit);
        });
    }
    finish(jit);
}

static Address operandSetAside(unsigned index)
{
    return AOT_OWNERSHIP_WORD(operandsSetAside).withOffset(index * sizeof(uint64_t));
}

// Goes on from the exits of a search in a table that this thread has to itself or reads. Whoever inserts learns only of hits.
static void emitFindSubstringInSharedTable(StubAssembler& jit, const HashTableRegisters& registers, HashTableExits& exits, std::optional<GPRReg> value)
{
    constexpr int32_t maxLengthHashedAgain = 48;
    const GPRReg characters = registers.candidate;
    const GPRReg length = value ? jit.clobberOperand(2) : jit.clobberRegister(argumentGPR(1));
    std::exchange(exits.unknown, { }).link(&jit);
    exits.unknown.append(jit.branchIfNotCell(registers.key));
    exits.unknown.append(jit.branchIfNotString(registers.key));
    jit.loadPtr(Address(registers.key, JSString::offsetOfValue()), characters);
    load8BitCharactersOfSubstring(jit, registers.key, characters, registers.cursor, exits.unknown);
    exits.unknown.append(jit.branch32(CCallHelpers::Above, Address(registers.key, JSRopeString::offsetOfLength()), TrustedImm32(maxLengthHashedAgain)));
    jit.store64(registers.key, operandSetAside(0));
    if (value)
        jit.store64(*value, operandSetAside(1));
    jit.load32(Address(registers.key, JSRopeString::offsetOfLength()), length);
    jit.move(characters, jit.clobberOperand(1));
    auto restoreOperands = [&] {
        jit.load64(operandSetAside(0), registers.key);
        if (value)
            jit.load64(operandSetAside(1), *value);
    };

    HashTableExits byCharacters;
    emitFindLatin1CharactersInHashTable(jit, registers, length, byCharacters);
    RELEASE_ASSERT(byCharacters.foundInCompactTable.empty() && byCharacters.foundAmongWideKeys.empty());
    (writesUnderLock(jit) ? byCharacters.unknown : exits.absent).append(byCharacters.absent);
    emitAtExit(jit, byCharacters.foundAmongNarrowKeys, [&] {
        if (writesUnderLock(jit)) {
            restoreOperands();
            exits.foundAmongNarrowKeys.append(jit.jump());
            return;
        }
        exits.foundAmongNarrowKeys.append(jit.branchAdd32(CCallHelpers::PositiveOrZero, TrustedImm32(-1), AOT_OWNERSHIP_WORD(substringHitsUntilOneIsResolved)));
    });
    byCharacters.unknown.link(&jit);
    restoreOperands();
    exits.unknown.append(jit.jump());
}

static void emitInsert(StubAssembler& jit, const HashTableRegisters& registers, CompactTableOwner owner)
{
    std::optional<GPRReg> value;
    if (owner == CompactTableOwner::Map)
        value = jit.operand(2);
    HashTableExits exits;
    emitFindInHashTable(jit, registers, { .comparison = keyComparisonOf(jit), .findsInsertionPoint = true }, exits);
    if (writesUnderLock(jit))
        emitFindSubstringInSharedTable(jit, registers, exits, value);
    exits.foundInCompactTable.append(exits.foundAmongWideKeys);
    if (!value) {
        exits.foundInCompactTable.append(exits.foundAmongNarrowKeys);
        emitAtExit(jit, exits.foundInCompactTable, [&] {
            unlockAfterWriting(jit, registers);
            returnOwner(jit, registers);
        });
    } else if (hasFoundExit(exits)) {
        const bool everyoneKnowsTheWidth = exits.foundInCompactTable.empty();
        exits.foundInCompactTable.link(&jit);
        emitStoreValueOfCompactTable(jit, registers, *value, &exits.unknown, &exits.foundAmongNarrowKeys, everyoneKnowsTheWidth);
        emitBarrierAndReturnOwner(jit, registers, registers.table, { *value });
    }

    RELEASE_ASSERT(exits.absent.empty());
    JumpList isFull;
    RareParts rareParts;
    emitAppendToCompactTable(jit, registers, exits.insertionPoints, value, isFull, exits.unknown, rareParts);
    emitRareParts(jit, rareParts);
    if (value) {
        checkStubOperands(newCompactTable(owner), { registers.owner, registers.key, registers.hash, *value });
        checkStubOperands(growCompactTable(owner), { registers.owner, registers.key, *value });
    } else {
        checkStubOperands(newCompactTable(owner), { registers.owner, registers.key, registers.hash });
        checkStubOperands(growCompactTable(owner), { registers.owner, registers.key });
    }
    auto lockedOr = [&](StubFamily locked, StubKey plain) { return writesUnderLock(jit) ? StubKey(locked).withForm(plain.form()) : plain; };
    jit.linkToStub(exits.hasNoStorage, lockedOr(StubFamily::NewLockedTable, newCompactTable(owner)));
    jit.linkToStub(isFull, lockedOr(StubFamily::GrowLockedTable, growCompactTable(owner)));
    emitAtExit(jit, exits.unknown, [&] {
        emitCallTableOperation(jit, registers, value ? Entry::operationAOTMapSet : Entry::operationAOTSetAdd, value);
    });
}

static void emitTestForKey(StubAssembler& jit, const HashTableRegisters& registers, bool keepsSlot, Entry operation, const Invocable<void(const HashTableRegisters&, JumpList& leftToOperation)> auto& emitAtEntry)
{
    HashTableExits exits;
    const bool keepsLookup = operation == Entry::operationAOTMapHas && keepsLastLookup(jit);
    auto returnTrue = [&] {
        if (keepsLookup)
            emitKeepLookup(jit, registers);
        returnConstant(jit, jsBoolean(true));
    };
    auto returnFalse = [&] {
        unlockAfterWriting(jit, registers);
        returnConstant(jit, jsBoolean(false));
    };
    const ScopedLambda<void()> emitFound(returnTrue);
    const ScopedLambda<void()> emitAbsent(returnFalse);
    if (!keepsSlot && !keepsLookup)
        exits.emitFoundAmongNarrowKeys = &emitFound;
    exits.emitAbsent = &emitAbsent;
    emitFindInHashTable(jit, registers, { .comparison = keyComparisonOf(jit), .keepsSlot = keepsSlot, .searchesTablesInImage = !keepsSlot, .asksForPresenceAlone = !keepsSlot, .findsHashedSubstrings = !keepsSlot }, exits);
    if (keepsLookup)
        emitAtExit(jit, exits.foundAmongNarrowKeys, returnTrue);
    else
        exits.foundInCompactTable.append(exits.foundAmongNarrowKeys);
    exits.foundInCompactTable.append(exits.foundAmongWideKeys);
    emitAtExit(jit, exits.foundInCompactTable, [&] {
        emitAtEntry(registers, exits.unknown);
        unlockAfterWriting(jit, registers);
        returnConstant(jit, jsBoolean(true));
    });
    emitAtExit(jit, exits.absent, returnFalse);
    emitAtExit(jit, exits.unknown, [&] {
        emitCallTableOperation(jit, registers, operation, std::nullopt);
    });
}

static void emitHas(StubAssembler& jit, const HashTableRegisters& registers, Entry operation)
{
    emitTestForKey(jit, registers, false, operation, [](const HashTableRegisters&, JumpList&) { });
}

static void emitLookupInWeakTable(StubAssembler& jit, WeakTableLookup lookup)
{
    using MapBucket = WeakMapBucket<WeakMapBucketDataKeyValue>;
    using SetBucket = WeakMapBucket<WeakMapBucketDataKey>;
    static_assert(sizeof(MapBucket) == 2 * sizeof(EncodedJSValue) && sizeof(SetBucket) == sizeof(EncodedJSValue));
    static_assert(JSWeakMap::offsetOfBuffer() == JSWeakSet::offsetOfBuffer() && JSWeakMap::offsetOfCapacity() == JSWeakSet::offsetOfCapacity() && MapBucket::offsetOfKey() == SetBucket::offsetOfKey());
    const HashTableRegisters registers = HashTableRegisters::take(jit);
    const GPRReg result = jit.result();
    const GPRReg table = registers.owner;
    const GPRReg key = registers.key;
    const GPRReg hash = registers.hash;
    const GPRReg other = registers.candidate;
    const GPRReg buffer = registers.cursor;
    const GPRReg mask = registers.keys;
    const GPRReg bucket = registers.table;
    const bool isMap = lookup != WeakTableLookup::SetHas;
    if (jit.options().sharesCollections) {
        // As WeakMapImpl::findWithThreads(). It may spin, since the version is odd only for as long as a copy takes.
        static_assert(JSWeakMap::offsetOfVersion() == JSWeakSet::offsetOfVersion());
        const GPRReg version = registers.entry;
        JumpList isAbsent { jit.branchIfNotCell(key) };
        Label retry = jit.label();
        emitHashOfBits(jit, key, hash, other, bucket);
        jit.load64(Address(table, JSWeakMap::offsetOfVersion()), version);
        Ordering::fenceLoads(jit);
        jit.load32(Address(table, JSWeakMap::offsetOfCapacity()), mask);
        Ordering::fenceLoads(jit);
        jit.loadPtr(Address(table, JSWeakMap::offsetOfBuffer()), buffer);
        jit.and64(TrustedImm32(~static_cast<int32_t>(JSWeakMap::versionBitOfRehash)), version);
        jit.sub32(TrustedImm32(1), mask);
        Label probe = jit.label();
        jit.and32(mask, hash);
        if (isMap)
            jit.lshift32(hash, TrustedImm32(1), bucket);
        jit.loadPtr(BaseIndex(buffer, isMap ? bucket : hash, CCallHelpers::TimesEight, MapBucket::offsetOfKey()), other);
        Ordering::fenceLoads(jit);
        if (lookup == WeakTableLookup::MapGet) {
            jit.load64(BaseIndex(buffer, bucket, CCallHelpers::TimesEight, MapBucket::offsetOfValue()), bucket);
            Ordering::fenceLoads(jit);
        }
        jit.branch64(CCallHelpers::NotEqual, version, Address(table, JSWeakMap::offsetOfVersion())).linkTo(retry, &jit);
        Jump isFound = jit.branchPtr(CCallHelpers::Equal, other, key);
        jit.add32(TrustedImm32(1), hash);
        jit.branchTestPtr(CCallHelpers::NonZero, other).linkTo(probe, &jit);
        isAbsent.link(&jit);
        Label wasDeleted = jit.label();
        returnConstant(jit, lookup == WeakTableLookup::MapGet ? jsUndefined() : jsBoolean(false));
        isFound.link(&jit);
        if (lookup != WeakTableLookup::MapGet)
            return returnConstant(jit, jsBoolean(true));
        jit.branchTest64(CCallHelpers::Zero, bucket).linkTo(wasDeleted, &jit);
        jit.move(bucket, result);
        jit.returnToCaller();
        return;
    }

    Jump notCell = jit.branchIfNotCell(key);
    emitHashOfBits(jit, key, hash, other, bucket);
    jit.loadPtr(Address(table, JSWeakMap::offsetOfBuffer()), buffer);
    jit.load32(Address(table, JSWeakMap::offsetOfCapacity()), mask);
    jit.sub32(TrustedImm32(1), mask);
    Label loop = jit.label();
    jit.and32(mask, hash);
    if (isMap)
        jit.lshift32(hash, TrustedImm32(1), bucket);
    else
        jit.move(hash, bucket);
    jit.loadPtr(BaseIndex(buffer, bucket, CCallHelpers::TimesEight, MapBucket::offsetOfKey()), other);
    Jump found = jit.branchPtr(CCallHelpers::Equal, other, key);
    jit.add32(TrustedImm32(1), hash);
    jit.branchTestPtr(CCallHelpers::NonZero, other).linkTo(loop, &jit);

    notCell.link(&jit);
    returnConstant(jit, lookup == WeakTableLookup::MapGet ? jsUndefined() : jsBoolean(false));

    found.link(&jit);
    if (lookup != WeakTableLookup::MapGet) {
        returnConstant(jit, jsBoolean(true));
        return;
    }
    jit.load64(BaseIndex(buffer, bucket, CCallHelpers::TimesEight, MapBucket::offsetOfValue()), result);
    jit.returnToCaller();
}

StubSignature signatureOfWeakMapGet(StubKey) { return StubSignature::withGPRResult({ ownerOfHashTableGPR, argumentGPR(0) }); }
StubSignature signatureOfWeakMapHas(StubKey) { return signatureOfLookup(); }
StubSignature signatureOfWeakSetHas(StubKey) { return signatureOfLookup(); }
StubSignature signatureOfMapGet(StubKey) { return signatureOfLookup(); }
StubSignature signatureOfFindCharactersInMap(StubKey) { return StubSignature::withGPRResult({ ownerOfHashTableGPR, argumentGPR(0), argumentGPR(1) }); }
StubSignature signatureOfFindKeyInMap(StubKey) { return signatureOfLookup(); }
StubSignature signatureOfMapHas(StubKey) { return signatureOfLookup(); }
StubSignature signatureOfSetAdd(StubKey) { return signatureOfLookup(); }
StubSignature signatureOfMapDelete(StubKey) { return signatureOfLookup(); }
StubSignature signatureOfSetDelete(StubKey) { return signatureOfLookup(); }
StubSignature signatureOfMapSet(StubKey) { return StubSignature::withGPRResult({ ownerOfHashTableGPR, argumentGPR(0), argumentGPR(1) }); }

// This only keeps threads off the lock of a striped table. The search would leave it to the operation too.
// Leaves the storage, or null, in the register of the candidate.
static Jump branchIfTableIsStriped(StubAssembler& jit, const HashTableRegisters& registers)
{
    jit.loadPtr(Address(registers.owner, offsetOfHashTableStorage()), registers.candidate);
    Jump hasNoStorage = jit.branchTestPtr(CCallHelpers::Zero, registers.candidate);
    static_assert(!static_cast<uint8_t>(CompactTable::Status::Live));
    Jump isStriped = jit.branchTest8(CCallHelpers::NonZero, Address(registers.candidate, CompactTable::offsetOfStatus()));
    hasNoStorage.link(&jit);
    return isStriped;
}

StubSignature signatureOfMethodOfSharedTable(StubKey key)
{
    return key == methodOfSharedTable(TableMethod::MapSet) ? signatureOfMapSet(key) : StubSignature::withGPRResult({ ownerOfHashTableGPR, argumentGPR(0) });
}

// Falls through, without the lock, where the lock or the answer cannot be had at once.
static void emitFindInSharedTable(StubAssembler& jit, TableMethod method)
{
    const HashTableRegisters registers = HashTableRegisters::take(jit);
    JumpList isLeftToOperation;
    auto find = [&](const auto& unlock) {
        auto unlockAndReturn = [&](JSValue answer) {
            unlock();
            returnConstant(jit, answer);
        };
        auto returnResult = [&] {
            unlock();
            jit.returnToCaller();
        };
        JumpList valueIsWide;
        auto returnValue = [&] { emitReturnValueOfNarrowKey(jit, registers, valueIsWide, returnResult); };
        auto returnAbsent = [&] { unlockAndReturn(method == TableMethod::MapGet ? jsUndefined() : jsBoolean(false)); };
        const ScopedLambda<void()> emitFound(returnValue);
        const ScopedLambda<void()> emitAbsent(returnAbsent);
        HashTableExits exits;
        if (method == TableMethod::MapGet)
            exits.emitFoundAmongNarrowKeys = &emitFound;
        if (method != TableMethod::SetAdd)
            exits.emitAbsent = &emitAbsent;
        emitFindInHashTable(jit, registers, { .comparison = KeyComparison::AnyValue }, exits);
        RELEASE_ASSERT(exits.foundInImage.empty() && exits.hasNoStorage.empty());
        emitFindSubstringInSharedTable(jit, registers, exits, std::nullopt);
        if (method == TableMethod::MapGet && hasFoundExit(exits))
            emitLoadValueOfCompactTable(jit, registers, exits, valueIsWide, returnResult);
        else if (hasFoundExit(exits)) {
            exits.foundInCompactTable.link(&jit);
            exits.foundAmongNarrowKeys.link(&jit);
            exits.foundAmongWideKeys.link(&jit);
            if (method == TableMethod::SetAdd) {
                unlock();
                returnOwner(jit, registers);
            } else
                unlockAndReturn(jsBoolean(true));
        }
        exits.absent.link(&jit);
        if (method != TableMethod::SetAdd)
            returnAbsent();
        exits.unknown.link(&jit);
        unlock();
        isLeftToOperation.append(jit.jump());
    };

    // Nobody meets the owner at the lock, and only the keys of other threads are sampled.
    const GPRReg tag = registers.cursor;
    JumpList isNotOwned = Ownership::enterAndBranchUnlessOwned(jit, registers.owner, tag);
    Label searches = jit.label();
    if (writesUnderLock(jit))
        emitInsert(jit, registers, method == TableMethod::MapSet ? CompactTableOwner::Map : CompactTableOwner::Set);
    else
        find([&] { Ownership::emitEndSection(jit); });

    isNotOwned.link(&jit);
    isLeftToOperation.append(branchIfTableIsStriped(jit, registers));
    JumpList isNotSampled;
    isNotSampled.append(jit.branchTestPtr(CCallHelpers::Zero, registers.candidate));
    isNotSampled.append(jit.branch32(CCallHelpers::Below, Address(registers.candidate, CompactTable::offsetOfAliveCount()), TrustedImm32(StripedTable::fewestEntriesToSample)));
    isNotSampled.append(jit.branchIfNotCell(registers.key));
    isNotSampled.append(jit.branchIfNotString(registers.key));
    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(vm)), registers.candidate);
    jit.loadPtr(Address(registers.candidate, VM::offsetOfSlotOfMachineCode()), registers.candidate);
    const Address countdown(registers.candidate, StripedTable::offsetOfCountdownFromSlot);
    jit.load8(countdown, registers.hash);
    jit.sub32(TrustedImm32(1), registers.hash);
    jit.store8(registers.hash, countdown);
    isLeftToOperation.append(jit.branchTest32(CCallHelpers::Zero, registers.hash));
    isNotSampled.link(&jit);

    if (writesUnderLock(jit)) {
        JumpList isInUse = Ownership::tryEnterOrLock(jit, registers.owner, registers.hash, registers.candidate);
        jit.jump().linkTo(searches, &jit);
        isInUse.link(&jit);
    } else
        Ownership::branchIfReadByAll(jit, registers.owner, tag).linkTo(searches, &jit);
    if (method != TableMethod::MapSet) {
        emitLockForReading(jit, registers.owner, registers.hash, registers.candidate, isLeftToOperation);
        find([&] { emitUnlockAfterReading(jit, registers.owner, registers.candidate); });
    }
    isLeftToOperation.link(&jit);
}

StubSignature signatureOfTryGetCharactersInSharedMap(StubKey key) { return signatureOfFindCharactersInMap(key); }

// Answers with the empty value where it cannot tell.
void generateTryGetCharactersInSharedMap(StubAssembler& jit)
{
    const bool is8Bit = jit.key() == tryGetCharactersInSharedMap(true);
    const HashTableRegisters registers = HashTableRegisters::take(jit);
    const GPRReg length = jit.operand(2);
    auto callLeaf = [&](Entry leaf) {
        RELEASE_ASSERT(noOverlap(registers.cursor, registers.entry, registers.table, leafArgumentGPR(0), leafArgumentGPR(1), leafArgumentGPR(2)));
        jit.move(registers.owner, registers.cursor);
        jit.move(registers.key, registers.entry);
        jit.move(length, registers.table);
        jit.move(registers.cursor, leafArgumentGPR(0));
        jit.move(registers.entry, leafArgumentGPR(1));
        jit.move(registers.table, leafArgumentGPR(2));
        jit.move(TrustedImm32(is8Bit), leafArgumentGPR(3));
        jit.callLeaf(leaf);
        jit.move(GPRInfo::returnValueGPR, jit.result());
    };
    auto find = [&](const auto& unlock) {
        auto unlockAndReturn = [&] {
            unlock();
            jit.returnToCaller();
        };
        if (is8Bit) {
            HashTableExits exits;
            emitFindLatin1CharactersInHashTable(jit, registers, length, exits);
            JumpList valueIsWide;
            if (hasFoundExit(exits))
                emitLoadValueOfCompactTable(jit, registers, exits, valueIsWide, unlockAndReturn);
            emitAtExit(jit, exits.absent, [&] {
                unlock();
                returnConstant(jit, jsUndefined());
            });
            exits.unknown.link(&jit);
        }
        jit.store64(registers.owner, operandSetAside(0));
        callLeaf(Entry::operationAOTTryGetCharactersInLockedMap);
        jit.load64(operandSetAside(0), registers.owner);
        unlockAndReturn();
    };

    Jump isStriped = branchIfTableIsStriped(jit, registers);
    JumpList isInUse = Ownership::tryEnterOrLock(jit, registers.owner, registers.hash, registers.candidate, Ownership::Use::Read);
    find([&] { Ownership::leaveOrUnlock(jit, registers.owner, registers.candidate); });
    isInUse.link(&jit);
    JumpList isHeld;
    emitLockForReading(jit, registers.owner, registers.hash, registers.candidate, isHeld);
    find([&] { emitUnlockAfterReading(jit, registers.owner, registers.candidate); });
    isHeld.link(&jit);
    isStriped.link(&jit);
    callLeaf(Entry::operationAOTTryGetCharactersInStripedMap);
    jit.returnToCaller();
}

static void emitDelete(StubAssembler&, const HashTableRegisters&, CompactTableOwner);

static void emitDeleteFromSharedTable(StubAssembler& jit, CompactTableOwner owner)
{
    const HashTableRegisters registers = HashTableRegisters::take(jit);
    JumpList isLeftToOperation { branchIfTableIsStriped(jit, registers) };
    isLeftToOperation.append(Ownership::tryEnterOrLock(jit, registers.owner, registers.hash, registers.candidate));
    emitDelete(jit, registers, owner);
    isLeftToOperation.link(&jit);
}

void generateMethodOfSharedTable(StubAssembler& jit)
{
    const auto method = static_cast<TableMethod>(jit.key().form());
    const GPRReg owner = jit.operand(0);
    const GPRReg key = jit.operand(1);
    if (method != TableMethod::MapDelete && method != TableMethod::SetDelete)
        emitFindInSharedTable(jit, method);
    else
        emitDeleteFromSharedTable(jit, method == TableMethod::MapDelete ? CompactTableOwner::Map : CompactTableOwner::Set);
    auto call = [&](Entry entry, std::optional<GPRReg> value = std::nullopt) { emitCallTableOperation(jit, owner, key, entry, value); };
    switch (method) {
    case TableMethod::MapDelete:
    case TableMethod::SetDelete:
        return call(Entry::operationAOTSharedMapDelete);
    case TableMethod::MapGet:
        return call(Entry::operationAOTSharedMapGet);
    case TableMethod::MapHas:
    case TableMethod::SetHas:
        return call(Entry::operationAOTSharedMapHas);
    case TableMethod::MapSet:
        return call(Entry::operationAOTSharedMapSet, jit.operand(2));
    case TableMethod::SetAdd:
        return call(Entry::operationAOTSharedSetAdd);
    }
    RELEASE_ASSERT_NOT_REACHED();
}

StubSignature signatureOfNewMap(StubKey) { return StubSignature::withGPRResult({ }); }
StubSignature signatureOfNewSet(StubKey) { return StubSignature::withGPRResult({ }); }
StubSignature signatureOfNewWeakMap(StubKey) { return StubSignature::withGPRResult({ }); }
StubSignature signatureOfNewWeakSet(StubKey) { return StubSignature::withGPRResult({ }); }
StubSignature signatureOfNewIterator(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1), gprOf(StubRegister::A2) }); }

static void emitLoadValueInImage(StubAssembler& jit, const HashTableRegisters& registers, JumpList& isLeftToOperation)
{
    const GPRReg word = registers.candidate;
    jit.load32(Address(registers.table, CompactTable::offsetOfCapacity()), word);
    jit.add32(registers.entry, word);
    jit.load64(BaseIndex(registers.keys, word, CCallHelpers::TimesEight), word);
    Jump isCell = jit.branchIfCell(word);
    jit.move(word, jit.result());
    jit.returnToCaller();

    isCell.link(&jit);
    isLeftToOperation.append(jit.branchTest64(CCallHelpers::Zero, word));
    isLeftToOperation.append(jit.branchTest64(CCallHelpers::NonZero, word, TrustedImm32(static_cast<int32_t>(DataWord::tagMask))));
    jit.urshift64(TrustedImm32(DataWord::operandShift), word);
    jit.load32(BaseIndex(instanceGPR, word, CCallHelpers::TimesFour, static_cast<int32_t>(InstanceLayout::offsetOfStringCells - InstanceLayout::sizeOfStringCell)), word);
    isLeftToOperation.append(jit.branchTest32(CCallHelpers::Zero, word));
    decodeCell32(jit, word, jit.result());
    jit.returnToCaller();
}

static void emitGet(StubAssembler& jit, const HashTableRegisters& registers)
{
    HashTableExits exits;
    JumpList valueIsWide;
    auto returnValue = [&] {
        emitReturnValueOfNarrowKey(jit, registers, valueIsWide, [&] { jit.returnToCaller(); });
    };
    auto returnUndefined = [&] {
        returnConstant(jit, jsUndefined());
    };
    const ScopedLambda<void()> emitFound(returnValue);
    const ScopedLambda<void()> emitAbsent(returnUndefined);
    exits.emitFoundAmongNarrowKeys = &emitFound;
    exits.emitAbsent = &emitAbsent;
    if (keepsLastLookup(jit))
        emitReturnValueOfLastLookup(jit, registers, valueIsWide);
    emitFindInHashTable(jit, registers, { .comparison = keyComparisonOf(jit), .searchesTablesInImage = true, .findsHashedSubstrings = true }, exits);
    RELEASE_ASSERT(hasFoundExit(exits) || valueIsWide.empty());
    if (hasFoundExit(exits))
        emitLoadValueOfCompactTable(jit, registers, exits, valueIsWide, [&] { jit.returnToCaller(); });
    emitAtExit(jit, exits.foundInImage, [&] {
        emitLoadValueInImage(jit, registers, exits.unknown);
    });
    emitAtExit(jit, exits.absent, [&] {
        returnConstant(jit, jsUndefined());
    });
    emitAtExit(jit, exits.unknown, [&] {
        emitCallTableOperation(jit, registers, Entry::operationAOTMapGet, std::nullopt);
    });
}

static void emitDelete(StubAssembler& jit, const HashTableRegisters& taken, CompactTableOwner owner)
{
    const bool hasValues = owner == CompactTableOwner::Map;
    emitTestForKey(jit, taken, true, writesUnderLock(jit) ? Entry::operationAOTSharedMapDelete : hasValues ? Entry::operationAOTMapDelete : Entry::operationAOTSetDelete, [&](const HashTableRegisters& registers, JumpList& leftToOperation) {
        const GPRReg fourTimesAlive = registers.hash;
        const GPRReg used = registers.candidate;
        jit.load32(Address(registers.table, CompactTable::offsetOfAliveCount()), fourTimesAlive);
        jit.load32(Address(registers.table, CompactTable::offsetOfUsed()), used);
        jit.lshift32(TrustedImm32(2), fourTimesAlive);
        jit.add32(TrustedImm32(4), used);
        Jump keepsTable = jit.branch32(CCallHelpers::AboveOrEqual, fourTimesAlive, used);
        leftToOperation.append(jit.branch32(CCallHelpers::AboveOrEqual, used, TrustedImm32(CompactTable::minUsedToShrink + 4)));
        keepsTable.link(&jit);

        const GPRReg eightTags = registers.hash;
        const BaseIndex tagOfSlot(registers.table, registers.cursor, CCallHelpers::TimesOne, CompactTable::offsetOfIndex());
        JumpList keepsSlot;
        keepsSlot.append(jit.branchTest8(CCallHelpers::Zero, Address(registers.table, CompactTable::offsetOfIndexBits()), TrustedImm32(0xff)));
        keepsSlot.append(jit.branchTest8(CCallHelpers::NonZero, tagOfSlot, TrustedImm32(CompactTable::keyLeftHomeSlot)));
        jit.and32(TrustedImm32(~static_cast<int32_t>(CompactTable::slotsPerGroup - 1)), registers.cursor, eightTags);
        jit.load64(BaseIndex(registers.table, eightTags, CCallHelpers::TimesOne, CompactTable::offsetOfIndex()), eightTags);
        jit.not64(eightTags);
        keepsSlot.append(jit.branchTest64(CCallHelpers::Zero, eightTags, TrustedImm64(CompactTable::onesOfTags << 7)));
        jit.store8(TrustedImm32(0), tagOfSlot);
        keepsSlot.link(&jit);

        emitClearInColumn(jit, branchIfKeysAreWide(jit, registers), registers.keys, registers.entry);
        if (hasValues) {
            const GPRReg values = registers.keys;
            emitLoadValuesOfCompactTable(jit, registers, values);
            emitClearInColumn(jit, branchIfValuesAreWide(jit, registers), values, registers.entry);
        }
        jit.sub32(TrustedImm32(1), Address(registers.table, CompactTable::offsetOfAliveCount()));
        emitCountMoveOfEntries(jit, registers.hash);
    });
}

void generateMapGet(StubAssembler& jit) { emitGet(jit, HashTableRegisters::take(jit)); }
static void emitReturnPlaceOfEntry(StubAssembler& jit, const HashTableRegisters& registers, JumpList& hasNoValues)
{
    const GPRReg values = registers.keys;
    jit.sub64(registers.table, values);
    Jump isWide = jit.branchTest8(CCallHelpers::NonZero, Address(registers.table, CompactTable::offsetOfValueWidth()), TrustedImm32(static_cast<int32_t>(CompactTable::Width::Wide)));
    hasNoValues.append(jit.branchTest8(CCallHelpers::Zero, Address(registers.table, CompactTable::offsetOfValueWidth()), TrustedImm32(static_cast<int32_t>(CompactTable::Width::Narrow))));
    jit.getEffectiveAddress(BaseIndex(values, registers.entry, CCallHelpers::TimesFour, placeInMapHoldsNarrowValue), jit.result());
    jit.returnToCaller();

    isWide.link(&jit);
    jit.getEffectiveAddress(BaseIndex(values, registers.entry, CCallHelpers::TimesEight), jit.result());
    jit.returnToCaller();
}

// Falls through for any other key, and for a substring that keeps coming back: that one is better resolved, so that it keeps its hash.
static void emitFindSubstringByItsCharacters(StubAssembler& jit, const HashTableRegisters& registers)
{
    const GPRReg characters = registers.candidate;
    const GPRReg length = jit.clobberRegister(argumentGPR(1));
    RELEASE_ASSERT(noOverlap(registers.owner, registers.key, characters, length));
    JumpList isOther;
    isOther.append(jit.branchIfNotCell(registers.key));
    isOther.append(jit.branchIfNotString(registers.key));
    jit.loadPtr(Address(registers.key, JSString::offsetOfValue()), characters);
    isOther.append(jit.branchTestPtr(CCallHelpers::Zero, characters, TrustedImm32(JSRopeString::isSubstringInPointer)));
    // Its uses cannot be counted with a plain store.
    constexpr int32_t maxLengthHashedAgain = 48;
    isOther.append(jit.branch32(CCallHelpers::Above, Address(registers.key, JSRopeString::offsetOfLength()), TrustedImm32(maxLengthHashedAgain)));
    isOther.append(branchIfSurvivedCollection(jit, registers.key));
    load8BitCharactersOfSubstring(jit, registers.key, characters, length, isOther);
    jit.load32(Address(registers.key, JSRopeString::offsetOfLength()), length);
    jit.move(characters, jit.clobberOperand(1));
    jit.jumpToStub(findCharactersInMap());
    isOther.link(&jit);
}

void generateFindKeyInMap(StubAssembler& jit)
{
    const HashTableRegisters registers = HashTableRegisters::take(jit);
    HashTableExits exits;
    emitFindInHashTable(jit, registers, { .comparison = keyComparisonOf(jit) }, exits);
    if (hasFoundExit(exits)) {
        const bool everyoneKnowsTheWidth = exits.foundInCompactTable.empty();
        exits.foundInCompactTable.link(&jit);
        emitLoadValuesOfCompactTable(jit, registers, registers.keys, &exits.foundAmongNarrowKeys, &exits.foundAmongWideKeys, everyoneKnowsTheWidth);
        emitReturnPlaceOfEntry(jit, registers, exits.unknown);
    }
    emitAtExit(jit, exits.absent, [&] {
        jit.move(TrustedImm64(placeOfAbsentKeyInMap), jit.result());
        jit.returnToCaller();
    });
    emitAtExit(jit, exits.unknown, [&] {
        if (jit.options().usesThreads && keyComparisonOf(jit) != KeyComparison::Bits && !jit.options().useWideReferences)
            emitFindSubstringByItsCharacters(jit, registers);
        jit.move(TrustedImm64(placeInMapThatIsNotTold), jit.result());
        jit.returnToCaller();
    });
}

void generateFindCharactersInMap(StubAssembler& jit)
{
    const HashTableRegisters registers = HashTableRegisters::take(jit);
    const GPRReg length = jit.operand(2);
    const GPRReg result = jit.result();
    HashTableExits exits;
    emitFindLatin1CharactersInHashTable(jit, registers, length, exits);
    RELEASE_ASSERT(exits.foundInCompactTable.empty() && exits.foundAmongWideKeys.empty());
    emitAtExit(jit, exits.foundAmongNarrowKeys, [&] {
        const GPRReg values = registers.keys;
        jit.load32(Address(registers.table, CompactTable::offsetOfCapacity()), registers.cursor);
        jit.getEffectiveAddress(BaseIndex(registers.keys, registers.cursor, CCallHelpers::TimesFour), values);
        emitReturnPlaceOfEntry(jit, registers, exits.unknown);
    });
    emitAtExit(jit, exits.absent, [&] {
        jit.move(TrustedImm64(placeOfAbsentKeyInMap), result);
        jit.returnToCaller();
    });
    exits.unknown.link(&jit);
    RELEASE_ASSERT(noOverlap(registers.cursor, registers.entry, registers.table, leafArgumentGPR(0), leafArgumentGPR(1), leafArgumentGPR(2)));
    jit.move(registers.owner, registers.cursor);
    jit.move(registers.key, registers.entry);
    jit.move(length, registers.table);
    jit.move(registers.cursor, leafArgumentGPR(0));
    jit.move(registers.entry, leafArgumentGPR(1));
    jit.move(registers.table, leafArgumentGPR(2));
    jit.callLeaf(Entry::operationAOTFindCharacters8InMap);
    jit.move(GPRInfo::returnValueGPR, result);
    jit.returnToCaller();
}

void generateMapHas(StubAssembler& jit) { emitHas(jit, HashTableRegisters::take(jit), Entry::operationAOTMapHas); }
void generateMapSet(StubAssembler& jit) { emitInsert(jit, HashTableRegisters::take(jit), CompactTableOwner::Map); }
void generateSetAdd(StubAssembler& jit) { emitInsert(jit, HashTableRegisters::take(jit), CompactTableOwner::Set); }
void generateMapDelete(StubAssembler& jit) { emitDelete(jit, HashTableRegisters::take(jit), CompactTableOwner::Map); }
void generateSetDelete(StubAssembler& jit) { emitDelete(jit, HashTableRegisters::take(jit), CompactTableOwner::Set); }

void generateWeakMapGet(StubAssembler& jit) { emitLookupInWeakTable(jit, WeakTableLookup::MapGet); }
void generateWeakMapHas(StubAssembler& jit) { emitLookupInWeakTable(jit, WeakTableLookup::MapHas); }
void generateWeakSetHas(StubAssembler& jit) { emitLookupInWeakTable(jit, WeakTableLookup::SetHas); }

static void emitStoreFirstEntry(StubAssembler& jit, const HashTableRegisters& registers, CompactTable::Width width, ptrdiff_t offsetOfColumn, GPRReg value)
{
    const Address first(registers.table, static_cast<int32_t>(offsetOfColumn));
    if (width == CompactTable::Width::Wide) {
        jit.store64(value, first);
        return;
    }
    RELEASE_ASSERT(width == CompactTable::Width::Narrow);
    emitEncodeForNarrowColumn(jit, value, registers.candidate, nullptr);
    jit.store32(registers.candidate, first);
}

static void emitCreateTableWithEntry(StubAssembler& jit, const HashTableRegisters& registers, uint32_t capacity, CompactTable::Width keyWidth, CompactTable::Width valueWidth, std::optional<GPRReg> value, JumpList& isCreated, JumpList& slowPath)
{
    constexpr uint64_t oneEntryUsedAndAlive = 1ull << 32 | 1;
    constexpr ptrdiff_t offsetOfKeys = CompactTable::offsetOfIndex() + CompactTable::maxCapacityWithTags;
    static_assert(CompactTable::offsetOfAliveCount() == CompactTable::offsetOfUsed() + 4 && !(CompactTable::offsetOfUsed() % sizeof(uint64_t)) && !(CompactTable::offsetOfCapacity() % sizeof(uint64_t)));
    const ptrdiff_t offsetOfValues = offsetOfKeys + capacity * static_cast<ptrdiff_t>(keyWidth);
    const size_t size = CompactTable::initialSize(keyWidth, valueWidth, capacity);
    const GPRReg table = registers.table;
    const GPRReg allocator = registers.cursor;
    const GPRReg scratch = registers.keys;
    RELEASE_ASSERT(!(size % sizeof(uint64_t)) && value.has_value() == (valueWidth != CompactTable::Width::None));

    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(allocation.compactTableSpace)), allocator);
    jit.loadPtr(Address(allocator, CompleteSubspace::offsetOfAllocatorForSizeStep() + MarkedSpace::sizeClassToIndex(size) * sizeof(Allocator)), allocator);
    slowPath.append(jit.branchTestPtr(CCallHelpers::Zero, allocator));
    allocateCell(jit, table, allocator, scratch, slowPath);
    jit.load64(Address(instanceGPR, AOT_INSTANCE_OFFSET(allocation.compactTableHeader)), scratch);
    jit.store64(scratch, Address(table));
    jit.store64(TrustedImm64(oneEntryUsedAndAlive), Address(table, CompactTable::offsetOfUsed()));
    jit.store64(TrustedImm64(CompactTable::initialCapacityAndKinds(keyWidth, valueWidth, capacity)), Address(table, CompactTable::offsetOfCapacity()));
    jit.store64(registers.hash, Address(table, CompactTable::offsetOfIndex()));
    for (size_t offset = offsetOfKeys; offset < size; offset += sizeof(uint64_t))
        jit.store64(TrustedImm32(0), Address(table, static_cast<int32_t>(offset)));
    emitStoreFirstEntry(jit, registers, keyWidth, offsetOfKeys, registers.key);
    if (value)
        emitStoreFirstEntry(jit, registers, valueWidth, offsetOfValues, *value);
    isCreated.append(jit.jump());
}

static StubSignature signatureAfterLookup(StubKey key, std::initializer_list<Reg> operands)
{
    StubSignature signature = StubSignature::withGPRResult(operands);
    if (static_cast<CompactTableOwner>(key.form()) == CompactTableOwner::Map)
        signature.addOperand(argumentGPR(1));
    return signature;
}

StubSignature signatureOfNewCompactTable(StubKey key) { return signatureAfterLookup(key, { ownerOfHashTableGPR, argumentGPR(0), gprOf(hashTableRegisterPlan.hash) }); }
StubSignature signatureOfGrowCompactTable(StubKey key) { return signatureAfterLookup(key, { ownerOfHashTableGPR, argumentGPR(0) }); }

static HashTableRegisters registersAfterLookup(StubAssembler& jit, GPRReg hash)
{
    constexpr HashTableRegisterPlan plan = hashTableRegisterPlan;
    return {
        .owner = jit.operand(0),
        .key = jit.operand(1),
        .hash = hash,
        .table = jit.allocateScratch(plan.table),
        .cursor = jit.allocateScratch(plan.cursor),
        .keys = jit.allocateScratch(plan.keys),
        .entry = jit.allocateScratch(plan.entry),
        .candidate = jit.allocateScratch(plan.candidate),
    };
}

void generateNewCompactTable(StubAssembler& jit)
{
    using Width = CompactTable::Width;
    const auto owner = static_cast<CompactTableOwner>(jit.key().form());
    const HashTableRegisters registers = registersAfterLookup(jit, jit.clobberOperand(2));
    std::optional<GPRReg> value;
    if (owner == CompactTableOwner::Map)
        value = jit.operand(3);
    JumpList isCreated;
    JumpList slowPath;
    auto createTableWithKeys = [&](uint32_t capacity, Width keyWidth) {
        if (!value) {
            emitCreateTableWithEntry(jit, registers, capacity, keyWidth, Width::None, value, isCreated, slowPath);
            return;
        }
        JumpList valueIsWide;
        emitBranchUnlessNarrowColumnHolds(jit, *value, valueIsWide);
        emitCreateTableWithEntry(jit, registers, capacity, keyWidth, Width::Narrow, value, isCreated, slowPath);
        valueIsWide.link(&jit);
        emitCreateTableWithEntry(jit, registers, capacity, keyWidth, Width::Wide, value, isCreated, slowPath);
    };
    auto createTable = [&](uint32_t capacity) {
        JumpList keyIsWide;
        jit.urshift32(TrustedImm32(CompactTable::tagShiftOfTags), registers.hash);
        emitBranchUnlessNarrowColumnHolds(jit, registers.key, keyIsWide);
        createTableWithKeys(capacity, Width::Narrow);
        keyIsWide.link(&jit);
        createTableWithKeys(capacity, Width::Wide);
    };

    const Address reservedCapacity(registers.owner, JSMap::offsetOfDeletedPrefix());
    Jump isReserved = jit.branchTest32(CCallHelpers::NonZero, reservedCapacity);
    Label hasRoom = jit.label();
    createTable(CompactTable::initialCapacity);

    isReserved.link(&jit);
    jit.load32(reservedCapacity, registers.entry);
    slowPath.append(jit.branch32(CCallHelpers::Above, registers.entry, TrustedImm32(CompactTable::maxCapacityWithTags)));
    jit.branch32(CCallHelpers::BelowOrEqual, registers.entry, TrustedImm32(CompactTable::initialCapacity)).linkTo(hasRoom, &jit);
    createTable(CompactTable::maxCapacityWithTags);

    isCreated.link(&jit);
    jit.store32(TrustedImm32(0), reservedCapacity);
    fenceAfterAllocation(jit);
    jit.storePtr(registers.table, Address(registers.owner, offsetOfHashTableStorage()));
    // Other threads read without the lock that a table has no storage.
    if (writesUnderLock(jit))
        Ordering::fenceFully(jit);
    emitBarrierAndReturnOwner(jit, registers, registers.owner);

    slowPath.link(&jit);
    emitCallTableOperation(jit, registers, owner == CompactTableOwner::Map ? Entry::operationAOTMapSet : Entry::operationAOTSetAdd, value);
}

static void emitCopyWordsOfTable(StubAssembler& jit, GPRReg from, GPRReg to, GPRReg endOfFrom, GPRReg scratch)
{
    Label loop = jit.label();
    jit.load64(Address(from), scratch);
    jit.store64(scratch, Address(to));
    jit.addPtr(TrustedImm32(sizeof(uint64_t)), from);
    jit.addPtr(TrustedImm32(sizeof(uint64_t)), to);
    jit.branchPtr(CCallHelpers::Below, from, endOfFrom).linkTo(loop, &jit);
}

static void emitZeroWordsOfTable(StubAssembler& jit, GPRReg to, GPRReg end)
{
    Jump isDone = jit.branchPtr(CCallHelpers::AboveOrEqual, to, end);
    Label loop = jit.label();
    jit.store64(TrustedImm32(0), Address(to));
    jit.addPtr(TrustedImm32(sizeof(uint64_t)), to);
    jit.branchPtr(CCallHelpers::Below, to, end).linkTo(loop, &jit);
    isDone.link(&jit);
}

void generateGrowCompactTable(StubAssembler& jit)
{
    constexpr int32_t index = CompactTable::offsetOfIndex();
    static_assert(CompactTable::growthPlansPerValueWidth * sizeof(uint64_t) == static_cast<unsigned>(CompactTable::Width::Narrow) << 6);
    static_assert(sizeof(Allocator) == sizeof(uint64_t) && !static_cast<uint8_t>(CompactTable::Status::Live) && CompactTable::SlotFormat<CompactTable::SlotKind::Short>::entryBytes == 1);
    static_assert(CompactTable::offsetOfKeysShift() == CompactTable::offsetOfCapacity() + 5);
    const auto kindOfOwner = static_cast<CompactTableOwner>(jit.key().form());
    const HashTableRegisters registers = registersAfterLookup(jit, jit.allocateScratch(hashTableRegisterPlan.hash));
    const GPRReg owner = registers.owner;
    const GPRReg key = registers.key;
    const GPRReg table = registers.table;
    const GPRReg larger = registers.keys;
    const GPRReg count = registers.entry;
    const GPRReg to = registers.hash;
    const GPRReg scratch = registers.cursor;
    const GPRReg end = registers.candidate;
    const GPRReg from = table;
    std::optional<GPRReg> value;
    if (kindOfOwner == CompactTableOwner::Map)
        value = jit.operand(2);
    const GPRReg slot = value ? *value : jit.allocateScratch(StubRegister::A1);
    JumpList givesUp;
    AssemblyHelpers::FreeListRefill refill;
    Jump keyIsNotCell;
    Label keyFits;

    if (jit.options().useWideReferences) {
        emitCallTableOperation(jit, registers, value ? Entry::operationAOTMapSet : Entry::operationAOTSetAdd, value);
        return;
    }

    {
        const GPRReg growthPlan = to;
        const GPRReg allocator = scratch;
        jit.loadPtr(Address(owner, offsetOfHashTableStorage()), table);
        keyIsNotCell = jit.branchIfNotCell(key);
        givesUp.append(jit.branchIfType(key, HeapBigIntType));
        Jump keysAreWide = branchIfKeysAreWide(jit, registers);
        givesUp.append(jit.branchTest64(CCallHelpers::NonZero, key, TrustedImm32(MarkedBlock::atomSize - 1)));
        keysAreWide.link(&jit);
        keyFits = jit.label();
        jit.load32(Address(table, CompactTable::offsetOfUsed()), count);
        givesUp.append(jit.branch32(CCallHelpers::NotEqual, count, Address(table, CompactTable::offsetOfAliveCount())));
        givesUp.append(jit.branch32(CCallHelpers::AboveOrEqual, count, TrustedImm32(CompactTable::maxCountWithGrowthPlan)));
        givesUp.append(jit.branchTest8(CCallHelpers::NonZero, Address(instanceGPR, AOT_INSTANCE_OFFSET(mutatorShouldBeFenced))));
        if (value) {
            Jump valuesAreWide = branchIfValuesAreWide(jit, registers);
            emitBranchUnlessNarrowColumnHolds(jit, *value, givesUp);
            valuesAreWide.link(&jit);
        }
        jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(allocation.compactTableGrowthPlans)), scratch);
        givesUp.append(jit.branchTestPtr(CCallHelpers::Zero, scratch));
        jit.load8(Address(table, CompactTable::offsetOfValueWidth()), growthPlan);
        jit.lshift32(TrustedImm32(6), growthPlan);
        jit.add64(scratch, growthPlan);
        Jump keysAreNarrow = jit.branchTest8(CCallHelpers::Zero, Address(table, CompactTable::offsetOfKeysShift()), TrustedImm32(CompactTable::keysAreWide));
        jit.add64(TrustedImm32(CompactTable::growthPlansPerKeyWidth * sizeof(uint64_t)), growthPlan);
        keysAreNarrow.link(&jit);
        jit.load64(BaseIndex(growthPlan, count, CCallHelpers::TimesFour), growthPlan);

        jit.urshift64(growthPlan, TrustedImm32(CompactTable::sizeStepShiftOfGrowthPlan), allocator);
        jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(allocation.compactTableSpace)), end);
        jit.loadPtr(BaseIndex(end, allocator, CCallHelpers::TimesEight, CompleteSubspace::offsetOfAllocatorForSizeStep()), allocator);
        givesUp.append(jit.branchTestPtr(CCallHelpers::Zero, allocator));
        refill = allocateCellWithLateRefill(jit, larger, allocator, end, givesUp);

        jit.load64(Address(instanceGPR, AOT_INSTANCE_OFFSET(allocation.compactTableHeader)), scratch);
        jit.store64(scratch, Address(larger));
        jit.store64(TrustedImm32(0), Address(larger, CompactTable::offsetOfUsed()));
        jit.lshift64(TrustedImm32(64 - CompactTable::sizeStepShiftOfGrowthPlan), growthPlan);
        jit.urshift64(TrustedImm32(64 - CompactTable::sizeStepShiftOfGrowthPlan), growthPlan);
        jit.load8(Address(table, CompactTable::offsetOfKeysShift()), scratch);
        jit.and32(TrustedImm32(CompactTable::wasWalked), scratch);
        jit.lshift64(TrustedImm32(8 * 5), scratch);
        jit.or64(scratch, growthPlan);
        jit.store64(growthPlan, Address(larger, CompactTable::offsetOfCapacity()));
    }

    auto loadSizeOfIndex = [&](GPRReg shift, GPRReg size) {
        jit.move(TrustedImm32(2), size);
        jit.lshift64(shift, size);
    };
    JumpList hasIndex;
    jit.addPtr(TrustedImm32(index), larger, to);
    jit.load8(Address(larger, CompactTable::offsetOfIndexBits()), scratch);
    Jump getsSlots = jit.branchTest32(CCallHelpers::NonZero, scratch);
    JumpList keyIsNotString;
    keyIsNotString.append(jit.branchIfNotCell(key));
    keyIsNotString.append(jit.branchIfNotType(key, StringType));
    jit.loadPtr(Address(key, JSString::offsetOfValue()), end);
    jit.load32(Address(end, StringImpl::hashAndFlagsOffset()), end);
    jit.urshift32(TrustedImm32(StringImpl::s_flagCount + CompactTable::tagShiftOfTags), end);
    Jump hasTag = jit.jump();
    keyIsNotString.link(&jit);
    jit.preserving({ registers.hash }, [&] {
        emitHashOfKeyBits(jit, key, registers.hash, registers.candidate);
        jit.move(registers.hash, end);
    });
    jit.and32(TrustedImm32(CompactTable::hashMask), end);
    jit.urshift32(TrustedImm32(CompactTable::tagShiftOfTags), end);
    hasTag.link(&jit);
    jit.lshift32(count, TrustedImm32(3), scratch);
    jit.lshift64(scratch, end);
    jit.load64(Address(table, index), scratch);
    jit.or64(scratch, end);
    jit.store64(end, Address(to));
    jit.addPtr(TrustedImm32(CompactTable::maxCapacityWithTags), to);
    jit.addPtr(TrustedImm32(index + CompactTable::maxCapacityWithTags), table, from);
    hasIndex.append(jit.jump());

    getsSlots.link(&jit);
    jit.load8(Address(table, CompactTable::offsetOfIndexBits()), end);
    Jump keepsSlots = jit.branch32(CCallHelpers::Equal, end, scratch);
    loadSizeOfIndex(scratch, end);
    jit.add64(to, end);
    emitZeroWordsOfTable(jit, to, end);
    jit.load8(Address(table, CompactTable::offsetOfKeysShift()), scratch);
    jit.and32(TrustedImm32(CompactTable::keysShiftMask), scratch);
    loadSizeOfIndex(scratch, end);
    jit.add64(end, table, from);
    jit.addPtr(TrustedImm32(index), from);
    hasIndex.append(jit.jump());

    keepsSlots.link(&jit);
    loadSizeOfIndex(scratch, end);
    jit.addPtr(TrustedImm32(index), table, from);
    jit.add64(from, end);
    emitCopyWordsOfTable(jit, from, to, end, scratch);

    auto zeroRestOfColumn = [&](CCallHelpers::Scale scale) {
        jit.load32(Address(larger, CompactTable::offsetOfCapacity()), scratch);
        jit.sub32(count, scratch);
        jit.getEffectiveAddress(BaseIndex(to, scratch, scale), end);
        jit.addPtr(TrustedImm32(sizeof(uint64_t)), to);
        emitZeroWordsOfTable(jit, to, end);
    };
    auto branchIfLargerKeysAreWide = [&] {
        return jit.branchTest8(CCallHelpers::NonZero, Address(larger, CompactTable::offsetOfKeysShift()), TrustedImm32(CompactTable::keysAreWide));
    };
    hasIndex.link(&jit);
    {
        Jump keysAreWide = branchIfLargerKeysAreWide();
        jit.getEffectiveAddress(BaseIndex(from, count, CCallHelpers::TimesFour), end);
        emitCopyWordsOfTable(jit, from, to, end, scratch);
        encodeCellOfProgram(jit, key, scratch);
        jit.zeroExtend32ToWord(scratch, scratch);
        jit.store64(scratch, Address(to));
        zeroRestOfColumn(CCallHelpers::TimesFour);
        Jump hasKeys = jit.jump();

        keysAreWide.link(&jit);
        jit.getEffectiveAddress(BaseIndex(from, count, CCallHelpers::TimesEight), end);
        emitCopyWordsOfTable(jit, from, to, end, scratch);
        jit.store64(key, Address(to));
        zeroRestOfColumn(CCallHelpers::TimesEight);
        hasKeys.link(&jit);
    }
    if (value) {
        Jump valuesAreWide = jit.branchTest8(CCallHelpers::NonZero, Address(larger, CompactTable::offsetOfValueWidth()), TrustedImm32(static_cast<int32_t>(CompactTable::Width::Wide)));
        jit.getEffectiveAddress(BaseIndex(from, count, CCallHelpers::TimesFour), end);
        emitCopyWordsOfTable(jit, from, to, end, scratch);
        emitEncodeForNarrowColumn(jit, *value, scratch, nullptr);
        jit.zeroExtend32ToWord(scratch, scratch);
        jit.store64(scratch, Address(to));
        zeroRestOfColumn(CCallHelpers::TimesFour);
        Jump hasValues = jit.jump();

        valuesAreWide.link(&jit);
        jit.getEffectiveAddress(BaseIndex(from, count, CCallHelpers::TimesEight), end);
        emitCopyWordsOfTable(jit, from, to, end, scratch);
        jit.store64(*value, Address(to));
        zeroRestOfColumn(CCallHelpers::TimesEight);
        hasValues.link(&jit);
    }

    jit.loadPtr(Address(owner, offsetOfHashTableStorage()), table);
    jit.load8(Address(larger, CompactTable::offsetOfIndexBits()), scratch);
    Jump hasTags = jit.branchTest32(CCallHelpers::Zero, scratch);
    {
        const GPRReg entry = to;
        const GPRReg mask = end;
        const GPRReg keys = table;
        const GPRReg position = scratch;
        const GPRReg hash = key;
        jit.move(count, entry);
        jit.load8(Address(table, CompactTable::offsetOfIndexBits()), mask);
        Jump hasOtherEntries = jit.branch32(CCallHelpers::Equal, mask, scratch);
        jit.move(TrustedImm32(0), entry);
        hasOtherEntries.link(&jit);
        jit.move(TrustedImm32(1), mask);
        jit.lshift32(scratch, mask);
        jit.getEffectiveAddress(BaseIndex(larger, mask, CCallHelpers::TimesTwo, index), keys);
        jit.sub32(TrustedImm32(1), mask);

        Vector<GPRReg, 2> saved { key };
        if (value)
            saved.append(*value);
        auto emitIndexKeys = [&](CompactTable::Width keyWidth) {
            Label nextEntry = jit.label();
            Jump isNotCell;
            if (keyWidth == CompactTable::Width::Wide) {
                jit.load64(BaseIndex(keys, entry, CCallHelpers::TimesEight), hash);
                isNotCell = jit.branchIfNotCell(hash);
            } else {
                jit.load32(BaseIndex(keys, entry, CCallHelpers::TimesFour), hash);
                isNotCell = jit.branch32(CCallHelpers::Below, hash, TrustedImm32(minCell32));
                decodeCell32(jit, hash, hash);
            }
            Jump isNotString = jit.branchIfNotType(hash, StringType);
            jit.loadPtr(Address(hash, JSString::offsetOfValue()), hash);
            jit.load32(Address(hash, StringImpl::hashAndFlagsOffset()), hash);
            jit.urshift32(TrustedImm32(StringImpl::s_flagCount), hash);
            Label hasHash = jit.label();
            jit.and32(hash, mask, position);
            Jump homeIsTaken = jit.branchTest8(CCallHelpers::NonZero, BaseIndex(larger, position, CCallHelpers::TimesOne, index));
            Label hasSlot = jit.label();
            emitLoadTagOfSlot(jit, hash);
            jit.store8(hash, BaseIndex(larger, position, CCallHelpers::TimesOne, index));
            jit.getEffectiveAddress(BaseIndex(larger, mask, CCallHelpers::TimesOne, index + 1), slot);
            jit.store8(entry, BaseIndex(slot, position, CCallHelpers::TimesOne));
            jit.add32(TrustedImm32(1), entry);
            jit.branch32(CCallHelpers::BelowOrEqual, entry, count).linkTo(nextEntry, &jit);
            Jump isIndexed = jit.jump();

            homeIsTaken.link(&jit);
            emitMarkThatKeyLeftHomeSlot(jit, BaseIndex(larger, position, CCallHelpers::TimesOne, index));
            jit.and32(TrustedImm32(~static_cast<int32_t>(CompactTable::slotsPerGroup - 1)), position);
            Label probe = jit.label();
            jit.load64(BaseIndex(larger, position, CCallHelpers::TimesOne, index), slot);
            jit.not64(slot);
            jit.and64(TrustedImm64(CompactTable::onesOfTags << 7), slot);
            Jump hasFreeSlot = jit.branchTest64(CCallHelpers::NonZero, slot);
            jit.add32(TrustedImm32(CompactTable::slotsPerGroup), position);
            jit.and32(mask, position);
            jit.jump().linkTo(probe, &jit);

            hasFreeSlot.link(&jit);
            countTrailingZerosOfNonZero(jit, slot, slot);
            jit.urshift32(TrustedImm32(3), slot);
            jit.add32(slot, position);
            jit.jump().linkTo(hasSlot, &jit);

            isNotString.link(&jit);
            Jump isBigInt = jit.branchIfType(hash, HeapBigIntType);
            isNotCell.link(&jit);
            jit.preserving({ entry, mask }, [&] {
                emitHashOfKeyBits(jit, hash, registers.hash, registers.candidate);
                jit.move(registers.hash, hash);
            });
            jit.and32(TrustedImm32(CompactTable::hashMask), hash);
            jit.jump().linkTo(hasHash, &jit);

            isBigInt.link(&jit);
            jit.move(TrustedImm32(0), count);
            isIndexed.link(&jit);
        };
        jit.preserving(saved.span(), [&] {
            jit.recordClobbers(RegisterSet { hash, slot });
            Jump keysAreWide = branchIfLargerKeysAreWide();
            emitIndexKeys(CompactTable::Width::Narrow);
            Jump hasIndexedKeys = jit.jump();
            keysAreWide.link(&jit);
            emitIndexKeys(CompactTable::Width::Wide);
            hasIndexedKeys.link(&jit);
        });
        givesUp.append(jit.branchTest32(CCallHelpers::Zero, count));
        jit.loadPtr(Address(owner, offsetOfHashTableStorage()), table);
    }
    hasTags.link(&jit);

    jit.add32(TrustedImm32(1), count);
    jit.store32(count, Address(larger, CompactTable::offsetOfUsed()));
    jit.store32(count, Address(larger, CompactTable::offsetOfAliveCount()));
    // The collector may look at the table between any two of these stores: it sees a table without entries, then a replaced one without a successor.
    static_assert(CompactTable::offsetOfAliveCount() == CompactTable::offsetOfUsed() + static_cast<ptrdiff_t>(sizeof(uint32_t)));
    jit.store64(TrustedImm32(0), Address(table, CompactTable::offsetOfUsed()));
    if (writesUnderLock(jit))
        Ordering::fenceStores(jit);
    jit.store32(TrustedImm32(0), Address(table, CompactTable::offsetOfCapacity()));
    jit.storeFence();
    jit.store8(TrustedImm32(static_cast<int32_t>(CompactTable::Status::Replaced)), Address(table, CompactTable::offsetOfStatus()));
    jit.storeFence();
    jit.storePtr(larger, Address(table, CompactTable::offsetOfUsed()));
    jit.storePtr(larger, Address(owner, offsetOfHashTableStorage()));
    emitCountMoveOfEntries(jit, registers.candidate);
    Jump fullTableNeedsBarrier = branchIfBarrierIsNeeded(jit, table, registers.candidate);
    Label fullTableIsRemembered = jit.label();
    emitBarrierAndReturnOwner(jit, registers, owner);

    fullTableNeedsBarrier.link(&jit);
    jit.emitFunctionPrologue();
    jit.move(table, gprOf(firstStubOperandRegister));
    jit.callStub(writeBarrier());
    jit.emitFunctionEpilogue();
    jit.jump().linkTo(fullTableIsRemembered, &jit);

    emitLateRefill(jit, refill, givesUp);
    keyIsNotCell.link(&jit);
    branchIfKeysAreWide(jit, registers).linkTo(keyFits, &jit);
    givesUp.link(&jit);
    emitCallTableOperation(jit, registers, value ? Entry::operationAOTMapSet : Entry::operationAOTSetAdd, value);
}

StubSignature signatureOfMapNextFrontEnd(StubKey) { return operationFrontEndSignature(4); }
StubSignature signatureOfSetNextFrontEnd(StubKey) { return operationFrontEndSignature(4); }

static void emitNextFrontEnd(StubAssembler& jit, CompactTableOwner kind, Entry rawOperation)
{
    static_assert(JSMap::Helper::capacityIndex() == JSSet::Helper::capacityIndex() && JSMap::Helper::hashTableStartIndex() == JSSet::Helper::hashTableStartIndex());
    static_assert(JSMap::Helper::aliveEntryCountIndex() == JSSet::Helper::aliveEntryCountIndex() && JSMap::Helper::deletedEntryCountIndex() == JSSet::Helper::deletedEntryCountIndex());
    const bool hasValues = kind == CompactTableOwner::Map;
    const GPRReg owner = jit.operand(0);
    const GPRReg table = jit.operand(1);
    const GPRReg entry = jit.operand(2);
    const GPRReg results = jit.operand(3);
    const GPRReg storage = jit.allocateScratch(StubRegister::T9);
    const GPRReg column = jit.allocateScratch(StubRegister::T11);
    const GPRReg used = jit.allocateScratch(StubRegister::T12);
    const GPRReg word = jit.allocateScratch(isARM64() ? StubRegister::T13 : StubRegister::R0);
    RELEASE_ASSERT(noOverlap(owner, table, entry, results, storage, column, used, word));
    const Address flags(storage, CompactTable::offsetOfKeysShift());
    JumpList callsOperation;
    JumpList meetsLongRun;
    JumpList hasNoEntry;
    JumpList hasEntry;
    const GPRReg endOfRead = table;

    auto decodeNarrow = [&] {
        Jump isImmediate = jit.branch32(CCallHelpers::Below, word, TrustedImm32(minCell32));
        decodeCell32(jit, word, word);
        isImmediate.link(&jit);
    };
    const Address deletedPrefix(owner, JSMap::offsetOfDeletedPrefix());
    auto findUsedEntry = [&](bool isCompactTable, NOESCAPE const Invocable<Jump(bool)> auto& branchIfEntryIs) {
        constexpr bool alive = true;
        Label loop = jit.label();
        hasNoEntry.append(jit.branch32(CCallHelpers::AboveOrEqual, entry, used));
        JumpList isAlive;
        isAlive.append(branchIfEntryIs(alive));
        if (isCompactTable) {
            jit.load32(deletedPrefix, word);
            Jump isBehind = jit.branch32(CCallHelpers::Above, entry, word);
            Jump isAtMark = jit.branch32(CCallHelpers::Equal, entry, word);
            jit.move(word, entry);
            jit.jump().linkTo(loop, &jit);

            isBehind.link(&jit);
            jit.add32(TrustedImm32(1 + CompactTable::deletedEntriesReadByStub), entry, endOfRead);
            Jump endsInTable = jit.branch32(CCallHelpers::BelowOrEqual, endOfRead, used);
            jit.move(used, endOfRead);
            endsInTable.link(&jit);
            Label behindPrefix = jit.label();
            jit.add32(TrustedImm32(1), entry);
            Jump isAtEndOfRead = jit.branch32(CCallHelpers::AboveOrEqual, entry, endOfRead);
            branchIfEntryIs(!alive).linkTo(behindPrefix, &jit);
            isAlive.append(jit.jump());

            isAtEndOfRead.link(&jit);
            hasNoEntry.append(jit.branch32(CCallHelpers::AboveOrEqual, entry, used));
            meetsLongRun.append(jit.jump());

            isAtMark.link(&jit);
            jit.add32(TrustedImm32(1), word);
            jit.store32(word, deletedPrefix);
        }
        jit.add32(TrustedImm32(1), entry);
        jit.jump().linkTo(loop, &jit);
        isAlive.link(&jit);
    };

    jit.zeroExtend32ToWord(entry, entry);
    jit.loadPtr(Address(owner, offsetOfHashTableStorage()), storage);
    Jump isCurrent = jit.branchPtr(CCallHelpers::Equal, storage, table);
    callsOperation.append(jit.branchTestPtr(CCallHelpers::NonZero, storage));
    hasNoEntry.append(jit.jump());

    isCurrent.link(&jit);
    Jump isOrdinary = jit.branch8(CCallHelpers::Equal, Address(storage, JSCell::typeInfoTypeOffset()), TrustedImm32(JSCellButterflyType));
    callsOperation.append(jit.branchTest8(CCallHelpers::NonZero, flags, TrustedImm32(CompactTable::keysAreInImage)));
    jit.load8(flags, word);
    jit.and32(TrustedImm32(CompactTable::keysShiftMask), word);
    jit.move(TrustedImm32(2), column);
    jit.lshift64(word, column);
    jit.add64(storage, column);
    jit.addPtr(TrustedImm32(CompactTable::offsetOfIndex()), column);
    jit.load32(Address(storage, CompactTable::offsetOfUsed()), used);
    Jump keysAreWide = jit.branchTest8(CCallHelpers::NonZero, flags, TrustedImm32(CompactTable::keysAreWide));

    findUsedEntry(true, [&](bool alive) {
        jit.load32(BaseIndex(column, entry, CCallHelpers::TimesFour), word);
        return jit.branchTest32(alive ? CCallHelpers::NonZero : CCallHelpers::Zero, word);
    });
    decodeNarrow();
    if (hasValues) {
        jit.load32(Address(storage, CompactTable::offsetOfCapacity()), used);
        jit.getEffectiveAddress(BaseIndex(column, used, CCallHelpers::TimesFour), column);
    }
    Jump hasKey = jit.jump();

    keysAreWide.link(&jit);
    findUsedEntry(true, [&](bool alive) {
        jit.load64(BaseIndex(column, entry, CCallHelpers::TimesEight), word);
        return jit.branchTest64(alive ? CCallHelpers::NonZero : CCallHelpers::Zero, word);
    });
    if (hasValues) {
        jit.load32(Address(storage, CompactTable::offsetOfCapacity()), used);
        jit.getEffectiveAddress(BaseIndex(column, used, CCallHelpers::TimesEight), column);
    }

    hasKey.link(&jit);
    jit.store64(word, Address(results));
    Jump isMarked = jit.branchTest8(CCallHelpers::NonZero, flags, TrustedImm32(CompactTable::wasWalked));
    jit.load8(flags, word);
    jit.or32(TrustedImm32(CompactTable::wasWalked), word);
    jit.store8(word, flags);
    isMarked.link(&jit);
    if (hasValues) {
        Jump valuesAreWide = jit.branchTest8(CCallHelpers::NonZero, Address(storage, CompactTable::offsetOfValueWidth()), TrustedImm32(static_cast<int32_t>(CompactTable::Width::Wide)));
        jit.load32(BaseIndex(column, entry, CCallHelpers::TimesFour), word);
        decodeNarrow();
        jit.store64(word, Address(results, sizeof(EncodedJSValue)));
        hasEntry.append(jit.jump());

        valuesAreWide.link(&jit);
        jit.load64(BaseIndex(column, entry, CCallHelpers::TimesEight), word);
        jit.store64(word, Address(results, sizeof(EncodedJSValue)));
    }
    hasEntry.append(jit.jump());

    isOrdinary.link(&jit);
    const GPRReg deletedValue = owner;
    const GPRReg position = table;
    constexpr int32_t data = JSCellButterfly::offsetOfData();
    constexpr int32_t wordSize = sizeof(EncodedJSValue);
    const int32_t entrySize = hasValues ? JSMap::Helper::EntrySize : JSSet::Helper::EntrySize;
    jit.load32(Address(storage, data + JSMap::Helper::aliveEntryCountIndex() * wordSize), used);
    jit.load32(Address(storage, data + JSMap::Helper::deletedEntryCountIndex() * wordSize), word);
    jit.add32(word, used);
    jit.load32(Address(storage, data + JSMap::Helper::capacityIndex() * wordSize), word);
    jit.getEffectiveAddress(BaseIndex(storage, word, CCallHelpers::TimesEight, data + JSMap::Helper::hashTableStartIndex() * wordSize), column);
    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(vm)), deletedValue);
    jit.loadPtr(Address(deletedValue, VM::offsetOfOrderedHashTableDeletedValue()), deletedValue);
    findUsedEntry(false, [&](bool alive) {
        jit.mul32(TrustedImm32(entrySize), entry, position);
        jit.load64(BaseIndex(column, position, CCallHelpers::TimesEight), word);
        return jit.branch64(alive ? CCallHelpers::NotEqual : CCallHelpers::Equal, word, deletedValue);
    });
    jit.store64(word, Address(results));
    if (hasValues) {
        jit.load64(BaseIndex(column, position, CCallHelpers::TimesEight, wordSize), word);
        jit.store64(word, Address(results, wordSize));
    }

    hasEntry.link(&jit);
    jit.move(entry, jit.secondResult());
    jit.move(TrustedImm32(1), jit.result());
    jit.returnToCaller();

    hasNoEntry.link(&jit);
    jit.store64(TrustedImm64(JSValue::encode(jsUndefined())), Address(results));
    if (hasValues)
        jit.store64(TrustedImm64(JSValue::encode(jsUndefined())), Address(results, wordSize));
    jit.move(TrustedImm32(0), jit.secondResult());
    jit.move(TrustedImm32(0), jit.result());
    jit.returnToCaller();

    meetsLongRun.link(&jit);
    jit.move(storage, table);
    callsOperation.link(&jit);
    jit.tailCallOperation(rawOperation, OperationCall::FirstArgument::Instance);
}

StubSignature signatureOfNextSetElement(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1) }); }
StubSignature signatureOfStepNativeIteratorFrontEnd(StubKey) { return operationFrontEndSignature(1); }

static void emitStepOfIterator(StubAssembler& jit, CompactTableOwner kind)
{
    static_assert(static_cast<uint32_t>(JSMapIterator::Field::Entry) == static_cast<uint32_t>(JSSetIterator::Field::Entry) && static_cast<uint32_t>(JSMapIterator::Field::IteratedObject) == static_cast<uint32_t>(JSSetIterator::Field::IteratedObject) && static_cast<uint32_t>(JSMapIterator::Field::Storage) == static_cast<uint32_t>(JSSetIterator::Field::Storage));
    const bool storesPair = kind == CompactTableOwner::Map;
    static_assert(CompactTable::keysShiftMask == 31, "a shift by 32 bits drops the other flags");
    constexpr int32_t kindMask = static_cast<uint8_t>(~CompactTable::keysShiftMask);
    constexpr int32_t walkedNarrowKeys = CompactTable::wasWalked;
    constexpr int32_t walkedWideKeys = CompactTable::wasWalked | CompactTable::keysAreWide;
    const GPRReg iterator = jit.operand(0);
    const GPRReg table = jit.allocateScratch(StubRegister::T9);
    const GPRReg column = jit.allocateScratch(StubRegister::T10);
    const GPRReg entry = jit.allocateScratch(StubRegister::T11);
    const GPRReg owner = jit.allocateScratch(StubRegister::T14);
    const GPRReg element = jit.result();
    const GPRReg shift = owner;
    RELEASE_ASSERT(noOverlap(iterator, table, column, entry, owner, element, instanceGPR));
    auto fieldOf = [&](JSSetIterator::Field field) { return Address(iterator, static_cast<int32_t>(JSInternalFieldObjectImpl<>::offsetOfInternalField(static_cast<unsigned>(field)))); };
    const Address entryPayload = fieldOf(JSSetIterator::Field::Entry);
    const Address flags(table, CompactTable::offsetOfKeysShift());
    const Address used(table, CompactTable::offsetOfUsed());
    const Address deletedPrefix(owner, JSMap::offsetOfDeletedPrefix());
    JumpList callsOperation;
    JumpList hasNoElement;

    auto returnNextKey = [&](bool isWide) {
        auto loadKey = [&] {
            if (isWide)
                jit.load64(BaseIndex(column, entry, CCallHelpers::TimesEight, CompactTable::offsetOfIndex()), element);
            else
                jit.load32(BaseIndex(column, entry, CCallHelpers::TimesFour, CompactTable::offsetOfIndex()), element);
        };
        auto decodeNarrow = [&](GPRReg word) {
            Jump isImmediate = jit.branch32(CCallHelpers::Below, word, TrustedImm32(minCell32));
            decodeCell32(jit, word, word);
            isImmediate.link(&jit);
        };
        auto returnKey = [&] {
            if (!isWide)
                decodeNarrow(element);
            if (storesPair) {
                const GPRReg value = jit.secondResult();
                auto returnEntry = [&] {
                    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(iteration.reusedEntryPair)), owner);
                    jit.loadPtr(Address(owner, JSObject::butterflyOffset()), column);
                    jit.store64(element, Address(column));
                    jit.store64(value, Address(column, sizeof(EncodedJSValue)));
                    jit.move(owner, element);
                    jit.move(TrustedImm32(0), jit.secondResult());
                    jit.returnToCaller();
                };
                RELEASE_ASSERT(noOverlap(value, table, column, entry, owner, element, instanceGPR));
                jit.load32(Address(table, CompactTable::offsetOfCapacity()), owner);
                jit.getEffectiveAddress(BaseIndex(column, owner, isWide ? CCallHelpers::TimesEight : CCallHelpers::TimesFour, CompactTable::offsetOfIndex()), column);
                Jump valuesAreWide = jit.branchTest8(CCallHelpers::NonZero, Address(table, CompactTable::offsetOfValueWidth()), TrustedImm32(static_cast<int32_t>(CompactTable::Width::Wide)));
                jit.load32(BaseIndex(column, entry, CCallHelpers::TimesFour), value);
                decodeNarrow(value);
                returnEntry();

                valuesAreWide.link(&jit);
                jit.load64(BaseIndex(column, entry, CCallHelpers::TimesEight), value);
                returnEntry();
                return;
            }
            jit.returnToCaller();
        };
        jit.load32(entryPayload, entry);
        hasNoElement.append(jit.branch32(CCallHelpers::AboveOrEqual, entry, used));
        jit.move(TrustedImm32(2), column);
        jit.lshift32(shift, column);
        jit.add64(table, column);
        loadKey();
        Jump isDeleted = jit.branchTest64(CCallHelpers::Zero, element);
        jit.add32(TrustedImm32(1), entryPayload);
        returnKey();

        isDeleted.link(&jit);
        jit.loadPtr(fieldOf(JSSetIterator::Field::IteratedObject), owner);
        Label scan = jit.label();
        jit.load32(deletedPrefix, element);
        Jump isBehindPrefix = jit.branch32(CCallHelpers::Above, entry, element);
        Jump isAtPrefix = jit.branch32(CCallHelpers::Equal, entry, element);
        jit.move(element, entry);
        Jump hasPassedPrefix = jit.jump();
        isAtPrefix.link(&jit);
        jit.add32(TrustedImm32(1), element);
        jit.store32(element, deletedPrefix);
        isBehindPrefix.link(&jit);
        jit.add32(TrustedImm32(1), entry);
        hasPassedPrefix.link(&jit);
        hasNoElement.append(jit.branch32(CCallHelpers::AboveOrEqual, entry, used));
        loadKey();
        jit.branchTest64(CCallHelpers::Zero, element).linkTo(scan, &jit);
        jit.add32(TrustedImm32(1), entry, owner);
        jit.store32(owner, entryPayload);
        returnKey();
    };

    if (storesPair) {
        callsOperation.append(jit.branch8(CCallHelpers::NotEqual, Address(iterator, JSCell::typeInfoTypeOffset()), TrustedImm32(JSMapIteratorType)));
        callsOperation.append(jit.branch32(CCallHelpers::NotEqual, fieldOf(JSSetIterator::Field::Kind), TrustedImm32(static_cast<int32_t>(IterationKind::Entries))));
        jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(iteration.reusedEntryPair)), owner);
        callsOperation.append(jit.branchTestPtr(CCallHelpers::Zero, owner));
        callsOperation.append(jit.branch8(CCallHelpers::NotEqual, Address(owner, JSCell::indexingTypeAndMiscOffset()), TrustedImm32(ArrayWithContiguous)));
        callsOperation.append(branchIfBarrierIsNeeded(jit, owner, column));
    }
    jit.loadPtr(fieldOf(JSSetIterator::Field::Storage), table);
    jit.loadPtr(fieldOf(JSSetIterator::Field::IteratedObject), owner);
    callsOperation.append(jit.branchPtr(CCallHelpers::NotEqual, table, Address(owner, offsetOfHashTableStorage())));
    hasNoElement.append(jit.branchTestPtr(CCallHelpers::Zero, table));
    callsOperation.append(jit.branch8(CCallHelpers::Equal, Address(table, JSCell::typeInfoTypeOffset()), TrustedImm32(JSCellButterflyType)));
    jit.load8(flags, shift);
    Label hasFlags = jit.label();
    jit.and32(TrustedImm32(kindMask), shift, element);
    Jump isNotWalkedAndWide = jit.branch32(CCallHelpers::NotEqual, element, TrustedImm32(walkedWideKeys));
    returnNextKey(true);

    isNotWalkedAndWide.link(&jit);
    Jump isNotWalkedAndNarrow = jit.branch32(CCallHelpers::NotEqual, element, TrustedImm32(walkedNarrowKeys));
    returnNextKey(false);

    isNotWalkedAndNarrow.link(&jit);
    callsOperation.append(jit.branchTest32(CCallHelpers::NonZero, shift, TrustedImm32(CompactTable::keysAreInImage)));
    jit.or32(TrustedImm32(CompactTable::wasWalked), shift);
    jit.store8(shift, flags);
    jit.jump().linkTo(hasFlags, &jit);

    hasNoElement.link(&jit);
    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(vm)), element);
    jit.loadPtr(Address(element, VM::offsetOfOrderedHashTableSentinel()), element);
    jit.storePtr(element, fieldOf(JSSetIterator::Field::Storage));
    if (storesPair)
        jit.move(TrustedImm32(0), jit.secondResult());
    jit.returnToCaller();

    callsOperation.link(&jit);
    if (storesPair)
        jit.tailCallOperation(Entry::RawStepNativeIterator, OperationCall::FirstArgument::Instance);
    else
        jit.callOperationAndReturn(Entry::operationAOTNextSetElement, { .saves = OperationCall::Saves::CallerSavedRegisters, .checksException = false });
}

void generateNextSetElement(StubAssembler& jit) { emitStepOfIterator(jit, CompactTableOwner::Set); }

void generateStepNativeIteratorFrontEnd(StubAssembler& jit)
{
    // The step takes no lock, and the Threads of a VM would have one pair, though they take turns at any poll.
    if (jit.options().usesThreads)
        return jit.tailCallOperation(Entry::RawStepNativeIterator, OperationCall::FirstArgument::Instance);
    emitStepOfIterator(jit, CompactTableOwner::Map);
}

StubSignature signatureOfNewLockedTable(StubKey key) { return signatureOfNewCompactTable(key); }
StubSignature signatureOfGrowLockedTable(StubKey key) { return signatureOfGrowCompactTable(key); }
void generateNewLockedTable(StubAssembler& jit) { generateNewCompactTable(jit); }
void generateGrowLockedTable(StubAssembler& jit) { generateGrowCompactTable(jit); }

// The second result is the entry.
StubSignature signatureOfTryStepSharedTable(StubKey)
{
    StubSignature signature = StubSignature::withGPRResult({ gprOf(StubRegister::A1), gprOf(StubRegister::A2), gprOf(StubRegister::A3), gprOf(StubRegister::A4) });
    signature.result = StubResult::TwoGPRs;
    signature.secondResult = gprOf(StubRegister::T9);
    return signature;
}

struct SharedTableWalk {
    GPRReg owner;
    GPRReg table;
    GPRReg entry;
    GPRReg column;
    GPRReg word;
    JumpList isOtherTable { };
    JumpList wasNotWalked { };
    JumpList isAtEnd { };
    JumpList isDeleted { };
    JumpList failed { };
};

// Takes no lock. An entry of a table that has been walked stays in its place for as long as the table is live. A section that replaces the table
// clears its counts, sets its status and then stores a pointer over them. So a count other than zero holds if the table is live afterwards.
static void emitReadEntryOfSharedTable(StubAssembler& jit, SharedTableWalk& walk, bool hasValues, NOESCAPE const ScopedLambda<void(bool isKey)>& takeWord)
{
    const GPRReg table = walk.table;
    const GPRReg column = walk.column;
    const GPRReg word = walk.word;
    const Address flags(table, CompactTable::offsetOfKeysShift());
    const Address used(table, CompactTable::offsetOfUsed());
    JumpList& failed = walk.failed;
    auto failUnlessStillLive = [&] {
        failed.append(CellLockAssembler::branchIfLocked(jit, walk.owner, column));
        failed.append(jit.branchTest8(CCallHelpers::NonZero, Address(table, CompactTable::offsetOfStatus())));
    };

    walk.isOtherTable.append(jit.branchPtr(CCallHelpers::NotEqual, table, Address(walk.owner, offsetOfHashTableStorage())));
    failed.append(jit.branchIfType(table, JSCellButterflyType));
    jit.load8(flags, word);
    jit.and32(TrustedImm32(CompactTable::keysAreInImage | CompactTable::wasWalked), word, column);
    walk.wasNotWalked.append(jit.branch32(CCallHelpers::NotEqual, column, TrustedImm32(CompactTable::wasWalked)));
    CellLockAssembler::acquireFence(jit);
    jit.load32(used, column);
    Jump isUsed = jit.branch32(CCallHelpers::Below, walk.entry, column);
    failed.append(jit.branchTest32(CCallHelpers::Zero, column));
    failUnlessStillLive();
    walk.isAtEnd.append(jit.jump());

    isUsed.link(&jit);
    failUnlessStillLive();
    static_assert(CompactTable::keysShiftMask == 31, "a shift by 32 bits drops the other flags");
    jit.move(TrustedImm32(2), column);
    jit.lshift32(word, column);
    jit.add64(table, column);

    auto copyFromColumn = [&](Jump isWide, bool isKey) {
        auto finish = [&](CCallHelpers::Scale scale) {
            (isKey ? walk.isDeleted : failed).append(jit.branchTest64(CCallHelpers::Zero, word));
            takeWord(isKey);
            if (isKey && hasValues) {
                jit.load32(Address(table, CompactTable::offsetOfCapacity()), word);
                CellLockAssembler::acquireFence(jit);
                failed.append(jit.branchTest8(CCallHelpers::NonZero, Address(table, CompactTable::offsetOfStatus())));
                jit.getEffectiveAddress(BaseIndex(column, word, scale), column);
            }
        };
        jit.load32(BaseIndex(column, walk.entry, CCallHelpers::TimesFour, CompactTable::offsetOfIndex()), word);
        Jump isImmediate = jit.branch32(CCallHelpers::Below, word, TrustedImm32(minCell32));
        decodeCell32(jit, word, word);
        isImmediate.link(&jit);
        finish(CCallHelpers::TimesFour);
        Jump isCopied = jit.jump();
        isWide.link(&jit);
        jit.load64(BaseIndex(column, walk.entry, CCallHelpers::TimesEight, CompactTable::offsetOfIndex()), word);
        finish(CCallHelpers::TimesEight);
        isCopied.link(&jit);
    };
    copyFromColumn(jit.branchTest8(CCallHelpers::NonZero, flags, TrustedImm32(CompactTable::keysAreWide)), true);
    if (hasValues)
        copyFromColumn(jit.branchTest8(CCallHelpers::NonZero, Address(table, CompactTable::offsetOfValueWidth()), TrustedImm32(static_cast<int32_t>(CompactTable::Width::Wide))), false);
    failed.append(jit.branch32(CCallHelpers::AboveOrEqual, walk.entry, used));
    failUnlessStillLive();
}

// The read that follows finds out whether the table was still live. C++ is faster over a long run.
static void emitPassOverDeletedEntry(StubAssembler& jit, SharedTableWalk& walk, Label reads)
{
    std::exchange(walk.isDeleted, { }).link(&jit);
    jit.add32(TrustedImm32(1), walk.entry);
    jit.branchTest32(CCallHelpers::NonZero, walk.entry, TrustedImm32(7)).linkTo(reads, &jit);
    walk.failed.append(jit.jump());
}

// Under the lock, so that nobody is compacting the table. Falls through if it cannot.
static void emitMarkSharedTableAsWalked(StubAssembler& jit, const SharedTableWalk& walk, Label retry)
{
    const Address flags(walk.table, CompactTable::offsetOfKeysShift());
    JumpList cannot { jit.branchTest8(CCallHelpers::NonZero, flags, TrustedImm32(CompactTable::keysAreInImage)) };
    emitLockForReading(jit, walk.owner, walk.word, walk.column, cannot);
    Jump isReplaced = jit.branchPtr(CCallHelpers::NotEqual, walk.table, Address(walk.owner, offsetOfHashTableStorage()));
    jit.load8(flags, walk.word);
    jit.or32(TrustedImm32(CompactTable::wasWalked), walk.word);
    jit.store8(walk.word, flags);
    isReplaced.link(&jit);
    emitUnlockAfterReading(jit, walk.owner, walk.column);
    jit.jump().linkTo(retry, &jit);
    cannot.link(&jit);
}

void generateTryStepSharedTable(StubAssembler& jit)
{
    const GPRReg results = jit.operand(3);
    SharedTableWalk walk { jit.operand(0), jit.operand(1), jit.secondResult(), jit.allocateScratch(StubRegister::T11), jit.result() };
    auto answer = [&](SharedTableStep step) {
        jit.move(TrustedImm32(static_cast<int32_t>(step)), jit.result());
        jit.returnToCaller();
    };

    jit.zeroExtend32ToWord(jit.operand(2), walk.entry);
    Label retry = jit.label();
    emitReadEntryOfSharedTable(jit, walk, jit.key() == tryStepSharedTable(false), [&](bool isKey) {
        jit.store64(walk.word, Address(results, isKey ? 0 : sizeof(EncodedJSValue)));
    });
    const ptrdiff_t lastStep = VM::offsetOfAOTState() + OBJECT_OFFSETOF(VMState, lastSharedStep);
    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(vm)), walk.column);
    jit.storePtr(walk.owner, Address(walk.column, lastStep + OBJECT_OFFSETOF(VMState::SharedStep, collection)));
    jit.storePtr(walk.table, Address(walk.column, lastStep + OBJECT_OFFSETOF(VMState::SharedStep, table)));
    answer(SharedTableStep::HasThatEntry);
    emitPassOverDeletedEntry(jit, walk, retry);

    walk.isOtherTable.link(&jit);
    walk.failed.append(jit.branchTestPtr(CCallHelpers::NonZero, Address(walk.owner, offsetOfHashTableStorage())));
    walk.failed.append(jit.branchIfCell(walk.table));
    walk.isAtEnd.link(&jit);
    jit.store64(TrustedImm32(JSValue::ValueUndefined), Address(results));
    jit.store64(TrustedImm32(JSValue::ValueUndefined), Address(results, sizeof(EncodedJSValue)));
    answer(SharedTableStep::IsAtEnd);

    walk.wasNotWalked.link(&jit);
    emitMarkSharedTableAsWalked(jit, walk, retry);
    walk.failed.link(&jit);
    answer(SharedTableStep::Unknown);
}

StubSignature signatureOfStepSharedIterator(StubKey) { return StubSignature::withGPRResult({ gprOf(StubRegister::A1) }); }

// The iterator is locked, and what it walks is read without a lock.
void generateStepSharedIterator(StubAssembler& jit)
{
    if (!jit.options().usesThreads)
        return jit.breakpoint();
    const bool goesByKind = jit.key() == stepSharedIterator();
    const GPRReg iterator = jit.clobberOperand(0);
    const GPRReg result = jit.result();
    const GPRReg key = jit.allocateScratch(StubRegister::A2);
    const GPRReg iterated = jit.allocateScratch(StubRegister::T9);
    const GPRReg index = jit.allocateScratch(StubRegister::T10);
    const GPRReg scratch = jit.allocateScratch(StubRegister::T11);
    const GPRReg table = jit.allocateScratch(StubRegister::T14);
    RELEASE_ASSERT(noOverlap(iterator, result, key, iterated, index, scratch, table));
    auto field = [&](auto field) { return Address(iterator, JSArrayIterator::offsetOfInternalField(static_cast<unsigned>(field))); };
    auto branchIfKind = [&](Address kind, IterationKind wanted) { return jit.branch32(CCallHelpers::Equal, kind, TrustedImm32(static_cast<int32_t>(wanted))); };
    auto loadSentinel = [&] {
        jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(vm)), result);
        jit.loadPtr(Address(result, VM::offsetOfOrderedHashTableSentinel()), result);
    };
    // generateNewIterator() asserts that the three classes have these in the same places.
    const Address position = field(JSMapIterator::Field::Entry);
    const Address storage = field(JSMapIterator::Field::Storage);
    const LockOfOperand lock { LockOfOperand::Mode::Write, iterator };
    JumpList returnsKey;
    JumpList returnsPair;
    auto advance = [&] {
        jit.add32(TrustedImm32(1), index, scratch);
        jit.store32(scratch, position);
        lock.release(jit, scratch);
    };

    Label retry = jit.label();
    JumpList callsOperation = lock.take(jit, result, scratch);
    SharedTableWalk walk { iterated, table, index, scratch, result };
    JumpList& failed = walk.failed;
    jit.load32(position, index);
    jit.loadPtr(field(JSMapIterator::Field::IteratedObject), iterated);
    auto stepOverTable = [&](bool hasValues) {
        jit.loadPtr(storage, table);
        walk.isOtherTable.append(jit.branchTestPtr(CCallHelpers::Zero, table));
        Label reads = jit.label();
        emitReadEntryOfSharedTable(jit, walk, hasValues, [&](bool isKey) {
            if (isKey)
                jit.move(result, key);
        });
        advance();
        if (goesByKind)
            returnsPair.append(branchIfKind(field(JSMapIterator::Field::Kind), IterationKind::Entries));
        if (hasValues)
            returnsKey.append(branchIfKind(field(JSMapIterator::Field::Kind), IterationKind::Keys));
        jit.returnToCaller();
        emitPassOverDeletedEntry(jit, walk, reads);
    };

    if (goesByKind) {
        Jump walksTable = jit.branchIfNotType(iterator, JSArrayIteratorType);
        const Address kind = field(JSArrayIterator::Field::Kind);
        failed.append(jit.branch32(CCallHelpers::NotEqual, Address(iterator, position.offset + sizeof(int32_t)), TrustedImm32(static_cast<int32_t>(JSValue::NumberTag >> 32))));
        failed.append(jit.branch32(CCallHelpers::AboveOrEqual, index, TrustedImm32(INT32_MAX)));
        boxInt32(jit, index, key);
        Jump isNoArray = jit.branchIfNotType(iterated, ArrayType);
        failed.append(jit.branchTest8(CCallHelpers::NonZero, Address(iterated, JSCell::typeInfoFlagsOffset()), TrustedImm32(OverridesGetPrototype)));
        JumpList asksLength;
        emitLoadSharedElement(jit, SharedVector::Boxed, iterated, index, scratch, result, asksLength, asksLength);
        asksLength.append(jit.branchTest64(CCallHelpers::Zero, result));
        advance();
        returnsPair.append(branchIfKind(kind, IterationKind::Entries));
        returnsKey.append(branchIfKind(kind, IterationKind::Keys));
        jit.returnToCaller();

        // A detached view has no length, and the step throws.
        isNoArray.link(&jit);
        failed.append(jit.branchIfNotType(iterated, JSTypeRange { static_cast<JSType>(FirstTypedArrayType), static_cast<JSType>(LastTypedArrayTypeExcludingDataView) }));
        failed.append(jit.branchTest8(CCallHelpers::NonZero, Address(iterated, JSArrayBufferView::offsetOfMode()), TrustedImm32(isResizableOrGrowableSharedMode)));
        jit.loadPtr(Address(iterated, JSArrayBufferView::offsetOfLength()), result);
        Jump hasLength = jit.branchTestPtr(CCallHelpers::NonZero, result);
        failed.append(jit.jump());
        asksLength.link(&jit);
        emitLoadSharedLength(jit, iterated, scratch, result, failed);
        hasLength.link(&jit);
        Jump isAtEnd = jit.branch64(CCallHelpers::AboveOrEqual, index, result);
        failed.append(branchIfKind(kind, IterationKind::Entries));
        advance();
        returnsKey.append(branchIfKind(kind, IterationKind::Keys));
        jit.move(iterated, iterator);
        checkStubOperands(getSharedElement(), { iterator, key });
        jit.jumpToStub(getSharedElement());

        isAtEnd.link(&jit);
        jit.store32(TrustedImm32(JSArrayIterator::doneIndex), position);
        loadSentinel();
        lock.releaseAndReturn(jit, scratch);

        walksTable.link(&jit);
        Jump walksSet = jit.branchIfType(iterator, JSSetIteratorType);
        stepOverTable(true);
        walksSet.link(&jit);
    }
    stepOverTable(false);

    if (goesByKind) {
        returnsKey.link(&jit);
        jit.move(key, result);
        jit.returnToCaller();
        returnsPair.link(&jit);
        jit.move(key, iterator);
        jit.move(result, key);
        checkStubOperands(arrayLiteral(2), { iterator, key });
        jit.jumpToStub(arrayLiteral(2));
    }

    walk.isOtherTable.link(&jit);
    failed.append(jit.branchTestPtr(CCallHelpers::NonZero, table));
    failed.append(jit.branchTestPtr(CCallHelpers::NonZero, Address(iterated, offsetOfHashTableStorage())));
    walk.isAtEnd.link(&jit);
    loadSentinel();
    jit.storePtr(result, storage);
    lock.releaseAndReturn(jit, scratch);

    walk.wasNotWalked.link(&jit);
    lock.release(jit, scratch);
    emitMarkSharedTableAsWalked(jit, walk, retry);
    callsOperation.append(jit.jump());

    failed.link(&jit);
    lock.release(jit, scratch);
    callsOperation.link(&jit);
    jit.callOperationAndReturn(goesByKind ? Entry::operationAOTStepSharedIterator : Entry::operationAOTNextSetElement, { .checksException = goesByKind });
}

void generateMapNextFrontEnd(StubAssembler& jit) { emitNextFrontEnd(jit, CompactTableOwner::Map, Entry::RawMapNext); }
void generateSetNextFrontEnd(StubAssembler& jit) { emitNextFrontEnd(jit, CompactTableOwner::Set, Entry::RawSetNext); }

template<InlineAllocation allocation, typename Cell>
static void emitNewHashTable(StubAssembler& jit, Entry slowPath)
{
    constexpr unsigned kind = static_cast<unsigned>(allocation);
    const GPRReg result = jit.result();
    const GPRReg allocator = jit.allocateScratch(StubRegister::T10);
    const GPRReg scratch = jit.allocateScratch(StubRegister::T11);
    JumpList slowCases;
    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(allocation.inlineAllocations[kind].allocator)), allocator);
    slowCases.append(jit.branchTestPtr(CCallHelpers::Zero, allocator));
    const AssemblyHelpers::FreeListRefill refill = allocateCellWithLateRefill(jit, result, allocator, scratch, slowCases);
    jit.load64(Address(instanceGPR, AOT_INSTANCE_OFFSET(allocation.inlineAllocations[kind].header)), scratch);
    jit.store64(scratch, Address(result));
    constexpr bool isWeak = allocation == InlineAllocation::WeakMap || allocation == InlineAllocation::WeakSet;
    for (unsigned word = 1; word < sizeof(Cell) / sizeof(uint64_t); ++word) {
        if (!isWeak || word != JSWeakMap::offsetOfVersion() / sizeof(uint64_t) || jit.options().usesThreads)
            jit.store64(TrustedImm32(0), Address(result, word * sizeof(uint64_t)));
    }
    if constexpr (isWeak) {
        static_assert(JSWeakMap::offsetOfInlineStorage() == JSWeakSet::offsetOfInlineStorage() && JSWeakMap::offsetOfBuffer() == JSWeakSet::offsetOfBuffer() && JSWeakMap::offsetOfCapacity() == JSWeakSet::offsetOfCapacity());
        jit.addPtr(TrustedImm32(JSWeakMap::offsetOfInlineStorage()), result, scratch);
        jit.storePtr(scratch, Address(result, JSWeakMap::offsetOfBuffer()));
        jit.store32(TrustedImm32(JSWeakMap::initialCapacity), Address(result, JSWeakMap::offsetOfCapacity()));
    }
    fenceAfterAllocation(jit);
    jit.returnToCaller();

    emitLateRefill(jit, refill, slowCases);
    slowCases.link(&jit);
    jit.tailCallOperation(slowPath, OperationCall::FirstArgument::Instance);
}

void generateNewMap(StubAssembler& jit) { emitNewHashTable<InlineAllocation::Map, JSMap>(jit, Entry::operationAOTNewMap); }
void generateNewSet(StubAssembler& jit) { emitNewHashTable<InlineAllocation::Set, JSSet>(jit, Entry::operationAOTNewSet); }
void generateNewWeakMap(StubAssembler& jit) { emitNewHashTable<InlineAllocation::WeakMap, JSWeakMap>(jit, Entry::operationAOTNewWeakMap); }
void generateNewWeakSet(StubAssembler& jit) { emitNewHashTable<InlineAllocation::WeakSet, JSWeakSet>(jit, Entry::operationAOTNewWeakSet); }

template<InlineAllocation allocation, typename Iterator>
static void emitNewIterator(StubAssembler& jit, std::optional<ptrdiff_t> offsetOfStorage, Entry slowPath)
{
    constexpr unsigned kind = static_cast<unsigned>(allocation);
    constexpr unsigned numberOfFields = Iterator::numberOfInternalFields;
    const GPRReg iterated = jit.operand(0);
    const GPRReg iterationKind = jit.operand(1);
    const GPRReg result = jit.result();
    const GPRReg allocator = jit.allocateScratch(StubRegister::T10);
    const GPRReg scratch = jit.allocateScratch(StubRegister::T11);
    auto fieldAt = [&](unsigned index) { return Address(result, Iterator::offsetOfInternalField(index)); };
    static_assert(Iterator::offsetOfInternalField(0) == JSObject::butterflyOffset() + sizeof(uint64_t) && sizeof(Iterator) == Iterator::offsetOfInternalField(numberOfFields));
    RELEASE_ASSERT(iterated == operationArgumentGPR(1) && iterationKind == operationArgumentGPR(2) && numberOfFields == (offsetOfStorage ? 4 : 3));
    RELEASE_ASSERT(noOverlap(iterated, iterationKind, result, allocator, scratch, instanceGPR));

    JumpList slowCases;
    jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(allocation.inlineAllocations[kind].allocator)), allocator);
    slowCases.append(jit.branchTestPtr(CCallHelpers::Zero, allocator));
    allocateCell(jit, result, allocator, scratch, slowCases);
    jit.load64(Address(instanceGPR, AOT_INSTANCE_OFFSET(allocation.inlineAllocations[kind].header)), scratch);
    jit.store64(scratch, Address(result));
    jit.store64(TrustedImm32(0), Address(result, JSObject::butterflyOffset()));
    jit.move(TrustedImm64(JSValue::encode(jsNumber(0))), scratch);
    jit.store64(scratch, fieldAt(0));
    jit.store64(iterated, fieldAt(1));
    if (offsetOfStorage) {
        jit.load64(Address(iterated, *offsetOfStorage), scratch);
        jit.store64(scratch, fieldAt(2));
    }
    boxInt32(jit, iterationKind, scratch);
    jit.store64(scratch, fieldAt(numberOfFields - 1));
    fenceAfterAllocation(jit);
    jit.returnToCaller();

    slowCases.link(&jit);
    jit.tailCallOperation(slowPath, OperationCall::FirstArgument::Instance);
}

void generateNewIterator(StubAssembler& jit)
{
    static_assert(!static_cast<unsigned>(JSMapIterator::Field::Entry) && static_cast<unsigned>(JSMapIterator::Field::IteratedObject) == 1 && static_cast<unsigned>(JSMapIterator::Field::Storage) == 2 && static_cast<unsigned>(JSMapIterator::Field::Kind) == 3);
    static_assert(!static_cast<unsigned>(JSSetIterator::Field::Entry) && static_cast<unsigned>(JSSetIterator::Field::IteratedObject) == 1 && static_cast<unsigned>(JSSetIterator::Field::Storage) == 2 && static_cast<unsigned>(JSSetIterator::Field::Kind) == 3);
    static_assert(!static_cast<unsigned>(JSArrayIterator::Field::Index) && static_cast<unsigned>(JSArrayIterator::Field::IteratedObject) == 1 && static_cast<unsigned>(JSArrayIterator::Field::Kind) == 2);
    switch (static_cast<IteratedClass>(jit.key().form())) {
    case IteratedClass::Map:
        return emitNewIterator<InlineAllocation::MapIterator, JSMapIterator>(jit, JSMap::offsetOfStorage(), Entry::operationAOTNewMapIterator);
    case IteratedClass::Set:
        return emitNewIterator<InlineAllocation::SetIterator, JSSetIterator>(jit, JSSet::offsetOfStorage(), Entry::operationAOTNewSetIterator);
    case IteratedClass::Array:
        return emitNewIterator<InlineAllocation::ArrayIterator, JSArrayIterator>(jit, std::nullopt, Entry::operationAOTNewArrayIterator);
    }
    RELEASE_ASSERT_NOT_REACHED();
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
