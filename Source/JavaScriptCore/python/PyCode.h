#pragma once

#include "Py.h"
#include "PyHooks.h"
#include "PyOpcodes.h"

namespace JSC::Py {

extern TypeSpec FutureIter_spec, asend_spec, dict_keyiterator_spec, enumerate_spec, zip_spec, reversed_spec, list_reverseiterator_spec, range_iterator_spec, list_iterator_spec, tuple_iterator_spec, array_spec;

// A part of a code object that is unmarshalled when it is needed.
template<typename> struct Lazy;
void finishReading(PyCode*);
template<typename T, typename Offset> struct Field<Lazy<T>, Offset> : private Field<T*, Offset> {
    using Field<T*, Offset>::operator=, Field<T*, Offset>::isVisible;
    T* get() const
    {
        if (!Field<T*, Offset>::get()) [[unlikely]]
            finishReading(std::bit_cast<PyCode*>(std::bit_cast<uintptr_t>(this) - Offset::get()));
        return Field<T*, Offset>::get();
    }
    operator T*() const { return get(); }
    operator JSValue() const { return get(); }
    T* operator->() const { return get(); }
    T& operator*() const { return *get(); }
};

struct PyCode : PyObject {
    PY_CELL(PyCode, PyObject)
    PY_FIELDS(JSValue, filename, JSValue, name, JSValue, qualname, Lazy<PyBytes>, code, Lazy<PyBytes>, lineTable, Lazy<PyBytes>, exceptionTable, Lazy<PyTuple>, constants, Lazy<PyTuple>, names,
        Lazy<PyTuple>, localNames, Lazy<PyBytes>, localKinds, LinkedCode*, dynamicLink, CodeMonitoring*, monitoring, MarshalledCode*, unread)
    struct Parts {
        JSValue filename;
        JSValue name;
        JSValue qualname;
        int flags;
        PyBytes* code;
        int firstLine;
        PyBytes* lineTable;
        PyTuple* constants;
        PyTuple* names;
        PyTuple* localNames;
        PyBytes* localKinds;
        int argCount;
        int positionalOnlyCount;
        int keywordOnlyCount;
        int stackSize;
        PyBytes* exceptionTable;
    };
    static PyCode* create(const Parts&);
    static PyCode* createWithoutContents(const Parts&, Bytes localKinds);
    PyCode* setContents(const Parts&);
    JSValue docString();
    void clearBeforeWeakRefs() { unread ? void() : void(constants = emptyTuple()); }
    static PyCode* createEmpty(JSValue filename, JSValue name, int firstLine);

    struct Position {
        int line { -1 };
        int endLine { -1 };
        int column { -1 };
        int endColumn { -1 };
    };
    // Reads the line table. Offsets are in bytes.
    struct Ranges {
        Ranges(PyCode* code) : Ranges(code->lineTable->span(), code->firstLine) { }
        Ranges(Bytes table, int firstLine) : cursor(table.data()), limit(std::to_address(table.end())), computedLine(firstLine) { }
        Position at(int offset);
        bool next();
        const uint8_t* cursor;
        const uint8_t* limit;
        int start { 0 };
        int end { 0 };
        int computedLine;
        int firstByte { 0 };
        Position position;
    };
    Position positionAt(int offset);
    int lineAt(int offset);
    struct Handler {
        int start; // In code units.
        int end;
        int target;
        int depth;
        bool pushesLasti;
    };
    Vector<Handler> handlers();
    struct Instruction {
        int jumpTarget() const { return op == Op::JUMP_BACKWARD || op == Op::JUMP_BACKWARD_NO_INTERRUPT || op == Op::END_ASYNC_FOR ? next - arg : next + arg; }
        Op op;
        int arg;
        int unit; // After any EXTENDED_ARG.
        int next;
    };
    static ALWAYS_INLINE Instruction instructionAt(Bytes code, int unit)
    {
        unsigned arg = code[unit * 2 + 1];
        while (code[unit * 2] == static_cast<uint8_t>(Op::EXTENDED_ARG) && unit * 2 + 2 < std::ssize(code)) [[unlikely]]
            arg = arg << 8 | code[++unit * 2 + 1];
        Op op = static_cast<Op>(code[unit * 2]);
        return { op, static_cast<int>(arg), unit, unit + 1 + cacheEntries(op) };
    }
    Instruction instructionAt(int unit) { return instructionAt(code->span(), unit); }

