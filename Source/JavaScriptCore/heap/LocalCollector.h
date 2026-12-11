/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "CollectionScope.h"
#include "JSCJSValue.h"
#include <wtf/BitSet.h>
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

// Collects the cells of one VM that no other can reach, while the others run. A PROTOTYPE, and unsound until there is a barrier that
// calls publish(). See docs/LocalCollection.md.
class LocalCollector {
    WTF_MAKE_NONCOPYABLE(LocalCollector);
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(LocalCollector);
public:
    explicit LocalCollector(Heap&);
    ~LocalCollector();

    static bool isCollectingOnCurrentThread();
    static bool isShared(const HeapCell*);
    // Shares the cell and all that it reaches. It neither allocates cells nor stops, and the caller may hold any lock
    // but the cellLock() of a local cell.
    void publish(JSCell*);
    // For a cell that a weak table of the group can have. Only a global collection frees it.
    void pin(JSCell*);
    void willAddWeakEntry(JSCell* table, JSCell* key, JSValue);
    void addConstraint(MarkingConstraint& constraint) { m_constraints.append(&constraint); }

    // What stands in for the barrier. It publishes later, at a point where a collection could happen.
    bool didStore(const JSCell* owner, JSCell* valueIfKnown);
    void publishWhatWasStored();
    void willStartThread(JSThread*);
    void didFinishThread(JSValue result);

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
    void unmarkLocalCells();
    void markRoots(CurrentThreadState&);
    void markUntilFixpoint();
    void finishMarking();
    void removeDeadWeakEntries();
    void shareAllMarkedCells();
    void forgetLocalCells();
    void publishRootsOfRealm();
    void finishPublishing();
    void noteWeakEntry(JSCell* table, JSCell* key, JSValue);
    static size_t indexInFilter(const JSCell*);
    void verify();

    Heap& m_heap;
    const std::unique_ptr<Publisher> m_publisher;
    const std::unique_ptr<SlotVisitor> m_visitor;
    Vector<MarkingConstraint*> m_constraints;
    Vector<std::unique_ptr<MarkingConstraint>> m_coreConstraints;
    // Those of the local cells, from a local full collection until the next global collection.
    ConcurrentPtrHashSet m_opaqueRoots;

    Vector<JSCell*> m_pinned;
    size_t m_numberOfExaminedPins { 0 };
    // The entries of shared WeakMaps and WeakSets whose keys are local to this VM.
    HashMap<JSCell*, Vector<WeakEntry>> m_weakEntries;
    WTF::BitSet<1 << 16> m_filterOfWeakKeys;

    Vector<JSCell*> m_storedCells;
    HashSet<const JSCell*> m_ownersOfUnknownStores;
    // Each match of a RegExp counts as a store into it.
    const JSCell* m_realmWithUnknownStores { nullptr };

    size_t m_nurserySize;
    size_t m_startOfNursery { 0 };
    size_t m_oldLocalBytes { 0 };
    size_t m_limitOfOldLocalBytes;
    size_t m_bytesGivenUp { 0 };
    size_t m_bytesGivenUpSinceFullCollection { 0 };
    size_t m_bytesPublishedInVain { 0 };
    bool m_isLeftToGlobalCollector { false };
};

} // namespace JSC
