#include "config.h"
#include "PyCAPI.h"

#include "AbstractSlotVisitorInlines.h"
#include "AddressSpaceBudget.h"
#include "BlockDirectoryInlines.h"
#include "HeapIterationScope.h"
#include "MarkedBlockInlines.h"
#include "MarkedSpaceInlines.h"
#include "PyReferences.h"
#include <map>
#include <set>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#if USE(MIMALLOC)
#include <bmalloc/bmalloc.h>
#include <bmalloc/mimalloc.h>
#endif
#include <wtf/RecursiveLockAdapter.h>

#if ASAN_ENABLED
#include <sanitizer/allocator_interface.h>
#endif

namespace JSC::Py {

// Tracing. The collector frees cells long after their deaths, so what is in use has to be measured.

struct Birthplace {
    auto operator<=>(const Birthplace&) const = default;
    std::vector<std::pair<const std::u16string*, int>> frames;
    unsigned depth;
};
struct Block {
    size_t size;
    const Birthplace* origin;
};
struct TracedCell : Block {
    uint64_t serialNumber;
    enum { Unreached, MayBeInUse, InUse } state;
    bool isOfEngine;
};
struct Tracer {
    void didGrow() { peak = std::max(peak, cellBytes + blockBytes); }
    RecursiveLock lock;
    Runtime* runtime { nullptr };
    unsigned frameLimit { 1 }, era { 1 };
    std::set<std::u16string> filenames;
    std::set<Birthplace> origins;
    std::map<std::pair<unsigned, uintptr_t>, Block> blocks;
    UncheckedKeyHashMap<HeapCell*, TracedCell> cells;
    std::set<HeapCell*> largeCells;
    UncheckedKeyHashSet<JSCell*> changed; // What is not traced, and may refer to what is.
    size_t cellBytes { 0 }, blockBytes { 0 }, peak { 0 }, unmeasuredBytes { 0 }, tolerance { 0 };
    uint64_t count { 0 }, measuredCount { 0 };
    bool isPaused { false };
};
static Tracer& tracer()
{
    static NeverDestroyed<Tracer> result;
    return hasSeveralInterpreters && currentRuntime && rt().root->tracerOfWorker ? *rt().root->tracerOfWorker : result.get();
}
std::shared_ptr<Tracer> newTracer() { return std::make_shared<Tracer>(); }
bool isTracingAllocations() { return tracer().runtime == currentRuntime; }

static const Birthplace* unknownOrigin() { return &*tracer().origins.insert({ { { &*tracer().filenames.insert(u"<unknown>").first, 0 } }, 1 }).first; }
static const Birthplace* currentOrigin()
{
    auto& state = tracer();
    auto& sites = rt().life.sites;
    if (std::exchange(rt().life.eraOfSites, state.era) != state.era)
        sites.shrink(0);
    Vector<ThreadLife::Site, 8> added;
    auto frame = firstFrom(vm().topCallFrame, vm().topEntryFrame, false);
    for (; frame; frame = frame->caller()) {
        while (!sites.isEmpty() && sites.last().callFrame < frame->callFrame)
            sites.removeLast();
        auto [old, mark] = markInstruction(frame->callFrame);
        if (mark && !sites.isEmpty() && sites.last().callFrame == frame->callFrame && sites.last().mark == old)
            break;
        auto name = view(asStr(frame->code->filename)).upconvertedCharacters();
        added.append({ frame->callFrame, mark, state.count, &*state.filenames.emplace(name.span().begin(), name.span().end()).first, std::max(frame->code->lineAt(frame->lasti), 0) });
    }
    if (!frame)
        sites.shrink(0);
    sites.appendRange(added.rbegin(), added.rend());
    if (sites.isEmpty())
        return unknownOrigin();
    if (!sites.last().origin) {
        Birthplace origin { { }, std::min<unsigned>(sites.size(), UINT16_MAX) };
        for (auto& site : sites | std::views::reverse | std::views::take(state.frameLimit))
            origin.frames.push_back({ site.filename, site.line });
        sites.last().origin = &*state.origins.insert(WTF::move(origin)).first;
    }
    return sites.last().origin;
}
static thread_local std::pair<const Birthplace*, unsigned> originOfSuspendedThread;
void rememberOriginOfThread()
{
    Locker locker { tracer().lock };
    originOfSuspendedThread = { currentOrigin(), tracer().era };
}

static bool isData(JSCell* cell)
{
    JSType type = cell->type();
    return type == CellType ? isCounting(cell) || cell->classInfo() == ValueArray::info() : type == StringType || type == HeapBigIntType || type == JSCellButterflyType || type == GetterSetterType || (cell->isObject() && cell->classInfo() != PyForm::info());
}
static size_t sizeOfCell(HeapCell* heapCell)
{
    auto* cell = static_cast<JSCell*>(heapCell);
    if (!isJSCellKind(heapCell->cellKind()) || !cell->structureID())
        return heapCell->cellSize();
    if (StringImpl* impl = cell->isString() ? asStr(cell)->tryGetValueImpl() : nullptr)
        return impl->is8Bit() ? (impl->containsOnlyASCII() ? 41 : 57) + impl->length() : 58 + 2 * impl->length();
    return !isData(cell) ? 0 : cell->classInfo() == PyBytes::info() ? 33 + as<PyBytes>(cell)->size() : cell->cellSize();
}

struct Explorer final : AbstractSlotVisitor {
    Explorer(auto& isNew) : AbstractSlotVisitor(Py::vm().heap.collector(), "Explorer"_s, opaqueRoots), isNew(isNew) { setIgnoreNewOpaqueRoots(true); }
    void appendUnbarriered(JSCell* cell) final { ++cost, cell && isNew(cell) ? pending.append(cell) : void(); }
    void appendHiddenUnbarriered(JSCell* cell) final { appendUnbarriered(cell); }
    void markAuxiliary(const void* base) final { isNew(static_cast<HeapCell*>(const_cast<void*>(base))); }
    void reportExtraMemoryVisited(size_t size) final { extraBytes += size; }
#if ENABLE(RESOURCE_USAGE)
    void reportExternalMemoryVisited(size_t) final { }
#endif
    void append(const ConservativeRoots&) final { }
    bool isFirstVisit() const final { return false; }
    bool isMarked(const void*) const final { return false; }
    bool isMarked(MarkedBlock&, HeapCell*) const final { return false; }
    bool isMarked(PreciseAllocation&, HeapCell*) const final { return false; }
    bool mutatorsAreStopped() const final { return true; }
    void didRace(const VisitRaceKey&) final { }
    void visitAsConstraint(const JSCell*) final { }
    void addParallelConstraintTask(RefPtr<SharedTask<void(AbstractSlotVisitor&)>>) final { }
    void addParallelConstraintTask(RefPtr<SharedTask<void(SlotVisitor&)>>) final { }
    void reach(HeapCell* cell) { isJSCellKind(cell->cellKind()) ? appendUnbarriered(static_cast<JSCell*>(cell)) : markAuxiliary(cell); }
    size_t visit(JSCell* cell) { return extraBytes = 0, cell->structureID() && isData(cell) && !isDead(cell) ? cell->methodTable()->visitChildren(cell, *this) : void(), extraBytes; }
    void visitRoots(const ScopedLambda<void(std::span<const uintptr_t>, CallFrame*)>& nativeStack)
    {
        rt().visit<AbstractSlotVisitor>(*this);
        Py::vm().heap.forEachProtectedCell([&](JSCell* cell) { appendUnbarriered(cell); });
        for (MarkedVectorBase* buffer : Py::vm().heap.markListSet())
            std::ranges::for_each(spanOf(*static_cast<MarkedArgumentBuffer*>(buffer)), [&](JSValue value) { AbstractSlotVisitor::appendUnbarriered(value); });
        appendUnbarriered(Py::vm().exceptionForInspection() ? currentError() : nullptr);
        forEachValueOnStacks([&](JSValue value) { AbstractSlotVisitor::appendUnbarriered(value); }, nativeStack);
    }
    ConcurrentPtrHashSet opaqueRoots;
    ScopedLambda<bool(HeapCell*)> isNew;
    Vector<JSCell*> pending;
    size_t cost { 0 }, extraBytes { 0 };
};

// After a collection.
void verifyLoans()
{
    JSCell* from;
    auto check = [&](HeapCell* heapCell) -> bool {
        auto* to = static_cast<JSCell*>(TRY(isJSCellKind(heapCell->cellKind()) ? heapCell : nullptr));
        if (to = (to->isObject() ? ownerOfPrototype(asObject(to)) : nullptr) ?: to; to->type() != CompiledEnvironmentType && isPrivate(to) && !(to->isObject() && to->classInfo() == PyForm::info()))
            dataLogLn("The ", from->classInfo()->className, " at ", RawPointer(from), " refers to the ", to->classInfo()->className, " at ", RawPointer(to)), fatalError("JavaScript has got what has not been lent");
        return false;
    };
    Explorer explorer(check);
    HeapIterationScope scope(vm().heap);
    vm().heap.objectSpace().forEachLiveCell(scope, [&](HeapCell* cell, HeapCell::Kind kind) {
        from = static_cast<JSCell*>(cell);
        TRY_OR(return IterationStatus::Continue, isJSCellKind(kind) && from->isObject() && !isPrivate(ownerOfPrototype(asObject(from)) ?: from) && !isDead(ownerOfPrototype(asObject(from)) ?: from));
        if (JSObject* prototype = asObject(from)->getPrototypeDirect().getObject())
            check(prototype);
        if (!belongsToPython(from))
            isForeign(from) ? from->methodTable()->visitChildren(from, explorer) : void(std::ranges::for_each(itemsOf(asObject(from)), [&](JSValue item) { item && item.isCell() && check(item.asCell()); }));
        return IterationStatus::Continue;
    });
}

static HeapCell* tracedCellAt(uintptr_t word)
{
    auto& blocks = vm().heap.objectSpace().blocks();
    auto* pointer = std::bit_cast<HeapCell*>(word);
    if (MarkedBlock* block = MarkedBlock::blockFor(pointer); block && !blocks.filter().ruleOut(std::bit_cast<uintptr_t>(block)) && blocks.set().contains(block))
        return block->handle().contains(pointer) && tracer().cells.contains(pointer = static_cast<HeapCell*>(block->handle().cellAlign(pointer))) ? pointer : nullptr;
    auto next = tracer().largeCells.upper_bound(pointer);
    return next != tracer().largeCells.begin() && word - std::bit_cast<uintptr_t>(*--next) < (*next)->cellSize() ? *next : nullptr;
}

static NEVER_INLINE void measure()
{
    SPILL_REGISTERS();
    auto& state = tracer();
    Locker locker { state.lock };
    auto goal = TracedCell::InUse;
    size_t foundCount = 0;
    auto isCell = [](HeapCell* cell) { return isJSCellKind(cell->cellKind()) && static_cast<JSCell*>(cell)->structureID(); };
    auto isNew = [&](HeapCell* cell) -> bool {
        auto found = state.cells.find(cell);
        TRY(found != state.cells.end() && ++foundCount && found->value.state < goal && !(isCell(cell) && isDead(static_cast<JSCell*>(cell))));
        return found->value.state = goal, true;
    };
    Explorer explorer(isNew);
    auto drain = [&] {
        while (!explorer.pending.isEmpty()) {
            JSCell* cell = explorer.pending.takeLast();
            size_t extraBytes = explorer.visit(cell);
            state.cells.find(cell)->value.size += cell->isString() ? 0 : extraBytes;
        }
    };
    for (auto& [cell, trace] : state.cells)
        trace.state = TracedCell::Unreached, trace.size = sizeOfCell(cell);
    for (HeapCell* heapCell : state.cells.keys()) {
        if (auto* cell = static_cast<JSCell*>(heapCell); isCell(cell) && (isCounting(cell) ? lifeOf(cell) >= Life::one : isForeign(cell)))
            explorer.appendUnbarriered(cell);
    }
    state.changed.removeIf([&](JSCell* cell) {
        foundCount = 0;
        isDead(cell) ? 0 : explorer.visit(cell);
        return !foundCount && cell->cellState() == CellState::PossiblyBlack && !vm().heap.mutatorShouldBeFenced();
    });
    Vector<HeapCell*> doubtful;
    explorer.visitRoots([&](std::span<const uintptr_t> words, CallFrame* caller) SUPPRESS_ASAN {
        // Native code leaves behind what it has used before.
        auto& sites = rt().life.sites;
        auto* site = std::ranges::find(sites, caller, &ThreadLife::Site::callFrame);
        uint64_t first = site != sites.end() && rt().life.eraOfSites == state.era && markInstruction(caller, false).first == site->mark ? site->firstSerialNumber : UINT64_MAX;
        explorer.cost += words.size();
        for (uintptr_t word : words) {
            for (HeapCell* cell : { tracedCellAt(word), tracedCellAt(word - sizeof(IndexingHeader) - 1) })
                !cell ? void() : state.cells.get(cell).serialNumber >= first ? explorer.reach(cell) : doubtful.append(cell);
        }
    });
    drain();
    goal = TracedCell::MayBeInUse;
    std::ranges::for_each(doubtful, [&](HeapCell* cell) { explorer.reach(cell); });
    drain();
    TracedCell largest { }; // Of what has come and gone unnoticed.
    for (auto& trace : state.cells.values())
        largest = trace.state != TracedCell::InUse && trace.serialNumber >= state.measuredCount && !trace.isOfEngine && trace.size > largest.size ? trace : largest;
    state.cellBytes = state.unmeasuredBytes = 0;
    state.cells.removeIf([&](auto& entry) {
        size_t size = entry.value.state == TracedCell::InUse ? entry.value.size : 0;
        state.cellBytes += size, largest.size += entry.value.serialNumber < largest.serialNumber ? size : 0;
        return !entry.value.state && (!entry.key->isPreciseAllocation() || state.largeCells.erase(entry.key));
    });
    state.peak = std::max(state.peak, largest.size + state.blockBytes);
    state.didGrow();
    state.measuredCount = state.count;
    state.tolerance = std::max(state.peak / 16, explorer.cost / 2);
}
static void measureExactly() { settle(), measure(); }
void measureAfterCollection() { isTracingAllocations() ? measureExactly() : void(); }
static bool measureIfDue(size_t size, bool mayCollect)
{
    auto& state = tracer();
    state.unmeasuredBytes += size;
    return mayCollect && !vm().heap.isDeferred() && state.unmeasuredBytes > state.tolerance && state.cellBytes + state.blockBytes + state.unmeasuredBytes > state.peak + state.tolerance && (measure(), true);
}

static std::pair<void*, void*> referenceTracer;
enum { Created, Destroyed, TracerRemoved };
static bool isValueOfPython(JSCell* cell) { return cell->structureID() && (cell->isObject() ? isData(cell) && !std::ranges::contains(vm().pythonFormStructures, cell->structureID()) : cell->isString() || cell->isHeapBigInt()); }
bool deathsInterestC() { return referenceTracer.first || rt().watchedKinds || !ext().extras.isEmpty() || !rt().nativeExitCallbacks.isEmpty() || hasExitFunctions(); }
void announceBirth(JSCell* cell) { referenceTracer.first ? ext().unannounced.append(cell), announceNewObjects() : void(); }
void announceDeath(JSCell* cell) { referenceTracer.first && isValueOfPython(cell) && callObserver(referenceTracer.first, toC(cell), Destroyed, referenceTracer.second); }
void announceNewObjects()
{
    for (JSCell* cell : std::exchange(ext().unannounced, { })) {
        if (referenceTracer.first && isValueOfPython(cell))
            callObserver(referenceTracer.first, toC(cell), Created, referenceTracer.second), isDead(cell) ? announceDeath(cell) : isCounting(cell) ? reportDeath(cell) : void(ext().announcedAtoms.add(cell));
    }
}

void didChangeWhileObserved(VM& vm, const JSCell* cell)
{
    if (auto* changed = const_cast<JSCell*>(cell); tracer().runtime == vm.pythonRuntime && vm.currentThreadIsHoldingAPILock() && !tracer().cells.contains(changed))
        tracer().changed.add(changed);
}
void didAllocateExtraWhileObserved(VM&, size_t size, bool mayCollect) { isTracingAllocations() && !tracer().isPaused && measureIfDue(size, mayCollect); }
void didAllocateWhileObserved(VM& vm, void* memory, void* replaced, bool mayCollect)
{
    auto* cell = static_cast<HeapCell*>(TRY_VOID(memory));
    if (isJSCellKind(cell->cellKind()))
        cell->zap(HeapCell::Unspecified);
    if (referenceTracer.first && isJSCellKind(cell->cellKind()) && rt().extensions)
        ext().unannounced.append(static_cast<JSCell*>(cell)), ext().hasNews = true;
    if (replaced)
        rt().cellsToAskFor.removeAll(static_cast<HeapCell*>(replaced));
    if (rt().asksForMemory && !vm.heap.isDeferred() && !hasError() && !std::exchange(rt().hasAskedForMemory, false))
        rt().cellsToAskFor.append(cell);
    auto& state = tracer();
    TRY_VOID(isTracingAllocations());
    Locker locker { state.lock };
    if (replaced)
        state.cells.remove(static_cast<HeapCell*>(replaced)), state.largeCells.erase(static_cast<HeapCell*>(replaced));
    TRY_VOID(!state.isPaused);
    const Birthplace* origin = currentOrigin();
    if (measureIfDue(cell->cellSize(), mayCollect))
        state.peak = std::max(state.peak, state.cellBytes + state.blockBytes + (state.unmeasuredBytes = cell->cellSize()));
    state.cells.set(cell, TracedCell { { 0, origin }, state.count++, TracedCell::InUse, vm.heap.isDeferred() });
    if (cell->isPreciseAllocation())
        state.largeCells.insert(cell);
}
void forgetAllocation(JSCell* cell)
{
    Locker locker { tracer().lock };
    tracer().cellBytes -= std::min(tracer().cellBytes, tracer().cells.take(cell).size), tracer().largeCells.erase(cell);
}
void forgetDeadAllocations()
{
    auto isGone = [](HeapCell* cell) { return !vm().heap.isMarked(cell); };
    rt().cellsToAskFor.removeAllMatching(isGone);
    if (rt().extensions)
        ext().unannounced.removeAllMatching(isGone), ext().announcedAtoms.removeIf([&](JSCell* cell) { return isGone(cell) && (cell->isObject() ? void() : announceDeath(cell), true); });
    TRY_VOID(isTracingAllocations());
    tracer().cells.removeIf([&](auto& entry) { return isGone(entry.key); }), std::erase_if(tracer().largeCells, isGone), tracer().changed.removeIf(isGone);
}

static void observersDidChange()
{
    bool wasObserved = std::exchange(vm().heap.isObservedByPython, isTracingAllocations() || rt().asksForMemory);
    instrumentationDidChange(!wasObserved);
    HeapIterationScope hideFreeLists(vm().heap);
}
static void clearTraces()
{
    auto& state = tracer();
    Locker locker { state.lock };
    for (HeapCell* cell : state.cells.keys())
        state.runtime && isJSCellKind(cell->cellKind()) ? void(state.changed.add(static_cast<JSCell*>(cell))) : void();
    state.cells.clear(), state.largeCells.clear(), state.blocks.clear(), state.origins.clear(), state.filenames.clear();
    state.cellBytes = state.blockBytes = state.peak = state.unmeasuredBytes = state.tolerance = 0;
    ++state.era;
}
bool startTracingAllocations(int frameLimit)
{
    if (frameLimit < 1 || frameLimit > UINT16_MAX)
        return valueError("the number of frames must be in range [1; %i]", UINT16_MAX);
    if (tracer().runtime)
        return true;
    vm().heap.collectSync(CollectionScope::Eden); // From now on, write barriers report every change of what exists.
    Locker locker { tracer().lock };
    SetForScope isPaused(tracer().isPaused, true);
    tracer().frameLimit = frameLimit, tracer().runtime = &rt();
    return observersDidChange(), true;
}
void stopTracingAllocations()
{
    TRY_VOID(isTracingAllocations());
    Locker locker { tracer().lock };
    tracer().runtime = nullptr;
    clearTraces(), tracer().changed.clear(), observersDidChange();
}

API(PyTraceMalloc_Untrack)(unsigned domain, uintptr_t address)
{
    Locker locker { tracer().lock };
    if (auto block = tracer().blocks.extract({ domain, address }))
        tracer().blockBytes -= block.mapped().size;
    return tracer().runtime ? 0 : -2;
}
API(PyTraceMalloc_Track)(unsigned domain, uintptr_t address, size_t size)
{
    auto& state = tracer();
    if (size >= MB && attachedThread())
        rt().owners.loansUntilMeasuring = 0;
    Locker locker { state.lock };
    if (PyTraceMalloc_Untrack_(domain, address))
        return -2;
    bool isAttached = attachedThread() && isTracingAllocations();
    state.blocks[{ domain, address }] = { size, isAttached ? currentOrigin() : originOfSuspendedThread.second == state.era ? originOfSuspendedThread.first : unknownOrigin() };
    state.blockBytes += size;
    if (isAttached && !measureIfDue(size, true))
        state.peak = std::max(state.peak, state.blockBytes);
    else
        state.didGrow();
    return 0;
}

static PyTuple* framesOf(const Birthplace& origin, PyDict* known = newDict())
{
    PyTuple* result = newTuple(origin.frames.size());
    for (ssize i = 0; auto [filename, line] : origin.frames) {
        JSValue key = pyInt(std::bit_cast<ssize>(filename));
        result->set(i++, tupleOf(*known->find(key) ?: known->setDefault(key, newStr(String(StringImpl::create8BitIfPossible(std::span(*filename))))), pyInt(line)));
    }
    return result;
}
static const Birthplace* originOf(unsigned domain, uintptr_t address)
{
    Locker locker { tracer().lock };
    auto block = tracer().blocks.find({ domain, address });
    return block != tracer().blocks.end() ? block->second.origin : !domain && address + 1 > 1 ? tracer().cells.get(std::bit_cast<HeapCell*>(address)).origin : nullptr;
}
void dumpOrigin(uintptr_t block)
{
    fputs(tracer().runtime ? "" : "Enable tracemalloc to get the memory block allocation traceback\n\n", stderr);
    const Birthplace* origin = TRY_VOID(originOf(0, block));
    fputs("Memory block allocated at (most recent call first):\n", stderr);
    for (auto [filename, line] : origin->frames)
        fprintf(stderr, "  File \"%s\", line %d\n", String(std::span(*filename)).ascii().data(), line);
    fputc('\n', stderr);
}
API(_PyTraceMalloc_GetTraceback)(unsigned domain, uintptr_t address) -> JSValue
{
    SetForScope isPaused(tracer().isPaused, true);
    return framesOf(*TRY_OR(return None, originOf(domain, address)));
}

PY_MODULE(tracemalloc, "_tracemalloc")(PyModule*) { return true; }
DEF(tracemalloc, is_tracing)() { return pyBool(isTracingAllocations()); }
DEF(tracemalloc, clear_traces)() { return clearTraces(), None; }
DEF(tracemalloc, start)(int frames) { return noneIf(startTracingAllocations(frames)); }
DEF(tracemalloc, stop)() { return stopTracingAllocations(), None; }
DEF(tracemalloc, get_traceback_limit)() { return pyInt(tracer().frameLimit); }
DEF(tracemalloc, _get_object_traceback)(JSValue object) { return _PyTraceMalloc_GetTraceback_(0, JSValue::encode(object)); }
DEF(tracemalloc, _get_traces)()
{
    TRY_OR(return newList(), isTracingAllocations());
    measureExactly();
    DeferGC deferGC(vm());
    Locker locker { tracer().lock };
    SetForScope isPaused(tracer().isPaused, true);
    PyList* result = newList();
    PyDict* known = newDict();
    tracer().changed.add(result);
    auto add = [&](unsigned domain, const Block& block) {
        PoolScope scope;
        JSValue key = pyInt(std::bit_cast<ssize>(block.origin));
        result->append(tupleOf(pyInt(domain), pyInt(block.size), *known->find(key) ?: known->setDefault(key, framesOf(*block.origin, known)), pyInt(block.origin->depth)));
    };
    for (auto& trace : tracer().cells.values())
        trace.state == TracedCell::InUse && trace.size ? add(0, trace) : void();
    for (auto& [key, block] : tracer().blocks)
        add(key.first, block);
    return result;
}
DEF(tracemalloc, get_tracemalloc_memory)()
{
    auto& state = tracer();
    Locker locker { state.lock };
    return pyInt(state.cells.capacity() * (sizeof(void*) + sizeof(TracedCell)) + state.changed.capacity() * sizeof(void*) + (state.blocks.size() + state.origins.size() + state.filenames.size()) * 64 + state.origins.size() * state.frameLimit * 16);
}
DEF(tracemalloc, get_traced_memory)() { return isTracingAllocations() ? measureExactly() : void(), tupleOf(pyInt(tracer().cellBytes + tracer().blockBytes), pyInt(tracer().peak)); }
DEF(tracemalloc, reset_peak)() { return isTracingAllocations() ? measureExactly(), tracer().peak = tracer().tolerance = 0, tracer().didGrow() : void(), None; }

// The allocators of C

struct Allocator {
    void* context;
    void* (*malloc)(void*, size_t);
    void* (*calloc)(void*, size_t, size_t);
    void* (*realloc)(void*, void*, size_t);
    void (*free)(void*, void*);
};
// Extensions get away with mixing up these functions and those of the system, but for small blocks.
#if ASAN_ENABLED
static bool isSmallBlock(void* memory) { return __sanitizer_get_ownership(memory); }
static size_t sizeOfSmallBlock(void* memory) { return __sanitizer_get_allocated_size(memory); }
#else
extern "C" __attribute__((weak)) bool mi_is_in_heap_region(const void*) noexcept;
extern "C" __attribute__((weak)) size_t mi_usable_size(const void*) noexcept;
static bool isSmallBlock(void* memory) { return mi_is_in_heap_region && mi_is_in_heap_region(memory); }
static size_t sizeOfSmallBlock(void* memory) { return mi_usable_size(memory); }
#endif
template<size_t limit> struct Plain {
    static void* allocate(void*, size_t size) { return (size < limit ? malloc : SYSTEM(malloc))(std::max<size_t>(size, 16)); }
    static void* allocateZeroed(void*, size_t count, size_t size) { return (count * size < limit ? calloc : SYSTEM(calloc))(std::max<size_t>(count * size, 16), 1); }
    static void* reallocate(void*, void* memory, size_t size)
    {
        if (memory && (!isSmallBlock(memory) || size < limit))
            return (isSmallBlock(memory) ? realloc : SYSTEM(realloc))(memory, std::max<size_t>(size, 16));
        void* result = TRY(allocate(nullptr, size));
        return memory ? memcpy(result, memory, std::min(size, sizeOfSmallBlock(memory))), free(memory) : void(), result;
    }
    static void release(void*, void* memory) { (isSmallBlock(memory) ? free : SYSTEM(free))(memory); }
    static constexpr Allocator allocator { nullptr, allocate, allocateZeroed, reallocate, release };
};
static Allocator allocators[] = { Plain<0>::allocator, Plain<513>::allocator, Plain<513>::allocator }, checkedAllocators[std::size(allocators)];

constexpr uint8_t cleanByte = 0xcd, deadByte = 0xdd, forbiddenByte = 0xfd;
static char nameOfDomain(void* context) { return "rmo"[static_cast<Allocator*>(context) - checkedAllocators]; }
static size_t requestedSize(const uint8_t* data) { return std::byteswap(*reinterpret_cast<const size_t*>(data - 16)); }
static bool isIntact(const uint8_t* pad, int count) { return std::count(pad, pad + count, forbiddenByte) == count; }
static void checkBlock(const char* function, void* context, const uint8_t* data)
{
    const uint8_t* tail = data + requestedSize(data);
    TRY_VOID(data[-8] != nameOfDomain(context) || !isIntact(data - 7, 7) || !isIntact(tail, 8));
    auto describe = [](const uint8_t* pad, int count, const char* name, int first) {
        fprintf(stderr, isIntact(pad, count) ? "FORBIDDENBYTE, as expected.\n" : "not all FORBIDDENBYTE (0x%02x):\n", forbiddenByte);
        for (int i = 0; i < count && !isIntact(pad, count); ++i)
            fprintf(stderr, "        at %s%+d: 0x%02x%s\n", name, first + i, pad[i], pad[i] == forbiddenByte ? "" : " *** OUCH");
    };
    fprintf(stderr, "Debug memory block at address p=%p: API '%c'\n    %zu bytes originally requested\n    The 7 pad bytes at p-7 are ", data, data[-8], requestedSize(data));
    describe(data - 7, 7, "p", -7);
    fputs(isIntact(data - 7, 7) ? "" : "    Because memory is corrupted at the start, the count of bytes requested\n       may be bogus, and checking the trailing pad bytes may segfault.\n", stderr);
    fprintf(stderr, "    The 8 pad bytes at tail=%p are ", tail);
    describe(tail, 8, "tail", 0);
    for (const uint8_t* byte = data; byte < tail; ++byte) {
        if (byte == data + 8 && tail - byte > 8)
            fputs(" ...", stderr), byte = tail - 8;
        fprintf(stderr, "%s %02x%s", byte == data ? "    Data at p:" : "", *byte, byte + 1 == tail ? "\n" : "");
    }
    fputc('\n', stderr), dumpOrigin(std::bit_cast<uintptr_t>(data));
    char message[128];
    snprintf(message, sizeof(message), data[-8] != nameOfDomain(context) ? "%s: bad ID: Allocated using API '%c', verified using API '%c'" : isIntact(data - 7, 7) ? "%s: bad trailing pad byte" : "%s: bad leading pad byte", function, data[-8], nameOfDomain(context));
    fatalError(message);
}
static Allocator& checkLock(const char* function, void* context)
{
    if (nameOfDomain(context) != 'r' && !attachedThread())
        fatalError((function + std::string(": Python memory allocator called without holding the GIL")).c_str());
    return *static_cast<Allocator*>(context);
}
static void* withPads(void* context, void* memory, size_t size, size_t firstClean)
{
    auto* data = static_cast<uint8_t*>(TRY(memory)) + 16;
    *static_cast<size_t*>(memory) = std::byteswap(size);
    data[-8] = nameOfDomain(context), memset(data - 7, forbiddenByte, 7), memset(data + size, forbiddenByte, 8);
    return std::fill(data + std::min(firstClean, size), data + size, cleanByte), data;
}
static void* checkedMalloc(void* context, size_t size)
{
    auto& inner = checkLock("_PyMem_DebugMalloc", context);
    return withPads(context, inner.malloc(inner.context, size + 24), size, 0);
}
static void* checkedCalloc(void* context, size_t count, size_t size)
{
    auto& inner = checkLock("_PyMem_DebugCalloc", context);
    return withPads(context, inner.calloc(inner.context, 1, count * size + 24), count * size, count * size);
}
static void* checkedRealloc(void* context, void* memory, size_t size)
{
    auto& inner = checkLock("_PyMem_DebugRealloc", context);
    auto* data = static_cast<uint8_t*>(TRY_OR(return checkedMalloc(context, size), memory));
    checkBlock("_PyMem_DebugRawRealloc", context, data);
    size_t oldSize = requestedSize(data);
    return withPads(context, inner.realloc(inner.context, data - 16, size + 24), size, oldSize);
}
static void checkedFree(void* context, void* memory)
{
    auto& inner = checkLock("_PyMem_DebugFree", context);
    auto* data = static_cast<uint8_t*>(TRY_VOID(memory));
    checkBlock("_PyMem_DebugRawFree", context, data);
    inner.free(inner.context, memset(data - 16, deadByte, requestedSize(data) + 24));
}
void checkAllocationsOfC()
{
    for (int domain = 0; domain < std::ssize(allocators); ++domain) {
        if (allocators[domain].malloc != checkedMalloc)
            checkedAllocators[domain] = std::exchange(allocators[domain], { checkedAllocators + domain, checkedMalloc, checkedCalloc, checkedRealloc, checkedFree });
    }
}
EXPORT(PyMem_SetupDebugHooks, checkAllocationsOfC)
static bool isOwn(const Allocator& allocator) { return allocator.malloc == Plain<0>::allocate || allocator.malloc == Plain<513>::allocate || (allocator.malloc == checkedMalloc && isOwn(*static_cast<Allocator*>(allocator.context))); }
API(_PyMem_GetCurrentAllocatorName)() -> const char*
{
    constexpr const char* names[] = { "pymalloc", "pymalloc_debug", "malloc", "malloc_debug", "pymalloc", "pymalloc_debug", "mimalloc", "mimalloc_debug" };
    return std::ranges::all_of(allocators, isOwn) && !tracer().runtime ? names[(std::max((mainRuntime ? mainRuntime->config.allocator : 0) - 1, 0) & ~1) + (allocators[0].malloc == checkedMalloc)] : nullptr;
}

static void* traced(void* memory, size_t size) { return tracer().runtime && memory && PyTraceMalloc_Track_(0, std::bit_cast<uintptr_t>(memory), size), memory; }
constinit thread_local std::pair<void*, size_t> lastBlockForObject;
static void* didAllocate(void* memory, size_t size, Domain domain) { return domain == ObjectDomain ? void(lastBlockForObject = { memory, size }) : void(), traced(memory, size); }
void* allocateForC(size_t size, Domain domain) { return size > ssizeMax ? nullptr : didAllocate(allocators[domain].malloc(allocators[domain].context, size), size, domain); }
void* allocateZeroedForC(size_t count, size_t size, Domain domain) { return count && size > ssizeMax / count ? nullptr : didAllocate(allocators[domain].calloc(allocators[domain].context, count, size), count * size, domain); }
void* reallocateForC(void* memory, size_t size, Domain domain)
{
    void* result = TRY(size > ssizeMax ? nullptr : allocators[domain].realloc(allocators[domain].context, memory, size));
    return tracer().runtime && PyTraceMalloc_Untrack_(0, std::bit_cast<uintptr_t>(memory)), traced(result, size);
}
void freeForC(void* memory, Domain domain)
{
    if (!tracer().runtime) [[likely]]
        return allocators[domain].free(allocators[domain].context, memory);
    Locker locker { tracer().lock };
    allocators[domain].free(allocators[domain].context, memory), PyTraceMalloc_Untrack_(0, std::bit_cast<uintptr_t>(memory));
}
char* copyForC(std::string_view text)
{
    auto* result = static_cast<char*>(TRY(allocateForC(text.size() + 1) ?: memoryError()));
    return *std::ranges::copy(text, result).out = 0, result;
}
#define ALLOCATOR(prefix, domain) PY_EXPORT void* prefix##Malloc(size_t size) { return allocateForC(size, domain); } PY_EXPORT void* prefix##Calloc(size_t count, size_t size) { return allocateZeroedForC(count, size, domain); } \
    PY_EXPORT void* prefix##Realloc(void* memory, size_t size) { return reallocateForC(memory, size, domain); }
ALLOCATOR(PyMem_, MemDomain) ALLOCATOR(PyMem_Raw, RawDomain) ALLOCATOR(PyObject_, ObjectDomain)
PY_EXPORT void PyMem_Free(void* memory) { freeForC(memory); }
PY_EXPORT void PyMem_RawFree(void* memory) { freeForC(memory, RawDomain); }

// A foreign allocator cannot provide cells, but it hears of them and may refuse them. Most of the time, that only takes effect at the end of the instruction.
static bool isGranted(size_t size, Domain domain)
{
    void* memory = allocators[domain].malloc(allocators[domain].context, size);
    return memory && (allocators[domain].free(allocators[domain].context, memory), true);
}
// Limits of the system. Most allocations must not fail, so they fall back on a reserve, and the error follows.

bool hasLimitOnMemory;
static bool systemGrants(VM& vm, size_t size) // The allocator maps with MAP_NORESERVE, which is never refused.
{
    void* probe = TRY_OR(return true, vm.pythonRuntime) ? mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0) : nullptr;
    return probe != MAP_FAILED && !munmap(probe, size);
}
#if OS(LINUX) && USE(MIMALLOC)
struct Limit {
    int resource;
    rlimit shown, real; // What the engine has only reserved does not count.
    rlim_t allowance;
    bool isInForce() { return allowance && std::ranges::equal(asByteSpan(real), asByteSpan(current())); }
    rlimit current(rlimit result = { }) { return getrlimit(resource, &result), result; }
};
static constinit Limit limits[] = { { RLIMIT_AS }, { RLIMIT_DATA } };
static constinit std::atomic<void*> reserve;
static constinit size_t sizeOfReserve, wantedReserve, headroom;
static constinit thread_local bool mayFail;
struct Usage { size_t total, resident, shared, text, unused, data; };
static Usage usage()
{
    char text[128] { };
    int file = open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
    std::array<size_t, 6> result;
    std::ignore = read(file, text, sizeof(text) - 1), close(file);
    for (char* rest = text; size_t& number : result)
        number = strtoul(rest, &rest, 10) * pageSize();
    return std::bit_cast<Usage>(result);
}
static size_t roomLeft(Usage used = usage()) { return std::min(std::max(limits[0].current().rlim_cur, used.total) - used.total, std::max(limits[1].current().rlim_cur, used.data) - used.data); }
struct UsingReserve { // Nothing may be left for other threads in the meantime.
    UsingReserve()
    {
        while (isInUse.exchange(true))
            Thread::yield();
    }
    ~UsingReserve() { isInUse = false; }
    static inline constinit std::atomic<bool> isInUse;
};
static void* allocateUnlessFull(size_t size) { return SetForScope(mayFail, true), mi_malloc(size); }
static void releaseReserve()
{
    munmap(TRY_VOID(reserve.exchange(nullptr)), sizeOfReserve);
    mi_option_set(mi_option_arena_reserve, 0);
    mainRuntime ? (currentRuntime ?: mainRuntime)->requestPendingWork() : void();
}
static void takeReserve(size_t spared)
{
    UsingReserve scope;
    void* memory = MAP_FAILED;
    for (size_t room = roomLeft(), size = std::min(wantedReserve, room - std::min(spared, room / 2)); size >= pageSize() && memory == MAP_FAILED; size -= size / 8)
        memory = mmap(nullptr, sizeOfReserve = size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    reserve = memory == MAP_FAILED ? nullptr : memory;
    mi_option_set(mi_option_arena_reserve, headroom > 64 * MB ? 64 * KB : 0);
}
void giveUpReserve() { UsingReserve(), releaseReserve(); }
// Room in an arena is of no use to others.
static void giveBackArenas(size_t keptPieces)
{
    static bool isDone;
    TRY_VOID(!std::exchange(isDone, true));
    UsingReserve scope;
    shareCLibraryHeapBetweenThreads();
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, std::max(static_cast<char*>(vm().softStackLimit()), static_cast<char*>(currentStackPointer()) - std::min(8 * MB, roomLeft() / 16))); // The stack cannot grow without room.
    constexpr size_t size = 4 * MB;
    Vector<char*, 1024> pieces;
    mi_option_set(mi_option_arena_reserve, 0), mi_option_set(mi_option_arena_max_object_size, 32 * KB);
    for (size_t total = usage().total; pieces.size() < pieces.capacity() && usage().total < total + size;)
        pieces.append(static_cast<char*>(TRY_OR(break, allocateUnlessFull(size - pageSize()))));
    for (char* piece : pieces | std::views::reverse)
        keptPieces && keptPieces-- ? mi_free(piece) : void(munmap(piece + pageSize() - std::bit_cast<uintptr_t>(piece) % pageSize(), size - 3 * pageSize()));
}
static void keepReserve(size_t limit, size_t size)
{
    wantedReserve = size, headroom = std::max(limit / 32, 4 * MB), takeReserve(0);
    hasLimitOnMemory = true, bmalloc::api::releaseReserve = [] { UsingReserve(), releaseReserve(); };
    mi_register_deferred_free([](bool isUrgent, unsigned long long, void*) { isUrgent && errno == ENOMEM && !mayFail ? bmalloc::api::releaseReserve() : void(); }, nullptr);
}
static bool makeRoom(VM& vm)
{
    UsingReserve(), releaseReserve();
    vm.heap.preventCollection(), vm.heap.allowCollection(), freeAbandonedStorage(vm);
    vm.clearLastException(), vm.heap.collectNow(Sync, CollectionScope::Full), errno = 0, mi_collect(true);
    size_t room = roomLeft();
    takeReserve(8 * MB);
    return room >= wantedReserve + headroom || (room >= wantedReserve / 2 && vm.heap.sizeBeforeLastFullCollection() >= vm.heap.sizeAfterLastFullCollection() + headroom);
}
bool hasRoomFor(VM& vm, size_t size, bool mayCollect)
{
    TRY_OR(return systemGrants(vm, size), hasLimitOnMemory);
    auto fits = [&] { return !!std::unique_ptr<void, decltype(&mi_free)>((UsingReserve(), allocateUnlessFull(size)), mi_free); };
    return !mayCollect || vm.heap.isDeferred() || vm.pythonRuntime != currentRuntime || rt().isFinalizing || (reserve && (freeAbandonedStorage(vm), fits())) || (makeRoom(vm) && fits());
}
bool hasRoomForTables(size_t size) { return roomLeft() + !!reserve * sizeOfReserve > size; }
bool checkMemory() { return reserve || rt().isFinalizing || vm().heap.isDeferred() || (Departure(), makeRoom(vm())) || memoryError(); }

