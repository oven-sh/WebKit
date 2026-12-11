/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTOwnership.h"

#if ENABLE(AOT)

#include "BlockDirectoryInlines.h"
#include "ButterflyInlines.h"
#include "JSCInlines.h"
#include "MarkedBlockInlines.h"
#include "MarkedSpaceInlines.h"
#include "VMGroup.h"

#if AOT_HAS_OWNERS
#include <linux/membarrier.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC::AOT::Ownership {

bool has(Switch which)
{
    static const char* letters = getenv("TTL");
    return letters && strchr(letters, static_cast<char>(which));
}

// Tags then change as often as they can, so that any race test goes through the changes.
static bool isStressed()
{
    static const bool isSet = has(Switch::Stress);
    return isSet;
}

#if AOT_HAS_OWNERS
static bool tryPrepareToFenceAllCores() { return !syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0); }
static void fenceAllCores() { RELEASE_ASSERT(!syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0)); }
#else
static bool tryPrepareToFenceAllCores() { return false; }
static void fenceAllCores() { }
#endif

// While it is set, threads enter sections with no fence, and whoever takes a cell from them pays with a barrier on all cores.
// It fires when those have cost too much. Then they lock, and a cell is taken with no more than a change of its tag.
struct DataWatchpoint {
    static constexpr Seconds credit = 20_ms;
    static constexpr double timePerCost = 400;

    bool isInDebt(MonotonicTime now) const { return isStressed() ? !(now.secondsSinceEpoch().microsecondsAs<uint64_t>() % 4) : has(Switch::FireOnce) || now < timeWhenPaid.load(); }
    bool maySetAgain() const { return !isInDebt(MonotonicTime::now() - credit / 2); }
    void charge(MonotonicTime start)
    {
        MonotonicTime now = MonotonicTime::now();
        timeWhenPaid = std::min(std::max(timeWhenPaid.load(), now - credit) + (now - start) * timePerCost, now + 50_ms);
    }

    Lock lock;
    std::atomic<bool> hasFired { false };
    // And no section that began before that is left.
    std::atomic<bool> isQuiet { false };
    std::atomic<MonotonicTime> timeWhenPaid { };
};

struct alignas(128) Carrier {
    Instance* instance { nullptr };
    std::atomic<VM*> vm { nullptr };
    std::atomic<bool> isMarking { false };
    DataWatchpoint ownersAreAlone;
};

static constinit Lock s_lock;
static constinit std::array<Carrier, LastOwner + 1> s_carriers { };
alignas(128) static constinit DataWatchpoint s_openCellsStayOpen { };
static constinit OwnershipWords s_wordsOfNoThread = [] {
    OwnershipWords words { };
    words.tag = NoTag;
    return words;
}();
constinit thread_local OwnershipWords* s_wordsOfThread = &s_wordsOfNoThread;
constinit thread_local bool s_lockerLetsOthersAppend;
static constinit std::array<std::atomic<uint64_t>, 256> s_youngCellsByTag { };
static constinit std::atomic<uint64_t> s_nanosecondsInBarriers { };

static Vector<JSArray*>& segmentedArrays()
{
    static NeverDestroyed<Vector<JSArray*>> arrays;
    return arrays;
}

void forgetWordsOfThread()
{
    s_wordsOfThread = &s_wordsOfNoThread;
}

static void count(Counter counter)
{
    ++s_wordsOfThread->counters[static_cast<unsigned>(counter)];
}

static void printCounts()
{
    static constexpr std::array names { "sections", "locks", "locksWhileUnwatched", "reviews", "claims", "takes", "takesByReaders", "openedForReading", "openedForWriting", "closes", "segmented", "fragments", "barriers", "firings" };
    for (size_t i = 0; i < names.size(); ++i) {
        uint64_t sum = s_wordsOfNoThread.counters[i];
        for (Carrier& carrier : s_carriers)
            sum += carrier.instance ? carrier.instance->ownership.counters[i] : 0;
        dataLog(names[i], "=", sum, " ");
    }
    auto young = [](unsigned tag) { return s_youngCellsByTag[tag].load(); };
    dataLogLn("barrierMicroseconds=", s_nanosecondsInBarriers / 1000, "\nat their first collection: owned=", young(FirstOwner), " untagged=", young(1) + young(2), " unowned=", young(Unowned), " closed=", young(Closed),
        " sharedRead=", young(SharedRead), " sharedWrite=", young(SharedWrite), " segmented=", young(Segmented));
}

