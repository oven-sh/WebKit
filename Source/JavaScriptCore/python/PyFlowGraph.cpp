#include "config.h"
#include "PyFlowGraph.h"

#include "PyCode.h"
#include "PyInlines.h"

#undef TRY_OR
#define TRY_OR TRY_KEEPING_OR

namespace JSC::Py {

using AST::Location;
using enum Op;

ConstantCache::ConstantCache(AST::Arena& arena)
    : arena(arena)
    , m_byKey(arena.keep(newDict()))
{
}

JSValue ConstantCache::merge(JSValue value, bool recursive)
{
    if (!value.isCell())
        return canonical(value);

    JSValue key = TRY(constantKey(value));
    JSValue merged = TRY(m_byKey->setDefault(key, value));
    if (merged != value || !recursive)
        return merged;
    if (isExactTuple(value)) {
        PyTuple* tuple = asTuple(value);
        for (ssize i = 0; i < tuple->size(); ++i)
            tuple->set(i, TRY(merge(tuple->at(i), true)));
    } else if (isExactFrozenSet(value)) {
        PyTuple* items = TRY(toTuple(value));
        for (ssize i = 0; i < items->size(); ++i)
            items->set(i, TRY(merge(items->at(i), true)));
        merged = TRY(newFrozenSet(items));
        TRY(m_byKey->set(key, merged));
    }
    return merged;
}

namespace {

struct BasicBlock;

struct Instruction {
    Op op;
    int arg;
    Location location;
    BasicBlock* target { nullptr };
    BasicBlock* handler { nullptr };

    void set(Op newOp, int newArg = 0)
    {
        op = newOp;
        arg = newArg;
    }
    void erase()
    {
        set(NOP);
        location = noLocation;
    }
    int line() const { return location.lineno; }
    bool isJump() const { return has(op, HasJump); }
    bool hasTarget() const { return isJump() || isBlockPush(op); }
    int size() const { return (arg > 0xffffff) + (arg > 0xffff) + (arg > 0xff) + 1 + cacheEntries(op); }
};

struct HandlerStack {
    BasicBlock* handler;
    HandlerStack* outer;
    int depth;
};

struct BasicBlock {
    Vector<Instruction, 6> code;
    BasicBlock* next { nullptr };
    HandlerStack* handlers { nullptr };
    uint64_t unsafeLocals { 0 };
    int predecessors { 0 };
    int startDepth { 0 };
    int firstIndex { 0 };
    bool hasLabel { false };
    bool preserveLasti { false };
    bool visited { false };
    bool isHandler { false };
    bool cold { false };
    bool warm { false };

    int size() const { return code.size(); }
    Instruction* last() { return code.isEmpty() ? nullptr : &code.last(); }
    Instruction* jump() { return !code.isEmpty() && code.last().isJump() ? &code.last() : nullptr; }
    Op opAt(int i) { return i < size() ? code[i].op : CACHE; }
    bool exitsScope() { return !code.isEmpty() && isScopeExit(code.last().op); }
    bool endsInUnconditionalJump() { return !code.isEmpty() && isUnconditionalJump(code.last().op); }
    bool fallsThrough() { return !exitsScope() && !endsInUnconditionalJump(); }
    bool hasNoLine() { return std::ranges::all_of(code, [](auto& i) { return i.line() < 0; }); }
    bool isExitOrEvalCheckWithoutLine() { return hasNoLine() && (exitsScope() || std::ranges::any_of(code, [](auto& i) { return has(i.op, HasEvalBreak); })); }
};

BasicBlock* skipEmpty(BasicBlock* block)
{
    while (block && block->code.isEmpty())
        block = block->next;
    return block;
}

bool loadsConstant(Op op) { return op == LOAD_CONST || op == LOAD_SMALL_INT || op == LOAD_COMMON_CONSTANT; }

ssize remainingComplexity(JSValue value, ssize limit)
{
    if (!isTuple(value))
        return limit;
    limit -= asTuple(value)->size();
    for (JSValue item : *asTuple(value)) {
        if (limit < 0)
            break;
        limit = remainingComplexity(item, limit);
    }
    return limit;
}

bool isTooLargeToFold(JSValue v, int op, JSValue w)
{
    constexpr int64_t maxIntBits = 128;
    bool integers = isInt(v) && isInt(w) && intSign(v) && intSign(w);
    switch (op) {
    case NB_MULTIPLY: {
        if (integers)
            return bitLength(v) + bitLength(w) > maxIntBits;
        if (!isInt(v))
            std::swap(v, w);
        if (!isInt(v) || !(isTuple(w) || isStr(w) || isBytes(w)) || !*length(w))
            return false;
        int64_t n = clampToInt64(v);
        if (!isTuple(w))
            return n < 0 || n > 4096 / *length(w);
        return n < 0 || n > 256 / *length(w) || (n && remainingComplexity(w, 1024 / n) < 0);
    }
    case NB_POWER:
        return integers && intSign(w) > 0 && bitLength(v) > maxIntBits / clampToInt64(w);
    case NB_LSHIFT:
        return integers && (intSign(w) < 0 || bitLength(v) > maxIntBits - clampToInt64(w));
    case NB_REMAINDER:
        return isStr(v) || isBytes(v);
    default:
        return op == NB_MATRIX_MULTIPLY;
    }
}

#define FOR_EACH_BLOCK(b) for (BasicBlock* b = entry; b; b = b->next)

struct FlowGraph {
    CodeUnit& unit;
    ConstantCache& cache;
    SegmentedVector<BasicBlock, 8> blocks { };
    BasicBlock* entry { nullptr };
    Vector<BasicBlock*, 32> worklist { };

    void startTraversal()
    {
        FOR_EACH_BLOCK(b)
            b->visited = false;
    }
    bool push(BasicBlock* block)
    {
        if (std::exchange(block->visited, true))
            return false;
        worklist.append(block);
        return true;
    }
    BasicBlock* insertAfter(BasicBlock* block)
    {
        BasicBlock* result = &blocks.alloc();
        result->next = std::exchange(block->next, result);
        return result;
    }

    void build()
    {
        Vector<BasicBlock*> blockAt(FillWith { }, unit.instructions.size(), nullptr);
        for (auto& instruction : unit.instructions) {
            if (!has(instruction.op, HasJump) && !isBlockPush(instruction.op))
                continue;
            auto& block = blockAt[instruction.arg = unit.labels.isEmpty() ? instruction.arg : unit.labels[instruction.arg]];
            if (!block)
                block = &blocks.alloc();
            block->hasLabel = true;
            block->isHandler |= isBlockPush(instruction.op);
        }
        BasicBlock* current = entry = &blocks.alloc();
        for (size_t i = 0; i < unit.instructions.size(); ++i) {
            auto& instruction = unit.instructions[i];
            if (instruction.op == ANNOTATIONS_PLACEHOLDER) {
                for (auto& setup : unit.annotationsCode)
                    current->code.append({ setup.op, setup.arg, setup.location });
                continue;
            }
            if (blockAt[i])
                current = current->next = blockAt[i];
            else if (current->jump() || current->exitsScope())
                current = insertAfter(current);
            current->code.append({ instruction.op, instruction.arg, instruction.location });
            if (current->last()->hasTarget())
                current->last()->target = blockAt[instruction.arg];
        }
    }

