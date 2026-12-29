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


#include "JSCJSValue.h"
#include "OperationResult.h"
#include <wtf/ScopedLambda.h>

namespace JSC {

class CallFrame;
class JSFFICallback;
class JSGlobalObject;
class VM;

namespace FFI {

JSC_DECLARE_HOST_FUNCTION(ffiHostCall);

// For an embedder that has converted the arguments itself. The native function gets no JSValue.
// didReturn runs with heap access, also if an exception is pending. The arguments are still pinned, and the bytes of the last callback's result are good until it polls.
JS_EXPORT_PRIVATE void callWithThreads(CallFrame*, const ScopedLambda<void()>& invoke, const ScopedLambda<void()>* didReturn = nullptr);

// Other threads can collect, detach and resize during a native call. "Buffers" in docs/Threads.md says what this keeps, and for how long.
void runCallbackOfBlockedCall(JSFFICallback&, const uint64_t* slots, const ScopedLambda<JSValue()>& callback);

} // namespace FFI

JSC_DECLARE_JIT_OPERATION(operationFFICallSlowPath, EncodedJSValue, (JSGlobalObject*, CallFrame*));
// No slot may point to what an argument owns.
JSC_DECLARE_JIT_OPERATION(operationFFICallWithThreads, void, (VM*, JSCell* function, uint64_t* slots));

} // namespace JSC


#endif // USE(BUN_JSC_ADDITIONS)
