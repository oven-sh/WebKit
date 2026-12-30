/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTStripedTable.h"

#if ENABLE(AOT)

#include "AOTInstance.h"
#include "AOTOperationArguments.h"
#include "AOTOperationScope.h"
#include "AOTSchemaRuntimeOperations.h"
#include "HashMapHelper.h"
#include "JSCInlines.h"
#include "JSMapInlines.h"
#include "JSSetInlines.h"
#include "JSThread.h"
#include "LargeCellReserve.h"
#include "StampClock.h"
#include <numeric>
#include <wtf/MallocSpan.h>
#include <wtf/NumberOfCores.h>
#include <wtf/PageBlock.h>
#include <wtf/ParallelHelperPool.h>

#if OS(LINUX)
#include <sys/mman.h>
#endif

#if CPU(X86_64)
#include <emmintrin.h>
#else
#include <arm_neon.h>
#endif

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC { namespace AOT {

// Stands beside each key in a table that had strings when it was striped, and saves a lookup the cache misses for the string and its characters.
// It is the characters and the length of a short Latin-1 string, the hash of any other string, and zero for other keys.
struct StripedTable::Text {
    static constexpr unsigned maxLength = 15;

    static ALWAYS_INLINE bool canReadAtOnce(std::span<const Latin1Character> characters)
    {
        return !ASAN_ENABLED && isX86_64() && characters.size() && (std::bit_cast<uintptr_t>(characters.data()) & 4095) <= 4096 - sizeof(Text);
    }

    static ALWAYS_INLINE Text ofShort(std::span<const Latin1Character> characters)
    {
        const size_t length = characters.size();
        const Latin1Character* data = characters.data();
        Text text { 0, (0x80 | static_cast<uint64_t>(length)) << 56 };
        // Lengths vary too much for a branch on them.
        if (canReadAtOnce(characters)) [[likely]] {
            static constexpr uint64_t masks[] { ~0ull, ~0ull, 0, 0 };
            const char* mask = std::bit_cast<const char*>(&masks[2]) - length;
            text.low = WTF::unalignedLoad<uint64_t>(data) & WTF::unalignedLoad<uint64_t>(mask);
            text.high |= WTF::unalignedLoad<uint64_t>(data + 8) & WTF::unalignedLoad<uint64_t>(mask + 8);
        } else if (length >= 8) {
            text.low = WTF::unalignedLoad<uint64_t>(data);
            text.high |= WTF::unalignedLoad<uint64_t>(data + length - 8) >> 8 >> 8 * (maxLength - length);
        } else {
            for (size_t index = 0; index < length; ++index)
                text.low |= static_cast<uint64_t>(data[index]) << 8 * index;
        }
        return text;
    }

    static Text ofHash(unsigned hash) { return { hash, 1 }; }
    bool isWholeString() const { return high >> 63; }
    friend bool operator==(Text a, Text b) { return !((a.low ^ b.low) | (a.high ^ b.high)); }

    uint64_t low { 0 };
    uint64_t high { 0 };
};

// The entries whose positions lie in one range. A full segment gives the upper half of its range to a new one, which follows it in a list.
class StripedTable::Segment final : public JSCell {
public:
    using Base = JSCell;
    static constexpr DestructionMode needsDestruction = DoesNotNeedDestruction;

    template<typename CellType, SubspaceAccess>
    static CompleteSubspace* subspaceFor(VM& vm) { return &vm.heap.compactTableSpace(); }

    DECLARE_INFO;
    DECLARE_VISIT_CHILDREN;

    static constexpr unsigned capacity = 46;
    static constexpr uint64_t allSlots = (1ull << capacity) - 1;
    static constexpr uint32_t isLocked = 1;
    static constexpr uint32_t isRetired = 2;
    static constexpr uint32_t nextVersion = 4;

    struct alignas(16) Pair {
        // A value is replaced without the lock, by a compare-and-swap of the pair. This makes that fail from now on.
        EncodedJSValue takeKey() { return key.exchange(0); }

        bool tryReplaceValue(EncodedJSValue expectedKey, EncodedJSValue expected, EncodedJSValue replacement)
        {
            auto both = [&](uint64_t value) { return static_cast<__uint128_t>(value) << 64 | static_cast<uint64_t>(expectedKey); };
            return __sync_bool_compare_and_swap(std::bit_cast<__uint128_t*>(this), both(expected), both(replacement));
        }

        Text& text() { return *std::bit_cast<Text*>(this + 1); }

        std::atomic<EncodedJSValue> key;
        std::atomic<EncodedJSValue> value;
    };

    struct Body {
        ALWAYS_INLINE uint64_t slotsWithTag(uint8_t tag) const
        {
            uint64_t slots = 0;
            for (unsigned first = 0; first < sizeof(tags); first += 16) {
#if CPU(X86_64)
                uint64_t found = _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_load_si128(std::bit_cast<const __m128i*>(tags + first)), _mm_set1_epi8(tag)));
#else
                uint8x16_t bits = vandq_u8(vceqq_u8(vld1q_u8(tags + first), vdupq_n_u8(tag)), vreinterpretq_u8_u64(vdupq_n_u64(0x8040201008040201)));
                uint64_t found = vaddv_u8(vget_low_u8(bits)) | vaddv_u8(vget_high_u8(bits)) << 8;
#endif
                slots |= found << first;
            }
            return slots;
        }
        uint64_t freeSlots() const { return slotsWithTag(0) & allSlots; }
        uint64_t takenSlots() const { return ~slotsWithTag(0) & allSlots; }

        // Fails if a key has come or gone since that version.
        bool tryLock(uint32_t seen)
        {
            bool hasLock = !(seen & isLocked) && version.compare_exchange_strong(seen, seen | isLocked);
            WTF::storeStoreFence();
            return hasLock;
        }
        void unlock() { version.store(version.load(std::memory_order_relaxed) - isLocked + nextVersion, std::memory_order_release); }

        // False if it never will be.
        NEVER_INLINE bool waitUntilUnlocked() const
        {
            for (unsigned spins = 0;; ++spins) {
                if (uint32_t state = version.load(std::memory_order_acquire) & (isLocked | isRetired); state != isLocked)
                    return !state;
                if (spins < 100)
                    spinLoopPause(1);
                else
                    Thread::yield();
            }
        }

        bool lockUnlessRetired()
        {
            while (!tryLock(version.load())) {
                if (!waitUntilUnlocked())
                    return false;
            }
            return true;
        }

        // Like takeKey() for each of the slots, with one fence for all.
        ALWAYS_INLINE void takeKeys(uint64_t slots, std::array<EncodedJSValue, capacity>& keys)
        {
            for (; slots; slots &= slots - 1) {
                const unsigned slot = std::countr_zero(slots);
                keys[slot] = pair(slot).key.load(std::memory_order_relaxed);
                pair(slot).key.store(0, std::memory_order_relaxed);
            }
            WTF::storeLoadFence();
        }

        void retire()
        {
            if (lockUnlessRetired())
                version.store(version.load(std::memory_order_relaxed) | isRetired, std::memory_order_release);
        }

        // The entries follow this header, each a pair and perhaps a text, and the stamps follow them.
        static constexpr size_t offsetOfEntry(unsigned slot, bool hasTexts) { return sizeof(Body) + (slot * sizeof(Pair) << hasTexts); }
        static constexpr size_t size(bool hasTexts) { return offsetOfEntry(capacity, hasTexts) + capacity * sizeof(uint64_t); }
        char* at(size_t offset) { return std::bit_cast<char*>(std::bit_cast<uintptr_t>(this) + offset); }
        Pair& pair(unsigned slot) { return *std::bit_cast<Pair*>(at(offsetOfEntry(slot, hasTexts))); }
        uint64_t& stamp(unsigned slot) { return std::bit_cast<uint64_t*>(at(offsetOfEntry(capacity, hasTexts)))[slot]; }

        // An entry with a text is put near a slot that follows from its tag, so that a lookup can fetch it together with the header.
        static unsigned homeSlotOf(uint8_t tag) { return tag * (capacity / 2) >> 8 << 1; }
        unsigned slotFor(uint8_t tag, uint64_t free) const
        {
            const uint64_t behindHome = hasTexts ? free >> homeSlotOf(tag) << homeSlotOf(tag) : 0;
            return std::countr_zero(behindHome ? behindHome : free);
        }

        ALWAYS_INLINE void willStore(JSValue value)
        {
            if (value.isCell() && !mayHaveCells.load(std::memory_order_relaxed))
                mayHaveCells.store(true, std::memory_order_relaxed);
        }

        ALWAYS_INLINE void fill(unsigned slot, uint8_t tag, EncodedJSValue key, Text text, EncodedJSValue value, uint64_t stamp)
        {
            Pair& entry = pair(slot);
            if (hasTexts)
                entry.text() = text;
            this->stamp(slot) = stamp;
            willStore(JSValue::decode(key));
            willStore(JSValue::decode(value));
            entry.value.store(value, std::memory_order_release);
            entry.key.store(key, std::memory_order_release);
            tags[slot] = tag;
        }

        void empty(unsigned slot)
        {
            pair(slot).value.store(0, std::memory_order_relaxed);
            tags[slot] = 0;
        }

        std::atomic<uint32_t> version;
        uint32_t firstPosition;
        std::atomic<uint32_t> lastPosition;
        bool hasTexts;
        std::atomic<bool> mayHaveCells;
        alignas(16) uint8_t tags[48];
    };
    static constexpr size_t cacheLine = 64;
    static_assert(sizeof(Body) == cacheLine && sizeof(Text) == sizeof(Pair));

    Body& body() { return *std::bit_cast<Body*>(roundUpToMultipleOf<cacheLine>(std::bit_cast<uintptr_t>(this + 1))); }

    static Segment* tryCreate(VM& vm, Structure* structure, bool hasTexts)
    {
        void* cell = tryAllocateCell<Segment>(vm, cacheLine + Body::size(hasTexts));
        if (!cell)
            return nullptr;
        auto* segment = new (NotNull, cell) Segment(vm, structure);
        memset(static_cast<void*>(&segment->body()), 0, Body::offsetOfEntry(capacity, hasTexts));
        segment->body().hasTexts = hasTexts;
        segment->finishCreation(vm);
        return segment;
    }

    std::atomic<Segment*> next { nullptr };

private:
    Segment(VM& vm, Structure* structure)
        : Base(vm, structure)
    {
    }
};
static_assert(sizeof(StripedTable::Segment) == MarkedBlock::atomSize);

