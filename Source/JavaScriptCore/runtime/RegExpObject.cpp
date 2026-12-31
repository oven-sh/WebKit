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

#include "CellWatch.h"
#include "OwnLastIndices.h"
#include "RegExpObjectInlines.h"
#include "StampClock.h"
#include "VMGroup.h"
#include <wtf/NumberOfCores.h>

namespace JSC {

JSObject* RegExpObject::literalAsReceiverSlow(JSGlobalObject* globalObject, CodeBlock* codeBlock, RegExp* regExp, bool forTest, WriteBarrier<JSCell>& cachedObject)
{
    VM& vm = globalObject->vm();
    ASSERT(!regExp->global() && !regExp->sticky());
    // Another thread could replace the method before the next bytecode loads it.
    if (threadsEnabled()) [[unlikely]]
        return create(vm, globalObject->regExpStructure(), regExp)->markAsSharedByThreads();
    bool canShare = Options::useSharedRegExpLiteralObjects() && canShareLiteralAsReceiver(globalObject, forTest);
    auto* object = canShare ? createSharedLiteral(vm, globalObject->regExpStructure(), regExp) : create(vm, globalObject->regExpStructure(), regExp);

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

JSValue OwnLastIndices::getFromMap(const JSCell* regExp) const
{
    return JSValue::decode(m_others.get(regExp));
}

NEVER_INLINE void OwnLastIndices::setInMap(const JSCell* regExp, JSValue value)
{
    removeRecent(regExp);
    m_others.set(regExp, JSValue::encode(value));
    m_mayHaveOthers = true;
    m_mayHoldCells |= value.isCell();
}

void OwnLastIndices::clear()
{
    for (uint8_t index : usedIndices())
        m_recent[index].key = Recent::neverUsed;
    m_numberOfUsedIndices = 0;
    m_mayHaveOthers = false;
    m_mayHoldCells = false;
    m_others.clear();
}

OwnLastIndices::~OwnLastIndices()
{
    // Threads that were terminated.
    while (SetAside* entries = m_setAside.removeHead())
        delete entries;
}

auto OwnLastIndices::setAside() -> SetAside*
{
    if (!m_numberOfUsedIndices && m_others.isEmpty())
        return nullptr;
    auto* entries = new SetAside;
    entries->others = std::exchange(m_others, { });
    entries->mayHoldCells = m_mayHoldCells;
    for (uint8_t index : usedIndices()) {
        if (m_recent[index].regExp())
            entries->recent.append(m_recent[index]);
    }
    clear();
    m_setAside.append(entries);
    return entries;
}

void OwnLastIndices::takeBack(SetAside* entries)
{
    clear();
    if (!entries)
        return;
    m_setAside.remove(entries);
    m_others = WTF::move(entries->others);
    m_mayHaveOthers = !m_others.isEmpty();
    m_mayHoldCells = entries->mayHoldCells;
    for (auto& place : entries->recent)
        setRecent(place.regExp(), JSValue::decode(place.value));
    delete entries;
}

// The stamp is also a sequence lock.
struct StripedLastIndices::Stripe {
    static constexpr uint64_t isBeingWritten = UINT64_MAX;

    std::atomic<uint64_t> stamp { 0 };
    std::atomic<EncodedJSValue> value { 0 };
    uint64_t numberOfStores { 0 };
    uint64_t stampOfLastReview { 0 };
    [[maybe_unused]] std::array<uint8_t, 96> padding;
};

struct StripedLastIndices::Property {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Property);

    Property(RegExpObject& object, StampClock::Quality clock)
        : object(object)
        , clock(clock)
        , stripes(std::min(2 * WTF::numberOfProcessorCores() + 2, 256))
    {
    }

    std::atomic<EncodedJSValue>& word() const { return *std::bit_cast<std::atomic<EncodedJSValue>*>(std::bit_cast<uintptr_t>(&object) + RegExpObject::offsetOfLastIndex()); }

    NEVER_INLINE JSValue newest() const
    {
        auto read = [](const std::atomic<uint64_t>& stamp, const std::atomic<EncodedJSValue>& value) {
            for (;; Thread::yield()) {
                std::pair result { stamp.load(), value.load() };
                if (result.first != Stripe::isBeingWritten && result.first == stamp.load())
                    return result;
            }
        };
        auto result = read(stampOfWord, word());
        for (auto& stripe : stripes) {
            if (auto candidate = read(stripe.stamp, stripe.value); candidate.first > result.first)
                result = candidate;
        }
        return JSValue::decode(result.second);
    }

    void lockWord()
    {
        while (stampOfWord.exchange(Stripe::isBeingWritten) == Stripe::isBeingWritten)
            Thread::yield();
    }

    void unlockWord() { stampOfWord.store(StampClock::take(clock), std::memory_order_release); }

    // Stores the value in the word, if no other thread has stored since the last call. A store to a stripe that is under way counts as earlier.
    NEVER_INLINE bool tryRetire(Stripe& own, JSValue value)
    {
        const uint64_t since = std::exchange(own.stampOfLastReview, own.stamp.load());
        if (stampOfWord.load() > since || std::ranges::any_of(stripes, [&](const Stripe& other) { return &other != &own && other.stamp.load() > since; }))
            return false;
        if (!ThreadLocks::tryLock(ThreadLocks::wordOf(&object), ThreadLocks::Kind::Cell))
            return false;
        lockWord();
        word().store(JSValue::encode(value));
        isRetired.store(true);
        unlockWord();
        WTF::storeStoreFence();
        clearBit();
        ThreadLocks::unlock(ThreadLocks::wordOf(&object));
        return true;
    }

    void clearBit()
    {
        // JSObject::elementsMayMove()
        if (!hasIndexedProperties(object.indexingType()))
            object.setPerCellBit(false);
    }

    RegExpObject& object;
    const StampClock::Quality clock;
    // Then only the word counts.
    std::atomic<bool> isRetired { false };
    // By VMGroupMember::index(). They hold numbers.
    Vector<Stripe> stripes;
    // The word in the object is the stripe of all other values and VMs.
    std::atomic<uint64_t> stampOfWord { 0 };
};

StripedLastIndices::~StripedLastIndices()
{
    for (auto& place : m_properties)
        delete place.load();
}

static ALWAYS_INLINE size_t firstPlaceOfStripes(const RegExpObject& object)
{
    return std::bit_cast<uintptr_t>(&object) / sizeof(RegExpObject);
}

ALWAYS_INLINE auto StripedLastIndices::find(const RegExpObject& object) const -> Property*
{
    // Behind the per-cell bit.
    WTF::loadLoadFence();
    for (size_t step = 0; step < m_properties.size(); ++step) {
        Property* property = m_properties[(firstPlaceOfStripes(object) + step) % m_properties.size()].load();
        if (!property || &property->object == &object) [[likely]]
            return property;
    }
    return nullptr;
}

// Then it is made read-only with the other threads stopped.
static ALWAYS_INLINE bool lastIndexIsStoredWithoutLock(VM& vm, const RegExpObject& object)
{
    return (vm.hasCompiledCode() || Options::useDFGJIT()) && object.isSharedByThreads() && object.storedRegExp()->globalOrSticky();
}

NEVER_INLINE void StripedLastIndices::noteContention(VM& vm, RegExpObject& object, Contention& contention)
{
    const unsigned threshold = Options::contendedWritesToStripeMap();
    if (!lastIndexIsStoredWithoutLock(vm, object) || !threshold || ++contention.count < threshold)
        return;
    static const StampClock::Quality clock = StampClock::measure();
    // Rarer misses of the cache cost less than reading the clock at every store.
    constexpr uint64_t longestMeanIntervalInNanoseconds = 10000;
    const uint64_t now = StampClock::read();
    const bool isFrequent = now - std::exchange(contention, { 0, now }).since < threshold * longestMeanIntervalInNanoseconds;
    const bool pays = isFrequent && clock != StampClock::Quality::Slow;
    if (!Options::useClockToOrderMapEntries() || (!pays && threshold > 1) || !ThreadLocks::tryLock(ThreadLocks::wordOf(&object), ThreadLocks::Kind::Cell))
        return;

    if (Property* retired = object.perCellBit() ? nullptr : find(object)) {
        retired->lockWord();
        retired->unlockWord();
        retired->isRetired.store(false);
        WTF::storeStoreFence();
        object.setPerCellBit(true);
    }
    for (size_t step = 0; step < m_properties.size() && !object.perCellBit(); ++step) {
        auto& place = m_properties[(firstPlaceOfStripes(object) + step) % m_properties.size()];
        if (place.load())
            continue;
        auto* property = new Property(object, clock);
        if (Property* none = nullptr; place.compare_exchange_strong(none, property)) {
            WTF::storeStoreFence();
            object.setPerCellBit(true);
        } else
            delete property;
    }
    ThreadLocks::unlock(ThreadLocks::wordOf(&object));
}

NEVER_INLINE bool StripedLastIndices::tryStore(VM& vm, RegExpObject& object, JSValue value)
{
    Property* property = find(object);
    if (!property || property->isRetired.load()) [[unlikely]]
        return false;
    if (unsigned index = vm.groupMember()->index(); index < property->stripes.size() && value.isNumber()) [[likely]] {
        Stripe& stripe = property->stripes[index];
        if (!(++stripe.numberOfStores % 4096) && property->tryRetire(stripe, value)) [[unlikely]]
            return true;
        const uint64_t now = StampClock::take(property->clock);
        stripe.stamp.store(Stripe::isBeingWritten, std::memory_order_relaxed);
        stripe.value.store(JSValue::encode(value), std::memory_order_release);
        stripe.stamp.store(now, std::memory_order_release);
        return true;
    }
    property->lockWord();
    property->word().store(JSValue::encode(value), std::memory_order_release);
    property->unlockWord();
    vm.writeBarrier(&object, value);
    return true;
}

JSValue StripedLastIndices::tryLoad(const RegExpObject& object) const
{
    Property* property = find(object);
    if (!property)
        return { };
    JSValue newest = property->newest();
    return property->isRetired.load() ? JSValue() : newest;
}

void StripedLastIndices::settle()
{
    for (auto& place : m_properties) {
        std::unique_ptr<Property> property { place.load() };
        if (!property)
            continue;
        place.store(nullptr);
        // Otherwise it has been made read-only.
        if (property->object.isSharedByThreads() && !property->isRetired.load())
            property->word().store(JSValue::encode(property->newest()));
        property->clearBit();
    }
}

bool RegExpObject::mustStopOthersToFixLastIndex(VM& vm) const
{
    return lastIndexIsWritable() && lastIndexIsStoredWithoutLock(vm, *this) && vm.group()->hasThreads() && !vm.group()->currentThreadHasStoppedOthers();
}

bool RegExpObject::setLastIndexWithThreads(JSGlobalObject* globalObject, JSValue lastIndex, bool shouldThrow)
{
    assumeThreadsEnabledIs<true>();
    VM& vm = globalObject->vm();
    OwnLastIndices& own = *vm.groupMember()->ownLastIndices;
    const JSValue found = m_lastIndex.get();
    const bool mayBeStriped = StripedLastIndices::isSupported && perCellBit();
    // match() and replace() store the zero that is there. Threads that call them with one RegExp do not write to it.
    if (!lastIndexIsWritable() || found != lastIndex || mayBeStriped) {
        // It only has to keep out a thread that makes the property read-only. In a compiled program no other thread is given one that is not marked.
        const bool needsLock = isSharedByThreads() ? !lastIndexIsStoredWithoutLock(vm, *this) : !vm.hasCompiledCode();
        SharedCellLocker threadLocker { needsLock ? this : nullptr };
        if (!lastIndexIsWritable()) [[unlikely]] {
            auto scope = DECLARE_THROW_SCOPE(vm);
            return typeError(globalObject, scope, shouldThrow, ReadonlyPropertyWriteError);
        }
        publicationFence();
        if (!mayBeStriped || !own.striped->tryStore(vm, *this, lastIndex))
            m_lastIndex.set(vm, this, lastIndex);
    }
    if (!isSharedByThreads())
        return true;
    if (!vm.hasOwnLastIndices()) [[unlikely]] {
        // Compiled code needs the entry to stay out of here.
        if (!vm.hasCompiledCode() && !vm.group()->hasThreads())
            return true;
        vm.setHasOwnLastIndices(true);
    }
    if (!lastIndex.isNumber()) [[unlikely]]
        own.setInMap(this, lastIndex);
    else if (auto* place = own.findRecent(this)) [[likely]] {
        const bool wasOverwritten = std::exchange(place->value, JSValue::encode(lastIndex)) != JSValue::encode(found);
        if (StripedLastIndices::isSupported && wasOverwritten && !mayBeStriped && storedRegExp()->globalOrSticky()) [[unlikely]]
            own.striped->noteContention(vm, *this, own.contention);
    } else
        own.setRecent(this, lastIndex);
    return true;
}

JSValue RegExpObject::lastIndexOfCurrentThread() const
{
    assumeThreadsEnabledIs<true>();
    if (VM& vm = this->vm(); vm.hasOwnLastIndices()) {
        if (JSValue own = vm.groupMember()->ownLastIndices->get(this))
            return own;
    }
    if (StripedLastIndices::isSupported && perCellBit()) [[unlikely]] {
        // Out of line, or every path would save more registers.
        auto tryLoad = [](const RegExpObject& object) JSC_THREADS_CALL { return object.vm().groupMember()->ownLastIndices->striped->tryLoad(object); };
        if (JSValue newest = tryLoad(*this))
            return newest;
    }
    // The word has only been the newest since the bit was cleared.
    WTF::loadLoadFence();
    return m_lastIndex.get();
}

JSValue RegExpObject::lastIndexForSearchOfCurrentThread() const
{
    assumeThreadsEnabledIs<true>();
    if (JSValue word = m_lastIndex.get(); !storedRegExp()->globalOrSticky() && word.isNumber() && !vm().groupMember()->ownLastIndices->mayHoldCells())
        return word;
    return lastIndexOfCurrentThread();
}

// A property that cannot change has one value for all threads: the one that this thread sees.
void RegExpObject::setLastIndexIsNotWritableWithThreads()
{
    CellLocker threadLocker { this };
    CellWatch::note(CellWatch::Change::Redefinition, this, Identifiers::lastIndexAtom());
    if (isSharedByThreads())
        m_lastIndex.set(vm(), this, lastIndexOfCurrentThread());
    publicationFence();
    m_regExpAndFlags = (m_regExpAndFlags & ~sharedLiteralFlag) | lastIndexIsNotWritableFlag;
}

bool RegExpObject::getOwnPropertySlot(JSObject* object, JSGlobalObject* globalObject, PropertyName propertyName, PropertySlot& slot)
{
    if (propertyName == Identifiers::lastIndexAtom()) {
        RegExpObject* regExp = uncheckedDowncast<RegExpObject>(object);
        unsigned attributes = regExp->lastIndexIsWritable() ? PropertyAttribute::DontDelete | PropertyAttribute::DontEnum : PropertyAttribute::DontDelete | PropertyAttribute::DontEnum | PropertyAttribute::ReadOnly;
        slot.setValue(regExp, attributes, regExp->getLastIndex());
        return true;
    }
    return Base::getOwnPropertySlot(object, globalObject, propertyName, slot);
}

bool RegExpObject::deleteProperty(JSCell* cell, JSGlobalObject* globalObject, PropertyName propertyName, DeletePropertySlot& slot)
{
    if (propertyName == Identifiers::lastIndexAtom())
        return false;
    return Base::deleteProperty(cell, globalObject, propertyName, slot);
}

void RegExpObject::getOwnSpecialPropertyNames(JSObject*, JSGlobalObject*, PropertyNameArrayBuilder& propertyNames, DontEnumPropertiesMode mode)
{
    if (mode == DontEnumPropertiesMode::Include)
        propertyNames.add(Identifiers::lastIndexAtom());
}

bool RegExpObject::defineOwnProperty(JSObject* object, JSGlobalObject* globalObject, PropertyName propertyName, const PropertyDescriptor& descriptor, bool shouldThrow)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    if (propertyName == Identifiers::lastIndexAtom()) {
        RegExpObject* regExp = uncheckedDowncast<RegExpObject>(object);
        if (threadsEnabled() && descriptor.writablePresent() && !descriptor.writable()) [[unlikely]] {
            if (regExp->mustStopOthersToFixLastIndex(vm)) {
                bool result = false;
                scope.release();
                vm.group()->runWithOtherThreadsStopped(vm, [&] { result = defineOwnProperty(object, globalObject, propertyName, descriptor, shouldThrow); });
                return result;
            }
        }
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

    if (propertyName == Identifiers::lastIndexAtom()) {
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
    return JSC_CALL_MEMBER_WITH_COPY_FOR_THREADS(matchInline, globalObject, string);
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
