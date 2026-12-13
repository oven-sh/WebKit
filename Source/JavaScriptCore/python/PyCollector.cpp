#include "config.h"
#include "PyReferences.h"
#include "PyRemoteDebugging.h"

#include "BlockDirectoryInlines.h"
#include "HeapIterationScope.h"
#include "JSGenerator.h"
#include "MarkedSpaceInlines.h"
#include <queue>

namespace JSC::Py {

struct PyWeakRef : PyObject {
    PY_CELL(PyWeakRef, PyObject)
    PY_FIELDS(JSValue, callback)
    JSCell* referent();
    bool needsFinalizing() { return isShown && target; }
    void willDie() { clearWeakRef(this); }
    bool isShown { false }; // To C.
    JSCell* target { nullptr }; // May have died unnoticed.
    PyWeakRef* next { nullptr }; // To the same target.
    ssize cachedHash { -1 };
};

using Cells = Vector<JSCell*>;
constexpr int oldest = 2, permanent = 3;
using Statistics = Runtime::Collections::Totals;

struct Birth {
    operator JSCell*() const { return cell; }
    JSCell* cell;
    uint64_t birth; // Garbage is finalized in this order. The last entry counts.
};

struct Runtime::Collector {
    UncheckedKeyHashMap<JSCell*, PyWeakRef*> weakRefs;
    Cells newTargets; // Since the last collection.
    UncheckedKeyHashSet<JSCell*> finalized;
    Vector<Birth> watched[oldest + 1]; // Weak. Looking for cycles in a generation makes no difference without these.
    Cells unmarked, spared[2]; // During a collection.
    Cells suspects, doomed; // A collection has found them unreachable, but for what has to be done when they die. No finalizer gets at the latter.
    Cells orphans; // Last references from the dead.
    Cells held, seen;
    Vector<JSValue*> stateOfGarbage; // Of modules.
    size_t markedCount { 0 }; // Of the oldest watched.
    Vector<PyWeakRef*> callbacks;
    bool hasOlderSuspects { false }; // Than the last collection.
    bool sparesDoomed { false }, hasTakenBack { false }, hasFinalizedLoans { false }, hasFrozen { false };
    ssize sweptCount { 0 };
    std::optional<int> dueGeneration;
    bool mayDecideAnywhere { false };
    bool isCollecting { false }, isQuiet { false }, mayBeLast { false }, hasObservers { true };
    bool isEnabled { true };
    int debugFlags { 0 };
    int thresholds[3] { 2000, 10, 10 };
    int counts[3] { };
    size_t longLivedPending { 0 }, longLivedTotal { 0 }; // Of the watched.
    ssize estimatedHeapSize { 0 };
};
static Runtime::Collector& collector() { return *rt().collector; }

Runtime::Collector* Runtime::createCollector() { return new Collector; }
void Runtime::destroyCollector() { delete collector; }
template<typename Visitor> void Runtime::visitCollector(Visitor& visitor)
{
    auto visit = [&](JSCell* cell) { visitor.appendUnbarriered(cell); };
    for (Cells* cells : { &collector->suspects, &collector->doomed, &collector->seen })
        std::ranges::for_each(*cells, visit);
    hidingEdges(visitor, [&] { std::ranges::for_each(collector->orphans, visit), std::ranges::for_each(collector->held, visit); });
    std::ranges::for_each(collector->callbacks, visit);
}
template void Runtime::visitCollector(SlotVisitor&);
template void Runtime::visitCollector(AbstractSlotVisitor&);

static void forEachRoot(const auto& function)
{
    auto visit = [&](std::span<JSValue> roots) { std::ranges::for_each(roots, [&](JSValue root) { root && root.isCell() ? function(root.asCell()) : void(); }); };
    visit(rt().roots());
    forEachThreadState([&](ThreadState& thread) { visit(thread.threadRoots()), thread.life.forEachCounted(function); });
    std::ranges::for_each(rt().leaked, std::ref(function));
    std::ranges::for_each(collector().orphans, std::ref(function));
}
void forEachCountedRoot(const ScopedLambda<void(JSCell*)>& function, bool includesC)
{
    forEachRoot(function);
    std::ranges::for_each(collector().held, std::ref(function));
    TRY_VOID(includesC);
    forEachCountedByC([&](JSCell* cell, ssize count) {
        while (count--)
            function(cell);
    });
}

// Death

static const PyClassInfo* hooksOf(JSCell* cell) { return static_cast<const PyClassInfo*>(cell->classInfo()); }
static bool isPlain(JSCell* cell) { return cell->type() == PyTupleType || cell->type() == ArrayType || cell->type() == PyDictType || cell->type() == CellType; }
static bool hasWorkLeft(JSCell* cell) { return !hooksOf(cell)->needsFinalizing || hooksOf(cell)->needsFinalizing(cell); }
static bool mayBeInTables(JSCell* cell) { return !isCounting(cell) || (lifeOf(cell) & Life::isSpecial); }
static bool needsDeallocation(JSCell* cell) { return !isPlain(cell) && !isForeign(cell) && (hasDeallocator(typeOf(cell)) || (hooksOf(cell)->willDie && hasWorkLeft(cell))); }
bool hasFinalizer(JSCell* cell)
{
    TRY(!isPlain(cell) && !(mayBeInTables(cell) && collector().finalized.contains(cell)));
    TRY(cell->type() != JSGeneratorType || static_cast<JSGenerator*>(cell)->state() > 0);
    auto slot = isForeign(cell) ? slotFinalize : typeOf(cell)->tp_finalize;
    return slot && (slot == slotFinalize || hasWorkLeft(cell));
}
bool needsFinalizingSlow(JSCell* cell) { return (isCounting(cell) && mayBeInTables(cell)) || hasFinalizer(cell) || needsDeallocation(cell); }
bool needsToBeTold(JSCell* cell) { return mayBeInTables(cell) || needsDeallocation(cell); }
struct Finalization {
    ~Finalization() { rt().wasCutShort ? rt().requestPendingWork() : void(); }
    SetForScope<bool> goesOn { rt().finalizesAfterInterrupt, rt().wasCutShort };
};
void callFinalizer(JSCell* cell)
{
    Finalization finalization;
    if (auto slot = typeOf(cell)->tp_finalize)
        slot(cell);
}
void markAsFinalized(JSCell* cell)
{
    TRY_VOID(collector().isCollecting || isForeign(cell) || typeOf(cell)->has(HaveGC));
    collector().finalized.add(cell);
    lifeOf(cell) |= isCounting(cell) * Life::isSpecial;
}

static bool showsWeakRefs(JSCell* target) { return rt().extensions && target->isObject() && !isForeign(target) && typeOf(target)->native && typeOf(target)->weakListOffset > typeOf(target)->layout.classInfo->staticClassSize - 8; }
static void unlinkIf(JSCell* target, const auto& predicate)
{
    auto found = collector().weakRefs.find(target);
    TRY_VOID(found != collector().weakRefs.end());
    for (PyWeakRef** link = &found->value; PyWeakRef* ref = *link;) {
        if (predicate(ref))
            ref->target = nullptr, *link = ref->next;
        else
            link = &ref->next;
    }
    if (showsWeakRefs(target))
        weakRefsDidChange(target, found->value);
    if (!found->value)
        collector().weakRefs.remove(found);
}

static void callCallbacksOfGarbage(std::span<PyWeakRef* const> refs)
{
    Finalization finalization;
    MarkedArgumentBuffer alive;
    for (PyWeakRef* ref : refs)
        isDead(ref) ? void() : alive.appendWithCrashOnOverflow(noted(ref));
    for (JSValue ref : spanOf(alive)) {
        if (JSValue callback = as<PyWeakRef>(ref)->callback; !SUCCEEDS(call(callback, ref)))
            reportUnraisable("Exception ignored on calling weakref callback %R", callback);
        forgetOnce(ref), settle();
    }
}

void clearWeakRefs(JSCell* target, bool callsCallbacks)
{
    PoolScope scope;
    MarkedArgumentBuffer pairs;
    unlinkIf(target, [&](PyWeakRef* ref) { return callsCallbacks && !isDead(ref) && (ref->callback || !typeOf(ref)->spec) ? pairs.appendWithCrashOnOverflow(noted(ref)), pairs.appendWithCrashOnOverflow(ref->callback.take()) : void(), true; });
    for (size_t i = 0; i < pairs.size(); i += 2) {
        if (JSValue callback = pairs.at(i + 1); callback && !SUCCEEDS(call(callback, pairs.at(i))))
            reportUnraisable("Exception ignored while calling weakref callback %R", callback);
    }
}

static void deallocate(JSCell* cell)
{
    if (cell == rt().interruptOfRun)
        rt().interruptOfRun = nullptr;
    if (rt().extensions && mayBeInTables(cell))
        tellExtensionsOfDeath(cell);
    TRY_VOID(needsDeallocation(cell) && (!hasDeallocator(typeOf(cell)) || deallocateNative(asObject(cell))));
    clearWeakRefs(cell);
    if (auto hook = hooksOf(cell)->willDie)
        hook(cell);
}
// What subclasses have added goes before the weak references of the base.
static void clearBeforeWeakRefs(JSCell* cell)
{
    TRY_VOID(isCounting(cell) && !isPlain(cell) && !isTypeCell(cell) && !typeOf(cell)->native);
    PyType* base = typeOf(cell);
    while (!base->spec)
        base = base->base;
    auto hook = hooksOf(cell)->clearBeforeWeakRefs;
    TRY_VOID(base->weakListOffset && (hook || base != typeOf(cell)));
    MarkedArgumentBuffer refs;
    unlinkIf(cell, [&](PyWeakRef* ref) { return refs.appendWithCrashOnOverflow(ref), true; });
    clearProperties(asObject(cell), base->dictOffset > 0 || base == typeOf(cell));
    hook ? (PoolScope(), hook(cell), clearProperties(asObject(cell))) : void();
    settle();
    for (JSValue ref : spanOf(refs) | std::views::reverse)
        as<PyWeakRef>(ref)->next = std::exchange(collector().weakRefs.add(cell, nullptr).iterator->value, as<PyWeakRef>(ref));
}
void tellOfDeath(JSCell* cell)
{
    Finalization finalization;
    clearBeforeWeakRefs(cell);
    if (!cell->isObject() || !hasOwnDeallocator(nativeTypeOf(cell)))
        clearWeakRefs(cell);
    TRY_VOID(!rt().watchedKinds || !mayBeInTables(cell) || (tellWatchersOfDeath(cell), drainPool(), settle(), !isCounting(cell) || countOf(cell) == 1));
    deallocate(cell);
    if (!collector().finalized.isEmpty())
        collector().finalized.remove(cell);
}

void watch(JSCell* cell)
{
    if (!isCounting(cell))
        return rt().owners.addEarly(cell), void(rt().reliesOnMarker = true);
    if (auto& cells = collector().watched[0]; cells.size() == cells.capacity())
        cells.removeAllMatching(isDead);
    collector().watched[0].append({ cell, rt().birthCount++ });
}
void watchNew(JSCell* cell) { rt().attempt == Runtime::Attempt::None || !hasFinalizer(cell) || mayHaveEffects() ? watch(cell) : (forEachReference(cell, release), declareDead(cell, true)); }
using Births = UncheckedKeyHashMap<JSCell*, uint64_t*>;
static uint64_t* ownBirthOf(JSCell* cell) { return cell->type() == PyGeneratorType ? &static_cast<PyGenerator*>(cell)->birth : birthOfStream(cell); }
static uint64_t* birthOf(JSCell* cell, const Births& births) { return ownBirthOf(cell) ?: births.get(cell); }
static void forEachWatched(int upToGeneration, const auto& function)
{
    for (auto& list : std::span(collector().watched).first(upToGeneration + 1))
        TRY_VOID(std::ranges::all_of(list | std::views::reverse, function));
}
static void sortByBirth(Cells& cells)
{
    auto sorted = std::span(cells.begin(), std::stable_partition(cells.begin(), cells.end(), [](JSCell* cell) { return ownBirthOf(cell) || !isCounting(cell) || needsFinalizing(cell); }));
    Births births;
    for (JSCell* cell : sorted.first(sorted.size() > 1 ? sorted.size() : 0))
        ownBirthOf(cell) || births.add(cell, nullptr);
    size_t missing = births.size();
    forEachWatched(oldest, [&](Birth& entry) {
        if (auto found = births.find(entry); found != births.end() && !found->value)
            found->value = &entry.birth, --missing;
        return !!missing;
    });
    auto entries = WTF::map(sorted, [&](JSCell* cell) { return Birth { cell, *(birthOf(cell, births) ?: &rt().birthCount) }; });
    std::ranges::stable_sort(entries, { }, &Birth::birth), std::ranges::copy(entries, sorted.begin());
}

// Cycles

static bool hasNativePart(JSCell* cell) { return nativeTypeOf(cell)->native || (!isForeign(cell) && isModule(cell) && as<PyModule>(cell)->native); }
static ALWAYS_INLINE void visitAllReferences(JSCell* cell, const auto& function)
{
    if (rt().reliesOnMarker || rt().isFinalizing) [[unlikely]]
        forEachValueIn(cell, [&](JSValue value) ALWAYS_INLINE_LAMBDA { value && (value.isObject() || isCounting(value)) ? function(value.asCell()) : void(); }, true);
    else
        forEachReference(cell, function);
    TRY_VOID(!isPlain(cell) && cell->structure()->typeInfo().isPythonObject());
    function(typeOf(cell));
    if (cell->type() == PyCallableType && cell->classInfo() == PyForm::info() && static_cast<PyForm*>(cell)->function)
        function(static_cast<PyForm*>(cell)->function);
    if (rt().extensions && hasNativePart(cell))
        std::ranges::for_each(referentsOfNative(asObject(cell)), function);
}

// The references from C that the cells do not explain.
static UncheckedKeyHashMap<JSCell*, ssize> explainedReferences(const auto& forEachCell, bool tellsMarker = false)
{
    UncheckedKeyHashMap<JSCell*, ssize> result;
    UncheckedKeyHashMap<PyType*, ssize> instances;
    TRY(hasReferencesFromC());
    forEachCell([&](JSCell* cell) {
        TRY_VOID(!isPlain(cell) && cell->structure()->typeInfo().isPythonObject() && hasNativePart(cell));
        bool tellsType = false;
        Cells children = referentsOfNative(asObject(cell), WTF::move(tellsType));
        for (JSCell* child : children)
            ++result.add(child, 0).iterator->value;
        if (tellsMarker && !children.isEmpty())
            rt().owners.referentsOfNatives.add(cell, WTF::move(children));
        if (PyType* type = typeOf(cell); tellsType && ++instances.add(type, 0).iterator->value == type->instancesToDeallocate)
            ++result.add(type, 0).iterator->value;
    });
    return result;
}

// There is one such set at a time, and only while no code runs.
struct Marked {
    ALWAYS_INLINE void add(JSCell* cell) { isPrivate(cell) ? void(lifeOf(cell) |= Life::isMarked) : others.addVoid(cell); }
    ALWAYS_INLINE bool contains(JSCell* cell) { return isPrivate(cell) ? lifeOf(cell) & Life::isMarked : others.contains(cell); }
    ALWAYS_INLINE bool remove(JSCell* cell) { return isPrivate(cell) ? std::exchange(lifeOf(cell), lifeOf(cell) & ~Life::isMarked) & Life::isMarked : others.remove(cell); }
    Cells removeAll(const Cells& cells) { return WTF::compactMap(cells, [&](JSCell* cell) { return remove(cell) ? std::optional(cell) : std::nullopt; }); }
    UncheckedKeyHashSet<JSCell*> others;
};
static bool mayBeInCycle(JSCell* cell) { return cell->type() != PyObjectType || (typeOf(cell) == ty().frame ? !static_cast<PyFrame*>(cell)->generator : typeOf(cell)->has(HaveGC) || !typeOf(cell)->spec); }

static PyFrame* frameIfGenerator(JSCell* cell) { return cell->type() == PyGeneratorType ? static_cast<PyGenerator*>(cell)->frame.get() : nullptr; }

// What survives a collection of CPython goes behind something that refers to it, and so is finalized later.
static void visitAllReachable(Cells& reachable, int generation, const auto& reach)
{
    Births births;
    forEachWatched(generation, [&](Birth& entry) { return isDead(entry) || births.add(entry, &entry.birth), true; });
    std::priority_queue<std::pair<uint64_t, JSCell*>, std::vector<std::pair<uint64_t, JSCell*>>, std::greater<>> waiting;
    for (uint64_t position = 0;; waiting.pop()) {
        while (!reachable.isEmpty()) {
            JSCell* cell = reachable.takeLast();
            if (uint64_t* birth = births.isEmpty() ? nullptr : needsFinalizing(cell) ? birthOf(cell, births) : birthOfStream(cell))
                waiting.push({ *birth = *birth < position ? rt().birthCount++ : *birth, cell });
            else
                visitAllReferences(cell, reach);
        }
        TRY_VOID(!waiting.empty());
        position = waiting.top().first;
        visitAllReferences(waiting.top().second, reach);
    }
}

// By the counts. Those that JavaScript may have are taken for unreachable from elsewhere, if `trusts` and the marker has said so.
static NEVER_INLINE Cells unreachableAmong(const Cells& candidates, bool trusts, int generation = -1)
{
    using Life::full, Life::isMarked, Life::one;
    Marked unreached;
    UncheckedKeyHashMap<JSCell*, ssize> largeCounts;
    auto explained = explainedReferences([&](const auto& function) { std::ranges::for_each(candidates, function); });
    bool hasTypes = false, involvesC = hasReferencesFromC();
    auto lives = candidates.map([&](JSCell* cell) {
        ssize fromC = involvesC ? countFromC(cell) : 0, explainedFromC = fromC ? explained.get(cell) : 0;
        hasTypes |= isTypeCell(cell);
        if (!isPrivate(cell))
            return !trusts || generation >= 0 || fromC > explainedFromC ? void() : unreached.add(cell), lifeOf(cell);
        ssize count = countOf(cell) - std::min(fromC, explainedFromC) + (!trusts && isTypeCell(cell));
        if (count >= full / one)
            largeCounts.add(cell, count);
        return std::exchange(lifeOf(cell), lifeOf(cell) % one | isMarked | std::min<ssize>(count * one, full));
    });
    auto explain = [&](JSCell* child) ALWAYS_INLINE_LAMBDA {
        if (uint8_t& life = lifeOf(child); (life & (isMarked | Life::isLent)) == isMarked)
            life >= full ? void(--largeCounts.find(child)->value) : void(life -= (life >= one) * one);
    };
    for (JSValue* place : collector().stateOfGarbage)
        generation == oldest ? explain(place->asCell()) : void();
    for (JSCell* cell : candidates) {
        traverse(cell, explain);
        if (PyFrame* frame = frameIfGenerator(cell))
            std::ranges::for_each(std::array<JSValue, 3> { frame->code, frame->function, frame->locals }, [&](JSValue same) { isCounting(same) ? explain(same.asCell()) : void(); });
    }
    auto keepType = [&](JSCell* cell) {
        if (PyType* type = !unreached.contains(cell) && cell->structure()->typeInfo().isPythonObject() ? typeOf(cell) : nullptr; type && unreached.contains(type))
            isPrivate(type) ? void(lifeOf(type) = lifeOf(type) % one | one) : void(unreached.remove(type));
    };
    if (trusts && generation < oldest && hasTypes)
        collector().hasOlderSuspects ? rt().owners.forEach(permanent, keepType) : generation < 0 ? rt().owners.forEachRecent(keepType) : void();
    Cells reachable;
    for (auto [cell, life] : std::views::zip(candidates, lives)) {
        bool isReachable = !isPrivate(cell) ? !unreached.contains(cell) : lifeOf(cell) >= full ? largeCounts.get(cell) > 0 : lifeOf(cell) >= one;
        if (lifeOf(cell) = life; isReachable)
            reachable.append(cell);
        else
            unreached.add(cell);
    }
    visitAllReachable(reachable, generation, [&](JSCell* child) ALWAYS_INLINE_LAMBDA { unreached.remove(child) ? reachable.append(child) : void(); });
    return unreached.removeAll(candidates);
}

static const char* fileOf(JSCell* cell) { return isTypeCell(cell) ? asType(cell)->spec && asType(cell)->has(HeapType) ? asType(cell)->spec->file : nullptr : isModule(cell) ? as<PyModule>(cell)->file : nullptr; }
static void visitAllReachableAtExit(Cells& reachable, const auto& reach)
{
    UncheckedKeyHashMap<const char*, Cells> dormant;
    Vector<std::tuple<JSValue*, JSValue, const char*>> state;
    auto wake = [&](JSCell* cell) {
        reach(cell);
        for (JSCell* part : dormant.take(TRY_VOID(fileOf(cell))))
            isPrivate(part) ? reach(part) : reachable.append(part);
    };
    forEachOwnedSlot([&](JSValue& slot, const char* owner) {
        if (!isValidIndex(owner - endings, numberOfEndings))
            dormant.add(owner, Cells { }).iterator->value.append(slot.asCell()), state.append({ &slot, std::exchange(slot, { }), owner });
    });
    reachable.removeAllMatching([&](JSCell* cell) -> bool {
        dormant.add(TRY(isTypeCell(cell) ? fileOf(cell) : nullptr), Cells { }).iterator->value.append(cell);
        if (auto& dict = reinterpret_cast<JSValue&>(asType(cell)->dictIfFilled); isCounting(dict) && !asType(cell)->has(ImmutableType))
            state.append({ &dict, dict, fileOf(cell) });
        return true;
    });
    std::ranges::for_each(Cells(reachable), wake);
    forEachRoot([&](JSCell* cell) { isCounting(cell) ? wake(cell) : void(); });
    visitAllReachable(reachable, oldest, wake);
    collector().stateOfGarbage.clear();
    for (auto [place, value, file] : state)
        *place = value, dormant.contains(file) ? collector().stateOfGarbage.append(place) : void();
}

// There is no need to count what the runtime itself leads to.
static NEVER_INLINE Cells allUnreachable(ssize& candidateCount)
{
    auto& owners = rt().owners;
    Marked unreached;
    Cells all, kept, reachable;
    auto reach = [&](JSCell* cell) ALWAYS_INLINE_LAMBDA { unreached.remove(cell) ? reachable.append(cell) : void(); };
    auto explained = explainedReferences([&](const auto& function) { owners.forEach(permanent, function); });
    owners.forEach(permanent, [&](JSCell* cell) { !isPrivate(cell) || (collector().hasFrozen && owners.generationOf(cell) == permanent) ? kept.append(cell) : mayBeInCycle(cell) ? unreached.add(cell), all.append(cell) : void(); });
    rt().isFinalizing ? void() : forEachRoot(reach);
    forEachCountedByC([&](JSCell* cell, ssize count) { count > explained.get(cell) ? reach(cell) : void(); });
    reachable.appendVector(kept), candidateCount += all.size();
    rt().isFinalizing ? visitAllReachableAtExit(reachable, reach) : visitAllReachable(reachable, oldest, reach);
    return unreachableAmong(unreached.removeAll(all), true, oldest);
}

enum { DEBUG_STATS = 1, DEBUG_COLLECTABLE = 2, DEBUG_UNCOLLECTABLE = 4, DEBUG_SAVEALL = 32 };
static PyList* garbageList() { return asList(UNTIL(EndOfGarbage, newList())); }
static PyList* callbackList() { return asList(UNTIL(EndOfCollectorCallbacks, newList())); }
static bool isVisible(JSCell*);
struct Listing {
    bool isTracked(JSValue);
    bool operator()(JSCell* cell) { return isVisible(cell) && isTracked(cell); }
    UncheckedKeyHashMap<JSCell*, bool> nestingTuples;
};
static void removeAll(Cells& cells, const Cells& removed)
{
    Marked set;
    std::ranges::for_each(removed, [&](JSCell* cell) { set.add(cell); });
    cells.removeAllMatching([&](JSCell* cell) { return set.contains(cell); });
    std::ranges::for_each(removed, [&](JSCell* cell) { set.remove(cell); });
}
static void report(int flag, const char* kind, const Cells& cells)
{
    for (Listing isListed; JSCell* cell : collector().debugFlags & flag ? cells.span() : std::span<JSCell* const> { })
        isListed(cell) ? writeToStderr(format("gc: %s <%s %p>\n", kind, typeOf(cell), cell)) : void();
}
static void releaseOrphans() { std::ranges::for_each(std::exchange(collector().orphans, { }), releaseInOrder), settle(); }

static Cells takeAllFrom(Cells& garbage, const auto& isRoot)
{
    Cells result = WTF::compactMap(garbage, [&](JSCell* cell) { return isRoot(cell) ? std::optional(cell) : std::nullopt; });
    TRY(!result.isEmpty());
    Marked remaining;
    removeAll(garbage, result), std::ranges::for_each(garbage, [&](JSCell* cell) { remaining.add(cell); });
    for (size_t i = 0; i < result.size(); ++i)
        visitAllReferences(result[i], [&](JSCell* child) { remaining.remove(child) ? result.append(child) : void(); });
    return garbage = remaining.removeAll(garbage), result;
}

void clearProperties(JSObject* object, bool onlySlots)
{
    Runtime::PropertyOrder order;
    Vector<std::pair<PropertyOffset, RefPtr<UniquedStringImpl>>, 16> properties;
    findOrder(object->structure(), typeOf(object), order);
    object->structure()->forEachProperty(vm(), [&](auto& entry) { return onlySlots && (!entry.attributes() || entry.key() == rt().dictKey) ? void() : properties.append({ entry.offset(), entry.key() }), true; });
    std::ranges::sort(properties, { }, [&](auto& property) { return std::pair { std::find(order.offsets, order.offsets + order.count, property.first), property.first }; });
    for (auto& [offset, key] : properties)
        didReplace(object, object->getDirect(offset), { }), object->putDirectWithoutBarrier(offset, None);
    VM::DeletePropertyModeScope mode(vm(), VM::DeletePropertyMode::IgnoreConfigurable);
    for (DeletePropertySlot slot; auto& [offset, key] : properties)
        key == rt().dictKey || JSObject::deleteProperty(object, global(), key.get(), slot);
}

static Cells candidatesUpTo(int generation)
{
    Cells result;
    return rt().owners.forEach(generation, [&](JSCell* cell) { mayBeInCycle(cell) ? result.append(cell) : void(); }), result;
}
static Cells withNewcomers(const Cells& garbage)
{
    Cells result = candidatesUpTo(0);
    return removeAll(result, garbage), result.appendVector(garbage), result;
}

static bool isDeallocatedByC(JSCell* cell) { return isCounting(cell) && cell->isObject() && hasDeallocator(nativeTypeOf(cell)); }
static void clearGarbage(Cells garbage, bool isDoomed, bool isLast, const UncheckedKeyHashSet<JSCell*>& outsideOfCycles)
{
    auto& held = collector().held;
    // What C has made dies when its count says so.
    Cells natives, done = garbage;
    for (JSCell* cell : rt().extensions ? garbage.span() : std::span<JSCell* const> { })
        cell->structure()->typeInfo().isPythonObject() && !outsideOfCycles.contains(cell) ? clearNative(asObject(cell)), settle() : void();
    garbage.removeAllMatching([&](JSCell* cell) { return isDeallocatedByC(cell) && (natives.append(cell), true); });
    for (JSCell* cell : natives)
        isLent(cell) ? takeBack(cell), release(cell) : void();
    bool mayBeSeen = isDoomed || !natives.isEmpty() || garbage.containsIf([](JSCell* cell) { return cell->structure()->typeInfo().isPythonObject() && isExactly(cell, ty().memoryview); });
    for (JSCell* cell : tidily(garbage))
        deallocate(cell), settle();
    settle();
    if (isLast && !collector().stateOfGarbage.isEmpty())
        ty().object->modified();
    for (JSValue* place : isLast ? std::exchange(collector().stateOfGarbage, { }) : Vector<JSValue*> { })
        isCounting(*place) ? held.append(std::exchange(*place, { }).asCell()) : void();
    if (!isLast)
        held.shrink(held.size() - done.size());
    for (JSCell* cell : garbage)
        cell->type() == DerivedArrayType && isLent(cell) && asList(cell)->resize(0);
    for (JSCell* cell : garbage)
        isPrivate(cell) || !isForeign(cell) ? mayBeInTables(cell) && collector().finalized.remove(cell), declareDead(cell, mayBeSeen) : void();
    if (!isLast)
        done.removeAllMatching(isDead), collector().orphans.appendVector(done);
    for (JSCell* cell : garbage) {
        if (PyDict* dict = isTypeCell(cell) ? asType(cell)->dictIfFilled.get() : nullptr; dict && !isDead(dict))
            dict->clear();
    }
    for (JSCell* cell : garbage)
        releaseReferences(cell, [](JSCell* child) { return !isDead(child); }, collector().orphans);
    natives.removeAllMatching([&](JSCell* cell) { return outsideOfCycles.contains(cell); });
    for (JSCell* cell : natives)
        clearProperties(asObject(cell));
    for (JSCell* cell : natives.isEmpty() ? natives : (natives.appendVector(garbage), natives))
        isNativeDict(cell) ? asDict(cell)->clear() : cell->type() == PySetType ? as<PySet>(cell)->clear() : void(cell->isObject() && nativeTypeOf(cell)->has(ListSubclass) && asList(cell)->resize(0));
}

// Deallocators find what they refer to as it was, unless it refers back.
static void clearFromTheTop(Cells garbage, bool isDoomed, bool isLast)
{
    struct Node {
        Vector<unsigned> children;
        unsigned index { 0 }, lowest { 0 }, visited { 0 }, component { UINT_MAX };
    };
    struct Component {
        Vector<unsigned, 1> members;
        unsigned depth { 0 };
    };
    Vector<Node> nodes(garbage.containsIf(isDeallocatedByC) ? garbage.size() : 0);
    Vector<Component> components;
    UncheckedKeyHashMap<JSCell*, unsigned> places;
    UncheckedKeyHashSet<JSCell*> outsideOfCycles;
    for (unsigned i = 0; i < nodes.size(); ++i)
        places.add(garbage[i], i + 1);
    for (unsigned i = 0; i < nodes.size(); ++i)
        visitAllReferences(garbage[i], [&](JSCell* child) { places.contains(child) ? nodes[i].children.append(places.get(child) - 1) : void(); });
    Vector<unsigned> path, open;
    for (unsigned first = 0, count = 0; first < nodes.size(); ++first) {
        for (nodes[first].index ? void() : path.append(first); !path.isEmpty();) {
            Node& node = nodes[path.last()];
            if (!node.index)
                node.index = node.lowest = ++count, open.append(path.last());
            if (node.visited < node.children.size()) {
                if (unsigned child = node.children[node.visited]; !nodes[child].index)
                    path.append(child);
                else if (++node.visited; nodes[child].component == UINT_MAX)
                    node.lowest = std::min(node.lowest, nodes[child].lowest);
                continue;
            }
            if (unsigned root = path.takeLast(); node.lowest == node.index) {
                for (components.append({ }); node.component == UINT_MAX; components.last().members.append(open.takeLast()))
                    nodes[open.last()].component = components.size() - 1;
                if (components.last().members.size() == 1 && !node.children.contains(root) && isDeallocatedByC(garbage[root]) && !isLent(garbage[root]))
                    outsideOfCycles.add(garbage[root]);
            }
        }
    }
    Vector<Cells> layers(1);
    for (auto& component : components | std::views::reverse) {
        bool hasDeallocators = component.members.containsIf([&](unsigned i) { return isDeallocatedByC(garbage[i]); });
        for (unsigned child : component.members | std::views::transform([&](unsigned i) { return nodes[i].children.span(); }) | std::views::join) {
            if (auto& other = components[nodes[child].component]; &other != &component)
                other.depth = std::max(other.depth, component.depth + (hasDeallocators && !outsideOfCycles.contains(garbage[child])));
        }
        layers.grow(std::max<size_t>(layers.size(), component.depth + 1));
    }
    for (unsigned i = 0; i < garbage.size(); ++i)
        layers[nodes.isEmpty() ? 0 : components[nodes[i].component].depth].append(garbage[i]);
    if (!isLast || layers.size() > 1)
        removeAll(collector().held, garbage), std::ranges::for_each(layers | std::views::reverse, [](auto& layer) { collector().held.appendVector(layer); });
    for (auto& layer : layers) {
        bool isLastLayer = isLast && &layer == &layers.last();
        clearGarbage(WTF::move(layer), isDoomed, isLastLayer, outsideOfCycles), isLastLayer ? void() : releaseOrphans();
    }
}

static NEVER_INLINE void dispose(Cells garbage, int generation, Statistics& statistics, bool isDoomed = false)
{
    rt().owners.hasChangedClasses = false;
    auto& held = collector().held;
    Listing isListed;
    sortByBirth(garbage);
    collector().seen = garbage;
    Cells uncollectable = rt().extensions ? takeAllFrom(garbage, [](JSCell* cell) { return cell->isObject() && hasLegacyFinalizer(nativeTypeOf(cell)); }) : Cells { };
    report(DEBUG_COLLECTABLE, "collectable", garbage);
    UncheckedKeyHashSet<JSCell*> doomedRefs;
    for (JSCell* cell : garbage)
        isWeakRef(cell) ? doomedRefs.addVoid(cell) : void();
    Vector<PyWeakRef*> refs;
    for (JSCell* cell : garbage)
        mayBeInTables(cell) ? unlinkIf(cell, [&](PyWeakRef* ref) { return ref->callback && (doomedRefs.contains(ref) ? void() : refs.append(ref), true); }) : void();
    callCallbacksOfGarbage(refs);
    statistics.collected += std::ranges::count_if(refs, isDead);
    bool involvesJavaScript = garbage.containsIf(std::not_fn(isPrivate)), didRunCode = !refs.isEmpty() || involvesJavaScript || garbage.containsIf([](JSCell* cell) { return !isDead(cell) && hasFinalizer(cell); });
    collector().hasFinalizedLoans |= involvesJavaScript && !isDoomed;
    SetForScope isClearingLoans(rt().owners.isClearingLoans, isDoomed &= involvesJavaScript);
    for (JSCell* cell : garbage) {
        if (PoolScope scope; !isDead(cell) && (hasFinalizer(cell) || ((cell->type() == PyGeneratorType || (didRunCode && cell->type() == PyObjectType && typeOf(cell)->tp_finalize)) && !collector().finalized.contains(cell))))
            didRunCode = true, retain(cell), held.append(cell), markAsFinalized(cell), callFinalizer(cell), release(held.takeLast()), scope.reset(), settle();
    }
    auto spareResurrected = [&](ssize ignored = 0) {
        garbage.removeAllMatching(isDead), uncollectable.removeAllMatching(isDead);
        TRY_VOID(!isDoomed);
        Cells resurrected = garbage, unreachable = generation == oldest ? allUnreachable(ignored) : generation < 0 || rt().owners.hasChangedClasses ? unreachableAmong(garbage, false) : unreachableAmong(withNewcomers(garbage), true, 0);
        UncheckedKeyHashSet<JSCell*> newcomers;
        Cells unknown = (removeAll(unreachable, uncollectable), unreachable);
        removeAll(unknown, garbage), newcomers.addAll(unknown);
        takeAllFrom(unreachable, [&](JSCell* cell) { return newcomers.contains(cell) && (needsFinalizing(cell) || isListed(cell)); });
        removeAll(resurrected, unreachable), removeAll(garbage, resurrected), removeAll(unreachable, garbage), garbage.appendVector(unreachable);
    };
    if (settle(); collector().mayBeLast && !deathsCanBeObserved())
        return collector().seen.clear(), collector().stateOfGarbage.clear();
    if (didRunCode)
        spareResurrected();
    if (rt().watchedKinds && !(collector().debugFlags & DEBUG_SAVEALL))
        std::ranges::for_each(garbage, [&](JSCell* cell) { !isDead(cell) && mayBeInTables(cell) ? tellWatchersOfDeath(cell) : void(); }), settle(), spareResurrected();
    size_t withoutFrames = garbage.size();
    for (size_t i = collector().debugFlags & DEBUG_SAVEALL ? 0 : withoutFrames; i--;) {
        if (PyFrame* frame = frameIfGenerator(garbage[i]); frame && !isUnique(frame))
            as<PyGenerator>(garbage[i])->finish(frame->lasti()), garbage.appendList<JSCell*>({ frame, frame->savedSlots });
    }
    if (garbage.size() > withoutFrames)
        settle(), spareResurrected();
    std::ranges::for_each(held = garbage, retain);
    statistics.collected += std::ranges::count_if(garbage, std::ref(isListed));
    statistics.uncollectable += std::ranges::count_if(uncollectable, std::ref(isListed));
    for (JSCell* cell : garbage) {
        if (auto* ref = static_cast<PyWeakRef*>(cell); isWeakRef(cell) && ref->target)
            unlinkIf(ref->target, [&](PyWeakRef* other) { return other == ref; });
        isPlain(cell) ? void() : unlinkIf(cell, [](PyWeakRef*) { return true; });
    }
    if (collector().debugFlags & DEBUG_SAVEALL) {
        for (JSCell* cell : std::exchange(garbage, { }))
            isListed(cell) && garbageList()->append(cell);
    }
    // Instances need the state of their modules.
    if (Cells later = rt().extensions ? takeAllFrom(garbage, [](JSCell* cell) { return isModule(cell) && as<PyModule>(cell)->native; }) : Cells { }; !later.isEmpty())
        clearFromTheTop(std::exchange(garbage, WTF::move(later)), isDoomed, false);
    clearFromTheTop(WTF::move(garbage), isDoomed, true);
    report(DEBUG_UNCOLLECTABLE, "uncollectable", uncollectable);
    for (JSCell* cell : uncollectable)
        isListed(cell) && ((collector().debugFlags & DEBUG_SAVEALL) || hasLegacyFinalizer(nativeTypeOf(cell))) && garbageList()->append(cell);
    held.removeAllMatching(isDead), collector().seen.clear();
    collector().orphans.appendVector(std::exchange(held, { }));
    releaseOrphans();
}

static PyDict* describe(JSString* firstKey, ssize first, const Statistics& statistics)
{
    PyDict* result = newDict();
    for (auto [name, value] : { std::pair { firstKey, pyInt(first) }, { ID(collected), pyInt(statistics.collected) }, { ID(uncollectable), pyInt(statistics.uncollectable) }, { ID(candidates), pyInt(statistics.candidates) }, { ID(duration), pyFloat(statistics.duration) } })
        result->set(name, value);
    return result;
}
static void invokeCallbacks(JSString* phase, int generation, const Statistics& statistics)
{
    PyDict* info = TRY_VOID(!collector().isQuiet && callbackList()->size() ? describe(ID(generation), generation, statistics) : nullptr);
    for (ssize i = 0, mark = pool.size; i < callbackList()->size(); ++i, drainPool(mark)) {
        if (JSValue callback = noted(callbackList()->at(i)); !call(callback, phase, info))
            reportUnraisable("Exception ignored while calling GC callback %R", callback);
    }
}
static Cells listedCells(int first, int last)
{
    Cells result;
    Listing isListed;
    rt().owners.forEach(last, [&](JSCell* cell) { rt().owners.generationOf(cell) >= first && isListed(cell) ? result.append(cell) : void(); });
    return result;
}

PyList* allInstancesOf(PyType* type)
{
    PyList* result = newList();
    DeferGC deferGC(vm());
    rt().owners.forEach(permanent, [&](JSCell* cell) { cell->isObject() && cell != result && (!type || nativeTypeOf(cell) == type) && result->append(cell); });
    return result;
}

static bool hasGarbage() { return collector().suspects.size() + collector().doomed.size() + collector().orphans.size() + collector().callbacks.size(); }
static Cells confirm(Cells& suspects)
{
    suspects.removeAllMatching([](JSCell* cell) { return isDead(cell) || (isPrivate(cell) && !mayBeInCycle(cell)); });
    return unreachableAmong(std::exchange(suspects, { }), true);
}
static void disposeOfSuspects(Statistics& statistics)
{
    callCallbacksOfGarbage(std::exchange(collector().callbacks, { }));
    releaseOrphans();
    for (Cells* cells : { &collector().doomed, &collector().suspects })
        cells->isEmpty() ? void() : dispose(confirm(*cells), -1, statistics, cells == &collector().doomed);
    collector().hasOlderSuspects &= hasGarbage();
}

// What JavaScript has let go of is found along with the cycles.
static void runMarker(CollectionScope scope, Statistics& statistics)
{
    auto& owners = rt().owners;
    TRY_VOID(!vm().heap.isDeferred());
    if (scope == CollectionScope::Full && rt().reliesOnMarker)
        vm().heap.preventCollection(), vm().heap.allowCollection(), owners.explainedByNatives = explainedReferences([&](const auto& function) { owners.forEach(permanent, function); }, true);
    if (!rt().depthBelowJS)
        vm().finalizeSynchronousJSExecution();
    collector().sweptCount = 0, collector().hasFinalizedLoans = false;
    vm().clearLastException(), Departure(), scope == CollectionScope::Full ? vm().heap.completeAllJITPlans() : void(), clearUnusedParts(), vm().heap.collectSync(scope);
    owners.referentsOfNatives.clear(), owners.explainedByNatives.clear();
    if (ASSERT_ENABLED && Options::verifyPythonLifetimes())
        verifyLoans();
    if (rt().reliesOnMarker)
        statistics.collected += collector().sweptCount, disposeOfSuspects(statistics);
}

static NEVER_INLINE ssize collect(int generation, bool isRequested)
{
    auto& state = collector();
    TRY(!state.isCollecting);
    SetForScope isCollecting(state.isCollecting, true);
    ErrorSaver saver;
    SetForScope collectingFrame(rt().collectingFrame, vm().topCallFrame);
    rt().collectingThread = serialNumberOf(rt().thread);
    Statistics statistics { };
    invokeCallbacks(ID(start), generation, statistics);
    Nanoseconds start = monotonicTime();
    disposeOfSuspects(statistics);
    if (state.debugFlags & DEBUG_STATS) {
        writeToStderr(format("gc: collecting generation %d...\ngc: objects in each generation: %zd %zd %zd\ngc: objects in permanent generation: %zd\n", generation, listedCells(0, 0).size(), listedCells(1, 1).size(),
            listedCells(oldest, oldest).size(), listedCells(permanent, permanent).size()));
    }
    std::fill_n(state.counts, generation + 1, 0);
    state.counts[std::min(generation + 1, oldest)] += generation < oldest;
    rt().roomForObjects = state.thresholds[0] ?: ssizeMax, state.dueGeneration = { };
    Cells garbage;
    settle();
    if (bool hasRoom = !hasLimitOnMemory || hasRoomForTables((generation == oldest ? rt().owners.blocks.size() : rt().owners.touched[generation].size()) * MarkedBlock::blockSize); hasRoom && generation == oldest)
        garbage = allUnreachable(statistics.candidates);
    else if (hasRoom) {
        statistics.candidates = (garbage = candidatesUpTo(generation)).size();
        garbage = unreachableAmong(garbage, true, generation);
    }
    rt().owners.promote(generation, std::min(generation + 1, oldest));
    dispose(WTF::move(garbage), generation, statistics);
    if (generation == oldest)
        state.watched[oldest].removeAllMatching(isDead), state.markedCount = 0;
    for (auto& watched : std::span(state.watched).first(std::min(generation + 1, oldest)) | std::views::reverse) {
        watched.removeAllMatching(isDead);
        state.longLivedPending += !!generation * watched.size();
        state.watched[1 + !!generation].appendVector(watched);
        watched.shrink(0);
    }
    if (generation == oldest)
        state.longLivedTotal += std::exchange(state.longLivedPending, 0) - std::min<size_t>(state.longLivedTotal, statistics.collected);
    state.hasTakenBack = false;
    if (bool isFull = generation == oldest && (rt().reliesOnMarker || vm().heap.capacity() > 64 * MB); rt().reliesOnMarker ? isFull || !rt().owners.lenders[0].isEmpty() : generation == oldest && isRequested && !rt().isFinalizing && (isFull || vm().heap.totalBytesAllocatedThisCycle() > MB))
        runMarker(isFull ? CollectionScope::Full : CollectionScope::Eden, statistics);
    if (generation == oldest && isRequested && state.hasFinalizedLoans)
        runMarker(CollectionScope::Full, statistics);
    if (ssize ignored; generation == oldest && state.hasTakenBack)
        dispose(allUnreachable(ignored), oldest, statistics);
    measureAfterCollection();
    Nanoseconds stop = monotonicTime();
    statistics.duration = timeToSeconds(stop - start);
    if (state.debugFlags & DEBUG_STATS)
        writeToStderr(format("gc: done, %zd unreachable, %zd uncollectable, %Us elapsed\n", statistics.collected + statistics.uncollectable, statistics.uncollectable, formatObject(pyFloat(statistics.duration), STR(".4f"))));
    ssize heapSize = generation == oldest ? statistics.candidates : state.estimatedHeapSize + !generation * statistics.candidates;
    state.estimatedHeapSize = std::max<ssize>(heapSize - statistics.collected, 0);
    auto& all = rt().collections;
    Statistics total = all.last(generation);
    ++all.version, WTF::storeStoreFence(), ++all.counts[generation];
    all.last(generation) = { start, stop, total.collections + 1, total.collected + statistics.collected, total.uncollectable + statistics.uncollectable, total.candidates + statistics.candidates, heapSize, total.duration + statistics.duration };
    WTF::storeStoreFence(), ++all.version;
    invokeCallbacks(ID(stop), generation, statistics);
    return statistics.collected + statistics.uncollectable;
}
ssize collectGarbage() { return collect(oldest, true); }
bool collectForLackOfFiles()
{
    TRY((errno == EMFILE || errno == ENFILE) && rt().reliesOnMarker && mayHaveEffects());
    SetForScope preserveErrno(errno, errno);
    return collect(oldest, true) || collector().hasTakenBack;
}
bool takeBackLoansUntil(const ScopedLambda<bool()>& condition)
{
    TRY(rt().reliesOnMarker && !collector().isCollecting && mayHaveEffects());
    SetForScope isCollecting(collector().isCollecting, true);
    Statistics statistics { };
    return std::ranges::any_of(std::array { CollectionScope::Eden, CollectionScope::Full }, [&](CollectionScope scope) { return runMarker(scope, statistics), condition(); });
}
ssize collectGarbageQuietly() { return SetForScope(collector().isQuiet, true), collectGarbage(); }
bool isCollectingGarbage() { return collector().isCollecting; }
ssize collectGarbageIfEnabled() { return collector().isEnabled ? collectGarbage() : 0; }

static void considerCollection()
{
    auto& state = collector();
    rt().roomForObjects = state.thresholds[0] ?: ssizeMax;
    int generation = state.counts[2] > state.thresholds[2] && state.longLivedPending >= state.longLivedTotal / 4 + 64 ? 2 : state.counts[1] > state.thresholds[1];
    auto matters = [](JSCell* cell) { return isCounting(cell) && !isDead(cell) && needsFinalizing(cell); };
    auto isWorthIt = [&](auto& watched) { return std::ranges::any_of(watched | std::views::reverse, matters) || (watched.removeAllMatching([](JSCell* cell) { return isCounting(cell); }), false); };
    TRY_VOID(state.isEnabled && !state.dueGeneration);
    state.watched[0].removeAllMatching([&](Birth& entry) { return isDead(entry) || (!isCounting(entry.cell) && (state.watched[oldest].append(entry), true)); });
    if (generation < oldest && !isWorthIt(state.watched[0]) && !isWorthIt(state.watched[generation]) && !callbackList()->size() && !state.debugFlags)
        return generation ? state.counts[1] = 0, ++state.counts[2] : ++state.counts[1], measureAfterCollection(), rt().owners.promote(0, 1);
    // Most of what has been allocated may be gone.
    ssize room = state.thresholds[0] - rt().owners.countYoungContainers();
    room < 0 ? void(state.dueGeneration = generation) : void(rt().roomForObjects = room + state.thresholds[0] / 2);
}
static void collectIfNeeded()
{
    auto& state = collector();
    TRY_VOID(!state.isCollecting);
    if (SetForScope isCollecting(state.isCollecting, true); hasGarbage())
        ErrorSaver(), disposeOfSuspects(rt().collections.last(oldest));
    if (state.mayDecideAnywhere = callbackList(); rt().roomForObjects < 0)
        considerCollection();
    if (auto generation = std::exchange(state.dueGeneration, { }); generation && state.isEnabled)
        collect(*generation, false);
}

void didAllocateCells(VM& vm, unsigned count)
{
    auto& runtime = *vm.pythonRuntime;
    auto& state = *runtime.collector;
    TRY_VOID((runtime.roomForObjects -= count) < 0);
    if (&runtime != currentRuntime || !runtime.thread || runtime.reliesOnMarker || !state.mayDecideAnywhere || state.isCollecting || vm.heap.isObservedByPython || (considerCollection(), state.dueGeneration))
        runtime.requestPendingWork(Runtime::Collection);
}

void markingDidConverge(VM& vm, SlotVisitor& visitor)
{
    InRuntime runtime(vm.pythonRuntime);
    auto& state = collector();
    auto isMarked = [&](JSCell* cell) { return vm.heap.isMarked(cell); };
    auto forEachTarget = [&](const auto& function) { std::ranges::for_each(vm.heap.collectionScope() == CollectionScope::Full ? copyToVector(state.weakRefs.keys()) : state.newTargets, function); };
    Cells spared;
    state.unmarked.removeAllMatching(std::not_fn(isMarked));
    state.spared[state.sparesDoomed].appendVector(std::exchange(state.unmarked, { }));
    bool involvesJavaScript = false, mayDispose = (state.isEnabled && state.thresholds[0]) || (state.isCollecting && rt().reliesOnMarker);
    rt().owners.forEachUnmarked(false, [&](JSCell* cell) {
        state.unmarked.append(cell);
        involvesJavaScript |= !isPrivate(cell);
        !mayDispose || needsFinalizing(cell) || rt().owners.referentsOfNatives.contains(cell) ? spared.append(cell) : void();
    });
    auto unlink = [&](JSCell* target, const auto& isReachable) { unlinkIf(target, [&](PyWeakRef* ref) { return ref->callback && isReachable(ref) ? state.callbacks.append(ref) : void(), true; }); };
    forEachTarget([&](JSCell* target) { isMarked(target) || isCounting(target) || !mayDispose ? void() : unlink(target, isMarked); });
    if (involvesJavaScript &= mayDispose && !spared.isEmpty())
        vm.heap.clearWeakRefsToUnmarkedCells(), rt().owners.isToldOfEdges && questionUnmarkedLoans(vm), vm.heap.isSparingCells = true;
    if (state.sparesDoomed = involvesJavaScript && !spared.containsIf(hasFinalizer); involvesJavaScript && !state.sparesDoomed)
        spared.removeAllMatching(std::not_fn(hasFinalizer));
    for (JSCell* cell : rt().owners.explainedByNatives.keys())
        spared.isEmpty() && !isMarked(cell) && !isTypeCell(cell) ? spared.append(cell) : void();
    if (!spared.isEmpty())
        return hidingEdges(visitor, [&] { std::ranges::for_each(spared, [&](JSCell* cell) { visitor.appendUnbarriered(cell); }); });
    forEachTarget([&](JSCell* target) { unlinkIf(target, [&](PyWeakRef* ref) { return !isMarked(target) || !isMarked(ref); }); });
    rt().owners.forEachUnmarked(true, [&](JSCell* cell) { state.sweptCount += state.isCollecting && (isPlain(cell) ? cell->isObject() : !isForeign(cell) && typeOf(cell)->has(HaveGC)), releaseReferences(cell, isMarked, state.orphans); });
    Cells returned = takeBackLoans();
    sortByBirth(returned), state.orphans.appendVector(returned), state.hasTakenBack |= !returned.isEmpty();
    // No count could tell that these have been picked up again.
    if (UncheckedKeyHashSet<JSCell*> all; std::exchange(vm.heap.isSparingCells, false) && !std::ranges::all_of(state.spared | std::views::join, isPrivate)) {
        for (all.addAll(state.spared[0]), all.addAll(state.spared[1]); JSCell* cell : state.spared | std::views::join)
            unlink(cell, [&](JSCell* ref) { return !all.contains(ref); });
    }
    state.hasOlderSuspects = !state.suspects.isEmpty() || !state.doomed.isEmpty();
    if (mayDispose)
        state.suspects.appendVector(state.spared[0]), state.doomed.appendVector(state.spared[1]);
    state.unmarked.clear(), state.spared[0].clear(), state.spared[1].clear();
    state.finalized.removeIf(std::not_fn(isMarked)), rt().spilledCounts.removeIf([&](auto& entry) { return !isMarked(entry.key); });
    if (mayDispose)
        rt().owners.promote(0, 1), state.watched[1].appendVector(std::exchange(state.watched[0], { }));
    state.watched[0].removeAllMatching(std::not_fn(isMarked)), state.watched[1].removeAllMatching(std::not_fn(isMarked));
    state.watched[oldest].removeAllMatching(std::not_fn(isMarked), vm.heap.collectionScope() == CollectionScope::Full ? 0 : state.markedCount);
    state.markedCount = state.watched[oldest].size();
    state.newTargets.clear();
    forgetDeadStorage();
    forgetDeadStrings(), forgetDeadInternedStrings();
    if (rt().stringsToRelease.isEmpty())
        rt().stringsToRelease = std::exchange(rt().displacedStrings[1], std::exchange(rt().displacedStrings[0], { }));
    rt().hasCollectedStrings = true;
    forgetDeadLayouts();
    forgetDeadAllocations();
    rt().mayShrinkStack = true;
    std::ranges::fill(rt().sharedAttributeCache, Runtime::SharedCacheEntry { });
    std::ranges::fill(rt().propertyOrders, Runtime::PropertyOrder { });
    std::ranges::fill(rt().dictTemplates, Runtime::DictTemplate { });
    rt().futuresWithPromises.removeIf(std::not_fn(isMarked));
    rt().watchedPrototypes.removeIf([&](auto& entry) { return !isMarked(entry.key); });
    rt().foreign = { }, rt().oddKeys.removeIf([&](auto& entry) { return entry.value.keys || !isMarked(entry.key) || !isMarked(entry.value.storage); });
    hasGarbage() ? rt().requestPendingWork(Runtime::Collection) : vm.recountPythonFrames();
}

bool runPendingWork(bool collects)
{
    if (rt().attempt != Runtime::Attempt::None || rt().isFindingType || rt().isUnobserved)
        return true;
    rt().hasPendingWork &= !collects * Runtime::Collection;
    yieldToOtherThreads();
    TRY(checkTerminationSlow());
    if (!rt().depthBelowJS)
        vm().finalizeSynchronousJSExecution();
    if (collects && std::exchange(rt().owners.postponedAt, { }))
        Departure(), vm().heap.collectIfNecessaryOrDefer();
    if (collects && rt().owners.unreportedBytes)
        Departure(), vm().heap.reportExtraMemoryAllocated(static_cast<JSCell*>(nullptr), std::exchange(rt().owners.unreportedBytes, 0));
    collects ? freeAbandonedStorage(vm(), true), collectIfNeeded() : void();
    TRY(!hasLimitOnMemory || checkMemory());
    if (JSValue error = rt().deferredError.take() ?: rt().asynchronousError.take())
        return isException(error) ? restoreError(error) : raiseObject(error), currentError()->isAsynchronous = true, false;
    if (rt().errorForCaller && rt().depthBelowJS <= rt().depthOfCaller)
        return restoreError(rt().errorForCaller.take());
    noticeChangesOfClasses();
    return runSignalHandlers() && (!rt().hasPendingCalls || runPendingCalls()) && (runScriptOfDebugger(), true);
}

JSValue afterPendingWork(Owned result)
{
    TRY_OR(return (release(result.value), JSValue()), unlessDeferred(true));
    TRY_OR(return result.value, result.value && (rt().hasPendingWork & Runtime::Events));
    auto caller = frameInfoAt();
    bool entersContext = caller && caller->lasti > 0 && caller->code->instructionAt(caller->lasti / 2 - 1).op == Op::LOAD_SPECIAL;
    return entersContext || runPendingWork(false) ? drainPool(), settle(), result.value : (release(result.value), JSValue());
}

// Exiting

bool deathsCanBeObserved()
{
    TRY(collector().hasObservers);
    Cells all;
    auto hasOddKeys = [](PyDict* dict) { return dict && (!dict->isNative() || !dict->table->hasOnlyStringKeys); };
    auto onlyTidiesUp = [](JSValue callback) -> bool {
        TRY_OR(return forgetsClass(callback), isFunction(callback) && !hasEverMonitored());
        auto* function = as<PyFunction>(callback);
        auto is = [&](JSString* module, ASCIILiteral name) { return function->module == module && view(asStr(function->code()->qualname)) == name; };
        if (is(ID(logging), "_removeHandlerRef"_s))
            return isExactList(orNone(function->globals->get(ID(_handlerList)))) && typeOf(orNone(function->globals->get(ID(_lock))))->spec;
        TRY((is(ID(_weakrefset), "WeakSet.__init__.<locals>._remove"_s) || is(ID(weakref), "WeakKeyDictionary.__init__.<locals>.remove"_s)) && function->defaults && function->defaults->size() == 1 && isWeakRef(function->defaults->at(0)));
        JSCell* owner = TRY_OR(return true, as<PyWeakRef>(function->defaults->at(0))->target);
        JSValue data = TRY(typeOf(owner)->tp_getattro == genericGetAttr && !typeOf(owner)->lookup(ID(data)) ? instanceAttr(asObject(owner), ID(data)).value_or(JSValue()) : JSValue());
        return isExactSet(data) || isExactDict(data);
    };
    bool result = (rt().extensions && deathsInterestC()) || isAudited() || garbageList()->size() || callbackList()->size() || collector().debugFlags || rt().config.verbose || hasOddKeys(asDict(rt().modules));
    DeferGCForAWhile deferGC(vm());
    rt().owners.forEach(permanent, [&](JSCell* cell) { all.append(cell); });
    std::ranges::for_each(all, [&](JSCell* cell) { result = result || (isWeakRef(cell) ? as<PyWeakRef>(cell)->target && as<PyWeakRef>(cell)->callback && !onlyTidiesUp(as<PyWeakRef>(cell)->callback) : !isPlain(cell) && (hasFinalizer(cell) || needsDeallocation(cell) || hasNativePart(cell) || (isModule(cell) && hasOddKeys(as<PyModule>(cell)->dict))) && !closesUnnoticed(cell)); });
    return collector().hasObservers = result || hasGarbage();
}

bool deathsCanBeObservedAfter(ssize (*collect)()) { return SetForScope(collector().mayBeLast, true), collect(), deathsCanBeObserved(); }

void finalizeWhatJavaScriptHasSeen()
{
    for (bool isFinalized : { false, true }) {
        Cells all;
        UncheckedKeyHashSet<JSCell*> roots;
        rt().owners.forEach(permanent, [&](JSCell* cell) { all.append(cell); });
        forEachRoot([&](JSCell* cell) { roots.add(cell); });
        forEachValueOnStacks([&](JSValue value) { isCounting(value) && roots.add(value.asCell()); }, [](std::span<const uintptr_t>, CallFrame*) { });
        takeAllFrom(all, [&](JSCell* cell) { return roots.contains(cell) || (isTypeCell(cell) && asType(cell)->spec) || (isFinalized && mayBeInCycle(cell) && hasFinalizer(cell)); });
        (isFinalized ? collector().doomed : collector().suspects) = WTF::move(all), collectIfNeeded();
    }
}

void emptySlots(int first, int last)
{
    for (const char& ending : std::span(endings + first, endings + std::max(first, last) + 1)) {
        forEachOwnedSlot([&](JSValue& slot, const char* owner) {
            JSValue value = TRY_VOID(owner == &ending ? std::exchange(slot, { }) : JSValue());
            for (ssize i = 0; isTuple(value) && isUnique(value.asCell()) && i < asTuple(value)->size(); ++i)
                asTuple(value)->set(i, None), settle();
            release(value), settle();
        });
    }
}

// The state of the interpreter and of the thread.
void releaseRoots()
{
    AUDIT("cpython.PyInterpreterState_Clear") ? void() : clearError();
    for (JSValue& root : rt().threadRoots().subspan(1))
        release(std::exchange(root, { })), settle();
    rt().auditHooks.clear(), settle(), emptySlots(EndOfMonitoring, EndOfErrorHandlers);
    rt().initialBuiltins->remove(ID(ExceptionGroup)), release(std::exchange(ty().ExceptionGroup, ty().BaseExceptionGroup));
    emptySlots(EndOfInterpreterDict, EndOfExitCallbacks), collectGarbageQuietly(), emptySlots(EndOfGarbage, EndOfWarnings);
    rt().sys->clear(), settle(), rt().builtins->clear(), settle();
}

void reportUncollectable()
{
    int flags = collector().debugFlags;
    TRY_VOID(garbageList()->size() && !(flags & DEBUG_SAVEALL));
    if (!warnExplicit(ty().ResourceWarning, format("gc: %zd uncollectable objects at shutdown%s", garbageList()->size(), flags & DEBUG_UNCOLLECTABLE ? "" : "; use gc.set_debug(gc.DEBUG_UNCOLLECTABLE) to list them"), ID(gc), 0, ID(gc), { }))
        reportUnraisable("Exception ignored in GC shutdown");
    if (flags & DEBUG_UNCOLLECTABLE)
        writeToStderr(format("      %R\n", garbageList()));
}

// weakref

PY_TYPE(ref, "weakref.ReferenceType", PyWeakRef, object)
PY_TYPE(proxy, "weakref.ProxyType", PyWeakRef, object)
PY_TYPE(callable_proxy, "weakref.CallableProxyType", PyWeakRef, object)
bool isWeakRef(JSValue value) { return value.isCell() && value.asCell()->classInfo() == PyWeakRef::info(); }
static bool isProxyType(PyType* type) { return type == TYPE(proxy) || type == TYPE(callable_proxy); }
JSCell* PyWeakRef::referent()
{
    if (target && isDead(target))
        unlinkIf(target, [](PyWeakRef*) { return true; });
    return noted(target), target;
}
static PyWeakRef* firstRef(JSValue target) { return target.isCell() ? collector().weakRefs.get(target.asCell()) : nullptr; }
static PyWeakRef* firstLiveRef(JSValue target) { return (isTypeCell(target) && asType(target)->base && newWeakRef(target, { })) || firstRef(target) ? unlinkIf(target.asCell(), isDead), firstRef(target) : nullptr; }
static int rankOf(PyType* type, JSValue callback) { return callback ? 2 : type == TYPE(ref) ? 0 : isProxyType(type) ? 1 : 2; } // The first two are shared.

static JSValue newRef(PyType* type, JSValue target, JSValue callback)
{
    JSValue object = identityOf(target);
    if (!typeOf(object)->weakListOffset && (!isForeign(object) || shownTypeOf(object)->has(ListSubclass)))
        return typeError("cannot create weak reference to '%s' object", target);
    int rank = rankOf(type, callback = unlessNone(callback));
    DeferGC deferGC(vm());
    PyWeakRef** link = &collector().weakRefs.add(target.asCell(), nullptr).iterator->value;
    for (PyWeakRef* ref; (ref = *link) && (isDead(ref) || rankOf(typeOf(ref), ref->callback) < rank);)
        isDead(ref) ? void(*link = ref->next) : void(link = &ref->next);
    if (*link && rank < 2 && rankOf(typeOf(*link), (*link)->callback) == rank)
        return noted(*link);
    auto* self = make<PyWeakRef>(type);
    self->callback = callback;
    self->target = target.asCell();
    self->next = std::exchange(*link, self);
    if (object != target)
        keepWithTarget(asObject(target), self);
    if ((self->isShown = showsWeakRefs(self->target)))
        weakRefsDidChange(self->target, firstRef(target));
    if (auto& targets = collector().newTargets; targets.isEmpty() || targets.last() != self->target)
        targets.append(self->target);
    rt().reliesOnMarker |= !isCounting(target) && !isTypeCell(target);
    if (callback)
        reportDeath(self->target);
    if (!rank && isTypeCell(target) && asType(target)->base)
        asType(target)->refFromBases = self;
    return self;
}
void reportDeath(JSCell* cell)
{
    bool wasWatched = TRY_VOID(isCounting(cell)) && needsFinalizing(cell) && cell->type() != PyGeneratorType;
    lifeOf(cell) |= Life::isSpecial, wasWatched ? void() : watch(cell);
}
void clearWeakRef(JSValue ref) { unlinkIf(TRY_VOID(as<PyWeakRef>(ref)->target), [&](PyWeakRef* other) { return other == ref; }); }

JSValue newWeakRef(JSValue target, JSValue callback) { return newRef(TYPE(ref), target, callback); }
JSValue weakRefTarget(JSValue ref) { return as<PyWeakRef>(ref)->referent(); }
JSValue firstWeakRefTo(JSValue target) { return orNone(firstLiveRef(target)); }

NEW(ref)(PyType* type, const Args& args) { return checkPositional("__new__", args.size(), 1, 2) ? newRef(type, args[0], args.get(1)) : JSValue(); }
INIT(ref)(JSValue, const Args& args) { return noKeywords("ref", args) && checkPositional("__init__", args.size(), 1, 2); }
SLOT(ref, tp_call)(PyWeakRef* self, const Args& args) { return args.checkKeywords() && unpackArgs("weakref", args, 0, 0) ? orNone(self->referent()) : JSValue(); }
SLOT(ref, tp_hash)(PyWeakRef* self) { return self->cachedHash != -1 ? self->cachedHash : self->referent() ? Size(self->cachedHash = TRY(hash(self->target))) : typeError("weak object has gone away"); }
SLOT(ref, tp_repr)(PyWeakRef* self)
{
    JSCell* target = TRY_OR(return format("<weakref at %p; dead>", self), self->referent());
    JSValue name = TRY(lookupSpecial(target, ID(__name__)));
    return format(name && isStr(name) ? "<weakref at %p; to '%T' at %p (%U)>" : "<weakref at %p; to '%T' at %p>", self, target, target, name);
}
SLOT(ref, tp_richcompare)(PyWeakRef* self, JSValue other, CompareOp op)
{
    if ((op != EQ && op != NE) || !isWeakRef(other))
        return NotImplemented;
    return self->referent() && weakRefTarget(other) ? richCompare(self->target, weakRefTarget(other), op) : pyBool((other == self) == (op == EQ));
}
MEMBER(ref, __callback__, callback)

static JSValue referent(JSValue value) { return !isWeakRef(value) || !isProxyType(typeOf(value)) ? value : weakRefTarget(value) ?: raise(ty().ReferenceError, "weakly-referenced object no longer exists"); }
template<auto function> static auto unary(JSValue a) -> decltype(function(a)) { return function(TRY(referent(a))); }
template<JSValue (*function)(JSValue, JSValue)> static JSValue binary(JSValue a, JSValue b) { return function(TRY(referent(a)), TRY(referent(b))); }
template<auto function> static JSValue ternary(JSValue a, JSValue b, JSValue c) { return function(TRY(referent(a)), TRY(referent(b)), TRY(referent(c))); }
SLOT(proxy, tp_repr)(PyWeakRef* self) { return self->referent(), format(self->target ? "<weakproxy at %p; to '%T' at %p>" : "<weakproxy at %p; dead>", self, self->target, self->target); }
SLOT(proxy, tp_setattro)(JSValue self, JSValue name, JSValue value) { return setAttr(TRY(referent(self)), name, value); }
SLOT(proxy, tp_richcompare)(JSValue self, JSValue other, CompareOp op) { return richCompare(TRY(referent(self)), TRY(referent(other)), op); }
SLOT(proxy, tp_iternext)(JSValue self) { return isIterator(self = TRY(referent(self))) ? TRY(next(self)) : typeError("Weakref proxy referenced a non-iterator '%.200s' object", self); }
SLOT(proxy, sq_contains)(JSValue self, JSValue value) { return contains(TRY(referent(self)), value); }
SLOT(proxy, mp_ass_subscript)(JSValue self, JSValue key, JSValue value) { return value ? setItem(TRY(referent(self)), key, value) : delItem(TRY(referent(self)), key); }
USE_SLOT(proxy, tp_str, unary<strObject>)
USE_SLOT(proxy, tp_iter, unary<iter>)
USE_SLOT(proxy, nb_negative, unary<negative>)
USE_SLOT(proxy, nb_positive, unary<positive>)
USE_SLOT(proxy, nb_absolute, unary<absolute>)
USE_SLOT(proxy, nb_bool, unary<isTrue>)
USE_SLOT(proxy, nb_invert, unary<invert>)
USE_SLOT(proxy, nb_int, unary<toInt>)
USE_SLOT(proxy, nb_float, unary<toFloat>)
USE_SLOT(proxy, nb_index, unary<toIndex>)
USE_SLOT(proxy, sq_length, unary<length>)
USE_SLOT(proxy, mp_length, unary<length>)
USE_SLOT(proxy, tp_getattro, binary<getAttr>)
USE_SLOT(proxy, mp_subscript, binary<getItem>)
USE_SLOT(proxy, nb_divmod, binary<divmod>)
USE_SLOT(proxy, nb_add, binary<add>)
USE_SLOT(proxy, nb_inplace_add, binary<inPlaceAdd>)
USE_SLOT(proxy, nb_subtract, binary<subtract>)
USE_SLOT(proxy, nb_inplace_subtract, binary<inPlaceSubtract>)
USE_SLOT(proxy, nb_multiply, binary<multiply>)
USE_SLOT(proxy, nb_inplace_multiply, binary<inPlaceMultiply>)
USE_SLOT(proxy, nb_remainder, binary<remainder>)
USE_SLOT(proxy, nb_inplace_remainder, binary<inPlaceRemainder>)
USE_SLOT(proxy, nb_lshift, binary<leftShift>)
USE_SLOT(proxy, nb_inplace_lshift, binary<inPlaceLeftShift>)
USE_SLOT(proxy, nb_rshift, binary<rightShift>)
USE_SLOT(proxy, nb_inplace_rshift, binary<inPlaceRightShift>)
USE_SLOT(proxy, nb_xor, binary<bitXor>)
USE_SLOT(proxy, nb_inplace_xor, binary<inPlaceBitXor>)
USE_SLOT(proxy, nb_floor_divide, binary<floorDivide>)
USE_SLOT(proxy, nb_inplace_floor_divide, binary<inPlaceFloorDivide>)
USE_SLOT(proxy, nb_true_divide, binary<trueDivide>)
USE_SLOT(proxy, nb_inplace_true_divide, binary<inPlaceTrueDivide>)
USE_SLOT(proxy, nb_matrix_multiply, binary<matrixMultiply>)
USE_SLOT(proxy, nb_inplace_matrix_multiply, binary<inPlaceMatrixMultiply>)
USE_SLOT(proxy, nb_and, binary<bitAnd>)
USE_SLOT(proxy, nb_inplace_and, binary<inPlaceBitAnd>)
USE_SLOT(proxy, nb_or, binary<bitOr>)
USE_SLOT(proxy, nb_inplace_or, binary<inPlaceBitOr>)
USE_SLOT(proxy, nb_power, ternary<power>)
USE_SLOT(proxy, nb_inplace_power, ternary<inPlacePower>)
DEF(proxy, __bytes__)(JSValue self) { return callMethod(referent(self), ID(__bytes__)); }
DEF(proxy, __reversed__)(JSValue self) { return callMethod(referent(self), ID(__reversed__)); }
SHARE(callable_proxy, proxy, ALL_SLOTS)
SLOT(callable_proxy, tp_call)(JSValue self, const Args& args) { return apply(referent(self), args); }

PY_MODULE(weakref, "_weakref")(PyModule* module) { return module->add("ref", TYPE(ref)) && module->add(TYPE(ref)) && module->add(TYPE(proxy)) && module->add(TYPE(callable_proxy)); }
DEF(weakref, getweakrefs)(JSValue target)
{
    PyList* result = newList();
    for (PyWeakRef* ref = firstLiveRef(target); ref; ref = ref->next)
        result->append(ref);
    return result;
}
DEF(weakref, getweakrefcount)(JSValue target) { return pyInt(asList(weakref_getweakrefs(target))->size()); }
DEF(weakref, _remove_dead_weakref)(PyDict* dict, JSValue key)
{
    if (!dict->isNative())
        return typeError("not a weakref");
    ssize index = dict->indexOf(key, TRY(hash(key)));
    if (index < 0)
        return noneIf(index == PyDict::notFound);
    JSValue ref = dict->isGuarded() ? None : dict->valueOf(dict->table->entries()[index]);
    if (!isWeakRef(ref))
        return typeError("not a weakref");
    if (!weakRefTarget(ref))
        dict->removeAt(index);
    return None;
}
DEF(weakref, proxy)(JSValue target, JSValue callback) { return newRef(isCallable(target) ? TYPE(callable_proxy) : TYPE(proxy), target, callback); }

// gc

extern TypeSpec method_form_spec, frame_slots_spec;
static bool isVisible(JSCell* cell) { return cell->isString() || cell->isHeapBigInt() || cell->type() == ArrayType || (cell->structure()->typeInfo().isPythonObject() && typeOf(cell) != TYPE(method_form) && typeOf(cell) != TYPE(frame_slots)); }

bool Listing::isTracked(JSValue value)
{
    if (value && isForeign(value))
        return !isTypedArrayType(value.asCell()->type()) && value != rt().auditHooks;
    if (!value || !value.isObject() || !typeOf(value)->has(HaveGC) || (isTypeCell(value) && !asType(value)->has(HeapType)) || (value.inherits<PyCapsule>() && !as<PyCapsule>(value)->owner))
        return false;
    if (auto* set = as<PySet>(value); isExactFrozenSet(value))
        return std::any_of(set->table, set->table + set->mask + 1, [&](auto& entry) { return entry.key && (isExactFrozenSet(entry.key) || isTracked(entry.key)); });
    if (!isExactTuple(value) || !vm().isSafeToRecurseSoft())
        return !typeOf(value)->native || !isUntracked(value.asCell());
    if (auto known = nestingTuples.getOptional(value.asCell()))
        return *known;
    bool nests = false, result = std::ranges::any_of(*asTuple(value), [&](JSValue item) { return !item || (nests |= item.isObject(), isTracked(item)); });
    return nests ? nestingTuples.add(value.asCell(), result).iterator->value : result;
}

static Vector<JSValue> referentsOf(JSCell* cell)
{
    Vector<JSValue> result;
    auto add = [&](this auto& self, JSValue value) -> void { !value.isCell() || isVisible(value.asCell()) || isForeign(value) ? result.append(faceOf(value)) : visitValues(value.asCell(), [&](JSValue inner) { self(inner); }); };
    visitValues(cell, [&](JSValue value) { add(value); }, true);
    for (size_t i = isNativeDict(cell) ? result.size() - 2 * asDict(cell)->size() : result.size(); i < result.size(); ++i)
        asDict(cell)->table->hasOnlyStringKeys ? result[i++] = { }, void() : std::swap(result[i], result[i + 1]), i += !asDict(cell)->table->hasOnlyStringKeys;
    if (rt().extensions && cell->isObject())
        result.appendVector(referentsOfNative(asObject(cell)));
    if (typeOf(cell)->has(HeapType))
        result.insert(cell->type() == PyInstanceType ? result.size() : 0, typeOf(cell));
    return result.removeAll(JSValue()), result;
}

static PyList* trackedObjects(int first, int last, const auto& predicate)
{
    DeferGC deferGC(vm());
    PyList* result = newList();
    for (JSCell* cell : listedCells(first, last))
        TRY(cell == result || (isTuple(cell) && std::ranges::count(*asTuple(cell), JSValue())) || !predicate(cell) || result->append(cell));
    return result;
}

static JSValue assign(auto& setting, auto value)
{
    setting = value;
    return None;
}

static JSC_DECLARE_HOST_FUNCTION(callOnClearStack);
JSC_DEFINE_HOST_FUNCTION(callOnClearStack, (JSGlobalObject* global, CallFrame* callFrame))
{
    clearStackBelow();
    MUST_TAIL_CALL return callBuiltin(global, callFrame);
}
PY_MODULE(gc, "gc")(PyModule* module)
{
    as<PyCallee>(module->dict->get(ID(collect)))->setExecutable(vm().getHostFunction(callOnClearStack, ImplementationVisibility::Public, callHostFunctionAsConstructor, 0, String()));
    return module->add("garbage", garbageList()) && module->add("callbacks", callbackList()) && module->add("DEBUG_STATS", 1) && module->add("DEBUG_COLLECTABLE", 2)
        && module->add("DEBUG_UNCOLLECTABLE", 4) && module->add("DEBUG_SAVEALL", 32) && module->add("DEBUG_LEAK", 38);
}
DEF(gc, enable)() { return assign(collector().isEnabled, true); }
DEF(gc, disable)() { return assign(collector().isEnabled, false); }
DEF(gc, isenabled)() { return pyBool(collector().isEnabled); }
DEF(gc, collect)(int generation) { return isValidIndex(generation, 3) ? pyInt(collect(generation, true)) : valueError("invalid generation"); }
DEF(gc, set_debug)(int flags) { return assign(collector().debugFlags, flags); }
DEF(gc, get_debug)() { return pyInt(collector().debugFlags); }
DEF(gc, set_threshold)(const Args& args)
{
    auto& [first, second, third] = collector().thresholds;
    return !args.keywords && (args.size() < 1 || args.size() > 3) ? typeError("gc.set_threshold requires 1 to 3 arguments") : noneIf(parseTuple("set_threshold", args, 1, first, second, third) && (rt().roomForObjects = first ?: ssizeMax, didAllocateCells(vm(), listedCells(0, 0).size()), true));
}
DEF(gc, get_threshold)() { return tupleOf(pyInt(collector().thresholds[0]), pyInt(collector().thresholds[1]), pyInt(collector().thresholds[2])); }
DEF(gc, get_count)() { return tupleOf(pyInt(listedCells(0, 0).size()), pyInt(collector().counts[1]), pyInt(collector().counts[2])); }
DEF(gc, get_referrers)(Values objects)
{
    TRY(AUDIT("gc.get_referrers", newTuple(objects)));
    return trackedObjects(0, oldest, [&](JSCell* cell) { return referentsOf(cell).containsIf([&](JSValue referent) { return std::ranges::count(objects, referent); }); });
}
DEF(gc, get_referents)(Values objects)
{
    TRY(AUDIT("gc.get_referents", newTuple(objects)));
    PyList* result = newList();
    for (JSValue object : objects)
        TRY(!object.isObject() || !typeOf(object)->has(HaveGC) || (isTypeCell(object) && !Listing().isTracked(object)) || result->extend(referentsOf(object.asCell()).span()));
    return result;
}
DEF(gc, get_objects)(SizeOrNone generation = -1)
{
    TRY(AUDIT("gc.get_objects", pyInt(generation.value)));
    if (generation >= 3 || generation < -1)
        return valueError(generation < 0 ? "generation parameter cannot be negative" : "generation parameter must be less than the number of available generations (%i)", 3);
    return trackedObjects(std::max<ssize>(generation, 0), generation < 0 ? oldest : generation.value, [](JSCell*) { return true; });
}
PyList* allTrackedObjects() { return trackedObjects(0, permanent, [](JSCell*) { return true; }); }
DEF(gc, get_stats)()
{
    PyList* result = newList();
    for (int generation = 0; generation <= oldest; ++generation)
        result->append(describe(ID(collections), rt().collections.last(generation).collections, rt().collections.last(generation)));
    return result;
}
DEF(gc, is_tracked)(JSValue object) { return pyBool(Listing().isTracked(object)); }
DEF(gc, is_finalized)(JSValue object) { return pyBool(object.isCell() && collector().finalized.contains(object.asCell())); }
DEF(gc, freeze)() { return collector().hasFrozen = true, rt().owners.discover(), rt().owners.promote(oldest, permanent), std::ranges::fill(collector().counts, 0), None; }
DEF(gc, unfreeze)() { return rt().owners.unfreeze(), None; }
DEF(gc, get_freeze_count)() { return Options::verifyPythonLifetimes() ? verifyLifetimes() : void(), pyInt(listedCells(permanent, permanent).size()); }

#include "PyCollector.inc"

} // namespace JSC::Py
