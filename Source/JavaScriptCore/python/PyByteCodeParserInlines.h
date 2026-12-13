#pragma once

#include "PyCode.h"

namespace JSC::DFG {

struct ByteCodeParser::Python {
    using F = Py::Operation;
    using I = Py::Intrinsic;
    using Cell = Py::AttributeCell;
    using Shape = Py::Shape;
    using Entry = PyAttributeCache::Entry;
    using Nodes = Vector<Node*, 8>;
#define FIELD PY_FIELD

    Node* add(NodeType op, auto... arguments) { return parser.addToGraph(op, arguments...); }
    Node* get(VirtualRegister reg) { return parser.get(reg); }
    Node* number(int value) { return parser.jsConstant(jsNumber(value)); }
    Node* empty() { return parser.jsConstant(JSValue()); }
    Node* none() { return parser.jsConstant(jsUndefined()); }
    Node* constant(JSValue value) { return parser.weakJSConstant(value == jsDoubleNumber(-0.0) ? jsNumber(0) : value); }
    static bool isEmpty(Node* node) { return node->isConstant() && !node->asJSValue(); }
    template<typename T> static T* constantAs(Node* node) { return node->isCellConstant() && node->asCell()->classInfo() == T::info() ? static_cast<T*>(node->asCell()) : nullptr; }
    bool hasExit(ExitKind kind) { return parser.m_inlineStackTop->m_exitProfile.hasExitSite(parser.m_currentIndex, kind); }
    OpInfo info(Py::NodeData data) { return OpInfo(std::bit_cast<uint64_t>(data)); }
    Node* operation(Py::NodeData data, SpeculatedType prediction, Node* a = nullptr, Node* b = nullptr, Node* c = nullptr) { return hold(), add(PyOperation, info(data), OpInfo(prediction), a, b, c); }
    Node* operation(F function, SpeculatedType prediction, Node* a = nullptr, Node* b = nullptr, Node* c = nullptr) { return operation({ function, 0 }, prediction, a, b, c); }
    Node* varargs(Py::NodeData data, SpeculatedType prediction, std::span<Node* const> children, NodeType op = PyOperationVarargs)
    {
        if (op == PyOperationVarargs)
            hold();
        for (Node* child : children)
            parser.addVarArgChild(child);
        parser.m_parameterSlots = std::max<unsigned>(parser.m_parameterSlots, children.size() + 4);
        return parser.addToGraph(Node::VarArg, op, info(data), OpInfo(prediction));
    }
    Node* intrinsic(I kind, uint64_t payload = 0, Edge a = Edge(), Edge b = Edge(), Edge c = Edge())
    {
        Node* node = add(PyIntrinsic, info({ kind, payload }), OpInfo(Py::infoOf(kind).type), a, b, c);
        node->setResult(Py::infoOf(kind).result);
        if (kind == I::TupleStorage || kind == I::LastValue)
            node->clearFlags(NodeMustGenerate);
        return node;
    }
    Node* field(Node* base, uint64_t index, SpeculatedType prediction) { return add(GetInternalField, OpInfo(index), OpInfo(prediction), base); }
    Node* fixedField(Node* base, uint64_t index, SpeculatedType prediction)
    {
        JSValue value = base->isCellConstant() ? Py::fieldIfAny(base->asCell(), index) : JSValue();
        return value ? constant(value) : field(base, index | Py::immutableField, prediction);
    }
    Node* newObject(Structure* structure, unsigned fieldCount, std::span<Node* const> values, uint64_t flags)
    {
        Node* object = add(NewInternalFieldObject, OpInfo(graph.registerStructure(structure)), OpInfo(fieldCount));
        for (unsigned i = values.size(); i--;) {
            if (!isEmpty(values[i]))
                add(PutInternalField, OpInfo(i | (flags & Py::immutableField) | (flags >> i & 1) * Py::immutableField), object, values[i]);
        }
        return object;
    }
    Node* newTuple(std::span<Node* const> items)
    {
        if (items.empty())
            return constant(runtime.emptyTuple);
        if (items.size() > 16)
            return varargs({ F::buildTuple, 0 }, SpecPyTuple, items, PyTryVarargs);
        Nodes fields { number(items.size()) };
        fields.append(items);
        return newObject(runtime.tupleStructure, items.size() + 2, fields, Py::immutableField);
    }
    Node* newDict() { return newObject(runtime.dictStructure, 4, { }, 0); }
    void require(Node* condition, ExitKind kind, bool expected = true) { intrinsic(expected ? I::CheckTrue : I::CheckFalse, kind, Edge(condition, KnownBooleanUse)); }
    Node* isSame(Node* value, JSValue expected) { return intrinsic(I::HasSameBits, 0, Edge(value), Edge(constant(expected))); }
    void checkStructure(Node* base, const StructureSet& structures) { add(CheckStructure, OpInfo(graph.addStructureSet(structures)), base); }
    bool watch(JSCell* owner, InlineWatchpointSet& set) { return Py::watch(graph, owner, set); }
    bool watch(Cell* cell) { return cell && watch(cell, cell->isValid); }

    // An instruction that has only ever raised has no profile, but is known to run.
    SpeculatedType prediction()
    {
        SpeculatedType result = parser.getPredictionWithoutOSRExit();
        return result ? result : hasExit(PyFailure) || hasExit(InadequateCoverage) ? SpecBytecodeTop : parser.getPrediction();
    }

    // Lifetimes

    void hold(bool includesOperands = true)
    {
        auto map = Py::TemporaryMap::at(codeBlock, parser.m_currentIndex);
        for (int& i = heldCount; i < (includesOperands ? map.count() : map.survivorCount()); ++i) {
            if (VirtualRegister reg = map.registerAt(i, codeBlock); reg.isLocal() && !isVariable(reg))
                intrinsic(I::Hold, std::bit_cast<uintptr_t>(graph.m_stackAccessData.add(Py::slotOfTemporary(graph, parser.currentCodeOrigin(), i), FlushedJSValue)), Edge(get(reg)));
        }
    }
    void keepTemporariesAlive()
    {
        auto& isLive = graph.livenessFor(codeBlock).getLiveness(parser.m_currentIndex, LivenessCalculationPoint::AfterUse);
        Py::forEachTemporary(codeBlock, parser.m_currentIndex.offset(), [&](VirtualRegister reg) {
            if (reg.isLocal() && !isLive[reg.toLocal()])
                get(reg);
        });
    }
    bool isVariable(VirtualRegister reg) { return reg.isArgument() || static_cast<unsigned>(reg.toLocal()) < codeBlock->numVars(); }
    // Without keeping the twin alive.
    Node* valueToRelease(VirtualRegister reg)
    {
        Operand operand = parser.m_inlineStackTop->remapOperand(reg), twin = graph.pythonTwin(parser.inlineCallFrame(), operand);
        return !twin.isValid() ? expect(get(reg)) : parser.getDirect(parser.m_currentBlock->variablesAtTail.operand(twin) ? twin : operand);
    }
    static bool mayCount(Node* value) { return value->isConstant() ? Py::isCounting(value->asJSValue()) : value->hasJSResult(); }
    Node* expect(Node* value) { return !value->isConstant() && value->hasJSResult() && parser.m_exitOK && intrinsic(I::Expect, 0, Edge(value)), value; }
    Node* retained(Node* value) { return mayCount(expect(value)) && intrinsic(I::Retain, 0, Edge(value)), value; }
    struct Dying {
        Node* value;
        int32_t bit { 0 }; // If it depends on the caller.
        bool mayBeEmpty { false };
    };
    using Dyings = Vector<Dying, 8>;
    Edge ownership(int32_t bit) { return bit ? Edge(get(virtualRegisterForArgumentIncludingThis(1)), KnownInt32Use) : Edge(); }
    void release(const Dying& dying, Py::Counting::Death death)
    {
        Py::Counting counting = static_cast<uint32_t>(dying.bit);
        counting.death = death, counting.mayBeEmpty = dying.mayBeEmpty;
        intrinsic(I::Release, counting, Edge(dying.value), ownership(dying.bit));
    }
    // The last thing that an instruction does, unless it can be executed again.
    bool release(Dyings values, Operand result = { }, bool repeats = false)
    {
        values.removeAllMatching([](auto& dying) { return !mayCount(dying.value); });
        TRY_OR(return true, values.size());
        BytecodeIndex target = repeats ? parser.m_currentIndex : parser.nextOpcodeIndex();
        SetForScope exitOrigin(parser.m_currentExitOrigin, CodeOrigin(target, parser.inlineCallFrame()));
        SetForScope exitOK(parser.m_exitOK, false, repeats);
        bool settles = hasExit(PyDrop) || values.size() * 2 > Py::maxPendingReleases;
        for (auto& dying : values)
            release(dying, settles ? Py::Counting::IsSettledLater : hasExit(PyDeath) ? Py::Counting::IsQuiet : Py::Counting::IsUnexpected);
        parser.emitExitOK();
        TRY_OR(return true, settles);
        if (!hasExit(PyDrop))
            return require(intrinsic(I::HasToSettle), PyDrop, false), true;
        parser.processSetLocalQueue();
        rarely(intrinsic(I::HasToSettle), [&] {
            SetForScope origin(parser.m_currentSemanticOrigin, CodeOrigin(parser.m_currentIndex.withCheckpoint(1), parser.inlineCallFrame()));
            heldCount = 0, hold(!instruction->is<OpCall>());
            add(PyOperation, info({ F::settle, 0 }), OpInfo(SpecOther), result.isValid() ? parser.get(result) : empty());
        }, nullptr, target);
        return true;
    }
    bool replace(Node* base, unsigned index, Node* value, bool moves)
    {
        Node* old = field(base, index, SpecBytecodeTop);
        add(PutInternalField, OpInfo(index), base, expect(value));
        return moves || retained(value), release({ { old } });
    }

    // Control flow within an instruction

