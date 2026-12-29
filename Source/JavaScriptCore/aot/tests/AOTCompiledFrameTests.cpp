/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"

#if ENABLE(AOT)

#include "AOTCallSiteCache.h"
#include "AOTCompiledCaller.h"
#include "AOTCompiledFrame.h"
#include "AOTDriver.h"
#include "AOTLoadedProgramTestSupport.h"
#include "AOTModuleHost.h"
#include "AOTNativeTest.h"
#include "AOTRealmTestSupport.h"
#include "AOTRuntimeHooks.h"
#include "AOTShellProcess.h"
#include "AOTShellProgramTestSupport.h"
#include "AOTShownFrameFilter.h"
#include "AOTTemporaryFile.h"
#include "AOTTestHarness.h"
#include "AOTThreads.h"
#include "AOTVector.h"
#include "APICast.h"
#include "BytecodeStructs.h"
#include "CodeBlock.h"
#include "CodeBlockSet.h"
#include "Completion.h"
#include "ConstructData.h"
#include "DeferGCInlines.h"
#include "ExecutableAllocator.h"
#include "FunctionCodeBlock.h"
#include "InjectedScriptHost.h"
#include "InjectedScriptManager.h"
#include "InspectorBackendDispatcher.h"
#include "InspectorFrontendRouter.h"
#include "InspectorScriptProfilerAgent.h"
#include "JSCInlines.h"
#include "JSGlobalObjectInspectorController.h"
#include "JSNativeStdFunction.h"
#include "JSObjectRef.h"
#include "LLIntData.h"
#include "LLIntEntrypoint.h"
#include "LLIntPCRanges.h"
#include "MachineContext.h"
#include "ObjectConstructor.h"
#include "SamplingProfiler.h"
#include "StackAlignment.h"
#include "VMEntryRecord.h"
#include "VMTrapsInlines.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <optional>
#include <ranges>
#include <stdlib.h>
#include <wtf/DataLog.h>
#include <wtf/HexNumber.h>
#include <wtf/MathExtras.h>
#include <wtf/PageBlock.h>
#include <wtf/ParkingLot.h>
#include <wtf/SetForScope.h>
#include <wtf/UnalignedAccess.h>
#include <wtf/WeakRandom.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringBuilder.h>
#include <wtf/threads/BinarySemaphore.h>

#if OS(LINUX)
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
#elif OS(WINDOWS)
#include <windows.h>
#endif

#define AOT_TESTS_CAN_STEP (ENABLE(SAMPLING_PROFILER) && (OS(LINUX) || (OS(WINDOWS) && CPU(X86_64) && !ASAN_ENABLED)))

namespace JSC { namespace AOT {

static constexpr ASCIILiteral programText = R"IR(module m0 path="/main.js" displayPath="main.js" body=f0
entry module=m0
function f0 name="main" kind=Module results=[{type=anything}] {
    v0 = Builtin builtin=GlobalThis
    v1 = PropGet v0 key="registry" [isFreeName]
    v2 = NewClosure function=f1
    PropSet v1, v2 key="outerRead"
    v4 = NewClosure function=f3
    PropSet v1, v4 key="outerHost"
    v6 = NewClosure function=f5
    PropSet v1, v6 key="callsBack"
    v8 = NewClosure function=f6
    PropSet v1, v8 key="toJSON"
    v10 = NewClosure function=f7
    PropSet v1, v10 key="callsClosure"
    v12 = NewClosure function=f8
    PropSet v1, v12 key="tailCaller"
    v14 = NewClosure function=f9
    PropSet v1, v14 key="outerOfInlinedTail"
    v16 = NewClosure function=f11
    PropSet v1, v16 key="outerOfInlinedMethodTail"
    v18 = NewClosure function=f13
    PropSet v1, v18 key="outerOfInlinedDirectTail"
    v20 = NewClosure function=f14
    PropSet v1, v20 key="tailCallerOfBuiltin"
    v22 = NewClosure function=f15
    PropSet v1, v22 key="callerOfBuiltin"
    Return
}
function f1 name="outerRead" parameters=[{type=anything}] results=[{type=anything}] {
    v1 = CallDirect v0 function=f2 @10
    Return v1
}
function f2 name="innerRead" parameters=[{type=anything}] results=[{type=anything}] {
    v1 = PropGet v0 key="missing" @30
    Return v1
}
function f3 name="outerHost" parameters=[{type=anything}, {type=anything}] results=[{type=anything}] {
    v2 = CallDirect v0, v1 function=f4 @40
    Return v2
}
function f4 name="innerHost" parameters=[{type=anything}, {type=anything}] results=[{type=anything}] {
    v2 = Call v0, -, v1 @50
    Return v2
}
function f5 name="callsBack" parameters=[{type=anything}] results=[{type=anything}] {
    v1 = Call v0 @60
    Return v1
}
function f6 name="toJSON" results=[{type=anything}] {
    v0 = Builtin builtin=GlobalThis
    v1 = PropGet v0 key="leaf" [isFreeName]
    v2 = Call v1 @70
    Return v2
}
function f7 name="callsClosure" parameters=[{type=anything}, {type=anything}, {type=anything}] results=[{type=anything}] {
    v3 = Call v0, -, v1, v2 @80
    Return v3
}
function f8 name="tailCaller" parameters=[{type=anything}, {type=anything}] results=[{type=anything}] {
    v2 = Call v0, -, v1 @90
    ReturnCall v2
}
function f9 name="outerOfInlinedTail" parameters=[{type=anything}, {type=anything}] results=[{type=anything}] {
    v2 = CallDirect v0, v1 function=f8 @100
    Return v2
}
function f10 name="tailCallerOfMethod" parameters=[{type=anything}, {type=anything}] results=[{type=anything}] {
    v2 = PropGet v0 key="run" @110
    v3 = Call v2, v0, v1 calleeKey="run" @112
    ReturnCall v3
}
function f11 name="outerOfInlinedMethodTail" parameters=[{type=anything}, {type=anything}] results=[{type=anything}] {
    v2 = CallDirect v0, v1 function=f10 @120
    Return v2
}
function f12 name="tailCallerOfKnownFunction" parameters=[{type=anything}] results=[{type=anything}] {
    v1 = CallDirect v0 function=f2 @130
    ReturnCall v1
}
function f13 name="outerOfInlinedDirectTail" parameters=[{type=anything}] results=[{type=anything}] {
    v1 = CallDirect v0 function=f12 @140
    Return v1
}
function f14 name="tailCallerOfBuiltin" parameters=[{type=anything}] results=[{type=anything}] {
    v1 = Builtin builtin=BigInt
    v2 = Call v1, -, v0 @150
    ReturnCall v2
}
function f15 name="callerOfBuiltin" parameters=[{type=anything}] results=[{type=anything}] {
    v1 = Builtin builtin=BigInt
    v2 = Call v1, -, v0 @160
    Return v2
}
)IR"_s;

static constexpr ASCIILiteral scriptStart = R"js(
globalThis.registry = { };
function names(stack) {
    let result = "";
    let text = String(stack);
    for (let start = 0; start <= text.length;) {
        let end = text.indexOf("\n", start);
        if (end < 0)
            end = text.length;
        let line = text.substring(start, end);
        let at = line.indexOf("@");
        let name = at < 0 ? line : line.substring(0, at);
        result += (start ? " < " : "") + name;
        if (name === "driver")
            break;
        start = end + 1;
    }
    return result;
}
function driver(run) {
    try {
        return "returned " + run();
    } catch (error) {
        return error.constructor.name + ": " + names(error.stack);
    }
}
globalThis.leaf = function leaf() { return names(new Error().stack); };
)js"_s;

static String runInShell(ASCIILiteral way, ASCIILiteral referencesWord, ASCIILiteral statements)
{
    std::unique_ptr<CompileOutput> output;
    runOnBuildThread([&] {
        output = compileForShellOnThisThread(programText, { referencesWord }, way);
    });
    std::span<const uint32_t> entryModules = output->records<uint32_t>(Wire::ResultSection::EntryModuleIds);
    AOT_TEST_CHECK(entryModules.size() == 1);

    TemporaryFile image(".image"_s, output->section(Wire::ResultSection::Image));
    Vector<String> arguments {
        makeString("--aotImagePath="_s, image.path()),
        String("-e"_s),
        makeString(scriptStart, "runCompiledEntryPoint("_s, entryModules[0], ").then(() => {"_s, statements, "}).catch(error => print(\"the script threw \" + error));"_s),
    };
    String shell = shellPath();
    ChildProcessResult result = ChildProcessLauncher(String(shell), { }).run(arguments.span());
    if (!result.exitedWith(EXIT_SUCCESS))
        dataLogLn(shell, " ", result.description(), "\n", result.output);
    AOT_TEST_CHECK(result.exitedWith(EXIT_SUCCESS));
    return makeStringByReplacingAll(result.output, "\r\n"_s, "\n"_s);
}

static void checkShellOutput(ASCIILiteral statements, ASCIILiteral expectedOutput)
{
    for (ASCIILiteral way : waysToCompilePrograms) {
        for (ASCIILiteral referencesWord : { "references=wide"_s, "references=narrow"_s }) {
            String output = runInShell(way, referencesWord, statements);
            if (output != expectedOutput)
                dataLog("with ", way, " ", referencesWord, " the shell printed\n", output, "expected\n", expectedOutput);
            AOT_TEST_CHECK(output == expectedOutput);
        }
    }
}

static void testTraceTakenInAnOperation()
{
    checkShellOutput(R"js(
    print(driver(function run() { return registry.outerRead(undefined); }));
    print(driver(function run() { return registry.outerRead(null); }));
    print(driver(function run() { return registry.outerRead({ missing: "found" }); }));
)js"_s, R"(TypeError: innerRead < outerRead < run < driver
TypeError: innerRead < outerRead < run < driver
returned found
)"_s);
}

static void testTraceTakenInAHostFunction()
{
    checkShellOutput(R"js(
    let holder = { };
    print(driver(function run() { return registry.outerHost(Error.captureStackTrace, holder); }));
    print(names(holder.stack));
    print(driver(function run() { return registry.outerHost(BigInt, 1.5); }));
)js"_s, R"(returned undefined
innerHost < outerHost < run < driver
RangeError: BigInt < innerHost < outerHost < run < driver
)"_s);
}

static void testTraceTakenInInterpretedCode()
{
    checkShellOutput(R"js(
    print(driver(function run() { return registry.callsBack(leaf); }));
    print(driver(function run() { return registry.callsBack(function thrower() { throw new Error("thrown"); }); }));
)js"_s, R"(returned leaf < callsBack < run < driver
Error: thrower < callsBack < run < driver
)"_s);
}

static void testTraceAcrossTwoEntryFrames()
{
    checkShellOutput(R"js(
    print(driver(function run() {
        return registry.callsBack(function viaHost() { return JSON.parse(JSON.stringify({ toJSON: registry.toJSON })); });
    }));
    print(driver(function run() {
        return registry.callsBack(function viaHost() { return JSON.stringify({ toJSON() { return registry.outerRead(undefined); } }); });
    }));
)js"_s, R"(returned leaf < toJSON < stringify < viaHost < callsBack < run < driver
TypeError: innerRead < outerRead < toJSON < stringify < viaHost < callsBack < run < driver
)"_s);
}

static void testTailCallThatThrowsBeforeTheCalleeIsEntered()
{
    checkShellOutput(R"js(
    print(driver(function run() { return registry.callsClosure(registry.tailCaller, undefined, 1); }));
    print(driver(function run() { return registry.callsClosure(registry.tailCaller, 5, 1); }));
    print(driver(function run() { return registry.callsClosure(registry.tailCaller, { }, 1); }));
    print(driver(function run() { return registry.tailCaller(undefined, 1); }));
    print(driver(function run() { return registry.tailCaller({ }, 1); }));
)js"_s, R"(TypeError: tailCaller < callsClosure < run < driver
TypeError: tailCaller < callsClosure < run < driver
TypeError: tailCaller < callsClosure < run < driver
TypeError: tailCaller < run < driver
TypeError: tailCaller < run < driver
)"_s);
}

static void testTailCallThatThrowsInsideItsCallee()
{
    checkShellOutput(R"js(
    print(driver(function run() { return registry.callsClosure(registry.tailCaller, BigInt, 1.5); }));
    print(driver(function run() { return registry.tailCaller(BigInt, 1.5); }));
    print(driver(function run() { return registry.callsClosure(registry.tailCaller, leaf, 1); }));
    print(driver(function run() { return registry.callsClosure(registry.tailCaller, registry.outerRead, undefined); }));
)js"_s, R"(RangeError: BigInt < callsClosure < run < driver
RangeError: BigInt < run < driver
returned leaf < callsClosure < run < driver
TypeError: innerRead < outerRead < callsClosure < run < driver
)"_s);
}

static void testInlinedTailCallThatThrowsBeforeTheCalleeIsEntered()
{
    checkShellOutput(R"js(
    print(driver(function run() { return registry.outerOfInlinedTail(undefined, 1); }));
    print(driver(function run() { return registry.outerOfInlinedTail(5, 1); }));
    print(driver(function run() { return registry.outerOfInlinedTail({ }, 1); }));
)js"_s, R"(TypeError: tailCaller < outerOfInlinedTail < run < driver
TypeError: tailCaller < outerOfInlinedTail < run < driver
TypeError: tailCaller < outerOfInlinedTail < run < driver
)"_s);
}

static void testInlinedTailCallThatThrowsInsideItsCallee()
{
    checkShellOutput(R"js(
    print(driver(function run() { return registry.outerOfInlinedTail(BigInt, 1.5); }));
    print(driver(function run() { return registry.outerOfInlinedTail(leaf, 1); }));
    print(driver(function run() { return registry.outerOfInlinedTail(registry.outerRead, undefined); }));
)js"_s, R"(RangeError: BigInt < outerOfInlinedTail < run < driver
returned leaf < outerOfInlinedTail < run < driver
TypeError: innerRead < outerRead < outerOfInlinedTail < run < driver
)"_s);
}

static void testInlinedTailCallOfAMethodAndOfAKnownFunction()
{
    checkShellOutput(R"js(
    print(driver(function run() { return registry.outerOfInlinedMethodTail({ run: leaf }, 1); }));
    print(driver(function run() { return registry.outerOfInlinedMethodTail({ run: BigInt }, 1.5); }));
    print(driver(function run() { return registry.outerOfInlinedMethodTail({ }, 1); }));
    print(driver(function run() { return registry.outerOfInlinedDirectTail(undefined); }));
)js"_s, R"(returned leaf < outerOfInlinedMethodTail < run < driver
RangeError: BigInt < outerOfInlinedMethodTail < run < driver
TypeError: tailCallerOfMethod < outerOfInlinedMethodTail < run < driver
TypeError: innerRead < outerOfInlinedDirectTail < run < driver
)"_s);
}

static void testTailCallOfABuiltinThatThrows()
{
    checkShellOutput(R"js(
    print(driver(function run() { return registry.tailCallerOfBuiltin(1.5); }));
    print(driver(function run() { return registry.callerOfBuiltin(1.5); }));
    print(driver(function run() { return registry.callsClosure(registry.tailCallerOfBuiltin, 1.5); }));
)js"_s, R"(RangeError: BigInt < run < driver
RangeError: BigInt < callerOfBuiltin < run < driver
RangeError: BigInt < callsClosure < run < driver
)"_s);
}

