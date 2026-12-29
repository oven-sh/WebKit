/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTCompactTable.h"
#include "JSOrderedHashTable.h"

namespace JSC { namespace AOT {

// Where the entries of a Map or a Set are while threads contend for it. docs/Threads.md has the design.
// Whoever takes the owner's lock calls settle().
class StripedTable final : public JSCell {
public:
    using Base = JSCell;
    static constexpr DestructionMode needsDestruction = DoesNotNeedDestruction;

    template<typename CellType, SubspaceAccess>
    static CompleteSubspace* subspaceFor(VM& vm) { return &vm.cellSpace(); }

    DECLARE_INFO;
    DECLARE_VISIT_CHILDREN;

    static ALWAYS_INLINE StripedTable* of(JSCell* owner)
    {
        JSCell* storage = static_cast<JSOrderedHashTable<MapTraits>*>(owner)->storage();
        if (!storage)
            return nullptr;
        if (Ordinary::isCompact(*storage))
            return static_cast<CompactTable*>(storage)->stripes();
        auto* count = std::bit_cast<std::atomic<EncodedJSValue>*>(Ordinary::slot(Ordinary::ordinary(*storage), Ordinary::aliveEntryCountIndex()));
        return JSValue::decode(count->load(std::memory_order_acquire)).isInt32() ? nullptr : placeInOrdinaryBase(storage).load(std::memory_order_acquire);
    }

    // For a thread that is about to use one key. Stripes the table if threads keep meeting at its lock.
    static StripedTable* findOrStripe(VM&, JSCell* owner, bool writes);
    // Like ThreadLocks::lockTableAsItIs(). Stripes the table if writers have long waits for it.
    static void lockForWriting(VM&, JSCell* owner);

    // Machine code counts down a byte behind ThreadLocks::slotOfMachineCode() for each string that it seeks in a shared table of this size.
    // At zero it leaves that key to the operation.
    static constexpr uint32_t fewestEntriesToSample = 8192;
    static constexpr ptrdiff_t offsetOfCountdownFromSlot = sizeof(ThreadLocks::Slot);

    // These take no lock of the owner. Without an answer they have done nothing, and the caller takes it. They can throw.
    std::optional<JSValue> tryFind(JSGlobalObject*, JSValue key);
    std::optional<JSValue> tryFindNormalized(JSValue resolvedKey);
    enum class IfPresent : bool { Keep, Replace };
    // The value that the key has afterwards.
    std::optional<JSValue> tryAdd(JSGlobalObject*, JSValue key, JSValue, IfPresent);
    std::optional<bool> tryRemove(JSGlobalObject*, JSValue key);
    static std::optional<uint32_t> trySize(JSCell* owner);

    // The owner is locked, in either way. This does not collect, and works when the heap is full.
    static void settle(JSCell* owner);
    void setBase(CompactTable* base) { m_base = base; }

    // Also for operations that were compiled for one thread. The first two leave the table striped, since their callers are taken to write nothing.
    static JSValue findIn(JSGlobalObject*, JSCell* owner, JSValue key);
    std::optional<uint32_t> tryCount();
    void lockOwnerAndSettle() { SharedCellLocker locker { m_owner }; }

    class Segment;
    struct Key;
    struct Place;
    struct Text;
    bool hasTexts() const { return m_hasTexts; }
    enum class Attempts : bool { One, UntilAnswered };
    template<Attempts = Attempts::UntilAnswered, typename Matches> Place find(const Key&, const Matches&);
    template<typename Matches> JSValue add(VM&, const Key&, const Matches&, JSValue, IfPresent);
    template<typename Matches> std::optional<bool> remove(const Key&, const Matches&);

private:
    class Reserve;
    class Settler;
    // The tables of Map and Set differ only in their entries.
    using Ordinary = JSOrderedHashTable<MapTraits>::Helper;

    // The last word, which is empty in any other ordinary storage.
    static ALWAYS_INLINE std::atomic<StripedTable*>& placeInOrdinaryBase(JSCell* base)
    {
        auto& storage = Ordinary::ordinary(*base);
        return *std::bit_cast<std::atomic<StripedTable*>*>(Ordinary::slot(storage, storage.length() - 1));
    }
    CompactTable* compactBase() const { return Ordinary::isCompact(*m_base) ? static_cast<CompactTable*>(m_base) : nullptr; }
    bool isSettled() const { return compactBase() ? compactBase()->status() != CompactTable::Status::Striped : !placeInOrdinaryBase(m_base).load(); }

    StripedTable(VM& vm, Structure* structure)
        : Base(vm, structure)
    {
    }

    static StripedTable* tryCreate(VM&, Structure*, JSCell* owner, uint32_t usedOfBase, unsigned bits, bool hasTexts);
    static void noteContention(VM&, JSCell* owner, unsigned writes, bool isHeld);
    static bool tryStripe(VM&, JSCell* owner);
    static void pauseAfterWork(JSCell* owner, MonotonicTime start, unsigned numberOfThreads = 1);

    std::span<std::atomic<Segment*>> directory() { return unsafeMakeSpan(std::bit_cast<std::atomic<Segment*>*>(std::bit_cast<uintptr_t>(this) + sizeof(*this)), size_t { 1 } << (32 - m_shift)); }
    Segment* segmentBehind(Segment*, uint32_t position);
    bool trySplit(VM&, Segment*, uint32_t version);
    bool tryGrowDirectory(VM&);

    StripedTable* m_first { this }; // Of those that have replaced each other for a larger directory. The reserve lives as long as that one.
    Reserve* m_reserve { nullptr };
    JSCell* m_owner;
    JSCell* m_base { nullptr }; // What the owner has for a table.
    uint32_t m_usedOfBase;
    uint8_t m_shift;
    bool m_hasTexts;
    std::atomic<bool> m_isGrowing { false };
    std::atomic<uint8_t> m_timesCounted { 0 };
};

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
