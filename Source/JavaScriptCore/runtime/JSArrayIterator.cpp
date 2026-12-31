/*
 * Copyright (C) 2020-2021 Apple Inc. All rights reserved.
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
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS ``AS IS''
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR ITS CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "JSArrayIterator.h"

#include "JSArrayBufferViewInlines.h"
#include "JSCInlines.h"
#include "JSInternalFieldObjectImplInlines.h"

namespace JSC {

const ClassInfo JSArrayIterator::s_info = { "ArrayIterator"_s, &Base::s_info, nullptr, nullptr, CREATE_METHOD_TABLE(JSArrayIterator) };

JSArrayIterator* JSArrayIterator::create(VM& vm, Structure* structure, JSObject* iteratedObject, JSValue kind)
{
    ASSERT(kind.asUInt32() <= static_cast<uint32_t>(IterationKind::Entries));
    JSArrayIterator* iterator = new (NotNull, allocateCell<JSArrayIterator>(vm)) JSArrayIterator(vm, structure);
    iterator->finishCreation(vm);
    iterator->internalField(Field::IteratedObject).set(vm, iterator, iteratedObject);
    iterator->internalField(Field::Kind).set(vm, iterator, kind);
    return iterator;
}

JSArrayIterator* JSArrayIterator::createWithInitialValues(VM& vm, Structure* structure)
{
    JSArrayIterator* iterator = new (NotNull, allocateCell<JSArrayIterator>(vm)) JSArrayIterator(vm, structure);
    iterator->finishCreation(vm);
    return iterator;
}

Structure* JSArrayIterator::createStructure(VM& vm, JSGlobalObject* globalObject, JSValue prototype)
{
    return Structure::create(vm, globalObject, prototype, TypeInfo(JSArrayIteratorType, StructureFlags), info());
}

JSArrayIterator::JSArrayIterator(VM& vm, Structure* structure)
    : Base(vm, structure)
{
}

void JSArrayIterator::finishCreation(VM& vm)
{
    Base::finishCreation(vm);
    auto values = initialValues();
    for (unsigned index = 0; index < values.size(); ++index)
        Base::internalField(index).set(vm, this, values[index]);
}

bool JSArrayIterator::tryAdvance(int64_t index, int64_t newIndex)
{
    CellLocker threadLocker { this };
    if (this->index() != index)
        return false;
    // The caller's length can be older than its index.
    if (newIndex == doneIndex && index != doneIndex) {
        JSObject* iterated = iteratedObject();
        if (static_cast<uint64_t>(index) < (isTypedView(iterated->type()) ? uncheckedDowncast<JSArrayBufferView>(iterated)->length() : iterated->getArrayLength()))
            return false;
    }
    setIndex(newIndex);
    return true;
}

bool JSArrayIterator::nextOfArrayLike(JSGlobalObject* globalObject, JSValue& value)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    CellLocker threadLocker { this };
    int64_t index = this->index();
    if (index == doneIndex)
        return false;

    JSObject* iterated = iteratedObject();
    uint64_t length = 0;
    if (isJSArray(iterated) && !isRestrictedToThread(iterated))
        length = asArray(iterated)->length();
    else if (isTypedView(iterated->type())) {
        JSArrayBufferView* view = validateTypedArray(globalObject, uncheckedDowncast<JSArrayBufferView>(iterated));
        RETURN_IF_EXCEPTION(scope, false);
        length = view->length();
    } else {
        JSValue written = iterated->get(globalObject, Identifiers::lengthAtom());
        RETURN_IF_EXCEPTION(scope, false);
        length = written.toLength(globalObject);
        RETURN_IF_EXCEPTION(scope, false);
    }
    if (static_cast<uint64_t>(index) >= length) {
        setIndex(doneIndex);
        return false;
    }

    // Reading the length may have run a next() of this iterator that finished it. It stays finished.
    if (this->index() != doneIndex)
        setIndex(index + 1);
    threadLocker.unlockEarly();

    IterationKind kind = this->kind();
    if (kind == IterationKind::Keys) {
        value = jsNumber(index);
        return true;
    }
    JSValue element = iterated->getIndex(globalObject, index);
    RETURN_IF_EXCEPTION(scope, false);
    if (kind == IterationKind::Values) {
        value = element;
        return true;
    }
    value = constructArrayPair(globalObject, jsNumber(index), element);
    RETURN_IF_EXCEPTION(scope, false);
    return true;
}

template<typename Visitor>
void JSArrayIterator::visitChildrenImpl(JSCell* cell, Visitor& visitor)
{
    auto* thisObject = uncheckedDowncast<JSArrayIterator>(cell);
    ASSERT_GC_OBJECT_INHERITS(thisObject, info());
    Base::visitChildren(thisObject, visitor);
}

DEFINE_VISIT_CHILDREN(JSArrayIterator);

} // namespace JSC