    int unitCount() const { return code->size() / 2; }
    int slotCount() const { return localNames->size(); } // co_nlocalsplus
    uint8_t kindOf(int slot) const { return localKinds->data()[slot]; }
    int parameterCount() const { return argCount + keywordOnlyCount + !!(flags & CO_VARARGS) + !!(flags & CO_VARKEYWORDS); }
    bool hasSimpleParameters() const { return parameterCount() == argCount; }
    bool isResumable() const { return flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR); }
    PyTuple* namesOfKind(uint8_t kind);

    int flags { 0 };
    int firstLine { 0 };
    int argCount { 0 };
    int positionalOnlyCount { 0 };
    int keywordOnlyCount { 0 };
    int stackSize { 0 };
    int localCount { 0 };
    int cellCount { 0 };
    int freeCount { 0 };
    int firstTraceable { 0 }; // The code unit of the first RESUME.
    unsigned linkCount { 0 };
    unsigned indexInUnread { 0 };
    unsigned eraOfTrampoline { 0 };
    void* trampoline { nullptr };
};

enum class Form : uint8_t {
    Plain, // The locals of code that is not CO_OPTIMIZED are the globals.
    Method, // The first argument is `this`.
    Body, // `this` is the mapping of the locals.
    Resume, // `this` is the generator. An empty argument asks to throw.
    Construct, // Of __init__. The callee is the type.
};
constexpr unsigned numberOfForms = 5;

// A code object bound to its globals, and what has been compiled from it. Without globals, the code asks the function for them.
struct LinkedCode : JSCell {
    PY_CELL(LinkedCode, JSCell)
    PY_FIELDS(Unowned<PyCode*>, code, Unowned<PyDict*>, globals, Unowned<PyDict*>, builtins, PyCallee*, resumeFunction, Unowned<PyTuple*>, children, Unowned<PyBytes*>, yields, ValueArray*, translations,
        Unowned<GlobalCell*>, nameCell, Unowned<GlobalCell*>, builtinsCell)
    LinkedCode(VM& vm, Structure* structure) : Base(vm, structure) { }
    static LinkedCode* link(PyCode*, JSValue globals, JSValue builtins);
    static LinkedCode* of(const CodeBlock* codeBlock) { return as<LinkedCode>(codeBlock->unlinkedCodeBlock()->constantRegisters()[0].get()); }
    enum Table { Locations, Temporaries, Sites, States, Copies }; // The last three are for instrumented code. See Translator.
    static PyBytes* table(UnlinkedCodeBlock* codeBlock, Table table) { return asOrNull<PyBytes>(as<PyTuple>(codeBlock->constantRegisters()[1].get())->at(table)); }
    static PyBytes* table(const CodeBlock* codeBlock, Table which) { return table(codeBlock->unlinkedCodeBlock(), which); }
    void keepTranslation(Form, bool isInstrumented, UnlinkedCodeBlock*);
    Form formOf(ExecutableBase* executable) { return static_cast<Form>(std::ranges::find(executables, executable, &WriteBarrier<FunctionExecutable>::get) - executables); }
    struct Copy {
        unsigned offset;
        VirtualRegister copy, variable;
    };
    struct Yield {
        int unit;
        uint16_t depth;
        bool isDelegating { false };
        bool closesSilently { false };
        int positionOfHandledException { -1 };
    };
    LinkedCode* child(int constantIndex);
    FunctionExecutable* executable(Form form) { return executables[static_cast<int>(form)].get() ?: makeExecutable(form); }
    FunctionExecutable* makeExecutable(Form);
    bool hasBuiltinsIn(JSValue global) { return global && (global == builtins || (global.isCell() && global.asCell()->classInfo() == PyModule::info() && as<PyModule>(global)->dict == builtins)); }
    template<typename Visitor> void visitMore(Visitor& visitor) { visitor.append(executables, executables + numberOfForms); }
    WriteBarrier<FunctionExecutable> executables[numberOfForms];
    InlineWatchpointSet hasNoFrameObjects { IsWatched };
    std::atomic<unsigned> interruptCount { 0 }; // Of optimized loops.
    std::atomic<bool> hasLongLoops { false };
    std::atomic<bool> isReliedOn { false }; // Set by a compiler before it looks at a function.
    InlineWatchpointSet hasSameFunctions[3] { IsWatched, IsWatched, IsWatched }; // One after the other.
    InlineWatchpointSet& reliance() { return *std::find_if(hasSameFunctions, hasSameFunctions + 2, [](auto& set) { return set.isStillValid(); }); }
    void functionDidChange() { isReliedOn.exchange(false) ? reliance().fireAll(Py::vm(), "Python function changed") : void(); }
};

