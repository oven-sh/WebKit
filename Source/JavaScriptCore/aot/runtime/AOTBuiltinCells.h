/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTBuiltinIDTypes.h"
#include "AOTBuiltinTableRealm.h"
#include "AOTVector.h"
#include "AOTWatchpoints.h"
#include "Identifier.h"
#include "JSCJSValue.h"
#include "JSExportMacros.h"
#include <expected>
#include <optional>
#include <span>
#include <wtf/BitVector.h>
#include <wtf/FastMalloc.h>
#include <wtf/Forward.h>
#include <wtf/HashMap.h>
#include <wtf/Noncopyable.h>
#include <wtf/StdLibExtras.h>

namespace JSC {

class JSCell;
class JSGlobalObject;
class JSObject;

namespace AOT {

class BuiltinCellKey;
enum class BuiltinLookupFailure : uint8_t;
struct Instance;
struct ProgramTables;
struct State;

inline constexpr uint32_t limitOfNumbersOfBuiltinCells = 1 << 15;

class BuiltinCells final : public WritesToBuiltinMembers {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(BuiltinCells);
    WTF_MAKE_NONCOPYABLE(BuiltinCells);
public:
    explicit BuiltinCells(State&);

    static constexpr size_t stackKeptFromProgram = (ASAN_ENABLED ? 3 : 1) * 256 * KB;

    JSCell* cell(uint32_t number);
    JSCell* cellReadWithoutTest(uint32_t number);
    JSCell* findObject(BuiltinID);
    JSCell* findGetter(BuiltinID);
    std::optional<BuiltinCellKey> keyOfCellHolding(JSCell*) const;
    JSCell* readMember(JSGlobalObject*, JSObject* holder, BuiltinID member);
    JSCell* findFunctionAsBuilt(BuiltinBoxedStub);
    EncodedJSValue* addressOfValue(BuiltinCellKey);
    JSValue fillValue(JSGlobalObject*, BuiltinCellKey);
    JSValue fillWatchedValue(JSGlobalObject*, BuiltinCellKey);
    ALWAYS_INLINE JSValue readValueInPlace(uint32_t encodedKey) const
    {
        if (threadsEnabled()) [[unlikely]]
            return readValueInPlaceWithThreads(encodedKey);
        for (const ValueReadInPlace& read : m_valuesReadInPlace) {
            if (read.encodedKey == encodedKey)
                return read.holder->structureID() == read.structure ? read.holder->getDirect(read.offset) : JSValue();
        }
        return { };
    }
    void forgetValuesNamed(UniquedStringImpl* key);
    void willWrite(BuiltinID member, UniquedStringImpl* key) final;
    void willAddNameTo(BuiltinID holder) final;
    [[nodiscard]] std::optional<uint32_t> didMakeMember(BuiltinID member, JSObject*);
    void cannotHearOfWritesTo(BuiltinID holder);
    void hearsOfWritesTo(BuiltinID holder);
    void noteWriteAboveInstances(BuiltinID holder);
    void takeAsWritten(BuiltinID member);
    void takeAsHolderWithAddedNames(BuiltinID holder);
    void fillCellsUnderModules();
    void didLoadModule(RuntimeModuleID, JSObject* exports);
    void didLoadNativeModule(RuntimeModuleID, JSObject* exports);
    // This and didMakeMember() give the number of a cell. Other threads read that with no lock, so it is filled when the member has been locked.
    [[nodiscard]] std::optional<uint32_t> didCreateMember(JSObject* holder, UniquedStringImpl* key);
    void fillCellOfLockedMember(uint32_t number, JSObject* member) { fillAndKeepAlive(number, member); }
    JSObject* takePreallocatedMember(JSObject* holder, UniquedStringImpl* key);
    JSObject* memberMadeAhead(JSObject* holder, UniquedStringImpl* key) const;

    bool didLock(BuiltinID, JSObject*);
    // Like didLock(), but other threads do not find the object here before finishLocking(). Sets isFirst if this thread has begun no other.
    bool beginLocking(BuiltinID, JSObject*, bool& isFirst);
    void finishLocking();
    bool hasLocked(BuiltinID id) const { return m_lockedBuiltins.get(id.index()); }
    BuiltinID builtinOfLockedObject(JSObject*) const;
    void awaitConstructor(JSObject* prototype, BuiltinID constructor);
    BuiltinID takeAwaitedConstructor(JSObject* prototype);

