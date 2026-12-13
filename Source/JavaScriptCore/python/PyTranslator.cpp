#include "config.h"
#include "PyStaticCode.h"

#include "BytecodeStructs.h"
#include "FunctionCodeBlock.h"
#include "FunctionExecutableInlines.h"
#include "JITWorklist.h"
#include "JSInternalFieldObjectImpl.h"
#include "Nodes.h"
#include "UnlinkedCodeBlockGenerator.h"
#include "UnlinkedFunctionCodeBlock.h"
#include "UnlinkedMetadataTableInlines.h"
#include <source_location>

#undef TRY_OR
#define TRY_OR TRY_KEEPING_OR
#include <sanitizer/asan_interface.h>

namespace JSC::Py {

static_assert(JSInternalFieldObjectImpl<>::offsetOfInternalField(0) == sizeof(PyObject));
static_assert(offsetOfGlobalValue == GlobalCell::valueOffset::get() && offsetOfGlobalBindings == GlobalCell::bindingsOffset::get() && offsetOfGlobalIsConstant == __builtin_offsetof(GlobalCell, isConstant));
static_assert(offsetOfRangeStep == PyRange::stepOffset::get() && offsetOfRangeEnd == PyRange::endOffset::get());
static_assert(IsPythonObject >> numberOfInlineBits == 0x8000);
#define FIELD PY_FIELD

static int firstVariable() { return CodeBlock::llintBaselineCalleeSaveSpaceAsVirtualRegisters() + 1; }
static bool firstParameterIsThis(PyCode* code, Form form) { return (form == Form::Method || form == Form::Construct) && code->argCount; }
static int parameterCount(PyCode* code, Form form) { return form == Form::Resume ? 1 : 1 + code->parameterCount() - firstParameterIsThis(code, form); }

VirtualRegister registerOfSlot(PyCode* code, Form form, int slot)
{
    return slot < code->parameterCount() ? virtualRegisterForArgumentIncludingThis(!firstParameterIsThis(code, form) ? slot + 2 : slot + !!slot) : virtualRegisterForLocal(firstVariable() + slot - code->parameterCount());
}

// For the time of a translation.
struct Scratch {
    Scratch() { unused = { }, chunkCount = 0; }
    ~Scratch()
    {
        for (auto& chunk : rt().scratchOfTranslator)
            ASAN_UNPOISON_MEMORY_REGION(chunk.span().data(), chunk.span().size());
        rt().scratchOfTranslator.shrink(1);
    }
    static NEVER_INLINE void takeChunk(size_t size)
    {
        auto& chunks = rt().scratchOfTranslator;
        if (chunkCount == chunks.size())
            chunks.append(MallocSpan<uint8_t>::malloc(std::max(size * !!chunkCount, 64 * KB << std::min(chunkCount, 6U))));
        if ((unused = chunks[chunkCount++].mutableSpan()).size() < size)
            takeChunk(size);
    }
    static void* malloc(size_t size)
    {
        if ((size = roundUpToMultipleOf<8>(size + 8)) > unused.size()) [[unlikely]]
            takeChunk(size);
        auto* result = reinterpret_cast<size_t*>(consumeSpan(unused, size).data());
        return *result = size - 8, result + 1;
    }
    static void* realloc(void* old, size_t size) { return memcpy(malloc(size), old, std::min(size, static_cast<size_t*>(old)[-1])); }
    static void* tryMalloc(size_t size) { return malloc(size); }
    static void* tryRealloc(void* old, size_t size) { return realloc(old, size); }
    static void free(void*) { }
    static constexpr size_t nextCapacity(size_t capacity) { return capacity * 2 + 1; }
    template<typename T> static T& make(T&& value) { return *new (malloc(sizeof(T))) T(WTF::move(value)); }
    static constinit inline thread_local std::span<uint8_t> unused;
    static constinit inline thread_local unsigned chunkCount;
};
template<typename T, size_t inlineCapacity = 0> using List = Vector<T, inlineCapacity, CrashOnOverflow, 16, Scratch>;

static constexpr bool onlyMoves(OpcodeID opcodeID)
{
#define OR(Opcode) || opcodeID == Opcode::opcodeID
    return false FOR_EACH_PY_COUNTING_OPCODE(OR) OR(OpMov) OR(OpGetInternalField) OR(OpPutInternalField) OR(OpPyProfile);
#undef OR
}

// Turns the stack code of `co_code` into JSC bytecode. Each position of the stack has a home register, but an entry
// refers to wherever its value already is until that register is overwritten or control flow merges.
// Instrumented code has the same instructions with others in between, so a running function can move from one to the other.
// Its entries refer to copies of variables, which is where a function goes if one is assigned from outside while the stack refers to it.
class Translator {
public:
    Translator(LinkedCode* linked, Form form, UnlinkedFunctionCodeBlock* codeBlock, JSCell* monitoring)
        : m_linked(linked)
        , m_monitoring(monitoring)
        , m_code(linked->code)
        , m_form(form)
        , m_result(codeBlock)
        , m_codeBlock(vm(), codeBlock)
        , m_variableEnd(firstVariable() + (isResume() ? 0 : m_code->slotCount() - m_code->parameterCount()) + (form == Form::Construct))
        , m_variableCount(m_variableEnd - (isResume() ? 0 : m_code->freeCount) - (form == Form::Construct))
        , m_localCount(m_variableEnd + 2)
    {
        size_t size = m_code->unitCount() + 32;
        m_bytes.grow(size * 4), m_maps.reserveInitialCapacity(size), m_mapSites.reserveInitialCapacity(size / 4), m_locations.reserveInitialCapacity(size / 4);
        m_constants.reserveInitialCapacity(m_code->names->size() * 2 + m_code->constants->size() + 16);
        m_indicesOfConstants.fill(0, std::bit_ceil(m_constants.capacity() * 2));
    }

    bool translate(bool isKnownToBeInvalid)
    {
        constant(m_linked);
        PyTuple* tables = newTuple(5);
        neverCount(tables);
        constant(tables), constant({ });
        m_states.fill(0, m_monitoring ? m_code->unitCount() : 0);
        describeStack(0);
        OpEnter::emit(this);
        if (isKnownToBeInvalid) {
            if (isResume())
                push(sentRegister);
            raise(F::invalidBytecode, constant(m_code));
            return finish(tables);
        }
        decode();
        m_copyCount = isResume() ? 0 : std::min<int>(m_copyCount, m_state.originals.size());
        m_variableEnd += m_copyCount, m_localCount += m_copyCount;
        if (m_form == Form::Construct) {
            m_keptArgumentCount = mayDropArguments() * (m_code->parameterCount() - 1);
            m_variableEnd += m_keptArgumentCount, m_localCount += m_keptArgumentCount;
            OpCreateThis::emit(this, thisRegister, calleeRegister, 0);
            move(instance(), thisRegister);
            m_hiddenVariables.append(instance());
        } else if (size_t siteCount = m_sites.size(); m_monitoring) {
            if (isResume())
                push(sentRegister);
            apply(F::divert, temporary(), 0, empty());
            jump<OpJneqPtr>(outOfLine([this] {
                size_t siteCount = m_sites.size();
                SetForScope ownedParameters(m_ownedParameters, 0);
                SetForScope hiddenVariables(m_hiddenVariables, List<Register, 2> { });
                setHandler(nullptr), push(temporary()), leave(), m_sites.shrink(siteCount);
            }), temporary(), constant(rt().dictSymbol));
            m_state.stack.clear();
            m_sites.shrink(siteCount);
        }
        ownParameters();
        m_phase = 0;
        keepArguments();
        if (!m_isInvalid)
            emitFrom(isResume() ? emitResumePrologue() : 0);
        while (m_earliestPending < std::ssize(m_instructions) && !m_isInvalid) {
            if (Block* block = m_instructions[m_earliestPending++].block; block && block->hasState && block->label.offset < 0) {
                adopt(*block);
                emitFrom(block->index);
            }
        }
        TRY(!m_isInvalid);
        if (isResume())
            finishResumePoints();
        return finish(tables);
    }
    bool finish(PyTuple* tables)
    {
        for (auto& range : m_ranges)
            m_codeBlock.addExceptionHandler({ range.start, range.end, range.handler->catchOffset, HandlerType::Catch });
        tables->set(LinkedCode::Locations, newBytes(asBytes(m_locations.span())));
        PyBytes* maps = TRY(newBytes(8 + m_mapSites.sizeInBytes() + m_maps.sizeInBytes()));
        auto* header = reinterpret_cast<uint32_t*>(maps->data());
        header[0] = m_mapSites.size(), header[1] = m_ownedParameters;
        memcpy(header + 2, m_mapSites.begin(), m_mapSites.sizeInBytes()), memcpy(header + 2 + 2 * m_mapSites.size(), m_maps.begin(), m_maps.sizeInBytes());
        tables->set(LinkedCode::Temporaries, maps);
        if (m_monitoring) {
            tables->set(LinkedCode::Sites, newBytes(asBytes(m_sites.span())));
            tables->set(LinkedCode::States, newBytes(asBytes(m_states.span())));
            tables->set(LinkedCode::Copies, newBytes(asBytes(m_copies.span())));
        }
        m_codeBlock.setThisRegister(thisRegister);
        m_codeBlock.setScopeRegister(scopeRegister);
        m_codeBlock.setNumParameters(parameterCount(m_code, m_form) + 1);
        m_codeBlock.setNumVars(m_variableCount);
        m_codeBlock.setNumCalleeLocals(roundUpToMultipleOf(stackAlignmentRegisters(), m_localCount));
        size_t prefix = sizeof(m_cost) + DFG::PythonExitSites::sizeFor(position());
        JSInstructionStream::InstructionBuffer bytes(prefix + position());
        memset(bytes.begin(), 0, prefix), WTF::unalignedStore(bytes.begin(), m_cost), memcpy(bytes.begin() + prefix, m_bytes.begin(), position());
        TRY(m_codeBlock.finalize(makeUnique<JSInstructionStream>(WTF::move(bytes), prefix)) || memoryError());
        FixedVector<WriteBarrier<Unknown>> constants(m_constants.size());
        memcpy(static_cast<void*>(constants.begin()), m_constants.begin(), m_constants.sizeInBytes());
        return m_result->setPythonConstants(WTF::move(constants)), vm().writeBarrier(m_result), true;
    }

    unsigned addMetadataFor(OpcodeID opcodeID) { return m_result->metadata().addEntry(opcodeID); }
    ALWAYS_INLINE void recordOpcode(OpcodeID opcodeID)
    {
        m_cost += onlyMoves(opcodeID) ? 0 : opcodeLengths[opcodeID] + 1;
        if (m_monitoring || m_bytes.size() - m_position < 64) [[unlikely]]
            willWriteSlow();
    }
    NEVER_INLINE void willWriteSlow()
    {
        if (m_monitoring && !std::exchange(m_nextIsExtra, false))
            m_sites.append(position());
        for (int i = 0; i < m_copyCount; ++i)
            m_state.originals[i].isValid() ? m_copies.append({ position(), copyAt(i), m_state.originals[i] }) : void();
        m_bytes.grow(m_bytes.size() << (m_bytes.size() - m_position < 64));
    }
    template<OpcodeSize size, typename... Operands> void writeOpcode(OpcodeID opcodeID, Operands... operands)
    {
        uint8_t* next = m_bytes.begin() + m_position;
        auto write = [&](auto value) ALWAYS_INLINE_LAMBDA { WTF::unalignedStore(std::exchange(next, next + sizeof(value)), value); };
        if constexpr (size != OpcodeSize::Narrow)
            write(Fits<OpcodeID, OpcodeSize::Narrow>::convert(size == OpcodeSize::Wide16 ? op_wide16 : op_wide32));
        write(Fits<OpcodeID, OpcodeIDWidthBySize<JSOpcodeTraits, size>::opcodeIDSize>::convert(opcodeID)), (write(Fits<Operands, size>::convert(operands)), ...);
        m_position = next - m_bytes.begin();
    }

private:
    using Register = VirtualRegister;
    using enum Op;
    using F = Operation;
    using Kind = EntryKind;
    using enum EntryKind;
    enum Claim : uint8_t { Owned, Borrowed, Plain /* It does not count. */ };
    struct Entry {
        Register reg;
        Kind kind { Value };
        Claim claim { Owned };
        bool isMoving { false };
    };
    struct Reservation { // Lays out positions as the arguments of a call.
        bool operator==(const Reservation&) const = default;
        int first;
        int count;
        int base;
        bool hasGap; // After the first.
    };
    struct State {
        List<Entry, 8> stack;
        List<Reservation, 2> reservations;
        std::array<Register, 3> originals; // Of the copies.
    };
    struct Label {
        int offset { -1 };
        bool isNear { false };
        List<std::pair<int, void (*)(Translator&, int offset, int distance)>, 2> jumps;
    };
    struct Block : State {
        Label label;
        int index;
        bool hasState { false };
        bool isLoop { false };
        bool pushesLasti { false };
        int handlerDepth { -1 };
        unsigned catchOffset { 0 };
    };
    struct Instruction {
        Op op;
        bool borrows;
        bool isInLoop;
        int arg;
        int unit;
        int start; // Before any EXTENDED_ARG. After `unit` for the second half of an instruction.
        int target;
        int reservation { 0 }; // For the position it pushes. Negative for a call.
        StackEffect effect { };
        JSString* consumer { nullptr }; // The name of what it calls, if that may go through a generator.
        Block* block { nullptr };
        Block* handler { nullptr };
    };
    struct Range {
        unsigned start;
        unsigned end;
        Block* handler;
    };
    const Register thisRegister = virtualRegisterForArgumentIncludingThis(0);
    const Register sentRegister = virtualRegisterForArgumentIncludingThis(1);
    const Register calleeRegister { CallFrameSlot::callee };
    const Register scopeRegister = virtualRegisterForLocal(firstVariable() - 1);

