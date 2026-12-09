/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include <wtf/text/StringView.h>

namespace JSC {

class JSGlobalObject;
class JSObject;
class JSValue;

namespace AOT {

struct FieldData;

// An embedded value is a literal that was stored in a field and not made (`Value<T>` of "bun"). The field has a DeferredClosure slot, and
// while that says "uncreated", the literal's numbers and booleans lie one after the other at the end of the cell. Whoever reads the field
// makes the object, which the slot then keeps. Nothing else could refer to the literal, so no program can tell when it was made.
//
// The text of a property key describes it: `{start{line#column#}scale.}`, `[##]`. Bun's src/aot/lower/exact_types.rs writes these.
namespace EmbeddedLeaf {
inline constexpr char int32 = '#';
inline constexpr char number = '.';
inline constexpr char boolean = '?'; // An int32 that is 0 or 1.
}

inline uint32_t sizeOfEmbeddedValue(StringView description)
{
    uint32_t size = 0;
    for (char16_t character : description.codeUnits())
        size += character == EmbeddedLeaf::number ? sizeof(double) : character == EmbeddedLeaf::int32 || character == EmbeddedLeaf::boolean ? sizeof(int32_t) : 0;
    return size;
}

// It points into the holder, which it does not keep alive.
class ReaderOfEmbeddedValue {
public:
    // Nothing unless the field of this compiled object holds an embedded value.
    static std::optional<ReaderOfEmbeddedValue> tryCreate(JSObject& holder, const FieldData&);

    JSGlobalObject* realm() const { return m_realm; }
    // Whoever lets code see this has to leave it in the slot.
    JSValue createValue();

    // Empty if an object or a tuple comes next. Those have at least one member.
    JSValue tryReadLeaf();
    enum class Kind : bool { Object, Tuple };
    Kind enter();
    // ASCII letters, digits, `_` and `$`. Empty in a tuple.
    StringView readName();
    bool tryLeave();

private:
    ReaderOfEmbeddedValue(JSGlobalObject* realm, StringView description, std::span<const uint8_t> leaves)
        : m_realm(realm)
        , m_description(description)
        , m_leaves(leaves)
    {
    }

    char16_t peek() const;
    bool consume(char);
    template<typename Leaf> Leaf readLeaf();

    JSGlobalObject* m_realm;
    StringView m_description;
    std::span<const uint8_t> m_leaves;
    unsigned m_position { 0 };
};

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