    void labelExceptionTargets()
    {
        entry->handlers = cache.arena.make(HandlerStack { });
        push(entry);
        while (!worklist.isEmpty()) {
            BasicBlock* b = worklist.takeLast();
            HandlerStack* handlers = b->handlers;
            int lastYieldDepth = -1;
            for (auto& i : b->code) {
                if (i.target && push(i.target))
                    i.target->handlers = handlers;
                if (isBlockPush(i.op)) {
                    i.target->preserveLasti |= i.op != SETUP_FINALLY;
                    handlers = cache.arena.make(HandlerStack { i.target, handlers, handlers->depth + 1 });
                } else if (i.op == POP_BLOCK) {
                    handlers = handlers->outer;
                    i.set(NOP);
                } else if (i.op != RETURN_GENERATOR) {
                    i.handler = handlers->handler;
                    if (i.op == YIELD_VALUE)
                        lastYieldDepth = handlers->depth;
                    else if (i.op == RESUME && i.arg != RESUME_AT_FUNC_START && i.arg != RESUME_AT_GEN_EXPR_START && std::exchange(lastYieldDepth, -1) == 1)
                        i.arg |= RESUME_OPARG_DEPTH1_MASK;
                }
            }
            if (b->fallsThrough() && push(b->next))
                b->next->handlers = handlers;
        }
    }

    void removeUnreachable()
    {
        FOR_EACH_BLOCK(b)
            b->predecessors = 0;
        auto reach = [&](BasicBlock* block) {
            if (!block->predecessors++)
                worklist.append(block);
        };
        reach(entry);
        while (!worklist.isEmpty()) {
            BasicBlock* b = worklist.takeLast();
            if (b->next && b->fallsThrough())
                reach(b->next);
            for (auto& i : b->code) {
                if (i.hasTarget())
                    reach(i.target);
            }
        }
        FOR_EACH_BLOCK(b) {
            if (!b->predecessors) {
                b->code.shrink(0);
                b->isHandler = false;
            }
        }
    }

    static bool removeRedundantNops(BasicBlock* b)
    {
        int kept = 0;
        int previousLine = -1;
        int size = b->size();
        for (int i = 0; i < size; ++i) {
            int line = b->code[i].line();
            if (b->code[i].op == NOP) {
                if (line < 0 || previousLine == line)
                    continue;
                if (i < size - 1) {
                    if (b->code[i + 1].line() < 0)
                        b->code[i + 1].location = b->code[i].location;
                    if (b->code[i + 1].line() == line)
                        continue;
                } else if (BasicBlock* next = skipEmpty(b->next)) {
                    auto* first = std::ranges::find_if(next->code, [](auto& i) { return i.op != NOP || i.line() >= 0; });
                    if (first != next->code.end() && first->line() == line)
                        continue;
                }
            }
            if (kept != i)
                b->code[kept] = b->code[i];
            ++kept;
            previousLine = line;
        }
        b->code.shrink(kept);
        return kept != size;
    }

    void removeRedundantNopsAndPairs()
    {
        for (bool changed = true; std::exchange(changed, false);) {
            Instruction* previous = nullptr;
            FOR_EACH_BLOCK(b) {
                removeRedundantNops(b);
                if (b->hasLabel)
                    previous = nullptr;
                for (auto& i : b->code) {
                    if (i.op == POP_TOP && previous && (loadsConstant(previous->op) || (previous->op == COPY && previous->arg == 1))) {
                        previous->set(NOP);
                        i.set(NOP);
                        changed = true;
                    }
                    previous = &i;
                }
            }
        }
    }

    void removeRedundantNopsAndJumps()
    {
        for (bool changed = true; std::exchange(changed, false);) {
            FOR_EACH_BLOCK(b)
                changed |= removeRedundantNops(b);
            FOR_EACH_BLOCK(b) {
                if (b->endsInUnconditionalJump() && skipEmpty(b->last()->target) == skipEmpty(b->next)) {
                    b->last()->set(NOP);
                    changed = true;
                }
            }
        }
    }

    void inlineSmallOrLinelessBlocks()
    {
        for (bool changed = true; std::exchange(changed, false);) {
            FOR_EACH_BLOCK(b) {
                if (!b->endsInUnconditionalJump())
                    continue;
                BasicBlock* target = b->last()->target;
                if (!(target->exitsScope() && target->size() <= 4) && (target->fallsThrough() || !target->hasNoLine() || target == b))
                    continue;
                Op removed = b->last()->op;
                b->last()->set(NOP);
                b->code.appendVector(target->code);
                if (removed == JUMP && b->endsInUnconditionalJump())
                    b->last()->op = JUMP;
                changed = true;
            }
        }
    }

    void resolveLineNumbers()
    {
        FOR_EACH_BLOCK(b) {
            Instruction* jump = b->jump();
            if (!jump)
                continue;
            BasicBlock* target = skipEmpty(jump->target);
            if (target->predecessors > 1 && target->isExitOrEvalCheckWithoutLine()) {
                BasicBlock* copy = insertAfter(target);
                copy->code = target->code;
                copy->code[0].location = jump->location;
                copy->predecessors = 1;
                copy->hasLabel = true;
                jump->target = copy;
                --target->predecessors;
            }
        }
        FOR_EACH_BLOCK(b) {
            if (b->size() && b->next && b->fallsThrough() && b->next->isExitOrEvalCheckWithoutLine())
                b->next->code[0].location = b->last()->location;
        }
        FOR_EACH_BLOCK(b) {
            if (!b->size())
                continue;
            Location previous = noLocation;
            auto propagate = [&](Instruction& i) {
                if (i.line() == noLocation.lineno)
                    i.location = previous;
            };
            for (auto& i : b->code) {
                propagate(i);
                previous = i.location;
            }
            if (b->fallsThrough() && b->next->predecessors == 1 && b->next->size())
                propagate(b->next->code[0]);
            if (Instruction* jump = b->jump()) {
                BasicBlock* target = jump->target;
                while (!target->size() && target->predecessors == 1)
                    target = target->next;
                if (target->predecessors == 1)
                    propagate(target->code[0]);
            }
        }
    }

    // Constants.

    JSValue constantOf(Op op, int arg) { return op == LOAD_CONST ? unit.constants[arg] : op == LOAD_SMALL_INT ? jsNumber(arg) : commonConstant(arg); }
    JSValue constantOf(Instruction* i) { return constantOf(i->op, i->arg); }
    std::optional<int> addConstant(JSValue value) { return unit.addConstant(TRY(cache.merge(TRY(value), false))); }

