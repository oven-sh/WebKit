#include "config.h"
#include "PyCode.h"
#include "PyTables.h"

namespace JSC::Py {

constexpr uint8_t log2MinSize = 3;
constexpr ssize dummyIndex = -2;
alignas(16) static constinit struct {
    DictTable table { 0, 3, true, 0, 0 };
    int64_t indices { -1 };
} emptyStorage;
DictTable* const emptyDictTable = &emptyStorage.table;

static size_t usableFraction(size_t size) { return (size << 1) / 3; }
static uint8_t log2SizeFor(ssize minSize) { return std::bit_width<size_t>(std::max<ssize>(minSize, 1 << log2MinSize) - 1); }
static size_t byteSize(const DictTable& table) { return sizeof(DictTable) + (1ULL << table.log2IndexBytes) + usableFraction(1ULL << table.log2Size) * sizeof(DictEntry); }

static ALWAYS_INLINE void addIndex(DictTable* table, auto* indices, ssize hash, ssize index)
{
    Probe probe(table, hash);
    while (indices[probe.slot] >= 0)
        probe.next();
    indices[probe.slot] = index;
}

template<typename Visitor> void PyDict::visitMore(Visitor& visitor)
{
    DictTable* table = this->table;
    if (table == emptyDictTable)
        return;
    visitor.markAuxiliary(table);
    if (StructureID shared = table->sharesKeysWith)
        visitor.appendUnbarriered(shared.decode());
    DictEntry* entries = table->entries();
    unsigned count = table->entryCount;
    WTF::loadLoadFence();
    for (unsigned i = count; i--;)
        visitor.appendValues(reinterpret_cast<WriteBarrier<Unknown>*>(&entries[i].key), 2);
}
template void PyDict::visitMore(SlotVisitor&);
template void PyDict::visitMore(AbstractSlotVisitor&);

static void setTable(PyDict* dict, DictTable* table)
{
    vm().mutatorFence();
    abandonStorage(std::exchange(dict->table, table));
    vm().writeBarrier(dict);
}

bool PyDict::resizeTable(uint8_t log2Size)
{
    if (log2Size > 31)
        return memoryError();
    DictTable header { log2Size, static_cast<uint8_t>(log2Size + (log2Size >= 8) + (log2Size >= 16)), table->hasOnlyStringKeys, static_cast<unsigned>(usableFraction(1ULL << log2Size) - used), static_cast<unsigned>(used), table->sharesKeysWith };
    auto* result = new (TRY(allocateAuxiliary(byteSize(header)))) DictTable(header);
    std::fill_n(result->indices<int64_t>(), 1ULL << (header.log2IndexBytes - 3), -1);
    DictEntry* entries = result->entries();
    std::copy_if(table->entries(), table->entries() + table->entryCount, entries, [](auto& entry) { return !!entry.key; });
    withIndices(result, [&](auto* indices) {
        for (ssize i = 0; i < used; ++i)
            addIndex(result, indices, entries[i].hash, i);
    });
    setTable(this, result);
    return true;
}

void PyDict::releaseBySharedKeys(const ScopedLambda<void(JSValue)>& release)
{
    TRY_VOID(table->hasOnlyStringKeys && used <= 30);
    for (JSValue name : *PyType::of(table->sharesKeysWith.decode())->staticAttributes) {
        if (DictEntry* entry = name.isString() ? entryOfName(table, asString(name), hashStr(asString(name))) : nullptr)
            release(std::exchange(entry->value, None));
    }
}

bool PyDict::reserve(ssize count, bool forStrings) { return !isNative() || count <= table->usable || (resizeTable(log2SizeFor(((used + count) * 3 + 1) / 2)) && (table->hasOnlyStringKeys &= forStrings, true)); }

template<auto isEqualTo, ssize failure> static ALWAYS_INLINE ssize search(PyDict* dict, JSValue key, ssize hash)
{
    constexpr ssize restart = -4;
    ssize result;
    do {
        DictTable* table = dict->table;
        result = withIndices(table, [&](auto* indices) ALWAYS_INLINE_LAMBDA -> ssize {
            DictEntry* entries = table->entries();
            for (Probe probe(table, hash);; probe.next()) {
                ssize index = indices[probe.slot];
                if (index < 0) {
                    if (index == PyDict::notFound)
                        return index;
                    continue;
                }
                JSValue candidate = entries[index].key;
                if (candidate == key)
                    return index;
                if (entries[index].hash != hash)
                    continue;
                Truth isEqual = isEqualTo(candidate, key, EQ);
                if (!isEqual)
                    return failure;
                if (table != dict->table || entries[index].key != candidate)
                    return restart;
                if (*isEqual)
                    return index;
            }
        });
    } while (result == restart);
    return result;
}
ssize PyDict::indexOf(JSValue key, ssize hash) { return search<compareSlow, lookupFailed>(this, key, hash); }
ssize indexOfCollidingKey(PyDict* dict, JSValue key, ssize hash) { return search<compareQuickly, undecided>(dict, key, hash); }

DictEntry* entryOfNameSlow(DictTable* table, JSString* name, ssize hash)
{
    return withIndices(table, [&](auto* indices) ALWAYS_INLINE_LAMBDA -> DictEntry* {
        for (Probe probe(table, hash);; probe.next()) {
            ssize index = indices[probe.slot];
            DictEntry* entry = table->entries() + index;
            if (index == PyDict::notFound || (index >= 0 && (entry->key == name || (entry->hash == hash && equalStrings(as<JSString>(entry->key), name)))))
                return index < 0 ? nullptr : entry;
        }
    });
}

static GlobalCell* cellIn(PyDict* dict, const DictEntry& entry) { return dict->absentCells && hasJSType(entry.value, CellType) ? as<GlobalCell>(entry.value) : nullptr; }

void GlobalCell::set(JSValue newValue)
{
    isAbsent.fireAll(Py::vm(), "Python global defined");
    if (bindings) [[unlikely]]
        publish(this, newValue);
    lazyImport = hidesValue || isLazyImport(newValue) ? orNone(std::exchange(newValue, { })) : JSValue();
    if (value == newValue)
        return;
    isConstant.touch(Py::vm(), "Python global changed");
    value = newValue;
}

GlobalCell* PyDict::cellFor(JSString* name)
{
    PoolScope scope;
    if (!absentCells || absentCells == rt().noCells)
        absentCells = newDict();
    ssize index = search<[](JSValue key, JSValue name, CompareOp) -> Truth { return key.isString() && equalStrings(asString(key), asString(name)); }, lookupFailed>(this, name, hashStr(name));
    if (JSValue existing = index >= 0 ? cellIn(this, table->entries()[index]) : absentCells->get(name))
        return as<GlobalCell>(existing);
    auto* cell = makeCell<GlobalCell>(plainCellStructure<GlobalCell>(), sizeof(GlobalCell));
    cell->owner = this;
    cell->name = name;
    cell->hidesValue = (rt().watchedKinds >> WatchedDicts & 1) || isGuarded() || !table->hasOnlyStringKeys;
    if (index >= 0) {
        cell->set(table->entries()[index].value);
        didReplace(this, std::exchange(table->entries()[index].value, cell), cell);
        Py::vm().writeBarrier(this, cell);
    } else
        absentCells->set(name, cell), cell->hidesValue ? cell->set({ }) : void();
    return cell;
}

void PyDict::reportChanges()
{
    if (!absentCells)
        absentCells = rt().noCells;
    for (PyDict* dict : { this, absentCells.get() }) {
        for (auto& entry : std::span(dict->table->entries(), dict->table->entryCount)) {
            if (GlobalCell* cell = entry.key ? cellIn(this, entry) : nullptr)
                cell->hidesValue = true, cell->set(noted(cell->get()));
        }
    }
}

void PyDict::reportChanges(PyType* type)
{
    ofClass = type;
    if (!absentCells)
        absentCells = rt().noCells;
}
static ALWAYS_INLINE bool didChange(PyDict* dict, JSValue key)
{
    if (dict->ofClass && !isDead(dict->ofClass)) [[unlikely]]
        dict->ofClass->modified(key && isStr(key) ? intern(asStr(key)) : JSValue());
    return true;
}

bool PyDict::insertNew(JSValue key, ssize hash, JSValue value)
{
    if (absentCells) [[unlikely]] {
        TRY(mayChangeItem(this, key, Change::Add));
        tellWatchers(WatchedDicts, 0, this, key, value);
        if (!key.isString() && table->hasOnlyStringKeys)
            reportChanges();
        if (JSValue cell = key.isString() ? TRY(absentCells->pop(key)) : JSValue())
            as<GlobalCell>(cell)->set(std::exchange(value, cell));
    }
    TRY_KEEPING((table->usable && (key.isString() || !table->hasOnlyStringKeys)) || resizeTable(log2SizeFor(used * 3)));
    withIndices(table, [&](auto* indices) { addIndex(table, indices, hash, table->entryCount); });
    didAdd(this, { &(table->entries()[table->entryCount] = { hash, key, value }).key, 2 });
    Py::vm().mutatorFence();
    ++table->entryCount;
    table->hasOnlyStringKeys &= key.isString();
    --table->usable;
    ++used;
    if (key.isCell() || value.isCell())
        Py::vm().writeBarrier(this);
    return didChange(this, key);
}

static void retireCell(PyDict* dict, const DictEntry& entry)
{
    if (GlobalCell* cell = cellIn(dict, entry)) [[unlikely]] {
        cell->set({ });
        dict->absentCells->set(entry.key, cell);
    }
}

void PyDict::removeAt(ssize index)
{
    if (absentCells) [[unlikely]]
        tellWatchers(WatchedDicts, 2, this, table->entries()[index].key);
    DictEntry entry = std::exchange(table->entries()[index], { });
    withIndices(table, [&](auto* indices) {
        Probe probe(table, entry.hash);
        while (indices[probe.slot] != index)
            probe.next();
        indices[probe.slot] = dummyIndex;
    });
    --used;
    didReplace(this, entry.key, { });
    retireCell(this, entry);
    didReplace(this, entry.value, { });
    didChange(this, entry.key);
}

bool PyDict::tryClear()
{
    if (!isNative())
        return clearForeign(this);
    for (auto& entry : std::span(table->entries(), isGuarded() ? table->entryCount : 0))
        TRY(!entry.key || mayChangeItem(this, entry.key, Change::Remove));
    return clear(), true;
}

void PyDict::clear()
{
    if (!isNative())
        return void(clearForeign(this) || deferError());
    if (absentCells && table != emptyDictTable)
        tellWatchers(WatchedDicts, 4, this);
    if (table->sharesKeysWith)
        releaseBySharedKeys([&](JSValue value) { willRemove(this, { &value, 1 }); });
    for (auto& entry : std::span(table->entries(), table->entryCount))
        absentCells && entry.key ? retireCell(this, entry) : void(), willRemove(this, std::array { entry.value, entry.key });
    abandonStorage(std::exchange(table, emptyDictTable));
    used = 0;
    didChange(this, { });
}

static NEVER_INLINE Failure unhashableKey(PyDict* dict, JSValue key)
{
    if (isExactly(currentError(), ty().TypeError))
        typeError("cannot use '%T' as a %s key (%S)", key, isFrozenDict(dict) ? "frozendict" : "dict", takeError());
    return { };
}

static ALWAYS_INLINE Size hashKey(PyDict* dict, JSValue key)
{
    Size result = dict->isNative() ? hash(key) : -1;
    return result ? result : unhashableKey(dict, key);
}

static ALWAYS_INLINE ssize quickIndexOf(PyDict* dict, JSValue key, ssize hash)
{
    ssize index = withIndices(dict->table, [&](auto* indices) -> ssize { return indices[Probe(dict->table, hash).slot]; });
    return index == PyDict::notFound || (index >= 0 && dict->table->entries()[index].key == key) ? index : dict->indexOf(key, hash);
}

static ALWAYS_INLINE Maybe valueAt(PyDict* dict, ssize index) { return index >= 0 ? noted(TRY_KEEPING(dict->valueOf(dict->table->entries()[index]))) : index == PyDict::notFound ? JSValue() : Maybe(); }
Maybe PyDict::find(JSValue key, ssize hash) { return isNative() && hash != -1 ? valueAt(this, quickIndexOf(this, key, hash)) : find(key); }
Maybe PyDict::find(JSValue key) { return isNative() ? valueAt(this, quickIndexOf(this, key, TRY_KEEPING(hashKey(this, key)))) : findInForeign(this, key); }
Truth PyDict::contains(JSValue key)
{
    if (!isNative()) [[unlikely]]
        return !!TRY(findInForeign(this, key, false));
    ssize index = quickIndexOf(this, key, TRY_KEEPING(hashKey(this, key)));
    return index == lookupFailed ? Truth() : index >= 0;
}

JSValue PyDict::get(JSString* key)
{
    if (!mayRunCode() && table->hasOnlyStringKeys) [[likely]]
        return noted(storedValueOf(*TRY_KEEPING(entryOfName(table, key, hashStr(key)))));
    ErrorSaver saver;
    return find(key, hashStr(key)).value_or(JSValue());
}

bool PyDict::set(JSValue key, ssize hash, JSValue value)
{
    if (!isNative() || hash == -1) [[unlikely]]
        return isNative() ? set(key, value) : putInForeign(this, key, value);
    ssize index = quickIndexOf(this, key, hash);
    if (index < 0)
        return index == notFound && insertNew(key, hash, value);
    DictEntry& entry = table->entries()[index];
    if (absentCells) [[unlikely]] {
        if (storedValueOf(entry).isGetterSetter())
            return !!access(storedValueOf(entry), value);
        TRY(mayChangeItem(this, key, Change::Replace));
        storedValueOf(entry) == value ? void() : tellWatchers(WatchedDicts, 1, this, key, value);
    }
    if (GlobalCell* cell = cellIn(this, entry)) [[unlikely]]
        cell->set(value);
    else {
        didReplace(this, std::exchange(entry.value, value), value);
        Py::vm().writeBarrier(this, value);
    }
    return didChange(this, key);
}

bool PyDict::set(JSValue key, JSValue value) { return key && value && set(key, TRY_KEEPING(hashKey(this, key)), value); }

JSValue PyDict::setDefault(JSValue key, JSValue value)
{
    ssize hash = TRY(hashKey(this, key));
    if (JSValue existing = TRY(find(key, hash)))
        return existing;
    TRY(value && (isNative() ? insertNew(key, hash, value) : putInForeign(this, key, value)));
    return value;
}

Maybe PyDict::pop(JSValue key, ssize hash, bool needsValue)
{
    if (!isNative() || hash == -1) [[unlikely]]
        return isNative() ? pop(key) : popFromForeign(this, key, needsValue);
    ssize index = indexOf(key, hash);
    TRY(index != lookupFailed);
    if (index < 0)
        return JSValue();
    JSValue value = noted(storedValueOf(table->entries()[index]));
    TRY(!absentCells || mayChangeItem(this, key, Change::Remove));
    removeAt(index);
    return absentCells && needsValue && value.isGetterSetter() ? TRY(access(value, { })) : value;
}

Maybe PyDict::pop(JSValue key) { return (isNative() ? used : key.isString() || size()) ? pop(key, TRY(hashKey(this, key))) : JSValue(); }
bool PyDict::remove(JSValue key) { return SUCCEEDS(TRY(pop(key, TRY(hashKey(this, key)), false))) || keyError(key); }

static bool cloneTable(PyDict* dict, PyDict* other)
{
    void* table = TRY(allocateAuxiliary(byteSize(*other->table)));
    memcpy(table, other->table, byteSize(*other->table));
    static_cast<DictTable*>(table)->sharesKeysWith = dict->table->sharesKeysWith;
    auto entries = std::span(static_cast<DictTable*>(table)->entries(), other->table->entryCount);
    for (auto& entry : other->absentCells ? entries : entries.first(0))
        entry.value = entry.key && cellIn(other, entry) ? cellIn(other, entry)->get() : entry.value;
    setTable(dict, static_cast<DictTable*>(table));
    dict->used = other->used;
    for (auto& entry : entries)
        didAdd(dict, { &entry.key, 2 });
    return didChange(dict, { });
}

bool PyDict::merge(JSValue mapping, Merge mode, JSValue* duplicate)
{
    auto shouldStore = [&](JSValue key, Maybe existing) -> Truth {
        if (!TRY(existing))
            return true;
        if (!duplicate)
            return false;
        *duplicate = key;
        return { };
    };
    if (!isAnyDict(mapping) || typeOf(mapping)->tp_iter != ty().dict->tp_iter) {
        FOR_EACH(key, TRY(mappingKeys(mapping))) {
            if (mode == Merge::Override || TRY(shouldStore(key, find(key))))
                TRY(set(key, getItem(mapping, key)));
        }
        return true;
    }
    PyDict* other = asDict(mapping);
    if (other != this && (mayRunCode() || other->mayRunCode())) [[unlikely]] {
        FOR_EACH(key, TRY(other->keys())) {
            if (JSValue value = TRY(other->find(key)); value && (mode == Merge::Override || TRY(shouldStore(key, find(key)))))
                TRY(set(key, value));
        }
        return true;
    }
    if (other == this || !other->used)
        return true;
    if (!used && !(absentCells && absentCells->used) && other->used == other->table->entryCount
        && (other->table->log2Size == log2MinSize || usableFraction(1ULL << (other->table->log2Size - 1)) < static_cast<size_t>(other->used)))
        return tellWatchers(WatchedDicts, 3, this, other), cloneTable(this, other);
    TRY(usableFraction(1ULL << table->log2Size) >= static_cast<size_t>(other->used) || reserve(other->used, other->table->hasOnlyStringKeys));
    ssize originalSize = other->used;
    FOR_EACH_ENTRY(DictEntry, entry, other) {
        if (mode == Merge::Override || TRY(shouldStore(entry.key, find(entry.key, entry.hash))))
            TRY(set(entry.key, entry.hash, entry.value));
        if (settle(); originalSize != other->used)
            return runtimeError("dict mutated during update");
    }
    return true;
}

bool PyDict::mergePairs(JSValue iterable, Merge mode)
{
    ssize i = 0;
    FOR_EACH(item, iterable) {
        auto pair = FastSequence::of(item, "object is not iterable");
        if (!pair)
            return errorMatches(ty().TypeError) && noteError("Cannot convert dictionary update sequence element #%zd to a sequence", i);
        if (pair->size() != 2)
            return valueError("dictionary update sequence element #%zd has length %zd; 2 is required", i, pair->size()), letGoInOrder({ &item, 1 }), false;
        TRY(mode == Merge::Override ? set((*pair)[0], (*pair)[1]) : !!setDefault((*pair)[0], (*pair)[1]));
        ++i;
    }
    return true;
}

bool PyDict::update(JSValue other) { return TRY(isExactAnyDict(other) || TRY(hasAttr(other, ID(keys))) ? merge(other) : mergePairs(other)); }

static PyDict* copyInto(PyDict* result, PyDict* source)
{
    TRY(source->mayRunCode() ? result->merge(source) : !source->used || (typeOf(source)->tp_iter == ty().dict->tp_iter && source->used >= source->table->entryCount * 2 / 3 ? cloneTable(result, source) : result->merge(source)));
    return result;
}
PyDict* PyDict::copy()
{
    PyDict* result = copyInto(newDict(), this);
    if (isNative() && table->sharesKeysWith && result && result->used)
        result->table->sharesKeysWith = table->sharesKeysWith, Py::vm().writeBarrier(result);
    return result;
}
static PyDict* copyOfSameKind(PyDict* dict) { return copyInto(isFrozenDict(dict) ? make<PyFrozenDict>(ty().frozendict) : isMap(dict) ? asDict(newForeignLike(dict)) : newDict(), dict); }

enum class Part : uint8_t { Key, Value, Item };
static JSValue partOf(Part part, JSValue key, JSValue value) { return part == Part::Key ? key : part == Part::Value ? value : tupleOf(key, value); }

static PyList* listByIterating(PyDict*, Part);
static PyList* listOfParts(PyDict* dict, Part part)
{
    if (dict->mayRunCode()) [[unlikely]]
        return listByIterating(dict, part);
    PyList* result = TRY(newList(dict->size()));
    for (ssize i = 0; auto [key, value] : tidily(dict->borrowed()))
        result->set(i++, partOf(part, key, value));
    return result;
}
PyList* PyDict::keys() { return listOfParts(this, Part::Key); }
PyList* PyDict::values() { return listOfParts(this, Part::Value); }
PyList* PyDict::items() { return listOfParts(this, Part::Item); }

// Iterators


extern TypeSpec dict_itemiterator_spec;
static PyDictIterator* newIterator(PyType* type, PyDict* dict, bool isReversed = false)
{
    PyTuple* lent = type == TYPE(dict_itemiterator) ? newTupleToLend(2) : nullptr;
    auto* iterator = make<PyDictIterator>(type);
    if (ForeignCursor cursor; !dict->isNative()) [[unlikely]] {
        TRY(cursor.start(dict, isReversed));
        iterator->dict = asDict(LAZY(({ PyDict* standIn = newDict(); standIn->reportChanges(), standIn; }))); // Keeps compiled code away.
        iterator->source = dict, iterator->state = cursor.state, iterator->position = cursor.position;
        iterator->used = iterator->remaining = isJSArray(cursor.state) ? asArray(cursor.state)->length() : sizeOfForeign(dict);
        return iterator;
    }
    initialize(iterator->dict, dict, iterator->lent, lent);
    iterator->used = iterator->remaining = dict->used;
    iterator->position = isReversed ? dict->table->entryCount - 1LL : 0;
    return iterator;
}

static NEVER_INLINE JSValue nextForeignPart(PyDictIterator* self, Part part)
{
    ForeignCursor cursor { self->source, self->state, self->position, self->used - self->remaining };
    JSValue key, value;
    bool isFound = self->used >= 0 && (!knowsItsSize(self->source) || self->used == sizeOfForeign(self->source)) && TRY(cursor.next(key, value, part != Part::Key));
    self->state = cursor.state, self->position = cursor.position;
    if (isFound && value && self->remaining--)
        return partOf(part, key, value);
    if (self->used != sizeOfForeign(self->source))
        return self->used = -1, runtimeError("dictionary changed size during iteration");
    self->dict.clear(), self->source.clear(), self->state.clear();
    return isFound ? runtimeError("dictionary keys changed during iteration") : JSValue();
}

template<Part part, ssize step> static JSValue nextPart(PyDictIterator* self)
{
    PyDict* dict = TRY(self->dict.get());
    if (self->source) [[unlikely]]
        return nextForeignPart(self, part);
    if (self->used != dict->used) {
        self->used = -1;
        return runtimeError("dictionary changed size during iteration");
    }
    DictEntry* entries = dict->table->entries();
    ssize i = self->position;
    while (isValidIndex(i, dict->table->entryCount) && !entries[i].key)
        i += step;
    if (bool found = isValidIndex(i, dict->table->entryCount); !found || !self->remaining) {
        TRY(!found || mayHaveEffects());
        self->dict.clear();
        return found ? runtimeError("dictionary keys changed during iteration") : JSValue();
    }
    TRY(!dict->isGuarded() || willHaveEffects());
    self->position = i + step;
    --self->remaining;
    if (JSValue key = entries[i].key; part == Part::Item && dict->isGuarded()) [[unlikely]]
        return noted(key), tupleOf(key, TRY(dict->valueOf(entries[i])));
    return part == Part::Key ? entries[i].key : part == Part::Value ? dict->valueOf(entries[i]) : recyclePair(self->lent, entries[i].key, dict->valueOf(entries[i]));
}

DEF(iterator, __length_hint__)(PyDictIterator* self) { return pyInt(self->dict && self->used == asDict(self->source ?: self->dict)->size() ? self->remaining : 0); }
DEF(iterator, __reduce__)(PyDictIterator* self)
{
    auto* copy = make<PyDictIterator>(typeOf(self));
    copy->dict = self->dict, copy->source = self->source, copy->state = self->state;
    copy->used = self->used;
    copy->position = self->position;
    copy->remaining = self->remaining;
    PyList* list = TRY(toList(copy));
    return tupleOf(TRY(builtin(ID(iter))), tupleOf(list));
}

PY_TYPE(dict_keyiterator, "dict_keyiterator", PyDictIterator, object)
SHARE(dict_keyiterator, iterator, __length_hint__, __reduce__)
USE_SLOT(dict_keyiterator, tp_iternext, (nextPart<Part::Key, 1>))
PY_TYPE(dict_valueiterator, "dict_valueiterator", PyDictIterator, object)
SHARE(dict_valueiterator, iterator, __length_hint__, __reduce__)
USE_SLOT(dict_valueiterator, tp_iternext, (nextPart<Part::Value, 1>))
PY_TYPE(dict_itemiterator, "dict_itemiterator", PyDictIterator, object)
SHARE(dict_itemiterator, iterator, __length_hint__, __reduce__)
USE_SLOT(dict_itemiterator, tp_iternext, (nextPart<Part::Item, 1>))
PY_TYPE(dict_reversekeyiterator, "dict_reversekeyiterator", PyDictIterator, object)
SHARE(dict_reversekeyiterator, iterator, __length_hint__, __reduce__)
USE_SLOT(dict_reversekeyiterator, tp_iternext, (nextPart<Part::Key, -1>))
PY_TYPE(dict_reversevalueiterator, "dict_reversevalueiterator", PyDictIterator, object)
SHARE(dict_reversevalueiterator, iterator, __length_hint__, __reduce__)
USE_SLOT(dict_reversevalueiterator, tp_iternext, (nextPart<Part::Value, -1>))
PY_TYPE(dict_reverseitemiterator, "dict_reverseitemiterator", PyDictIterator, object)
SHARE(dict_reverseitemiterator, iterator, __length_hint__, __reduce__)
USE_SLOT(dict_reverseitemiterator, tp_iternext, (nextPart<Part::Item, -1>))
static PyList* listByIterating(PyDict* dict, Part part) { return toList(newIterator(part == Part::Key ? TYPE(dict_keyiterator) : part == Part::Value ? TYPE(dict_valueiterator) : TYPE(dict_itemiterator), dict)); }

// Views

PY_TYPE(dict_keys, "dict_keys", PyDictView, object)
PY_TYPE(dict_values, "dict_values", PyDictView, object)
PY_TYPE(dict_items, "dict_items", PyDictView, object)

PyDictView* PyDictView::create(PyType* type, PyDict* dict)
{
    auto* view = make<PyDictView>(type);
    view->dict = dict;
    return view;
}

static bool isKeys(JSValue value) { return isInstanceOf(value, TYPE(dict_keys)); }
static bool isItems(JSValue value) { return isInstanceOf(value, TYPE(dict_items)); }
static bool isSetView(JSValue value) { return isKeys(value) || isItems(value); }
static PyDict* dictOf(JSValue view) { return as<PyDictView>(view)->dict; }
static PySet* toSet(JSValue self) { return newSet(isKeys(self) && isExactAnyDict(dictOf(self)) ? dictOf(self) : self); }

static Truth allContainedIn(JSValue self, JSValue other)
{
    FOR_EACH(item, self) {
        if (!TRY(contains(other, item)))
            return false;
    }
    return true;
}

static JSValue updatedSet(JSValue self, JSString* method, JSValue other)
{
    PySet* result = TRY(toSet(self));
    TRY(!!callMethod(result, method, other));
    return result;
}

GETTER(view, mapping)(PyDictView* self) { return newMappingProxy(self->dict); }
SLOT(view, sq_length)(PyDictView* self) { return unlessDeferred<Size>(self->dict->size()); }
SLOT(view, tp_repr)(JSValue self)
{
    ReprGuard guard(self);
    return guard.isRecursive ? STR("...") : format("%s(%R)", self, TRY(toList(self)));
}
SLOT(view, tp_richcompare)(JSValue self, JSValue other, CompareOp op)
{
    if (!isAnySet(other) && !isSetView(other))
        return NotImplemented;
    ssize size = TRY(length(self));
    bool result = compareWith(op == NE ? EQ : op, size, TRY(length(other))) && TRY(op >= GT ? allContainedIn(other, self) : allContainedIn(self, other));
    return pyBool(result != (op == NE));
}
SLOT(view, nb_subtract)(JSValue self, JSValue other) { return updatedSet(self, ID(difference_update), other); }
SLOT(view, nb_or)(JSValue self, JSValue other) { return updatedSet(self, ID(update), other); }
SLOT(view, nb_and)(JSValue self, JSValue other)
{
    if (!isSetView(self))
        std::swap(self, other);
    if (isExactSet(other) && dictOf(self)->size() <= as<PySet>(other)->size())
        return callMethod(other, ID(intersection), self);
    if (isSetView(other) && dictOf(other)->size() > dictOf(self)->size())
        std::swap(self, other);
    PySet* result = newSet();
    FOR_EACH(key, other)
        TRY(!TRY(contains(self, key)) || result->add(key));
    return result;
}
SLOT(view, nb_xor)(JSValue self, JSValue other)
{
    if (!isItems(self) || !isItems(other))
        return updatedSet(self, ID(symmetric_difference_update), other);
    PyDict* remaining = TRY(dictOf(self)->copy());
    PySet* result = newSet();
    DictEntry entry;
    for (ssize position = 0, mark = pool.size; dictOf(other)->next(position, entry) && entry.hold(); drainPool(mark)) {
        JSValue value = TRY(remaining->find(entry.key, entry.hash));
        TRY(value && TRY(equals(value, entry.value)) ? TRY(remaining->pop(entry.key, entry.hash)) || keyError(entry.key) : result->add(tupleOf(entry.key, entry.value)));
    }
    TRY(result->update(TRY(remaining->items())));
    return result;
}
DEF(view, isdisjoint)(JSValue self, JSValue other)
{
    if (self == other)
        return pyBool(!dictOf(self)->size());
    if (ssize size = dictOf(self)->size(); (isAnySet(other) || isSetView(other)) && TRY(length(other)) > size)
        std::swap(self, other);
    FOR_EACH(item, other) {
        if (TRY(contains(self, item)))
            return False;
    }
    return True;
}

SHARE(dict_keys, view, mapping, sq_length, tp_repr, tp_richcompare, nb_subtract, nb_and, nb_xor, nb_or, isdisjoint)
SLOT(dict_keys, tp_iter)(PyDictView* self) { return newIterator(TYPE(dict_keyiterator), self->dict); }
SLOT(dict_keys, sq_contains)(PyDictView* self, JSValue key) { return self->dict->contains(key); }
DEF(dict_keys, __reversed__)(PyDictView* self) { return newIterator(TYPE(dict_reversekeyiterator), self->dict, true); }

SHARE(dict_items, view, mapping, sq_length, tp_repr, tp_richcompare, nb_subtract, nb_and, nb_xor, nb_or, isdisjoint)
SLOT(dict_items, tp_iter)(PyDictView* self) { return newIterator(TYPE(dict_itemiterator), self->dict); }
SLOT(dict_items, sq_contains)(PyDictView* self, JSValue item)
{
    JSValue found = isTuple(item) && asTuple(item)->size() == 2 ? TRY(self->dict->find(asTuple(item)->at(0))) : JSValue();
    return found ? equals(found, asTuple(item)->at(1)) : false;
}
DEF(dict_items, __reversed__)(PyDictView* self) { return newIterator(TYPE(dict_reverseitemiterator), self->dict, true); }

SHARE(dict_values, view, mapping, sq_length, tp_repr)
SLOT(dict_values, tp_iter)(PyDictView* self) { return newIterator(TYPE(dict_valueiterator), self->dict); }
DEF(dict_values, __reversed__)(PyDictView* self) { return newIterator(TYPE(dict_reversevalueiterator), self->dict, true); }

// dict

static bool updateFromArgs(PyDict* self, const Args& args, const char* name)
{
    TRY(checkPositional(name, args.size(), 0, 1) && (!args.size() || self->update(args[0])) && args.checkKeywords());
    for (ssize i = 0; i < args.keywordCount(); ++i)
        TRY(self->set(args.keywords->at(i), args.keywordValue(i)));
    return true;
}

JSValue dictFromKeys(PyType* type, JSValue iterable, JSValue value)
{
    JSValue result = TRY(call(type));
    bool needsCopy = isFrozenDict(result) && type != ty().frozendict;
    if (needsCopy)
        result = TRY(copyOfSameKind(asDict(result)));
    if (!isExactAnyDict(result)) {
        FOR_EACH(key, iterable)
            TRY(setItem(result, key, value));
        return result;
    }
    PyDict* dict = asDict(result);
    auto addAll = [&](auto* source, auto entry, bool forStrings) -> bool {
        TRY(dict->reserve(source->size(), forStrings));
        for (ssize position = 0, mark = pool.size; source->next(position, entry) && entry.hold(); drainPool(mark))
            TRY(dict->set(entry.key, entry.hash, value));
        return true;
    };
    if (isExactAnyDict(iterable))
        TRY(addAll(asDict(iterable), DictEntry { }, !isNativeDict(iterable) || asDict(iterable)->table->hasOnlyStringKeys));
    else if (isExactAnySet(iterable))
        TRY(addAll(as<PySet>(iterable), SetEntry { }, false));
    else {
        FOR_EACH(key, iterable)
            TRY(dict->set(key, value));
    }
    return needsCopy ? call(type, dict) : dict;
}

PY_TYPE(dict, "dict", PyDict, object)
USE_SLOT(dict, tp_hash, hashNotImplemented)
INIT(dict)(PyDict* self, const Args& args) { return updateFromArgs(self, args, "dict"); }
SLOT(dict, tp_repr)(PyDict* self)
{
    ReprGuard guard(self);
    if (guard.isRecursive)
        return STR("{...}");
    StrBuilder builder;
    builder.append('{');
    for (bool isFirst = true; auto [key, value] : *self) {
        if (!std::exchange(isFirst, false))
            builder.append(", ");
        TRY(builder.appendRepr(key));
        builder.append(": ");
        TRY(builder.appendRepr(value));
    }
    builder.append('}');
    return builder.finish();
}
SLOT(dict, tp_richcompare)(PyDict* self, JSValue other, CompareOp op)
{
    if (!isAnyDict(other) || (op != EQ && op != NE))
        return NotImplemented;
    bool isEqual = self->size() == asDict(other)->size();
    DictEntry entry;
    for (ssize position = 0, mark = pool.size; isEqual && self->next(position, entry) && entry.hold(); drainPool(mark)) {
        JSValue value = TRY(asDict(other)->find(entry.key, entry.hash));
        isEqual = value && TRY(equals(entry.value, value));
    }
    return pyBool(isEqual == (op == EQ));
}
SLOT(dict, tp_iter)(PyDict* self) { return newIterator(TYPE(dict_keyiterator), self); }
SLOT(dict, mp_length)(PyDict* self) { return PROFILE_IF_DERIVED(self, __len__), unlessDeferred<Size>(self->size()); }
SLOT(dict, mp_subscript)(PyDict* self, JSValue key)
{
    PROFILE_IF_DERIVED(self, __getitem__);
    JSValue value = TRY(self->find(key));
    if (!value && !isExactAnyDict(self))
        value = TRY(applySpecial(self, ID(__missing__), { key }));
    return value ? value : keyError(key);
}
SLOT(dict, mp_ass_subscript)(PyDict* self, JSValue key, JSValue value) { return value ? PROFILE_IF_DERIVED(self, __setitem__), self->set(key, value) : self->remove(key); }
SLOT(dict, sq_contains)(PyDict* self, JSValue key) { return PROFILE_IF_DERIVED(self, __contains__), self->contains(key); }
SLOT(dict, nb_inplace_or)(PyDict* self, JSValue other) { return self->update(other) ? self : nullptr; }
SLOT(dict, nb_or)(JSValue self, JSValue other) { return isAnyDict(self) && isAnyDict(other) ? dict_nb_inplace_or(TRY(copyOfSameKind(asDict(self))), other) : NotImplemented; }
ONLY_WRITES(dict, Nothing, __contains__, __getitem__, __reversed__, get, keys, values, items, copy)
ONLY_WRITES(dict, Tables, setdefault, pop, popitem, clear)
DEF(dict, __contains__)(PyDict* self, JSValue key) { return pyBool(self->contains(key)); }
DEF(dict, __getitem__)(PyDict* self, JSValue key) { return dict_mp_subscript(self, key); }
ssize PyDict::reportedSize(ssize ofEntry, ssize ofIndex) { return typeOf(this)->basicSize + (table == emptyDictTable ? 0 : 32 + (1ULL << table->log2IndexBytes) + (ofIndex << table->log2Size) + usableFraction(1ULL << table->log2Size) * ofEntry); }
DEF(dict, __sizeof__)(PyDict* self) { return pyInt(self->isNative() ? self->reportedSize(self->table->hasOnlyStringKeys ? 16 : 24) : self->estimatedSizeInBytes(vm())); }
DEF(dict, __reversed__)(PyDict* self) { return newIterator(TYPE(dict_reversekeyiterator), self, true); }
DEF(dict, get)(PyDict* self, JSValue key, JSValue otherwise)
{
    JSValue value = TRY(self->find(key));
    return value ? value : otherwise;
}
DEF(dict, setdefault)(PyDict* self, JSValue key, JSValue value) { return self->setDefault(key, value); }
DEF(dict, pop)(PyDict* self, JSValue key, JSValue otherwise)
{
    JSValue value = TRY(self->pop(key));
    return value ? value : otherwise ? otherwise : keyError(key);
}
DEF(dict, popitem)(PyDict* self)
{
    if (!self->size())
        return raise(ty().KeyError, "popitem(): dictionary is empty");
    if (JSValue key = self->mayRunCode() ? orNone(TRY(next(TRY(dict___reversed__(self))))) : JSValue()) [[unlikely]]
        return tupleOf(key, TRY(dict_pop(self, key, { })));
    DictEntry* entries = self->table->entries();
    ssize i = self->table->entryCount - 1;
    while (!entries[i].key)
        --i;
    PyTuple* result = tupleOf(entries[i].key, self->valueOf(entries[i]));
    self->removeAt(i);
    self->table->entryCount = i;
    return result;
}
DEF(dict, keys)(PyDict* self) { return PyDictView::create(TYPE(dict_keys), self); }
DEF(dict, values)(PyDict* self) { return PyDictView::create(TYPE(dict_values), self); }
DEF(dict, items)(PyDict* self) { return PyDictView::create(TYPE(dict_items), self); }
DEF(dict, update)(PyDict* self, const Args& args) { return noneIf(updateFromArgs(self, args, "update")); }
DEF(dict, copy)(PyDict* self) { return self->isNative() ? self->copy() : copyOfSameKind(self); }
DEF(dict, clear)(PyDict* self) { return noneIf(self->tryClear()); }
CLASSMETHOD(dict, fromkeys)(PyType* type, JSValue iterable, JSValue value) { return dictFromKeys(type, iterable, value); }

PY_TYPE(frozendict, "frozendict", PyFrozenDict, object)
SHARE(frozendict, dict, tp_richcompare, tp_iter, mp_length, mp_subscript, sq_contains, __contains__, __getitem__, __sizeof__, __reversed__, get, keys, values, items, fromkeys)
NEW(frozendict)(PyType* type, const Args& args)
{
    auto* self = allocateAs<PyDict>(type);
    TRY(updateFromArgs(self, args, "frozendict"));
    return self;
}
SLOT(frozendict, tp_vectorcall)(PyType* type, const Args& args) { return args.size() == 1 && !args.keywords && isExactly(args[0], type) ? args[0] : frozendict___new__(type, args); }
SLOT(frozendict, tp_repr)(PyDict* self) { return format("%s(%U)", self, self->used ? TRY(dict_tp_repr(self)) : emptyStr()); }
SLOT(frozendict, tp_hash)(PyFrozenDict* self)
{
    if (self->cachedHash != -1)
        return self->cachedHash;
    TRY(checkStack(" while hashing a frozendict"));
    UnorderedHashAccumulator result;
    DictEntry entry;
    for (ssize position = 0; self->next(position, entry);) {
        HashAccumulator pair;
        pair.add(entry.hash);
        pair.add(TRY(hash(entry.value)));
        pair.value += 2 ^ (HashAccumulator::prime5 ^ 3527539);
        result.add(pair.finish());
    }
    return self->cachedHash = result.finish(self->used);
}
SLOT(frozendict, nb_or)(JSValue self, JSValue other)
{
    if (isExactly(self, ty().frozendict)) {
        if (!asDict(self)->used && isExactly(other, ty().frozendict))
            return other;
        if (isExactAnyDict(other) && !asDict(other)->size())
            return self;
    }
    return dict_nb_or(self, other);
}
DEF(frozendict, copy)(PyDict* self) { return isExactly(self, ty().frozendict) ? self : copyOfSameKind(self); }
DEF(frozendict, __getnewargs__)(JSValue self) { return tupleOf(TRY(call(ty().dict, self))); }

#include "PyDict.inc"

} // namespace JSC::Py
