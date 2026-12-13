#include "config.h"
#include "PyInterpreters.h"
#include "PyStaticCode.h"

#include "BytecodeStructs.h"
#include "BytecodeUseDef.h"
#include "FunctionCodeBlock.h"
#include "LLIntData.h"
#include <fcntl.h>
#include <sys/mman.h>

namespace JSC::Py {

using namespace Events;
using EventTools = Runtime::EventTools;
constexpr int profileTool = 6, traceTool = 7, numberOfEvents = BRANCH + 1;
constexpr const char* eventNames[] = { "PY_START", "PY_RESUME", "PY_RETURN", "PY_YIELD", "CALL", "LINE", "INSTRUCTION", "JUMP", "BRANCH_LEFT", "BRANCH_RIGHT", "STOP_ITERATION", "RAISE", "EXCEPTION_HANDLED", "PY_UNWIND",
    "PY_THROW", "RERAISE", "C_RETURN", "C_RAISE", "BRANCH" };
static constexpr int setOf(auto... events) { return ((1 << events) | ...); }
static JSValue disable() { return LAZY(ty().object->allocate()); }
static JSValue missing() { return LAZY(ty().object->allocate()); }
static PyTuple* toolNames() { return as<PyTuple>(UNTIL(EndOfMonitoring, newTuple(profileTool))); }
static PyTuple* callbacks() { return as<PyTuple>(UNTIL(EndOfMonitoring, newTuple(profileTool * numberOfEvents))); }

static int eventsOf(const EventTools& monitors, int tools)
{
    int result = 0;
    for (int event = 0; event < C_RETURN; ++event)
        result |= !!(monitors[event] & tools) << event;
    return result;
}
static bool changeEvents(EventTools& monitors, int tool, int events)
{
    int changed = eventsOf(monitors, 1 << tool) ^ events;
    for (int event = 0; event < C_RETURN; ++event)
        monitors[event] ^= (changed >> event & 1) << tool;
    return changed;
}
static bool needInstrumentedCode(const EventTools& monitors) { return vm().heap.isObservedByPython || divertsFrames() || (eventsOf(monitors, 0xff) & ~setOf(RAISE, PY_UNWIND, PY_THROW)); }

static int eventOf(Op op, int arg)
{
    switch (op) {
    case Op::RESUME: return arg ? PY_RESUME : PY_START;
    case Op::RETURN_VALUE: return PY_RETURN;
    case Op::YIELD_VALUE: return PY_YIELD;
    case Op::CALL: case Op::CALL_KW: case Op::CALL_FUNCTION_EX: case Op::LOAD_SUPER_ATTR: return CALL;
    case Op::JUMP_FORWARD: case Op::JUMP_BACKWARD: return JUMP;
    case Op::FOR_ITER: case Op::NOT_TAKEN: return BRANCH_LEFT;
    case Op::END_FOR: case Op::END_SEND: return STOP_ITERATION;
    default: return isConditionalJump(op) || op == Op::POP_ITER || op == Op::END_ASYNC_FOR ? BRANCH_RIGHT : -1;
    }
}

struct CodeMonitoring : JSCell {
    PY_CELL(CodeMonitoring, JSCell)
    PY_FIELDS(Unowned<PyCode*>, code)
    CodeMonitoring(VM& vm, Structure* structure) : Base(vm, structure) { }
    struct Unit { // op_py_instrument does nothing if this is all zero.
        uint8_t tools;
        uint8_t lineTools;
        uint8_t instructionTools;
        bool needsAttention;
    };
    struct Facts {
        int line;
        int start; // Before any EXTENDED_ARG.
        bool startsLine;
        bool isHandler;
        Op opener; // Of a call, once known.
        bool repeatsLine; // RESUME does, unless it was last executed without an event.
        bool hasCalledC;
    };
    Unit* units() { return reinterpret_cast<Unit*>(this + 1); }
    Facts* facts() { return reinterpret_cast<Facts*>(units() + code->unitCount() + 2); }
    Op opAt(int unit) { return static_cast<Op>(code->code->data()[unit * 2]); }
    int after(int unit) { return opAt(unit) == Op::EXTENDED_ARG ? unit + 1 : code->instructionAt(unit).next; }