// The registers that own values of the stack during an instruction: flags, three counts, and an item for each.
struct TemporaryMap {
    enum Flag { IsPrologue = 1, HasReturned = 2, IsCall = 4 /* The operands are handed over, if the call is made. */, Resumes = 8 };
    static constexpr int16_t sent = INT16_MIN; // Otherwise the number of the register, counted from the end of the variables.
    static TemporaryMap at(UnlinkedCodeBlock*, unsigned offset);
    static TemporaryMap at(const CodeBlock* codeBlock, BytecodeIndex index) { return at(codeBlock->unlinkedCodeBlock(), index.offset()); }
    static int32_t ownedParameters(UnlinkedCodeBlock*); // Whatever the caller has handed over.
    static bool isNeededBy(OpcodeID);
    static unsigned maxCount(const CodeBlock*);
    bool has(Flag flag) const { return data[0] & flag; }
    int count() const { return data[1]; }
    int survivorCount() const { return data[2]; } // The others are operands.
    int keptCount() const { return data[3]; } // By the handler.
    VirtualRegister registerAt(int i, const auto* codeBlock) const { return data[4 + i] == sent ? virtualRegisterForArgumentIncludingThis(1) : virtualRegisterForLocal(codeBlock->numVars() + data[4 + i]); }
    const int16_t* data;
};

// A function and the form in which it is called as a method take turns in owning each other.
struct PyForm : PyCallee {
    PY_CELL(PyForm, PyCallee)
    PY_FIELDS(PyFunction*, ownedFunction)
};

struct PyFunction : PyCallee {
    PY_CELL(PyFunction, PyCallee)
    PY_FIELDS(PyDict*, globals, JSValue, builtins, JSValue, name, JSValue, qualname, PyTuple*, defaults, PyDict*, keywordDefaults, JSValue, doc /* If it is not in the code. */, JSValue, module,
        JSValue, annotations, JSValue, annotate, PyTuple*, typeParams, PyForm*, methodFormIfMade, PyCode*, ownedCode)
    static PyFunction* create(LinkedCode*, PyDict* globals, JSValue builtins);
    static PyFunction* create(PyCode*, PyDict* globals);
    static JSObject* allocateDefault(PyType*) { RELEASE_ASSERT_NOT_REACHED(); }
    PyCode* code() const { return linked->code; }
    PyForm* methodForm();
    void setClosure(PyTuple* cells) { didReplace(this, closure.exchange(cells), cells); }
    void visitAllReferences(auto& visitor) { visitor(globals, builtins, module, defaults, keywordDefaults, doc), visitor.properties(this), visitor(closure, annotations, annotate, typeParams, ownedCode, name, qualname), visitor(ownedForm()); }
    PyForm* ownedForm() { return methodFormIfMade && !methodFormIfMade->ownedFunction ? methodFormIfMade.get() : nullptr; }
};

// Generators, coroutines and asynchronous generators. Compiled code addresses the fields and slots as internal fields.
struct PyGenerator : PyObject {
    PY_CELL(PyGenerator, PyObject)
    PY_FIELDS(Unowned<JSValue>, state, PyCallee*, resumeFunction, JSValue, thrown, PyFunction*, function, PyCode*, code, PyFrame*, frame, JSValue, name, JSValue, qualname, JSValue, originOrFinalizer,
        JSValue, locals)
    static constexpr JSType exactJSType = PyGeneratorType;
    static constexpr JSType derivedJSType = PyGeneratorType;
    enum State : int { Finished = -2, Running = -1, Created = 0 }; // Otherwise the number of the yield.