    static bool useSmallInt(Instruction& i, JSValue value)
    {
        if (!value.isInt32() || static_cast<uint32_t>(value.asInt32()) > 255)
            return false;
        i.set(LOAD_SMALL_INT, value.asInt32());
        return true;
    }

    static bool useCommonConstant(Instruction& i, JSValue value)
    {
        int index = value == None ? CONSTANT_NONE : value == True ? CONSTANT_TRUE : value == False ? CONSTANT_FALSE : value == jsNumber(-1) ? CONSTANT_MINUS_ONE
            : value.isString() && !asString(value)->length() ? CONSTANT_EMPTY_STR : -1;
        if (index >= 0)
            i.set(LOAD_COMMON_CONSTANT, index);
        return index >= 0;
    }

    bool makeLoadConstant(Instruction& i, JSValue value)
    {
        TRY(value);
        if (!useSmallInt(i, value) && !useCommonConstant(i, value))
            i.set(LOAD_CONST, TRY(addConstant(isBytes(value) && !*length(value) ? emptyBytes() : value)));
        return true;
    }

    static bool findConstantLoads(BasicBlock* b, int before, std::span<Instruction*> loads)
    {
        size_t missing = loads.size();
        for (int i = before - 1; i >= 0 && missing; --i) {
            if (b->code[i].op == NOP)
                continue;
            if (!loadsConstant(b->code[i].op))
                return false;
            loads[--missing] = &b->code[i];
        }
        return !missing;
    }

    PyTuple* takeConstants(std::span<Instruction*> loads)
    {
        PyTuple* result = newTuple(loads.size());
        for (size_t i = 0; i < loads.size(); ++i) {
            result->set(i, constantOf(loads[i]));
            loads[i]->erase();
        }
        return result;
    }

    bool foldSequence(BasicBlock* b, int index, Op next)
    {
        Instruction& build = b->code[index];
        bool containsOrIterates = next == GET_ITER || next == CONTAINS_OP;
        if (build.arg > stackUseGuideline || (build.op != BUILD_TUPLE && build.arg < 3 && !containsOrIterates))
            return true;
        std::array<Instruction*, stackUseGuideline> storage;
        auto loads = std::span { storage }.first(build.arg);
        if (!findConstantLoads(b, index, loads)) {
            if (containsOrIterates && build.op == BUILD_LIST)
                build.op = BUILD_TUPLE;
            return true;
        }
        PyTuple* items = takeConstants(loads);
        int constant = TRY(addConstant(build.op == BUILD_SET ? JSValue(newFrozenSet(items)) : JSValue(items)));
        if (containsOrIterates || build.op == BUILD_TUPLE) {
            build.set(LOAD_CONST, constant);
            return true;
        }
        b->code[index - 2].location = build.location;
        b->code[index - 2].set(build.op);
        b->code[index - 1].set(LOAD_CONST, constant);
        build.set(build.op == BUILD_LIST ? LIST_EXTEND : SET_UPDATE, 1);
        return true;
    }

    // BUILD_LIST 0 (LOAD_CONST LIST_APPEND 1)*
    bool foldAppends(BasicBlock* b, int index)
    {
        Instruction& target = b->code[index];
        bool expectAppend = target.op == CALL_INTRINSIC_1;
        bool isSet = target.op == SET_ADD;
        Vector<Instruction*> loads;
        for (int position = index - 1; position >= 0; --position) {
            Instruction& i = b->code[position];
            if (i.op == NOP)
                continue;
            if (i.op == (isSet ? BUILD_SET : BUILD_LIST) && !i.arg) {
                if (!expectAppend)
                    return true;
                loads.reverse();
                PyTuple* items = takeConstants(loads.mutableSpan());
                for (int end = index + (target.op != CALL_INTRINSIC_1); position < end; ++position) {
                    if (b->code[position].op != NOP)
                        b->code[position].erase();
                }
                return makeLoadConstant(target, isSet ? JSValue(newFrozenSet(items)) : JSValue(items));
            }
            if (expectAppend ? i.op != (isSet ? SET_ADD : LIST_APPEND) || i.arg != 1 : !loadsConstant(i.op))
                return true;
            if (!expectAppend)
                loads.append(&i);
            expectAppend = !expectAppend;
        }
        return true;
    }

    bool foldOperator(BasicBlock* b, int index)
    {
        Instruction& i = b->code[index];
        std::array<Instruction*, 2> storage;
        auto operands = std::span { storage }.first(i.op == BINARY_OP ? 2 : 1);
        if (!findConstantLoads(b, index, operands))
            return true;
        JSValue left = constantOf(operands.front());
        JSValue right = constantOf(operands.back());
        if (i.op == BINARY_OP ? isTooLargeToFold(left, i.arg, right) : i.op == UNARY_INVERT && left.isBoolean())
            return true;
        JSValue result = i.op == BINARY_OP ? binaryOperation(i.arg, left, right) : i.op == UNARY_NEGATIVE ? negative(left) : i.op == UNARY_INVERT ? invert(left)
            : i.op == UNARY_NOT ? jsBoolean(!TRY(isTrue(left))) : positive(left);
        if (!result) {
            TRY(!errorMatches(ty().KeyboardInterrupt));
            clearError();
            return true;
        }
        for (Instruction* operand : operands)
            operand->erase();
        return makeLoadConstant(i, result);
    }

    bool optimizeConstantLoads(BasicBlock* b)
    {
        Op op = CACHE;
        int arg = 0;
        for (int index = 0; index < b->size(); ++index) {
            Instruction& i = b->code[index];
            if (i.op == LOAD_CONST)
                useSmallInt(i, constantOf(&i));
            if (op != LOAD_CONST || i.op != COPY || i.arg != 1) {
                op = i.op;
                arg = i.arg;
            }
            if (!loadsConstant(op))
                continue;
            switch (Op next = b->opAt(index + 1)) {
            case POP_JUMP_IF_FALSE:
            case POP_JUMP_IF_TRUE:
                i.set(NOP);
                [[fallthrough]];
            case JUMP_IF_FALSE:
            case JUMP_IF_TRUE:
                b->code[index + 1].set(TRY(isTrue(constantOf(op, arg))) == (next == POP_JUMP_IF_TRUE || next == JUMP_IF_TRUE) ? JUMP : NOP);
                break;
            case IS_OP: {
                if (constantOf(op, arg) != None)
                    break;
                int jump = index + 2;
                if (b->opAt(jump) == TO_BOOL)
                    b->code[jump++].set(NOP);
                if (b->opAt(jump) != POP_JUMP_IF_FALSE && b->opAt(jump) != POP_JUMP_IF_TRUE)
                    break;
                b->code[jump].op = !!b->code[index + 1].arg != (b->code[jump].op == POP_JUMP_IF_FALSE) ? POP_JUMP_IF_NOT_NONE : POP_JUMP_IF_NONE;
                i.set(NOP);
                b->code[index + 1].set(NOP);
                break;
            }
            case TO_BOOL:
                i.set(NOP);
                b->code[index + 1].set(LOAD_CONST, unit.addConstant(jsBoolean(TRY(isTrue(constantOf(op, arg))))));
                break;
            default:
                break;
            }
            if (i.op == LOAD_CONST)
                useCommonConstant(i, constantOf(&i));
        }
        return true;
    }