const ClassInfo StripedTable::s_info = { "StripedTable"_s, nullptr, nullptr, nullptr, CREATE_METHOD_TABLE(StripedTable) };
const ClassInfo StripedTable::Segment::s_info = { "StripedTableSegment"_s, nullptr, nullptr, nullptr, CREATE_METHOD_TABLE(StripedTable::Segment) };

template<typename Visitor>
void StripedTable::Segment::visitChildrenImpl(JSCell* cell, Visitor& visitor)
{
    Base::visitChildren(cell, visitor);
    auto* segment = static_cast<Segment*>(cell);
    for (unsigned slot = 0, end = segment->body().mayHaveCells.load() ? capacity : 0; slot < end; ++slot) {
        Pair& pair = segment->body().pair(slot);
        visitor.appendUnbarriered(JSValue::decode(pair.key.load(std::memory_order_relaxed)));
        visitor.appendUnbarriered(JSValue::decode(pair.value.load(std::memory_order_relaxed)));
    }
    visitor.appendUnbarriered(segment->next.load());
}

DEFINE_VISIT_CHILDREN(StripedTable::Segment);

// The list keeps the segments alive, so a store to the directory needs no barrier. It is visited to give all markers work.
template<typename Visitor>
void StripedTable::visitChildrenImpl(JSCell* cell, Visitor& visitor)
{
    Base::visitChildren(cell, visitor);
    auto* table = static_cast<StripedTable*>(cell);
    visitor.appendUnbarriered(table->m_owner);
    visitor.appendUnbarriered(table->m_base);
    visitor.appendUnbarriered(table->m_first);
    for (auto& segment : table->directory())
        visitor.appendUnbarriered(segment.load());
}

DEFINE_VISIT_CHILDREN(StripedTable);

struct StripedTable::Key {
    Key(JSValue value, uint64_t hash)
        : value(value)
    {
        UInt128 product = static_cast<UInt128>(hash) * CompactTable::keyMultiplier;
        position = static_cast<uint64_t>(product) >> 32;
        tag = std::max<uint8_t>(static_cast<uint8_t>(product >> 64), 1);
    }

    ALWAYS_INLINE Key(JSValue value, Text text)
        : Key(value, fold(fold(text.low) ^ text.high))
    {
        this->text = text;
    }

    static ALWAYS_INLINE uint64_t fold(uint64_t word)
    {
        UInt128 product = static_cast<UInt128>(word) * CompactTable::keyMultiplier;
        return static_cast<uint64_t>(product) ^ static_cast<uint64_t>(product >> 64);
    }

    static ALWAYS_INLINE Key ofString(JSString* string, StringView view, bool hasTexts)
    {
        if (hasTexts && view.length() <= Text::maxLength) {
            if (view.is8Bit())
                return { string, Text::ofShort(view.span8()) };
            std::array<Latin1Character, sizeof(Text)> narrow { };
            char16_t allBits = 0;
            for (unsigned index = 0; char16_t character : view.span16()) {
                narrow[index++] = character;
                allBits |= character;
            }
            if (isLatin1(allBits))
                return { string, Text::ofShort(std::span { narrow }.first(view.length())) };
        }
        const StringImpl* impl = string ? string->tryGetValueImpl() : nullptr;
        return { string, Text::ofHash(impl ? impl->hash() : view.is8Bit() ? StringHasher::computeHashAndMaskTop8Bits(view.span8()) : StringHasher::computeHashAndMaskTop8Bits(view.span16())) };
    }

    static ALWAYS_INLINE Key ofStored(JSValue value, bool hasTexts)
    {
        if (value.isString())
            return ofString(asString(value), *asString(value)->tryGetValueImpl(), hasTexts);
        return { value, value.isHeapBigInt() ? jsMapHash(value.asHeapBigInt()) : static_cast<uint64_t>(JSValue::encode(value)) };
    }

    JSValue value;
    Text text;
    uint32_t position;
    uint8_t tag;
};

struct StripedTable::Place {
    Segment* segment { nullptr }; // Null if the table is being settled, or the one attempt has failed.
    uint32_t version { 0 };
    unsigned slot { 0 };
    EncodedJSValue key { 0 };
    EncodedJSValue value { 0 }; // Empty if the key is absent.
};

namespace StripedTableInternal {

// The stamp of an entry of the base is its number.
static constexpr uint64_t firstNewStamp = 1ull << 32;

// A table begins with at least this many segments, so one begins at each of as many equal parts of the directory.
static constexpr unsigned numberOfParts = 16;

// For the oldest x86 that is supported, the compiler fetches a line only to read it. Those take this for a no-op.
static ALWAYS_INLINE void prefetchForWriting(const void* address)
{
#if CPU(X86_64)
    asm volatile("prefetchw %a0" : : "p"(address));
#else
    __builtin_prefetch(address, 1);
#endif
}

static constinit thread_local uint32_t insertionsInRow;

static ALWAYS_INLINE uint64_t takeStamp()
{
    static const bool usesClock = Options::useClockToOrderMapEntries() && StampClock::measure() == StampClock::Quality::Fine;
    struct alignas(128) Counter {
        std::atomic<uint64_t> count;
    };
    static constinit Counter counter { };
    return firstNewStamp + (usesClock ? StampClock::take(StampClock::Quality::Fine) : counter.count.fetch_add(1));
}

// While this stays the same, an address is that of the same cell. Only a full collection frees a marked one.
using Epoch = std::tuple<VM*, bool, HeapVersion>;
static Epoch epochOf(JSCell* cell)
{
    VM& vm = cell->owningVM();
    const bool isMarked = vm.heap.isMarked(cell);
    return { &vm, isMarked, isMarked ? vm.heap.objectSpace().markingVersion() : vm.heap.objectSpace().newlyAllocatedVersion() };
}

struct alignas(64) Contention {
    static Contention& of(JSCell* owner)
    {
        static constinit std::array<Contention, 256> all { };
        return all[PtrHash<JSCell*>::hash(owner) % all.size()];
    }

    Lock lock;
    JSCell* owner { nullptr };
    Epoch epoch { };
    VM* firstVM { nullptr };
    uint64_t firstThread { 0 };
    bool hasSecondThread { false };
    uint32_t writes { 0 };
    std::atomic<double> endOfPause { 0 };
    std::atomic<JSCell*> ownerOfPause { nullptr };
    std::atomic<size_t> bytesAtPause { 0 };
};

// Stripes find a short string in a large table with fewer cache misses. That pays for them even without contention, once a thread has sought
// each key a few times. Only a write stripes: a table that is only read may have readers which were compiled for one thread.
struct SampledStrings {
    static SampledStrings& of(JSCell* owner)
    {
        static constinit thread_local std::array<SampledStrings, 4> all { };
        return all[PtrHash<JSCell*>::hash(owner) % all.size()];
    }

    static ALWAYS_INLINE void noteKey(VM& vm, JSCell* owner, JSValue key)
    {
        if (!key.isString())
            return;
        if (uint8_t& countdown = *(std::bit_cast<uint8_t*>(ThreadLocks::slotOfMachineCode()) + StripedTable::offsetOfCountdownFromSlot); !countdown) [[unlikely]]
            of(owner).takeSample(vm, owner, asString(key), countdown);
    }

    NEVER_INLINE void takeSample(VM& vm, JSCell* sampled, JSString* key, uint8_t& countdown)
    {
        // The period varies, so that a loop of reads and writes is sampled at both.
        countdown = 255 - ++jitter % 23;
        // If Threads move, a table of another VM may be this Thread's alone. Code for one thread is slow with stripes.
        if (Options::useJSThreadMigration())
            return;
        auto* collection = static_cast<JSOrderedHashTable<MapTraits>*>(sampled);
        if (key->length() > StripedTable::Text::maxLength || !collection->hasCompactStorage() || Thread::currentSingleton().stack().contains(sampled) || &sampled->owningVM() == &vm)
            return;
        // Without the lock this may be anything.
        const uint64_t size = *std::bit_cast<std::atomic<uint32_t>*>(std::bit_cast<uintptr_t>(collection->storage()) + CompactTable::offsetOfAliveCount());
        keys = (std::exchange(owner, sampled) == sampled ? keys : 0) + countdown;
        epoch = epochOf(sampled);
        hasCredit = size >= StripedTable::fewestEntriesToSample && keys > 5 * size / 2;
    }

    bool tryTakeCredit(JSCell* written) { return hasCredit && owner == written && epoch == epochOf(written) && std::exchange(owner, nullptr); }

    JSCell* owner { nullptr };
    Epoch epoch { };
    uint32_t keys { 0 };
    uint8_t jitter { 0 };
    bool hasCredit { false };
};

template<typename Functor>
static ALWAYS_INLINE auto withStringKey(StripedTable& table, JSString* key, StringView view, const Functor& functor)
{
    return functor(StripedTable::Key::ofString(key, view, table.hasTexts()), [key, view](JSValue stored) ALWAYS_INLINE_LAMBDA {
        if (key && stored == JSValue(key))
            return true;
        const StringImpl* other = stored && stored.isString() ? asString(stored)->tryGetValueImpl() : nullptr;
        return other && (view.is8Bit() ? CompactTable::equalsCharacters(*other, view.span8()) : CompactTable::equalsCharacters(*other, view.span16()));
    });
}

template<typename Functor>
static ALWAYS_INLINE auto withOtherKey(JSValue key, const Functor& functor)
{
    return functor(StripedTable::Key::ofStored(key, false), [key](JSValue stored) {
        return stored == key || (key.isHeapBigInt() && stored && stored.isHeapBigInt() && JSBigInt::equals(key.asHeapBigInt(), stored.asHeapBigInt()));
    });
}

// Calls the functor with the key and a test of stored keys, if that cannot throw. Otherwise gives no answer.
template<typename Result, typename Functor>
static ALWAYS_INLINE Result withSimpleKey(StripedTable& table, JSValue key, const Functor& functor)
{
    if (key.isCell() ? !key.isString() && !key.isHeapBigInt() : !key.isDouble())
        return functor(StripedTable::Key(key, JSValue::encode(key)), [key](JSValue stored) ALWAYS_INLINE_LAMBDA { return stored == key; });
    if (!key.isString())
        return { };
    StringView view;
    if (const StringImpl* impl = asString(key)->tryGetValueImpl())
        view = *impl;
    else if (asString(key)->isSubstring()) {
        auto* rope = static_cast<JSRopeString*>(asString(key));
        view = StringView(*rope->substringBase()->tryGetValueImpl()).substring(rope->substringOffset(), rope->length());
    } else
        return { };
    return withStringKey(table, asString(key), view, functor);
}

template<typename Result, typename Functor>
static ALWAYS_INLINE Result withAnyKey(JSGlobalObject* globalObject, StripedTable& table, JSValue key, const Functor& functor)
{
    auto scope = DECLARE_THROW_SCOPE(globalObject->vm());
    if (!key.isString())
        RELEASE_AND_RETURN(scope, withOtherKey(normalizeMapKey(key), functor));
    auto view = asString(key)->view(globalObject);
    RETURN_IF_EXCEPTION(scope, { });
    RELEASE_AND_RETURN(scope, withStringKey(table, asString(key), view, functor));
}

} // namespace StripedTableInternal

