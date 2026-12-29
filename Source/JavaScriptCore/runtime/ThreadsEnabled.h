/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/JSExportMacros.h>
#include <JavaScriptCore/Options.h>
#include <functional>

// For what is called only if threadsEnabled(), so that the call costs its caller no registers.
#if COMPILER(CLANG) && (CPU(X86_64) || CPU(ARM64)) && !OS(WINDOWS)
#define JSC_THREADS_CALL __attribute__((preserve_most, noinline))
#else
#define JSC_THREADS_CALL NEVER_INLINE
#endif

namespace JSC {

class VM;

#if COMPILER(CLANG)
// A copy of the option. Only InitializeThreading.cpp sees it as a variable, so everywhere else one test stands for all the
// later ones of a function, across calls and stores. It must not be read before JSC::initialize().
extern JS_EXPORT_PRIVATE const bool g_threadsEnabled __asm__("g_jscThreadsEnabled");
#endif

// The one test by which code that runs finds out about useJSThreads. It is constant for the life of the process.
ALWAYS_INLINE bool threadsEnabled()
{
#if COMPILER(CLANG)
    ASSERT(g_threadsEnabled == g_jscConfig.options.useJSThreads);
    return g_threadsEnabled;
#else
    return Options::useJSThreads();
#endif
}

// For a hot function that is compiled once for each value. It takes the tests out of the function and of all that it inlines.
template<bool value>
ALWAYS_INLINE void assumeThreadsEnabledIs()
{
    ASSERT(threadsEnabled() == value);
#if COMPILER(CLANG)
    __builtin_assume(g_threadsEnabled == value);
#endif
}

template<typename Function, typename... Arguments>
NEVER_INLINE auto callCopyForThreads(Arguments... arguments)
{
    assumeThreadsEnabledIs<true>();
    return Function()(arguments...);
}

// Calls a lambda that captures nothing, compiled once for each value. The caller is left with one test. Pass references with std::ref().
template<typename Function, typename... Arguments>
ALWAYS_INLINE auto callWithCopyForThreads(Function function, Arguments... arguments)
{
    if (threadsEnabled()) [[unlikely]]
        return callCopyForThreads<Function>(arguments...);
    return function(arguments...);
}

#define JSC_CALL_WITH_COPY_FOR_THREADS(function, ...) \
    JSC::callWithCopyForThreads([](auto... arguments) ALWAYS_INLINE_LAMBDA { return function(arguments...); }, __VA_ARGS__)

#define JSC_CALL_MEMBER_WITH_COPY_FOR_THREADS(member, ...) \
    JSC::callWithCopyForThreads([](auto* self, auto... arguments) ALWAYS_INLINE_LAMBDA { return self->member(arguments...); }, this __VA_OPT__(,) __VA_ARGS__)

// JSC_DEFINE_HOST_FUNCTION for a short, hot function that has several tests or lockers. It is left with one test.
#define JSC_DEFINE_HOST_FUNCTION_WITH_COPY_FOR_THREADS(name, parameters) \
    static ALWAYS_INLINE JSC::EncodedJSValue name##Body parameters; \
    static NEVER_INLINE JSC::EncodedJSValue name##ForThreads(JSC::JSGlobalObject* globalObject, JSC::CallFrame* callFrame) \
    { \
        JSC::assumeThreadsEnabledIs<true>(); \
        return name##Body(globalObject, callFrame); \
    } \
    JSC_DEFINE_HOST_FUNCTION(name, (JSC::JSGlobalObject* globalObject, JSC::CallFrame* callFrame)) \
    { \
        if (JSC::threadsEnabled()) [[unlikely]] \
            return name##ForThreads(globalObject, callFrame); \
        return name##Body(globalObject, callFrame); \
    } \
    static ALWAYS_INLINE JSC::EncodedJSValue name##Body parameters

// See docs/ThreadsJIT.md.
ALWAYS_INLINE bool threadsUseJIT()
{
    return threadsEnabled() && Options::useJSThreadsJIT() && Options::useJIT();
}

// See docs/Exposure.md.
ALWAYS_INLINE bool tracksExposure()
{
    return threadsEnabled() && Options::useExposure();
}

// Whether there can be plans and code of the Baseline JIT, the DFG and the FTL.
ALWAYS_INLINE bool mayCompileJavaScript()
{
    return Options::useJIT() && (!threadsEnabled() || Options::useJSThreadsJIT());
}

// False with threads even if useJSThreadsJIT is on. What tests this then does as the interpreter does.
ALWAYS_INLINE bool usesJITForJavaScript()
{
    return Options::useJIT() && !threadsEnabled();
}

// Whether bytecode is made and linked for the handlers of LowLevelInterpreterAOT.asm, from which no JIT takes over.
ALWAYS_INLINE bool bytecodeStaysInInterpreter()
{
    return Options::runsCompiledImage() || (threadsEnabled() && !threadsUseJIT());
}

JS_EXPORT_PRIVATE JSC_THREADS_CALL PURE_FUNCTION VM& vmOfCurrentThreadSlow(VM&);

// The VM of the same VMGroup that the calling thread runs, or else the given one.
ALWAYS_INLINE VM& vmOfCurrentThread(VM& vm)
{
    if (threadsEnabled()) [[unlikely]]
        return vmOfCurrentThreadSlow(vm);
    return vm;
}

} // namespace JSC