    bool isResume() const { return m_form == Form::Resume; }
    unsigned position() const { return m_position; }
    bool check(bool condition, std::source_location location = std::source_location::current())
    {
        dataLogLnIf(ASSERT_ENABLED && !condition && !m_isInvalid, "Invalid bytecode: instruction ", m_index, ", check at line ", location.line());
        m_isInvalid |= !condition;
        return condition;
    }

    // Decoding

    Block* blockAt(int index)
    {
        Block*& block = m_instructions[index].block;
        if (!block)
            (block = new (Scratch::malloc(sizeof(Block))) Block)->index = index;
        return block;
    }

    void decode()
    {
        Bytes code = m_code->code->span();
        int unitCount = code.size() / 2, constantCount = m_code->constants->size(), slotCount = m_code->slotCount(), nameCount = m_code->names->size();
        List<int> indexOfUnit(FillWith { }, unitCount + 1, -1);
        m_instructions.reserveInitialCapacity(unitCount * (m_code->flags & CO_OPTIMIZED ? 2 : 3) / 4 + 8);
        for (int unit = 0; unit < unitCount;) {
            indexOfUnit[unit] = m_instructions.size();
            auto instruction = PyCode::instructionAt(code, unit);
            auto add = [&](Op op, int arg, bool borrows = false) ALWAYS_INLINE_LAMBDA { m_copyCount += borrows, m_instructions.constructAndAppend(op, borrows, false, arg, instruction.unit, std::exchange(unit, instruction.next), instruction.jumpTarget()); };
            switch (Op op = instruction.op) {
            case LOAD_FAST_BORROW: add(LOAD_FAST, instruction.arg, true); break;
            case LOAD_FAST_LOAD_FAST: case LOAD_FAST_BORROW_LOAD_FAST_BORROW: case STORE_FAST_LOAD_FAST: case STORE_FAST_STORE_FAST:
                add(op == STORE_FAST_LOAD_FAST || op == STORE_FAST_STORE_FAST ? STORE_FAST : LOAD_FAST, instruction.arg >> 4, op == LOAD_FAST_BORROW_LOAD_FAST_BORROW);
                add(op == STORE_FAST_STORE_FAST ? STORE_FAST : LOAD_FAST, instruction.arg & 15, op == LOAD_FAST_BORROW_LOAD_FAST_BORROW || (op == STORE_FAST_LOAD_FAST && !isResume()));
                break;
            case LOAD_GLOBAL:
                add(LOAD_GLOBAL, instruction.arg & ~1);
                if (instruction.arg & 1)
                    add(PUSH_NULL, 0);
                break;
            default: add(op, instruction.arg);
            }
        }
        m_instructions.constructAndAppend(CACHE, false, false, 0, unitCount, INT_MAX, -1);
        auto indexOf = [&](int unit) { return check(isValidIndex(unit, indexOfUnit.size()) && indexOfUnit[unit] >= 0) ? indexOfUnit[unit] : 0; };
        List<int> depthAt(FillWith { }, m_instructions.size(), -1);
        size_t cursor = 0;
        for (auto& handler : m_code->handlers()) {
            Block* block = blockAt(indexOf(handler.target));
            block->handlerDepth = handler.depth;
            block->pushesLasti = handler.pushesLasti;
            depthAt[block->index] = handler.depth + handler.pushesLasti + 1;
            check(handler.depth <= m_code->stackSize);
            for (; cursor < m_instructions.size() && m_instructions[cursor].unit < handler.end; ++cursor)
                m_instructions[cursor].handler = m_instructions[cursor].unit >= handler.start ? block : nullptr;
        }
        List<int> pushedBy(FillWith { }, m_code->stackSize + 1, -1);
        auto forget = [&](int start, int end) ALWAYS_INLINE_LAMBDA {
            while (start < std::min<int>(end, pushedBy.size()))
                pushedBy[start++] = -1;
        };
        int positionOfGenerator = -1;
        for (int index = 0, depth = 0; index < std::ssize(m_instructions); ++index) {
            auto& instruction = m_instructions[index];
            Op op = instruction.op;
            int limit = has(op, HasConst) ? constantCount : has(op, HasLocal) || has(op, HasFree) ? slotCount : INT_MAX;
            if (!check(instruction.arg >= 0 && instruction.arg < limit && (!has(op, HasName) || nameIndex(instruction) < nameCount)))
                return;
            if (depthAt[index] >= 0)
                forget(instruction.block->handlerDepth >= 0 ? 0 : depthAt[index], std::exchange(depth, depthAt[index]));
            auto [popped, pushed] = instruction.effect = has(op, IsValid) && op != END_FOR ? stackEffect(op, instruction.arg) : StackEffect { };
            bool isCall = op == CALL || op == CALL_KW;
            if (int first = depth - popped + isCall; popped > 1 && isValidIndex(first, pushedBy.size()) && pushedBy[first] >= 0) {
                auto& opener = m_instructions[pushedBy[first]];
                if (isCall && (opener.op == PUSH_NULL || opener.op == LOAD_ATTR || opener.op == LOAD_SUPER_ATTR))
                    opener.reservation = 1 - popped - (op == CALL_KW), instruction.consumer = consumerCalledBy(index, pushedBy[first], std::exchange(positionOfGenerator, -1) == first + 1);
                else if (isCall)
                    positionOfGenerator = first - 1;
                else if (op >= BUILD_LIST && op <= BUILD_TUPLE && op != BUILD_SLICE && !opener.reservation)
                    opener.reservation = popped;
            }
            int before = std::exchange(depth, std::max(depth - popped + pushed, 0));
            forget(depth, before);
            if (int first = op == LOAD_SUPER_ATTR ? depth - (instruction.arg & 1) : before; first < depth && depth <= std::ssize(pushedBy))
                first + 1 < depth ? std::fill(&pushedBy[first], &pushedBy[depth - 1], -1) : void(), pushedBy[depth - 1] = index;
            if (op == RETURN_GENERATOR)
                m_yields = { { instruction.unit, static_cast<uint16_t>(before) } };
            if (op == STORE_FAST || op == DELETE_FAST || op == MAKE_CELL || op == LOAD_FAST_AND_CLEAR)
                m_isAssigned.set(instruction.arg);
            if (!has(op, HasJump) || op == END_ASYNC_FOR)
                continue;
            Block* target = blockAt(instruction.target = indexOf(instruction.target));
            depthAt[target->index] = depth - (op == FOR_ITER);
            target->isLoop |= op == JUMP_BACKWARD || target->index == index;
            for (int i = target->index; i <= index && op == JUMP_BACKWARD && !(m_code->flags & CO_OPTIMIZED); ++i)
                m_instructions[i].isInLoop = true;
        }
    }

    JSString* consumerCalledBy(int index, int opener, bool takesGenerator)
    {
        auto &call = m_instructions[index], &keywords = m_instructions[index - 1], &load = m_instructions[opener - (opener && m_instructions[opener].op == PUSH_NULL)];
        bool isMethod = load.op == LOAD_ATTR && (load.arg & 1);
        JSString* name = asStr(TRY(isMethod || load.op == LOAD_GLOBAL || load.op == LOAD_NAME ? m_code->names->at(nameIndex(load)) : JSValue()));
        if (call.op == CALL_KW)
            return takesGenerator && !isMethod && name == ID(sorted) && keywords.op == LOAD_CONST && isTuple(m_code->constants->at(keywords.arg)) && asTuple(m_code->constants->at(keywords.arg))->size() == call.arg - 1 ? name : nullptr;
        if (!isMethod && name == ID(next))
            return call.arg == 1 || call.arg == 2 ? name : nullptr;
        return takesGenerator && call.arg == 1 && (isMethod ? name == ID(join) || name == ID(extend) : name == ID(sum) || name == ID(min) || name == ID(max) || name == ID(sorted)) ? name : nullptr;
    }
    static int nameIndex(const Instruction& instruction) { return instruction.arg >> (instruction.op == LOAD_ATTR || instruction.op == LOAD_GLOBAL ? 1 : instruction.op == LOAD_SUPER_ATTR || instruction.op == IMPORT_NAME ? 2 : 0); }
    Instruction& current() { return m_instructions[m_index]; }
    bool isFollowedBy(Op op, int distance = 1) { return m_index + distance < std::ssize(m_instructions) && m_instructions[m_index + distance].op == op && !m_instructions[m_index + distance].block; }
    bool isFollowedByBranch() { return isFollowedBy(POP_JUMP_IF_TRUE) || isFollowedBy(POP_JUMP_IF_FALSE); }

    // Registers

    ALWAYS_INLINE unsigned& indexOfConstant(JSValue value) // Plus one.
    {
        for (size_t i = JSValue::encode(value) * hashMultiplier >> 32;; ++i) {
            if (unsigned& index = m_indicesOfConstants.begin()[i & (m_indicesOfConstants.size() - 1)]; !index || m_constants.begin()[index - 1] == value)
                return index;
        }
    }
    NEVER_INLINE Register constant(JSValue value)
    {
        unsigned& index = indexOfConstant(value);
        if (index)
            return Register(FirstConstantRegisterIndex + index - 1);
        m_constants.append(value);
        if ((index = m_constants.size()) * 2 > m_indicesOfConstants.size()) {
            m_indicesOfConstants.fill(0, m_indicesOfConstants.size() * 4);
            for (unsigned i = 0; JSValue old : m_constants)
                indexOfConstant(old) = ++i;
        }
        return Register(FirstConstantRegisterIndex + m_constants.size() - 1);
    }
    Register number(int value) { return constant(jsNumber(value)); }
    Register empty() { return Register(FirstConstantRegisterIndex + 2); }
    Register name() { return constant(m_code->names->at(nameIndex(current()))); }
    Register scratch() { return virtualRegisterForLocal(m_variableEnd); } // Breaks cycles of moves, and takes results that are not used or whose place is not free yet.
    Register temporary() { return virtualRegisterForLocal(m_variableEnd + 1); }
    Register instance() { return virtualRegisterForLocal(m_variableEnd - 1); }
    Register copyAt(int i) { return virtualRegisterForLocal(m_variableCount + m_code->freeCount + i); }
    Register originalOf(Register reg) { return m_monitoring && isValidIndex(copyAt(0).offset() - reg.offset(), m_copyCount) ? m_state.originals[copyAt(0).offset() - reg.offset()] : reg; }
    unsigned profile() { return std::min(m_result->metadata().addValueProfile(), rt().linksLikeStaticCode ? 1 : UINT_MAX); }
    auto& stack() { return m_state.stack; }
    int depth() { return stack().size(); }
    Entry& peek(int distance) { return stack()[depth() - distance]; }
    Register pop() { return stack().takeLast().reg; }
    void push(Register reg, Kind kind = Value, Claim claim = Owned) { stack().constructAndAppend(reg, kind, claim); }
    Entry entryFor(JSValue value) { return { constant(value), Value, isCounting(value) ? Borrowed : Plain }; }
    void push(JSValue value) { push(constant(value), Value, isCounting(value) ? Borrowed : Plain); }