NEVER_INLINE auto StripedTable::segmentBehind(Segment* segment, uint32_t position) -> Segment*
{
    Segment* next = segment->next.load(std::memory_order_acquire);
    if (next->body().firstPosition <= position >> m_shift << m_shift)
        directory()[position >> m_shift].store(next, std::memory_order_release);
    return next;
}

template<StripedTable::Attempts attempts, typename Matches>
ALWAYS_INLINE auto StripedTable::find(const Key& key, const Matches& matches) -> Place
{
    const bool hasTexts = key.text.isWholeString() || m_hasTexts;
    // The directory can be behind the splits. It gives a segment that does not begin behind the position.
    Segment* segment = directory().data()[key.position >> m_shift].load(std::memory_order_acquire);
    for (;;) {
        Segment::Body& body = segment->body();
        // Not only an acquire: as under a lock, it must not pass this thread's last write to a table.
        uint32_t version = body.version.load();
        if (key.text.high && hasTexts)
            __builtin_prefetch(body.at(Segment::Body::offsetOfEntry(Segment::Body::homeSlotOf(key.tag), true)));
        uint64_t slots = body.slotsWithTag(key.tag);
        for (; slots; slots &= slots - 1) {
            unsigned slot = std::countr_zero(slots);
            auto& pair = *std::bit_cast<Segment::Pair*>(body.at(Segment::Body::offsetOfEntry(slot, hasTexts)));
            EncodedJSValue stored = pair.key.load(std::memory_order_acquire);
            if (key.text.high && hasTexts && (!stored || pair.text() != key.text)) [[unlikely]]
                continue;
            if (!key.text.isWholeString() && !matches(JSValue::decode(stored))) [[unlikely]]
                continue;
            WTF::loadLoadFence();
            // A slot is filled or emptied at most once in a version, so this need not wait for the lock.
            EncodedJSValue value = pair.value.load(std::memory_order_acquire);
            if (value && body.version.load(std::memory_order_relaxed) == version) [[likely]]
                return { segment, version, slot, stored, value };
            break;
        }
        WTF::loadLoadFence();
        const bool isBehind = key.position > body.lastPosition.load(std::memory_order_acquire);
        if (!isBehind && !slots && !(version & Segment::isLocked) && body.version.load(std::memory_order_relaxed) == version) [[likely]]
            return { segment, version };
        if (attempts == Attempts::One)
            return { };
        if (isBehind)
            segment = segmentBehind(segment, key.position);
        else if (!body.waitUntilUnlocked())
            return { };
    }
}

// Gives no answer for a rope that it would have to store.
template<typename Matches>
ALWAYS_INLINE JSValue StripedTable::add(VM& vm, const Key& key, const Matches& matches, JSValue value, IfPresent ifPresent)
{
    // An overwrite must not take the header away from readers.
    if (++StripedTableInternal::insertionsInRow > 8)
        StripedTableInternal::prefetchForWriting(&directory().data()[key.position >> m_shift].load(std::memory_order_relaxed)->body());
    for (;;) {
        Place place = find(key, matches);
        if (!place.segment) [[unlikely]]
            return { };
        Segment::Body& body = place.segment->body();
        if (place.value) {
            StripedTableInternal::insertionsInRow = 0;
            if (ifPresent == IfPresent::Keep || place.value == JSValue::encode(value))
                return JSValue::decode(place.value);
            body.willStore(value);
            if (!body.pair(place.slot).tryReplaceValue(place.key, place.value, JSValue::encode(value))) [[unlikely]]
                continue;
        } else {
            if (key.value.isString() && asString(key.value)->isRope()) [[unlikely]]
                return { };
            uint64_t free = body.freeSlots();
            if (!free) [[unlikely]] {
                if (trySplit(vm, place.segment, place.version))
                    continue;
                // Or the directory would stay as it is, and every later key would have a list of segments to walk.
                lockOwnerAndSettle();
                return { };
            }
            unsigned slot = body.slotFor(key.tag, free);
            StripedTableInternal::prefetchForWriting(&body.pair(slot));
            StripedTableInternal::prefetchForWriting(&body.stamp(slot));
            if (!body.tryLock(place.version)) [[unlikely]]
                continue;
            changeSize(1);
            body.fill(slot, key.tag, JSValue::encode(key.value), key.text, JSValue::encode(value), StripedTableInternal::takeStamp());
            body.unlock();
            vm.writeBarrier(place.segment, key.value);
        }
        vm.writeBarrier(place.segment, value);
        return value;
    }
}

template<typename Matches>
ALWAYS_INLINE std::optional<bool> StripedTable::remove(const Key& key, const Matches& matches)
{
    for (;;) {
        Place place = find(key, matches);
        if (!place.segment) [[unlikely]]
            return std::nullopt;
        if (!place.value)
            return false;
        Segment::Body& body = place.segment->body();
        if (body.tryLock(place.version)) [[likely]] {
            body.pair(place.slot).takeKey();
            body.empty(place.slot);
            changeSize(-1);
            body.unlock();
            return true;
        }
        if (!body.waitUntilUnlocked())
            return std::nullopt;
    }
}

// Settling runs inside of any locker, so it can neither collect nor throw. No segment is added unless there is room for a table with all of their slots.
class StripedTable::Reserve {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Reserve);
public:
    Reserve(VM& vm, bool hasValues, bool isCompact)
        : m_valueWidth(hasValues ? Width::Wide : Width::None)
        , m_isCompact(isCompact)
        , m_memory(vm.heap)
    {
    }

    // The upper half says for how many more changes the lower half is kept equal to the size.
    static constexpr int64_t oneChange = 1ll << 32;
    std::atomic<int64_t>& keptSize() { return m_lineOfKeptSize[m_lineOfKeptSize.size() / 2]; }

    void willWrite(VM& vm)
    {
        if (m_reviewsWithOneWriter.load(std::memory_order_relaxed) && m_writer.load(std::memory_order_relaxed) != &vm) [[unlikely]] {
            m_writer.store(&vm, std::memory_order_relaxed);
            m_reviewsWithOneWriter.store(0, std::memory_order_relaxed);
        }
    }

    // Whether the lookups since the writer last changed have cost more than it would to settle the table and stripe it again.
    static constexpr unsigned lookupsPerReview = 16381;
    bool reviewLookups() { return ++m_reviewsWithOneWriter > 16 + numberOfSegments() / 8; }

    uint32_t numberOfSegments() const { return m_numberOfSegments.load(); }
    void didNotAddSegment() { --m_numberOfSegments; }

    bool tryAddSegments(VM& vm, uint32_t added)
    {
        const uint64_t slots = static_cast<uint64_t>(m_numberOfSegments += added) * Segment::capacity;
        if (slots <= m_capacity.load())
            return true;
        Locker locker { m_lock };
        if (slots <= m_capacity.load())
            return true;
        const uint64_t capacity = std::max<uint64_t>(roundUpToMultipleOf<2>(slots + slots / 2), smallest);
        if (m_isUsed || capacity > (m_isCompact ? CompactTable::maxCapacity : mostOrdinaryEntries) || !m_memory.tryGrow(vm.heap, sizeFor(capacity)))
            return false;
        m_capacity.store(capacity);
        return true;
    }

    // With wide columns, and too large to need an allocator or a sweep. Only its header is initialized.
    CompactTable* createTable(VM& vm, uint32_t count)
    {
        const uint32_t capacity = takeCapacityFor(count);
        auto* table = new (NotNull, m_memory.allocate([&] { return allocateCell<CompactTable>(vm, sizeFor(capacity)); })) CompactTable(vm, CompactTable::structureOf(vm));
        table->m_capacity = capacity;
        table->m_indexBits = CompactTable::markedIndexBits(CompactTable::indexBitsFor(capacity));
        table->m_keysShiftAndFlags = CompactTable::keysShiftFor(table->indexBits(), capacity) | CompactTable::keysAreWide | CompactTable::wasWalked;
        table->m_valueWidth = m_valueWidth;
        table->finishCreation(vm);
        return table;
    }

    // It has its counts, and is otherwise empty.
    JSCellButterfly& createOrdinaryStorage(VM& vm, uint32_t count)
    {
        const uint32_t buckets = bucketsFor(takeCapacityFor(count));
        auto& storage = *static_cast<JSCellButterfly*>(m_memory.allocate([&] { return JSCellButterfly::create(vm, CopyOnWriteArrayWithContiguous, lengthFor(buckets)); }));
        Ordinary::set(storage, Ordinary::aliveEntryCountIndex(), count);
        Ordinary::set(storage, Ordinary::deletedEntryCountIndex(), 0u);
        Ordinary::set(storage, Ordinary::capacityIndex(), buckets);
        return storage;
    }

private:
    using Width = CompactTable::Width;
    static constexpr uint32_t smallest = MarkedBlock::blockSize / 2 / sizeof(EncodedJSValue);
    static_assert(smallest * sizeof(EncodedJSValue) > MarkedSpace::largeCutoff);
    static constexpr uint32_t mostOrdinaryEntries = Ordinary::dataCapacity(IndexingHeader::maximumLength / 4);

    uint32_t takeCapacityFor(uint32_t count)
    {
        Locker locker { m_lock };
        m_isUsed = true;
        RELEASE_ASSERT(count <= m_capacity.load());
        return std::clamp<uint32_t>(roundUpToMultipleOf<2>(count + count / 8), smallest, m_capacity.load());
    }

    static uint32_t bucketsFor(uint32_t capacity)
    {
        const uint32_t buckets = std::bit_ceil(capacity);
        return Ordinary::dataCapacity(buckets) < capacity ? 2 * buckets : buckets;
    }
    uint32_t lengthFor(uint32_t buckets) const { return m_valueWidth == Width::None ? JSSet::Helper::tableSize(buckets) : JSMap::Helper::tableSize(buckets); }
    size_t sizeFor(uint32_t capacity) const { return m_isCompact ? CompactTable::allocationSize(capacity, Width::Wide, m_valueWidth) : JSCellButterfly::allocationSize(lengthFor(bucketsFor(capacity))).value(); }

    std::atomic<uint32_t> m_numberOfSegments { 0 };
    std::atomic<uint32_t> m_capacity { 0 };
    const Width m_valueWidth;
    const bool m_isCompact;
    Lock m_lock;
    bool m_isUsed { false };
    LargeCellReserve m_memory;
    std::array<std::atomic<int64_t>, 16> m_lineOfKeptSize { };
    std::atomic<uint32_t> m_reviewsWithOneWriter { 0 };
    std::atomic<VM*> m_writer { nullptr };
};

