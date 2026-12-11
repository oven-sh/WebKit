/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "CollectionScope.h"
#include "DeferredWorkTimer.h"
#include "JSCJSValue.h"
#include "MarkedBlock.h"
#include "PreciseAllocation.h"
#include <wtf/BitSet.h>
#include <wtf/BitVector.h>
#include <wtf/ConcurrentPtrHashSet.h>
#include <wtf/HashMap.h>
#include <wtf/HashSet.h>
#include <wtf/Seconds.h>
#include <wtf/Vector.h>

namespace JSC {

class Heap;
class HeapCell;
class JSThread;
class MarkingConstraint;
class SlotVisitor;
struct CurrentThreadState;

// Collects the cells of one VM that no other can reach, while the others run. A PROTOTYPE, and unsound where a cell gets to another
// thread without the barrier. See docs/LocalCollection.md.
class LocalCollector {
    WTF_MAKE_NONCOPYABLE(LocalCollector);
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(LocalCollector);
public:
    explicit LocalCollector(Heap&);
    ~LocalCollector();

    static bool isCollectingOnCurrentThread();
    static bool isShared(const HeapCell*);
    // Shares the cell and all that it reaches. The caller may hold their cell locks, but no plain lock that visiting them takes.
    void publish(JSCell*);
    // For a cell that a weak table of the group can have. Only a global collection frees it.
    void pin(JSCell*);
    void willAddWeakEntry(JSCell* table, JSCell* key, JSValue);
    // What it depends on is a root of this VM, though the realm has the ticket.
    void addTicket(DeferredWorkTimer::Ticket&);
    void addThreadWithLocals(JSThread* thread) { m_threadsWithLocals.append(thread); }
    void leaveToGlobalCollector() { m_isLeftToGlobalCollector = true; }
    void addConstraint(MarkingConstraint& constraint) { m_constraints.append(&constraint); }

    // For Publication.cpp.
    struct ScanResult {
        bool foundCell;
        bool didRace;
    };
    ScanResult publishChildren(const JSCell*, bool mayRace);
    bool isPublishing() const { return m_isPublishing; }
    bool hasPrivateVariables(const JSCell* scope) const { return !m_privateVariables.isEmpty() && m_privateVariables.contains(scope); }
    bool isPrivateVariable(const JSCell* scope, const void* slot) const;
    Vector<std::pair<const JSCell*, void*>, 4> ownersToScan;

    // For isShared() in machine code.
    static constexpr ptrdiff_t offsetOfHandleInBlock()
    {
        // m_handle is a reference, and the first member.
        static_assert(OBJECT_OFFSETOF(MarkedBlock::Header, m_vm) == sizeof(void*));
        return MarkedBlock::offsetOfHeader;
    }
    static constexpr ptrdiff_t offsetOfSharedBitsInHandle()
    {
        return OBJECT_OFFSETOF(MarkedBlock::Handle, sharedBits);
    }
    static constexpr ptrdiff_t offsetOfIsSharedFromPreciseCell()
    {
        return static_cast<ptrdiff_t>(OBJECT_OFFSETOF(PreciseAllocation, m_isShared)) - static_cast<ptrdiff_t>(PreciseAllocation::headerSize());
    }

    void shareHeapIfLarge();
    void shareSurvivorsIfAsked();
    void willStartFirstThread(JSGlobalObject*);

    // Of what the VM has allocated since the last global collection, what only the next one can free.
    size_t bytesForGlobalCollector() const;
    bool hasWork() const;
    void doWork();

    void willBeginGlobalCollection();
    void didFinishGlobalMarking();
    void suspendOrResume();

private:
    class Publisher;

    struct WeakEntry {
        JSCell* key;
        JSCell* value;
    };

    bool canCollect() const;
    size_t bytesInNursery() const;
    void collect(CollectionScope);
    void didMarkAllLocalCells();
    void growNurseryIfCostly(MonotonicTime startOfCollection);
    void unmarkLocalCells();
    void markRoots(CurrentThreadState&);
    void markUntilFixpoint();
    void finishMarking();
    void removeDeadWeakEntries();
    size_t sweepArrayBuffers();
    bool isKnownToBeDead(const HeapCell*) const;
    void shareAllMarkedCells();
    void forgetLocalCells();
    void scanOwners();
    void finishPublishing();
    void noteWeakEntry(JSCell* table, JSCell* key, JSValue);
    static size_t indexInFilter(const JSCell*);

    Heap& m_heap;
    const std::unique_ptr<Publisher> m_publisher;
    const std::unique_ptr<SlotVisitor> m_visitor;
    Vector<MarkingConstraint*> m_constraints;
    Vector<std::unique_ptr<MarkingConstraint>> m_coreConstraints;
    // Those of the local cells, from a local full collection until the next global collection.
    ConcurrentPtrHashSet m_opaqueRoots;

    Vector<JSCell*> m_pinned;
    size_t m_numberOfExaminedPins { 0 };
    Vector<ThreadSafeWeakPtr<DeferredWorkTimer::Ticket>> m_tickets;
    size_t m_numberOfOldTickets { 0 };
    Vector<JSThread*> m_threadsWithLocals;
    // The entries of shared WeakMaps and WeakSets whose keys are local to this VM.
    HashMap<JSCell*, Vector<WeakEntry>> m_weakEntries;
    WTF::BitSet<1 << 16> m_filterOfWeakKeys;

    Vector<JSCell*> m_storedCells;
    // Out of the way of local collections. They are grey, so the global collector has to get them back.
    Vector<const JSCell*> m_rememberedSharedCells;
    HashMap<const JSCell*, BitVector> m_privateVariables;
    bool m_isPublishing { false };

    size_t m_nurserySize;
    size_t m_startOfNursery { 0 };
    size_t m_oldLocalBytes { 0 };
    size_t m_limitOfOldLocalBytes;
    size_t m_bytesGivenUp { 0 };
    size_t m_bytesGivenUpInLastCycle { 0 };
    size_t m_localBytesAfterFullCollection { 0 };
    size_t m_bytesRecentlyAllocatedByGroup { 0 };
    size_t m_bytesRecentlyGivenUpByGroup { 0 };
    MonotonicTime m_endOfLastCollection;
    unsigned m_numberOfCostlyCollections { 0 };
    bool m_isLeftToGlobalCollector { false };
    std::atomic<bool> m_sharesSurvivors { false };
};

} // namespace JSC