static void updateWords(Carrier& carrier)
{
    OwnershipWords& words = carrier.instance->ownership;
    auto expect = [&](uint32_t& word, const DataWatchpoint& watchpoint, uint32_t tag, IndexingType shape = NoIndexingShape) {
        bool isSet = !carrier.isMarking && !watchpoint.hasFired && words.tag != NoTag;
        WTF::atomicStore<MemoryOrder::Relaxed>(&word, (isSet ? tag : NoTag) << tagShift | shape);
    };
    expect(words.owned, carrier.ownersAreAlone, words.tag);
    expect(words.ownedInt32, carrier.ownersAreAlone, words.tag, Int32Shape);
    expect(words.ownedDouble, carrier.ownersAreAlone, words.tag, DoubleShape);
    expect(words.ownedContiguous, carrier.ownersAreAlone, words.tag, ContiguousShape);
    expect(words.sharedRead, s_openCellsStayOpen, SharedRead);
    expect(words.sharedWrite, s_openCellsStayOpen, SharedWrite);
}

static void updateWords(std::span<Carrier> carriers)
{
    Locker locker { s_lock };
    for (Carrier& carrier : carriers) {
        if (carrier.instance)
            updateWords(carrier);
    }
}

static bool anySection(std::span<Carrier> carriers, NOESCAPE const Invocable<bool(uintptr_t)> auto& matches)
{
    Locker locker { s_lock };
    return std::ranges::any_of(carriers, [&](Carrier& carrier) {
        return carrier.instance && matches(std::bit_cast<uintptr_t>(WTF::atomicLoad<MemoryOrder::Acquire>(&carrier.instance->ownership.section)));
    });
}

// The cell's tag has been changed, with a fence. A section waits for nothing, so this is in no cycle of waiters.
static void waitUntilSeen(DataWatchpoint& watchpoint, std::span<Carrier> carriers, JSCell* cell)
{
    if (watchpoint.isQuiet || has(Switch::UnsoundNoWaiting))
        return;
    RELEASE_ASSERT(!s_wordsOfThread->section);
    if (!has(Switch::NoWatchpoints)) {
        Locker locker { watchpoint.lock };
        if (!watchpoint.hasFired) {
            MonotonicTime start = MonotonicTime::now();
            if (watchpoint.isInDebt(start)) {
                count(Counter::Firings);
                watchpoint.hasFired = true;
                updateWords(carriers);
            }
            count(Counter::Barriers);
            fenceAllCores();
            watchpoint.charge(start);
            s_nanosecondsInBarriers += (MonotonicTime::now() - start).nanosecondsAs<uint64_t>();
        }
        if (watchpoint.hasFired && !anySection(carriers, [](uintptr_t section) { return !!section; })) {
            watchpoint.isQuiet = true;
            return;
        }
    }
    auto mayUseCell = [&](uintptr_t section) { return section == std::bit_cast<uintptr_t>(cell) || section & sectionUsesOtherCells; };
    for (unsigned round = 0; anySection(carriers, mayUseCell); ++round) {
        if (round < 100)
            spinLoopPause(4);
        else
            Thread::yield();
    }
}

static void setAgainIfPaid(DataWatchpoint& watchpoint, std::span<Carrier> carriers)
{
    if (!watchpoint.hasFired || !watchpoint.maySetAgain())
        return;
    Locker locker { watchpoint.lock };
    watchpoint.isQuiet = false;
    watchpoint.hasFired = false;
    updateWords(carriers);
}

static bool tryChangeTag(JSCell* cell, int from, int to)
{
    return cell->atomicCompareExchangeCellStateStrong(static_cast<CellState>(from), static_cast<CellState>(to)) == static_cast<CellState>(from);
}

