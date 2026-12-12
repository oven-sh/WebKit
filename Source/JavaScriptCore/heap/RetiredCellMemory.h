#pragma once

#include <bmalloc/BPlatform.h>
#include <wtf/Platform.h>

#if BUSE(HARDENED_MALLOC)

#include <wtf/Lock.h>
#include <wtf/Noncopyable.h>
#include <wtf/StdLibExtras.h>
#include <wtf/Vector.h>
#include <wtf/text/CString.h>

namespace JSC {

// An address of the cage that has held cells of one kind holds no cells of another kind while the heap lives. So what a directory or a subspace has no use
// for goes into one of these lists and not back to the cage. But for a little the pages go back to the system. Without threads all of this is for the thread
// with access to the heap.

// The memory of MarkedBlocks.
class RetiredBlocks {
    WTF_MAKE_NONCOPYABLE(RetiredBlocks);
public:
    RetiredBlocks() = default;

    void* tryTake();
    void add(void* block);

    template<typename Functor> void removeAll(const Functor& functor)
    {
        for (void* block : std::exchange(m_residentBlocks, { }))
            functor(block);
        for (void* block : std::exchange(m_blocks, { }))
            functor(block);
    }

private:
    static constexpr size_t maxResidentBlocks = 64;

    Lock m_lockForThreads;
    Vector<void*> m_residentBlocks;
    Vector<void*> m_blocks;
};

// The memory of cells that are larger than a block.
class RetiredLargeCells {
    WTF_MAKE_NONCOPYABLE(RetiredLargeCells);
public:
    RetiredLargeCells() = default;

    // Large cells have every length. Their memory comes in steps, so that it fits more than one of them.
    static size_t roundUp(size_t);

    void* tryTake(size_t);
    // The size is what roundUp() has returned for this memory.
    void add(void*, size_t);

    template<typename Functor> void removeAll(const Functor& functor)
    {
        for (auto& ofOneSize : std::exchange(m_bySize, { })) {
            for (auto& entry : ofOneSize.entries)
                functor(entry.memory);
        }
        m_numberOfResidentBytes = 0;
    }

private:
    static constexpr size_t maxResidentBytes = 16 * MB;

    struct Entry {
        void* memory;
        bool isResident;
    };
    struct OfOneSize {
        size_t size;
        Vector<Entry> entries;
    };

    Lock m_lockForThreads;
    Vector<OfOneSize> m_bySize;
    size_t m_numberOfResidentBytes { 0 };
};

// The heaps of a VMGroup share their cage, so they share the list of each kind too. A subspace has the same name in all of them.
class RetiredMemoryOfGroup {
    WTF_MAKE_NONCOPYABLE(RetiredMemoryOfGroup);
public:
    RetiredMemoryOfGroup() = default;

    RetiredBlocks& blocksOfIsoSubspaces() LIFETIME_BOUND { return m_blocksOfIsoSubspaces; }
    RetiredBlocks& blocksOf(const ASCIICString& subspaceName, size_t cellSize) LIFETIME_BOUND { return ensureKind(subspaceName, cellSize).blocks; }
    RetiredLargeCells& largeCellsOf(const ASCIICString& subspaceName) LIFETIME_BOUND { return ensureKind(subspaceName, 0).largeCells; }

    // After the last heap has ended.
    template<typename Functor> void removeAll(const Functor& functor)
    {
        Locker locker { m_lock };
        m_blocksOfIsoSubspaces.removeAll(functor);
        for (auto& kind : m_kinds) {
            kind->blocks.removeAll(functor);
            kind->largeCells.removeAll(functor);
        }
    }

private:
    struct Kind {
        WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Kind);
        Vector<char> subspaceName;
        size_t cellSize { 0 };
        RetiredBlocks blocks;
        RetiredLargeCells largeCells;
    };

    Kind& ensureKind(const ASCIICString& subspaceName, size_t cellSize);

    RetiredBlocks m_blocksOfIsoSubspaces;
    Lock m_lock;
    Vector<std::unique_ptr<Kind>> m_kinds WTF_GUARDED_BY_LOCK(m_lock);
};

} // namespace JSC

#endif // BUSE(HARDENED_MALLOC)
