/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTEmbeddedValue.h"

#if ENABLE(AOT)

#include "AOTObjectInternal.h"
#include "AOTProgramIdentifiers.h"
#include "AOTSlotRepresentation.h"
#include "JSCInlines.h"
#include "ObjectConstructor.h"
#include <wtf/UnalignedAccess.h>

namespace JSC { namespace AOT {

std::optional<ReaderOfEmbeddedValue> ReaderOfEmbeddedValue::tryCreate(JSObject& holder, const FieldData& field)
{
    Object& object = *uncheckedDowncast<Object>(&holder);
    if (field.slot.representation() != SlotRepresentation::DeferredClosure || object.at<uint32_t>(field.slot.offset) != uncreatedDeferredClosure)
        return std::nullopt;
    const LayoutData& layout = object.layout();
    const FieldOperandsData& operands = layout.operandsOf(field);
    if (!(operands.deferredClosure & FieldOperandsData::isEmbeddedValue))
        return std::nullopt;
    RELEASE_ASSERT(operands.environmentSlot <= layout.size);
    Instance& instance = object.instance();
    StringView description = *identifiersOf(instance).uid(operands.deferredClosure & ~FieldOperandsData::isEmbeddedValue);
    return ReaderOfEmbeddedValue(instance.globalObject, description, unsafeMakeSpan(&object.at<uint8_t>(operands.environmentSlot), layout.size - operands.environmentSlot));
}

char16_t ReaderOfEmbeddedValue::peek() const
{
    RELEASE_ASSERT(m_position < m_description.length());
    return m_description[m_position];
}

bool ReaderOfEmbeddedValue::consume(char character)
{
    bool matches = peek() == character;
    m_position += matches;
    return matches;
}

template<typename Leaf> Leaf ReaderOfEmbeddedValue::readLeaf()
{
    RELEASE_ASSERT(sizeof(Leaf) <= m_leaves.size());
    return WTF::unalignedLoad<Leaf>(std::exchange(m_leaves, m_leaves.subspan(sizeof(Leaf))).data());
}

JSValue ReaderOfEmbeddedValue::tryReadLeaf()
{
    if (consume(EmbeddedLeaf::int32))
        return jsNumber(readLeaf<int32_t>());
    if (consume(EmbeddedLeaf::number))
        return jsNumber(withoutPayload(readLeaf<double>()));
    if (consume(EmbeddedLeaf::boolean))
        return jsBoolean(readLeaf<int32_t>());
    return { };
}

auto ReaderOfEmbeddedValue::enter() -> Kind
{
    if (consume('['))
        return Kind::Tuple;
    RELEASE_ASSERT(consume('{'));
    return Kind::Object;
}

StringView ReaderOfEmbeddedValue::readName()
{
    unsigned start = m_position;
    while (isASCIIAlphanumeric(peek()) || peek() == '_' || peek() == '$')
        ++m_position;
    return m_description.substring(start, m_position - start);
}

bool ReaderOfEmbeddedValue::tryLeave()
{
    return consume('}') || consume(']');
}

JSValue ReaderOfEmbeddedValue::createValue()
{
    if (JSValue leaf = tryReadLeaf())
        return leaf;

    VM& vm = m_realm->vm();
    Kind kind = enter();
    Vector<Identifier, 8> names;
    MarkedArgumentBuffer values;
    while (!tryLeave()) {
        if (kind == Kind::Object)
            names.append(Identifier::fromString(vm, readName().toAtomString()));
        values.append(createValue());
    }
    RELEASE_ASSERT(!values.hasOverflowed());

    if (kind == Kind::Tuple) {
        ObjectInitializationScope scope(vm);
        JSArray* array = JSArray::tryCreateUninitializedRestricted(scope, m_realm->arrayStructureForIndexingTypeDuringAllocation(ArrayWithContiguous), values.size());
        RELEASE_ASSERT_RESOURCE_AVAILABLE(array, MemoryExhaustion, "Crash intentionally because memory is exhausted.");
        for (unsigned index = 0; index < values.size(); ++index)
            array->initializeIndex(scope, index, values.at(index));
        return array;
    }
    JSObject* object = constructEmptyObject(m_realm, m_realm->objectPrototype(), std::min<unsigned>(values.size(), JSFinalObject::maxInlineCapacity));
    for (unsigned index = 0; index < values.size(); ++index)
        object->putDirect(vm, names[index], values.at(index));
    return object;
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