static void testNoFrameIsCompiledWithoutAnImage()
{
    Realms realms;
    VM& vm = realms.vm();
    AOT_TEST_CHECK(!vm.hasCompiledCode());
    CallerFrameAndPC record { nullptr, nullptr };
    auto* frame = reinterpret_cast<CallFrame*>(&record);
    AOT_TEST_CHECK(!isOperationFrameRecord(vm, nullptr) && !isOperationFrameRecord(vm, frame));
    AOT_TEST_CHECK(!isTopFrameCompiled(vm));
    AOT_TEST_CHECK(!CompiledFrameIterator::tryCreateAtTop(vm));
    AOT_TEST_CHECK(!CompiledFrameIterator::tryCreate(vm, nullptr, nullptr, nullptr));
    AOT_TEST_CHECK(!CompiledFrameIterator::tryCreate(vm, frame, &record, nullptr));
}

#if ENABLE(SAMPLING_PROFILER)
static bool someThreadWaitsForLock(VM& vm)
{
    bool waits = false;
    ParkingLot::forEach([&](uintptr_t, const void* address) {
        waits |= std::bit_cast<uintptr_t>(address) - std::bit_cast<uintptr_t>(&vm.apiLock()) < sizeof(JSLock);
    });
    return waits;
}

static void testInspectorTakesTheLockToStartSampling()
{
    Realms realms;
    VM& vm = realms.vm();
    auto environment = makeUniqueRef<Inspector::JSGlobalObjectInspectorController>(*realms.plain());
    auto injectedScriptManager = makeUniqueRef<Inspector::InjectedScriptManager>(environment.get(), Inspector::InjectedScriptHost::create());
    Ref frontendRouter = Inspector::FrontendRouter::create();
    Ref backendDispatcher = Inspector::BackendDispatcher::create(frontendRouter.copyRef());
    Inspector::AgentContext context { environment.get(), injectedScriptManager.get(), frontendRouter.get(), backendDispatcher.get() };
    auto agent = makeUniqueRef<Inspector::InspectorScriptProfilerAgent>(context);
    {
        JSLock::DropAllLocks dropAllLocks(vm);
        std::atomic<bool> isLocked { false };
        std::atomic<bool> hasStarted { false };
        Ref owner = Thread::create("owner"_s, [&] {
            JSLockHolder lock(vm);
            isLocked = true;
            while (!hasStarted && !someThreadWaitsForLock(vm))
                Thread::yield();
            AOT_TEST_CHECK(!hasStarted && !vm.hasSamplingProfiler);
        });
        while (!isLocked)
            Thread::yield();
        AOT_TEST_CHECK(agent->startTracking(true));
        hasStarted = true;
        owner->waitForCompletion();
    }
    AOT_TEST_CHECK(vm.hasSamplingProfiler);
    agent->willDestroyFrontendAndBackend(Inspector::DisconnectReason::InspectorDestroyed);
}

static void testSamplingThreadIsGoneWithLastProfiler()
{
    Realms realms;
    for (unsigned count = 0; count < 100; ++count) {
        RefPtr first = realms.vm().createSamplingProfiler(Stopwatch::create());
        RefPtr second = realms.vm().createSamplingProfiler(Stopwatch::create());
        first->start();
        Ref thread = *first->thread();
        std::exchange(first, nullptr)->shutdown();
        std::exchange(second, nullptr)->shutdown();
        AOT_TEST_CHECK(thread->hasOneRef());
    }
}

static void testSamplerStopsAtFrameThatIsItsOwnCaller()
{
    Realms realms;
    VM& vm = realms.vm();
    JSGlobalObject* realm = realms.plain();
    Ref samplingProfiler = vm.createSamplingProfiler(Stopwatch::create());
    samplingProfiler->setTimingInterval(100_us);
    {
        Locker locker { samplingProfiler->getLock() };
        samplingProfiler->setRecordsSamplesWithoutFrames(true);
    }
    realm->putDirect(vm, Identifier::fromString(vm, "host"_s), JSNativeStdFunction::create(vm, realm, 0, "host"_s, [&](JSGlobalObject*, CallFrame* callFrame) {
        alignas(stackAlignmentBytes()) std::array<Register, CallFrame::headerSizeInRegisters> registers { };
        auto* frame = std::bit_cast<CallFrame*>(registers.data());
        frame->setCallerFrame(frame);
        frame->setCodeBlock(nullptr);
        frame->setCallee(callFrame->jsCallee());
        SetForScope topCallFrame(vm.topCallFrame, frame);
        samplingProfiler->start();
        for (unsigned count = 0; count < 20;) {
            WTF::sleep(100_us);
            Locker locker { samplingProfiler->getLock() };
            for (auto& stackTrace : samplingProfiler->releaseSamples().stackTraces) {
                AOT_TEST_CHECK(stackTrace.frames.size() <= 1);
                ++count;
            }
        }
        samplingProfiler->shutdown();
        return JSValue::encode(jsUndefined());
    }));
    realms.evaluate(realm, "host()"_s);
}

// The first callee is on top. AddressSanitizer would not have the frames on the stack.
SUPPRESS_ASAN NEVER_INLINE static WTF::Vector<SamplingProfiler::StackTrace> sampleInFramesWithCallees(VM& vm, SamplingProfiler& samplingProfiler, std::span<const EncodedJSValue> callees, CallFrame* callerFrame)
{
    constexpr size_t frameSize = WTF::roundUpToMultipleOf<stackAlignmentRegisters()>(CallFrame::headerSizeInRegisters);
    alignas(stackAlignmentBytes()) std::array<Register, 2 * frameSize> registers { };
    for (size_t i = callees.size(); i--;) {
        auto* frame = std::bit_cast<CallFrame*>(&registers[i * frameSize]);
        frame->setCallerFrame(callerFrame);
        frame->registers()[static_cast<int>(CallFrameSlot::callee)] = callees[i];
        callerFrame = frame;
    }
    SetForScope topCallFrame(vm.topCallFrame, callerFrame);
    samplingProfiler.start();
    WTF::Vector<SamplingProfiler::StackTrace> stackTraces;
    while (true) {
        WTF::sleep(100_us);
        Locker locker { samplingProfiler.getLock() };
        stackTraces.appendVector(samplingProfiler.releaseSamples().stackTraces);
        if (stackTraces.size() < 4)
            continue;
        samplingProfiler.pause();
        return stackTraces;
    }
}

static void testSamplerLeavesOutCallOfWhatCannotBeCalled()
{
    Realms realms;
    VM& vm = realms.vm();
    JSGlobalObject* realm = realms.plain();
    JSObject* constructor = toJS(JSObjectMakeConstructor(toRef(realm), nullptr, nullptr));
    Ref samplingProfiler = vm.createSamplingProfiler(Stopwatch::create());
    samplingProfiler->setTimingInterval(100_us);
    realm->putDirect(vm, Identifier::fromString(vm, "host"_s), JSNativeStdFunction::create(vm, realm, 0, "host"_s, [&](JSGlobalObject*, CallFrame* callFrame) {
        DeferGC deferGC(vm);
        size_t capacity = 0;
        auto check = [&](std::initializer_list<EncodedJSValue> callees, ASCIILiteral expected, size_t maximumStackDepth = SamplingProfiler::unlimitedStackDepth, CallFrame* callerFrame = nullptr) {
            {
                Locker locker { samplingProfiler->getLock() };
                samplingProfiler->setMaximumStackDepth(maximumStackDepth);
            }
            for (auto& stackTrace : sampleInFramesWithCallees(vm, samplingProfiler, callees, callerFrame ? callerFrame : callFrame)) {
                StringBuilder names;
                for (auto& frame : stackTrace.frames)
                    names.append(frame.displayName(vm), ' ');
                if (auto* frame = stackTrace.frameThatLedHere())
                    names.append("after "_s, frame->displayName(vm));
                AOT_TEST_CHECK(names.toString() == expected);
                capacity = stackTrace.ownerOfFrames->frames.capacity();
            }
        };

        for (unsigned i = 0; i < callFrame->argumentCount(); ++i)
            check({ JSValue::encode(callFrame->uncheckedArgument(i)) }, "host outermost "_s);
        check({ JSValue::encode(realm->zombieFrameCallee()) }, "host outermost "_s);
        check({ JSValue::encode(constructor) }, "(host) host outermost "_s);

        // What a walk that has gone wrong finds.
        alignas(MarkedBlock::atomSize) static std::array<uint8_t, MarkedBlock::atomSize> notInHeap;
        check({ 0 }, "(unknown) host outermost "_s);
        for (auto& byte : notInHeap)
            check({ std::bit_cast<EncodedJSValue>(&byte) }, "(unknown) host outermost "_s);
        EncodedJSValue number = JSValue::encode(jsNumber(1));
        check({ JSValue::encode(callFrame->jsCallee()), number }, "host (unknown) host outermost "_s);

        auto* entryFrame = std::bit_cast<CallFrame*>(vm.topEntryFrame);
        check({ number }, "outermost "_s, SamplingProfiler::unlimitedStackDepth, entryFrame);
        check({ number }, "outermost "_s, 1, entryFrame);
        check({ number }, "(unknown) "_s, 1);
        check({ number }, "host "_s, 2);

        EncodedJSValue host = JSValue::encode(callFrame->jsCallee());
        check({ host }, "host after outermost"_s, SamplingProfiler::unlimitedStackDepth, entryFrame);
        AOT_TEST_CHECK(capacity == 2);
        check({ number, JSValue::encode(constructor) }, "(host) after outermost"_s, SamplingProfiler::unlimitedStackDepth, entryFrame);
        check({ JSValue::encode(realms.evaluate(realm, "(function notEnteredYet() { })"_s)) }, "notEnteredYet "_s, SamplingProfiler::unlimitedStackDepth, entryFrame);
        check({ host, host }, "host "_s, 1, entryFrame);
        AOT_TEST_CHECK(capacity == 1);
        for (void* tellsNothing : { std::bit_cast<void*>(host), std::bit_cast<void*>(VM::startsModules) }) {
            SetForScope outermostCallee(vm.outermostCallee, tellsNothing);
            check({ host }, "host "_s, SamplingProfiler::unlimitedStackDepth, entryFrame);
        }

        Ref walksOn = vm.createSamplingProfiler(Stopwatch::create());
        walksOn->setTimingInterval(100_us);
        walksOn->start();
        check({ number }, "(unknown) "_s, 1);
        walksOn->shutdown();
        return JSValue::encode(jsUndefined());
    }));
    JSValue outermost = realms.evaluate(realm, "(function outermost() { host(1, 0.5, true, false, undefined, null, 'string', Symbol(), 1n, { }, new Proxy({ }, { })); })"_s);
    JSC::call(realm, outermost, JSC::getCallData(outermost), jsUndefined(), ArgList());
    samplingProfiler->shutdown();
}

NEVER_INLINE static Weak<JSObject> makeObject(JSGlobalObject* realm, void*& address)
{
    JSObject* object = constructEmptyObject(realm);
    address = object;
    return Weak<JSObject>(object);
}

static void testSamplerKeepsOutermostCalleeAlive()
{
    Realms realms;
    VM& vm = realms.vm();
    auto countSurvivors = [&] {
        SetForScope outermostCallee(vm.outermostCallee);
        unsigned count = 0;
        for (unsigned i = 0; i < 10; ++i) {
            Weak<JSObject> callee = makeObject(realms.plain(), vm.outermostCallee);
            void* takesItsPlaceElsewhere;
            makeObject(realms.plain(), takesItsPlaceElsewhere);
            vm.heap.collectNow(Sync, CollectionScope::Full);
            count += !!callee;
        }
        return count;
    };
    Ref samplingProfiler = vm.createSamplingProfiler(Stopwatch::create());
    AOT_TEST_CHECK(countSurvivors() < 10);
    JSObject* host = JSNativeStdFunction::create(vm, realms.plain(), 0, "host"_s, [&](JSGlobalObject*, CallFrame*) {
        AOT_TEST_CHECK(countSurvivors() == 10);
        {
            // As the code of a function that has no cell.
            alignas(MarkedBlock::atomSize) static std::array<uint8_t, MarkedBlock::atomSize> notInHeap;
            SetForScope outermostCallee(vm.outermostCallee, notInHeap.data());
            vm.heap.collectNow(Sync, CollectionScope::Full);
        }
        samplingProfiler->shutdown();
        AOT_TEST_CHECK(countSurvivors() < 10);
        return JSValue::encode(jsUndefined());
    });
    JSC::call(realms.plain(), host, JSC::getCallData(host), jsUndefined(), ArgList());
}

static void testProxyThatConstructsPassesOnOutermostCallee()
{
    Realms realms;
    VM& vm = realms.vm();
    JSGlobalObject* realm = realms.plain();
    unsigned numberOfChecks = 0;
    realm->putDirect(vm, Identifier::fromString(vm, "check"_s), JSNativeStdFunction::create(vm, realm, 0, "check"_s, [&](JSGlobalObject*, CallFrame* callFrame) {
        AOT_TEST_CHECK(vm.outermostCallee == callFrame->argument(0).asCell());
        ++numberOfChecks;
        return JSValue::encode(jsUndefined());
    }));
    for (ASCIILiteral source : { "new Proxy(function target() { check(target); }, { })"_s, "new Proxy(Object, { construct: function trap() { check(trap); return { }; } })"_s }) {
        JSValue proxy = realms.evaluate(realm, source);
        JSC::construct(realm, proxy, JSC::getConstructData(proxy), ArgList());
    }
    AOT_TEST_CHECK(numberOfChecks == 2);
}

#if !USE(PLATFORM_REGISTERS_WITH_PROFILE)
static void testHandlerIsEnteredWithoutBytecodeOffset()
{
    Realms realms;
    JSValue function = realms.evaluate(realms.plain(), "function f() { } f(); f"_s);
    CodeBlock* codeBlock = uncheckedDowncast<JSFunction>(function.asCell())->jsExecutable()->eitherCodeBlock();
    alignas(stackAlignmentBytes()) std::array<void*, 64> stack { };
    PlatformRegisters registers { };
    MachineContext::framePointerImpl(registers) = &stack.back();
    MachineContext::stackPointerImpl(registers) = &stack.back() - LLInt::frameRegisterCountFor(codeBlock);
    MachineContext::llintInstructionPointer(registers) = std::bit_cast<void*>(static_cast<uintptr_t>(1));
    auto findsOffsetAt = [&](const void* pc) {
        return SamplingProfiler::findBytecodeOffsetInRegisters(codeBlock, registers, const_cast<void*>(pc), true).has_value();
    };
    AOT_TEST_CHECK(findsOffsetAt(LLInt::getOpcode(op_mov)));
    AOT_TEST_CHECK(!findsOffsetAt(LLInt::getOpcode(op_catch)));
    AOT_TEST_CHECK(!findsOffsetAt(LLInt::getOpcodeWide16(op_catch)));
    AOT_TEST_CHECK(!findsOffsetAt(LLInt::getOpcodeWide32(op_catch)));
    AOT_TEST_CHECK(!findsOffsetAt(LLInt::getCodePtr<NoPtrTag>(llint_handle_uncaught_exception).untaggedPtr()));
#if ENABLE(WEBASSEMBLY)
    AOT_TEST_CHECK(!findsOffsetAt(LLInt::getCodePtr<NoPtrTag>(ipint_catch_all_entry).untaggedPtr()));
#endif
}
#endif

