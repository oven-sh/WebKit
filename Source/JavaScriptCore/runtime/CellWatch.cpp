/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "CellWatch.h"

#include "JSCInlines.h"
#include "JSThread.h"
#include "ProxyObject.h"
#include "ThreadLocks.h"

#if ENABLE(AOT)
#include "AOTObject.h"
#endif

namespace JSC {

struct CellWatch::Record {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Record);

    struct Cell {
        WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Cell);

        Record& watch;
        // Only the first cell of a watch is known to be alive.
        const JSCell* const address;
        Cell* nextInBucket { nullptr };
        std::unique_ptr<Cell> nextOfWatch { };
    };

    Record(VM& vm, JSObject* object, UniquedStringImpl* name)
        : vm(vm)
        , threadID(JSThread::currentID(vm))
        , entryFrame(vm.topEntryFrame)
        , ownName(name)
        , first { *this, object }
    {
    }

    bool isOfCurrentThread(VM& current) const { return &current == &vm && JSThread::currentID(current) == threadID; }
    bool isExtended() const { return !!first.nextOfWatch; }

    bool covers(JSObject* object) const
    {
        const Cell* cell = &first;
        while (cell && cell->address != object)
            cell = cell->nextOfWatch.get();
        return cell;
    }

    void add(uint32_t index, Change change)
    {
        Locker locker { lock };
        changedIndices.set(index, change);
    }

    void add(PropertyName name, Change change)
    {
        if (auto index = parseIndex(name))
            return add(*index, change);
        Locker locker { lock };
        changedNames.set(name.uid(), change);
    }

    std::optional<Change> lastChangeOf(uint32_t index)
    {
        Locker locker { lock };
        return changedIndices.getOptional(index);
    }

    std::optional<Change> lastChangeOf(PropertyName name)
    {
        if (auto index = parseIndex(name))
            return lastChangeOf(*index);
        Locker locker { lock };
        return changedNames.getOptional(name.uid());
    }

    VM& vm;
    const uint64_t threadID;
    const EntryFrame* const entryFrame;
    const UniquedStringImpl* const ownName;
    std::optional<JSValue> ownReplacement;
    const UniquedStringImpl* ignoredName { nullptr };
    bool isOfStore { false };
    bool mustStartOver { false };
    Cell first;
    Record* older { nullptr };

    // What other Threads have done.
    std::atomic<bool> wasSealed { false };
    Lock lock;
    HashMap<RefPtr<UniquedStringImpl>, Change> changedNames WTF_GUARDED_BY_LOCK(lock);
    HashMap<uint64_t, Change, IntHash<uint64_t>, WTF::UnsignedWithZeroKeyHashTraits<uint64_t>> changedIndices WTF_GUARDED_BY_LOCK(lock);
};

namespace CellWatchInternal {

// Of all Threads that this native thread carries, so they need not end in order.
static constinit thread_local CellWatch::Record* s_newestWatch;

static CellWatch::Record* watchOfCaller(VM& vm, bool isOfStore = false)
{
    auto* watch = s_newestWatch;
    while (watch && !watch->isOfCurrentThread(vm))
        watch = watch->older;
    return watch && watch->entryFrame == vm.topEntryFrame && watch->isOfStore == isOfStore ? watch : nullptr;
}

class alignas(64) WatchedCells {
public:
    using Cell = CellWatch::Record::Cell;

    static void add(Cell& cell)
    {
        WatchedCells& bucket = of(cell.address);
        Locker locker { bucket.m_lock };
        cell.nextInBucket = std::exchange(bucket.m_first, &cell);
        bucket.m_hasAny.store(true, std::memory_order_relaxed);
    }

    static void remove(Cell& cell)
    {
        WatchedCells& bucket = of(cell.address);
        Locker locker { bucket.m_lock };
        Cell** link = &bucket.m_first;
        while (*link != &cell)
            link = &(*link)->nextInBucket;
        *link = cell.nextInBucket;
        bucket.m_hasAny.store(bucket.m_first, std::memory_order_relaxed);
    }

    // The cell's own lock orders this behind the start of a watch that has read it.
    static void forEachWatchOf(const JSCell* address, const auto& function)
    {
        WatchedCells& bucket = of(address);
        if (!bucket.m_hasAny.load(std::memory_order_relaxed)) [[likely]]
            return;
        Locker locker { bucket.m_lock };
        for (Cell* cell = bucket.m_first; cell; cell = cell->nextInBucket) {
            if (cell->address == address)
                function(cell->watch);
        }
    }

private:
    // By block, so that a thread which freezes its new objects stays on one cache line.
    static WatchedCells& of(const JSCell* address)
    {
        static constinit std::array<WatchedCells, 64> table { };
        return table[std::bit_cast<uintptr_t>(address) / MarkedBlock::blockSize % table.size()];
    }

    Lock m_lock;
    std::atomic<bool> m_hasAny { false };
    Cell* m_first WTF_GUARDED_BY_LOCK(m_lock) { nullptr };
};

static void forEachWatch(JSObject* object, const Invocable<void(CellWatch::Record&, bool isOwn)> auto& function)
{
    VM& vm = object->vm();
    auto visit = [&](CellWatch::Record& watch) { function(watch, watch.isOfCurrentThread(vm)); };
    WatchedCells::forEachWatchOf(object, visit);
#if ENABLE(AOT)
    // The extra properties of a compiled object do not know their owner, but are changed under its lock.
    if (vm.hasCompiledCode()) {
        for (size_t position = 0; JSCell* cell = ThreadLocks::nextExclusiveCell(position);) {
            if (cell->type() == CompiledObjectType && AOT::extraPropertiesIfCreated(*uncheckedDowncast<AOT::Object>(cell)) == object)
                WatchedCells::forEachWatchOf(cell, visit);
        }
    }
#endif
}

} // namespace CellWatchInternal