// Under the lock of a segment, while the slot is empty: only a lookup that misses waits for that lock.
ALWAYS_INLINE void StripedTable::changeSize(int32_t change)
{
    if (m_reserve->keptSize().load(std::memory_order_relaxed) >= Reserve::oneChange) [[unlikely]]
        m_reserve->keptSize() += change - Reserve::oneChange;
}

// False if there is no memory, or the keys do not spread.
NEVER_INLINE bool StripedTable::trySplit(VM& vm, Segment* segment, uint32_t version)
{
    Segment::Body& lower = segment->body();
    uint32_t lastPosition = lower.lastPosition.load();
    Segment* added = lower.firstPosition == lastPosition ? nullptr : Segment::tryCreate(vm, WTF::opaque(segment->structure()), m_hasTexts);
    if (!added || !m_reserve->tryAddSegments(vm, 1))
        return false;
    for (unsigned offset = 0; offset < Segment::Body::size(m_hasTexts); offset += Segment::cacheLine)
        StripedTableInternal::prefetchForWriting(lower.at(offset));
    if (!lower.tryLock(version)) {
        m_reserve->didNotAddSegment();
        return true;
    }

    Segment::Body& upper = added->body();
    const uint32_t middle = std::midpoint(lower.firstPosition, lastPosition) + 1;
    upper.firstPosition = middle;
    upper.lastPosition.store(lastPosition, std::memory_order_relaxed);
    uint64_t moved = 0;
    auto textAt = [&](unsigned slot) { return m_hasTexts ? lower.pair(slot).text() : Text { }; };
    for (unsigned slot = 0; slot < Segment::capacity; ++slot) {
        JSValue stored = JSValue::decode(lower.pair(slot).key.load(std::memory_order_relaxed));
        Key key = textAt(slot).high ? Key(stored, textAt(slot)) : Key::ofStored(stored, false);
        moved |= static_cast<uint64_t>(key.position >= middle) << slot;
    }
    [[clang::uninitialized]] std::array<EncodedJSValue, Segment::capacity> keys;
    lower.takeKeys(moved, keys);
    for (uint64_t free = Segment::allSlots; moved; moved &= moved - 1) {
        unsigned slot = std::countr_zero(moved);
        unsigned newSlot = upper.slotFor(lower.tags[slot], free);
        free ^= 1ull << newSlot;
        upper.fill(newSlot, lower.tags[slot], keys[slot], textAt(slot), lower.pair(slot).value.load(), lower.stamp(slot));
        lower.empty(slot);
    }
    added->next.store(segment->next.load(), std::memory_order_relaxed);
    segment->next.store(added, std::memory_order_release);
    lower.lastPosition.store(middle - 1, std::memory_order_release);
    lower.unlock();
    vm.writeBarrier(added);
    vm.writeBarrier(segment);

    if (middle >> m_shift << m_shift != middle)
        return tryGrowDirectory(vm);
    for (size_t index = middle >> m_shift; index <= lastPosition >> m_shift; ++index)
        directory()[index].store(added, std::memory_order_release);
    return true;
}

StripedTable* StripedTable::tryCreate(VM& vm, Structure* structure, JSCell* owner, uint32_t usedOfBase, unsigned bits, bool hasTexts)
{
    void* cell = tryAllocateCell<StripedTable>(vm, sizeof(StripedTable) + (sizeof(Segment*) << bits));
    if (!cell)
        return nullptr;
    auto* table = new (NotNull, cell) StripedTable(vm, structure);
    table->m_owner = owner;
    table->m_usedOfBase = usedOfBase;
    table->m_shift = 32 - bits;
    table->m_hasTexts = hasTexts;
    memset(static_cast<void*>(table->directory().data()), 0, table->directory().size_bytes());
    table->finishCreation(vm);
    return table;
}

bool StripedTable::tryGrowDirectory(VM& vm)
{
    if (m_isGrowing.load() || m_isGrowing.exchange(true))
        return true;
    StripedTable* larger = tryCreate(vm, WTF::opaque(structure()), m_owner, m_usedOfBase, 33 - m_shift, m_hasTexts);
    if (!larger)
        return false;
    larger->m_base = m_base;
    larger->m_first = m_first;
    larger->m_reserve = m_reserve;
    size_t numberOfSegments = 0;
    Segment* previous = nullptr;
    for (size_t index = 0; index < larger->directory().size(); ++index) {
        Segment* segment = directory()[index / 2].load(std::memory_order_acquire);
        larger->directory()[index].store(segment, std::memory_order_release);
        numberOfSegments += std::exchange(previous, segment) != segment;
    }
    vm.writeBarrier(larger);
    if (numberOfSegments < directory().size() / 32)
        return false;
    {
        Locker locker { m_base->cellLock() };
        if (!isSettled())
            (compactBase() ? compactBase()->placeOfStripes() : placeInOrdinaryBase(m_base)).store(larger);
    }
    vm.writeBarrier(m_base);
    return true;
}

bool StripedTable::tryStripe(VM& vm, JSCell* owner)
{
    CellLocker locker { owner };
    auto* collection = static_cast<JSOrderedHashTable<MapTraits>*>(owner);
    if (!collection->storage())
        return false;
    CompactTable* compact = collection->hasCompactStorage() ? CompactTable::tableOf(collection) : nullptr;
    // Code from before the first Thread takes a table's storage to be live.
    if (compact ? compact->isInImage() : vm.hasCompiledCode() || vm.group()->noThreadsWatchpointIsValid())
        return false;

    JSCellButterfly* ordinary = compact ? nullptr : &collection->storageRef();
    const bool hasValues = owner->type() == JSMapType;
    const uint32_t size = compact ? compact->size() : Ordinary::aliveEntryCount(*ordinary);
    const uint32_t used = compact ? compact->used() : Ordinary::usedCapacity(*ordinary);
    const JSValue* entries = compact ? nullptr : Ordinary::slot(*ordinary, Ordinary::dataTableStartIndex(Ordinary::capacity(*ordinary)));
    const size_t entrySize = hasValues ? MapTraits::EntrySize : SetTraits::EntrySize;
    auto keyAt = [&](uint32_t entry) {
        if (compact)
            return compact->uncheckedKeyAt(entry);
        return Ordinary::isDeleted(vm, entries[entry * entrySize]) ? JSValue() : entries[entry * entrySize];
    };
    auto valueAt = [&](uint32_t entry) {
        return compact ? compact->valueAt(entry) : entries[entry * entrySize + 1];
    };

    auto structureFor = [&](const ClassInfo* info) { return Structure::create(vm, nullptr, jsNull(), TypeInfo(CellType, StructureFlags), info); };
    const unsigned bits = std::bit_width(std::max(size / (Segment::capacity * 7 / 8), StripedTableInternal::numberOfParts - 1));
    Structure* structureOfSegments = structureFor(Segment::info());
    bool hasTexts = false;
    for (uint32_t entry = used, seen = 0; entry-- && seen < 8;) {
        JSValue key = keyAt(entry);
        hasTexts |= key && key.isString();
        seen += !!key;
    }
    StripedTable* table = tryCreate(vm, structureFor(info()), owner, size, bits, hasTexts);
    if (!table)
        return false;
    auto reserve = makeUnique<Reserve>(vm, hasValues, !!compact);
    if (!reserve->tryAddSegments(vm, 1u << bits))
        return false;
    table->m_reserve = reserve.get();
    Segment* next = nullptr;
    for (uint32_t index = 1u << bits; index--;) {
        Segment* segment = Segment::tryCreate(vm, structureOfSegments, hasTexts);
        if (!segment)
            return false;
        segment->body().firstPosition = index << table->m_shift;
        segment->body().lastPosition.store(((index + 1) << table->m_shift) - 1);
        segment->next.store(std::exchange(next, segment));
        table->directory()[index].store(segment);
    }

    // No collection begins under the lock, so the marker finds these cells only when they are complete.
    table->m_isGrowing.store(true);
    for (uint32_t entry = 0, stamp = 0; entry < used; ++entry) {
        if (JSValue later = entry + 8 < used ? keyAt(entry + 8) : JSValue())
            StripedTableInternal::prefetchForWriting(&table->directory()[Key::ofStored(later, hasTexts).position >> table->m_shift].load()->body());
        JSValue stored = keyAt(entry);
        if (!stored)
            continue;
        Key key = Key::ofStored(stored, hasTexts);
        for (;;) {
            Place place = table->find(key, [](JSValue) { return false; });
            if (uint64_t free = place.segment->body().freeSlots()) {
                place.segment->body().fill(place.segment->body().slotFor(key.tag, free), key.tag, JSValue::encode(stored), key.text, JSValue::encode(hasValues ? valueAt(entry) : jsUndefined()), stamp++);
                break;
            }
            const uint32_t range = place.segment->body().lastPosition.load() - place.segment->body().firstPosition;
            if (range < 1u << (table->m_shift - 4) || !table->trySplit(vm, place.segment, place.version))
                return false;
        }
    }
    table->m_isGrowing.store(false);
    vm.heap.addFinalizer(table, [reserve = WTF::move(reserve)](JSCell*) { });
    if (compact) {
        compact->becomeStriped(vm, collection, table);
        return of(owner);
    }

    // It passes for an obsolete storage. It has room to list every entry as deleted, and for a reader that takes the first of them for the capacity.
    JSCellButterfly* base = Ordinary::tryCreate(vm, Ordinary::hashTableStartIndex() + size + 2);
    if (!base)
        return false;
    Ordinary::set(*base, Ordinary::capacityIndex(), 0u);
    Ordinary::setNextTable(vm, *base, base);
    placeInOrdinaryBase(base).store(table);
    table->m_base = base;
    for (uint32_t entry = 0, index = Ordinary::deletedEntriesStartIndex(); entry < used; ++entry) {
        if (!keyAt(entry))
            Ordinary::set(*ordinary, index++, entry);
    }
    Ordinary::setNextTable(vm, *ordinary, base);
    WTF::storeStoreFence();
    collection->m_storage.set(vm, owner, base);
    return true;
}

