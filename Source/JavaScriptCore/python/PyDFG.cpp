#include "config.h"
#include "PyStaticCode.h"

#if ENABLE(DFG_JIT)

#include "BytecodeUseDef.h"
#include "DFGAbstractInterpreterInlines.h"
#include "DFGClobberize.h"
#include "DFGInsertionSet.h"
#include "DFGNaturalLoops.h"
#include "DFGSlowPathGenerator.h"
#include "DFGSpeculativeJIT.h"
#include "FrameTracers.h"
#include "JITThunks.h"
#include "LLIntData.h"
#include "ScratchRegisterAllocator.h"

#pragma clang diagnostic ignored "-Wframe-address"

namespace JSC::DFG {

std::optional<unsigned> Graph::pythonVariableIndex(InlineCallFrame* inlineCallFrame, Operand operand)
{
    TRY(isPython() && !operand.isTmp());
    CodeBlock* codeBlock = baselineCodeBlockFor(inlineCallFrame);
    VirtualRegister reg = operand.virtualRegister() - (inlineCallFrame ? inlineCallFrame->stackOffset : 0);
    if (reg.isLocal())
        return reg.toLocal() - firstPythonLocal() < codeBlock->numVars() - firstPythonLocal() ? std::optional(codeBlock->numParameters() + reg.toLocal() - firstPythonLocal()) : std::nullopt;
    return static_cast<unsigned>(reg.toArgument()) < codeBlock->numParameters() ? std::optional<unsigned>(reg.toArgument()) : std::nullopt;
}

Operand Graph::pythonTwin(InlineCallFrame* inlineCallFrame, Operand operand)
{
    TRY(isPython());
    std::optional<unsigned> index;
    while (!(index = pythonVariableIndex(inlineCallFrame, operand)))
        inlineCallFrame = TRY(inlineCallFrame)->directCaller.inlineCallFrame();
    CodeBlock* codeBlock = baselineCodeBlockFor(inlineCallFrame);
    auto findAssignedArguments = [&] {
        BitVector result;
        for (const auto& instruction : codeBlock->instructions()) {
            computeDefsForBytecodeIndexImpl(0, instruction.ptr(), noCheckpoints, [&](VirtualRegister reg) {
                if (reg.isArgument())
                    result.set(reg.toArgument());
            });
        }
        return result;
    };
    TRY(*index >= codeBlock->numParameters() || m_assignedPythonArguments.ensure(codeBlock, findAssignedArguments).iterator->value.get(*index));
    return Operand::tmp(Py::firstTmpOf(inlineCallFrame) + *index);
}

Node* Graph::pythonTwinAtHead(BasicBlock* block, Operand operand)
{
    Operand twin = pythonTwin(block->at(0)->origin.forExit.inlineCallFrame(), operand);
    return twin.isValid() ? block->variablesAtHead.operand(twin) : nullptr;
}

unsigned Graph::maxInlineDepth()
{
    unsigned result = 1;
    for (InlineCallFrame* inlineCallFrame : *m_plan.inlineCallFrames())
        result = std::max(result, inlineCallFrame->directCaller.inlineDepth() + 1);
    return result;
}

} // namespace JSC::DFG