static Limit* limitOn(int resource) { return resource == RLIMIT_AS ? limits : resource == RLIMIT_DATA ? limits + 1 : nullptr; }
int getLimit(int resource, rlimit& result)
{
    Limit* limit = limitOn(resource);
    return limit && limit->isInForce() ? result = limit->shown, 0 : getrlimit(resource, &result);
}
int setLimit(int resource, const rlimit& wanted)
{
    Limit* limit = limitOn(resource);
    TRY_OR(return setrlimit(resource, &wanted), limit && wanted.rlim_cur <= wanted.rlim_max && wanted.rlim_cur < 1ULL << 46 && usage().total);
    rlimit old = limit->current(), shown = limit->isInForce() ? limit->shown : old;
    giveBackArenas(17), giveUpReserve();
    for (Limit& each : limits) {
        if (each.isInForce())
            each.real.rlim_cur = each.real.rlim_max, setrlimit(each.resource, &each.real);
    }
    keepReserve(wanted.rlim_cur, wantedReserve ?: std::min(2 * wanted.rlim_cur + 64 * MB, roomLeft() / 2));
    Usage used = usage();
    rlim_t allowance = limit->isInForce() ? limit->allowance : (limit == limits ? used.total : used.data) - (used.resident - used.shared);
    auto extend = [&](rlim_t value) { return value >> 62 ? value : value <= shown.rlim_max ? std::min(value + allowance, old.rlim_max) : value + allowance; };
    rlimit real { extend(wanted.rlim_cur), extend(wanted.rlim_max) };
    int result = setrlimit(resource, &real) ?: (*limit = { resource, wanted, real, allowance }, 0);
    for (SetForScope preserveErrno(errno, errno); Limit& each : limits) {
        if (each.isInForce())
            each.real.rlim_cur = std::min(each.shown.rlim_cur + each.allowance, each.real.rlim_max), setrlimit(each.resource, &each.real);
    }
    return result;
}
// The kernel ignores two limits, so they can tell this program what has been added to the others.
constexpr int messengers[] = { RLIMIT_LOCKS, RLIMIT_RSS };
constexpr rlim_t isMessage = 0x5079ULL << 48;
std::string limitsForShell()
{
    std::string result;
    for (Limit& limit : limits) {
        for (auto [kind, value] : { std::pair { "ulimit -S -", limit.shown.rlim_cur }, { "ulimit -H -", limit.shown.rlim_max } })
            result += limit.isInForce() && value != RLIM_INFINITY ? kind + std::string(&limit == limits ? "v " : "d ") + std::to_string(value / KB) + "; " : "";
    }
    return result;
}
static std::optional<rlim_t> takeMessage(Limit& limit)
{
    rlimit message, none { RLIM_INFINITY, RLIM_INFINITY };
    TRY(!getrlimit(messengers[&limit - limits], &message) && (message.rlim_cur -= isMessage) < 1ULL << 48);
    return setrlimit(messengers[&limit - limits], &none), message.rlim_cur;
}
void passLimitsOn(const char* program, bool replacesProcess)
{
    for (Limit& limit : limits) {
        rlimit message { isMessage | limit.allowance, RLIM_INFINITY }, old;
        int messenger = messengers[&limit - limits];
        bool isExact = limit.real.rlim_cur - limit.shown.rlim_cur == limit.allowance && (limit.real.rlim_max == RLIM_INFINITY || limit.real.rlim_max - limit.shown.rlim_max == limit.allowance);
        if (limit.isInForce() && !access(program, X_OK) && (!isExact || !isThisProgram(program) || getrlimit(messenger, &old) || old.rlim_cur != RLIM_INFINITY || setrlimit(messenger, &message)) && replacesProcess)
            setrlimit(limit.resource, &limit.shown);
    }
}
void didSpawn(int pid)
{
    for (Limit& limit : limits)
        limit.isInForce() && !takeMessage(limit) && pid && syscall(SYS_prlimit64, pid, limit.resource, &limit.shown, nullptr);
}
void reserveWithinLimits()
{
    TRY_VOID(std::ranges::any_of(limits, [](Limit& limit) { return limit.current().rlim_cur != RLIM_INFINITY; }));
    size_t share = std::bit_floor(std::clamp<size_t>(roomLeft() / 16, 2 * MB, 256 * MB));
    Options::structureHeapSizeInKB() = share / KB, Options::jitMemoryReservationSize() = share;
    hasLimitOnMemory = true, shareCLibraryHeapBetweenThreads();
}
void keepToInheritedLimits()
{
    TRY_VOID(hasLimitOnMemory && !wantedReserve);
    for (Limit& limit : limits) {
        if (rlimit real = limit.current(); auto added = takeMessage(limit))
            setLimit(limit.resource, { real.rlim_cur - *added, real.rlim_max == RLIM_INFINITY ? real.rlim_max : real.rlim_max - *added });
    }
    if (!wantedReserve)
        giveBackArenas(1), keepReserve(roomLeft(), roomLeft() / 5);
}
#else
void giveUpReserve() { }
bool hasRoomFor(VM& vm, size_t size, bool) { return systemGrants(vm, size); }
bool hasRoomForTables(size_t) { return true; }
bool checkMemory() { return true; }
int getLimit(int resource, rlimit& result) { return getrlimit(resource, &result); }
int setLimit(int resource, const rlimit& wanted) { return setrlimit(resource, &wanted); }
void passLimitsOn(const char*, bool) { }
void didSpawn(int) { }
std::string limitsForShell() { return { }; }
void reserveWithinLimits() { }
void keepToInheritedLimits() { }
#endif

