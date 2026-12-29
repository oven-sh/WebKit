/*
 * Copyright (C) 2016-2024 Apple Inc. All rights reserved.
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

#include <wtf/Platform.h>

#if ENABLE(SAMPLING_PROFILER)

#include "CallFrame.h"
#include "CodeBlockHash.h"
#include "JITCode.h"
#include "MachineStackMarker.h"
#include "NativeCallee.h"
#include "PCToCodeOriginMap.h"
#include "WasmCompilationMode.h"
#include "WasmIndexOrName.h"
#include <wtf/Atomics.h>
#include <wtf/Box.h>
#include <wtf/HashSet.h>
#include <wtf/Lock.h>
#include <wtf/Stopwatch.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/Vector.h>

#if ENABLE(AOT)
#include "AOTTraceFrame.h"
#endif

namespace JSC {

class VM;
class ExecutableBase;

class SamplingProfiler : public ThreadSafeRefCounted<SamplingProfiler> {
    WTF_MAKE_TZONE_ALLOCATED(SamplingProfiler);
public:

    struct UnprocessedStackFrame {
        UnprocessedStackFrame(CodeBlock* codeBlock, CalleeBits callee, CallSiteIndex callSiteIndex)
            : unverifiedCallee(callee)
            , verifiedCodeBlock(codeBlock)
            , callSiteIndex(callSiteIndex)
        { }

        UnprocessedStackFrame(const void* pc)
            : cCodePC(pc)
        { }

        UnprocessedStackFrame() = default;

        const void* cCodePC { nullptr };
        CalleeBits unverifiedCallee;
        CodeBlock* verifiedCodeBlock { nullptr };
#if ENABLE(AOT)
        AOT::CompiledFunctionID compiledCode;
        uint32_t compiledCodeOffset { 0 };
#endif
        CallSiteIndex callSiteIndex;
        NativeCallee::Category nativeCalleeCategory { NativeCallee::Category::InlineCache };
#if ENABLE(WEBASSEMBLY)
        std::optional<Wasm::IndexOrName> wasmIndexOrName;
        JSCell* unverifiedWasmInstance { nullptr };
#endif
        std::optional<Wasm::CompilationMode> wasmCompilationMode;
#if ENABLE(CODE_GENERATION)
        Box<PCToCodeOriginMap> wasmPCMap;
#endif
    };

    enum class FrameType { 
        Executable,
        Wasm,
        Host,
        RegExp,
        C,
        Unknown,
    };

    struct StackFrame {
        StackFrame(ExecutableBase* executable)
            : frameType(FrameType::Executable)
            , executable(executable)
        { }

        StackFrame()
        { }

        FrameType frameType { FrameType::Unknown };
        const void* cCodePC { nullptr };
        ExecutableBase* executable { nullptr };
#if ENABLE(AOT)
        AOT::TraceFrame compiledFrame { };
        AOT::Typed::ModuleID compiledSiteModule;
        bool isCompiledFrame() const { return !!compiledFrame.function; }
        AOT::Typed::ModuleID compiledModule() const;
#else
        static constexpr bool isCompiledFrame() { return false; }
#endif
        static constexpr SourceID firstCompiledCodeSourceID = 1 << 30;
        JSObject* callee { nullptr };
        RegExp* regExp { nullptr };
#if ENABLE(WEBASSEMBLY)
        std::optional<Wasm::IndexOrName> wasmIndexOrName;
#endif
        std::optional<Wasm::CompilationMode> wasmCompilationMode;
        BytecodeIndex wasmOffset;

        struct CodeLocation {
            bool hasCodeBlockHash() const
            {
                return codeBlockHash.isSet();
            }

            bool hasBytecodeIndex() const
            {
                return !!bytecodeIndex;
            }

            bool hasExpressionInfo() const
            {
                return lineColumn.line != std::numeric_limits<unsigned>::max()
                    && lineColumn.column != std::numeric_limits<unsigned>::max();
            }

            // These attempt to be expression-level line and column number.
            LineColumn lineColumn { std::numeric_limits<unsigned>::max(), std::numeric_limits<unsigned>::max() };
            BytecodeIndex bytecodeIndex;
            CodeBlockHash codeBlockHash;
            JITType jitType { JITType::None };
            bool isRegExp { false };
        };

        CodeLocation semanticLocation;
        std::optional<std::pair<CodeLocation, CodeBlock*>> machineLocation; // This is non-null if we were inlined. It represents the machine frame we were inlined into.

        bool hasExpressionInfo() const { return semanticLocation.hasExpressionInfo(); }
        unsigned lineNumber() const
        {
            ASSERT(hasExpressionInfo());
            return semanticLocation.lineColumn.line;
        }
        unsigned columnNumber() const
        {
            ASSERT(hasExpressionInfo());
            return semanticLocation.lineColumn.column;
        }

        // These are function-level data.
        String nameFromCallee(VM&);
        JS_EXPORT_PRIVATE String displayName(VM&);
        int functionStartLine();
        unsigned functionStartColumn();
        std::tuple<SourceProvider*, SourceID> sourceProviderAndID();
        JS_EXPORT_PRIVATE String url();
    };

    struct UnprocessedStackTrace {
        void* topPC;
        RegExp* regExp;
        Vector<UnprocessedStackFrame> frames;
        bool wasWalked { true };
        CalleeBits outermostCallee { }; // If it was walked to the end.
    };

    // The profilers that take a sample at the same time keep it once.
    struct SharedStackTrace : public ThreadSafeRefCounted<SharedStackTrace> {
        WTF_MAKE_STRUCT_TZONE_ALLOCATED_EXPORT(SharedStackTrace, JS_EXPORT_PRIVATE);

        explicit SharedStackTrace(UnprocessedStackTrace&& unprocessed)
            : unprocessed(WTF::move(unprocessed))
        { }

        bool endsWithFrameThatLedHere { false };
        std::optional<UnprocessedStackTrace> unprocessed;
        Vector<StackFrame> frames;
    };

    struct StackTrace {
        MonotonicTime timestamp;
        Seconds stopwatchTimestamp;
        std::span<StackFrame> frames;
        Ref<SharedStackTrace> ownerOfFrames;

        // Of VM::outermostCallee, if no frame is of it, of JavaScript or of WebAssembly, as after a tail call. For those who hide what is left.
        StackFrame* frameThatLedHere() const { return ownerOfFrames->endsWithFrameThatLedHere ? &ownerOfFrames->frames.last() : nullptr; }
    };

    enum class ThreadState : uint8_t {
        Idle, // No JavaScript is on the stack, and VM::isIdle(). A wait beneath a JavaScript frame still belongs to that frame.
        Program, // No JavaScript is on the stack.
        GarbageCollector,
    };

    // Consecutive samples that have no stack trace and found the thread in the same state.
    struct SamplesWithoutFrames {
        ThreadState state;
        MonotonicTime first;
        MonotonicTime last;
        size_t count;
    };

    // Both are in the order of their timestamps. No stack trace was taken between the first and the last sample of a run.
    struct Samples {
        Vector<StackTrace> stackTraces;
        Vector<SamplesWithoutFrames> withoutFrames;
        // Of the first for which a Vector had no room. The profiler takes none from then on, until these are released.
        std::optional<MonotonicTime> timestampOfDroppedSample;
    };

    SamplingProfiler(VM&, Ref<Stopwatch>&&);
    JS_EXPORT_PRIVATE ~SamplingProfiler();
    // For good. What has not been released is dropped. The first call needs the API lock and heap access.
    // The last profiler of a VM waits for their thread to end.
    JS_EXPORT_PRIVATE void shutdown() WTF_EXCLUDES_LOCK(m_lock);
    template<typename Visitor> void visit(Visitor&) WTF_REQUIRES_LOCK(m_lock);
    // The cells of the samples may lead back to it, so they are only kept for as long as something else keeps it.
    void setOwner(JSCell* owner) WTF_REQUIRES_LOCK(m_lock)
    {
        m_owner = owner;
        m_wasGivenOwner = true;
    }
    bool wasGivenOwner() const WTF_REQUIRES_LOCK(m_lock) { return m_wasGivenOwner; }
    void pauseAndClearDataIfOwnerIsDead() WTF_REQUIRES_LOCK(m_lock);
    // It is the same for all the profilers of a VM.
    Lock& getLock() LIFETIME_BOUND WTF_RETURNS_LOCK(m_lock) { return m_lock; }
    JS_EXPORT_PRIVATE void setTimingInterval(Seconds) WTF_EXCLUDES_LOCK(m_lock);
    // A deeper stack loses its outermost frames. A function that was inlined does not count.
    static constexpr size_t unlimitedStackDepth = std::numeric_limits<size_t>::max();
    JS_EXPORT_PRIVATE void setMaximumStackDepth(size_t) WTF_REQUIRES_LOCK(m_lock);
    // With this, every tick of the timer leaves either a stack trace or a sample without frames, unless this profiler is full or is writing
    // a report. If JavaScript has returned by the time the thread is suspended, or its stack cannot be walked, the stack trace is cut
    // down to its outermost frame. None is left if that one is hidden, or is no function's and the collector has stopped the world.
    void setRecordsSamplesWithoutFrames(bool records) WTF_REQUIRES_LOCK(m_lock)
    {
        if (std::exchange(m_recordsSamplesWithoutFrames, records) != records)
            m_canExtendLastSamplesWithoutFrames = false;
    }
    JS_EXPORT_PRIVATE void start();
    void startWithLock() WTF_REQUIRES_LOCK(m_lock);
    Vector<StackTrace> releaseStackTraces() WTF_REQUIRES_LOCK(m_lock);
    JS_EXPORT_PRIVATE Samples releaseSamples() WTF_REQUIRES_LOCK(m_lock);
    JS_EXPORT_PRIVATE Ref<JSON::Value> stackTracesAsJSON();
    JS_EXPORT_PRIVATE void noticeCurrentThreadAsJSCExecutionThread();
    void noticeCurrentThreadAsJSCExecutionThreadWithLock() WTF_REQUIRES_LOCK(m_lock);
    void processUnverifiedStackTraces() WTF_REQUIRES_LOCK(m_lock);
    void setStopWatch(Ref<Stopwatch>&& stopwatch) WTF_REQUIRES_LOCK(m_lock) { m_stopwatch = WTF::move(stopwatch); }
    JS_EXPORT_PRIVATE void pause() WTF_REQUIRES_LOCK(m_lock);
    void clearData() WTF_REQUIRES_LOCK(m_lock);

    // For the frame on top of a suspended thread. The frame itself has the offset of the last bytecode to make a call.
    JS_EXPORT_PRIVATE static std::optional<size_t> findBytecodeOffsetInRegisters(CodeBlock*, const PlatformRegisters&, void* pc, bool frameIsLLInt);
    // A slow path of the interpreter stores that in topCallFrame behind its prologue.
    JS_EXPORT_PRIVATE static CallFrame* findCallerOfSlowPathBeingEntered(VM&, const StackBounds&, EntryFrame*, const PlatformRegisters&, const AbstractLocker& codeBlockSetLocker);

    // Used for debugging in the JSC shell/DRT.
    void registerForReportAtExit();
    void reportDataToOptionFile();
    JS_EXPORT_PRIVATE void reportTopFunctions();
    JS_EXPORT_PRIVATE void reportTopFunctions(PrintStream&);
    JS_EXPORT_PRIVATE void reportTopBytecodes();
    JS_EXPORT_PRIVATE void reportTopBytecodes(PrintStream&);
    // Of the same samples.
    JS_EXPORT_PRIVATE void reportTopFunctionsAndBytecodes(PrintStream&);

    NODELETE JS_EXPORT_PRIVATE Thread* thread() const;

private:
    class Report;
    class Sampler;

    template<typename T> bool appendIfThereIsRoom(Vector<T>&, T&&, MonotonicTime) WTF_REQUIRES_LOCK(m_lock);
    void appendStackTrace(MonotonicTime, SharedStackTrace&) WTF_REQUIRES_LOCK(m_lock);
    void appendSampleWithoutFrames(MonotonicTime, ThreadState) WTF_REQUIRES_LOCK(m_lock);
    void reportTopFunctions(PrintStream&, Report&);
    void reportTopBytecodes(PrintStream&, Report&);

    const Ref<Sampler> m_sampler;
    Lock& m_lock;
    bool m_isRunning WTF_GUARDED_BY_LOCK(m_lock) { false };
    bool m_hasJustStarted WTF_GUARDED_BY_LOCK(m_lock) { false };
    bool m_isShutDown WTF_GUARDED_BY_LOCK(m_lock) { false };
    bool m_isWritingReport WTF_GUARDED_BY_LOCK(m_lock) { false };
    bool m_recordsSamplesWithoutFrames WTF_GUARDED_BY_LOCK(m_lock) { false };
    bool m_canExtendLastSamplesWithoutFrames WTF_GUARDED_BY_LOCK(m_lock) { false };
    bool m_wasGivenOwner WTF_GUARDED_BY_LOCK(m_lock) { false };
    bool m_needsReportAtExit { false };
    VM& m_vm;
    Ref<Stopwatch> m_stopwatch WTF_GUARDED_BY_LOCK(m_lock);
    Vector<StackTrace> m_stackTraces WTF_GUARDED_BY_LOCK(m_lock);
    size_t m_numberOfVerifiedStackTraces WTF_GUARDED_BY_LOCK(m_lock) { 0 };
    Vector<SamplesWithoutFrames> m_samplesWithoutFrames WTF_GUARDED_BY_LOCK(m_lock);
    std::optional<MonotonicTime> m_timestampOfDroppedSample WTF_GUARDED_BY_LOCK(m_lock);
    Seconds m_timingInterval WTF_GUARDED_BY_LOCK(m_lock);
    MonotonicTime m_nextSampleTime WTF_GUARDED_BY_LOCK(m_lock);
    Seconds m_stopwatchTimestamp WTF_GUARDED_BY_LOCK(m_lock); // Of the sample that is being taken.
    size_t m_maximumStackDepth WTF_GUARDED_BY_LOCK(m_lock);
    HashSet<JSCell*> m_liveCellPointers WTF_GUARDED_BY_LOCK(m_lock);
    JSCell* m_owner WTF_GUARDED_BY_LOCK(m_lock) { nullptr };
};

} // namespace JSC

namespace WTF {

void printInternal(PrintStream&, JSC::SamplingProfiler::FrameType);

} // namespace WTF

#endif // ENABLE(SAMPLING_PROFILER)