    // Replaces a run of SWAPs by the shortest one with the same effect.
    static void minimizeSwaps(BasicBlock* b, int& index)
    {
        Instruction* run = &b->code[index];
        int depth = run[0].arg;
        int length = 1;
        bool more = false;
        for (; index + length < b->size() && (run[length].op == SWAP || run[length].op == NOP); ++length) {
            depth = std::max(depth, run[length].arg);
            more |= run[length].op == SWAP;
        }
        if (!more)
            return;
        Vector<int, 16> stack(depth, [](size_t i) { return static_cast<int>(i); });
        for (int i = 0; i < length; ++i) {
            if (run[i].op == SWAP)
                std::swap(stack[0], stack[run[i].arg - 1]);
        }
        constexpr int visited = -1;
        int current = length - 1;
        for (int i = 0; i < depth; ++i) {
            if (stack[i] == visited || stack[i] == i)
                continue;
            for (int j = i; j != visited; j = std::exchange(stack[j], visited)) {
                if (j)
                    run[current--].set(SWAP, j + 1);
            }
        }
        while (current >= 0)
            run[current--].set(NOP);
        index += length - 1;
    }

    static void applyStaticSwaps(BasicBlock* b, int index)
    {
        auto storesTo = [&](int i) { return b->code[i].op == STORE_FAST || b->code[i].op == STORE_FAST_MAYBE_NULL ? b->code[i].arg : -1; };
        auto isSwappable = [&](int i) { return storesTo(i) >= 0 || b->code[i].op == POP_TOP; };
        auto nextSwappable = [&](int i, int line) {
            while (++i < b->size() && (line < 0 || b->code[i].line() == line)) {
                if (b->code[i].op != NOP)
                    return isSwappable(i) ? i : -1;
            }
            return -1;
        };
        for (; index >= 0; --index) {
            Instruction& swap = b->code[index];
            if (swap.op != SWAP) {
                if (swap.op == NOP || isSwappable(index))
                    continue;
                return;
            }
            int j = nextSwappable(index, -1);
            int k = j;
            for (int count = swap.arg - 1; k >= 0 && count > 0; --count)
                k = nextSwappable(k, b->code[j].line());
            if (k < 0 || (storesTo(j) >= 0 && storesTo(j) == storesTo(k)))
                return;
            for (int i = j + 1; i < k; ++i) {
                if (storesTo(i) >= 0 && (storesTo(i) == storesTo(j) || storesTo(i) == storesTo(k)))
                    return;
            }
            swap.set(NOP);
            std::swap(b->code[j], b->code[k]);
        }
    }

    bool optimizeBlock(BasicBlock* b)
    {
        for (int index = 0; index < b->size(); ++index) {
            Instruction& i = b->code[index];
            Op op = i.op;
            Op next = b->opAt(index + 1);
            Op targetOp = i.isJump() ? i.target->code[0].op : NOP;
            auto threadJump = [&](Op newOp) {
                Instruction target = i.target->code[0];
                if (i.target == target.target)
                    return;
                i.set(NOP);
                target.op = newOp;
                b->code.append(target);
            };
            auto mergeIntoNext = [&](Op newOp, int newArg) {
                i.set(NOP);
                b->code[index + 1].set(newOp, newArg);
            };
            switch (op) {
            case BUILD_TUPLE:
                if (next == UNPACK_SEQUENCE && i.arg == b->code[index + 1].arg && i.arg >= 1 && i.arg <= 3) {
                    mergeIntoNext(SWAP, i.arg);
                    break;
                }
                [[fallthrough]];
            case BUILD_LIST:
            case BUILD_SET:
                TRY(foldSequence(b, index, next));
                break;
            case POP_JUMP_IF_NOT_NONE:
            case POP_JUMP_IF_NONE:
            case POP_JUMP_IF_FALSE:
            case POP_JUMP_IF_TRUE:
                if (targetOp == JUMP)
                    threadJump(op);
                break;
            case JUMP_IF_FALSE:
            case JUMP_IF_TRUE:
                if (targetOp == JUMP || targetOp == op)
                    threadJump(op);
                else if (targetOp == JUMP_IF_FALSE || targetOp == JUMP_IF_TRUE) {
                    i.target = i.target->next;
                    --index;
                }
                break;
            case JUMP:
            case JUMP_NO_INTERRUPT:
                if (targetOp == JUMP || targetOp == JUMP_NO_INTERRUPT)
                    threadJump(targetOp == JUMP ? JUMP : op);
                break;
            case STORE_FAST:
                if (next == STORE_FAST && i.arg == b->code[index + 1].arg && i.line() == b->code[index + 1].line())
                    i.set(POP_TOP);
                break;
            case SWAP:
                if (i.arg == 1)
                    i.set(NOP);
                break;
            case LOAD_GLOBAL:
                if (next == PUSH_NULL && !(i.arg & 1)) {
                    i.arg |= 1;
                    b->code[index + 1].set(NOP);
                }
                break;
            case COMPARE_OP:
                if (next == TO_BOOL)
                    mergeIntoNext(op, i.arg | 16);
                break;
            case CONTAINS_OP:
            case IS_OP:
                if (next == TO_BOOL || next == UNARY_NOT)
                    mergeIntoNext(op, i.arg ^ (next == UNARY_NOT));
                break;
            case TO_BOOL:
                if (next == TO_BOOL)
                    i.set(NOP);
                break;
            case UNARY_NOT:
                if (next == TO_BOOL || next == UNARY_NOT) {
                    mergeIntoNext(next == TO_BOOL ? UNARY_NOT : NOP, 0);
                    break;
                }
                [[fallthrough]];
            case UNARY_INVERT:
            case UNARY_NEGATIVE:
            case BINARY_OP:
                TRY(foldOperator(b, index));
                break;
            case CALL_INTRINSIC_1:
                if (i.arg == INTRINSIC_LIST_TO_TUPLE) {
                    TRY(foldAppends(b, index));
                    if (i.op == CALL_INTRINSIC_1 && next == GET_ITER)
                        i.set(NOP);
                } else if (i.arg == INTRINSIC_UNARY_POSITIVE)
                    TRY(foldOperator(b, index));
                break;
            case LIST_APPEND:
            case SET_ADD:
                if (i.arg == 1 && (next == GET_ITER || next == CONTAINS_OP))
                    TRY(foldAppends(b, index));
                break;
            default:
                break;
            }
        }
        for (int index = 0; index < b->size(); ++index) {
            if (b->code[index].op == SWAP) {
                minimizeSwaps(b, index);
                applyStaticSwaps(b, index);
            }
        }
        return true;
    }