    Operand newTmp() { return parser.allocatePrivateTmps(1).operandAt(0); }
    BasicBlock* newBlock() { return parser.allocateUntargetableBlock(); }
    void enter(BasicBlock* block)
    {
        parser.m_currentBlock = block;
        parser.prepareToParseBlock();
        parser.keepUsesOfCurrentInstructionAlive(instruction, noCheckpoints);
    }
    void branch(Node* condition, BasicBlock* taken, BasicBlock* notTaken, bool isRarelyTaken = false)
    {
        BranchData* data = graph.m_branchData.add();
        data->taken = BranchTarget(taken);
        data->notTaken = BranchTarget(notTaken);
        taken->isRare = isRarelyTaken;
        add(Branch, OpInfo(data), Edge(condition, KnownBooleanUse));
        parser.m_currentBlock->didLink();
    }
    unsigned targetOf(auto bytecode) { return parser.m_currentIndex.offset() + (bytecode.m_targetLabel.target() ?: codeBlock->outOfLineJumpOffset(instruction)); }
    BasicBlock* blockThatJumpsTo(unsigned target)
    {
        SetForScope currentBlock(parser.m_currentBlock, newBlock());
        SetForScope currentIndex(parser.m_currentIndex, BytecodeIndex(target));
        SetForScope exitOK(parser.m_exitOK, true);
        parser.addJumpTo(target);
        return parser.m_currentBlock;
    }
    void finishAndJumpTo(BasicBlock* block, BytecodeIndex index)
    {
        SetForScope currentIndex(parser.m_currentIndex, index);
        parser.emitExitOK();
        parser.processSetLocalQueue();
        parser.addJumpTo(block);
    }
    void continueIn(BasicBlock* block)
    {
        parser.m_currentBlock = block;
        parser.prepareToParseBlock();
    }
    bool jump(const auto& bytecode, Node* condition, bool ifTrue)
    {
        unsigned taken = targetOf(bytecode), next = parser.nextOpcodeIndex().offset();
        add(Branch, OpInfo(ifTrue ? parser.branchData(taken, next) : parser.branchData(next, taken)), Edge(condition, KnownBooleanUse));
        return false;
    }

    // Entering and leaving

    void initializeTwinsOfArguments(const auto& predictionOf)
    {
        for (unsigned i = 0; i < codeBlock->numParameters(); ++i) {
            Operand argument = parser.m_inlineStackTop->remapOperand(virtualRegisterForArgumentIncludingThis(i));
            if (Operand twin = graph.pythonTwin(parser.inlineCallFrame(), argument); twin.isValid()) {
                Node* value = parser.getDirect(argument);
                if (value->op() == GetLocal)
                    value = add(IdentityWithProfile, OpInfo(predictionOf(i)), value);
                parser.m_setLocalQueue.append(DelayedSetLocal { parser.currentCodeOrigin(), twin, value, ImmediateNakedSet });
            }
        }
    }
    bool parse(const OpEnter&)
    {
        if (!parser.inlineCallFrame()) {
            Cell* cell = runtime.optimizedCodeCell;
            graph.freeze(cell);
            graph.watchpoints().addLazily(cell->isValid);
            WTF::loadLoadFence();
            add(InvalidationPoint);
        }
        parser.m_inlineStackTop->m_pythonEnding = std::exchange(parser.m_pythonEnding, { });
        parser.m_inlineStackTop->m_pythonOwnership = parser.m_pythonOwnership;
        Node* unbound = empty();
        for (unsigned i = Graph::firstPythonLocal(); i < codeBlock->numVars(); ++i)
            parser.set(virtualRegisterForLocal(i), unbound, ImmediateNakedSet);
        parser.emitExitOK();
        initializeTwinsOfArguments([&](unsigned i) { return parser.m_inlineStackTop->m_profiledBlock->valueProfileForArgument(i).computeUpdatedPrediction(); });
        return true;
    }
    void rarely(Node* condition, const auto& act, BasicBlock* afterwards, BytecodeIndex index)
    {
        BasicBlock *next = newBlock(), *rare = newBlock();
        branch(condition, rare, next, true);
        continueIn(rare);
        act();
        rare->reentersLoop = afterwards;
        finishAndJumpTo(afterwards ?: next, index);
        continueIn(next);
    }
    void pollOrLeave() // Other threads may have left work. If it never ends, the loop has to get past its header.
    {
        for (int i = 0; i < 2; ++i)
            operation(F::poll, SpecOther), parser.emitExitOK();
        intrinsic(I::CheckNoInterrupt);
    }
    bool parse(const OpPyPoll&)
    {
        if (auto* outermost = Py::LinkedCode::of(graph.m_codeBlock); !outermost->hasLongLoops && (graph.m_plan.mode() != JITCompilationMode::FTLForOSREntry || !outermost->interruptCount) && !Options::pollInPythonLoops())
            intrinsic(I::CheckNoInterrupt);
        else
            rarely(intrinsic(I::IsInterrupted), [&] { pollOrLeave(); }, parser.m_currentBlock, parser.m_currentBlock->bytecodeBegin);
        return true;
    }
    bool parse(const OpPyCopy& bytecode) { return parser.set(bytecode.m_dst, retained(get(bytecode.m_src))), true; }
    bool parse(const OpPyRelease& bytecode) { return release({ { expect(get(bytecode.m_value)) } }); }
    bool parse(const OpPyStore& bytecode)
    {
        Node* old = valueToRelease(bytecode.m_dst);
        parser.set(bytecode.m_dst, expect(get(bytecode.m_src)));
        return release({ { old } });
    }
    bool parse(const OpPyOwn& bytecode)
    {
        Node* value = expect(get(bytecode.m_value));
        if (!parser.inlineCallFrame())
            return intrinsic(I::Retain, bytecode.m_bit, Edge(value), ownership(bytecode.m_bit));
        return (parser.m_inlineStackTop->m_pythonOwnership & bytecode.m_bit) || retained(value);
    }
    bool parse(const OpPyUnbind& bytecode)
    {
        Node* callee = get(bytecode.m_callee);
        auto unbind = [&] {
            Node* object = expect(get(bytecode.m_thisValue));
            return parser.set(bytecode.m_thisValue, none()), release({ { object } });
        };
        if (callee->isConstant())
            return Py::takesThis(callee->asJSValue()) || unbind();
        if (callee->op() == MultiGetByOffset && std::ranges::all_of(callee->multiGetByOffsetData().cases, [](auto& item) { return item.method().kind() == GetByOffsetMethod::Constant && Py::takesThis(item.method().constant()->value()); }))
            return true;
        BasicBlock* next = newBlock();
        unless(intrinsic(I::TakesThis, 0, Edge(callee)), next);
        unbind();
        finishAndJumpTo(next, parser.nextOpcodeIndex());
        continueIn(next);
        return true;
    }
    bool parse(const OpPyJcounts& bytecode) { return jump(bytecode, intrinsic(I::IsCounting, 0, Edge(expect(get(bytecode.m_condition)))), true); }
    bool parse(const OpPyLeave& bytecode)
    {
        if (!watch(linked, linked->hasNoFrameObjects)) {
            rarely(intrinsic(I::HasFrameObject, parser.currentCodeOrigin().inlineDepth() - 1), [&] { operation(F::leaveFrame, SpecOther); }, nullptr, parser.m_currentIndex);
            parser.emitExitOK();
        }
        Dyings values;
        for (VirtualRegister reg = codeBlock->scopeRegister() - bytecode.m_count; reg != codeBlock->scopeRegister(); reg += 1)
            reg == bytecode.m_spared ? void() : values.append({ valueToRelease(reg) });
        int32_t owned = bytecode.m_owned | (parser.inlineCallFrame() ? bytecode.m_kept & parser.m_inlineStackTop->m_pythonOwnership : 0), unknown = parser.inlineCallFrame() ? 0 : bytecode.m_kept;
        auto consider = [&](VirtualRegister reg, int32_t bit) { (owned | unknown) & bit ? values.append({ valueToRelease(reg), unknown & bit }) : void(); };
        for (int i = codeBlock->numParameters() - 2; i-- > 0;)
            consider(virtualRegisterForArgumentIncludingThis(i + 2), Py::Ownership::bitOfArgument(i));
        consider(codeBlock->thisRegister(), Py::Ownership::This), consider(VirtualRegister(CallFrameSlot::callee), Py::Ownership::Callee);
        return release(WTF::move(values));
    }
    bool parse(const OpPyPutField& bytecode) { return replace(get(bytecode.m_base), bytecode.m_index, get(bytecode.m_value), true); }

    // Operations