// Zero for a small table. Takes no lock.
static size_t bytesOfStorage(JSCell* owner)
{
    JSCell* storage = static_cast<JSOrderedHashTable<MapTraits>*>(owner)->storage();
    return storage && storage->isPreciseAllocation() ? storage->preciseAllocation().cellSize() : 0;
}

NEVER_INLINE void StripedTable::noteContention(VM& vm, JSCell* owner, unsigned writes, bool isHeld)
{
    auto& contention = StripedTableInternal::Contention::of(owner);
    if (!Options::contendedWritesToStripeMap() || Thread::currentSingleton().stack().contains(owner))
        return;
    // The JITs look a key up without the lock, so all that stripes do for one writer is slow it down.
    const bool takesTwoWriters = !vm.hasCompiledCode() && Options::contendedWritesToStripeMap() > 1;
    if (takesTwoWriters && !writes)
        return;
    MonotonicTime start = MonotonicTime::now();
    if (start < MonotonicTime::fromRawSeconds(contention.endOfPause.load())) {
        // The pause is to keep the same entries from being moved again and again. Those of a large table may all be gone.
        if (!writes || contention.ownerOfPause != owner || (bytesOfStorage(owner) + 16 * KB) * 16 > contention.bytesAtPause)
            return;
        contention.endOfPause = 0;
    }
    if (!contention.lock.tryLock())
        return;
    // Nobody waits for this lock, so others can be taken under it.
    Locker locker { AdoptLock, contention.lock };
    if (contention.owner != owner) {
        contention.writes /= 2;
        if (contention.writes)
            return;
        contention.owner = owner;
        contention.epoch = { };
    }
    if (auto epoch = StripedTableInternal::epochOf(owner); std::exchange(contention.epoch, epoch) != epoch) {
        contention.writes = 0;
        contention.firstVM = &vm;
        contention.firstThread = JSThread::currentID(vm);
        contention.hasSecondThread = false;
    }
    // A thread that reads the table of another sets the shared bit even if it is alone. So does one that has moved away from the VM of its own table.
    contention.hasSecondThread |= (isHeld && !takesTwoWriters) || (contention.firstVM != &vm && contention.firstThread != JSThread::currentID(vm));
    if (!writes || (contention.writes += writes) < Options::contendedWritesToStripeMap() || !contention.hasSecondThread || of(owner))
        return;
    contention.owner = nullptr;
    contention.writes = 0;
    if (!tryStripe(vm, owner))
        pauseAfterWork(owner, start);
}

void StripedTable::pauseAfterWork(JSCell* owner, MonotonicTime start, unsigned numberOfThreads)
{
    MonotonicTime now = MonotonicTime::now();
    auto& contention = StripedTableInternal::Contention::of(owner);
    contention.ownerOfPause = owner;
    contention.bytesAtPause = bytesOfStorage(owner);
    contention.endOfPause.store((now + (now - start) * numberOfThreads * Options::pauseFactorAfterSettlingMap()).secondsSinceEpoch().value());
}

namespace StripedTableInternal {

// Zeroes memory that is about to be written all over. The rest of the heap does not want huge pages.
class HugePagesScope {
    WTF_MAKE_NONCOPYABLE(HugePagesScope);
public:
    explicit HugePagesScope(std::span<uint8_t> bytes)
    {
#if OS(LINUX)
        if (bytes.size() >= 4 * MB) {
            const size_t head = -std::bit_cast<uintptr_t>(bytes.data()) & (pageSize() - 1);
            m_pages = bytes.subspan(head, (bytes.size() - head) & ~(pageSize() - 1));
            madvise(m_pages.data(), m_pages.size(), MADV_HUGEPAGE);
            if (!madvise(m_pages.data(), m_pages.size(), MADV_DONTNEED)) {
                zeroSpan(bytes.first(head));
                bytes = bytes.subspan(head + m_pages.size());
            }
        }
#endif
        zeroSpan(bytes);
    }

#if OS(LINUX)
    ~HugePagesScope()
    {
        if (!m_pages.empty())
            madvise(m_pages.data(), m_pages.size(), MADV_NOHUGEPAGE);
    }

private:
    std::span<uint8_t> m_pages;
#endif
};

} // namespace StripedTableInternal

// Makes an ordinary table of the entries, in the order of their stamps. Its helpers have no VM. No cell dies under them, since its own thread holds a lock.
class StripedTable::Settler {
public:
    explicit Settler(StripedTable& stripes)
        : m_stripes(stripes)
        , m_numberOfSegments(stripes.m_reserve->numberOfSegments())
    {
        if (m_numberOfSegments >= fewestSegmentsForHelpers)
            m_numberOfThreads = std::min<unsigned>(WTF::numberOfProcessorCores(), numberOfParts);
    }

    unsigned numberOfThreads() const { return m_numberOfThreads; }

    void run(VM& vm)
    {
        retireAndCount();
        if (!m_stripes.compactBase())
            return makeOrdinaryStorage(vm);
        m_table = m_stripes.m_reserve->createTable(vm, m_count);
        m_index = m_table->at<uint8_t>(CompactTable::offsetOfIndex());
        m_keys = m_table->at<EncodedJSValue>(m_table->offsetOfKeys());
        m_values = m_table->hasValues() ? m_keys + m_table->m_capacity : nullptr;
        {
            HugePagesScope hugePages({ m_index, m_table->at<uint8_t>(sizeOfTable()) });
            sort();
            fillIndex();
        }
        narrowColumns(vm);
        m_table->m_used = m_table->m_alive = m_count;
        vm.writeBarrier(m_table);
        m_stripes.compactBase()->replaceStripes(vm, asObject(m_stripes.m_owner), m_table, m_numberDeleted);
    }

private:
    using HugePagesScope = StripedTableInternal::HugePagesScope;
    using Width = CompactTable::Width;
    static constexpr unsigned numberOfParts = StripedTableInternal::numberOfParts;
    static constexpr uint32_t fewestSegmentsForHelpers = 2048;

    struct Stamped {
        uint64_t stamp;
        EncodedJSValue key;
        EncodedJSValue value;
    };

    // Ranges of stamps, each of which is expected to have few enough entries to be sorted in the cache.
    struct Bins {
        ALWAYS_INLINE size_t of(uint64_t stamp) const
        {
            const uint64_t ofNew = half + std::min<uint64_t>((std::max(stamp, earliest) - earliest) >> shift, half - 1);
            return __builtin_unpredictable(stamp < StripedTableInternal::firstNewStamp) ? stamp >> shiftOfBase : ofNew;
        }
        size_t size() const { return 2 * half; }

        uint64_t earliest { UINT64_MAX };
        uint32_t half { 0 };
        unsigned shiftOfBase { 0 };
        unsigned shift { 0 };
    };

    size_t sizeOfTable() const { return CompactTable::allocationSize(m_table->m_capacity, m_table->keyWidth(), m_table->m_valueWidth); }

    void inParallel(unsigned numberOfTasks, NOESCAPE const auto& task)
    {
        std::atomic<unsigned> next { 0 };
        auto work = [&] {
            for (unsigned index; (index = next++) < numberOfTasks;)
                task(index);
        };
        if (m_numberOfThreads == 1)
            return work();
        helpers().ensureThreads(m_numberOfThreads - 1);
        ParallelHelperClient(&helpers()).runFunctionInParallel(work);
    }

    // The collector's helpers stay with it for as long as it marks, which cannot end before this does.
    static ParallelHelperPool& helpers()
    {
        static NeverDestroyed<Ref<ParallelHelperPool>> pool = ParallelHelperPool::create("MapHelper"_s);
        return pool.get();
    }

    Segment* firstSegmentOf(unsigned part) { return part < numberOfParts ? m_stripes.directory()[m_stripes.directory().size() / numberOfParts * part].load() : nullptr; }

    enum class Reads : bool { Stamps, Entries };
    ALWAYS_INLINE void retireAndVisit(unsigned part, Reads reads, NOESCAPE const auto& visit)
    {
        for (Segment *segment = firstSegmentOf(part), *end = firstSegmentOf(part + 1); segment != end;) {
            Segment::Body& body = segment->body();
            if (!(body.version.load(std::memory_order_acquire) & Segment::isRetired))
                body.retire();
            if ((segment = segment->next.load())) {
                __builtin_prefetch(segment);
                __builtin_prefetch(&segment->body());
                for (size_t offset = Segment::Body::offsetOfEntry(reads == Reads::Entries ? 0 : Segment::capacity, body.hasTexts) & -Segment::cacheLine; offset < Segment::Body::size(body.hasTexts); offset += Segment::cacheLine)
                    __builtin_prefetch(segment->body().at(offset));
            }
            visit(body, body.takenSlots());
        }
    }

    void retireAndCount()
    {
        // Any segment is a random sample.
        uint64_t latest = 0;
        for (unsigned part = 0; part < numberOfParts; ++part) {
            Segment::Body& body = firstSegmentOf(part)->body();
            body.retire();
            for (uint64_t slots = body.takenSlots(); slots; slots &= slots - 1) {
                if (uint64_t stamp = body.stamp(std::countr_zero(slots)); stamp >= StripedTableInternal::firstNewStamp) {
                    m_bins.earliest = std::min(m_bins.earliest, stamp);
                    latest = std::max(latest, stamp);
                }
            }
        }
        m_bins.half = std::clamp(m_numberOfSegments / 128, 1u, 1024u);
        m_bins.shiftOfBase = std::bit_width(std::max(m_stripes.m_usedOfBase / m_bins.half, 2047u));
        m_bins.shift = latest ? std::bit_width((latest - m_bins.earliest) / m_bins.half) : 0;
        m_cursors = MallocSpan<uint32_t>::tryZeroedMalloc(numberOfParts * m_bins.size() * sizeof(uint32_t));
        if (!m_cursors)
            m_numberOfThreads = 1;

        std::atomic<uint32_t> total { 0 };
        inParallel(numberOfParts, [&](unsigned part) {
            const Bins bins = m_bins;
            uint32_t* counts = m_cursors ? cursorsOf(part) : nullptr;
            uint32_t count = 0;
            retireAndVisit(part, Reads::Stamps, [&](Segment::Body& body, uint64_t slots) {
                count += std::popcount(slots);
                for (; slots && counts; slots &= slots - 1)
                    ++counts[bins.of(body.stamp(std::countr_zero(slots)))];
            });
            total += count;
        });
        m_count = total;
    }

