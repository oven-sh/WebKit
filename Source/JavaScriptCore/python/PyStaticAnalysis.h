#pragma once

#include "BytecodeStructs.h"
#include "PyStaticCode.h"
#include "UnlinkedMetadataTableInlines.h"
#include <wtf/FastBitVector.h>

namespace JSC::Py::Static {

using F = Operation;
using Reg = VirtualRegister;
enum class Guess : uint8_t { Int, Float, Either, Other };

struct Instruction {
    bool isCall() const { return opcode == op_call; }
    bool isMove() const { return opcode == op_mov || opcode == op_py_copy || opcode == op_py_store; }
    bool letsGoOf(Reg reg) const { return (opcode == op_py_release ? a : opcode == op_py_store ? dst : Reg()) == reg; }
    bool isArithmetic() const { return (function < F::getItem && function != F::matrixMultiply && function != F::inPlaceMatrixMultiply) || function == F::negative || function == F::invert; }
    bool isComparison() const { return function >= F::compareLT && function <= F::testGE; }
    bool goesOn() const { return opcode != op_jmp && opcode != op_ret && opcode != op_unreachable; }
    bool buildsSmallTuple() const { return function == F::buildTuple && count && count <= 8; }
    bool takesNumbers() const { return callee == Word::abs || callee == Word::min || callee == Word::max || (callee >= Word::sqrt && callee <= Word::log) || callee == Word::int_ || callee == Word::float_; }
    bool mayCall() const { return function != F::unknownOpcode || isCall(); }
    bool alwaysCalls() const
    {
        bool hasFastPath = isArithmetic() || isComparison() || function == F::is || function == F::isNot || function == F::getIter || function == F::firstIndex || function == F::implicitSuper;
        return isCall() ? callee == Word::Count : opcode == op_py_build ? !buildsSmallTuple() : (opcode == op_py_binary || opcode == op_py_ternary) && !hasFastPath;
    }
    F plain() const { return static_cast<F>(static_cast<int>(function) - (function >= F::inPlaceAdd && function <= F::inPlaceBitXor ? 13 : function >= F::testLT && function <= F::testGE ? 6 : 0)); }
    void forEachUse(const auto& function) const
    {
        for (Reg reg : { a, b, c }) {
            if (reg.isValid() && !reg.isConstant())
                function(reg);
        }
        for (unsigned i = 0; i < count; ++i)
            function(first + i);
        std::ranges::for_each(operands, function);
    }
    OpcodeID opcode;
    unsigned offset;
    Reg dst, a, b, c, first, name;
    F function { F::unknownOpcode };
    unsigned extra { 0 }; // A mask, the index of a field, a type, or the offset of a cache.
    unsigned count { 0 };
    int target { -1 };
    int handler { -1 };
    int line { 0 };
    int nodes[3] { }; // Of dst, a and b, or of the first arguments.
    int lazyUntil { 0 }; // The last instruction that uses the result, which does not have to be stored.
    Ownership kept { }, owned { };
    Reg moved; // The reference, which the next instruction does not have to release.
    bool followsUnpacking { false };
    Word callee { Word::Count };
    uint8_t loopDepth { 0 };
    bool isTarget { false };
    bool isWarm { false }; // Leads to something else than raising an exception.
    bool keepsTypes { false };
    Vector<Reg, 2> survivors, operands; // The runtime looks for them in the frame.
};

// What can be told from the bytecode. Only the constructor looks at the heap.
struct Function {
    enum Evidence : uint8_t { IsFloat = 1, IsInt = 2, IsText = 4, IsNumber = 8, IsObject = 16, IsRange = 32 };
    struct Node {
        int parent;
        int element { 0 };
        uint8_t own { 0 };
        uint8_t shared { 0 }; // With all that it is computed from or into.
        uint8_t result { 0 }; // Of calling it.
        Word callee { Word::Count };
    };