namespace JSC::Py {

using namespace DFG;
using DFG::Node;
using F = Operation;
using I = Intrinsic;

const IntrinsicInfo& infoOf(Intrinsic intrinsic)
{
    constexpr NodeFlags NodeResultNothing = 0;
#define ENTRY(name, result, ...) { #name, NodeResult##result, __VA_ARGS__ },
    static constexpr IntrinsicInfo table[] = { FOR_EACH_PY_INTRINSIC(ENTRY) };
#undef ENTRY
    return table[static_cast<unsigned>(intrinsic)];
}

std::pair<uint8_t, uint8_t> readsAndWritesOf(Node* node)
{
    if (node->op() == PyIntrinsic)
        return { node->pyIntrinsicInfo().reads, node->pyIntrinsicInfo().writes };
    switch (node->pyData().operation()) {
#define CASE(name, reads, writes_) case F::name: return { reads, (writes_) | (F::name == F::callNative ? node->pyData().pointer<MethodDef>()->writes : 0) };
    FOR_EACH_PY_ATTEMPT(CASE)
#undef CASE
    default:
        RELEASE_ASSERT_NOT_REACHED();
    }
}

void dump(PrintStream& out, Node* node)
{
#define NAME(name) #name,
    static constexpr const char* names[] = { FOR_EACH_PY_OPERATION(NAME) };
#undef NAME
    bool isNative = node->op() != PyIntrinsic && node->pyData().operation() == F::callNative;
    out.print(", ", node->op() == PyIntrinsic ? node->pyIntrinsicInfo().name : isNative ? node->pyData().pointer<MethodDef>()->name : names[node->pyData().kind]);
}

const void* functionFor(VM& vm, Node* node)
{
    F operation = node->pyData().operation();
    return node->op() == PyTry || node->op() == PyTryVarargs ? attemptOf(operation) : attributeThunkFor(vm, operation) ?: vm.pythonOperations[node->pyData().kind];
}

unsigned indexOfPayload(Node* node)
{
    F operation = node->pyData().operation();
    return operation == F::putAttrAtSite || operation == F::operateForJS || operation == F::testForJS ? 2 : operation >= F::getAttrAtSite && operation <= F::getSuperAtSite ? 1 : UINT_MAX;
}

ExitKind exitKindOf(Node* node) { return node->op() != PyTryVarargs && node->pyData().payload ? static_cast<ExitKind>(node->pyData().payload) : PyFailure; }

JSCell* guaranteeOfBoundary(VM& vm) { return TRY_KEEPING(TRY_KEEPING(vm.pythonRuntime)->guarantorOfBoundary)->ownCell.get(); }
bool watch(Graph& graph, JSCell* owner, InlineWatchpointSet& set)
{
    TRY(set.state() == IsWatched);
    graph.freeze(owner);
    graph.watchpoints().addLazily(set);
    WTF::loadLoadFence();
    return true;
}

bool canRelyOnCodeOf(Graph& graph, ExecutableBase* executable)
{
    Runtime* runtime = graph.m_vm.pythonRuntime;
    auto* function = dynamicDowncast<FunctionExecutable>(executable);
    if (!runtime || !function)
        return !runtime || (executable != runtime->methodExecutable && executable != runtime->typeExecutable);
    CodeBlock* codeBlock = function->baselineCodeBlockFor(CodeSpecializationKind::CodeForCall);
    if (!codeBlock || !codeBlock->isPython())
        return codeBlock || function->source().length() > 1;
    AttributeCell* cell = runtime->optimizedCodeCell;
    LinkedCode* linked = LinkedCode::of(codeBlock);
    return watch(graph, cell, cell->isValid) && watch(graph, linked, linked->reliance()) && (linked->isReliedOn = true);
}

// Predictions

static F plainOperation(F operation) { return operation >= F::inPlaceAdd && operation <= F::inPlaceBitXor ? static_cast<F>(static_cast<int>(operation) - static_cast<int>(F::inPlaceAdd)) : operation; }
static bool isComparison(F operation) { return operation >= F::compareLT && operation <= F::testGE; }

Arithmetic arithmeticFor(Graph& graph, Node* node)
{
    using enum Arithmetic;
    F operation = plainOperation(node->pyData().operation());
    bool isUnary = operation == F::negative || operation == F::positive || operation == F::invert;
    TRY((operation <= F::bitXor && operation != F::matrixMultiply) || isComparison(operation) || isUnary);
    SpeculatedType left = node->child1()->prediction(), right = isUnary ? left : node->child2()->prediction(), profile = node->getHeapPrediction();
    TRY(left && right && isSubtypeSpeculation(left | right, SpecFullNumber | SpecBoolean) && !graph.hasExitSite(node, PyFailure));
    bool isBitwise = operation == F::bitAnd || operation == F::bitOr || operation == F::bitXor, isShift = operation == F::leftShift || operation == F::rightShift;
    if ((left | right) & SpecFloat || operation == F::trueDivide)
        return !isBitwise && !isShift && operation != F::invert && (isFloatSpeculation(left) || isFloatSpeculation(right) || operation == F::trueDivide || isComparison(operation)) ? Double : Generic;
    TRY(!isBitwise || !(left & right & SpecBoolean) || (left | right) == SpecBoolean);
    TRY(operation != F::invert || !(left & SpecBoolean));
    TRY(operation != F::power || (node->child2()->isInt32Constant() && node->child2()->asInt32() == 2));
    if (isInt32OrBooleanSpeculation(left | right) && (isComparison(operation) || isBitwise || (!(profile & (SpecAnyIntAsDouble | SpecBigInt)) && !graph.hasExitSite(node, Overflow))))
        return Int32;
    return !(profile & SpecBigInt) && !graph.hasExitSite(node, Int52Overflow) && (!isShift || isInt32Speculation(right)) ? Int52 : Generic;
}

static SpeculatedType typeOfResult(F operation)
{
    switch (operation) {
    case F::testLT: case F::testLE: case F::testEQ: case F::testNE: case F::testGT: case F::testGE: case F::toBool: case F::is: case F::isNot: case F::contains: case F::doesNotContain:
    case F::testForJS: case F::matchException: case F::hasTypeFlag: case F::isInstance: case F::dictContains: case F::setContains: case F::addsAsInts:
        return SpecBoolean;
    case F::unpack: case F::unpackStarred: case F::buildTuple: case F::listToTuple: case F::toTuple: return SpecPyTuple;
    case F::buildList: case F::toList: return SpecArray;
    case F::buildSet: return SpecPySet;
    case F::buildMap: case F::collectKeywords: return SpecPyDict;
    case F::setItem: case F::setNativeItem: case F::mapAdd: return SpecOther;
    case F::buildString: return SpecString;
    case F::newRange: return SpecPyRange;
    case F::newGenerator: return SpecPyGenerator;
    case F::makeFunction: return SpecPyCallable;
    case F::shownTypeOf: return SpecObject;
    case F::caughtAt: return SpecInt32Only;
    case F::forIter: case F::forIterOfAny: return SpecBytecodeTop;
    default: return SpecHeapTop;
    }
}

SpeculatedType predict(Graph& graph, Node* node)
{
    if (node->op() != PyOperation)
        return node->op() == GetByVal ? node->getHeapPrediction() : SpecInt32Only;
    F operation = plainOperation(node->pyData().operation());
    SpeculatedType profile = node->getHeapPrediction();
    Arithmetic arithmetic = arithmeticFor(graph, node);
    SpeculatedType left = node->child1() ? node->child1()->prediction() : SpecNone, right = node->child2() ? node->child2()->prediction() : SpecNone;
    if (arithmetic == Arithmetic::Generic)
        return operation > F::bitXor ? profile : left && right ? profile | (left & right & SpecInt32Only ? SpecInt32Only : SpecNone) : SpecNone;
    if (isComparison(operation) || ((left | right) == SpecBoolean && (operation == F::bitAnd || operation == F::bitOr || operation == F::bitXor)))
        return SpecBoolean;
    if (arithmetic == Arithmetic::Double)
        return graph.m_vm.pythonRuntime->givesIdentityToEveryNaN || ((left | right | profile) & SpecDoubleNaN) ? SpecFloat : SpecNonIntAsDouble;
    auto isMask = [](Edge edge) { return edge->isInt32Constant() && edge->asInt32() >= 0; };
    bool isNarrow = (operation == F::bitAnd && (isMask(node->child1()) || isMask(node->child2()))) || (operation == F::remainder && isInt32Speculation(right));
    return arithmetic == Arithmetic::Int32 || isNarrow ? SpecInt32Only : SpecInt52Any;
}

void chooseFormats(Graph& graph)
{
    auto unify = [&] {
        for (bool changed = true; std::exchange(changed, false);) {
            for (auto& position : graph.m_argumentPositions)
                changed |= position.mergeArgumentPredictionAwareness();
        }
    };
    auto chooseFor = [&](InlineCallFrame* inlineCallFrame, unsigned index) {
        graph.forAllPythonVariables(inlineCallFrame, [&](Operand operand) {
            auto& position = graph.m_argumentPositions[index++];
            TRY_VOID(position.someVariable() && graph.pythonTwin(inlineCallFrame, operand).isValid());
            if (operand.isLocal() && isFloatSpeculation(position.prediction() & ~SpecEmpty))
                position.someVariable()->mergeDoubleFormatState(UsingDoubleFormat);
            else
                position.someVariable()->mergeShouldNeverUnbox(true);
        });
    };
    unify();
    chooseFor(nullptr, 0);
    for (auto& data : graph.m_inlineVariableData)
        chooseFor(data.inlineCallFrame, data.argumentPositionStart);
    unify();
    for (auto& variable : graph.m_variableAccessData) {
        if (variable.isRoot() && variable.doubleFormatState() == EmptyDoubleFormatState)
            variable.mergeDoubleFormatState(!variable.operand().isArgument() && !variable.shouldNeverUnbox() && isFloatSpeculation(variable.argumentAwarePrediction()) ? UsingDoubleFormat : NotUsingDoubleFormat);
    }
    unify();
}

// Or else the stores would sink to the calls in the loop.
void flushVariablesBeforeLoops(Graph& graph)
{
    auto& loops = graph.ensureSSANaturalLoops();
    InsertionSet insertionSet(graph);
    for (unsigned i = 0; i < loops.numLoops(); ++i) {
        auto& loop = loops.loop(i);
        bool hasCalls = false;
        for (unsigned j = 0; j < loop.size() && !hasCalls; ++j)
            hasCalls = !loop.at(j)->isRare && std::ranges::any_of(*loop.at(j), [&](Node* node) { return clobbersHeap(graph, node); });
        for (BasicBlock* block : loop.header()->predecessors) {
            if (!hasCalls || loops.belongsTo(block, loop))
                continue;
            auto terminal = block->findTerminal();
            loop.header()->at(0)->origin.forExit.walkUpInlineStack([&](CodeOrigin origin) {
                graph.forAllPythonVariables(origin.inlineCallFrame(), [&](Operand operand) { insertionSet.insertNode(terminal.index, SpecNone, PyFlush, terminal.node->origin, OpInfo(operand)); });
            });
            insertionSet.execute(block);
        }
    }
}

// Lifetimes

bool mayDieQuietly(Node* value) { return !value->isConstant() || (value->isCellConstant() && !isTypeCell(value->asCell())); }
bool neverFails(Node* node) { return std::ranges::contains(std::array { F::settle, F::leaveFrame, F::collectKeywords, F::nextIndex }, node->pyData().operation()); }
bool borrowsResult(Node* node) { return std::ranges::contains(std::array { F::dictGetItem, F::dictGet, F::nextKey }, node->pyData().operation()); }
// What has been made must not be abandoned.
bool clobbersExitState(Node* node)
{
    return node->op() == NewObject || node->op() == NewInternalFieldObject || node->op() == NewArray || node->isPyIntrinsic(I::Retain) || node->isPyIntrinsic(I::Release) || ((node->op() == PyTry || node->op() == PyTryVarargs) && readsAndWritesOf(node).second);
}

Operand slotOfTemporary(Graph& graph, CodeOrigin origin, unsigned index)
{
    CodeBlock* codeBlock = graph.baselineCodeBlockFor(origin);
    return Operand::tmp(firstTmpOf(origin.inlineCallFrame()) + codeBlock->numParameters() + codeBlock->numVars() - Graph::firstPythonLocal() + index);
}

bool chooseTemporariesToHold(Graph& graph)
{
    TRY(graph.m_pythonTemporariesAreChosen = graph.isPython());
    UncheckedKeyHashSet<CodeOrigin> originsThatRunCode;
    auto forEachNode = [&](const auto& function) {
        for (BasicBlock* block : graph.blocksInNaturalOrder()) {
            for (Node* node : *block)
                function(node);
        }
    };
    forEachNode([&](Node* node) { clobbersHeap(graph, node) ? node->origin.semantic.walkUpInlineStack([&](CodeOrigin origin) { originsThatRunCode.add(origin); }) : void(); });
    forEachNode([&](Node* node) {
        TRY_VOID(node->isPyIntrinsic(I::Hold));
        CodeOrigin origin = node->origin.semantic;
        if (!originsThatRunCode.contains(origin))
            return node->remove(graph);
        auto& recovery = graph.m_pythonTemporaries.ensure(origin, [&] { return FixedVector<ValueRecovery>(FillWith { }, TemporaryMap::at(graph.baselineCodeBlockFor(origin), origin.bytecodeIndex()).count(), ValueRecovery::constant({ })); })
            .iterator->value[node->pyData().pointer<StackAccessData>()->operand.value() - slotOfTemporary(graph, origin, 0).value()];
        if (!node->child1()->isConstant())
            return void(recovery = { });
        recovery = ValueRecovery::constant(node->child1()->asJSValue());
        node->remove(graph);
    });
    return false;
}

// Abstract interpretation

JSValue fieldIfAny(JSCell* object, unsigned index)
{
    auto* field = reinterpret_cast<WriteBarrier<Unknown>*>(static_cast<PyObject*>(object) + 1) + index;
    auto isOf = [&]<typename... Types> { return ((object->inherits<Types>() && static_cast<size_t>(field - Types::firstField(static_cast<Types*>(object))) < Types::fieldCount(nullptr)) || ...); };
    if (!index && isTuple(object))
        return pyInt(as<PyTuple>(object)->size());
    return (isTuple(object) ? index <= as<PyTuple>(object)->size() : isOf.template operator()<PyRange, PyCallee, PyFunction, PyMethod, PyBuiltin, PyGenerator>()) ? field->get() : JSValue();
}
JSValue constantField(Node* node, const AbstractValue& base) { return node->isImmutableInternalField() && base.value() && base.value().isCell() ? fieldIfAny(base.value().asCell(), node->internalFieldIndex()) : JSValue(); }

// What the function says for all the types that the value can have, if that is the same.
static JSValue forAllTypes(Graph& graph, const AbstractValue& value, const auto& function)
{
    auto& types = graph.m_vm.pythonRuntime->types;
    JSValue result;
    auto agrees = [&](PyType* type) {
        JSValue answer = function(type);
        return answer && (std::exchange(result, answer) ?: answer) == answer;
    };
    SpeculatedType rest = value.m_type & ~SpecEmpty;
    for (auto [speculation, type] : { std::pair { SpecInt32Only | SpecAnyIntAsDouble | SpecBigInt, types.int_ }, { SpecFloat, types.float_ }, { SpecBoolean, types.bool_ }, { SpecOther, types.NoneType },
        { SpecString, types.str }, { SpecPyTuple, types.tuple }, { SpecPyDict, types.dict } }) {
        TRY(!(rest & speculation) || agrees(type));
        rest &= ~speculation;
    }
    TRY(!rest || value.m_structure.isFinite());
    for (unsigned i = 0; rest && i < value.m_structure.size(); ++i) {
        Structure* structure = value.m_structure[i].get();
        if (!(speculationFromStructure(structure) & rest))
            continue;
        bool isList = graph.m_vm.pythonRuntime->global->isOriginalArrayStructure(structure) && !hasAnyArrayStorage(structure->indexingType());
        TRY(isList || (structure->typeInfo().isPythonObject() && PyType::of(structure)));
        PyType* type = isList ? types.list : PyType::of(structure);
        AttributeCell* cell = type->ownCell;
        TRY((type->has(ImmutableType) || (cell && watch(graph, cell, cell->isValid))) && agrees(type));
    }
    return result;
}

static JSValue fold(Graph& graph, Node* node, const AbstractValue* children[3])
{
    auto& a = *TRY(children[0]);
    if (node->op() != PyIntrinsic) {
        switch (node->pyData().operation()) {
        case F::isInstance: return forAllTypes(graph, a, [&, b = TRY(children[1]->value())](PyType* type) { return isInstanceOfAny(*graph.m_vm.pythonRuntime, type, b); });
        case F::isIterator: return forAllTypes(graph, a, [](PyType* type) { return noneIf(type->tp_iternext && type->tp_iternext != nextNotImplemented); });
        case F::needsNoInitialization: return forAllTypes(graph, a, [](PyType* type) { return noneIf(type->tp_init == objectInit && type->tp_new != objectNew); });
        case F::goesFirst: return forAllTypes(graph, a, [&](PyType* left) { return forAllTypes(graph, *children[1], [&](PyType* right) { return noneIf(left == right || !right->isSubtypeOf(left)); }); });
        default: return { };
        }
    }
    switch (node->pyData().intrinsic()) {
    case I::HasSameBits:
    case I::IsSame: {
        auto& b = *children[1];
        auto widen = [](SpeculatedType type) {
            for (SpeculatedType group : { SpecInt32Only | SpecBytecodeDouble | SpecBigInt, SpecString })
                type |= type & group ? group : SpecNone;
            return type & ~SpecEmpty;
        };
        if (node->child1().node() == node->child2().node() || (a.value() && a.value() == b.value()))
            return True;
        if (b.value() == graph.m_vm.pythonRuntime->notImplemented && a.m_structure.isFinite() && !a.m_structure.contains(b.value().asCell()->structure()))
            return False;
        return !(widen(a.m_type) & widen(b.m_type)) || (a.value() && b.value() && (a.value().isObject() || a.value().isBoolean())) ? False : JSValue();
    }
    case I::IsTrue:
        return forAllTypes(graph, a, [&](PyType* type) { return type == graph.m_vm.pythonRuntime->types.NoneType ? False : type->nb_bool || type->mp_length || type->sq_length ? JSValue() : True; });
    case I::TypeOf:
        return forAllTypes(graph, a, [](PyType* type) { return JSValue(type); });
    case I::IsCounting:
        return a.couldBeType(SpecCounting) && (!a.value() || isCounting(a.value())) ? JSValue() : False;
    case I::TakesThis:
        return a.value() ? jsBoolean(takesThis(a.value())) : JSValue();
    case I::WrapIndex:
        return a.value().isInt32() && a.value().asInt32() >= 0 ? a.value() : JSValue();
    default:
        return { };
    }
}

bool execute(Graph& graph, Node* node, const AbstractValue* children[3], AbstractValue& result)
{
    if (JSValue value = fold(graph, node, children)) {
        result.set(graph, *graph.freeze(value), StructuresAreClobbered);
        return true;
    }
    result.setType(graph, node->op() == PyIntrinsic ? node->pyIntrinsicInfo().type : typeOfResult(node->pyData().operation() == F::conclude ? static_cast<F>(node->pyData().payload >> 1) : node->pyData().operation()));
    return false;
}

bool isRedundant(Graph& graph, Node* node, const AbstractValue& operand, const AbstractValue& other)
{
    switch (I kind = node->pyData().intrinsic()) {
    case I::Hold: case I::Retain: case I::Release: case I::Lend: return (kind != I::Hold || !graph.m_pythonTemporariesAreChosen) && (!operand.couldBeType(SpecCounting) || (operand.value() && !isCounting(operand.value())));
    case I::CheckAtom: return operand.isType(SpecAtom);
    case I::CheckFlags: return !operand.couldBeType(node->pyData().payload == CountsReferences ? SpecCounting & ~SpecFinalObject : SpecObjectOther | SpecFunction | SpecProxyObject);
    case I::CheckNotOverloaded: {
        auto op = Operator::from(node->pyData().payload);
        auto may = [&](const AbstractValue& value) {
            bool result = (op.handlesResults() && !op.asksBase()) || !value.m_structure.isFinite();
            result ? void() : value.m_structure.forEach([&](RegisteredStructure structure) { result |= structure->typeInfo().flags() & OverridesGetPrototype; });
            return result && value.couldBeType(typesThatMayOverload(op));
        };
        return op.kind == op.ToKey ? operand.isType(SpecBytecodeNumber | SpecString | SpecSymbol) || !may(other) : !may(operand) && (op.asksBase() || !may(other));
    }
    case I::CheckNotLazy: return !operand.couldBeType(SpecObjectOther);
    case I::CheckTrue: case I::CheckFalse: return operand.value() == jsBoolean(kind == I::CheckTrue);
    default: return false;
    }
}

// Run time

JSValue boxFloat(double value) { return std::isnan(value) ? fromRawDouble(std::bit_cast<uint64_t>(value)) : pyFloat(value); }
std::optional<double> unboxFloat(JSValue value) { return value && !isUnboxedFloat(value) ? std::nullopt : std::optional(value.isIntegralFloat() ? value.asDouble() : rawDouble(value)); }

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationBoxFloat, EncodedJSValue, (VM* vm, double value))
{
    if (std::bit_cast<uint64_t>(value) << 1 == std::bit_cast<uint64_t>(PNaN) << 1 && !std::exchange(vm->pythonRuntime->didBoxAnonymousNaN, true))
        vm->interruptPython();
    return JSValue::encode(boxFloat(value));
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationUnboxFloat, uint64_t, (EncodedJSValue bits, SpeculatedType wanted))
{
    JSValue value = JSValue::decode(bits);
    auto result = unboxFloat(value);
    return result && (speculationFromValue(value) & wanted) ? std::bit_cast<uint64_t>(*result) : notUnboxed;
}