    uint32_t* cursorsOf(unsigned part) { return &m_cursors[part * m_bins.size()]; }

    // Takes the stamps in order. Iterators need to know which entries of the base are not among them.
    void noteStamp(uint64_t stamp)
    {
        for (; m_nextOfBase <= stamp && m_nextOfBase < m_stripes.m_usedOfBase; ++m_nextOfBase) {
            if (m_nextOfBase == stamp)
                continue;
            if (CompactTable* base = m_stripes.compactBase())
                base->entriesDeletedFromStripes()[m_numberDeleted++] = m_nextOfBase;
            else
                Ordinary::set(Ordinary::ordinary(*m_stripes.m_base), Ordinary::deletedEntriesStartIndex() + m_numberDeleted++, m_nextOfBase);
        }
    }

    // The column of the keys first holds the address of each entry's segment, plus its slot.
    void sortWithoutMemory()
    {
        static_assert(Segment::capacity <= Segment::cacheLine);
        auto slotOf = [](uint64_t place) { return place % Segment::cacheLine; };
        auto bodyOf = [&](uint64_t place) { return std::bit_cast<Segment::Body*>(place - slotOf(place)); };
        auto stampOf = [&](uint64_t place) { return bodyOf(place)->stamp(slotOf(place)); };
        EncodedJSValue* end = m_keys;
        for (unsigned part = 0; part < numberOfParts; ++part) {
            retireAndVisit(part, Reads::Stamps, [&](Segment::Body& body, uint64_t slots) {
                for (; slots; slots &= slots - 1)
                    *end++ = std::bit_cast<uintptr_t>(&body) + std::countr_zero(slots);
            });
        }
        std::ranges::sort(m_keys, end, { }, stampOf);
        for (uint32_t entry = 0; entry < m_count; ++entry) {
            const uint64_t place = m_keys[entry];
            noteStamp(stampOf(place));
            Segment::Pair& pair = bodyOf(place)->pair(slotOf(place));
            m_keys[entry] = pair.takeKey();
            if (m_values)
                m_values[entry] = pair.value.load();
        }
    }

    bool trySortByBins()
    {
        if (!m_cursors || m_count < 128)
            return false;
        size_t largestBin = 0;
        for (uint32_t bin = 0, end = 0; bin < m_bins.size(); ++bin) {
            for (unsigned part = 0; part < numberOfParts; ++part)
                end += std::exchange(cursorsOf(part)[bin], end);
            largestBin = std::max<size_t>(largestBin, end - cursorsOf(0)[bin]);
        }
        const unsigned numberOfSorters = std::min<unsigned>(m_numberOfThreads, m_count / largestBin);
        // Fresh pages cost about as much as the sorting.
        const bool stampsFitInIndex = m_index + m_count * sizeof(uint64_t) <= std::bit_cast<uint8_t*>(m_keys);
        auto allStamps = stampsFitInIndex ? MallocSpan<uint64_t>() : MallocSpan<uint64_t>::tryMalloc(m_count * sizeof(uint64_t));
        m_stamps = stampsFitInIndex ? std::bit_cast<uint64_t*>(m_index) : allStamps.mutableSpan().data();
        auto sorted = MallocSpan<Stamped>::tryMalloc(numberOfSorters * largestBin * sizeof(Stamped));
        auto buckets = MallocSpan<uint32_t>::tryMalloc(numberOfSorters * largestBin * bucketsPerEntry * sizeof(uint32_t));
        if (!m_stamps || !sorted || !buckets)
            return false;
        touchPages(m_index, (m_values ? m_values : m_keys) + m_count);

        inParallel(numberOfParts, [&](unsigned part) {
            retireAndVisit(part, Reads::Entries, [bins = m_bins, cursors = cursorsOf(part), stamps = m_stamps, keys = m_keys, values = m_values](Segment::Body& body, uint64_t slots) {
                [[clang::uninitialized]] std::array<EncodedJSValue, Segment::capacity> taken;
                body.takeKeys(slots, taken);
                for (; slots; slots &= slots - 1) {
                    const unsigned slot = std::countr_zero(slots);
                    const uint32_t entry = cursors[bins.of(body.stamp(slot))]++;
                    auto put = [entry](auto* column, auto word) ALWAYS_INLINE_LAMBDA {
                        column[entry] = word;
                        __builtin_prefetch(column + entry + 4, 1, 2);
                    };
                    put(stamps, body.stamp(slot));
                    put(keys, taken[slot]);
                    if (values)
                        put(values, body.pair(slot).value.load(std::memory_order_relaxed));
                }
            });
        });

        const uint32_t* ends = cursorsOf(numberOfParts - 1);
        std::atomic<unsigned> nextBin { 0 };
        inParallel(numberOfSorters, [&](unsigned sorter) {
            for (unsigned bin; (bin = nextBin++) < m_bins.size();)
                sortBin(bin ? ends[bin - 1] : 0, ends[bin], &sorted[sorter * largestBin], &buckets[sorter * largestBin * bucketsPerEntry]);
        });
        for (uint32_t entry = 0; entry < ends[m_bins.half - 1]; ++entry)
            noteStamp(m_stamps[entry]);
        if (stampsFitInIndex)
            inParallel(numberOfParts, [&](uint64_t part) { std::fill(m_stamps + m_count * part / numberOfParts, m_stamps + m_count * (part + 1) / numberOfParts, 0); });
        return true;
    }

    // Threads that fault on one huge page each clear a page of their own.
    void touchPages(void* begin, void* end)
    {
        constexpr uintptr_t hugePage = 2 * MB;
        const uintptr_t first = roundUpToMultipleOf<hugePage>(std::bit_cast<uintptr_t>(begin));
        if (const uintptr_t last = roundUpToMultipleOf<hugePage>(std::bit_cast<uintptr_t>(end)); first != last)
            inParallel((last - first) / hugePage, [&](unsigned page) { *std::bit_cast<volatile uint8_t*>(first + page * hugePage) = 0; });
    }

    static constexpr size_t bucketsPerEntry = 4;
    void sortBin(uint32_t begin, uint32_t end, Stamped* sorted, uint32_t* buckets)
    {
        const size_t count = end - begin;
        if (count < 2)
            return;
        uint64_t* stamps = m_stamps + begin;
        EncodedJSValue* keys = m_keys + begin;
        EncodedJSValue* values = m_values ? m_values + begin : keys;
        uint64_t earliest = UINT64_MAX;
        uint64_t latest = 0;
        for (size_t index = 0; index < count; ++index) {
            earliest = std::min(earliest, stamps[index]);
            latest = std::max(latest, stamps[index]);
        }
        const unsigned shift = std::bit_width((latest - earliest) / (count * bucketsPerEntry));
        const std::span ends { buckets, static_cast<size_t>((latest - earliest) >> shift) + 1 };
        zeroSpan(ends);
        uint32_t fullest = 0;
        for (size_t index = 0; index < count; ++index)
            fullest = std::max(fullest, ++buckets[(stamps[index] - earliest) >> shift]);
        std::exclusive_scan(ends.begin(), ends.end(), ends.begin(), 0u);
        for (size_t index = 0; index < count; ++index)
            sorted[buckets[(stamps[index] - earliest) >> shift]++] = { stamps[index], keys[index], values[index] };

        constexpr uint32_t mostForInsertion = 24;
        if (fullest > mostForInsertion) {
            for (uint32_t first = 0; uint32_t last : ends) {
                if (last - first > mostForInsertion)
                    std::ranges::sort(sorted + first, sorted + last, { }, &Stamped::stamp);
                first = last;
            }
        }
        for (size_t index = 0; index < count; ++index) {
            const Stamped entry = sorted[index];
            size_t place = index;
            for (; place && stamps[place - 1] > entry.stamp; --place) {
                stamps[place] = stamps[place - 1];
                keys[place] = keys[place - 1];
                values[place] = values[place - 1];
            }
            stamps[place] = entry.stamp;
            keys[place] = entry.key;
            values[place] = entry.value;
        }
    }

    NEVER_INLINE void sort()
    {
        if (!trySortByBins())
            sortWithoutMemory();
        noteStamp(StripedTableInternal::firstNewStamp);
    }

    // The two columns are sorted where the entries will be. The values wait in the buckets while the entries are spread out.
    void makeOrdinaryStorage(VM& vm)
    {
        auto* owner = static_cast<JSOrderedHashTable<MapTraits>*>(m_stripes.m_owner);
        JSCellButterfly& storage = m_stripes.m_reserve->createOrdinaryStorage(vm, m_count);
        const uint32_t capacity = Ordinary::capacity(storage);
        auto* buckets = std::bit_cast<EncodedJSValue*>(Ordinary::slot(storage, Ordinary::hashTableStartIndex()));
        m_index = std::bit_cast<uint8_t*>(buckets);
        m_keys = buckets + capacity;
        m_values = owner->type() == JSMapType ? m_keys + m_count : nullptr;
        sort();

        const uint32_t entrySize = m_values ? MapTraits::EntrySize : SetTraits::EntrySize;
        if (m_values)
            std::copy_n(m_values, m_count, buckets);
        for (uint32_t entry = m_count; entry--;) {
            m_keys[entry * entrySize] = m_keys[entry];
            m_keys[entry * entrySize + 1] = std::exchange(buckets[entry], 0);
        }

        constexpr uint32_t entriesInTask = 256;
        inParallel((m_count + entriesInTask - 1) / entriesInTask, [&](unsigned task) {
            const uint32_t begin = task * entriesInTask * entrySize;
            const uint32_t end = std::min(m_count, (task + 1) * entriesInTask) * entrySize;
            auto linkAt = [&](uint32_t index) -> EncodedJSValue& { return m_keys[index + entrySize - 1]; };
            for (uint32_t index = begin; index < end; index += entrySize) {
                // jsMapHash(), without a VM.
                const JSValue key = JSValue::decode(m_keys[index]);
                const uint32_t hash = key.isString() ? asString(key)->tryGetValueImpl()->hash() : key.isHeapBigInt() ? jsMapHash(key.asHeapBigInt()) : rapidHashMix64(JSValue::encode(key));
                linkAt(index) = Ordinary::bucketIndex(0, capacity, hash);
                StripedTableInternal::prefetchForWriting(buckets + linkAt(index));
            }
            for (uint32_t index = begin; index < end; index += entrySize)
                linkAt(index) = std::bit_cast<std::atomic<EncodedJSValue>*>(buckets + linkAt(index))->exchange(JSValue::encode(Ordinary::toJSValue(Ordinary::dataTableStartIndex(capacity) + index)), std::memory_order_relaxed);
        });
        vm.writeBarrier(&storage);

        // Others may share the lock. They go on as soon as they find the new storage, or no stripes.
        JSCellButterfly& base = Ordinary::ordinary(*m_stripes.m_base);
        Ordinary::set(base, Ordinary::deletedEntryCountIndex(), m_numberDeleted);
        Ordinary::setNextTable(vm, base, &storage);
        WTF::storeStoreFence();
        owner->m_storage.set(vm, owner, &storage);
        placeInOrdinaryBase(&base).store(nullptr);
    }