    Node* load(JSCell* owner, auto& field, SpeculatedType prediction)
    {
        graph.freeze(owner);
        Node* value = add(GetGlobalLexicalVariable, OpInfo(&field), OpInfo(prediction));
        add(CheckNotEmpty, value);
        return value;
    }
    JSValue constantIn(auto* cell)
    {
        JSValue value = cell->value;
        return value && watch(cell, cell->isConstant) ? value : JSValue();
    }
    Node* valueIn(auto* cell, SpeculatedType prediction)
    {
        JSValue value = constantIn(cell);
        return value ? constant(value) : load(cell, cell->value, prediction);
    }
    int generatorSlotCount() { return linked->code->slotCount() + linked->code->stackSize; }
    Node* compute(F function, Node* a, Node* b, Node* c = nullptr)
    {
        switch (function) {
        case F::getGlobalCell: {
            SpeculatedType type = prediction();
            auto* cell = constantAs<Py::GlobalCell>(a);
            if (a != b && !cell->get() && watch(cell, cell->isAbsent))
                cell = constantAs<Py::GlobalCell>(b);
            return cell->value && !hasExit(TDZFailure) ? retained(valueIn(cell, type)) : operation(function, type, a);
        }
        case F::putGlobalCell:
            if (auto* cell = constantAs<Py::GlobalCell>(a); cell->value && cell->isConstant.hasBeenInvalidated() && !hasExit(TDZFailure) && watch(cell, cell->hasNoBindings)) {
                dying.append({ load(cell, cell->value, SpecHeapTop) });
                intrinsic(I::CheckNotLazy, 0, Edge(expect(b)));
                add(PutGlobalVariable, OpInfo(&cell->value), a, b);
                return retained(b), none();
            }
            return operation(function, SpecOther, a, b);
        case F::newCell:
            if (Structure* structure = runtime.types.cell->structureIfMade)
                return retained(a), newObject(structure, 1, { &a, 1 }, 0);
            break;
        case F::newGenerator:
            if (Structure* structure = Py::typeOfGenerators(runtime, linked->code)->structureIfMade; structure && linked->resumeFunction && !runtime.hasTrackedOrigins && generatorSlotCount() <= 32) {
                Node* owner = form == Py::Form::Plain ? a : fixedField(a, FIELD(PyCallee, function), SpecPyCallable);
                std::array fields { number(Py::PyGenerator::Created), constant(linked->resumeFunction), empty(), owner, constant(linked->code), empty(),
                    expect(field(owner, FIELD(PyFunction, name), SpecString)), expect(field(owner, FIELD(PyFunction, qualname), SpecString)), empty(), b, number(generatorSlotCount()), intrinsic(I::NextBirth, 0) };
                std::for_each_n(fields.begin(), FIELD(PyGenerator, locals) + 1, [&](Node* value) { retained(value); });
                return newObject(structure, Py::firstGeneratorSlot + generatorSlotCount(), fields, 1 << FIELD(PyGenerator, resumeFunction) | 1 << FIELD(PyGenerator, function));
            }
            break;
        case F::makeFunction:
            if (auto* child = constantAs<Py::LinkedCode>(a); child && child->builtinsCell && child->executables[0] && !runtime.watchedKinds && child->hasBuiltinsIn(constantIn(child->builtinsCell.get())) && constantIn(child->nameCell.get())) {
                Nodes fields(FillWith { }, FIELD(PyFunction, ownedCode) + 1, empty());
                fields[0] = constant(runtime.global), fields[1] = constant(child->executables[0].get()), fields[FIELD(PyCallee, linked)] = a;
                for (auto [index, value] : { std::pair<unsigned, JSValue> { FIELD(PyFunction, globals), child->globals }, { FIELD(PyFunction, builtins), child->builtins }, { FIELD(PyFunction, name), child->code->name },
                    { FIELD(PyFunction, qualname), child->code->qualname }, { FIELD(PyFunction, module), constantIn(child->nameCell.get()) ?: jsUndefined() }, { FIELD(PyFunction, ownedCode), child->code } })
                    fields[index] = retained(constant(value));
                return newObject(runtime.types.function->structureIfMade, fields.size(), fields, 0);
            }
            break;
        case F::finishGenerator:
            if (generatorSlotCount() > 32 || !(linked->code->flags & Py::CO_OPTIMIZED) || !watch(linked, linked->hasNoFrameObjects))
                break;
            add(PutInternalField, OpInfo(FIELD(PyGenerator, state)), a, number(Py::PyGenerator::Finished));
            for (int i = linked->code->slotCount(); i-- >= 0;) {
                unsigned index = i < 0 ? FIELD(PyGenerator, function) : Py::firstGeneratorSlot + i;
                dying.append({ field(a, index, SpecBytecodeTop) });
                add(PutInternalField, OpInfo(index), a, empty());
            }
            return none();
        case F::keywordCallee:
            if (a->isCellConstant() && a->asCell()->structure()->typeInfo().isPythonObject())
                return a;
            break;
        case F::implicitSuper:
        case F::explicitSuper:
            if (Py::PyType* type = a->isCellConstant() && a->asCell() == runtime.types.super ? typeOfNextSuper() : nullptr) {
                add(CheckIsConstant, OpInfo(graph.freeze(type)), b);
                add(Check, Edge(c, CellUse));
                return retained(constant(type));
            }
            break;
        case F::swapHandledException:
            return intrinsic(I::SwapHandledException, 0, Edge(a));
        case F::add: case F::subtract: case F::multiply: case F::floorDivide: case F::remainder: case F::bitAnd: case F::bitOr: case F::bitXor: case F::rightShift:
        case F::inPlaceAdd: case F::inPlaceSubtract: case F::inPlaceMultiply: case F::inPlaceFloorDivide: case F::inPlaceRemainder: case F::inPlaceBitAnd: case F::inPlaceBitOr: case F::inPlaceBitXor: case F::inPlaceRightShift:
            return operation(function, parser.getPredictionWithoutOSRExit(), a, b);
        case F::setItem: case F::mapAdd:
            return operation(function, SpecBytecodeTop, a, b, expect(c));
        case F::listAppend: case F::invalidBytecode: case F::raiseFrom: case F::reraise: case F::wrongInitResult: case F::unknownOpcode:
            return operation(function, SpecOther, a, b, c);
        default:
            break;
        }
        return operation(function, prediction(), a, b, c);
    }
    bool parse(const auto& bytecode) requires(requires { bytecode.m_function, bytecode.m_valueProfile; })
    {
        Node* third = nullptr;
        if constexpr (requires { bytecode.m_third; })
            third = get(bytecode.m_third);
        F function = static_cast<F>(bytecode.m_function);
        if (Node* item = function == F::getItem || function == F::setItem ? tryToUseProperty(get(bytecode.m_lhs), bytecode.m_rhs, third) : nullptr)
            return third || setUnlessInlined(bytecode.m_dst, retained(item));
        auto called = tryToCallSpecial(bytecode.m_dst, function, get(bytecode.m_lhs), get(bytecode.m_rhs), third);
        Node* result = called ? *called : compute(function, get(bytecode.m_lhs), get(bytecode.m_rhs), third);
        if (function == F::setItem || function == F::mapAdd || (called && function == F::delItem))
            return release({ { result ?: get(bytecode.m_dst) } }); // What the method has returned, or what has been replaced.
        setUnlessInlined(bytecode.m_dst, result);
        return release(WTF::move(dying));
    }
    bool parse(const OpPyProfile& bytecode)
    {
        parser.set(bytecode.m_dst, add(IdentityWithProfile, OpInfo(prediction()), get(bytecode.m_lhs)));
        return true;
    }
    bool parse(const OpPyBuild& bytecode)
    {
        Nodes items(bytecode.m_argc, [&](size_t i) { return get(bytecode.m_argv + i); });
        Node* result;
        switch (F function = static_cast<F>(bytecode.m_function)) {
        case F::buildTuple:
            result = newTuple(items);
            break;
        case F::buildList:
            if (items.size() <= 32 && !runtime.global->isHavingABadTime()) {
                for (Node* item : items)
                    parser.addVarArgChild(item);
                result = parser.addToGraph(Node::VarArg, NewArray, OpInfo(ArrayWithContiguous), OpInfo(bytecode.m_argc));
                intrinsic(I::SetCount, 1, Edge(result, KnownCellUse));
                break;
            }
            [[fallthrough]];
        default:
            result = function == F::buildMap && items.isEmpty() ? newDict() : varargs({ function, 0 }, function == F::buildList ? SpecArray : function == F::buildSet ? SpecPySet : function == F::buildMap ? SpecPyDict : function == F::buildString ? SpecString : SpecObject | SpecOther, items);
        }
        parser.set(bytecode.m_dst, result);
        return true;
    }
    Node* test(F function, Node* a, Node* b)
    {
        if (!profile().isEmpty()) {
            Operand tmp = newTmp();
            if (auto result = tryToCallSpecial(tmp, function, a, b))
                return *result ?: intrinsic(I::HasSameBits, 0, Edge(parser.get(tmp)), Edge(constant(jsBoolean(true))));
        }
        return operation(function, SpecBoolean, a, b);
    }
    bool parse(const auto& bytecode) requires(requires { bytecode.m_mask; }) { return jump(bytecode, test(static_cast<F>(bytecode.m_function), get(bytecode.m_lhs), get(bytecode.m_rhs)), bytecode.m_mask & Py::JumpIfTrue); }
    bool parse(const auto& bytecode) requires(requires { bytecode.m_condition; }) { return jump(bytecode, test(F::toBool, get(bytecode.m_condition), empty()), bytecode.opcodeID == op_py_jtrue); }

    Node* fieldOf(const auto& bytecode, bool mayChange)
    {
        Node* base = get(bytecode.m_base);
        bool isGenerator = form == Py::Form::Resume && bytecode.m_base == codeBlock->thisRegister();
        SpeculatedType type = isGenerator && codeBlock->instructions().at(parser.nextOpcodeIndex())->is<OpPutInternalField>() ? parser.getPredictionWithoutOSRExit() ?: SpecEmpty : prediction();
        bool isFixed = bytecode.m_base == CallFrameSlot::callee || (bytecode.m_index && !mayChange && (!isGenerator || bytecode.m_index == FIELD(PyGenerator, function)));
        return isFixed ? fixedField(base, bytecode.m_index, type) : field(base, bytecode.m_index, type);
    }
    bool parse(const OpGetInternalField& bytecode) { return parser.set(bytecode.m_dst, fieldOf(bytecode, false)), true; }
    bool parse(const OpPutInternalField& bytecode)
    {
        Node* value = get(bytecode.m_value);
        if (form == Py::Form::Resume && bytecode.m_base == codeBlock->thisRegister() && bytecode.m_index == FIELD(PyGenerator, state))
            parser.m_inlineStackTop->m_pythonHasYielded = value->asInt32() > 0;
        return add(PutInternalField, OpInfo(bytecode.m_index), get(bytecode.m_base), value);
    }
    // The caller need not ask whether the generator has finished.
    bool jumpAfterResumption()
    {
        auto& caller = *parser.m_inlineStackTop->m_caller;
        auto load = caller.m_profiledBlock->instructions().at(parser.inlineCallFrame()->directCaller.bytecodeIndex()).next(), test = load.next();
        TRY(form == Py::Form::Resume);
        if (VirtualRegister generator = load->as<OpGetInternalField>().m_base; generator.isLocal())
            parser.phantomLocalDirect(caller.remapOperand(generator));
        add(Jump, OpInfo(test.offset() + (std::exchange(parser.m_inlineStackTop->m_pythonHasYielded, false) ? test->size() : test->as<OpJless>().m_targetLabel.target() ?: caller.m_profiledBlock->outOfLineJumpOffset(test.ptr()))));
        return caller.m_unlinkedBlocks.append(parser.m_currentBlock), true;
    }
    bool parse(const OpPyGetField& bytecode) { return parser.set(bytecode.m_dst, retained(fieldOf(bytecode, bytecode.m_isRecycled))), true; }

    // Loops