JSCell* newFieldObject(VM& vm, Structure* structure, unsigned fieldCount)
{
    auto* object = new (NotNull, vm.cellSpace().allocate(vm, sizeof(PyObject) + roundUpToMultipleOf<2>(fieldCount) * sizeof(JSValue), nullptr, AllocationFailureMode::Assert)) PyObject(vm, structure);
    std::fill_n(reinterpret_cast<JSValue*>(object + 1), fieldCount, JSValue());
    if (isNativeDict(object))
        asDict(object)->table = emptyDictTable;
    if (object->type() == PyCallableType)
        as<PyFunction>(object)->function.initialize(as<PyFunction>(object));
    vm.mutatorFence();
    return object;
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationNewFieldObject, JSCell*, (VM* vm, Structure* structure, unsigned fieldCount))
{
    JITOperationPrologueCallFrameTracer tracer(*vm, DECLARE_CALL_FRAME(*vm));
    return newFieldObject(*vm, structure, fieldCount);
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationHasNoSurrogates, size_t, (VM* vm, JSCell* string))
{
    JITOperationPrologueCallFrameTracer tracer(*vm, DECLARE_CALL_FRAME(*vm));
    return Str(asString(string)).width() < 4;
}

static bool staysAsItIs(JSValue value) { return !value.inherits<JSArray>() && !(value.inherits<JSArrayBufferView>() && isCounting(value)); }
JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationMayOverload, size_t, (EncodedJSValue left, EncodedJSValue right, unsigned bits)) { return mayOverload(Operator::from(bits), JSValue::decode(left), JSValue::decode(right)); }
JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationLend, size_t, (JSCell* cell)) { return (staysAsItIs(cell) || (isTuple(cell) && std::ranges::all_of(*asTuple(cell), staysAsItIs))) && lent(cell); }
JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationRetain, size_t, (JSCell* cell)) { return retainSlow(cell), 0; }
JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationRelease, size_t, (JSCell* cell, unsigned unretainedCount))
{
    SetForScope count(rt().unretainedCount, unretainedCount, 0);
    return isCounting(JSValue(cell)) && releaseQuietly(cell);
}

using Jit = CCallHelpers;
Jit::JumpList emitCounting(Jit& jit, VM& vm, bool retains, Counting counting, GPRReg value, GPRReg ownership, GPRReg scratch, SpeculatedType type)
{
    Jit::JumpList done, slow;
    if (counting.bit)
        done.append(jit.branchTest32(retains ? Jit::NonZero : Jit::Zero, ownership, Jit::TrustedImm32(counting.bit)));
    if (!retains && counting.death == counting.IsSettledLater)
        slow.append(jit.branchTest8(Jit::NonZero, Jit::AbsoluteAddress(&vm.pythonHasToSettle)));
    if (!retains && counting.death == counting.IsUnexpected && Options::stressPythonExits())
        slow.append(jit.branchAdd32(Jit::Signed, Jit::TrustedImm32(-1), Jit::AbsoluteAddress(&vm.pythonRuntime->checksUntilExit)));
    slow.append(retains ? emitRetain(jit, value, scratch, type) : emitRelease(jit, value, scratch, type));
    done.link(&jit);
    return slow;
}
static MacroAssemblerCodeRef<JITThunkPtrTag> quickDeathThunk(VM&)
{
    Jit jit;
    emitQuickDeath(jit, GPRInfo::regT0, [&](GPRReg result) { jit.emitLoadStructure(GPRInfo::regT0, result); });
    LinkBuffer patchBuffer(jit, GLOBAL_THUNK_ID, LinkBuffer::Profile::ExtraCTIThunk);
    return FINALIZE_THUNK(patchBuffer, JITThunkPtrTag, "Python death"_s, "Death of a Python object");
}
Jit::Jump branchIfDiesQuickly(Jit& jit, VM& vm, GPRReg cell, GPRReg scratch)
{
    jit.move(GPRInfo::regT0, scratch);
    jit.move(cell, GPRInfo::regT0);
    jit.nearCallThunk(CodeLocationLabel { vm.getCTIStub(quickDeathThunk).retaggedCode<NoPtrTag>() });
    jit.swap(GPRInfo::regT0, scratch);
    return jit.branchTestPtr(Jit::Zero, scratch);
}
Jit::JumpList branchIfTakesThis(Jit& jit, VM& vm, GPRReg callee, GPRReg scratch)
{
    auto notCell = jit.branchIfNotCell(callee);
    jit.load32(Jit::Address(callee, JSCell::structureIDOffset()), scratch);
    Jit::JumpList result;
    for (auto& structureID : vm.pythonFormStructures)
        result.append(jit.branch32(Jit::Equal, Jit::AbsoluteAddress(&structureID), scratch));
    auto isBytes = jit.branchIfType(callee, Uint8ArrayType);
    result.append(branchIfForeign(jit, callee, scratch));
    notCell.link(&jit), isBytes.link(&jit);
    return result;
}

// Entries and exits

static void callFunction(Jit& jit, auto function)
{
    jit.move(Jit::TrustedImmPtr(tagCFunction<OperationPtrTag>(function)), GPRInfo::nonArgGPR0);
    jit.call(GPRInfo::nonArgGPR0, OperationPtrTag);
}