    Function(UnlinkedCodeBlock* codeBlock, bool isForImage)
        : parameterCount(codeBlock->numParameters())
        , variableCount(codeBlock->numVars())
        , localCount(codeBlock->numCalleeLocals())
        , needsBinding(codeBlock->pythonArgumentCountIncludingThis() != parameterCount)
        , slotCount(codeBlock->numberOfUnlinkedSwitchJumpTables() ? as<LinkedCode>(codeBlock->constantRegisters()[0].get())->code->slotCount() : 0)
        , constants(codeBlock->constantRegisters().size(), [&](size_t i) { return codeBlock->constantRegisters()[i].get(); })
    {
        RefPtr metadata = codeBlock->metadata().link();
        unsigned base = offsetOfCaches(metadata.get());
        cachesOffset = base + (isForImage && metadata ? metadata->growthIn32BitForm() : 0);
        hash = hashOf(codeBlock, cachesOffset);
        Vector<int> indexAt(FillWith { }, codeBlock->instructions().size() + 1, -1);
        for (const auto& instruction : codeBlock->instructions()) {
            indexAt[instruction.offset()] = code.size();
            auto add = [&](auto bytecode) {
                code.append({ bytecode.opcodeID, instruction.offset() });
                decode(bytecode, code.last());
                for (auto map = TemporaryMap::at(codeBlock, instruction.offset()); int i : std::views::iota(0, map.count() * TemporaryMap::isNeededBy(bytecode.opcodeID)))
                    (i < map.survivorCount() ? code.last().survivors : code.last().operands).append(map.registerAt(i, codeBlock));
                if constexpr (requires { bytecode.m_targetLabel; })
                    code.last().target = instruction.offset() + (bytecode.m_targetLabel.target() ?: codeBlock->outOfLineJumpOffset(instruction));
                if constexpr (requires { bytecode.m_name; })
                    code.last().extra = metadata->offsetInMetadataTable(bytecode) - base;
            };
            switch (instruction->opcodeID()) {
#define CASE(Opcode) case Opcode::opcodeID: add(instruction->as<Opcode>()); break;
            FOR_EACH_PY_BINARY_OPCODE(CASE) CASE(OpPyTernary) CASE(OpPyPutItem) CASE(OpPyBuild) CASE(OpPyJcompare) CASE(OpPyJis) CASE(OpPyJtrue) CASE(OpPyJfalse) CASE(OpPyForIter) CASE(OpPyGetAttr) CASE(OpPyGetMethod)
            CASE(OpPyGetSuper) CASE(OpPyPutAttr) CASE(OpPyPoll) FOR_EACH_PY_COUNTING_OPCODE(CASE) CASE(OpEnter) CASE(OpCreateThis) CASE(OpMov) CASE(OpCall) CASE(OpRet) CASE(OpJmp) CASE(OpJtrue) CASE(OpJfalse)
            CASE(OpJundefinedOrNull) CASE(OpJnundefinedOrNull) CASE(OpJless) CASE(OpJneqPtr) CASE(OpIsEmpty) CASE(OpIsObject) CASE(OpIsCellWithType) CASE(OpNot) CASE(OpCheckTdz) CASE(OpGetInternalField)
            CASE(OpPutInternalField) CASE(OpSwitchImm) CASE(OpCatch) CASE(OpLoopHint) CASE(OpUnreachable)
#undef CASE
            default: RELEASE_ASSERT_NOT_REACHED();
            }
        }
        indexAt.last() = code.size();
        PyCode::Ranges ranges(as<LinkedCode>(codeBlock->constantRegisters()[0].get())->code);
        Vector<int> lines;
        while (ranges.next())
            lines.insertFill(lines.size(), ranges.position.line, (ranges.end - ranges.start) / 2);
        for (auto& instruction : code) {
            size_t unit = lastiAt(LinkedCode::table(codeBlock, LinkedCode::Locations)->span(), instruction.offset) >> 1;
            instruction.line = unit < lines.size() ? lines[unit] : INT_MIN;
            if (instruction.target >= 0)
                code[instruction.target = indexAt[instruction.target]].isTarget = true;
            if (instruction.opcode == op_py_for_iter)
                code[instruction.target + 2].isTarget = true;
            if (instruction.opcode == op_switch_imm)
                resumePoints = WTF::map(codeBlock->unlinkedSwitchJumpTable(0).m_branchOffsets.span(), [&](int distance) { return indexAt[instruction.offset + distance]; });
        }
        for (int index : resumePoints)
            code[index].isTarget = true;
        for (unsigned i = 0; i < codeBlock->numberOfExceptionHandlers(); ++i) {
            auto& handler = codeBlock->exceptionHandler(i);
            for (int index = indexAt[handler.start]; index < indexAt[handler.end]; ++index)
                code[index].handler = indexAt[handler.target];
        }
        for (size_t i = 1; i < code.size(); ++i) {
            auto& previous = code[i - 1];
            Reg stored = previous.opcode == op_py_unpack ? previous.a : previous.opcode == op_py_put_item ? previous.c : previous.opcode == op_py_put_attr || previous.opcode == op_py_put_global || previous.opcode == op_py_append ? previous.b : Reg();
            previous.moved = code[i].opcode == op_py_release && code[i].a == stored && !code[i].isTarget ? stored : Reg();
            code[i].followsUnpacking = previous.opcode == op_py_unpack || (previous.followsUnpacking && (previous.opcode != op_py_release || code[i - 2].opcode == op_py_unpack));
            for (size_t j = i; code[i].isCall() && code[--j].opcode == op_mov;)
                code[i].owned.bits |= code[j].dst == code[i].first + 1 && code[j].a.isConstant() && constant(code[j].a).isInt32() ? constant(code[j].a).asInt32() : 0;
        }
        gatherEvidence();
    }

