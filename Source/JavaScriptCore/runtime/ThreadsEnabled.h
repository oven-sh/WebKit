/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <JavaScriptCore/JSExportMacros.h>
#include <JavaScriptCore/Options.h>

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

// Whether JavaScript is entered through generated thunks. They have the address of one VM in them.
ALWAYS_INLINE bool usesJITForJavaScript()
{
    return Options::useJIT() && !threadsEnabled();
}

// Whether bytecode is made and linked for the handlers of LowLevelInterpreterAOT.asm, from which no JIT takes over.
ALWAYS_INLINE bool bytecodeStaysInInterpreter()
{
    return Options::runsCompiledImage() || threadsEnabled();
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