    void fillIndex()
    {
        constexpr uint32_t entriesInTask = 1 << 13;
        inParallel((m_count + entriesInTask - 1) / entriesInTask, [&](unsigned task) {
            const uint32_t begin = task * entriesInTask;
            const uint32_t end = std::min(begin + entriesInTask, m_count);
            if (m_table->slotKind() == CompactTable::SlotKind::Long)
                addToIndex<CompactTable::SlotKind::Long>(begin, end);
            else
                addToIndex<CompactTable::SlotKind::Huge>(begin, end);
        });
    }

    // CompactTable::insertIntoIndex() for several threads. It also hashes the short strings, which stripes do not.
    template<CompactTable::SlotKind kind>
    void addToIndex(uint32_t begin, uint32_t end)
    {
        using Format = CompactTable::SlotFormat<kind>;
        constexpr uint32_t distance = 8;
        uint8_t* const index = m_index;
        auto* const tags = std::bit_cast<std::atomic<uint8_t>*>(index);
        const unsigned indexBits = m_table->indexBits();
        auto keyAt = [keys = m_keys, end](uint32_t entry) { return JSValue::decode(keys[std::min(entry, end - 1)]); };
        std::array<unsigned, 2 * distance> hashes { };
        for (uint32_t entry = begin; entry < end + hashes.size(); ++entry) {
            const JSValue key = keyAt(entry);
            if (key.isCell()) {
                __builtin_prefetch(std::bit_cast<void*>(JSValue::encode(keyAt(entry + 2 * distance))));
                if (JSValue later = keyAt(entry + distance); later.isString())
                    __builtin_prefetch(asString(later)->tryGetValueImpl());
            }
            const unsigned laterHash = key.isCell() ? CompactTable::hashOfStoredKey(key) : CompactTable::hashOfKeyBits(JSValue::encode(key));
            const size_t laterSlot = CompactTable::probeStartFor(indexBits, laterHash);
            StripedTableInternal::prefetchForWriting(index + laterSlot);
            StripedTableInternal::prefetchForWriting(index + (size_t { 1 } << indexBits) + laterSlot * Format::entryBytes);
            const unsigned hash = std::exchange(hashes[entry % hashes.size()], laterHash);
            if (entry < begin + hashes.size())
                continue;

            auto tryTake = [&](uint32_t slot) {
                uint8_t free = 0;
                return !tags[slot].load(std::memory_order_relaxed) && tags[slot].compare_exchange_strong(free, CompactTable::tagOfSlot(hash), std::memory_order_relaxed);
            };
            const uint32_t home = CompactTable::probeStartFor(indexBits, hash);
            uint32_t slot = home;
            while (!tryTake(slot)) {
                tags[home].store(tags[home].load(std::memory_order_relaxed) | CompactTable::keyLeftHomeSlot, std::memory_order_relaxed);
                slot = CompactTable::findFreeSlotBehindHome(index, indexBits, home);
            }
            Format::setEntryAt(index, indexBits, slot, entry - hashes.size());
        }
    }

    void narrowColumns(VM& vm)
    {
        auto canNarrow = [&](EncodedJSValue* column) {
            return column && CompactTable::widthFor(vm, m_stripes.m_owner) == Width::Narrow
                && std::all_of(column, column + m_count, [&](EncodedJSValue word) { return CompactTable::canHold(vm, Width::Narrow, JSValue::decode(word)); });
        };
        const size_t wideSize = sizeOfTable();
        if (canNarrow(m_keys))
            m_table->m_keysShiftAndFlags &= ~CompactTable::keysAreWide;
        if (canNarrow(m_values))
            m_table->m_valueWidth = Width::Narrow;
        if (sizeOfTable() == wideSize)
            return;

        auto moveDown = [&](const EncodedJSValue* from, uint8_t* to, Width width) {
            const size_t size = static_cast<size_t>(width);
            if (width == Width::Wide)
                memmove(to, from, m_count * size);
            for (uint32_t entry = 0; width == Width::Narrow && entry < m_count; ++entry)
                WTF::unalignedStore<uint32_t>(to + entry * size, m_table->encodeNarrow(JSValue::decode(from[entry])));
            memset(to + m_count * size, 0, (m_table->m_capacity - m_count) * size);
        };
        moveDown(m_keys, m_table->at<uint8_t>(m_table->offsetOfKeys()), m_table->keyWidth());
        moveDown(m_values, m_table->at<uint8_t>(m_table->offsetOfValues()), m_table->m_valueWidth);
        if (wideSize >= 1 * MB)
            m_table->giveBackPagesBehind(sizeOfTable());
    }

    StripedTable& m_stripes;
    CompactTable* m_table { nullptr };
    const uint32_t m_numberOfSegments;
    unsigned m_numberOfThreads { 1 };
    Bins m_bins;
    MallocSpan<uint32_t> m_cursors; // For each part and bin: how many entries it has, and later where the next goes.
    uint8_t* m_index { nullptr };
    EncodedJSValue* m_keys { nullptr };
    EncodedJSValue* m_values { nullptr };
    uint64_t* m_stamps { nullptr };
    uint32_t m_count { 0 };
    uint32_t m_nextOfBase { 0 };
    uint32_t m_numberDeleted { 0 };
};

void StripedTable::settle(JSCell* owner)
{
    StripedTable* table = of(owner);
    if (!table)
        return;
    VM& vm = owner->vm();
    ASSERT(&vm == VMGroup::currentVM());
    DeferGCForAWhile deferGC(vm);
    Locker locker { table->m_base->cellLock() };
    if (table->isSettled())
        return;
#if ENABLE(DFG_DOES_GC_VALIDATION)
    SetForScope allocatesWithoutCollecting { *vm.addressOfDoesGC(), DFG::DoesGCCheck() };
#endif
    MonotonicTime start = MonotonicTime::now();
    Settler settler(*table);
    settler.run(vm);
    pauseAfterWork(owner, start, settler.numberOfThreads());
}

std::optional<uint32_t> StripedTable::trySize(JSCell* owner)
{
    StripedTable* table = of(owner);
    return table ? table->tryCount() : std::nullopt;
}

// To count takes every lock. So writers keep the result up to date, until that has cost them about as much and nobody has asked.
std::optional<uint32_t> StripedTable::tryCount()
{
    auto& keptSize = m_reserve->keptSize();
    auto changesToKeepIt = [&] { return (64 + 2 * static_cast<int64_t>(m_reserve->numberOfSegments())) * Reserve::oneChange; };
    if (int64_t kept = keptSize.load(); kept >= Reserve::oneChange) {
        const uint32_t size = static_cast<uint32_t>(kept);
        if (kept < changesToKeepIt() / 2)
            keptSize.compare_exchange_strong(kept, changesToKeepIt() + size);
        return size;
    }

    uint32_t count = 0;
    Segment* const first = directory()[0].load();
    Segment* end = first;
    for (; end && end->body().lockUnlessRetired(); end = end->next.load())
        count += std::popcount(end->body().takenSlots());
    if (!end)
        keptSize.store(changesToKeepIt() + count);
    for (Segment* segment = first; segment != end;)
        std::exchange(segment, segment->next.load())->body().unlock();
    return end ? std::nullopt : std::optional { count };
}

StripedTable* StripedTable::findOrStripe(VM& vm, JSCell* owner, bool writes)
{
    if (StripedTable* table = of(owner))
        return table;
    if (writes && StripedTableInternal::SampledStrings::of(owner).tryTakeCredit(owner) && !ThreadLocks::holdsAny()) [[unlikely]] {
        noteContention(vm, owner, Options::contendedWritesToStripeMap(), true);
        return of(owner);
    }
    const uint8_t bits = ThreadLocks::wordOf(owner).load(std::memory_order_relaxed);
    // Tests ask for one write, which then need not be contended.
    const bool isHeld = (bits & ThreadLocks::heldBit) || Options::contendedWritesToStripeMap() == 1;
    if ((!isHeld && !(writes && (bits & ThreadLocks::sharedBit))) || ThreadLocks::holdsAny())
        return nullptr;
    noteContention(vm, owner, writes, isHeld);
    return of(owner);
}

// Machine code wakes nobody when it lets go, so a writer that has gone to sleep misses thousands of writes. It counts for more than one.
void StripedTable::lockForWriting(VM& vm, JSCell* owner)
{
    if (!(ThreadLocks::wordOf(owner).load(std::memory_order_relaxed) & ThreadLocks::heldBit) || ThreadLocks::holdsAny())
        return ThreadLocks::lockTableAsItIs(owner, ThreadLocks::Kind::Cell);
    MonotonicTime start = MonotonicTime::now();
    ThreadLocks::lockTableAsItIs(owner, ThreadLocks::Kind::Cell);
    if (unsigned writes = std::min((MonotonicTime::now() - start) / 20_us, 16.0))
        noteContention(vm, owner, writes, true);
}

JSValue StripedTable::findIn(JSGlobalObject* globalObject, JSCell* owner, JSValue key)
{
    return owner->type() == JSMapType ? uncheckedDowncast<JSMap>(owner)->findWithThreads(globalObject, key) : uncheckedDowncast<JSSet>(owner)->findWithThreads(globalObject, key);
}

std::optional<JSValue> StripedTable::tryFind(JSGlobalObject* globalObject, JSValue key)
{
    return StripedTableInternal::withAnyKey<std::optional<JSValue>>(globalObject, *this, key, [&](const Key& hashed, const auto& matches) {
        Place place = find(hashed, matches);
        return place.segment ? std::optional { JSValue::decode(place.value) } : std::nullopt;
    });
}