    // The shape of an iterator stands for what it can go through.
    OpInfo modeOf(Shape shape) { return OpInfo((shape == Shape::Str ? ArrayMode(Array::String, Array::Read) : ArrayMode(Array::Contiguous, shape == Shape::List ? Array::OriginalNonCopyOnWriteArray : shape == Shape::ListIterator ? Array::Array : Array::NonArray, Array::InBounds, Array::AsIs, Array::Read)).asWord()); }
    Edge storageOf(Shape shape, Node* sequence)
    {
        if (shape == Shape::List)
            checkStructure(sequence, runtime.listStructure);
        if (shape == Shape::ListIterator)
            add(CheckArray, OpInfo(ArrayMode(Array::Contiguous, Array::Array, Array::InBounds, Array::AsIs, Array::Write).asWord()), sequence);
        return Edge(shape == Shape::List || shape == Shape::ListIterator ? add(GetButterfly, sequence) : intrinsic(I::TupleStorage, 0, Edge(sequence, shape == Shape::Tuple ? PyTupleUse : CellUse)), KnownStorageUse);
    }
    Node* withInts(NodeType op, Node* a, Node* b) { return add(op, OpInfo(op == ArithAdd || op == ArithMul ? Arith::CheckOverflow : Arith::NotSet), Edge(a, Int32Use), Edge(b, Int32Use)); }
    Node* lengthOf(Shape shape, Node* sequence)
    {
        if (shape == Shape::Range)
            return add(Check, Edge(sequence, PyRangeUse)), fixedField(sequence, FIELD(PyRange, length), SpecInt32Only);
        if (shape == Shape::Str)
            intrinsic(I::CheckNoSurrogates, BadCache, Edge(sequence, StringUse));
        return add(GetArrayLength, modeOf(shape), Edge(sequence, KnownCellUse), shape == Shape::Str ? Edge() : storageOf(shape, sequence));
    }
    Node* itemAt(Shape shape, Node* sequence, Node* index, SpeculatedType type)
    {
        if (shape == Shape::Range)
            return add(Check, Edge(sequence, PyRangeUse)), withInts(ArithAdd, fixedField(sequence, FIELD(PyRange, start), SpecInt32Only), withInts(ArithMul, index, fixedField(sequence, FIELD(PyRange, step), SpecInt32Only)));
        if (shape == Shape::Str)
            return add(StringCharAt, modeOf(shape), sequence, index);
        for (Edge child : { Edge(sequence, KnownCellUse), Edge(index, Int32Use), storageOf(shape, sequence) })
            parser.addVarArgChild(child);
        return parser.addToGraph(Node::VarArg, GetByVal, modeOf(shape), OpInfo(type));
    }
    void unless(Node* condition, BasicBlock* otherwise, bool isInverted = false)
    {
        BasicBlock* block = newBlock();
        isInverted ? branch(condition, block, otherwise) : branch(condition, otherwise, block);
        enter(block);
    }
    Node* tupleToRecycle(Node* iterator, unsigned index)
    {
        Node* tuple = field(iterator, index, SpecPyTuple);
        add(CheckNotEmpty, tuple), add(Check, Edge(tuple, PyTupleUse));
        return require(intrinsic(I::IsUnique, 0, Edge(tuple, KnownCellUse)), BadCache), tuple;
    }
    Node* recycle(Node* tuple, const Nodes& items, const auto& counts)
    {
        for (unsigned i = 0; i < items.size(); ++i)
            counts(i) ? dying.append({ field(tuple, i + 1, SpecHeapTop) }) : void();
        add(PutInternalField, OpInfo(items.size() + 1), tuple, empty());
        for (unsigned i = 0; i < items.size(); ++i)
            add(PutInternalField, OpInfo(i + 1), tuple, retained(items[i]));
        return retained(tuple);
    }
    // For the iterators that only consist of fields.
    Node* stepInline(VirtualRegister reg, const Entry& entry, BasicBlock* done)
    {
        auto shapeAt = [&](unsigned i) { return static_cast<Shape>(entry.offset >> (i + 1) * 4 & 15); };
        Shape shape = shapeAt(0);
        auto iterator = [&] { return checkStructure(get(reg), entry.structureID.decode()), get(reg); };
        auto put = [&](Node* base, unsigned index, Node* value) { add(PutInternalField, OpInfo(index), base, value); };
        if (shape == Shape::RangeIterator) {
            unless(withInts(CompareGreater, field(iterator(), FIELD(PyRange, length), SpecInt32Only), number(0)), done, true);
            Node* self = iterator();
            Node* item = field(self, FIELD(PyRange, start), SpecInt32Only);
            Node* following = withInts(ArithAdd, item, field(self, FIELD(PyRange, step), SpecInt32Only));
            put(self, FIELD(PyRange, length), withInts(ArithAdd, field(self, FIELD(PyRange, length), SpecInt32Only), number(-1)));
            put(self, FIELD(PyRange, start), following);
            return item;
        }
        bool hasPosition = shape >= Shape::Enumerate;
        unsigned count = 1;
        while (shapeAt(count + 1) != Shape::Other)
            ++count;
        auto shapeOfSource = [&](unsigned i) { return hasPosition ? shapeAt(i + 1) : shape == Shape::TupleIterator ? shape : Shape::ListIterator; };
        auto position = [&] { return field(iterator(), !hasPosition, SpecInt32Only); };
        auto source = [&](unsigned i) {
            SpeculatedType type = std::array { SpecArray, SpecPyTuple, SpecString, SpecPyRange, SpecArray | SpecDerivedArray, SpecPyTuple | SpecObjectOther }[static_cast<int>(shapeOfSource(i)) - 1];
            Node* result = field(iterator(), hasPosition, shape == Shape::Zip ? SpecPyTuple : type);
            add(CheckNotEmpty, result);
            if (shape != Shape::Zip)
                return result;
            add(Check, Edge(result, PyTupleUse));
            require(withInts(CompareEq, fixedField(result, Py::lengthOfTuple, SpecInt32Only), number(count)), BadCache);
            return fixedField(result, i + 1, type);
        };
        for (unsigned i = 0; i < count; ++i) {
            Node* hasItem = withInts(CompareBelow, position(), lengthOf(shapeOfSource(i), source(i)));
            if (i && !hasExit(OutOfBounds)) {
                require(hasItem, OutOfBounds);
                continue;
            }
            BasicBlock* finish = newBlock();
            unless(hasItem, finish, true);
            BasicBlock* body = parser.m_currentBlock;
            enter(finish);
            if (i)
                add(PyTry, info({ F::step, 0 }), OpInfo(SpecHeapTop), iterator());
            else if (shape == Shape::ReversedList)
                require(withInts(CompareLess, position(), number(0)), BadCache);
            else {
                if (count > 1 || shape == Shape::ListIterator)
                    require(withInts(CompareGreaterEq, position(), number(0)), BadCache);
                Node *self = iterator(), *owner = shape == Shape::Zip ? field(self, 1, SpecPyTuple) : self;
                add(Check, Edge(owner, CellUse));
                Node* exhausted = field(owner, hasPosition, SpecHeapTop);
                put(self, !hasPosition, hasPosition ? withInts(ArithBitOr, position(), number(INT32_MIN)) : number(-1));
                if (!hasPosition || shapeOfSource(0) <= Shape::Tuple) {
                    put(owner, hasPosition, !hasPosition ? empty() : shapeOfSource(0) == Shape::List ? constant(runtime.spentList) : constant(runtime.emptyTuple));
                    release({ { exhausted } }, { }, true);
                }
            }
            parser.addJumpTo(done);
            parser.m_exitOK = true;
            continueIn(body);
        }
        Node* self = iterator();
        Node* index = position();
        Nodes items(count, [&](size_t i) { return itemAt(shapeOfSource(i), source(i), index, hasPosition ? SpecHeapTop : prediction()); });
        Node* following = withInts(ArithAdd, index, number(shape == Shape::ReversedList ? -1 : 1));
        Node* result = hasPosition ? tupleToRecycle(self, FIELD(PyEnumerate, lent)) : expect(items[0]);
        if (shape == Shape::Enumerate)
            items.insert(0, field(self, FIELD(PyEnumerate, count), SpecInt32Only)), put(self, FIELD(PyEnumerate, count), withInts(ArithAdd, items[0], number(1)));
        put(self, !hasPosition, following);
        return !hasPosition ? retained(result) : recycle(result, items, [&](unsigned i) { return i >= items.size() - count && shapeOfSource(i + count - items.size()) <= Shape::Tuple; });
    }
    bool parse(const OpPyForIter& bytecode)
    {
        using enum Py::IterationKind;
        auto& metadata = bytecode.metadata(codeBlock);
        Vector<Py::IterationKind, 4> kinds;
        for (auto kind : { Range, Tuple, List, Iterator }) {
            if ((metadata.m_seenKinds >> (static_cast<unsigned>(kind) * 8) & 1) || (kind == Iterator && hasExit(BadCache)))
                kinds.append(kind);
        }
        BasicBlock* done = blockThatJumpsTo(targetOf(bytecode));
        BasicBlock* next = newBlock();
        auto entries = profile(true);
        bool isAtomic = !entries.isEmpty() && !hasExit(PyFailure) && std::ranges::all_of(entries, [](auto& entry) { return (entry.offset >> 4 & 15) > static_cast<int>(Shape::Range); });
        Shape shape = entries.size() == 1 && !profile().isEmpty() && !hasExit(Overflow) && !hasExit(LoadFromHole) && !hasExit(BadIndexingType) && !hasExit(PyFailure) ? static_cast<Shape>(entries[0].offset >> 4 & 15) : isAtomic ? Shape::Atomic : Shape::Other;
        if (metadata.m_sawGenerator)
            unless(add(IsObject, get(bytecode.m_index)), done);
        if (kinds.isEmpty())
            add(ForceOSRExit), kinds.append(Iterator);
        bool seesOddLists = kinds.last() == Iterator && kinds.contains(List) && (hasExit(BadCache) || hasExit(LoadFromHole));
        if (seesOddLists || shape == Shape::List || hasExit(PyDrop))
            shape = Shape::Other;
        if (shape >= Shape::Items && (!bytecode.m_isUnpacked || entries[0].offset >> 20))
            shape = Shape::Atomic;
        for (auto kind : kinds) {
            BasicBlock* nextKind = kind == kinds.last() ? nullptr : newBlock();
            parser.m_exitOK = true;
            if (kind == List && seesOddLists)
                continue;
            if (JSType type = kind == Range ? PyRangeType : kind == List ? ArrayType : PyTupleType; nextKind)
                unless(add(IsCellWithType, OpInfo(JSTypeRange { type, type }), get(bytecode.m_iterator)), nextKind, true);
            Shape sequenceShape = kind == List ? Shape::List : kind == Tuple ? Shape::Tuple : shape;
            Node* step = nullptr;
            if (kind == Range) {
                add(Check, Edge(get(bytecode.m_iterator), PyRangeUse), Edge(get(bytecode.m_index), Int32Use));
                int expected = hasExit(BadConstantValue) || hasExit(BadType) ? 0 : metadata.m_lastStep;
                if (expected)
                    add(CheckIsConstant, OpInfo(graph.freeze(jsNumber(expected))), fixedField(get(bytecode.m_iterator), FIELD(PyRange, step), SpecInt32Only));
                Node* limit = fixedField(get(bytecode.m_iterator), expected ? FIELD(PyRange, stop) : FIELD(PyRange, end), SpecInt32Only);
                unless(add(expected > 0 ? CompareLess : expected ? CompareGreater : CompareEq, Edge(get(bytecode.m_index), Int32Use), Edge(limit, Int32Use)), done, expected);
                step = expected ? number(expected) : fixedField(get(bytecode.m_iterator), FIELD(PyRange, step), SpecInt32Only);
            } else if (kind != Iterator || shape == Shape::Str) {
                unless(withInts(CompareLess, get(bytecode.m_index), lengthOf(sequenceShape, get(bytecode.m_iterator))), done, true);
                step = number(1);
            }
            if (step) {
                parser.emitExitOK();
                Node* index = get(bytecode.m_index);
                Node* nextIndex = add(ArithAdd, OpInfo(Arith::CheckOverflow), Edge(index, Int32Use), Edge(step, Int32Use));
                parser.set(bytecode.m_dst, kind == Range ? index : retained(itemAt(sequenceShape, get(bytecode.m_iterator), index, prediction())));
                parser.set(bytecode.m_index, nextIndex);
            } else if (bool isDict = shape >= Shape::Keys && shape <= Shape::Items; !isDict && shape != Shape::Other && shape != Shape::Atomic)
                parser.set(bytecode.m_dst, stepInline(bytecode.m_iterator, entries[0], done));
            else {
                Operand item = newTmp();
                bool mayBeIndexed = shape == Shape::Other && (seesOddLists || hasExit(BadType) || std::ranges::any_of(entries, [](auto& entry) { return (entry.offset >> 4 & 15) - 1U < 4; }));
                if (isDict)
                    checkStructure(get(bytecode.m_iterator), entries[0].structureID.decode());
                else if (!mayBeIndexed)
                    add(Check, Edge(get(bytecode.m_index), OtherUse));
                else if (!metadata.m_sawGenerator)
                    add(Check, Edge(get(bytecode.m_index), NotCellUse));
                if (shape == Shape::Items)
                    tupleToRecycle(get(bytecode.m_iterator), FIELD(PyDictIterator, lent));
                Node* result = shape != Shape::Other ? add(PyTry, info({ isDict ? F::nextKey : F::step, 0 }), OpInfo(SpecHeapTop), Edge(get(bytecode.m_iterator), isDict ? KnownCellUse : UntypedUse))
                    : operation(mayBeIndexed ? F::forIterOfAny : F::forIter, SpecBytecodeTop, get(bytecode.m_iterator), get(bytecode.m_index));
                parser.set(item, result, ImmediateNakedSet);
                unless(shape != Shape::Other ? isSame(result, runtime.dictSymbol) : add(IsEmpty, result), done);
                result = shape == Shape::Values || shape == Shape::Items ? intrinsic(I::LastValue, 0, Edge(get(bytecode.m_iterator))) : parser.get(item);
                if (shape == Shape::Items)
                    result = recycle(field(get(bytecode.m_iterator), FIELD(PyDictIterator, lent), SpecPyTuple), { parser.get(item), result }, [](unsigned) { return true; });
                else if (result = add(IdentityWithProfile, OpInfo(parser.getPredictionWithoutOSRExit() ?: SpecHeapTop), result); isDict)
                    retained(result);
                parser.set(bytecode.m_dst, result);
                if (mayBeIndexed)
                    parser.set(bytecode.m_index, operation(F::nextIndex, SpecInt32Only | SpecOther, get(bytecode.m_iterator), get(bytecode.m_index)));
            }
            release(std::exchange(dying, { }));
            finishAndJumpTo(next, parser.nextOpcodeIndex());
            if (nextKind)
                enter(nextKind);
        }
        continueIn(next);
        return true;
    }