static SYSV_ABI void* baselineEntryUnlessEntered(CallFrame* callFrame) { return enterOptimizedFrame(callFrame) ? nullptr : callFrame->codeBlock()->jitCode()->addressForCall(ArityCheckMode::ArityCheckNotRequired).taggedPtr(); }
static MacroAssemblerCodeRef<JITThunkPtrTag> prologueThunk(VM&)
{
    Jit jit;
    jit.emitCTIThunkPrologue();
    jit.move(GPRInfo::callFrameRegister, GPRInfo::argumentGPR0);
    callFunction(jit, baselineEntryUnlessEntered);
    auto startOver = jit.branchTestPtr(Jit::NonZero, GPRInfo::returnValueGPR);
    jit.emitCTIThunkEpilogue();
    jit.ret();
    startOver.link(&jit);
    jit.emitFunctionEpilogue();
    jit.untagReturnAddress();
    jit.farJump(GPRInfo::returnValueGPR, JSEntryPtrTag);
    LinkBuffer patchBuffer(jit, GLOBAL_THUNK_ID, LinkBuffer::Profile::ExtraCTIThunk);
    return FINALIZE_THUNK(patchBuffer, JITThunkPtrTag, "Python"_s, "Prologue of optimized Python code");
}

void emitPrologue(Graph& graph, Jit& jit)
{
    TRY_VOID(graph.isPython() && graph.m_plan.mode() != JITCompilationMode::FTLForOSREntry);
    auto slow = jit.branchIfPythonArgumentsAreNotBound(graph.m_codeBlock->unlinkedCodeBlock());
    jit.addPtr(Jit::TrustedImm32(-static_cast<int>((graph.maxInlineDepth() - 1) * minFrameSize)), GPRInfo::callFrameRegister, GPRInfo::regT1);
    auto done = jit.branchPtr(Jit::BelowOrEqual, Jit::AbsoluteAddress(&graph.m_vm.pythonStackLimit), GPRInfo::regT1);
    slow.link(&jit);
    jit.nearCallThunk(CodeLocationLabel { graph.m_vm.getCTIStub(prologueThunk).retaggedCode<NoPtrTag>() });
    done.link(&jit);
}

static void unwindToHandler(CallFrame* callFrame) { unwindFrame(callFrame), rt().hasUnwoundTopFrame = vm().hasPendingTerminationException(); }
void emitExitPrologue(VM& vm, Jit& jit, const OSRExitBase& exit)
{
    TRY_VOID(exit.m_kind == ExceptionCheck && jit.codeBlock()->isPython());
    auto registers = RegisterSet::registersToSaveForCCall(RegisterSet::allScalarRegisters());
    unsigned size = ScratchRegisterAllocator::preserveRegistersToStackForCall(jit, registers, 0);
    jit.move(GPRInfo::callFrameRegister, GPRInfo::argumentGPR0);
    callFunction(jit, unwindToHandler);
    ScratchRegisterAllocator::restoreRegistersFromStackForCall(jit, registers, { }, size, 0);
    jit.branchTest8(Jit::NonZero, Jit::AbsoluteAddress(&vm.pythonRuntime->hasUnwoundTopFrame)).linkThunk(CodeLocationLabel(vm.getCTIStub(CommonJITThunkID::HandleException).retaggedCode<NoPtrTag>()), &jit);
}

static SYSV_ABI void adjust(CallFrame* callFrame, const JSValue* values, uint64_t used, uint64_t conditions)
{
    for (unsigned next = ctz(used >> maxPendingRetains) + maxPendingRetains; used; used &= used - 1) {
        if (unsigned i = ctz(used); i < maxPendingRetains)
            rt().hasMissedReference |= next < numberOfAdjustments && values[i] == values[next], retain(values[i]);
        else if (!(conditions >> (i - 1) & 1) || (ownershipOf(callFrame).bits & values[i - 1].asInt32()))
            releaseLater(values[i]);
    }
}
void emitAdjustments(Jit& jit, EncodedJSValue* tmps, const ScopedLambda<JSValue(unsigned)>& constantOrEmpty)
{
    uint64_t used = 0, conditions = 0;
    for (unsigned i = 0; i < numberOfAdjustments; ++i) {
        if (JSValue constant = constantOrEmpty(i); constant.isInt32() || (constant.isCell() && JSValue::encode(constant) != poisonedDeadOSRExitValue))
            (constant.isInt32() ? conditions : used) |= 1ULL << i;
    }
    TRY_VOID(used);
    jit.setupArguments<decltype(adjust)>(Jit::TrustedImmPtr(tmps), Jit::TrustedImm64(used), Jit::TrustedImm64(conditions));
    callFunction(jit, adjust);
}

// Loops that go on for long had better not leave.
static SYSV_ABI void didInterruptLoop(CodeBlock* optimized)
{
    CodeBlock* baseline = optimized->baselineAlternative();
    if (++LinkedCode::of(baseline)->interruptCount > 2 && optimized->jitType() == JITType::FTLJIT && optimized != baseline->replacement())
        optimized->jettison(Profiler::JettisonDueToOSRExit);
    TRY_VOID(baseline->replacement())->jitType() == JITType::DFGJIT ? baseline->optimizeNextInvocation() : baseline->optimizeSoon();
}
bool didFailToEnterLoop(CodeBlock* optimized) { return optimized->jitType() == JITType::FTLJIT && LinkedCode::of(optimized)->interruptCount && !LinkedCode::of(optimized)->hasLongLoops.exchange(true); }

void emitExitEpilogue(VM& vm, Jit& jit, const OSRExitBase& exit)
{
    TRY_VOID(jit.codeBlock()->isPython());
    if (exit.m_kind == PyInterrupt)
        jit.move(Jit::TrustedImmPtr(jit.codeBlock()), GPRInfo::argumentGPR0), callFunction(jit, didInterruptLoop);
    if (exit.m_kind == PyLastReference)
        jit.store8(Jit::TrustedImm32(1), &vm.pythonRuntime->hasMissedReference);
    Jit::JumpList done;
    if (!exit.m_codeOrigin.inlineCallFrame() && exit.m_kind != PyLastReference && !Options::stressPythonExits()) {
        auto isConcerned = jit.branchTest8(Jit::NonZero, Jit::AbsoluteAddress(&vm.pythonHasToSettle));
        done.append(jit.branchTest8(Jit::Zero, Jit::AbsoluteAddress(&vm.pythonRuntime->exitsNeedAttention)));
        isConcerned.link(&jit);
    }
    jit.setupArguments<decltype(didExitOptimizedCode)>(Jit::TrustedImm32(exit.m_codeOrigin.inlineDepth()), Jit::TrustedImm32((exit.m_codeOriginForExitProfile.inlineCallFrame() == exit.m_codeOrigin.inlineCallFrame() && !exit.m_wasHoisted ? exit.m_codeOriginForExitProfile : exit.m_codeOrigin).bytecodeIndex().offset()));
    callFunction(jit, didExitOptimizedCode);
    done.append(jit.branchTestPtr(Jit::Zero, GPRInfo::returnValueGPR));
    jit.farJump(GPRInfo::returnValueGPR, JSEntryPtrTag);
    done.link(&jit);
    jit.move(Jit::TrustedImm32(exit.m_codeOrigin.bytecodeIndex().offset()), LLInt::Registers::pcGPR);
}

} // namespace JSC::Py

namespace JSC {

void AssemblyHelpers::decodeBoxedNaN(GPRReg bits, FPRReg value)
{
    auto setBit = [&](int bit) {
        rotateRight64(TrustedImm32(bit), bits);
        or64(TrustedImm32(1), bits);
        rotateRight64(TrustedImm32(64 - bit), bits);
    };
    rotateRight64(TrustedImm32(63), bits);
    lshift64(TrustedImm32(11), bits);
    auto isSmall = branchTest64(PositiveOrZero, bits);
    lshift64(TrustedImm32(1), bits);
    sub64(TrustedImm32(2 << 12), bits);
    auto isNaN = branch64(AboveOrEqual, bits, TrustedImm32(4 << 12));
    urshift64(TrustedImm32(1), bits);
    setBit(63);
    isSmall.link(this);
    sub64(TrustedImm32(2 << 11), bits);
    auto isPositive = branchTest32(Zero, bits, TrustedImm32(1 << 11));
    urshift64(TrustedImm32(12), bits);
    convertInt64ToDouble(bits, value);
    moveDoubleTo64(value, bits);
    setBit(63);
    move64ToDouble(bits, value);
    JumpList done { jump() };
    isNaN.link(this);
    moveDoubleTo64(value, bits);
    urshift64(TrustedImm32(51), bits);
    lshift64(TrustedImm32(51), bits);
    move64ToDouble(bits, value);
    done.append(jump());
    isPositive.link(this);
    urshift64(TrustedImm32(12), bits);
    convertInt64ToDouble(bits, value);
    moveDoubleTo64(value, bits);
    done.link(this);
}

AssemblyHelpers::JumpList AssemblyHelpers::branchIfMayHavePythonPayload(GPRReg value, GPRReg scratch)
{
    if (!policy().decodesPythonFloats)
        return { };
    urshift64(value, TrustedImm32(JSValue::DoubleEncodeOffsetBit), scratch);
    add32(TrustedImm32(1), scratch);
    and32(TrustedImm32(0x3fff), scratch);
    return branch32(Above, scratch, TrustedImm32(0x7ff << 3 | 1));
}

bool DFG::Graph::mayHavePythonPayload(Node* node)
{
    if (!m_expectsPythonFloats || !(node->prediction() & SpecBytecodeDouble))
        return false;
    switch (node->op()) {
    case JSConstant:
        return node->asJSValue().hasPythonPayload();
    case GetLocal:
        return node->variableAccessData()->shouldNeverUnbox() || node->operand().isArgument();
    case GetByVal:
    case ArrayPop:
        return node->arrayMode().type() != Array::Double && !node->arrayMode().isSomeTypedArrayView();
    case ValueAdd:
    case ValueSub:
    case ValueMul:
    case ValueDiv:
    case ValueMod:
    case ValuePow:
    case ValueNegate:
    case ToNumber:
    case ToNumeric:
    case CallNumberConstructor:
    case Inc:
    case Dec:
        return false;
    default:
        return node->result() == NodeResultJS;
    }
}

void AssemblyHelpers::decodePythonFloat(GPRReg bits, FPRReg value)
{
    auto done = branchIfNotNaN(value);
    if (policy().recordsProcessAddresses)
        return decodeBoxedNaN(bits, value), done.link(this);
    static NeverDestroyed<MacroAssemblerCodeRef<JITThunkPtrTag>> thunk;
    static std::once_flag once;
    std::call_once(once, [] {
        CCallHelpers jit;
        Address slot(stackPointerRegister, 2 * pushToSaveByteOffset() + isX86() * sizeof(void*));
        jit.pushToSave(GPRInfo::regT0);
        jit.pushToSave(FPRInfo::fpRegT0);
        jit.load64(slot, GPRInfo::regT0);
        jit.move64ToDouble(GPRInfo::regT0, FPRInfo::fpRegT0);
        jit.decodeBoxedNaN(GPRInfo::regT0, FPRInfo::fpRegT0);
        jit.store64(GPRInfo::regT0, slot);
        jit.popToRestore(FPRInfo::fpRegT0);
        jit.popToRestore(GPRInfo::regT0);
        jit.ret();
        LinkBuffer patchBuffer(jit, GLOBAL_THUNK_ID, LinkBuffer::Profile::Thunk);
        thunk.get() = FINALIZE_THUNK(patchBuffer, JITThunkPtrTag, "Python"_s, "Decode integral float");
    });
#if CPU(ARM64)
    pushPair(bits, linkRegister);
    nearCallThunk(CodeLocationLabel { thunk->retaggedCode<NoPtrTag>() });
    popPair(bits, linkRegister);
#else
    pushToSave(bits);
    nearCallThunk(CodeLocationLabel { thunk->retaggedCode<NoPtrTag>() });
    popToRestore(bits);
#endif
    move64ToDouble(bits, value);
    done.link(this);
}

void AssemblyHelpers::boxDoubleForOSRExit(FPRReg value, GPRReg result, GPRReg scratch)
{
    if (!m_codeBlock->isPython()) {
        purifyNaN(value, value);
        boxDouble(value, result);
        return;
    }
    moveDoubleTo64(value, result);
    truncateDoubleToInt64(value, scratch);
    convertInt64ToDouble(scratch, FPRInfo::fpRegT1);
    JumpList isPlain(branchDouble(DoubleNotEqualOrUnordered, value, FPRInfo::fpRegT1));
    isPlain.append(branch64(GreaterThan, scratch, TrustedImm64(Py::maxInt52)));
    isPlain.append(branch64(LessThan, scratch, TrustedImm64(Py::minInt52)));
    auto isPositive = branchTest64(PositiveOrZero, scratch);
    neg64(scratch);
    isPositive.link(this);
    auto isShort = branch64(Below, scratch, TrustedImm64(Py::firstOddMagnitude));
    add64(TrustedImm32(1), scratch);
    isShort.link(this);
    add64(TrustedImm64(JSValue::IntegralFloatBase), scratch);
    and64(TrustedImm64(Py::signBit), result);
    or64(scratch, result);
    isPlain.link(this);
    add64(TrustedImm64(JSValue::DoubleEncodeOffset), result);
}

namespace DFG {

struct SpeculativeJIT::Python {
    using I = Py::Intrinsic;
    using Function = EncodedJSValue (SYSV_ABI *)(EncodedJSValue, EncodedJSValue, EncodedJSValue);