bool askForMemory(size_t size) { return (rt().hasAskedForMemory = isGranted(size, MemDomain)) || (memoryError(), rt().cellsToAskFor.clear(), false); }
static bool isKeptInStock(JSCell* cell)
{
    return !isData(cell) || cell->classInfo() == GlobalCell::info() || (isExactTuple(cell) && asTuple(cell)->size() < 20) || (cell->isObject() && std::ranges::contains(std::array { ty().method, ty().builtin_function_or_method, ty().frame, ty().traceback, ty().slice, ty().MemoryError, ty().range }, nativeTypeOf(cell)));
}
static void askForCells()
{
    for (HeapCell* cell : std::exchange(rt().cellsToAskFor, { })) {
        if (bool isCell = isJSCellKind(cell->cellKind()); !rt().wasRefusedMemory && !(isCell && isKeptInStock(static_cast<JSCell*>(cell))))
            rt().wasRefusedMemory = !isGranted(cell->cellSize(), isCell ? ObjectDomain : MemDomain);
    }
}
bool checkAllocations(bool hasFailedAnyway)
{
    rt().hasAskedForMemory = false;
    hasFailedAnyway ? rt().cellsToAskFor.clear() : askForCells();
    bool wasRefused = std::exchange(rt().wasRefusedMemory, false);
    if (referenceTracer.first && rt().extensions)
        announceNewObjects();
    else if (isOwn(allocators[ObjectDomain]) && isOwn(allocators[MemDomain]))
        rt().asksForMemory = false, observersDidChange();
    return !wasRefused || memoryError();
}
API(PyMem_GetAllocator)(unsigned domain, Allocator* result) { *result = domain < std::size(allocators) ? allocators[domain] : Allocator { }; }
API(PyMem_SetAllocator)(unsigned domain, Allocator* allocator)
{
    TRY_VOID(domain < std::size(allocators));
    if (attachedThread())
        askForCells();
    allocators[domain] = *allocator;
    if (attachedThread() && domain != RawDomain && !isOwn(*allocator) && !std::exchange(rt().asksForMemory, true))
        observersDidChange();
}
API(PyRefTracer_GetTracer)(void** data) { return data && assign(data, referenceTracer.second), referenceTracer.first; }
API(PyRefTracer_SetTracer)(void* function, void* data) -> bool
{
    announceNewObjects();
    TRY(!referenceTracer.first || (callC(referenceTracer.first, 0, TracerRemoved, referenceTracer.second), !hasError()));
    referenceTracer = { };
    for (JSValue object : function ? allInstancesOf(nullptr)->span() : Values { })
        reportDeath(object.asCell());
    if (function && !std::exchange(rt().asksForMemory, true))
        observersDidChange();
    return referenceTracer = { function, data }, true;
}
// The heap has no use for it.
static std::array<void*, 3> arenaAllocator { nullptr, reinterpret_cast<void*>(Plain<0>::allocate), reinterpret_cast<void*>(Plain<0>::release) };
API(PyObject_GetArenaAllocator)(decltype(arenaAllocator)* result) { *result = arenaAllocator; }
API(PyObject_SetArenaAllocator)(decltype(arenaAllocator)* allocator) { arenaAllocator = *allocator; }