    const BitVector& builtinsToLock() const { return m_builtinsToLock; }
    const BitVector& holdersThatTellOfWrites() const { return m_holdersThatTellOfWrites; }
    void setBuiltinsToLock(BitVector&& builtins, BitVector&& holdersThatTellOfWrites)
    {
        m_builtinsToLock = WTF::move(builtins);
        m_holdersThatTellOfWrites = WTF::move(holdersThatTellOfWrites);
        m_lockedBuiltins.ensureSize(m_builtinsToLock.size());
        if (m_lockedObjects.isEmpty()) {
            size_t capacity = m_builtinsToLock.bitCount();
            m_lockedObjects.reserveInitialCapacity(capacity);
            m_builtinsOfLockedObjects.reserveInitialCapacity(capacity);
        }
    }

    using ObjectsByBuiltin = HashMap<uint32_t, JSObject*, IntHash<uint32_t>, WTF::UnsignedWithZeroKeyHashTraits<uint32_t>>;
    JSObject* lockedObject(BuiltinID) const;
    const ObjectsByBuiltin& lockedObjects() const { return m_lockedObjects; }

private:
    std::optional<uint32_t> numberOf(BuiltinCellKey) const;
    void takeFunctionAsWritten(BuiltinID member);
    JSValue readValueInPlaceWithThreads(uint32_t encodedKey) const;
    JSObject* findKnownObject(BuiltinID) const;
    bool isBeingMadeByOtherThread(BuiltinID) const;
    std::expected<JSCell*, BuiltinLookupFailure> find(BuiltinCellKey);
    std::expected<JSCell*, BuiltinLookupFailure> findUnlessWrittenMeanwhile(BuiltinCellKey);
    std::expected<JSCell*, BuiltinLookupFailure> findInKnownHolder(BuiltinCellKey, JSObject* holder);
    JSCell* fillAndKeepAlive(uint32_t number, JSCell*);
    bool awaitCreation(uint32_t number);
    bool wasStoredInPlaceOfAwaitedMember(uint32_t number);
    void loadModuleOf(BuiltinID);

    State& m_state;
    Instance& m_instance;
    const ProgramTables& m_tables;
    JSCell** m_cells;
    uint32_t m_numberOfFirstValue;
    std::span<EncodedJSValue> m_values;
    Vector<std::unique_ptr<PropertyValueWatchpoint>> m_watchesOfValues;
    struct ValueReadInPlace {
        uint32_t encodedKey { 0 };
        JSObject* holder { nullptr };
        StructureID structure;
        PropertyOffset offset { invalidOffset };
    };
    Vector<ValueReadInPlace, 2> m_valuesReadInPlace;
    BitVector m_isUnavailable;
    struct AwaitedMember {
        JSObject* holder;
        Identifier key;
        uint32_t number;
    };
    Vector<AwaitedMember, 4> m_awaitedMembers;
    struct MemberMadeAhead {
        JSObject* holder;
        Identifier key;
        JSObject* member;
    };
    Vector<MemberMadeAhead> m_membersMadeAhead;
    // Until another thread has found it finished.
    struct NewlyLocked {
        BuiltinID id;
        uint64_t thread;
        bool isBeingLocked;
    };
    mutable Vector<NewlyLocked> m_newlyLocked;
    struct alignas(uint64_t) RecentObject {
        BuiltinID id;
        uint32_t number; // With an initializer, libstdc++ 15 finds no default constructor for the atomic below.
    };
    std::array<std::atomic<RecentObject>, 16> m_recentObjects { };
    struct AwaitedConstructor {
        JSObject* prototype;
        BuiltinID constructor;
    };
    Vector<AwaitedConstructor> m_awaitedConstructors;
    struct CellAwaitingModule {
        uint32_t root;
        uint32_t number;
    };
    Vector<CellAwaitingModule> m_cellsAwaitingModules;
    ObjectsByBuiltin m_lockedObjects;
    BitVector m_lockedBuiltins;
    HashMap<JSObject*, uint32_t> m_builtinsOfLockedObjects;
    BitVector m_builtinsToLock;
    BitVector m_holdersThatTellOfWrites;
    BitVector m_writtenMembers;
    std::span<uint8_t> m_classesWrittenAbove;
    std::span<uint8_t> m_membersWritten;
    enum class NamesOnHolder : uint8_t { AreAsBuilt, AreNotHeardOf, WereAdded };
    std::span<NamesOnHolder> m_namesOnHolders;
    BitVector m_holdersWhoseWriteIsNoted;
    ObjectsByBuiltin m_membersMadeBehindAnnouncedWrite;
};

JS_EXPORT_PRIVATE void hostDidReplaceProperty(JSGlobalObject*, UniquedStringImpl* key);
JS_EXPORT_PRIVATE void hostDidLoadBuiltinModule(JSGlobalObject*, uint32_t module, JSValue exports);

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