    static JSObject* allocateDefault(PyType*) { RELEASE_ASSERT_NOT_REACHED(); }
    int stateValue() const { return state->asInt32(); }
    bool isSuspended() const { return stateValue() > Created; }
    JSValue* slots() { return reinterpret_cast<JSValue*>(this + 1); } // The locals, then the saved stack.
    JSValue delegate(); // What `yield from` or `await` is waiting for.
    JSValue unfinishedImport();
    int lasti();
    LinkedCode::Yield currentYield() { return reinterpret_cast<LinkedCode::Yield*>(resumeFunction->linked->yields->data())[stateValue()]; }
    void finish(int lasti);
    template<typename Visitor> void visitMore(Visitor& visitor) { visitor.appendValues(reinterpret_cast<WriteBarrier<Unknown>*>(slots()), slotCount); }
    void visitAllReferences(auto& visitor) { visitor(thrown, frame), std::ranges::for_each(Values(slots(), slotCount) | std::views::reverse, std::ref(visitor)), visitor(locals, function, originOrFinalizer, resumeFunction, code, name, qualname); }
    bool needsFinalizing();
    void willDie() { finish(frame ? lasti() : 0); }
    unsigned slotCount : 28 { 0 }; // Compiled code takes this word for a number.
    bool hooksInitialized : 1 { false };
    bool isClosed : 1 { false };
    bool isRunningAsync : 1 { false };
    uint64_t birth { rt().birthCount++ };
};
constexpr unsigned firstGeneratorSlot = (sizeof(PyGenerator) - sizeof(PyObject)) / sizeof(JSValue);
static_assert(sizeof(PyFunction) == sizeof(PyCallee) + 13 * sizeof(JSValue), "Compiled code only knows of fields");
#define PY_FIELD(Class, name) static_cast<unsigned>((::JSC::Py::Class::name##Offset::get() - sizeof(::JSC::Py::PyObject)) / sizeof(JSValue))

// Where the values of a function are while it executes an instruction.
struct FrameLayout {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(FrameLayout);
    struct Place {
        Place(ValueRecovery);
        JSValue in(CallFrame* callFrame) const { return offset ? callFrame->registers()[offset].jsValue() : constant; } // Unless it is unboxed.
        JSValue constant;
        int offset;
    };
    FrameLayout(CallFrame*, CodeOrigin);
    auto temporaries() const { return places.subspan(variableCount, map.has(TemporaryMap::IsCall) && !keepsArguments ? map.survivorCount() : map.count()); }
    Ownership ownershipIn(CallFrame*) const;
    void forEachOwnedVariable(CallFrame*, const ScopedLambda<void(JSValue)>&) const; // In the order in which they die.
    CodeOrigin origin;
    CodeBlock* codeBlock;
    LinkedCode* linked { LinkedCode::of(codeBlock) };
    PyCode* code { linked->code };
    TemporaryMap map { TemporaryMap::at(codeBlock, origin.bytecodeIndex()) };
    Form form { linked->formOf(codeBlock->ownerExecutable()) };
    bool isOptimized;
    bool isEntry { !origin.bytecodeIndex().offset() && !origin.inlineCallFrame() };
    bool hasHandler { !!codeBlock->handlerForBytecodeIndex(origin.bytecodeIndex()) };
    bool keepsArguments { false };
    mutable bool hasFailed { false };
    mutable CallSiteIndex siteOfCaller { 0U };
    unsigned depth { origin.inlineDepth() - 1 };
    int stackOffset { origin.stackOffset() };
    int lasti;
    int variableCount { form == Form::Resume ? 0 : code->slotCount() - code->freeCount };
    int frameOfCallee;
    Place callee, thisValue;
    ValueRecovery firstArgument;
    Vector<Place, 6> places; // The variables, then the temporaries.
    std::unique_ptr<FrameLayout> caller;
};
struct Unwinding {
    void keep(size_t count);
    CallFrame* callFrame;
    const FrameLayout* layout;
    std::span<const FrameLayout::Place> temporaries; // Those that are left.
    Unwinding* previous;
};
// The frame seems to be where the handler has been entered from.
struct Reraising {
    Reraising(CallFrame* callFrame, const FrameLayout* layout, int lasti) : callFrame(callFrame), layout(layout), lasti(lasti) { rt().life.reraising = lasti >= 0 ? this : previous; }
    ~Reraising() { rt().life.reraising = previous; }
    CallFrame* callFrame;
    const FrameLayout* layout;
    int lasti;
    Reraising* previous { rt().life.reraising };
};
struct FrameLayouts {
    using Key = std::pair<CodeBlock*, unsigned>;
    FrameLayout* find(CallFrame*, Key);
    UncheckedKeyHashMap<Key, std::unique_ptr<FrameLayout>, DefaultHash<Key>, PairHashTraits<HashTraits<CodeBlock*>, WTF::UnsignedWithZeroKeyHashTraits<unsigned>>> all;
    std::pair<Key, FrameLayout*> recent[256] { };
};
ALWAYS_INLINE const FrameLayout* frameLayoutOf(CallFrame* callFrame)
{
    FrameLayouts::Key key { callFrame->codeBlock(), callFrame->callSiteAsRawBits() };
    auto& recent = rt().frameLayouts->recent[((std::bit_cast<uintptr_t>(key.first) >> 6) * 31 + key.second + (key.second >> 5)) % 256];
    if (recent.first != key) [[unlikely]]
        recent = { key, rt().frameLayouts->find(callFrame, key) };
    return recent.second;
}

