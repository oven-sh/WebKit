/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ErrorSettings.h"

#include "CustomGetterSetter.h"
#include "JSCInlines.h"
#include "JSThread.h"
#include "VMGroup.h"

namespace JSC {

// A thread has a list of these, with one for each realm whose settings it has used in this turn.
class ErrorSettings::OfTurn final : public JSNonFinalObject {
public:
    using Base = JSNonFinalObject;

    template<typename CellType, SubspaceAccess>
    static CompleteSubspace* subspaceFor(VM& vm) { return &vm.cellSpace(); }

    DECLARE_INFO;
    DECLARE_VISIT_CHILDREN;

    static OfTurn* create(VM& vm, ErrorSettings* shared)
    {
        auto* turn = new (NotNull, allocateCell<OfTurn>(vm)) OfTurn(vm, shared);
        turn->finishCreation(vm);
        return turn;
    }

    static OfTurn* first(VM& vm) { return static_cast<OfTurn*>(JSThread::errorSettingsOfTurn(vm)); }
    bool hasChanged(Which which) const { return settings[which].own.get() != settings[which].original.get(); }
    void publishStores(VM&);

    struct Setting {
        // What it was at its first use. Until then both are empty.
        WriteBarrier<Unknown> original;
        WriteBarrier<Unknown> own;
        bool wasRead { false };
    };
    std::array<Setting, count> settings;
    WriteBarrier<ErrorSettings> shared;
    WriteBarrier<OfTurn> next;

private:
    OfTurn(VM& vm, ErrorSettings* ofRealm)
        : Base(vm, ofRealm->m_structureOfTurn.get())
        , shared(ofRealm, WriteBarrierEarlyInit)
        , next(first(vm), WriteBarrierEarlyInit)
    {
    }
};

const ClassInfo ErrorSettings::s_info = { "ErrorSettings"_s, &Base::s_info, nullptr, nullptr, CREATE_METHOD_TABLE(ErrorSettings) };
const ClassInfo ErrorSettings::OfTurn::s_info = { "ErrorSettingsOfTurn"_s, &Base::s_info, nullptr, nullptr, CREATE_METHOD_TABLE(OfTurn) };

template<typename Visitor>
void ErrorSettings::OfTurn::visitChildrenImpl(JSCell* cell, Visitor& visitor)
{
    auto* turn = uncheckedDowncast<OfTurn>(cell);
    Base::visitChildren(turn, visitor);
    visitor.append(turn->shared);
    visitor.append(turn->next);
    for (Setting& setting : turn->settings) {
        visitor.append(setting.original);
        visitor.append(setting.own);
    }
}

DEFINE_VISIT_CHILDREN(ErrorSettings::OfTurn);

template<typename Visitor>
void ErrorSettings::visitChildrenImpl(JSCell* cell, Visitor& visitor)
{
    auto* shared = uncheckedDowncast<ErrorSettings>(cell);
    Base::visitChildren(shared, visitor);
    visitor.appendValues(shared->m_values.data(), count);
    visitor.append(shared->m_finalPrepareStackTrace);
    visitor.append(shared->m_structureOfTurn);
}

DEFINE_VISIT_CHILDREN(ErrorSettings);

static JSC_DECLARE_CUSTOM_GETTER(loadStackTraceLimit);
static JSC_DECLARE_CUSTOM_SETTER(storeStackTraceLimit);

JSC_DEFINE_CUSTOM_GETTER(loadStackTraceLimit, (JSGlobalObject* realm, EncodedJSValue, PropertyName))
{
    return JSValue::encode(ErrorSettings::load(realm, ErrorSettings::StackTraceLimit));
}

JSC_DEFINE_CUSTOM_SETTER(storeStackTraceLimit, (JSGlobalObject* realm, EncodedJSValue, EncodedJSValue value, PropertyName))
{
    ErrorSettings::store(realm, ErrorSettings::StackTraceLimit, JSValue::decode(value));
    return true;
}

void ErrorSettings::install(VM& vm, JSGlobalObject* realm, JSObject* errorConstructor)
{
    auto structureOf = [&](const ClassInfo* classInfo) {
        return Structure::create(vm, realm, jsNull(), TypeInfo(ObjectType, StructureFlags), classInfo);
    };
    Structure* structure = structureOf(info());
    auto* shared = new (NotNull, allocateCell<ErrorSettings>(vm)) ErrorSettings(vm, structure);
    shared->finishCreation(vm);
    shared->m_values[StackTraceLimit].set(vm, shared, jsNumber(Options::defaultErrorStackTraceLimit()));
    shared->m_values[PrepareStackTrace].set(vm, shared, shared);
    shared->m_structureOfTurn.set(vm, shared, structureOf(OfTurn::info()));
    publicationFence();
    realm->m_errorSettings.set(vm, realm, shared);
    errorConstructor->putDirectCustomGetterSetterWithoutTransition(vm, vm.propertyNames->stackTraceLimit, CustomGetterSetter::create(vm, loadStackTraceLimit, storeStackTraceLimit), static_cast<unsigned>(PropertyAttribute::CustomValue));
}

ALWAYS_INLINE auto ErrorSettings::ofTurn(VM& vm) -> OfTurn*
{
    OfTurn* turn = OfTurn::first(vm);
    while (turn && turn->shared.get() != this)
        turn = turn->next.get();
    return turn;
}

auto ErrorSettings::ensureOfTurn(VM& vm) -> OfTurn&
{
    if (OfTurn* turn = ofTurn(vm))
        return *turn;
    // One turn can go through any number of realms, which the list would keep alive. That of the oldest entry is probably the program's own.
    constexpr unsigned mostRealms = 8;
    OfTurn* turn = OfTurn::create(vm, this);
    JSThread::setErrorSettingsOfTurn(vm, turn);
    unsigned realms = 2;
    OfTurn* beforeAny = nullptr;
    OfTurn* beforeUnchanged = nullptr;
    for (OfTurn* previous = turn; previous->next && previous->next->next; previous = previous->next.get(), ++realms) {
        beforeAny = previous;
        if (!previous->next->hasChanged(StackTraceLimit) && !previous->next->hasChanged(PrepareStackTrace))
            beforeUnchanged = previous;
    }
    if (realms > mostRealms) {
        OfTurn* previous = beforeUnchanged ? beforeUnchanged : beforeAny;
        previous->next->publishStores(vm);
        previous->next.set(vm, previous, previous->next->next.get());
    }
    return *turn;
}

JSValue ErrorSettings::peek(const JSGlobalObject* realm, Which which)
{
    ErrorSettings* shared = realm->m_errorSettings.get();
    if (JSValue value = shared->m_finalPrepareStackTrace.get(); value && which == PrepareStackTrace) [[unlikely]]
        return value;
    OfTurn* turn = shared->ofTurn(realm->vm());
    return turn && turn->settings[which].own ? turn->settings[which].own.get() : shared->m_values[which].get();
}

JSValue ErrorSettings::load(JSGlobalObject* realm, Which which)
{
    VM& vm = realm->vm();
    OfTurn& turn = realm->m_errorSettings->ensureOfTurn(vm);
    auto& setting = turn.settings[which];
    if (!setting.original) {
        setting.original.set(vm, &turn, turn.shared->m_values[which].get());
        setting.own.set(vm, &turn, setting.original.get());
    }
    setting.wasRead = true;
    return setting.own.get();
}

void ErrorSettings::store(JSGlobalObject* realm, Which which, JSValue value)
{
    // Values are compared by their bits.
    if (value.isDouble())
        value = jsNumber(value.asDouble());
    VM& vm = realm->vm();
    OfTurn& turn = realm->m_errorSettings->ensureOfTurn(vm);
    auto& setting = turn.settings[which];
    if (!setting.original)
        setting.original.set(vm, &turn, turn.shared->m_values[which].get());
    setting.own.set(vm, &turn, value);
}

bool ErrorSettings::tryRedefine(JSObject* errorConstructor, PropertyName name, PropertyDescriptor& current, const PropertyDescriptor& descriptor)
{
    JSGlobalObject* realm = errorConstructor->realm();
    VM& vm = realm->vm();
    unsigned before = 0;
    PropertyOffset offset = errorConstructor->getDirectOffset(vm, name, before);
    if (!isValidOffset(offset) || !(before & PropertyAttribute::CustomValue) || descriptor.isAccessorDescriptor() || !current.writable() || errorConstructor->structure()->isImmutableProperty(name.uid()))
        return false;
    unsigned attributes = descriptor.attributesOverridingCurrent(current);
    // The caller rejects this.
    if (!current.configurable() && (attributes ^ before) & (PropertyAttribute::DontDelete | PropertyAttribute::DontEnum))
        return false;
    auto* custom = uncheckedDowncast<CustomGetterSetter>(errorConstructor->getDirect(offset));
    attributes |= PropertyAttribute::CustomValue;
    Which which = name == vm.propertyNames->stackTraceLimit ? StackTraceLimit : PrepareStackTrace;
    // As without threads, a hook that is defined with other attributes is not installed. A delete would not remove it.
    bool definesAnotherHook = which == PrepareStackTrace && !current.enumerable() && attributes != before && descriptor.value() && descriptor.value() != current.value();
    if (attributes & PropertyAttribute::ReadOnly || definesAnotherHook) {
        ErrorSettings* shared = realm->m_errorSettings.get();
        if (OfTurn* turn = shared->ofTurn(vm); turn && !turn->hasChanged(which)) {
            turn->settings[which].original.clear();
            current.setValue(JSValue::decode(custom->getter()(realm, JSValue::encode(errorConstructor), name)));
        }
        if (which == PrepareStackTrace) {
            JSValue hook = peek(realm, PrepareStackTrace);
            publicationFence();
            shared->m_finalPrepareStackTrace.set(vm, shared, hook);
        }
        return false;
    }
    if (attributes != before)
        errorConstructor->replaceValueAndAttributesAtomically(vm, name, offset, custom, attributes);
    if (JSValue value = descriptor.value())
        custom->setter()(realm, JSValue::encode(errorConstructor), JSValue::encode(value), name);
    return true;
}

void ErrorSettings::publish(VM& vm, Which which, JSValue value)
{
    publicationFence();
    m_values[which].set(vm, this, value);
}

void ErrorSettings::willWait(VM& vm)
{
    bool keepsCopy = false;
    for (OfTurn* turn = OfTurn::first(vm); turn; turn = turn->next.get()) {
        for (Which which : { StackTraceLimit, PrepareStackTrace }) {
            auto& setting = turn->settings[which];
            if (setting.wasRead) {
                keepsCopy = true;
                continue;
            }
            if (turn->hasChanged(which))
                turn->shared->publish(vm, which, setting.own.get());
            setting.original.clear();
            setting.own.clear();
        }
    }
    if (!keepsCopy)
        endTurn(vm);
}

void ErrorSettings::OfTurn::publishStores(VM& vm)
{
    for (Which which : { StackTraceLimit, PrepareStackTrace }) {
        if (hasChanged(which))
            shared->publish(vm, which, settings[which].own.get());
    }
}

void ErrorSettings::endTurn(VM& vm)
{
    OfTurn* turn = OfTurn::first(vm);
    if (!turn)
        return;
    for (; turn; turn = turn->next.get())
        turn->publishStores(vm);
    JSThread::setErrorSettingsOfTurn(vm, nullptr);
}

} // namespace JSC