    static int indexIn(const Reservation& reservation, int position) { return position - reservation.first + (reservation.hasGap && position > reservation.first); }
    int firstFreeLocal(int position, const Reservation* within) { return within ? within->base + std::max(within->count, indexIn(*within, position)) : m_variableEnd + 2 + position; }
    Register home(int position)
    {
        size_t i = m_state.reservations.size();
        while (i && m_state.reservations[i - 1].first > position)
            --i;
        const Reservation* within = i ? &m_state.reservations[i - 1] : nullptr;
        int local = within && indexIn(*within, position) < within->count ? within->base + within->count - 1 - indexIn(*within, position) : firstFreeLocal(position, within);
        m_localCount = std::max(m_localCount, local + 1);
        return virtualRegisterForLocal(local);
    }
    void release(int first)
    {
        while (!m_state.reservations.isEmpty() && m_state.reservations.last().first >= first)
            m_state.reservations.removeLast();
    }
    const Reservation& reserve(int first, int count, bool isForCall, bool resumes = false)
    {
        release(first);
        int base = firstFreeLocal(first, m_state.reservations.isEmpty() ? nullptr : &m_state.reservations.last());
        m_state.reservations.constructAndAppend(first, (count + (isForCall && !resumes)) | isForCall, (base + isForCall) & ~static_cast<int>(isForCall), isForCall && !resumes);
        return m_state.reservations.last();
    }

    void move(Register destination, Register source)
    {
        if (destination != source)
            OpMov::emit(this, destination, source);
    }
    void willWrite(Register reg, int limit)
    {
        for (int position = 0; position < limit; ++position) {
            if (Entry& entry = stack()[position]; originalOf(entry.reg) != reg)
                continue;
            else if (entry.isMoving)
                move(entry.reg = scratch(), reg);
            else
                materialize(position, !isTemporary(reg));
        }
    }
    void materialize(int position, bool owns = false)
    {
        Entry& entry = stack()[position];
        Register destination = home(position);
        TRY_VOID(entry.kind != Null);
        if (entry.reg != destination) {
            SetForScope isMoving(entry.isMoving, true);
            willWrite(destination, depth());
        } else if (owns && entry.claim == Borrowed)
            willWrite(destination, depth());
        if (Register source = std::exchange(entry.reg, destination); owns && entry.claim == Borrowed)
            entry.claim = Owned, OpPyCopy::emit(this, destination, source), entry.kind == This ? unbind(depth() - position) : void();
        else
            move(destination, source);
    }
    void flush(int start, int end, bool owns = false)
    {
        while (start < end)
            materialize(start++, owns);
    }
    Register own(int distance) { return peek(distance).claim == Borrowed ? materialize(depth() - distance, true) : void(), peek(distance).reg; }

    // To be called while the operands are still on the stack.
    Register destination(int operandCount, bool keepsOperands = true)
    {
        Register result = home(depth() - operandCount);
        willWrite(result, depth() - operandCount);
        return keepsOperands && std::ranges::any_of(stack().span().last(operandCount), [&](auto& entry) { return owns(entry) && entry.reg == result; }) ? scratch() : result;
    }

    Register getField(Register result, Register base, unsigned index)
    {
        OpGetInternalField::emit(this, result, base, index, profile());
        return result;
    }
    void initializeField(Register base, unsigned index, Register value) { OpPutInternalField::emit(this, base, index, value); }
    Register copyField(Register result, Register base, unsigned index)
    {
        OpPyGetField::emit(this, result, base, index, current().op == UNPACK_SEQUENCE && m_index && m_instructions[m_index - 1].op == FOR_ITER, profile());
        return result;
    }
    Register takeField(Register result, Register base, unsigned index) { return getField(result, base, index), initializeField(base, index, empty()), result; }
    void putField(Register base, unsigned index, Register value) { describeDeath(), OpPyPutField::emit(this, base, index, value); }
    Register loadSlot(int slot, Register result) { return isResume() ? getField(result, thisRegister, firstGeneratorSlot + slot) : registerOfSlot(m_code, m_form, slot); }
    void pushSlot(int slot, bool borrows)
    {
        if (isResume() && !borrows)
            return push(copyField(destination(0), thisRegister, firstGeneratorSlot + slot));
        auto refersToVariable = [&](auto& entry) { return entry.claim == Borrowed && !entry.reg.isConstant() && !isTemporary(entry.reg); };
        while (borrows && depth() >= m_copyCount && !isResume() && std::ranges::count_if(stack(), refersToVariable) >= m_copyCount)
            materialize(stack().findIf(refersToVariable));
        push(loadSlot(slot, isResume() ? destination(0) : Register()), Value, Borrowed);
        if (!borrows)
            own(1);
        else if (int i = 0; m_monitoring && !isResume()) {
            while (std::ranges::contains(stack(), copyAt(i), &Entry::reg))
                ++i;
            m_nextIsExtra = true, move(copyAt(i), peek(1).reg);
            m_state.originals[i] = std::exchange(peek(1).reg, copyAt(i));
        }
    }
    void storeSlot(int slot)
    {
        own(1);
        if (isResume())
            return putField(thisRegister, firstGeneratorSlot + slot, pop());
        willWrite(registerOfSlot(m_code, m_form, slot), depth());
        if (!isFollowedBy(LOAD_FAST) || m_instructions[m_index + 1].unit != current().unit)
            return store(registerOfSlot(m_code, m_form, slot), pop());
        pushSlot(m_instructions[++m_index].arg, true); // Before the old value dies.
        if ((m_nextIsExtra = m_monitoring && current().arg == slot))
            move(peek(1).reg, peek(2).reg);
        std::swap(peek(1), peek(2));
        store(registerOfSlot(m_code, m_form, slot), pop());
        if (int count = current().reservation)
            reserve(depth() - 1, std::abs(count), false);
        own(1);
    }
    void checkBound(Register value)
    {
        describeStack(0);
        OpCheckTdz::emit(this, value, number(current().arg));
    }
    Register function() { return m_form == Form::Plain ? calleeRegister : isResume() ? getField(temporary(), thisRegister, FIELD(PyGenerator, function)) : getField(temporary(), calleeRegister, FIELD(PyCallee, function)); }
    Register globals() { return m_linked->globals ? constant(m_linked->globals) : getField(scratch(), function(), FIELD(PyFunction, globals)); }
    bool localsAreGlobals() { return m_form != Form::Body && !(m_code->flags & CO_OPTIMIZED) && (m_linked->globals || !isResume()); }
    Register locals() { return m_form == Form::Body ? thisRegister : localsAreGlobals() ? globals() : isResume() ? getField(scratch(), thisRegister, FIELD(PyGenerator, locals)) : empty(); }
    bool usesCells() { return m_linked->globals && ((m_code->flags & CO_OPTIMIZED) || current().isInLoop); }
    GlobalCell* cellIn(PyDict* dict) { return dict->cellFor(asStr(m_code->names->at(nameIndex(current())))); }

    // Lifetimes

    bool isTemporary(Register reg) { return reg.isLocal() ? reg.toLocal() >= m_variableEnd - (m_form == Form::Construct) : isResume() && reg == sentRegister; }
    static bool owns(const Entry& entry) { return entry.claim == Owned && entry.kind != Null; }
    // For the instruction that follows.
    void describeStack(int operandCount, int flags = 0, Register otherOperand = { })
    {
        size_t start = m_maps.size();
        m_maps.grow(start + 5 + m_hiddenVariables.size() + depth() + m_dying.size());
        int16_t *header = m_maps.begin() + start, *items = header + 4, *next = items;
        auto add = [&](Register reg) ALWAYS_INLINE_LAMBDA { *next++ = reg.isLocal() ? reg.toLocal() - m_variableCount : TemporaryMap::sent; };
        std::ranges::for_each(m_hiddenVariables, add);
        uint64_t survivorCount = 0, keptCount = 0;
        for (int position = 0, end = depth(), kept = m_handler ? m_handler->handlerDepth : -1;; ++position) {
            survivorCount = position == end - operandCount ? next - items : survivorCount, keptCount = position <= kept ? next - items : keptCount;
            if (position == end)
                break;
            if (auto& entry = stack().begin()[position]; owns(entry))
                add(entry.reg);
        }
        std::ranges::for_each(m_dying, add);
        if (otherOperand.isValid())
            add(otherOperand);
        uint64_t counts = flags | m_phase | (next - items) << 16 | survivorCount << 32 | keptCount << 48;
        WTF::unalignedStore(header, counts), m_maps.shrink(next - m_maps.begin());
        if (!m_mapSites.isEmpty() && m_mapSites.last().first == position())
            m_mapSites.removeLast();
        for (auto [offset, earlier] : m_mapSites.span().last(std::min<size_t>(m_mapSites.size(), 4)) | std::views::reverse) {
            if (int16_t* other = m_maps.begin() + earlier; WTF::unalignedLoad<uint64_t>(other) == counts && std::mismatch(items, next, other + 4).first == next) {
                m_maps.shrink(std::exchange(start, earlier));
                break;
            }
        }
        if (check(m_localCount - m_variableCount < INT16_MAX); m_mapSites.isEmpty() || m_mapSites.last().second != start)
            m_mapSites.constructAndAppend(position(), start);
    }
    void describeDeath() { locate(m_phase ? -1 : current().unit), describeStack(0); }
    void store(Register destination, Register source) { describeDeath(), OpPyStore::emit(this, destination, source); }
    // Takes entries off the stack, below those that are spared. letGo() has to follow.
    void remove(int count, int spared = 0)
    {
        for (int distance = spared + count; distance > spared; --distance)
            owns(peek(distance)) ? m_dying.append(peek(distance).reg) : void();
        spared ? stack().removeAt(depth() - count - spared, count) : stack().shrink(depth() - count);
    }
    void letGo(int distanceOfResult = 1)
    {
        while (!m_dying.isEmpty()) {
            if (Register reg = m_dying.takeLast(); depth() >= distanceOfResult && peek(distanceOfResult).reg == scratch() && reg == home(depth() - distanceOfResult))
                store(peek(distanceOfResult).reg = reg, scratch());
            else
                describeDeath(), OpPyRelease::emit(this, reg);
        }
    }
    void discard(int count, int spared = 0) { remove(count, spared), letGo(); }
    void replace(int operandCount, Register result, Claim claim = Owned) { remove(operandCount), push(result, Value, claim), letGo(); }