    // Attributes

    Vector<Entry, 4> profile(bool ignoresExits = false)
    {
        PyAttributeCache* cache = nullptr;
        if (ConcurrentJSLocker locker(codeBlock->m_lock); auto* sites = codeBlock->pythonSites())
            cache = sites->get(parser.m_currentIndex.offset());
        return cache && (ignoresExits || (!hasExit(BadType) && !hasExit(BadExecutable))) ? entriesOf(*cache, ignoresExits) : Vector<Entry, 4> { };
    }
    Vector<Entry, 4> entriesOf(PyAttributeCache& cache, bool ignoresExits = false)
    {
        ConcurrentJSLocker locker(codeBlock->m_lock);
        Vector<Entry, 4> result;
        if ((cache.moreAndFlags & PyAttributeCache::TookSlowPath) || (!ignoresExits && (hasExit(BadCache) || hasExit(BadConstantValue) || hasExit(TDZFailure))))
            return result;
        if (cache.first.structureID)
            result.append(cache.first);
        for (Entry* entry = cache.more(); entry && entry->structureID; ++entry)
            result.append(*entry);
        auto isVouchedFor = [&](auto& entry) { return !Cell::ownCellOf(entry.structureID.decode()) || watch(Cell::ownCellOf(entry.structureID.decode())); };
        return std::ranges::all_of(result, isVouchedFor) ? result : Vector<Entry, 4> { };
    }
    static Cell* cellOfKind(const Entry& entry, Cell::Kind kind) { return !entry.offset && entry.cell->classInfo() == Cell::info() && static_cast<Cell*>(entry.cell)->kind == kind ? static_cast<Cell*>(entry.cell) : nullptr; }
    JSValue inheritedConstant(Cell* cell, UniquedStringImpl* name)
    {
        unsigned attributes;
        JSObject* holder = TRY(cell->target->getObject());
        PropertyOffset offset = holder->structure()->getConcurrently(name, attributes);
        auto condition = TRY(isValidOffset(offset)) ? ObjectPropertyCondition::presenceWithoutBarrier(holder, name, offset, attributes).attemptToMakeEquivalenceWithoutBarrier() : ObjectPropertyCondition();
        JSValue value = TRY(graph.watchCondition(condition)) ? condition.requiredValue() : JSValue();
        return (cell->flavor & Cell::IsMethod ? Py::hasJSType(value, JSFunctionType) : !value.isObject()) ? value : JSValue();
    }
    Py::PyType* typeOfNextSuper()
    {
        auto entries = entriesOf(codeBlock->instructions().at(parser.nextOpcodeIndex())->as<OpPyGetSuper>().metadata(codeBlock).m_cache);
        return entries.isEmpty() || hasExit(BadType) ? nullptr : static_cast<Cell*>(entries[0].cell)->after.get();
    }
    static PropertyOffset propertyAt(const Entry& entry)
    {
        int index = (entry.offset & ~1) / static_cast<int>(sizeof(JSValue));
        JSType type = entry.structureID.decode()->typeInfo().type();
        return index < 0 ? firstOutOfLineOffset - index - 2 : type == PyInstanceType || type == FinalObjectType ? index - 2 : invalidOffset;
    }
    unsigned identifierOf(VirtualRegister name) { return graph.identifiers().ensure(static_cast<UniquedStringImpl*>(asString(codeBlock->getConstant(name))->getValueImpl())); }
    // The name may stand for another key.
    bool isProperty(Structure* structure, VirtualRegister name, PropertyOffset offset) { return offset != invalidOffset && structure->getConcurrently(graph.identifiers()[identifierOf(name)]) == offset; }

    Node* tryToGet(Node* base, VirtualRegister name, std::span<const Entry> entries, SpeculatedType type, Node* after = nullptr)
    {
        struct Case {
            StructureSet structures;
            Entry entry;
            JSValue value;
            bool isProperty;
        };
        Vector<Case, 4> cases;
        for (auto entry : entries) {
            Structure* structure = entry.structureID.decode();
            auto* cell = static_cast<Cell*>(entry.cell);
            bool isGlobal = !entry.offset && cell->classInfo() != Cell::info();
            TRY(isGlobal ? watch(Cell::ownCellOf(structure)) : watch(cell));
            JSValue inherited = cellOfKind(entry, Cell::Inherited) ? inheritedConstant(cell, graph.identifiers()[identifierOf(name)]) : JSValue();
            if (cellOfKind(entry, Cell::Property))
                entry.offset = offsetRelativeToBase(cell->offset), mustNeedNoBinding |= !(cell->flavor & Cell::IsMethod);
            TRY(entry.offset || inherited || (cell->value && (!after || constantAs<Py::PyType>(after) == cell->after.get())));
            Case added { structure, entry, entry.offset || inherited ? inherited : isGlobal ? constantIn(static_cast<Py::GlobalCell*>(entry.cell)) : constantIn(cell), entry.offset && !(entry.offset & 1) && isProperty(structure, name, propertyAt(entry)) };
            TRY(added.isProperty || !entry.offset || (entry.offset & 1) || propertyAt(entry) == invalidOffset);
            auto same = std::ranges::find_if(cases, [&](auto& old) { return old.entry.offset == entry.offset && old.value == added.value && old.isProperty == added.isProperty && (entry.offset || old.value); });
            same == cases.end() ? cases.append(added) : void(same->structures.add(structure));
        }
        if (cases.size() > 1) {
            TRY(graph.m_plan.isFTL() && std::ranges::all_of(cases, [](auto& item) { return item.value || item.isProperty; }));
            auto* data = graph.m_multiGetByOffsetData.add();
            data->identifierNumber = identifierOf(name);
            for (auto& item : cases)
                data->cases.append({ *graph.addStructureSet(item.structures), item.value ? GetByOffsetMethod::constant(constant(item.value)->constant()) : GetByOffsetMethod::load(propertyAt(item.entry)) });
            return add(MultiGetByOffset, OpInfo(data), OpInfo(type), base);
        }
        TRY(!cases.isEmpty());
        auto& [structures, entry, value, isProperty] = cases[0];
        checkStructure(base, structures);
        if (isProperty) {
            value = base->isConstant() ? graph.tryGetConstantProperty(base->asJSValue(), *graph.addStructureSet(structures), propertyAt(entry)) : JSValue();
            return value ? constant(value) : parser.handleGetByOffset(type, base, identifierOf(name), propertyAt(entry));
        }
        if (!entry.offset)
            return value ? constant(value) : load(entry.cell, static_cast<Cell*>(entry.cell)->value, type);
        if (entry.offset & 1) {
            require(add(CompareLess, Edge(number(~entry.offset / 2), Int32Use), Edge(fixedField(base, Py::lengthOfTuple, SpecInt32Only), Int32Use)), BadCache);
            return fixedField(base, ~entry.offset / 2 + 1, type);
        }
        Node* result = field(base, entry.offset / sizeof(JSValue) - 2, type);
        add(CheckNotEmpty, result);
        return result;
    }
    Node* putProperty(Node* base, VirtualRegister name, Node* value, std::span<const Entry> entries, const auto& offsetOf)
    {
        StructureSet structures;
        for (auto& entry : entries)
            TRY(offsetOf(entry) != invalidOffset && offsetOf(entry) == offsetOf(entries[0])), structures.add(entry.structureID.decode());
        checkStructure(base, structures), intrinsic(I::Lend, 0, Edge(value));
        return parser.handlePutByOffset(base, identifierOf(name), offsetOf(entries[0]), value);
    }
    Node* tryToUseProperty(Node* base, VirtualRegister key, Node* value)
    {
        auto entries = profile();
        TRY(key.isConstant() && !entries.isEmpty() && std::ranges::all_of(entries, [](auto& entry) { return (entry.offset & 15) == Py::ItemInProperty; }));
        if (value)
            return putProperty(base, key, expect(value), entries, [](auto& entry) { return entry.offset >> 4; });
        for (auto& entry : entries)
            entry.offset = offsetRelativeToBase(entry.offset >> 4);
        return tryToGet(base, key, entries, prediction());
    }
    Node* dictOf(Node* base, std::span<const Entry> entries, JSValue* fallback = nullptr)
    {
        TRY(entries.size() == 1 && !entries[0].offset && !hasExit(BadType));
        auto* cell = static_cast<Cell*>(entries[0].cell);
        TRY(cell->classInfo() == Cell::info() && cell->kind == Cell::InDict && watch(cell));
        auto* inType = Py::as<Cell>(cell->target);
        TRY(!fallback || (watch(inType) && (inType->kind == Cell::Missing || (*fallback = constantIn(inType)))));
        PropertyOffset offset = entries[0].structureID.decode()->getConcurrently(&runtime.dictSymbol->uid());
        checkStructure(base, entries[0].structureID.decode());
        return parser.handleGetByOffset(SpecPyDict, base, graph.identifiers().ensure(&runtime.dictSymbol->uid()), offset);
    }
    bool parseGet(const auto& bytecode, F withCache, F megamorphic, Node* after = nullptr)
    {
        SpeculatedType type = prediction();
        Node* base = get(bytecode.m_base);
        auto& cache = bytecode.metadata(codeBlock).m_cache;
        auto entries = entriesOf(cache);
        if (auto called = after ? std::nullopt : tryToCallAccessor(bytecode.m_dst, entries, base, get(bytecode.m_name), nullptr, type))
            return setUnlessInlined(bytecode.m_dst, *called);
        JSValue fallback;
        Node* dict = dictOf(base, entries, &fallback);
        Node* result = dict ? add(PyTry, info({ F::dictGet, BadCache }), OpInfo(type), Edge(dict, PyDictUse), Edge(get(bytecode.m_name)), Edge(fallback ? constant(fallback) : empty())) : tryToGet(base, bytecode.m_name, entries, type, after);
        if (result && mustNeedNoBinding)
            intrinsic(I::CheckFlags, OverridesGetCallData, Edge(expect(result)));
        if (result)
            retained(result);
        else if (cache.moreAndFlags & PyAttributeCache::IsMegamorphic)
            result = after ? operation(megamorphic, type, after, base, get(bytecode.m_name)) : operation(megamorphic, type, base, get(bytecode.m_name));
        parser.set(bytecode.m_dst, result ?: operation({ withCache, &cache }, type, base, empty(), after ?: empty()));
        return true;
    }
    bool parse(const OpPyGetAttr& bytecode) { return parseGet(bytecode, F::getAttrAtSite, F::cachedGetAttr); }
    bool parse(const OpPyGetMethod& bytecode) { return parseGet(bytecode, F::getMethodAtSite, F::cachedLoadMethod); }
    bool parse(const OpPyGetSuper& bytecode) { return parseGet(bytecode, F::getSuperAtSite, bytecode.m_isMethod ? F::superMethod : F::superAttribute, get(bytecode.m_type)); }