std::optional<JSValue> StripedTable::tryFindNormalized(JSValue key)
{
    // The JITs search an ordinary table in line.
    static constinit thread_local unsigned lookupsUntilReview;
    if (!lookupsUntilReview--) [[unlikely]] {
        lookupsUntilReview = Reserve::lookupsPerReview - 1;
        if (m_reserve->reviewLookups())
            return std::nullopt;
    }
    auto seek = [&](const Key& hashed, const auto& matches) ALWAYS_INLINE_LAMBDA {
        Place place = find(hashed, matches);
        return place.segment ? std::optional { JSValue::decode(place.value) } : std::nullopt;
    };
    if (key.isString())
        return StripedTableInternal::withStringKey(*this, asString(key), *asString(key)->tryGetValueImpl(), seek);
    return StripedTableInternal::withOtherKey(key, seek);
}

std::optional<JSValue> StripedTable::tryAdd(JSGlobalObject* globalObject, JSValue key, JSValue value, IfPresent ifPresent)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    m_reserve->willWrite(vm);
    for (;;) {
        bool isRope = key.isString() && asString(key)->isRope();
        JSValue result = StripedTableInternal::withAnyKey<JSValue>(globalObject, *this, key, [&](const Key& hashed, const auto& matches) {
            return add(vm, hashed, matches, value, ifPresent);
        });
        RETURN_IF_EXCEPTION(scope, { });
        if (result)
            return result;
        if (!isRope)
            return std::nullopt;
        asString(key)->value(globalObject);
        RETURN_IF_EXCEPTION(scope, { });
    }
}

std::optional<bool> StripedTable::tryRemove(JSGlobalObject* globalObject, JSValue key)
{
    m_reserve->willWrite(globalObject->vm());
    return StripedTableInternal::withAnyKey<std::optional<bool>>(globalObject, *this, key, [&](const Key& hashed, const auto& matches) {
        return remove(hashed, matches);
    });
}

namespace StripedTableInternal {

template<Entry entry>
static ALWAYS_INLINE EncodedJSValue answerOfLookup(JSValue value)
{
    return JSValue::encode(entry == Entry::operationAOTSharedMapHas ? jsBoolean(!!value) : value ? value : jsUndefined());
}

template<Entry entry>
static NEVER_INLINE OperationReturnType<EncodedJSValue> JIT_OPERATION_ATTRIBUTES findInSharedTable(Instance* instance, JSCell* owner, EncodedJSValue lookupKey)
{
    AOT_OPERATION_BEGIN(instance, entry);
    JSValue key = JSValue::decode(lookupKey);
    if (StripedTable* table = StripedTable::of(owner)) [[likely]] {
        auto place = withSimpleKey<StripedTable::Place>(*table, key, [table](const auto& hashed, const auto& matches) ALWAYS_INLINE_LAMBDA {
            return table->find(hashed, matches);
        });
        if (place.segment) [[likely]]
            OPERATION_RETURN(scope, answerOfLookup<entry>(JSValue::decode(place.value)));
    } else {
        SampledStrings::noteKey(vm, owner, key);
        if (key.isString() && asString(key)->isRope()) {
            auto& rope = *static_cast<JSRopeString*>(asString(key));
            if (auto found = rope.isSubstring() ? CompactTable::tryFindSubstringWithoutLock(*instance, asObject(owner), rope) : CompactTable::tryFindRopeOfPartsWithoutLock(*instance, asObject(owner), rope))
                OPERATION_RETURN(scope, answerOfLookup<entry>(*found));
        }
    }
    OPERATION_RETURN(scope, answerOfLookup<entry>(StripedTable::findIn(globalObject, owner, key)));
}

// For the keys that are compared by their bits or by their texts alone.
static ALWAYS_INLINE StripedTable::Place tryFindWithoutCalls(JSCell* owner, JSValue key)
{
    constexpr auto once = StripedTable::Attempts::One;
    StripedTable* table = StripedTable::of(owner);
    if (!table) [[unlikely]]
        return { };
    if (!key.isString()) {
        if (key.isCell() ? key.isHeapBigInt() : key.isDouble()) [[unlikely]]
            return { };
        return table->find<once>(StripedTable::Key(key, JSValue::encode(key)), [key](JSValue stored) ALWAYS_INLINE_LAMBDA { return stored == key; });
    }

    const StringImpl* impl = asString(key)->tryGetValueImpl();
    size_t offset = 0;
    size_t length;
    if (impl) {
        // The characters usually follow the header, and can reach into the next cache line.
        __builtin_prefetch(std::bit_cast<const char*>(impl) + StringImpl::lengthMemoryOffset() + sizeof(uint32_t) + StripedTable::Text::maxLength);
        length = impl->length();
    } else if (asString(key)->isSubstring()) {
        auto* rope = static_cast<JSRopeString*>(asString(key));
        impl = rope->substringBase()->tryGetValueImpl();
        offset = rope->substringOffset();
        length = rope->length();
    } else
        return { };
    if (length > StripedTable::Text::maxLength || !impl->is8Bit() || !table->hasTexts()) [[unlikely]]
        return { };
    const std::span characters { impl->span8().data() + offset, length };
    if (!StripedTable::Text::canReadAtOnce(characters)) [[unlikely]]
        return { };
    return table->find<once>(StripedTable::Key(key, StripedTable::Text::ofShort(characters)), [](JSValue) { return false; });
}

static ALWAYS_INLINE bool tryAddSimpleKey(VM& vm, JSCell* owner, JSValue key, JSValue value)
{
    StripedTable* table = StripedTable::of(owner);
    if (!table) {
        SampledStrings::noteKey(vm, owner, key);
        return false;
    }
    return !!withSimpleKey<JSValue>(*table, key, [&](const auto& hashed, const auto& matches) ALWAYS_INLINE_LAMBDA {
        return table->add(vm, hashed, matches, value, StripedTable::IfPresent::Replace);
    });
}

} // namespace StripedTableInternal

JSC_DEFINE_JIT_OPERATION(operationAOTSharedMapGet, EncodedJSValue, (Instance* instance, JSCell* map, EncodedJSValue lookupKey))
{
    if (auto place = StripedTableInternal::tryFindWithoutCalls(map, JSValue::decode(lookupKey)); place.segment) [[likely]]
        return { StripedTableInternal::answerOfLookup<Entry::operationAOTSharedMapGet>(JSValue::decode(place.value)), nullptr };
    AOT_MUST_TAIL_CALL return StripedTableInternal::findInSharedTable<Entry::operationAOTSharedMapGet>(instance, map, lookupKey);
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationAOTTryGetCharactersInStripedMap, EncodedJSValue, (JSCell* map, const Latin1Character* characters, uint32_t length, uint32_t is8Bit))
{
    StripedTable* table = StripedTable::of(map);
    if (!table)
        return { };
    StripedTable::Place place = StripedTableInternal::withStringKey(*table, nullptr, StringView(characters, length, is8Bit), [table](const auto& hashed, const auto& matches) ALWAYS_INLINE_LAMBDA {
        return table->find(hashed, matches);
    });
    if (!place.segment)
        return { };
    return place.value ? place.value : JSValue::encode(jsUndefined());
}

JSC_DEFINE_JIT_OPERATION(operationAOTSharedMapGetStringRange, EncodedJSValue, (Instance* instance, JSCell* map, JSCell* string, uint32_t start, uint32_t end))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTSharedMapGetStringRange);
    JSString* key = jsSubstring(globalObject, asString(string), start, end - start);
    OPERATION_RETURN_IF_EXCEPTION(scope, encodedJSValue());
    JSValue value = StripedTable::findIn(globalObject, map, key);
    OPERATION_RETURN(scope, JSValue::encode(value ? value : jsUndefined()));
}

JSC_DEFINE_JIT_OPERATION(operationAOTSharedMapHas, EncodedJSValue, (Instance* instance, JSCell* collection, EncodedJSValue lookupKey))
{
    if (auto place = StripedTableInternal::tryFindWithoutCalls(collection, JSValue::decode(lookupKey)); place.segment) [[likely]]
        return { StripedTableInternal::answerOfLookup<Entry::operationAOTSharedMapHas>(JSValue::decode(place.value)), nullptr };
    AOT_MUST_TAIL_CALL return StripedTableInternal::findInSharedTable<Entry::operationAOTSharedMapHas>(instance, collection, lookupKey);
}

JSC_DEFINE_JIT_OPERATION(operationAOTSharedMapSet, EncodedJSValue, (Instance* instance, JSCell* map, EncodedJSValue lookupKey, EncodedJSValue value))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTSharedMapSet);
    if (!StripedTableInternal::tryAddSimpleKey(vm, map, JSValue::decode(lookupKey), JSValue::decode(value)))
        cellArgument<JSMap>(map, Entry::operationAOTSharedMapSet)->addWithThreads(globalObject, JSValue::decode(lookupKey), JSValue::decode(value));
    OPERATION_RETURN(scope, JSValue::encode(map));
}

JSC_DEFINE_JIT_OPERATION(operationAOTSharedSetAdd, EncodedJSValue, (Instance* instance, JSCell* collection, EncodedJSValue lookupKey))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTSharedSetAdd);
    if (!StripedTableInternal::tryAddSimpleKey(vm, collection, JSValue::decode(lookupKey), jsUndefined()))
        cellArgument<JSSet>(collection, Entry::operationAOTSharedSetAdd)->addWithThreads(globalObject, JSValue::decode(lookupKey), { });
    OPERATION_RETURN(scope, JSValue::encode(collection));
}

JSC_DEFINE_JIT_OPERATION(operationAOTSharedMapDelete, EncodedJSValue, (Instance* instance, JSCell* collection, EncodedJSValue lookupKey))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTSharedMapDelete);
    JSValue key = JSValue::decode(lookupKey);
    std::optional<bool> wasPresent;
    if (StripedTable* table = StripedTable::of(collection)) {
        wasPresent = StripedTableInternal::withSimpleKey<std::optional<bool>>(*table, key, [table](const auto& hashed, const auto& matches) ALWAYS_INLINE_LAMBDA {
            return table->remove(hashed, matches);
        });
    }
    if (!wasPresent)
        wasPresent = collection->type() == JSMapType ? uncheckedDowncast<JSMap>(collection)->removeWithThreads(globalObject, key) : cellArgument<JSSet>(collection, Entry::operationAOTSharedMapDelete)->removeWithThreads(globalObject, key);
    OPERATION_RETURN(scope, JSValue::encode(jsBoolean(*wasPresent)));
}

} } // namespace JSC::AOT

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

#endif // ENABLE(AOT)
