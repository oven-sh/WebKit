/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "JSCellButterfly.h"

namespace JSC {

// Map.prototype.forEach and Set.prototype.forEach step through a table with one call and then ask its storage for the
// current entry with others. Another thread can step through or change the table in between. So with useJSThreads what they
// get for a storage is one of these, which has a copy of the entry.
class ForEachCursor {
public:
    enum class Field : uint8_t { Table, Storage, Entry, Key, Value };
    static constexpr unsigned numberOfFields = 5;

    template<typename Table>
    static NEVER_INLINE EncodedJSValue create(VM& vm, Table* table)
    {
        JSCell* storage = table->storage();
        if (!storage)
            return JSValue::encode(vm.orderedHashTableSentinel());
        auto* cursor = JSCellButterfly::create(vm, CopyOnWriteArrayWithContiguous, numberOfFields);
        set(vm, cursor, Field::Table, table);
        set(vm, cursor, Field::Storage, storage);
        return JSValue::encode(cursor);
    }

    template<typename Table>
    static NEVER_INLINE EncodedJSValue advance(VM& vm, JSCell* cursor, JSValue from)
    {
        auto next = uncheckedDowncast<Table>(get(cursor, Field::Table))->transitAndNext(vm, *get(cursor, Field::Storage).asCell(), Table::Helper::toNumber(from));
        if (!next.storage)
            return JSValue::encode(vm.orderedHashTableSentinel());
        set(vm, cursor, Field::Storage, next.storage);
        set(vm, cursor, Field::Entry, jsNumber(next.entry));
        set(vm, cursor, Field::Key, next.key);
        if (next.value)
            set(vm, cursor, Field::Value, next.value);
        return JSValue::encode(cursor);
    }

    static JSValue get(JSCell* cursor, Field field) { return uncheckedDowncast<JSCellButterfly>(cursor)->get(static_cast<unsigned>(field)); }

private:
    static void set(VM& vm, JSCell* cursor, Field field, JSValue value) { uncheckedDowncast<JSCellButterfly>(cursor)->setIndex(vm, static_cast<unsigned>(field), value); }
};

} // namespace JSC