static void testSamplerGoesOnToLowerStackOfAnotherThread()
{
    Realms realms;
    VM& vm = realms.vm();
    JSGlobalObject* realm = realms.plain();
    struct Helper {
        BinarySemaphore mayStart;
        ASCIILiteral source;
        RefPtr<Thread> thread;
    };
    std::array<Helper, 2> helpers;
    for (Helper& helper : helpers) {
        helper.thread = Thread::create("helper"_s, [&realms, &helper] {
            helper.mayStart.wait();
            JSLockHolder lock(realms.vm());
            realms.evaluate(realms.plain(), helper.source);
        });
    }
    bool firstIsLower = helpers[0].thread->stack().origin() < helpers[1].thread->stack().origin();
    auto run = [&](Helper& helper, ASCIILiteral source) {
        JSLock::DropAllLocks dropAllLocks(vm);
        helper.source = source;
        helper.mayStart.signal();
        helper.thread->waitForCompletion();
    };
    realm->putDirect(vm, Identifier::fromString(vm, "handOver"_s), JSNativeStdFunction::create(vm, realm, 0, "handOver"_s, [&](JSGlobalObject*, CallFrame*) {
        run(helpers[firstIsLower], "sample()"_s);
        return JSValue::encode(jsUndefined());
    }));
    realm->putDirect(vm, Identifier::fromString(vm, "sample"_s), JSNativeStdFunction::create(vm, realm, 0, "sample"_s, [&](JSGlobalObject*, CallFrame*) {
        Ref samplingProfiler = vm.createSamplingProfiler(Stopwatch::create());
        {
            Locker locker { samplingProfiler->getLock() };
            samplingProfiler->setRecordsSamplesWithoutFrames(true);
        }
        samplingProfiler->start();
        for (bool hasSample = false; !hasSample;) {
            WTF::sleep(100_us);
            Locker locker { samplingProfiler->getLock() };
            for (auto& stackTrace : samplingProfiler->releaseSamples().stackTraces) {
                AOT_TEST_CHECK(stackTrace.frames.size() == 4);
                hasSample = true;
            }
        }
        samplingProfiler->shutdown();
        return JSValue::encode(jsUndefined());
    }));
    run(helpers[!firstIsLower], "handOver()"_s);
}
#endif

static void testWhichFramesAreShown()
{
    ShownFrameFilter filter;
    AOT_TEST_CHECK(!filter.hasShownFrame());
    AOT_TEST_CHECK(!filter.shows(TraceVisibility::Hidden, false) && !filter.hasShownFrame());
    AOT_TEST_CHECK(!filter.shows(TraceVisibility::Visible, true) && !filter.hasShownFrame());
    AOT_TEST_CHECK(!filter.shows(TraceVisibility::VisibleOnlyOnTop, true) && !filter.hasShownFrame());
    AOT_TEST_CHECK(filter.shows(TraceVisibility::VisibleOnlyOnTop, false) && filter.hasShownFrame());
    AOT_TEST_CHECK(!filter.shows(TraceVisibility::VisibleOnlyOnTop, false));
    AOT_TEST_CHECK(filter.shows(TraceVisibility::Visible, false) && filter.shows(TraceVisibility::Visible, false));

    ShownFrameFilter belowShownFrame(true);
    AOT_TEST_CHECK(!belowShownFrame.shows(TraceVisibility::VisibleOnlyOnTop, false) && belowShownFrame.shows(TraceVisibility::Visible, false));

    ShownFrameFilter withWhateverIsOnTop = ShownFrameFilter::showingWhateverIsOnTop(false);
    AOT_TEST_CHECK(!withWhateverIsOnTop.shows(TraceVisibility::Hidden, true) && !withWhateverIsOnTop.hasShownFrame());
    AOT_TEST_CHECK(withWhateverIsOnTop.shows(TraceVisibility::Hidden, false) && withWhateverIsOnTop.hasShownFrame());
    AOT_TEST_CHECK(!withWhateverIsOnTop.shows(TraceVisibility::Hidden, false) && withWhateverIsOnTop.shows(TraceVisibility::Visible, false));
    AOT_TEST_CHECK(!ShownFrameFilter::showingWhateverIsOnTop(true).shows(TraceVisibility::Hidden, false));
}

struct CallSiteCacheSlots {
    static constexpr uintptr_t firstAddress = 0x100000000000;

    const void* addressWith(size_t primary, std::initializer_list<size_t> secondaries)
    {
        for (uintptr_t address = nextAddress + (primary << 2);; address += CallSiteCache::initialNumberOfEntries << 2) {
            size_t secondary = address * 0x9e3779b97f4a7c15ull >> (64 - std::countr_zero(CallSiteCache::initialNumberOfEntries));
            if (std::ranges::find(secondaries, secondary) != secondaries.end()) {
                nextAddress = (address & ~((CallSiteCache::initialNumberOfEntries << 2) - 1)) + (CallSiteCache::initialNumberOfEntries << 2);
                return std::bit_cast<const void*>(address);
            }
        }
    }

    unsigned askForAll(std::span<const void* const> addresses)
    {
        unsigned numberNotFound = 0;
        for (const void* address : addresses) {
            if (cache.find(address))
                continue;
            ++numberNotFound;
            cache.slotForNewEntry(address).address = address;
        }
        return numberNotFound;
    }

    size_t numberOfEntries() const { return cache.m_entries.size(); }

    CallSiteCache cache;
    uintptr_t nextAddress { firstAddress };
};

static void testCallSiteCacheMakesRoomInTheOtherSlot()
{
    CallSiteCacheSlots slots;
    const void* addresses[] = { slots.addressWith(5, { 5 }), slots.addressWith(9, { 70 }), slots.addressWith(9, { 5 }) };
    for (unsigned turn = 0; turn < 8; ++turn)
        slots.askForAll(addresses);
    AOT_TEST_CHECK(!slots.askForAll(addresses));
    AOT_TEST_CHECK(slots.numberOfEntries() == CallSiteCache::initialNumberOfEntries);
}

static void testCallSiteCacheGrowsWhereEntriesPushEachOtherOut()
{
    CallSiteCacheSlots slots;
    const void* addresses[] = { slots.addressWith(5, { 9 }), slots.addressWith(9, { 5 }), slots.addressWith(5, { 9 }) };
    AOT_TEST_CHECK(slots.askForAll(addresses) == 3);
    AOT_TEST_CHECK(slots.askForAll(addresses));
    for (unsigned turn = 0; turn < 8 * CallSiteCache::maxNumberOfEntries; ++turn)
        slots.askForAll(addresses);
    AOT_TEST_CHECK(!slots.askForAll(addresses));
    AOT_TEST_CHECK(slots.numberOfEntries() > CallSiteCache::initialNumberOfEntries);
}

class NativeModule {
public:
    static constexpr uint8_t version1 = 1;
    static constexpr uint8_t continuesOtherFunction = 4 << 3;

    UnwindTable::Function add(std::initializer_list<uint8_t> code, std::initializer_list<uint8_t> unwindInfo, std::optional<UnwindTable::Function> other = std::nullopt)
    {
        uint32_t begin = append(code);
        UnwindTable::Function function { begin, begin + static_cast<uint32_t>(code.size()), append(unwindInfo) };
        if (other)
            append(asByteSpan(*other));
        m_functions.append(function);
        return function;
    }

    UnwindTable::Function addIndirect(std::initializer_list<uint8_t> code, const UnwindTable::Function& other)
    {
        uint32_t begin = append(code);
        m_functions.append({ begin, begin + static_cast<uint32_t>(code.size()), append(asByteSpan(other)) + 1 });
        return m_functions.last();
    }

    void pointJumpAt(uint32_t endOfJump, uint32_t target) { WTF::unalignedStore<int32_t>(&m_bytes[endOfJump - sizeof(int32_t)], target - endOfJump); }
    uint8_t* address(uint32_t offset) { return &m_bytes[offset]; }
    UnwindTable table() const { return { m_bytes, m_sections, m_functions.span() }; }
    void cutOut(uint32_t begin, uint32_t end)
    {
        m_sections[0].size = begin - m_sections[0].begin;
        m_sections[1] = { { }, end - begin, begin, { }, 0 };
        m_sections[2] = { { }, static_cast<uint32_t>(m_bytes.size()) - end, end, { }, UnwindTable::Section::isReadable };
    }

private:
    uint32_t append(std::span<const uint8_t> bytes)
    {
        uint32_t offset = std::exchange(m_size, roundUpToMultipleOf<4>(m_size + bytes.size()));
        memcpySpan(std::span { m_bytes }.subspan(offset), bytes);
        return offset;
    }

    alignas(4) std::array<uint8_t, 4 * KB> m_bytes { };
    uint32_t m_size { 16 };
    std::array<UnwindTable::Section, 3> m_sections { {
        { { }, 4 * KB - 8, 8, { }, UnwindTable::Section::isReadable },
        { { }, 0, 4 * KB, { }, 0 },
        { { }, 0, 4 * KB, { }, 0 },
    } };
    Vector<UnwindTable::Function> m_functions;
};

