#include "config.h"
#include "RetiredCellMemory.h"

#if BUSE(HARDENED_MALLOC)

#include "AlignedMemoryAllocator.h"
#include "MarkedSpace.h"
#include "ThreadsEnabled.h"
#include <algorithm>
#include <bit>
#include <optional>
#include <sys/mman.h>
#include <wtf/PageBlock.h>

namespace JSC {

// The memory reads as zero from here on.
static void releasePages(void* memory, size_t size)
{
    uintptr_t start = roundUpToMultipleOf(WTF::pageSize(), std::bit_cast<uintptr_t>(memory));
    uintptr_t end = (std::bit_cast<uintptr_t>(memory) + size) & ~(WTF::pageSize() - 1);
    if (start >= end)
        return;
    while (madvise(std::bit_cast<void*>(start), end - start, MADV_DONTNEED) == -1 && errno == EAGAIN) { }
}

// While the thread is busy this much stays resident, for kinds that take turns. The rest is surplus.
static constexpr size_t retiredBytesToKeep = 32 * MB;
static constexpr size_t retiredBytesPerBatch = 1 * MB;
static constexpr size_t maxRetiredPiecesPerBatch = 128;

static ALWAYS_INLINE std::optional<Locker<Lock>> lockRetiredMemory(Lock& lock)
{
    if (threadsEnabled()) [[unlikely]]
        return std::optional<Locker<Lock>> { std::in_place, lock };
    return std::nullopt;
}

bool RetiredMemory::hasResidentPiece(MarkedSpace& space) const
{
    auto locker = lockRetiredMemory(space.retiredPages().m_lock);
    return hasResidentPiece();
}

void* RetiredMemory::tryTake(MarkedSpace& space)
{
    RetiredPages& pages = space.retiredPages();
    auto locker = lockRetiredMemory(pages.m_lock);
    if (threadsEnabled()) [[unlikely]]
        pages.m_lastTimeWanted = ApproximateTime::now();
    size_t toRelease = 0;
    if (hasResidentPiece()) {
        pages.m_lists.remove(this);
        pages.m_numberOfBytes -= m_pieceSize;
    } else
        toRelease = pages.countTouchedBytes(m_pieceSize);
    void* piece = m_pieces.isEmpty() ? nullptr : m_pieces.takeLast();
    m_numberOfReleasedPieces = std::min(m_numberOfReleasedPieces, m_pieces.size());
    m_numberOfUnusedPieces = std::min(m_numberOfUnusedPieces, m_pieces.size());
    if (hasResidentPiece())
        pages.m_lists.append(this);
    if (pages.m_batchesInRelease) [[unlikely]]
        pages.waitUntilReleased(piece);
    locker.reset();
    pages.release(toRelease, retiredBytesToKeep);
    return piece;
}

void RetiredMemory::add(MarkedSpace& space, void* piece)
{
    RetiredPages& pages = space.retiredPages();
    auto locker = lockRetiredMemory(pages.m_lock);
    bool wasListed = hasResidentPiece();
    if (!m_pieces.tryAppend(piece)) [[unlikely]] {
        // Memory that the list has no room for is lost until the process ends. It never holds cells of another kind.
        releasePages(piece, m_pieceSize);
        return;
    }
    if (wasListed)
        pages.m_lists.remove(this);
    pages.m_lists.append(this);
    pages.m_numberOfBytes += m_pieceSize;
}

// Blocks tend to retire in the order of their addresses, so one system call does for many of a batch.
static void releasePagesOfSortedPieces(std::span<void* const> batch, size_t pieceSize)
{
    for (size_t i = 0; i < batch.size();) {
        void* first = batch[i];
        size_t size = pieceSize;
        while (++i < batch.size() && std::bit_cast<uintptr_t>(batch[i]) == std::bit_cast<uintptr_t>(first) + size)
            size += pieceSize;
        releasePages(first, size);
    }
}

size_t RetiredPages::releaseBatch(RetiredMemory& list, size_t end)
{
    size_t pieceSize = list.m_pieceSize;
    size_t begin = list.m_numberOfReleasedPieces;
    ASSERT(begin < end);
    auto batch = list.m_pieces.mutableSpan().subspan(begin, std::min(end - begin, std::clamp<size_t>(retiredBytesPerBatch / pieceSize, 1, maxRetiredPiecesPerBatch)));
    std::ranges::sort(batch);
    size_t numberOfBytes = batch.size() * pieceSize;
    list.m_numberOfReleasedPieces += batch.size();
    m_numberOfBytes -= numberOfBytes;
    if (!list.hasResidentPiece())
        m_lists.remove(&list);
    if (threadsEnabled()) [[unlikely]]
        releaseWithoutLock(batch, pieceSize);
    else
        releasePagesOfSortedPieces(batch, pieceSize);
    return numberOfBytes;
}

// Its pieces stay on their list, or a full cage could fail an allocation that it has room for. Whoever takes one waits, since its cells would be zeroed.
struct RetiredPages::BatchInRelease {
    Vector<void*, maxRetiredPiecesPerBatch> sortedPieces;
    BatchInRelease* next { nullptr };
};

void RetiredPages::releaseWithoutLock(std::span<void* const> sortedPieces, size_t pieceSize) WTF_IGNORES_THREAD_SAFETY_ANALYSIS
{
    BatchInRelease batch;
    batch.sortedPieces.append(sortedPieces);
    batch.next = std::exchange(m_batchesInRelease, &batch);
    m_lock.unlock();
    releasePagesOfSortedPieces(batch.sortedPieces.span(), pieceSize);
    m_lock.lock();
    BatchInRelease** link = &m_batchesInRelease;
    while (*link != &batch)
        link = &(*link)->next;
    *link = batch.next;
    m_didReleaseBatch.notifyAll();
}

void RetiredPages::waitUntilReleased(void* piece)
{
    assertIsHeld(m_lock);
    m_didReleaseBatch.wait(m_lock, [&] {
        for (BatchInRelease* batch = m_batchesInRelease; batch; batch = batch->next) {
            if (std::ranges::binary_search(batch->sortedPieces, piece))
                return false;
        }
        return true;
    });
}

bool RetiredPages::isEmpty()
{
    auto locker = lockRetiredMemory(m_lock);
    return !m_numberOfBytes;
}

// What other threads retire meanwhile does not add to the work.
void RetiredPages::release(size_t numberOfBytes, size_t numberOfBytesToKeep)
{
    if (!numberOfBytes)
        return;
    auto locker = lockRetiredMemory(m_lock);
    while (numberOfBytes && m_numberOfBytes > numberOfBytesToKeep) {
        numberOfBytes = std::min(numberOfBytes, m_numberOfBytes - numberOfBytesToKeep);
        RetiredMemory& list = *m_lists.head();
        numberOfBytes -= std::min(numberOfBytes, releaseBatch(list, list.m_pieces.size()));
    }
}

size_t RetiredPages::countTouchedBytes(size_t numberOfBytes)
{
    m_numberOfBytesToMakeUpFor += numberOfBytes;
    return m_numberOfBytesToMakeUpFor < retiredBytesPerBatch ? 0 : std::exchange(m_numberOfBytesToMakeUpFor, 0);
}

void RetiredPages::willTouch(size_t numberOfBytes)
{
    auto locker = lockRetiredMemory(m_lock);
    size_t toRelease = countTouchedBytes(numberOfBytes);
    locker.reset();
    release(toRelease, retiredBytesToKeep);
}

void RetiredPages::releaseSurplus()
{
    release(SIZE_MAX, retiredBytesToKeep);
}

void RetiredPages::releaseSurplusOfLastCycle()
{
    if (m_hasCycleEnded.exchange(false, std::memory_order_relaxed))
        releaseSurplus();
}

void RetiredPages::releaseUnused(ApproximateTime deadline)
{
    if (threadsEnabled()) [[unlikely]] {
        // The sweeper of each heap calls this every 100 ms.
        Locker locker { m_lock };
        ApproximateTime now = ApproximateTime::now();
        if (now < m_timeToLookForUnused)
            return;
        m_timeToLookForUnused = now + 90_ms;
    }
    while (ApproximateTime::now() < deadline) {
        auto locker = lockRetiredMemory(m_lock);
        RetiredMemory* list = m_lists.head();
        while (list && list->m_numberOfReleasedPieces >= list->m_numberOfUnusedPieces)
            list = list->next();
        if (!list)
            break;
        releaseBatch(*list, list->m_numberOfUnusedPieces);
    }
    auto locker = lockRetiredMemory(m_lock);
    for (RetiredMemory* list = m_lists.head(); list; list = list->next())
        list->m_numberOfUnusedPieces = list->m_pieces.size();
}

void RetiredPages::releaseAllUnlessWantedWithin(Seconds time, const ScopedLambda<bool()>& shouldStop)
{
    while (!shouldStop()) {
        auto locker = lockRetiredMemory(m_lock);
        if (!m_numberOfBytes || ApproximateTime::now() - m_lastTimeWanted < time)
            return;
        RetiredMemory& list = *m_lists.head();
        releaseBatch(list, list.m_pieces.size());
    }
}

size_t RetiredLargeCells::roundUp(size_t size)
{
    size_t step = std::max<size_t>(4 * KB, std::bit_floor(size) / 8);
    return roundUpToMultipleOf(step, size);
}

RetiredMemory* RetiredLargeCells::find(size_t size) const
{
    for (auto& list : m_bySize) {
        if (list->pieceSize() == size)
            return list.get();
    }
    return nullptr;
}

void* RetiredLargeCells::tryTake(MarkedSpace& space, size_t size)
{
    auto locker = lockRetiredMemory(space.retiredPages().m_lock);
    RetiredMemory* list = find(size);
    locker.reset();
    if (list)
        return list->tryTake(space);
    space.retiredPages().willTouch(size);
    return nullptr;
}

void RetiredLargeCells::add(MarkedSpace& space, void* memory, size_t size)
{
    ASSERT(size == roundUp(size));
    auto locker = lockRetiredMemory(space.retiredPages().m_lock);
    RetiredMemory* list = find(size);
    if (!list) {
        if (void* memoryOfList = WTF_TRY_MALLOC_FOR_CLASS(RetiredMemory, sizeof(RetiredMemory)))
            list = new (NotNull, memoryOfList) RetiredMemory(size);
        if (!list || !m_bySize.tryAppend(std::unique_ptr<RetiredMemory> { list })) [[unlikely]] {
            releasePages(memory, size);
            return;
        }
    }
    locker.reset();
    list->add(space, memory);
}

void RetiredLargeCells::freeAll(MarkedSpace& space, AlignedMemoryAllocator& allocator)
{
    for (auto& list : std::exchange(m_bySize, { })) {
        while (void* memory = list->tryTake(space))
            allocator.freeMemory(memory);
    }
}

RetiredMemoryOfGroup::RetiredMemoryOfGroup()
    : m_blocksOfIsoSubspaces(MarkedBlock::blockSize)
{
}

RetiredMemoryOfGroup::Kind::Kind()
    : blocks(MarkedBlock::blockSize)
{
}

auto RetiredMemoryOfGroup::ensureKind(const ASCIICString& subspaceName, size_t cellSize) -> Kind&
{
    Locker locker { m_lock };
    for (auto& kind : m_kinds) {
        if (kind->cellSize == cellSize && equalSpans(kind->subspaceName.span(), subspaceName.span()))
            return *kind;
    }
    m_kinds.append(makeUnique<Kind>());
    Kind& kind = *m_kinds.last();
    kind.subspaceName.append(subspaceName.span());
    kind.cellSize = cellSize;
    return kind;
}

} // namespace JSC

#endif // BUSE(HARDENED_MALLOC)