    void exitIf(auto jump, ExitKind kind = PyFailure) { jit.speculationCheck(kind, JSValueSource(), nullptr, jump); }
    void emitCall(const void* function)
    {
        jit.storePtr(GPRInfo::callFrameRegister, &jit.vm().topCallFrame);
        jit.appendCall(CodePtr<OperationPtrTag>::fromUntaggedPtr(const_cast<void*>(function)));
    }
    // Comes back to this point.
    void slowPath(JumpList from, const void* function, GPRReg result, GPRReg a, GPRReg b)
    {
        Vector<SilentRegisterSavePlan> plans;
        jit.silentSpillAllRegistersImpl(false, plans, result);
        jit.addSlowPathGeneratorLambda([=, self = *this, done = jit.label()] mutable {
            from.link(&self.jit);
            self.jit.silentSpill(plans);
            self.jit.setupArguments<void(EncodedJSValue, EncodedJSValue)>(a, b);
            self.emitCall(function);
            self.jit.move(GPRInfo::returnValueGPR, result);
            self.jit.silentFill(plans);
            self.jit.jump().linkTo(done, &self.jit);
        });
    }
    void slowPathCall(auto from, auto function, auto... resultAndArguments) { jit.addSlowPathGenerator(DFG::slowPathCall(from, &jit, function, NeedToSpill, ExceptionCheckRequirement::CheckNotNeeded, resultAndArguments...)); }
    const void* plain(Py::Operation operation) { return jit.vm().pythonOperations[static_cast<unsigned>(operation)]; }

    void call()
    {
        if (node->flags() & NodeHasVarArgs) {
            for (unsigned i = 0; i < node->numChildren(); ++i) {
                JSValueOperand value(&jit, jit.m_graph.varArgChild(node, i));
                jit.store64(value.gpr(), Address(stackPointerRegister, i * sizeof(JSValue)));
            }
            jit.flushRegisters();
            jit.move(stackPointerRegister, GPRInfo::argumentGPR0);
            jit.move(TrustedImm32(node->numChildren()), GPRInfo::argumentGPR1);
            jit.move(TrustedImm64(node->pyData().payload), GPRInfo::argumentGPR2);
        } else {
            DFG_NODE_DO_TO_CHILDREN(jit.m_graph, node, jit.speculate);
            JSValueOperand a(&jit, node->child1(), ManualOperandSpeculation), b(&jit, node->child2(), ManualOperandSpeculation), c(&jit, node->child3(), ManualOperandSpeculation);
            GPRReg aGPR = node->child1() ? a.gpr() : GPRInfo::argumentGPR0, bGPR = node->child2() ? b.gpr() : aGPR, cGPR = node->child3() ? c.gpr() : aGPR;
            jit.flushRegisters();
            jit.setupArguments<Function>(aGPR, bGPR, cGPR);
            if (unsigned index = Py::indexOfPayload(node); index < 3)
                jit.move(TrustedImm64(node->pyData().payload), GPRInfo::toArgumentRegister(index));
        }
        GPRFlushedCallResult result(&jit);
        emitCall(Py::functionFor(jit.vm(), node));
        if (!Py::neverFails(node))
            node->op() == PyTry || node->op() == PyTryVarargs ? exitIf(jit.branchIfEmpty(result.gpr()), Py::exitKindOf(node)) : jit.exceptionCheck();
        jit.jsValueResult(result.gpr(), node);
    }

    void count(bool retains, Py::Counting counting)
    {
        SpeculatedType type = jit.m_state.forNode(node->child1()).m_type | counting.mayBeEmpty * SpecEmpty;
        if (!(type & Py::SpecCounting))
            return jit.noResult(node);
        JSValueOperand value(&jit, node->child1()), ownership(&jit, node->child2(), ManualOperandSpeculation);
        GPRTemporary temporary(&jit);
        GPRReg valueGPR = value.gpr(), scratch = temporary.gpr();
        JumpList done, slow = Py::emitCounting(jit, jit.vm(), retains, counting, valueGPR, node->child2() ? ownership.gpr() : InvalidGPRReg, scratch, type);
        if (retains || !counting.exits())
            retains ? slowPathCall(slow, Py::operationRetain, NoResult, valueGPR) : slowPathCall(slow, Py::operationRelease, NoResult, valueGPR, TrustedImm32(0));
        else if (auto exit = jit.speculationCheck(PyDeath, JSValueSource(), nullptr); counting.death == counting.IsUnexpected)
            exit.fill(jit, slow);
        else {
            Vector<SilentRegisterSavePlan> plans;
            jit.silentSpillAllRegistersImpl(false, plans, scratch);
            jit.addSlowPathGeneratorLambda([=, &jit = jit, done = jit.label(), unretained = jit.m_unretainedInPython] mutable {
                slow.link(&jit);
                if (std::ranges::all_of(unretained, [](Node* other) { return !other || (other->isConstant() && !(speculationFromValue(other->asJSValue()) & Py::SpecQuickToDie)); }))
                    Py::branchIfDiesQuickly(jit, jit.vm(), valueGPR, scratch).linkTo(done, &jit);
                jit.silentSpill(plans);
                unsigned count = 0;
                for (Node* other : unretained) {
                    if (!other || !Py::mayDieQuietly(other))
                        continue;
                    other->isConstant() ? jit.move(TrustedImmPtr(other->constant()), scratch) : jit.load64(addressFor(other->virtualRegister()), scratch);
                    jit.store64(scratch, &jit.vm().pythonRuntime->unretained[count++]);
                }
                jit.setupArguments<decltype(Py::operationRelease)>(valueGPR, TrustedImm32(count));
                jit.appendCall(Py::operationRelease);
                jit.move(GPRInfo::returnValueGPR, scratch);
                jit.silentFill(plans);
                jit.branchTest32(Zero, scratch).linkTo(done, &jit);
                exit.fill(jit, jit.jump());
            });
        }
        jit.noResult(node);
    }

