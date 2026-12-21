/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "DecimalObject.h"

#include "AOTRemovableFeature.h"
#include "IntlNumberFormat.h"
#include "JSBigInt.h"
#include "JSCInlines.h"

namespace JSC {

const ClassInfo DecimalObject::s_info = { "Object"_s, &Base::s_info, nullptr, nullptr, CREATE_METHOD_TABLE(DecimalObject) };

Structure* DecimalObject::createStructure(VM& vm, JSGlobalObject* globalObject, JSValue prototype)
{
    return Structure::create(vm, globalObject, prototype, TypeInfo(ObjectType, StructureFlags), info());
}

// https://tc39.es/proposal-decimal/#sec-tointlmathematicalvalue
NEVER_INLINE IntlMathematicalValue DecimalObject::toIntlMathematicalValue() const
{
    JSC_REMOVABLE_DEFINITION(Decimal, &DecimalObject::toIntlMathematicalValue);
    if (m_value.isNaN())
        return IntlMathematicalValue { PNaN };
    if (m_value.isInfinity())
        return IntlMathematicalValue { m_value.isNegative() ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::infinity() };
    // The steps answer the Decimal value itself, which is not an Intl mathematical value.
    if (m_value.isZero())
        return IntlMathematicalValue { m_value.isNegative() ? -0.0 : 0.0 };
    return IntlMathematicalValue { IntlMathematicalValue::NumberType::Integer, m_value.isNegative(), makeLossyASCIICString(m_value.toExponentialString()) };
}

// https://tc39.es/proposal-decimal/#sec-number-constructor-number-value
NEVER_INLINE double DecimalObject::toNumberValue() const
{
    JSC_REMOVABLE_DEFINITION(Decimal, &DecimalObject::toNumberValue);
    return m_value.toDouble();
}

// https://tc39.es/proposal-decimal/#sec-numbertobigint
NEVER_INLINE JSValue DecimalObject::toBigIntValue(JSGlobalObject* globalObject) const
{
    JSC_REMOVABLE_DEFINITION(Decimal, &DecimalObject::toBigIntValue);
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    if (!m_value.isInteger()) [[unlikely]] {
        throwRangeError(globalObject, scope, "Not an integer"_s);
        return { };
    }
    RELEASE_AND_RETURN(scope, JSBigInt::stringToBigInt(globalObject, m_value.toIntegerString()));
}

String DecimalObject::textForClone() const
{
    return m_value.toExponentialString();
}

DecimalObject* DecimalObject::tryCreateFromCloneText(JSGlobalObject* globalObject, StringView text)
{
    // Bytes can come from a process with other options.
    if (!canBeCloned())
        return nullptr;
    JSC_BEGIN_REMOVABLE_ENTRY_POINT(Decimal, Abort, DecimalObject*)
    auto value = Decimal128::parse(text);
    if (!value)
        return nullptr;
    return create(globalObject->vm(), globalObject->decimalStructure(), *value);
    JSC_END_REMOVABLE_ENTRY_POINT
}

} // namespace JSC