    static CodeMonitoring* of(PyCode* code)
    {
        if (code->monitoring)
            return code->monitoring;
        size_t size = (code->unitCount() + 2) * (sizeof(Unit) + sizeof(Facts));
        auto* self = makeCell<CodeMonitoring>(plainCellStructure<CodeMonitoring>(), sizeof(CodeMonitoring) + size);
        self->code = code;
        memset(self->units(), 0, size);
        Facts* facts = self->facts();
        std::fill_n(facts, code->unitCount() + 2, Facts { -1 });
        for (PyCode::Ranges ranges(code); ranges.next();)
            std::fill(facts + std::min(ranges.start / 2, code->unitCount()), facts + std::min(ranges.end / 2, code->unitCount()), Facts { ranges.position.line });
        auto markTarget = [&](int unit, Op unless) { return isValidIndex(unit, code->unitCount()) && (facts[unit].startsLine |= facts[unit].line >= 0 && self->opAt(unit) != unless, true); };
        for (int unit = code->firstTraceable, line = -1; unit < code->unitCount(); unit = self->after(unit)) {
            Op op = self->opAt(unit);
            facts[unit].start = unit && self->opAt(unit - 1) == Op::EXTENDED_ARG ? facts[unit - 1].start : unit;
            self->units()[unit].needsAttention = facts[unit].repeatsLine = op == Op::RESUME;
            if (op != Op::END_ASYNC_FOR && op != Op::END_FOR && op != Op::END_SEND && op != Op::RESUME && op != Op::POP_ITER)
                facts[unit].startsLine |= std::exchange(line, facts[unit].line) != facts[unit].line && line >= 0;
            if (has(op, HasJump) && op != Op::END_ASYNC_FOR)
                markTarget(code->instructionAt(facts[unit].start).jumpTarget() + (op == Op::FOR_ITER || op == Op::SEND), Op::POP_ITER);
        }
        for (auto& handler : code->handlers()) {
            if (markTarget(handler.target, Op::END_ASYNC_FOR))
                facts[handler.target].isHandler = true;
        }
        return code->monitoring = self;
    }
    void update()
    {
        for (int tool = 0; tool <= traceTool; ++tool) {
            if (toolVersions[tool] != rt().toolVersions[tool])
                changeEvents(local, tool, 0);
        }
        bool wasRestarted = rt().lastRestartVersion > std::exchange(version, rt().monitoringVersion);
        EventTools old = active;
        std::ranges::transform(local, rt().monitors, active.begin(), std::bit_or());
        auto apply = [&](uint8_t& tools, int event) { tools = wasRestarted ? active[event] : (tools | ~old[event]) & active[event]; };
        bool isNeeded = needInstrumentedCode(active);
        hasHadSeveralTools |= std::ranges::any_of(active, [](uint8_t tools) { return tools & (tools - 1); });
        for (int unit = code->firstTraceable; unit < code->unitCount(); unit = after(unit)) {
            Op op = opAt(unit);
            if (int event = eventOf(op, code->code->data()[unit * 2 + 1]); event >= 0)
                apply(units()[unit].tools, event);
            if (facts()[unit].startsLine)
                apply(units()[unit].lineTools, LINE);
            if (op != Op::RESUME)
                apply(units()[unit].instructionTools, INSTRUCTION);
            else
                facts()[unit].repeatsLine |= !!units()[unit].tools;
            units()[unit].needsAttention = !isNeeded || rt().asksForMemory || op == Op::RESUME || op == Op::RERAISE || facts()[unit].isHandler || facts()[unit].hasCalledC || (op == Op::FOR_ITER && (active[STOP_ITERATION] | active[RAISE]));
        }
    }
    void updateIfOutdated()
    {
        if (version != rt().monitoringVersion)
            update();
    }
    uint8_t& toolsAfterCall(int unit) { return hasHadSeveralTools ? units()[unit].tools : active[CALL]; }
    EventTools local { };
    EventTools active { };
    std::array<unsigned, 8> toolVersions { };
    unsigned version { 0 };
    bool hasHadSeveralTools { false };
};
static_assert(sizeof(CodeMonitoring) == offsetOfMonitoredUnits);

JSCell* monitoringIfInstrumented(PyCode* code)
{
    bool isNeeded = hasEverMonitored() && !(code->flags & CO_NO_MONITORING_EVENTS) && (needInstrumentedCode(rt().monitors) || (code->monitoring && needInstrumentedCode(code->monitoring->local)));
    return isNeeded || code == rt().codeToInstrument ? CodeMonitoring::of(code) : nullptr;
}

// Moving between plain and instrumented code

static std::span<const int> table(auto* codeBlock, LinkedCode::Table table) { return spanReinterpretCast<const int>(LinkedCode::table(codeBlock, table)->span()); }
bool isInstrumented(const CodeBlock* codeBlock) { return LinkedCode::table(codeBlock, LinkedCode::Sites); }
static Register& previousSite(CallFrame* callFrame) { return callFrame->uncheckedR(callFrame->codeBlock()->scopeRegister()); }
static bool goTo(CallFrame* callFrame, unsigned offset) { return callFrame->setCallSiteIndex(CallSiteIndex(BytecodeIndex(offset))), true; }

static void drop(CodeBlock* codeBlock)
{
    LinkedCode* linked = LinkedCode::of(codeBlock);
    linked->keepTranslation(linked->formOf(codeBlock->ownerExecutable()), isInstrumented(codeBlock), codeBlock->unlinkedCodeBlock());
    if (JITCode::isOptimizingJIT(codeBlock->jitType()))
        codeBlock->jettison(Profiler::JettisonDueToDebuggerStepping);
    codeBlock->ownerExecutable()->installCode(vm(), nullptr, FunctionCode, CodeSpecializationKind::CodeForCall, Profiler::JettisonDueToDebuggerStepping);
}
static void dropIfOfTheWrongKind(CodeBlock* codeBlock) { isInstrumented(codeBlock) == !!monitoringIfInstrumented(LinkedCode::of(codeBlock)->code) ? void() : drop(codeBlock); }

static CodeBlock* replacementFor(CodeBlock* old)
{
    auto* executable = uncheckedDowncast<FunctionExecutable>(old->ownerExecutable());
    if (CodeBlock* installed = executable->codeBlockForCall())
        dropIfOfTheWrongKind(installed);
    CodeBlock* result;
    executable->prepareForExecution<FunctionExecutable>(vm(), newCallee(LinkedCode::of(old), LinkedCode::of(old)->formOf(executable), nullptr), global(), CodeSpecializationKind::CodeForCall, result);
    return vm().writeBarrier(result->baselineAlternative()), result->baselineAlternative();
}

void returnToInterpreter(CallFrame* callee)
{
    setReturnPC(callee, LLInt::getCodePtr<JSEntryPtrTag>(frameLayoutOf(callee->callerFrame())->frameOfCallee ? py_complete_instruction_trampoline : py_complete_special_call_trampoline).untaggedPtr());
}

static auto copiesAt(auto* codeBlock, unsigned offset) { return std::ranges::equal_range(spanReinterpretCast<const LinkedCode::Copy>(LinkedCode::table(codeBlock, LinkedCode::Copies)->span()), offset, { }, &LinkedCode::Copy::offset); }
static bool goToWithCopies(CallFrame* callFrame, unsigned offset)
{
    for (auto& entry : copiesAt(callFrame->codeBlock(), offset))
        callFrame->uncheckedR(entry.copy) = callFrame->uncheckedR(entry.variable);
    return goTo(callFrame, offset);
}
static size_t indexOfInstruction(CallFrame* callFrame)
{
    size_t index = 0;
    for (auto instruction = callFrame->codeBlock()->instructions().at(0); instruction.offset() < callFrame->bytecodeIndex().offset(); instruction = instruction.next())
        ++index;
    return index;
}
static unsigned startOfSite(UnlinkedCodeBlock* codeBlock, size_t index)
{
    auto sites = table(codeBlock, LinkedCode::Sites);
    auto instruction = codeBlock->instructions().at(sites[index - 1]).next();
    unsigned result = instruction.offset();
    for (; static_cast<int>(instruction.offset()) < sites[index]; instruction = instruction.next())
        result = instruction->is<OpPyInstrument>() || instruction->is<OpMov>() || instruction->is<OpPyJis>() ? result : instruction.next().offset();
    return result;
}

static bool moveToInstrumentedCode(CallFrame* callFrame, CallFrame* callee)
{
    CodeBlock* old = callFrame->codeBlock();
    PyCode* code = LinkedCode::of(old)->code;
    CodeMonitoring::of(code)->updateIfOutdated();
    TRY(!isInstrumented(old) && !JITCode::isOptimizingJIT(old->jitType()) && monitoringIfInstrumented(code));
    size_t index = indexOfInstruction(callFrame);
    previousSite(callFrame) = JSValue(old); // What the frame is in the middle of may still use it.
    callFrame->setCodeBlock(replacementFor(old));
    auto sites = table(callFrame->codeBlock(), LinkedCode::Sites);
    if (index && rt().framesBeforeInstruction.contains(callFrame)) {
        previousSite(callFrame) = jsNumber(std::max(lastiAt(LinkedCode::table(callFrame->codeBlock(), LinkedCode::Locations)->span(), sites[index - 1]), 0) * 2);
        return goToWithCopies(callFrame, startOfSite(callFrame->codeBlock()->unlinkedCodeBlock(), index));
    }
    goToWithCopies(callFrame, sites[index]);
    if (callee && !completesSpecialCall(callee))
        returnToInterpreter(callee);
    return true;
}

bool instrumentAfterExit(CallFrame* callFrame, CallFrame* callee)
{
    TRY(hasEverMonitored());
    Exception* exception = vm().exceptionForInspection();
    rt().clearException();
    bool didMove = moveToInstrumentedCode(callFrame, callee);
    TRY(exception);
    rt().setException(exception);
    TRY(didMove && !callee);
    vm().targetInterpreterPCForThrow = callFrame->currentVPC();
    previousSite(callFrame) = jsNumber(rt().caughtLasti * 2);
    return true;
}

void willAssignVariable(CallFrame* target, VirtualRegister variable)
{
    CodeBlock* old = target->codeBlock();
    LinkedCode* linked = LinkedCode::of(old);
    TRY_VOID(!isInstrumented(old) && !(linked->code->flags & CO_NO_MONITORING_EVENTS) && !target->currentVPC()->is<OpCatch>());
    for (Unwinding* unwinding = rt().life.unwinding; unwinding; unwinding = unwinding->previous)
        TRY_VOID(unwinding->callFrame != target);
    DeferGC deferGC(vm());
    auto restore = makeScopeExit([exception = vm().exceptionForInspection()] { exception ? rt().setException(exception) : clearError(); });
    rt().clearException();
    CodeBlock* installed = old->replacement();
    {
        SetForScope forces(rt().codeToInstrument, linked->code.get());
        auto* translation = TRY_VOID(translate(linked, linked->formOf(old->ownerExecutable())));
        linked->keepTranslation(linked->formOf(old->ownerExecutable()), true, translation);
        size_t index = indexOfInstruction(target);
        unsigned offset = index && rt().framesBeforeInstruction.contains(target) ? startOfSite(translation, index) : table(translation, LinkedCode::Sites)[index];
        TRY_VOID(std::ranges::contains(copiesAt(translation, offset), variable, &LinkedCode::Copy::variable));
        linked->code->monitoring->update();
        forEachRunningFrame([&](CallFrame* callFrame, CallFrame* callee) { callFrame == target && moveToInstrumentedCode(callFrame, callee); });
    }
    installed ? old->ownerExecutable()->installCode(installed->baselineAlternative()) : dropIfOfTheWrongKind(target->codeBlock());
}

static bool eventsDidChange(bool isMoreCodeInstrumented, void (*visit)(CodeBlock*) = dropIfOfTheWrongKind)
{
    DeferGC deferGC(vm());
    Vector<CodeBlock*> installed;
    if (isMoreCodeInstrumented) {
        vm().heap.forEachCodeBlock([&](CodeBlock* codeBlock) {
            if (codeBlock->isPython() && !isInstrumented(codeBlock) && codeBlock->replacement() == codeBlock)
                installed.append(codeBlock);
        });
    }
    std::ranges::for_each(installed, visit);
    if (isMoreCodeInstrumented) {
        rt().exitsNeedAttention = true;
        discardOptimizedCode();
    }
    forEachRunningFrame([](CallFrame* callFrame, CallFrame* callee) { moveToInstrumentedCode(callFrame, callee); });
    return true;
}

// Code learns of tools when it runs.
void willRunGenerator(PyCode* code) { hasEverMonitored() ? CodeMonitoring::of(code)->updateIfOutdated() : void(); }
bool isUnwindingMonitored(PyCode* code)
{
    auto* data = code->monitoring.get();
    return hasEverMonitored() && !rt().tracingDepth && (data && data->version && needInstrumentedCode(rt().monitors) ? data->active[PY_UNWIND] : rt().monitors[PY_UNWIND] || (data && data->local[PY_UNWIND]));
}
void instrumentationDidChange(bool mayBeMore) { eventsDidChange(++rt().monitoringVersion && mayBeMore); }

// Names for machine code

static Lock namesLock;
static FILE *mapOfNames, *dumpOfCode;
static bool dumpsCode, keepsNamesAfterFork;
bool namesMachineCode;
static FILE* openForProfiler(const char* pattern, int flags)
{
    char path[64];
    snprintf(path, sizeof(path), pattern, getpid());
    return fdopen(open(path, flags | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600), "a");
}
API(PyUnstable_PerfMapState_Init)() { return !!(mapOfNames = openForProfiler("/tmp/perf-%d.map", O_WRONLY | O_APPEND)); }
API(PyUnstable_PerfMapState_Fini)() { fclose(TRY_VOID(std::exchange(mapOfNames, nullptr))); }
API(PyUnstable_WritePerfMapEntry)(uintptr_t start, size_t size, const char* name) { return (mapOfNames || PyUnstable_PerfMapState_Init_()) && (fprintf(mapOfNames, "%zx %zx %s\n", start, size, name), !fflush(mapOfNames)); }
API(PyUnstable_CopyPerfMapFile)(const char* path) -> bool
{
    FILE* file = TRY(mapOfNames || PyUnstable_PerfMapState_Init_() ? fopen(path, "r") : nullptr);
    return fputs(readRest(file).c_str(), mapOfNames), fclose(file), !fflush(mapOfNames);
}
API(PyUnstable_PerfTrampoline_SetPersistAfterFork)(int keeps) { return keepsNamesAfterFork = keeps, keeps; }
static void nameCode(PyCode* code, void* start, size_t size)
{
    auto text = [](JSValue name) { return std::string(textOf(asBytes(implOf(asStr(name))->tryGetUTF8(StrictConversion).value_or(UTF8CString()).span()))); };
    std::string name = "py::" + text(code->qualname) + ':' + text(code->filename);
    Locker locker { namesLock };
    if (!dumpsCode)
        return void(PyUnstable_WritePerfMapEntry_(std::bit_cast<uintptr_t>(start), size, name.c_str()));
    static uint64_t count;
    uint64_t now = monotonicTime(), process = getpid(), header[] = { 0x1'4a695444, 40 | (isX86() ? 62ULL : 183ULL) << 32, process << 32, now, 0 };
    if (!dumpOfCode)
        mmap(nullptr, pageSize(), PROT_READ | PROT_EXEC, MAP_PRIVATE, fileno(TRY_VOID(dumpOfCode = openForProfiler("/tmp/jit-%d.dump", O_RDWR | O_TRUNC))), 0), fwrite(header, sizeof(header), 1, dumpOfCode);
    uint64_t record[] = { (57 + name.size() + size) << 32, now, process | nativeThreadID() << 32, std::bit_cast<uint64_t>(start), std::bit_cast<uint64_t>(start), size, ++count };
    fwrite(record, sizeof(record), 1, dumpOfCode), fwrite(name.c_str(), name.size() + 1, 1, dumpOfCode), fwrite(start, size, 1, dumpOfCode), fflush(dumpOfCode);
}
void didInstallCode(CodeBlock* codeBlock) { JITCode::isJIT(codeBlock->jitType()) ? nameCode(LinkedCode::of(codeBlock)->code, codeBlock->jitCode()->start(), codeBlock->jitCode()->size()) : void(); }
// What interpreted code is called through. It calls its fourth argument.
static unsigned eraOfNames;
static void* trampolineOf(PyCode* code)
{
    static std::span<uint32_t> unused;
    constexpr std::array<uint32_t, 5> x86 { 0xe5894855, 0xc35dd1ff }, arm { 0xa9bf7bfd, 0x910003fd, 0xd63f0060, 0xa8c17bfd, 0xd65f03c0 };
    if (code->eraOfTrampoline == eraOfNames && code->trampoline)
        return code->trampoline;
    if (Locker locker { namesLock }; unused.empty()) {
        unused = { static_cast<uint32_t*>(mmap(nullptr, 64 * KB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)), 16 * KB };
        for (size_t i = 0; i < unused.size(); i += 8)
            std::ranges::copy(isX86() ? x86 : arm, &unused[i]);
        mprotect(unused.data(), 64 * KB, PROT_READ | PROT_EXEC), MacroAssembler::cacheFlush(unused.data(), 64 * KB);
    }
    nameCode(code, code->trampoline = std::exchange(unused, unused.subspan(8)).data(), sizeof(arm));
    return code->eraOfTrampoline = eraOfNames, code->trampoline;
}
API(PyUnstable_PerfTrampoline_CompileCode)(PyCode* code) { trampolineOf(code); }
bool nameMachineCode(int format)
{
    dumpsCode = format == 2;
    return std::exchange(namesMachineCode, format) == !!format || (descriptorWillChange(), eventsDidChange(++rt().monitoringVersion, drop));
}
void namesDidFork()
{
    PyUnstable_PerfMapState_Fini_();
    if (dumpOfCode = nullptr; keepsNamesAfterFork)
        nameMachineCode(0), PyUnstable_CopyPerfMapFile_(("/tmp/perf-" + std::to_string(getppid()) + ".map").c_str());
    else if (++eraOfNames; std::exchange(namesMachineCode, false))
        nameMachineCode(1 + dumpsCode);
}

// Evaluation of frames by others

bool mayCompile(const CodeBlock* codeBlock) { return codeBlock->vm().pythonRuntime->config.usesJIT && !isInstrumented(codeBlock); }
bool divertsFrames() { return rt().frameEvaluator || (namesMachineCode && !rt().config.usesJIT); }
bool isDiverted(CallFrame* callFrame) { return hasEverMonitored() && callFrame->bytecodeIndex().offset() == 1 && isInstrumented(callFrame->codeBlock()) && !isTypeCell(callFrame->jsCallee()); }
API(_PyEval_EvalFrameDefault)(void*, PyFrame* frame, int throws) -> JSValue
{
    if (frame != rt().diverted.first || (throws && !frame->generator))
        return throws ? addTraceback(currentError(), frame, 0), JSValue() : evalCode(frame->code, frame->function->globals, frame->locals.get() ?: frame->function->globals.get());
    CallFrame* callFrame = rt().diverted.second;
    Vector<JSValue, 16> arguments(Values(callFrame->addressOfArgumentsStart() + 1, callFrame->argumentCount() - 1));
    arguments.grow(arguments.size() + 2 * (callFrame->codeBlock()->unlinkedCodeBlock()->pythonArgumentCountIncludingThis() == UINT_MAX));
    SetForScope isEvaluating(rt().isEvaluatingDiverted, true);
    return frame->generator ? resume(frame->generator, callFrame->uncheckedArgument(0)) : enter(as<PyCallee>(callFrame->jsCallee()), isFunction(callFrame->jsCallee()) ? None : callFrame->thisValue(), arguments.span());
}
extern "C" uintptr_t _PyEval_EvalFrameDefault(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
API(_PyInterpreterState_GetEvalFrameFunc)(Runtime* runtime) { return runtime->frameEvaluator ?: reinterpret_cast<void*>(_PyEval_EvalFrameDefault); }
API(_PyInterpreterState_SetEvalFrameFunc)(Runtime* runtime, void* function)
{
    runtime->frameEvaluator = function == _PyEval_EvalFrameDefault ? nullptr : function, runtime->evaluatorAllowsSpecialization = false;
    inInterpreter(runtime, [] { descriptorWillChange(), instrumentationDidChange(true); });
}
API(_PyInterpreterState_SetEvalFrameAllowSpecialization)(Runtime* runtime, int allows) { runtime->evaluatorAllowsSpecialization = allows; }
API(_PyInterpreterState_IsSpecializationEnabled)(Runtime* runtime) -> int { return !runtime->frameEvaluator || runtime->evaluatorAllowsSpecialization; }
JSValue divert()
{
    CallFrame* callFrame = vm().topCallFrame;
    Form form = frameLayoutOf(callFrame)->form;
    auto* generator = form == Form::Resume ? as<PyGenerator>(callFrame->thisValue()) : nullptr;
    if (std::exchange(rt().isEvaluatingDiverted, false) || !(rt().frameEvaluator || namesMachineCode) || (generator && generator->stateValue() < 0))
        return rt().dictSymbol;
    prepareForExtensions();
    PyFrame* frame = generator ? frameOf(generator) : newDetachedFrame(as<PyCallee>(callFrame->jsCallee())->function, form == Form::Body ? callFrame->thisValue() : JSValue());
    SetForScope diverted(rt().diverted, std::pair { frame, callFrame });
    void* evaluator = _PyInterpreterState_GetEvalFrameFunc_(currentRuntime);
    return decRef(callC(namesMachineCode ? trampolineOf(frame->code) : evaluator, rt().thread, frame, generator && !callFrame->uncheckedArgument(0), evaluator));
}

constexpr int isMarkedSite = 1 << 30;
std::pair<EncodedJSValue, EncodedJSValue> markInstruction(CallFrame* callFrame, bool changes)
{
    TRY(isInstrumented(callFrame->codeBlock()));
    JSValue old = previousSite(callFrame).jsValue();
    if (old.isInt32() && changes)
        previousSite(callFrame) = jsNumber(old.asInt32() | isMarkedSite);
    return { JSValue::encode(old), previousSite(callFrame).encodedJSValue() };
}

bool completeInstruction(JSValue result)
{
    TRY(!hasError());
    CallFrame* callFrame = vm().topCallFrame;
    CodeBlock* codeBlock = callFrame->codeBlock();
    auto instruction = codeBlock->instructions().at(callFrame->bytecodeIndex());
    if (instruction->is<OpEnter>())
        return true;
    if (auto info = isInstrumented(codeBlock) ? frameInfoAt() : std::nullopt; info && info->callFrame == callFrame)
        release(std::exchange(previousSite(callFrame), jsNumber(info->lasti * 2)).jsValue());
    auto jump = [&](auto bytecode) { return goTo(callFrame, instruction.offset() + (bytecode.m_targetLabel.target() ?: codeBlock->outOfLineJumpOffset(instruction.offset()))); };
    if (!result)
        return jump(instruction->as<OpPyForIter>());
    if (instruction->is<OpPyJcompare>() && (instruction->as<OpPyJcompare>().m_mask & (result.isTrue() ? JumpIfTrue : JumpIfFalse)))
        return jump(instruction->as<OpPyJcompare>());
    if (instruction->opcodeID() == (result.isTrue() ? op_py_jtrue : op_py_jfalse))
        return result.isTrue() ? jump(instruction->as<OpPyJtrue>()) : jump(instruction->as<OpPyJfalse>());
    computeDefsForBytecodeIndexImpl(0, instruction.ptr(), noCheckpoints, [&](VirtualRegister destination) {
        if (result && result != Runtime::isStored() && !instruction->is<OpPyStore>() && !instruction->is<OpPyUnbind>())
            callFrame->uncheckedR(destination) = std::exchange(result, { });
    });
    return goTo(callFrame, instruction.next().offset());
}

JSValue monitoredCall(CallFrame* callFrame) { return isInstrumented(callFrame->codeBlock()) ? previousSite(callFrame).jsValue() : JSValue(); }

// Where the entries of the stack are before an instruction.
struct State {
    State(CallFrame* callFrame, int unit) : callFrame(callFrame), data(table(callFrame->codeBlock(), LinkedCode::States)) { skip(data, data[unit]); }
    int depth() const { return data[3]; }
    VirtualRegister registerAt(int position) const { return VirtualRegister(data[4 + position * 2]); }
    JSValue at(int position) const { return callFrame->r(registerAt(position)).jsValue(); }
    JSValue peek(int distance) const { return at(depth() - distance); }
    bool isThis(int distance) const { return data[5 + (depth() - distance) * 2] / 2 == static_cast<int>(EntryKind::This); }
    bool owns(int position) const { return data[5 + position * 2] & 1; }
    // The others die.
    void moveTo(const State& target, int count) const
    {
        Vector<JSValue, 16> values(depth(), [&](size_t position) { return at(position); });
        for (int position = depth(); position--;) {
            if (position < count && target.owns(position))
                retain(values[position]);
            if (owns(position))
                callFrame->uncheckedR(registerAt(position)) = JSValue(), releaseInOrder(values[position]);
        }
        for (int position = 0; position < count; ++position) {
            if (VirtualRegister destination = target.registerAt(position); destination.isLocal() && destination.toLocal() >= static_cast<int>(callFrame->codeBlock()->numVars()))
                callFrame->uncheckedR(destination) = values[position];
        }
    }
    void moveToHandlerOf(const State& culprit) const
    {
        if ((rt().isReadyForHandler = culprit.data[1]))
            return moveTo(State(callFrame, culprit.data[1]), culprit.data[2]);
        moveTo(*this, 0);
        for (int position = culprit.depth(); position--;)
            culprit.owns(position) ? void(callFrame->uncheckedR(culprit.registerAt(position)) = JSValue()) : void();
    }
    CallFrame* callFrame;
    std::span<const int> data;
};

// Events

struct PyNativeTracer : PyObject {
    PY_CELL(PyNativeTracer, PyObject)
    PY_FIELDS(JSValue, object)
    static PyNativeTracer* from(JSValue value) { return value && value.inherits<PyNativeTracer>() ? as<PyNativeTracer>(value) : nullptr; }
    JSValue call(PyFrame* frame, JSString* what, JSValue argument)
    {
        std::array names { ID(call), ID(exception), ID(line), ID(return), ID(c_call), ID(c_exception), ID(c_return), ID(opcode) };
        return noneIf(!static_cast<int>(callC(function, toC(object), frame, std::ranges::find(names, what) - names.begin(), toC(argument))));
    }
    void* function;
};
PY_TYPE(native_tracer, "native_tracer", PyNativeTracer, object, HaveGC | DisallowInstantiation | ImmutableType)
JSValue objectOfTracer(JSValue tracer) { return orNone(PyNativeTracer::from(tracer) ? PyNativeTracer::from(tracer)->object.get() : tracer); }
template<auto set, bool inAllThreads> static void setNativeTracer(void* function, Optional object)
{
    auto* tracer = make<PyNativeTracer>(TYPE(native_tracer));
    if (tracer->object = object; !set((tracer->function = function) ? tracer : nullptr, inAllThreads))
        reportUnraisable("Exception ignored in PyEval_Set%s%s", set == setTraceFunction ? "Trace" : "Profile", inAllThreads ? "AllThreads" : "");
}
EXPORT(PyEval_SetTrace, setNativeTracer<setTraceFunction, false>) EXPORT(PyEval_SetTraceAllThreads, setNativeTracer<setTraceFunction, true>)
EXPORT(PyEval_SetProfile, setNativeTracer<setProfileFunction, false>) EXPORT(PyEval_SetProfileAllThreads, setNativeTracer<setProfileFunction, true>)

static JSValue callProfileFunction(Event event, Values args)
{
    JSValue argument = event == PY_RETURN || event == PY_YIELD ? args[2] : None;
    if (event == CALL || event >= C_RETURN) {
        argument = isExactly(args[2], ty().method_descriptor) && args[3] != missing() ? TRY(ty().method_descriptor->tp_descr_get(args[2], args[3], typeOf(args[3]))) : args[2];
        TRY_OR(return None, isBuiltin(argument));
    }
    JSString* what = event == CALL ? ID(c_call) : event == C_RETURN ? ID(c_return) : event == C_RAISE ? ID(c_exception) : event <= PY_RESUME || event == PY_THROW ? ID(call) : ID(return);
    if (auto* native = PyNativeTracer::from(rt().profileFunction))
        return native->call(currentFrame(), what, event == PY_UNWIND ? JSValue() : argument);
    if (!rt().profileFunction || SUCCEEDS(call(rt().profileFunction, currentFrame(), what, argument)))
        return settle(), None;
    ErrorSaver saver;
    return setProfileFunction({ }, false), JSValue();
}

static JSValue callTraceFunction(CodeMonitoring* data, Event event, Values args)
{
    if (!rt().traceFunction && event != INSTRUCTION)
        return None;
    int line = event == LINE ? args[1].asInt32() : event == JUMP ? data->facts()[args[2].asInt32() / 2].line : 0;
    if (event == JUMP && (args[2].asInt32() > args[1].asInt32() || line != data->facts()[args[1].asInt32() / 2].line))
        return disable();
    PyFrame* frame = currentFrame();
    if (event == INSTRUCTION && (!rt().traceFunction || !frame->traceOpcodes))
        return noneIf(setOpcodeTrace(frame, false));
    bool isCall = event <= PY_RESUME || event == PY_THROW, isLine = event == LINE || event == JUMP, isError = event == RAISE || event == STOP_ITERATION;
    TRY(isLine || !frame->traceOpcodes || setOpcodeTrace(frame, true));
    auto* native = PyNativeTracer::from(rt().traceFunction);
    JSValue function = noted(isCall || native ? rt().traceFunction.get() : frame->trace);
    if (!function || (isLine && (!frame->traceLines || line < 0)))
        return None;
    frame->lineOverride = line;
    JSString* what = isCall ? ID(call) : isLine ? ID(line) : isError ? ID(exception) : event == INSTRUCTION ? ID(opcode) : ID(return);
    JSValue argument = isError ? tupleOf(typeOf(args[2]), args[2], orNone(as<PyException>(args[2])->traceback)) : event == PY_RETURN || event == PY_YIELD ? args[2] : None;
    JSValue result = native ? native->call(frame, what, event == PY_UNWIND ? JSValue() : argument) : call(function, frame, what, argument);
    if (frame->lineOverride = 0; native)
        return result;
    if (ErrorSaver saver; !result)
        setTraceFunction({ }, false);
    if (!isNone(result))
        frame->trace = result;
    return forgetOnce(function), settle(), noneIf(!!result);
}

static bool fireIn(JSValue code, CodeMonitoring* data, Event event, uint8_t& enabled, int position, auto... rest)
{
    JSValue args[] = { code, jsNumber(position), rest... };
    for (unsigned tools = data && rt().tracingDepth ? 0 : enabled & (data ? 0xff : (1 << profileTool) - 1), mark = pool.size; tools; drainPool(mark), settle()) {
        int tool = std::bit_width(tools) - 1;
        tools ^= 1 << tool;
        SetForScope tracing(rt().tracingDepth, 1), handling(rt().currentEvent, event);
        JSValue callback = tool < profileTool ? callbacks()->data()[tool * numberOfEvents + event] : JSValue();
        if (callback && isExactly(callback, ty().cell) && (!data || data->units()[position / 2].tools))
            callback = as<PyCell>(callback)->value;
        JSValue result = TRY(tool == traceTool ? callTraceFunction(data, event, args) : tool == profileTool ? callProfileFunction(event, args) : !callback ? None : isExactly(callback, ty().cell) ? disable() : apply(callback, Args(args)));
        if (result != disable())
            continue;
        if (event >= (data ? C_RETURN : RAISE))
            return callbacks()->set(tool * numberOfEvents + event, { }), valueError("Cannot disable %s events. Callback removed.", eventNames[event]);
        enabled = event < RAISE ? enabled & ~(1 << tool) : rt().monitors[event] | (data->local[event] &= ~(1 << tool));
    }
    return true;
}

static bool fire(CodeMonitoring* data, Event event, uint8_t& enabled, int position, auto... rest) { PoolScope poolScope; return fireIn(data->code.get(), data, event, enabled, position, rest...); }

API(PyMonitoring_EnterScope)(uint8_t (*states)[2], uint64_t* version, const uint8_t* events, ssize count)
{
    for (ssize i = std::exchange(*version, rt().monitoringVersion) == rt().monitoringVersion ? 0 : count; i--;)
        *states[i] = rt().monitors[events[i] < C_RETURN ? events[i] : events[i] == BRANCH ? BRANCH_RIGHT : CALL];
}
API(PyMonitoring_ExitScope)() { }
template<Event event, typename... Rest> static bool fireFromC(uint8_t* state, JSValue code, int offset, Rest... rest) { return offset < 0 ? valueError("offset must be non-negative") : fireIn(code, nullptr, event, *state, offset, rest...); }
template<Event event> static bool fireErrorFromC(uint8_t* state, JSValue code, int offset)
{
    JSValue error = TRY(takeError() ?: valueError("Firing event %d with no exception set", event));
    return fireFromC<event>(state, code, offset, error) && (restoreError(error), true);
}
API(_PyMonitoring_FireLineEvent)(uint8_t* state, JSValue code, int offset, int line) { return fireFromC<LINE>(state, code, offset < 0 ? offset : line); }
API(_PyMonitoring_FireStopIterationEvent)(uint8_t* state, JSValue code, int offset, JSValue value) { return raiseObject(ty().StopIteration, value), fireFromC<STOP_ITERATION>(state, code, offset, JSValue(takeError())); }
#define DEFINE(name, ...) EXPORT(_PyMonitoring_Fire##name##Event, __VA_ARGS__)
DEFINE(PyStart, fireFromC<PY_START>) DEFINE(PyResume, fireFromC<PY_RESUME>) DEFINE(PyReturn, fireFromC<PY_RETURN, JSValue>) DEFINE(PyYield, fireFromC<PY_YIELD, JSValue>) DEFINE(Call, fireFromC<CALL, JSValue, JSValue>)
DEFINE(Jump, fireFromC<JUMP, JSValue>) DEFINE(Branch, fireFromC<BRANCH_RIGHT, JSValue>) DEFINE(BranchRight, fireFromC<BRANCH_RIGHT, JSValue>) DEFINE(BranchLeft, fireFromC<BRANCH_LEFT, JSValue>)
DEFINE(CReturn, fireFromC<C_RETURN, JSValue>) DEFINE(PyThrow, fireErrorFromC<PY_THROW>) DEFINE(Raise, fireErrorFromC<RAISE>) DEFINE(Reraise, fireErrorFromC<RERAISE>)
DEFINE(ExceptionHandled, fireErrorFromC<EXCEPTION_HANDLED>) DEFINE(CRaise, fireErrorFromC<C_RAISE>) DEFINE(PyUnwind, fireErrorFromC<PY_UNWIND>)
#undef DEFINE

static bool fireStopIteration(CodeMonitoring* data, Event event, uint8_t& enabled, int unit, JSValue value)
{
    if (!enabled)
        return true;
    raiseObject(ty().StopIteration, value);
    return fire(data, event, enabled, unit * 2, JSValue(takeError()));
}

void monitorError(Event event, const FrameInfo& info)
{
    PoolScope poolScope;
    if (!hasEverMonitored() || (info.code->flags & CO_NO_MONITORING_EVENTS)) [[likely]]
        return;
    JSValue call;
    if ((event == C_RAISE || event == PY_THROW) && isInstrumented(info.callFrame->codeBlock()))
        call = noteOwned(std::exchange(previousSite(info.callFrame), jsNumber(info.lasti * 2)).jsValue());
    if (rt().tracingDepth || (event == C_RAISE ? !call || !isTuple(call) : !rt().monitors[event] && !info.code->monitoring))
        return;
    auto* data = CodeMonitoring::of(info.code);
    data->updateIfOutdated();
    uint8_t& tools = event == C_RAISE ? data->toolsAfterCall(info.lasti / 2) : data->active[event];
    bool isUnwound = rt().life.unwinding && rt().life.unwinding->callFrame == info.callFrame;
    int offset = info.lasti, unit = (isUnwound ? rt().life.unwinding->layout->lasti : info.lasti) / 2, ignored;
    if (!tools || (event == RERAISE && data->opAt(unit) == Op::RERAISE))
        return;
    SetForScope lasti(info.isComplete() ? currentFrame()->lastiOverride : ignored, info.lasti);
    if ((event == RAISE || event == PY_UNWIND) && isUnwound) {
        Op op = data->opAt(unit);
        offset = (rt().comesFromCallee && (((op == Op::CALL || op == Op::CALL_KW) && !rt().comesFromGenerator) || op == Op::SEND || op == Op::RESUME || op == Op::POP_TOP || (op == Op::CALL_FUNCTION_EX && !data->units()[unit].tools)) ? unit : data->after(unit)) * 2 - 2;
    }
    SetForScope comesFromCallee(rt().comesFromCallee, false), comesFromGenerator(rt().comesFromGenerator, false);
    PyException* error = takeError();
    if (event == C_RAISE ? fire(data, event, tools, info.lasti, asTuple(call)->at(0), asTuple(call)->at(1)) : fire(data, event, tools, offset, JSValue(error)))
        restoreError(error);
}

bool monitorWait(JSValue yielded)
{
    FrameInfo info = TRY_OR(return true, hasEverMonitored() && !rt().tracingDepth ? frameInfoAt() : std::nullopt);
    auto* data = CodeMonitoring::of(info.code);
    uint8_t tools = (data->updateIfOutdated(), data->active[yielded ? PY_YIELD : PY_RESUME]);
    return yielded ? fire(data, PY_YIELD, tools, info.lasti, yielded) : fire(data, PY_RESUME, tools, info.lasti);
}

static bool fireCall(CodeMonitoring* data, const PyCode::Instruction& instruction, const State& state)
{
    JSValue callable, argument = missing();
    Vector<JSValue, 8> operands;
    if (instruction.op == Op::LOAD_SUPER_ATTR)
        std::tie(callable, argument) = std::pair { state.peek(3), instruction.arg & 2 ? state.peek(2) : argument };
    else if (instruction.op == Op::CALL_FUNCTION_EX) {
        auto call = state.callFrame->codeBlock()->instructions().at(state.callFrame->bytecodeIndex()).next()->as<OpPyTernary>();
        PyTuple* tuple = TRY(argumentsAsTuple(state.callFrame->r(call.m_rhs).jsValue()));
        release(std::exchange(state.callFrame->uncheckedR(call.m_rhs), JSValue(retained(tuple))).jsValue()), settle();
        TRY_OR(return true, data->units()[instruction.unit].tools);
        std::tie(callable, argument) = std::pair { state.callFrame->r(call.m_lhs).jsValue(), tuple->size() ? tuple->at(0) : argument };
        operands = { tuple, orNone(state.callFrame->r(call.m_third).jsValue()) };
    } else {
        int self = instruction.arg + 1 + (instruction.op == Op::CALL_KW);
        JSValue method = state.isThis(self) ? methodOfForm(state.peek(self + 1)) : JSValue();
        callable = method ?: state.peek(self + 1);
        if (Op& opener = data->facts()[instruction.unit].opener; method && !isFunction(method) && bindsMethod(opener = opener == Op { } ? openerOfCall(data->code, instruction.unit) : opener, state.peek(self)))
            callable = TRY(typeOf(callable)->tp_descr_get(callable, state.peek(self), typeOf(state.peek(self)))), method = { };
        if (method || (!state.isThis(self) && state.peek(self)))
            argument = state.peek(self);
        else if (isMethod(callable))
            std::tie(callable, argument) = std::pair { as<PyMethod>(callable)->function.get(), as<PyMethod>(callable)->self.get() };
        else if (instruction.arg)
            argument = state.peek(self - 1);
    }
    TRY(fire(data, CALL, data->units()[instruction.unit].tools, instruction.unit * 2, callable, argument));
    TRY_OR(return true, !isFunction(callable) && !isMethod(callable));
    data->units()[instruction.unit].needsAttention = data->facts()[instruction.unit].hasCalledC = true;
    operands.insertSpan(0, std::span<const JSValue> { { callable, argument } });
    for (int distance = instruction.op == Op::LOAD_SUPER_ATTR ? 2 : instruction.op == Op::CALL_FUNCTION_EX ? 0 : instruction.arg + (instruction.op == Op::CALL_KW); distance; --distance)
        operands.append(orNone(state.peek(distance)));
    previousSite(state.callFrame) = JSValue(retained(newTuple(operands.span())));
    return true;
}

static PyFrame* frameIfJumping(CallFrame* callFrame) { return rt().topFrame && rt().topFrame->key == callFrame && rt().topFrame->lastiOverride >= 0 ? rt().topFrame : nullptr; }

static bool fireBefore(CodeMonitoring* data, int unit, int previous, const State& state, int& destination)
{
    auto& enabled = data->units()[unit];
    auto& facts = data->facts()[unit];
    TRY((facts.line == data->facts()[previous].line && !data->facts()[previous].repeatsLine) || fire(data, LINE, enabled.lineTools, facts.line));
    if (frameIfJumping(state.callFrame))
        return true;
    previous = enabled.instructionTools ? unit : previous;
    TRY(fire(data, INSTRUCTION, enabled.instructionTools, unit * 2));
    auto instruction = data->code->instructionAt(facts.start);
    auto event = static_cast<Event>(eventOf(instruction.op, instruction.arg));
    auto jump = [&](int from, int to) { return fire(data, event, enabled.tools, from * 2, jsNumber((destination = to) * 2)); };
    facts.repeatsLine = instruction.op == Op::RESUME && enabled.tools;
    switch (enabled.tools || instruction.op == Op::RERAISE ? instruction.op : Op::NOP) {
    case Op::RERAISE: {
        Reraising reraising(state.callFrame, frameLayoutOf(state.callFrame), instruction.arg ? state.peek(instruction.arg + 1).asInt32() : -1);
        if (instruction.arg)
            previousSite(state.callFrame) = jsNumber(reraising.lasti * 2);
        return fire(data, RERAISE, data->active[RERAISE], unit * 2, state.peek(1)) ? drainPool(), settle(), true : (rt().reraiseLasti = -1, false);
    }
    case Op::NOP: case Op::FOR_ITER: case Op::CALL_FUNCTION_EX: return true;
    case Op::RESUME: return fire(data, event, enabled.tools, unit * 2);
    case Op::RETURN_VALUE: case Op::YIELD_VALUE: return fire(data, event, enabled.tools, unit * 2, state.peek(1));
    case Op::END_SEND: return (!isGenerator(state.peek(3)) && !isCoroutine(state.peek(3))) || fireStopIteration(data, event, enabled.tools, unit, state.peek(1));
    case Op::NOT_TAKEN: case Op::POP_ITER: return jump(previous, unit + 1);
    case Op::END_ASYNC_FOR: return jump(instruction.jumpTarget(), unit + 1);
    case Op::JUMP_FORWARD: case Op::JUMP_BACKWARD: return jump(unit, instruction.jumpTarget());
    case Op::POP_JUMP_IF_TRUE: case Op::POP_JUMP_IF_FALSE: return state.peek(1).isTrue() != (instruction.op == Op::POP_JUMP_IF_TRUE) || jump(unit, instruction.jumpTarget());
    case Op::POP_JUMP_IF_NONE: case Op::POP_JUMP_IF_NOT_NONE: return isNone(state.peek(1)) != (instruction.op == Op::POP_JUMP_IF_NONE) || jump(unit, instruction.jumpTarget());
    default: return fireCall(data, instruction, state);
    }
}

static bool fireAfter(CodeMonitoring* data, int unit, Phase phase, JSValue previous, const State& state)
{
    auto& enabled = data->units()[unit];
    if (phase == Unpacking)
        return fireCall(data, data->code->instructionAt(unit), state);
    if (phase == After)
        return isTuple(previous) ? fire(data, C_RETURN, data->toolsAfterCall(unit), unit * 2, asTuple(previous)->at(0), asTuple(previous)->at(1)) : data->opAt(unit) != Op::FOR_ITER || fire(data, BRANCH_LEFT, enabled.tools, unit * 2, jsNumber(data->after(unit) * 2));
    if (as<PyGenerator>(state.peek(2))->isSuspended())
        return true;
    auto sites = table(state.callFrame->codeBlock(), LinkedCode::Sites);
    JSValue value = state.callFrame->r(state.callFrame->codeBlock()->instructions().at(std::ranges::lower_bound(sites, static_cast<int>(state.callFrame->bytecodeIndex().offset()))[-1])->as<OpCall>().m_dst).jsValue();
    int end = data->code->instructionAt(data->facts()[unit].start).jumpTarget();
    if (enabled.tools | enabled.lineTools | enabled.instructionTools)
        return isNone(value) || fireStopIteration(data, RAISE, data->active[RAISE], unit, value);
    return fireStopIteration(data, STOP_ITERATION, data->units()[end].tools, end, value);
}

// For a failure to enter a handler it is what comes before it in the code, as far as that makes sense.
static int unitToBlame(CodeMonitoring* data, CallFrame* callFrame, int handler)
{
    int before = handler - 1, candidate = handler;
    while (data->opAt(before) == Op::CACHE)
        --before;
    TRY_OR(return handler, table(callFrame->codeBlock(), LinkedCode::States)[before]);
    while (candidate && candidate != State(callFrame, before).data[1])
        candidate = State(callFrame, candidate).data[1];
    return candidate == State(callFrame, before).data[1] ? before : handler;
}

bool instrument(CodeMonitoring* data, int site)
{
    CallFrame* callFrame = vm().topCallFrame;
    CodeBlock* codeBlock = callFrame->codeBlock();
    unsigned next = codeBlock->instructions().at(callFrame->bytecodeIndex()).next().offset();
    JSValue previous = noteOwned(std::exchange(previousSite(callFrame), jsNumber(site)).jsValue());
    if (rt().tracingDepth)
        return goTo(callFrame, next);
    int unit = site / 4, previousUnit = previous.isInt32() ? (previous.asInt32() & ~isMarkedSite) / 4 : unit;
    if (rt().asksForMemory && site % 4 == Before && !checkAllocations(data->facts()[unit].isHandler)) {
        State culprit(callFrame, previousUnit);
        State(callFrame, unit).moveToHandlerOf(culprit);
        return !goTo(callFrame, culprit.data[0]);
    }
    data->updateIfOutdated();
    auto isUpToDate = [&](auto& entry) { return callFrame->uncheckedR(entry.copy).jsValue() == callFrame->uncheckedR(entry.variable).jsValue(); };
    if (!needInstrumentedCode(data->active) && !isConditionalJump(data->code->instructionAt(unit).op) && std::ranges::all_of(copiesAt(codeBlock, callFrame->bytecodeIndex().offset()), isUpToDate)) {
        auto sites = table(codeBlock, LinkedCode::Sites);
        callFrame->setCodeBlock(replacementFor(codeBlock));
        auto instruction = callFrame->codeBlock()->instructions().at(0);
        for (ssize index = std::ranges::lower_bound(sites, static_cast<int>(next)) - sites.begin(); index--;)
            instruction = instruction.next();
        return goTo(callFrame, instruction.offset());
    }
    State state(callFrame, unit);
    auto failAt = [&](int culprit, int lasti) {
        state.moveToHandlerOf({ callFrame, culprit }), rt().reraiseLasti = lasti, rt().hasReportedError = true;
        return !goTo(callFrame, State(callFrame, culprit).data[0]);
    };
    if (site % 4 == Before && data->facts()[unit].isHandler && (Reraising(callFrame, frameLayoutOf(callFrame), rt().caughtLasti), !fire(data, EXCEPTION_HANDLED, data->active[EXCEPTION_HANDLED], unit * 2, state.peek(1))))
        return failAt(unitToBlame(data, callFrame, unit), -1);
    int destination = 0;
    bool success = site % 4 == Before ? fireBefore(data, unit, previousUnit, state, destination) : fireAfter(data, unit, static_cast<Phase>(site % 4), previous, state);
    PyFrame* jumping = frameIfJumping(callFrame);
    int targetUnit = jumping ? std::exchange(jumping->lastiOverride, -1) / 2 : unit;
    if (!success && destination && table(codeBlock, LinkedCode::States)[destination] && !isTerminating()) {
        addTraceback(currentError(), currentFrame(), unit * 2);
        if (PyException* error = takeError(); fire(data, RAISE, data->active[RAISE], destination * 2, JSValue(error)))
            restoreError(error);
        return failAt(destination, unit * 2);
    }
    if (!success) {
        if (site % 4 == Before)
            state.moveToHandlerOf(state);
        return false;
    }
    if (!jumping)
        return drainPool(), settle(), goTo(callFrame, next);
    State target(callFrame, targetUnit);
    state.moveTo(target, target.depth());
    previousSite(callFrame) = jsNumber(targetUnit * 4);
    return goToWithCopies(callFrame, target.data[0]);
}

// f_lineno

struct Stack {
    enum Kind { Iterator = 1, Except, Object, Null, Lasti };
    static constexpr int64_t uninitialized = -2, overflowed = -1;
    Stack push(int kind) const { return { static_cast<uint64_t>(bits) >= 1ULL << 60 ? overflowed : bits << 3 | kind }; }
    Stack pop() const { return { bits >> 3 }; }
    int peek(int n = 1) const { return bits >> 3 * std::min(n - 1, 21) & 7; }
    int depth() const { return (std::bit_width<uint64_t>(bits) + 2) / 3; }
    bool canJumpTo(Stack to) const
    {
        Stack from = *this;
        TRY(bits >= 0 && to.bits >= 0);
        while (from.bits > to.bits)
            from = from.pop();
        for (; from.bits; from = from.pop(), to = to.pop())
            TRY(to.peek() == Object ? from.peek() != Null : to.peek() == Null || from.peek() == to.peek());
        return !to.bits;
    }
    int64_t bits { uninitialized };
};

static Vector<Stack> markStacks(PyCode*);
Op openerOfCall(PyCode* code, int unit)
{
    auto stacks = markStacks(code);
    int depth = stacks[code->instructionAt(unit).next].depth();
    while (unit && (stacks[unit].bits < 0 || stacks[unit].depth() > depth))
        --unit;
    return code->instructionAt(unit).op;
}
bool bindsMethod(Op opener, JSValue object) { return opener == Op::PUSH_NULL || (opener == Op::LOAD_ATTR && typeOf(object)->tp_getattro != genericGetAttr); }

static Vector<Stack> markStacks(PyCode* code)
{
    Vector<Stack> stacks(code->unitCount() + 1);
    stacks[0] = { 0 };
    for (bool isChanging = true; std::exchange(isChanging, false);) {
        for (int start = 0; start < code->unitCount();) {
            Stack stack = stacks[start];
            auto instruction = code->instructionAt(start);
            auto [op, arg, unit, next] = instruction;
            std::fill(&stacks[std::exchange(start, next)], &stacks[unit + 1], stack);
            if (stack.bits == Stack::uninitialized || op == Op::RETURN_VALUE || op == Op::RAISE_VARARGS || op == Op::RERAISE)
                continue;
            switch (op) {
            case Op::GET_ITER: stack = stack.pop().push(Stack::Iterator).push(Stack::Iterator); break;
            case Op::GET_AITER: stack = stack.pop().push(Stack::Iterator); break;
            case Op::PUSH_EXC_INFO: stack = stack.push(Stack::Except); break;
            case Op::LOAD_GLOBAL: stack = stack.push(Stack::Object); [[fallthrough]];
            case Op::LOAD_ATTR: stack = arg & 1 ? stack.pop().push(Stack::Object).push(Stack::Null) : stack; break;
            case Op::PUSH_NULL: stack = stack.push(Stack::Null); break;
            case Op::COPY: stack = stack.push(stack.peek(arg)); break;
            case Op::SWAP: stack.bits ^= (stack.peek() ^ stack.peek(arg)) * (1LL << 3 * std::min(arg - 1, 20) | 1); break;
            default:
                for (auto [popped, pushed] = stackEffect(op, arg); popped != pushed; popped > pushed ? --popped : --pushed)
                    stack = popped > pushed ? stack.pop() : stack.push(Stack::Object);
            }
            if (has(op, HasJump) && op != Op::END_ASYNC_FOR)
                isChanging |= std::exchange(stacks[instruction.jumpTarget()], stack).bits == Stack::uninitialized;
            if (!isUnconditionalJump(op))
                stacks[next] = stack;
        }
        for (auto& handler : code->handlers()) {
            if (Stack stack = stacks[handler.start]; stack.bits != Stack::uninitialized && stacks[handler.target].bits == Stack::uninitialized) {
                while (stack.bits >= 0 && stack.depth() > handler.depth)
                    stack = stack.pop();
                stacks[handler.target] = (handler.pushesLasti ? stack.push(Stack::Lasti) : stack).push(Stack::Except);
                isChanging = true;
            }
        }
    }
    return stacks;
}

bool setFrameLine(PyFrame* frame, JSValue value)
{
    PyCode* code = frame->code;
    int event = rt().currentEvent;
    auto info = frame->running();
    if (!isExactInt(value) || event < 0)
        return valueError(isExactInt(value) ? "f_lineno can only be set in a trace function" : "lineno must be an integer");
    if (!(setOf(PY_RESUME, JUMP, BRANCH_LEFT, BRANCH_RIGHT, LINE, PY_YIELD) >> event & 1))
        return valueError(event == PY_START ? "can't jump from the 'call' trace event of a new frame" : event == CALL || event == C_RETURN ? "can't jump during a call" : "can only jump from a 'line' trace event");
    if (value = exactInt(value); !value.isInt32() || value.asInt32() < code->firstLine)
        return valueError(value.isInt32() ? "line %S comes before the current code block" : "lineno out of range", value);
    Vector<std::pair<int, int>> starts;
    int lastLine = -1;
    for (PyCode::Ranges ranges(code); ranges.next();) {
        if (int line = ranges.position.line; line != -1 && line != std::exchange(lastLine, line) && line >= value.asInt32())
            starts.append({ line, ranges.start / 2 });
    }
    if (starts.isEmpty())
        return valueError("line %S comes after the current code block", value);
    if (!info || !info->callFrame->currentVPC()->is<OpPyInstrument>())
        return valueError("can only jump from a 'line' trace event");
    auto stacks = markStacks(code);
    Stack from = stacks[frame->lasti() / 2];
    int best = -1;
    auto [wanted, first] = std::ranges::min(starts);
    for (auto [line, unit] : starts) {
        if (line == wanted && from.canJumpTo(stacks[unit]) && (best < 0 || stacks[unit].bits > stacks[best].bits))
            best = std::max(unit, code->firstTraceable);
    }
    if (Stack to = stacks[first]; best < 0) {
        return valueError(from.bits == Stack::overflowed ? "stack to deep to analyze" : from.bits < 0 ? "can't jump from unreachable code" : to.bits == Stack::overflowed ? "stack is too deep to analyze"
            : to.bits < 0 ? "can't jump into an exception handler, or code may be unreachable" : to.peek() == Stack::Except ? "can't jump into an 'except' block as there's no exception"
            : to.peek() == Stack::Lasti ? "can't jump into a re-raising block as there's no location" : to.peek() == Stack::Iterator ? "can't jump into the body of a for loop" : "incompatible stacks");
    }
    auto unbound = std::views::iota(0, code->slotCount()) | std::views::filter([&](int slot) { return !frame->slot(slot); });
    if (ssize count = std::ranges::distance(unbound))
        TRY(warn(ty().RuntimeWarning, format("assigning None to %d unbound local%s", count, count == 1 ? "" : "s"), 0));
    for (int slot : unbound)
        frame->setSlot(slot, None);
    for (State state(info->callFrame, info->lasti / 2); from.bits > stacks[best].bits; from = from.pop()) {
        if (from.peek() == Stack::Except)
            rt().handledException = state.at(from.depth() - 1);
    }
    frame->lineOverride = 0;
    frame->lastiOverride = best * 2;
    return true;
}

// sys.monitoring

static bool checkInUse(int tool) { return tool >= profileTool || toolNames()->data()[tool] || valueError("tool %d is not in use", tool); }
static bool setEvents(int tool, int events)
{
    bool wasNeeded = needInstrumentedCode(rt().monitors);
    return checkInUse(tool) && (!changeEvents(rt().monitors, tool, events) || eventsDidChange(++rt().monitoringVersion && !wasNeeded));
}
static bool setLocalEvents(PyCode* code, int tool, int events)
{
    TRY(code->firstTraceable < code->unitCount() ? checkInUse(tool) : systemError("cannot instrument shim code object '%U'", code->name));
    bool wasInstrumented = monitoringIfInstrumented(code);
    if (!hasEverMonitored())
        ++rt().monitoringVersion, discardOptimizedCode();
    auto* data = CodeMonitoring::of(code);
    data->toolVersions[tool] = rt().toolVersions[tool];
    if (changeEvents(data->local, tool, events))
        data->update();
    return wasInstrumented || !monitoringIfInstrumented(code) || eventsDidChange(true);
}
bool setOpcodeTrace(PyFrame* frame, bool isEnabled) { return setLocalEvents(frame->code, traceTool, isEnabled << INSTRUCTION); }

static bool setLegacyFunction(Root<JSValue> ThreadState::* member, JSValue function, bool inAllThreads, int tool, int events)
{
    bool isUsed = false;
    forEachThreadState([&](ThreadState& thread) { isUsed |= !!(inAllThreads || &thread == &rt() ? thread.*member = function : thread.*member); });
    return setEvents(tool, isUsed * (events | setOf(PY_START, PY_RESUME, PY_RETURN, PY_YIELD, PY_UNWIND, PY_THROW)));
}
bool setProfileFunction(JSValue function, bool inAllThreads) { return AUDIT("sys.setprofile") && setLegacyFunction(&ThreadState::profileFunction, function, inAllThreads, profileTool, setOf(CALL)); }
bool setTraceFunction(JSValue function, bool inAllThreads)
{
    TRY(AUDIT("sys.settrace") && setLegacyFunction(&ThreadState::traceFunction, function, inAllThreads, traceTool, setOf(RAISE, LINE, JUMP, STOP_ITERATION)));
    for (auto [thread, frame] : *mapThreads([] { return rt().traceFunction ? currentFrame() : nullptr; }))
        TRY(!as<PyFrame>(frame)->traceOpcodes || setOpcodeTrace(as<PyFrame>(frame), true));
    return true;
}

struct Tool : FileDescriptor { };
static bool checkTool(int tool) { return isValidIndex(tool, profileTool) || valueError("invalid tool %d (must be between 0 and 5)", tool); }
static bool convert(JSValue value, Tool& tool, Parameter parameter) { return convert(value, tool.value, parameter) && checkTool(tool); }
static std::optional<int> ungroup(int events)
{
    TRY(!(events & setOf(C_RETURN, C_RAISE)) || !(~events & setOf(C_RETURN, C_RAISE, CALL)) || valueError("cannot set C_RETURN or C_RAISE events independently"));
    return (events & ~setOf(C_RETURN, C_RAISE, BRANCH)) | (events >> BRANCH & 1) * setOf(BRANCH_LEFT, BRANCH_RIGHT);
}
static PyCode* toCode(JSValue value) { return isCode(value) ? as<PyCode>(value) : typeError("code must be a code object"); }

PY_MODULE(monitoring, "sys.monitoring")(PyModule* module)
{
    PyDict* events = newDict();
    for (int event = 0; event < numberOfEvents; ++event)
        events->set(intern(eventNames[event]), pyInt(1 << event));
    events->set(ID(NO_EVENTS), pyInt(0));
    return module->add("DISABLE", disable()) && module->add("MISSING", missing()) && module->add("events", newNamespace(events)) && addConstants(module, "DEBUGGER_ID,COVERAGE_ID,PROFILER_ID,OPTIMIZER_ID", { 0, 1, 2, 5 });
}
DEF(monitoring, use_tool_id)(Tool tool, JSValue name)
{
    TRY(!isStr(name) ? valueError("tool name must be a str") : !toolNames()->data()[tool] || valueError("tool %d is already in use", +tool));
    return toolNames()->set(tool, name), None;
}
DEF(monitoring, clear_tool_id)(Tool tool)
{
    if (!toolNames()->data()[tool])
        return None;
    for (int event = 0; event < numberOfEvents; ++event)
        callbacks()->set(tool * numberOfEvents + event, { });
    changeEvents(rt().monitors, tool, 0);
    return noneIf(eventsDidChange((rt().toolVersions[tool] = ++rt().monitoringVersion) == 1));
}
DEF(monitoring, free_tool_id)(Tool tool) { return monitoring_clear_tool_id(tool), toolNames()->set(tool, { }), None; }
DEF(monitoring, get_tool)(Tool tool) { return orNone(toolNames()->data()[tool]); }
DEF(monitoring, register_callback)(int tool, int event, JSValue function)
{
    TRY(checkTool(tool));
    TRY(!std::has_single_bit<unsigned>(event) ? valueError("The callback can only be set for one event at a time") : isValidIndex(event, 1 << numberOfEvents) || valueError("invalid event %d", event));
    TRY(AUDIT("sys.monitoring.register_callback", function));
    if (event == setOf(BRANCH)) // A cell marks a callback that is disabled for both directions at once.
        callbacks()->set(tool * numberOfEvents + BRANCH_RIGHT, unlessNone(function = isNone(function) ? None : newCell(function)));
    int index = tool * numberOfEvents + (event == setOf(BRANCH) ? BRANCH_LEFT : std::countr_zero<unsigned>(event));
    JSValue old = orNone(callbacks()->data()[index]);
    callbacks()->set(index, unlessNone(function));
    return isExactly(old, ty().cell) ? as<PyCell>(old)->value : old;
}
DEF(monitoring, get_events)(Tool tool) { return pyInt(eventsOf(rt().monitors, 1 << tool)); }
DEF(monitoring, set_events)(int tool, int events) { return TRY(checkTool(tool)) && isValidIndex(events, 1 << numberOfEvents) ? noneIf(setEvents(tool, TRY(ungroup(events)))) : valueError("invalid event set 0x%x", events + 0U); }
DEF(monitoring, get_local_events)(int tool, JSValue code) { return TRY(toCode(code) && checkTool(tool)), pyInt(eventsOf(CodeMonitoring::of(as<PyCode>(code))->local, 1 << tool)); }
DEF(monitoring, set_local_events)(int tool, JSValue code, int events)
{
    return isValidIndex(events = TRY(toCode(code) && checkTool(tool) ? ungroup(events) : std::nullopt), 1 << C_RETURN) ? noneIf(setLocalEvents(as<PyCode>(code), tool, events)) : valueError("invalid local event set 0x%x", events + 0U);
}
DEF(monitoring, restart_events)() { return noneIf(eventsDidChange((rt().lastRestartVersion = (rt().monitoringVersion += 2) - 1) == 1)); }
DEF(monitoring, _all_events)()
{
    PyDict* result = newDict();
    for (int event = 0; event < C_RETURN; ++event)
        TRY(!rt().monitors[event] || result->set(intern(eventNames[event]), pyInt(rt().monitors[event])));
    return result;
}

#include "PyMonitoring.inc"

} // namespace JSC::Py
