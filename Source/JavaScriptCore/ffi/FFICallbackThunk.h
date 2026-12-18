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

#pragma once

#if USE(BUN_JSC_ADDITIONS)

#include "JITOperationValidation.h"
#include "JSCJSValue.h"
#include "JSCPtrTag.h"
#include "MacroAssemblerCodeRef.h"
#include "OperationResult.h"
#include "VM.h"
#include <span>
#include <wtf/StackTrace.h>

#if ENABLE(CODE_GENERATION) && !ENABLE(JIT_CAGE) && (CPU(X86_64) || CPU(ARM64))
#define FFI_CALLBACK_THUNK_SUPPORTED 1
#else
#define FFI_CALLBACK_THUNK_SUPPORTED 0
#endif

namespace JSC {

class JSFFICallback;
class VM;

namespace FFI {

class Signature;

// Runs in the call of the native caller and on its thread, whichever that is. A slot for each argument, and the zeroed slot of the result.
using EmbedderDispatch = void (*)(void* context, std::span<uint64_t> slots);

// A C function that belongs to no VM and stays for as long as the process. Null: there is no code for it.
JS_EXPORT_PRIVATE void* tryCreatePermanentCallbackEntry(Ref<Signature>&&, EmbedderDispatch, void* context);

struct PermanentCallbackEntry;

// For whoever calls script from a native callee, whose caller has yet to check for an exception.
class CallbackEntryScope {
    WTF_MAKE_NONCOPYABLE(CallbackEntryScope);
public:
    explicit CallbackEntryScope(VM& vm)
        : m_vm(vm)
    {
        ++m_vm.m_ffiCallbackDepth;
#if ENABLE(EXCEPTION_SCOPE_VERIFICATION)
        m_savedNeedExceptionCheck = m_vm.m_needExceptionCheck;
        if (m_savedNeedExceptionCheck) {
            m_savedThrowPointRecursionDepth = m_vm.m_simulatedThrowPointRecursionDepth;
            m_savedThrowPointLocation = m_vm.m_simulatedThrowPointLocation;
            m_savedNativeStackTraceOfLastSimulatedThrow = WTF::move(m_vm.m_nativeStackTraceOfLastSimulatedThrow);
            m_vm.m_needExceptionCheck = false;
        }
#endif
    }

    ~CallbackEntryScope()
    {
        --m_vm.m_ffiCallbackDepth;
#if ENABLE(EXCEPTION_SCOPE_VERIFICATION)
        if (m_vm.m_needExceptionCheck || !m_savedNeedExceptionCheck)
            return;
        m_vm.m_needExceptionCheck = true;
        m_vm.m_simulatedThrowPointRecursionDepth = m_savedThrowPointRecursionDepth;
        m_vm.m_simulatedThrowPointLocation = m_savedThrowPointLocation;
        m_vm.m_nativeStackTraceOfLastSimulatedThrow = WTF::move(m_savedNativeStackTraceOfLastSimulatedThrow);
#endif
    }

    // Whether a native callee is below the script that runs.
    static bool isActive(const VM& vm) { return vm.m_ffiCallbackDepth; }

private:
    VM& m_vm;
#if ENABLE(EXCEPTION_SCOPE_VERIFICATION)
    bool m_savedNeedExceptionCheck { false };
    unsigned m_savedThrowPointRecursionDepth { 0 };
    ExceptionEventLocation m_savedThrowPointLocation;
    std::unique_ptr<StackTrace> m_savedNativeStackTraceOfLastSimulatedThrow;
#endif
};

#if FFI_CALLBACK_THUNK_SUPPORTED
MacroAssemblerCodeRef<JITThunkPtrTag> generateCallbackThunk(VM&, JSFFICallback&);
#endif // FFI_CALLBACK_THUNK_SUPPORTED

} // namespace FFI

#if FFI_CALLBACK_THUNK_SUPPORTED
JSC_DECLARE_JIT_OPERATION(ffiCallbackDispatch, EncodedJSValue, (JSFFICallback*, uint64_t*));
JSC_DECLARE_JIT_OPERATION(ffiCallbackDispatchThreadsafe, EncodedJSValue, (JSFFICallback*, uint64_t*));
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(ffiCallbackDispatchToEmbedder, void, (FFI::PermanentCallbackEntry*, uint64_t*));
#endif // FFI_CALLBACK_THUNK_SUPPORTED

} // namespace JSC

#endif // USE(BUN_JSC_ADDITIONS)