    Jump branchIfHasFraction(FPRReg value, FPRReg scratch)
    {
        jit.roundTowardZeroDouble(value, scratch);
        return jit.branchDouble(DoubleNotEqualAndOrdered, value, scratch);
    }
    Jump branchIfNotLarge(GPRReg magnitude, uint64_t bias)
    {
        jit.add64(TrustedImm64(bias - Py::firstLargeFloat), magnitude);
        return jit.branch64(AboveOrEqual, magnitude, TrustedImm64(Py::largeFloatCount));
    }
    void unbox(Edge edge, FPRReg result)
    {
        JSValueOperand value(&jit, edge, ManualOperandSpeculation);
        GPRTemporary bits(&jit), magnitude(&jit);
        FPRTemporary scratch(&jit);
        SpeculatedType wanted = typeFilterFor(edge.useKind());
        bool mayBeInt = jit.m_state.forNode(edge).couldBeType(SpecInt32Only | SpecAnyIntAsDouble), wantsInts = wanted & SpecInt32Only;
        JumpList done;
        if (mayBeInt && wantsInts) {
            jit.convertInt32ToDouble(value.gpr(), result);
            done.append(jit.branchIfInt32(value.gpr()));
        }
        jit.unboxDoubleWithoutAssertions(value.gpr(), bits.gpr(), result);
        if (mayBeInt && wantsInts && jit.m_graph.baselineCodeBlockFor(jit.m_currentNode->origin.semantic)->isPython())
            jit.moveZeroToDouble(scratch.fpr()), jit.addDouble(scratch.fpr(), result); // The -0 of JavaScript is an int.
        done.append(mayBeInt && !wantsInts ? branchIfHasFraction(result, scratch.fpr()) : jit.branchIfNotNaN(result));
        jit.and64(TrustedImm64(~Py::signBit), bits.gpr(), magnitude.gpr());
        jit.sub64(TrustedImm64(JSValue::IntegralFloatBase), magnitude.gpr());
        auto isIntegral = jit.branch64(Below, magnitude.gpr(), TrustedImm64(Py::firstOddMagnitude));
        slowPathCall(branchIfNotLarge(magnitude.gpr(), JSValue::IntegralFloatBase), Py::operationUnboxFloat, bits.gpr(), value.gpr(), TrustedImm64(wanted));
        if (jit.needsTypeCheck(edge, wanted))
            jit.typeCheck(JSValueSource(value.gpr()), edge, wanted, jit.branch64(Equal, bits.gpr(), TrustedImm64(Py::notUnboxed)));
        jit.move64ToDouble(bits.gpr(), result);
        done.append(jit.jump());
        isIntegral.link(&jit);
        jit.convertInt64ToDouble(magnitude.gpr(), result);
        done.append(jit.branchTest64(PositiveOrZero, bits.gpr()));
        jit.negateDouble(result, scratch.fpr());
        jit.moveDouble(scratch.fpr(), result);
        done.link(&jit);
    }
    void unbox()
    {
        FPRTemporary result(&jit);
        if (auto number = node->child1()->isConstant() && !jit.m_interpreter.needsTypeCheck(node->child1()) ? Py::unboxFloat(node->child1()->asJSValue()) : std::nullopt)
            jit.move64ToDouble(TrustedImm64(std::bit_cast<uint64_t>(*number)), result.fpr());
        else
            unbox(node->child1(), result.fpr());
        jit.doubleResult(result.fpr(), node);
    }
    void box()
    {
        SpeculateDoubleOperand value(&jit, node->child1());
        GPRTemporary result(&jit), magnitude(&jit);
        FPRTemporary scratch(&jit);
        jit.moveDoubleTo64(value.fpr(), result.gpr());
        JumpList isPlain(branchIfHasFraction(value.fpr(), scratch.fpr()));
        jit.and64(TrustedImm64(~Py::signBit), result.gpr(), magnitude.gpr());
        auto isIntegral = jit.branch64(Below, magnitude.gpr(), TrustedImm64(std::bit_cast<uint64_t>(static_cast<double>(Py::firstOddMagnitude))));
        auto isOdd = branchIfNotLarge(magnitude.gpr(), 0);
        isPlain.append(jit.jump());
        isIntegral.link(&jit);
        jit.xor64(magnitude.gpr(), result.gpr());
        jit.move64ToDouble(magnitude.gpr(), scratch.fpr());
        jit.truncateDoubleToInt64(scratch.fpr(), magnitude.gpr());
        jit.add64(magnitude.gpr(), result.gpr());
        jit.add64(TrustedImm64(JSValue::IntegralFloatBase), result.gpr());
        isPlain.link(&jit);
        jit.sub64(GPRInfo::numberTagRegister, result.gpr());
        slowPathCall(isOdd, Py::operationBoxFloat, result.gpr(), TrustedImmPtr(&jit.vm()), value.fpr());
        jit.jsValueResult(result.gpr(), node);
    }

    void allocate()
    {
        GPRTemporary result(&jit), scratch1(&jit), scratch2(&jit);
        JumpList slowCases;
        unsigned count = node->pyFieldCount();
        jit.emitAllocateJSObjectWithKnownSize<JSFinalObject>(result.gpr(), TrustedImmPtr(node->structure()), TrustedImmPtr(nullptr), scratch1.gpr(), scratch2.gpr(), slowCases,
            JSInternalFieldObjectImpl<>::offsetOfInternalField(count), SlowAllocationResult::UndefinedBehavior);
        for (unsigned i = 0; i < count; i += node->structure()->typeInfo().type() == PyTupleType ? count - 1 : 1)
            jit.store64(TrustedImm32(0), Address(result.gpr(), JSInternalFieldObjectImpl<>::offsetOfInternalField(i)));
        if (node->structure()->typeInfo().type() == PyDictType)
            jit.storePtr(CCallHelpers::TrustedImmPtr(Py::emptyDictTable), Address(result.gpr(), OBJECT_OFFSETOF(Py::PyDict, table)));
        if (node->structure()->typeInfo().type() == PyCallableType)
            jit.storePtr(result.gpr(), Address(result.gpr(), Py::PyCallee::functionOffset::get()));
        jit.mutatorFence(jit.vm());
        slowPathCall(slowCases, Py::operationNewFieldObject, result.gpr(), TrustedImmPtr(&jit.vm()), TrustedImmPtr(node->structure()), TrustedImm32(count));
        jit.cellResult(result.gpr(), node);
    }

    template<typename Operand> void divide(bool wantsRemainder)
    {
        constexpr bool isWide = std::same_as<Operand, SpeculateStrictInt52Operand>;
#if CPU(X86_64)
        GPRTemporary quotient(&jit, X86Registers::eax), remainder(&jit, X86Registers::edx);
#else
        GPRTemporary quotient(&jit), remainder(&jit);
#endif
        Operand left(&jit, node->child1()), right(&jit, node->child2());
        GPRTemporary scratch(&jit);
        GPRReg a = left.gpr(), b = right.gpr(), q = quotient.gpr(), r = remainder.gpr();
        auto test = [&](ResultCondition condition, GPRReg value) { return isWide ? jit.branchTest64(condition, value) : jit.branchTest32(condition, value); };
        exitIf(test(Zero, b));
        if (!node->child2()->isConstant() || node->child2()->asAnyInt() == -1)
            exitIf(isWide ? jit.branch64(Equal, a, TrustedImm64(Py::minInt52)) : jit.branch32(Equal, a, TrustedImm32(INT_MIN)), isWide ? Int52Overflow : ExitKind::Overflow);
#if CPU(X86_64)
        jit.move(a, q);
        isWide ? jit.x86ConvertToQuadWord64() : jit.x86ConvertToDoubleWord32();
        isWide ? jit.x86Div64(b) : jit.x86Div32(b);
#else
        isWide ? jit.div64(a, b, q) : jit.div32(a, b, q);
        isWide ? jit.multiplySub64(q, b, a, r) : jit.multiplySub32(q, b, a, r);
#endif
        JumpList done(test(Zero, r));
        jit.xor64(r, b, scratch.gpr());
        done.append(test(PositiveOrZero, scratch.gpr()));
        if (wantsRemainder)
            isWide ? jit.add64(b, r) : jit.add32(b, r);
        else
            isWide ? jit.sub64(TrustedImm32(1), q) : jit.sub32(TrustedImm32(1), q);
        done.link(&jit);
        isWide ? jit.strictInt52Result(wantsRemainder ? r : q, node) : jit.strictInt32Result(wantsRemainder ? r : q, node);
    }
    template<typename Operand> void shift(bool isLeft)
    {
        constexpr bool isWide = std::same_as<Operand, SpeculateStrictInt52Operand>;
        constexpr int width = isWide ? 52 : 32;
        Operand left(&jit, node->child1());
        SpeculateInt32Operand right(&jit, node->child2());
        GPRTemporary result(&jit), count(&jit), scratch(&jit);
        isWide ? jit.move(left.gpr(), result.gpr()) : jit.signExtend32ToPtr(left.gpr(), result.gpr());
        if (isLeft) {
            JumpList overflow(jit.branch32(AboveOrEqual, right.gpr(), TrustedImm32(width)));
            jit.add32(TrustedImm32(64 - width), right.gpr(), count.gpr());
            jit.move(result.gpr(), scratch.gpr());
            jit.lshift64(count.gpr(), scratch.gpr());
            jit.rshift64(count.gpr(), scratch.gpr());
            overflow.append(jit.branch64(NotEqual, scratch.gpr(), result.gpr()));
            exitIf(overflow, isWide ? Int52Overflow : ExitKind::Overflow);
            jit.lshift64(right.gpr(), result.gpr());
        } else {
            exitIf(jit.branchTest32(Signed, right.gpr()));
            jit.move(TrustedImm32(63), count.gpr());
            jit.moveConditionally32(LessThan, right.gpr(), count.gpr(), right.gpr(), count.gpr());
            jit.rshift64(count.gpr(), result.gpr());
        }
        if (!isWide)
            jit.zeroExtend32ToWord(result.gpr(), result.gpr());
        isWide ? jit.strictInt52Result(result.gpr(), node) : jit.strictInt32Result(result.gpr(), node);
    }
    void loadType(GPRReg instance, GPRReg result)
    {
        jit.emitLoadStructure(instance, result);
        jit.loadPtr(Address(result, Structure::pythonTypeOffset()), result);
    }