    void decode(const auto& bytecode, Instruction& result)
    {
#define COPY(field, to) \
        if constexpr (requires { to = bytecode.field; }) \
            to = bytecode.field;
        COPY(m_dst, result.dst) COPY(m_thrownValue, result.dst) COPY(m_lhs, result.a) COPY(m_base, result.a) COPY(m_src, result.a) COPY(m_operand, result.a) COPY(m_condition, result.a) COPY(m_iterator, result.a)
        COPY(m_scrutinee, result.a) COPY(m_callee, result.a) COPY(m_targetVirtualRegister, result.a) COPY(m_value, (result.a.isValid() ? result.b : result.a)) COPY(m_rhs, result.b) COPY(m_index, result.b)
        COPY(m_specialPointer, result.b) COPY(m_third, result.c) COPY(m_type, result.c) COPY(m_name, result.name) COPY(m_mask, result.extra) COPY(m_index, result.extra) COPY(m_type, result.extra)
        COPY(m_argc, result.count) COPY(m_argv, result.first) COPY(m_bit, result.extra) COPY(m_thisValue, result.dst) COPY(m_spared, result.a) COPY(m_count, result.extra) COPY(m_kept, result.kept.bits) COPY(m_owned, result.owned.bits)
#undef COPY
        if constexpr (requires { bytecode.m_function; })
            result.function = static_cast<F>(bytecode.m_function);
        if constexpr (requires { bytecode.m_callee, bytecode.m_argv; })
            result.first = virtualRegisterForArgumentIncludingThis(0, -bytecode.m_argv);
        constexpr std::pair<OpcodeID, F> implied[] = { { op_py_get_attr, F::getAttrAtSite }, { op_py_get_method, F::getMethodAtSite }, { op_py_get_super, F::getSuperAtSite }, { op_py_put_attr, F::putAttrAtSite },
            { op_py_jtrue, F::toBool }, { op_py_jfalse, F::toBool }, { op_py_for_iter, F::forIter }, { op_py_poll, F::poll }, { op_py_leave, F::leave }, { op_py_put_field, F::putField }, { op_create_this, F::createThis } };
        for (auto [opcode, function] : implied)
            result.function = result.opcode == opcode ? function : result.function;
        bool isGet = result.opcode == op_get_internal_field || result.opcode == op_py_get_field, isPut = result.opcode == op_put_internal_field || result.opcode == op_py_put_field;
        if (result.opcode == op_py_profile)
            result = { op_mov, result.offset, result.dst, result.a };
        else if (Reg slot = firstSlot() + (result.extra - firstGeneratorSlot); (isGet || isPut) && result.a == thisRegister && result.extra - firstGeneratorSlot < slotCount)
            result = { result.opcode == op_py_get_field ? op_py_copy : result.opcode == op_py_put_field ? op_py_store : op_mov, result.offset, isGet ? result.dst : slot, isGet ? slot : result.b };
        if (result.opcode == op_py_store || result.opcode == op_py_unbind)
            result.b = result.dst;
        canBeCompiled &= result.offset < 1 << 24 && (result.count < 256 || !result.isCall());
    }

