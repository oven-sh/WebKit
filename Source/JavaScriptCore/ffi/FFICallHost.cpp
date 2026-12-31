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
#include "TopExceptionScope.h"
#include "VMGroup.h"
#include <wtf/SetForScope.h>

namespace JSC {

namespace FFI {

namespace {

struct CallWithoutThreads {
    StringArena& arena(FFIContext& context) { return context.stringArena(); }
    void willPass(Type, JSValue) { }
    ALWAYS_INLINE void run(Type, NOESCAPE const auto& invoke) { invoke(); }
};

// A native function can take any time, so other threads do not wait for it.
class CallWithThreads {
public:
    static inline constinit thread_local CallWithThreads* s_blocked;

    CallWithThreads()
    {
        if (m_calls)
            m_calls->willCall();
    }

    ~CallWithThreads()
    {
        if (m_calls)
            m_calls->didCall();
        for (ArrayBuffer* buffer : m_pinnedBuffers)
            buffer->unpin();
    }

    StringArena& arena(FFIContext& context)
    {
        if (!m_arena)
            m_arena = m_calls ? &m_calls->arena() : &context.stringArena();
        return *m_arena;
    }

    void willPass(Type type, JSValue value)
    {
        m_usesHeap |= type == Type::JSValue;
        ArrayBuffer* buffer = nullptr;
        // The pointer in the slot keeps the vector of a FastTypedArray alive.
        if (auto* view = dynamicDowncast<JSArrayBufferView>(value); view && view->mode() != FastTypedArray)
            buffer = view->possiblySharedBuffer();
        else if (auto* wrapper = dynamicDowncast<JSArrayBuffer>(value))
            buffer = wrapper->impl();
        if (!buffer || buffer->isShared() || type == Type::JSValue || type == Type::BufferLength)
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

    void run(Type returnType, NOESCAPE const auto& invoke)
    {
        if (m_usesHeap || returnType == Type::JSValue)
            return invoke();
        auto call = [&] {
            SetForScope blocked { s_blocked, this };
            invoke();
        };
        if (!m_calls || !m_calls->tryCallOnHelper(m_whileBlocked, call))
            BlockingScope::run(m_whileBlocked, call);
        unlistResult();
    }

    // The collector may be scanning this frame.
    void willRunCallback(JSFFICallback& cell) { m_latestCallback.store(&cell, std::memory_order_relaxed); }

    void releaseResultUnlessPassed(std::span<const uint64_t> arguments)
    {
        auto pointsIntoResult = [&](uint64_t slot) {
            return slot - std::bit_cast<uintptr_t>(m_addressOfResult) <= m_capacityOfResult;
        };
        if (!m_resultInUse.cell || std::ranges::any_of(arguments, pointsIntoResult))
            return;
        unlistResult();
        m_resultInUse.owners = { };
    }

    // There must be no poll since the conversion of the result.
    void didRunCallback(JSFFICallback* callback, JSValue result)
    {
        unlistResult();
        // An embedder's code can run when these go, so that comes last.
        auto ownersOfLastResult = std::exchange(m_resultInUse.owners, { });
        m_callbackOfResult = callback;
        m_result = result;
        m_addressOfResult = nullptr;
        Type type = callback ? callback->signature().returnType() : Type::Void;
        if (type != Type::Pointer && type != Type::CString && type != Type::Function)
            return;
        auto* view = dynamicDowncast<JSArrayBufferView>(result);
        auto* wrapper = dynamicDowncast<JSArrayBuffer>(result);
        if (view && !view->hasArrayBuffer()) {
            m_addressOfResult = view->vector();
            m_capacityOfResult = view->byteLength();
        } else if (view || wrapper) {
            ArrayBuffer* buffer = view ? view->possiblySharedBuffer() : wrapper->impl();
            m_addressOfResult = buffer->data();
            m_capacityOfResult = buffer->maxByteLength().value_or(buffer->byteLength());
        }
        if (!m_addressOfResult)
            return;
        m_resultInUse.cell = m_result.asCell();
        VMGroup::currentVM()->groupMember()->buffersInUse.append(&m_resultInUse);
    }

    void didRunCallbackOfOtherGroup(RefPtr<ExecutableMemoryHandle>&& thunk)
    {
        m_thunkOfOtherGroup = WTF::move(thunk);
        didRunCallback(nullptr, { });
    }

private:
    void unlistResult()
    {
        if (std::exchange(m_resultInUse.cell, nullptr))
            VMGroup::currentVM()->groupMember()->buffersInUse.removeLast(&m_resultInUse);
    }

    Vector<ArrayBuffer*, 4> m_pinnedBuffers;
    Vector<ArrayBuffer::OwnersOfWasmMemory, 1> m_wasmMemories;
    // The collector sees these, but not the frames of the native function or of a callback's thunk.
    std::atomic<JSFFICallback*> m_latestCallback { nullptr };
    // It can own the string that it has returned.
    JSFFICallback* m_callbackOfResult { nullptr };
    JSValue m_result;
    // For bytes in the collected heap, which a detached view lets go of.
    void* m_addressOfResult { nullptr };
    size_t m_capacityOfResult { 0 };
    BufferInUse m_resultInUse;
    RefPtr<ExecutableMemoryHandle> m_thunkOfOtherGroup;
    WhileBlocked m_whileBlocked { WhileBlocked::ChangeAnything };
    bool m_usesHeap { false };
    CallsOfThread* const m_calls { CallsOfThread::current() };
    StringArena* m_arena { nullptr };
};

} // namespace

void runCallbackOfBlockedCall(JSFFICallback& cell, const uint64_t* slots, const ScopedLambda<JSValue()>& callback)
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
        VM& vm = *VMGroup::currentVM();
        // A native function would not poll. With an exception pending, the callback is not called.
        BlockingScope::didCall(vm);
        if (call)
            call->releaseResultUnlessPassed(unsafeMakeSpan(slots, cell.signature().argumentCount()));
        if (call && &cell.vm() == &vm)
            return call->didRunCallback(&cell, callback());
        // No frame keeps the cell or its result alive. Those of another group can be gone as soon as the callback has returned.
        RefPtr thunk = cell.memoryOfThunk();
        callback();
        if (call)
            return call->didRunCallbackOfOtherGroup(WTF::move(thunk));
        vm.groupMember()->thunkOfLastCallbackOutsideFFICall = WTF::move(thunk);
    };
    if (isOnHelper)
        CallsOfThread::callBackOnThread(run);
    else
        BlockingScope::interrupt(run);
    CallWithThreads::s_blocked = call;
}

void callWithThreads(CallFrame* callFrame, const ScopedLambda<void()>& invoke, const ScopedLambda<void()>* didReturn)
{
    CallWithThreads call;
    for (unsigned i = 0; callFrame && i < callFrame->argumentCount(); ++i)
        call.willPass(Type::Pointer, callFrame->uncheckedArgument(i));
    call.run(Type::Void, invoke);
    BlockingScope::didCall(*VMGroup::currentVM());
    if (didReturn)
        (*didReturn)();
}

template<typename Call>
static ALWAYS_INLINE EncodedJSValue ffiCall(JSGlobalObject* globalObject, CallFrame* callFrame)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    auto* function = uncheckedDowncast<JSFFIFunction>(callFrame->jsCallee());
    Signature& signature = function->signature();
    FFIContext& context = globalObject->ffiContext();
    Call call;
    StringArena::Scope arenaScope(call.arena(context));