    void intrinsic(I kind, uint64_t payload)
    {
        auto& runtime = *jit.vm().pythonRuntime;
        switch (kind) {
        case I::FloorDivide: case I::Remainder: return divide<SpeculateInt32Operand>(kind == I::Remainder);
        case I::WideFloorDivide: case I::WideRemainder: return divide<SpeculateStrictInt52Operand>(kind == I::WideRemainder);
        case I::LeftShift: case I::RightShift: return shift<SpeculateInt32Operand>(kind == I::LeftShift);
        case I::WideLeftShift: case I::WideRightShift: return shift<SpeculateStrictInt52Operand>(kind == I::WideLeftShift);
        case I::WideBitAnd: case I::WideBitOr: case I::WideBitXor: {
            SpeculateStrictInt52Operand a(&jit, node->child1()), b(&jit, node->child2());
            GPRTemporary result(&jit);
            kind == I::WideBitAnd ? jit.and64(a.gpr(), b.gpr(), result.gpr()) : kind == I::WideBitOr ? jit.or64(a.gpr(), b.gpr(), result.gpr()) : jit.xor64(a.gpr(), b.gpr(), result.gpr());
            return jit.strictInt52Result(result.gpr(), node);
        }
        case I::FloatFunction: {
            SpeculateDoubleOperand a(&jit, node->child1()), b(&jit, node->child2());
            FPRReg aFPR = a.fpr(), bFPR = b.fpr();
            jit.flushRegisters();
            FPRResult result(&jit);
            jit.callOperationWithoutExceptionCheck(reinterpret_cast<double (*)(double, double)>(payload), result.fpr(), aFPR, bFPR);
            jit.subDouble(result.fpr(), result.fpr(), FPRInfo::fpRegT1);
            exitIf(jit.branchIfNaN(FPRInfo::fpRegT1));
            return jit.doubleResult(result.fpr(), node);
        }
        case I::FloatMin: case I::FloatMax: {
            SpeculateDoubleOperand a(&jit, node->child1()), b(&jit, node->child2());
            FPRTemporary result(&jit);
            jit.moveDoubleConditionallyDouble(kind == I::FloatMin ? DoubleLessThanAndOrdered : DoubleGreaterThanAndOrdered, b.fpr(), a.fpr(), b.fpr(), a.fpr(), result.fpr());
            return jit.doubleResult(result.fpr(), node);
        }
        case I::FreshNaN: {
            SpeculateDoubleOperand value(&jit, node->child1());
            FPRTemporary result(&jit);
            GPRTemporary bits(&jit), identity(&jit);
            jit.moveDouble(value.fpr(), result.fpr());
            auto done = jit.branchIfNotNaN(result.fpr());
            jit.add64(TrustedImm32(1), AbsoluteAddress(&runtime.lastNaNIdentity));
            jit.load64(&runtime.lastNaNIdentity, identity.gpr());
            jit.moveDoubleTo64(result.fpr(), bits.gpr());
            jit.and64(TrustedImm64(-JSValue::QuietNaNBit), bits.gpr());
            jit.or64(identity.gpr(), bits.gpr());
            jit.move64ToDouble(bits.gpr(), result.fpr());
            done.link(&jit);
            return jit.doubleResult(result.fpr(), node);
        }
        case I::CheckTrue: case I::CheckFalse: {
            SpeculateBooleanOperand value(&jit, node->child1());
            exitIf(jit.branchTest32(kind == I::CheckTrue ? Zero : NonZero, value.gpr(), TrustedImm32(1)), Py::exitKindOf(node));
            return jit.noResult(node);
        }
        case I::WrapIndex: {
            SpeculateInt32Operand index(&jit, node->child1()), length(&jit, node->child2());
            GPRTemporary result(&jit);
            jit.rshift32(index.gpr(), TrustedImm32(31), result.gpr());
            jit.and32(length.gpr(), result.gpr());
            jit.add32(index.gpr(), result.gpr());
            return jit.strictInt32Result(result.gpr(), node);
        }
        case I::LoadByte: case I::StoreByte: {
            SpeculateCellOperand base(&jit, node->child1());
            SpeculateStrictInt32Operand index(&jit, node->child2());
            GPRTemporary result(&jit);
            exitIf(jit.branch64(AboveOrEqual, index.gpr(), Address(base.gpr(), OBJECT_OFFSETOF(Py::PyByteView, byteCount))), OutOfBounds);
            jit.loadPtr(Address(base.gpr(), JSArrayBufferView::offsetOfVector()), result.gpr());
            BaseIndex address(result.gpr(), index.gpr(), TimesOne);
            if (kind == I::LoadByte) {
                jit.load8(address, result.gpr());
                return jit.strictInt32Result(result.gpr(), node);
            }
            SpeculateInt32Operand value(&jit, node->child3());
            exitIf(jit.branch32(Above, value.gpr(), TrustedImm32(255)));
            jit.store8(value.gpr(), address);
            return jit.noResult(node);
        }
        case I::LoadInt: case I::LoadWideInt: case I::LoadFloat: case I::StoreNumber: {
            SpeculateCellOperand base(&jit, node->child1());
            SpeculateStrictInt32Operand index(&jit, node->child2());
            GPRTemporary result(&jit), scratch(&jit);
            FPRTemporary real(&jit);
            Py::TypeCode type { payload };
            auto exitUnlessWithin = [&](GPRReg value, int64_t min, uint64_t range) { jit.sub64(value, TrustedImm64(min), scratch.gpr()), exitIf(jit.branch64(Above, scratch.gpr(), TrustedImm64(range))); };
            exitIf(jit.branch8(NotEqual, Address(base.gpr(), OBJECT_OFFSETOF(Py::PyArrayFields, code)), TrustedImm32(payload)), BadCache);
            exitIf(jit.branch64(AboveOrEqual, index.gpr(), Address(base.gpr(), OBJECT_OFFSETOF(Py::PyArrayFields, size))), OutOfBounds);
            jit.loadPtr(Address(base.gpr(), Py::PyArrayFields::storageOffset::get()), result.gpr());
            BaseIndex address(result.gpr(), index.gpr(), static_cast<Scale>(type.log2Size()), sizeof(Py::PyBytes));
            if (kind == I::LoadFloat) {
                payload == 'd' ? jit.loadDouble(address, real.fpr()) : (jit.loadFloat(address, real.fpr()), jit.convertFloatToDouble(real.fpr(), real.fpr()));
                exitIf(jit.branchIfNaN(real.fpr()));
                return jit.doubleResult(real.fpr(), node);
            }
            if (payload == 'd') {
                SpeculateDoubleOperand value(&jit, node->child3());
                exitIf(jit.branchIfNaN(value.fpr()));
                jit.storeDouble(value.fpr(), address);
                return jit.noResult(node);
            }
            if (kind == I::StoreNumber) {
                SpeculateStrictInt52Operand value(&jit, node->child3());
                exitUnlessWithin(value.gpr(), type.min(), type.range());
                address.scale == TimesOne ? jit.store8(value.gpr(), address) : address.scale == TimesTwo ? jit.store16(value.gpr(), address) : address.scale == TimesFour ? jit.store32(value.gpr(), address) : jit.store64(value.gpr(), address);
                return jit.noResult(node);
            }
            address.scale == TimesOne ? jit.load8(address, result.gpr()) : address.scale == TimesTwo ? jit.load16(address, result.gpr()) : address.scale == TimesFour ? jit.load32(address, result.gpr()) : jit.load64(address, result.gpr());
            if (TrustedImm32 padding(64 - (8 << type.log2Size())); type.isSigned())
                jit.lshift64(padding, result.gpr()), jit.rshift64(padding, result.gpr());
            int64_t max = kind == I::LoadInt ? INT32_MAX : Py::maxInt52;
            exitUnlessWithin(result.gpr(), type.isSigned() * ~max, max - type.isSigned() * ~max);
            return kind == I::LoadInt ? jit.zeroExtend32ToWord(result.gpr(), result.gpr()), jit.strictInt32Result(result.gpr(), node) : jit.strictInt52Result(result.gpr(), node);
        }
        case I::ListPop: case I::ListAppend: {
            SpeculateCellOperand list(&jit, node->child1());
            JSValueOperand value(&jit, kind == I::ListAppend ? node->child2() : Edge());
            StorageOperand storage(&jit, kind == I::ListAppend ? node->child3() : node->child2());
            GPRTemporary length(&jit), result(&jit);
            BaseIndex last(storage.gpr(), length.gpr(), TimesEight);
            GPRReg listGPR = list.gpr();
            jit.load32(Address(storage.gpr(), Butterfly::offsetOfPublicLength()), length.gpr());
            if (kind == I::ListPop) {
                exitIf(jit.branchSub32(Signed, TrustedImm32(1), length.gpr()));
                jit.load64(last, result.gpr());
                exitIf(jit.branchIfEmpty(result.gpr()));
                jit.store64(TrustedImm32(0), last);
                jit.store32(length.gpr(), Address(storage.gpr(), Butterfly::offsetOfPublicLength()));
                return jit.jsValueResult(result.gpr(), node);
            }
            GPRReg valueGPR = value.gpr();
            auto isFull = jit.branch32(AboveOrEqual, length.gpr(), Address(storage.gpr(), Butterfly::offsetOfVectorLength()));
            jit.store64(valueGPR, last);
            jit.add32(TrustedImm32(1), length.gpr());
            jit.store32(length.gpr(), Address(storage.gpr(), Butterfly::offsetOfPublicLength()));
            auto done = jit.jump();
            slowPath(isFull, Py::attemptOf(Py::Operation::moveToList), result.gpr(), listGPR, valueGPR);
            exitIf(jit.branchIfEmpty(result.gpr()));
            done.link(&jit);
            return jit.noResult(node);
        }
        case I::CheckNoInterrupt: case I::IsInterrupted: {
            GPRTemporary result(&jit);
            jit.loadPtr(&jit.vm().pythonStackLimit, result.gpr());
            if (kind == I::CheckNoInterrupt) {
                exitIf(jit.branchTest64(Signed, result.gpr()), PyInterrupt);
                return jit.noResult(node);
            }
            jit.urshift64(TrustedImm32(63), result.gpr());
            return jit.unblessedBooleanResult(result.gpr(), node);
        }
        case I::NextBirth: {
            GPRTemporary result(&jit);
            jit.load64(&runtime.birthCount, result.gpr());
            jit.add64(TrustedImm32(1), AbsoluteAddress(&runtime.birthCount));
            return jit.jsValueResult(result.gpr(), node);
        }
        case I::Retain: case I::Release:
            return count(kind == I::Retain, payload);
        case I::HasToSettle: {
            GPRTemporary result(&jit);
            jit.load8(&jit.vm().pythonHasToSettle, result.gpr());
            return jit.unblessedBooleanResult(result.gpr(), node);
        }
        case I::ExitAtRandom:
            exitIf(jit.branchAdd32(Signed, TrustedImm32(-1), AbsoluteAddress(&runtime.checksUntilExit)), PyStress);
            return jit.noResult(node);
        case I::HasFrameObject: {
            GPRTemporary result(&jit), key(&jit);
            jit.loadPtr(&jit.vm().pythonFrameKey, result.gpr());
            jit.addPtr(TrustedImm32(-payload), GPRInfo::callFrameRegister, key.gpr());
            jit.compare64(BelowOrEqual, result.gpr(), key.gpr(), result.gpr());
            return jit.unblessedBooleanResult(result.gpr(), node);
        }
        default:
            break;
        }

        DFG_NODE_DO_TO_CHILDREN(jit.m_graph, node, jit.speculate);
        JSValueOperand first(&jit, node->child1(), ManualOperandSpeculation), second(&jit, node->child2(), ManualOperandSpeculation);
        GPRTemporary temporary(&jit);
        GPRReg a = first.gpr(), b = node->child2() ? second.gpr() : a, result = temporary.gpr();
        JumpList done, slow;
        switch (kind) {
        case I::Hold:
            jit.store64(a, addressFor(node->pyData().pointer<StackAccessData>()->machineLocal));
            return jit.noResult(node);
        case I::CheckAtom: case I::CheckNotLazy:
            done.append(jit.branchIfNotCell(a)), done.append(jit.branchIfEmpty(a));
            kind == I::CheckAtom ? exitIf(jit.branchIfNotType(a, JSTypeRange { StringType, SymbolType }), BadType) : exitIf(jit.branchIfType(a, PyLazyImportType), TDZFailure);
            done.link(&jit);
            return jit.noResult(node);
        case I::CheckFlags:
            done.append(jit.branchIfNotCell(a));
            jit.load8(Address(a, JSCell::typeInfoFlagsOffset()), result), jit.and32(TrustedImm32(payload | CountsReferences), result);
            exitIf(jit.branch32(Equal, result, TrustedImm32(payload)), BadCache);
            done.link(&jit);
            return jit.noResult(node);
        case I::CheckMode:
            if (!jit.m_state.forNode(node->child1()).isType(SpecTypedArrayView | SpecDataViewObject))
                done.append(jit.branchIfNotType(a, *JSCastingHelpers::InheritsTraits<JSArrayBufferView>::typeRange));
            exitIf(jit.branchTest8(NonZero, Address(a, JSArrayBufferView::offsetOfMode()), TrustedImm32(payload >> 8)), Py::exitKindOf(node));
            done.link(&jit);
            return jit.noResult(node);
        case I::CheckNotOverloaded:
            if (auto op = Py::Operator::from(payload); op.kind >= op.Test)
                slow = jit.branchIfMayBeFalsyPythonObject(a, result);
            else if (GPRReg base = op.kind == op.ToKey ? b : a; op.asksBase()) {
                auto notCell = jit.branchIfNotCell(base);
                slow.append(jit.branchIfInvolvesPython(base, result));
                notCell.link(&jit);
            } else {
                for (GPRReg operand : { a, b }) {
                    auto notCell = jit.branchIfNotCell(operand);
                    slow.append(op.handlesResults() ? jit.branchIfObject(operand) : jit.branchTest8(NonZero, Address(operand, JSCell::typeInfoFlagsOffset()), TrustedImm32(MayOverrideGetPrototype)));
                    notCell.link(&jit);
                }
            }
            jit.move(TrustedImm32(0), result);
            slowPathCall(slow, Py::operationMayOverload, result, a, b, TrustedImm32(payload));
            exitIf(jit.branchTest32(NonZero, result), PyOverload);
            return jit.noResult(node);
        case I::IsCounting: case I::IsSpecial: case I::IsUnique:
            jit.move(TrustedImm32(0), result);
            if (jit.m_state.forNode(node->child1()).couldBeType(~SpecCell))
                done.append(jit.branchIfNotCell(a));
            kind == I::IsUnique ? jit.compare8(Equal, Address(a, JSCell::typeInfoFlagsOffset()), TrustedImm32(Py::Life::newborn), result)
                : kind == I::IsCounting ? jit.compare8(AboveOrEqual, Address(a, JSCell::typeInfoTypeOffset()), TrustedImm32(ObjectType), result)
                : jit.test8(NonZero, Address(a, JSCell::typeInfoFlagsOffset()), TrustedImm32(payload), result);
            done.link(&jit);
            return jit.unblessedBooleanResult(result, node);
        case I::OrNone:
            jit.move(TrustedImm32(JSValue::ValueUndefined), result);
            jit.moveConditionallyTest32(payload ? NonZero : Zero, b, TrustedImm32(1), a, result, result);
            return jit.jsValueResult(result, node);
        case I::Lend:
            jit.move(TrustedImm32(1), result);
            done.append(jit.branchIfNotCell(a));
            done.append(jit.branchTest8(Zero, Address(a, JSCell::typeInfoFlagsOffset()), TrustedImm32(CountsReferences)));
            slowPathCall(jit.branchTest8(Zero, Address(a, JSCell::typeInfoFlagsOffset()), TrustedImm32(Py::Life::isLent)), Py::operationLend, result, a);
            exitIf(jit.branchTest32(Zero, result), BadCache);
            done.link(&jit);
            return jit.noResult(node);
        case I::TakesThis:
            slow = Py::branchIfTakesThis(jit, jit.vm(), a, result);
            jit.move(TrustedImm32(JSValue::ValueFalse), result);
            done.append(jit.jump());
            slow.link(&jit);
            jit.move(TrustedImm32(JSValue::ValueTrue), result);
            done.link(&jit);
            return jit.blessedBooleanResult(result, node);
        case I::SetCount:
            jit.store8(TrustedImm32(CountsReferences | payload * Py::Life::one), Address(a, JSCell::typeInfoFlagsOffset()));
            return jit.noResult(node);
        case I::TupleStorage:
            jit.addPtr(TrustedImm32(sizeof(Py::PyTuple)), a, result);
            return jit.storageResult(result, node);
        case I::LoadSize:
            jit.load64(Address(a, payload), result);
            exitIf(jit.branch64(Above, result, TrustedImm32(INT_MAX)));
            return jit.strictInt32Result(result, node);
        case I::HasSameBits:
            jit.compare64(Equal, a, b, result);
            return jit.unblessedBooleanResult(result, node);
        case I::LastValue: {
            GPRTemporary table(&jit), shift(&jit);
            jit.loadPtr(Address(a, Py::PyDictIterator::dictOffset::get()), table.gpr());
            jit.loadPtr(Address(table.gpr(), OBJECT_OFFSETOF(Py::PyDict, table)), table.gpr());
            jit.load8(Address(table.gpr(), OBJECT_OFFSETOF(Py::DictTable, log2IndexBytes)), shift.gpr());
            jit.move(TrustedImm32(1), result);
            jit.lshift64(shift.gpr(), result);
            jit.addPtr(result, table.gpr());
            jit.load64(Address(a, OBJECT_OFFSETOF(Py::PyDictIterator, position)), result);
            jit.getEffectiveAddress(BaseIndex(result, result, TimesTwo), result);
            jit.load64(BaseIndex(table.gpr(), result, TimesEight, sizeof(Py::DictTable) - sizeof(JSValue)), result);
            return jit.jsValueResult(result, node);
        }
        case I::HasDefinition:
            jit.move(TrustedImm64(payload), result);
            jit.xor64(Address(a, OBJECT_OFFSETOF(Py::PyBuiltin, def)), result);
            jit.compare64(Equal, result, TrustedImm32(0), result);
            return jit.unblessedBooleanResult(result, node);
        case I::SwapHandledException:
            jit.load64(&runtime.handledException, result);
            jit.store64(a, &runtime.handledException);
            done.append(jit.branchIfNotEmpty(result));
            jit.move(TrustedImm32(JSValue::ValueUndefined), result);
            done.link(&jit);
            return jit.jsValueResult(result, node);
        case I::CheckNoSurrogates:
            jit.loadPtr(Address(a, JSString::offsetOfValue()), result);
            slow.append(jit.branchIfRopeStringImpl(result));
            jit.load32(Address(result, StringImpl::flagsOffset()), result);
            slow.link(&jit);
            slowPathCall(jit.branchTest32(Zero, result, TrustedImm32(StringImpl::flagIs8Bit())), Py::operationHasNoSurrogates, result, TrustedImmPtr(&jit.vm()), a);
            exitIf(jit.branchTest32(Zero, result), Py::exitKindOf(node));
            return jit.noResult(node);
        case I::IsSame:
            jit.move(TrustedImm32(JSValue::ValueTrue), result);
            done.append(jit.branch64(Equal, a, b));
            jit.xor64(a, b, result);
            slow.append(jit.branch64(Equal, result, TrustedImm32(JSValue::UndefinedTag)));
            slow.append(jit.branchIfNumber(result));
            jit.move(TrustedImm32(JSValue::ValueFalse), result);
            done.link(&jit);
            slowPath(slow, plain(Py::Operation::is), result, a, b);
            return jit.blessedBooleanResult(result, node);
        case I::IsTrue:
            jit.and32(TrustedImm32(1), a, result);
            jit.or32(TrustedImm32(JSValue::ValueFalse), result);
            done.append(jit.branchTest64(Zero, a, TrustedImm32(~0xf)));
            [[fallthrough]];
        case I::TypeOf:
            slow.append(jit.branchIfNotCell(a));
            slow.append(jit.branchIfNotType(a, PyInstanceType));
            loadType(a, result);
            if (kind == I::TypeOf) {
                jit.loadPtr(Address(result, OBJECT_OFFSETOF(Py::PyType, face)), result);
                slowPath(slow, plain(Py::Operation::borrowType), result, a, a);
                return jit.cellResult(result, node);
            }
            slow.append(jit.branchTest64(NonZero, Address(result, OBJECT_OFFSETOF(Py::PyType, nb_bool))));
            slow.append(jit.branchTest64(NonZero, Address(result, OBJECT_OFFSETOF(Py::PyType, mp_length))));
            jit.move(TrustedImm32(JSValue::ValueTrue), result);
            slowPath(slow, Py::attemptOf(Py::Operation::toBool), result, a, a);
            exitIf(jit.branchIfEmpty(result));
            done.link(&jit);
            return jit.blessedBooleanResult(result, node);
        default:
            RELEASE_ASSERT_NOT_REACHED();
        }
    }

    SpeculativeJIT& jit;
    Node* node;
};

void SpeculativeJIT::compilePython(Node* node)
{
    Python python { *this, node };
    switch (node->op()) {
    case DoubleRep: return python.unbox();
    case ValueRep: return python.box();
    case NewInternalFieldObject: return python.allocate();
    case PyIntrinsic: return python.intrinsic(node->pyData().intrinsic(), node->pyData().payload);
    default: return python.call();
    }
}

void SpeculativeJIT::speculatePython(Edge edge)
{
    if (!isPyFloat(edge.useKind())) {
        SpeculateCellOperand operand(this, edge);
        return speculateCellType(edge, operand.gpr(), typeFilterFor(edge.useKind()), edge.useKind() == PyTupleUse ? PyTupleType : edge.useKind() == PyDictUse ? PyDictType : edge.useKind() == PyRangeUse ? PyRangeType : PyCallableType);
    }
    if (FPRTemporary scratch(this); m_interpreter.needsTypeCheck(edge))
        Python { *this, m_currentNode }.unbox(edge, scratch.fpr());
}

} // namespace DFG

} // namespace JSC

#endif // ENABLE(DFG_JIT)
