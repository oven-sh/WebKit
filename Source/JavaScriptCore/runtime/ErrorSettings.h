/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/JSObject.h>

namespace JSC {

// Error.stackTraceLimit and the embedder's Error.prepareStackTrace, with threads. Libraries save, replace and restore these. So a thread
// uses a copy until its turn ends, it waits or it starts a Thread. If the copy has another value by then, that becomes everybody's.
class ErrorSettings final : public JSNonFinalObject {
public:
    using Base = JSNonFinalObject;
    enum Which : uint8_t { StackTraceLimit, PrepareStackTrace };

    template<typename CellType, SubspaceAccess>
    static CompleteSubspace* subspaceFor(VM& vm) { return &vm.cellSpace(); }

    DECLARE_EXPORT_INFO;
    DECLARE_VISIT_CHILDREN;

    static void install(VM&, JSGlobalObject*, JSObject* errorConstructor);

    // For making a stack. It makes no copy. At first PrepareStackTrace is the realm's ErrorSettings itself.
    JS_EXPORT_PRIVATE static JSValue peek(const JSGlobalObject*, Which);
    // For JavaScript, which may store the result again.
    JS_EXPORT_PRIVATE static JSValue load(JSGlobalObject*, Which);
    JS_EXPORT_PRIVATE static void store(JSGlobalObject*, Which, JSValue);

    // Under the lock of the constructor. True if the setting keeps its copies. May bring `current` up to date.
    static bool tryRedefine(JSObject* errorConstructor, PropertyName, PropertyDescriptor& current, const PropertyDescriptor&);

    // A thread may wait for good, so this ends the turn for each setting that it has not read. A swap begins with a read.
    static void willWait(VM&);

    // In all realms.
    JS_EXPORT_PRIVATE static void endTurn(VM&);

private:
    class OfTurn;
    static constexpr unsigned count = 2;

    ErrorSettings(VM& vm, Structure* structure)
        : Base(vm, structure)
    {
    }

    OfTurn* ofTurn(VM&);
    OfTurn& ensureOfTurn(VM&);
    void publish(VM&, Which, JSValue);

    std::array<WriteBarrier<Unknown>, count> m_values;
    // Once the property is an ordinary one. It overrides the copies that other threads still have.
    WriteBarrier<Unknown> m_finalPrepareStackTrace;
    WriteBarrierStructureID m_structureOfTurn;
};

} // namespace JSC