    void removeUnusedConstants()
    {
        if (unit.constants.isEmpty())
            return;
        Vector<int, 16> newIndex(FillWith { }, unit.constants.size(), -1);
        newIndex[0] = 0;
        auto forEachLoad = [&](auto function) {
            FOR_EACH_BLOCK(b) {
                for (auto& i : b->code) {
                    if (i.op == LOAD_CONST)
                        function(i);
                }
            }
        };
        forEachLoad([&](auto& i) { newIndex[i.arg] = 0; });
        int used = 0;
        for (size_t i = 0; i < newIndex.size(); ++i) {
            if (!newIndex[i])
                unit.constants[newIndex[i] = used++] = unit.constants[i];
        }
        unit.constants.shrink(used);
        forEachLoad([&](auto& i) { i.arg = newIndex[i.arg]; });
    }

    void addUnsafeLocals(BasicBlock* b, uint64_t mask)
    {
        if (mask & ~b->unsafeLocals) {
            b->unsafeLocals |= mask;
            push(b);
        }
    }

    void scanForUnsafeLocals(BasicBlock* b)
    {
        uint64_t unsafe = b->unsafeLocals;
        for (auto& i : b->code) {
            if (i.handler)
                addUnsafeLocals(i.handler, unsafe);
            if (!has(i.op, HasLocal) || i.arg >= 64)
                continue;
            uint64_t bit = 1ULL << i.arg;
            if (i.op == LOAD_FAST && unsafe & bit)
                i.op = LOAD_FAST_CHECK;
            if (i.op == DELETE_FAST || i.op == LOAD_FAST_AND_CLEAR || i.op == STORE_FAST_MAYBE_NULL)
                unsafe |= bit;
            else if (i.op == STORE_FAST || i.op == LOAD_FAST_CHECK)
                unsafe &= ~bit;
        }
        if (b->next && b->fallsThrough())
            addUnsafeLocals(b->next, unsafe);
        if (Instruction* jump = b->jump())
            addUnsafeLocals(jump->target, unsafe);
    }

    void checkLoadsOfUninitializedLocals()
    {
        int count = unit.varnames.size();
        if (!count)
            return;
        if (count > 64) {
            Vector<BasicBlock*> safeIn(FillWith { }, count, nullptr);
            FOR_EACH_BLOCK(b) {
                for (auto& i : b->code) {
                    if (i.arg < 64)
                        continue;
                    if (i.op == DELETE_FAST || i.op == LOAD_FAST_AND_CLEAR || i.op == STORE_FAST_MAYBE_NULL)
                        safeIn[i.arg] = nullptr;
                    else if ((i.op == STORE_FAST || i.op == LOAD_FAST) && std::exchange(safeIn[i.arg], b) != b && i.op == LOAD_FAST)
                        i.op = LOAD_FAST_CHECK;
                }
            }
        }
        startTraversal();
        for (int i = unit.parameterCount; i < std::min(count, 64); ++i)
            addUnsafeLocals(entry, 1ULL << i);
        FOR_EACH_BLOCK(b)
            scanForUnsafeLocals(b);
        while (!worklist.isEmpty()) {
            worklist.last()->visited = false;
            scanForUnsafeLocals(worklist.takeLast());
        }
    }

    void insertSuperinstructions()
    {
        FOR_EACH_BLOCK(b) {
            for (int index = 0; index + 1 < b->size(); ++index) {
                Instruction& first = b->code[index];
                Instruction& second = b->code[index + 1];
                Op combined = first.op == LOAD_FAST && second.op == LOAD_FAST ? LOAD_FAST_LOAD_FAST : first.op != STORE_FAST ? NOP
                    : second.op == LOAD_FAST ? STORE_FAST_LOAD_FAST : second.op == STORE_FAST ? STORE_FAST_STORE_FAST : NOP;
                if (combined == NOP || (first.line() >= 0 && second.line() >= 0 && first.line() != second.line()) || first.arg >= 16 || second.arg >= 16)
                    continue;
                first.set(combined, first.arg << 4 | second.arg);
                second.set(NOP);
            }
        }
        FOR_EACH_BLOCK(b)
            removeRedundantNops(b);
    }

    void pushColdBlocksToEnd()
    {
        auto flood = [&](bool BasicBlock::* mark) {
            while (!worklist.isEmpty()) {
                BasicBlock* b = worklist.takeLast();
                b->*mark = true;
                if (b->next && b->fallsThrough())
                    push(b->next);
                if (Instruction* jump = b->jump())
                    push(jump->target);
            }
        };
        startTraversal();
        push(entry);
        flood(&BasicBlock::warm);
        FOR_EACH_BLOCK(b) {
            if (b->isHandler)
                push(b);
        }
        if (worklist.isEmpty())
            return;
        flood(&BasicBlock::cold);

        BasicBlock* firstCold = nullptr;
        BasicBlock** coldTail = &firstCold;
        BasicBlock** tail = &entry;
        for (BasicBlock* b = entry; b;) {
            if (b->cold && b->fallsThrough() && b->next && b->next->warm) {
                BasicBlock* jump = insertAfter(b);
                jump->code.append({ JUMP_NO_INTERRUPT, 0, noLocation, jump->next });
                jump->cold = true;
                jump->predecessors = 1;
            }
            auto& link = b->cold ? coldTail : tail;
            *link = b;
            link = &b->next;
            b = b->next;
        }
        *coldTail = nullptr;
        *tail = firstCold;
        removeRedundantNopsAndJumps();
    }

    void lowerConditionalJumps()
    {
        FOR_EACH_BLOCK(b) {
            Instruction* last = b->last();
            if (last && (last->op == JUMP_IF_FALSE || last->op == JUMP_IF_TRUE)) {
                Instruction jump = b->code.takeLast();
                b->code.append({ COPY, 1, jump.location, nullptr, jump.handler });
                b->code.append({ TO_BOOL, 0, jump.location, nullptr, jump.handler });
                jump.op = jump.op == JUMP_IF_FALSE ? POP_JUMP_IF_FALSE : POP_JUMP_IF_TRUE;
                b->code.append(jump);
            }
        }
    }

    int calculateStackDepth()
    {
        FOR_EACH_BLOCK(b)
            b->startDepth = -1;
        auto reach = [&](BasicBlock* block, int depth) {
            ASSERT(block->startDepth < 0 || block->startDepth == depth);
            if (std::exchange(block->startDepth, depth) < 0)
                worklist.append(block);
        };
        int maxDepth = 0;
        reach(entry, 0);
        while (!worklist.isEmpty()) {
            BasicBlock* b = worklist.takeLast();
            int depth = b->startDepth;
            for (auto& i : b->code) {
                auto effect = stackEffect(i.op, i.arg);
                maxDepth = std::max(maxDepth, depth);
                if (i.hasTarget() && i.op != END_ASYNC_FOR)
                    reach(i.target, depth + effect.pushed - effect.popped);
                if (!isBlockPush(i.op))
                    depth += effect.pushed - effect.popped;
            }
            if (b->next && b->fallsThrough())
                reach(b->next, depth);
        }
        return maxDepth;
    }