// A running Python function, found by walking the stack.
struct FrameInfo {
    JSValue slot(int) const; // Not looking through cells.
    JSValue locals() const;
    std::optional<FrameInfo> caller() const;
    bool isComplete() const { return function && lasti >= (generator ? 0 : code->firstTraceable * 2); }
    PyCode* code;
    PyFunction* function;
    PyGenerator* generator;
    CallFrame* callFrame;
    EntryFrame* entryFrame;
    CodeOrigin origin;
    void* key; // Where the call frame is, or would be if it had not been inlined.
    Form form;
    int lasti;
    const FrameLayout* layout { nullptr }; // Unless code blocks may be replaced, or nothing may be allocated.
};

struct PyFrame : PyObject {
    PY_CELL(PyFrame, PyObject)
    PY_FIELDS(PyCode*, code, PyFunction*, function, JSValue, locals, PyTuple*, savedSlots, PyFrame*, savedBack, Unowned<PyGenerator*>, generator, JSValue, trace, PyDict*, extraLocals, PyList*, overwritten,
        Unowned<PyFrame*>, nextRunning, PyTuple*, pendingSlots /* Assigned while the function is running optimized code. */, Unowned<PyFrame*>, callee /* Of JavaScript, until it is known what comes next. */)
    std::optional<FrameInfo> running();
    void detach(const FrameInfo&);
    void saveSlots(const FrameInfo* unlessGenerator = nullptr);
    PyFrame* back();
    int lasti();
    int line();
    JSValue slot(int); // Not looking through cells.
    void setSlot(int, JSValue);
    JSValue localsObject(); // f_locals
    void visitMoreReferences(ReferenceVisitor& visitor) { visitor.isForPrograms ? void() : visitor(nextRunning); }
    void* key { nullptr };
    CallFrame* machineFrame { nullptr };
    EntryFrame* entryFrame { nullptr };
    int savedLasti { -1 };
    int lastiOverride { -1 };
    int lineOverride { 0 };
    unsigned inlineDepth { 0 };
    bool traceLines { true };
    bool traceOpcodes { false };
    bool isShown { false }; // While it was running.
};

