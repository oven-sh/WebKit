#pragma once

#include "PyBase.h"

// When objects die. The collector owns the memory, but an object counts all references to it, and is finalized when the last one goes away.
// Native code only puts a last reference aside, and settles where other code may run. JavaScript has one reference to all that it has got, until a collection finds that it has let go.

namespace JSC::Py {

struct Reentry;
struct FrameLayout;
struct FrameLayouts;

namespace Life {
constexpr uint8_t isSpecial = 2; // Part of the count is in a table, there are weak references, or the finalizer has run.
constexpr uint8_t isMarked = IsPristine; // For the search for cycles, which leaves the byte of what is lent alone.
constexpr uint8_t isLent = OverridesGetOwnPropertySlot; // To JavaScript.
constexpr uint8_t one = OneReference;
constexpr uint8_t newborn = CountsReferences | one;
constexpr uint8_t full = 256 - one;
constexpr uint8_t dead = inlineFlagsOfPythonObjects | HasStaticPropertyTable | TypeInfoPerCellBit; // If its death mattered. Otherwise the count is zero.
}

ALWAYS_INLINE uint8_t& lifeOf(JSCell* cell) { return reinterpret_cast<uint8_t*>(cell)[JSCell::typeInfoFlagsOffset()]; }
ALWAYS_INLINE bool isCounting(JSCell* cell) { return lifeOf(cell) & CountsReferences; }
ALWAYS_INLINE bool isCounting(JSValue value) { return value.isCell() && value && isCounting(value.asCell()); }
ALWAYS_INLINE bool isPrivate(JSCell* cell) { return (lifeOf(cell) & (CountsReferences | Life::isLent)) == CountsReferences; }
inline bool isLent(JSCell* cell) { return isCounting(cell) && !isPrivate(cell); }
ALWAYS_INLINE bool ownsItems(JSCell* list) { return !(lifeOf(list) & Life::isLent) || list->type() == PyObjectType; } // JavaScript does not ask for them. All items of the other arrays are lent.
inline bool isDead(JSCell* cell) { return lifeOf(cell) == Life::dead || (lifeOf(cell) | Life::isSpecial) == (CountsReferences | Life::isSpecial); }
template<typename T> T* neverCount(T* newCell) { return isTupleType(newCell->JSCell::type()) ? exposeTuple(newCell) : void(), lifeOf(newCell) = inlineFlagsOfPythonObjects, newCell; } // It refers to nothing that counts, or programs cannot get hold of it.

void retainSlow(JSCell*);
void releaseSlow(JSCell*);
ALWAYS_INLINE void retain(JSValue value)
{
    if (!isCounting(value))
        return;
    uint8_t& life = lifeOf(value.asCell());
    static_cast<uint8_t>(life - Life::one) < Life::full - Life::one ? void(life += Life::one) : retainSlow(value.asCell());
}
ALWAYS_INLINE void release(JSValue value)
{
    if (!isCounting(value))
        return;
    uint8_t& life = lifeOf(value.asCell());
    life >= 2 * Life::one ? void(life -= Life::one) : releaseSlow(value.asCell());
}
template<typename T> ALWAYS_INLINE T retained(T value) { return retain(value), value; }
template<bool isReversed = false> ALWAYS_INLINE void forEachCounting(Values values, const auto& function)
{
    constexpr size_t step = 8;
    auto visit = [&](size_t start, size_t count) ALWAYS_INLINE_LAMBDA {
        for (size_t i = start; i < start + count; ++i) {
            if (JSValue value = values.data()[isReversed ? values.size() - 1 - i : i]; isCounting(value))
                function(value.asCell());
        }
    };
    size_t done = 0;
    for (; done + step <= values.size(); done += step) {
        bool hasCells = false;
        for (JSValue value : std::span<const JSValue, step>(values.data() + (isReversed ? values.size() - step - done : done), step))
            hasCells |= value.isCell();
        hasCells ? visit(done, step) : void();
    }
    visit(done, values.size() - done);
}
void retainMany(Values);
ALWAYS_INLINE void retainAll(Values values) { values.size() < 8 ? void(std::ranges::for_each(values, retain)) : retainMany(values); }
void releaseInOrder(JSValue); // After what has been put aside.
void releaseNow(JSValue);
bool releaseQuietly(JSCell*); // Whether there is something left to settle.
void releaseLater(JSValue);
bool settleQuietly();
size_t countOf(JSCell*);
inline bool isUnique(JSCell* cell) { return lifeOf(cell) == Life::newborn || (lifeOf(cell) == (Life::newborn | Life::isSpecial) && countOf(cell) == 1); }

ALWAYS_INLINE bool countsAndLives(JSCell* cell) { return std::rotr(lifeOf(cell), 1) >= std::rotr(Life::newborn, 1); }
void didReplaceSlow(JSCell* owner, JSValue old, JSValue);
void didAddSlow(JSCell* owner, Values);
void willRemove(JSCell* owner, Values); // The last one first.
ALWAYS_INLINE void didReplace(JSCell* owner, JSValue old, JSValue value) { countsAndLives(owner) ? retain(value), release(old) : didReplaceSlow(owner, old, value); }
ALWAYS_INLINE void didAdd(JSCell* owner, Values values) { countsAndLives(owner) ? retainAll(values) : didAddSlow(owner, values); }
ALWAYS_INLINE void didAdopt(JSCell* owner, JSValue old, JSValue value) { countsAndLives(owner) ? release(old) : (didReplaceSlow(owner, old, value), release(value)); }
ALWAYS_INLINE void FieldOffset::didAdopt(JSCell* owner, JSValue old, JSValue value) { Py::didAdopt(owner, old, value); }
ALWAYS_INLINE void FieldOffset::didReplace(JSCell* owner, JSValue old, JSValue value) { Py::didReplace(owner, old, value); }
ALWAYS_INLINE void FieldOffset::didTake(JSValue value) { noted(value); }
ALWAYS_INLINE void FieldOffset::didInitialize(JSValue value) { retain(value); }
// The fields of the cell that has been allocated last, and has no finalizer.
ALWAYS_INLINE void initialize(auto& field, const auto& value, auto&&... rest)
{
    if constexpr (field.initialize(value); sizeof...(rest))
        initialize(rest...);
    else
        vm().mutatorFence();
}

void forgetReferences(JSCell*);
template<typename T> T* uncounted(T* newCell) { return forgetReferences(newCell), newCell; } // It keeps nothing from dying.
void stopCounting(JSCell*);
void lendClasses(JSCell*); // JavaScript does not ask for the prototypes, which need them.
template<typename T> T* immortal(T* newCell) { return stopCounting(newCell), newCell; }

void lend(JSCell*);
template<typename T> ALWAYS_INLINE T lent(T value) { return JSValue(value).isCell() && JSValue(value) && isPrivate(JSValue(value).asCell()) ? lend(JSValue(value).asCell()) : void(), value; }
void takeBack(JSCell*); // The caller gets the reference.
bool questionUnmarkedLoans(VM&);
Vector<JSCell*> takeBackLoans();

inline ssize unlessStressed(ssize limit) { return ASSERT_ENABLED && Options::stressPythonLifetimes() ? 32 : limit; }
void forgetDeadStorage();
void abandonSlow(PreciseAllocation&);
inline void abandonStorage(const void* storage) { static_cast<const HeapCell*>(storage)->isPreciseAllocation() ? abandonSlow(static_cast<const HeapCell*>(storage)->preciseAllocation()) : void(); } // Its only owner has let go of it.

void watch(JSCell*); // From now on it is worth looking for cycles.
void watchNew(JSCell*);
ssize referenceCount(JSValue);
bool isOperandOfCurrentInstruction(JSValue);
void forEachValueOnStacks(const ScopedLambda<void(JSValue)>& owned, const ScopedLambda<void(std::span<const uintptr_t>, CallFrame* callerIfNative)>& part);

// Between this and the collector.
void visitValues(JSCell*, const ScopedLambda<void(JSValue)>&, bool traverses = false); // As programs see them.
void releaseReferences(JSCell*, const ScopedLambda<bool(JSCell*)>& isConcerned, Vector<JSCell*>& lastReferences);
void declareDead(JSCell*, bool mayBeSeen = false);
void forEachCountedRoot(const ScopedLambda<void(JSCell*)>&, bool includesC = true);
void clearStackBelow(); // So that the frames of native code have no leftovers.
void clearUnusedParts();
bool collectForLackOfFiles();
bool takeBackLoansUntil(const ScopedLambda<bool()>&);
bool holdsWithoutLoans(const auto& condition) { return condition() || takeBackLoansUntil(condition); } // That JavaScript has no more use for.
bool needsFinalizingSlow(JSCell*);
bool hasFinalizer(JSCell*);
void callFinalizer(JSCell*);
void markAsFinalized(JSCell*);
bool needsToBeTold(JSCell*);
void tellOfDeath(JSCell*);
void clearWeakRefs(JSCell*, bool callsCallbacks = true);
void clearProperties(JSObject*, bool onlySlots = false);
void verifyLifetimes();
void verifyLoans();
bool belongsToPython(JSCell*); // JavaScript has to ask for what it refers to. For any thread.
void stressLoans(JSValue, Values);
void auditPool();
FrameLayouts* createFrameLayouts();
void forgetDeadLayouts();
void forgetDeadAllocations();
void measureAfterCollection();

// The cells whose references are counted, and the generations that the gc module speaks of.
struct Owners {
    void add(JSCell*);
    bool contains(JSCell*);
    void addEarly(JSCell*); // Its class must not end up younger.
    void discover(); // What has been allocated since the last time, and is alive.
    int generationOf(JSCell*);
    void promote(int upTo, int generation);
    ssize countYoungContainers();
    void unfreeze();
    void rejuvenate(JSCell*);
    void didBecomeInstance(JSCell*, JSCell* type); // Which does not count this reference, and may be younger.
    void forEach(int upToGeneration, const ScopedLambda<void(JSCell*)>&);
    void forEachRecent(const ScopedLambda<void(JSCell*)>&); // At least what has been added since the last collection.
    void forEachUnmarked(bool isFinal, const ScopedLambda<void(JSCell*)>&);
    void didTouch(MarkedBlock&);
    void restart(int period);
    static constexpr int sinceMarking = 2; // The others: since the generation was emptied.
    struct Block {
        WTF::BitSet<MarkedBlock::atomsPerBlock> cells, generation[2];
        MarkedBlock* block;
        bool isTouched[3];
    };
    Vector<Block> blocks { 1 }; // A block has twice its index, plus one if it is in all lists.
    Vector<unsigned> unused, touched[3];
    struct Fresh {
        MarkedBlock::Handle* block;
        const FreeList* freeList;
        char* next;
    };
    Vector<Fresh> fresh;
    Vector<JSCell*> large;
    Vector<MarkedBlock*> lenders[2]; // Of cells to JavaScript, as far as the next collection is concerned, and from before.
    Vector<JSCell*> largeLoans;
    UncheckedKeyHashMap<std::pair<const void*, EncodedJSValue>, JSCell*> lentMethods; // By the function and the object.
    Vector<JSCell*> lentOnStacks; // Once for each word.
    UncheckedKeyHashMap<JSCell*, Vector<JSCell*>> referentsOfNatives; // While Python waits for the marker.
    UncheckedKeyHashMap<JSCell*, ssize> explainedByNatives;
    std::optional<size_t> postponedAt;
    size_t footprint { SIZE_MAX }, unreportedBytes { 0 };
    uint64_t birthsWhenMeasured { 0 };
    long faultsWhenMeasured { 0 };
    int loansUntilMeasuring { 0 }, stride { 1 };
    bool isToldOfEdges { false }, isClearingLoans { false };
    bool hasChangedClasses { false };
    size_t firstLarge[3] { };
};

// A reference from the runtime.
struct RootOffset {
    static constexpr bool isReference = true;
    static constexpr size_t get() { return 0; }
    static void writeBarrier(JSCell*, JSValue) { }
    static void didReplace(JSCell*, JSValue old, JSValue value) { retain(value), release(old); }
    static void didTake(JSValue value) { noted(value); }
    static void didAdopt(JSCell*, JSValue old, JSValue) { release(old); }
};
template<typename T> using Root = Field<T, RootOffset>;
template<typename T = JSValue> struct Held : Root<T> { // By native code.
    using Root<T>::operator=;
    Held() = default;
    Held(Owned owned) { this->adopt(std::bit_cast<T>(owned.value)); }
    ~Held() { this->clear(); }
};
template<typename Offset> struct SetRootForScope {
    SetRootForScope(Field<JSValue, Offset>& root, JSValue value) : root(root), old(root.exchange(value)) { }
    ~SetRootForScope() { root = old; }
    Field<JSValue, Offset>& root;
    JSValue old;
};

// The references that C has given away before it had them.
struct Debts {
    struct Debt {
        unsigned count;
        bool wasStolen; // Py_INCREF is yet to come. Otherwise, a sequence is going to forget its item.
    };
    UncheckedKeyHashMap<JSCell*, Debt> all;
    unsigned stolenCount { 0 };
    struct Copied {
        Vector<JSCell*> all, fresh; // Only C has run since.
    }* copied { nullptr };
};

struct ThreadLife {
    void forEachCounted(const auto& function)
    {
        for (JSCell* cell : pool ? std::span(pool->cells, pool->size) : std::span<JSCell*>())
            cell ? function(cell) : void();
        for (auto items : { pool ? std::span(pool->firstToRelease, pool->endOfWork) : std::span<uintptr_t>(), postponed.mutableSpan() })
            std::ranges::for_each(items, [&](uintptr_t item) { function(std::bit_cast<JSCell*>(item & ~7ULL)); });
    }
    Pool* pool { nullptr };
    Vector<uintptr_t> postponed; // For lack of stack.
    unsigned finalizingDepth { 0 };
    Debts debts;
    Reentry* reentry { nullptr };
    struct Unwinding* unwinding { nullptr };
    struct Reraising* reraising { nullptr };
    const struct Departure* departure { nullptr };
    struct ArgsBuffer* callWithOddKeywords { nullptr };
    uintptr_t stackOrigin { 0 }, suspendedAt { 0 };
    // The instructions during which something has been allocated, if this is traced.
    struct Site {
        CallFrame* callFrame;
        EncodedJSValue mark;
        uint64_t firstSerialNumber;
        const std::u16string* filename;
        int line;
        const struct Birthplace* origin { nullptr };
    };
    Vector<Site> sites;
    unsigned eraOfSites { 0 };
};

} // namespace JSC::Py