    static constexpr CallFrameSlot thisRegister = CallFrameSlot::thisArgument;
    Reg firstSlot() const { return virtualRegisterForArgumentIncludingThis(parameterCount); } // The variables of a generator follow the arguments.
    unsigned indexOf(Reg reg) const { return reg.offset() + localCount; }
    unsigned registerCount() const { return indexOf(firstSlot()) + slotCount; }
    bool isNamed(Reg reg) const { return !reg.isLocal() || reg.toLocal() < static_cast<int>(variableCount); }
    JSValue constant(Reg reg) const { return constants[reg.toConstantIndex()]; }
    bool isConstantCell(Reg reg) const { return reg.isConstant() && constant(reg) && constant(reg).isCell(); }
    void forEachSuccessor(int index, const auto& function) const
    {
        if (code[index].goesOn())
            function(index + 1);
        if (code[index].target >= 0)
            function(code[index].target);
        if (code[index].opcode == op_switch_imm)
            std::ranges::for_each(resumePoints, function);
    }

    // Guesses

    int newNode(uint8_t evidence = 0)
    {
        nodes.append({ static_cast<int>(nodes.size()), 0, evidence, evidence });
        return nodes.size() - 1;
    }
    int root(int node) const
    {
        while (nodes[node].parent != node)
            node = nodes[node].parent;
        return node;
    }
    void unite(int a, int b)
    {
        for (; a && b && (a = root(a)) != (b = root(b)); b = nodes[b].element) {
            nodes[b].parent = a;
            nodes[a].shared |= nodes[b].shared;
            a = std::exchange(nodes[a].element, nodes[a].element ?: nodes[b].element);
        }
    }
    void note(int node, uint8_t evidence)
    {
        nodes[node].own |= evidence;
        nodes[root(node)].shared |= evidence;
    }
    int elementOf(int node)
    {
        nodes[node].own |= IsObject;
        int element = nodes[root(node)].element ?: newNode();
        return nodes[root(node)].element = element;
    }
    int nodeNamed(JSString* name)
    {
        return names.ensure(implOf(name), [&] {
            static constexpr std::tuple<ASCIILiteral, Word> callees[] = {
#define NATIVE(owner, name) { #name ""_s, Word::name },
#define CLASS(text, name) { #text ""_s, Word::name },
                FOR_EACH_PY_KNOWN_NATIVE(NATIVE) FOR_EACH_PY_KNOWN_TYPE(CLASS)
#undef CLASS
#undef NATIVE
            };
            int node = newNode();
            for (auto [text, word] : callees)
                nodes[node].callee = view(name) == text ? word : nodes[node].callee;
            auto isIn = [&](ASCIILiteral list) { return StringView(list).contains(makeString(' ', view(name), ' ')); };
            nodes[node].result = isIn(" len ord int hash floor ceil find index count randint randrange "_s) ? IsInt : isIn(" float sqrt sin cos tan atan atan2 exp log hypot fabs random uniform gauss time perf_counter monotonic "_s) ? IsFloat
                : isIn(" str repr chr join format list tuple bytes strip lower upper replace split sorted encode decode set frozenset dict "_s) ? IsText : 0;
            return node;
        }).iterator->value;
    }
    Guess guess(int node) const
    {
        auto [own, shared] = std::pair { nodes[node].own, nodes[root(node)].shared };
        if ((own & (IsFloat | IsInt)) == IsInt)
            return Guess::Int;
        if (own & (IsFloat | IsText | IsObject))
            return own & IsFloat ? Guess::Float : Guess::Other;
        return shared & IsFloat ? (shared & IsInt ? Guess::Either : Guess::Float) : (shared & (IsText | IsNumber)) == IsText ? Guess::Other : (shared & (IsInt | IsNumber)) == IsNumber ? Guess::Either : Guess::Int;
    }
    bool isRange(int node) const { return nodes[node].own & IsRange; }
    bool mayBeLarge(int node) const { return nodes[root(node)].shared & IsNumber; }

