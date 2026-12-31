/*
 * Copyright (C) 2009 Apple Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE. 
 */

#pragma once

#include "DefinePropertyAttributes.h"
#include "JSCJSValue.h"
#include "PropertySlot.h"

namespace JSC {

class GetterSetter;

class PropertyDescriptor {
public:
    PropertyDescriptor()
        : m_attributes(defaultAttributes)
        , m_seenAttributes(0)
    {
    }
    PropertyDescriptor(JSValue value, unsigned attributes)
        : m_value(value)
        , m_attributes(attributes)
        , m_seenAttributes(EnumerablePresent | ConfigurablePresent | WritablePresent)
    {
        ASSERT(m_value);
        ASSERT(!m_value.isGetterSetterSlow());
        ASSERT(!m_value.isCustomGetterSetterSlow());
    }

    // What Object.seal() and Object.freeze() define. With threads these two can be out of date by the time that they
    // are applied, and are then fitted to the property. See "Freezing and sealing" in docs/Threads.md.
    static PropertyDescriptor forSealing() { return withSeenAttributes(Seals | ConfigurablePresent); }
    static PropertyDescriptor forFreezing(bool isAccessor) { return withSeenAttributes(Freezes | ConfigurablePresent | (isAccessor ? 0 : WritablePresent)); }
    bool sealsOrFreezes() const { return m_seenAttributes & (Seals | Freezes); }
    bool freezesOtherKind(bool isAccessor) const { return m_seenAttributes & Freezes && writablePresent() == isAccessor; }
    PropertyDescriptor forOtherKind() const
    {
        ASSERT(m_seenAttributes & Freezes);
        return withSeenAttributes(m_seenAttributes ^ WritablePresent);
    }

    // What a store defines on a receiver in which it has found a writable property.
    static PropertyDescriptor forStoring(JSValue value)
    {
        PropertyDescriptor descriptor = withSeenAttributes(Stores);
        descriptor.m_value = value;
        return descriptor;
    }
    // And on one in which it has found none.
    static PropertyDescriptor forAdding(JSValue value)
    {
        PropertyDescriptor descriptor(value, 0);
        descriptor.m_seenAttributes |= Adds;
        return descriptor;
    }
    bool stores() const { return m_seenAttributes & Stores; }
    bool adds() const { return m_seenAttributes & Adds; }

    NODELETE JS_EXPORT_PRIVATE bool writable() const;
    NODELETE JS_EXPORT_PRIVATE bool enumerable() const;
    NODELETE JS_EXPORT_PRIVATE bool configurable() const;
    NODELETE JS_EXPORT_PRIVATE bool isDataDescriptor() const;
    NODELETE bool isGenericDescriptor() const;
    NODELETE JS_EXPORT_PRIVATE bool isAccessorDescriptor() const;
    unsigned attributes() const { return m_attributes; }
    JSValue value() const { return m_value; }
    GetterSetter* slowGetterSetter(JSGlobalObject*) const; // Be aware that this will lazily allocate a GetterSetter object. It's much better to use NODELETE getter() and setter() individually if possible.
    JS_EXPORT_PRIVATE JSValue getter() const;
    JS_EXPORT_PRIVATE JSValue setter() const;
    NODELETE JSObject* getterObject() const;
    NODELETE JSObject* setterObject() const;
    NODELETE JS_EXPORT_PRIVATE void setUndefined();
    NODELETE JS_EXPORT_PRIVATE void setDescriptor(JSValue, unsigned attributes);
    NODELETE JS_EXPORT_PRIVATE void setAccessorDescriptor(unsigned attributes);
    JS_EXPORT_PRIVATE void setAccessorDescriptor(GetterSetter* accessor, unsigned attributes);
    NODELETE JS_EXPORT_PRIVATE void setWritable(bool);
    NODELETE JS_EXPORT_PRIVATE void setEnumerable(bool);
    NODELETE JS_EXPORT_PRIVATE void setConfigurable(bool);
    void setValue(JSValue value) { m_value = value; }
    NODELETE JS_EXPORT_PRIVATE void setSetter(JSValue);
    NODELETE JS_EXPORT_PRIVATE void setGetter(JSValue);
    bool isEmpty() const { return !(m_value || m_getter || m_setter || m_seenAttributes); }
    bool writablePresent() const { return m_seenAttributes & WritablePresent; }
    bool enumerablePresent() const { return m_seenAttributes & EnumerablePresent; }
    bool configurablePresent() const { return m_seenAttributes & ConfigurablePresent; }
    bool setterPresent() const { return !!m_setter; }
    bool getterPresent() const { return !!m_getter; }
    bool equalTo(JSGlobalObject*, const PropertyDescriptor& other) const;
    NODELETE bool attributesEqual(const PropertyDescriptor& other) const;
    NODELETE unsigned attributesOverridingCurrent(const PropertyDescriptor& current) const;

    JS_EXPORT_PRIVATE bool setPropertySlot(JSGlobalObject*, PropertyName, const PropertySlot&);

private:
    static constexpr unsigned defaultAttributes = PropertyAttribute::DontDelete | PropertyAttribute::DontEnum | PropertyAttribute::ReadOnly;

    static PropertyDescriptor withSeenAttributes(unsigned seenAttributes)
    {
        PropertyDescriptor descriptor;
        descriptor.m_seenAttributes = seenAttributes;
        return descriptor;
    }

    bool operator==(const PropertyDescriptor&) { return false; }
    enum { WritablePresent = 1, EnumerablePresent = 2, ConfigurablePresent = 4, Seals = 8, Freezes = 16, Stores = 32, Adds = 64 };
    // May be a getter/setter
    JSValue m_value;
    JSValue m_getter;
    JSValue m_setter;
    unsigned m_attributes;
    unsigned m_seenAttributes;
};

inline PropertyDescriptor toPropertyDescriptor(JSValue value, JSValue getter, JSValue setter, DefinePropertyAttributes attributes)
{
    // We assume that validation is already done.
    PropertyDescriptor desc;

    if (std::optional<bool> enumerable = attributes.enumerable())
        desc.setEnumerable(enumerable.value());

    if (std::optional<bool> configurable = attributes.configurable())
        desc.setConfigurable(configurable.value());

    if (attributes.hasValue())
        desc.setValue(value);

    if (std::optional<bool> writable = attributes.writable())
        desc.setWritable(writable.value());

    if (attributes.hasGet())
        desc.setGetter(getter);

    if (attributes.hasSet())
        desc.setSetter(setter);

    return desc;
}

}
