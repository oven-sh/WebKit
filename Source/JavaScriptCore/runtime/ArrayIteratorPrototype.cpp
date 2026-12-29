/*
 * Copyright (C) 2013-2019 Apple, Inc. All rights reserved.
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
#include "ArrayIteratorPrototype.h"

#include "IteratorOperations.h"
#include "JSCBuiltins.h"
#include "JSCInlines.h"
#include "ProxyObject.h"

namespace JSC {

const ClassInfo ArrayIteratorPrototype::s_info = { "Array Iterator"_s, &Base::s_info, nullptr, nullptr, CREATE_METHOD_TABLE(ArrayIteratorPrototype) };

JSC_DEFINE_HOST_FUNCTION(arrayIteratorPrivateFuncTryAdvance, (JSGlobalObject*, CallFrame* callFrame))
{
    auto* iterator = uncheckedDowncast<JSArrayIterator>(callFrame->uncheckedArgument(0));
    return JSValue::encode(jsBoolean(iterator->tryAdvance(callFrame->uncheckedArgument(1).asAnyInt(), callFrame->uncheckedArgument(2).asAnyInt())));
}

static bool lengthRunsJavaScript(JSGlobalObject* globalObject, JSObject* object)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    for (unsigned depth = 0; object; ++depth) {
        auto* proxy = dynamicDowncast<ProxyObject>(object);
        JSObject* base = proxy ? proxy->handler().getObject() : object;
        if (!base || depth > JSObject::maximumPrototypeChainDepth)
            return true;
        PropertySlot slot(base, PropertySlot::InternalMethodType::VMInquiry, &vm);
        bool isFound = proxy ? base->getPropertySlot(globalObject, Identifiers::getAtom(), slot) : base->methodTable()->getOwnPropertySlot(base, globalObject, Identifiers::lengthAtom(), slot);
        RETURN_IF_EXCEPTION(scope, true);
        if (slot.isTaintedByOpaqueObject() || (isFound && (slot.isAccessor() || (slot.isValue() && slot.getPureResult().isObject()))))
            return true;
        if (isFound && !proxy)
            break;
        object = proxy ? proxy->target() : object->getPrototypeDirect().getObject();
    }
    return false;
}

// For a step that has read the length and has not got its index. If that read runs JavaScript it must not be made again, and the step goes on.
JSC_DEFINE_HOST_FUNCTION(arrayIteratorPrivateFuncAdvanceBehindGetter, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    auto* iterator = uncheckedDowncast<JSArrayIterator>(callFrame->uncheckedArgument(0));
    bool runsJavaScript = lengthRunsJavaScript(globalObject, iterator->iteratedObject());
    RETURN_IF_EXCEPTION(scope, { });
    if (!runsJavaScript)
        return JSValue::encode(jsBoolean(false));

    CellLocker threadLocker { iterator };
    if (iterator->index() != JSArrayIterator::doneIndex)
        iterator->setIndex(callFrame->uncheckedArgument(1).asAnyInt());
    return JSValue::encode(jsBoolean(true));
}

JSC_DEFINE_HOST_FUNCTION(arrayIteratorPrivateFuncNextUnderLock, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    auto scope = DECLARE_THROW_SCOPE(globalObject->vm());

    JSValue value;
    bool hasValue = uncheckedDowncast<JSArrayIterator>(callFrame->uncheckedArgument(0))->nextOfArrayLike(globalObject, value);
    RETURN_IF_EXCEPTION(scope, { });
    return JSValue::encode(hasValue ? value : globalObject->linkTimeConstant(LinkTimeConstant::orderedHashTableSentinel));
}

static JSC_DECLARE_HOST_FUNCTION(arrayIteratorProtoFuncNextWithThreads);
JSC_DEFINE_HOST_FUNCTION(arrayIteratorProtoFuncNextWithThreads, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    auto scope = DECLARE_THROW_SCOPE(globalObject->vm());

    auto* iterator = dynamicDowncast<JSArrayIterator>(callFrame->thisValue());
    if (!iterator) [[unlikely]]
        return throwVMTypeError(globalObject, scope, "%ArrayIteratorPrototype%.next requires that |this| be an Array Iterator instance"_s);

    JSValue value = jsUndefined();
    bool hasValue = iterator->nextOfArrayLike(globalObject, value);
    RETURN_IF_EXCEPTION(scope, { });
    return JSValue::encode(createIteratorResultObject(globalObject, value, !hasValue));
}

static bool hasCompiledBuiltins([[maybe_unused]] JSGlobalObject* globalObject)
{
#if ENABLE(AOT)
    return globalObject->aotHomeInstance();
#else
    return false;
#endif
}

void ArrayIteratorPrototype::finishCreation(VM& vm, JSGlobalObject* globalObject)
{
    Base::finishCreation(vm);
    ASSERT(inherits(info()));
    // A compiled image has its own code for the built-in, which only the realms that run the program get.
    if (threadsUseJIT() && Options::useDFGJIT()) [[unlikely]]
        JSC_BUILTIN_FUNCTION_WITHOUT_TRANSITION(Identifiers::nextAtom(), threadOperationsArrayIteratorNextWithThreadsCodeGenerator, static_cast<unsigned>(PropertyAttribute::DontEnum));
    else if (threadsEnabled() && !hasCompiledBuiltins(globalObject)) [[unlikely]]
        JSC_NATIVE_FUNCTION_WITHOUT_TRANSITION(Identifiers::nextAtom(), arrayIteratorProtoFuncNextWithThreads, static_cast<unsigned>(PropertyAttribute::DontEnum), 0, ImplementationVisibility::Public);
    else
        JSC_BUILTIN_FUNCTION_WITHOUT_TRANSITION(Identifiers::nextAtom(), arrayIteratorPrototypeNextCodeGenerator, static_cast<unsigned>(PropertyAttribute::DontEnum));
    JSC_TO_STRING_TAG_WITHOUT_TRANSITION();
}

} // namespace JSC