static SUPPRESS_ASAN void testCallerOfNativeFrame()
{
    alignas(16) std::array<void*, 128> words;
    for (size_t i = 0; i < words.size(); ++i)
        words[i] = std::bit_cast<void*>(0x1000 + i);
    const SuspendedThreadStack stack { Thread::currentSingleton().stack() };
    constexpr size_t returnAddress = 101;
    void* unchanged = &words[120];
    NativeModule module;
    auto find = [&](uint32_t pc, size_t stackPointer, void* framePointer, bool wasInterrupted = false) {
        return findCallerOfNativeFrame(module.table(), { module.address(pc), &words[stackPointer], framePointer, wasInterrupted }, stack);
    };
    auto isCaller = [&](const std::optional<NativeFrame>& frame, const void* framePointer) {
        return frame && frame->pc == words[returnAddress] && frame->stackPointer == &words[returnAddress + 1] && frame->framePointer == framePointer && !frame->wasInterrupted;
    };
    struct Step {
        uint32_t offset;
        size_t wordsBelowReturnAddress;
        void* framePointer;
        void* framePointerOfCaller;
    };
    auto check = [&](const UnwindTable::Function& function, std::initializer_list<Step> steps) {
        for (const Step& step : steps)
            AOT_TEST_CHECK(isCaller(find(function.begin + step.offset, returnAddress - step.wordsBelowReturnAddress, step.framePointer), step.framePointerOfCaller));
    };

    // push rbp; push r13; sub rsp, 0x20; lea rbp, [rsp + 0x10]; nop; add rsp, 0x20; pop r13; pop rbp; ret
    void* pushed = words[returnAddress - 1];
    void* atVariables = &words[returnAddress - 4];
    auto withFrameRegister = module.add({ 0x55, 0x41, 0x55, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8d, 0x6c, 0x24, 0x10, 0x90, 0x48, 0x83, 0xc4, 0x20, 0x41, 0x5d, 0x5d, 0xc3 },
        { NativeModule::version1, 12, 4, 0x15, 12, 0x03, 7, 0x32, 3, 0xd0, 1, 0x50 });
    check(withFrameRegister, {
        { 0, 0, unchanged, unchanged },
        { 1, 1, nullptr, pushed },
        { 3, 2, nullptr, pushed },
        { 7, 6, nullptr, pushed },
        { 12, 6, atVariables, pushed },
        { 12, 40, atVariables, pushed },
        { 13, 6, nullptr, pushed },
        { 17, 2, nullptr, pushed },
        { 19, 1, nullptr, pushed },
        { 20, 0, unchanged, unchanged },
    });

    for (uint8_t prefix : { 0x40, 0x48 })
        check(module.add({ prefix, 0x5d, 0xc3 }, { NativeModule::version1, 0, 0, 0 }), { { 0, 1, nullptr, pushed } });
    check(module.add({ 0x41, 0x5d, 0xc3 }, { NativeModule::version1, 0, 0, 0 }), { { 0, 1, unchanged, unchanged } });

    // What is not on the stack, or not above the frame.
    for (void* framePointer : { static_cast<void*>(nullptr), stack.bounds.origin(), static_cast<void*>(static_cast<uint8_t*>(atVariables) + 1), static_cast<void*>(&words[returnAddress - 20]) })
        AOT_TEST_CHECK(!find(withFrameRegister.begin + 12, returnAddress - 6, framePointer));
    AOT_TEST_CHECK(!findCallerOfNativeFrame(module.table(), { module.address(withFrameRegister.begin), nullptr, nullptr }, stack));
    AOT_TEST_CHECK(!findCallerOfNativeFrame(module.table(), { module.address(withFrameRegister.begin), stack.bounds.origin(), nullptr }, stack));
    AOT_TEST_CHECK(!find(withFrameRegister.begin + 12, returnAddress, atVariables));

    for (uint32_t pc : { withFrameRegister.begin - 1, withFrameRegister.end }) {
        AOT_TEST_CHECK(isCaller(find(pc, returnAddress, unchanged, true), unchanged));
        AOT_TEST_CHECK(!find(pc, returnAddress, unchanged));
    }

    // Each of them has an operand that would pass for a push.
    constexpr uint8_t allocateMany = 0x01, save = 0x04, saveFar = 0x05, epilogue = 0x06, spare = 0x07, saveVector = 0x08, saveVectorFar = 0x09, rbp = 0x50, rbx = 0x30;
    check(module.add({ 0x90, 0x90, 0x90 }, { NativeModule::version1, 2, 1, 0, 1, rbx }), { { 1, 1, unchanged, unchanged } });
    check(module.add({ 0x90, 0x90, 0x90 }, { NativeModule::version1, 2, 2, 0, 1, allocateMany, 10, 0 }), { { 0, 0, unchanged, unchanged }, { 1, 10, unchanged, unchanged } });
    check(module.add({ 0x90, 0x90, 0x90 }, { NativeModule::version1, 2, 3, 0, 1, allocateMany | 0x10, 80, 0, 0, 0 }), { { 0, 0, unchanged, unchanged }, { 1, 10, unchanged, unchanged } });
    check(module.add({ 0x90, 0x90, 0x90 }, { NativeModule::version1, 2, 3, 0, 2, save | rbp, 1, 0, 1, 0x12 }), { { 1, 2, unchanged, unchanged }, { 2, 2, nullptr, pushed } });
    check(module.add({ 0x90, 0x90, 0x90 }, { NativeModule::version1, 2, 4, 0, 2, saveFar | rbp, 8, 0, 0, 0, 1, 0x12 }), { { 1, 2, unchanged, unchanged }, { 2, 2, nullptr, pushed } });
    check(module.add({ 0x90, 0x90, 0x90 }, { NativeModule::version1, 2, 4, 0x15, 2, 0x03, 1, save | rbp, 1, 0, 1, 0x12 }), { { 1, 2, nullptr, pushed }, { 2, 30, &words[returnAddress], pushed } });
    for (uint8_t operation : { static_cast<uint8_t>(save | rbx), epilogue, saveVector })
        check(module.add({ 0x90, 0x90, 0x90 }, { 2, 2, 3, 0, 1, operation, 0, 0, 1, 0x12 }), { { 2, 2, unchanged, unchanged } });
    for (uint8_t operation : { static_cast<uint8_t>(saveFar | rbx), spare, saveVectorFar })
        check(module.add({ 0x90, 0x90, 0x90 }, { 2, 2, 4, 0, 1, operation, 0, 0, 0, 0, 1, 0x12 }), { { 2, 2, unchanged, unchanged } });

    // Another version, frame register or operation, an operand that is missing, nothing but a handler.
    for (auto unwindInfo : std::initializer_list<std::initializer_list<uint8_t>> { { 0, 0, 0, 0 }, { 3, 0, 0, 0 }, { 1, 0, 1, 0x03, 0, 0x03 }, { 1, 0, 1, 0, 0, 0x0b }, { 1, 0, 1, 0, 0, saveVector }, { 0x09, 0, 0, 0 }, { 0x11, 0, 0, 0 } })
        AOT_TEST_CHECK(!find(module.add({ 0x90 }, unwindInfo).begin, returnAddress, &words[returnAddress]));
    check(module.add({ 0x90 }, { NativeModule::version1, 0, 0, 0 }), { { 0, 0, unchanged, unchanged } });
    check(module.add({ 0x90 }, { 0x19, 0, 1, 0, 0, 0x02 }), { { 0, 1, unchanged, unchanged } });

    for (uint8_t hasErrorCode : { 0, 1 }) {
        auto dispatcher = module.add({ 0x90, 0x90 }, { NativeModule::version1, 1, 2, 0, 1, 0x12, 1, static_cast<uint8_t>(0x0a | hasErrorCode << 4) });
        check(dispatcher, { { 0, 0, unchanged, unchanged } });
        size_t stackPointer = returnAddress - 2 - hasErrorCode;
        AOT_TEST_CHECK(!find(dispatcher.begin + 1, stackPointer, unchanged));
        SetForScope interruptedStackPointer(words[returnAddress + 3], &words[110]);
        std::optional<NativeFrame> interrupted = find(dispatcher.begin + 1, stackPointer, unchanged);
        AOT_TEST_CHECK(interrupted && interrupted->wasInterrupted && interrupted->pc == words[returnAddress] && interrupted->stackPointer == &words[110] && interrupted->framePointer == unchanged);
        words[returnAddress + 3] = &words[stackPointer];
        AOT_TEST_CHECK(!find(dispatcher.begin + 1, stackPointer, unchanged));
    }

    // Parts of a function. The second saves more, the third is named by way of the second.
    constexpr uint8_t jump = 0xe9;
    auto inFront = module.add({ 0x90, jump, 0, 0, 0, 0 }, { NativeModule::version1 | NativeModule::continuesOtherFunction, 0, 0, 0 }, UnwindTable::Function { });
    auto first = module.add({ 0x90, 0x90, jump, 0, 0, 0, 0 }, { NativeModule::version1, 1, 1, 0, 1, 0x12 });
    memcpy(module.address(inFront.unwindInfo + 4), &first, sizeof(first));
    auto second = module.add({ 0x90, 0x90, jump, 0, 0, 0, 0 }, { NativeModule::version1 | NativeModule::continuesOtherFunction, 1, 2, 0, 1, save | rbp, 1, 0 }, first);
    auto third = module.addIndirect({ 0x90, jump, 0, 0, 0, 0 }, second);
    auto withOddNumberOfCodes = module.add({ 0x90, jump, 0, 0, 0, 0 }, { NativeModule::version1 | NativeModule::continuesOtherFunction, 0, 1, 0, 0, 0x02 }, third);
    check(inFront, { { 0, 2, unchanged, unchanged } });
    check(second, { { 0, 2, unchanged, unchanged }, { 1, 2, nullptr, pushed } });
    check(third, { { 0, 2, nullptr, pushed } });
    check(withOddNumberOfCodes, { { 0, 3, nullptr, words[returnAddress - 2] } });
    for (auto part : { inFront, first, second, third, withOddNumberOfCodes }) {
        auto leavesByJumpTo = [&](uint32_t target) {
            module.pointJumpAt(part.end, target);
            return isCaller(find(part.end - 5, returnAddress, unchanged), unchanged);
        };
        for (uint32_t target : { first.begin, withFrameRegister.begin, withFrameRegister.begin + 12, withFrameRegister.end, 1u << 30 })
            AOT_TEST_CHECK(leavesByJumpTo(target));
        for (uint32_t target : { inFront.begin, first.begin + 1, second.begin, third.begin, withOddNumberOfCodes.begin })
            AOT_TEST_CHECK(!leavesByJumpTo(target));
    }
    auto continuesItself = module.add({ 0x90, 0xeb, 0xfe }, { NativeModule::version1 | NativeModule::continuesOtherFunction, 0, 0, 0 }, UnwindTable::Function { });
    memcpy(module.address(continuesItself.unwindInfo + 4), &continuesItself, sizeof(continuesItself));
    for (uint32_t offset : { 0, 1 })
        AOT_TEST_CHECK(!find(continuesItself.begin + offset, returnAddress, unchanged));

    auto leavesBy = [&](std::initializer_list<uint8_t> code, size_t wordsBelowReturnAddress = 0) {
        auto function = module.add(code, { NativeModule::version1, 0, 1, 0, 0, 0x72 });
        std::optional<NativeFrame> frame = find(function.begin + 1, returnAddress - wordsBelowReturnAddress, unchanged);
        AOT_TEST_CHECK(frame);
        return isCaller(frame, unchanged);
    };
    AOT_TEST_CHECK(leavesBy({ 0x90, 0xc2, 8, 0 }));
    AOT_TEST_CHECK(leavesBy({ 0x90, 0xf3, 0xc3 }));
    AOT_TEST_CHECK(leavesBy({ 0x90, 0xf2, 0xc3 }));
    AOT_TEST_CHECK(leavesBy({ 0x90, 0xc5, 0xf8, 0x77, 0xc3 }));
    AOT_TEST_CHECK(leavesBy({ 0x90, 0x5b, 0xc5, 0xf8, 0x77, 0xc3 }, 1));
    AOT_TEST_CHECK(leavesBy({ 0x90, 0x48, 0x81, 0xc4, 0x00, 0x01, 0, 0, 0x5b, 0xc3 }, 33));
    AOT_TEST_CHECK(leavesBy({ 0x90, 0xeb, 0xfd }));
    AOT_TEST_CHECK(leavesBy({ 0x90, 0xeb, 0x00 }));
    AOT_TEST_CHECK(leavesBy({ 0x90, 0xff, 0x25, 0, 0, 0, 0 }));
    AOT_TEST_CHECK(leavesBy({ 0x90, 0x48, 0xff, 0xe0 }));
    AOT_TEST_CHECK(leavesBy({ 0x90, 0x49, 0xff, 0x60, 8 }));
    AOT_TEST_CHECK(!leavesBy({ 0x90, 0xeb, 0x00, 0x90 }));
    AOT_TEST_CHECK(!leavesBy({ 0x90, 0xff, 0xe0 }));
    AOT_TEST_CHECK(!leavesBy({ 0x90, 0x41, 0xff, 0xe0 }));
    AOT_TEST_CHECK(!leavesBy({ 0x90, 0x48, 0xff, 0xd0 }));
    AOT_TEST_CHECK(!leavesBy({ 0x90, 0x48, 0x8b, 0xe0 }));
    AOT_TEST_CHECK(!leavesBy({ 0x90, 0x48, 0x83, 0xc0, 8, 0xc3 }, 1));
    AOT_TEST_CHECK(!leavesBy({ 0x90, 0x5b, 0x90, 0xc3 }, 1));
    // What lies behind it is not part of it.
    auto endsWithPop = module.add({ 0x90, 0x90, 0x90, 0x5b }, { 0xc3, 0, 0, 0 });
    AOT_TEST_CHECK(!find(endsWithPop.end - 1, returnAddress - 1, unchanged));

    UnwindTable withoutFirst = module.table();
    withoutFirst.functions = withoutFirst.functions.subspan(1);
    AOT_TEST_CHECK(!withoutFirst.findFunction(module.address(withFrameRegister.begin)));

    AOT_TEST_CHECK(!module.table().canRead(7, 1));
    module.cutOut(third.begin, third.end);
    AOT_TEST_CHECK(!module.table().findFunction(module.address(third.begin)));
    for (uint32_t offset : { third.begin, third.end - 1, third.unwindInfo - 1, third.unwindInfo + 10, second.unwindInfo, second.unwindInfo + 19, first.unwindInfo, first.unwindInfo + 5 }) {
        module.cutOut(offset, offset + 1);
        AOT_TEST_CHECK(!find(third.begin, returnAddress - 2, nullptr));
    }
    for (uint32_t offset : { second.unwindInfo - 1, third.end, third.unwindInfo + 11, second.begin, first.unwindInfo + 6 }) {
        module.cutOut(offset, offset + 1);
        check(third, { { 0, 2, nullptr, pushed } });
    }
}

#if OS(WINDOWS) && CPU(X86_64)
static SUPPRESS_ASAN void testCallerOfNativeFrameIsWhatTheSystemFinds()
{
    alignas(16) std::array<uintptr_t, 4 * KB> words;
    for (size_t i = 0; i < words.size(); ++i)
        words[i] = 0x1000 + i;
    const SuspendedThreadStack stack { Thread::currentSingleton().stack() };
    const void* stackPointer = &words[64];
    AOT_TEST_CHECK(unwindTablesOfProcess().front().contains(reinterpret_cast<void*>(&testCallerOfNativeFrameIsWhatTheSystemFinds)));
    bool agrees = true;
    for (const UnwindTable& table : unwindTablesOfProcess()) {
        size_t numberOfAddresses = 0;
        size_t numberWithoutCaller = 0;
        size_t numberThatDiffer = 0;
        const void* framePointer;
        auto compareAt = [&](uint32_t offset) {
            ++numberOfAddresses;
            const uint8_t* pc = table.module.data() + offset;
            std::optional<NativeFrame> caller = findCallerOfNativeFrame(table, { pc, stackPointer, framePointer }, stack);
            if (!caller || caller->stackPointer > &words[words.size() - 8]) {
                ++numberWithoutCaller;
                return;
            }
            CONTEXT context { };
            std::fill(&context.Rax, &context.Rip, std::bit_cast<DWORD64>(framePointer));
            context.Rip = std::bit_cast<DWORD64>(pc);
            context.Rsp = std::bit_cast<DWORD64>(stackPointer);
            DWORD64 base;
            RUNTIME_FUNCTION* entry = RtlLookupFunctionEntry(context.Rip, &base, nullptr);
            AOT_TEST_CHECK(entry && base == std::bit_cast<DWORD64>(table.module.data()));
            void* handlerData;
            DWORD64 establisherFrame;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, entry, &context, &handlerData, &establisherFrame, nullptr);
            if (context.Rip == std::bit_cast<DWORD64>(caller->pc) && context.Rsp == std::bit_cast<DWORD64>(caller->stackPointer) && context.Rbp == std::bit_cast<DWORD64>(caller->framePointer))
                return;
            if (++numberThatDiffer > 20)
                return;
            dataLog("module ", &table - unwindTablesOfProcess().data(), ", offset ", offset, " (", offset - entry->BeginAddress, " in its function): ", static_cast<int64_t>(context.Rsp - std::bit_cast<DWORD64>(caller->stackPointer)), " bytes higher,");
            for (uint32_t start : { offset, static_cast<uint32_t>(entry->UnwindData) })
                dataLog(" ", toHexString(table.module.subspan(start, 24)));
            dataLogLn();
        };
        for (const UnwindTable::Function& function : table.functions) {
            bool isIndirect = function.unwindInfo & 1;
            auto unwindInfo = table.module.subspan(isIndirect ? reinterpret_cast<const UnwindTable::Function&>(table.module[function.unwindInfo - 1]).unwindInfo : function.unwindInfo);
            framePointer = static_cast<const uint8_t*>(stackPointer) + (unwindInfo[3] & 0xf0);
            compareAt(function.begin);
            if (isIndirect)
                continue;
            Vector<uint8_t, 32> epilogue;
            Vector<uint32_t, 16> startsOfPops;
            for (auto codes = unwindInfo.subspan(4, unwindInfo[2] * 2); !codes.empty();) {
                unsigned operation = codes[1] & 15;
                unsigned operand = codes[1] >> 4;
                if (operation != 6 && function.begin + codes[0] < function.end)
                    compareAt(function.begin + codes[0]);
                if (!operation) {
                    startsOfPops.append(epilogue.size());
                    if (operand >= 8)
                        epilogue.append(0x41);
                    epilogue.append(0x58 + operand % 8);
                }
                constexpr std::array<uint8_t, 16> sizes { 2, 4, 2, 2, 4, 6, 4, 6, 4, 6, 2, 2, 2, 2, 2, 2 };
                codes = codes.subspan(sizes[operation] + (operation == 1 ? operand * 2 : 0));
            }
            startsOfPops.append(epilogue.size());
            epilogue.append(0xc3);
            uint32_t startOfEpilogue = function.end - epilogue.size();
            if (epilogue.size() == 1 || function.begin + 7 + epilogue.size() > function.end || !equalSpans(table.module.subspan(startOfEpilogue, epilogue.size()), epilogue.span()))
                continue;
            for (uint32_t startOfPop : startsOfPops)
                compareAt(startOfEpilogue + startOfPop);
            for (auto [size, opcode] : { std::pair { 4, 0xc48348 }, { 7, 0xc48148 }, { 4, 0x658d48 }, { 7, 0xa58d48 } }) {
                // From version 2 on it loads what has been restored by then.
                if ((unwindInfo[0] & 7) == 1 && (WTF::unalignedLoad<int32_t>(&table.module[startOfEpilogue - size]) & 0xffffff) == opcode)
                    compareAt(startOfEpilogue - size);
            }
        }
        dataLogLn(numberThatDiffer, " differ and ", numberWithoutCaller, " have no caller of ", numberOfAddresses);
        // The others change with the system.
        bool isOwnModule = &table == &unwindTablesOfProcess().front();
        agrees &= numberOfAddresses > 1000 && numberThatDiffer <= (isOwnModule ? 0 : numberOfAddresses / 1000) && numberWithoutCaller <= numberOfAddresses / (isOwnModule ? 20 : 5);
    }
    AOT_TEST_CHECK(agrees);
}

static void testNativeFramesLeadToFault()
{
    static bool foundFault;
    void* handler = AddVectoredExceptionHandler(1, [](EXCEPTION_POINTERS* exception) -> LONG {
        if (exception->ExceptionRecord->ExceptionCode != EXCEPTION_ILLEGAL_INSTRUCTION)
            return EXCEPTION_CONTINUE_SEARCH;
        CONTEXT here;
        RtlCaptureContext(&here);
        std::optional<NativeFrame> frame { { std::bit_cast<void*>(here.Rip), std::bit_cast<void*>(here.Rsp), std::bit_cast<void*>(here.Rbp) } };
        while (frame && !frame->wasInterrupted) {
            auto table = std::ranges::find_if(unwindTablesOfProcess(), [&](const UnwindTable& table) { return table.contains(frame->pc); });
            frame = table == unwindTablesOfProcess().end() ? std::nullopt : findCallerOfNativeFrame(*table, *frame, { Thread::currentSingleton().stack() });
        }
        CONTEXT& fault = *exception->ContextRecord;
        foundFault = frame && frame->pc == std::bit_cast<void*>(fault.Rip) && frame->stackPointer == std::bit_cast<void*>(fault.Rsp) && frame->framePointer == std::bit_cast<void*>(fault.Rbp);
        fault.Rip += 2;
        return EXCEPTION_CONTINUE_EXECUTION;
    });
    asm volatile("ud2" ::: "memory");
    AOT_TEST_CHECK(RemoveVectoredExceptionHandler(handler));
    AOT_TEST_CHECK(foundFault);
}
#endif

