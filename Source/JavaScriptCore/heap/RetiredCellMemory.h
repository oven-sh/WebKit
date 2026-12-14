#pragma once

#include <bmalloc/BPlatform.h>
#include <wtf/Platform.h>

#if BUSE(HARDENED_MALLOC)

#include <atomic>
#include <wtf/ApproximateTime.h>
#include <wtf/Condition.h>
#include <wtf/DoublyLinkedList.h>
#include <wtf/Lock.h>
#include <wtf/Noncopyable.h>
#include <wtf/ScopedLambda.h>
#include <wtf/StdLibExtras.h>
#include <wtf/Vector.h>
#include <wtf/text/CString.h>

namespace JSC {

class AlignedMemoryAllocator;
class MarkedSpace;
class RetiredMemoryOfGroup;

// An address of the cage that has held cells of one kind holds no cells of another kind while the heap lives. So what a directory or a subspace has no use
// for goes into one of these lists and not back to the cage. Only the pages go back, to the system. Without threads all of this is for the thread with access to
// the heap. With threads the lock of a RetiredPages also guards all of its lists.

// Pieces of memory of one size: MarkedBlocks, or cells that are larger than a block.
class RetiredMemory : public DoublyLinkedListNode<RetiredMemory> {
    WTF_MAKE_NONCOPYABLE(RetiredMemory);
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(RetiredMemory);
public:
    explicit RetiredMemory(size_t pieceSize)
        : m_pieceSize(pieceSize)
    {
    }

    size_t pieceSize() const { return m_pieceSize; }
    bool hasResidentPiece(MarkedSpace&) const;

    // Null is taken to mean that the caller allocates a new piece.
    void* tryTake(MarkedSpace&);
    void add(MarkedSpace&, void*);

private:
    friend class RetiredMemoryOfGroup;
    friend class RetiredPages;
    friend class WTF::DoublyLinkedListNode<RetiredMemory>;

    bool hasResidentPiece() const { return m_numberOfReleasedPieces < m_pieces.size(); }

    RetiredMemory* m_prev { nullptr };
    RetiredMemory* m_next { nullptr };
    const size_t m_pieceSize;
    // A stack. Both numbers count from its bottom.
    Vector<void*> m_pieces;
    size_t m_numberOfReleasedPieces { 0 };
    size_t m_numberOfUnusedPieces { 0 }; // Since RetiredPages::releaseUnused().
};

// The pages that the lists of one heap or one group keep resident, so that a kind that is needed again soon takes no page faults.
class RetiredPages {
    WTF_MAKE_NONCOPYABLE(RetiredPages);
public:
    RetiredPages() = default;

    bool isEmpty();

    // Memory that is not resident is about to be used. As much of the surplus is released, so that the peaks of different kinds do not add up.
    void willTouch(size_t numberOfBytes);
    void releaseSurplus();
    void releaseAll() { release(SIZE_MAX, 0); }
    // Those that nobody has taken since the last call.
    void releaseUnused(ApproximateTime deadline);

    // Only the first call after a collection releases any. The other heaps of a group would release what the first has just retired.
    void releaseSurplusOfLastCycle();
    void didFinishCollection() { m_hasCycleEnded.store(true, std::memory_order_relaxed); }

    // For a thread that sleeps where no timer fires. While another allocates, this is left to that one.
    void releaseAllUnlessWantedWithin(Seconds, const ScopedLambda<bool()>& shouldStop);

private:
    friend class RetiredLargeCells;
    friend class RetiredMemory;

    // Returns how many to release for them.
    size_t countTouchedBytes(size_t);
    void release(size_t numberOfBytes, size_t numberOfBytesToKeep);

    // With threads these are called with the lock, and let go of it for a while.
    size_t releaseBatch(RetiredMemory&, size_t end);
    void releaseWithoutLock(std::span<void* const> sortedPieces, size_t pieceSize);
    void waitUntilReleased(void* piece);

    struct BatchInRelease;

    // Those that have a resident piece, the least recently used first.
    DoublyLinkedList<RetiredMemory> m_lists;
    size_t m_numberOfBytes { 0 };
    size_t m_numberOfBytesToMakeUpFor { 0 };
    std::atomic<bool> m_hasCycleEnded { false };

    // These are only used with threads.
    Lock m_lock;
    Condition m_didReleaseBatch;
    BatchInRelease* m_batchesInRelease { nullptr };
    ApproximateTime m_lastTimeWanted;
    ApproximateTime m_timeToLookForUnused;
};

// The memory of cells that are larger than a block.
class RetiredLargeCells {
    WTF_MAKE_NONCOPYABLE(RetiredLargeCells);
public:
    RetiredLargeCells() = default;

    // Large cells have every length. Their memory comes in steps, so that it fits more than one of them.
    static size_t roundUp(size_t);

    void* tryTake(MarkedSpace&, size_t);
    // The size is what roundUp() has returned for this memory.
    void add(MarkedSpace&, void*, size_t);

    void freeAll(MarkedSpace&, AlignedMemoryAllocator&);

private:
    friend class RetiredMemoryOfGroup;

    RetiredMemory* find(size_t) const;

    Vector<std::unique_ptr<RetiredMemory>> m_bySize;
};

// The heaps of a VMGroup share their cage, so they share the list of each kind too. A subspace has the same name in all of them.
class RetiredMemoryOfGroup {
    WTF_MAKE_NONCOPYABLE(RetiredMemoryOfGroup);
public:
    RetiredMemoryOfGroup();

    RetiredPages& pages() LIFETIME_BOUND { return m_pages; }
    RetiredMemory& blocksOfIsoSubspaces() LIFETIME_BOUND { return m_blocksOfIsoSubspaces; }
    RetiredMemory& blocksOf(const ASCIICString& subspaceName, size_t cellSize) LIFETIME_BOUND { return ensureKind(subspaceName, cellSize).blocks; }
    RetiredLargeCells& largeCellsOf(const ASCIICString& subspaceName) LIFETIME_BOUND { return ensureKind(subspaceName, 0).largeCells; }

    // After the last heap has ended.
    template<typename Functor> void forEachPiece(const Functor& functor)
    {
        auto visit = [&](RetiredMemory& list) {
            for (void* piece : list.m_pieces)
                functor(piece);
        };
        Locker locker { m_lock };
        visit(m_blocksOfIsoSubspaces);
        for (auto& kind : m_kinds) {
            visit(kind->blocks);
            for (auto& list : kind->largeCells.m_bySize)
                visit(*list);
        }
    }

private:
    struct Kind {
        WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Kind);
        Kind();

        Vector<char> subspaceName;
        size_t cellSize { 0 };
        RetiredMemory blocks;
        RetiredLargeCells largeCells;
    };

    Kind& ensureKind(const ASCIICString& subspaceName, size_t cellSize);

    RetiredPages m_pages;
    RetiredMemory m_blocksOfIsoSubspaces;
    Lock m_lock;
    Vector<std::unique_ptr<Kind>> m_kinds WTF_GUARDED_BY_LOCK(m_lock);
};

} // namespace JSC

#endif // BUSE(HARDENED_MALLOC)
