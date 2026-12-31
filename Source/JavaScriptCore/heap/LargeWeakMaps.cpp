/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "LargeWeakMaps.h"

#include "JSCInlines.h"
#include "JSWeakMap.h"
#include "WeakMapImplInlines.h"

namespace JSC {

bool LargeWeakMaps::tryAdd(JSWeakMap* map)
{
    size_t capacity = map->bucketsInPause().size();
    if (capacity < minimumCapacity)
        return false;
    Locker locker { m_lock };
    if (m_firstPieces.add(map, m_pieces.size()).isNewEntry) {
        for (size_t begin = 0; begin < capacity; begin += bucketsPerPiece)
            m_pieces.append({ map, static_cast<uint32_t>(begin) });
    }
    return true;
}

void LargeWeakMaps::clear()
{
    m_firstPieces.clear();
    m_pieces.clear();
}

bool LargeWeakMaps::prepareToVisit()
{
    m_nextPiece.store(0);
    return std::ranges::any_of(m_pieces, [](const Piece& piece) {
        return !piece.isScanned || !piece.withUnmarkedKey.isEmpty();
    });
}

void LargeWeakMaps::visit(SlotVisitor& visitor)
{
    SetRootMarkReasonScope rootScope(visitor, RootMarkReason::Output);
    for (size_t number; (number = m_nextPiece++) < m_pieces.size();) {
        Piece& piece = m_pieces[number];
        auto buckets = piece.map->bucketsInPause().subspan(piece.begin);
        auto visitIfKeyIsMarked = [&](uint16_t index) {
            if (!visitor.isMarked(buckets[index].key()))
                return false;
            buckets[index].visitAggregate(visitor);
            return true;
        };
        if (std::exchange(piece.isScanned, true)) {
            piece.withUnmarkedKey.removeAllMatching(visitIfKeyIsMarked);
            continue;
        }
        Vector<uint16_t, bucketsPerPiece> withUnmarkedKey;
        for (uint16_t index = 0; index < std::min(buckets.size(), bucketsPerPiece); ++index) {
            if (!buckets[index].isEmpty() && !buckets[index].isDeleted() && !visitIfKeyIsMarked(index))
                withUnmarkedKey.append(index);
        }
        piece.withUnmarkedKey.append(withUnmarkedKey.span());
    }
}

bool LargeWeakMaps::tryReconcile(JSWeakMap* map)
{
    auto buckets = map->bucketsInPause();
    auto first = buckets.size() < minimumCapacity ? std::nullopt : m_firstPieces.getOptional(map);
    if (!first)
        return false;
    uint32_t numberDeleted = 0;
    for (const Piece& piece : m_pieces.subspan(*first)) {
        if (piece.map != map)
            break;
        RELEASE_ASSERT(piece.isScanned);
        for (uint16_t index : piece.withUnmarkedKey) {
            ASSERT(!map->heap()->isMarked(buckets[piece.begin + index].key()));
            buckets[piece.begin + index].makeDeleted();
        }
        numberDeleted += piece.withUnmarkedKey.size();
    }
    map->didDeleteDeadBuckets(numberDeleted);
    return true;
}

} // namespace JSC
