/*
 * Copyright (C) 2019-2021 Apple Inc. All rights reserved.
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
#include "JSGenerator.h"

#include "GeneratorPrototype.h"
#include "IteratorOperations.h"
#include "JSCBuiltins.h"
#include "JSCInlines.h"
#include "JSInternalFieldObjectImplInlines.h"
#include "JSIteratorHelper.h"
#include "JSIteratorHelperPrototype.h"

namespace JSC {

const ClassInfo JSGenerator::s_info = { "Generator"_s, &Base::s_info, nullptr, nullptr, CREATE_METHOD_TABLE(JSGenerator) };

JSGenerator* JSGenerator::create(VM& vm, Structure* structure, unsigned numberOfFrameSlots)
{
    JSGenerator* generator = new (NotNull, allocateCell<JSGenerator>(vm, allocationSize(numberOfFrameSlots))) JSGenerator(vm, structure, numberOfFrameSlots);
    generator->finishCreation(vm);
    return generator;
}

JSGenerator* JSGenerator::createWithInitialValues(VM& vm, Structure* structure, unsigned numberOfFrameSlots)
{
    return create(vm, structure, numberOfFrameSlots);
}

Structure* JSGenerator::createStructure(VM& vm, JSGlobalObject* globalObject, JSValue prototype)
{
    return Structure::create(vm, globalObject, prototype, TypeInfo(JSGeneratorType, StructureFlags), info());
}

JSGenerator::JSGenerator(VM& vm, Structure* structure, unsigned numberOfFrameSlots)
    : Base(vm, structure, numberOfFrameSlots)
{
}

void JSGenerator::finishCreation(VM& vm)
{
    Base::finishCreation(vm);
    auto values = initialValues();
    ASSERT(values.size() == numberOfInternalFields);
    for (unsigned index = 0; index < values.size(); ++index)
        internalField(index).set(vm, this, values[index]);
}

template<typename Visitor>
void JSGenerator::visitChildrenImpl(JSCell* cell, Visitor& visitor)
{
    auto* thisObject = uncheckedDowncast<JSGenerator>(cell);
    ASSERT_GC_OBJECT_INHERITS(thisObject, info());
    Base::visitChildren(thisObject, visitor);
}

DEFINE_VISIT_CHILDREN(JSGenerator);

// The right to resume a generator is the possession of its body. The state cannot serve for that: a yield stores it before it saves the frame.
class GeneratorClaim {
    WTF_MAKE_NONCOPYABLE(GeneratorClaim);
    WTF_FORBID_HEAP_ALLOCATION;
public:
    GeneratorClaim(VM& vm, JSGenerator* generator)
        : m_vm(vm)
        , m_generator(generator)
        , m_body(JSValue::decode(slot().exchange<WTF::MemoryOrder::Acquire>(JSValue::encode(jsNull()))))
    {
    }

    GeneratorClaim(WTF::AdoptLockTag, VM& vm, JSGenerator* generator, JSValue body)
        : m_vm(vm)
        , m_generator(generator)
        , m_body(body)
    {
    }

    ~GeneratorClaim()
    {
        if (!*this)
            return;
        slot().store<WTF::MemoryOrder::Release>(JSValue::encode(m_body));
        m_vm.writeBarrier(m_generator, m_body);
    }

    explicit operator bool() const { return !m_body.isNull(); }
    JSValue body() const { return m_body; }
    void leak() { m_body = jsNull(); }

private:
    Atomic<EncodedJSValue>& slot() const { return *std::bit_cast<Atomic<EncodedJSValue>*>(m_generator->internalField(JSGenerator::Field::Next).slot()); }

    VM& m_vm;
    JSGenerator* m_generator;
    JSValue m_body;
};

JSValue resumeGeneratorWithThreads(JSGlobalObject* globalObject, JSGenerator* generator, JSGenerator::ResumeMode mode, JSValue value)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    constexpr int32_t completed = static_cast<int32_t>(JSGenerator::State::Completed);
    constexpr int32_t executing = static_cast<int32_t>(JSGenerator::State::Executing);

    if (generator->state() != completed) [[likely]] {
        GeneratorClaim claim { vm, generator };
        if (int32_t state = generator->state(); state != completed) [[likely]] {
            if (!claim || state == executing) [[unlikely]] {
                throwTypeError(globalObject, scope, "Generator is executing"_s);
                return { };
            }

            generator->setState(executing);
            auto arguments = WTF::toArray<EncodedJSValue>({
                JSValue::encode(generator),
                JSValue::encode(jsNumber(state)),
                JSValue::encode(value),
                JSValue::encode(jsNumber(static_cast<int32_t>(mode))),
            });
            JSValue result = call(globalObject, claim.body(), getCallDataInline(claim.body()), generator->thisValue(), ArgList { arguments.data(), arguments.size() });
            // @generatorResume() cannot catch a termination, which leaves the generator executing for good.
            bool done = scope.exception() ? !vm.hasPendingTerminationException() : generator->state() == executing;
            if (done) {
                std::atomic_thread_fence(std::memory_order_release);
                generator->setState(completed);
            }
            RETURN_IF_EXCEPTION(scope, { });
            return createIteratorResultObject(globalObject, result, done);
        }
    }

    subscriptionFence();
    if (mode == JSGenerator::ResumeMode::ThrowMode) {
        throwException(globalObject, scope, value);
        return { };
    }
    return createIteratorResultObject(globalObject, mode == JSGenerator::ResumeMode::ReturnMode ? value : jsUndefined(), true);
}

bool tryCompleteUnstartedGenerator(VM& vm, JSGenerator* generator)
{
    constexpr int32_t unstarted = static_cast<int32_t>(JSGenerator::State::Init);
    // Whoever has the claim of an unstarted generator is about to change its state, and reaches no safepoint before.
    while (generator->state() == unstarted) {
        GeneratorClaim claim { vm, generator };
        if (claim && generator->state() == unstarted) {
            generator->setState(static_cast<int32_t>(JSGenerator::State::Completed));
            return true;
        }
    }
    return false;
}

int32_t claimGenerator(VM& vm, JSGenerator* generator, JSValue body)
{
    constexpr int32_t completed = static_cast<int32_t>(JSGenerator::State::Completed);
    constexpr int32_t executing = static_cast<int32_t>(JSGenerator::State::Executing);
    if (!body.isNull()) [[likely]] {
        GeneratorClaim claim { vm, generator };
        if (int32_t state = generator->state(); claim && state != completed && state != executing) [[likely]] {
            generator->setState(executing);
            claim.leak();
            return state;
        }
    }
    subscriptionFence();
    bool isCompleted = generator->state() == completed;
    subscriptionFence();
    return isCompleted ? completed : executing;
}

JSC_DEFINE_HOST_FUNCTION(generatorPrivateFuncClaim, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    return JSValue::encode(jsNumber(claimGenerator(globalObject->vm(), uncheckedDowncast<JSGenerator>(callFrame->uncheckedArgument(0)), callFrame->uncheckedArgument(1))));
}

JSC_DEFINE_HOST_FUNCTION(generatorPrivateFuncRelease, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    auto* generator = uncheckedDowncast<JSGenerator>(callFrame->uncheckedArgument(0));
    GeneratorClaim claim { AdoptLock, globalObject->vm(), generator, callFrame->uncheckedArgument(1) };
    bool done = generator->state() == static_cast<int32_t>(JSGenerator::State::Executing);
    if (done) {
        std::atomic_thread_fence(std::memory_order_release);
        generator->setState(static_cast<int32_t>(JSGenerator::State::Completed));
    }
    return JSValue::encode(jsBoolean(done));
}

static EncodedJSValue resumeThisGeneratorWithThreads(JSGlobalObject* globalObject, CallFrame* callFrame, JSGenerator::ResumeMode mode)
{
    auto scope = DECLARE_THROW_SCOPE(globalObject->vm());

    auto* generator = dynamicDowncast<JSGenerator>(callFrame->thisValue());
    if (!generator) [[unlikely]]
        return throwVMTypeError(globalObject, scope, "|this| should be a generator"_s);
    RELEASE_AND_RETURN(scope, JSValue::encode(resumeGeneratorWithThreads(globalObject, generator, mode, callFrame->argument(0))));
}

static EncodedJSValue resumeThisIteratorHelperWithThreads(JSGlobalObject* globalObject, CallFrame* callFrame, JSGenerator::ResumeMode mode)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    auto* helper = dynamicDowncast<JSIteratorHelper>(callFrame->thisValue());
    if (!helper) [[unlikely]]
        return throwVMTypeError(globalObject, scope, "|this| should be an iterator helper"_s);

    auto* generator = uncheckedDowncast<JSGenerator>(helper->internalField(JSIteratorHelper::Field::Generator).get());
    if (mode == JSGenerator::ResumeMode::ReturnMode && tryCompleteUnstartedGenerator(vm, generator)) {
        if (JSValue iterator = helper->internalField(JSIteratorHelper::Field::UnderlyingIterator).get(); !iterator.isNull()) {
            iteratorClose(globalObject, iterator);
            RETURN_IF_EXCEPTION(scope, { });
        }
    }
    RELEASE_AND_RETURN(scope, JSValue::encode(resumeGeneratorWithThreads(globalObject, generator, mode, jsUndefined())));
}

static JSC_DECLARE_HOST_FUNCTION(generatorNextWithThreads);
static JSC_DECLARE_HOST_FUNCTION(generatorReturnWithThreads);
static JSC_DECLARE_HOST_FUNCTION(generatorThrowWithThreads);
static JSC_DECLARE_HOST_FUNCTION(iteratorHelperNextWithThreads);
static JSC_DECLARE_HOST_FUNCTION(iteratorHelperReturnWithThreads);

JSC_DEFINE_HOST_FUNCTION(generatorNextWithThreads, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    return resumeThisGeneratorWithThreads(globalObject, callFrame, JSGenerator::ResumeMode::NormalMode);
}

JSC_DEFINE_HOST_FUNCTION(generatorReturnWithThreads, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    return resumeThisGeneratorWithThreads(globalObject, callFrame, JSGenerator::ResumeMode::ReturnMode);
}

JSC_DEFINE_HOST_FUNCTION(generatorThrowWithThreads, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    return resumeThisGeneratorWithThreads(globalObject, callFrame, JSGenerator::ResumeMode::ThrowMode);
}

JSC_DEFINE_HOST_FUNCTION(iteratorHelperNextWithThreads, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    return resumeThisIteratorHelperWithThreads(globalObject, callFrame, JSGenerator::ResumeMode::NormalMode);
}

JSC_DEFINE_HOST_FUNCTION(iteratorHelperReturnWithThreads, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    return resumeThisIteratorHelperWithThreads(globalObject, callFrame, JSGenerator::ResumeMode::ReturnMode);
}

void installGeneratorMethodsForThreads(VM& vm, JSGlobalObject* globalObject)
{
#if ENABLE(AOT)
    // The methods of a compiled program know two kinds of generator, and call resumeGeneratorWithThreads() for this one.
    if (vm.hasCompiledCode())
        return;
#endif
    auto install = [&](JSObject* prototype, const Identifier& name, unsigned length, NativeFunction function) {
        prototype->putDirect(vm, name, JSFunction::create(vm, globalObject, length, name.string(), function, ImplementationVisibility::Public), static_cast<unsigned>(PropertyAttribute::DontEnum));
    };
    if (Options::useDFGJIT()) {
        globalObject->generatorPrototype()->putDirectBuiltinFunction(vm, globalObject, Identifiers::nextAtom(), threadOperationsGeneratorNextWithThreadsCodeGenerator(vm), static_cast<unsigned>(PropertyAttribute::DontEnum));
        globalObject->generatorPrototype()->putDirectBuiltinFunction(vm, globalObject, Identifiers::returnAtom(), threadOperationsGeneratorReturnWithThreadsCodeGenerator(vm), static_cast<unsigned>(PropertyAttribute::DontEnum));
        globalObject->iteratorHelperPrototype()->putDirectBuiltinFunction(vm, globalObject, Identifiers::nextAtom(), threadOperationsIteratorHelperNextWithThreadsCodeGenerator(vm), static_cast<unsigned>(PropertyAttribute::DontEnum));
    } else {
        install(globalObject->generatorPrototype(), Identifiers::nextAtom(), 1, generatorNextWithThreads);
        install(globalObject->generatorPrototype(), Identifiers::returnAtom(), 1, generatorReturnWithThreads);
        install(globalObject->iteratorHelperPrototype(), Identifiers::nextAtom(), 0, iteratorHelperNextWithThreads);
    }
    install(globalObject->generatorPrototype(), Identifiers::throwAtom(), 1, generatorThrowWithThreads);
    install(globalObject->iteratorHelperPrototype(), Identifiers::returnAtom(), 0, iteratorHelperReturnWithThreads);
}

} // namespace JSC