#if AOT_TESTS_CAN_STEP
static constexpr ASCIILiteral textOfSampledProgram = R"IR(module m0 path="/main.js" displayPath="main.js" body=f0
entry module=m0
layout L0 module=m0 fields=[{key="q" declared={type=anything} flags=[IsRequired]}] ownFieldCount=1
layout L1 kind=Instance name="Class" module=m0 constructor=f28 fields=[{key="x" declared={type=anything}}]
variable g0 name="registry" module=m0 declared={type=anything} initialization=Undefined flags=[IsImmutable]
data d0 root=Object{layout=L0} module=m0
function f0 name="main" kind=Module results=[{type=anything}] {
    v0 = Builtin builtin=GlobalThis
    v1 = PropGet v0 key="registry" [isFreeName]
    PutModuleVariable v1 variable=g0
    v3 = NewClosure function=f1
    PropSet v1, v3 key="run"
    v5 = NewClosure function=f2
    PropSet v1, v5 key="small"
    v7 = NewClosure function=f3
    PropSet v1, v7 key="smallAroundSmall"
    v9 = NewClosure function=f4
    PropSet v1, v9 key="keeps"
    v11 = NewClosure function=f5
    PropSet v1, v11 key="passesSix"
    v13 = NewClosure function=f6
    PropSet v1, v13 key="tailCalls"
    v15 = NewClosure function=f7
    PropSet v1, v15 key="gets"
    v17 = NewClosure function=f8
    PropSet v1, v17 key="sets"
    v19 = NewClosure function=f9
    PropSet v1, v19 key="traps"
    v21 = NewClosure function=f10
    PropSet v1, v21 key="rest"
    v23 = NewClosure function=f11
    PropSet v1, v23 key="count"
    v25 = NewClosure function=f12
    PropSet v1, v25 key="restCalls"
    v27 = NewClosure function=f13
    PropSet v1, v27 key="six"
    v29 = NewClosure function=f14
    PropSet v1, v29 key="ping"
    v31 = NewClosure function=f15
    PropSet v1, v31 key="pong"
    v33 = NewClosure function=f16
    PropSet v1, v33 key="constructs"
    v35 = NewClosure function=f17
    PropSet v1, v35 key="Plain"
    v37 = NewClosure function=f18
    PropSet v1, v37 key="same"
    v39 = NewClosure function=f19
    PropSet v1, v39 key="compares"
    v41 = NewClosure function=f20
    PropSet v1, v41 key="power"
    v43 = NewClosure function=f21
    PropSet v1, v43 key="adds"
    v45 = NewClosure function=f22
    PropSet v1, v45 key="parses"
    v47 = NewClosure function=f23
    PropSet v1, v47 key="fromCharCode"
    v49 = NewClosure function=f24
    PropSet v1, v49 key="passesList"
    v51 = NewClosure function=f25
    PropSet v1, v51 key="constructsPlainWithList"
    v53 = NewClosure function=f26
    PropSet v1, v53 key="constructsClassWithList"
    v55 = NewClosure function=f27
    PropSet v1, v55 key="PlainCaller"
    v57 = NewClosure function=f28
    v58 = NewClass v57 layout=L1
    v59 = FinishClass v58 layout=L1
    PropSet v1, v59 key="Class"
    v61 = NewClosure function=f29
    PropSet v1, v61 key="callsItself"
    v63 = NewClosure function=f30
    PropSet v1, v63 key="even"
    Return
}
function f1 name="run" parameters=[{type=anything}] results=[{type=anything}] {
    v1 = Integer integer=3
    v2 = CallDirect v0, v1 function=f3
    v3 = CallDirect v0, v1 function=f4
    v4 = Call v0, -, v1
    v5 = Add v2, v3
    v6 = Add v5, v4
    Return v6
}
function f2 name="small" parameters=[{type=anything}, {type=anything}] results=[{type=anything}] {
    v2 = Call v0, -, v1, v1
    v3 = Integer integer=1
    v4 = Add v2, v3
    Return v4
}
function f3 name="smallAroundSmall" parameters=[{type=anything}, {type=anything}] results=[{type=anything}] {
    v2 = GetModuleVariable variable=g0
    v3 = PropGet v2 key="small"
    v4 = Call v3, v2, v0, v1 calleeKey="small"
    v5 = Integer integer=1
    v6 = Add v4, v5
    Return v6
}
function f4 name="keeps" parameters=[{type=anything}, {type=anything}] results=[{type=anything}] {
    v2 = Call v0, -, v1
    v3 = Call v0, -, v1
    v4 = Add v2, v3
    v5 = Add v4, v1
    Return v5
}
function f5 name="passesSix" parameters=[{type=anything}] results=[{type=anything}] {
    v1 = GetModuleVariable variable=g0
    v2 = PropGet v1 key="callee"
    v3 = Call v2, v1, v0, v0, v0, v0, v0, v0 calleeKey="callee"
    v4 = Add v3, v0
    Return v4
}
function f6 name="tailCalls" parameters=[{type=anything}] results=[{type=anything}] {
    v1 = GetModuleVariable variable=g0
    v2 = PropGet v1 key="callee"
    v3 = Call v2, v1, v0, v0 calleeKey="callee"
    ReturnCall v3
}
function f7 name="gets" parameters=[{type=anything}] results=[{type=anything}] {
    v1 = GetModuleVariable variable=g0
    v2 = PropGet v1 key="holder"
    v3 = PropGet v2 key="accessor"
    v4 = Add v3, v0
    Return v4
}
function f8 name="sets" parameters=[{type=anything}] results=[{type=anything}] {
    v1 = GetModuleVariable variable=g0
    v2 = PropGet v1 key="holder"
    PropSet v2, v0 key="accessor"
    Return v0
}
function f9 name="traps" parameters=[{type=anything}] results=[{type=anything}] {
    v1 = GetModuleVariable variable=g0
    v2 = PropGet v1 key="trapped"
    v3 = PropGet v2 key="a"
    v4 = Add v3, v0
    Return v4
}
function f10 name="rest" flags=[HasRestParameter] parameters=[{type=Array flags=[IsFromCompiler]}] results=[{type=anything}] {
    v1 = PropGet v0 key="length"
    Return v1
}
function f11 name="count" flags=[HasArgumentCount] results=[{type=anything}] {
  b0(v0: int[0, 4294967295]):
    Return v0
}
function f12 name="restCalls" flags=[HasRestParameter] parameters=[{type=Array flags=[IsFromCompiler]}] results=[{type=anything}] {
    v1 = GetModuleVariable variable=g0
    v2 = PropGet v1 key="count"
    v3 = Call v2, v1, v0 calleeKey="count"
    v4 = Integer integer=1
    v5 = Add v3, v4
    Return v5
}
function f13 name="six" parameters=[{type=anything}, {type=anything}, {type=anything}, {type=anything}, {type=anything}, {type=anything}] results=[{type=anything}] {
    v6 = Add v0, v1
    v7 = Add v6, v4
    v8 = Add v7, v5
    Return v8
}
function f14 name="ping" parameters=[{type=anything}] results=[{type=anything}] {
  b0(v0: anything):
    v1 = Integer integer=1
    v2 = Less v1, v0
    Branch v2 -> taken b1(), notTaken b2()
  b1():
    v3 = Sub v0, v1
    v4 = GetModuleVariable variable=g0
    v5 = PropGet v4 key="pong"
    v6 = Call v5, v4, v3 calleeKey="pong"
    v7 = Add v6, v1
    Return v7
  b2():
    Return v0
}
function f15 name="pong" parameters=[{type=anything}] results=[{type=anything}] {
  b0(v0: anything):
    Jump -> next b1()
  b1() handler=b2():
    v1 = GetModuleVariable variable=g0
    v2 = PropGet v1 key="ping"
    v3 = Call v2, v1, v0 calleeKey="ping"
    v4 = Add v3, v0
    Return v4
  b2() role=CatchHandler:
    v5 = CatchValue
    Return v5
}
function f16 name="constructs" parameters=[{type=anything}] results=[{type=anything}] {
    v1 = GetModuleVariable variable=g0
    v2 = PropGet v1 key="Plain"
    v3 = Construct v2, -, v0
    v4 = PropGet v3 key="x"
    v5 = Add v4, v0
    Return v5
}
function f17 name="Plain" flags=[HasThis] parameters=[{type=anything}] results=[{type=anything}] {
    PropSet v0, v1 key="x"
    v3 = Undefined
    Return v3
}
function f18 name="same" parameters=[{type=anything}, {type=anything}] results=[{type=anything}] {
    v2 = StrictEq v0, v1
    Return v2
}
function f19 name="compares" parameters=[{type=anything}] results=[{type=anything}] {
    v1 = GetModuleVariable variable=g0
    v2 = PropGet v1 key="text"
    v3 = Add v2, v0
    v4 = Add v2, v0
    v5 = PropGet v1 key="same"
    v6 = Call v5, -, v3, v4
    v7 = Add v6, v0
    Return v7
}
function f20 name="power" parameters=[{type=anything}] results=[{type=anything}] {
    v1 = Double number=1.5
    v2 = Pow v0, v1
    Return v2
}
function f21 name="adds" parameters=[{type=anything}] results=[{type=anything}] {
    v1 = Data data=d0
    v2 = String string="p"
    v3 = Add v2, v0
    ElemSet v1, v3, v0
    PropSet v1, v0 key="q"
    v6 = PropGet v1 key="q"
    Return v6
}
function f22 name="parses" parameters=[{type=anything}] results=[{type=anything}] {
    v1 = Builtin builtin=ParseInt
    v2 = String string="12"
    v3 = Add v2, v0
    v4 = Call v1, -, v3
    v5 = Add v4, v0
    Return v5
}
function f23 name="fromCharCode" parameters=[{type=anything}] results=[{type=anything}] {
    v1 = Builtin builtin=String
    v2 = Builtin builtin=StringFromCharCode
    v3 = Integer integer=66
    v4 = Call v2, v1, v0, v3
    v5 = PropGet v4 key="length"
    Return v5
}
function f24 name="passesList" flags=[HasRestParameter] parameters=[{type=Array flags=[IsFromCompiler]}] results=[{type=anything}] {
    v1 = GetModuleVariable variable=g0
    v2 = PropGet v1 key="callee"
    v3 = CallList v2, v1, v0 calleeKey="callee"
    v4 = Integer integer=1
    v5 = Add v3, v4
    Return v5
}
function f25 name="constructsPlainWithList" flags=[HasRestParameter] parameters=[{type=Array flags=[IsFromCompiler]}] results=[{type=anything}] {
    v1 = GetModuleVariable variable=g0
    v2 = PropGet v1 key="PlainCaller"
    v3 = ConstructList v2, -, v0
    v4 = PropGet v3 key="x"
    Return v4
}
function f26 name="constructsClassWithList" flags=[HasRestParameter] parameters=[{type=Array flags=[IsFromCompiler]}] results=[{type=anything}] {
    v1 = GetModuleVariable variable=g0
    v2 = PropGet v1 key="Class"
    v3 = ConstructList v2, -, v0
    v4 = PropGet v3 key="x"
    Return v4
}
function f27 name="PlainCaller" flags=[HasThis] parameters=[{type=anything}] results=[{type=anything}] {
    v2 = GetModuleVariable variable=g0
    v3 = PropGet v2 key="callee"
    v4 = Call v3, v2, v1 calleeKey="callee"
    PropSet v0, v4 key="x"
    v6 = Undefined
    Return v6
}
function f28 name="Class" kind=BaseConstructor flags=[HasNewTarget] parameters=[{type=anything}] results=[{type=object flags=[IsFromCompiler]}] constructedClass=L1 {
    v2 = GetConstructPrototype v0 layout=L1
    v3 = NewObject v2 layout=L1
    v4 = GetModuleVariable variable=g0
    v5 = PropGet v4 key="callee"
    v6 = Call v5, v4, v1 calleeKey="callee"
    PropSet v3, v6 key="x"
    Return v3
}
function f29 name="callsItself" parameters=[{type=anything}] results=[{type=anything}] capabilities=[HasOrdinaryFrame] {
  b0(v0: anything):
    v1 = Integer integer=0
    v2 = Less v1, v0
    Branch v2 -> taken b1(), notTaken b2()
  b1() handler=b3():
    v3 = Integer integer=1
    v4 = Sub v0, v3
    v5 = CallDirect v4 function=f29
    v6 = Add v5, v0
    Return v6
  b2():
    Return v0
  b3() role=CatchHandler:
    v7 = CatchValue
    Return v7
}
function f30 name="even" parameters=[{type=anything}] results=[{type=anything}] capabilities=[HasOrdinaryFrame] {
  b0(v0: anything):
    v1 = Integer integer=0
    v2 = Less v1, v0
    Branch v2 -> taken b1(), notTaken b2()
  b1():
    v3 = Integer integer=1
    v4 = Sub v0, v3
    v5 = CallDirect v4 function=f31
    v6 = Add v5, v0
    Return v6
  b2():
    Return v0
}
function f31 name="odd" parameters=[{type=anything}] results=[{type=anything}] capabilities=[HasOrdinaryFrame] {
  b0(v0: anything):
    v1 = Integer integer=0
    v2 = Less v1, v0
    Branch v2 -> taken b1(), notTaken b2()
  b1():
    v3 = Double number=0.5
    v4 = Sub v0, v3
    v5 = CallDirect v4 function=f30
    v6 = Add v5, v0
    Return v6
  b2():
    Return v0
}
)IR"_s;

// Keeps track of the calls that are made, and holds what the sampling profiler would find in front of each instruction against them.
class SteppingSampler {
    WTF_MAKE_NONCOPYABLE(SteppingSampler);
public:
    enum class Checks : bool { Frames, BytecodeOffsets };

    SteppingSampler(VM& vm, Checks checks, std::span<JSFunction* const> interpretedFunctions)
        : m_vm(vm)
        , m_checks(checks)
        , m_image(*vm.aotState().image)
        , m_stack { Thread::currentSingleton().stack(), unwindTablesOfProcess() }
    {
        s_current = this;
        for (JSFunction* function : interpretedFunctions) {
            m_interpretedFunctions.append(function);
            CodeBlock* codeBlock = function->jsExecutable()->eitherCodeBlock();
            m_codeBlocks.append(codeBlock);
            for (ArityCheckMode mode : { ArityCheckMode::ArityCheckNotRequired, ArityCheckMode::MustCheckArity })
                m_entrypoints.append(codeBlock->jitCode()->addressForCall(mode).untaggedPtr());
        }
#if OS(WINDOWS)
        m_handler = AddVectoredExceptionHandler(1, [](EXCEPTION_POINTERS* exception) -> LONG {
            DWORD code = exception->ExceptionRecord->ExceptionCode;
            if (code != (s_current->m_returnAddressOfCallSteppedOver ? EXCEPTION_BREAKPOINT : EXCEPTION_SINGLE_STEP) || (code == EXCEPTION_BREAKPOINT && exception->ExceptionRecord->ExceptionAddress != reinterpret_cast<void*>(&resumeStepping)))
                return EXCEPTION_CONTINUE_SEARCH;
            CONTEXT& context = *exception->ContextRecord;
            if (s_current->m_hasStopped.load())
                return EXCEPTION_CONTINUE_EXECUTION;
            context.EFlags |= trapFlag;
            s_current->didTrap(context, context.Rip, context.EFlags, context.Rsp, context.Rbp, context.R11, context.Rdi);
            return EXCEPTION_CONTINUE_EXECUTION;
        });
        AOT_TEST_CHECK(m_handler);
#else
        stack_t signalStack { m_signalStack.mutableSpan().data(), 0, m_signalStack.size() };
        AOT_TEST_CHECK(!sigaltstack(&signalStack, &m_previousSignalStack));
        struct sigaction action { };
        action.sa_sigaction = [](int, siginfo_t*, void* context) {
#if CPU(X86_64)
            auto& registers = static_cast<ucontext_t*>(context)->uc_mcontext.gregs;
            s_current->didTrap(WTF::registersFromUContext(static_cast<ucontext_t*>(context)), registers[REG_RIP], registers[REG_EFL], registers[REG_RSP], registers[REG_RBP], registers[REG_R11], registers[REG_RDI]);
#else
            s_current->didTrap(WTF::registersFromUContext(static_cast<ucontext_t*>(context)));
#endif
        };
        action.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&action.sa_mask);
        AOT_TEST_CHECK(!sigaction(SIGTRAP, &action, &m_previousAction));
#endif
    }

    ~SteppingSampler()
    {
#if OS(WINDOWS)
        AOT_TEST_CHECK(RemoveVectoredExceptionHandler(m_handler));
#else
        AOT_TEST_CHECK(!sigaction(SIGTRAP, &m_previousAction, nullptr));
        AOT_TEST_CHECK(!sigaltstack(&m_previousSignalStack, nullptr));
#endif
#if CPU(ARM64)
        AOT_TEST_CHECK(!munmap(m_copies, pageSize()));
#endif
    }