// Statistics

ssize numberOfBlocksInUse()
{
    UncheckedKeyHashSet<HeapCell*> seen;
    auto isNew = [&](HeapCell* cell) { return (!isJSCellKind(cell->cellKind()) || (isData(static_cast<JSCell*>(cell)) && !isDead(static_cast<JSCell*>(cell)))) && seen.add(cell).isNewEntry; };
    Explorer explorer(isNew);
    rt().owners.forEach(3, [&](JSCell* cell) { explorer.appendUnbarriered(cell); });
    explorer.visitRoots([](std::span<const uintptr_t>, CallFrame*) { });
    while (!explorer.pending.isEmpty())
        explorer.visit(explorer.pending.takeLast());
    return seen.size();
}

static size_t printNumber(const std::string& label, size_t value)
{
    std::string digits = std::to_string(value);
    for (ssize i = std::ssize(digits) - 3; i > 0; i -= 3)
        digits.insert(i, ",");
    return fprintf(stderr, "%-35s=%21s\n", label.c_str(), digits.c_str()), value;
}
void printAllocatorStatistics(bool includesTypes)
{
    struct SizeClass {
        size_t blocks, used, all;
    };
    std::map<size_t, SizeClass> classes;
    std::map<std::pair<JSType, ssize>, size_t> dead;
    size_t blockCount = 0, unusedCount = 0, usedBytes = 0, freeBytes = 0, largeBytes = 0;
    {
        HeapIterationScope scope(vm().heap);
        vm().heap.objectSpace().forEachBlock([&](MarkedBlock::Handle* block) {
            size_t used = 0;
            block->forEachLiveCell([&](size_t, HeapCell* heapCell, HeapCell::Kind kind) {
                if (auto* cell = static_cast<JSCell*>(heapCell); isJSCellKind(kind) && isDead(cell))
                    ++dead[{ cell->type(), cell->type() == PyTupleType ? asTuple(cell)->size() : 0 }];
                return ++used, IterationStatus::Continue;
            });
            if (auto& entry = classes[block->cellSize()]; ++blockCount, used)
                ++entry.blocks, entry.used += used, entry.all += block->cellsPerBlock();
            unusedCount += !used;
        });
    }
    fprintf(stderr, "Small block threshold = %zu, in %zu size classes.\n\nclass   size   num pools   blocks in use  avail blocks\n-----   ----   ---------   -------------  ------------\n", MarkedSpace::largeCutoff, classes.size());
    for (unsigned i = 0; auto [size, entry] : classes) {
        fprintf(stderr, "%5u %6zu %11zu %15zu %13zu\n", i++, size, entry.blocks, entry.used, entry.all - entry.used);
        usedBytes += entry.used * size, freeBytes += (entry.all - entry.used) * size;
    }
    for (PreciseAllocation* allocation : vm().heap.objectSpace().preciseAllocations())
        largeBytes += allocation->cellSize();
    fputc('\n', stderr);
    size_t known = printNumber("# bytes in allocated blocks", usedBytes) + printNumber("# bytes in available blocks", freeBytes);
    known += printNumber(std::to_string(unusedCount) + " unused pools * " + std::to_string(MarkedBlock::blockSize) + " bytes", unusedCount * MarkedBlock::blockSize);
    known += printNumber("# bytes lost to pool headers", (blockCount - unusedCount) * (MarkedBlock::blockSize - MarkedBlock::payloadSize));
    printNumber("# bytes lost to quantization", blockCount * MarkedBlock::blockSize - known);
    printNumber("Total", blockCount * MarkedBlock::blockSize + printNumber("# bytes in large blocks", largeBytes));
    TRY_VOID(includesTypes);
    fputc('\n', stderr);
    auto printFree = [&](const std::string& name, JSType type, ssize length, size_t size) {
        std::string label = std::to_string(dead[{ type, length }]) + " free " + name + "s * " + std::to_string(size) + " bytes each ";
        printNumber(std::string(std::max<ssize>(49 - label.size(), 0), ' ') + label, dead[{ type, length }] * size);
    };
    printFree("PyDictObject", PyDictType, 0, sizeof(PyDict)), printFree("PyListObject", ArrayType, 0, sizeof(JSArray));
    for (ssize length = 1; length <= 20; ++length)
        printFree(std::to_string(length) + "-sized PyTupleObject", PyTupleType, length, sizeof(PyTuple) + length * sizeof(JSValue));
}

#include "PyMemory.inc"

} // namespace JSC::Py