    void gatherEvidence()
    {
        newNode();
        Vector<int> current(registerCount(), [&](size_t) { return newNode(); });
        auto of = [&](Reg reg) { return !reg.isValid() ? 0 : !reg.isConstant() ? current[indexOf(reg)] : newNode(!constant(reg) || isExactInt(constant(reg)) ? 0 : constant(reg).isNumber() ? IsFloat : constant(reg).isCell() ? IsText : 0); };
        for (auto& instruction : code) {
            int a = of(instruction.a), b = of(instruction.b), result = 0;
            F operation = instruction.plain();
            if (instruction.isCall()) {
                Node callee = nodes[a];
                unsigned count = instruction.count - 2;
                bool isPair = callee.callee == Word::isinstance || callee.callee == Word::min || callee.callee == Word::max;
                if (callee.callee == Word::range ? count && count <= 3 : callee.callee == Word::get ? count && count <= 2 : callee.callee != Word::super && count == (callee.callee == Word::pop ? 0 : 1U + isPair))
                    instruction.callee = callee.callee;
                a = count ? of(instruction.first + 2) : 0;
                b = count > 1 ? of(instruction.first + 3) : 0;
                result = newNode(callee.result);
                if (instruction.callee == Word::range)
                    note(result, IsRange), note(elementOf(result), IsInt), note(a, IsInt), note(b, IsInt);
                else if (instruction.callee == Word::append || instruction.callee == Word::pop)
                    unite(elementOf(of(instruction.first)), a ?: result);
                else if (instruction.takesNumbers() && instruction.callee < Word::range)
                    unite(result, a), unite(result, b);
            } else if (instruction.isArithmetic()) {
                bool isBitwise = operation == F::bitAnd || operation == F::bitOr || operation == F::bitXor, isShift = operation == F::leftShift || operation == F::rightShift || operation == F::invert;
                bool isText = (nodes[a].own | nodes[b].own) & IsText;
                result = newNode(isText ? IsText : operation == F::trueDivide ? IsFloat : (nodes[a].own | nodes[b].own) & IsFloat ?: nodes[a].own & (instruction.b.isConstant() ? IsInt : nodes[b].own) & IsInt);
                if (isText ? operation == F::add : operation != F::trueDivide)
                    unite(a, b), unite(a, result);
                if (isShift || (isBitwise && instruction.b.isConstant()))
                    note(a, IsInt), note(b, IsInt), note(result, IsInt);
                if (!isText && operation != F::add && operation != F::bitOr && (operation != F::subtract || !instruction.b.isConstant()))
                    nodes[root(a)].shared |= isBitwise || operation == F::floorDivide || operation == F::remainder ? IsNumber | IsInt : IsNumber;
            } else if (instruction.isComparison())
                unite(a, b);
            else if (instruction.name.isValid()) {
                nodes[a].own |= IsObject;
                unite(result = isStr(constant(instruction.name)) ? nodeNamed(asStr(constant(instruction.name))) : 0, b);
            } else if (operation == F::getGlobalCell || operation == F::putGlobalCell)
                unite(result = nodeNamed(as<GlobalCell>(constant(instruction.a))->name), operation == F::putGlobalCell ? b : 0);
            else if (operation == F::getItem || operation == F::setItem) {
                unite(result = elementOf(a), of(instruction.c));
                note(b, nodes[b].own & IsText ?: IsInt);
            } else if (operation == F::forIter || instruction.opcode == op_get_internal_field || instruction.opcode == op_py_get_field)
                result = elementOf(a);
            else if (instruction.opcode == op_py_unbind)
                result = b;
            else if (instruction.isMove() || operation == F::getIter || operation == F::unpack || operation == F::getSlice)
                result = a;
            else if (instruction.opcode == op_py_build || operation == F::newSlice || operation == F::formatObject) {
                result = newNode(IsText);
                for (unsigned i = 0; i < instruction.count && operation <= F::buildList; ++i)
                    unite(elementOf(result), of(instruction.first + i));
            }
            if (Reg dst = instruction.dst; dst.isValid() && isNamed(dst)) {
                unite(of(dst), result);
                Node& variable = nodes[of(dst)];
                std::tie(variable.callee, variable.result) = std::pair { nodes[result].callee, nodes[result].result };
                variable.own |= nodes[result].own & ~(IsObject | IsRange);
            } else if (dst.isValid())
                current[indexOf(dst)] = result ?: newNode();
            std::ranges::copy(std::array { of(instruction.dst), a, b }, instruction.nodes);
            nodes[0] = { };
        }
    }