#if CPU(X86_64)
    static ALWAYS_INLINE void start() { asm volatile("subq $128, %%rsp\n\tpushfq\n\torq $0x100, (%%rsp)\n\tpopfq\n\taddq $128, %%rsp" ::: "memory", "cc"); }
#if OS(WINDOWS)
    // The system clears the flag at every trap.
    static void stop() { s_current->m_hasStopped.store(true); }
#else
    static ALWAYS_INLINE void stop() { asm volatile("subq $128, %%rsp\n\tpushfq\n\tandq $~0x100, (%%rsp)\n\tpopfq\n\taddq $128, %%rsp" ::: "memory", "cc"); }
#endif
#else
    static ALWAYS_INLINE void start() { asm volatile("brk #1" ::: "memory"); }
    static ALWAYS_INLINE void stop() { asm volatile("brk #2" ::: "memory"); }
#endif

    unsigned numberOfSamples() const { return m_numberOfSamples; }
    unsigned numberOfSamplesWithInterpretedFunctions() const { return m_numberOfSamplesWithInterpretedFunctions; }
    unsigned numberOfPollsAtPrologues() const { return m_numberOfPollsAtPrologues; }
    unsigned numberOfSamplesBelowHandlers() const { return m_numberOfSamplesBelowHandlers; }
    unsigned numberOfSamplesBelowTrampolines() const { return m_numberOfSamplesBelowTrampolines; }
    bool hasFoundMistake() const
    {
        if (m_firstMistake)
            dataLogLn("kind of code ", static_cast<unsigned>(m_firstMistake->first.kind), ", function ", m_firstMistake->first.function, ", offset ", m_firstMistake->first.offset, ", address ", RawPointer(m_firstMistake->second));
        return !!m_firstMistake;
    }

private:
    using Functions = Vector<uint32_t, 32>;
    static constexpr uint32_t interpretedFunction = std::numeric_limits<uint32_t>::max();
    static constexpr uint32_t functionThatHasReturned = interpretedFunction - 1;
    static constexpr uintptr_t offsetThatIsSkipped = 100;
    struct Call {
        void** stackPointerOfCallee;
        void* returnAddress;
        void* framePointerOfCaller;
        bool isDirect;
    };
    struct InterpretedFrame {
        CallFrame* frame;
        size_t offset { 0 };
        // The register is ahead while the interpreter dispatches.
        size_t nextOffset { 0 };
        void* pcAtNextOffset { nullptr };
    };

#if CPU(X86_64)
    static constexpr unsigned trapFlag = 0x100;
    __attribute__((naked)) static void resumeStepping() { asm("int3"); }

    SUPPRESS_ASAN void didTrap(PlatformRegisters& registers, auto& rip, auto& flags, uintptr_t rsp, uintptr_t rbp, uintptr_t r11, uintptr_t rdi)
    {
        if (void* returnAddress = std::exchange(m_returnAddressOfCallSteppedOver, nullptr)) {
            rip = std::bit_cast<uintptr_t>(returnAddress);
            flags |= trapFlag;
            m_isBehindCall = false;
        }
        auto* pc = std::bit_cast<uint8_t*>(rip);
        auto** stackPointer = std::bit_cast<void**>(rsp);
        auto* framePointer = std::bit_cast<void*>(rbp);
        if (m_isBehindCall) {
            if (stepsOverCallReturningTo(*stackPointer)) {
                m_returnAddressOfCallSteppedOver = std::exchange(*stackPointer, std::bit_cast<void*>(&resumeStepping));
                flags &= ~trapFlag;
                return;
            }
            didCall({ stackPointer, *stackPointer, framePointer, m_isBehindDirectCall }, pc);
        }
        // A return address may be popped, to be pushed somewhere else.
        while (!m_calls.isEmpty() && m_calls.last().stackPointerOfCallee + !m_isBehindReturn < stackPointer)
            m_calls.removeLast();
        check(registers, { framePointer, pc, nullptr, stackPointer, std::bit_cast<void*>(r11), std::bit_cast<void*>(rdi) });
        const uint8_t* opcode = pc + (*pc >> 4 == 0x4);
        m_isBehindDirectCall = *opcode == 0xe8;
        m_isBehindCall = m_isBehindDirectCall || (*opcode == 0xff && (opcode[1] >> 3 & 7) == 2);
        m_isBehindReturn = *opcode == 0xc3 || *opcode == 0xc2;
    }
#else
    __attribute__((naked)) static void resumeStepping() { asm("brk #0"); }
    static constexpr uint32_t breakpoint(unsigned number) { return 0xd4200000 | number << 5; }
    static constexpr unsigned linkRegister = 30;

    // There is no trap flag. What depends on the program counter is carried out here, and the rest is copied in front of a breakpoint.
    SUPPRESS_ASAN void didTrap(PlatformRegisters& platformRegisters)
    {
        mcontext_t& registers = platformRegisters.machineContext;
        auto* pc = std::bit_cast<uint32_t*>(registers.pc);
        if (void* returnAddress = std::exchange(m_returnAddressOfCallSteppedOver, nullptr)) {
            registers.regs[linkRegister] = std::bit_cast<uintptr_t>(returnAddress);
            pc = static_cast<uint32_t*>(returnAddress);
        } else
            pc = *pc == breakpoint(1) ? pc + 1 : m_exits[pc - m_firstBreakpoint];
        while (pc)
            pc = step(platformRegisters, pc);
    }

    static uint32_t* targetOf(uint32_t* pc, unsigned firstBit, unsigned numberOfBits)
    {
        return pc + (static_cast<int32_t>(*pc >> firstBit << (32 - numberOfBits)) >> (32 - numberOfBits));
    }

    // Null if the thread has to run.
    SUPPRESS_ASAN uint32_t* step(PlatformRegisters& platformRegisters, uint32_t* pc)
    {
        mcontext_t& registers = platformRegisters.machineContext;
        uint32_t instruction = *pc;
        if (instruction == breakpoint(2)) {
            registers.pc = std::bit_cast<uintptr_t>(pc + 1);
            return nullptr;
        }
        auto** stackPointer = std::bit_cast<void**>(registers.sp);
        auto* framePointer = std::bit_cast<void*>(registers.regs[29]);
        bool isImmediateBranch = (instruction & 0x7c000000) == 0x14000000;
        bool isRegisterBranch = (instruction & 0xff9ffc1f) == 0xd61f0000;
        auto* destination = isImmediateBranch ? targetOf(pc, 0, 26) : isRegisterBranch ? std::bit_cast<uint32_t*>(registers.regs[instruction >> 5 & 31]) : nullptr;
        // See generateCreateConstantAtSite().
        bool skipsWordBehindCall = isRegisterBranch && !m_calls.isEmpty() && destination - 1 == m_calls.last().returnAddress;
        if (!skipsWordBehindCall)
            check(platformRegisters, { framePointer, pc, std::bit_cast<void*>(registers.regs[linkRegister]), stackPointer, nullptr, std::bit_cast<void*>(registers.regs[0]) });
        m_isBehindReturn = isRegisterBranch && (instruction >> 21 & 3) == 2;

        if ((instruction & 0x1f000000) == 0x10000000) {
            intptr_t distance = (targetOf(pc, 5, 19) - pc) * 4 + (instruction >> 29 & 3);
            bool countsPages = instruction >> 31;
            registers.regs[instruction & 31] = countsPages ? roundDownToMultipleOf<4 * KB>(std::bit_cast<uintptr_t>(pc)) + distance * 4 * KB : std::bit_cast<uintptr_t>(pc) + distance;
            return pc + 1;
        }
        if (!destination) {
            RELEASE_ASSERT((instruction & 0xfe000000) != 0xd6000000);
            copyInFrontOfBreakpoints(pc);
            registers.pc = std::bit_cast<uintptr_t>(m_copies);
            return nullptr;
        }
        if (bool isCall = isImmediateBranch ? instruction >> 31 : (instruction >> 21 & 3) == 1; !isCall) {
            size_t callLeft = m_calls.reverseFindIf([&](const Call& call) {
                return call.returnAddress == destination - skipsWordBehindCall;
            });
            if (callLeft != notFound)
                m_calls.shrink(callLeft);
            return destination;
        }
        if (stepsOverCallReturningTo(pc + 1)) {
            m_returnAddressOfCallSteppedOver = pc + 1;
            registers.regs[linkRegister] = std::bit_cast<uintptr_t>(&resumeStepping);
            registers.pc = std::bit_cast<uintptr_t>(destination);
            return nullptr;
        }
        registers.regs[linkRegister] = std::bit_cast<uintptr_t>(pc + 1);
        didCall({ stackPointer, pc + 1, framePointer, isImmediateBranch }, destination);
        return destination;
    }

    // A trap makes an exclusive store fail.
    static unsigned numberOfInstructionsToRunAtOnce(const uint32_t* pc)
    {
        constexpr uint32_t mask = 0x3fe00000;
        constexpr unsigned maxInstructions = 16;
        for (unsigned count = 1; (*pc & mask) == 0x08400000 && count <= maxInstructions; ++count) {
            if ((pc[count - 1] & mask) == 0x08000000)
                return count;
        }
        return 1;
    }

    SUPPRESS_ASAN void copyInFrontOfBreakpoints(uint32_t* pc)
    {
        constexpr unsigned firstBit = 5;
        constexpr unsigned indexOfLiteral = 64;
        constexpr unsigned maxSizeOfLiteral = 16;
        unsigned count = numberOfInstructionsToRunAtOnce(pc);
        m_firstBreakpoint = m_copies + count;
        m_exits.shrink(0);
        m_exits.append(pc + count);
        for (unsigned i = 0; i < count; ++i) {
            uint32_t instruction = pc[i];
            auto pointTo = [&](unsigned index, unsigned numberOfBits) {
                instruction = (instruction & ~(((1u << numberOfBits) - 1) << firstBit)) | (index - i) << firstBit;
                return targetOf(pc + i, firstBit, numberOfBits);
            };
            if ((instruction & 0xff000000) == 0x54000000 || (instruction & 0x7e000000) == 0x34000000)
                m_exits.append(pointTo(count + m_exits.size(), 19));
            else if ((instruction & 0x7e000000) == 0x36000000)
                m_exits.append(pointTo(count + m_exits.size(), 14));
            else if ((instruction & 0x3b000000) == 0x18000000)
                memcpy(m_copies + indexOfLiteral, pointTo(indexOfLiteral, 19), maxSizeOfLiteral);
            m_copies[i] = instruction;
        }
        std::fill_n(m_firstBreakpoint, m_exits.size(), breakpoint(0));
        __builtin___clear_cache(reinterpret_cast<char*>(m_copies), reinterpret_cast<char*>(m_firstBreakpoint + m_exits.size()));
    }
