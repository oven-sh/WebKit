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
    void publishStores(VM&);

    struct Setting {
        // What it was at its first use. Until then both are empty.
        WriteBarrier<Unknown> original;
        WriteBarrier<Unknown> own;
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
    OfTurn* previous = OfTurn::first(vm);
    for (unsigned i = 0; previous && i < mostRealms - 3; ++i)
        previous = previous->next.get();
    if (previous && previous->next && previous->next->next) {
        previous->next->publishStores(vm);
        previous->next.set(vm, previous, previous->next->next.get());
    }
    OfTurn* turn = OfTurn::create(vm, this);
    JSThread::setErrorSettingsOfTurn(vm, turn);
    return *turn;
}

JSValue ErrorSettings::peek(const JSGlobalObject* realm, Which which)
{
    ErrorSettings* shared = realm->m_errorSettings.get();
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

void ErrorSettings::OfTurn::publishStores(VM& vm)
{
    for (Which which : { StackTraceLimit, PrepareStackTrace }) {
        JSValue own = settings[which].own.get();
        if (own == settings[which].original.get())
            continue;
        publicationFence();
        shared->m_values[which].set(vm, shared.get(), own);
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