    int32_t bitOfParameter(int slot) { return slot < firstParameterIsThis(m_code, m_form) ? Ownership::This : Ownership::bitOfArgument(slot - firstParameterIsThis(m_code, m_form)); }
    void ownParameters()
    {
        auto parameters = std::views::iota(0, isResume() ? 0 : m_code->parameterCount());
        for (int slot : parameters)
            m_ownedParameters |= m_isAssigned.get(slot) || !m_yields.isEmpty() ? bitOfParameter(slot) : 0;
        for (int slot : parameters) {
            if (m_ownedParameters & bitOfParameter(slot))
                OpPyOwn::emit(this, registerOfSlot(m_code, m_form, slot), m_form == Form::Construct && !slot ? 0 : bitOfParameter(slot));
        }
    }
    // The arguments of a call of a class outlive the variables of __init__.
    bool mayDropArguments()
    {
        return (m_code->flags & CO_VARKEYWORDS) || ((m_code->flags & CO_VARARGS) && m_code->keywordOnlyCount)
            || std::ranges::any_of(std::views::iota(+!!(m_code->kindOf(0) & CO_FAST_CELL), m_code->parameterCount()), [&](int slot) { return m_isAssigned.get(slot); });
    }
    void keepArguments()
    {
        for (int i = 1, total = m_code->argCount + m_code->keywordOnlyCount; i <= m_keptArgumentCount; ++i) {
            Register copy = instance() + i, parameter = registerOfSlot(m_code, m_form, !(m_code->flags & CO_VARARGS) || i < m_code->argCount || i > total ? i : i == m_code->argCount ? total : i - 1);
            i == m_keptArgumentCount && (m_code->flags & CO_VARKEYWORDS) ? apply(F::valuesOf, copy, 0, parameter) : OpPyCopy::emit(this, copy, parameter);
            m_hiddenVariables.append(copy);
        }
    }
    // With the result on top of the stack.
    void clearFrame(bool hasMovedVariables)
    {
        Register spared = peek(1).reg;
        bool isSpared = peek(1).claim == Borrowed && spared.isLocal() && spared.toLocal() < m_variableCount && m_variableCount < INT16_MAX && m_form != Form::Construct;
        isSpared ? void(peek(1).claim = Owned) : void(own(1));
        bool hasInstance = m_form == Form::Construct;
        m_dying.append(m_hiddenVariables.subspan(hasMovedVariables ? m_hiddenVariables.size() : hasInstance + m_keptArgumentCount));
        m_hiddenVariables.shrink(hasInstance + m_keptArgumentCount);
        m_hiddenVariables.removeAt(0, hasInstance && spared == instance());
        discard(depth() - 1, 1);
        m_phase = TemporaryMap::HasReturned;
        describeDeath();
        int32_t kept = isResume() ? 0 : Ownership::upToArgument(parameterCount(m_code, m_form) - 1) & ~(hasInstance || m_form == Form::Plain ? Ownership::This : 0);
        OpPyLeave::emit(this, isSpared ? spared : empty(), hasMovedVariables ? 0 : m_variableCount - firstVariable(), kept & ~m_ownedParameters, hasMovedVariables ? 0 : m_ownedParameters, current().unit);
    }
    void leave(bool hasMovedVariables = false, bool finishes = false)
    {
        if (Register variable = originalOf(peek(1).reg); variable != peek(1).reg && variable.isLocal()) {
            Label& differs = outOfLine([this] {
                size_t siteCount = m_sites.size();
                own(1), leave(), m_sites.shrink(siteCount);
            });
            m_nextIsExtra = true, describeStack(0);
            jump<OpPyJis>(differs, std::exchange(peek(1).reg, variable), variable, static_cast<unsigned>(F::is), static_cast<unsigned>(JumpIfFalse));
        }
        SetForScope phase(m_phase, m_phase);
        SetForScope hiddenVariables(m_hiddenVariables, m_hiddenVariables);
        clearFrame(hasMovedVariables);
        m_dying.append(m_hiddenVariables.span().last(m_keptArgumentCount)), m_hiddenVariables.shrink(m_hiddenVariables.size() - m_keptArgumentCount), letGo();
        if (finishes)
            perform(F::finishGenerator, 0, thisRegister, number(current().unit * 2));
        OpRet::emit(this, pop());
    }
    static Claim claimTo(F resultOf)
    {
        switch (resultOf) {
        case F::toBool: case F::is: case F::isNot: case F::contains: case F::doesNotContain: case F::length: case F::buildString: case F::firstIndex: case F::hasTypeFlag: case F::matchException:
        case F::errorOfSum: case F::compensate:
            return Plain;
        default: return resultOf >= F::testLT && resultOf <= F::testGE ? Plain : Owned;
        }
    }
    // Whether what is about to be pushed is used up while the entries below stay.
    bool isUsedAtOnce()
    {
        int distance = 1;
        while (isFollowedBy(COPY, distance) || isFollowedBy(LOAD_CONST, distance) || isFollowedBy(LOAD_SMALL_INT, distance) || isFollowedBy(LOAD_FAST, distance))
            ++distance;
        auto& user = m_instructions[m_index + distance];
        return !user.block && user.effect.popped >= distance && (user.op == LOAD_ATTR ? !(user.arg & 1) && !isFollowedBy(PUSH_NULL, distance + 1)
            : std::ranges::contains(std::array { TO_BOOL, COMPARE_OP, CONTAINS_OP, BINARY_OP, STORE_ATTR, STORE_SUBSCR, STORE_GLOBAL, STORE_NAME, POP_JUMP_IF_NONE, POP_JUMP_IF_NOT_NONE }, user.op));
    }

    // Operations. describeStack() has to precede them.

    void emit(F operation, Register result, Register lhs, Register rhs)
    {
        auto with = [&]<typename Opcode> { Opcode::emit(this, result, lhs, rhs, static_cast<unsigned>(operation), profile()); };
        switch (operation) {
#define CASE(Opcode) return with.template operator()<Opcode>();
        case F::add: case F::inPlaceAdd: CASE(OpPyAdd)
        case F::subtract: case F::inPlaceSubtract: CASE(OpPySub)
        case F::multiply: case F::inPlaceMultiply: CASE(OpPyMul)
        case F::floorDivide: case F::inPlaceFloorDivide: CASE(OpPyFloordiv)
        case F::remainder: case F::inPlaceRemainder: CASE(OpPyMod)
        case F::bitAnd: case F::inPlaceBitAnd: CASE(OpPyBitand)
        case F::bitOr: case F::inPlaceBitOr: CASE(OpPyBitor)
        case F::bitXor: case F::inPlaceBitXor: CASE(OpPyBitxor)
        case F::rightShift: case F::inPlaceRightShift: CASE(OpPyRshift)
        case F::getItem: CASE(OpPyGetItem)
        case F::unpack: CASE(OpPyUnpack)
        case F::getGlobalCell: CASE(OpPyGetGlobal)
        case F::putGlobalCell: CASE(OpPyPutGlobal)
        case F::listAppend: CASE(OpPyAppend)
        case F::keywordCallee: CASE(OpPyKeywordCallee)
        default: CASE(OpPyBinary)
#undef CASE
        }
    }
    void emit(F operation, Register result, Register operand) { emit(operation, result, operand, empty()); }
    void emit(F operation, Register result, Register a, Register b, Register c)
    {
        if (operation == F::setItem)
            return OpPyPutItem::emit(this, result, a, b, c, static_cast<unsigned>(operation), profile());
        OpPyTernary::emit(this, result, a, b, c, static_cast<unsigned>(operation), profile());
    }

    // An operand is a position counted from the top of the stack, a register, or a member function that loads one.
    Register resolve(int distance) { return peek(distance).reg; }
    Register resolve(Register reg) { return reg; }
    Register resolve(Register (Translator::*load)()) { return (this->*load)(); }
    void apply(F operation, Register result, int operandCount, auto... operands) { std::apply([&](auto... registers) { describeStack(operandCount), emit(operation, result, registers...); }, std::tuple { resolve(operands)... }); }
    void compute(F operation, int popped, auto... operands)
    {
        Register result = destination(popped);
        apply(operation, result, popped, operands...);
        replace(popped, result, claimTo(operation));
    }
    void perform(F operation, int popped, auto... operands) { apply(operation, scratch(), popped, operands...), discard(popped); }
    void raise(F operation, auto... operands)
    {
        perform(operation, 0, operands...);
        OpUnreachable::emit(this);
    }
    static F nth(F first, int index) { return static_cast<F>(static_cast<int>(first) + index); }

    // The operation takes the references over.
    void build(F operation, int count)
    {
        int first = depth() - count;
        reserve(first, count, false);
        flush(first, depth(), true);
        Register items = count ? stack()[first].reg : scratch();
        release(first);
        Register result = destination(count, false);
        stack().shrink(first);
        describeStack(0);
        OpPyBuild::emit(this, result, items, count, static_cast<unsigned>(operation));
        push(result, Value, claimTo(operation));
    }

    void call(int argumentCount, Register resultOfResumption = { })
    {
        int first = depth() - argumentCount - 1;
        if (stack()[first].kind == Null)
            stack()[first] = entryFor(None);
        else if (stack()[first].kind != This)
            stack().insert(first, entryFor(None));
        bool resumes = resultOfResumption.isValid();
        int count = depth() - first;
        auto [base, end] = std::pair { reserve(first, count, true, resumes).base, m_state.reservations.last().base + m_state.reservations.last().count };
        flush(first + 1 + Ownership::numberOfArgumentBits, depth(), true);
        flush(first, depth());
        for (int position = 0; position < first; ++position) {
            if (Register reg = stack()[position].reg; reg.isLocal() && reg.toLocal() >= base)
                materialize(position);
        }
        int32_t owned = owns(stack()[first - 1]) * Ownership::Callee | owns(stack()[first]) * Ownership::This;
        for (int i = 1; i < count; ++i)
            owned |= owns(stack()[first + i]) ? Ownership::bitOfArgument(i - 1) : 0;
        if (!resumes)
            move(stack()[first].reg + 1, number(owned));
        release(first);
        int stackOffset = end + CallFrame::headerSizeInRegisters;
        m_localCount = std::max(m_localCount, stackOffset);
        Register result = resumes ? resultOfResumption : destination(count + 1, false);
        describeStack(count + 1, TemporaryMap::IsCall | resumes * TemporaryMap::Resumes);
        stack().shrink(first);
        OpCall::emit(this, result, pop(), count + !resumes, stackOffset, profile());
        if (!resumes)
            push(result);
    }

    // Pushes the last item first.
    void unpack(F operation, int count, int popped, auto... operands)
    {
        apply(operation, temporary(), popped, operands...);
        replace(popped, temporary());
        remove(1);
        for (int i = count; i; --i)
            push(copyField(destination(0), temporary(), i));
        letGo();
    }

    // Control flow

    template<typename Opcode> void jump(Label& label, auto... operands)
    {
        int offset = position();
        if (label.offset >= 0)
            return Opcode::emit(this, operands..., BoundLabel(label.offset - offset));
        label.jumps.append({ offset, [](Translator& translator, int offset, int distance) {
            reinterpret_cast<JSInstruction*>(translator.m_bytes.begin() + offset)->cast<Opcode>()->setTargetLabel(BoundLabel(distance), [&] {
                translator.m_codeBlock.addOutOfLineJumpTarget(offset, distance);
                return BoundLabel();
            });
        } });
        if (label.isNear)
            return Opcode::emit(this, operands..., BoundLabel());
        Opcode::template emitWithSmallestSizeRequirement<OpcodeSize::Wide16>(this, operands..., BoundLabel());
    }
    Label& newLabel() { return *new (Scratch::malloc(sizeof(Label))) Label; }
    Label& bind(Label& label)
    {
        label.offset = position();
        for (auto [offset, patch] : label.jumps)
            patch(*this, offset, label.offset - offset);
        return label;
    }