uint32_t takeFromOtherOwner(JSCell* cell, Use use)
{
    for (unsigned round = 0;; ++round) {
        uint32_t header = headerOf(ThreadLocks::wordOf(cell)).load();
        int tag = tagIn(header);
        if (tag < BeingTaken)
            return header;
        if (tag == BeingTaken) {
            if (round < 200)
                spinLoopPause(8);
            else
                Thread::yield();
            continue;
        }
        Carrier& owner = s_carriers[tag];
        if (VM* vm = VMGroup::currentVM(); vm && owner.vm == vm) {
            s_wordsOfThread = &owner.instance->ownership;
            return header;
        }
        if (!tryChangeTag(cell, tag, BeingTaken))
            continue;
        count(onlyReads(use) ? Counter::TakesByReaders : Counter::Takes);
        if (!owner.isMarking)
            waitUntilSeen(owner.ownersAreAlone, singleElementSpan(owner), cell);
        tryChangeTag(cell, BeingTaken, Unowned);
    }
}

static uint64_t* vectorOf(Butterfly* butterfly)
{
    return std::bit_cast<uint64_t*>(butterfly);
}

static void flatten(JSObject* array)
{
    Butterfly* whole = array->butterflyWithoutLock();
    auto fragmentAt = [](uintptr_t link) { return std::bit_cast<Butterfly*>(link & ~isFirstFragment); };
    for (uintptr_t link = vectorOf(whole)[whole->vectorLength()]; link;) {
        Butterfly* fragment = fragmentAt(link);
        link = link & isFirstFragment ? 0 : vectorOf(fragment)[fragment->vectorLength()];
        size_t begin = link ? fragmentAt(link)->vectorLength() : 0;
        gcSafeMemcpy(vectorOf(whole) + begin, vectorOf(fragment) + begin, (fragment->vectorLength() - begin) * sizeof(uint64_t));
    }
    WTF::storeStoreFence();
    array->setPerCellBit(false);
}

void close(JSCell* cell)
{
    int tag = tagOf(cell);
    if (tag < SharedRead || tag > Segmented || !tryChangeTag(cell, tag, Closed))
        return;
    count(Counter::Closes);
    if (!cell->heap()->mutatorShouldBeFenced())
        waitUntilSeen(s_openCellsStayOpen, s_carriers, cell);
    if (tag == Segmented)
        flatten(asObject(cell));
}

void tryCloseForLoop(JSCell* cell)
{
    ThreadLocks::Word& word = ThreadLocks::wordOf(cell);
    if (ThreadLocks::tryLock(word, ThreadLocks::Kind::Cell))
        ThreadLocks::unlock(word);
}

static bool mayBeWrittenByAll(JSCell* cell)
{
    constexpr unsigned shortestWorthClosing = 64;
    IndexingType mode = cell->indexingMode();
    return cell->type() == ArrayType && (mode == ArrayWithInt32 || mode == ArrayWithDouble || mode == ArrayWithContiguous) && !cell->perCellBit()
        && (asObject(cell)->butterflyWithoutLock()->vectorLength() >= shortestWorthClosing || isStressed());
}

// A tagged cell needs no write barrier, so an old one is visited by the next collection.
static bool paysToRemember(OwnershipWords& words, JSCell* cell)
{
    constexpr unsigned elementsPaidForBySample = 512;
    if (!hasContiguous(cell->indexingType()) && !hasAnyArrayStorage(cell->indexingType()))
        return true;
    return words.random % (asObject(cell)->butterflyWithoutLock()->vectorLength() + 1) < elementsPaidForBySample;
}

