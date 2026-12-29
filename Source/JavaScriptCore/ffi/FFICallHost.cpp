/*
 * Copyright (C) 2026 Anthropic PBC. All rights reserved.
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
#include "FFICallHost.h"

#if ENABLE(FFI)


#include "CallFrame.h"
#include "ExceptionHelpers.h"
#include "FFICallsOfThread.h"
#include "FFIContext.h"
#include "FFIConversions.h"
#include "FFISignature.h"
#include "FFIStubs.h"
#include "FFIType.h"
#include "FrameTracers.h"
#include "JSArrayBuffer.h"
#include "JSCInlines.h"
#include "JSFFICallback.h"
#include "JSFFIFunction.h"
#include "JSGlobalObject.h"
#include "JSWebAssemblyMemory.h"
#include "TopExceptionScope.h"
#include "VMGroup.h"
#include <wtf/SetForScope.h>

namespace JSC {

namespace FFI {

namespace {

struct CallWithoutThreads {
    void willPass(Type, JSValue) { }
    ALWAYS_INLINE void run(Type, NOESCAPE const auto& invoke) { invoke(); }
};

class Pins {
    WTF_MAKE_NONCOPYABLE(Pins);
public:
    Pins() = default;
    ~Pins() { unpin(); }

    // WebAssembly memories stay mapped.
    void unpin()
    {
        while (!m_pinnedBuffers.isEmpty())
            m_pinnedBuffers.takeLast()->unpin();
    }

    // The caller keeps the value alive, and the vector of a FastTypedArray too, by having its address on the stack.
    void add(JSValue value)
    {
        ArrayBuffer* buffer = nullptr;
        if (auto* view = dynamicDowncast<JSArrayBufferView>(value); view && view->mode() != FastTypedArray)
            buffer = view->possiblySharedBuffer();
        else if (auto* wrapper = dynamicDowncast<JSArrayBuffer>(value))
            buffer = wrapper->impl();
        if (!buffer || buffer->isShared())
            return;
        // Any but a fast memory moves when it grows, pinned or not.
        if (buffer->isWasmMemory()) {
            // The second byte, since the one right behind a fast memory counts as part of it.
            if (buffer->byteLength() && BufferMemoryManager::singleton().isInGrowableOrFastMemory(&buffer->mutableSpan()[1]))
                m_wasmMemories.append(buffer->ownersOfWasmMemory());
            else
                m_whileBlocked = WhileBlocked::Collect;
            return;
        }
        buffer->pin();
        m_pinnedBuffers.append(buffer);
    }

    WhileBlocked whileBlocked() const { return m_whileBlocked; }

private:
    Vector<ArrayBuffer*, 4> m_pinnedBuffers;
    Vector<ArrayBuffer::OwnersOfWasmMemory, 1> m_wasmMemories;
    WhileBlocked m_whileBlocked { WhileBlocked::ChangeAnything };
};

bool canAnotherThreadMove([[maybe_unused]] ArrayBuffer& buffer)
{
#if ENABLE(WEBASSEMBLY)
    SharedStateReadLocker locker { buffer.threadLock() };
    JSArrayBuffer* wrapper = buffer.m_wrapper.get();
    auto* memory = wrapper ? wrapper->associatedWasmMemoryWrapper() : nullptr;
    return memory && buffer.byteLength() && memory->ownerThread() != VMGroup::currentVM()->synchronizationState().lockHolder;
#else
    return false;
#endif
}

// A native function can take any time, so other threads do not wait for it.
class CallWithThreads {
public:
    static inline constinit thread_local CallWithThreads* s_blocked;

    void willPass(Type type, JSValue value)
    {
        if (type == Type::JSValue)
            m_usesHeap = true;
        else if (type != Type::BufferLength)
            m_pinsOfArguments.add(value);
    }

    void run(Type returnType, NOESCAPE const auto& invoke)
    {
        if (m_usesHeap || returnType == Type::JSValue)
            return invoke();
        auto call = [&] {
            SetForScope blocked { s_blocked, this };
            invoke();
        };
        m_whileBlocked = m_pinsOfArguments.whileBlocked();
        auto* calls = CallsOfThread::current();
        if (!calls || !calls->tryCallOnHelper(m_whileBlocked, call))
            BlockingScope::run(m_whileBlocked, call);
    }

    // The collector may be scanning this frame.
    void willRunCallback(JSFFICallback& cell) { m_latestCallback.store(&cell, std::memory_order_relaxed); }

    void runCallback(const ScopedLambda<CallbackResult()>& callback)
    {
        // The callback may transfer what the last one has returned, or have another thread do so.
        if (m_pinsOfResult)
            m_pinsOfResult->unpin();
        auto [value, type, slot] = callback();
        m_callbackOfResult = m_latestCallback.load(std::memory_order_relaxed);
        m_result = value;
        m_addressOfResult = nullptr;
        m_pinsOfResult.reset();
        m_whileBlocked = m_pinsOfArguments.whileBlocked();

        auto* view = dynamicDowncast<JSArrayBufferView>(value);
        auto* wrapper = dynamicDowncast<JSArrayBuffer>(value);
        if (!(view || wrapper) || !(type == Type::Pointer || type == Type::CString || type == Type::Function))
            return;
        m_pinsOfResult.emplace().add(value);
        // Taken again, so that nothing rests on there being no poll since the conversion.
        m_addressOfResult = view ? view->vector() : wrapper->impl()->data();
        slot = std::bit_cast<uintptr_t>(m_addressOfResult);
        if (m_pinsOfResult->whileBlocked() == WhileBlocked::Collect && canAnotherThreadMove(view ? *view->possiblySharedBuffer() : *wrapper->impl()))
            m_whileBlocked = WhileBlocked::Collect;
    }

    const WhileBlocked& whileBlocked() const LIFETIME_BOUND { return m_whileBlocked; }

private:
    Pins m_pinsOfArguments;
    // The collector sees these, but not the frames of the native function or of a callback's thunk.
    std::atomic<JSFFICallback*> m_latestCallback { nullptr };
    // It can own the string that it has returned.
    JSFFICallback* m_callbackOfResult { nullptr };
    JSValue m_result;
    void* m_addressOfResult { nullptr };
    std::optional<Pins> m_pinsOfResult;
    WhileBlocked m_whileBlocked { WhileBlocked::ChangeAnything };
    bool m_usesHeap { false };
};

} // namespace

void runCallbackOfBlockedCall(JSFFICallback& cell, const ScopedLambda<CallbackResult()>& callback)
{
    // Other Threads of the VM can make calls meanwhile, which need not return in order.
    CallWithThreads* call = std::exchange(CallWithThreads::s_blocked, nullptr);
    if (call)
        call->willRunCallback(cell);
    // Threads would contend for the count, so it is only for where no frame is scanned. An eden collection skips a Thread that is parked for its helper.
    bool isOnHelper = CallsOfThread::isOnHelper();
    bool isPending = (isOnHelper || !call) && cell.tryBeginThreadsafeInvocation();
    auto run = [&] {
        if (isPending && cell.endThreadsafeInvocation())
            cell.unroot();
        if (call)
            return call->runCallback(callback);
        callback();
        VMGroup::currentVM()->groupMember()->thunkOfLastCallbackOutsideFFICall = cell.memoryOfThunk();
    };
    if (isOnHelper)
        CallsOfThread::callBackOnThread(run);
    else
        BlockingScope::interrupt(run, call ? &call->whileBlocked() : nullptr);
    CallWithThreads::s_blocked = call;
}

void callWithThreads(CallFrame* callFrame, const ScopedLambda<void()>& invoke)
{
    CallWithThreads call;
    for (unsigned i = 0; i < callFrame->argumentCount(); ++i)
        call.willPass(Type::Pointer, callFrame->uncheckedArgument(i));
    call.run(Type::Void, invoke);
}

template<typename Call>
static ALWAYS_INLINE EncodedJSValue ffiCall(JSGlobalObject* globalObject, CallFrame* callFrame)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    auto* function = uncheckedDowncast<JSFFIFunction>(callFrame->jsCallee());
    Signature& signature = function->signature();
    FFIContext& context = globalObject->ffiContext();
    StringArena::Scope arenaScope(context);

    unsigned argumentCount = signature.argumentCount();
    ASSERT(argumentCount <= Signature::maxArguments);
    Call call;
    uint64_t slots[Signature::maxArguments + 1];

    for (unsigned i = 0; i < argumentCount; ++i) {
        Type type = signature.argumentType(i);
        call.willPass(type, callFrame->argument(i));
        writeSlotFromJSValue(globalObject, context, type, callFrame->argument(i), slots[i], &context.stringArena());
        RETURN_IF_EXCEPTION(scope, { });
    }
    slots[argumentCount] = 0;

    const Stubs* stubs = Stubs::current();
    CodePtr<JITThunkPtrTag> thunk;
    if (!stubs) [[likely]] {
        thunk = signature.invokeThunk();
        if (!thunk) [[unlikely]] {
            throwOutOfMemoryError(globalObject, scope, "bun:ffi failed to allocate executable memory for the invoke thunk"_s);
            return { };
        }
    }
    auto invoke = [&] ALWAYS_INLINE_LAMBDA {
        if (stubs) [[unlikely]]
            return invokeThroughStub(stubs->invoke(), signature, function->target(), slots);
        thunk.taggedPtr<InvokeThunkFunction>()(function->target(), slots);
    };

    if (const CallHooks* hooks = function->hooks()) [[unlikely]] {
        Exception* pending = nullptr;
        {
            auto hookScope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
            void* hookToken = hooks->before ? hooks->before(globalObject, callFrame) : nullptr;
            if (!hookScope.exception()) [[likely]]
                invoke();
            pending = hookScope.exception(); // from a throwing before-hook or an in-call callback
            if (pending) [[unlikely]]
                hookScope.clearException();
            if (hooks->after)
                hooks->after(globalObject, callFrame, hookToken); // runs on a clean VM
            if (hookScope.exception()) [[unlikely]] {
                if (pending)
                    hookScope.clearException();
                else {
                    pending = hookScope.exception();
                    hookScope.clearException();
                }
            }
        }
        if (pending) [[unlikely]] {
            throwException(globalObject, scope, pending);
            return { };
        }
    } else
        call.run(signature.returnType(), invoke);
    RETURN_IF_EXCEPTION(scope, { });

    RELEASE_AND_RETURN(scope, JSValue::encode(jsValueFromSlot(globalObject, context, signature.returnType(), slots[argumentCount])));
}

static NEVER_INLINE EncodedJSValue ffiCallWithThreads(JSGlobalObject* globalObject, CallFrame* callFrame)
{
    return ffiCall<CallWithThreads>(globalObject, callFrame);
}

JSC_DEFINE_HOST_FUNCTION(ffiHostCall, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    if (threadsEnabled()) [[unlikely]]
        return ffiCallWithThreads(globalObject, callFrame);
    return ffiCall<CallWithoutThreads>(globalObject, callFrame);
}

} // namespace FFI

JSC_DEFINE_JIT_OPERATION(operationFFICallSlowPath, EncodedJSValue, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    VM& vm = globalObject->vm();
    JITOperationPrologueCallFrameTracer tracer(vm, callFrame);
    auto scope = DECLARE_THROW_SCOPE(vm);
    OPERATION_RETURN(scope, FFI::ffiCall<FFI::CallWithoutThreads>(globalObject, callFrame));
}

} // namespace JSC


#endif // ENABLE(FFI)