    // Data flow

    bool isIn(const Vector<FastBitVector>& sets, int index, Reg reg) const { return sets[index][indexOf(reg)]; }
    bool isLiveAfter(int index, Reg reg) const
    {
        bool result = code[index].handler >= 0 && isIn(live, code[index].handler, reg);
        forEachSuccessor(index, [&](int successor) { result |= (reg != code[index].dst || successor != index + 1) && isIn(live, successor, reg); });
        return result;
    }
    void solve(Vector<FastBitVector>& sets, const auto& addUses)
    {
        FastBitVector set;
        set.resize(registerCount());
        sets.fill(set, code.size());
        for (bool isChanging = true; std::exchange(isChanging, false);) {
            for (int index = code.size(); index--;) {
                set.clearAll();
                forEachSuccessor(index, [&](int successor) {
                    set |= sets[successor];
                    if (successor == index + 1 && code[index].dst.isValid())
                        set[indexOf(code[index].dst)] = false;
                });
                addUses(index, set);
                isChanging |= sets[index].setAndCheck(set);
            }
        }
    }
    bool worksOnNumbers(const Instruction& instruction) const { return (instruction.isArithmetic() || instruction.isComparison() || instruction.takesNumbers()) && guess(instruction.nodes[1]) != Guess::Other && guess(instruction.nodes[2]) != Guess::Other; }
    int lastUseOf(int index) const
    {
        Reg reg = code[index].dst;
        for (int next = index + 1, slowPaths = 0; !isNamed(reg) && !code[next].isTarget && slowPaths < 5; slowPaths += code[next++].mayCall()) {
            auto& instruction = code[next];
            if (!isLiveAfter(next, reg))
                return instruction.opcode == op_py_build && instruction.alwaysCalls() ? 0 : next;
            TRY((instruction.target < 0 || instruction.opcode == op_py_jcounts) && instruction.goesOn() && !instruction.alwaysCalls() && instruction.opcode != op_switch_imm && (instruction.handler < 0 || !isIn(live, instruction.handler, reg)));
        }
        return 0;
    }
    bool isUsedAtOnce(int index) const
    {
        Reg reg = code[index].dst;
        for (TRY(code[index].lazyUntil); code[++index].opcode == op_py_release || code[index].opcode == op_py_store;)
            reg = code[index].opcode == op_py_store && code[index].a == reg && code[index].lazyUntil ? code[index].dst : reg;
        return code[index].a == reg || code[index].b == reg;
    }
    bool isPassedOnTwice(int index) const
    {
        int count = 0;
        for (auto& instruction : code.subspan(index + 1, std::max(code[index].lazyUntil - index, 0)))
            count += instruction.isArithmetic() || instruction.isComparison() || instruction.opcode == op_py_release || instruction.opcode == op_py_jcounts ? 0 : std::ranges::count(std::array { instruction.a, instruction.b, instruction.c }, code[index].dst);
        return count > 1;
    }
    bool isDenseWithNumbers(int start, int end) const
    {
        auto range = code.subspan(start, end - start);
        ssize numeric = std::ranges::count_if(range, [&](auto& instruction) { return worksOnNumbers(instruction); });
        ssize indexed = std::ranges::count_if(range, [&](auto& instruction) { return instruction.function == F::getItem || instruction.function == F::setItem; });
        return numeric && (numeric + indexed) * 5 >= std::ranges::count_if(range, [](auto& instruction) { return instruction.mayCall() && instruction.isWarm; }) * 2;
    }