    bool tryToPut(Node* base, VirtualRegister name, Node* value, std::span<const Entry> entries)
    {
        TRY(!entries.empty());
        if (Node* dict = dictOf(base, entries)) {
            Node* old = add(PyTry, info({ F::dictReplace, BadCache }), OpInfo(SpecHeapTop), Edge(dict, PyDictUse), Edge(get(name)), Edge(value));
            return retained(value), release({ { old } });
        }
        if (cellOfKind(entries[0], Cell::Property))
            return putProperty(base, name, value, entries, [&](auto& entry) { return watch(cellOfKind(entry, Cell::Property)) ? static_cast<Cell*>(entry.cell)->offset : invalidOffset; });
        CacheableIdentifier identifier = CacheableIdentifier::createFromCell(codeBlock->getConstant(name).asCell());
        std::optional<PutByStatus> status;
        for (auto& entry : entries) {
            Structure* structure = entry.structureID.decode();
            TRY(entry.offset && watch(Cell::ownCellOf(structure)));
            PropertyOffset offset = propertyAt(entry);
            if (offset == invalidOffset && entries.size() == 1)
                return checkStructure(base, structure), replace(base, entry.offset / sizeof(JSValue) - 2, value, false);
            TRY(isProperty(entry.newStructureID ? entry.newStructureID.decode() : structure, name, offset));
            auto variant = entry.newStructureID ? PutByVariant::transition(identifier, structure, entry.newStructureID.decode(), { }, offset) : PutByVariant::replace(identifier, structure, offset, false);
            TRY(status ? status->appendVariant(variant) : !!(status = variant));
        }
        TRY(status->numVariants() == 1 || (graph.m_plan.isFTL() && status->numVariants() <= Options::maxPolymorphicAccessInliningListSize()));
        auto adds = [](auto& variant) { return variant.kind() == PutByVariant::Transition && variant.oldStructure().size() == 1; };
        if (auto& first = status->at(0); std::ranges::all_of(status->variants(), adds)) { }
        else if (status->numVariants() == 1)
            checkStructure(base, first.oldStructure()), dying.append({ parser.handleGetByOffset(SpecBytecodeTop, base, identifierOf(name), first.offset()), 0, true });
        else {
            auto* data = graph.m_multiGetByOffsetData.add();
            data->identifierNumber = identifierOf(name);
            for (auto& variant : status->variants())
                data->cases.append({ *graph.addStructureSet(variant.oldStructure()), adds(variant) ? GetByOffsetMethod::constant(none()->constant()) : GetByOffsetMethod::load(variant.offset()) });
            dying.append({ add(MultiGetByOffset, OpInfo(data), OpInfo(SpecBytecodeTop), base), 0, true });
        }
        parser.handlePutById(base, identifier, identifierOf(name), value, *status, true, parser.nextOpcodeIndex(), ECMAMode::strict());
        return retained(value), release(WTF::move(dying));
    }
    bool parse(const OpPyPutAttr& bytecode)
    {
        Node* base = get(bytecode.m_base);
        Node* value = expect(get(bytecode.m_value));
        auto& cache = bytecode.metadata(codeBlock).m_cache;
        auto entries = entriesOf(cache);
        if (Operand tmp = entries.isEmpty() || entries[0].offset ? Operand() : newTmp(); auto called = tryToCallAccessor(tmp, entries, base, nullptr, value, SpecOther))
            return release({ { *called ?: parser.get(tmp) } });
        if (!tryToPut(base, bytecode.m_name, value, entries))
            cache.moreAndFlags & PyAttributeCache::IsMegamorphic ? operation(F::cachedSetAttr, SpecOther, base, get(bytecode.m_name), value) : operation({ F::putAttrAtSite, &cache }, SpecOther, base, value, empty());
        return true;
    }

    // Calls