#endif

    bool stepsOverCallReturningTo(void* returnAddress) const { return isNativeCode(returnAddress) && runsCompiledCode() && isNativeCode(m_calls.last().returnAddress); }

    void didCall(const Call& call, void* destination)
    {
        m_calls.append(call);
        m_numberOfPollsAtPrologues += !!m_image.prologueCheckAt(call.returnAddress);
        m_isBehindCallByInterpretedFunction = isMadeByInterpretedFunction(call);
#if !OS(WINDOWS) // There the handler runs on the same stack.
        fillWithRemainsOfCalls(call);
#endif
        // An adapter does not count on its caller to have cleared it.
        if (isMadeByInterpretedFunction(call) && m_image.locate(destination).kind == CodeKind::Stub)
            call.stackPointerOfCallee[static_cast<int>(CallFrameSlot::codeBlock) - prologueStackPointerDelta() / sizeof(void*)] = m_codeBlocks.first();
    }

    void check(PlatformRegisters& platformRegisters, const SampledRegisters& registers)
    {
        if (m_checks == Checks::Frames)
            checkFrames(registers);
        else
            checkBytecodeOffsets(platformRegisters, registers);
        m_previousPC = registers.pc;
        if (LLInt::isLLIntPC(registers.pc))
            m_lastPCInLLInt = registers.pc;
    }

    void didFindMistake(void* pc)
    {
        if (!m_firstMistake)
            m_firstMistake = { m_image.locate(pc), pc };
    }

    SUPPRESS_ASAN void checkBytecodeOffsets(PlatformRegisters& platformRegisters, const SampledRegisters& registers)
    {
        auto* machineFrame = static_cast<CallFrame*>(registers.framePointer);
        bool isLLInt = LLInt::isLLIntPC(registers.pc);
        bool isBehindCall = std::exchange(m_isBehindCallByInterpretedFunction, false);
        if (isBehindCall && isNativeCode(registers.pc))
            checkCallerOfSlowPath(platformRegisters, machineFrame);
        // Native code leaves anything there, and so does the baseline JIT, which calls no thunk of this interpreter.
        bool isCalledByBaselineJIT = isBehindCall && m_entrypoints.contains(registers.pc);
        bool isThrownTo = registers.pc == LLInt::getCodePtr<NoPtrTag>(llint_handle_uncaught_exception).untaggedPtr() || registers.pc == LLInt::getOpcode(op_catch);
        if (isLLInt && (isCalledByBaselineJIT || isThrownTo || (m_isBehindReturn && m_previousPC != m_lastPCInLLInt)))
            MachineContext::llintInstructionPointer(platformRegisters) = std::bit_cast<void*>(offsetThatIsSkipped);
#if OS(WINDOWS)
        // The system may have written over the return address.
        if (m_isBehindReturn)
            return;
#endif
        while (!m_interpretedFrames.isEmpty() && (m_interpretedFrames.last().frame < registers.stackPointer || (isLLInt && m_interpretedFrames.last().frame < machineFrame))) {
            if (InterpretedFrame frame = m_interpretedFrames.takeLast(); frame.pcAtNextOffset)
                didFindMistake(frame.pcAtNextOffset);
        }
        if (size_t offset = std::bit_cast<uintptr_t>(MachineContext::llintInstructionPointer(platformRegisters)); isLLInt && !isThrownTo && isInterpreted(machineFrame) && registers.pc == findHandlerOfBytecode(machineFrame, offset)) {
            if (m_interpretedFrames.isEmpty() || m_interpretedFrames.last().frame != machineFrame)
                m_interpretedFrames.append({ machineFrame });
            InterpretedFrame& frame = m_interpretedFrames.last();
            if (frame.pcAtNextOffset && frame.nextOffset != offset)
                didFindMistake(frame.pcAtNextOffset);
            frame = { machineFrame, offset };
        }
        if (m_interpretedFrames.isEmpty())
            return;

#if !OS(WINDOWS) // There native code has no frame record.
        // An earlier callee may have had its frame where the slow path has its frame record.
        const Call& call = m_calls.last();
        if (isNativeCode(registers.pc) && call.isDirect && LLInt::isLLIntPC(call.returnAddress) && m_stack.contains(machineFrame) && machineFrame->unsafeCallerFrameOrEntryFrame() == call.framePointerOfCaller) {
            bool isCalledByHandler = isMadeByInterpretedFunction(call);
            ++(isCalledByHandler ? m_numberOfSamplesBelowHandlers : m_numberOfSamplesBelowTrampolines);
            CallFrame* top = findTop(registers, machineFrame).value_or(SampledTop { }).callFrame;
            if (isCalledByHandler ? top != call.framePointerOfCaller : top == machineFrame)
                didFindMistake(registers.pc);
        }
#endif

        SampledTop top = findTop(registers, m_vm.topCallFrame).value_or(SampledTop { isLLInt ? machineFrame : m_vm.topCallFrame, nullptr, nullptr });
        bool topIsInterpreted = !top.framelessTopCallerPC && !m_image.locate(top.pc).runsCompiledCode() && isInterpreted(top.callFrame);
        InterpretedFrame& innermost = m_interpretedFrames.last();
        // For how long the registers tell in a slow path is up to the compiler.
        bool isExact = !isNativeCode(registers.pc) || m_previousPC == m_lastPCInLLInt || !LLInt::isBytecodePC(m_lastPCInLLInt);
        for (const InterpretedFrame& frame : m_interpretedFrames) {
            if ((!topIsInterpreted || frame.frame != top.callFrame) && (isExact || &frame != &innermost) && frame.frame->unsafeCallSiteIndex().bits() != frame.offset)
                didFindMistake(registers.pc);
        }
        if (!topIsInterpreted || top.callFrame < registers.stackPointer)
            return;
        std::optional<size_t> inRegisters = SamplingProfiler::findBytecodeOffsetInRegisters(top.callFrame->unsafeCodeBlock(), platformRegisters, registers.pc, isLLInt && top.callFrame == machineFrame);
        if (!inRegisters && !isExact)
            return;
        if (inRegisters && !isLLInt) {
            PlatformRegisters partlyOverwritten = platformRegisters;
            MachineContext::llintInstructionPointer(partlyOverwritten) = static_cast<char*>(MachineContext::llintInstructionPointer(platformRegisters)) + 1;
            if (SamplingProfiler::findBytecodeOffsetInRegisters(top.callFrame->unsafeCodeBlock(), partlyOverwritten, registers.pc, false))
                didFindMistake(registers.pc);
        }
        ++m_numberOfSamples;
        size_t found = inRegisters.value_or(top.callFrame->unsafeCallSiteIndex().bits());
        if (top.callFrame != innermost.frame) {
            if (found > OpEnter::length + 1)
                didFindMistake(registers.pc);
        } else if (found != innermost.offset) {
            if (innermost.pcAtNextOffset && innermost.nextOffset != found)
                didFindMistake(innermost.pcAtNextOffset);
            bool isCaught = m_vm.exceptionForInspection() && findHandlerOfBytecode(top.callFrame, found) == LLInt::getOpcode(op_catch);
            innermost = isCaught ? InterpretedFrame { top.callFrame, found } : InterpretedFrame { top.callFrame, innermost.offset, found, registers.pc };
        }
    }

    void checkCallerOfSlowPath(const PlatformRegisters& registers, CallFrame* caller)
    {
        Locker locker { m_vm.heap.codeBlockSet().getLock() };
        auto findBelow = [&](void* entryFrame) {
            return SamplingProfiler::findCallerOfSlowPathBeingEntered(m_vm, m_stack.bounds, static_cast<EntryFrame*>(entryFrame), registers, locker);
        };
        std::optional<size_t> offset = SamplingProfiler::findBytecodeOffsetInRegisters(caller->unsafeCodeBlock(), registers, nullptr, false);
        bool isFound = offset && findHandlerOfBytecode(caller, *offset) != LLInt::getOpcode(op_call_direct_eval);
        if (findBelow(m_vm.topEntryFrame) != (isFound ? caller : nullptr) || findBelow(caller))
            didFindMistake(m_previousPC);
    }

    static SUPPRESS_ASAN const void* findHandlerOfBytecode(CallFrame* frame, size_t offset)
    {
        CodeBlock* codeBlock = frame->unsafeCodeBlock();
        if (offset >= codeBlock->instructionsSize())
            return nullptr;
        uint8_t opcode = static_cast<const uint8_t*>(codeBlock->instructionsRawPointer())[offset];
        return opcode < NUMBER_OF_BYTECODE_IDS ? LLInt::getOpcode(static_cast<OpcodeID>(opcode)) : nullptr;
    }

    void checkFrames(const SampledRegisters& registers)
    {
        Functions expected;
        appendIfFunction(expected, m_image.locate(registers.pc));
        for (const Call& call : m_calls | std::views::reverse) {
            appendIfFunction(expected, m_image.locate(static_cast<uint8_t*>(call.returnAddress) - 1));
            if (isMadeByInterpretedFunction(call))
                expected.append(interpretedFunction);
        }
        if (std::ranges::count(expected, interpretedFunction) == std::ssize(expected) || vmEntryRecord(m_vm.topEntryFrame)->prevTopEntryFrame())
            return;
        ++m_numberOfSamples;
        std::optional<Functions> found = sample(registers);
        if (!checksInterpretedFunctions(registers)) {
            unsigned numberOfCallers = expected.removeAll(interpretedFunction);
            if (found && found->removeAll(interpretedFunction) > numberOfCallers + 1)
                found = std::nullopt;
        } else if (expected.contains(interpretedFunction))
            ++m_numberOfSamplesWithInterpretedFunctions;
        if (found != expected)
            didFindMistake(registers.pc);
    }

    // One that is being entered may be there or not. Below a topCallFrame that may be alive only the first argument tells.
    bool checksInterpretedFunctions(const SampledRegisters& registers) const
    {
        if (!isNativeCode(registers.pc))
            return m_image.locate(registers.pc).runsCompiledCode();
        for (const Call& call : m_calls | std::views::reverse) {
            if (isNativeCode(call.returnAddress))
                continue;
            if (!isMadeByInterpretedFunction(call))
                return m_image.locate(call.returnAddress).runsCompiledCode();
            return call.framePointerOfCaller >= m_vm.topCallFrame || call.framePointerOfCaller == registers.firstArgumentRegister;
        }
        return false;
    }

    SUPPRESS_ASAN bool hasCodeBlock(void* frame) const { return m_codeBlocks.contains(static_cast<CallFrame*>(frame)->unsafeCodeBlock()); }
    bool isInterpreted(CallFrame* frame) const { return m_stack.contains(frame) && hasCodeBlock(frame); }
    bool isMadeByInterpretedFunction(const Call& call) const
    {
        bool isCheckOfStackAtEntry = call.stackPointerOfCallee + CodeBlock::llintBaselineCalleeSaveSpaceAsVirtualRegisters() + isX86_64() == call.framePointerOfCaller;
        return LLInt::isBytecodePC(call.returnAddress) && hasCodeBlock(call.framePointerOfCaller) && !isCheckOfStackAtEntry;
    }

    SUPPRESS_ASAN void fillWithRemainsOfCalls(const Call& call)
    {
        if (CodeLocation site = m_image.locate(call.returnAddress); site.kind == CodeKind::Function || site.stubFrameKind != StubFrameKind::Plain || LLInt::isBytecodePC(call.returnAddress))
            m_returnAddressesSeen[m_numberOfReturnAddressesSeen++ % m_returnAddressesSeen.size()] = call.returnAddress;
        const std::array<void*, 3> leftInAlignedWords { call.framePointerOfCaller, m_codeBlocks[m_random.getUint32(m_codeBlocks.size())], nullptr };
        void* leftInAlignedWord = leftInAlignedWords[m_random.getUint32(leftInAlignedWords.size())];
        for (void** word = call.stackPointerOfCallee - 64; word < call.stackPointerOfCallee; ++word) {
            bool isAligned = !(std::bit_cast<uintptr_t>(word) % stackAlignmentBytes());
            *word = leftInAlignedWord && isAligned ? leftInAlignedWord : m_returnAddressesSeen[m_random.getUint32(m_returnAddressesSeen.size())];
        }
        if (isX86_64())
            addRemainsOfCallWithoutFrame(call);
    }

    // They fit the frame record that the callee is about to make.
    SUPPRESS_ASAN void addRemainsOfCallWithoutFrame(const Call& call)
    {
        ptrdiff_t wordsBelowRecord = static_cast<void**>(call.framePointerOfCaller) - call.stackPointerOfCallee;
        if (std::bit_cast<uintptr_t>(call.stackPointerOfCallee) % stackAlignmentBytes()) {
            if (m_random.getUint32(2))
                return;
            for (size_t index = 0; index < m_sizeOfRemains; ++index)
                (call.stackPointerOfCallee - 1 - m_sizeOfRemains)[index] = m_remainsOfCallWithoutFrame[index];
        } else if (m_image.locate(call.returnAddress).kind == CodeKind::Function && wordsBelowRecord > 0 && wordsBelowRecord <= std::ssize(m_remainsOfCallWithoutFrame)) {
            m_sizeOfRemains = wordsBelowRecord;
            for (size_t index = 0; index < m_sizeOfRemains; ++index)
                m_remainsOfCallWithoutFrame[index] = call.stackPointerOfCallee[index];
        }
    }

    bool isNativeCode(void* pc) const { return m_image.locate(pc).kind == CodeKind::NotInImage && !isJITPC(pc) && !LLInt::isLLIntPC(pc); }

    bool runsCompiledCode() const
    {
        return m_calls.containsIf([&](const Call& call) {
            return m_image.locate(call.returnAddress).runsCompiledCode();
        });
    }

    static void appendIfFunction(Functions& functions, const CodeLocation& code)
    {
        if (code.kind == CodeKind::Function)
            functions.append(code.function);
    }

    // As SamplingProfiler does.
    std::optional<SampledTop> findTop(SampledRegisters registers, CallFrame* topCallFrame)
    {
        bool runsInFrameOfEngine = isJITPC(registers.pc) || LLInt::isLLIntPC(registers.pc);
        if (runsInFrameOfEngine)
            registers.linkRegister = nullptr;
        auto findNumberOfLocals = [&](void* codeBlock) -> std::optional<unsigned> {
            if (!m_codeBlocks.contains(codeBlock))
                return std::nullopt;
            return static_cast<CodeBlock*>(codeBlock)->numCalleeLocals();
        };
        FindNumberOfLocals scopedFindNumberOfLocals { findNumberOfLocals };
        return findSampledTop(m_image, registers, runsInFrameOfEngine ? static_cast<CallFrame*>(registers.framePointer) : topCallFrame, m_vm.topEntryFrame, m_stack.bounds, m_stack.unwindTables, &scopedFindNumberOfLocals);
    }

    SUPPRESS_ASAN std::optional<Functions> sample(const SampledRegisters& registers)
    {
        std::optional<SampledTop> top = findTop(registers, m_vm.topCallFrame);
        if (!top)
            return std::nullopt;
        Functions functions;
        auto [callFrame, pc, framelessTopCallerPC, framePointer] = *top;
        if (framelessTopCallerPC)
            appendIfFunction(functions, m_image.locate(std::exchange(pc, framelessTopCallerPC)));
        while (static_cast<void*>(callFrame) != m_vm.topEntryFrame) {
            if (!m_image.locate(pc).runsCompiledCode() && isInterpreted(callFrame))
                functions.append(m_codeBlocks.find(callFrame->unsafeCodeBlock()) == m_interpretedFunctions.find(callFrame->unsafeCallee().rawPtr()) ? interpretedFunction : functionThatHasReturned);
            for (MachineFrameIterator frames(m_image, callFrame, pc, m_stack, std::exchange(framePointer, nullptr)); frames && (*frames).code.runsCompiledCode(); ++frames) {
                appendIfFunction(functions, (*frames).code);
                callFrame = (*frames).callFrame;
            }
            if (static_cast<void*>(callFrame) == m_vm.topEntryFrame)
                break;
            auto* record = reinterpret_cast<const CallerFrameAndPC*>(callFrame);
            if (!m_stack.contains(record) || record->callerFrame <= callFrame)
                return std::nullopt;
            pc = removeReturnAddressSignature(record->returnPC);
            callFrame = record->callerFrame;
        }
        return functions;
    }

    static inline SteppingSampler* s_current;
    VM& m_vm;
    Checks m_checks;
    const Image& m_image;
    SuspendedThreadStack m_stack;
#if OS(WINDOWS)
    void* m_handler;
    Atomic<bool> m_hasStopped { false };
#else
    Vector<uint8_t> m_signalStack = Vector<uint8_t>(1 * MB);
    stack_t m_previousSignalStack;
    struct sigaction m_previousAction { };
#endif
    Vector<Call, 256> m_calls;
    Vector<InterpretedFrame, 16> m_interpretedFrames;
    void* m_previousPC { nullptr };
    void* m_lastPCInLLInt { nullptr };
    Vector<void*> m_entrypoints;
    Vector<const void*> m_interpretedFunctions;
    Vector<void*> m_codeBlocks;
    void* m_returnAddressOfCallSteppedOver { nullptr };
    std::array<void*, 7> m_returnAddressesSeen { };
    unsigned m_numberOfReturnAddressesSeen { 0 };
    std::array<void*, 32> m_remainsOfCallWithoutFrame { };
    size_t m_sizeOfRemains { 0 };
    WeakRandom m_random { 1 };
    bool m_isBehindReturn { false };
    bool m_isBehindCallByInterpretedFunction { false };
#if CPU(X86_64)
    bool m_isBehindCall { false };
    bool m_isBehindDirectCall { false };
#else
    uint32_t* m_copies { static_cast<uint32_t*>(mmap(nullptr, pageSize(), PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)) };
    uint32_t* m_firstBreakpoint { nullptr };
    Vector<uint32_t*, 16> m_exits;
#endif
    unsigned m_numberOfSamples { 0 };
    unsigned m_numberOfSamplesWithInterpretedFunctions { 0 };
    unsigned m_numberOfPollsAtPrologues { 0 };
    unsigned m_numberOfSamplesBelowHandlers { 0 };
    unsigned m_numberOfSamplesBelowTrampolines { 0 };
    std::optional<std::pair<CodeLocation, void*>> m_firstMistake;
};

