/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"

#if ENABLE(AOT)

#include "AOTCFunction.h"
#include "AOTNativeTest.h"
#include "CPU.h"
#include "JSCJSValue.h"
#include "MacroAssembler.h"
#include "Reg.h"
#include <array>
#include <bit>
#include <wtf/MathExtras.h>
#include <wtf/OSAllocator.h>
#include <wtf/UnalignedAccess.h>
#include <wtf/Vector.h>

#if !OS(WINDOWS)
#include <sys/mman.h>
#endif

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC { namespace AOT { namespace C {

// The first word holds the address of the only function that the tests call by name. Code follows.
class MemoryOfCFunctionTests {
public:
    static uint8_t* start()
    {
        static uint8_t* memory = static_cast<uint8_t*>(OSAllocator::reserveAndCommit(bytes));
        return memory;
    }

    static uint8_t* allocate(uint32_t size)
    {
        static size_t used = alignment;
        size_t offset = used;
        used += WTF::roundUpToMultipleOf<alignment>(size);
        AOT_TEST_CHECK(used <= bytes);
        return start() + offset;
    }

#if !OS(WINDOWS)
    static void protect(int protection) { AOT_TEST_CHECK(!mprotect(start(), bytes, protection)); }
#endif

private:
    static constexpr size_t bytes = 64 * KB;
    static constexpr size_t alignment = 64;
};

class TestCFunction {
public:
    static constexpr uint32_t ownSymbol = 1;
    static constexpr uint32_t otherSymbol = 2;

    void followWindows() { m_followsWindows = true; }
    const Vector<Save>& saves() const LIFETIME_BOUND { return m_saves; }
    uint32_t endOfFrameSetup() const { return m_endOfFrameSetup; }

    uint32_t variable(Type type, uint32_t size = 8, uint8_t flags = 0, int32_t offset = 0)
    {
        m_variables.append({ type, flags, 0, 0, size, 8, 1, 0, offset, 0, 0 });
        return m_variables.size() - 1;
    }

    uint32_t parameter()
    {
        uint32_t result = variable(Type::I64);
        m_parameters.appendList<uint32_t>({ result, static_cast<uint32_t>(m_parameters.size() / 4), 0, static_cast<uint32_t>(Type::I64) });
        return result;
    }

    uint32_t label()
    {
        m_aliasOfLabel.append(0);
        return m_aliasOfLabel.size() - 1;
    }

    uint32_t labelWithAddress()
    {
        m_labels.append(label());
        return m_labels.last();
    }

    uint32_t node(Op op, Type type, uint32_t a = 0, uint32_t b = 0, uint32_t c = 0, uint8_t x = 0)
    {
        m_nodes.append({ op, type, 0, x, a, b, c });
        return m_nodes.size() - 1;
    }

    uint32_t constant(int64_t value) { return node(Op::Const, Type::I64, 0, static_cast<uint32_t>(value), static_cast<uint64_t>(value) >> 32); }
    uint32_t get(uint32_t variable) { return node(Op::Var, Type::I64, variable); }
    uint32_t add(uint32_t left, uint32_t right) { return node(Op::Add, Type::I64, left, right); }
    uint32_t load(uint32_t address) { return node(Op::Load, Type::I64, address, 0, 0, static_cast<uint8_t>(Type::I64)); }
    uint32_t isLess(uint32_t left, uint32_t right) { return node(Op::Cmp, Type::I32, left, right, 0, static_cast<uint8_t>(Condition::Lt)); }

    uint32_t call(std::span<const uint32_t> arguments)
    {
        uint32_t numberOfRegisters = isARM64() ? 8 : m_followsWindows ? 4 : 6;
        uint32_t bytesOfHome = isX86_64() && m_followsWindows ? 32 : 0;
        uint32_t first = m_extra.size();
        uint32_t count = arguments.size();
        m_extra.appendList<uint32_t>({ bytesOfHome + (count > numberOfRegisters ? (count - numberOfRegisters) * 8 : 0), 0, 0, 0 });
        for (uint32_t index = 0; index < count; ++index)
            m_extra.appendList<uint32_t>({ arguments[index], index < numberOfRegisters ? index : Place::stack | (bytesOfHome + (index - numberOfRegisters) * 8) });
        return node(Op::Call, Type::I64, otherSymbol, first, count, Node::callIsDirect | Node::goesThroughWord);
    }

    uint32_t callThatFills(uint32_t variable, uint8_t parts)
    {
        uint32_t first = m_extra.size();
        m_extra.appendList<uint32_t>({ 0, 0, variable, parts });
        return node(Op::Call, Type::Void, otherSymbol, first, 0, Node::callIsDirect | Node::goesThroughWord | Node::callReturnsAggregate);
    }

    // The first pattern adds two vectors of bytes, and the second one moves the lower half of a vector to a general register.
    uint32_t addBytes(uint32_t left, uint32_t right) { return instruction(0, Type::V128, std::array { left, right }); }
    uint32_t lowerHalf(uint32_t vector) { return instruction(Pattern::numberOfWords + 3, Type::I64, std::array { vector }); }

    void statement(StatementKind kind, uint32_t a, uint32_t b = 0) { m_statements.append({ kind, 0, 0, a, b, 0 }); }
    void set(uint32_t variable, uint32_t value) { statement(StatementKind::Eval, node(Op::SetVar, Type::I64, variable, value)); }
    void store(uint32_t address, uint32_t value) { statement(StatementKind::Eval, node(Op::Store, Type::I64, address, value, 0, static_cast<uint8_t>(Type::I64))); }

    void* compile(uint32_t flags = 0, uint32_t frameThatIsLeft = 0)
    {
        uint32_t parameters = m_extra.size();
        m_extra.appendVector(m_parameters);
        Input input { };
        input.nodes = m_nodes.span().data();
        input.statements = m_statements.span().data();
        input.variables = m_variables.span().data();
        input.scopes = m_scopes.data();
        input.extra = m_extra.span().data();
        input.aliasOfLabel = m_aliasOfLabel.span().data();
        input.function.endOfStatements = m_statements.size();
        input.function.endOfVariables = m_variables.size();
        input.function.firstScope = 1;
        input.function.endOfScopes = m_scopes.size();
        input.function.endOfLabels = m_aliasOfLabel.size();
        input.function.endOfNodes = m_nodes.size();
        input.function.parameters = parameters;
        input.function.numberOfParameters = m_parameters.size() / 4;
        input.function.flags = flags;
        input.function.symbol = ownSymbol;
        input.labels = m_labels.span().data();
        input.numberOfLabels = m_labels.size();
        input.frameThatIsLeft = frameThatIsLeft;
        input.patterns = patterns.data();
        input.context = this;
        input.encode = encode;
        input.take = take;
        input.followsWindows = m_followsWindows;
        input.validates = true;
        C::compile(input);
        return m_code;
    }

    uint64_t addressOfLabel(unsigned index) const { return m_addressesOfLabels[index]; }

private:
    static constexpr uint32_t firstOperandOfAddition = Pattern::anyRegister | (isX86_64() ? Pattern::continues : 0);
    static constexpr std::array<uint32_t, 17> patterns {
        0, 0, 0, 1 | 2 << 16, 0, 0, Pattern::anyRegister, firstOperandOfAddition, Pattern::anyRegister | Pattern::staysApart,
        0, 0, 0, 1 | 1 << 16, 0, 0, Pattern::anyRegister, Pattern::anyRegister,
    };

    // All symbols lie at the start of the memory, and the words with their addresses behind the first.
    static void take(void* context, const Output* output)
    {
        auto& function = *static_cast<TestCFunction*>(context);
        uint8_t* code = MemoryOfCFunctionTests::allocate(output->size);
        AOT_TEST_CHECK(!(std::bit_cast<uintptr_t>(code) % output->alignment));
        memcpySpan(std::span(code, output->size), std::span(output->code, output->size));
        for (const Reference& reference : std::span(output->references, output->numberOfReferences)) {
            uint8_t* place = code + reference.offset;
            int64_t site = place - MemoryOfCFunctionTests::start();
            int64_t target = reference.addend + (reference.target == TargetOfReference::WordWithAddress ? 8 : 0);
            uint32_t word = WTF::unalignedLoad<uint32_t>(place);
            switch (reference.kind) {
            case KindOfReference::Near32:
                word = target - site;
                break;
            case KindOfReference::Branch26:
                word |= (target - site) >> 2 & 0x3ffffff;
                break;
            case KindOfReference::Page21: {
                int64_t pages = (target >> 12) - (site >> 12);
                word |= (pages & 3) << 29 | (pages >> 2 & 0x7ffff) << 5;
                break;
            }
            case KindOfReference::OffsetInPage: {
                bool isLoad = word >> 30 == 3;
                word |= (target & 0xfff) >> (isLoad ? 3 : 0) << 10;
                break;
            }
            }
            WTF::unalignedStore<uint32_t>(place, word);
        }
        MacroAssembler::cacheFlush(code, output->size);
        for (uint32_t offset : std::span(output->offsetsOfLabels, function.m_labels.size()))
            function.m_addressesOfLabels.append(std::bit_cast<uint64_t>(code) + offset);
        function.m_saves.append(std::span(output->saves, output->numberOfSaves));
        function.m_endOfFrameSetup = output->endOfFrameSetup;
        function.m_code = code;
    }

    static const uint8_t* encode(void*, uint32_t pattern, const Bound* bound, uint32_t, const Manner*, uint32_t* size, uint32_t*)
    {
        static std::array<uint8_t, 5> bytes;
        auto number = [&](unsigned index) -> uint32_t { return bound[index].registerOrBase & (isARM64() ? 31 : 15); };
        if (isARM64()) {
            uint32_t word = pattern ? 0x9e660000 | number(1) << 5 | number(0) : 0x4e208400 | number(2) << 16 | number(1) << 5 | number(0);
            memcpySpan(std::span { bytes }, asByteSpan(word));
            *size = sizeof(word);
            return bytes.data();
        }
        uint32_t first = number(pattern ? 1 : 0);
        uint32_t second = number(pattern ? 0 : 2);
        bytes = { 0x66, static_cast<uint8_t>((pattern ? 0x48 : 0x40) | (first >> 3) << 2 | second >> 3), 0x0f, static_cast<uint8_t>(pattern ? 0x7e : 0xfc), static_cast<uint8_t>(0xc0 | (first & 7) << 3 | (second & 7)) };
        *size = bytes.size();
        return bytes.data();
    }

    uint32_t instruction(uint32_t pattern, Type type, std::span<const uint32_t> operands)
    {
        uint32_t first = m_extra.size();
        m_extra.append(operands);
        return node(Op::Insn, type, pattern, first, operands.size());
    }

    Vector<Node> m_nodes { Node { Op::Nop, Type::Void, 0, 0, 0, 0, 0 } };
    Vector<Statement> m_statements;
    Vector<Variable> m_variables { Variable { } };
    std::array<Scope, 2> m_scopes { };
    Vector<uint32_t> m_extra;
    Vector<uint32_t> m_parameters;
    Vector<uint32_t> m_aliasOfLabel { 0 };
    Vector<uint32_t> m_labels;
    Vector<uint64_t> m_addressesOfLabels;
    Vector<Save> m_saves;
    uint32_t m_endOfFrameSetup { 0 };
    bool m_followsWindows { false };
    void* m_code { nullptr };
};

static void cFunctionWithLongDoubleIsRefused()
{
    TestCFunction function;
    function.statement(StatementKind::Ret, function.node(Op::Load, Type::F80, function.get(function.parameter()), 0, 0, static_cast<uint8_t>(Type::F80)));
    AOT_TEST_CHECK(!function.compile());
}

#if !OS(WINDOWS)

// With something else in each register that a C function has to leave as it was.
static int64_t runTestCFunction(void* code, int64_t first, int64_t second = 0)
{
    AOT_TEST_CHECK(code);
    int64_t result = std::bit_cast<int64_t>(code);
    uint64_t changedBits;
    MemoryOfCFunctionTests::protect(PROT_READ | PROT_EXEC);
#if CPU(ARM64)
    register int64_t x0 asm("x0") = first;
    register int64_t x1 asm("x1") = second;
    register int64_t x2 asm("x2") = result;
    asm volatile(
        "mov x19, #19\n"
        "mov x20, #20\n"
        "mov x21, #21\n"
        "mov x22, #22\n"
        "mov x23, #23\n"
        "mov x24, #24\n"
        "mov x25, #25\n"
        "mov x26, #26\n"
        "mov x27, #27\n"
        "mov x28, #28\n"
        "blr x2\n"
        "sub x19, x19, #19\n"
        "sub x20, x20, #20\n"
        "sub x21, x21, #21\n"
        "sub x22, x22, #22\n"
        "sub x23, x23, #23\n"
        "sub x24, x24, #24\n"
        "sub x25, x25, #25\n"
        "sub x26, x26, #26\n"
        "sub x27, x27, #27\n"
        "sub x28, x28, #28\n"
        "orr x19, x19, x20\n"
        "orr x21, x21, x22\n"
        "orr x23, x23, x24\n"
        "orr x25, x25, x26\n"
        "orr x27, x27, x28\n"
        "orr x19, x19, x21\n"
        "orr x23, x23, x25\n"
        "orr x19, x19, x27\n"
        "orr x1, x19, x23\n"
        : "+r"(x0), "+r"(x1), "+r"(x2)
        :
        : "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17",
        "x19", "x20", "x21", "x22", "x23", "x24", "x25", "x26", "x27", "x28", "x30",
        "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
        "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31", "memory", "cc");
    result = x0;
    changedBits = x1;
#else
    asm volatile(
        "leaq -128(%%rsp), %%rsp\n"
        "pushq %%rbp\n"
        "movq %%rsp, %%rbp\n"
        "pushq %%rbx\n"
        "pushq %%r12\n"
        "pushq %%r13\n"
        "pushq %%r14\n"
        "pushq %%r15\n"
        "andq $-16, %%rsp\n"
        "movq $-103, %%rbx\n"
        "movq $-112, %%r12\n"
        "movq $-113, %%r13\n"
        "movq $-114, %%r14\n"
        "movq $-115, %%r15\n"
        "callq *%%rax\n"
        "leaq 103(%%rbx), %%rdx\n"
        "addq $112, %%r12\n"
        "orq %%r12, %%rdx\n"
        "addq $113, %%r13\n"
        "orq %%r13, %%rdx\n"
        "addq $114, %%r14\n"
        "orq %%r14, %%rdx\n"
        "addq $115, %%r15\n"
        "orq %%r15, %%rdx\n"
        "leaq -40(%%rbp), %%rsp\n"
        "popq %%r15\n"
        "popq %%r14\n"
        "popq %%r13\n"
        "popq %%r12\n"
        "popq %%rbx\n"
        "popq %%rbp\n"
        "leaq 128(%%rsp), %%rsp\n"
        : "+a"(result), "+D"(first), "+S"(second), "=d"(changedBits)
        :
        : "rcx", "r8", "r9", "r10", "r11", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
        "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "memory", "cc");
#endif
    MemoryOfCFunctionTests::protect(PROT_READ | PROT_WRITE);
    AOT_TEST_CHECK(!changedBits);
    return result;
}

static int64_t weighArgumentsOfTestCFunction(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e, int64_t f, int64_t g, int64_t h, int64_t i, int64_t j)
{
    return a + b * 2 + c * 3 + d * 4 + e * 5 + f * 6 + g * 7 + h * 8 + i * 9 + j * 10;
}

static uint32_t callWithTenArguments(TestCFunction& function, uint32_t variable)
{
    *std::bit_cast<void**>(MemoryOfCFunctionTests::start()) = std::bit_cast<void*>(&weighArgumentsOfTestCFunction);
    std::array<uint32_t, 10> arguments;
    for (unsigned index = 0; index < arguments.size(); ++index)
        arguments[index] = function.add(function.get(variable), function.constant(index));
    return function.call(arguments);
}

static constexpr int64_t resultOfCallWithTenArguments(int64_t value)
{
    return value * 55 + 330;
}

static void addUpTo(TestCFunction& function, uint32_t sum, uint32_t counter, uint32_t limit)
{
    uint32_t head = function.label();
    uint32_t end = function.label();
    function.statement(StatementKind::Label, head);
    function.statement(StatementKind::Brf, function.isLess(function.get(counter), function.get(limit)), end);
    function.set(sum, function.add(function.get(sum), function.get(counter)));
    function.set(counter, function.add(function.get(counter), function.constant(1)));
    function.statement(StatementKind::Jmp, 0, head);
    function.statement(StatementKind::Label, end);
    function.statement(StatementKind::Ret, function.get(sum));
}

static void cFunctionRunsLoop()
{
    TestCFunction function;
    uint32_t limit = function.parameter();
    uint32_t sum = function.variable(Type::I64);
    uint32_t counter = function.variable(Type::I64);
    function.set(sum, function.constant(0));
    function.set(counter, function.constant(0));
    addUpTo(function, sum, counter, limit);
    void* code = function.compile();
    AOT_TEST_CHECK(!runTestCFunction(code, 0));
    AOT_TEST_CHECK(runTestCFunction(code, 100) == 4950);
}

static void cFunctionFindsNoConstantInPinnedRegisters()
{
    for (int64_t value : { int64_t { 5 }, int64_t { -1 }, int64_t { JSValue::NumberTag }, int64_t { JSValue::NotCellMask }, int64_t { JSValue::DoubleEncodeOffset } }) {
        TestCFunction returns;
        returns.statement(StatementKind::Ret, returns.constant(value));
        AOT_TEST_CHECK(runTestCFunction(returns.compile(), 0) == value);

        TestCFunction adds;
        adds.statement(StatementKind::Ret, adds.add(adds.get(adds.parameter()), adds.constant(value)));
        AOT_TEST_CHECK(runTestCFunction(adds.compile(), 1000) == value + 1000);
    }
}

static void cFunctionSavesRegistersOfItsCaller()
{
    constexpr unsigned numberOfValues = 12;
    TestCFunction function;
    uint32_t words = function.parameter();
    uint32_t seed = function.parameter();
    std::array<uint32_t, numberOfValues> variables;
    std::array<int64_t, numberOfValues> values;
    for (unsigned index = 0; index < numberOfValues; ++index) {
        values[index] = int64_t { 1 } << (index + 20);
        variables[index] = function.variable(Type::I64);
        function.set(variables[index], function.load(function.add(function.get(words), function.constant(index * 8))));
    }
    uint32_t sum = callWithTenArguments(function, seed);
    for (uint32_t variable : variables)
        sum = function.add(sum, function.get(variable));
    function.statement(StatementKind::Ret, sum);
    AOT_TEST_CHECK(runTestCFunction(function.compile(), std::bit_cast<int64_t>(values.data()), 3) == resultOfCallWithTenArguments(3) + (int64_t { 4095 } << 20));
}

static void cFunctionMovesStackPointer()
{
    TestCFunction function;
    uint32_t bytes = function.parameter();
    uint32_t seed = function.parameter();
    uint32_t room = function.variable(Type::I64);
    function.set(room, function.node(Op::Alloca, Type::I64, function.get(bytes)));
    function.store(function.get(room), function.constant(1000000));
    uint32_t result = callWithTenArguments(function, seed);
    function.statement(StatementKind::Ret, function.add(result, function.load(function.get(room))));
    void* code = function.compile(Function::movesStackPointer);
    for (int64_t size : { 8, 24, 4000 })
        AOT_TEST_CHECK(runTestCFunction(code, size, 7) == resultOfCallWithTenArguments(7) + 1000000);
}

static void cFunctionFindsVolatileVariableInFrameThatIsLeft()
{
    TestCFunction function;
    uint32_t limit = function.parameter();
    uint32_t frame = function.parameter();
    uint32_t sum = function.variable(Type::I64);
    uint32_t counter = function.variable(Type::I64, 8, Variable::isVolatile | Variable::liesInFrameThatIsLeft, -8);
    function.set(sum, function.constant(0));
    addUpTo(function, sum, counter, limit);
    std::array<int64_t, 2> words { 0, 98 };
    AOT_TEST_CHECK(runTestCFunction(function.compile(0, frame), 100, std::bit_cast<int64_t>(words.data() + words.size())) == 98 + 99);
    AOT_TEST_CHECK(words[1] == 100);
}

static void cFunctionMayReachOutsideOfItsFrameWhereItNeverRuns()
{
    for (int64_t distance : { int64_t { -8 }, int64_t { 12 }, int64_t { INT32_MAX }, int64_t { INT32_MIN }, int64_t { 1 } << 40 }) {
        TestCFunction function;
        uint32_t never = function.parameter();
        uint32_t array = function.variable(Type::Agg, 16, Variable::hasAddress);
        uint32_t end = function.label();
        function.store(function.node(Op::LAddr, Type::I64, array, 8), function.constant(42));
        function.statement(StatementKind::Brf, function.isLess(function.constant(0), function.get(never)), end);
        function.store(function.add(function.node(Op::LAddr, Type::I64, array), function.constant(distance)), function.constant(1));
        function.statement(StatementKind::Label, end);
        function.statement(StatementKind::Ret, function.load(function.node(Op::LAddr, Type::I64, array, 8)));
        AOT_TEST_CHECK(runTestCFunction(function.compile(), 0) == 42);
    }
}

static void cFunctionLoadsAgainInLoopWithTwoEntries()
{
    TestCFunction function;
    uint32_t word = function.parameter();
    uint32_t skipsFirstEntry = function.parameter();
    uint32_t sum = function.variable(Type::I64);
    uint32_t turns = function.variable(Type::I64);
    uint32_t first = function.label();
    uint32_t second = function.label();
    function.set(sum, function.load(function.get(word)));
    function.set(turns, function.constant(0));
    function.statement(StatementKind::Brt, function.isLess(function.constant(0), function.get(skipsFirstEntry)), second);
    function.statement(StatementKind::Label, first);
    function.set(turns, function.add(function.get(turns), function.constant(1)));
    function.statement(StatementKind::Label, second);
    function.set(sum, function.add(function.get(sum), function.load(function.get(word))));
    function.store(function.get(word), function.add(function.load(function.get(word)), function.constant(1)));
    function.statement(StatementKind::Brt, function.isLess(function.get(turns), function.constant(3)), first);
    function.statement(StatementKind::Ret, function.get(sum));
    void* code = function.compile();
    int64_t value = 1;
    AOT_TEST_CHECK(runTestCFunction(code, std::bit_cast<int64_t>(&value), 0) == 1 + 1 + 2 + 3);
    value = 1;
    AOT_TEST_CHECK(runTestCFunction(code, std::bit_cast<int64_t>(&value), 1) == 1 + 1 + 2 + 3 + 4);
}

static void cFunctionAddsLargeDistanceToSymbol()
{
    for (int64_t distance : { int64_t { 8 }, int64_t { -8 }, int64_t { INT32_MIN }, int64_t { INT32_MAX }, int64_t { 1 } << 40 }) {
        TestCFunction function;
        function.statement(StatementKind::Ret, function.node(Op::GAddr, Type::I64, TestCFunction::otherSymbol, static_cast<uint32_t>(distance), static_cast<uint64_t>(distance) >> 32));
        AOT_TEST_CHECK(runTestCFunction(function.compile(), 0) == std::bit_cast<int64_t>(MemoryOfCFunctionTests::start()) + distance);
    }
}

static void cFunctionFindsAddressInWord()
{
    TestCFunction function;
    function.statement(StatementKind::Ret, function.node(Op::GAddr, Type::I64, TestCFunction::otherSymbol, 5, 0, Node::goesThroughWord));
    WTF::unalignedStore<int64_t>(MemoryOfCFunctionTests::start() + 8, 37);
    AOT_TEST_CHECK(runTestCFunction(function.compile(), 0) == 42);
}

static void cFunctionJumpsToAddressOfLabel()
{
    TestCFunction function;
    uint32_t target = function.parameter();
    uint32_t value = function.parameter();
    function.statement(StatementKind::IJmp, function.get(target));
    for (int64_t addend : { 10, 20 }) {
        function.statement(StatementKind::Label, function.labelWithAddress());
        function.statement(StatementKind::Ret, function.add(function.get(value), function.constant(addend)));
    }
    void* code = function.compile();
    AOT_TEST_CHECK(runTestCFunction(code, function.addressOfLabel(0), 1) == 11);
    AOT_TEST_CHECK(runTestCFunction(code, function.addressOfLabel(1), 1) == 21);
}

static void cFunctionStoresResultThatComesInTwoRegisters()
{
    struct Pair {
        int64_t first;
        int64_t second;
    };
    constexpr uint8_t twoGeneralRegisters = 1 | 1 << 2;
    *std::bit_cast<Pair (**)()>(MemoryOfCFunctionTests::start()) = [] { return Pair { 30, 12 }; };
    TestCFunction function;
    uint32_t pair = function.variable(Type::Agg, 16, Variable::hasAddress);
    function.statement(StatementKind::Eval, function.callThatFills(pair, twoGeneralRegisters));
    function.statement(StatementKind::Ret, function.add(function.load(function.node(Op::LAddr, Type::I64, pair)), function.load(function.node(Op::LAddr, Type::I64, pair, 8))));
    AOT_TEST_CHECK(runTestCFunction(function.compile(), 0) == 42);
}

static void cFunctionChangesWordAtomically()
{
    constexpr uint8_t word = static_cast<uint8_t>(Type::I64);
    for (auto [op, after] : { std::pair { Op::Nop, 6 }, { Op::Add, 18 }, { Op::Sub, 6 }, { Op::And, 4 }, { Op::Or, 14 }, { Op::Xor, 10 } }) {
        TestCFunction function;
        uint32_t address = function.parameter();
        function.statement(StatementKind::Ret, function.node(Op::Atomic, Type::I64, function.get(address), function.get(function.parameter()), static_cast<uint32_t>(op), word));
        int64_t value = 12;
        AOT_TEST_CHECK(runTestCFunction(function.compile(), std::bit_cast<int64_t>(&value), 6) == 12);
        AOT_TEST_CHECK(value == after);
    }

    TestCFunction function;
    uint32_t address = function.parameter();
    function.statement(StatementKind::Ret, function.node(Op::CmpXchg, Type::I32, function.get(address), function.node(Op::Trunc, Type::I32, function.get(function.parameter())), function.node(Op::Const, Type::I32, 0, 7), static_cast<uint8_t>(Type::I8)));
    void* code = function.compile();
    int8_t byte = -3;
    AOT_TEST_CHECK(static_cast<int32_t>(runTestCFunction(code, std::bit_cast<int64_t>(&byte), 3)) == -3 && byte == -3);
    AOT_TEST_CHECK(static_cast<int32_t>(runTestCFunction(code, std::bit_cast<int64_t>(&byte), -3)) == -3 && byte == 7);
}

static void cFunctionRotatesByVariable()
{
    constexpr uint64_t value = 0x0123456789abcdef;
    for (Op op : { Op::Ror, isX86_64() ? Op::Rol : Op::Ror }) {
        for (Type type : { Type::I32, Type::I64 }) {
            TestCFunction function;
            uint32_t rotated = function.get(function.parameter());
            if (type == Type::I32)
                rotated = function.node(Op::Trunc, Type::I32, rotated);
            function.statement(StatementKind::Ret, function.node(op, type, rotated, function.node(Op::Trunc, Type::I32, function.get(function.parameter()))));
            void* code = function.compile();
            for (int amount : { 0, 5, 40, -3 }) {
                int toRight = op == Op::Ror ? amount : -amount;
                uint64_t result = runTestCFunction(code, value, amount);
                AOT_TEST_CHECK(type == Type::I64 ? result == std::rotr(value, toRight) : static_cast<uint32_t>(result) == std::rotr(static_cast<uint32_t>(value), toRight));
            }
        }
    }
}

static void cFunctionHasInstructionsThatTheFrontEndEncodes()
{
    constexpr uint8_t vector = static_cast<uint8_t>(Type::V128);
    TestCFunction function;
    uint32_t left = function.parameter();
    uint32_t right = function.parameter();
    uint32_t sum = function.variable(Type::V128, 16);
    auto load = [&](uint32_t address) { return function.node(Op::Load, Type::V128, function.get(address), 0, 0, vector); };
    function.statement(StatementKind::Eval, function.node(Op::SetVar, Type::V128, sum, function.addBytes(load(left), load(right)), 0, vector));
    function.statement(StatementKind::Eval, function.node(Op::Store, Type::V128, function.get(left), function.addBytes(function.node(Op::Var, Type::V128, sum, 0, 0, vector), load(right)), 0, vector));
    function.statement(StatementKind::Ret, function.lowerHalf(function.node(Op::Var, Type::V128, sum, 0, 0, vector)));
    std::array<uint64_t, 2> first { 0x01ff, 0xf000000000000003 };
    std::array<uint64_t, 2> second { 0x0202, 0x1000000000000004 };
    AOT_TEST_CHECK(runTestCFunction(function.compile(), std::bit_cast<int64_t>(&first), std::bit_cast<int64_t>(&second)) == 0x0301);
    AOT_TEST_CHECK(first[0] == 0x0503 && first[1] == 0x100000000000000b);
}

#if !ENABLE(RETURN_ADDRESS_SIGNING)

#if CPU(ARM64)
#define AOT_TEST_AS_ON_WINDOWS
#else
#define AOT_TEST_AS_ON_WINDOWS __attribute__((ms_abi))
#endif

// By the index of the Reg.
using RegistersAroundTestCFunction = std::array<std::array<uint64_t, 2>, 64>;

static constexpr RegistersAroundTestCFunction registersAheadOfTestCFunction = [] {
    RegistersAroundTestCFunction result { };
    for (uint64_t index = 0; index < result.size(); ++index)
        result[index] = { 1000 + index, 2000 + index };
    return result;
}();

static int64_t runTestCFunctionAsOnWindows(void* code, int64_t first, int64_t second = 0)
{
    AOT_TEST_CHECK(code);
    int64_t result = std::bit_cast<int64_t>(code);
    auto registers = registersAheadOfTestCFunction;
    MemoryOfCFunctionTests::protect(PROT_READ | PROT_EXEC);
#if CPU(ARM64)
    register int64_t x0 asm("x0") = first;
    register int64_t x1 asm("x1") = second;
    register int64_t x2 asm("x2") = result;
    register void* x3 asm("x3") = registers.data();
    asm volatile(
        "str x3, [sp, #-16]!\n"
        ".irp n, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28\n"
        "ldr x\\n, [x3, #\\n * 16]\n"
        ".endr\n"
        ".irp n, 8, 9, 10, 11, 12, 13, 14, 15\n"
        "ldr d\\n, [x3, #512 + \\n * 16]\n"
        ".endr\n"
        "blr x2\n"
        "ldr x3, [sp], #16\n"
        ".irp n, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28\n"
        "str x\\n, [x3, #\\n * 16]\n"
        ".endr\n"
        ".irp n, 8, 9, 10, 11, 12, 13, 14, 15\n"
        "str d\\n, [x3, #512 + \\n * 16]\n"
        ".endr\n"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
        :
        : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17",
        "x19", "x20", "x21", "x22", "x23", "x24", "x25", "x26", "x27", "x28", "x30",
        "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15", "v16", "v17", "v18", "v19",
        "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31", "memory", "cc");
    result = x0;
#else
    void* address = registers.data();
    asm volatile(
        "leaq -128(%%rsp), %%rsp\n"
        "pushq %%rbp\n"
        "movq %%rsp, %%rbp\n"
        "pushq %%rdi\n"
        "andq $-16, %%rsp\n"
        "subq $32, %%rsp\n"
        ".irp n, 12, 13, 14, 15\n"
        "movq \\n * 16(%%rdi), %%r\\n\n"
        ".endr\n"
        ".irp n, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15\n"
        "movups 256 + \\n * 16(%%rdi), %%xmm\\n\n"
        ".endr\n"
        "movq 48(%%rdi), %%rbx\n"
        "movq 96(%%rdi), %%rsi\n"
        "movq 112(%%rdi), %%rdi\n"
        "callq *%%rax\n"
        "movq -8(%%rbp), %%rcx\n"
        ".irp n, 12, 13, 14, 15\n"
        "movq %%r\\n, \\n * 16(%%rcx)\n"
        ".endr\n"
        ".irp n, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15\n"
        "movups %%xmm\\n, 256 + \\n * 16(%%rcx)\n"
        ".endr\n"
        "movq %%rbx, 48(%%rcx)\n"
        "movq %%rsi, 96(%%rcx)\n"
        "movq %%rdi, 112(%%rcx)\n"
        "leave\n"
        "leaq 128(%%rsp), %%rsp\n"
        : "+a"(result), "+c"(first), "+d"(second), "+D"(address)
        :
        : "rbx", "rsi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
        "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "memory", "cc");
#endif
    MemoryOfCFunctionTests::protect(PROT_READ | PROT_WRITE);
    AOT_TEST_CHECK(registers == registersAheadOfTestCFunction);
    return result;
}

static const TestCFunction* testCFunctionThatRuns;

AOT_TEST_AS_ON_WINDOWS static int64_t findSavesOfTestCFunction(const uint8_t* frame, int64_t b, int64_t c, int64_t d, int64_t e, int64_t f, int64_t g, int64_t h, int64_t i, int64_t j)
{
    for (const Save& save : testCFunctionThatRuns->saves()) {
        size_t size = isX86_64() && Reg::fromIndex(save.reg).isFPR() ? 16 : 8;
        AOT_TEST_CHECK(equalSpans(std::span(frame + save.offsetFromFramePointer, size), asByteSpan(registersAheadOfTestCFunction[save.reg]).first(size)));
    }
    return weighArgumentsOfTestCFunction(0, b, c, d, e, f, g, h, i, j);
}

static void cFunctionSavesWhatWindowsCountsOn()
{
    constexpr unsigned numberOfValues = 12;
    constexpr uint8_t number = static_cast<uint8_t>(Type::F64);
    *std::bit_cast<void**>(MemoryOfCFunctionTests::start()) = std::bit_cast<void*>(&findSavesOfTestCFunction);
    for (uint32_t bytesInFrame : { 16, 3000, 4080, 20000 }) {
        for (uint32_t flags : { 0u, Function::movesStackPointer }) {
            TestCFunction function;
            function.followWindows();
            testCFunctionThatRuns = &function;
            uint32_t words = function.parameter();
            uint32_t seed = function.parameter();
            uint32_t array = function.variable(Type::Agg, bytesInFrame, Variable::hasAddress);
            uint32_t room = function.variable(Type::I64);
            function.set(room, flags ? function.node(Op::Alloca, Type::I64, function.constant(bytesInFrame)) : function.node(Op::LAddr, Type::I64, array, 8));
            function.store(function.get(room), function.constant(7000));
            function.store(function.node(Op::LAddr, Type::I64, array), function.constant(80000));

            std::array<uint32_t, numberOfValues> integers;
            std::array<uint32_t, numberOfValues> numbers;
            std::array<double, numberOfValues> values;
            for (unsigned index = 0; index < numberOfValues; ++index) {
                values[index] = 1 << index;
                uint32_t address = function.add(function.get(words), function.constant(index * 8));
                numbers[index] = function.variable(Type::F64);
                function.statement(StatementKind::Eval, function.node(Op::SetVar, Type::F64, numbers[index], function.node(Op::Load, Type::F64, address, 0, 0, number), 0, number));
                integers[index] = function.variable(Type::I64);
                function.set(integers[index], function.node(Op::F2I, Type::I64, function.node(Op::Var, Type::F64, numbers[index], 0, 0, number)));
            }
            std::array<uint32_t, 10> arguments { function.node(Op::FrameAddr, Type::I64) };
            for (unsigned index = 1; index < arguments.size(); ++index)
                arguments[index] = function.add(function.get(seed), function.constant(index));
            uint32_t sum = function.variable(Type::I64);
            for (unsigned turn = 0; turn < 3; ++turn) {
                uint32_t value = function.call(arguments);
                for (unsigned index = 0; index < numberOfValues; ++index) {
                    uint32_t doubled = function.node(Op::Add, Type::F64, function.node(Op::Var, Type::F64, numbers[index], 0, 0, number), function.node(Op::Var, Type::F64, numbers[index], 0, 0, number));
                    function.statement(StatementKind::Eval, function.node(Op::SetVar, Type::F64, numbers[index], doubled, 0, number));
                    value = function.add(value, function.add(function.get(integers[index]), function.node(Op::F2I, Type::I64, function.node(Op::Var, Type::F64, numbers[index], 0, 0, number))));
                }
                function.set(sum, value);
            }
            function.statement(StatementKind::Ret, function.add(function.get(sum), function.add(function.load(function.get(room)), function.load(function.node(Op::LAddr, Type::I64, array)))));
            void* code = function.compile(flags | Function::namesItsFrame);
            AOT_TEST_CHECK(runTestCFunctionAsOnWindows(code, std::bit_cast<int64_t>(values.data()), 3) == resultOfCallWithTenArguments(3) - 3 + 4095 * 9 + 87000);
            AOT_TEST_CHECK(function.endOfFrameSetup());
            AOT_TEST_CHECK(function.saves().size() > 10);
        }
    }
}

static void cFunctionHasFrameOnWindowsIfItNeedsOne()
{
    for (uint32_t flags : { 0u, Function::isEntryPoint }) {
        TestCFunction function;
        function.followWindows();
        uint32_t first = function.parameter();
        uint32_t second = function.parameter();
        function.statement(StatementKind::Ret, function.add(function.get(first), function.add(function.get(second), function.get(second))));
        AOT_TEST_CHECK(runTestCFunctionAsOnWindows(function.compile(flags), 1, 20) == 41);
        AOT_TEST_CHECK(!function.endOfFrameSetup() == !flags);
    }
}

#undef AOT_TEST_AS_ON_WINDOWS

#endif // !ENABLE(RETURN_ADDRESS_SIGNING)

#if CPU(ARM64)

static void cFunctionStoresResultThatComesInThreeRegisters()
{
    using Floats = std::array<float, 3>;
    *std::bit_cast<Floats (**)()>(MemoryOfCFunctionTests::start()) = [] { return Floats { 1, 2, 3 }; };
    TestCFunction function;
    uint32_t floats = function.variable(Type::Agg, 16, Variable::hasAddress);
    function.statement(StatementKind::Eval, function.callThatFills(floats, Parts::floats + 2));
    function.statement(StatementKind::Ret, function.load(function.node(Op::LAddr, Type::I64, floats, 4)));
    AOT_TEST_CHECK(runTestCFunction(function.compile(), 0) == std::bit_cast<int64_t>(std::array { 2.0f, 3.0f }));
}

#endif

#endif // !OS(WINDOWS)

} // namespace C

std::span<const NativeTest> cFunctionTests()
{
    static constexpr NativeTest tests[] = {
        { "c-function/long-double-is-refused"_s, C::cFunctionWithLongDoubleIsRefused },
#if !OS(WINDOWS)
        { "c-function/loop"_s, C::cFunctionRunsLoop },
        { "c-function/no-constant-lies-in-a-pinned-register"_s, C::cFunctionFindsNoConstantInPinnedRegisters },
        { "c-function/registers-of-the-caller-are-saved"_s, C::cFunctionSavesRegistersOfItsCaller },
        { "c-function/stack-pointer-moves"_s, C::cFunctionMovesStackPointer },
        { "c-function/volatile-variable-in-the-frame-that-is-left"_s, C::cFunctionFindsVolatileVariableInFrameThatIsLeft },
        { "c-function/access-outside-of-the-frame-that-never-runs"_s, C::cFunctionMayReachOutsideOfItsFrameWhereItNeverRuns },
        { "c-function/loop-with-two-entries-loads-again"_s, C::cFunctionLoadsAgainInLoopWithTwoEntries },
        { "c-function/address-in-a-word"_s, C::cFunctionFindsAddressInWord },
        { "c-function/large-distance-from-a-symbol"_s, C::cFunctionAddsLargeDistanceToSymbol },
        { "c-function/jump-to-the-address-of-a-label"_s, C::cFunctionJumpsToAddressOfLabel },
        { "c-function/result-in-two-registers-is-stored"_s, C::cFunctionStoresResultThatComesInTwoRegisters },
        { "c-function/atomic-change-of-a-word"_s, C::cFunctionChangesWordAtomically },
        { "c-function/rotation-by-a-variable"_s, C::cFunctionRotatesByVariable },
        { "c-function/instructions-that-the-front-end-encodes"_s, C::cFunctionHasInstructionsThatTheFrontEndEncodes },
#if !ENABLE(RETURN_ADDRESS_SIGNING)
        { "c-function/windows/registers-of-the-caller-are-saved"_s, C::cFunctionSavesWhatWindowsCountsOn },
        { "c-function/windows/frame-if-needed"_s, C::cFunctionHasFrameOnWindowsIfItNeedsOne },
#endif
#if CPU(ARM64)
        { "c-function/result-in-three-registers-is-stored"_s, C::cFunctionStoresResultThatComesInThreeRegisters },
#endif
#endif
    };
    return tests;
}

} } // namespace JSC::AOT

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

#endif // ENABLE(AOT)
