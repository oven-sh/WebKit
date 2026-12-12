/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTVector.h"
#include "CollectionScope.h"
#include "ThreadLocks.h"
#include <wtf/BitSet.h>
#include <wtf/HashMap.h>
#include <wtf/HashSet.h>
#include <wtf/Lock.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/text/UniquedStringImpl.h>

namespace JSC {

class JSObject;
class VM;

namespace AOT {

// The objects on prototype chains that the caches of one thread rely on. Only with useJSThreads.
//
// A cache tests the receiver's structure and nothing above it, and only its own thread touches it. So whoever changes such
// an object posts the change to the other threads that rely on it. They drop what depends on it at their next poll, when they
// synchronize with any thread, and before a shared access by name. Until then they see the object as it was. That is safe as
// long as the property stays where it is and what it is: it is deleted, or turned into or from an accessor, only with those
// threads stopped.
//
// A thread relies on an object before it takes the object's lock to read it, and a change is posted under that lock.
class ChainReliance {
    WTF_MAKE_NONCOPYABLE(ChainReliance);
    WTF_MAKE_TZONE_ALLOCATED(ChainReliance);
public:
    explicit ChainReliance(VM&);
    ~ChainReliance();

    VM& vm() const { return m_vm; }

    void willRead(JSObject* object) { add(object); }
    // For a reader that did not say so beforehand.
    void didRead(JSObject*);

    bool othersRelyOn(JSObject*) const;
    void postToOthers(JSObject* changed, UniquedStringImpl* nameOrNull);
    void takePostedChanges();

    // This change names no object. So all threads hear of the first, and none relies on the absence of elements afterwards.
    void willAddElementsToPrototype();
    bool somePrototypeHasGotElements() const { return m_visitors->somePrototypeHasGotElements; }

    size_t removeDeadEntries(VM&, CollectionScope);

private:
    // Exact, so that an object which stays on the thread that made it never disturbs another.
    struct Visitors : ThreadSafeRefCounted<Visitors> {
        SharedStateLock lock;
        HashMap<JSObject*, Vector<ChainReliance*, 1>> byObject;
        HashSet<ChainReliance*> all;
        std::atomic<bool> somePrototypeHasGotElements { false };
    };

    static constexpr unsigned bitsOfHash = 13;
    static size_t hashOf(const JSObject* object) { return static_cast<uint32_t>(std::bit_cast<uintptr_t>(object) >> 4) * 0x9e3779b1u >> (32 - bitsOfHash); }

    bool add(JSObject*);
    void forEachOther(JSObject*, const Invocable<void(ChainReliance&)> auto&) const;
    void post(JSObject* changed, UniquedStringImpl* nameOrNull);
    void didPost();

    VM& m_vm;
    const Ref<Visitors> m_visitors;
    WTF::BitSet<1 << bitsOfHash> m_hashesOfOwnObjects;
    HashSet<JSObject*> m_objectsOfOtherHeaps;
    bool m_hasAddedSinceCollection { false };
    bool m_hasHeardOfElements { false };

    Lock m_postLock;
    // A null name stands for all.
    HashMap<JSObject*, RefPtr<UniquedStringImpl>> m_posted WTF_GUARDED_BY_LOCK(m_postLock);
    // The collector's thread must not destroy an atom.
    Vector<RefPtr<UniquedStringImpl>> m_namesOfDeadObjects WTF_GUARDED_BY_LOCK(m_postLock);
};

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
