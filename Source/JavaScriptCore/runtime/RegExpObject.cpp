/*
 *  Copyright (C) 1999-2000 Harri Porten (porten@kde.org)
 *  Copyright (C) 2003-2023 Apple Inc. All rights reserved.
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation; either
 *  version 2 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Lesser General Public License for more details.
 *
 *  You should have received a copy of the GNU Lesser General Public
 *  License along with this library; if not, write to the Free Software
 *  Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 */

#include "config.h"
#include "RegExpObject.h"

#include "OwnLastIndices.h"
#include "RegExpObjectInlines.h"
#include "VMGroup.h"

namespace JSC {

JSObject* RegExpObject::literalAsReceiverSlow(JSGlobalObject* globalObject, CodeBlock* codeBlock, RegExp* regExp, bool forTest, WriteBarrier<JSCell>& cachedObject)
{
    VM& vm = globalObject->vm();
    ASSERT(!regExp->global() && !regExp->sticky());
    bool canShare = Options::useSharedRegExpLiteralObjects() && canShareLiteralAsReceiver(globalObject, forTest);
    auto* object = canShare ? createSharedLiteral(vm, globalObject->regExpStructure(), regExp) : create(vm, globalObject->regExpStructure(), regExp)->markAsSharedByThreads();

    // The DFG reads the slot, and looks at the object in it, from its compiler threads under this lock.
    ConcurrentJSLocker locker(codeBlock->m_lock);
    // Whatever was there is not handed out again: either sharing is over for this realm, or somebody outside the language got hold of
    // the object and changed it. It keeps its flag: evaluations that are still in flight may be about to pass it to the builtin.
    if (canShare)
        cachedObject.set(vm, codeBlock, object);
    else
        cachedObject.clear();
    return object;
}

STATIC_ASSERT_IS_TRIVIALLY_DESTRUCTIBLE(RegExpObject);

const ClassInfo RegExpObject::s_info = { "RegExp"_s, &Base::s_info, nullptr, nullptr, CREATE_METHOD_TABLE(RegExpObject) };

static JSC_DECLARE_CUSTOM_SETTER(regExpObjectSetLastIndexStrict);
static JSC_DECLARE_CUSTOM_SETTER(regExpObjectSetLastIndexSloppy);

RegExpObject::RegExpObject(VM& vm, Structure* structure, RegExp* regExp, bool areLegacyFeaturesEnabled)
    : JSNonFinalObject(vm, structure)
    , m_regExpAndFlags(std::bit_cast<uintptr_t>(regExp) | (areLegacyFeaturesEnabled ? 0 : legacyFeaturesDisabledFlag)) // lastIndexIsNotWritableFlag is not set.
{
    m_lastIndex.setWithoutWriteBarrier(jsNumber(0));
}

#if ASSERT_ENABLED
void RegExpObject::finishCreation(VM& vm)
{
    Base::finishCreation(vm);
    ASSERT(inherits(info()));
    ASSERT(type() == RegExpObjectType);
}
#endif

template<typename Visitor>
void RegExpObject::visitChildrenImpl(JSCell* cell, Visitor& visitor)
{
    RegExpObject* thisObject = uncheckedDowncast<RegExpObject>(cell);
    ASSERT_GC_OBJECT_INHERITS(thisObject, info());
    Base::visitChildren(thisObject, visitor);
    visitor.appendUnbarriered(thisObject->storedRegExp());
    visitor.append(thisObject->m_lastIndex);
}

DEFINE_VISIT_CHILDREN(RegExpObject);

OwnLastIndices::OwnLastIndices(OwnLastIndices* ofRoot)
    : m_mapsOfGroup(ofRoot ? ofRoot->m_mapsOfGroup.copyRef() : adoptRef(*new MapsOfGroup))
{
}

OwnLastIndices::~OwnLastIndices()
{
    clear();
}

JSValue OwnLastIndices::getFromMap(const JSCell* regExp) const
{
    for (auto* entries : { &m_map->others, &m_map->cells }) {
        if (JSValue value = JSValue::decode(entries->get(regExp)))
            return value;
    }
    return jsNumber(0);
}

NEVER_INLINE void OwnLastIndices::Map::remove(const JSCell* regExp)
{
    if (!others.remove(regExp))
        cells.remove(regExp);
}

NEVER_INLINE void OwnLastIndices::setInMap(const JSCell* regExp, JSValue value)
{
    if (Recent& place = m_recent[indexOf(regExp)]; place.regExp() == regExp)
        place.key = Recent::removed;
    const bool isZero = value == jsNumber(0);
    if (!m_map) {
        if (isZero)
            return;
        m_map = makeUnique<Map>();
        Locker locker { m_mapsOfGroup->lock };
        m_mapsOfGroup->list.append(m_map.get());
    }
    Map& map = *m_map;
    if (isZero)
        return map.remove(regExp);
    (value.isCell() ? map.others : map.cells).remove(regExp);
    if (!(value.isCell() ? map.cells : map.others).set(regExp, JSValue::encode(value)).isNewEntry || map.hasManyNewKeys)
        return;
    if (map.newKeys.size() < map.size() / 4)
        map.newKeys.append(regExp);
    else
        map.hasManyNewKeys = true;
}

NEVER_INLINE void OwnLastIndices::clear()
{
    for (uint8_t index : usedIndices())
        m_recent[index].key = Recent::neverUsed;
    m_numberOfUsedIndices = 0;
    if (auto map = std::exchange(m_map, nullptr)) {
        Locker locker { m_mapsOfGroup->lock };
        m_mapsOfGroup->list.remove(map.get());
    }
}

void OwnLastIndices::setAside(Words& words)
{
    // Most Threads need no map. The words keep their keys alive and are copied at each switch, so they hold only a few.
    constexpr size_t maxEntriesInWords = 8;
    size_t numberOfEntries = 0;
    for (uint8_t index : usedIndices()) {
        const Recent& place = m_recent[index];
        if (!place.regExp())
            continue;
        if (JSValue::decode(place.value) == jsNumber(0) || numberOfEntries == maxEntriesInWords) {
            setInMap(place.regExp(), JSValue::decode(place.value));
            continue;
        }
        words.appendList<uint64_t>({ static_cast<uint64_t>(place.value), place.key });
        ++numberOfEntries;
    }
    words.append(numberOfEntries);
    Map* map = m_map && m_map->size() ? m_map.release() : nullptr;
    if (map) {
        map->isSetAside = true;
        size_t size = words.size();
        for (EncodedJSValue value : map->cells.values())
            words.append(value);
        words.append(size);
    }
    words.append(std::bit_cast<uint64_t>(map));
    clear();
}

void OwnLastIndices::takeBack(Words& words)
{
    clear();
    m_map.reset(std::bit_cast<Map*>(words.takeLast()));
    if (m_map) {
        m_map->isSetAside = false;
        words.shrink(words.last());
    }
    for (size_t count = words.takeLast(); count--;) {
        auto* regExp = std::bit_cast<const JSCell*>(words.takeLast());
        setRecent(regExp, JSValue::decode(words.takeLast()));
    }
}

NEVER_INLINE void OwnLastIndices::Map::removeDeadKeys(JSC::Heap& heap)
{
    auto keys = std::exchange(newKeys, { });
    if (!std::exchange(hasManyNewKeys, false) && heap.collectionScope() == CollectionScope::Eden) {
        for (const JSCell* key : keys) {
            if (!heap.isMarked(key))
                remove(key);
        }
        return;
    }
    for (auto* entries : { &others, &cells })
        entries->removeIf([&](auto& entry) { return !heap.isMarked(entry.key); });
}

void OwnLastIndices::removeDeadKeys(JSC::Heap& heap)
{
    for (uint8_t index : usedIndices()) {
        if (const JSCell* regExp = m_recent[index].regExp(); regExp && !heap.isMarked(regExp))
            m_recent[index].key = Recent::removed;
    }
    if (m_map)
        m_map->removeDeadKeys(heap);
}

void OwnLastIndices::removeDeadKeysOfMapsSetAside(JSC::Heap& heap)
{
    Locker locker { m_mapsOfGroup->lock };
    for (Map* map = m_mapsOfGroup->list.head(); map; map = map->next()) {
        if (map->isSetAside)
            map->removeDeadKeys(heap);
    }
}

bool RegExpObject::setLastIndexWithThreads(JSGlobalObject* globalObject, JSValue lastIndex, bool shouldThrow)
{
    assumeThreadsEnabledIs<true>();
    VM& vm = globalObject->vm();
    OwnLastIndices& own = *vm.groupMember()->ownLastIndices;
    const bool wasShared = isSharedByThreads();
    if (wasShared && lastIndex.isNumber()) [[likely]] {
        own.setRecent(this, lastIndex);
        return true;
    }
    // match() and replace() store the zero that is there. In a compiled program, all threads call them with one unmarked object for a literal.
    if (!wasShared && lastIndexIsWritable() && m_lastIndex.get() == lastIndex)
        return true;
    // It only has to keep out a thread that makes the property read-only. In a compiled program no other thread can do that to one that is not marked.
    SharedCellLocker threadLocker { wasShared || !vm.hasCompiledCode() ? this : nullptr };
    if (!lastIndexIsWritable()) [[unlikely]] {
        auto scope = DECLARE_THROW_SCOPE(vm);
        return typeError(globalObject, scope, shouldThrow, ReadonlyPropertyWriteError);
    }
    if (isSharedByThreads()) [[unlikely]] {
        own.setInMap(this, lastIndex);
        // Compiled code skips the conversion of a lastIndex that it does not use if the word is a number.
        if ((lastIndex.isObject() || lastIndex.isSymbol() || lastIndex.isBigInt()) && !m_lastIndex.get().isUndefined())
            m_lastIndex.setUndefined();
        return true;
    }
    publicationFence();
    m_lastIndex.set(vm, this, lastIndex);
    return true;
}

JSValue RegExpObject::lastIndexOfCurrentThread() const
{
    assumeThreadsEnabledIs<true>();
    return vm().groupMember()->ownLastIndices->get(this);
}

void RegExpObject::moveLastIndexIntoObject(uintptr_t flags)
{
    ASSERT(isSharedByThreads());
    VM& vm = this->vm();
    OwnLastIndices& own = *vm.groupMember()->ownLastIndices;
    publicationFence();
    m_lastIndex.set(vm, this, own.get(this));
    own.setInMap(this, jsNumber(0));
    publicationFence();
    m_regExpAndFlags = (m_regExpAndFlags & ~sharedByThreadsFlags) | flags;
}

// A property that cannot change has one value for all threads: the one that this thread sees.
void RegExpObject::setLastIndexIsNotWritableWithThreads()
{
    CellLocker threadLocker { this };
    if (isSharedByThreads())
        return moveLastIndexIntoObject(lastIndexIsNotWritableFlag);
    publicationFence();
    m_regExpAndFlags = (m_regExpAndFlags & ~sharedLiteralFlag) | lastIndexIsNotWritableFlag;
}

bool RegExpObject::getOwnPropertySlot(JSObject* object, JSGlobalObject* globalObject, PropertyName propertyName, PropertySlot& slot)
{
    VM& vm = globalObject->vm();
    if (propertyName == vm.propertyNames->lastIndex) {
        RegExpObject* regExp = uncheckedDowncast<RegExpObject>(object);
        unsigned attributes = regExp->lastIndexIsWritable() ? PropertyAttribute::DontDelete | PropertyAttribute::DontEnum : PropertyAttribute::DontDelete | PropertyAttribute::DontEnum | PropertyAttribute::ReadOnly;
        slot.setValue(regExp, attributes, regExp->getLastIndex());
        return true;
    }
    return Base::getOwnPropertySlot(object, globalObject, propertyName, slot);
}

bool RegExpObject::deleteProperty(JSCell* cell, JSGlobalObject* globalObject, PropertyName propertyName, DeletePropertySlot& slot)
{
    VM& vm = globalObject->vm();
    if (propertyName == vm.propertyNames->lastIndex)
        return false;
    return Base::deleteProperty(cell, globalObject, propertyName, slot);
}

void RegExpObject::getOwnSpecialPropertyNames(JSObject*, JSGlobalObject* globalObject, PropertyNameArrayBuilder& propertyNames, DontEnumPropertiesMode mode)
{
    VM& vm = globalObject->vm();
    if (mode == DontEnumPropertiesMode::Include)
        propertyNames.add(vm.propertyNames->lastIndex);
}

bool RegExpObject::defineOwnProperty(JSObject* object, JSGlobalObject* globalObject, PropertyName propertyName, const PropertyDescriptor& descriptor, bool shouldThrow)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    if (propertyName == vm.propertyNames->lastIndex) {
        RegExpObject* regExp = uncheckedDowncast<RegExpObject>(object);
        CellLocker threadLocker { regExp };
        if (descriptor.configurablePresent() && descriptor.configurable())
            return typeError(globalObject, scope, shouldThrow, UnconfigurablePropertyChangeConfigurabilityError);
        if (descriptor.enumerablePresent() && descriptor.enumerable())
            return typeError(globalObject, scope, shouldThrow, UnconfigurablePropertyChangeEnumerabilityError);
        if (descriptor.isAccessorDescriptor())
            return typeError(globalObject, scope, shouldThrow, UnconfigurablePropertyChangeAccessMechanismError);
        if (!regExp->lastIndexIsWritable()) {
            if (descriptor.writablePresent() && descriptor.writable())
                return typeError(globalObject, scope, shouldThrow, UnconfigurablePropertyChangeWritabilityError);
            if (descriptor.value()) {
                bool isSame = sameValue(globalObject, regExp->getLastIndex(), descriptor.value());
                RETURN_IF_EXCEPTION(scope, false);
                if (!isSame)
                    return typeError(globalObject, scope, shouldThrow, ReadonlyPropertyChangeError);
            }
            return true;
        }
        if (descriptor.value()) {
            regExp->setLastIndex(globalObject, descriptor.value(), false);
            RETURN_IF_EXCEPTION(scope, false);
        }
        if (descriptor.writablePresent() && !descriptor.writable()) {
            regExp->setLastIndexIsNotWritable();
            regExp->realm()->regExpLastIndexWritableWatchpointSet().fireAll(vm, "RegExp lastIndex was made non-writable");
        }
        return true;
    }