    void declare(Block& block, int count)
    {
        block.hasState = true;
        block.stack.append(stack().span().first(count));
        for (int position = 0; auto& entry : block.stack)
            entry.claim = Owned, entry.reg = entry.kind == Null ? entry.reg : home(position), ++position;
        for (auto& reservation : m_state.reservations) {
            if (reservation.first < count)
                block.reservations.append(reservation);
        }
        m_earliestPending = std::min(m_earliestPending, block.index);
    }
    // Puts the bottom of the stack where the block expects it.
    void conform(Block& block, int count)
    {
        if (!block.hasState)
            declare(block, count);
        auto& own = m_state.reservations;
        size_t size = block.reservations.size();
        if (own.size() < size || !std::ranges::equal(own.span().first(size), block.reservations) || (own.size() > size && own[size].first < count))
            own = block.reservations;
        for (int position = 0; position < count; ++position) {
            if (auto &entry = stack()[position], &wanted = block.stack[position]; entry.reg == wanted.reg && entry.kind == wanted.kind && entry.claim != Borrowed)
                continue;
            if (stack()[position].kind == Null && block.stack[position].kind == Value)
                stack()[position].kind = Value;
            check(stack()[position].kind == block.stack[position].kind);
            materialize(position, true);
        }
    }
    void adopt(Block& block)
    {
        m_state = block;
        for (int position = 0; position < depth(); ++position) {
            if (stack()[position].kind != Null)
                stack()[position].reg = home(position);
        }
    }
    Label& edgeTo(int index, int operandCount = 0)
    {
        Block& block = *m_instructions[index].block;
        if (check(!block.hasState || std::ssize(block.stack) == depth() - operandCount))
            conform(block, depth() - operandCount);
        block.label.isNear = index > m_index && index - m_index < 10 && block.handlerDepth < 0;
        return block.label;
    }
    template<typename Opcode> void branch(int operandCount, auto... operands)
    {
        Label& label = edgeTo(current().target, operandCount);
        jump<Opcode>(label, peek(operandCount).reg, operands...);
        stack().shrink(depth() - operandCount);
    }
    bool testThenBranch(F operation, int operandCount)
    {
        ++m_index;
        edgeTo(current().target, operandCount);
        describeStack(operandCount);
        TRY(m_monitoring);
        compute(operation, operandCount, operandCount, 1);
        instrument();
        m_nextIsExtra = true;
        return emitInstruction(current().op, 0);
    }
    // The instruction and the branch after it can be one if nothing dies in between.
    void unlessOperandsCount(int operandCount, auto emitApart, const auto& emitTogether)
    {
        if (!owns(peek(1)) && !owns(peek(operandCount)))
            return emitTogether();
        edgeTo(m_instructions[m_index + 1].target, operandCount);
        Label& next = newLabel();
        Label& apart = outOfLine([=, this, &next] {
            mayRaise(), emitApart();
            ++m_index, instrument(), emitInstruction(current().op, 0);
            jump<OpJmp>(next);
        });
        for (int distance = operandCount; distance; --distance) {
            if (owns(peek(distance)))
                jump<OpPyJcounts>(apart, peek(distance).reg), peek(distance).claim = Plain;
        }
        emitTogether();
        bind(next);
    }
    template<typename Opcode> void compareAndBranch(F operation, unsigned maskIfTrue)
    {
        if (!testThenBranch(maskIfTrue & JumpIfTrue ? operation : F::isNot, 2))
            branch<Opcode>(2, peek(1).reg, static_cast<unsigned>(operation), current().op == POP_JUMP_IF_TRUE ? maskIfTrue : maskIfTrue ^ 63);
    }

    // Emitted after the next jump or return, in the present state.
    struct Postponed : State {
        Label label;
        int index, phase;
        void (*emit)(void*);
        void* closure;
    };
    NEVER_INLINE Label& postpone(void (*emit)(void*), void* closure) { return m_outOfLine.append(new (Scratch::malloc(sizeof(Postponed))) Postponed { m_state, { }, m_index, m_phase, emit, closure }), m_outOfLine.last()->label; }
    template<typename Closure> Label& outOfLine(Closure&& emitCode) { return postpone([](void* closure) { (*static_cast<Closure*>(closure))(); }, &Scratch::make(WTF::move(emitCode))); }

    void setHandler(Block* handler)
    {
        if (handler == m_handler)
            return;
        unsigned position = m_position;
        if (m_handler && (m_ranges.last().end = position) == m_ranges.last().start)
            m_ranges.removeLast();
        if (handler && (m_ranges.isEmpty() || m_ranges.last().end != position || m_ranges.last().handler != handler))
            m_ranges.constructAndAppend(position, position, handler);
        m_handler = handler;
    }
    void locate(int unit)
    {
        if (!m_locations.isEmpty() && m_locations.last().first == static_cast<int>(position()))
            m_locations.removeLast();
        if (m_locations.isEmpty() || m_locations.last().second != unit)
            m_locations.constructAndAppend(position(), unit);
    }
    void prepareHandler(Block& handler)
    {
        int oldDepth = depth();
        while (depth() < handler.handlerDepth)
            push(None), peek(1).kind = handler.hasState ? handler.stack[depth() - 1].kind : Value;
        conform(handler, handler.handlerDepth);
        handler.stack.grow(handler.handlerDepth + handler.pushesLasti + 1);
        stack().shrink(oldDepth);
    }
    void mayRaise(int unitOffset = 0)
    {
        if (Block* handler = current().handler; handler && (handler->handlerDepth || handler->stack.isEmpty()))
            prepareHandler(*handler);
        setHandler(current().handler);
        locate(current().unit + unitOffset);
    }

    void instrument(Phase phase, int unit, Register otherOperand = { })
    {
        TRY_VOID(m_nextIsExtra = m_monitoring);
        describeStack(0, 0, otherOperand);
        OpPyInstrument::emit(this, scopeRegister, constant(m_monitoring), unit * 4 + phase);
    }
    // If a callback raises or jumps, it is the runtime that moves the entries of the stack.
    void instrument()
    {
        Block* handler = current().handler;
        if (handler && current().op == PUSH_EXC_INFO)
            handler = m_instructions[handler->index].handler;
        if (handler && handler->handlerDepth > depth())
            handler = nullptr;
        if (handler && !handler->hasState) {
            declare(*handler, handler->handlerDepth);
            handler->stack.grow(handler->handlerDepth + handler->pushesLasti + 1);
        }
        for (int i = 0; m_monitoring && i < m_copyCount; ++i)
            m_state.originals[i] = std::ranges::contains(stack(), copyAt(i), &Entry::reg) ? m_state.originals[i] : Register();
        for (int unit = std::max(current().start, m_code->firstTraceable); m_monitoring && unit <= current().unit && current().op != END_FOR; ++unit) {
            setHandler(handler);
            locate(unit);
            m_states[unit] = m_states.size();
            m_states.appendList({ static_cast<int>(position()), handler ? m_instructions[handler->index].start : 0, handler ? handler->handlerDepth : 0, depth() });
            for (auto& entry : stack())
                m_states.appendList({ entry.reg.offset(), static_cast<int>(entry.kind) * 2 + owns(entry) });
            instrument(Before, unit);
        }
    }

    void emitFrom(int index)
    {
        bool isFirst = true;
        for (m_index = index; !m_isInvalid; ++m_index, isFirst = false) {
            if (Block* block = current().block) {
                if (block->label.offset >= 0 || (block->handlerDepth >= 0 && !isFirst)) {
                    jump<OpJmp>(edgeTo(m_index));
                    break;
                }
                enterBlock(*block);
            }
            auto [popped, pushed] = current().effect;
            if (!check(popped <= depth() && pushed <= m_code->stackSize + 2))
                return;
            if (current().handler || m_monitoring)
                instrument();
            if (int count = current().reservation)
                reserve(depth() - popped + pushed - 1, std::abs(count), count < 0);
            if (!emitInstruction(current().op, current().arg))
                break;
            release(depth());
        }
        setHandler(nullptr);
        while (!m_outOfLine.isEmpty()) {
            Postponed& postponed = *m_outOfLine.takeLast();
            SetForScope phase(m_phase, postponed.phase);
            m_state = postponed, m_index = postponed.index;
            bind(postponed.label), postponed.emit(postponed.closure);
            setHandler(nullptr);
        }
    }

    void enterBlock(Block& block)
    {
        edgeTo(m_index);
        if (!m_handler || m_handler != current().handler || depth() < m_handler->handlerDepth)
            setHandler(nullptr);
        for (auto& entry : stack())
            entry.claim = Owned;
        if (block.handlerDepth >= 0) {
            block.catchOffset = position();
            locate(current().unit);
            OpCatch::emit(this, scratch(), peek(1).reg);
            if (block.pushesLasti)
                peek(2).claim = Plain, apply(F::caughtAt, peek(2).reg, 0, empty());
        }
        block.isLoop ? startLoop(block.label) : bind(block.label);
    }
    Label& startLoop(Label& label)
    {
        bind(label), mayRaise(), describeStack(0);
        OpLoopHint::emit(this);
        OpPyPoll::emit(this);
        return label;
    }

    void reraise(int lastiDistance)
    {
        Block* handler = current().handler;
        if (!handler || depth() <= handler->handlerDepth)
            return raise(F::reraise, 1, lastiDistance ? peek(lastiDistance + 1).reg : number(-1));
        Register lasti = lastiDistance ? peek(lastiDistance + 1).reg : number(current().unit * 2);
        bool isVisible = lastiDistance && depth() - 2 > handler->handlerDepth;
        isVisible ? perform(F::seemToBeAt, 0, lasti) : void();
        discard(depth() - 1 - handler->handlerDepth, 1);
        isVisible ? perform(F::seemToBeAt, 0, number(Runtime::notReraising)) : void();
        if (handler->pushesLasti)
            stack().insert(depth() - 1, Entry { lasti, Value, Plain });
        jump<OpJmp>(edgeTo(handler->index));
    }

    // Generators

    unsigned savedStackField(int position) { return check(position < m_code->stackSize) * (firstGeneratorSlot + m_code->slotCount() + position); }
    void swapHandledException(int count)
    {
        if (auto found = stack().findIf([](auto& entry) { return entry.kind == Handled; }); found < static_cast<size_t>(count))
            apply(F::swapHandledException, stack()[found].reg, 0, stack()[found].reg);
    }

    int emitResumePrologue()
    {
        if (!m_code->isResumable())
            m_yields = { { } };
        if (!check(!m_yields.isEmpty()))
            return 0;
        getField(temporary(), thisRegister, FIELD(PyGenerator, state));
        m_switchOffset = position();
        OpSwitchImm::emit(this, 0, temporary());
        m_codeBlock.addUnlinkedSwitchJumpTable().m_defaultOffset = position() - m_switchOffset;
        {
            SetForScope phase(m_phase, TemporaryMap::IsPrologue);
            push(sentRegister), compute(F::cannotResume, 1, thisRegister), leave();
        }
        if (!m_code->isResumable())
            return m_index = 0, emitResumePoint(nullptr), discard(1), 0;
        m_index = m_instructions.findIf([](auto& instruction) { return instruction.op == RETURN_GENERATOR; });
        while (depth() < m_yields[0].depth)
            push(home(depth()));
        emitResumePoint(nullptr);
        return m_index + 1;
    }

    void emitResumePoint(Label* yieldAgain)
    {
        setHandler(nullptr);
        m_resumePoints.append(position() - m_switchOffset);
        initializeField(thisRegister, FIELD(PyGenerator, state), number(PyGenerator::Running));
        for (int position = 0; position < depth(); ++position) {
            if (!stack()[position].reg.isConstant())
                stack()[position].reg = takeField(home(position), thisRegister, savedStackField(position));
        }
        swapHandledException(depth());
        push(sentRegister);
        OpIsEmpty::emit(this, temporary(), sentRegister);
        jump<OpJtrue>(outOfLine([=, this] {
            peek(1).claim = Plain;
            mayRaise(current().op != IMPORT_NAME);
            current().op == IMPORT_NAME ? apply(F::resumeImport, home(depth() - 1), 1, 2, 1, thisRegister) : apply(F::throwInto, home(depth() - 1), 1, thisRegister, constant(pyBool(stack().containsIf([](auto& entry) { return entry.kind == Handled; }))));
            yieldAgain ? jump<OpJmp>(*yieldAgain) : OpUnreachable::emit(this);
        }), temporary());
    }

    void finishResumePoints()
    {
        m_codeBlock.unlinkedSwitchJumpTable(0).m_branchOffsets = FixedVector<int32_t>(WTF::move(m_resumePoints));
        m_linked->yields = newBytes(asBytes(m_yields.span()));
    }

    void yield(bool isDelegating, Label* afterThrow = nullptr)
    {
        for (int position = 0; position < depth(); ++position) {
            if (isDelegating || stack()[position].kind == Handled || stack()[position].claim == Borrowed)
                materialize(position, true);
        }
        setHandler(nullptr);
        Label& start = bind(newLabel());
        locate(current().unit);
        swapHandledException(depth() - 1);
        for (int position = 0; position < depth() - 1; ++position) {
            if (!stack()[position].reg.isConstant())
                initializeField(thisRegister, savedStackField(position), stack()[position].reg);
        }
        initializeField(thisRegister, FIELD(PyGenerator, state), number(m_yields.size()));
        bool closesSilently = isFollowedBy(RESUME) && (m_instructions[m_index + 1].arg & RESUME_OPARG_DEPTH1_MASK);
        auto saved = stack();
        stack().removeAt(0, depth() - 1);
        leave();
        locate(current().unit);
        (stack() = saved).removeLast();
        m_yields.append({ current().unit - (current().op == IMPORT_NAME), static_cast<uint16_t>(depth()), isDelegating, closesSilently, static_cast<int>(stack().findIf([](auto& entry) { return entry.kind == Handled; })) });
        emitResumePoint(isDelegating ? &start : afterThrow);
    }