    Node* callType(Py::PyType* type, std::span<Node* const> arguments, SpeculatedType prediction)
    {
        auto& types = runtime.types;
        if (type == types.range && arguments.size() - 1 < 3)
            return operation(F::newRange, SpecPyRange, arguments.size() > 1 ? arguments[0] : number(0), arguments[arguments.size() > 1], arguments.size() > 2 ? arguments[2] : number(1));
        if (type == runtime.typeIfMade(Py::enumerate_spec) && arguments.size() - 1 < 2)
            return operation(F::newEnumerate, prediction, arguments[0], arguments.size() > 1 ? arguments[1] : number(0));
        if (type == runtime.typeIfMade(Py::zip_spec) && arguments.size() - 2 < 2)
            return operation(F::newZip, prediction, arguments[0], arguments[1], arguments.size() > 2 ? arguments[2] : empty());
        TRY(arguments.size() == 1);
        for (auto [candidate, function] : { std::pair { types.int_, F::toInt }, { types.float_, F::toFloat }, { types.str, F::strObject }, { types.bool_, F::toBool }, { types.type, F::shownTypeOf }, { types.list, F::toList }, { types.tuple, F::toTuple },
            { runtime.typeIfMade(Py::reversed_spec), F::newReversed } }) {
            if (type == candidate)
                return operation(function, prediction, arguments[0]);
        }
        return nullptr;
    }
    Node* callNative(Py::PyBuiltin* callee, Node* thisValue, std::span<Node* const> arguments, Py::PyTuple* keywords, SpeculatedType prediction)
    {
        auto& def = *TRY(callee->def);
        TRY(def.convention == Py::MethodDef::Generic || (!keywords && (def.convention == Py::MethodDef::Positional || std::ssize(arguments) == def.convention - Py::MethodDef::NoArguments)));

        if (auto* type = def.id == Py::nativeID("__new__") && !keywords && !arguments.empty() ? constantAs<Py::PyType>(arguments[0]) : nullptr; type && watch(type->ownCell) && watch(type->newCell) && !type->tp_finalize && !type->native && !type->has(Py::IsAbstract) && type->structureIfMade) {
            if (callee->self == runtime.types.object && arguments.size() == 1 && type->layout.classInfo == Py::PyInstance::info())
                return add(NewObject, OpInfo(graph.registerStructure(type->structureIfMade)));
            if (callee->self == runtime.types.tuple && arguments.size() == 2 && type->layout.classInfo == Py::PyTuple::info())
                return operation(F::newDerivedTuple, prediction, arguments[0], arguments[1]);
        }
        bool isMethod = callee->executable() != runtime.builtinExecutable;
        TRY(!isMethod || Py::takesThis(callee));
        Nodes children { isMethod ? thisValue : constant(callee->self), keywords ? constant(keywords) : empty() };
        children.append(arguments);

        return varargs({ F::callNative, &def }, prediction, children);
    }
    struct Binding {
        Nodes parameters; // After `this`, without those that collect what is left.
        Nodes positional, named, unowned;
        int32_t owned;
    };
    std::optional<Binding> bind(Py::PyCallee* callee, Py::Form calleeForm, std::span<Node* const> arguments, Py::PyTuple* keywords, Py::Ownership ownership)
    {
        Py::PyCode* code = callee->linked->code;
        Py::PyTuple* defaults = callee->function->defaults;
        int shift = calleeForm != Py::Form::Plain, given = arguments.size() - (keywords ? keywords->size() : 0), total = code->argCount + code->keywordOnlyCount;
        TRY(code->argCount >= shift && (given + shift <= code->argCount || (code->flags & Py::CO_VARARGS)) && arguments.size() <= 16 && code->parameterCount() <= ownership.numberOfArgumentBits);
        Binding result { Nodes(FillWith { }, total - shift, nullptr), { }, { }, { }, (ownership.bits & ownership.upToArgument(0)) | (ownership.upToArgument(code->parameterCount() - shift) ^ ownership.upToArgument(total - shift)) };
        for (int i = 0; i < std::ssize(arguments); ++i) {
            int j = i + shift < code->argCount ? i + shift : total;
            if (JSValue keyword = i < given ? JSValue() : keywords->at(i - given)) {
                TRY(keyword.isString() && !asString(keyword)->isRope());
                for (j = code->positionalOnlyCount; j < total && !WTF::equal(asString(keyword)->getValueImpl(), TRY(Py::asStr(code->localNames->at(j))->tryGetValueImpl()));)
                    ++j;
                TRY(j < total ? j >= shift && !result.parameters[j - shift] : code->flags & Py::CO_VARKEYWORDS);
            }
            if (j < total)
                result.parameters[j - shift] = arguments[i], result.owned |= ownership.hasArgument(i) ? ownership.bitOfArgument(j - shift) : 0;
            else if (i < given ? result.positional.append(arguments[i]) : result.named.appendList({ constant(keywords->at(i - given)), arguments[i] }); !ownership.hasArgument(i))
                result.unowned.append(arguments[i]);
        }
        for (int i = shift, required = code->argCount - (defaults ? defaults->size() : 0); i < total; ++i) {
            if (!result.parameters[i - shift] && TRY(i >= required && i < code->argCount))
                result.unowned.append(result.parameters[i - shift] = constant(defaults->at(i - required))), result.owned |= ownership.bitOfArgument(i - shift);
        }
        return result;
    }
    // In a frame below those of the bytecode. An inlined function stores the result, which is otherwise returned. A special call borrows its arguments.
    std::optional<Node*> call(Operand result, JSCell* function, Node* thisValue, std::span<Node* const> given, Py::PyTuple* keywords, SpeculatedType prediction, Py::Ending ending = { }, std::optional<Py::Ownership> unlessSpecial = { }, Node* method = nullptr, bool isSubstitute = false)
    {
        StackCheck::Scope stackChecker(graph.m_stackChecker);
        auto* callee = static_cast<Py::PyCallee*>(function);
        ExecutableBase* executable = callee->executable();
        TRY(stackChecker.isSafeToRecurse() && !executable->isHostFunction() && Py::canRelyOnCodeOf(graph, executable) && callee->executable() == executable);
        Py::Form calleeForm = callee->linked->formOf(executable);
        TRY(calleeForm == Py::Form::Plain || calleeForm == Py::Form::Method || calleeForm == Py::Form::Construct);
        Py::PyCode* code = callee->linked->code;
        Binding binding = TRY(bind(callee, calleeForm, given, keywords, unlessSpecial.value_or(Py::Ownership { Py::Ownership::Callee })));
        if (method)
            require(intrinsic(I::IsSpecial, Py::Life::isSpecial, Edge(method, KnownCellUse)), BadExecutable, false), binding.unowned.append(thisValue);
        if (method || !unlessSpecial)
            binding.unowned.append(constant(callee));
        hold(!unlessSpecial);
        int count = 2 + code->parameterCount() - (calleeForm != Py::Form::Plain) + 2 * !code->hasSimpleParameters(), index = 0;
        int offset = -roundUpToMultipleOf(stackAlignmentRegisters(), codeBlock->numCalleeLocals() + count + CallFrame::headerSizeInRegisters);
        parser.ensureLocals(parser.m_inlineStackTop->remapOperand(VirtualRegister(offset)).toLocal());
        Node* ownership = number(binding.owned);
        parser.emitExitOK();
        std::ranges::for_each(binding.unowned, [&](Node* value) { expect(value); });
        auto pass = [&](Node* value) { return parser.set(virtualRegisterForArgumentIncludingThis(index++, offset), value, ImmediateNakedSet)->variableAccessData(); };
        auto passUnchecked = [&](Node* value) {
            auto* variable = pass(value);
            variable->mergeShouldNeverUnbox(true), variable->mergeStructureCheckHoistingFailed(true), variable->mergeCheckArrayHoistingFailed(true);
        };
        pass(thisValue), pass(ownership), std::ranges::for_each(binding.parameters, pass);
        std::ranges::for_each(binding.unowned, [&](Node* value) { retained(value); });
        if (method)
            release({ method }, Py::Counting::IsHarmless);
        if (code->flags & Py::CO_VARARGS)
            passUnchecked(newTuple(binding.positional));
        if (code->flags & Py::CO_VARKEYWORDS)
            passUnchecked(binding.named.isEmpty() ? newDict() : varargs({ F::collectKeywords, 0 }, SpecPyDict, binding.named, PyTryVarargs));
        while (index < count)
            passUnchecked(empty());
        SetForScope isBound(parser.m_pythonArgumentsAreBound, true);
        SetForScope currentEnding(parser.m_pythonEnding, ending);
        SetForScope currentOwnership(parser.m_pythonOwnership, binding.owned);
        unsigned balance = parser.getInliningBalance(CallLinkStatus(CallVariant(callee)), CodeSpecializationKind::CodeForCall);
        if (parser.handleCallVariant(constant(callee), result, CallVariant(callee), offset, virtualRegisterForArgumentIncludingThis(0, offset), count, parser.nextOpcodeIndex(), Call, unlessSpecial ? InlineCallFrame::Call : isSubstitute ? InlineCallFrame::ProxyObjectLoadCall : InlineCallFrame::GetterCall, prediction, nullptr, balance, nullptr, false) != CallOptimizationResult::DidNothing)
            return nullptr;
        Node* value = parser.addCallWithoutSettingResult(Call, OpInfo(), constant(callee), count, offset, OpInfo(prediction));
        value->convertToDirectCall(graph.freeze(executable));
        return value;
    }
    bool setUnlessInlined(Operand result, Node* value)
    {
        if (value && result.isValid())
            parser.set(result, value);
        return true;
    }
    // What all the entries lead to, if that is the same.
    JSCell* commonTarget(Node* base, std::span<const Entry> entries, const auto& targetOf, StructureSet&& structures = { })
    {
        JSValue result;
        for (auto& entry : entries) {
            auto* cell = static_cast<Cell*>(entry.cell);
            TRY(entry.offset == entries[0].offset && cell->classInfo() == Cell::info() && watch(cell));
            JSValue target = TRY(targetOf(cell));
            TRY((std::exchange(result, target) ?: target) == target && target.isObject());
            structures.add(entry.structureID.decode());
        }
        if (base)
            checkStructure(base, structures);
        return result.asCell();
    }
    JSCell* commonMethod(Node* base, std::span<const Entry> entries, StructureSet&& structures = { }) { return commonTarget(base, entries, [&](Cell* cell) { return constantIn(cell); }, WTF::move(structures)); }
    std::optional<Node*> tryToCallAccessor(Operand result, std::span<const Entry> entries, Node* base, Node* name, Node* value, SpeculatedType type)
    {
        TRY(!entries.empty() && !entries[0].offset);
        JSCell* accessor = TRY(commonTarget(base, entries, [&](Cell* cell) {
            value = cell->kind == Cell::Hook ? name : value;
            return cell->kind == Cell::Accessor || cell->kind == Cell::Hook ? cell->target.get() : JSValue();
        }));
        return call(result, accessor, base, { &value, !!value }, nullptr, type);
    }
    std::optional<Node*> tryToCallSpecial(Operand result, F function, Node* a, Node* b, Node* c = nullptr)
    {
        auto entries = profile();
        TRY(!entries.isEmpty() && (entries[0].offset <= Py::ReflectedMethod || (entries[0].offset & 15) == Py::InheritedMethod));
        bool isReflected = entries[0].offset == Py::ReflectedMethod;
        SpeculatedType type = result.isTmp() && function != F::length ? SpecBoolean : function == F::setItem ? SpecOther : prediction();
        if (StructureSet structures; entries[0].offset > Py::ReflectedMethod) {
            TRY(constantAs<Py::PyBuiltin>(constant(TRY(commonMethod(nullptr, entries, WTF::move(structures))))));
            return operation({ function, std::bit_cast<uint64_t>(graph.addStructureSet(structures)) | static_cast<uint64_t>(entries[0].offset >> 4) << 48 }, c ? SpecBytecodeTop : type, a, b, c ? expect(c) : c);
        }
        JSCell* method = TRY(commonMethod(isReflected ? b : a, entries));
        if (function == F::loadSpecial)
            return retained(constant(method));
        if (isReflected)
            add(Check, Edge(a, NumberUse));
        else if (function <= F::testGE && function != F::getItem && !std::ranges::all_of(entries, [](auto& entry) { return Py::PyType::of(entry.structureID.decode())->hasNoSubclasses; }))
            add(PyTry, info({ F::goesFirst, BadCache }), OpInfo(SpecOther), a, b);
        Py::Ending ending = Py::endingOf(function, static_cast<Cell*>(entries[0].cell)->name);
        Node* arguments[] = { isReflected ? a : b, c };
        Node* value = TRY(call(result, method, isReflected ? b : a, std::span(arguments).first(!isEmpty(b) + !!c), nullptr, ending > Py::Ending::ImplementedBySubstitute ? SpecHeapTop : type, ending, { }, nullptr, isOfSubstitute(function, ending)));
        return value && ending != Py::Ending::None ? varargs({ F::conclude, static_cast<int>(function) << 1 | isOfSubstitute(function, ending) }, type, std::array { value, a, b }) : value;
    }
    Node* endAndKeepOperands(Py::Ending ending, Node* result)
    {
        result = end(ending, result);
        auto& caller = *parser.m_inlineStackTop->m_caller;
        computeUsesForBytecodeIndex(caller.m_profiledBlock, caller.m_profiledBlock->instructions().at(parser.inlineCallFrame()->directCaller.bytecodeIndex()).ptr(), noCheckpoints, [&](VirtualRegister reg) {
            if (reg.isLocal() && static_cast<unsigned>(reg.toLocal()) >= caller.m_profiledBlock->numVars())
                add(Phantom, parser.getDirect(caller.remapOperand(reg)));
        });
        return result;
    }
    Node* end(Py::Ending ending, Node* result)
    {
        switch (ending) {
        case Py::Ending::None:
            return result;
        case Py::Ending::Implemented: case Py::Ending::ImplementedBySubstitute:
            require(isSame(result, runtime.notImplemented), PyFailure, false);
            return result;
        case Py::Ending::Iterator: case Py::Ending::Instance:
            add(PyTry, info({ ending == Py::Ending::Iterator ? F::isIterator : F::needsNoInitialization, 0 }), OpInfo(SpecOther), result);
            return result;
        case Py::Ending::Length: case Py::Ending::NonZeroLength:
            require(add(CompareLess, Edge(result, Int32Use), Edge(number(0), Int32Use)), PyFailure, false);
            return ending == Py::Ending::Length ? result : add(CompareGreater, Edge(result, Int32Use), Edge(number(0), Int32Use));
        default:
            add(Check, Edge(result, BooleanUse));
            return isSame(result, jsBoolean(ending == Py::Ending::Boolean));
        }
    }
    // What has been called has only borrowed them.
    bool releaseOperands(const OpCall& bytecode, Py::Ownership ownership, Node* result)
    {
        for (int i = bytecode.m_argc; i--;) {
            if (i > 1 ? ownership.hasArgument(i - 2) : ownership.bits & (i ? ownership.This : ownership.Callee))
                dying.append({ get(i ? virtualRegisterForArgumentIncludingThis(i > 1 ? i : 0, -static_cast<int>(bytecode.m_argv)) : bytecode.m_callee) });
        }
        parser.set(bytecode.m_dst, result);
        return release(WTF::move(dying), bytecode.m_dst);
    }
    bool tryToCall(const OpCall& bytecode, Node* target, JSCell* function, Py::Ownership ownership, SpeculatedType type)
    {
        int count = bytecode.m_argc, offset = -static_cast<int>(bytecode.m_argv);
        Nodes values(count, [&](size_t i) { return get(virtualRegisterForArgumentIncludingThis(i, offset)); });
        Py::PyTuple* keywords = isEmpty(values.last()) ? TRY(constantAs<Py::PyTuple>(values[count - 2])) : nullptr;
        auto arguments = values.span().subspan(2, count - 2 - 2 * !!keywords);
        Node* thisValue = values[0];
        auto entries = profile();
        switch (entries.isEmpty() || (function && target->isCellConstant() && target->asCell() == function) ? Py::SpecialMethod : entries[0].offset) {
        case Py::CallableInstance:
            function = TRY(commonMethod(thisValue = target, entries));
            TRY(function->type() == PyCallableType && function->classInfo() != Py::PyMethod::info());
            break;
        case Py::BoundMethod:
            checkStructure(target, entries[0].structureID.decode());
            require(isSame(field(target, FIELD(PyMethod, form), SpecPyCallable), function = entries[0].cell), BadExecutable);
            thisValue = fixedField(target, FIELD(PyMethod, self), SpecPyInstance);
            break;
        case Py::BoundBuiltin:
            checkStructure(target, entries[0].structureID.decode());
            require(intrinsic(I::HasDefinition, std::bit_cast<uintptr_t>(Py::as<Py::PyBuiltin>(function = entries[0].cell)->def), Edge(target, KnownCellUse)), BadExecutable);
            require(isSame(add(GetExecutable, target), runtime.builtinExecutable), BadExecutable);
            thisValue = fixedField(target, FIELD(PyBuiltin, self), predictionForInstanceOf(Py::as<Py::PyDescriptor>(Py::as<Py::PyBuiltin>(function)->self)->owner));
            break;
        default:
            add(CheckIsConstant, OpInfo(graph.freeze(TRY(function))), target);
        }
        if (function->classInfo() == Py::PyMethod::info()) {
            thisValue = constant(static_cast<Py::PyMethod*>(function)->self);
            function = TRY(static_cast<Py::PyMethod*>(function)->form.get());
        }
        auto* executable = dynamicDowncast<FunctionExecutable>(static_cast<JSFunction*>(function)->executable());
        CodeBlock* callee = executable ? executable->baselineCodeBlockFor(CodeSpecializationKind::CodeForCall) : nullptr;
        TRY(!callee || thisValue != values[0] || keywords || callee->unlinkedCodeBlock()->pythonArgumentCountIncludingThis() != values.size());
        bool isInstance = thisValue == target && target != values[0], isMethod = !isInstance && thisValue != values[0], ownsMethod = isMethod && (ownership.bits & ownership.Callee);
        if (auto called = isInstance ? std::nullopt : call(bytecode.m_dst, function, thisValue, arguments, keywords, type, { }, { { isMethod ? (ownership.bits & ~ownership.This) | ownsMethod * ownership.This : ownership.bits } }, ownsMethod ? target : nullptr))
            return setUnlessInlined(bytecode.m_dst, *called);
        for (int i = !(ownership.bits & ownership.This); i < count; ++i)
            (i < 2 || ownership.hasArgument(i - 2)) && expect(values[i]);
        Operand tmp;
        auto finish = [&](Node* value) { return releaseOperands(bytecode, ownership, value ?: parser.get(tmp)); };
        if (auto called = isInstance ? call(tmp = newTmp(), function, thisValue, arguments, keywords, type) : std::nullopt)
            return finish(*called);
        if (Cell* cell = function->classInfo() == Py::PyType::info() ? static_cast<Py::PyType*>(function)->newCell.get() : nullptr; auto* maker = watch(cell) ? constantAs<Py::PyFunction>(constant(constantIn(cell))) : nullptr) {
            values[1] = constant(function);
            Nodes children { TRY(call(tmp = newTmp(), maker, none(), values.span().subspan(1, arguments.size() + 1), keywords, type, Py::Ending::Instance)), keywords ? constant(keywords) : empty() };
            children.append(arguments);
            return finish(children[0] ? varargs({ F::initialize, function }, type, children) : nullptr);
        }
        auto* builtin = function->classInfo() == Py::PyBuiltin::info() ? static_cast<Py::PyBuiltin*>(function) : nullptr;
        if (auto called = builtin && builtin->def && builtin->def->id == Py::nativeID("builtins.len") && count == 3 && !entries.isEmpty() ? tryToCallSpecial(tmp = newTmp(), F::length, arguments[0], empty()) : std::nullopt)
            return finish(*called);
        Node* value = TRY(builtin ? callNative(builtin, thisValue, arguments, keywords, type) : function->classInfo() == Py::PyType::info() && !keywords ? callType(static_cast<Py::PyType*>(function), arguments, type) : nullptr);
        parser.emitArgumentPhantoms(offset, count);
        return finish(value);
    }
    SpeculatedType predictionForInstanceOf(Py::PyType* type) { return type == runtime.types.list ? SpecArray : type == runtime.types.str ? SpecString : type->structureIfMade ? speculationFromStructure(type->structureIfMade) : SpecHeapTop; }
    bool parse(const OpCall& bytecode)
    {
        Node* target = get(bytecode.m_callee);
        int offset = -static_cast<int>(bytecode.m_argv);
        auto& top = *parser.m_inlineStackTop;
        CallLinkStatus status = CallLinkStatus::computeFor(top.m_profiledBlock, parser.currentCodeOrigin(), top.m_baselineMap, parser.m_icContextStack);
        SpeculatedType type = prediction();
        JSFunction* function = target->isCellConstant() ? CallVariant(target->asCell()).function() : nullptr;
        if (!function && status.size() == 1 && !status.couldTakeSlowPath() && !hasExit(BadConstantValue) && !hasExit(BadType))
            function = status[0].function();
        bool resumes = Py::TemporaryMap::at(codeBlock, parser.m_currentIndex).has(Py::TemporaryMap::Resumes);
        SetForScope ownership(parser.m_pythonOwnership, resumes ? 0 : get(virtualRegisterForArgumentIncludingThis(1, offset))->asInt32());
        if (!resumes && (!function || function->structure()->typeInfo().isPythonObject()) && tryToCall(bytecode, target, function, { parser.m_pythonOwnership }, type))
            return true;
        hold(false);
        SetForScope isBound(parser.m_pythonArgumentsAreBound, false);
        parser.handleCall(bytecode.m_dst, Call, InlineCallFrame::Call, parser.nextOpcodeIndex(), target, bytecode.m_argc, offset, status, type, nullptr);
        return true;
    }