    RELEASE_AND_RETURN(scope, Base::defineOwnProperty(object, globalObject, propertyName, descriptor, shouldThrow));
}

JSC_DEFINE_CUSTOM_SETTER(regExpObjectSetLastIndexStrict, (JSGlobalObject* globalObject, EncodedJSValue thisValue, EncodedJSValue value, PropertyName))
{
    return uncheckedDowncast<RegExpObject>(JSValue::decode(thisValue))->setLastIndex(globalObject, JSValue::decode(value), true);
}

JSC_DEFINE_CUSTOM_SETTER(regExpObjectSetLastIndexSloppy, (JSGlobalObject* globalObject, EncodedJSValue thisValue, EncodedJSValue value, PropertyName))
{
    return uncheckedDowncast<RegExpObject>(JSValue::decode(thisValue))->setLastIndex(globalObject, JSValue::decode(value), false);
}

bool RegExpObject::put(JSCell* cell, JSGlobalObject* globalObject, PropertyName propertyName, JSValue value, PutPropertySlot& slot)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    RegExpObject* thisObject = uncheckedDowncast<RegExpObject>(cell);

    if (propertyName == vm.propertyNames->lastIndex) {
        if (!thisObject->lastIndexIsWritable())
            return typeError(globalObject, scope, slot.isStrictMode(), ReadonlyPropertyWriteError);

        if (slot.thisValue() != thisObject) [[unlikely]]
            RELEASE_AND_RETURN(scope, JSObject::definePropertyOnReceiver(globalObject, propertyName, value, slot));

        bool result = thisObject->setLastIndex(globalObject, value, slot.isStrictMode());
        RETURN_IF_EXCEPTION(scope, false);
        slot.setCustomValue(thisObject, slot.isStrictMode()
            ? regExpObjectSetLastIndexStrict
            : regExpObjectSetLastIndexSloppy);
        return result;
    }
    RELEASE_AND_RETURN(scope, Base::put(cell, globalObject, propertyName, value, slot));
}