    void returnGenerator()
    {
        flush(0, depth(), true);
        current().op == IMPORT_NAME ? apply(F::suspendModule, temporary(), 0, calleeRegister, number(current().unit)) : apply(F::newGenerator, temporary(), 0, calleeRegister, &Translator::locals);
        swapHandledException(depth());
        for (int slot = 0; slot < m_code->slotCount(); ++slot) {
            if (Register reg = registerOfSlot(m_code, m_form, slot); slot >= m_code->slotCount() - m_code->freeCount && !m_isAssigned.get(slot))
                OpPyCopy::emit(this, reg, reg);
            if (slot < m_code->parameterCount() || current().op == IMPORT_NAME || (m_code->kindOf(slot) & (CO_FAST_CELL | CO_FAST_FREE)))
                initializeField(temporary(), firstGeneratorSlot + slot, registerOfSlot(m_code, m_form, slot));
        }
        for (int position = 0; position < depth(); ++position)
            initializeField(temporary(), savedStackField(position), stack()[position].reg);
        stack().clear();
        push(temporary());
        setHandler(nullptr), leave(true);
    }

    // Where `await` is allowed, it awaits a module that awaits.
    void import(int arg)
    {
        if (!(isResume() ? !(m_code->flags & CO_GENERATOR) : m_form == Form::Plain && localsAreGlobals()) || !peek(1).reg.isConstant() || !peek(2).reg.isConstant())
            return compute(F::importName, 2, 2, 1, number(arg));
        flush(0, depth() - 2, true);
        Label &again = bind(newLabel()), &done = newLabel();
        compute(F::importOrWait, 2, 2, 1, number(arg));
        jump<OpJneqPtr>(done, peek(1).reg, constant(rt().dictSymbol));
        State state = m_state;
        stack().removeLast(), compute(F::takeReturnValue, 0, empty());
        if (isResume()) {
            compute(F::yieldedByImport, 0, 1);
            Label &next = bind(newLabel()), &check = newLabel();
            yield(false, &check), mayRaise(), compute(F::resumeImport, 1, 2, 1, thisRegister), bind(check);
            jump<OpJneqPtr>(next, peek(1).reg, constant(rt().dictSymbol));
            stack().removeLast(), discard(1), jump<OpJmp>(again);
        } else
            returnGenerator();
        m_state = state, bind(done), mayRaise();
    }

    void resume(Register generator, Register resumeFunction, Entry sent, Register result)
    {
        push(resumeFunction, Value, Plain);
        push(generator, This, Borrowed);
        stack().append(sent);
        call(1, result);
        if (current().op == FOR_ITER)
            instrument(Resumed, current().unit, result);
        getField(temporary(), generator, FIELD(PyGenerator, state));
    }

    void forIter()
    {
        Label& exit = edgeTo(current().target);
        if (!check(peek(1).kind == Value))
            return;
        Register item = destination(0);
        Label& body = newLabel();
        describeStack(0);
        jump<OpPyForIter>(outOfLine([=, this, &exit, &body] {
            exit.isNear = false;
            OpIsObject::emit(this, temporary(), peek(1).reg);
            jump<OpJfalse>(exit, temporary());
            mayRaise();
            resume(peek(2).reg, peek(1).reg, entryFor(None), item);
            jump<OpJless>(outOfLine([=, this, &exit] { push(item), discard(1), jump<OpJmp>(exit); }), temporary(), number(0));
            OpPyProfile::emit(this, item, item, empty(), 0, profile());
            jump<OpJmp>(body);
        }), item, peek(2).reg, peek(1).reg, isFollowedBy(UNPACK_SEQUENCE), profile());
        bind(body);
        push(item);
        instrument(After, current().unit);
    }

    void send()
    {
        Label& exit = edgeTo(current().target);
        exit.isNear = false;
        Label& next = newLabel();
        Register value = peek(1).reg;
        OpIsCellWithType::emit(this, temporary(), peek(3).reg, PyGeneratorType);
        jump<OpJfalse>(outOfLine([=, this, &exit, &next] {
            mayRaise();
            compute(F::send, 1, 3, 2, 1);
            jump<OpJneqPtr>(next, value, constant(rt().dictSymbol));
            apply(F::takeReturnValue, value, 0, empty());
            jump<OpJmp>(exit);
        }), temporary());
        resume(peek(3).reg, getField(temporary(), peek(3).reg, FIELD(PyGenerator, resumeFunction)), std::exchange(peek(1), { value, Value, Plain }), value);
        jump<OpJless>(exit, temporary(), number(0));
        peek(1).claim = Owned;
        bind(next);
    }

    void callAsUsual()
    {
        if (current().op == CALL)
            return call(current().arg);
        apply(F::keywordCallee, temporary(), 0, current().arg + 3);
        peek(current().arg + 3).reg = temporary();
        push(JSValue());
        call(current().arg + 2);
    }
    // Does the work of a built-in function.
    void consumeGenerator(JSString* name)
    {
        int count = current().effect.popped, base = depth() - count;
        PyType* owner = name == ID(join) ? ty().str : name == ID(extend) ? ty().list : nullptr;
        if (!isTemporary(peek(count).reg) || peek(count - 1).kind != (owner ? This : Null) || peek(count - 2).reg.isConstant())
            return callAsUsual();
        for (int position = 0; position < depth(); ++position)
            isTemporary(stack()[position].reg) || position == base + 2 ? materialize(position) : void();
        Label &next = newLabel(), &otherwise = outOfLine([this, &next] { mayRaise(), callAsUsual(), jump<OpJmp>(next); });
        Register generator = stack()[base + 2].reg;
        jump<OpJneqPtr>(otherwise, stack()[base].reg, constant(m_monitoring ? JSValue(rt().dictSymbol) : owner ? methodFormOf(owner->lookup(name), owner) : rt().initialBuiltins->get(name)));
        OpIsCellWithType::emit(this, temporary(), generator, PyGeneratorType);
        jump<OpJfalse>(otherwise, temporary());
        compute(F::firstIndex, 0, generator);
        jump<OpJundefinedOrNull>(otherwise, peek(1).reg);
        auto done = [=, this, &next] { own(1), discard(depth() - base - 1, 1), materialize(base), jump<OpJmp>(next); };
        auto advance = [=, this, resumeFunction = peek(1).reg](auto finish) {
            Register item = destination(0);
            resume(generator, resumeFunction, entryFor(None), item);
            jump<OpJless>(outOfLine([=, this] { mayRaise(), push(item), finish(); }), temporary(), number(0));
            OpPyProfile::emit(this, item, item, empty(), 0, profile());
            push(item);
        };
        if (name == ID(next))
            advance([=, this] { count == 3 ? raise(F::raiseStopIteration, 1) : (discard(1), emitInstruction(COPY, 2), done()); }), done();
        else if (name == ID(min) || name == ID(max)) {
            advance([=, this] { raise(F::raiseNoItems, constant(name)); });
            Label& start = startLoop(newLabel());
            advance([=, this] { discard(1), done(); });
            describeStack(0);
            jump<OpPyJcompare>(outOfLine([this, &start] {
                Register item = pop();
                mayRaise(), store(peek(1).reg, item), jump<OpJmp>(start);
            }), peek(1).reg, peek(2).reg, static_cast<unsigned>(name == ID(min) ? F::testLT : F::testGT), (name == ID(min) ? 2U : 4U) | JumpIfTrue);
            discard(1), jump<OpJmp>(start);
        } else if (name == ID(sum)) {
            push(jsNumber(0)), materialize(depth() - 1);
            Label& ints = startLoop(newLabel());
            advance([=, this] { discard(1), done(); });
            apply(F::addsAsInts, temporary(), 0, 2, 1);
            jump<OpJfalse>(outOfLine([=, this] {
                auto addTheRest = [=, this] { peek(1).claim = Plain, compute(F::finishSum, 1, generator, 1), done(); };
                mayRaise(), compute(F::add, 2, 2, 1), compute(F::errorOfSum, 0, 1, number(0), constant(pyFloat(0)));
                jump<OpJundefinedOrNull>(outOfLine([=, this] { mayRaise(), pop(), addTheRest(); }), peek(1).reg);
                peek(2).claim = Plain;
                Label& floats = startLoop(newLabel());
                advance([=, this] { discard(1), compute(F::compensate, 2, 2, 1), done(); });
                apply(F::errorOfSum, temporary(), 0, 3, 1, 2);
                jump<OpJundefinedOrNull>(outOfLine([=, this] { mayRaise(), apply(F::compensate, peek(3).reg, 0, 3, 2), compute(F::add, 3, 3, 1), addTheRest(); }), temporary());
                apply(F::add, peek(3).reg, 0, 3, 1), move(peek(2).reg, temporary()), discard(1), jump<OpJmp>(floats);
            }), temporary());
            peek(1).claim = Plain;
            apply(F::add, peek(2).reg, 0, 2, 1), jump<OpJmp>(ints);
        } else {
            name == ID(extend) ? push(peek(3).reg, Value, Borrowed) : build(F::buildList, 0);
            materialize(depth() - 1);
            Label& start = startLoop(newLabel());
            advance([=, this] {
                if (discard(1); name == ID(extend))
                    return push(None), done();
                Entry list = stack().takeLast();
                for (int i = 0; i < count; ++i)
                    stack().append(i == 2 ? list : Entry { stack()[base + i].reg, stack()[base + i].kind, std::max(stack()[base + i].claim, Borrowed) });
                callAsUsual(), done();
            });
            perform(F::listAppend, 1, 2, 1), jump<OpJmp>(start);
        }
        bind(next), stack().shrink(base), push(home(base));
    }

    void loadGlobal()
    {
        if (!usesCells())
            return compute(F::loadGlobal, 0, &Translator::function, name());
        GlobalCell* cell = cellIn(m_linked->globals);
        compute(F::getGlobalCell, 0, constant(cell), constant((rt().linksLikeStaticCode ? !rt().initialBuiltins->get(cell->name) : !!cell->get()) ? cell : cellIn(m_linked->builtins)));
    }
    void storeGlobal() { usesCells() ? perform(F::putGlobalCell, 1, constant(cellIn(m_linked->globals)), 1) : perform(F::mapAdd, 1, &Translator::globals, name(), 1); }

    // Puts the result below the object.
    void loadMethod(const auto& emitLoad)
    {
        peek(1).kind = This;
        stack().insert(depth() - 1, entryFor({ }));
        Register result = home(depth() - 2);
        willWrite(result, depth());
        describeStack(1);
        emitLoad(result, peek(1).reg);
        peek(2) = { result };
        unbind();
    }
    void unbind(int distance = 1)
    {
        if (owns(peek(distance)))
            describeDeath(), OpPyUnbind::emit(this, peek(distance).reg, peek(distance + 1).reg);
    }
    void loadSuper(int arg)
    {
        apply(arg & 2 ? F::explicitSuper : F::implicitSuper, temporary(), 3, 3, 2, 1);
        instrument(After, current().unit, temporary());
        Register result = destination(3);
        describeStack(3, 0, temporary());
        OpPyGetSuper::emit(this, result, peek(1).reg, name(), temporary(), arg & 1, profile());
        if (!(arg & 1))
            return push(temporary()), replace(4, result);
        remove(2, 1), m_dying.append(temporary());
        stack().insert(depth() - 1, Entry { result });
        peek(1).kind = This;
        letGo(2), unbind();
    }

    static constexpr bool neverRaises(Op op)
    {
        switch (op) {
        case RESUME: case POP_TOP: case POP_ITER: case END_SEND: case PUSH_NULL: case COPY: case SWAP: case LOAD_CONST: case LOAD_SMALL_INT: case LOAD_COMMON_CONSTANT: case LOAD_FAST: case STORE_FAST:
        case LOAD_FAST_AND_CLEAR: case STORE_DEREF: case COPY_FREE_VARS: case MAKE_CELL: case UNARY_NOT: case IS_OP: case SET_FUNCTION_ATTRIBUTE: case PUSH_EXC_INFO: case POP_EXCEPT: case YIELD_VALUE:
        case RETURN_VALUE: case NOT_TAKEN: case END_FOR: case NOP:
            return true;
        default:
            return isConditionalJump(op) || isUnconditionalJump(op);
        }
    }