    void lowerCellsAndPseudoInstructions()
    {
        Vector<int, 8> offsets;
        int next = unit.varnames.size();
        for (auto& cell : unit.cellvars) {
            int* local = unit.varnames.find(cell.name);
            offsets.append(local ? *local : next++);
        }
        auto cells = offsets;
        std::ranges::sort(cells);
        for (int i = 0; i < unit.freevars.size(); ++i)
            offsets.append(next++);
        FOR_EACH_BLOCK(b) {
            for (auto& i : b->code) {
                if (has(i.op, HasFree) || i.op == LOAD_CLOSURE || i.op == LOAD_DEREF)
                    i.arg = offsets[i.arg];
                if (isBlockPush(i.op))
                    i.set(NOP);
                else if (i.op == LOAD_CLOSURE)
                    i.op = LOAD_FAST;
                else if (i.op == STORE_FAST_MAYBE_NULL)
                    i.op = STORE_FAST;
            }
        }
        Vector<Instruction, 6> prefix;
        if (unit.freevars.size())
            prefix.append({ COPY_FREE_VARS, unit.freevars.size(), noLocation });
        for (int cell : cells)
            prefix.append({ MAKE_CELL, cell, noLocation });
        entry->code.insertVector(0, prefix);
        removeRedundantNopsAndJumps();
    }

    void normalizeJumps()
    {
        startTraversal();
        FOR_EACH_BLOCK(b) {
            b->visited = true;
            Instruction* last = b->last();
            if (!last || !isConditionalJump(last->op))
                continue;
            Instruction notTaken { NOT_TAKEN, 0, last->location, nullptr, last->handler };
            if (!last->target->visited) {
                b->code.append(notTaken);
                continue;
            }
            BasicBlock* backwards = insertAfter(b);
            backwards->code.append(notTaken);
            backwards->code.append({ JUMP, 0, last->location, last->target, last->handler });
            backwards->startDepth = last->target->startDepth;
            last->op = static_cast<Op>(static_cast<int>(POP_JUMP_IF_FALSE) + static_cast<int>(POP_JUMP_IF_TRUE) - static_cast<int>(last->op));
            last->target = backwards->next;
        }
    }

    // LOAD_FAST_BORROW: nothing stores to the local before the value is consumed.
    void markBorrowedLoads()
    {
        struct Reference {
            int instruction { -1 };
            int local { -1 };
        };
        Vector<Reference, 32> stack;
        Vector<bool, 64> mustOwn;
        auto own = [&](Reference reference) {
            if (reference.instruction >= 0)
                mustOwn[reference.instruction] = true;
        };
        auto kill = [&](int local) {
            for (auto reference : stack) {
                if (reference.local == local)
                    own(reference);
            }
        };
        auto store = [&](int local) {
            own(stack.takeLast());
            kill(local);
        };
        startTraversal();
        push(entry);
        while (!worklist.isEmpty()) {
            BasicBlock* b = worklist.takeLast();
            mustOwn.fill(false, b->size());
            stack.fill({ }, b->startDepth);
            for (int index = 0; index < b->size(); ++index) {
                auto& i = b->code[index];
                auto [popped, pushed] = stackEffect(i.op, i.arg);
                bool keepsTop = false;
                switch (i.op) {
                case DELETE_FAST:
                    kill(i.arg);
                    continue;
                case LOAD_FAST_AND_CLEAR:
                    kill(i.arg);
                    [[fallthrough]];
                case LOAD_FAST:
                    stack.append({ index, i.arg });
                    continue;
                case LOAD_FAST_LOAD_FAST:
                    stack.append({ index, i.arg >> 4 });
                    stack.append({ index, i.arg & 15 });
                    continue;
                case STORE_FAST:
                    store(i.arg);
                    continue;
                case STORE_FAST_LOAD_FAST:
                    store(i.arg >> 4);
                    stack.append({ index, i.arg & 15 });
                    continue;
                case STORE_FAST_STORE_FAST:
                    store(i.arg >> 4);
                    store(i.arg & 15);
                    continue;
                case COPY:
                    stack.append(Reference { stack[stack.size() - i.arg] });
                    continue;
                case SWAP:
                    std::swap(stack[stack.size() - i.arg], stack.last());
                    continue;
                case FORMAT_SIMPLE:
                case GET_ANEXT:
                case GET_ITER:
                case GET_LEN:
                case IMPORT_FROM:
                case MATCH_KEYS:
                case MATCH_MAPPING:
                case MATCH_SEQUENCE:
                case WITH_EXCEPT_START:
                case FOR_ITER:
                    pushed -= std::exchange(popped, 0);
                    break;
                case DICT_MERGE:
                case DICT_UPDATE:
                case LIST_APPEND:
                case LIST_EXTEND:
                case MAP_ADD:
                case RERAISE:
                case SET_ADD:
                case SET_UPDATE:
                    popped -= std::exchange(pushed, 0);
                    break;
                case CHECK_EXC_MATCH:
                case SEND:
                    popped = pushed = 1;
                    break;
                case LOAD_ATTR:
                case LOAD_SUPER_ATTR:
                    keepsTop = i.arg & 1;
                    break;
                case END_SEND:
                case SET_FUNCTION_ATTRIBUTE:
                case LOAD_SPECIAL:
                case PUSH_EXC_INFO:
                    keepsTop = true;
                    break;
                default:
                    break;
                }
                if (i.isJump())
                    push(i.target);
                Reference top = keepsTop ? stack.last() : Reference { };
                stack.shrink(stack.size() - popped);
                stack.grow(stack.size() + pushed);
                if (keepsTop)
                    stack.last() = top;
            }
            if (b->fallsThrough())
                push(b->next);
            std::ranges::for_each(stack, own);
            for (int index = 0; index < b->size(); ++index) {
                Op& op = b->code[index].op;
                if (!mustOwn[index] && (op == LOAD_FAST || op == LOAD_FAST_LOAD_FAST))
                    op = op == LOAD_FAST ? LOAD_FAST_BORROW : LOAD_FAST_BORROW_LOAD_FAST_BORROW;
            }
        }
    }

    bool optimize(bool isWanted = true)
    {
        build();
        labelExceptionTargets();
        TRY_OR(return true, isWanted);
        inlineSmallOrLinelessBlocks();
        removeUnreachable();
        resolveLineNumbers();
        FOR_EACH_BLOCK(b)
            TRY(optimizeConstantLoads(b));
        FOR_EACH_BLOCK(b)
            TRY(optimizeBlock(b));
        removeRedundantNopsAndPairs();
        removeUnreachable();
        removeRedundantNopsAndJumps();
        removeUnusedConstants();
        checkLoadsOfUninitializedLocals();
        insertSuperinstructions();
        pushColdBlocksToEnd();
        resolveLineNumbers();
        return true;
    }
};

struct Assembler {
    Vector<Instruction*, 64> code;
    Vector<int, 64> offsets;
    Vector<uint8_t, 256> bytecode;
    Vector<uint8_t, 128> lineTable;
    Vector<uint8_t, 32> exceptionTable;