    unsigned argumentCount = signature.argumentCount();
    ASSERT(argumentCount <= Signature::maxArguments);
    uint64_t slots[Signature::maxArguments + 1];

    for (unsigned i = 0; i < argumentCount; ++i) {
        Type type = signature.argumentType(i);
        call.willPass(type, callFrame->argument(i));
        writeSlotFromJSValue(globalObject, context, type, callFrame->argument(i), slots[i], &call.arena(context));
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
    if constexpr (std::is_same_v<Call, CallWithThreads>)
        BlockingScope::didCall(vm);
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

JSC_DEFINE_JIT_OPERATION(operationFFICallWithThreads, void, (VM* vmPointer, JSCell* cell, uint64_t* slots))
{
    VM& vm = *vmPointer;
    CallFrame* callFrame = DECLARE_CALL_FRAME(vm);
    JITOperationPrologueCallFrameTracer tracer(vm, callFrame);
    auto scope = DECLARE_THROW_SCOPE(vm);

    auto* function = uncheckedDowncast<JSFFIFunction>(cell);
    auto thunk = function->signature().invokeThunk().taggedPtr<FFI::InvokeThunkFunction>();
    FFI::callWithThreads(nullptr, [thunk, target = function->target(), slots] {
        thunk(target, slots);
    });
    // It keeps its library loaded.
    ensureStillAliveHere(function);
    OPERATION_RETURN(scope);
}

} // namespace JSC


#endif // ENABLE(FFI)