VirtualRegister registerOfSlot(PyCode*, Form, int slot);
int lastiAt(Bytes locations, unsigned bytecodeOffset);
void* returnPCOfCheckpoints();
// The frames of JavaScript that was compiled ahead of time have no header. There are none between enter() and the next entry.
inline bool mayBeCompiled(EntryFrame* entryFrame = vm().topEntryFrame) { return vm().hasCompiledCode() && !functionOrNull(vmEntryRecord(entryFrame)->m_context); }
inline bool isPython(CallFrame* callFrame) { return !callFrame->isNativeCalleeFrame() && !callFrame->isZombieFrame() && callFrame->codeBlock() && callFrame->codeBlock()->isPython(); }
inline bool isCalledByPython(CallFrame* callFrame) { return callFrame->callerFrameOrEntryFrame() != vm().topEntryFrame && callFrame->callerFrame()->codeBlock(); } // And not by a stub that keeps the arguments.
inline bool isOptimized(CallFrame* callFrame) { return JITCode::isOptimizingJIT(callFrame->codeBlock()->jitType()); }
CodeBlock* codeBlockAt(CallFrame*, CodeOrigin);
JSValue recover(CallFrame*, CodeOrigin, VirtualRegister);
void updateKeyOfTopFrame();
inline void noteExit(CodeBlock* codeBlock, BytecodeIndex index, ExitKind kind) { DFG::PythonExitSites { static_cast<uint8_t*>(const_cast<void*>(codeBlock->instructionsRawPointer())) }.add(index.offset(), kind); }
void keepWhatIsRunning(LinkedCode*);
void withoutCompilers(const ScopedLambda<void()>&); // They expect a function to keep its code.
inline Ownership ownershipOf(CallFrame* callFrame) { return { callFrame->uncheckedArgument(0).asInt32() }; }
void forEachOwnedArgument(CallFrame*, const ScopedLambda<void(JSValue)>&);
void forEachRunningFrame(const ScopedLambda<void(CallFrame*, CallFrame* calleeOrNull)>&);
std::optional<FrameInfo> frameInfoAt(ssize depth = 0);
std::optional<FrameInfo> firstFrom(CallFrame*, EntryFrame*, bool mayAllocate = false);
CallFrame* readableFrom(CallFrame*, EntryFrame*&);
inline CallFrame* callerOf(CallFrame* callFrame, EntryFrame*& entryFrame) { return readableFrom(callFrame->callerFrame(entryFrame), entryFrame); }
struct StackVisitor { // Says whether it wants more.
    const ScopedLambda<bool(uint64_t)>& thread;
    const ScopedLambda<bool(StringView file, int line, StringView name)>& frame;
};
void visitStacks(const StackVisitor&);
void prepareToVisitStacks();
bool visitStacksAtAnyTime(Runtime&, void* contextOfSignal, const StackVisitor&);
PyFrame* frameOf(PyGenerator*);
PyFrame* newDetachedFrame(PyFunction*, JSValue locals);
PyFrame* currentFrame(ssize depth = 0);
// Programs are shown the frames of JavaScript, too.
void forEachFrameOfJS(const std::optional<FrameInfo>& inner, const std::optional<FrameInfo>& outer, ssize& toSkip, const ScopedLambda<bool(PyFrame*)>&);
void forEachShownFrame(ssize toSkip, const ScopedLambda<bool(PyFunction*, PyCode*, int lasti)>&);
PyFrame* shownFrame(ssize depth = 0);
PyFunction* shownFunction(ssize depth = 0);
PyDict* shownGlobals();
PyDict* currentGlobals();
JSValue currentBuiltins();
JSValue currentLocals();
JSValue localsToList(); // By dir() and vars().
int inheritedCompilerFlags();
int recursionDepth();
void* returnPCOf(CallFrame*);
void setReturnPC(CallFrame*, void*);
const void* const* operationTable();
const void* attemptOf(Operation); // Returns the empty value instead of raising or having unexpected effects.
bool prepareToCallInstances(JSValue callee); // Whether py_virtual_call_trampoline knows how.
JSValue callFromJS();
JSValue constructFromJS();
Owned enterWithLoans(JSFunction*, JSValue thisValue, Values);
JSValue adaptToKeywords(JSObject* foreignFunction);