    void resolveJumps(BasicBlock* entry)
    {
        FOR_EACH_BLOCK(b) {
            b->firstIndex = code.size();
            for (auto& i : b->code)
                code.append(&i);
        }
        int count = code.size();
        for (int index = 0; index < count; ++index) {
            Instruction& i = *code[index];
            if (!i.isJump())
                continue;
            i.arg = i.target->firstIndex;
            if (i.op == JUMP || i.op == JUMP_NO_INTERRUPT)
                i.op = i.arg > index ? JUMP_FORWARD : i.op == JUMP ? JUMP_BACKWARD : JUMP_BACKWARD_NO_INTERRUPT;
        }
        offsets.fill(0, count + 1);
        for (bool changed = true; std::exchange(changed, false);) {
            for (int index = 0; index < count; ++index)
                offsets[index + 1] = offsets[index] + code[index]->size();
            for (int index = 0; index < count; ++index) {
                Instruction& i = *code[index];
                if (!i.isJump())
                    continue;
                constexpr int sendToEndSend = 6;
                i.arg = std::abs(offsets[index + 1] - offsets[i.target->firstIndex]) - (i.op == END_ASYNC_FOR ? sendToEndSend : 0);
                changed |= i.size() != offsets[index + 1] - offsets[index];
            }
        }
    }

    void emitBytecode()
    {
        bytecode.fill(0, offsets.last() * 2);
        uint8_t* cursor = bytecode.begin();
        for (Instruction* i : code) {
            for (int shift = (i->size() - cacheEntries(i->op) - 1) * 8; shift >= 0; shift -= 8) {
                *cursor++ = static_cast<uint8_t>(shift ? EXTENDED_ARG : i->op);
                *cursor++ = i->arg >> shift;
            }
            cursor += cacheEntries(i->op) * 2;
        }
    }

    void emitLineTable(int line)
    {
        auto varint = [&](unsigned value) {
            for (; value >= 64; value >>= 6)
                lineTable.append(64 | (value & 63));
            lineTable.append(value);
        };
        auto signedVarint = [&](int value) { varint(value < 0 ? (0u - value) << 1 | 1 : static_cast<unsigned>(value) << 1); };
        auto entry = [&](const Location& location, int size) {
            auto start = [&](int kind) { lineTable.append(128 | kind << 3 | (size - 1)); };
            if (location.lineno == noLocation.lineno)
                return start(LOCATION_NONE);
            int delta = location.lineno - std::exchange(line, location.lineno);
            int column = location.col_offset;
            int endColumn = location.end_col_offset;
            bool oneLine = location.end_lineno == location.lineno;
            if (column < 0 || endColumn < 0) {
                if (oneLine || location.end_lineno < 0) {
                    start(LOCATION_NO_COLUMNS);
                    return signedVarint(delta);
                }
            } else if (oneLine && !delta && column < 80 && endColumn - column < 16 && endColumn >= column) {
                start(LOCATION_SHORT0 + (column >> 3));
                return lineTable.append((column & 7) << 4 | (endColumn - column));
            } else if (oneLine && delta >= 0 && delta < 3 && column < 128 && endColumn < 128) {
                start(LOCATION_ONE_LINE0 + delta);
                lineTable.append(column);
                return lineTable.append(endColumn);
            }
            start(LOCATION_LONG);
            signedVarint(delta);
            varint(location.end_lineno - location.lineno);
            varint(column + 1);
            varint(endColumn + 1);
        };
        for (size_t index = code.size(); index--;) {
            if (code[index]->location == nextLocation)
                code[index]->location = code[index]->isJump() || isScopeExit(code[index]->op) ? noLocation : code[index + 1]->location;
        }
        for (size_t begin = 0, end; begin < code.size(); begin = end) {
            for (end = begin + 1; end < code.size() && code[end]->location == code[begin]->location;)
                ++end;
            for (int size = offsets[end] - offsets[begin]; size > 0; size -= 8)
                entry(code[begin]->location, std::min(size, 8));
        }
    }

