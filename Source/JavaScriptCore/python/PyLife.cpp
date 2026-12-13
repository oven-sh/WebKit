#include "config.h"
#include "PyReferences.h"

#include "BlockDirectoryInlines.h"
#include "BytecodeLivenessAnalysisInlines.h"
#include "BytecodeStructs.h"
#include "CodeBlockSetInlines.h"
#include "CollectorInlines.h"
#include "DFGCommonData.h"
#include <sys/mman.h>
#include <sys/resource.h>
#include <wtf/MemoryFootprint.h>
#include "MarkedBlockInlines.h"
#include "VMEntryRecord.h"

#undef TRY_OR
#define TRY_OR TRY_KEEPING_OR

namespace JSC::Py {

using Life::dead, Life::full, Life::isSpecial, Life::one;
static ThreadLife& life() { return rt().life; }
static bool isStressed() { return Options::stressPythonLifetimes(); }
static uintptr_t address(const void* pointer) { return std::bit_cast<uintptr_t>(pointer); }

// Owners

NEVER_INLINE void Owners::didTouch(MarkedBlock& block)
{
    uint32_t& index = block.pythonOwners();
    if (!index) {
        index = (unused.isEmpty() ? (blocks.append({ }), blocks.size() - 1) : unused.takeLast()) * 2;
        blocks[index / 2].block = &block;
    }
    for (int period : { 0, 1, sinceMarking })
        std::exchange(blocks[index / 2].isTouched[period], true) ? void() : touched[period].append(index / 2);
    index |= 1;
}

static uint8_t& stateOfLarge(JSCell* cell) { return cell->preciseAllocation().pythonOwner(); } // Twice the generation, plus one.
void Owners::add(JSCell* cell)
{
    if (cell->isPreciseAllocation()) [[unlikely]]
        return stateOfLarge(cell) ? void() : (stateOfLarge(cell) = 1, large.append(cell));
    MarkedBlock& block = cell->markedBlock();
    if (!(block.pythonOwners() & 1)) [[unlikely]]
        didTouch(block);
    blocks.begin()[block.pythonOwners() / 2].cells.set(block.atomNumber(cell));
}

bool Owners::contains(JSCell* cell) { return cell->isPreciseAllocation() ? stateOfLarge(cell) : blocks[cell->markedBlock().pythonOwners() / 2].cells.get(cell->markedBlock().atomNumber(cell)); }
void Owners::addEarly(JSCell* cell)
{
    for (add(cell); cell->structure()->typeInfo().isPythonObject() && (cell = typeOf(cell)) && isCounting(cell);)
        add(cell);
}

void willAllocateIn(MarkedBlock& memory, const FreeList& freeList, bool isResumed)
{
    VM& vm = memory.vm();
    auto* block = &memory.handle();
    TRY_VOID(isJSCellKind(block->cellKind()) && block->subspace() != &vm.heap.stringSpace && block->subspace() != &vm.heap.ropeStringSpace && freeList.cursor());
    auto& fresh = vm.pythonRuntime->owners.fresh;
    if (Owners::Fresh entry { block, &freeList, freeList.cursor() }; !std::exchange(block->isFreshForPython(), true))
        fresh.append(entry);
    else if (!isResumed)
        *std::ranges::find(fresh, block, &Owners::Fresh::block) = entry;
}
#if ASAN_ENABLED
extern "C" int __asan_address_is_poisoned(const volatile void*);
constexpr auto isRedZone = __asan_address_is_poisoned;
#else
static bool isRedZone(void*) { return false; }
#endif
void Owners::discover()
{
    auto& space = vm().heap.objectSpace();
    auto isAlive = [](void* cell) { return !isRedZone(cell) && isCounting(static_cast<JSCell*>(cell)) && lifeOf(static_cast<JSCell*>(cell)) >= one && static_cast<JSCell*>(cell)->type() != CompiledEnvironmentType; };
    fresh.removeAllMatching([&](Fresh& entry) {
        bool isInUse = entry.block->isFreshForPython() = entry.block->isFreeListed();
        char* end = (isInUse ? entry.freeList->cursor() : nullptr) ?: static_cast<char*>(entry.block->end());
        for (size_t size = entry.block->cellSize(); entry.next < end; entry.next += size)
            isAlive(entry.next) && (isInUse || entry.block->isLive(reinterpret_cast<JSCell*>(entry.next))) ? add(reinterpret_cast<JSCell*>(entry.next)) : void();
        return !isInUse;
    });
    for (PreciseAllocation* allocation : space.preciseAllocations().subspan(space.isMarking() ? space.preciseAllocationsOffsetForThisCollection() : space.preciseAllocationsNurseryOffset()))
        isJSCellKind(allocation->attributes().cellKind) && allocation->isNewlyAllocated() && isAlive(allocation->cell()) ? add(static_cast<JSCell*>(allocation->cell())) : void();
}

static bool isOwner(JSCell* cell) { return !isDead(cell); }
static void forEachOwnerIn(MarkedBlock* block, const auto& bits, const auto& function)
{
    bits.forEachSetBit([&](size_t atom) {
        if (auto* cell = std::bit_cast<JSCell*>(address(block) + atom * MarkedBlock::atomSize); isOwner(cell))
            function(cell);
    });
}
static auto cellsUpTo(const Owners::Block& block, int generation)
{
    auto result = block.cells, older = block.generation[1];
    generation == 2 ? older.filter(block.generation[0]) : !generation ? older.merge(block.generation[0]) : void();
    return generation < 3 ? result.exclude(older) : void(), result;
}
static void forEachBlock(const Vector<unsigned>* some, const auto& function) { some ? void(std::ranges::for_each(*some, function)) : void(std::ranges::for_each(std::views::iota(1UZ, rt().owners.blocks.size()), function)); }

int Owners::generationOf(JSCell* cell)
{
    if (cell->isPreciseAllocation())
        return stateOfLarge(cell) / 2;
    auto& bits = blocks[cell->markedBlock().pythonOwners() / 2].generation;
    return bits[0].get(cell->markedBlock().atomNumber(cell)) + 2 * bits[1].get(cell->markedBlock().atomNumber(cell));
}

void Owners::promote(int upTo, int generation)
{
    forEachBlock(upTo < 2 ? &touched[upTo] : nullptr, [&](unsigned index) {
        for (auto cells = cellsUpTo(blocks[index], upTo); int bit : { 0, 1 })
            generation >> bit & 1 ? blocks[index].generation[bit].merge(cells) : blocks[index].generation[bit].exclude(cells);
    });
    for (JSCell* cell : large.subspan(upTo < 2 ? firstLarge[upTo] : 0))
        stateOfLarge(cell) = stateOfLarge(cell) / 2 <= upTo ? generation * 2 + 1 : stateOfLarge(cell);
    restart(0), restart(!!upTo);
}
ssize Owners::countYoungContainers()
{
    discover();
    auto isContainer = [](JSCell* cell) { return cell->isObject() && nativeTypeOf(cell)->has(HaveGC); };
    ssize count = std::ranges::count_if(large.subspan(firstLarge[0]), [&](JSCell* cell) { return stateOfLarge(cell) == 1 && isOwner(cell) && isContainer(cell); });
    touched[0].removeAllMatching([&](unsigned index) {
        auto& entry = blocks[index];
        bool isEmpty = !vm().heap.isObservedByPython;
        cellsUpTo(entry, 0).forEachSetBit([&](size_t atom) {
            if (auto* cell = std::bit_cast<JSCell*>(address(entry.block) + atom * MarkedBlock::atomSize); isOwner(cell))
                isEmpty = false, count += isContainer(cell);
            else
                entry.cells.clear(atom);
        });
        return isEmpty && (entry.isTouched[0] = false, entry.block->pythonOwners() &= ~1, true);
    });
    return count;
}
void Owners::restart(int period)
{
    for (unsigned index : touched[period])
        blocks[index].isTouched[period] = false, blocks[index].block->pythonOwners() &= ~1;
    touched[period].shrink(0);
    firstLarge[period] = large.size();
}

void Owners::didBecomeInstance(JSCell* instance, JSCell* cell)
{
    add(instance), hasChangedClasses = true;
    int generation = std::min(generationOf(instance), 2);
    TRY_VOID(isCounting(cell) && (add(cell), generationOf(cell) < generation));
    if (cell->isPreciseAllocation())
        stateOfLarge(cell) = generation * 2 + 1;
    else {
        for (int bit : { 0, 1 })
            blocks[cell->markedBlock().pythonOwners() / 2].generation[bit].set(cell->markedBlock().atomNumber(cell), generation >> bit & 1);
    }
    didBecomeInstance(cell, typeOf(cell));
}

void Owners::rejuvenate(JSCell* cell)
{
    TRY_VOID(generationOf(cell));
    if (cell->isPreciseAllocation())
        return stateOfLarge(cell) = 1, void(firstLarge[0] = firstLarge[1] = 0);
    for (add(cell); auto& bits : blocks[cell->markedBlock().pythonOwners() / 2].generation)
        bits.clear(cell->markedBlock().atomNumber(cell));
}

void Owners::unfreeze()
{
    for (auto& block : blocks)
        block.generation[0].exclude(block.generation[1]);
    for (JSCell* cell : large)
        stateOfLarge(cell) = std::min<uint8_t>(stateOfLarge(cell), 5);
}

void Owners::forEach(int upTo, const ScopedLambda<void(JSCell*)>& function)
{
    discover();
    forEachBlock(upTo < 2 ? &touched[upTo] : nullptr, [&](unsigned index) { forEachOwnerIn(blocks[index].block, cellsUpTo(blocks[index], upTo), function); });
    for (size_t i = upTo < 2 ? firstLarge[upTo] : 0; i < large.size(); ++i)
        stateOfLarge(large[i]) / 2 <= upTo && isOwner(large[i]) ? function(large[i]) : void();
}

void Owners::forEachRecent(const ScopedLambda<void(JSCell*)>& function)
{
    discover();
    forEachBlock(&touched[0], [&](unsigned index) { forEachOwnerIn(blocks[index].block, blocks[index].cells, function); });
    std::ranges::for_each(large | std::views::filter(isOwner), std::ref(function));
}

void Owners::forEachUnmarked(bool isFinal, const ScopedLambda<void(JSCell*)>& function)
{
    discover();
    bool isEden = vm().heap.collectionScope() == CollectionScope::Eden;
    size_t unusedCount = unused.size();
    forEachBlock(isEden ? &touched[sinceMarking] : nullptr, [&](unsigned index) {
        auto& [cells, generation, block, isTouched] = blocks[index];
        auto unmarked = cells;
        if (!TRY_VOID(block)->areMarksStale(vm().heap.objectSpace().markingVersion()))
            unmarked.exclude(block->marks());
        forEachOwnerIn(block, unmarked, function);
        TRY_VOID(isFinal);
        cells.exclude(unmarked), generation[0].filter(cells), generation[1].filter(cells);
        if (cells.isEmpty())
            unused.append(index);
    });
    size_t first = isEden ? firstLarge[sinceMarking] : 0;
    for (JSCell* cell : large.subspan(first))
        !cell->preciseAllocation().isMarked() && isOwner(cell) ? function(cell) : void();
    TRY_VOID(isFinal);
    large.removeAllMatching([](JSCell* cell) { return !cell->preciseAllocation().isMarked() && !(stateOfLarge(cell) = 0); }, first);
    firstLarge[0] = firstLarge[1] = std::min(firstLarge[1], first);
    restart(sinceMarking);
    for (unsigned index : unused.subspan(unusedCount))
        blocks[index].block->pythonOwners() = 0, blocks[index] = { };
    for (auto& indices : touched)
        indices.removeAllMatching([&](unsigned index) { return !blocks[index].block; });
}

// References

// Slots, from the most derived class, then the attributes that the compiler has seen, then the others.
void findOrder(Structure* structure, PyType* type, Runtime::PropertyOrder& result)
{
    Vector<std::pair<ssize, PropertyOffset>, 16> ranks;
    uint8_t slotCount = 0;
    structure->forEachPropertyConcurrently([&](const auto& entry) {
        ssize rank = 0;
        auto isIn = [&](PyTuple* names) { return std::ranges::any_of(*names, [&](JSValue name) { return ++rank, name.isString() && asStr(name)->tryGetValueImpl() == entry.key(); }); };
        PyType* base = type;
        while (base && !(base->slotNames && isIn(base->slotNames)))
            base = base->base;
        return slotCount += !!base, ranks.append({ base || (type->staticAttributes && isIn(type->staticAttributes)) ? rank : rank + 1, entry.offset() }), true;
    });
    std::ranges::sort(ranks);
    bool isNatural = ranks.size() > std::size(result.offsets) || structure->maxOffset() > UINT8_MAX || ((!slotCount || structure->typeInfo().type() == PyInstanceType) && std::ranges::is_sorted(ranks, { }, &std::pair<ssize, PropertyOffset>::second));
    result = { structure->isDictionary() ? StructureID() : structure->id(), static_cast<uint8_t>(isNatural ? 0 : ranks.size()), slotCount };
    std::ranges::copy(ranks.span().first(result.count) | std::views::values, result.offsets);
}

void visitValues(JSCell* cell, const ScopedLambda<void(JSValue)>& function, bool traverses)
{
    JSValue hidden = isNativeDict(cell) ? asDict(cell)->absentCells.get() : nullptr;
    if (cell->isObject() || isCounting(cell))
        forEachValueIn(cell, [&](JSValue value) { value && value != hidden ? function(value) : void(); }, true, traverses, true);
}

void PyList::visitMoreReferences(ReferenceVisitor& visitor) { std::ranges::for_each(itemsOf(this, visitor.wantsAll) | std::views::reverse, std::ref(visitor)); }

// Counting

constexpr unsigned spillSize = 8;
static size_t indexInFilter(JSCell* cell) { return (address(cell) >> 4) % rt().mayHaveSpilled.size(); }
static bool mayHaveSpilled(JSCell* cell) { return (lifeOf(cell) & isSpecial) && rt().mayHaveSpilled.get(indexInFilter(cell)); }
static NEVER_INLINE void spill(JSCell* cell)
{
    rt().spilledCounts.add(cell, 0).iterator->value += spillSize;
    rt().mayHaveSpilled.set(indexInFilter(cell));
    lifeOf(cell) = (lifeOf(cell) - (spillSize - 1) * one) | isSpecial;
}
static NEVER_INLINE bool refill(JSCell* cell)
{
    auto found = rt().spilledCounts.find(cell);
    TRY(found != rt().spilledCounts.end());
    if (!(found->value -= spillSize))
        rt().spilledCounts.remove(found);
    return lifeOf(cell) += (spillSize - 1) * one;
}
size_t countOf(JSCell* cell) { return lifeOf(cell) / one + (mayHaveSpilled(cell) ? rt().spilledCounts.get(cell) : 0); }
// Unless it is the last reference.
static ALWAYS_INLINE bool decrement(JSCell* cell)
{
    uint8_t& count = lifeOf(cell);
    ASSERT(isCounting(cell) && count >= one);
    return count >= 2 * one ? count -= one : mayHaveSpilled(cell) && refill(cell);
}

static const char* nameOf(JSCell* cell) { return cell->isObject() ? nativeTypeOf(cell)->name() : cell->classInfo()->className.characters(); }
[[noreturn]] static NEVER_INLINE void crash(const char* message)
{
    for (auto** frame = static_cast<void**>(__builtin_frame_address(0)); int i : std::views::iota(0, 14))
        address(frame) > address(&frame) && address(frame) < life().stackOrigin ? dataLogLn(i, " ", RawPointer(std::exchange(frame, static_cast<void**>(*frame))[1])) : void();
    fatalError(message);
}
[[noreturn]] static NEVER_INLINE void usedAfterDeath(JSCell* cell)
{
    dataLogLn("A dead ", nameOf(cell), " is used: ", RawPointer(cell));
    crash("use after death");
}

// A mistake of native code is made up for, as far as nothing has been finalized.
static void revive(JSCell* first)
{
    if (isStressed())
        usedAfterDeath(first);
    lifeOf(first) += one;
    for (Vector<JSCell*, 16> pending { first }; !pending.isEmpty();) {
        rt().owners.addEarly(pending.last());
        forEachReference(pending.takeLast(), [&](JSCell* child) { lifeOf(child) < one ? lifeOf(child) += one, pending.append(child) : retain(child); });
    }
}
void retainSlow(JSCell* cell) { lifeOf(cell) >= full ? spill(cell) : revive(cell); }
void forgetReferences(JSCell* cell) { forEachReference(cell, release), neverCount(cell); }

void stopCounting(JSCell* cell)
{
    TRY_VOID(isCounting(cell));
    if (mayHaveSpilled(cell))
        rt().spilledCounts.remove(cell);
    if (isTypedArrayType(cell->type()))
        exposeView(cell);
    neverCount(cell), rt().owners.addEarly(cell), lendClasses(cell);
}

void didReplaceSlow(JSCell* owner, JSValue old, JSValue value)
{
    TRY_VOID((isCounting(old) || isCounting(value)) && !isDead(owner));
    if (isForeign(owner))
        return void(lent(value));
    rt().owners.addEarly(owner);
    retain(value), release(old);
}
void didAddSlow(JSCell* owner, Values values)
{
    for (JSValue value : values)
        didReplaceSlow(owner, { }, value);
}
void retainMany(Values values) { forEachCounting(values, [](JSCell* cell) ALWAYS_INLINE_LAMBDA { retain(cell); }); }
void willRemove(JSCell* owner, Values values)
{
    if (bool mayGoOn = !hasWork(); !isDead(owner))
        forEachCounting<true>(values, [&](JSCell* cell) ALWAYS_INLINE_LAMBDA { mayGoOn && lifeOf(cell) >= 2 * one ? void(lifeOf(cell) -= one) : (releaseInOrder(cell), void(mayGoOn = !hasWork())); });
}

// Loans

struct Loans {
    WTF::BitSet<MarkedBlock::atomsPerBlock> lent, inQuestion;
    bool isListed[2];
};
static Loans*& loansOf(MarkedBlock& block) { return block.handle().pythonLoans(); }
static bool isArray(JSCell* cell) { return cell->inherits<JSArray>(); }
static bool isInQuestion(JSValue value)
{
    JSCell* cell = TRY(value.isCell() ? value.asCell() : nullptr);
    return cell->isPreciseAllocation() ? cell->preciseAllocation().isInQuestion() : cell->markedBlock().hasCellsInQuestion() && loansOf(cell->markedBlock())->inQuestion.get(cell->markedBlock().atomNumber(cell));
}
static void setSeen(JSCell* cell) { cell->isPreciseAllocation() ? cell->preciseAllocation().isInQuestion() = false : loansOf(cell->markedBlock())->inQuestion.concurrentTestAndClear(cell->markedBlock().atomNumber(cell)); }
static NEVER_INLINE void rememberIfMethod(JSCell* cell)
{
    auto* builtin = static_cast<PyBuiltin*>(cell);
    bool isNative = isBuiltin(cell) && builtin->self && !builtin->module;
    TRY_VOID(isNative || isMethod(cell));
    JSCell*& known = rt().owners.lentMethods.add({ isNative ? builtin->def : std::bit_cast<const void*>(as<PyMethod>(cell)->function.get()), JSValue::encode(isNative ? builtin->self.get() : as<PyMethod>(cell)->self.get()) }, cell).iterator->value;
    known = isLent(known) ? known : cell;
}
static ALWAYS_INLINE void recordLoan(JSCell* cell)
{
    lifeOf(cell) |= Life::isLent;
    if (cell->isPreciseAllocation()) [[unlikely]]
        return rt().owners.largeLoans.append(cell);
    MarkedBlock& block = cell->markedBlock();
    if (!loansOf(block)) [[unlikely]]
        loansOf(block) = static_cast<Loans*>(fastZeroedMalloc(sizeof(Loans)));
    if (!std::exchange(loansOf(block)->isListed[0], true)) [[unlikely]]
        rt().owners.lenders[0].append(&block);
    loansOf(block)->lent.set(block.atomNumber(cell));
}
void lendClasses(JSCell* cell)
{
    auto lendBases = [](PyType* type) { // The prototype may lead to any of them.
        for (JSValue base : type->involvesJS ? type->order() : Values { })
            base != type && isPrivate(base.asCell()) ? retain(base), recordLoan(base.asCell()) : void();
        return type->base.get();
    };
    for (PyType* type = cell->structure()->typeInfo().isPythonObject() ? PyType::of(cell->structure()) ?: lendBases(static_cast<PyType*>(cell)) : nullptr; type && isPrivate(type) && rt().seesJavaScript; type = lendBases(type))
        retain(type), recordLoan(type);
}
static ALWAYS_INLINE void handOver(JSCell* cell)
{
    recordLoan(cell), lendClasses(cell);
    if (cell->type() == PyCallableType)
        rememberIfMethod(cell);
    if (isTypedArrayType(cell->type())) [[unlikely]]
        exposeView(cell);
}
// What is lent may be all that keeps memory of native code.
static NEVER_INLINE void measureFootprint()
{
    auto& owners = rt().owners;
    owners.loansUntilMeasuring = owners.stride = std::min(owners.stride * 2, 16);
    rusage usage;
    TRY_VOID(std::exchange(owners.birthsWhenMeasured, rt().birthCount) != rt().birthCount && !getrusage(RUSAGE_SELF, &usage) && usage.ru_minflt - owners.faultsWhenMeasured >= 4);
    SetForScope preserveErrno(errno, errno);
    size_t size = memoryFootprint(), growth = size - std::min(size, owners.footprint);
    if (owners.faultsWhenMeasured = usage.ru_minflt; growth - 1 < MB)
        return;
    if (owners.footprint = size; growth)
        owners.loansUntilMeasuring = owners.stride = 1, owners.unreportedBytes += growth, rt().requestPendingWork(Runtime::Collection);
}
void lend(JSCell* cell)
{
    rt().reliesOnMarker = true;
    retain(cell), handOver(cell);
    if (--rt().owners.loansUntilMeasuring <= 0) [[unlikely]]
        measureFootprint();
    TRY_VOID(isArray(cell));
    for (Vector<JSCell*, 16> lists { cell }; !lists.isEmpty();) {
        JSObject* list = asObject(lists.takeLast());
        bool keepsItems = isTuple(list);
        if (!keepsItems && rt().attempt == Runtime::Attempt::Running)
            rt().attempt = Runtime::Attempt::ChangedStructure;
        RELEASE_ASSERT(keepsItems || list->butterfly()->vectorLength() <= MAX_STORAGE_VECTOR_LENGTH);
        keepsItems ? exposeTuple(list) : void(lifeOf(list) |= list->inlineTypeFlags() & IsPristine);
        forEachCounting(itemsOf(list), [&](JSCell* item) { !isPrivate(item) ? keepsItems ? void() : release(item) : (keepsItems ? retain(item) : void(), handOver(item), isArray(item) ? lists.append(item) : void()); });
        if (DeferGCForAWhile deferGC(vm()); (global()->isHavingABadTime() || (list->type() == DerivedArrayType && list->needsSlowPutIndexing())) && !hasSlowPutArrayStorage(list->indexingType())) [[unlikely]]
            list->switchToSlowPutArrayStorage(vm());
        if (vm().heap.objectSpace().isMarking())
            vm().writeBarrier(list);
    }
}
bool isHiddenFromJavaScript(JSCell* cell) { return isPrivate(cell) || (isArray(cell) && (lifeOf(cell) & MayOverrideGetCallData) == OverridesGetCallData); }
void takeBack(JSCell* cell)
{
    lifeOf(cell) &= ~(Life::isLent | IsPristine);
    if (!cell->isPreciseAllocation())
        loansOf(cell->markedBlock())->lent.clear(cell->markedBlock().atomNumber(cell));
    if (isArray(cell) && !isTuple(cell))
        retainAll(static_cast<PyList*>(cell)->span());
}

// An eden collection finds all references to what it marks.
bool questionUnmarkedLoans(VM& vm)
{
    bool result = false;
    for (MarkedBlock* block : vm.pythonRuntime->owners.lenders[0]) {
        auto unmarked = loansOf(*block)->lent;
        if (!block->areMarksStale(vm.heap.objectSpace().markingVersion()))
            unmarked.exclude(block->marks());
        loansOf(*block)->inQuestion.merge(unmarked);
        result |= block->hasCellsInQuestion() |= !unmarked.isEmpty();
    }
    for (JSCell* cell : vm.pythonRuntime->owners.largeLoans)
        result |= cell->preciseAllocation().isInQuestion() |= !vm.heap.isMarked(cell);
    return result;
}
bool willStartMarking(VM& vm, CollectionScope scope)
{
    auto& owners = vm.pythonRuntime->owners;
    for (MarkedBlock* block : scope == CollectionScope::Full ? std::exchange(owners.lenders[1], { }) : Vector<MarkedBlock*> { })
        loansOf(*block)->isListed[1] = false, std::exchange(loansOf(*block)->isListed[0], true) ? void() : owners.lenders[0].append(block);
    return owners.isToldOfEdges = questionUnmarkedLoans(vm) || !owners.referentsOfNatives.isEmpty();
}
bool belongsToPython(JSCell* cell)
{
    switch (cell->type()) {
    case CompiledEnvironmentType: return false;
    case PyTupleType: case PyDerivedTupleType: case ArrayType: case DerivedArrayType: return ownsItems(cell) || isDead(cell);
    case StructureType: return static_cast<Structure*>(cell)->typeInfo().isPythonObject();
    case CodeBlockType: return static_cast<CodeBlock*>(cell)->isPython();
    case CellType: return cell->structure()->typeInfo().prohibitsPropertyCaching() || (cell->classInfo() == Exception::info() && cell->perCellBit());
    default: return isCounting(cell) || cell->structureID().decontaminate().decode()->typeInfo().isPythonObject();
    }
}
void didFindEdge(SlotVisitor& visitor, JSCell* from, JSCell* to)
{
    TRY_VOID(isInQuestion(to) && !(from && (belongsToPython(from) ? from->type() != StructureType || static_cast<Structure*>(from)->storedPrototype() != to : isInQuestion(from))));
    if (setSeen(to); isArray(to) && visitor.isMarked(to))
        to->setCellState(CellState::PossiblyGrey), visitor.mutatorMarkStack().append(to), visitor.addToVisitCount(1);
}
void didVisit(SlotVisitor& visitor, const JSCell* cell)
{
    auto& all = TRY_VOID(cell->vm().pythonRuntime)->owners.referentsOfNatives;
    if (auto found = all.find(const_cast<JSCell*>(cell)); found != all.end())
        std::ranges::for_each(found->value, [&](JSCell* child) { visitor.appendUnbarriered(child); });
}
void didScanStacks(VM& vm, std::span<HeapCell*> roots)
{
    auto& owners = vm.pythonRuntime->owners;
    owners.lentOnStacks.shrink(0);
    for (HeapCell* root : owners.isToldOfEdges ? roots : roots.first(0))
        isInQuestion(static_cast<JSCell*>(root)) ? owners.lentOnStacks.append(static_cast<JSCell*>(root)) : void();
}
bool postponesCollection(VM& vm)
{
    auto& owners = vm.pythonRuntime->owners;
    TRY(vm.pythonRuntime->reliesOnMarker && vm.pythonRuntime == currentRuntime && rt().thread && !Departure::current());
    if (!owners.postponedAt)
        owners.postponedAt = vm.heap.totalBytesAllocatedThisCycle(), rt().requestPendingWork(Runtime::Collection);
    return vm.heap.totalBytesAllocatedThisCycle() - *owners.postponedAt < MB;
}
static std::span<const uintptr_t> wordsOfPython(std::span<const uintptr_t> part, CallFrame* caller) { return caller || part.data() + part.size() == std::bit_cast<uintptr_t*>(life().stackOrigin) ? part.first(0) : part; }
// What is not in a frame of Python may belong to JavaScript, or to native code that relies on it.
static void lookAtStacks(const auto& see)
{
    const Departure* departure = rt().thread ? Departure::current() : nullptr;
    SetForScope topCallFrame(vm().topCallFrame, departure ? departure->topCallFrame : nullptr);
    SetForScope topEntryFrame(vm().topEntryFrame, departure ? departure->topEntryFrame : nullptr);
    HashCountedSet<JSCell*> words;
    for (JSCell* cell : rt().owners.lentOnStacks)
        words.add(cell);
    forEachValueOnStacks([](JSValue) { }, [&](std::span<const uintptr_t> part, CallFrame* caller) SUPPRESS_ASAN {
        for (uintptr_t word : wordsOfPython(part, caller))
            word >> 16 && ~word && words.remove(std::bit_cast<JSCell*>(word));
    });
    std::ranges::for_each(words.values(), see);
}
static void lookWhereTheMarkerHasNot(Vector<JSCell*>& unseen)
{
    Vector<JSCell*> lists;
    auto see = [&](JSValue value) { isInQuestion(value) ? setSeen(value.asCell()), isArray(value.asCell()) ? lists.append(value.asCell()) : void() : void(); };
    lookAtStacks(see);
    vm().heap.codeBlockSet().iterateCurrentlyExecuting([&](CodeBlock* codeBlock) {
        TRY_VOID(JITCode::isOptimizingJIT(codeBlock->jitType()) && !codeBlock->isPython());
        std::ranges::for_each(codeBlock->jitCode()->dfgCommon()->m_weakReferences, see, [](auto& cell) { return cell.get(); });
        std::ranges::for_each(codeBlock->constants(), see, [](auto& value) { return value.get(); });
    });
    for (WeakSet* last = nullptr; JSCell* cell : unseen) {
        if (isArray(cell) && !isTuple(cell) && (!static_cast<PyList*>(cell)->isPlain() || (isForeign(cell) && cell->structure() != rt().listStructure)))
            see(cell);
        if (WeakSet* handles = &cell->cellContainer().weakSet(); handles != std::exchange(last, handles))
            handles->forEachBlock([&](WeakBlock& block) { std::ranges::for_each(block.allWeakImpls(), [&](WeakImpl& weak) { weak.state() == WeakImpl::Live ? see(weak.jsValue()) : void(); }); });
    }
    while (!lists.isEmpty()) {
        JSCell* list = lists.takeLast();
        forEachProperty(list, list->structure(), see), std::ranges::for_each(itemsOf(asObject(list)), see);
    }
    unseen.removeAllMatching(std::not_fn(isInQuestion));
}
Vector<JSCell*> takeBackLoans()
{
    auto& owners = rt().owners;
    Vector<JSCell*> result;
    for (MarkedBlock* block : owners.lenders[0]) {
        auto& [lent, inQuestion, isListed] = *loansOf(*block);
        block->areMarksStale(vm().heap.objectSpace().markingVersion()) ? lent.clearAll() : lent.filter(block->marks());
        inQuestion.filter(lent), forEachOwnerIn(block, inQuestion, [&](JSCell* cell) { result.append(cell); });
    }
    owners.largeLoans.removeAllMatching([](JSCell* cell) { return !vm().heap.isMarked(cell) && (setSeen(cell), true); });
    std::ranges::sort(owners.largeLoans), removeRepeatedElements(owners.largeLoans);
    for (JSCell* cell : owners.largeLoans)
        isInQuestion(cell) ? result.append(cell) : void();
    result.removeAllMatching(std::not_fn(isLent));
    result.isEmpty() || (rt().thread && !Departure::current()) ? result.clear() : lookWhereTheMarkerHasNot(result);
    std::ranges::for_each(result, takeBack);
    owners.lentMethods.removeIf([](auto& entry) { return !vm().heap.isMarked(entry.value) || !isLent(entry.value); });
    owners.largeLoans.removeAllMatching([](JSCell* cell) { return setSeen(cell), !isLent(cell); });
    for (MarkedBlock* block : std::exchange(owners.lenders[0], { })) {
        auto& [lent, inQuestion, isListed] = *loansOf(*block);
        inQuestion.clearAll(), isListed[0] = block->hasCellsInQuestion() = false;
        if (!std::exchange(isListed[1], true))
            lent.isEmpty() ? fastFree(std::exchange(loansOf(*block), nullptr)) : owners.lenders[1].append(block);
    }
    return result;
}

// Dying

enum Tag : uintptr_t { Plain, Finalized, Forgotten, tagMask = 7 };
static NEVER_INLINE void makeRoomForWork()
{
    size_t size = pool.endOfWork - pool.firstToRelease;
    pool.firstToRelease = static_cast<uintptr_t*>(fastRealloc(pool.firstToRelease, (size * 2 + 64) * sizeof(uintptr_t)));
    pool.limitOfWork = (pool.endOfWork = pool.firstToRelease + size) + size + 64;
}
static ALWAYS_INLINE void addWork(uintptr_t item)
{
    if (pool.endOfWork == pool.limitOfWork) [[unlikely]]
        makeRoomForWork();
    ++pool.work, *pool.endOfWork++ = item;
}
static ALWAYS_INLINE void putAside(JSCell* cell, Tag tag = Plain) { addWork(address(cell) | tag); }
void releaseSlow(JSCell* cell) { lifeOf(cell) < one ? isStressed() ? usedAfterDeath(cell) : void() : decrement(cell) ? void() : putAside(cell); }
void releaseInOrder(JSValue value) { !isCounting(value) ? void() : hasWork() ? putAside(value.asCell()) : release(value); }

void declareDead(JSCell* cell, bool mayBeSeen)
{
    if (mayHaveSpilled(cell))
        rt().spilledCounts.remove(cell);
    lifeOf(cell) = isStressed() && !mayBeSeen && !rt().owners.isClearingLoans && isPrivate(cell) ? CountsReferences | isSpecial : dead;
}

static size_t muchStorage() { return unlessStressed(256 * KB); }
static void didAbandon(size_t size) { (rt().newlyAbandonedBytes += size) >= muchStorage() ? rt().requestPendingWork(Runtime::Collection) : void(); }
void abandonSlow(PreciseAllocation& storage) { rt().abandoned.append(&storage), didAbandon(storage.cellSize()); }
static ALWAYS_INLINE size_t itemCountIfLarge(JSCell* cell)
{
    JSType type = cell->type();
    size_t count = type == ArrayType ? asObject(cell)->butterfly()->vectorLength() : type == PyTupleType ? asTuple(cell)->size() & -unlessStressed(16384)
        : type == PyDictType || type == PyDerivedDictType ? !asDict(cell)->absentCells * 2UZ << asDict(cell)->table->log2Size : type == PySetType ? as<PySet>(cell)->mask * 2
        : type == Uint8ArrayType && cell->classInfo() == PyByteArray::info() && !as<PyByteArray>(cell)->exports ? (as<PyByteArray>(cell)->byteCount & -unlessStressed(MB)) / 8 : 0;
    return count & -unlessStressed(1024);
}
static void abandonStorageOf(JSCell* cell)
{
    if (cell->type() == ArrayType)
        abandonStorage(asObject(cell)->butterfly()->base(0, 0)), asObject(cell)->setButterfly(vm(), rt().noItems);
    else if (cell->type() == PyTupleType)
        abandonStorage(cell), asTuple(cell)->length = jsNumber(0);
    else if (cell->type() == Uint8ArrayType)
        abandonStorage(as<PyByteArray>(cell)->storage.get()), as<PyByteArray>(cell)->adopt(emptyBytes(), 0);
    else
        isAnyDict(cell) ? asDict(cell)->clear() : as<PySet>(cell)->clear();
}
static void discardPages(PreciseAllocation* storage)
{
    if (isStressed())
        return void(memset(std::bit_cast<char*>(storage->cell()) + sizeof(PyBytes), 0, storage->cellSize() - sizeof(PyBytes)));
    uintptr_t start = roundUpToMultipleOf(pageSize(), address(storage->cell()) + sizeof(PyBytes));
    madvise(std::bit_cast<void*>(start), roundDownToMultipleOf(pageSize(), address(storage->cell()) + storage->cellSize() - start), MADV_DONTNEED);
}
void forgetDeadStorage()
{
    rt().abandoned.removeAllMatching([](auto* storage) { return !storage->isMarked(); }), rt().largeAndDead.removeAllMatching([](JSCell* cell) { return !vm().heap.isMarked(cell); });
    for (auto* storage : std::exchange(rt().leftToCollector, { }))
        storage->isMarked() ? discardPages(storage) : void();
}
// What native code points to is left alone, which makes up for mistakes. The dead may point to an object.
bool isSharedStorage(VM& vm, const void* butterfly) { return vm.pythonRuntime && vm.pythonRuntime->noItems == butterfly; }
NEVER_INLINE void freeAbandonedStorage(VM& vm, bool isBetweenInstructions)
{
    SPILL_REGISTERS();
    uintptr_t top = address(currentStackPointer());
    TRY_VOID(vm.pythonRuntime->newlyAbandonedBytes >= muchStorage() && vm.pythonRuntime == currentRuntime && life().stackOrigin - top < std::max(rt().newlyAbandonedBytes, 256 * KB) && vm.heap.isBetweenCollections());
    size_t size = rt().newlyAbandonedBytes, i = 0;
    for (JSCell* cell : std::exchange(rt().largeAndDead, { }))
        isDead(cell) && itemCountIfLarge(cell) ? abandonStorageOf(cell) : void();
    auto& all = rt().abandoned;
    std::ranges::sort(all);
    Vector<int, 16> users(FillWith { }, all.size(), 0);
    auto count = [&](std::span<const uintptr_t> words, int step) SUPPRESS_ASAN {
        for (uintptr_t word : words) {
            if (size_t next = std::ranges::upper_bound(all, std::bit_cast<PreciseAllocation*>(word)) - all.begin(); next && all[next - 1]->contains(std::bit_cast<void*>(word)))
                users[next - 1] += step;
        }
    };
    forEachThreadState([&](ThreadState& thread) { count({ std::bit_cast<uintptr_t*>(&thread == &rt() ? top : thread.life.reentry ? thread.life.suspendedAt : thread.life.stackOrigin), std::bit_cast<uintptr_t*>(thread.life.stackOrigin) }, 1); });
    if (isBetweenInstructions && users.containsIf(std::identity()))
        forEachValueOnStacks([](JSValue) { }, [&](std::span<const uintptr_t> part, CallFrame* caller) { count(wordsOfPython(part, caller), -1); });
    all.removeAllMatching([&](PreciseAllocation* storage) -> bool {
        auto* cell = static_cast<JSCell*>(storage->cell());
        bool isCell = isJSCellKind(storage->attributes().cellKind);
        TRY(!users[i++] && !(isCell && cell->cellState() == CellState::PossiblyGrey));
        if (vm.heap.isObservedByPython)
            forgetAllocation(cell);
        if (isCell && cell->isObject())
            vm.heap.willSoonCollect(*storage) ? rt().leftToCollector.append(storage) : (vm.heap.didGiveUp(*storage, storage->cellSize() / 8 * 7), discardPages(storage));
        else
            vm.heap.didGiveUp(*storage, storage->cellSize()), isStressed() && memset(static_cast<void*>(cell), 0xb8, storage->cellSize()), vm.heap.objectSpace().destroyPreciseAllocation(*storage);
        return true;
    });
    rt().newlyAbandonedBytes = all.isEmpty() ? 0 : size / 2;
}
static ALWAYS_INLINE void didDie(JSCell* cell)
{
    if (size_t count = itemCountIfLarge(cell)) [[unlikely]]
        rt().largeAndDead.append(cell), didAbandon(count * sizeof(JSValue));
}

static ALWAYS_INLINE bool isUnretained(JSCell* cell) { return rt().unretainedCount && std::ranges::contains(std::span(rt().unretained, rt().unretainedCount), cell); }
static ALWAYS_INLINE bool hasOtherForm(JSCell* cell) { return cell->type() == PyCallableType && (cell->classInfo() == PyForm::info() || (cell->classInfo() == PyFunction::info() && as<PyFunction>(cell)->methodFormIfMade)); }
static ALWAYS_INLINE bool diesPlainly(JSCell* cell) { return lifeOf(cell) == Life::newborn && !needsFinalizing(cell) && !hasOtherForm(cell) && !isUnretained(cell); }

// Once something has to wait, so has all that comes after it.
struct Releaser : ReferenceVisitor {
    Releaser() : ReferenceVisitor { [](ReferenceVisitor& self, JSValue value) { static_cast<Releaser&>(self).releaseLast(value.asCell()); }, false, 2 * one, false, false, true } { }
    ALWAYS_INLINE void release(JSCell* cell) { lifeOf(cell) >= releasesFrom ? void(lifeOf(cell) -= one) : releaseLast(cell); }
    ALWAYS_INLINE void release(JSValue value) { isCounting(value) ? release(value.asCell()) : void(); }
    NEVER_INLINE void releaseLast(JSCell* cell)
    {
        if (!hasToWait() && depth < 32 && diesPlainly(cell))
            lifeOf(cell) = CountsReferences, ++depth, releaseContents(cell), --depth;
        else if (hasToWait() || !mayHaveSpilled(cell) || !refill(cell))
            putAside(cell), releasesFrom = UINT_MAX;
    }
    NEVER_INLINE void releasePropertiesInOrder(JSCell* cell, Structure* structure, bool wantsSlots = true, bool wantsOthers = true)
    {
        auto& order = rt().propertyOrders[(structure->id().bits() >> 7) % std::size(rt().propertyOrders)];
        if (order.structureID != structure->id())
            findOrder(structure, typeOf(cell), order);
        if (auto copy = order; order.count)
            std::for_each(copy.offsets + (wantsSlots ? 0 : copy.slotCount), copy.offsets + (wantsOthers ? copy.count : copy.slotCount), [&](uint8_t offset) { release(asObject(cell)->getDirect(offset)); });
        else if (wantsOthers)
            forEachProperty(cell, structure, [&](JSValue value) { release(value); });
    }
    // The order does not matter if nothing dies.
    ALWAYS_INLINE void releaseProperties(JSCell* cell, Structure* structure)
    {
        auto* slots = reinterpret_cast<JSValue*>(cell) + 2;
        PropertyOffset last = structure->maxOffset(), done = 0;
        if (!last)
            return release(*slots);
        for (; last < firstOutOfLineOffset && done <= last && (!isCounting(slots[done]) || lifeOf(slots[done].asCell()) >= releasesFrom); ++done)
            isCounting(slots[done]) ? void(lifeOf(slots[done].asCell()) -= one) : void();
        if (done <= last)
            std::for_each_n(slots, done, retain), releasePropertiesInOrder(cell, structure);
    }
    ALWAYS_INLINE void releaseContents(JSCell* cell)
    {
        if (cell->cellState() != CellState::DefinitelyWhite)
            ++vm().heap.oldCellsKnownToBeDead;
        JSType type = cell->type();
        if (type == PyInstanceType)
            return releaseProperties(cell, cell->structure());
        if (type == PyTupleType || type == ArrayType)
            forEachCounting<true>(type == ArrayType ? itemsOf(asObject(cell)) : asTuple(cell)->span(), [&](JSCell* item) ALWAYS_INLINE_LAMBDA { release(item); });
        else if (type == PyDictType) {
            if (asDict(cell)->table->sharesKeysWith) [[unlikely]]
                asDict(cell)->releaseBySharedKeys([&](JSValue value) { release(value); });
            for (DictEntry& entry : std::span(asDict(cell)->table->entries(), asDict(cell)->table->entryCount))
                release(entry.key), release(entry.value);
            release(asDict(cell)->absentCells.bits());
        } else if (Structure* structure = cell->structure(); type == CellType || structure->typeInfo().isPythonObject()) {
            auto* info = static_cast<const PyClassInfo*>(structure->classInfoForCells());
            if (structure->maxOffset() != invalidOffset)
                releasePropertiesInOrder(cell, structure, true, !info->visitsProperties);
            info->visitReferences(cell, *this);
        }
        didDie(cell);
    }
    bool hasToWait() { return releasesFrom == UINT_MAX; }
    unsigned depth { 0 };
};
void ReferenceVisitor::properties(JSObject* object)
{
    if (Structure* structure = object->structure(); structure->maxOffset() != invalidOffset)
        releases ? static_cast<Releaser*>(this)->releasePropertiesInOrder(object, structure, false) : forEachProperty(object, structure, std::ref(*this));
}
static NEVER_INLINE void releaseContents(JSCell* cell) { Releaser().releaseContents(cell); }

static bool livesOnInOtherForm(JSCell* cell)
{
    if (auto* form = static_cast<PyForm*>(cell); cell->classInfo() == PyForm::info())
        return form->ownedFunction && form->function->methodFormIfMade == form && (putAside(form->ownedFunction.leak()), true);
    PyForm* form = TRY(cell->classInfo() == PyFunction::info() ? static_cast<PyFunction*>(cell)->ownedForm() : nullptr);
    return decrement(form) && (form->ownedFunction.adopt(static_cast<PyFunction*>(cell)), true);
}

static void runCode(JSCell* cell, Tag next, void (*function)(JSCell*))
{
    size_t room = std::max(address(currentStackPointer()), address(vm().softStackLimit())) - address(vm().softStackLimit());
    if (room < stackMargin && life().finalizingDepth)
        return life().postponed.append(address(cell) | (next - 1));
    noteDeath(PyDrop), putAside(cell, next);
    auto countWork = makeScopeExit([earlier = std::exchange(pool.work, 0)] { pool.work += earlier; });
    SetForScope poolBase(pool.base, pool.size);
    SetForScope topCallFrame(vm().topCallFrame, vm().topCallFrame);
    Reraising reraising(vm().topCallFrame, rt().reraiseLasti >= 0 ? frameLayoutOf(vm().topCallFrame) : nullptr, rt().reraiseLasti);
    SetForScope<ErrorInFlight> inFlight(rt(), ErrorInFlight { });
    ErrorSaver saver;
    auto deferAgain = makeScopeExit([error = retained(rt().deferredError.get())] { rt().deferredError.adopt(error); });
    rt().deferredError.clear();
    ++life().finalizingDepth, function(cell), rt().deferredError.clear();
    clearError(), drainPool(), settle();
    if ((!--life().finalizingDepth || room >= 3 * stackMargin) && !life().postponed.isEmpty())
        std::ranges::for_each(life().postponed | std::views::reverse, addWork), life().postponed.clear();
}

// Fails if code has to run.
template<bool isQuiet> static bool letGo(JSCell* cell, Tag tag)
{
    dataLogLnIf(ASSERT_ENABLED && Options::logPythonLifetimes(), "Releasing ", nameOf(cell), " ", RawPointer(cell), ", tag ", +tag, ", count ", countOf(cell));
    if (tag == Plain && diesPlainly(cell))
        return lifeOf(cell) = CountsReferences, releaseContents(cell), true;
    if (isCounting(cell) && lifeOf(cell) < one) [[unlikely]]
        return releaseSlow(cell), true;
    if (!isCounting(cell) || decrement(cell))
        return tag == Plain || isDead(cell) ? void() : markAsFinalized(cell), true;
    if (isQuiet && rt().unretainedCount && (isUnretained(cell) || (isFunction(cell) && as<PyFunction>(cell)->methodFormIfMade && isUnretained(as<PyFunction>(cell)->methodFormIfMade)))) [[unlikely]]
        return rt().hasMissedReference = true, false;
    if (tag == Plain && cell->type() == PyCallableType && livesOnInOtherForm(cell))
        return true;
    if (tag == Plain && needsFinalizing(cell)) {
        bool finalizes = hasFinalizer(cell) && !hasOwnDeallocator(nativeTypeOf(cell)) && !isOnlyFinalizedInCycles(cell);
        if (isQuiet && (finalizes || needsToBeTold(cell)))
            return false;
        if (finalizes)
            return runCode(cell, Finalized, [](JSCell* cell) { cell->type() == PyGeneratorType ? clearWeakRefs(cell) : void(), callFinalizer(cell); }), true;
        tag = Finalized;
    }
    if (tag == Finalized && needsToBeTold(cell))
        return runCode(cell, Forgotten, tellOfDeath), true;
    tag == Plain ? void(lifeOf(cell) = CountsReferences) : declareDead(cell);
    return releaseContents(cell), true;
}

// The work is a queue, and a stack while it is being done.
template<bool isQuiet> static bool doWork()
{
    auto reverseFrom = [](unsigned first) { std::reverse(pool.endOfWork - (pool.work - first), pool.endOfWork); };
    for (reverseFrom(0); hasWork();) {
        uintptr_t item = *--pool.endOfWork;
        unsigned first = --pool.work;
        if (!letGo<isQuiet>(std::bit_cast<JSCell*>(item & ~tagMask), static_cast<Tag>(item & tagMask)))
            return addWork(item), reverseFrom(0), vm().pythonHasToSettle = true;
        reverseFrom(first);
    }
    return false;
}
bool settleQuietly() { return vm().pythonHasToSettle || doWork<true>(); }
bool releaseQuietly(JSCell* cell) { return vm().pythonHasToSettle || !letGo<true>(cell, Plain) ? putAside(cell), vm().pythonHasToSettle = true : hasWork() && doWork<true>(); }
void releaseLater(JSValue value) { isCounting(value) ? putAside(value.asCell()) : void(), vm().pythonHasToSettle = true; }
void settleSlow()
{
    TRY_VOID(!rt().isOnlyLooking);
    if (rt().attempt != Runtime::Attempt::None)
        return void(settleQuietly());
    vm().pythonHasToSettle = false;
    noteDeath(PyDeath), doWork<false>();
}
void settleFromOutside() { SetForScope(life().departure, nullptr), SetForScope(rt().depthBelowJS, rt().depthBelowJS + 1), SetForScope(rt().unseenCallers, std::max(rt().unseenCallers, Callers::Native)), settleSlow(); }
void releaseNow(JSValue value)
{
    noteDeath(PyDeath);
    if (isCounting(value) && (hasWork() || rt().isOnlyLooking || !letGo<true>(value.asCell(), Plain)))
        putAside(value.asCell());
    settle();
}

void releaseReferences(JSCell* cell, const ScopedLambda<bool(JSCell*)>& isConcerned, Vector<JSCell*>& lastReferences)
{
    forEachReference(cell, [&](JSCell* child) {
        if (isConcerned(child) && !decrement(child))
            lastReferences.append(child);
    });
}

// What native code holds

static NEVER_INLINE void report(const char* kind, unsigned index)
{
    static NeverDestroyed<UncheckedKeyHashSet<String>> seen;
    StringPrintStream line;
    line.print(kind, " ", RawPointer(pool.cells[pool.capacity + index]));
    for (auto** frame = static_cast<void**>(__builtin_frame_address(0)); int i : std::views::iota(0, 9))
        address(frame) > address(&frame) && address(frame) < (address(vm().topCallFrame) ?: life().stackOrigin) ? line.print(i ? " " : " in ", RawPointer(std::exchange(frame, static_cast<void**>(*frame))[1])) : void();
    if (FILE* file = seen->add(line.toString().isolatedCopy()).isNewEntry ? fopen(byteCast<char>(Options::auditPythonLifetimes()), "a") : nullptr)
        fprintf(file, "%s of %s\n", byteCast<char>(line.toString().utf8().data()), pool.cells[index] ? nameOf(pool.cells[index]) : ""), fclose(file);
}
NEVER_INLINE void auditPool()
{
    SPILL_REGISTERS();
    SetForScope preserveErrno(errno, errno);
    CallFrame* top = vm().topCallFrame;
    uintptr_t end = address(top) > address(&top) ? address(top->addressOfArgumentsStart() + top->argumentCount()) : life().stackOrigin;
    std::span words { std::bit_cast<uintptr_t*>(&top), std::bit_cast<uintptr_t*>(std::min(end, address(life().reentry) ?: end)) };
    std::span held { pool.cells + pool.base, pool.cells + pool.size };
    for (JSCell*& cell : held.last(std::min<size_t>(held.size(), 64))) {
        if (cell && isCounting(cell) && std::ranges::none_of(words, [&](uintptr_t word) { return word - address(cell) < cell->cellSize(); }))
            report(std::ranges::count(held, cell) == static_cast<ssize>(countOf(cell)) ? "last" : "more", &cell - pool.cells);
    }
}

constinit thread_local Pool pool { };
NEVER_INLINE void makeRoomInPool()
{
    pool.cells = static_cast<JSCell**>(fastRealloc(pool.cells, (pool.capacity = pool.capacity * 2 + 256) * sizeof(JSCell*) * (1 + ASSERT_ENABLED)));
    std::copy_n(pool.cells + pool.size, pool.size * ASSERT_ENABLED, pool.cells + pool.capacity);
}
void shrinkPool(unsigned size)
{
    if (ASSERT_ENABLED && Options::auditPythonLifetimes() && pool.size - size > 300)
        report("many", pool.size - 10);
    while (pool.size > size) {
        if (JSCell* cell = pool.cells[--pool.size]; !cell || !isCounting(cell)) { }
        else if (bool waits = hasWork() || rt().isOnlyLooking; !waits && lifeOf(cell) >= 2 * one)
            lifeOf(cell) -= one;
        else if (waits || !letGo<true>(cell, Plain))
            putAside(cell);
    }
}
void shrinkPool(unsigned size, JSValue kept) { noteOwned(extractFromPool(kept, size)); }
void PoolMark::resetFromStartSlow() { std::ranges::for_each(pool.cells + size, pool.cells + std::exchange(pool.size, size), releaseInOrder); }
void forget(JSValue value)
{
    for (JSCell*& cell : std::span(pool.cells + pool.base, pool.cells + pool.size))
        value == cell ? releaseInOrder(std::exchange(cell, nullptr)) : void();
}
void forgetOnce(JSValue value)
{
    auto cells = std::span(pool.cells + pool.base, pool.cells + pool.size) | std::views::reverse;
    if (auto found = std::ranges::find(cells, value); found != cells.end())
        releaseInOrder(std::exchange(*found, nullptr));
}
NEVER_INLINE void reenter(const ScopedLambda<void()>& function)
{
    SPILL_REGISTERS();
    Reentry reentry;
    function();
}

// What frames hold

using MapSite = std::pair<uint32_t, uint32_t>;
static std::span<const MapSite> mapSitesOf(auto* codeBlock)
{
    auto* table = reinterpret_cast<const uint32_t*>(LinkedCode::table(codeBlock, LinkedCode::Temporaries)->data());
    return { reinterpret_cast<const MapSite*>(table + 2), *table };
}
static TemporaryMap mapAt(std::span<const MapSite> sites, const MapSite& site) { return { reinterpret_cast<const int16_t*>(std::to_address(sites.end())) + site.second }; }
TemporaryMap TemporaryMap::at(UnlinkedCodeBlock* codeBlock, unsigned offset)
{
    auto sites = mapSitesOf(codeBlock);
    return mapAt(sites, std::ranges::upper_bound(sites, offset, { }, &MapSite::first)[-1]);
}
int32_t TemporaryMap::ownedParameters(UnlinkedCodeBlock* codeBlock) { return reinterpret_cast<const int32_t*>(mapSitesOf(codeBlock).data())[-1]; }
unsigned TemporaryMap::maxCount(const CodeBlock* codeBlock) { return std::ranges::max(mapSitesOf(codeBlock) | std::views::transform([&](auto& site) { return mapAt(mapSitesOf(codeBlock), site).count(); })); }

bool TemporaryMap::isNeededBy(OpcodeID opcode)
{
    switch (opcode) {
    case op_enter: case op_mov: case op_ret: case op_catch: case op_jmp: case op_jtrue: case op_jfalse: case op_jless: case op_jneq_ptr: case op_jundefined_or_null: case op_jnundefined_or_null: case op_switch_imm: case op_not:
    case op_is_empty: case op_is_object: case op_is_cell_with_type: case op_get_internal_field: case op_put_internal_field: case op_unreachable: case op_py_profile: case op_py_copy: case op_py_get_field: case op_py_own: case op_py_jcounts:
        return false;
    default:
        return true;
    }
}
void forEachTemporary(const CodeBlock* codeBlock, unsigned offset, const ScopedLambda<void(VirtualRegister)>& function)
{
    TRY_VOID(TemporaryMap::isNeededBy(codeBlock->instructions().at(offset)->opcodeID()));
    for (auto map = TemporaryMap::at(codeBlock, BytecodeIndex(offset)); int i : std::views::iota(0, map.count()))
        function(map.registerAt(i, codeBlock));
}

void forEachOwnedArgument(CallFrame* callFrame, const ScopedLambda<void(JSValue)>& function)
{
    Ownership owned = ownershipOf(callFrame);
    for (int i = callFrame->argumentCount() - 1; i--;)
        owned.hasArgument(i) ? function(callFrame->uncheckedArgument(i + 1)) : void();
    owned.bits & Ownership::This ? function(callFrame->thisValue()) : void();
    owned.bits & Ownership::Callee ? function(callFrame->guaranteedJSValueCallee()) : void();
}
void releaseArguments(CallFrame* callFrame) { forEachOwnedArgument(callFrame, [](JSValue value) { releaseInOrder(value); }), callFrame->setArgument(0, jsNumber(0)); }

void willNotEnter(CallFrame* callFrame) { as<PyCallee>(callFrame->jsCallee())->function ? releaseArguments(callFrame) : releaseInOrder(callFrame->uncheckedArgument(0)); }

Ownership FrameLayout::ownershipIn(CallFrame* callFrame) const
{
    return { (firstArgument.recover(callFrame).asInt32() & ~(form == Form::Construct ? Ownership::This : 0)) | (map.has(TemporaryMap::IsPrologue) ? 0 : TemporaryMap::ownedParameters(codeBlock->unlinkedCodeBlock())) };
}
void FrameLayout::forEachOwnedVariable(CallFrame* callFrame, const ScopedLambda<void(JSValue)>& function) const
{
    if (isEntry)
        return form == Form::Resume ? function(callFrame->uncheckedArgument(0)) : forEachOwnedArgument(callFrame, function);
    TRY_VOID(form != Form::Resume && !map.has(TemporaryMap::HasReturned));
    Ownership owned = ownershipIn(callFrame);
    bool hasSelf = code->argCount && (form == Form::Method || form == Form::Construct);
    for (int slot = variableCount; slot-- > hasSelf;)
        slot >= code->parameterCount() || owned.hasArgument(slot - hasSelf) ? function(places[slot].in(callFrame)) : void();
    owned.bits & Ownership::This ? function(thisValue.in(callFrame)) : void();
    owned.bits & Ownership::Callee ? function(callee.in(callFrame)) : void();
}

bool leave(int localCount, int ownedArguments)
{
    CallFrame* callFrame = vm().topCallFrame;
    VirtualRegister spared = callFrame->codeBlock()->instructions().at(callFrame->bytecodeIndex())->as<OpPyLeave>().m_spared;
    leaveFrame();
    for (VirtualRegister reg = callFrame->codeBlock()->scopeRegister() - localCount; localCount--; reg += 1)
        reg == spared ? void() : releaseInOrder(callFrame->uncheckedR(reg).jsValue());
    if (ownedArguments)
        callFrame->setArgumentCountIncludingThis(callFrame->codeBlock()->numParameters()), callFrame->setArgument(0, jsNumber(ownedArguments)), releaseArguments(callFrame);
    return true;
}

static uintptr_t bottomOf(CallFrame* callFrame)
{
    CodeBlock* codeBlock = callFrame->codeBlock();
    if (!codeBlock || (!callFrame->callSiteAsRawBits() && !isOptimized(callFrame)))
        return address(callFrame);
    return !isOptimized(callFrame) && runsStaticCode(callFrame) ? address(callFrame) - staticFunctionOf(codeBlock)->frameSize : address(callFrame->registers() + codeBlock->stackPointerOffset());
}

Exception* exceptionOf(PyThread*);
void forEachValueOnStacks(const ScopedLambda<void(JSValue)>& visit, const ScopedLambda<void(std::span<const uintptr_t>, CallFrame*)>& visitPart)
{
    inEachThread([&](PyThread* thread) {
        uintptr_t low = vm().heap.worldIsStopped() ? 0 : thread == rt().thread ? address(&thread) : address(life().reentry) ?: life().stackOrigin;
        auto advance = [&](uintptr_t high, CallFrame* caller) { low < high ? visitPart(std::span { std::bit_cast<uintptr_t*>(std::exchange(low, high)), std::bit_cast<uintptr_t*>(high) }, caller) : void(); };
        if (Exception* exception = exceptionOf(thread); exception && exception->perCellBit())
            visit(exception->value());
        EntryFrame* entryFrame = vm().topEntryFrame;
        Unwinding* unwinding = life().unwinding;
        for (CallFrame *callFrame = readableFrom(vm().topCallFrame, entryFrame), *callee = nullptr; callFrame; callFrame = callerOf(callee = callFrame, entryFrame)) {
            if (!isPython(callFrame)) {
                if (!callFrame->isNativeCalleeFrame() && !callFrame->codeBlock() && callFrame->callerFrameOrEntryFrame() != entryFrame && isPython(callFrame->callerFrame()))
                    forEachOwnedArgument(callFrame, visit);
                continue;
            }
            BytecodeIndex index = frameLayoutOf(callFrame)->origin.bytecodeIndex();
            OpcodeID opcode = frameLayoutOf(callFrame)->codeBlock->instructions().at(index)->opcodeID();
            CallFrame* unlessExact = opcode == op_py_build || (opcode == op_py_leave && isOptimized(callFrame) && !index.checkpoint()) ? callFrame : nullptr;
            auto& saved = *callFrame->codeBlock()->jitCode()->calleeSaveRegisters();
            uintptr_t firstSaved = address(callFrame) + (saved.registerCount() ? saved.at(0).offset() : 0);
            advance(std::max(bottomOf(callFrame), address(callee)), callFrame), advance(firstSaved, unlessExact);
            advance(firstSaved + saved.sizeOfAreaInBytes(), callFrame), advance(address(callFrame->addressOfArgumentsStart() + callFrame->argumentCount()), unlessExact);
            for (const FrameLayout* layout = frameLayoutOf(callFrame); layout; layout = layout->caller.get()) {
                bool isUnwound = unwinding && unwinding->callFrame == callFrame && unwinding->layout->origin == layout->origin;
                for (auto& place : isUnwound ? std::exchange(unwinding, unwinding->previous)->temporaries : layout->temporaries())
                    visit(place.in(callFrame));
                layout->forEachOwnedVariable(callFrame, visit);
            }
            if (const FrameLayout* layout = frameLayoutOf(callFrame); !layout->isEntry)
                visit(monitoredCall(callFrame));
            if (const FrameLayout* layout = frameLayoutOf(callFrame); callee && layout->frameOfCallee && completesSpecialCall(callee))
                std::ranges::for_each(layout->places.subspan(layout->variableCount + layout->map.survivorCount()), [&](auto& place) { visit(place.in(callFrame)); });
        }
        advance(life().stackOrigin, nullptr);
    });
}

NEVER_INLINE void clearStackBelow()
{
    TRY_VOID(rt().reliesOnMarker);
    uint8_t below[4 * KB] { };
    asm volatile("" :: "r"(below) : "memory");
}
NEVER_INLINE void clearUnusedParts()
{
    TRY_VOID(rt().reliesOnMarker);
    EntryFrame* entryFrame = vm().topEntryFrame;
    bool mayBeThrowing = rt().unwindingDepth || vm().topJSPIContext;
    vm().forEachDebugger([&](Debugger&) { mayBeThrowing = true; });
    for (EntryFrame* entry = entryFrame; entry && !mayBeThrowing; entry = vmEntryRecord(entry)->prevTopEntryFrame())
        mayBeCompiled(entry) || std::ranges::fill(vmEntryRecord(entry)->calleeSaveRegistersBuffer, 0);
    for (CallFrame *callFrame = readableFrom(vm().topCallFrame, entryFrame), *callee = nullptr; callFrame; callFrame = callerOf(callee = callFrame, entryFrame)) {
        CodeBlock* codeBlock = TRY_OR(continue, callee && isPython(callFrame) && !isOptimized(callFrame) && !isInstrumented(callFrame->codeBlock()) && callFrame->currentVPC()->is<OpCall>() ? callFrame->codeBlock() : nullptr);
        auto live = codeBlock->livenessAnalysis().getLivenessInfoAtInstruction(codeBlock, callFrame->bytecodeIndex());
        auto call = callFrame->currentVPC()->as<OpCall>();
        unsigned firstArgument = call.m_argv - call.m_argc - CallFrame::headerSizeInRegisters;
        bool hasOwnArea = runsStaticCode(callFrame) && address(callee) + sizeof(CallerFrameAndPC) == bottomOf(callFrame);
        Register* end = callee->registers() + CallFrame::headerSizeInRegisters + std::max<size_t>(callee->argumentCountIncludingThis(), isPython(callee) ? callee->codeBlock()->numParameters() : 0);
        for (unsigned local = codeBlock->numVars(); local < (hasOwnArea ? codeBlock->numCalleeLocals() : firstArgument); ++local)
            (local < firstArgument && live[local]) || &callFrame->uncheckedR(virtualRegisterForLocal(local)) < end ? void() : void(callFrame->uncheckedR(virtualRegisterForLocal(local)) = JSValue());
        if (hasOwnArea && !isPython(callee))
            std::fill(end, std::max(end, callee->registers() + CallFrame::headerSizeInRegisters + guaranteedArgumentCountIncludingThis), JSValue());
    }
    clearStackBelow();
}

ssize referenceCount(JSValue value)
{
    ssize count = 0;
    if (isCounting(value) && !isTypeCell(value)) {
        for (auto info = frameInfoAt(); info; info = info->caller())
            count += info->form == Form::Construct && info->slot(0) == value;
        PyForm* form = isFunction(value) ? as<PyFunction>(value)->methodFormIfMade.get() : nullptr;
        return count + countOf(value.asCell()) + (form ? countOf(form) - 1 : 0);
    }
    UncheckedKeyHashSet<JSCell*> constants;
    auto visit = [&](this auto& self, JSValue other) -> void {
        count += other == value;
        if (other && other.isObject() && lifeOf(other.asCell()) == inlineFlagsOfPythonObjects && (isTuple(other) || isAnySet(other) || isSlice(other)) && constants.add(other.asCell()).isNewEntry)
            visitValues(other.asCell(), [&](JSValue item) { self(item); });
    };
    rt().owners.forEach(3, [&](JSCell* cell) { count += cell->isObject() && nativeTypeOf(cell) == value, visitValues(cell, [&](JSValue item) { visit(item); }); });
    std::ranges::for_each(rt().roots(), visit);
    forEachThreadState([&](ThreadState& thread) { std::ranges::for_each(thread.threadRoots(), visit); });
    forEachValueOnStacks([&](JSValue item) { visit(item); }, [](std::span<const uintptr_t>, CallFrame*) { });
    return count + (value.isCell() ? countFromC(value.asCell()) : 0) - (isTypeCell(value) ? 1 + !!asType(value)->instancesToDeallocate : 0);
}

bool isOperandOfCurrentInstruction(JSValue value)
{
    bool result = false;
    CallFrame* callFrame = TRY(vm().topJSCallFrame());
    if (isPython(callFrame))
        return std::ranges::any_of(frameLayoutOf(callFrame)->temporaries(), [&](auto& place) { return place.in(callFrame) == value; });
    return !callFrame->codeBlock() && !mayBeCompiled() && isCalledByPython(callFrame) && isPython(callFrame->callerFrame()) && (forEachOwnedArgument(callFrame, [&](JSValue argument) { result |= argument == value; }), result);
}

void stressLoans(JSValue thisValue, Values args)
{
    static unsigned count;
    auto lendOne = [](JSValue value) { value && value.isObject() && value.asCell()->classInfo() != PyForm::info() && lent(value); };
    auto lendAll = [&](JSValue value) { isCounting(value) && count % 2 ? forEachReference(value.asCell(), lendOne) : lendOne(value); };
    lendAll(thisValue), std::ranges::for_each(args, lendAll);
    if (count % 3 == 0)
        forEachValueOnStacks([&](JSValue value) { lendAll(value); }, [](std::span<const uintptr_t>, CallFrame*) { });
    TRY_VOID(!(++count % Options::stressPythonLoans()) && !vm().heap.isDeferred());
    Departure(), vm().heap.collectSync(count / Options::stressPythonLoans() % 4 ? CollectionScope::Eden : CollectionScope::Full);
    verifyLifetimes(), verifyLoans();
}

// Too many references are fine if native code may have them.
NEVER_INLINE void verifyLifetimes()
{
    SPILL_REGISTERS();
    UncheckedKeyHashMap<JSCell*, ssize> missing;
    auto explain = [&](JSCell* cell) { isCounting(cell) ? void(--missing.add(cell, countOf(cell)).iterator->value) : void(); };
    rt().owners.forEach(3, [&](JSCell* cell) {
        if (isCounting(cell))
            missing.add(cell, countOf(cell)).iterator->value -= isLent(cell);
        forEachReference(cell, explain);
    });
    forEachCountedRoot(explain);
    UncheckedKeyHashSet<uintptr_t> words;
    forEachValueOnStacks([&](JSValue value) { isCounting(value) ? explain(value.asCell()) : void(); }, [&](std::span<const uintptr_t> part, CallFrame* caller) SUPPRESS_ASAN {
        for (uintptr_t word : caller || part.data() + part.size() == std::bit_cast<uintptr_t*>(life().stackOrigin) ? part : part.first(0))
            word >> 16 && ~word && words.add(word);
    });
    for (MarkedVectorBase* buffer : vm().heap.markListSet()) {
        for (JSValue value : spanOf(*static_cast<MarkedArgumentBuffer*>(buffer)))
            isCounting(value) && words.add(address(value.asCell()));
    }
    bool isWrong = false;
    for (auto [cell, count] : missing) {
        if (!count || (count > 0 && words.contains(address(cell))))
            continue;
        isWrong = true;
        dataLog("The count of the ", nameOf(cell), " at ", RawPointer(cell), " is ", countOf(cell), " instead of ", countOf(cell) - count, ". Owners:");
        rt().owners.forEach(3, [&](JSCell* owner) { forEachReference(owner, [&](JSCell* child) { dataLogIf(child == cell, " ", nameOf(owner), " ", RawPointer(owner)); }); });
        dataLogLn();
    }
    if (isWrong)
        crash("wrong reference counts");
}

} // namespace JSC::Py