    void analyze()
    {
        for (bool isChanging = true; std::exchange(isChanging, false);) {
            for (int index = code.size(); index--;) {
                bool isWarm = code[index].opcode == op_ret || code[index].opcode == op_loop_hint;
                forEachSuccessor(index, [&](int successor) { isWarm |= code[successor].isWarm; });
                isChanging |= std::exchange(code[index].isWarm, isWarm) != isWarm;
            }
        }
        solve(live, [&](int index, FastBitVector& set) {
            code[index].forEachUse([&](Reg reg) { set[indexOf(reg)] = true; });
            for (Reg reg : code[index].survivors)
                set[indexOf(reg)] = true;
            if (code[index].handler >= 0)
                set |= live[code[index].handler];
        });
        solve(useful, [&](int index, FastBitVector& set) {
            auto& instruction = code[index];
            bool isIndexed = instruction.function == F::getItem || instruction.function == F::setItem;
            if (isIndexed || worksOnNumbers(instruction) || instruction.function == F::toBool || (instruction.function == F::forIter && isRange(instruction.nodes[1])) || (instruction.isMove() && isIn(useful, index + 1, instruction.dst)))
                instruction.forEachUse([&](Reg reg) { set[indexOf(reg)] = set[indexOf(reg)] || (isIndexed ? reg == instruction.b : !instruction.letsGoOf(reg)); });
            instruction.forEachUse([&](Reg reg) { set[indexOf(reg)] = set[indexOf(reg)] || (instruction.letsGoOf(reg) && !isNamed(reg)); });
        });
        grows.resize(registerCount());
        bool isDense = isDenseWithNumbers(0, code.size());
        Vector<int> endOfLoop(FillWith { }, code.size(), 0);
        for (int index = 0; index < std::ssize(code); ++index) {
            auto& instruction = code[index];
            instruction.keepsTypes = isDense;
            if (instruction.dst.isValid()) {
                instruction.lazyUntil = lastUseOf(index);
                grows[indexOf(instruction.dst)] = grows[indexOf(instruction.dst)] || instruction.isArithmetic() || (instruction.isMove() && !instruction.a.isConstant() && code[index - 1].opcode != op_py_for_iter);
            }
            if (instruction.target >= 0 && code[instruction.target].opcode == op_loop_hint)
                endOfLoop[instruction.target] = index + 1;
        }
        for (int start = 0; start < std::ssize(code); ++start) {
            for (int index = start, isDense = endOfLoop[start] > start && isDenseWithNumbers(start, endOfLoop[start]); index < endOfLoop[start]; ++index) {
                hasTypedLoops |= code[index].keepsTypes = isDense;
                ++code[index].loopDepth;
            }
        }
    }

    const unsigned parameterCount;
    const unsigned variableCount;
    const unsigned localCount;
    const bool needsBinding;
    const unsigned slotCount;
    const Vector<JSValue> constants;
    unsigned cachesOffset;
    uint64_t hash;
    bool canBeCompiled { true };
    bool hasTypedLoops { false };
    Vector<Instruction> code;
    Vector<int> resumePoints;
    Vector<Node> nodes;
    UncheckedKeyHashMap<StringImpl*, int> names;
    Vector<FastBitVector> live; // Before each instruction.
    Vector<FastBitVector> useful; // What is going to be asked for its type.
    FastBitVector grows;
};

} // namespace JSC::Py::Static