static void checkSamplesAtEveryInstruction(LoadedProgram& program)
{
    VM& vm = program.vm();
    JSGlobalObject* realm = program.realm();
    JSObject* registry = program.realms().object(realm, R"js(globalThis.registry = {
        text: "a text that is too long to be compared in place, as long as it is made of two",
        interpreted() { return arguments.length; },
        interpretedCaller(x) { return registry.callee(x) + (registry.text | 0); },
        nestedInterpretedCaller(x) { return registry.interpretedCaller(x) + (registry.text | 0); },
        host: Object.is,
        proxy: new Proxy(Object.is, { }),
        setCallee(callee) {
            registry.callee = callee;
            registry.holder = Object.defineProperty({ }, "accessor", { get: callee, set: callee });
            registry.trapped = new Proxy(function () { }, { get: callee });
        },
    })js"_s);
    evaluateModuleSynchronously(realm, ModuleID { 0u });
    DeferGC deferGC(vm);
    Ref samplingProfiler = vm.createSamplingProfiler(Stopwatch::create());
    AOT_TEST_CHECK(vm.hasSamplingProfiler);
    vm.createSamplingProfiler(Stopwatch::create())->shutdown();
    AOT_TEST_CHECK(vm.hasSamplingProfiler);
    auto registered = [&](ASCIILiteral name) {
        return registry->getDirect(vm, Identifier::fromString(vm, name));
    };
    auto call = [&](JSValue function, JSValue argument) {
        MarkedArgumentBuffer arguments;
        arguments.append(argument);
        JSC::call(realm, function, JSC::getCallData(function), jsUndefined(), arguments);
    };

    auto checkWithCallee = [&](ASCIILiteral name) {
        JSValue callee = registered(name);
        call(registered("setCallee"_s), callee);
        Vector<JSFunction*> interpretedFunctions;
        for (ASCIILiteral interpreted : { "interpreted"_s, "interpretedCaller"_s, "nestedInterpretedCaller"_s }) {
            call(registered(interpreted), jsNumber(3));
            interpretedFunctions.append(uncheckedDowncast<JSFunction>(registered(interpreted).asCell()));
        }
        SteppingSampler sampler(vm, SteppingSampler::Checks::Frames, interpretedFunctions.span());
        SteppingSampler::start();
        call(registered("run"_s), callee);
        call(callee, jsNumber(3));
        for (ASCIILiteral caller : { "interpretedCaller"_s, "nestedInterpretedCaller"_s, "passesSix"_s, "passesList"_s, "tailCalls"_s, "gets"_s, "sets"_s, "traps"_s, "constructsPlainWithList"_s, "constructsClassWithList"_s })
            call(registered("run"_s), registered(caller));
        SteppingSampler::stop();
        AOT_TEST_CHECK_FOR_SOURCE(!sampler.hasFoundMistake(), name);
        AOT_TEST_CHECK_FOR_SOURCE(sampler.numberOfSamples() > 1000, name);
        AOT_TEST_CHECK_FOR_SOURCE(sampler.numberOfSamplesWithInterpretedFunctions() > 100, name);
        AOT_TEST_CHECK_FOR_SOURCE(!!sampler.numberOfPollsAtPrologues() == vm.traps().stopsAtEveryPoll(), name);
    };
    for (ASCIILiteral name : { "rest"_s, "count"_s, "restCalls"_s, "six"_s, "ping"_s, "constructs"_s, "compares"_s, "power"_s, "adds"_s, "parses"_s, "fromCharCode"_s, "interpreted"_s, "host"_s, "proxy"_s })
        checkWithCallee(name);
    const Image& image = *vm.aotState().image;
    for (uint32_t function = 0; function < image.header().counts.functions; ++function)
        AOT_TEST_CHECK(!image.prologueCheckAt(image.codeOf(function) + image.sizeOfCodeOf(function)));
    // On ARM64 a poll has no frame record, and see findTopInCompiledCode().
    if (isX86_64()) {
        vm.traps().requestStop();
        // No call leads there.
        RuntimeHooks::setLoopPollsEnabled(vm, false);
        for (ASCIILiteral name : { "even"_s, "callsItself"_s })
            checkWithCallee(name);
        vm.traps().cancelStop();
    }
    samplingProfiler->shutdown();
    AOT_TEST_CHECK(!vm.hasSamplingProfiler);
}

static void checkFrameOfCompiledFunctionBeforeItsFirstInstruction(LoadedProgram& program)
{
    VM& vm = program.vm();
    JSObject* registry = program.realms().object(program.realm(), "globalThis.registry = { }"_s);
    evaluateModuleSynchronously(program.realm(), ModuleID { 0u });
    Ref samplingProfiler = vm.createSamplingProfiler(Stopwatch::create());
    samplingProfiler->setTimingInterval(100_us);
    JSObject* host = JSNativeStdFunction::create(vm, program.realm(), 0, "host"_s, [&](JSGlobalObject*, CallFrame* callFrame) {
        std::array callees { JSValue::encode(registry->getDirect(vm, Identifier::fromString(vm, "six"_s))) };
        for (auto& stackTrace : sampleInFramesWithCallees(vm, samplingProfiler, callees, callFrame))
            AOT_TEST_CHECK(stackTrace.frames.size() == 2 && stackTrace.frames[0].displayName(vm) == "six"_s);
        return JSValue::encode(jsUndefined());
    });
    JSC::call(program.realm(), host, JSC::getCallData(host), jsUndefined(), ArgList());
    samplingProfiler->shutdown();
}

static void checkBytecodeOffsetsAtEveryInstruction(LoadedProgram& program)
{
    VM& vm = program.vm();
    JSGlobalObject* realm = program.realm();
    JSObject* registry = program.realms().object(realm, "globalThis.registry = { }"_s);
    evaluateModuleSynchronously(realm, ModuleID { 0u });
    // What is skipped makes room for the offsets of other functions.
    StringBuilder skipped;
    skipped.append("if (r.never) {"_s);
    for (unsigned i = 0; i < 40; ++i)
        skipped.append("first = first | 0;"_s);
    skipped.append('}');
    auto evaluate = [&](const String& source) {
        NakedPtr<Exception> exception;
        JSValue result = JSC::evaluate(realm, makeSource(makeStringByReplacingAll(source, "SKIPPED"_s, skipped.toString()), SourceOrigin { }, SourceTaintedOrigin::Untainted), JSValue(), exception);
        AOT_TEST_CHECK(!exception);
        return result;
    };
    evaluate(R"js(var r = Object.assign(registry, {
        callee(first) { SKIPPED return first; },
        large(first) { SKIPPED SKIPPED return first; },
        takesFour(first, b, c, d) { SKIPPED return first; },
        Constructor: function (first) { SKIPPED this.first = first; },
        throws(first) { SKIPPED +r.symbol; },
        tailCalls(first) { "use strict"; SKIPPED return r.callee(first); },
        tailCallsWithMore(first) { "use strict"; SKIPPED return r.callee(first, undefined, undefined); },
        tailCallsWithList(first) { "use strict"; SKIPPED return r.callee(...r.lists[2]); },
        next(first) { SKIPPED return { done: true }; },
        [Symbol.iterator]() { return this; },
        never: false,
        host: Object.is,
        Internal: Array,
        map: new Map,
        create: Object.create,
        symbol: Symbol(),
        text: "text",
        lists: [[], [1], [1, 2], [1, 2, 3], [1, 2, 3, 4], [1, 2, 3, 4, 5]],
        longLists: [],
        old: { property: null },
        dictionary: { },
    });
    for (let i = 0, list = []; i < 10; i++, list = [...list, 1, 1])
        r.longLists[i] = list;
    r.holder = Object.defineProperty({ }, "text", { get: r.callee, set: r.callee });
    r.hasPrivate = new class { #field; putsPrivate(first) { SKIPPED r.hasPrivate.#field = r; } };
    r.putsPrivate = r.hasPrivate.putsPrivate;
    r.takesFour(r.callee(), r.large(), new r.Constructor, r.tailCalls(), r.tailCallsWithMore(), r.tailCallsWithList(), r.next(), r.putsPrivate());
    try { r.throws(); } catch { })js"_s);
    auto registered = [&](ASCIILiteral name) {
        return registry->getDirect(vm, Identifier::fromString(vm, name));
    };
    auto call = [&](JSValue function, JSValue argument) {
        MarkedArgumentBuffer arguments;
        arguments.append(argument);
        NakedPtr<Exception> exception;
        JSC::call(realm, function, JSC::getCallData(function), jsUndefined(), arguments, exception);
        return exception;
    };
    asObject(registered("dictionary"_s))->convertToUncacheableDictionary(vm);
    Vector<JSFunction*> callees;
    MarkedArgumentBuffer codeBlocks; // The collector discards what has not run for a while.
    for (ASCIILiteral name : { "callee"_s, "large"_s, "takesFour"_s, "Constructor"_s, "throws"_s, "tailCalls"_s, "tailCallsWithMore"_s, "tailCallsWithList"_s, "next"_s, "putsPrivate"_s }) {
        callees.append(uncheckedDowncast<JSFunction>(registered(name).asCell()));
        codeBlocks.appendWithCrashOnOverflow(callees.last()->jsExecutable()->eitherCodeBlock());
    }

    [[maybe_unused]] unsigned numberOfSamplesBelowHandlers = 0;
    [[maybe_unused]] unsigned numberOfSamplesBelowTrampolines = 0;
    for (ASCIILiteral statements : {
        "r.callee(1); r.large(1); r.large(); r.takesFour(1); new r.Constructor(1); r.host(1, 2); r.map.get(1); r.map.set(1, 1);"_s,
        "r.power(1); new r.Plain(1); r.power(...r.lists[1]);"_s,
        "for (let i = 0; i < r.lists.length; i++) { const list = r.lists[i]; r.callee(...list); r.callee.apply(null, list); new r.Constructor(...list); r.host(...list); r.Internal(...list); }"_s,
        "r.tailCalls(1); r.tailCallsWithList(1);"_s,
        // With one of them the stack pointer is where it is outside of calls.
        "for (let i = 0; i < r.lists.length; i++) { const list = r.lists[i]; r.takesFour(...list); r.map.has(...list); } if (r.never) r.callee(0, 0, 0, 0, 0, 0);"_s,
        "for (let i = 0; i < r.longLists.length; i++) r.tailCallsWithMore(...r.longLists[i]); if (r.never) r.callee(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);"_s,
        "for (let i = 0; i < 4; i++) (i & 1 ? r.callee : r.takesFour)(1);"_s,
        "for (let i = 0; i < 4; i++) { r.holder.text; r.holder.text = 1; r.holder[r.text]; r.holder[r.text] = 1; }"_s,
        "for (const value of r) { } for (const value of r.lists) { } for (const key in r.old) r.old[key];"_s,
        "r.old.property = { }; r.lists[0] = []; r.putsPrivate(1);"_s,
        "r.dictionary.added = 1; delete r.dictionary.added; delete r.dictionary.absent;"_s,
        "try { throw 1; } catch { } try { r.throws(); } catch { } try { r.create(); } catch { } try { r.text(); } catch { } try { +r.symbol; } catch { } try { r.small(); } catch { } r.throws();"_s,
        "r.text | 0; r.text + first; r.text < 'a'; first % 1.5; typeof first; [first]; () => first; arguments.length; first in r; r instanceof r.Constructor;"_s,
        "with (r.old) { property; } eval(1);"_s,
    }) {
        JSValue function = evaluate(makeString("(function (first) { if (!first) return; SKIPPED "_s, statements, " })"_s));
        call(function, jsUndefined());
        Vector<JSFunction*> interpretedFunctions { uncheckedDowncast<JSFunction>(function.asCell()) };
        codeBlocks.appendWithCrashOnOverflow(interpretedFunctions.first()->jsExecutable()->eitherCodeBlock());
        interpretedFunctions.appendVector(callees);
        vm.heap.collectNow(Sync, CollectionScope::Full);
        DeferGC deferGC(vm);
        SteppingSampler sampler(vm, SteppingSampler::Checks::BytecodeOffsets, interpretedFunctions.span());
        SteppingSampler::start();
        NakedPtr<Exception> exception = call(registered("run"_s), function);
        SteppingSampler::stop();
        AOT_TEST_CHECK_FOR_SOURCE(!!exception == StringView(statements).endsWith("r.throws();"_s), statements);
        AOT_TEST_CHECK_FOR_SOURCE(!sampler.hasFoundMistake(), statements);
        AOT_TEST_CHECK_FOR_SOURCE(sampler.numberOfSamples() > 300, statements);
        numberOfSamplesBelowHandlers += sampler.numberOfSamplesBelowHandlers();
        numberOfSamplesBelowTrampolines += sampler.numberOfSamplesBelowTrampolines();
    }
#if !OS(WINDOWS)
    AOT_TEST_CHECK(numberOfSamplesBelowHandlers > 300);
    AOT_TEST_CHECK(numberOfSamplesBelowTrampolines > 300);
#endif
}
#endif

std::span<const NativeTest> compiledFrameTests()
{
    static constexpr NativeTest tests[] = {
        { "compiled-frames/trace-taken-in-an-operation"_s, testTraceTakenInAnOperation },
        { "compiled-frames/trace-taken-in-a-host-function"_s, testTraceTakenInAHostFunction },
        { "compiled-frames/trace-taken-in-interpreted-code"_s, testTraceTakenInInterpretedCode },
        { "compiled-frames/trace-across-two-entry-frames"_s, testTraceAcrossTwoEntryFrames },
        { "compiled-frames/tail-call-that-throws-before-the-callee-is-entered"_s, testTailCallThatThrowsBeforeTheCalleeIsEntered },
        { "compiled-frames/tail-call-that-throws-inside-its-callee"_s, testTailCallThatThrowsInsideItsCallee },
        { "compiled-frames/inlined-tail-call-that-throws-before-the-callee-is-entered"_s, testInlinedTailCallThatThrowsBeforeTheCalleeIsEntered },
        { "compiled-frames/inlined-tail-call-that-throws-inside-its-callee"_s, testInlinedTailCallThatThrowsInsideItsCallee },
        { "compiled-frames/inlined-tail-call-of-a-method-and-of-a-known-function"_s, testInlinedTailCallOfAMethodAndOfAKnownFunction },
        { "compiled-frames/tail-call-of-a-builtin-that-throws"_s, testTailCallOfABuiltinThatThrows },
        { "compiled-frames/no-frame-is-compiled-without-an-image"_s, testNoFrameIsCompiledWithoutAnImage },
#if ENABLE(SAMPLING_PROFILER)
        { "compiled-frames/inspector-takes-the-lock-to-start-sampling"_s, testInspectorTakesTheLockToStartSampling },
        { "compiled-frames/sampling-thread-is-gone-with-last-profiler"_s, testSamplingThreadIsGoneWithLastProfiler },
        { "compiled-frames/sampler-stops-at-frame-that-is-its-own-caller"_s, testSamplerStopsAtFrameThatIsItsOwnCaller },
        { "compiled-frames/sampler-leaves-out-call-of-what-cannot-be-called"_s, testSamplerLeavesOutCallOfWhatCannotBeCalled },
        { "compiled-frames/sampler-keeps-outermost-callee-alive"_s, testSamplerKeepsOutermostCalleeAlive },
        { "compiled-frames/proxy-that-constructs-passes-on-outermost-callee"_s, testProxyThatConstructsPassesOnOutermostCallee },
#if !USE(PLATFORM_REGISTERS_WITH_PROFILE)
        { "compiled-frames/handler-is-entered-without-bytecode-offset"_s, testHandlerIsEnteredWithoutBytecodeOffset },
#endif
        { "compiled-frames/sampler-goes-on-to-lower-stack-of-another-thread"_s, testSamplerGoesOnToLowerStackOfAnotherThread },
#endif
        { "compiled-frames/which-frames-are-shown"_s, testWhichFramesAreShown },
        { "compiled-frames/caller-of-native-frame"_s, testCallerOfNativeFrame },
#if OS(WINDOWS) && CPU(X86_64)
        { "compiled-frames/caller-of-native-frame-is-what-the-system-finds"_s, testCallerOfNativeFrameIsWhatTheSystemFinds },
        { "compiled-frames/native-frames-lead-to-fault"_s, testNativeFramesLeadToFault },
#endif
#if AOT_TESTS_CAN_STEP
        { "compiled-frames/sampled-at-every-instruction"_s, runNativeTestWithLoadedProgram<compiledFrameTests, textOfSampledProgram, checkSamplesAtEveryInstruction> },
        { "compiled-frames/sampled-before-its-first-instruction"_s, runNativeTestWithLoadedProgram<compiledFrameTests, textOfSampledProgram, checkFrameOfCompiledFunctionBeforeItsFirstInstruction> },
        { "compiled-frames/bytecode-offset-sampled-at-every-instruction"_s, runNativeTestWithLoadedProgram<compiledFrameTests, textOfSampledProgram, checkBytecodeOffsetsAtEveryInstruction> },
#endif
        { "compiled-frames/call-site-cache-makes-room-in-the-other-slot"_s, testCallSiteCacheMakesRoomInTheOtherSlot },
        { "compiled-frames/call-site-cache-grows-where-entries-push-each-other-out"_s, testCallSiteCacheGrowsWhereEntriesPushEachOtherOut },
    };
    return tests;
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
