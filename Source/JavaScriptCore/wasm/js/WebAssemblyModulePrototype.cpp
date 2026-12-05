/*
 * Copyright (C) 2016-2021 Apple Inc. All rights reserved.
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

#include "config.h"
#include "WebAssemblyModulePrototype.h"

#if ENABLE(WEBASSEMBLY)

#include "AuxiliaryBarrierInlines.h"
#include "GetterSetter.h"
#include "JSCInlines.h"
#include "JSWebAssemblyModule.h"
#include "ObjectConstructor.h"

namespace JSC {

const ClassInfo WebAssemblyModulePrototype::s_info = { "WebAssembly.Module"_s, &Base::s_info, nullptr, nullptr, CREATE_METHOD_TABLE(WebAssemblyModulePrototype) };

WebAssemblyModulePrototype* WebAssemblyModulePrototype::create(VM& vm, JSGlobalObject*, Structure* structure)
{
    auto* object = new (NotNull, allocateCell<WebAssemblyModulePrototype>(vm)) WebAssemblyModulePrototype(vm, structure);
    object->finishCreation(vm);
    return object;
}

Structure* WebAssemblyModulePrototype::createStructure(VM& vm, JSGlobalObject* globalObject, JSValue prototype)
{
    return Structure::create(vm, globalObject, prototype, TypeInfo(ObjectType, StructureFlags), info());
}

void WebAssemblyModulePrototype::finishCreation(VM& vm)
{
    Base::finishCreation(vm);
    ASSERT(inherits(info()));
    JSC_TO_STRING_TAG_WITHOUT_TRANSITION();
}

WebAssemblyModulePrototype::WebAssemblyModulePrototype(VM& vm, Structure* structure)
    : Base(vm, structure)
{
}

static JSC_DECLARE_HOST_FUNCTION(abstractModuleSourceConstructor);
JSC_DEFINE_HOST_FUNCTION(abstractModuleSourceConstructor, (JSGlobalObject* globalObject, CallFrame*))
{
    auto scope = DECLARE_THROW_SCOPE(globalObject->vm());
    return throwVMTypeError(globalObject, scope, "Illegal invocation"_s);
}

static JSC_DECLARE_HOST_FUNCTION(abstractModuleSourceProtoGetterToStringTag);
JSC_DEFINE_HOST_FUNCTION(abstractModuleSourceProtoGetterToStringTag, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    if (!callFrame->thisValue().inherits<JSWebAssemblyModule>())
        return JSValue::encode(jsUndefined());
    return JSValue::encode(jsNontrivialString(globalObject->vm(), WebAssemblyModulePrototype::info()->className));
}

// https://tc39.es/proposal-source-phase-imports/#sec-%abstractmodulesource%
std::pair<JSObject*, JSObject*> createAbstractModuleSource(VM& vm, JSGlobalObject* globalObject)
{
    JSObject* prototype = constructEmptyObject(globalObject);
    auto* constructor = JSFunction::create(vm, globalObject, 0, "AbstractModuleSource"_s, abstractModuleSourceConstructor, ImplementationVisibility::Public, NoIntrinsic, abstractModuleSourceConstructor);
    constructor->putDirect(vm, vm.propertyNames->prototype, prototype, PropertyAttribute::DontEnum | PropertyAttribute::DontDelete | PropertyAttribute::ReadOnly);
    prototype->putDirect(vm, vm.propertyNames->constructor, constructor, static_cast<unsigned>(PropertyAttribute::DontEnum));
    auto* getter = JSFunction::create(vm, globalObject, 0, "get [Symbol.toStringTag]"_s, abstractModuleSourceProtoGetterToStringTag, ImplementationVisibility::Public);
    prototype->putDirectNonIndexAccessor(vm, vm.propertyNames->toStringTagSymbol, GetterSetter::create(vm, globalObject, getter, nullptr), PropertyAttribute::DontEnum | PropertyAttribute::Accessor);
    return { constructor, prototype };
}

} // namespace JSC

#endif // ENABLE(WEBASSEMBLY)