static bool tryTag(Instance& instance, JSCell* cell, Use use)
{
    OwnershipWords& words = instance.ownership;
    int tag = tagOf(cell);
    if (tag < 0 || tag > Closed || instance.mutatorShouldBeFenced || words.tag == NoTag || !mayHaveOwner(cell->type()))
        return false;
    int wanted = words.tag;
    if (isStressed() ? use != Use::Write && words.random & 0x10000 : tag >= Unowned || &cell->owningVM() != instance.vm) {
        if (use == Use::Write || (use == Use::StoreElement && !mayBeWrittenByAll(cell))) {
            if (tag && tag < Unowned)
                tryChangeTag(cell, tag, Unowned);
            return false;
        }
        if (s_openCellsStayOpen.hasFired || (tag == Closed && !s_openCellsStayOpen.maySetAgain()))
            return false;
        wanted = onlyReads(use) ? SharedRead : SharedWrite;
    } else if (s_carriers[words.tag].ownersAreAlone.hasFired)
        return false;
    if (!tag && !paysToRemember(words, cell))
        return false;

    CellLocker locker { cell };
    if (tagOf(cell) != tag || (wanted == SharedWrite && !mayBeWrittenByAll(cell)))
        return false;
    instance.vm->writeBarrier(cell);
    count(wanted == SharedRead ? Counter::OpenedForReading : wanted == SharedWrite ? Counter::OpenedForWriting : Counter::Claims);
    return tryChangeTag(cell, tag ? tag : static_cast<int>(CellState::PossiblyGrey), wanted);
}

// A stub calls this, with no lock and outside of any section, if the tag keeps it from locking, and for a sample of its other locks.
extern "C" void SYSV_ABI aotReviewOwnership(Instance*, uintptr_t cellAndUse) REFERENCED_FROM_ASM WTF_INTERNAL;
extern "C" void SYSV_ABI aotReviewOwnership(Instance* instance, uintptr_t cellAndUse)
{
    OwnershipWords& words = instance->ownership;
    JSCell* cell = std::bit_cast<JSCell*>(cellAndUse & ~static_cast<uintptr_t>(7));
    Use use = static_cast<Use>(cellAndUse & 7);
    s_wordsOfThread = &words;
    count(Counter::Reviews);
    if (words.locksUntilReview < 0) {
        if (words.tag != NoTag) {
            setAgainIfPaid(s_carriers[words.tag].ownersAreAlone, singleElementSpan(s_carriers[words.tag]));
            setAgainIfPaid(s_openCellsStayOpen, s_carriers);
        }
        words.random = words.random * 1664525 + 1013904223;
        words.locksUntilReview = 1 + (words.random >> (tryTag(*instance, cell, use) ? 26 : 23));
        if (isStressed())
            words.locksUntilReview = 2 + words.locksUntilReview % 16;
        return;
    }
    int tag = tagIn(takeFromOtherOwner(cell, use));
    if (isWrittenByAll(tag) && (use == Use::ReadElement || use == Use::StoreElement) && tagIn(WTF::atomicLoad<MemoryOrder::Relaxed>(&words.sharedWrite)) == SharedWrite)
        return;
    s_wordsOfThread = &words;
    // Of another realm of this thread.
    if (tag >= FirstOwner && tag != static_cast<int>(words.tag))
        tryChangeTag(cell, tag, Unowned);
    else if (tag >= (onlyReads(use) ? SharedWrite : SharedRead) && tag <= Segmented)
        CellLocker closes { cell };
}

#if AOT_HAS_OWNERS
extern "C" void aotReviewOwnershipKeepingRegisters();
__asm__(
    ".text\n"
    ".p2align 4\n"
    "aotReviewOwnershipKeepingRegisters:\n"
    "push %rbp\n"
    "mov %rsp, %rbp\n"
    ".irp r, rax, rcx, rdx, rsi, rdi, r8, r9, r10, r11\n" "push %\\r\n" ".endr\n"
    "sub $256, %rsp\n"
    "and $-16, %rsp\n"
    ".irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15\n" "movaps %xmm\\n, 16 * \\n(%rsp)\n" ".endr\n"
    "mov %r13, %rdi\n"
    "mov 16(%rbp), %rsi\n"
    "call aotReviewOwnership\n"
    ".irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15\n" "movaps 16 * \\n(%rsp), %xmm\\n\n" ".endr\n"
    "lea -72(%rbp), %rsp\n"
    ".irp r, r11, r10, r9, r8, rdi, rsi, rdx, rcx, rax\n" "pop %\\r\n" ".endr\n"
    "pop %rbp\n"
    "ret\n"
);
static_assert(GPRInfo::jitDataRegister == X86Registers::r13);
#else
static void aotReviewOwnershipKeepingRegisters() { }
#endif

