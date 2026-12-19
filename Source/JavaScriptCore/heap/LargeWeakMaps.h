/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <wtf/HashMap.h>
#include <wtf/Lock.h>
#include <wtf/Noncopyable.h>
#include <wtf/Vector.h>

namespace JSC {

class JSWeakMap;
class SlotVisitor;

// The large WeakMaps that one pause of a VMGroup has found marked. All threads fill the same few tables, so these are scanned in
// pieces, by several markers. No table changes in a pause: after one scan, only the entries with unmarked keys are looked at again.
class LargeWeakMaps {
    WTF_MAKE_NONCOPYABLE(LargeWeakMaps);
public:
    LargeWeakMaps() = default;

    // For constraints, on any marker. If this returns false, the caller has to scan the table.
    bool tryAdd(JSWeakMap*);

    // The rest is called while no constraint runs.
    void clear();
    // Returns whether visit(), which any number of markers can call at once, has anything to look at.
    bool prepareToVisit();
    void visit(SlotVisitor&);
    // In place of reconcileWeakReferencesAtGCEnd(). Returns false for a table that has not been added.
    bool tryReconcile(JSWeakMap*);

private:
    static constexpr size_t minimumCapacity = 256;
    static constexpr size_t bucketsPerPiece = 1024;

    struct Piece {
        JSWeakMap* map;
        uint32_t begin;
        bool isScanned { false };
        // Relative to begin.
        Vector<uint16_t> withUnmarkedKey { };
    };

    Lock m_lock;
    HashMap<JSWeakMap*, size_t> m_firstPieces;
    Vector<Piece> m_pieces;
    std::atomic<size_t> m_nextPiece { 0 };
};

} // namespace JSC
