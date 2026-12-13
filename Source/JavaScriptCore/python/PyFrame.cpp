#include "config.h"
#include "PyCode.h"

#include "BytecodeStructs.h"
#include "DFGCommonData.h"
#include "FrameTracers.h"
#include "InlineCallFrame.h"
#include "LLIntData.h"
#include "PyDFG.h"
#include "PyStaticCode.h"
#include "VMTrapsInlines.h"

#include <wtf/InlineASM.h>

namespace JSC::Py {

int lastiAt(Bytes table, unsigned offset)
{
    auto locations = spanReinterpretCast<const std::pair<int, int>>(table);
    auto after = std::ranges::upper_bound(locations, static_cast<int>(offset), { }, &std::pair<int, int>::first);
    return after == locations.begin() ? -1 : after[-1].second * 2;
}
static int lastiAt(const CodeBlock* codeBlock, BytecodeIndex index) { return lastiAt(LinkedCode::table(codeBlock, LinkedCode::Locations)->span(), index.offset()); }

LineColumn lineColumnAt(const CodeBlock* codeBlock, BytecodeIndex index)
{
    auto position = LinkedCode::of(codeBlock)->code->positionAt(lastiAt(codeBlock, index));
    return { static_cast<unsigned>(std::max(position.line, 1)), static_cast<unsigned>(std::max(position.column, 0) + 1) };
}

CodeBlock* codeBlockAt(CallFrame* callFrame, CodeOrigin origin) { return origin.inlineCallFrame() ? origin.inlineCallFrame()->baselineCodeBlock.get() : callFrame->codeBlock()->baselineAlternative(); }
static void* keyOf(CallFrame* callFrame, CodeOrigin origin) { return callFrame->registers() + origin.stackOffset(); }
static ValueRecovery recoveryOf(CallFrame* callFrame, CodeOrigin origin, VirtualRegister reg)
{
    if (!isOptimized(callFrame))
        return ValueRecovery::displacedInJSStack(reg, DataFormatJS);
    auto& variables = origin.inlineCallFrame() ? origin.inlineCallFrame()->m_pythonVariables : callFrame->codeBlock()->jitCode()->dfgCommon()->m_pythonVariables;
    return variables[reg.isArgument() ? reg.toArgument() : variables.size() + reg.toLocal() - codeBlockAt(callFrame, origin)->numVars()];
}
JSValue recover(CallFrame* callFrame, CodeOrigin origin, VirtualRegister reg) { return recoveryOf(callFrame, origin, reg).recover(callFrame); }
static ValueRecovery recoveryOf(CallFrame* callFrame, CodeOrigin origin, TemporaryMap map, int i)
{
    VirtualRegister reg = map.registerAt(i, codeBlockAt(callFrame, origin));
    if (!isOptimized(callFrame) || reg.isArgument() || static_cast<unsigned>(reg.toLocal()) < codeBlockAt(callFrame, origin)->numVars())
        return recoveryOf(callFrame, origin, reg);
    auto& sites = callFrame->codeBlock()->jitCode()->dfgCommon()->m_pythonTemporaries;
    auto found = sites.find(origin);
    return found == sites.end() ? ValueRecovery::constant({ }) : found->value[i];
}

FrameLayout::Place::Place(ValueRecovery recovery)
    : constant(recovery.isConstant() ? recovery.constant() : JSValue())
    , offset(recovery.technique() == DisplacedInJSStack || recovery.technique() == CellDisplacedInJSStack ? recovery.virtualRegister().offset() : 0)
{
}

FrameLayout::FrameLayout(CallFrame* callFrame, CodeOrigin origin)
    : origin(origin)
    , codeBlock(codeBlockAt(callFrame, origin))
    , isOptimized(Py::isOptimized(callFrame))
    , lasti(lastiAt(codeBlock, origin.bytecodeIndex()))
    , callee(origin.inlineCallFrame() ? origin.inlineCallFrame()->calleeRecovery : ValueRecovery::displacedInJSStack(VirtualRegister(CallFrameSlot::callee), DataFormatJS))
    , thisValue(recoveryOf(callFrame, origin, virtualRegisterForArgumentIncludingThis(0)))
    , firstArgument(recoveryOf(callFrame, origin, virtualRegisterForArgumentIncludingThis(1)))
    , caller(origin.inlineCallFrame() ? makeUnique<FrameLayout>(callFrame, origin.inlineCallFrame()->directCaller) : nullptr)
{
    for (int slot = 0; slot < variableCount; ++slot)
        places.append(recoveryOf(callFrame, origin, registerOfSlot(code, form, slot)));
    for (int i = 0; i < map.count(); ++i) {
        places.append(recoveryOf(callFrame, origin, map, i));
        keepsArguments |= isOptimized && i >= map.survivorCount() && (places.last().offset || places.last().constant);
    }
    auto instruction = codeBlock->instructions().at(origin.bytecodeIndex());
    frameOfCallee = instruction->is<OpCall>() ? -instruction->as<OpCall>().m_argv : 0;
}

FrameLayouts* createFrameLayouts() { return new FrameLayouts; }
FrameLayout* FrameLayouts::find(CallFrame* callFrame, Key key) { return all.ensure(key, [&] { return makeUnique<FrameLayout>(callFrame, callFrame->codeOrigin()); }).iterator->value.get(); }
void forgetDeadLayouts()
{
    rt().frameLayouts->all.removeIf([](auto& entry) { return !vm().heap.isMarked(entry.key.first); });
    std::ranges::fill(rt().frameLayouts->recent, std::pair<FrameLayouts::Key, FrameLayout*> { });
}

static ALWAYS_INLINE int apparentLasti(CallFrame* callFrame, CodeOrigin origin, int lasti)
{
    for (Reraising* entry = rt().life.reraising; entry && entry->callFrame <= callFrame; entry = entry->previous)
        lasti = entry->callFrame == callFrame && entry->layout->origin == origin ? entry->lasti : lasti;
    return lasti;
}
static ALWAYS_INLINE FrameInfo describe(CallFrame* callFrame, EntryFrame* entryFrame, const FrameLayout* layout)
{
    auto* generator = layout->form == Form::Resume ? as<PyGenerator>(layout->thisValue.in(callFrame)) : nullptr;
    return { layout->code, generator ? generator->function.get() : as<PyCallee>(layout->callee.in(callFrame))->function.get(), generator, callFrame, entryFrame, layout->origin, callFrame->registers() + layout->stackOffset,
        layout->form, apparentLasti(callFrame, layout->origin, layout->lasti), hasEverMonitored() ? nullptr : layout };
}
static FrameInfo describe(CallFrame* callFrame, EntryFrame* entryFrame, CodeOrigin origin)
{
    CodeBlock* codeBlock = codeBlockAt(callFrame, origin);
    LinkedCode* linked = LinkedCode::of(codeBlock);
    Form form = linked->formOf(codeBlock->ownerExecutable());
    auto* callee = static_cast<PyCallee*>(origin.inlineCallFrame() ? origin.inlineCallFrame()->calleeForCallFrame(callFrame) : callFrame->jsCallee());
    auto* generator = form == Form::Resume ? as<PyGenerator>(recover(callFrame, origin, virtualRegisterForArgumentIncludingThis(0))) : nullptr;
    return { linked->code, generator ? generator->function.get() : callee->function.get(), generator, callFrame, entryFrame, origin, keyOf(callFrame, origin), form, apparentLasti(callFrame, origin, lastiAt(codeBlock, origin.bytecodeIndex())) };
}

CallFrame* readableFrom(CallFrame* callFrame, EntryFrame*& entryFrame)
{
    for (; callFrame && mayBeCompiled(entryFrame); entryFrame = vmEntryRecord(entryFrame)->prevTopEntryFrame())
        callFrame = vmEntryRecord(entryFrame)->prevTopCallFrame();
    return callFrame && !callFrame->isNativeCalleeFrame() && (!callFrame->guaranteedJSValueCallee().isObject() || callFrame->isZombieFrame()) ? callerOf(callFrame, entryFrame) : callFrame;
}

static std::optional<FrameInfo> anyFrom(CallFrame* callFrame, EntryFrame* entryFrame, bool mayAllocate)
{
    for (callFrame = readableFrom(callFrame, entryFrame); callFrame && !isPython(callFrame);)
        callFrame = callerOf(callFrame, entryFrame);
    return TRY(callFrame) && mayAllocate ? describe(callFrame, entryFrame, frameLayoutOf(callFrame)) : describe(callFrame, entryFrame, callFrame->codeOrigin());
}
static std::optional<FrameInfo> anyCallerOf(const FrameInfo& info)
{
    if (info.origin.inlineCallFrame())
        return info.layout ? describe(info.callFrame, info.entryFrame, info.layout->caller.get()) : describe(info.callFrame, info.entryFrame, info.origin.inlineCallFrame()->directCaller);
    EntryFrame* entryFrame = info.entryFrame;
    CallFrame* callFrame = info.callFrame->callerFrame(entryFrame);
    return anyFrom(callFrame, entryFrame, info.layout);
}
static std::optional<FrameInfo> firstComplete(std::optional<FrameInfo> info)
{
    while (info && !info->isComplete())
        info = anyCallerOf(*info);
    return info;
}
std::optional<FrameInfo> firstFrom(CallFrame* callFrame, EntryFrame* entryFrame, bool mayAllocate) { return firstComplete(anyFrom(callFrame, entryFrame, mayAllocate)); }
std::optional<FrameInfo> FrameInfo::caller() const { return firstComplete(anyCallerOf(*this)); }

JSValue FrameInfo::slot(int i) const
{
    int firstFree = code->slotCount() - code->freeCount;
    for (PyFrame* frame = rt().framesWithPendingSlots ? rt().topFrame : nullptr; frame; frame = frame->nextRunning) {
        if (frame->pendingSlots && frame->pendingSlots->at(i) && frame->key == key && frame->machineFrame == callFrame)
            return frame->pendingSlots->at(i);
    }
    return generator ? generator->slots()[i] : i >= firstFree ? function->closure->at(i - firstFree) : layout && layout->places[i].offset ? layout->places[i].in(callFrame) : recover(callFrame, origin, registerOfSlot(code, form, i));
}

JSValue FrameInfo::locals() const
{
    return generator ? generator->locals.get() : form == Form::Body ? recover(callFrame, origin, virtualRegisterForArgumentIncludingThis(0)) : code->flags & CO_OPTIMIZED ? JSValue() : function->globals;
}

std::optional<FrameInfo> frameInfoAt(ssize depth)
{
    TRY(mayHaveEffects());
    auto frame = firstFrom(vm().topCallFrame, vm().topEntryFrame, true);
    while (frame && depth-- > 0)
        frame = frame->caller();
    return frame;
}

void forEachRunningFrame(const ScopedLambda<void(CallFrame*, CallFrame*)>& function)
{
    mapThreads([&] {
        EntryFrame* entryFrame = vm().topEntryFrame;
        for (CallFrame *callFrame = readableFrom(vm().topCallFrame, entryFrame), *callee = nullptr; callFrame; callFrame = callerOf(callee = callFrame, entryFrame)) {
            if (isPython(callFrame))
                function(callFrame, callee && callee->callerFrameOrEntryFrame() == callFrame ? callee : nullptr);
        }
        return JSValue();
    });
}

// Frame objects

PY_TYPE(frame_slots, "frame_slots", PyTuple, tuple, DisallowInstantiation | ImmutableType)

static PyFrame* newFrame(PyCode* code, PyFunction* function, JSValue locals)
{
    auto* frame = make<PyFrame>(ty().frame);
    return initialize(frame->code, code, frame->function, function, frame->locals, locals), frame;
}

PyFrame* newDetachedFrame(PyFunction* function, JSValue locals)
{
    PyFrame* frame = newFrame(function->code(), function, locals);
    return frame->savedLasti = function->code()->firstTraceable * 2 + 2, frame;
}

PyFrame* frameOf(PyGenerator* generator)
{
    if (!generator->frame) {
        generator->frame = newFrame(generator->code, generator->function, generator->locals);
        generator->frame->generator = generator;
        watch(generator);
        generator->resumeFunction->linked->hasNoFrameObjects.fireAll(vm(), "Python frame object made");
    }
    return generator->frame;
}

// Functions that were inlined when their object was made have a call frame of their own after OSR exit.
static CallFrame* callFrameOf(PyFrame* frame)
{
    if (frame->machineFrame != frame->key && !isOptimized(frame->machineFrame))
        frame->machineFrame = static_cast<CallFrame*>(frame->key);
    return frame->machineFrame;
}

void updateKeyOfTopFrame()
{
    PyFrame* frame = rt().topFrame;
    vm().pythonFrameKey = !frame ? UINTPTR_MAX : callFrameOf(frame) == frame->key ? std::bit_cast<uintptr_t>(frame->key) : std::bit_cast<uintptr_t>(frame->machineFrame) - (frame->inlineDepth - 1);
}

static bool standsFor(PyFrame* frame, const FrameInfo& info) { return frame && frame->key == info.key && callFrameOf(frame) == info.callFrame; }
static PyFrame* nextAfter(PyFrame* inner) { return inner ? inner->nextRunning.get() : rt().topFrame; }

static void setTopFrame(PyFrame* frame)
{
    rt().topFrame = frame;
    updateKeyOfTopFrame();
}

// `inner` is the outermost of the objects of the functions it has called.
static PyFrame* attach(const FrameInfo& info, PyFrame* inner)
{
    if (standsFor(nextAfter(inner), info))
        return nextAfter(inner);
    PyFrame* frame = info.generator ? frameOf(info.generator) : newFrame(info.code, info.function, info.locals());
    retain(frame);
    frame->key = info.key;
    frame->machineFrame = info.callFrame;
    frame->inlineDepth = info.key == info.callFrame ? 1 : info.origin.inlineDepth();
    frame->entryFrame = info.entryFrame;
    frame->nextRunning = nextAfter(inner);
    inner ? void(inner->nextRunning = frame) : setTopFrame(frame);
    (info.layout ? info.layout->linked : LinkedCode::of(codeBlockAt(info.callFrame, info.origin)))->hasNoFrameObjects.fireAll(vm(), "Python frame object made");
    return frame;
}

void moveCurrentFrameTo(PyGenerator* generator)
{
    if (standsFor(rt().topFrame, *frameInfoAt()))
        (generator->frame = rt().topFrame)->generator = generator, watch(generator);
}

static PyFrame* findFrame(const auto& isWanted)
{
    PyFrame* inner = nullptr;
    for (auto info = frameInfoAt(); info; info = info->caller()) {
        if (isWanted(*info))
            return attach(*info, inner);
        if (standsFor(nextAfter(inner), *info))
            inner = nextAfter(inner);
    }
    return nullptr;
}

// Frame objects own their functions and their code.
void keepWhatIsRunning(LinkedCode* linked)
{
    inEachThread([&](PyThread*) {
        PyFrame* inner = nullptr;
        for (auto info = firstFrom(vm().topCallFrame, vm().topEntryFrame, true); info; info = info->caller())
            inner = info->code == linked->code || standsFor(nextAfter(inner), *info) ? attach(*info, inner) : inner;
    });
}

PyFrame* currentFrame(ssize depth) { return findFrame([&](auto&) { return depth-- <= 0; }); }

static bool isHidden(PyFunction* function) { return isPartOfSupport(function) && !rt().config.verbose && !rt().isUnobserved; }
static std::optional<FrameInfo> shownCallerOf(const FrameInfo& info, PyFrame** inner = nullptr)
{
    auto caller = info.caller();
    for (; caller && isHidden(caller->function); caller = caller->caller())
        inner && standsFor(nextAfter(*inner), *caller) && (*inner = nextAfter(*inner));
    return caller;
}
static PyFrame* shownBelow(PyFrame* callee, const std::optional<FrameInfo>& info, ssize position, ssize count)
{
    PyFrame *inner = callee, *first = nullptr, *last = nullptr;
    auto caller = info ? shownCallerOf(*info, &inner) : frameInfoAt();
    ssize toSkip = position;
    forEachFrameOfJS(info, caller, toSkip, [&](PyFrame* frame) { return last ? void(last->savedBack = frame) : void(first = frame), (last = frame)->inlineDepth = ++position, !!--count; });
    if (!count)
        return last->callee = callee, first;
    PyFrame* rest = caller ? attach(*caller, inner) : nullptr;
    rest && (rest->isShown = true);
    return last ? last->savedBack = rest, first : rest;
}
void forEachShownFrame(ssize toSkip, const ScopedLambda<bool(PyFunction*, PyCode*, int)>& function)
{
    bool goesOn = true;
    for (std::optional<FrameInfo> inner, outer = frameInfoAt();; outer = shownCallerOf(*(inner = outer))) {
        if (rt().seesJavaScript)
            forEachFrameOfJS(inner, outer, toSkip, [&](PyFrame* frame) { return goesOn = function(frame->function, frame->code, frame->savedLasti); });
        TRY_VOID(goesOn && outer && (toSkip-- > 0 || function(outer->function, outer->code, outer->lasti)));
    }
}
PyFrame* shownFrame(ssize depth)
{
    TRY_OR(return currentFrame(depth), rt().seesJavaScript && mayHaveEffects());
    auto objectOf = [](const FrameInfo& wanted) { return findFrame([&](auto& info) { return info.key == wanted.key && info.callFrame == wanted.callFrame; }); };
    for (std::optional<FrameInfo> inner, outer = frameInfoAt();; outer = shownCallerOf(*(inner = outer))) {
        ssize rest = depth + 1;
        if (forEachFrameOfJS(inner, outer, rest, [](PyFrame*) { return false; }); rest <= 0) {
            PyFrame* frame = inner ? objectOf(*inner)->back() : shownBelow(nullptr, { }, 0, -1);
            while (frame && depth-- > 0)
                frame = frame->back();
            return frame;
        }
        if (TRY(!!outer) && (depth = rest - 2) < 0)
            return objectOf(*outer)->isShown = true, objectOf(*outer);
    }
}
PyFunction* shownFunction(ssize depth)
{
    PyFunction* result = nullptr;
    return forEachShownFrame(depth, [&](PyFunction* function, PyCode*, int) { return result = function, false; }), result;
}
PyDict* shownGlobals() { return TRY(shownFunction())->globals; }

std::optional<FrameInfo> PyFrame::running()
{
    TRY(mayHaveEffects());
    TRY(key || (generator && generator->stateValue() == PyGenerator::Running && findFrame([&](auto& info) { return generator == info.generator; })));
    CallFrame* callFrame = callFrameOf(this);
    const FrameLayout* layout = frameLayoutOf(callFrame);
    while (callFrame->registers() + layout->stackOffset != key)
        layout = layout->caller.get();
    return describe(callFrame, entryFrame, layout);
}

void PyFrame::saveSlots(const FrameInfo* info)
{
    PyTuple* slots = PyTuple::create(TYPE(frame_slots), !info && generator->isSuspended() ? generator->slotCount : code->slotCount());
    for (int i = 0; i < slots->size(); ++i)
        slots->data()[i] = retained(info ? info->slot(i) : generator->slots()[i]);
    savedSlots = slots;
}

void PyFrame::detach(const FrameInfo& info)
{
    ASSERT(rt().topFrame == this);
    savedLasti = info.lasti;
    if (PoolScope scope; savedBack || isShown) [[unlikely]] {
        SuspendExceptionScope suspendException(vm());
        bool isKept = !generator && !isUnique(this);
        if (isKept && !savedBack)
            savedBack = shownBelow(this, info, 0, -1);
        for (PyFrame* frame = savedBack; frame && !frame->key; frame = frame->savedBack) {
            if (isKept |= !isUnique(frame); frame->callee.take() && isKept)
                frame->savedBack = shownBelow(this, info, frame->inlineDepth, -1);
        }
        generator ? savedBack.clear() : void();
    }
    if (PoolScope scope; !generator && !isUnique(this)) {
        PyFrame* inner = this;
        if (auto caller = savedBack ? std::nullopt : shownCallerOf(info, &inner))
            savedBack = attach(*caller, inner);
        saveSlots(&info), rt().owners.rejuvenate(this);
    }
    rt().framesWithPendingSlots -= !!pendingSlots, pendingSlots.clear();
    key = nullptr;
    setTopFrame(nextRunning.take());
    releaseInOrder(this);
}

PyFrame* PyFrame::back()
{
    if (auto info = callee ? callee->running() : std::nullopt)
        return savedBack = shownBelow(callee.take(), info, inlineDepth, inlineDepth);
    auto info = TRY_OR(return savedBack, savedBack ? std::nullopt : running());
    PyFrame* result = TRY(rt().seesJavaScript ? shownBelow(this, info, 0, 1) : attach(TRY(info.caller()), this));
    return result->key ? result : (savedBack = result);
}

int PyFrame::lasti()
{
    auto info = running();
    return lastiOverride >= 0 ? lastiOverride : info ? info->lasti : generator && generator->stateValue() >= PyGenerator::Created ? generator->lasti() : savedLasti;
}

int PyFrame::line() { return lineOverride > 0 ? lineOverride : code->lineAt(lasti()); }
JSValue PyFrame::slot(int i) { return generator ? generator->slots()[i] : key ? TRY(running()).slot(i) : savedSlots ? savedSlots->at(i) : JSValue(); }

// The frame object lends what the function would not let go of.
static void setRegister(PyFrame* frame, CallFrame* callFrame, Form form, int i, JSValue value)
{
    VirtualRegister reg = registerOfSlot(frame->code, form, i);
    TRY_VOID(callFrame->uncheckedR(reg).jsValue() != value);
    willAssignVariable(callFrame, reg);
    const FrameLayout* layout = frameLayoutOf(callFrame);
    int32_t bit = !reg.isArgument() ? 0 : reg.toArgument() ? Ownership::bitOfArgument(reg.toArgument() - 2) : Ownership::This;
    bool isOwned = bit ? layout->ownershipIn(callFrame).bits & bit : i < layout->variableCount || std::ranges::contains(layout->temporaries(), reg.offset(), &FrameLayout::Place::offset);
    JSValue old = std::exchange(callFrame->uncheckedR(reg), value).jsValue();
    if (isOwned)
        retain(value), release(old);
    else if (bit > 0 && (reg.toArgument() || form != Form::Construct))
        retain(value), callFrame->setArgument(0, jsNumber(ownershipOf(callFrame).bits | bit));
    else
        (frame->overwritten = frame->overwritten.get() ?: newList())->append(orNone(value));
}

void PyFrame::setSlot(int i, JSValue value)
{
    if (auto info = rt().linksLikeStaticCode ? running() : std::nullopt)
        leaveStaticCode(info->callFrame);
    if (generator) {
        didReplace(generator, std::exchange(generator->slots()[i], value), value);
        Py::vm().writeBarrier(generator, value);
    } else if (auto info = running(); info && isOptimized(info->callFrame)) {
        rt().framesWithPendingSlots += !pendingSlots;
        (pendingSlots = pendingSlots ? pendingSlots.get() : PyTuple::create(TYPE(frame_slots), code->slotCount()))->set(i, value);
        rt().exitsNeedAttention = true;
        info->callFrame->codeBlock()->jettison(Profiler::JettisonDueToUnprofiledWatchpoint, CountReoptimization);
    } else if (info)
        setRegister(this, info->callFrame, info->form, i, value);
    else
        (savedSlots = savedSlots ? savedSlots.get() : PyTuple::create(TYPE(frame_slots), code->slotCount()))->set(i, value);
}

static PyCell* cellAt(auto& frame, int i)
{
    JSValue value = frame.code->kindOf(i) & (CO_FAST_CELL | CO_FAST_FREE) ? frame.slot(i) : JSValue();
    return value && isExactly(value, ty().cell) ? as<PyCell>(value) : nullptr;
}
static JSValue variableAt(auto& frame, int i) { return cellAt(frame, i) ? cellAt(frame, i)->value.get() : frame.slot(i); }

static bool needsProxy(auto& frame)
{
    for (int i = 0; !(frame.code->flags & CO_OPTIMIZED) && i < frame.code->slotCount(); ++i) {
        if ((frame.code->kindOf(i) & CO_FAST_HIDDEN) && variableAt(frame, i))
            return true;
    }
    return frame.code->flags & CO_OPTIMIZED;
}

static PyDict* snapshotOf(auto& frame, PyDict* extraLocals)
{
    PyDict* result = newDict();
    for (int i = 0; i < frame.code->slotCount(); ++i) {
        if (JSValue value = variableAt(frame, i))
            TRY(!!result->setDefault(frame.code->localNames->at(i), value));
    }
    return !extraLocals || result->merge(extraLocals, PyDict::Merge::KeepExisting) ? result : nullptr;
}

PyDict* currentGlobals() { return TRY(frameInfoAt()).function->globals; }
JSValue currentBuiltins() { return TRY_OR(return rt().builtins, frameInfoAt()).function->builtins; }
int inheritedCompilerFlags() { return TRY(frameInfoAt()).code->flags & PyCF_MASK; }

JSValue currentLocals()
{
    PyFrame* shown = nullptr;
    if (ssize none = 0; forEachFrameOfJS({ }, frameInfoAt(), none, [&](PyFrame* frame) { return shown = frame, false; }), shown)
        return shown->localsObject();
    FrameInfo info = TRY_OR(return systemError("frame does not exist"), frameInfoAt());
    PyFrame* frame = info.generator ? info.generator->frame.get() : standsFor(rt().topFrame, info) ? rt().topFrame : nullptr;
    return needsProxy(info) ? snapshotOf(info, frame ? frame->extraLocals.get() : nullptr) : info.locals();
}

JSValue builtinsFromGlobals(PyDict* globals)
{
    JSValue builtins = TRY(globals->find(ID(__builtins__)));
    return !builtins ? currentBuiltins() : isModule(builtins) ? as<PyModule>(builtins)->dict : builtins;
}

JSValue evalCode(PyCode* code, PyDict* globals, JSValue locals, PyTuple* closure)
{
    JSValue builtins = TRY(builtinsFromGlobals(globals));
    bool isModuleBody = locals == globals && !(code->flags & CO_OPTIMIZED);
    PyFunction* function = PyFunction::create(LinkedCode::link(code, globals, isModuleBody || !code->isResumable() ? builtins : None), globals, builtins);
    function->qualname = code->name;
    function->setClosure(closure);
    return isModuleBody ? enter(function, None, { }) : enter(newCallee(function->linked, Form::Body, function), locals, { });
}

// Entering and leaving

using Checkpoint = ThreadState::Checkpoint;
static bool isOver(CallFrame* callFrame) { return frameLayoutOf(callFrame)->map.has(TemporaryMap::HasReturned) || (frameLayoutOf(callFrame)->isEntry && rt().life.finalizingDepth); }
// With how many functions it stands for, and with the size of its caller.
static void forEachFrameUpToCheckpoint(const auto& function)
{
    EntryFrame* entryFrame = vm().topEntryFrame;
    bool isBelowNativeCode = false;
    for (CallFrame *callFrame = readableFrom(vm().topCallFrame, entryFrame), *caller; callFrame && std::bit_cast<uintptr_t>(callFrame) <= rt().checkpoint.address; callFrame = caller) {
        caller = callerOf(callFrame, entryFrame);
        // CPython needs no stack for many of the calls that operations make here.
        bool isCalledByOperation = caller && caller != callFrame->callerFrameOrEntryFrame() && (isPython(caller) || (!caller->codeBlock() && (isMethod(caller->jsCallee()) || isTypeCell(caller->jsCallee()))));
        CallFrame* end = isCalledByOperation && !isPython(caller) ? static_cast<CallFrame*>(caller->callerFrameOrEntryFrame()) : caller;
        bool isCounted = (isCalledByOperation ? end->registers() - callFrame->registers() < 1024 : caller == callFrame->callerFrameOrEntryFrame()) && std::bit_cast<uintptr_t>(end) <= rt().checkpoint.address;
        TRY_VOID(!isPython(callFrame) || function(callFrame, (isOptimized(callFrame) ? callFrame->codeOrigin().inlineDepth() : !isDiverted(callFrame)) - (isBelowNativeCode && isOver(callFrame)), isCounted ? (end->registers() - callFrame->registers()) * sizeof(Register) : 0));
        isBelowNativeCode = caller != callFrame->callerFrameOrEntryFrame();
    }
}
static Checkpoint belowAllFrames()
{
    Checkpoint result = rt().checkpoint;
    forEachFrameUpToCheckpoint([&](CallFrame*, int count, size_t bytes) { return result.depth += count, result.bytes += bytes, true; });
    return result;
}
int recursionDepth() { return belowAllFrames().depth; }

static size_t stackLeftForPython(size_t used) { return rt().isStackExhausted ? SIZE_MAX : std::max(rt().stackForPython + rt().stackForNativeCode / 8, used) - used; }
static uintptr_t limitBelow(const Checkpoint& checkpoint) { return checkpoint.address - std::min<uintptr_t>({ checkpoint.address, std::max<int64_t>(rt().recursionLimit - checkpoint.depth - 1, 0) * size_t { minFrameSize }, stackLeftForPython(checkpoint.bytes) }); }

extern "C" void pythonCheckpointTrampoline() WTF_INTERNAL;
extern "C" void* SYSV_ABI pythonDidPassCheckpoint() REFERENCED_FROM_ASM WTF_INTERNAL;
#if CPU(X86_64)
asm(".text\n" SYMBOL_STRING(pythonCheckpointTrampoline) ":\npush %rax\npush %rdx\ncall " SYMBOL_STRING(pythonDidPassCheckpoint) "\nmov %rax, %r11\npop %rdx\npop %rax\njmp *%r11\n");
#else
asm(".text\n.balign 4\n" SYMBOL_STRING(pythonCheckpointTrampoline) ":\nstp x0, x1, [sp, #-16]!\nbl " SYMBOL_STRING(pythonDidPassCheckpoint) "\nmov x30, x0\nldp x0, x1, [sp], #16\nret\n");
#endif
// While frames are unwound, code runs below them.
static void giveBackStack(size_t used) { rt().unwindingDepth || rt().stackForPython <= used + 4 * MB || setStackForPython(used + MB); }
void* pythonDidPassCheckpoint()
{
    Checkpoint passed = std::exchange(rt().checkpoint, rt().outerCheckpoints.takeLast());
    giveBackStack(passed.bytes);
    if (uintptr_t limit = vm().pythonStackLimit; limit < limitBelow(rt().checkpoint))
        WTF::atomicCompareExchangeStrong(&vm().pythonStackLimit, limit, limitBelow(rt().checkpoint));
    return passed.returnPC;
}
void* returnPCOfCheckpoints() { return std::bit_cast<void*>(&pythonCheckpointTrampoline); }
static Checkpoint* checkpointAt(CallFrame* callFrame)
{
    uintptr_t address = std::bit_cast<uintptr_t>(TRY(callFrame->returnPCForInspection() == pythonCheckpointTrampoline ? callFrame : nullptr));
    return address == rt().checkpoint.address ? &rt().checkpoint : std::ranges::lower_bound(rt().outerCheckpoints, address, std::greater(), &Checkpoint::address);
}
void* returnPCOf(CallFrame* callFrame) { return checkpointAt(callFrame) ? checkpointAt(callFrame)->returnPC : callFrame->returnPCForInspection(); }
void setReturnPC(CallFrame* callFrame, void* returnPC)
{
    if (Checkpoint* checkpoint = checkpointAt(callFrame))
        return void(checkpoint->returnPC = returnPC);
#if ENABLE(RETURN_ADDRESS_SIGNING)
    returnPC = signReturnAddress(returnPC, callFrame->registers() + CallerFrameAndPC::sizeInRegisters);
#endif
    callFrame->setReturnPC(returnPC);
}

// A frame that is being entered may yet be moved.
static bool hasRoomFor(int frameCount, bool isEntering)
{
    uintptr_t here = std::bit_cast<uintptr_t>(vm().topCallFrame);
    if (here - frameCount * minFrameSize >= limitBelow(rt().checkpoint))
        return true;
    if (here - std::bit_cast<uintptr_t>(vm().softStackLimit()) < rt().stackForNativeCode / 3)
        growStackForNativeCode();
    Checkpoint candidate = belowAllFrames(), best = rt().checkpoint;
    int room = rt().recursionLimit - candidate.depth;
    if (stackLeftForPython(candidate.bytes) < rt().stackForNativeCode / 16)
        rt().isStackExhausted = !setStackForPython(candidate.bytes + MB);
    // The outermost of those nearby that leaves half of the distance to the limit.
    uintptr_t highestLimit = 0;
    forEachFrameUpToCheckpoint([&](CallFrame* callFrame, int count, size_t bytes) {
        candidate.address = std::bit_cast<uintptr_t>(callFrame), candidate.depth -= count;
        highestLimit = highestLimit ?: std::midpoint(limitBelow(candidate), here);
        if (best.address != rt().checkpoint.address && (limitBelow(candidate) > highestLimit || candidate.address - here > 256 * KB))
            return false;
        best = isEntering && candidate.address == here ? best : candidate;
        return candidate.bytes -= bytes, true;
    });
    if (auto* callFrame = std::bit_cast<CallFrame*>(best.address); best.address != rt().checkpoint.address) {
        best.returnPC = callFrame->returnPCForInspection();
        setReturnPC(callFrame, std::bit_cast<void*>(&pythonCheckpointTrampoline));
        rt().outerCheckpoints.append(std::exchange(rt().checkpoint, best));
    }
    return room >= frameCount;
}

static bool passedStackLimit(bool isEntering)
{
    bool hasRoom = hasRoomFor(0, isEntering);
    WTF::atomicStore(&vm().pythonStackLimit, limitBelow(rt().checkpoint));
    if (rt().peakOfStackForPython > rt().stackForPython + 16 * MB && std::exchange(rt().mayShrinkStack, false))
        shrinkStack();
    if (std::exchange(rt().hasCollectedStrings, false))
        rt().stringsToRelease.clear(), rt().growingStrings.removeIf([](auto& entry) { return entry.value.room->hasOneRef() || (!std::exchange(entry.value.isRecent, false) && entry.value.length < 64 * KB); });
    if (rt().didBoxAnonymousNaN && !std::exchange(rt().givesIdentityToEveryNaN, true))
        discardOptimizedCode();
    if (vm().traps().needHandling(VMTraps::AsyncEvents))
        vm().traps().handleTraps(VMTraps::AsyncEvents);
    CodeBlock* codeBlock = vm().topCallFrame->codeBlock();
    auto* generator = isEntering && LinkedCode::of(codeBlock)->formOf(codeBlock->ownerExecutable()) == Form::Resume ? as<PyGenerator>(vm().topCallFrame->thisValue()) : nullptr;
    TRY(!hasError() && (generator || checkSignals()));
    if (generator)
        hasRoom ? checkSignalsOnResumption(generator, vm().topCallFrame) : generator->stateValue() >= 0 ? generator->thrown.clear(), generator->finish(generator->lasti()) : void();
    return hasRoom || !isEntering || raise(ty().RecursionError, "maximum recursion depth exceeded");
}

bool pollInterrupts() { return passedStackLimit(false); }

bool enterFrame()
{
    CallFrame* callFrame = vm().topCallFrame;
    TRY(bindArguments(callFrame));
    callFrame->setArgumentCountIncludingThis(callFrame->codeBlock()->numParameters());
    return std::bit_cast<uintptr_t>(callFrame) >= vm().pythonStackLimit || passedStackLimit(true);
}

// Whether the functions that it inlines stay within the recursion limit.
bool canEnter(CallFrame* callFrame, CodeBlock* optimized)
{
    int needed = optimized->jitCode()->dfgCommon()->m_maxInlineDepth - 1;
    uintptr_t limit = vm().pythonStackLimit;
    if (std::bit_cast<uintptr_t>(callFrame) - needed * minFrameSize >= limit)
        return true;
    bool hasRoom = hasRoomFor(needed, true);
    if (static_cast<intptr_t>(limit) >= 0)
        WTF::atomicCompareExchangeStrong(&vm().pythonStackLimit, limit, limitBelow(rt().checkpoint));
    return hasRoom;
}

// Leaves what can be observed to the baseline code.
bool enterOptimizedFrame(CallFrame* callFrame)
{
    CodeBlock* optimized = callFrame->codeBlock();
    vm().topCallFrame = callFrame;
    callFrame->setCodeBlock(optimized->baselineAlternative());
    callFrame->setCallSiteIndex(CallSiteIndex(BytecodeIndex(0)));
    TRY(static_cast<intptr_t>(vm().pythonStackLimit) >= 0 && canEnter(callFrame, optimized));
    rt().attempt = Runtime::Attempt::Running;
    bool isBound = bindArguments(callFrame);
    rt().attempt = Runtime::Attempt::None;
    clearError(), drainPool(), settle();
    TRY(isBound);
    callFrame->setCodeBlock(optimized);
    return true;
}

const void* didExitOptimizedCode(CallFrame* innermost, unsigned frameCount, unsigned offsetOfRelease)
{
    DeferGCForAWhile deferGC(vm());
    vm().topCallFrame = innermost;
    CodeBlock* old = innermost->codeBlock();
    unsigned target = innermost->bytecodeIndex().offset();
    updateKeyOfTopFrame();
    if (std::exchange(rt().hasMissedReference, false))
        noteExit(old, BytecodeIndex(offsetOfRelease), PyLastReference);
    if (static WeakRandom random { 1 }; rt().checksUntilExit < 0)
        rt().checksUntilExit = random.getUint32(Options::stressPythonExits());
    rt().framesBeforeInstruction.append(hasError() || rt().completedResult ? nullptr : innermost);
    for (CallFrame *callFrame = innermost, *callee = nullptr; frameCount--; callFrame = (callee = callFrame)->callerFrame()) {
        for (PyFrame* frame = rt().topFrame; frame && rt().framesWithPendingSlots; frame = frame->nextRunning) {
            PyTuple* pending = frame->pendingSlots && callFrameOf(frame) == callFrame ? --rt().framesWithPendingSlots, frame->pendingSlots.take() : emptyTuple();
            for (int i = 0; i < pending->size(); ++i) {
                if (pending->at(i))
                    frame->setSlot(i, pending->at(i));
            }
        }
        instrumentAfterExit(callFrame, callee);
    }
    rt().framesBeforeInstruction.removeLast();
    if (drainPool(); hasError() || (!vm().pythonHasToSettle && !hasWork()))
        return innermost->codeBlock() == old ? nullptr : LLInt::getCodePtr<JSEntryPtrTag>(py_reload_frame_trampoline).taggedPtr();
    if (bool isDone = innermost->codeBlock() == old && old->instructions().at(offsetOfRelease).next().offset() == target; !rt().completedResult)
        rt().completedResult = isDone ? Runtime::isStored() : Runtime::isToCome(), isDone ? innermost->setCallSiteIndex(CallSiteIndex(BytecodeIndex(offsetOfRelease))) : void();
    return LLInt::getCodePtr<JSEntryPtrTag>(py_complete_special_call_trampoline).taggedPtr();
}

void noteEffects() { noteDeath(PyFailure); }

bool leaveFrame()
{
    if (vm().pythonFrameKey > std::bit_cast<uintptr_t>(vm().topCallFrame))
        return true;
    const FrameLayout* layout = frameLayoutOf(vm().topCallFrame);
    if (auto info = describe(vm().topCallFrame, vm().topEntryFrame, layout); standsFor(rt().topFrame, info))
        info.lasti = layout->codeBlock->instructions().at(layout->origin.bytecodeIndex())->as<OpPyLeave>().m_unit * 2, rt().topFrame->detach(info);
    return true;
}

void addTraceback(PyException* error, PyFrame* frame, int lasti)
{
    TRY_VOID(!isHidden(frame->function));
    PyTraceback* next = error->wholeTraceback();
    auto* traceback = make<PyTraceback>(ty().traceback);
    initialize(traceback->next, next, traceback->frame, frame);
    traceback->lasti = lasti;
    error->traceback = traceback;
}

void addTraceback(PyException* error, JSValue functionName, JSValue filename, int line)
{
    PoolScope poolScope;
    PyCode* code = TRY_VOID(PyCode::createEmpty(filename, functionName, line));
    PyFrame* frame = newDetachedFrame(TRY_VOID(PyFunction::create(code, newDict())), { });
    frame->lineOverride = line;
    addTraceback(error, frame, frame->savedLasti);
}

// Optimized code calls getters directly.
static void getterMayHaveFailed(const FrameInfo& getter)
{
    TRY_VOID(getter.origin.inlineCallFrame() || isCalledByPython(getter.callFrame));
    FrameInfo caller = TRY_VOID(getter.caller());
    auto instruction = caller.code->instructionAt(caller.lasti / 2);
    if (JSValue self = instruction.op == Op::LOAD_ATTR ? variableAt(getter, 0) : JSValue(); self && !((instruction.arg & 1) && typeOf(self)->tp_getattro == genericGetAttr)) {
        int unit = instruction.unit;
        while (unit && caller.code->instructionAt(unit - 1).unit == instruction.unit)
            --unit;
        setAttributeErrorContext(self, caller.code->names->at(caller.code->instructionAt(unit).arg >> 1));
    }
}

bool completesSpecialCall(CallFrame* callee) { return std::ranges::contains(std::array { py_complete_special_call_trampoline, py_complete_substitute_call_trampoline }, returnPCOf(callee), [](auto id) { return LLInt::getCodePtr<JSEntryPtrTag>(id).untaggedPtr(); }); }

static void letGoOf(CallFrame* callFrame, std::span<const FrameLayout::Place> places)
{
    for (auto& place : places | std::views::reverse)
        releaseInOrder(place.offset ? std::exchange(callFrame->registers()[place.offset], JSValue()).jsValue() : place.constant);
}
void Unwinding::keep(size_t count) { drainPool(), letGoOf(callFrame, temporaries.subspan(count)), temporaries = temporaries.first(count); }

static bool keepsOperandsOnFailure(const FrameLayout* layout)
{
    using enum Op;
    return layout->code && layout->lasti >= 0 && std::ranges::contains(std::array { BINARY_OP, UNARY_NEGATIVE, UNARY_INVERT, CONTAINS_OP, CALL_INTRINSIC_1, CALL_INTRINSIC_2, DICT_MERGE, DICT_UPDATE, LIST_EXTEND, SET_UPDATE, MATCH_CLASS, CHECK_EXC_MATCH, LOAD_FROM_DICT_OR_DEREF, SEND },
        layout->code->instructionAt(layout->lasti / 2).op);
}

// Whether the exception is caught.
static bool unwindFunctions(CallFrame* callFrame)
{
    SetForScope unwindingDepth(rt().unwindingDepth, rt().unwindingDepth + 1);
    auto restoreSite = makeScopeExit([&, site = callFrame->callSiteIndex()] { isOptimized(callFrame) ? callFrame->setCallSiteIndex(site) : void(); });
    for (const FrameLayout* layout = frameLayoutOf(callFrame); layout; layout = layout->caller.get()) {
        EnsureStillAliveScope keepsLayout(callFrame->codeBlock());
        int reraiseLasti = std::exchange(rt().reraiseLasti, Runtime::notReraising);
        bool isReported = std::exchange(rt().hasReportedError, false);
        Unwinding unwinding { callFrame, layout, layout->temporaries().first(std::exchange(rt().isReadyForHandler, false) ? layout->map.keptCount() : layout->temporaries().size()), rt().life.unwinding };
        Reraising reraising(callFrame, layout, reraiseLasti);
        SetForScope current(rt().life.unwinding, &unwinding);
        unwinding.keep(hasEverMonitored() && keepsOperandsOnFailure(layout) ? unwinding.temporaries.size() : std::min<size_t>(std::max(layout->map.survivorCount(), layout->map.keptCount()), unwinding.temporaries.size())), settle();
        if (isTerminationRequested() && mustEnd())
            restoreError(termination());
        PyException* error = isTerminating() ? nullptr : currentError();
        FrameInfo info = describe(callFrame, vm().topEntryFrame, layout);
        if (!std::exchange(layout->hasFailed, true))
            noteExit(layout->codeBlock, layout->origin.bytecodeIndex(), PyFailure);
        bool isCaught = error && layout->hasHandler, isMonitored = error && !info.layout && info.function && info.lasti >= 0;
        if (error && info.isComplete() && info.layout) [[likely]]
            reraiseLasti == Runtime::notReraising ? addTraceback(error, attach(info, nullptr), info.lasti) : void();
        else if (isMonitored) {
            monitorError(Events::C_RAISE, info);
            if (reraiseLasti == Runtime::notReraising && info.isComplete())
                addTraceback(currentError(), attach(info, nullptr), info.lasti);
            isReported ? void() : monitorError(reraiseLasti == Runtime::notReraising ? Events::RAISE : Events::RERAISE, info);
        }
        isCaught &= !isTerminating();
        unwinding.keep(isCaught ? layout->map.keptCount() : info.form == Form::Construct && !layout->map.has(TemporaryMap::IsPrologue)), settle();
        if (isCaught)
            return rt().caughtLasti = info.lasti, rt().comesFromCallee = false, true;
        if (isMonitored)
            monitorError(Events::PY_UNWIND, info), drainPool();
        if (error && info.form == Form::Method && typeOf(error)->layout.classInfo == PyAttributeError::info())
            getterMayHaveFailed(info);
        if (standsFor(rt().topFrame, info))
            rt().topFrame->detach(info);
        if (info.generator && info.isComplete())
            info.generator->finish(info.lasti);
        if (auto* type = as<PyType>(layout->callee.in(callFrame)); layout->isEntry && info.form == Form::Construct && type->tp_finalize)
            ErrorSaver(), type->allocate();
        drainPool();
        rt().comesFromRunningCode = info.form != Form::Construct && (!layout->isEntry || (error && isExactly(error, ty().RecursionError)));
        rt().comesFromGenerator = info.form == Form::Resume;
        rt().comesFromCallee = rt().comesFromRunningCode && (layout->caller || isCalledByPython(callFrame));
        layout->forEachOwnedVariable(callFrame, [](JSValue value) { releaseInOrder(value); });
        unwinding.keep(0);
        if (layout->caller)
            callFrame->setCallSiteIndex(layout->siteOfCaller = layout->siteOfCaller ?: callFrame->codeBlock()->codeOrigins().addCodeOrigin(layout->caller->origin));
    }
    return false;
}

void unwindFrame(CallFrame* callFrame)
{
    TRY_VOID(!std::exchange(rt().hasUnwoundTopFrame, false));
    GoingByResults goingByResults;
    vm().topCallFrame = callFrame;
    if (unwindFunctions(callFrame))
        return rt().stackForPython > 4 * MB ? giveBackStack(belowAllFrames().bytes) : void();
    if (CallFrame* caller = callFrame->callerFrame(); callFrame->callerFrameOrEntryFrame() == vm().topEntryFrame) { }
    else if (!caller->codeBlock())
        releaseArguments(caller);
    else if (const FrameLayout* layout = completesSpecialCall(callFrame) ? frameLayoutOf(caller) : nullptr; layout && layout->frameOfCallee)
        letGoOf(caller, layout->places.subspan(layout->variableCount + layout->map.survivorCount()));
    if (SetForScope unwindingDepth(rt().unwindingDepth, rt().unwindingDepth + isCalledByPython(callFrame)); std::bit_cast<uintptr_t>(callFrame) == rt().checkpoint.address)
        callFrame->setReturnPC(pythonDidPassCheckpoint());
}

// FrameLocalsProxy

struct PyFrameLocals : PyObject {
    PY_CELL(PyFrameLocals, PyObject)
    PY_FIELDS(PyFrame*, frame)
    PyDict* snapshot()
    {
        PyDict* result = TRY_OR(return snapshotOf(*frame, nullptr), frame->extraLocals && frame->extraLocals->size() ? newDict() : nullptr);
        return result->merge(this) ? result : nullptr;
    }
    Size indexOf(JSValue key, bool isReading)
    {
        ssize keyHash = TRY(hash(key));
        for (int i = 0; i < frame->code->slotCount(); ++i) {
            JSValue name = frame->code->localNames->at(i);
            if (hashStr(asStr(name)) == keyHash && TRY(equals(name, key)) && (isReading ? !!variableAt(*frame, i) : !(frame->code->kindOf(i) & CO_FAST_HIDDEN)))
                return i;
        }
        return -1;
    }
    Maybe find(JSValue key)
    {
        ssize i = TRY(indexOf(key, true));
        return i >= 0 ? variableAt(*frame, i) : frame->extraLocals ? frame->extraLocals->find(key) : JSValue();
    }
    PyList* collect(const auto& function)
    {
        PyList* result = newList();
        for (int i = 0; i < frame->code->slotCount(); ++i) {
            if (JSValue value = variableAt(*frame, i))
                result->append(function(frame->code->localNames->at(i), value));
        }
        for (auto [key, value] : *(frame->extraLocals ?: newDict()))
            result->append(function(key, value));
        return result;
    }
    PyList* keys() { return collect([](JSValue key, JSValue) { return key; }); }
    PyDict* extra() { return frame->extraLocals = frame->extraLocals ? frame->extraLocals.get() : newDict(); }
};

PY_TYPE(FrameLocalsProxy, "FrameLocalsProxy", PyFrameLocals, object)
static bool isProxy(JSValue value) { return isExactly(value, TYPE(FrameLocalsProxy)); }
static Failure cannotRemove() { return valueError("cannot remove local variables from FrameLocalsProxy"); }
NEW(FrameLocalsProxy)(PyType* type, const Args& args)
{
    if (args.size() != 1)
        return typeError("FrameLocalsProxy expected 1 argument, got %zd", args.size());
    if (!isExactly(args[0], ty().frame))
        return typeError("expect frame, not %T", args[0]);
    if (args.keywords)
        return typeError("FrameLocalsProxy takes no keyword arguments");
    auto* self = make<PyFrameLocals>(type);
    self->frame = as<PyFrame>(args[0]);
    return self;
}
SLOT(FrameLocalsProxy, tp_repr)(PyFrameLocals* self)
{
    ReprGuard guard(self);
    return guard.isRecursive ? STR("{...}") : repr(TRY(self->snapshot()));
}
SLOT(FrameLocalsProxy, tp_richcompare)(PyFrameLocals* self, JSValue other, CompareOp op)
{
    if (isProxy(other) && (op == EQ || op == NE))
        return pyBool((self->frame == as<PyFrameLocals>(other)->frame) == (op == EQ));
    return isDict(other) ? richCompare(TRY(self->snapshot()), other, op) : NotImplemented;
}
SLOT(FrameLocalsProxy, tp_iter)(PyFrameLocals* self) { return iter(self->keys()); }
SLOT(FrameLocalsProxy, mp_length)(PyFrameLocals* self) { return self->keys()->size(); }
SLOT(FrameLocalsProxy, mp_subscript)(PyFrameLocals* self, JSValue key)
{
    JSValue value = TRY(self->find(key));
    return value ? value : raise(ty().KeyError, "local variable '%R' is not defined", key);
}
SLOT(FrameLocalsProxy, mp_ass_subscript)(PyFrameLocals* self, JSValue key, JSValue value)
{
    ssize i = TRY(self->indexOf(key, false));
    if (i < 0 || !value)
        return i >= 0 ? cannotRemove() : value ? self->extra()->set(key, value) : self->frame->extraLocals ? self->extra()->remove(key) : keyError(key);
    PyCell* cell = cellAt(*self->frame, i);
    if (JSValue old = self->frame->slot(i); !cell && isCounting(old) && old != value)
        TRY((self->frame->overwritten = self->frame->overwritten.get() ?: newList())->append(old)); // The stack may have borrowed it.
    cell ? void(cell->value = value) : self->frame->setSlot(i, value);
    return true;
}
SLOT(FrameLocalsProxy, sq_contains)(PyFrameLocals* self, JSValue key) { return !!TRY(self->find(key)); }
static bool merge(JSValue self, JSValue other)
{
    TRY(isDict(other) || isProxy(other));
    FOR_EACH(key, TRY(mappingKeys(other)))
        TRY(setItem(self, key, TRY(getItem(other, key))));
    return true;
}
SLOT(FrameLocalsProxy, nb_or)(JSValue self, JSValue other)
{
    PyDict* result = newDict();
    return !isDict(other) && !isProxy(other) ? NotImplemented : result->merge(self) && result->merge(other) ? result : nullptr;
}
SLOT(FrameLocalsProxy, nb_inplace_or)(JSValue self, JSValue other) { return merge(self, other) ? self : hasError() ? JSValue() : NotImplemented; }
DEF(FrameLocalsProxy, __contains__)(JSValue self, JSValue key) { return pyBool(contains(self, key)); }
DEF(FrameLocalsProxy, __getitem__)(JSValue self, JSValue key) { return getItem(self, key); }
DEF(FrameLocalsProxy, update)(JSValue self, JSValue other) { return merge(self, other) ? None : typeError("update() argument must be dict or another FrameLocalsProxy"); }
DEF(FrameLocalsProxy, __reversed__)(PyFrameLocals* self)
{
    PyList* keys = self->keys();
    keys->reverse();
    return keys;
}
DEF(FrameLocalsProxy, copy)(PyFrameLocals* self) { return self->snapshot(); }
DEF(FrameLocalsProxy, keys)(PyFrameLocals* self) { return self->keys(); }
DEF(FrameLocalsProxy, items)(PyFrameLocals* self) { return self->collect([](JSValue key, JSValue value) { return tupleOf(key, value); }); }
DEF(FrameLocalsProxy, values)(PyFrameLocals* self) { return self->collect([](JSValue, JSValue value) { return value; }); }
DEF(FrameLocalsProxy, get, "($self, /, *args)")(PyFrameLocals* self, Values args)
{
    return args.size() - 1 > 1 ? typeError("get expected 1 or 2 arguments") : FrameLocalsProxy_mp_subscript(self, args[0]) ?: swallow(ty().KeyError) ? orNone(Args(args).get(1)) : JSValue();
}
DEF(FrameLocalsProxy, pop, "($self, key, default=<unrepresentable>, /)")(PyFrameLocals* self, JSValue key, JSValue defaultValue)
{
    return TRY(self->indexOf(key, false)) >= 0 ? cannotRemove() : TRY(self->extra()->pop(key)) ?: defaultValue ?: keyError(key);
}
DEF(FrameLocalsProxy, setdefault, "($self, /, *args)")(PyFrameLocals* self, Values args)
{
    if (args.size() - 1 > 1)
        return typeError("setdefault expected 1 or 2 arguments");
    JSValue value = noted(FrameLocalsProxy_mp_subscript(self, args[0]));
    TRY(value || (swallow(ty().KeyError) && setItem(self, args[0], value = orNone(Args(args).get(1)))));
    return value;
}

JSValue PyFrame::localsObject() { return needsProxy(*this) ? FrameLocalsProxy___new__(TYPE(FrameLocalsProxy), { this }) : (locals = locals ? locals.get() : newDict()).get(); }

// frame

static JSValue lineOrNone(int line) { return line < 0 ? None : jsNumber(line); }

PY_TYPE(frame, "frame", PyFrame, object)
SLOT(frame, tp_repr)(PyFrame* self) { return format("<frame at %p, file %R, line %d, code %S>", self, self->code->filename, self->line(), self->code->name); }
DEF(frame, clear)(PyFrame* self)
{
    if (self->generator)
        return noneIf(clearGeneratorFrame(self->generator));
    if (self->key)
        return runtimeError("cannot clear an executing frame");
    self->trace.clear();
    self->extraLocals.clear();
    self->overwritten.clear();
    self->savedSlots.clear();
    self->locals.clear();
    return None;
}
DEF(frame, __sizeof__)(PyFrame* self) { return pyInt(ty().frame->basicSize + 8 * (self->code->slotCount() + self->code->stackSize)); }
MEMBER(frame, f_trace_lines, traceLines, Writable)
GETTER(frame, f_back)(PyFrame* self) { return orNone(self->back()); }
GETTER(frame, f_locals)(PyFrame* self) { return self->localsObject(); }
GETTER(frame, f_lineno)(PyFrame* self) { return lineOrNone(self->line()); }
SETTER(frame, f_lineno)(PyFrame* self, Given value) { return setFrameLine(self, value); }
GETTER(frame, f_trace)(PyFrame* self) { return orNone(self->trace); }
SETTER(frame, f_trace)(PyFrame* self, JSValue value)
{
    self->trace = unlessNone(value);
    return !self->trace || !self->traceOpcodes || setOpcodeTrace(self, true);
}
GETTER(frame, f_lasti)(PyFrame* self) { return jsNumber(self->lasti()); }
GETTER(frame, f_globals)(PyFrame* self) { return self->function->globals; }
GETTER(frame, f_builtins)(PyFrame* self) { return self->function->builtins; }
GETTER(frame, f_code)(PyFrame* self) { return AUDIT("object.__getattr__", self, ID(f_code)) ? self->code : JSValue(); }
GETTER(frame, f_trace_opcodes)(PyFrame* self) { return pyBool(self->traceOpcodes); }
SETTER(frame, f_trace_opcodes)(PyFrame* self, JSValue value)
{
    if (!value.isBoolean())
        return value ? typeError("attribute value type must be bool") : attributeError("attribute 'f_trace_opcodes' of '%.100s' objects cannot be deleted", self);
    self->traceOpcodes = value.isTrue();
    return (self->traceOpcodes && !self->trace) || setOpcodeTrace(self, self->traceOpcodes);
}
GETTER(frame, f_generator)(PyFrame* self) { return orNone(self->generator); }

// traceback

int PyTraceback::line() { return lineno == -1 ? frame->code->lineAt(lasti) : lineno; }

PY_TYPE(traceback, "traceback", PyTraceback, object)
NEW(traceback)(PyType* type, JSValue next, PyFrame* frame, int lasti, int line)
{
    if (!isNone(next) && !isExactly(next, type))
        return typeError("expected traceback object or None, got '%s'", next);
    auto* self = make<PyTraceback>(type);
    self->next = asOrNull<PyTraceback>(next);
    self->frame = frame;
    self->lasti = lasti;
    self->lineno = line;
    return self;
}
DEF(traceback, __dir__)(JSValue) { return listOf(ID(tb_frame), ID(tb_next), ID(tb_lasti), ID(tb_lineno)); }
MEMBER(traceback, tb_frame, frame, ReadOnly | AuditRead)
MEMBER(traceback, tb_lasti, lasti)
GETTER(traceback, tb_next)(PyTraceback* self) { return orNone(self->next); }
SETTER(traceback, tb_next)(PyTraceback* self, JSValue value)
{
    if (!value)
        return typeError("can't delete tb_next attribute");
    if (!isNone(value) && !isExactly(value, ty().traceback))
        return typeError("expected traceback object, got '%s'", value);
    for (auto* cursor = asOrNull<PyTraceback>(value); cursor; cursor = cursor->next)
        TRY(cursor != self || valueError("traceback loop detected"));
    self->next = asOrNull<PyTraceback>(value);
    return true;
}
GETTER(traceback, tb_lineno)(PyTraceback* self) { return self->lineno < -1 ? pyInt(self->lineno) : lineOrNone(self->line()); }

bool printTraceback(JSValue value, JSValue file)
{
    PoolScope poolScope;
    constexpr int maxRepeats = 3;
    JSValue limitObject = rt().sys->get(ID(tracebacklimit));
    int64_t limit = limitObject && isInt(limitObject) ? clampToInt64(limitObject) : 1000;
    if (limit <= 0)
        return true;
    TRY(writeToFile(file, STR("Traceback (most recent call last):\n")));
    auto* traceback = as<PyTraceback>(value);
    for (PyTraceback* ahead = traceback; ahead; ahead = ahead->next)
        traceback = limit-- > 0 ? traceback : traceback->next.get();
    JSString* last = emptyStr();
    for (int count = 0;; traceback = traceback->next) {
        PyCode* code = traceback ? traceback->frame->code.get() : nullptr;
        JSString* line = code ? TRY(format("  File \"%U\", line %d, in %U\n", code->filename, traceback->line(), code->name)) : emptyStr();
        if (!equalStrings(line, std::exchange(last, line)) || !code || traceback->line() == -1) {
            int more = std::exchange(count, 0) - maxRepeats;
            TRY(more <= 0 || writeToFile(file, format("  [Previous line repeated %d more time%s]\n", more, more > 1 ? "s" : "")));
        }
        if (!code)
            return true;
        if (++count > maxRepeats)
            continue;
        TRY(writeToFile(file, line) && (displaySourceLine(file, code->filename, traceback->line(), 4) || (!errorMatches(ty().KeyboardInterrupt) && (clearError(), true))) && checkSignals());
    }
}

bool displaySourceLine(JSValue file, JSValue filename, int line, int indent)
{
    PoolScope poolScope;
    if (view(asStr(filename)).startsWith('<') && view(asStr(filename)).endsWith('>'))
        return true;
    JSValue io = TRY(importModule(ID(io))), binary = callMethod(io, ID(open), filename, STR("rb")), path = orNone(rt().sys->get(ID(path))), text;
    for (ssize i = 0; !binary && isList(path) && i < asList(path)->size(); ++i) {
        if (JSValue entry = asList(path)->at(i); clearError(), isStr(entry))
            binary = callMethod(io, ID(open), format(asStr(entry)->length() ? "%U/%U" : "%U%U", entry, Str(filename).substring(Str(filename).reverseFind('/') + 1)), STR("rb"));
    }
    char start[1024];
    CString encoding = findSourceEncoding({ start, start + std::max<ssize>(pread(TRY(toFileDescriptor(TRY(binary))), start, sizeof(start), 0), 0) });
    JSValue stream = callMethod(io, ID(TextIOWrapper), binary, newStr(encoding.data() ?: "utf-8"));
    for (PoolMark mark; stream && line-- > 0 && (mark.reset(), text = callMethod(stream, ID(readline))) && asStr(text)->length();) { }
    clearError(), callMethod(stream ?: binary, ID(close)), clearError();
    return text && asStr(text)->length() && writeToFile(file, format("%s%U\n", std::string(indent, ' '), callMethod(callMethod(text, ID(lstrip), STR(" \t\f")), ID(removesuffix), STR("\n"))));
}

#include "PyFrame.inc"

} // namespace JSC::Py