    void emitExceptionTable()
    {
        auto item = [&](int value, int startBit = 0) {
            for (int shift = 24; shift; shift -= 6) {
                if (value >= 1 << shift)
                    exceptionTable.append(((value >> shift) & 63) | 64 | std::exchange(startBit, 0));
            }
            exceptionTable.append((value & 63) | startBit);
        };
        auto handlerIndex = [&](size_t index) { return code[index]->handler ? code[index]->handler->firstIndex : -1; };
        for (size_t begin = 0, end; begin < code.size(); begin = end) {
            for (end = begin + 1; end < code.size() && handlerIndex(end) == handlerIndex(begin);)
                ++end;
            if (BasicBlock* handler = code[begin]->handler) {
                item(offsets[begin], 128);
                item(offsets[end] - offsets[begin]);
                item(offsets[handler->firstIndex]);
                item((handler->startDepth - 1 - handler->preserveLasti) << 1 | handler->preserveLasti);
            }
        }
    }
};

} // namespace

PyCode* optimizeAndAssemble(CodeUnit& unit, ConstantCache& cache, int flags, JSValue filename, bool optimizes)
{
    FlowGraph graph { unit, cache };
    TRY(graph.optimize(optimizes));
    graph.lowerConditionalJumps();
    int stackSize = graph.calculateStackDepth();
    graph.lowerCellsAndPseudoInstructions();
    graph.normalizeJumps();
    graph.markBorrowedLoads();
    Assembler assembler;
    assembler.resolveJumps(graph.entry);
    assembler.emitBytecode();
    assembler.emitLineTable(unit.firstLine);
    assembler.emitExceptionTable();

    Vector<JSValue, 16> localNames;
    Vector<uint8_t, 16> localKinds;
    localKinds.appendUsingFunctor(unit.positionalOnlyCount, [](size_t) { return CO_FAST_ARG_POS; });
    localKinds.appendUsingFunctor(unit.argCount, [](size_t) { return CO_FAST_ARG_POS | CO_FAST_ARG_KW; });
    localKinds.appendUsingFunctor(unit.keywordOnlyCount, [](size_t) { return CO_FAST_ARG_KW; });
    if (flags & CO_VARARGS)
        localKinds.append(CO_FAST_ARG_VAR | CO_FAST_ARG_POS);
    if (flags & CO_VARKEYWORDS)
        localKinds.append(CO_FAST_ARG_VAR | CO_FAST_ARG_KW);
    auto addLocal = [&](JSString* name, int kind) {
        if (localKinds.size() == localNames.size())
            localKinds.append(0);
        localKinds[localNames.size()] |= kind;
        localNames.append(name);
    };
    for (auto [name, index] : unit.varnames)
        addLocal(name, CO_FAST_LOCAL | (unit.hiddenFast.contains(name) ? CO_FAST_HIDDEN : 0) | (unit.cellvars.contains(name) ? CO_FAST_CELL : 0));
    for (auto [name, index] : unit.cellvars) {
        if (!unit.varnames.contains(name))
            addLocal(name, CO_FAST_CELL);
    }
    for (auto [name, index] : unit.freevars)
        addLocal(name, CO_FAST_FREE);
    Vector<JSValue, 16> names;
    for (auto [name, index] : unit.names)
        names.append(name);

    auto shared = [&](JSValue value) { return value ? cache.merge(value, false) : value; };
    return PyCode::create({
        .filename = filename,
        .name = unit.name,
        .qualname = unit.qualname ? unit.qualname : unit.name,
        .flags = flags,
        .code = TRY(newBytes(assembler.bytecode.span())),
        .firstLine = unit.firstLine,
        .lineTable = asBytesObject(TRY(shared(newBytes(assembler.lineTable.span())))),
        .constants = asTuple(TRY(shared(newTuple(unit.constants.span())))),
        .names = asTuple(TRY(shared(newTuple(names.span())))),
        .localNames = newTuple(localNames.span()),
        .localKinds = TRY(newBytes(localKinds.span())),
        .argCount = unit.positionalOnlyCount + unit.argCount,
        .positionalOnlyCount = unit.positionalOnlyCount,
        .keywordOnlyCount = unit.keywordOnlyCount,
        .stackSize = stackSize,
        .exceptionTable = TRY(newBytes(assembler.exceptionTable.span())),
    });
}

PY_TYPE(sequence, "InstructionSequence", PyInstructionSequence, object)
PyInstructionSequence* PyInstructionSequence::create()
{
    auto* self = make<PyInstructionSequence>(TYPE(sequence));
    return self->nested = newList(), self;
}
EXPORT(_PyInstructionSequence_New, PyInstructionSequence::create)
NEW(sequence, "()")(PyType*) { return PyInstructionSequence::create(); }
DEF(sequence, new_label)(PyInstructionSequence* self) { return self->labels.append(-1), pyInt(self->labels.size()); }
DEF(sequence, use_label)(PyInstructionSequence* self, int label) { return self->labels.grow(std::max<size_t>(self->labels.size(), label + 1)), self->labels[label] = self->instructions.size(), None; }
DEF(sequence, addop)(PyInstructionSequence* self, int op, int arg, int line, int endLine, int column, int endColumn) { return self->instructions.append({ static_cast<Op>(op), arg, { line, column, endLine, endColumn } }), None; }
DEF(sequence, add_nested)(PyInstructionSequence* self, JSValue nested) { return isExactly(nested, TYPE(sequence)) ? noneIf(self->nested->append(nested)) : typeError("expected an instruction sequence, not %T", JSValue(typeOf(nested))); }
DEF(sequence, get_nested)(PyInstructionSequence* self) { return self->nested.get(); }
DEF(sequence, get_instructions)(PyInstructionSequence* self)
{
    PyList* result = newList();
    for (auto [op, arg, at] : self->instructions)
        result->append(tupleOf(pyInt(static_cast<int>(op)), !has(op, HasArg) ? None : pyInt(Instruction { op }.hasTarget() && !self->labels.isEmpty() ? self->labels[arg] : arg), pyInt(at.lineno), pyInt(at.end_lineno), pyInt(at.col_offset), pyInt(at.end_col_offset)));
    return result;
}
API(_PyCompile_OptimizeCfg)(JSValue sequence, JSValue constants, int localCount) -> JSValue
{
    TRY((isExactly(sequence, TYPE(sequence)) || valueError("expected an instruction sequence")) && (isList(constants) || typeError("consts must be a list")));
    AST::Arena arena;
    ConstantCache cache(arena);
    CodeUnit unit { .firstLine = 1 };
    PyInstructionSequence::copy(*as<PyInstructionSequence>(sequence), unit);
    for (JSValue value : asList(constants)->span() | std::views::transform(canonical))
        unit.constantIndices.add(JSValue::encode(value), unit.constants.size()), unit.constants.append(value);
    for (auto [op, arg, at] : unit.instructions)
        TRY(op != LOAD_CONST || isValidIndex(arg, unit.constants.size()) || valueError("LOAD_CONST index %d is out of range for consts (len=%zd)", arg, unit.constants.size()));
    while (localCount--)
        unit.varnames.indexOf(arena.keep(format(".%d", localCount)));
    FlowGraph graph { unit, cache };
    TRY(graph.optimize());
    graph.calculateStackDepth(), graph.markBorrowedLoads();
    auto* result = PyInstructionSequence::create();
    BasicBlock* entry = graph.entry;
    FOR_EACH_BLOCK(b)
        b->firstIndex = result->labels.size(), result->labels.append(0);
    FOR_EACH_BLOCK(b) {
        result->labels[b->firstIndex] = result->instructions.size();
        for (auto& i : b->code)
            result->instructions.append({ i.op, i.hasTarget() ? i.target->firstIndex : i.arg, i.location });
    }
    return setSequenceSlice(constants, 0, ssizeMax, newTuple(unit.constants.span())) ? result : nullptr;
}
struct UnitMetadata {
    JSString *name, *qualname;
    PyDict *constants, *names[5];
    ssize argCount, positionalOnlyCount, keywordOnlyCount;
    int firstLine;
};
API(_PyCompile_Assemble)(UnitMetadata* data, JSString* filename, JSValue sequence) -> PyCode*
{
    TRY(isExactly(sequence, TYPE(sequence)) || typeError("expected an instruction sequence"));
    AST::Arena arena;
    ConstantCache cache(arena);
    CodeUnit unit { .name = data->name, .qualname = data->qualname, .firstLine = data->firstLine };
    unit.argCount = data->argCount, unit.positionalOnlyCount = data->positionalOnlyCount, unit.keywordOnlyCount = data->keywordOnlyCount;
    PyInstructionSequence::copy(*as<PyInstructionSequence>(sequence), unit);
    unit.constants.grow(data->constants->size());
    for (auto [key, index] : *data->constants)
        unit.constants[clampToInt64(index)] = isExactTuple(key) ? asTuple(key)->at(1) : key;
    for (PyDict** dict = data->names; NameMap* map : { &unit.names, &unit.varnames, &unit.cellvars, &unit.freevars, &unit.hiddenFast }) {
        for (auto [name, index] : **dict++)
            map->add(intern(asStr(name)), clampToInt64(index));
    }
    return optimizeAndAssemble(unit, cache, 0, filename, false);
}

#include "PyFlowGraph.inc"

} // namespace JSC::Py