    // The addresses stay valid.
    void letGoBeforeComparing(int count)
    {
        for (int distance = count; distance; --distance) {
            if (owns(peek(distance)))
                m_dying.append(peek(distance).reg), peek(distance).claim = Plain;
        }
        letGo();
    }

    // Returns whether control reaches the next instruction.
    bool emitInstruction(Op op, int arg)
    {
        constexpr auto function = &Translator::function;
        constexpr auto locals = &Translator::locals;
        static constexpr auto isHarmless = [] {
            std::array<bool, opcodeLimit> result;
            return std::ranges::generate(result, [op = 0] mutable { return neverRaises(static_cast<Op>(op++)); }), result;
        }();
        if (!isHarmless[static_cast<unsigned>(op)])
            mayRaise();
        switch (op) {
        case RESUME: case NOT_TAKEN: case END_FOR: case NOP: break;
        case POP_TOP: discard(1); break;
        case POP_ITER: discard(2); break;
        case END_SEND: discard(2, 1); break;
        case PUSH_NULL: m_instructions[m_index + 1].op == FOR_ITER && depth() ? compute(F::firstIndex, 0, 1) : push(empty(), Null, Plain); break;
        case COPY:
            if (check(arg) && (stack().append(Entry { peek(arg) }), owns(peek(1))))
                peek(1).claim = Borrowed, isUsedAtOnce() ? void() : void(own(1));
            break;
        case SWAP: if (check(arg)) std::swap(peek(1), peek(arg)); break;
        case LOAD_SMALL_INT: push(jsNumber(arg)); break;
        case LOAD_COMMON_CONSTANT: if (check(arg < NUM_COMMON_CONSTANTS)) push(commonConstant(arg)); break;
        case LOAD_CONST: push(isFollowedBy(MAKE_FUNCTION) && isCode(m_code->constants->at(arg)) ? m_linked->child(arg) : m_code->constants->at(arg)); break;
        case LOAD_FAST: pushSlot(arg, current().borrows); break;
        case LOAD_FAST_CHECK: pushSlot(arg, false), checkBound(peek(1).reg); break;
        case LOAD_FAST_AND_CLEAR:
            if (Register variable = registerOfSlot(m_code, m_form, arg); isResume())
                push(takeField(destination(0), thisRegister, firstGeneratorSlot + arg));
            else
                push(variable), willWrite(variable, depth()), move(variable, empty());
            break;
        case STORE_FAST: storeSlot(arg); break;
        case DELETE_FAST: checkBound(loadSlot(arg, temporary())), push(JSValue()), storeSlot(arg); break;
        case MAKE_CELL: compute(F::newCell, 0, loadSlot(arg, temporary())), storeSlot(arg); break;
        case COPY_FREE_VARS:
            getField(temporary(), calleeRegister, FIELD(PyCallee, closure));
            for (int i = 0; check(arg == m_code->freeCount && !isResume()) && i < arg; ++i) {
                if (Register cell = getField(registerOfSlot(m_code, m_form, m_code->slotCount() - arg + i), temporary(), i + 1); m_isAssigned.get(m_code->slotCount() - arg + i))
                    OpPyCopy::emit(this, cell, cell), m_hiddenVariables.append(cell);
            }
            break;
        case LOAD_DEREF:
            push(destination(0));
            checkBound(copyField(peek(1).reg, loadSlot(arg, temporary()), 0));
            break;
        case STORE_DEREF: own(1), putField(loadSlot(arg, temporary()), 0, pop()); break;
        case DELETE_DEREF: {
            Register cell = loadSlot(arg, temporary());
            checkBound(getField(scratch(), cell, 0));
            putField(cell, 0, empty());
            break;
        }
        case LOAD_FROM_DICT_OR_DEREF: compute(F::loadFromDictOrCell, 1, 1, loadSlot(arg, temporary()), number(arg)); break;
        case LOAD_FROM_DICT_OR_GLOBALS: compute(F::loadFromDictOrGlobals, 1, 1, function, name()); break;
        case LOAD_GLOBAL: loadGlobal(); break;
        case STORE_GLOBAL: storeGlobal(); break;
        case DELETE_GLOBAL: perform(F::deleteGlobal, 0, &Translator::globals, name()); break;
        case LOAD_NAME: localsAreGlobals() && m_linked->globals ? loadGlobal() : compute(F::loadName, 0, locals, function, name()); break;
        case STORE_NAME: localsAreGlobals() && m_linked->globals ? storeGlobal() : perform(F::storeName, 1, locals, name(), 1); break;
        case DELETE_NAME: perform(F::deleteName, 0, locals, name()); break;
        case LOAD_LOCALS: compute(F::loadLocals, 0, locals); break;
        case LOAD_BUILD_CLASS: compute(F::loadBuildClass, 0, function); break;
        case SETUP_ANNOTATIONS: perform(F::setUpAnnotations, 0, locals); break;
        case IMPORT_NAME: import(arg); break;
        case IMPORT_FROM: compute(F::importFrom, 0, 1, name()); break;

        case LOAD_ATTR:
            if (!(arg & 1) && isFollowedBy(PUSH_NULL) && m_instructions[m_index + 1].reservation) {
                reserve(depth(), -m_instructions[++m_index].reservation, true);
                arg |= 1;
            }
            if (Register attribute = constant(m_code->names->at(arg >> 1)), result; arg & 1)
                loadMethod([&](Register result, Register object) { OpPyGetMethod::emit(this, result, object, attribute, profile()); });
            else
                result = destination(1), describeStack(1), OpPyGetAttr::emit(this, result, peek(1).reg, attribute, profile()), replace(1, result);
            if (current().op != op)
                instrument();
            break;
        case STORE_ATTR:
            describeStack(2);
            OpPyPutAttr::emit(this, peek(1).reg, name(), peek(2).reg);
            discard(2);
            break;
        case DELETE_ATTR: perform(F::delAttr, 1, 1, name()); break;
        case LOAD_SUPER_ATTR: loadSuper(arg); break;
        case LOAD_SPECIAL: if (check(arg <= SPECIAL___AEXIT__)) loadMethod([&](Register result, Register object) { emit(F::loadSpecial, result, object, number(arg)); }); break;

        case BINARY_OP: if (check(arg <= NB_SUBSCR)) compute(nth(F::add, arg), 2, 2, 1); break;
        case COMPARE_OP:
            if (!check(arg >> 5 <= GE))
                break;
            if (auto apart = [=, this] { compute(nth(F::compareLT, arg >> 5), 2, 2, 1), arg & 16 ? compute(F::toBool, 1, 1) : void(); }; (arg & 16) && isFollowedByBranch())
                unlessOperandsCount(2, apart, [&] { compareAndBranch<OpPyJcompare>(nth(F::testLT, arg >> 5), "\2\12\10\7\4\14"[arg >> 5] | JumpIfTrue); });
            else
                apart();
            break;
        case IS_OP:
            letGoBeforeComparing(2);
            isFollowedByBranch() ? compareAndBranch<OpPyJis>(F::is, arg ? JumpIfFalse : JumpIfTrue) : compute(arg ? F::isNot : F::is, 2, 2, 1);
            break;
        case CONTAINS_OP: compute(arg ? F::doesNotContain : F::contains, 2, 1, 2); break;
        case TO_BOOL:
            if (!isFollowedByBranch())
                compute(F::toBool, 1, 1);
            else
                unlessOperandsCount(1, [this] { compute(F::toBool, 1, 1); }, [&] { testThenBranch(F::toBool, 1) ? void() : current().op == POP_JUMP_IF_TRUE ? branch<OpPyJtrue>(1) : branch<OpPyJfalse>(1); });
            break;
        case UNARY_NOT: {
            Register result = destination(1, false);
            OpNot::emit(this, result, std::exchange(peek(1), { result, Value, Plain }).reg);
            break;
        }
        case UNARY_NEGATIVE: compute(F::negative, 1, 1); break;
        case UNARY_INVERT: compute(F::invert, 1, 1); break;
        case GET_LEN: compute(F::length, 0, 1); break;
        case STORE_SUBSCR: perform(F::setItem, 3, 2, 1, 3); break;
        case DELETE_SUBSCR: perform(F::delItem, 2, 2, 1); break;
        case BINARY_SLICE: compute(F::getSlice, 3, 3, 2, 1); break;
        case STORE_SLICE:
            compute(F::newSlice, 2, 2, 1, empty());
            perform(F::setItem, 3, 2, 1, 3);
            break;
        case FORMAT_SIMPLE: compute(F::formatObject, 1, 1); break;
        case FORMAT_WITH_SPEC: compute(F::formatObject, 2, 2, 1); break;
        case CONVERT_VALUE: if (check(arg && arg <= FVC_ASCII)) compute(nth(F::strObject, arg - 1), 1, 1); break;
        case CALL_INTRINSIC_1: if (check(arg && arg <= INTRINSIC_TYPEALIAS)) compute(nth(F::printExpression, arg - 1), 1, 1); break;
        case CALL_INTRINSIC_2: if (check(arg && arg <= INTRINSIC_SET_TYPEPARAM_DEFAULT)) compute(nth(F::prepareReraiseStar, arg - 1), 2, 2, 1); break;
        case UNPACK_SEQUENCE: unpack(F::unpack, arg, 1, 1, number(arg)); break;
        case UNPACK_EX: unpack(F::unpackStarred, 1 + (arg & 0xff) + (arg >> 8), 1, 1, number(arg)); break;

        case BUILD_TUPLE: build(F::buildTuple, arg); break;
        case BUILD_LIST: build(F::buildList, arg); break;
        case BUILD_SET: build(F::buildSet, arg); break;
        case BUILD_MAP: build(F::buildMap, arg * 2); break;
        case BUILD_STRING: build(F::buildString, arg); break;
        case BUILD_INTERPOLATION:
            push(jsNumber(arg >> 2));
            build(F::newInterpolation, 3 + (arg & 1));
            break;
        case BUILD_SLICE: if (check(arg == 2 || arg == 3)) arg == 3 ? compute(F::newSlice, 3, 3, 2, 1) : compute(F::newSlice, 2, 2, 1, empty()); break;
        case BUILD_TEMPLATE: compute(F::newTemplate, 2, 2, 1); break;
        case LIST_APPEND: perform(F::listAppend, 1, arg + 1, 1); break;
        case LIST_EXTEND: perform(F::listExtend, 1, arg + 1, 1); break;
        case SET_ADD: perform(F::setAdd, 1, arg + 1, 1); break;
        case SET_UPDATE: perform(F::setUpdate, 1, arg + 1, 1); break;
        case MAP_ADD: perform(F::mapAdd, 2, arg + 2, 2, 1); break;
        case DICT_UPDATE: perform(F::dictUpdate, 1, arg + 1, 1); break;
        case DICT_MERGE: perform(F::dictMerge, 1, arg + 1, 1, arg + 4); break;
        case MAKE_FUNCTION: compute(F::makeFunction, 1, 1, function); break;
        case SET_FUNCTION_ATTRIBUTE:
            if (!check(std::has_single_bit<unsigned>(arg) && arg <= MAKE_FUNCTION_ANNOTATE && !peek(1).reg.isConstant()))
                break;
            own(2), peek(2).claim = Plain;
            putField(peek(1).reg, std::array { FIELD(PyFunction, defaults), FIELD(PyFunction, keywordDefaults), FIELD(PyFunction, annotations), FIELD(PyCallee, closure), FIELD(PyFunction, annotate) }[std::countr_zero<unsigned>(arg)], peek(2).reg);
            stack().removeAt(depth() - 2);
            break;

        case CALL: case CALL_KW: current().consumer ? consumeGenerator(current().consumer) : callAsUsual(); break;
        case CALL_FUNCTION_EX:
            if (!check(peek(3).kind == Null))
                break;
            own(4), own(1), materialize(depth() - 2, true), destination(4);
            peek(2).claim = Owned, instrument(Unpacking, current().unit);
            peek(4).claim = peek(2).claim = peek(1).claim = Plain;
            compute(F::callWithUnpacking, 4, 4, 2, 1);
            break;
        case WITH_EXCEPT_START:
            push(peek(5).reg, peek(5).kind, Borrowed);
            reserve(depth(), 4, true);
            push(peek(5).reg, peek(5).kind, Borrowed);
            compute(F::shownTypeOf, 0, 3);
            push(peek(4).reg, Value, Borrowed);
            compute(F::tracebackOf, 0, 1);
            call(3);
            break;
        case RETURN_VALUE:
            if (m_form == Form::Construct && peek(1).reg != constant(None)) {
                jump<OpJnundefinedOrNull>(outOfLine([this] {
                    SetForScope hiddenVariables(m_hiddenVariables, m_hiddenVariables);
                    clearFrame(false), std::ranges::rotate(m_hiddenVariables, m_hiddenVariables.begin() + 1), raise(F::wrongInitResult, 1);
                }), peek(1).reg);
            }
            if (m_form == Form::Construct)
                peek(1) = { instance() };
            setHandler(nullptr), leave(false, isResume());
            return false;
        case RETURN_GENERATOR:
            if (check(!isResume()))
                returnGenerator();
            return false;
        case YIELD_VALUE: if (check(isResume() && (!arg || depth() >= 3))) yield(arg); break;
        case SEND: send(); break;
        case FOR_ITER: forIter(); break;
        case GET_ITER:
            arg ? compute(F::getDelegate, 1, 1, number(arg)) : compute(F::getIter, 1, 1);
            compute(arg ? F::delegateIterator : F::firstIndex, 0, 1);
            break;
        case GET_AITER: compute(F::getAsyncIter, 1, 1); break;
        case GET_ANEXT: compute(F::getAsyncNext, 0, 1); break;
        case GET_AWAITABLE: compute(F::getAwaitable, 1, 1, number(arg)); break;
        case END_ASYNC_FOR: perform(F::endAsyncFor, 2, 1); break;
        case CLEANUP_THROW:
            compute(F::cleanupThrow, 2, 1);
            discard(2, 1);
            stack().insertFill(depth() - 1, entryFor(None), 2), peek(2).kind = Null;
            break;

        case JUMP_FORWARD: case JUMP_BACKWARD: case JUMP_BACKWARD_NO_INTERRUPT:
            jump<OpJmp>(edgeTo(current().target));
            return false;
        case POP_JUMP_IF_TRUE: branch<OpJtrue>(1); break;
        case POP_JUMP_IF_FALSE: branch<OpJfalse>(1); break;
        case POP_JUMP_IF_NONE: letGoBeforeComparing(1), branch<OpJundefinedOrNull>(1); break;
        case POP_JUMP_IF_NOT_NONE: letGoBeforeComparing(1), branch<OpJnundefinedOrNull>(1); break;

        case RAISE_VARARGS:
            if (arg == 2)
                std::swap(peek(1), peek(2)); // The cause dies last.
            apply(F::raiseFrom, scratch(), arg, arg ? peek(1).reg : empty(), arg == 2 ? peek(2).reg : empty());
            OpUnreachable::emit(this);
            return false;
        case RERAISE:
            reraise(arg);
            return false;
        case PUSH_EXC_INFO:
            materialize(depth() - 1, true);
            push(peek(1).reg, Value, Borrowed), own(1);
            apply(F::swapHandledException, peek(2).reg, 0, 2);
            peek(2).kind = Handled;
            break;
        case POP_EXCEPT:
            apply(F::swapHandledException, temporary(), 0, own(1));
            peek(1) = { temporary() };
            discard(1);
            break;
        case CHECK_EXC_MATCH: compute(F::matchException, 1, 2, 1); break;
        case CHECK_EG_MATCH: unpack(F::matchExceptionGroup, 2, 2, 2, 1); break;
        case MATCH_MAPPING: compute(F::hasTypeFlag, 0, 1, number(Mapping)); break;
        case MATCH_SEQUENCE: compute(F::hasTypeFlag, 0, 1, number(Sequence)); break;
        case MATCH_KEYS: compute(F::matchKeys, 0, 2, 1); break;
        case MATCH_CLASS:
            push(jsNumber(arg));
            build(F::matchClass, 4);
            break;
        default:
            raise(F::unknownOpcode, number(static_cast<int>(op)));
            return false;
        }
        if (op == CALL || op == CALL_KW || op == CALL_FUNCTION_EX)
            instrument(After, current().unit);
        return true;
    }

