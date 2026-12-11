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
#include "AddressSpaceBudget.h"
#include "HashMapHelper.h"
#include "JSCInlines.h"
#include "JSMapInlines.h"
#include "JSSetInlines.h"
#include <numeric>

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

    static ALWAYS_INLINE Text ofShort(std::span<const Latin1Character> characters)
    {
        const size_t length = characters.size();
        const Latin1Character* data = characters.data();
        Text text { 0, (0x80 | static_cast<uint64_t>(length)) << 56 };
        // Lengths vary too much for a branch on them.
        if (!ASAN_ENABLED && isX86_64() && length && (std::bit_cast<uintptr_t>(data) & 4095) <= 4096 - sizeof(Text)) [[likely]] {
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
    static CompleteSubspace* subspaceFor(VM& vm) { return &vm.cellSpace(); }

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

        Text* texts() { return std::bit_cast<Text*>(this + 1); }

        ALWAYS_INLINE void fill(unsigned slot, uint8_t tag, EncodedJSValue key, Text text, EncodedJSValue value, uint64_t stamp)
        {
            if (hasTexts)
                texts()[slot] = text;
            stamps[slot] = stamp;
            pairs[slot].value.store(value, std::memory_order_release);
            pairs[slot].key.store(key, std::memory_order_release);
            tags[slot] = tag;
        }

        void empty(unsigned slot)
        {
            pairs[slot].value.store(0, std::memory_order_relaxed);
            tags[slot] = 0;
        }

        std::atomic<uint32_t> version;
        uint32_t firstPosition;
        std::atomic<uint32_t> lastPosition;
        bool hasTexts;
        alignas(16) uint8_t tags[48];
        Pair pairs[capacity];
        uint64_t stamps[capacity];
    };
    static constexpr size_t cacheLine = 64;
    static_assert(offsetof(Body, pairs) == cacheLine);

    Body& body() { return *std::bit_cast<Body*>(roundUpToMultipleOf<cacheLine>(std::bit_cast<uintptr_t>(this + 1))); }

    static Segment* tryCreate(VM& vm, Structure* structure, bool hasTexts, AllocationFailureMode failureMode = AllocationFailureMode::ReturnNull)
    {
        const size_t size = cacheLine + sizeof(Body) + hasTexts * capacity * sizeof(Text);
        void* cell = failureMode == AllocationFailureMode::Assert ? allocateCell<Segment>(vm, size) : tryAllocateCell<Segment>(vm, size);
        if (!cell)
            return nullptr;
        auto* segment = new (NotNull, cell) Segment(vm, structure);
        memset(static_cast<void*>(&segment->body()), 0, offsetof(Body, stamps));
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
    for (Pair& pair : segment->body().pairs) {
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
    Segment* segment { nullptr }; // Null if the table is being settled.
    uint32_t version { 0 };
    unsigned slot { 0 };
    EncodedJSValue key { 0 };
    EncodedJSValue value { 0 }; // Empty if the key is absent.
};

namespace StripedTableInternal {

// The stamp of an entry of the base is its number.
static constexpr uint64_t firstNewStamp = 1ull << 32;

// All entries have to fit into a CompactTable again, with room for the splits that the directory is behind.
static constexpr unsigned maxBitsOfDirectory = std::bit_width(CompactTable::maxCapacity / StripedTable::Segment::capacity) - 2;

static ALWAYS_INLINE uint64_t readClock()
{
#if OS(LINUX) && CPU(X86_64)
    timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return time.tv_sec * 1000000000ull + time.tv_nsec;
#else
    return 0;
#endif
}

// The clock is the same on all cores. It orders any two insertions of which one can know of the other, if it ticks faster than it can be read.
static NEVER_INLINE bool isClockFineAndQuick()
{
    uint64_t shortest = UINT64_MAX;
    for (uint64_t last = readClock(), count = 0; count < 256; ++count) {
        uint64_t now = readClock();
        shortest = std::min(shortest, now - std::exchange(last, now));
    }
    return shortest >= 4 && shortest < 100;
}

static ALWAYS_INLINE uint64_t takeStamp()
{
    static const bool usesClock = Options::useClockToOrderMapEntries() && isClockFineAndQuick();
    struct alignas(128) Counter {
        std::atomic<uint64_t> count;
    };
    static constinit Counter counter { };
    return firstNewStamp + (usesClock ? readClock() : counter.count.fetch_add(1));
}

struct alignas(64) Contention {
    static Contention& of(JSCell* owner)
    {
        static constinit std::array<Contention, 256> all { };
        return all[PtrHash<JSCell*>::hash(owner) % all.size()];
    }

    Lock lock;
    JSCell* owner { nullptr };
    VM* firstThread { nullptr };
    bool hasSecondThread { false };
    uint32_t writes { 0 };
    std::atomic<double> endOfPause { 0 };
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
    if (!key.isString()) {
        key = normalizeMapKey(key);
        RELEASE_AND_RETURN(scope, functor(StripedTable::Key::ofStored(key, false), [key](JSValue stored) {
            return stored == key || (key.isHeapBigInt() && stored && stored.isHeapBigInt() && JSBigInt::equals(key.asHeapBigInt(), stored.asHeapBigInt()));
        }));
    }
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

template<typename Matches>
ALWAYS_INLINE auto StripedTable::find(const Key& key, const Matches& matches) -> Place
{
    // The directory can be behind the splits. It gives a segment that does not begin behind the position.
    Segment* segment = directory().data()[key.position >> m_shift].load(std::memory_order_acquire);
    for (;;) {
        Segment::Body& body = segment->body();
        // Not only an acquire: as under a lock, it must not pass this thread's last write to a table.
        uint32_t version = body.version.load();
        uint64_t slots = body.slotsWithTag(key.tag);
        for (; slots; slots &= slots - 1) {
            unsigned slot = std::countr_zero(slots);
            EncodedJSValue stored = body.pairs[slot].key.load(std::memory_order_acquire);
            if (key.text.high && m_hasTexts && (!stored || body.texts()[slot] != key.text)) [[unlikely]]
                continue;
            if (!key.text.isWholeString() && !matches(JSValue::decode(stored))) [[unlikely]]
                continue;
            WTF::loadLoadFence();
            // A slot is filled or emptied at most once in a version, so this need not wait for the lock.
            EncodedJSValue value = body.pairs[slot].value.load(std::memory_order_acquire);
            if (value && body.version.load(std::memory_order_relaxed) == version) [[likely]]
                return { segment, version, slot, stored, value };
            break;
        }
        WTF::loadLoadFence();
        if (key.position > body.lastPosition.load(std::memory_order_acquire)) [[unlikely]]
            segment = segmentBehind(segment, key.position);
        else if (!slots && !(version & Segment::isLocked) && body.version.load(std::memory_order_relaxed) == version) [[likely]]
            return { segment, version };
        else if (!body.waitUntilUnlocked())
            return { };
    }
}

// Gives no answer for a rope that it would have to store.
template<typename Matches>
ALWAYS_INLINE JSValue StripedTable::add(VM& vm, const Key& key, const Matches& matches, JSValue value, IfPresent ifPresent)
{
    for (;;) {
        Place place = find(key, matches);
        if (!place.segment) [[unlikely]]
            return { };
        Segment::Body& body = place.segment->body();
        if (place.value) {
            if (ifPresent == IfPresent::Keep || place.value == JSValue::encode(value))
                return JSValue::decode(place.value);
            if (!body.pairs[place.slot].tryReplaceValue(place.key, place.value, JSValue::encode(value))) [[unlikely]]
                continue;
        } else {
            if (key.value.isString() && asString(key.value)->isRope()) [[unlikely]]
                return { };
            uint64_t free = body.freeSlots();
            if (!free) [[unlikely]] {
                if (!trySplit(vm, place.segment, place.version))
                    return { };
                continue;
            }
            unsigned slot = std::countr_zero(free);
            __builtin_prefetch(&body.pairs[slot], 1);
            __builtin_prefetch(&body.stamps[slot], 1);
            if (!body.tryLock(place.version)) [[unlikely]]
                continue;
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
            body.pairs[place.slot].takeKey();
            body.empty(place.slot);
            body.unlock();
            return true;
        }
        if (!body.waitUntilUnlocked())
            return std::nullopt;
    }
}

// False if there is no memory for a table that is still being made. Settles a table whose keys do not spread.
NEVER_INLINE bool StripedTable::trySplit(VM& vm, Segment* segment, uint32_t version)
{
    Segment::Body& lower = segment->body();
    uint32_t lastPosition = lower.lastPosition.load();
    if (lower.firstPosition == lastPosition) {
        lockOwnerAndSettle();
        return true;
    }
    // To give up would mean to settle, which takes far more. The reserve of the cage gives the thread its RangeError instead.
    Segment* added = Segment::tryCreate(vm, WTF::opaque(segment->structure()), m_hasTexts, m_base ? AllocationFailureMode::Assert : AllocationFailureMode::ReturnNull);
    if (!added)
        return false;
    for (unsigned offset = 0; offset < sizeof(lower); offset += Segment::cacheLine)
        __builtin_prefetch(std::bit_cast<char*>(&lower) + offset, 1);
    if (!lower.tryLock(version))
        return true;

    Segment::Body& upper = added->body();
    const uint32_t middle = std::midpoint(lower.firstPosition, lastPosition) + 1;
    upper.firstPosition = middle;
    upper.lastPosition.store(lastPosition, std::memory_order_relaxed);
    uint64_t moved = 0;
    auto textAt = [&](unsigned slot) { return m_hasTexts ? lower.texts()[slot] : Text { }; };
    for (unsigned slot = 0; slot < Segment::capacity; ++slot) {
        JSValue stored = JSValue::decode(lower.pairs[slot].key.load(std::memory_order_relaxed));
        Key key = textAt(slot).high ? Key(stored, textAt(slot)) : Key::ofStored(stored, false);
        moved |= static_cast<uint64_t>(key.position >= middle) << slot;
    }
    for (unsigned count = 0; moved; moved &= moved - 1) {
        unsigned slot = std::countr_zero(moved);
        EncodedJSValue key = lower.pairs[slot].takeKey();
        upper.fill(count++, lower.tags[slot], key, textAt(slot), lower.pairs[slot].value.load(), lower.stamps[slot]);
        lower.empty(slot);
    }
    added->next.store(segment->next.load(), std::memory_order_relaxed);
    segment->next.store(added, std::memory_order_release);
    lower.lastPosition.store(middle - 1, std::memory_order_release);
    lower.unlock();
    vm.writeBarrier(added);
    vm.writeBarrier(segment);

    if (middle >> m_shift << m_shift != middle) {
        growDirectoryOrSettle(vm);
        return true;
    }
    for (size_t index = middle >> m_shift; index <= lastPosition >> m_shift; ++index)
        directory()[index].store(added, std::memory_order_release);
    return true;
}

StripedTable* StripedTable::tryCreate(VM& vm, Structure* structure, JSCell* owner, uint32_t usedOfBase, unsigned bits, bool hasTexts)
{
    if (bits > StripedTableInternal::maxBitsOfDirectory)
        return nullptr;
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

void StripedTable::growDirectoryOrSettle(VM& vm)
{
    if (m_isGrowing.load() || m_isGrowing.exchange(true))
        return;
    const unsigned bits = 33 - m_shift;
    if (bits > StripedTableInternal::maxBitsOfDirectory)
        return lockOwnerAndSettle();
    StripedTable* larger = tryCreate(vm, WTF::opaque(structure()), m_owner, m_usedOfBase, bits, m_hasTexts);
    if (!larger)
        return m_isGrowing.store(false);
    larger->m_base = m_base;
    size_t numberOfSegments = 0;
    Segment* previous = nullptr;
    for (size_t index = 0; index < larger->directory().size(); ++index) {
        Segment* segment = directory()[index / 2].load(std::memory_order_acquire);
        larger->directory()[index].store(segment, std::memory_order_release);
        numberOfSegments += std::exchange(previous, segment) != segment;
    }
    vm.writeBarrier(larger);
    if (numberOfSegments < directory().size() / 32)
        return lockOwnerAndSettle();
    {
        Locker locker { m_base->cellLock() };
        if (m_base->status() == CompactTable::Status::Striped)
            m_base->placeOfStripes().store(larger);
    }
    vm.writeBarrier(m_base);
}

bool StripedTable::tryStripe(VM& vm, JSCell* owner)
{
    // Settling needs memory and cannot throw, so it is not for a program that can expect to run out.
    const bool isShortOfRoom = hasAddressSpaceLimit() || (MarkedBlockCage::isRequired() && vm.heap.cage().size() < 4 * GB);
    if (isShortOfRoom && Options::contendedWritesToStripeMap() != 1)
        return false;

    CellLocker locker { owner };
    if (!static_cast<JSOrderedHashTable<MapTraits>*>(owner)->hasCompactStorage())
        return false;
    CompactTable* base = CompactTable::tableOf(asObject(owner));
    if (base->isInImage())
        return false;

    auto structureFor = [&](const ClassInfo* info) { return Structure::create(vm, nullptr, jsNull(), TypeInfo(CellType, StructureFlags), info); };
    const unsigned bits = std::bit_width(std::max(base->size() / (Segment::capacity * 7 / 8), 15u));
    Structure* structureOfSegments = structureFor(Segment::info());
    bool hasTexts = false;
    for (uint32_t entry = base->used(), seen = 0; entry-- && seen < 8;) {
        JSValue key = base->uncheckedKeyAt(entry);
        hasTexts |= key && key.isString();
        seen += !!key;
    }
    StripedTable* table = tryCreate(vm, structureFor(info()), owner, base->size(), bits, hasTexts);
    if (!table)
        return false;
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
    for (uint32_t entry = 0, stamp = 0; entry < base->used(); ++entry) {
        JSValue stored = base->uncheckedKeyAt(entry);
        if (!stored)
            continue;
        Key key = Key::ofStored(stored, hasTexts);
        for (;;) {
            Place place = table->find(key, [](JSValue) { return false; });
            if (uint64_t free = place.segment->body().freeSlots()) {
                place.segment->body().fill(std::countr_zero(free), key.tag, JSValue::encode(stored), key.text, JSValue::encode(base->hasValues() ? base->valueAt(entry) : jsUndefined()), stamp++);
                break;
            }
            const uint32_t range = place.segment->body().lastPosition.load() - place.segment->body().firstPosition;
            if (range < 1u << (table->m_shift - 4) || !table->trySplit(vm, place.segment, place.version))
                return false;
        }
    }
    table->m_isGrowing.store(false);
    base->becomeStriped(vm, asObject(owner), table);
    return of(owner);
}

NEVER_INLINE void StripedTable::noteContention(VM& vm, JSCell* owner, bool writes, bool isHeld)
{
    auto& contention = StripedTableInternal::Contention::of(owner);
    if (ThreadLocks::holdsAny() || !Options::contendedWritesToStripeMap())
        return;
    MonotonicTime start = MonotonicTime::now();
    if (start < MonotonicTime::fromRawSeconds(contention.endOfPause.load()) || !contention.lock.tryLock())
        return;
    // Nobody waits for this lock, so others can be taken under it.
    Locker locker { AdoptLock, contention.lock };
    if (contention.owner != owner) {
        contention.writes /= 2;
        if (contention.writes)
            return;
        contention.owner = owner;
        contention.firstThread = &vm;
        contention.hasSecondThread = false;
    }
    // A thread that reads the table of another sets the shared bit even if it is alone.
    contention.hasSecondThread |= isHeld || contention.firstThread != &vm;
    if (!writes || ++contention.writes < Options::contendedWritesToStripeMap() || !contention.hasSecondThread || of(owner))
        return;
    contention.owner = nullptr;
    contention.writes = 0;
    if (!tryStripe(vm, owner))
        pauseAfterWork(owner, start);
}

void StripedTable::pauseAfterWork(JSCell* owner, MonotonicTime start)
{
    MonotonicTime now = MonotonicTime::now();
    StripedTableInternal::Contention::of(owner).endOfPause.store((now + (now - start) * Options::pauseFactorAfterSettlingMap()).secondsSinceEpoch().value());
}

void StripedTable::settle(JSCell* owner)
{
    StripedTable* table = of(owner);
    if (!table)
        return;
    VM& vm = owner->vm();
    CompactTable* base = table->m_base;
    DeferGCForAWhile deferGC(vm);
    Locker locker { base->cellLock() };
    if (base->status() != CompactTable::Status::Striped)
        return;
    MonotonicTime start = MonotonicTime::now();

    struct Stamped {
        uint64_t stamp;
        EncodedJSValue key;
        EncodedJSValue value;
    };
    auto forEachEntry = [&](const auto& functor) {
        for (Segment* segment = table->directory()[0].load(); segment; segment = segment->next.load()) {
            Segment::Body& body = segment->body();
            if (body.lockUnlessRetired())
                body.version.fetch_or(Segment::isRetired);
            for (uint64_t slots = body.takenSlots(); slots; slots &= slots - 1)
                functor(body.stamps[std::countr_zero(slots)], body.pairs[std::countr_zero(slots)]);
        }
    };

    size_t count = 0;
    uint64_t earliest = UINT64_MAX;
    uint64_t latest = 0;
    forEachEntry([&](uint64_t stamp, Segment::Pair&) {
        ++count;
        if (stamp >= StripedTableInternal::firstNewStamp) {
            earliest = std::min(earliest, stamp);
            latest = std::max(latest, stamp);
        }
    });

    // A sort by the leading bits, and then of each bucket.
    const uint32_t usedOfBase = table->m_usedOfBase;
    const unsigned shift = latest ? std::bit_width((latest - earliest) / (count / 4 + 1)) : 0;
    auto bucketOf = [&](uint64_t stamp) { return stamp < StripedTableInternal::firstNewStamp ? stamp : usedOfBase + ((stamp - earliest) >> shift); };
    Vector<uint32_t> ends(FillWith { }, usedOfBase + count / 4 + 2, 0);
    forEachEntry([&](uint64_t stamp, Segment::Pair&) { ++ends[bucketOf(stamp)]; });
    Vector<uint32_t> deletedFromBase;
    for (uint32_t entry = 0; entry < usedOfBase; ++entry) {
        if (!ends[entry])
            deletedFromBase.append(entry);
    }
    std::exclusive_scan(ends.begin(), ends.end(), ends.begin(), 0u);
    Vector<Stamped> entries(count);
    forEachEntry([&](uint64_t stamp, Segment::Pair& pair) {
        EncodedJSValue key = pair.takeKey();
        entries[ends[bucketOf(stamp)]++] = { stamp, key, pair.value.load() };
    });
    for (uint32_t begin = 0; uint32_t end : ends) {
        if (end - begin > 1)
            std::ranges::sort(entries.mutableSpan().subspan(begin, end - begin), { }, &Stamped::stamp);
        begin = end;
    }

    base->replaceStripes(vm, asObject(owner), count, deletedFromBase.span(), [&](uint32_t entry) {
        return std::pair { JSValue::decode(entries[entry].key), JSValue::decode(entries[entry].value) };
    });
    pauseAfterWork(owner, start);
}

std::optional<uint32_t> StripedTable::trySize(JSCell* owner)
{
    // To count takes every lock. A program that keeps asking is better off without stripes.
    StripedTable* table = of(owner);
    if (!table || table->m_timesCounted.fetch_add(1) >= 64)
        return std::nullopt;
    return table->tryCount();
}

std::optional<uint32_t> StripedTable::tryCount()
{
    uint32_t count = 0;
    Segment* const first = directory()[0].load();
    Segment* end = first;
    for (; end && end->body().lockUnlessRetired(); end = end->next.load())
        count += std::popcount(end->body().takenSlots());
    for (Segment* segment = first; segment != end;)
        std::exchange(segment, segment->next.load())->body().unlock();
    return end ? std::nullopt : std::optional { count };
}

StripedTable* StripedTable::findOrStripe(VM& vm, JSCell* owner, bool writes)
{
    if (StripedTable* table = of(owner))
        return table;
    const uint8_t bits = ThreadLocks::wordOf(owner).load(std::memory_order_relaxed);
    // Tests ask for one write, which then need not be contended.
    const bool isHeld = (bits & ThreadLocks::heldBit) || Options::contendedWritesToStripeMap() == 1;
    if (!isHeld && !(writes && (bits & ThreadLocks::sharedBit)))
        return nullptr;
    noteContention(vm, owner, writes, isHeld);
    return of(owner);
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

std::optional<JSValue> StripedTable::tryAdd(JSGlobalObject* globalObject, JSValue key, JSValue value, IfPresent ifPresent)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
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
    return StripedTableInternal::withAnyKey<std::optional<bool>>(globalObject, *this, key, [&](const Key& hashed, const auto& matches) {
        return remove(hashed, matches);
    });
}

namespace StripedTableInternal {

static ALWAYS_INLINE JSValue findInSharedTable(Instance& instance, JSGlobalObject* globalObject, JSCell* owner, JSValue key)
{
    if (StripedTable* table = StripedTable::of(owner)) [[likely]] {
        auto place = withSimpleKey<StripedTable::Place>(*table, key, [table](const auto& hashed, const auto& matches) ALWAYS_INLINE_LAMBDA {
            return table->find(hashed, matches);
        });
        if (place.segment) [[likely]]
            return JSValue::decode(place.value);
    } else if (key.isString() && asString(key)->isSubstring()) {
        if (auto found = CompactTable::tryFindSubstringWithoutLock(instance, asObject(owner), *static_cast<JSRopeString*>(asString(key))))
            return *found;
    }
    return StripedTable::findIn(globalObject, owner, key);
}

static ALWAYS_INLINE bool tryAddSimpleKey(VM& vm, JSCell* owner, JSValue key, JSValue value)
{
    StripedTable* table = StripedTable::of(owner);
    return table && withSimpleKey<JSValue>(*table, key, [&](const auto& hashed, const auto& matches) ALWAYS_INLINE_LAMBDA {
        return table->add(vm, hashed, matches, value, StripedTable::IfPresent::Replace);
    });
}

} // namespace StripedTableInternal

JSC_DEFINE_JIT_OPERATION(operationAOTSharedMapGet, EncodedJSValue, (Instance* instance, JSCell* map, EncodedJSValue lookupKey))
{
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTSharedMapGet);
    JSValue value = StripedTableInternal::findInSharedTable(*instance, globalObject, map, JSValue::decode(lookupKey));
    OPERATION_RETURN(scope, JSValue::encode(value ? value : jsUndefined()));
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
    AOT_OPERATION_BEGIN(instance, Entry::operationAOTSharedMapHas);
    OPERATION_RETURN(scope, JSValue::encode(jsBoolean(!!StripedTableInternal::findInSharedTable(*instance, globalObject, collection, JSValue::decode(lookupKey)))));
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
