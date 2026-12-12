#include "config.h"
#include "RetiredCellMemory.h"

#if BUSE(HARDENED_MALLOC)

#include "MarkedBlock.h"
#include "ThreadsEnabled.h"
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

static std::optional<Locker<Lock>> lockListOfRetiredMemory(Lock& lock)
{
    if (threadsEnabled()) [[unlikely]]
        return std::optional<Locker<Lock>> { std::in_place, lock };
    return std::nullopt;
}

void* RetiredBlocks::tryTake()
{
    auto locker = lockListOfRetiredMemory(m_lockForThreads);
    if (!m_residentBlocks.isEmpty())
        return m_residentBlocks.takeLast();
    return m_blocks.isEmpty() ? nullptr : m_blocks.takeLast();
}

void RetiredBlocks::add(void* block)
{
    {
        auto locker = lockListOfRetiredMemory(m_lockForThreads);
        if (m_residentBlocks.size() < maxResidentBlocks && m_residentBlocks.tryAppend(block))
            return;
    }
    releasePages(block, MarkedBlock::blockSize);
    auto locker = lockListOfRetiredMemory(m_lockForThreads);
    // Memory that the list has no room for is lost until the process ends. It never holds cells of another kind.
    m_blocks.tryAppend(block);
}

size_t RetiredLargeCells::roundUp(size_t size)
{
    size_t step = std::max<size_t>(4 * KB, std::bit_floor(size) / 8);
    return roundUpToMultipleOf(step, size);
}

void* RetiredLargeCells::tryTake(size_t size)
{
    auto locker = lockListOfRetiredMemory(m_lockForThreads);
    for (auto& ofOneSize : m_bySize) {
        if (ofOneSize.size != size || ofOneSize.entries.isEmpty())
            continue;
        Entry entry = ofOneSize.entries.takeLast();
        if (entry.isResident)
            m_numberOfResidentBytes -= size;
        return entry.memory;
    }
    return nullptr;
}

void RetiredLargeCells::add(void* memory, size_t size)
{
    ASSERT(size == roundUp(size));
    auto locker = lockListOfRetiredMemory(m_lockForThreads);
    size_t index = m_bySize.findIf([&](auto& ofOneSize) {
        return ofOneSize.size == size;
    });
    if (index == notFound) {
        index = m_bySize.size();
        if (!m_bySize.tryAppend(OfOneSize { size, { } })) {
            releasePages(memory, size);
            return;
        }
    }
    bool staysResident = m_numberOfResidentBytes + size <= maxResidentBytes;
    if (!staysResident) {
        locker.reset();
        releasePages(memory, size);
        if (threadsEnabled()) [[unlikely]]
            locker.emplace(m_lockForThreads);
    }
    if (m_bySize[index].entries.tryAppend(Entry { memory, staysResident })) {
        if (staysResident)
            m_numberOfResidentBytes += size;
    } else if (staysResident)
        releasePages(memory, size);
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