static bool tryEnterSectionOfAll(OwnershipWords& words, JSArray* array)
{
    beginSection(words, array);
    if (WTF::atomicLoad<MemoryOrder::Acquire>(&words.sharedWrite) >> tagShift == SharedWrite && isWrittenByAll(tagOf(array)))
        return true;
    endSection(words);
    return false;
}

static uint64_t holeOf(JSArray* array)
{
    return hasDouble(array->indexingType()) ? std::bit_cast<uint64_t>(PNaN) : 0;
}

// The elements stay where they are, so no store of another thread is lost. The new butterfly has room for them, for flatten().
static bool tryAddFragment(Instance& instance, JSArray* array, Butterfly* full, uint32_t length, uint64_t hole)
{
    VM& vm = *instance.vm;
    if (!has(Switch::Segments) || length > MAX_STORAGE_VECTOR_LENGTH / 2 || (ThreadLocks::wordOf(array).load() & lockBits))
        return false;
    uint32_t vectorLength = 2 * length + 1;
    void* base = vm.auxiliarySpace().allocate(vm, Butterfly::totalSize(0, 0, true, (vectorLength + 2) * sizeof(uint64_t)), nullptr, AllocationFailureMode::ReturnNull);
    if (!base)
        return false;
    Butterfly* grown = Butterfly::fromBase(base, 0, 0);
    grown->setVectorLength(vectorLength);
    grown->setPublicLength(length);
    std::fill_n(vectorOf(grown), vectorLength, hole);
    if (instance.mutatorShouldBeFenced)
        return false;
    {
        Locker locker { s_lock };
        segmentedArrays().append(array);
    }

    if (!tryEnterSectionOfAll(instance.ownership, array))
        return false;
    ThreadLocks::Word& word = ThreadLocks::wordOf(array);
    uint32_t header = headerOf(word).load();
    auto* butterflyWord = std::bit_cast<std::atomic<Butterfly*>*>(std::bit_cast<uintptr_t>(array) + JSObject::butterflyOffset());
    bool mayGrow = isWrittenByAll(tagIn(header)) && !(header & lockBits) && !array->structure()->outOfLineCapacity() && hole == holeOf(array);
    if (mayGrow && butterflyWord->load() == full && full->publicLength() == length && full->vectorLength() == length) {
        bool isFlat = tagIn(header) != Segmented;
        vectorOf(grown)[vectorLength] = std::bit_cast<uintptr_t>(full) | (isFlat ? isFirstFragment : 0);
        // elementsMayMove() sends the readers that know nothing of fragments to the lock. A cell is not always aligned for one
        // compare-and-swap of both words, so the held bit says that the butterfly is yet to follow.
        if (isFlat && headerOf(word).compare_exchange_strong(header, header | Segmented << tagShift | TypeInfoPerCellBit << 16 | ThreadLocks::heldBit)) {
            butterflyWord->store(grown, std::memory_order_release);
            word.store(static_cast<uint8_t>(header), std::memory_order_release);
            count(Counter::Segmentations);
            count(Counter::Fragments);
        } else if (!isFlat && butterflyWord->compare_exchange_strong(full, grown))
            count(Counter::Fragments);
    }
    endSection(instance.ownership);
    return mayGrow;
}