JSValue enter(JSFunction* callee, JSValue thisValue, Values, bool steals = false /* From the instruction that is running. */, unsigned poolSizeBeforeBinding = UINT_MAX);
JSValue resume(PyGenerator*, JSValue sentOrEmpty);
Owned enterInPlaceOf(CallFrame*, JSFunction* callee);
JSValue callFunction(PyFunction*, JSValue selfOrEmpty, const Args&, PyCallee* form = nullptr, bool steals = false);
bool bindArguments(CallFrame*);
bool replaceCode(PyFunction*, PyCode*);
const void* didExitOptimizedCode(CallFrame* innermost, unsigned frameCount, unsigned offsetOfRelease); // Where to go on, if not at the target of the exit.
bool instrumentAfterExit(CallFrame*, CallFrame* calleeOrNull);
void willAssignVariable(CallFrame*, VirtualRegister); // From outside.
bool enterOptimizedFrame(CallFrame*);
JSValue newRange(JSValue start, JSValue stop, JSValue step);
double floatPower(double, double);
void discardOptimizedCode();
ALWAYS_INLINE CallFrame* profiledFrame() // The function that is running or has called a native one, unless it is optimized.
{
    CallFrame* callFrame = TRY_KEEPING(Options::useDFGJIT() && vm().topCallFrame && !mayBeCompiled() ? vm().topCallFrame : nullptr);
    if (!callFrame->isNativeCalleeFrame() && !callFrame->codeBlock() && callFrame->callerFrameOrEntryFrame() != vm().topEntryFrame)
        callFrame = TRY_KEEPING(callFrame->callerFrame());
    return !callFrame->isNativeCalleeFrame() && callFrame->codeBlock() && callFrame->codeBlock()->isProfiledPython() ? callFrame : nullptr;
}
ALWAYS_INLINE void noteDeath(ExitKind kind)
{
    if (CallFrame* callFrame = profiledFrame())
        noteExit(callFrame->codeBlock(), callFrame->callSiteIndex().bytecodeIndex(), kind);
}
void profileSite(JSValue self, JSString* specialMethodOrNull);
#define PROFILE_IF_DERIVED(self, method) (self->type() == self->derivedJSType || self->type() == PyObjectType ? profileSite(self, ID(method)) : void())
Ending endingOf(Operation, JSString* specialMethod);
inline bool isOfSubstitute(Operation operation, Ending ending) { return ending == Ending::ImplementedBySubstitute || ending == Ending::NonZeroLength || (ending == Ending::Negated && operation != Operation::doesNotContain); } // For the method that the class lacks.
JSValue conclude(Operation, bool wasSubstitute, Owned resultOfSpecialMethod, JSValue lhs, JSValue rhs); // Whatever has become of the classes.
bool completeSpecialCall(JSValue result);
bool completeSubstituteCall(JSValue result);
bool takesThis(JSValue callee);
JSValue getAttrAtSite(JSValue, AttributeCell*);
JSValue getMethodAtSite(JSValue, AttributeCell*);
JSValue getSuperAtSite(JSValue self, AttributeCell*, JSValue type);
bool putAttrAtSite(JSValue, JSValue value, const PyAttributeCache::Entry*);
JSValue cachedGetAttr(JSValue, JSValue internedName);
JSValue cachedLoadMethod(JSValue, JSValue internedName);
bool cachedSetAttr(JSValue, JSValue internedName, JSValue value);
JSValue superAttribute(JSValue type, JSValue self, JSValue name);
JSValue superMethod(JSValue type, JSValue self, JSValue name);
PyForm* newCallee(LinkedCode*, Form, PyFunction*);
JSValue evalCode(PyCode*, PyDict* globals, JSValue locals, PyTuple* closure = nullptr);
JSValue builtinsFromGlobals(PyDict*);
JSValue compileSource(std::string_view source, JSValue filename, char mode /* The second letter. */, int flags, int optimize = -1, JSValue module = { }, int featureVersion = -1);
using LineReader = ScopedLambda<std::optional<std::string>(bool isFirst)>;
JSValue compileInteractively(const LineReader&, JSValue filename, int flags, JSString*& sourceIfParsed); // Does not raise at the end of the input.
PyBytes* sourceAsBytes(JSValue, const char* function, const char* what, int& flags);
namespace Events {
enum Event : int8_t { PY_START, PY_RESUME, PY_RETURN, PY_YIELD, CALL, LINE, INSTRUCTION, JUMP, BRANCH_LEFT, BRANCH_RIGHT, STOP_ITERATION, RAISE, EXCEPTION_HANDLED, PY_UNWIND, PY_THROW, RERAISE, C_RETURN, C_RAISE, BRANCH };
}
Op openerOfCall(PyCode*, int unit); // What fills the place after the callee.
bool bindsMethod(Op opener, JSValue object); // In CPython.
enum Phase : uint8_t { Before, After, Resumed, Unpacking }; // The low bits of the operand of op_py_instrument.
enum class EntryKind : uint8_t {
    Value,
    Null, // Takes no register.
    This, // For the method form below it.
    Handled, // The exception that was being handled before.
};
JSCell* monitoringIfInstrumented(PyCode*);
bool instrument(CodeMonitoring*, int site);
void instrumentationDidChange(bool mayBeMore);
std::pair<EncodedJSValue, EncodedJSValue> markInstruction(CallFrame*, bool changes = true); // The old mark, and one that lasts until the next instruction, if possible.
void monitorError(Events::Event, const FrameInfo&); // The pending exception may get replaced.
inline bool hasEverMonitored() { return rt().monitoringVersion; }
bool setOpcodeTrace(PyFrame*, bool);
bool setTraceFunction(JSValue, bool inAllThreads);
bool setProfileFunction(JSValue, bool inAllThreads);
JSValue objectOfTracer(JSValue);
JSValue commonConstant(int);
JSValue constantKey(JSValue);
JSString* cleanDocString(JSString*);
constexpr int pycMagicNumberToken = 0xa0d0e52;
JSValue unmarshal(Bytes);
JSValue unmarshalFrom(FILE*);
PyBytes* marshal(JSValue);
JSValue unmarshalLazily(Bytes, PyBytes* ownerUnlessStatic);
JSValue libraryCode(std::string_view pathWithoutSuffix, bool isOwn = false); // Of a module of the standard library.
void replaceFilename(PyCode*, JSValue old, JSValue filename);
void addTraceback(PyException*, PyFrame*, int lasti);
void addTraceback(PyException*, JSValue functionName, JSValue filename, int line);
SendResult generatorSend(PyGenerator*, JSValue argument, JSValue& result);
SendResult asyncGeneratorSend(JSValue awaitable, JSValue argument, JSValue& result);
SendResult futureIteratorSend(JSValue iterator, JSValue& result);
JSValue awaitableIterator(JSValue);
JSValue initializeInstance(PyType*, JSValue resultOfNew, const Args&);
inline PyType* typeOfGenerators(Runtime& runtime, PyCode* code)
{
    int kind = code->flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR);
    return kind == CO_GENERATOR ? runtime.types.generator : kind == CO_ASYNC_GENERATOR ? runtime.types.async_generator : runtime.types.coroutine;
}
PyGenerator* newGenerator(PyCallee*, JSValue locals);
PyGenerator* suspendModule(PyCallee*, int unitOfImport);
JSValue resumeImport(JSValue unfinishedImport, JSValue sent, PyGenerator* importer);
void moveCurrentFrameTo(PyGenerator*);
Failure raiseNoItems(JSValue function);
JSValue addsAsInts(JSValue total, JSValue item);
JSValue errorOfSum(JSValue total, JSValue item, JSValue error); // None once it is no longer kept track of.
JSValue compensate(JSValue total, JSValue error);
JSValue finishSum(JSValue generator, JSValue total); // Takes the total over.
JSValue cannotResume(PyGenerator*);
void checkSignalsOnResumption(PyGenerator*, CallFrame*); // What a handler raises is raised where the generator is.
bool isUnwindingMonitored(PyCode*);
void willRunGenerator(PyCode*);
JSValue throwInto(PyGenerator*, JSValue isHandlingException);
JSValue wrapAsyncValue(JSValue);
JSValue divert(); // To whatever evaluates frames. The symbol of dicts if the frame is to go on.
bool isDiverted(CallFrame*);
bool divertsFrames();
bool monitorWait(JSValue yielded); // Or its end.
bool nameMachineCode(int format);
PyFunction* unlessRedirected(PyFunction*); // What has the code.
bool enterFrame();
bool leaveFrame();
bool leave(int localCount, int ownedArguments);
JSValue monitoredCall(CallFrame*);
bool completesSpecialCall(CallFrame* callee);
bool pollInterrupts();
JSValue newTemplate(JSValue strings, JSValue interpolations);
JSValue newInterpolation(JSValue value, JSValue expression, int conversion, JSValue formatSpec);
JSValue makeTypeVar(JSValue name, JSValue evaluateBound, JSValue evaluateConstraints);
JSValue makeParamSpec(JSValue name);
JSValue makeTypeVarTuple(JSValue name);
JSValue makeTypeAlias(PyTuple*);
JSValue subscriptGeneric(JSValue);
JSValue setTypeParamDefault(JSValue, JSValue evaluateDefault);
JSValue loadMethod(JSValue object, JSValue name); // To be called with the object as `this`.
PyTuple* coroutineOrigin(int depth);
bool clearGeneratorFrame(PyGenerator*);
void warnUnawaited(PyGenerator*, JSString* asyncGeneratorMethod = nullptr);
bool setFrameLine(PyFrame*, JSValue);
inline bool isGenerator(JSValue value) { return hasJSType(value, PyGeneratorType) && isExactly(value, ty().generator); }
inline bool isCoroutine(JSValue value) { return hasJSType(value, PyGeneratorType) && isExactly(value, ty().coroutine); }
inline bool isAsyncGenerator(JSValue value) { return hasJSType(value, PyGeneratorType) && isExactly(value, ty().async_generator); }

} // namespace JSC::Py
