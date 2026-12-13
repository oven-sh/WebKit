#include "config.h"
#include "PyTables.h"

namespace JSC::Py {

constexpr size_t linearProbes = 9;

template<typename Visitor> void PySet::visitMore(Visitor& visitor)
{
    std::span<SetEntry> entries;
    {
        Locker locker { cellLock() };
        entries = { table, static_cast<size_t>(mask + 1) };
    }
    if (entries.data() != smallTable)
        visitor.markAuxiliary(entries.data());
    for (SetEntry& entry : entries)
        visitor.appendUnbarriered(entry.key);
}
template void PySet::visitMore(SlotVisitor&);
template void PySet::visitMore(AbstractSlotVisitor&);

static void setTable(PySet* set, SetEntry* table, ssize mask)
{
    {
        Locker locker { set->cellLock() };
        set->mask >= PySet::minSize ? abandonStorage(set->table) : void();
        set->table = table;
        set->mask = mask;
    }
    vm().writeBarrier(set);
}

static void insertClean(SetEntry* table, size_t mask, const SetEntry& item)
{
    for (size_t perturb = item.hash, i = item.hash & mask;; i = (i * 5 + 1 + (perturb >>= 5)) & mask) {
        for (SetEntry& entry : std::span(table + i, i + linearProbes <= mask ? linearProbes + 1 : 1)) {
            if (!entry.key) {
                entry = item;
                return;
            }
        }
    }
}

static bool resizeTable(PySet* set, ssize minUsed)
{
    size_t newSize = std::max<size_t>(PySet::minSize, std::bit_ceil<size_t>(minUsed + 1));
    SetEntry smallCopy[PySet::minSize];
    SetEntry* oldTable = set->table;
    SetEntry* newTable = newSize == PySet::minSize ? set->smallTable : static_cast<SetEntry*>(TRY(allocateAuxiliary(newSize * sizeof(SetEntry))));
    if (newTable == oldTable) {
        if (set->fill == set->used)
            return true;
        std::copy_n(oldTable, PySet::minSize, smallCopy);
        oldTable = smallCopy;
    }
    std::fill_n(newTable, newSize, SetEntry { });
    for (SetEntry& entry : std::span(oldTable, set->mask + 1)) {
        if (entry.key)
            insertClean(newTable, newSize - 1, entry);
    }
    set->fill = set->used;
    setTable(set, newTable, newSize - 1);
    return true;
}

static bool growTable(PySet* set) { return resizeTable(set, set->used * (set->used > 50000 ? 2 : 4)); }
static bool makeRoom(PySet* set, ssize count) { return !set->isNative() || (set->fill + count) * 5 < set->mask * 3 || resizeTable(set, (set->used + count) * 2); }

static constinit SetEntry someEqualEntry { None }; // The real one may be gone.
template<auto isEqualTo> static ALWAYS_INLINE SetEntry* search(PySet* set, JSValue key, ssize hash, bool adds = false)
{
restart:
    SetEntry* table = set->table;
    SetEntry* freeSlot = nullptr;
    for (size_t mask = set->mask, perturb = hash, i = hash & mask;; i = (i * 5 + 1 + (perturb >>= 5)) & mask) {
        for (SetEntry& entry : std::span(table + i, i + linearProbes <= mask ? linearProbes + 1 : 1)) {
            JSValue candidate = entry.key;
            if (candidate == key && entry.hash == hash)
                return &entry;
            if (!candidate) {
                if (entry.hash) {
                    freeSlot = &entry;
                    continue;
                }
                if (freeSlot && freeSlot->hash != -1)
                    goto restart;
                return freeSlot ? freeSlot : &entry;
            }
            if (entry.hash != hash)
                continue;
            bool isEqual = TRY_KEEPING(isEqualTo(candidate, key, EQ));
            if (isEqual && adds)
                return &someEqualEntry;
            if (table != set->table || entry.key != candidate)
                goto restart;
            if (isEqual)
                return &entry;
        }
    }
}

SetEntry* entryOfCollidingKey(PySet* set, JSValue key, ssize hash) { return search<compareQuickly>(set, key, hash); }
static NEVER_INLINE SetEntry* lookupSlow(PySet* set, JSValue key, ssize hash, bool adds) { return search<compareSlow>(set, key, hash, adds); }
static ALWAYS_INLINE SetEntry* lookup(PySet* set, JSValue key, ssize hash, bool adds = false) { return entryQuickly(set, key, hash) ?: lookupSlow(set, key, hash, adds); }
static ALWAYS_INLINE Truth has(PySet* set, const auto& entry) { return entry.hash == -1 ? set->contains(entry.key) : set->isNative() ? !!TRY(lookup(set, entry.key, entry.hash))->key : !!TRY(findInForeign(set, entry.key)); }

static NEVER_INLINE Failure unhashableElement(JSValue key) { return isExactly(currentError(), ty().TypeError) ? typeError("cannot use '%T' as a set element (%S)", key, takeError()) : Failure(); }
static ALWAYS_INLINE Size hashElement(JSValue key)
{
    Size result = hash(key);
    return result ? result : unhashableElement(key);
}

bool PySet::add(JSValue key, ssize hash)
{
    if (!isNative() || hash == -1) [[unlikely]]
        return add(key);
    SetEntry* entry = TRY(lookup(this, key, hash, true));
    if (entry->key)
        return true;
    bool wasUnused = !entry->hash;
    occupy(*entry, key, hash);
    return !wasUnused || !isFull() || growTable(this);
}

Truth PySet::discard(JSValue key, ssize hash)
{
    if (!isNative() || hash == -1) [[unlikely]]
        return hash == -1 ? discard(key) : !!TRY(popFromForeign(this, key));
    SetEntry* entry = TRY(lookup(this, key, hash));
    if (!entry->key)
        return false;
    didReplace(this, std::exchange(*entry, { { }, -1 }).key, { });
    --used;
    return true;
}

Truth PySet::contains(JSValue key, ssize hash) { return has(this, SetEntry { key, hash }); }
bool PySet::add(JSValue key) { return key && (isNative() ? add(key, TRY_KEEPING(hashElement(key))) : putInForeign(this, key, { })); }
static bool mayHave(PySet* set, JSValue key) { return identityOf(set) == set || hashElement(key); }
Truth PySet::contains(JSValue key) { return isNative() ? contains(key, TRY_KEEPING(hashElement(key))) : TRY(mayHave(this, key)) && TRY(findInForeign(this, key)); }
Truth PySet::discard(JSValue key) { return isNative() ? discard(key, TRY(hashElement(key))) : TRY(mayHave(this, key)) && TRY(popFromForeign(this, key)); }

static void forEachKeyIfCounted(PySet* set, void (*function)(JSCell*, Values))
{
    for (ssize i = 0; !set->hasOnlyAtoms && i <= set->mask; ++i)
        function(set, { &set->table[i].key, 1 });
}

void PySet::clear()
{
    if (!isNative())
        return void(clearForeign(this) || deferError());
    forEachKeyIfCounted(this, willRemove);
    std::ranges::fill(smallTable, SetEntry { });
    fill = used = 0;
    cachedHash = -1;
    hasOnlyAtoms = true;
    setTable(this, smallTable, minSize - 1);
}

JSValue PySet::pop()
{
    if (!size())
        return raise(ty().KeyError, "pop from an empty set");
    if (auto [entry, position] = std::pair<SetEntry, ssize> { }; !isNative())
        return next(position, entry) ? TRY(popFromForeign(this, entry.key)) : JSValue();
    while (!table[finger &= mask].key)
        ++finger;
    --used;
    didReplace(this, noted(table[finger].key), { });
    return std::exchange(table[finger++], { { }, -1 }).key;
}

#define FOR_EACH_BORROWED(entry, set) for (auto [entry, position] = std::pair<SetEntry, ssize> { }; (set)->next(position, entry);)

bool PySet::update(JSValue iterable)
{
    if (isExactAnyDict(iterable)) {
        TRY(makeRoom(this, asDict(iterable)->size()));
        FOR_EACH_ENTRY(DictEntry, entry, asDict(iterable))
            TRY(add(entry.key, entry.hash));
        return true;
    }
    if (!isAnySet(iterable)) {
        FOR_EACH(key, iterable)
            TRY(add(key));
        return true;
    }
    auto* other = as<PySet>(iterable);
    if (other == this || !other->size())
        return true;
    TRY(makeRoom(this, other->size()));
    if (!isNative() || !other->isNative() || fill) {
        FOR_EACH_ENTRY(SetEntry, entry, other)
            TRY(add(entry.key, entry.hash));
        return true;
    }
    if (mask == other->mask && other->fill == other->used)
        gcSafeMemcpy(reinterpret_cast<JSValue*>(table), reinterpret_cast<JSValue*>(other->table), (mask + 1) * sizeof(SetEntry));
    else {
        FOR_EACH_BORROWED(entry, other)
            insertClean(table, mask, entry);
    }
    fill = used = other->used;
    hasOnlyAtoms = other->hasOnlyAtoms;
    forEachKeyIfCounted(this, didAdd);
    Py::vm().writeBarrier(this);
    return true;
}

static PySet* makeSet(PyType* type, JSValue iterable, PySet* model = nullptr)
{
    auto* set = !model || !isForeign(identityOf(model)) ? allocateAs<PySet>(type) : as<PySet>(newForeignLike(model));
    TRY(!iterable || set->update(iterable));
    return set;
}
PySet* newSet(JSValue iterable) { return makeSet(ty().set, iterable); }
PySet* newFrozenSet(JSValue iterable) { return makeSet(ty().frozenset, iterable); }
static PySet* makeLike(PySet* set, JSValue iterable = { }) { return makeSet(isSet(set) ? ty().set : ty().frozenset, iterable, set); }

static ssize hashOfContents(PySet* set)
{
    UnorderedHashAccumulator result;
    FOR_EACH_BORROWED(entry, set)
        result.add(entry.hash);
    return result.finish(set->used);
}

static Size hashForLookup(PySet* set, JSValue key)
{
    Size result = set->isNative() || identityOf(set) != set ? hashElement(key) : -1;
    return !result && isSet(key) && swallow(ty().TypeError) ? hashOfContents(as<PySet>(key)->isNative() ? as<PySet>(key) : TRY(newSet(key))) : result;
}

static bool takeContents(PySet* set, PySet* other)
{
    TRY(!!other);
    if (!set->isNative())
        return clearForeign(set) && set->update(other);
    forEachKeyIfCounted(set, willRemove);
    gcSafeMemcpy(reinterpret_cast<JSValue*>(set->smallTable), reinterpret_cast<JSValue*>(other->smallTable), sizeof(set->smallTable));
    set->fill = other->fill;
    set->used = other->used;
    set->hasOnlyAtoms = other->hasOnlyAtoms;
    setTable(set, other->table == other->smallTable ? set->smallTable : other->table, other->mask);
    forEachKeyIfCounted(set, didAdd), forEachKeyIfCounted(other, willRemove);
    std::ranges::fill(other->smallTable, SetEntry { });
    other->fill = other->used = other->mask = 0;
    setTable(other, other->smallTable, PySet::minSize - 1);
    return true;
}

static PySet* intersection(PySet* self, JSValue other)
{
    if (other == self)
        return makeLike(self, self);
    PySet* result = makeLike(self);
    if (isAnySet(other)) {
        auto* smaller = as<PySet>(other);
        if (smaller->size() > self->size())
            std::swap(self, smaller);
        FOR_EACH_ENTRY(SetEntry, entry, smaller)
            TRY_KEEPING(!TRY_KEEPING(has(self, entry)) || result->add(entry.key, entry.hash));
        return result;
    }
    FOR_EACH(key, other) {
        ssize keyHash = !isForeign(identityOf(self)) ? TRY(hash(key)) : -1;
        if (TRY(self->contains(key, keyHash)) && TRY(result->add(key, keyHash)) && result->size() >= self->size())
            break;
    }
    return result;
}

static PySet* intersection(PySet* self, Values others)
{
    if (others.empty())
        return makeLike(self, self);
    for (PoolMark mark; JSValue other : others)
        self = TRY_KEEPING(mark.returning(intersection(self, other)));
    return self;
}

static bool differenceUpdate(PySet* self, JSValue other)
{
    if (other == self)
        self->clear();
    else if (isAnySet(other)) {
        PySet* removed = as<PySet>(other)->size() >> 3 > self->size() ? TRY(intersection(self, other)) : as<PySet>(other);
        FOR_EACH_ENTRY(SetEntry, entry, removed)
            TRY(self->discard(entry.key, entry.hash));
    } else {
        FOR_EACH(key, other)
            TRY(self->discard(key));
    }
    return !self->isNative() || self->fill - self->used <= self->mask / 4 || growTable(self);
}

static PySet* difference(PySet* self, JSValue other)
{
    bool isDict = isExactAnyDict(other);
    if ((!isDict && !isAnySet(other)) || self->size() >> 2 > (isDict ? asDict(other)->size() : as<PySet>(other)->size())) {
        PySet* result = TRY(makeLike(self, self));
        TRY(differenceUpdate(result, other));
        return result;
    }
    PySet* result = makeLike(self);
    FOR_EACH_ENTRY(SetEntry, entry, self)
        TRY_KEEPING((isDict ? !!TRY(asDict(other)->find(entry.key, entry.hash)) : TRY_KEEPING(has(as<PySet>(other), entry))) || result->add(entry.key, entry.hash));
    return result;
}

static bool symmetricDifferenceUpdate(PySet* self, JSValue other)
{
    if (other == self)
        self->clear();
    else if (isExactAnyDict(other)) {
        FOR_EACH_ENTRY(DictEntry, entry, asDict(other))
            TRY(TRY(self->discard(entry.key, entry.hash)) || self->add(entry.key, entry.hash));
    } else {
        PySet* toggled = isAnySet(other) ? as<PySet>(other) : TRY(makeLike(self, other));
        FOR_EACH_ENTRY(SetEntry, entry, toggled)
            TRY(TRY(self->discard(entry.key, entry.hash)) || self->add(entry.key, entry.hash));
    }
    return true;
}

static PySet* symmetricDifference(PySet* self, JSValue other)
{
    PySet* result = TRY(makeLike(self, other));
    TRY(symmetricDifferenceUpdate(result, self));
    return result;
}

static PySet* setUnion(PySet* self, Values others)
{
    PySet* result = TRY(makeLike(self, self));
    for (JSValue other : others)
        TRY(other == self || result->update(other));
    return result;
}

static Truth isSubset(PySet* self, JSValue other)
{
    if (!isAnySet(other))
        return TRY(intersection(self, other))->size() == self->size();
    if (self->size() > as<PySet>(other)->size())
        return false;
    FOR_EACH_ENTRY(SetEntry, entry, self) {
        if (!TRY_KEEPING(has(as<PySet>(other), entry)))
            return false;
    }
    return true;
}

static PyList* elements(PySet* self)
{
    PyList* result = TRY(newList(self->size()));
    ssize i = 0;
    FOR_EACH_BORROWED(entry, self)
        result->set(i++, entry.key);
    return result;
}

struct PySetIterator : PyObject {
    PY_CELL(PySetIterator, PyObject)
    PY_FIELDS(PySet*, set)
    ssize used { 0 };
    ssize position { 0 };
    ssize remaining { 0 };
};

PY_TYPE(set_iterator, "set_iterator", PySetIterator, object)
SLOT(set_iterator, tp_iternext)(PySetIterator* self)
{
    PySet* set = TRY(self->set.get());
    if (TRY(set->isNative() || mayHaveEffects()) && self->used != set->size()) {
        self->used = -1;
        return runtimeError("Set changed size during iteration");
    }
    SetEntry entry { };
    return set->next(self->position, entry) ? --self->remaining, noted(entry.key) : (self->set.clear(), JSValue());
}
DEF(set_iterator, __length_hint__)(PySetIterator* self) { return pyInt(self->set && self->used == self->set->size() ? self->remaining : 0); }
DEF(set_iterator, __reduce__)(PySetIterator* self)
{
    auto* copy = make<PySetIterator>(typeOf(self));
    copy->set = self->set;
    copy->used = self->used;
    copy->position = self->position;
    copy->remaining = self->remaining;
    PyList* list = TRY(toList(copy));
    return tupleOf(TRY(builtin(ID(iter))), tupleOf(list));
}

static bool areSets(JSValue a, JSValue b) { return isAnySet(a) && isAnySet(b); }
static JSValue selfIf(PySet* self, bool success) { return success ? self : nullptr; }

PY_TYPE(set, "set", PySet, object)
USE_SLOT(set, tp_hash, hashNotImplemented)
INIT(set)(PySet* self, const Args& args)
{
    TRY(noKeywords("set", args) && checkPositional(typeOf(self)->name(), args.size(), 0, 1));
    if (!self->isNative() || self->fill)
        self->clear();
    return !args.size() || self->update(args[0]);
}
SLOT(set, tp_repr)(PySet* self)
{
    ReprGuard guard(self);
    if (guard.isRecursive || !self->size())
        return format(guard.isRecursive ? "%s(...)" : "%s()", self);
    Str text(TRY(repr(TRY(elements(self)))));
    JSString* inner = text.substring(1, text.size() - 1);
    return isExactSet(self) ? format("{%U}", inner) : format("%s({%U})", self, inner);
}
SLOT(set, tp_richcompare)(PySet* v, JSValue other, CompareOp op)
{
    if (!isAnySet(other))
        return NotImplemented;
    auto* w = as<PySet>(other);
    if ((op == EQ || op == NE) && v->isNative() && w->isNative() && v->cachedHash != -1 && w->cachedHash != -1 && v->cachedHash != w->cachedHash)
        return pyBool(op == NE);
    return pyBool((compareWith(op == NE ? EQ : op, v->size(), w->size()) && TRY(op >= GT ? isSubset(w, v) : isSubset(v, w))) != (op == NE));
}
SLOT(set, tp_iter)(PySet* self)
{
    auto* iterator = make<PySetIterator>(TYPE(set_iterator));
    initialize(iterator->set, self);
    iterator->used = iterator->remaining = self->size();
    return iterator;
}
SLOT(set, sq_length)(PySet* self) { return unlessDeferred<Size>(self->size()); }
SLOT(set, sq_contains)(PySet* self, JSValue key) { return self->contains(key, TRY(hashForLookup(self, key))); }
SLOT(set, nb_subtract)(JSValue a, JSValue b) { return areSets(a, b) ? difference(as<PySet>(a), b) : NotImplemented; }
SLOT(set, nb_and)(JSValue a, JSValue b) { return areSets(a, b) ? intersection(as<PySet>(a), b) : NotImplemented; }
SLOT(set, nb_xor)(JSValue a, JSValue b) { return areSets(a, b) ? symmetricDifference(as<PySet>(a), b) : NotImplemented; }
SLOT(set, nb_or)(JSValue a, JSValue b) { return areSets(a, b) ? setUnion(as<PySet>(a), { &b, 1 }) : NotImplemented; }
SLOT(set, nb_inplace_subtract)(PySet* self, JSValue other) { return isAnySet(other) ? selfIf(self, differenceUpdate(self, other)) : NotImplemented; }
SLOT(set, nb_inplace_and)(PySet* self, JSValue other) { return isAnySet(other) ? selfIf(self, takeContents(self, intersection(self, other))) : NotImplemented; }
SLOT(set, nb_inplace_xor)(PySet* self, JSValue other) { return isAnySet(other) ? selfIf(self, symmetricDifferenceUpdate(self, other)) : NotImplemented; }
SLOT(set, nb_inplace_or)(PySet* self, JSValue other) { return isAnySet(other) ? selfIf(self, self->update(other)) : NotImplemented; }
ONLY_WRITES(frozenset, Nothing, ALL)
ONLY_WRITES(set, Nothing, __contains__, copy, union, intersection, difference, symmetric_difference, issubset, issuperset, isdisjoint)
ONLY_WRITES(set, Tables, add, clear, pop, discard, remove)
DEF(set, __contains__)(PySet* self, JSValue key) { return pyBool(set_sq_contains(self, key)); }
DEF(set, __sizeof__)(PySet* self) { return pyInt(typeOf(self)->basicSize + (!self->isNative() ? self->size() * sizeof(SetEntry) : self->table == self->smallTable ? 0 : (self->mask + 1) * sizeof(SetEntry))); }
DEF(set, __reduce__)(PySet* self)
{
    PyList* keys = TRY(toList(self));
    return tupleOf(isForeign(identityOf(self)) && isExactSet(self) ? global()->setConstructor() : JSValue(shownTypeOf(self)), tupleOf(keys), TRY(objectGetState(self)));
}
DEF(set, add)(PySet* self, JSValue key) { return noneIf(self->add(key)); }
DEF(set, clear)(PySet* self)
{
    self->clear();
    return None;
}
DEF(set, copy)(PySet* self) { return isExactFrozenSet(self) ? self : makeLike(self, self); }
DEF(set, pop)(PySet* self) { return self->pop(); }
DEF(set, discard)(PySet* self, JSValue key) { return noneIf(!!self->discard(key, TRY(hashForLookup(self, key)))); }
DEF(set, remove)(PySet* self, JSValue key) { return TRY(self->discard(key, TRY(hashForLookup(self, key)))) ? None : keyError(key); }
DEF(set, update)(PySet* self, Values others) { return noneIf(std::ranges::all_of(others, [&](JSValue other) { return TIDY(self->update(other)); })); }
DEF(set, union)(PySet* self, Values others) { return setUnion(self, others); }
DEF(set, intersection)(PySet* self, Values others) { return intersection(self, others); }
DEF(set, intersection_update)(PySet* self, Values others) { return noneIf(takeContents(self, intersection(self, others))); }
DEF(set, difference_update)(PySet* self, Values others) { return noneIf(std::ranges::all_of(others, [&](JSValue other) { return TIDY(differenceUpdate(self, other)); })); }
DEF(set, difference)(PySet* self, Values others)
{
    if (others.empty())
        return makeLike(self, self);
    PySet* result = TRY(difference(self, others[0]));
    return selfIf(result, !!set_difference_update(result, others.subspan(1)));
}
DEF(set, symmetric_difference)(PySet* self, JSValue other) { return symmetricDifference(self, other); }
DEF(set, symmetric_difference_update)(PySet* self, JSValue other) { return noneIf(symmetricDifferenceUpdate(self, other)); }
DEF(set, issubset)(PySet* self, JSValue other) { return pyBool(isSubset(self, other)); }
DEF(set, issuperset)(PySet* self, JSValue other)
{
    if (isAnySet(other))
        return pyBool(isSubset(as<PySet>(other), self));
    FOR_EACH(key, other) {
        if (!TRY(self->contains(key)))
            return False;
    }
    return True;
}
DEF(set, isdisjoint)(PySet* self, JSValue other)
{
    if (other == self)
        return pyBool(!self->size());
    if (isExactAnySet(other)) {
        auto* smaller = as<PySet>(other);
        if (smaller->size() > self->size())
            std::swap(self, smaller);
        FOR_EACH_ENTRY(SetEntry, entry, smaller) {
            if (TRY(self->contains(entry.key, entry.hash)))
                return False;
        }
        return True;
    }
    FOR_EACH(key, other) {
        if (TRY(self->contains(key)))
            return False;
    }
    return True;
}

PY_TYPE(frozenset, "frozenset", PySet, object)
SHARE(frozenset, set, tp_repr, tp_richcompare, tp_iter, sq_length, sq_contains, nb_subtract, nb_and, nb_xor, nb_or, __contains__, __sizeof__, __reduce__, copy, union, intersection, difference,
    symmetric_difference, issubset, issuperset, isdisjoint)
NEW(frozenset)(PyType* type, const Args& args)
{
    TRY(noKeywords("frozenset", argsForNew(type, ty().frozenset, args, false)) && checkPositional(type->name(), args.size(), 0, 1));
    return type == ty().frozenset && args.size() && isExactFrozenSet(args[0]) ? args[0] : makeSet(type, args.get(0));
}
SLOT(frozenset, tp_hash)(PySet* self) { return self->cachedHash != -1 ? self->cachedHash : self->cachedHash = hashOfContents(self); }

#include "PySet.inc"

} // namespace JSC::Py