CellWatch::CellWatch(VM& vm, JSObject* object, UniquedStringImpl* name)
    : m_record(makeUnique<Record>(vm, object, name))
{
    m_record->older = std::exchange(CellWatchInternal::s_newestWatch, m_record.get());
    CellWatchInternal::WatchedCells::add(m_record->first);
}

CellWatch::~CellWatch()
{
    Record** link = &CellWatchInternal::s_newestWatch;
    while (*link != m_record.get())
        link = &(*link)->older;
    *link = m_record->older;
    for (Record::Cell* cell = &m_record->first; cell; cell = cell->nextOfWatch.get())
        CellWatchInternal::WatchedCells::remove(*cell);
}

std::optional<JSValue> CellWatch::ownReplacement() const
{
    return m_record->ownReplacement;
}

bool CellWatch::hasSeenChange(VM& vm, PropertyName name)
{
    Record* watch = CellWatchInternal::watchOfCaller(vm);
    return watch && watch->ignoredName != name.uid() && (watch->wasSealed.load() || watch->lastChangeOf(name));
}

bool CellWatch::hasSeenChange(VM& vm, uint32_t index)
{
    Record* watch = CellWatchInternal::watchOfCaller(vm);
    return watch && (watch->wasSealed.load() || watch->lastChangeOf(index));
}

bool CellWatch::explainsAbsence(VM& vm, PropertyName name)
{
    Record* watch = CellWatchInternal::watchOfCaller(vm);
    return watch && !watch->isExtended() && watch->lastChangeOf(name) == Change::Deletion;
}

bool CellWatch::explainsAbsence(VM& vm, uint32_t index)
{
    Record* watch = CellWatchInternal::watchOfCaller(vm);
    return watch && !watch->isExtended() && watch->lastChangeOf(index) == Change::Deletion;
}

void CellWatch::markAsStore()
{
    m_record->isOfStore = true;
}

bool CellWatch::mustStartOver() const
{
    return m_record->mustStartOver;
}

bool CellWatch::tryStartStoreOver(VM& vm, JSObject* object, PropertyName name)
{
    constexpr bool isOfStore = true;
    Record* watch = CellWatchInternal::watchOfCaller(vm, isOfStore);
    if (!watch || watch->first.address != object || watch->ownName != name.uid())
        return false;
    watch->mustStartOver = true;
    return true;
}

void CellWatch::ignoreChangesOf(VM& vm, PropertyName name)
{
    if (Record* watch = CellWatchInternal::watchOfCaller(vm))
        watch->ignoredName = name.uid();
}

void CellWatch::note(Change change, JSObject* object, PropertyName name)
{
    CellWatchInternal::forEachWatch(object, [&](Record& watch, bool isOwn) {
        if (!isOwn)
            watch.add(name, change);
        else if (watch.ownName == name.uid())
            watch.ownReplacement = JSValue();
    });
}

void CellWatch::note(Change change, JSObject* object, uint32_t index)
{
    CellWatchInternal::forEachWatch(object, [&](Record& watch, bool isOwn) {
        if (!isOwn)
            watch.add(index, change);
    });
}

void CellWatch::noteReplacement(JSObject* object, PropertyName name, JSValue value, unsigned newAttributes)
{
    bool hasOtherWatcher = false;
    CellWatchInternal::forEachWatch(object, [&](Record& watch, bool isOwn) {
        hasOtherWatcher |= !isOwn;
        if (isOwn && watch.ownName == name.uid())
            watch.ownReplacement = value;
    });
    if (!hasOtherWatcher)
        return;

    // Not under the lock of a bucket, since it can wait for that of the structure.
    unsigned oldAttributes = 0;
    object->getDirectOffset(object->vm(), name, oldAttributes);
    // These look like values. That of an Error is the placeholder for a captured stack.
    unsigned hidden = PropertyAttribute::CustomValue | (object->isErrorInstance() && name == Identifiers::stackAtom() ? PropertyAttribute::CustomAccessor : PropertyAttribute::None);
    oldAttributes &= ~hidden;
    newAttributes &= ~hidden;
    if (oldAttributes == newAttributes)
        return;
    // Nothing else can make a definition of Object.freeze() wrong, or the answer of a trap invalid.
    constexpr unsigned accessor = PropertyAttribute::Accessor | PropertyAttribute::CustomAccessor;
    bool mattersForFreezing = !(oldAttributes & accessor) != !(newAttributes & accessor) || newAttributes & PropertyAttribute::DontDelete;
    CellWatchInternal::forEachWatch(object, [&](Record& watch, bool isOwn) {
        if (!isOwn && (mattersForFreezing || watch.ownName == name.uid()))
            watch.add(name, Change::Redefinition);
    });
}

bool CellWatch::isWatched(JSObject* object)
{
    bool result = false;
    CellWatchInternal::forEachWatch(object, [&](Record&, bool isOwn) { result |= !isOwn; });
    return result;
}

void CellWatch::noteSealing(JSObject* object)
{
    CellWatchInternal::forEachWatch(object, [](Record& watch, bool isOwn) {
        if (!isOwn)
            watch.wasSealed.store(true);
    });
}

void CellWatch::extendSlow(JSObject* from, JSObject* to)
{
    for (Record* watch = CellWatchInternal::s_newestWatch; watch; watch = watch->older) {
        JSObject* target = targetToLock(to);
        if (!watch->isOfCurrentThread(from->vm()) || !watch->covers(from) || watch->covers(target))
            continue;
        auto& second = watch->first.nextOfWatch;
        second = makeUnique<Record::Cell>(*watch, target, nullptr, WTF::move(second));
        CellWatchInternal::WatchedCells::add(*second);
    }
}

} // namespace JSC