    LinkedCode* m_linked;
    JSCell* m_monitoring;
    PyCode* m_code;
    Form m_form;
    Scratch m_scratch;
    UnlinkedFunctionCodeBlock* m_result;
    UnlinkedCodeBlockGenerator m_codeBlock;
    List<uint8_t> m_bytes;
    unsigned m_position { 0 }, m_cost { 0 };
    int m_variableEnd;
    int m_variableCount; // Without the free variables.
    int m_localCount;
    int m_keptArgumentCount { 0 };
    int m_copyCount { 0 };
    int m_index { 0 };
    int m_earliestPending { 0 };
    bool m_isInvalid { false };
    State m_state;
    List<Instruction> m_instructions;
    List<Postponed*, 8> m_outOfLine;
    List<JSValue> m_constants;
    List<unsigned> m_indicesOfConstants;
    Block* m_handler { nullptr };
    List<Range> m_ranges;
    List<std::pair<int, int>> m_locations;
    List<std::pair<uint32_t, uint32_t>> m_mapSites;
    List<int16_t> m_maps;
    BitVector m_isAssigned;
    List<Register, 2> m_hiddenVariables; // The maps list them first.
    List<Register, 4> m_dying;
    int32_t m_ownedParameters { 0 };
    int m_phase { TemporaryMap::IsPrologue };
    List<LinkedCode::Yield> m_yields;
    Vector<int32_t> m_resumePoints;
    int m_switchOffset { 0 };
    bool m_nextIsExtra { false };
    List<int> m_sites; // Where the instructions of the plain translation are.
    List<LinkedCode::Copy> m_copies; // That are in use at each instruction.
    List<int> m_states; // For each unit, the index of: its offset, the unit and the depth of its handler, the depth, and the stack.
};

void LinkedCode::keepTranslation(Form form, bool isInstrumented, UnlinkedCodeBlock* codeBlock)
{
    if (!translations)
        translations = ValueArray::create(numberOfForms * 2);
    translations->set(static_cast<int>(form) * 2 + isInstrumented, codeBlock);
}

UnlinkedFunctionCodeBlock* translate(JSFunction* function)
{
    GoingByResults goingByResults;
    SetForScope runsNoCode(rt().isOnlyLooking, true);
    LinkedCode* linked = static_cast<PyCallee*>(function)->linked;
    if (linked->formOf(function->executable()) == Form::Resume)
        willRunGenerator(linked->code);
    return translate(linked, linked->formOf(function->executable()));
}

UnlinkedFunctionCodeBlock* translate(LinkedCode* linked, Form form)
{
    PoolScope scope;
    JSCell* monitoring = monitoringIfInstrumented(linked->code);
    if (JSValue kept = linked->translations ? linked->translations->data()[static_cast<int>(form) * 2 + !!monitoring] : JSValue())
        return as<UnlinkedFunctionCodeBlock>(kept);
    for (bool isKnownToBeInvalid : { false, true }) {
        auto* codeBlock = UnlinkedFunctionCodeBlock::create(vm(), FunctionCode, ExecutableInfo(false, PrivateBrandRequirement::None, false, ConstructorKind::None, JSParserScriptMode::Classic, SuperBinding::NotNeeded,
            SourceParseMode::MethodMode, DerivedContextType::None, NeedsClassFieldInitializer::No, false, false, EvalContextType::None), { });
        bool needsBinding = form != Form::Resume && (!linked->code->hasSimpleParameters() || (form == Form::Method && !linked->code->argCount));
        codeBlock->setPythonArgumentCountIncludingThis(needsBinding ? UINT_MAX : parameterCount(linked->code, form) + 1);
        if (Translator(linked, form, codeBlock, monitoring).translate(isKnownToBeInvalid) || hasError())
            return hasError() ? nullptr : codeBlock;
    }
    RELEASE_ASSERT_NOT_REACHED();
}

static LinkedCode* newLinkedCode(PyCode* code, PyDict* globals, PyDict* builtins)
{
    if (!globals && code->dynamicLink)
        return code->dynamicLink;
    auto* linked = makeCell<LinkedCode>(plainCellStructure<LinkedCode>(), sizeof(LinkedCode));
    linked->code = code;
    linked->globals = globals;
    linked->builtins = builtins;
    if (!globals)
        return code->dynamicLink = linked;
    linked->nameCell = code->flags & CO_NESTED ? globals->cellFor(ID(__name__)) : nullptr;
    linked->builtinsCell = code->flags & CO_NESTED ? globals->cellFor(ID(__builtins__)) : nullptr;
    return linked;
}

LinkedCode* LinkedCode::link(PyCode* code, JSValue globals, JSValue builtins)
{
    constexpr unsigned maxLinkCount = 2;
    bool isStatic = hasJSType(globals, PyDictType) && hasJSType(builtins, PyDictType) && code->linkCount < maxLinkCount;
    code->linkCount += isStatic;
    return isStatic ? newLinkedCode(code, asDict(globals), asDict(builtins)) : newLinkedCode(code, nullptr, nullptr);
}

LinkedCode* LinkedCode::child(int index)
{
    PoolScope scope;
    if (!children)
        children = neverCount(newTuple(code->constants->size()));
    if (!children->at(index))
        children->set(index, newLinkedCode(as<PyCode>(code->constants->at(index)), globals, builtins));
    return as<LinkedCode>(children->at(index));
}

FunctionExecutable* LinkedCode::makeExecutable(Form form)
{
    auto& slot = executables[static_cast<unsigned>(form)];
    VM& vm = Py::vm();
    auto& provider = rt().lastSourceProvider;
    if (executables[0])
        provider = executables[0]->source().provider();
    else if (String filename = implOf(asStr(code->filename)); !provider || provider->sourceURL() != filename)
        provider = StringSourceProvider::create(" "_s, SourceOrigin(URL::fileURLWithFileSystemPath(filename)), filename, SourceTaintedOrigin::Untainted);
    SourceCode source(*provider);
    FunctionMetadataNode metadata({ }, { }, 0, 0, 0, provider->sourceURL().startsWith("<frozen importlib"_s) ? ImplementationVisibility::Private : ImplementationVisibility::Public, StrictModeLexicallyScopedFeature, ConstructorKind::None, SuperBinding::NotNeeded, parameterCount(code, form), SourceParseMode::MethodMode, false);
    Identifier name = Identifier::fromUid(vm, atomOf(asStr(code->qualname)));
    metadata.finishParsing(source, name, FunctionMode::MethodDefinition);
    metadata.setEcmaName(name);
    auto* unlinked = UnlinkedFunctionExecutable::create(vm, source, &metadata, UnlinkedNormalFunction, ConstructAbility::CannotConstruct, InlineAttribute::None, JSParserScriptMode::Classic, nullptr, { }, std::nullopt,
        DerivedContextType::None, EvalContextType::None, NeedsClassFieldInitializer::No, PrivateBrandRequirement::None);
    slot.set(vm, this, FunctionExecutable::create(vm, nullptr, source, unlinked, NoIntrinsic, false));
    slot->singleton().invalidate(vm, StringFireDetail("Python function"));
    return slot.get();
}

void withoutCompilers(const ScopedLambda<void()>& function)
{
    JITWorklist* worklist = vm().numberOfActiveJITPlans() ? JITWorklist::existingGlobalWorklistOrNull() : nullptr;
    worklist ? worklist->suspendAllThreads() : void(), function(), worklist ? worklist->resumeAllThreads() : void();
}

void PyCallee::setExecutable(ExecutableBase* executable)
{
    if (CodeBlock* old = isHostFunction() ? nullptr : jsExecutable()->codeBlockForCall())
        old->unlinkOrUpgradeIncomingCalls(Py::vm(), nullptr);
    JSCell* owner = rareData() ? static_cast<JSCell*>(rareData()) : this;
    WTF::storeStoreFence();
    *reinterpret_cast<ExecutableBase**>(reinterpret_cast<uint8_t*>(owner) + (rareData() ? FunctionRareData::offsetOfExecutable() : offsetOfExecutableOrRareData())) = executable;
    Py::vm().writeBarrier(owner, executable);
}

} // namespace JSC::Py