JSValue RegExpObject::exec(JSGlobalObject* globalObject, JSString* string)
{
    return execInline(globalObject, string);
}

// Shared implementation used by test and exec.
MatchResult RegExpObject::match(JSGlobalObject* globalObject, JSString* string)
{
    return matchInline(globalObject, string);
}

JSValue RegExpObject::matchGlobal(JSGlobalObject* globalObject, JSString* string)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    RegExp* regExp = this->regExp();

    ASSERT(regExp->global());

    setLastIndex(globalObject, 0);
    RETURN_IF_EXCEPTION(scope, { });

    if (regExp->hasValidAtom()) {
        if (string->isSubstring()) {
            auto& cache = globalObject->regExpGlobalData().substringGlobalAtomCache();
            RELEASE_AND_RETURN(scope, cache.collectMatches(globalObject, string->asRope(), regExp));
        }
        RELEASE_AND_RETURN(scope, collectGlobalAtomMatches(globalObject, string, regExp));
    }

    auto s = string->view(globalObject);
    RETURN_IF_EXCEPTION(scope, { });

    ASSERT(!s->isNull());
    if (regExp->eitherUnicode()) {
        unsigned stringLength = s->length();
        RELEASE_AND_RETURN(scope, collectMatches(
            vm, globalObject, string, s, regExp,
            [&](size_t end) ALWAYS_INLINE_LAMBDA {
                return advanceStringUnicode(s, stringLength, end);
            }));
    }

    RELEASE_AND_RETURN(scope, collectMatches(
        vm, globalObject, string, s, regExp,
        [](size_t end) ALWAYS_INLINE_LAMBDA {
            return end + 1;
        }));
}

} // namespace JSC