uint32_t tryAppendWithoutLock(Instance& instance, JSArray* array, JSValue value)
{
    OwnershipWords& words = instance.ownership;
    if (ThreadLocks::holdsAny())
        return 0;
    if (ThreadLocks::wordOf(array).load() & ThreadLocks::sharedBit) {
        setAgainIfPaid(s_openCellsStayOpen, s_carriers);
        words.random = words.random * 1664525 + 1013904223;
        tryTag(instance, array, Use::StoreElement);
    }
    while (tryEnterSectionOfAll(words, array)) {
        uint64_t hole = holeOf(array);
        if (hole ? !value.isNumber() || std::isnan(value.asNumber()) : hasInt32(array->indexingType()) && !value.isInt32()) {
            endSection(words);
            break;
        }
        Butterfly* butterfly = array->butterflyWithoutLock();
        auto* lengthWord = std::bit_cast<uint32_t*>(std::bit_cast<uintptr_t>(butterfly) + Butterfly::offsetOfPublicLength());
        uint32_t length = WTF::atomicLoad<MemoryOrder::Acquire>(lengthWord);
        if (length == butterfly->vectorLength()) {
            endSection(words);
            if (!tryAddFragment(instance, array, butterfly, length, hole))
                break;
            continue;
        }
        uint64_t bits = hole ? std::bit_cast<uint64_t>(value.asNumber()) : JSValue::encode(value);
        bool hasPlace = WTF::atomicCompareExchangeStrong(vectorOf(butterfly) + length, hole, bits) == hole;
        WTF::atomicCompareExchangeStrong(lengthWord, length, length + 1);
        endSection(words);
        if (hasPlace)
            return length + 1;
    }
    return 0;
}

void didCreateInstance(Instance& instance)
{
    OwnershipWords& words = instance.ownership;
    words.tag = NoTag;
    words.review = aotReviewOwnershipKeepingRegisters;
    words.sectionsAreFenced = has(Switch::NoWatchpoints);
    Carrier withoutTag;
    withoutTag.instance = &instance;
    updateWords(withoutTag);
    static const bool hasBarrier = isOn() && tryPrepareToFenceAllCores();
    if (!hasBarrier)
        return;
    [[maybe_unused]] static const bool prints = has(Switch::Counts) && !atexit(printCounts) && !at_quick_exit(printCounts);

    Locker locker { s_lock };
    for (uint32_t tag = FirstOwner; tag <= LastOwner; ++tag) {
        Carrier& carrier = s_carriers[tag];
        if (carrier.instance)
            continue;
        words.tag = tag;
        words.bitsOfBirth = static_cast<uint64_t>(tag ^ static_cast<uint8_t>(CellState::DefinitelyWhite)) << 56;
        carrier.instance = &instance;
        carrier.vm = instance.vm;
        carrier.isMarking = true;
        return;
    }
}

void willDestroyInstance(Instance& instance)
{
    forgetWordsOfThread();
    if (instance.ownership.tag == NoTag || !instance.ownership.review)
        return;
    Locker locker { s_lock };
    segmentedArrays().removeAllMatching([&](JSArray* array) { return instance.vm->heap.isShuttingDown() && array->owningVM().group() == instance.vm->group(); });
    for (size_t i = 0; i < std::size(instance.ownership.counters); ++i)
        s_wordsOfNoThread.counters[i] += instance.ownership.counters[i];
    s_carriers[instance.ownership.tag].vm = nullptr;
    s_carriers[instance.ownership.tag].instance = nullptr;
}

void setIsMarking(Instance& instance, bool isMarking)
{
    if (instance.ownership.tag == NoTag || !instance.ownership.review)
        return;
    RELEASE_ASSERT(!instance.ownership.section);
    Locker locker { s_lock };
    Carrier& carrier = s_carriers[instance.ownership.tag];
    carrier.isMarking = isMarking;
    updateWords(carrier);
}

void willBeginMarking(VM& vm)
{
    if (has(Switch::Counts)) {
        vm.heap.objectSpace().forEachBlock([&](MarkedBlock::Handle* block) {
            block->forEachLiveCell([&](size_t, HeapCell* heapCell, HeapCell::Kind kind) {
                auto* cell = static_cast<JSCell*>(heapCell);
                if (isJSCellKind(kind) && !vm.heap.isMarked(cell) && mayHaveOwner(cell->type()))
                    ++s_youngCellsByTag[std::clamp<int>(tagOf(cell), 0, FirstOwner)];
                return IterationStatus::Continue;
            });
        });
    }

    // So the marker never meets a fragment.
    Locker locker { s_lock };
    segmentedArrays().removeAllMatching([&](JSArray* array) {
        if (&array->owningVM() != &vm)
            return false;
        if (tryChangeTag(array, Segmented, SharedWrite))
            flatten(array);
        return true;
    });
}

} // namespace JSC::AOT::Ownership

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

#endif // ENABLE(AOT)