    TriState parse()
    {
        keepTemporariesAlive();
        switch (instruction->opcodeID()) {
#define CASE(Opcode) case Opcode::opcodeID: return triState(parse(instruction->as<Opcode>()));
        FOR_EACH_PY_BINARY_OPCODE(CASE) CASE(OpPyTernary) CASE(OpPyPutItem) CASE(OpPyBuild) CASE(OpPyJcompare) CASE(OpPyJis) CASE(OpPyJtrue) CASE(OpPyJfalse) CASE(OpPyForIter)
        CASE(OpPyGetAttr) CASE(OpPyGetMethod) CASE(OpPyGetSuper) CASE(OpPyPutAttr) CASE(OpPyPoll) FOR_EACH_PY_COUNTING_OPCODE(CASE) CASE(OpEnter) CASE(OpGetInternalField) CASE(OpPutInternalField) CASE(OpCall)
#undef CASE
        default:
            return TriState::Indeterminate;
        }
    }

    ByteCodeParser& parser;
    const JSInstruction* instruction { parser.m_currentInstruction };
    Graph& graph { parser.m_graph };
    CodeBlock* codeBlock { parser.m_inlineStackTop->m_profiledBlock };
    Py::Runtime& runtime { *parser.m_vm->pythonRuntime };
    Py::LinkedCode* linked { codeBlock->isPython() ? Py::LinkedCode::of(codeBlock) : nullptr };
    Py::Form form { linked ? linked->formOf(codeBlock->ownerExecutable()) : Py::Form { } };
    int heldCount { 0 };
    bool mustNeedNoBinding { false };
    Dyings dying { };
#undef FIELD
};

unsigned ByteCodeParser::numberOfPythonTemporaries(CodeBlock* codeBlock) { return Py::TemporaryMap::maxCount(codeBlock); }
TriState ByteCodeParser::parsePythonInstruction() { return Python { *this }.parse(); }
Node* ByteCodeParser::endPythonCall(Node* result) { return !m_graph.isPython() || !inlineCallFrame() || inlineCallFrame()->kind == InlineCallFrame::Call ? result : Python { *this }.endAndKeepOperands(m_inlineStackTop->m_pythonEnding, result); }
bool ByteCodeParser::jumpAfterPythonResumption() { return m_graph.isPython() && Python { *this }.jumpAfterResumption(); }
bool ByteCodeParser::canRelyOnPython() { return !m_graph.m_plan.isUnlinked() && Python { *this }.watch(static_cast<Py::AttributeCell*>(m_guaranteeOfPython)); }
Node* ByteCodeParser::borrowFromPython(Node* value) { return Python { *this }.intrinsic(Py::Intrinsic::Lend, 0, Edge(Python { *this }.expect(value))), value; }
Node* ByteCodeParser::getFromPythonDict(Node* dict, JSValue key, SpeculatedType type) { return borrowFromPython(addToGraph(PyTry, Python { *this }.info({ Py::Operation::dictGet, BadCache }), OpInfo(type), Edge(dict, PyDictUse), Edge(weakJSConstant(key)), Edge(jsConstant(JSValue())))); }
void ByteCodeParser::checkDoesNotCount(Node* value) { Python { *this }.intrinsic(Py::Intrinsic::CheckFlags, CountsReferences, Edge(Python { *this }.expect(value))); }
void ByteCodeParser::initializePythonTwins(const Vector<SpeculatedType>& predictions) { Python { *this }.initializeTwinsOfArguments([&](unsigned i) { return predictions[i]; }); }

bool ByteCodeParser::canInlinePython(CodeBlock* callee, int count, int registerOffset)
{
    TRY(!callee->numberOfExceptionHandlers() || Py::LinkedCode::of(callee)->hasNoFrameObjects.isStillValid());
    TRY(!Py::isInstrumented(callee) && !Py::namesMachineCode && tmpOffsetForInlineeOf(m_inlineStackTop) < 1024);
    return m_pythonArgumentsAreBound || (static_cast<unsigned>(count) == callee->unlinkedCodeBlock()->pythonArgumentCountIncludingThis() && !Python::isEmpty(get(virtualRegisterForArgumentIncludingThis(count - 1, registerOffset))));
}

} // namespace JSC::DFG
