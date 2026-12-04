/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTCLowering.h"

#if ENABLE(AOT)

#include "AOTMachineFrame.h"
#include "AOTMachineTarget.h"
#include "AOTMachineVectorMoves.h"
#include "AOTRelocation.h"
#include "AllowMacroScratchRegisterUsage.h"
#include <array>
#include <bit>
#include <wtf/UnalignedAccess.h>

namespace JSC { namespace AOT { namespace C {

using Machine::PatchParameters;
using Machine::ValueRep;

#if CPU(ARM64)
static constexpr std::array cArgumentGPRs { ARM64Registers::x0, ARM64Registers::x1, ARM64Registers::x2, ARM64Registers::x3, ARM64Registers::x4, ARM64Registers::x5, ARM64Registers::x6, ARM64Registers::x7 };
static constexpr std::array cResultGPRs { ARM64Registers::x0, ARM64Registers::x1 };
static constexpr FPRReg firstCArgumentFPR = ARM64Registers::q0;
static constexpr GPRReg targetOfCTailCall = ARM64Registers::x9;
#else
static constexpr std::array cArgumentGPRs { X86Registers::edi, X86Registers::esi, X86Registers::edx, X86Registers::ecx, X86Registers::r8, X86Registers::r9 };
static constexpr std::array cArgumentGPRsOnWindows { X86Registers::ecx, X86Registers::edx, X86Registers::r8, X86Registers::r9 };
static constexpr std::array cResultGPRs { X86Registers::eax, X86Registers::edx };
static constexpr FPRReg firstCArgumentFPR = X86Registers::xmm0;
static constexpr GPRReg targetOfCTailCall = X86Registers::r10;
#endif
static constexpr unsigned numberOfCArgumentFPRs = 8;
static constexpr int32_t offsetOfIncomingCArguments = 16;

static Machine::Type machineTypeOf(Type type)
{
    switch (type) {
    case Type::I8:
    case Type::U8:
    case Type::I16:
    case Type::U16:
    case Type::I32:
        return Machine::Int32;
    case Type::I64:
        return Machine::Int64;
    case Type::F32:
        return Machine::Float;
    case Type::F64:
        return Machine::Double;
    case Type::V128:
        return Machine::Vector128;
    case Type::V256:
        return Machine::Vector256;
    case Type::V512:
        return Machine::Vector512;
    case Type::F80:
    case Type::Agg:
    case Type::Void:
        return Machine::Void;
    }
    RELEASE_ASSERT_NOT_REACHED();
}

static Type unsignedCTypeOfSize(uint32_t bytes)
{
    return bytes == 8 ? Type::I64 : bytes == 4 ? Type::I32 : bytes == 2 ? Type::U16 : Type::U8;
}

static unsigned sizeOfCType(Type type)
{
    if (isVector(type))
        return Machine::sizeOf(machineTypeOf(type));
    return type <= Type::U8 ? 1 : type <= Type::U16 ? 2 : type == Type::I32 || type == Type::F32 ? 4 : 8;
}

std::span<const GPRReg> Lowering::argumentGPRs() const
{
#if CPU(X86_64)
    if (m_input.followsWindows)
        return cArgumentGPRsOnWindows;
#endif
    return cArgumentGPRs;
}

Reg Lowering::registerOfArgument(uint32_t place) const
{
    if (place >= Place::fpr)
        return static_cast<FPRReg>(firstCArgumentFPR + (place & Place::numberMask));
#if CPU(ARM64)
    // The address of the result follows the arguments, in x8.
    return static_cast<GPRReg>(ARM64Registers::x0 + place);
#else
    return argumentGPRs()[place];
#endif
}

static Vector<ValueRep, 1> registersOfCResults(std::span<const Machine::Type> types)
{
    Vector<ValueRep, 1> registers;
    unsigned gprs = 0;
    unsigned fprs = 0;
    for (Machine::Type type : types)
        registers.append(type.isInt() ? ValueRep::reg(cResultGPRs[gprs++]) : ValueRep::reg(static_cast<FPRReg>(firstCArgumentFPR + fprs++)));
    return registers;
}

#if CPU(X86_64)
static void putBytesOfCInstruction(CCallHelpers& jit, std::initializer_list<int> bytes)
{
    for (int byte : bytes)
        jit.m_assembler.buffer().putByte(static_cast<int8_t>(byte));
}
#endif

// Instructions without VEX wait for them.
static void clearUpperHalvesOfCVectors([[maybe_unused]] CCallHelpers& jit)
{
#if CPU(X86_64)
    putBytesOfCInstruction(jit, { 0xc5, 0xf8, 0x77 });
#endif
}

// On Windows the stack grows by a page at a time.
static void touchCStackDownTo(CCallHelpers& jit, GPRReg lowest, GPRReg cursor)
{
    auto touch = [&](GPRReg address) {
#if CPU(ARM64)
        jit.load64(CCallHelpers::Address(address), ARM64Registers::zr);
#else
        jit.m_assembler.cmpl_im(0, 0, address);
#endif
    };
    jit.move(CCallHelpers::stackPointerRegister, cursor);
    CCallHelpers::Label again = jit.label();
    touch(cursor);
    jit.sub64(CCallHelpers::TrustedImm32(4 * KB), cursor);
    jit.branch64(CCallHelpers::Above, cursor, lowest).linkTo(again, &jit);
    touch(lowest);
}

// A call on ARM64 touches nothing, so two frames have to stay within a page.
static constexpr unsigned mostBytesOfCStackTakenUntouched = isARM64() ? 2 * KB : 4 * KB - 16;

static void touchCFrame(void*, CCallHelpers& jit, const Machine::Frame&, const Machine::StackCheckSite& site)
{
    if (site.bytesBelowFrameRecord <= mostBytesOfCStackTakenUntouched)
        return;
#if CPU(ARM64)
    GPRReg lowest = jit.getCachedDataTempRegisterIDAndInvalidate();
    GPRReg cursor = jit.getCachedMemoryTempRegisterIDAndInvalidate();
    jit.sub64(CCallHelpers::framePointerRegister, CCallHelpers::TrustedImm32(site.bytesBelowFrameRecord), lowest);
#else
    GPRReg lowest = X86Registers::r10;
    GPRReg cursor = jit.scratchRegister();
    jit.add64(CCallHelpers::TrustedImm32(-static_cast<int32_t>(site.bytesBelowFrameRecord)), CCallHelpers::framePointerRegister, lowest);
#endif
    touchCStackDownTo(jit, lowest, cursor);
}

static bool isWideCVector(Machine::Type type)
{
    return type == Machine::Vector256 || type == Machine::Vector512;
}

static constexpr uint64_t bytesOfCProgram = 1536 * MB;

Lowering::Lowering(const Input& input, const Graph& graph, Machine::Procedure& proc, Machine::AbstractHeap memory)
    : m_input(input)
    , m_graph(graph)
    , m_proc(proc)
    , m_out(proc)
    , m_memory(memory)
{
    m_blocks.grow(graph.blocks().size());
    m_values.fill(nullptr, graph.targetOfDispatch() + 1);
    if (graph.holdsVectors())
        proc.noteVectors();
    if (input.followsWindows)
        proc.setStackCheckGenerator(touchCFrame, nullptr);
    Machine::RegisterFile file = Machine::registerFileFor(proc.traits());
    m_registersLostInCalls = Machine::maskOf(RegisterSet::registersToSaveForCCall(RegisterSet::allRegisters())) & ~(file.calleeSaved & ~file.calleeSavedInPart);
}

// Scopes that do not overlap share the stack.
void Lowering::layOutVariablesInMemory()
{
    const Function& function = m_input.function;
    m_homes.fill({ Home::StackSlot, 0 }, function.endOfVariables);
    for (uint32_t index = 0; index < function.numberOfParameters; ++index) {
        const uint32_t* parameter = m_input.extra + function.parameters + index * 4;
        if (parameter[1] >= Place::stack && !m_graph.isValue(parameter[0]))
            m_homes[parameter[0]] = { Home::IncomingArguments, offsetOfIncomingCArguments + (parameter[1] & Place::numberMask) };
    }

    auto needsRoom = [&](uint32_t variable) {
        return m_graph.isUsed(variable) && !m_graph.isValue(variable) && m_homes[variable].first == Home::StackSlot && !(m_input.variables[variable].flags & Variable::liesInFrameThatIsLeft);
    };
    constexpr uint64_t mostBytes = 1 * GB;
    Vector<uint64_t> sizeOfScope(FillWith { }, function.endOfScopes, 0);
    for (uint32_t variable = 1; variable < function.endOfVariables; ++variable) {
        if (!needsRoom(variable))
            continue;
        const Variable& data = m_input.variables[variable];
        uint64_t offset = WTF::roundUpToMultipleOf(std::clamp(data.alignment, 1u, 16u), sizeOfScope[data.scope]);
        m_homes[variable].second = offset;
        sizeOfScope[data.scope] = offset + std::max(data.size, 1u);
    }

    Vector<uint64_t> startOfScope(FillWith { }, function.endOfScopes, 0);
    uint64_t bytes = 0;
    for (uint32_t scope = function.firstScope; scope < function.endOfScopes; ++scope) {
        uint32_t parent = m_input.scopes[scope].parent;
        startOfScope[scope] = startOfScope[parent] + WTF::roundUpToMultipleOf<16>(sizeOfScope[parent]);
        bytes = std::max(bytes, startOfScope[scope] + sizeOfScope[scope]);
    }
    m_isSupported = bytes <= mostBytes;
    if (!bytes || !m_isSupported)
        return;
    for (uint32_t variable = 1; variable < function.endOfVariables; ++variable) {
        if (needsRoom(variable))
            m_homes[variable].second += startOfScope[m_input.variables[variable].scope];
    }
    m_stackSlot = m_proc.addStackSlot(WTF::roundUpToMultipleOf<16>(bytes));
}

void Lowering::receiveArguments()
{
    const Function& function = m_input.function;
    unsigned namedFPRs = 0;
    for (uint32_t index = 0; index < function.numberOfParameters; ++index) {
        const uint32_t* parameter = m_input.extra + function.parameters + index * 4;
        uint32_t variable = parameter[0];
        uint32_t place = parameter[1];
        if (place >= Place::fpr && place < Place::stack)
            ++namedFPRs;
        if (!variable || !m_graph.isUsed(variable) || m_homes[variable].first == Home::IncomingArguments)
            continue;
        Type type = m_input.variables[variable].type;
        if (place >= Place::stack) {
            setValueOf(variable, load(type, m_out.framePointer(), offsetOfIncomingCArguments + (place & Place::numberMask)));
            continue;
        }
        Type typeInRegister = static_cast<Type>(parameter[3]);
        if (typeInRegister == Type::F80) {
            storeWholeRegister(registerOfArgument(place), addressOf(variable, parameter[2]));
            continue;
        }
        Reg reg = registerOfArgument(place);
        Value value = isVector(typeInRegister) ? m_out.vectorInArgumentRegister(reg.fpr(), machineTypeOf(typeInRegister)) : m_out.argumentRegister(reg);
        if (typeInRegister == Type::F32) {
            value = pure(Machine::Float, PureFunction::LowFloat, value, [](CCallHelpers& jit, const PatchParameters& params) {
                jit.moveDouble(params[1].fpr(), params[0].fpr());
            });
        }
        if (type == Type::Agg)
            store(typeInRegister, value, addressOf(variable, parameter[2]));
        else if (typeInRegister <= Type::I32)
            write(variable, extend(type, unary(Machine::Trunc, value)));
        else
            writeBits(variable, value);
    }

    if (!(function.flags & Function::isVariadic))
        return;
    for (unsigned index = function.namedGPRs; index < bytesOfHome() / 8; ++index)
        store(Type::I64, m_out.argumentRegister(argumentGPRs()[index]), m_out.framePointer(), offsetOfIncomingCArguments + index * 8);
    if (!function.saveArea)
        return;
    for (unsigned index = function.namedGPRs; index < cArgumentGPRs.size(); ++index)
        store(Type::I64, m_out.argumentRegister(cArgumentGPRs[index]), addressOf(function.saveArea, index * 8));
    for (unsigned index = namedFPRs; index < numberOfCArgumentFPRs; ++index)
        storeWholeRegister(registerOfArgument(Place::fpr | index), addressOf(function.saveArea, cArgumentGPRs.size() * 8 + index * 16));
}

void Lowering::storeWholeRegister(Reg reg, Value address)
{
    m_out.store(Machine::Store, m_out.vectorInArgumentRegister(reg.fpr()), baseOfAccess(address, 0, 16), 0, m_memory);
}

auto Lowering::plus(Value value, int64_t addend) -> Value
{
    return addend ? binary(Machine::Add, value, m_out.const64(addend)) : value;
}

auto Lowering::valueOf(uint32_t variable) -> Value
{
    if (Value value = m_values[variable])
        return value;
    Machine::Type type = machineTypeOf(m_graph.typeOf(variable));
    if (type == Machine::Double)
        return m_out.constDouble(0);
    if (type == Machine::Float)
        return m_out.constFloat(0);
    if (type.isVector())
        return vectorOfSameBits(type, false);
    return m_out.constantOfType(type, 0);
}

void Lowering::setValueOf(uint32_t variable, Value value)
{
    m_formerValues.append({ variable, m_values[variable] });
    m_values[variable] = value;
}

auto Lowering::read(uint32_t variable) -> Value
{
    if (m_graph.isValue(variable))
        return valueOf(variable);
    const Variable& data = m_input.variables[variable];
    return load(data.type, addressOf(variable, 0), 0, data.flags & Variable::isVolatile);
}

void Lowering::write(uint32_t variable, Value value)
{
    if (m_graph.isValue(variable))
        return setValueOf(variable, value);
    const Variable& data = m_input.variables[variable];
    store(data.type, value, addressOf(variable, 0), 0, data.flags & Variable::isVolatile);
}

// What has come in a register of either bank.
void Lowering::writeBits(uint32_t variable, Value value)
{
    Machine::Type type = machineTypeOf(m_input.variables[variable].type);
    write(variable, type == value->type() ? value : m_out.bitwiseCast(value, type));
}

auto Lowering::addressOf(uint32_t variable, int32_t offset) -> Value
{
    const Variable& data = m_input.variables[variable];
    if (data.flags & Variable::liesInFrameThatIsLeft)
        return plus(valueOf(m_input.frameThatIsLeft), static_cast<int64_t>(data.offset) + offset);
    auto [home, start] = m_homes[variable];
    return plus(home == Home::StackSlot ? m_out.slotBase(m_stackSlot) : m_out.framePointer(), static_cast<int64_t>(start) + offset);
}

uint32_t Lowering::symbolFor(Target target)
{
    auto result = m_symbolOfTarget.add(static_cast<uint64_t>(target.isWord) << 63 | static_cast<uint64_t>(target.symbol) << 32 | static_cast<uint32_t>(target.addend), m_targets.size());
    if (result.isNewEntry)
        m_targets.append(target);
    return result.iterator->value;
}

auto Lowering::addressOfSymbol(uint32_t symbol, int64_t addend) -> Value
{
    constexpr int64_t reach = 256 * MB;
    if (addend < -reach || addend >= (symbol ? reach : static_cast<int64_t>(bytesOfCProgram) + reach))
        return plus(addressOfSymbol(symbol, 0), addend);
    return m_out.addressOf(CodeSymbol { SymbolSpace::Function, symbolFor({ symbol, static_cast<int32_t>(addend) }) });
}

template<typename Generator>
auto Lowering::pure(Machine::Type type, PureFunction which, Value operand, const Generator& generator, unsigned numberOfScratchGPRs) -> Value
{
    Machine::PureFunction function { static_cast<uint64_t>(which) + 1, true };
    Value operands[] = { operand };
    if (Value found = m_out.findPurePatch(function, type, operands))
        return found;
    auto* patch = m_out.patch(type);
    patch->effects = Machine::Effects::none();
    patch->pureFunction = function;
    patch->append(operand, ValueRep::SomeRegister);
    patch->resultConstraints = { ValueRep::SomeRegister };
    patch->setRunsWithoutFrame(true);
    patch->setGenerator(generator);
    patch->numGPScratchRegisters = numberOfScratchGPRs;
    if (numberOfScratchGPRs)
        patch->clobber(RegisterSet::macroClobberedGPRs());
    m_out.recordPurePatch(patch);
    return patch;
}

Machine::PatchOperation* Lowering::orderedPatch(Machine::Type type)
{
    auto* patch = m_out.patch(type);
    patch->effects = Machine::Effects::none();
    patch->effects.controlDependent = true;
    patch->effects.reads = Machine::HeapSet::top();
    patch->effects.writes = Machine::HeapSet::top();
    patch->setRunsWithoutFrame(true);
    return patch;
}

Machine::PatchOperation* Lowering::patchOfStackPointer(Machine::Type type)
{
    auto* patch = orderedPatch(type);
    patch->setRunsWithoutFrame(false);
    patch->setNeedsFrameRecord(true);
    return patch;
}

auto Lowering::extend(Type type, Value value) -> Value
{
    if (type == Type::I8)
        return unary(Machine::SExt8, value);
    if (type == Type::I16)
        return unary(Machine::SExt16, value);
    if (type == Type::U8)
        return binary(Machine::BitAnd, value, m_out.const32(0xff));
    if (type == Type::U16)
        return binary(Machine::BitAnd, value, m_out.const32(0xffff));
    return value;
}

// Code that never runs may reach outside of the stack slot, which the backend takes for a mistake.
auto Lowering::baseOfAccess(Value address, int32_t offset, unsigned bytes) -> Value
{
    Value base = address;
    uint64_t start = offset;
    for (; base->opcode() == Machine::Add && base->child(1)->hasInt64(); base = base->child(0))
        start += base->child(1)->asInt64();
    if (base->opcode() != Machine::SlotBase || start <= m_stackSlot->byteSize() - bytes)
        return address;
    return m_out.opaque(address);
}

auto Lowering::load(Type type, Value address, int32_t offset, bool isVolatile) -> Value
{
    if (!isVolatile) {
        static constexpr std::array narrowLoads { Machine::Load8S, Machine::Load8Z, Machine::Load16S, Machine::Load16Z };
        return m_out.load(type < Type::I32 ? narrowLoads[static_cast<unsigned>(type)] : Machine::Load, machineTypeOf(type), baseOfAccess(address, offset, sizeOfCType(type)), offset, m_memory);
    }
    auto* patch = orderedPatch(machineTypeOf(type));
    patch->append(address, ValueRep::SomeRegister);
    patch->setGenerator([type, offset](CCallHelpers& jit, const PatchParameters& params) {
        CCallHelpers::Address from(params[1].gpr(), offset);
        if (isVector(type))
            Machine::loadVectorOfWidth(jit, Machine::widthOf(machineTypeOf(type)), from, params[0].fpr());
        else if (type == Type::F64)
            jit.loadDouble(from, params[0].fpr());
        else if (type == Type::F32)
            jit.loadFloat(from, params[0].fpr());
        else if (type <= Type::U8)
            jit.load8(from, params[0].gpr());
        else if (type <= Type::U16)
            jit.load16(from, params[0].gpr());
        else if (type == Type::I32)
            jit.load32(from, params[0].gpr());
        else
            jit.load64(from, params[0].gpr());
    });
    return type == Type::I8 || type == Type::I16 ? extend(type, patch) : patch;
}

void Lowering::store(Type type, Value value, Value address, int32_t offset, bool isVolatile)
{
    if (!isVolatile) {
        m_out.store(type <= Type::U8 ? Machine::Store8 : type <= Type::U16 ? Machine::Store16 : Machine::Store, value, baseOfAccess(address, offset, sizeOfCType(type)), offset, m_memory);
        return;
    }
    auto* patch = orderedPatch(Machine::Void);
    patch->append(value, ValueRep::SomeRegister);
    patch->append(address, ValueRep::SomeRegister);
    patch->setGenerator([type, offset](CCallHelpers& jit, const PatchParameters& params) {
        CCallHelpers::Address to(params[1].gpr(), offset);
        if (isVector(type))
            Machine::storeVectorOfWidth(jit, Machine::widthOf(machineTypeOf(type)), params[0].fpr(), to);
        else if (type == Type::F64)
            jit.storeDouble(params[0].fpr(), to);
        else if (type == Type::F32)
            jit.storeFloat(params[0].fpr(), to);
        else if (type <= Type::U8)
            jit.store8(params[0].gpr(), to);
        else if (type <= Type::U16)
            jit.store16(params[0].gpr(), to);
        else if (type == Type::I32)
            jit.store32(params[0].gpr(), to);
        else
            jit.store64(params[0].gpr(), to);
    });
}

auto Lowering::truncate(Value value, Machine::Type type) -> Value
{
    return pure(type, PureFunction::TruncateFloat, value, [fromDouble = value->type() == Machine::Double, to64Bits = type == Machine::Int64](CCallHelpers& jit, const PatchParameters& params) {
        if (fromDouble && to64Bits)
            jit.truncateDoubleToInt64(params[1].fpr(), params[0].gpr());
        else if (fromDouble)
            jit.truncateDoubleToInt32(params[1].fpr(), params[0].gpr());
        else if (to64Bits)
            jit.truncateFloatToInt64(params[1].fpr(), params[0].gpr());
        else
            jit.truncateFloatToInt32(params[1].fpr(), params[0].gpr());
    });
}

auto Lowering::rotateByVariable(Op op, Value value, Value amount) -> Value
{
    Machine::PureFunction function { static_cast<uint64_t>(op == Op::Rol ? PureFunction::RotateLeft : PureFunction::RotateRight) + 1, true };
    Value operands[] = { value, amount };
    if (Value found = m_out.findPurePatch(function, value->type(), operands))
        return found;
    auto* patch = m_out.patch(value->type());
    patch->effects = Machine::Effects::none();
    patch->pureFunction = function;
    patch->append(value, ValueRep::SomeRegister);
#if CPU(X86_64)
    patch->append(amount, ValueRep::reg(X86Registers::ecx));
    patch->clobberLate(Machine::maskOf(Reg(X86Registers::ecx)));
#else
    RELEASE_ASSERT(op == Op::Ror);
    patch->append(amount, ValueRep::SomeRegister);
#endif
    patch->resultConstraints = { ValueRep::SomeRegister };
    patch->setRunsWithoutFrame(true);
    patch->setClearsUpperHalf(value->type() == Machine::Int32);
    patch->setGenerator([op, has64Bits = value->type() == Machine::Int64](CCallHelpers& jit, const PatchParameters& params) {
        if (op == Op::Ror && has64Bits)
            jit.rotateRight64(params[1].gpr(), params[2].gpr(), params[0].gpr());
        else if (op == Op::Ror)
            jit.rotateRight32(params[1].gpr(), params[2].gpr(), params[0].gpr());
#if CPU(X86_64)
        else if (has64Bits)
            jit.rotateLeft64(params[1].gpr(), params[2].gpr(), params[0].gpr());
        else
            jit.rotateLeft32(params[1].gpr(), params[2].gpr(), params[0].gpr());
#endif
    });
    m_out.recordPurePatch(patch);
    return patch;
}

auto Lowering::arithmetic(Op op, Value left, Value right) -> Value
{
    static constexpr std::array opcodes {
        Machine::Add, Machine::Sub, Machine::Mul, Machine::Div, Machine::UDiv, Machine::Mod, Machine::UMod, Machine::BitAnd, Machine::BitOr, Machine::BitXor,
        Machine::Shl, Machine::ZShr, Machine::SShr, Machine::RotR, Machine::RotR, Machine::MulHigh, Machine::UMulHigh
    };
    static_assert(opcodes.size() == static_cast<size_t>(Op::UMulHi) - static_cast<size_t>(Op::Add) + 1);
    if ((op == Op::Rol || op == Op::Ror) && !right->hasInt32())
        return rotateByVariable(op, left, right);
    if (op == Op::Rol)
        right = binary(Machine::BitAnd, unary(Machine::Neg, right), m_out.const32(left->type() == Machine::Int64 ? 63 : 31));
    return binary(opcodes[static_cast<size_t>(op) - static_cast<size_t>(Op::Add)], left, right);
}

auto Lowering::compare(const Node& node) -> Value
{
    static constexpr std::array opcodes {
        Machine::Equal, Machine::NotEqual, Machine::LessThan, Machine::GreaterEqual, Machine::LessEqual, Machine::GreaterThan,
        Machine::Below, Machine::AboveEqual, Machine::BelowEqual, Machine::Above
    };
    static_assert(opcodes.size() == static_cast<size_t>(Condition::Unord));
    Value left = lower(node.a);
    Value right = lower(node.b);
    unsigned condition = node.x & ~Node::negatesCondition;
    Value result;
    if (condition < opcodes.size())
        result = binary(opcodes[condition], left, right);
    else
        result = binary(Machine::BitAnd, binary(Machine::Equal, left, left), binary(Machine::Equal, right, right));
    if (node.x & Node::negatesCondition || static_cast<Condition>(condition) == Condition::Unord)
        return binary(Machine::Equal, result, m_out.const32(0));
    return result;
}

#if CPU(ARM64)

// Op::Nop exchanges.
auto Lowering::atomic(Op op, Type type, Value operand, Value address, Value expected) -> Value
{
    if (expected)
        expected = extend(unsignedCTypeOfSize(sizeOfCType(type)), expected);
    auto* patch = orderedPatch(operand->type());
    patch->append(operand, ValueRep::SomeLateRegister);
    patch->append(address, ValueRep::SomeLateRegister);
    if (expected)
        patch->append(expected, ValueRep::SomeLateRegister);
    patch->resultConstraints = { ValueRep::SomeEarlyRegister };
    patch->clobber(RegisterSet::macroClobberedGPRs());
    patch->setGenerator([op, type, hasExpected = !!expected](CCallHelpers& jit, const PatchParameters& params) {
        AllowMacroScratchRegisterUsage allowScratch(jit);
        GPRReg old = params[0].gpr();
        GPRReg operandGPR = params[1].gpr();
        CCallHelpers::Address word(params[2].gpr());
        GPRReg scratch = jit.scratchRegister();
        GPRReg next = op == Op::Nop ? operandGPR : scratch;
        constexpr GPRReg hasFailed = CCallHelpers::memoryTempRegister;

        CCallHelpers::Label again = jit.label();
        if (type <= Type::U8)
            jit.loadLinkAcq8(word, old);
        else if (type <= Type::U16)
            jit.loadLinkAcq16(word, old);
        else if (type == Type::I32)
            jit.loadLinkAcq32(word, old);
        else
            jit.loadLinkAcq64(word, old);

        CCallHelpers::JumpList differs;
        if (hasExpected)
            differs.append(type == Type::I64 ? jit.branch64(CCallHelpers::NotEqual, old, params[3].gpr()) : jit.branch32(CCallHelpers::NotEqual, old, params[3].gpr()));
        if (op == Op::Add)
            jit.add64(old, operandGPR, next);
        else if (op == Op::Sub)
            jit.sub64(old, operandGPR, next);
        else if (op == Op::And)
            jit.and64(old, operandGPR, next);
        else if (op == Op::Or)
            jit.or64(old, operandGPR, next);
        else if (op == Op::Xor)
            jit.xor64(old, operandGPR, next);

        if (type <= Type::U8)
            jit.storeCondRel8(next, word, hasFailed);
        else if (type <= Type::U16)
            jit.storeCondRel16(next, word, hasFailed);
        else if (type == Type::I32)
            jit.storeCondRel32(next, word, hasFailed);
        else
            jit.storeCondRel64(next, word, hasFailed);
        jit.branchTest32(CCallHelpers::NonZero, hasFailed).linkTo(again, &jit);
        differs.link(&jit);
    });
    return type == Type::I8 || type == Type::I16 ? extend(type, patch) : patch;
}

auto Lowering::loadAcquiring(Type type, Value address) -> Value
{
    auto* patch = orderedPatch(machineTypeOf(type));
    patch->append(address, ValueRep::SomeRegister);
    patch->setGenerator([type](CCallHelpers& jit, const PatchParameters& params) {
        CCallHelpers::Address from(params[1].gpr());
        if (type <= Type::U8)
            jit.loadAcq8(from, params[0].gpr());
        else if (type <= Type::U16)
            jit.loadAcq16(from, params[0].gpr());
        else if (type == Type::I32)
            jit.loadAcq32(from, params[0].gpr());
        else
            jit.loadAcq64(from, params[0].gpr());
    });
    return type == Type::I8 || type == Type::I16 ? extend(type, patch) : patch;
}

void Lowering::storeReleasing(Type type, Value value, Value address)
{
    auto* patch = orderedPatch(Machine::Void);
    patch->append(value, ValueRep::SomeRegister);
    patch->append(address, ValueRep::SomeRegister);
    patch->setGenerator([type](CCallHelpers& jit, const PatchParameters& params) {
        CCallHelpers::Address to(params[1].gpr());
        if (type <= Type::U8)
            jit.storeRel8(params[0].gpr(), to);
        else if (type <= Type::U16)
            jit.storeRel16(params[0].gpr(), to);
        else if (type == Type::I32)
            jit.storeRel32(params[0].gpr(), to);
        else
            jit.storeRel64(params[0].gpr(), to);
    });
}

#else

auto Lowering::loadAcquiring(Type type, Value address) -> Value
{
    return load(type, address, 0, true);
}

void Lowering::storeReleasing(Type type, Value value, Value address)
{
    store(type, value, address, 0, true);
}

// One loop around cmpxchg does every read-modify-write. Op::Nop exchanges.
auto Lowering::atomic(Op op, Type type, Value operand, Value address, Value expected) -> Value
{
    auto* patch = orderedPatch(operand->type());
    patch->append(operand, ValueRep::SomeLateRegister);
    patch->append(address, ValueRep::SomeLateRegister);
    if (expected)
        patch->append(expected, ValueRep::reg(X86Registers::eax));
    patch->resultConstraints = { ValueRep::reg(X86Registers::eax) };
    patch->clobber(RegisterSet::macroClobberedGPRs());
    if (!expected)
        patch->clobberEarly(RegisterSet(X86Registers::eax));
    patch->setGenerator([op, type, hasExpected = !!expected](CCallHelpers& jit, const PatchParameters& params) {
        AllowMacroScratchRegisterUsage allowScratch(jit);
        constexpr GPRReg old = X86Registers::eax;
        constexpr GPRReg next = X86Registers::r11;
        GPRReg operandGPR = params[1].gpr();
        CCallHelpers::Address word(params[2].gpr());
        auto exchange = [&](GPRReg desired) {
            if (type <= Type::U8)
                jit.atomicStrongCAS8(old, desired, word);
            else if (type <= Type::U16)
                jit.atomicStrongCAS16(old, desired, word);
            else if (type == Type::I32)
                jit.atomicStrongCAS32(old, desired, word);
            else
                jit.atomicStrongCAS64(old, desired, word);
        };
        if (hasExpected)
            return exchange(operandGPR);

        if (type <= Type::U8)
            jit.load8(word, old);
        else if (type <= Type::U16)
            jit.load16(word, old);
        else if (type == Type::I32)
            jit.load32(word, old);
        else
            jit.load64(word, old);
        CCallHelpers::Label again = jit.label();
        jit.move(op == Op::Nop ? operandGPR : old, next);
        if (op == Op::Add)
            jit.add64(operandGPR, next);
        else if (op == Op::Sub)
            jit.sub64(operandGPR, next);
        else if (op == Op::And)
            jit.and64(operandGPR, next);
        else if (op == Op::Or)
            jit.or64(operandGPR, next);
        else if (op == Op::Xor)
            jit.xor64(operandGPR, next);
        exchange(next);
        CCallHelpers::Jump(jit.m_assembler.jCC(X86Assembler::ConditionNE)).linkTo(again, &jit);
    });
    if (type == Type::I32)
        return unary(Machine::Trunc, unary(Machine::ZExt32, patch));
    return extend(type, patch);
}

#endif

void Lowering::copyOrFill(const Node& node)
{
    Value to = lower(node.a);
    Value from = node.op == Op::Copy ? lower(node.b) : nullptr;
    uint32_t size = node.c;
    if (size > (from ? mostBytesCopiedInline : mostBytesFilledInline)) {
        Arguments arguments;
        arguments.bytesOnStack = bytesOfHome();
        arguments.inRegisters = { { to, argumentGPRs()[0] }, { from ? from : m_out.const32(node.b), argumentGPRs()[1] }, { m_out.const64(size), argumentGPRs()[2] } };
        call(from ? m_input.symbolOfMemcpy : m_input.symbolOfMemset, true, nullptr, arguments, { }, IsTail::No);
        return;
    }
    for (uint32_t done = 0; done < size;) {
        uint32_t piece = std::min(from ? 16u : 8u, std::bit_floor(size - done));
        if (piece == 16) {
            m_proc.noteVectors();
            Value bytes = m_out.load(Machine::Load, Machine::Vector128, baseOfAccess(from, done, piece), done, m_memory);
            m_out.store(Machine::Store, bytes, baseOfAccess(to, done, piece), done, m_memory);
        } else {
            Type type = unsignedCTypeOfSize(piece);
            store(type, from ? load(type, from, done) : m_out.constantOfType(machineTypeOf(type), node.b * 0x0101010101010101ull), to, done);
        }
        done += piece;
    }
}

// The back end knows of whole words only, so what shares one is put together.
void Lowering::passOnStack(Arguments& arguments, Value value, unsigned offset, unsigned bytes)
{
    unsigned bytesOfWord = std::exchange(arguments.bytesOfLastOnStack, bytes);
    if (!(offset % 8))
        return arguments.onStack.append({ value, offset });

    auto bitsOf = [&](Value part, unsigned size) {
        if (size == 8)
            return part;
        if (part->type() == Machine::Float)
            part = m_out.bitwiseCast(part, Machine::Int32);
        return unary(Machine::ZExt32, extend(unsignedCTypeOfSize(size), part));
    };
    Value& word = arguments.onStack.last().first;
    ASSERT(arguments.onStack.last().second == offset - offset % 8);
    word = binary(Machine::BitOr, bitsOf(word, bytesOfWord), binary(Machine::Shl, bitsOf(value, bytes), m_out.const32(offset % 8 * 8)));
    arguments.bytesOfLastOnStack = 8;
}

void Lowering::passCopy(Arguments& arguments, const Node& node, unsigned offset)
{
    constexpr uint32_t mostBytesPassed = 256;
    Value from = lower(node.a);
    uint32_t size = m_input.nodes[node.b].b;
    if (size > mostBytesPassed) {
        m_isSupported = false;
        return;
    }
    for (uint32_t done = 0; done < size;) {
        uint32_t piece = std::bit_floor(std::min(size - done, 8 - (offset + done) % 8));
        passOnStack(arguments, load(unsignedCTypeOfSize(piece), from, done), offset + done, piece);
        done += piece;
    }
}

auto Lowering::call(uint32_t symbol, bool goesThroughWord, Value callee, const Arguments& arguments, std::span<const Machine::Type> results, IsTail isTail) -> Value
{
    ASSERT(isTail == IsTail::No || results.empty());
    auto* patch = m_out.patch(results.empty() ? Machine::Type(Machine::Void) : results.size() == 1 ? results[0] : m_proc.addTuple(results));
    patch->effects = Machine::Effects::none();
    patch->effects.controlDependent = true;
    patch->effects.exitsSideways = true;
    patch->effects.reads = Machine::HeapSet::top();
    patch->effects.writes = Machine::HeapSet::top();
    if (!results.empty())
        patch->resultConstraints = registersOfCResults(results);

    unsigned indexOfCallee = results.size();
    if (callee)
        patch->append(callee, isTail == IsTail::Yes ? ValueRep::reg(targetOfCTailCall) : ValueRep(ValueRep::SomeRegister));

    // Where the stack pointer moves, the frame has no room for arguments at its bottom.
    unsigned bytesOnStack = WTF::roundUpToMultipleOf<16>(arguments.bytesOnStack);
    Vector<std::pair<Machine::Type, unsigned>> pushed;
    for (auto [value, offset] : arguments.onStack) {
        if (movesStackPointer()) {
            m_isSupported &= !value->type().isVector();
            patch->append(value, ValueRep::WarmAny);
            pushed.append({ value->type(), offset });
        } else
            patch->append(value, ValueRep::stackArgument(static_cast<int32_t>(offset)));
    }
    unsigned bytesPushed = movesStackPointer() ? bytesOnStack : 0;
    m_isSupported &= !m_input.followsWindows || bytesPushed <= mostBytesOfCStackTakenUntouched;
    if (!movesStackPointer() && isTail == IsTail::No)
        m_proc.requestCallArgAreaSizeInBytes(bytesOnStack);
    bool clearsHalves = clearsUpperHalves();
    for (auto [value, reg] : arguments.inRegisters) {
        patch->append(value, ValueRep::reg(reg));
        clearsHalves &= !isWideCVector(value->type());
    }

    bool namesNoSymbol = callee || goesThroughWord || symbol == m_input.function.symbol;
    CodeSymbol target { SymbolSpace::Function, namesNoSymbol ? 0 : symbolFor({ symbol, 0 }) };
    auto transfer = [=, this](CCallHelpers& jit) {
        if (goesThroughWord) {
            m_transfersThroughWords.append({ jit.labelIgnoringWatchpoints(), symbol });
#if CPU(ARM64)
            GPRReg scratch = jit.scratchRegister();
            jit.m_assembler.adrp(scratch, 0);
            jit.m_assembler.ldr<64>(scratch, scratch, 0u);
            if (isTail == IsTail::Yes)
                jit.farJump(scratch, NoPtrTag);
            else
                jit.call(scratch, NoPtrTag);
#else
            putBytesOfCInstruction(jit, { 0xff, isTail == IsTail::Yes ? 0x25 : 0x15, 0, 0, 0, 0 });
#endif
        } else if (isTail == IsTail::Yes)
            m_recorder->jump(target);
        else
            m_recorder->call(target);
    };

    if (isTail == IsTail::Yes) {
        patch->effects.terminal = true;
        patch->setRunsWithoutFrame(true);
        patch->clobber(RegisterSet::macroClobberedGPRs());
        [[maybe_unused]] bool marksJump = callee && followsWindowsOnX86();
        patch->setGenerator([=](CCallHelpers& jit, const PatchParameters& params) {
            AllowMacroScratchRegisterUsage allowScratch(jit);
            if (clearsHalves)
                clearUpperHalvesOfCVectors(jit);
            if (params.frameIsSetUp())
                Machine::emitFrameTeardown(jit, params.frame());
#if CPU(X86_64)
            // The unwinder takes REX.W for the mark of a jump that leaves the function.
            static_assert(targetOfCTailCall == X86Registers::r10);
            if (marksJump)
                return putBytesOfCInstruction(jit, { 0x49, 0xff, 0xe2 });
#endif
            if (callee)
                jit.farJump(targetOfCTailCall, NoPtrTag);
            else
                transfer(jit);
        });
        return nullptr;
    }

    patch->describeNewCall(movesStackPointer(), false);
    patch->clobberLate(m_registersLostInCalls);
    if (!pushed.isEmpty())
        patch->clobberEarly(RegisterSet::macroClobberedGPRs());
    patch->setGenerator([=, this, numberOfResults = results.size()](CCallHelpers& jit, const PatchParameters& params) {
        AllowMacroScratchRegisterUsage allowScratch(jit);
        if (bytesPushed)
            jit.sub64(CCallHelpers::TrustedImm32(bytesPushed), CCallHelpers::stackPointerRegister);
        for (unsigned index = 0; index < pushed.size(); ++index) {
            const ValueRep& from = params[indexOfCallee + !!callee + index];
            auto [type, offset] = pushed[index];
            CCallHelpers::Address to(CCallHelpers::stackPointerRegister, offset);
            if (from.isGPR())
                jit.store64(from.gpr(), to);
            else if (from.isFPR())
                jit.storeDouble(from.fpr(), to);
            else {
                GPRReg scratch = jit.scratchRegister();
                if (from.isConstant())
                    jit.move(CCallHelpers::TrustedImm64(from.value()), scratch);
                else if (type == Machine::Int32 || type == Machine::Float)
                    jit.load32(CCallHelpers::Address(GPRInfo::callFrameRegister, from.offsetFromFP()), scratch);
                else
                    jit.load64(CCallHelpers::Address(GPRInfo::callFrameRegister, from.offsetFromFP()), scratch);
                jit.store64(scratch, to);
            }
        }
        if (clearsHalves)
            clearUpperHalvesOfCVectors(jit);
        if (callee)
            jit.call(params[indexOfCallee].gpr(), NoPtrTag);
        else
            transfer(jit);
        // The unwinder skips the handler of a function that has come to its epilogue.
        if (followsWindowsOnX86() && m_proc.traits().needsFrameAtEntry)
            jit.nop();
        if (bytesPushed)
            jit.add64(CCallHelpers::TrustedImm32(bytesPushed), CCallHelpers::stackPointerRegister);
        if (followsWindowsOnX86() && numberOfResults == 2) {
            jit.moveDoubleTo64(firstCArgumentFPR, cResultGPRs[0]);
            jit.vectorExtractLane(SIMDLane::i64x2, SIMDSignMode::None, CCallHelpers::TrustedImm32(1), firstCArgumentFPR, cResultGPRs[1]);
        }
    });
    return patch;
}

auto Lowering::call(const Node& node, IsTail isTail) -> Value
{
    const uint32_t* extra = m_input.extra + node.b;
    Value callee = node.x & Node::callIsDirect ? nullptr : lower(node.a);
    Arguments arguments;
    arguments.bytesOnStack = extra[0];
    for (uint32_t index = 0; index < node.c; ++index) {
        uint32_t argument = extra[4 + index * 2];
        uint32_t place = extra[5 + index * 2];
        if (place < Place::stack)
            arguments.inRegisters.append({ lower(argument), registerOfArgument(place) });
        else if (place < Place::copyOnStack) {
            unsigned narrowSize = place % Place::fpr / Place::byte;
            passOnStack(arguments, lower(argument), place & Place::numberMask, narrowSize ? narrowSize : sizeOfCType(m_input.nodes[argument].type));
        } else
            passCopy(arguments, m_input.nodes[argument], place & Place::numberMask);
    }
#if CPU(X86_64)
    if (node.x & Node::callIsVariadic && !m_input.followsWindows)
        arguments.inRegisters.append({ m_out.const32(extra[1]), X86Registers::eax });
#endif

    if (!(node.x & Node::callReturnsAggregate)) {
        Machine::Type type = machineTypeOf(node.type);
        bool hasResult = node.type != Type::Void && isTail == IsTail::No;
        return call(node.a, node.x & Node::goesThroughWord, callee, arguments, std::span(&type, hasResult), isTail);
    }

    uint8_t parts = extra[3];
    Vector<std::pair<Type, unsigned>, 4> typesAndNumbers;
    if (parts >= Parts::floats) {
        for (unsigned number = 0; number <= (parts & 3u); ++number)
            typesAndNumbers.append({ Parts::typeOfFloats(parts), number });
    } else {
        for (unsigned half = 0; half < 2; ++half) {
            if (unsigned classOfHalf = parts >> (half * 2) & 3)
                typesAndNumbers.append({ classOfHalf == 1 ? Type::I64 : Type::F64, half });
        }
    }
    auto types = WTF::map<4>(typesAndNumbers, [](auto& part) { return machineTypeOf(part.first); });
    Value result = call(node.a, node.x & Node::goesThroughWord, callee, arguments, types.span(), isTail);
    Vector<Value, 4> values;
    for (unsigned index = 0; index < types.size(); ++index)
        values.append(types.size() == 1 ? result : m_out.extract(result, index));
    for (unsigned index = 0; index < types.size(); ++index) {
        auto [type, number] = typesAndNumbers[index];
        if (node.x & Node::callSetsTwoVariables)
            writeBits(number ? extra[3] >> 8 : extra[2], values[index]);
        else
            store(type, values[index], addressOf(extra[2], number * sizeOfCType(type)));
    }
    return nullptr;
}

auto Lowering::lower(uint32_t index) -> Value
{
    const Node& node = m_input.nodes[index];
    switch (node.op) {
    case Op::Nop:
        return nullptr;

    case Op::Const:
        return m_out.constantOfType(machineTypeOf(node.type), node.immediate());

    case Op::FConst: {
        if (isVector(node.type))
            return vectorOfSameBits(machineTypeOf(node.type), node.b);
        double number = std::bit_cast<double>(node.immediate());
        return node.type == Type::F32 ? m_out.constFloat(static_cast<float>(number)) : m_out.constDouble(number);
    }

    case Op::Var:
        return read(node.a);

    case Op::LAddr:
        return addressOf(node.a, node.b);

    case Op::GAddr: {
        if (!(node.x & Node::goesThroughWord))
            return addressOfSymbol(node.a, node.immediate());
        Machine::AbstractHeap words(m_memory.index(), 0, Machine::HeapTrait::Immutable);
        return plus(m_out.load(Machine::Load, Machine::Int64, m_out.addressOf(CodeSymbol { SymbolSpace::Function, symbolFor({ node.a, 0, true }) }), 0, words), node.immediate());
    }

    case Op::Load:
        if (node.c == Node::isOrdered)
            return loadAcquiring(node.memoryType(), lower(node.a));
        return load(node.memoryType(), lower(node.a), 0, node.flags & Node::isVolatile);

    case Op::Store: {
        Value address = lower(node.a);
        Value value = lower(node.b);
        if (node.c == Node::isOrdered)
            storeReleasing(node.memoryType(), value, address);
        else
            store(node.memoryType(), value, address, 0, node.flags & Node::isVolatile);
        return value;
    }

    case Op::SetVar: {
        Value value = lower(node.b);
        write(node.a, value);
        return value;
    }

    case Op::PostSet: {
        Value old = read(node.a);
        write(node.a, lower(node.b));
        return old;
    }

    case Op::RMW: {
        Value address = lower(node.a);
        Value operand = lower(node.b);
        Value old = load(node.memoryType(), address);
        Value next = arithmetic(static_cast<Op>(node.c), old, operand);
        store(node.memoryType(), next, address);
        return node.flags & Node::yieldsOldValue ? old : extend(node.memoryType(), next);
    }

    case Op::Add:
    case Op::Sub:
    case Op::Mul:
    case Op::Div:
    case Op::UDiv:
    case Op::Mod:
    case Op::UMod:
    case Op::And:
    case Op::Or:
    case Op::Xor:
    case Op::Shl:
    case Op::Shr:
    case Op::Sar:
    case Op::Rol:
    case Op::Ror:
    case Op::MulHi:
    case Op::UMulHi: {
        Value left = lower(node.a);
        return arithmetic(node.op, left, lower(node.b));
    }

    case Op::Neg:
    case Op::Not:
    case Op::FAbs:
    case Op::Sqrt:
    case Op::Clz:
    case Op::Ctz:
    case Op::PopCnt:
    case Op::BSwap:
    case Op::Ext:
    case Op::SExt:
    case Op::ZExt:
    case Op::Trunc:
    case Op::I2F:
    case Op::U2F:
    case Op::F2I:
    case Op::F2U:
    case Op::F2F:
    case Op::BitCast:
        return lowerUnary(node);

    case Op::Cmp:
        return compare(node);

    case Op::Select: {
        Value condition = lower(node.a);
        Value whenNotZero = lower(node.b);
        return m_out.select(condition, whenNotZero, lower(node.c));
    }

    case Op::Comma:
        lower(node.a);
        return lower(node.b);

    case Op::Call:
        return call(node, IsTail::No);

    case Op::Copy:
    case Op::Zero:
        copyOrFill(node);
        return nullptr;

    case Op::Alloca: {
        Value size = binary(Machine::BitAnd, plus(lower(node.a), 15), m_out.const64(-16));
        auto* patch = patchOfStackPointer(Machine::Int64);
        patch->append(size, ValueRep::SomeRegister);
        if (m_input.followsWindows) {
            patch->clobber(RegisterSet::macroClobberedGPRs());
            patch->setGenerator([](CCallHelpers& jit, const PatchParameters& params) {
                AllowMacroScratchRegisterUsage allowScratch(jit);
                GPRReg scratch = jit.scratchRegister();
                jit.move(CCallHelpers::stackPointerRegister, scratch);
                jit.sub64(params[1].gpr(), scratch);
                jit.move(scratch, params[0].gpr());
                touchCStackDownTo(jit, params[0].gpr(), scratch);
                jit.move(params[0].gpr(), CCallHelpers::stackPointerRegister);
            });
            return patch;
        }
        patch->setGenerator([](CCallHelpers& jit, const PatchParameters& params) {
            jit.sub64(params[1].gpr(), CCallHelpers::stackPointerRegister);
            jit.move(CCallHelpers::stackPointerRegister, params[0].gpr());
        });
        return patch;
    }

    case Op::SPSave: {
        auto* patch = patchOfStackPointer(Machine::Int64);
        patch->setGenerator([](CCallHelpers& jit, const PatchParameters& params) {
            jit.move(CCallHelpers::stackPointerRegister, params[0].gpr());
        });
        return patch;
    }

    case Op::SPRestore: {
        Value saved = lower(node.a);
        auto* patch = patchOfStackPointer(Machine::Void);
        patch->append(saved, ValueRep::SomeRegister);
        patch->setGenerator([](CCallHelpers& jit, const PatchParameters& params) {
            jit.move(params[0].gpr(), CCallHelpers::stackPointerRegister);
        });
        return nullptr;
    }

    case Op::FrameAddr:
        return m_input.frameThatIsLeft ? valueOf(m_input.frameThatIsLeft) : m_out.framePointer();

    case Op::Atomic: {
        Value address = lower(node.a);
        return atomic(static_cast<Op>(node.c), node.memoryType(), lower(node.b), address, nullptr);
    }

    case Op::CmpXchg: {
        Value address = lower(node.a);
        Value expected = lower(node.b);
        return atomic(Op::Nop, node.memoryType(), lower(node.c), address, expected);
    }

    case Op::Fence:
        orderedPatch(Machine::Void)->setGenerator([ordersProcessor = node.x](CCallHelpers& jit, const PatchParameters&) {
            if (ordersProcessor)
                jit.memoryFence();
        });
        return nullptr;

    case Op::Trap:
        orderedPatch(Machine::Void)->setGenerator([](CCallHelpers& jit, const PatchParameters&) {
#if CPU(ARM64)
            jit.breakpoint(1);
#else
            putBytesOfCInstruction(jit, { 0x0f, 0x0b });
#endif
        });
        return nullptr;

    case Op::Prefetch: {
        Value address = lower(node.a);
        auto* patch = m_out.patch(Machine::Void);
        patch->effects = Machine::Effects::none();
        patch->effects.writesLocalState = true;
        patch->append(address, ValueRep::SomeRegister);
        patch->setRunsWithoutFrame(true);
        patch->setGenerator([](CCallHelpers& jit, const PatchParameters& params) {
            int base = params[0].gpr();
#if CPU(ARM64)
            jit.m_assembler.buffer().putInt(0xf9800000 | base << 5);
#else
            putBytesOfCInstruction(jit, { 0x40 | base >> 3, 0x0f, 0x18, 0x4c, 0x20 | (base & 7), 0 });
#endif
        });
        return nullptr;
    }

    case Op::Asm: {
        Value result = m_out.opaque(lower(node.a));
        orderedPatch(Machine::Void)->setGenerator([](CCallHelpers&, const PatchParameters&) { });
        return result;
    }

    case Op::Insn:
        return lowerInstruction(node);

    case Op::LabelAddr:
    case Op::Opaque:
        break;
    }
    RELEASE_ASSERT_NOT_REACHED();
}

auto Lowering::vectorOfSameBits(Machine::Type type, bool bit) -> Value
{
    Machine::PureFunction function { static_cast<uint64_t>(bit ? PureFunction::AllBits : PureFunction::NoBits) + 1, true };
    if (Value found = m_out.findPurePatch(function, type, { }))
        return found;
    auto* patch = m_out.patch(type);
    patch->effects = Machine::Effects::none();
    patch->pureFunction = function;
    patch->setRunsWithoutFrame(true);
    patch->setGenerator([type, bit](CCallHelpers& jit, const PatchParameters& params) {
        FPRReg result = params[0].fpr();
#if CPU(X86_64)
        if (!bit && isWideCVector(type))
            return jit.m_assembler.vxorps_rrr(result, result, result);
#endif
        if (!bit)
            return jit.moveZeroToVector(result);
#if CPU(ARM64)
        UNUSED_VARIABLE(type);
        jit.m_assembler.buffer().putInt(0x6f07e7e0 | result);
#else
        int extensions = (~result & 8) << 4 | 0x40 | (~result & 8) << 2;
        int source = (~result & 15) << 3;
        int operands = 0xc0 | (result & 7) * 9;
        if (type == Machine::Vector128 && jit.supportsAVX())
            jit.m_assembler.vpcmpeqd_rrr(result, result, result);
        else if (type == Machine::Vector128)
            putBytesOfCInstruction(jit, { 0x66, result & 8 ? 0x45 : 0x40, 0x0f, 0x76, operands });
        else if (type == Machine::Vector256) {
            // vcmptrueps, since AVX has no integers of this width
            jit.moveZeroToVector(result);
            putBytesOfCInstruction(jit, { 0xc4, extensions | 0x01, source | 0x04, 0xc2, operands, 15 });
        } else
            putBytesOfCInstruction(jit, { 0x62, extensions | 0x13, source | 0x05, 0x48, 0x25, operands, 255 });
#endif
    });
    m_out.recordPurePatch(patch);
    return patch;
}

auto Lowering::lowerInstruction(const Node& node) -> Value
{
    const Pattern& pattern = patternOf(m_input, node);
    const uint32_t* howOfResults = m_input.patterns + node.a + Pattern::numberOfWords;
    const uint32_t* howOfOperands = howOfResults + pattern.numberOfResults;
    const uint32_t* variablesOfResults = m_input.extra + node.b + node.c - 1;
    Manner manner { hasVEX(), static_cast<uint8_t>(Reg(Machine::scratchFPR).index()), static_cast<uint8_t>(Reg(Machine::scratchGPR).index()) };

    Vector<Bound, 8> bound;
    Vector<Machine::Type, 2> typesOfResults;
    for (unsigned index = 0; index < pattern.numberOfResults; ++index) {
        Type type = index ? m_input.variables[variablesOfResults[index]].type : node.type;
        bound.append({ PlaceOfOperand::Register, type, 0, 0, 0, 0 });
        typesOfResults.append(machineTypeOf(type));
    }

    Vector<Value, 8> values;
    Vector<ValueRep, 8> constraints;
    int32_t addressOfWhatIsNear = 0;
    unsigned numberContinued = 0;
    bool reads = pattern.effects & Pattern::reads;
    bool isToldByOperands = true;
    for (unsigned index = 0; index < node.c; ++index) {
        uint32_t how = howOfOperands[index];
        uint32_t child = m_input.extra[node.b + index];
        Bound operand { PlaceOfOperand::Register, m_input.nodes[child].type, 0, 0, 0, 0 };
        ValueRep someRegister = how & Pattern::staysApart ? ValueRep::SomeLateRegister : ValueRep::SomeRegister;
        bool fitsAnywhere = hasVEX() || operand.type != Type::V128;
        auto add = [&](Value value, ValueRep constraint) {
            values.append(value);
            constraints.append(constraint);
        };

        const Node& source = m_input.nodes[child];
        bool foldsLoad = isX86_64() && how & Pattern::orMemory && source.op == Op::Load && !(source.flags & Node::isVolatile) && source.memoryType() == source.type && (fitsAnywhere || source.c == Node::isAligned);
        if (foldsLoad || how & Pattern::isAddress) {
            const Node& address = foldsLoad ? m_input.nodes[source.a] : source;
            isToldByOperands = false;
            if (foldsLoad && address.op == Op::GAddr && !address.a && !addressOfWhatIsNear && static_cast<uint64_t>(address.immediate()) < bytesOfCProgram) {
                operand.place = PlaceOfOperand::Near;
                addressOfWhatIsNear = address.immediate();
                bound.append(operand);
                continue;
            }
            reads |= foldsLoad;
            operand.place = PlaceOfOperand::Memory;
            Value base = lower(foldsLoad ? source.a : child);
            if (isX86_64() && base->opcode() == Machine::Add && base->child(1)->hasInt64() && isRepresentableAs<int32_t>(base->child(1)->asInt64())) {
                operand.value = base->child(1)->asInt64();
                base = base->child(0);
            }
            if (isX86_64() && base->opcode() == Machine::Add && !base->child(1)->hasInt64()) {
                Value scaled = base->child(1);
                operand.shiftPlusOne = 1;
                if (scaled->opcode() == Machine::Shl && scaled->child(1)->hasInt32() && static_cast<uint32_t>(scaled->child(1)->asInt32()) <= 3) {
                    operand.shiftPlusOne += scaled->child(1)->asInt32();
                    scaled = scaled->child(0);
                }
                add(base->child(0), someRegister);
                base = scaled;
            }
            add(base, someRegister);
            bound.append(operand);
            continue;
        }

        // The register is the same, whatever it is taken for.
        if (source.op == Op::Insn && patternOf(m_input, source).effects & Pattern::keepsBits) {
            child = m_input.extra[source.b];
            isToldByOperands = false;
        }
        Value value = lower(child);
        if (how & Pattern::isNumber && value->hasInt()) {
            operand.place = PlaceOfOperand::Number;
            add(value, ValueRep::ColdAny);
        } else if (how & Pattern::isNumber && !(how & Pattern::orRegister)) {
            m_isSupported = false;
            return value;
        } else if ((how & Pattern::anyRegister) != Pattern::anyRegister)
            add(value, ValueRep::reg(Reg::fromIndex(how & Pattern::anyRegister)));
        else if (how & Pattern::continues && !(how & Pattern::unlessVEX && hasVEX())) {
            RELEASE_ASSERT(index == numberContinued && index == values.size());
            ++numberContinued;
            add(value, ValueRep::SomeRegister);
        } else if (isX86_64() && how & Pattern::orMemory && !(how & Pattern::staysApart) && fitsAnywhere && !value->hasNoPosition() && value->type() == machineTypeOf(operand.type))
            add(value, ValueRep::WarmAny);
        else
            add(value, someRegister);
        bound.append(operand);
    }

    Machine::Type type = typesOfResults.isEmpty() ? Machine::Type(Machine::Void) : typesOfResults.size() == 1 ? typesOfResults[0] : m_proc.addTuple(typesOfResults.span());
    if (pattern.effects & Pattern::keepsBits && values[0]->type() == type)
        return values[0];
    bool isPure = isToldByOperands && typesOfResults.size() == 1 && !(pattern.effects & (Pattern::reads | Pattern::writes | Pattern::stays));
    Machine::PureFunction function { static_cast<uint64_t>(PureFunction::FirstPattern) + 1 + node.a, true };
    if (Value found = isPure ? m_out.findPurePatch(function, type, values.span()) : nullptr)
        return found;

    auto* patch = m_out.patch(type);
    patch->effects = Machine::Effects::none();
    patch->effects.controlDependent = reads || pattern.effects & (Pattern::writes | Pattern::stays);
    patch->effects.writesLocalState = pattern.effects & Pattern::stays;
    if (reads)
        patch->effects.reads = Machine::HeapSet::top();
    if (pattern.effects & Pattern::writes)
        patch->effects.writes = Machine::HeapSet::top();
    patch->setRunsWithoutFrame(true);
    patch->numberOfOperandsThatResultsContinue = numberContinued;
    for (unsigned index = 0; index < values.size(); ++index)
        patch->append(values[index], constraints[index]);
    Vector<ValueRep, 1> placesOfResults;
    for (unsigned index = 0; index < pattern.numberOfResults; ++index) {
        uint32_t how = howOfResults[index];
        if ((how & Pattern::anyRegister) != Pattern::anyRegister)
            placesOfResults.append(ValueRep::reg(Reg::fromIndex(how & Pattern::anyRegister)));
        else
            placesOfResults.append(how & Pattern::staysApart ? ValueRep::SomeEarlyRegister : ValueRep::SomeRegister);
    }
    if (!placesOfResults.isEmpty())
        patch->resultConstraints = placesOfResults;
    Machine::RegisterMask clobbered = pattern.clobbered[0] | static_cast<uint64_t>(pattern.clobbered[1]) << 32;
    if (followsWindowsOnX86()) {
        bool mayTakeScratchFPR = bound.containsIf([](const Bound& operand) { return operand.type >= Type::F32; });
        m_proc.saveInAnyCase(clobbered | (mayTakeScratchFPR ? Machine::maskOf(Reg(Machine::scratchFPR)) : 0));
    }
    patch->clobberEarly(clobbered);
    patch->clobberLate(clobbered);
    bool takesScratch = pattern.effects & Pattern::takesScratch;
    if (takesScratch)
        patch->clobber(RegisterSet::macroClobberedGPRs());

    patch->setGenerator([=, this, numberOfPattern = node.a, numberOfResults = pattern.numberOfResults](CCallHelpers& jit, const PatchParameters& params) {
        auto placed = bound;
        unsigned next = 0;
        for (unsigned index = 0; index < placed.size(); ++index) {
            Bound& operand = placed[index];
            if (operand.place == PlaceOfOperand::Near)
                continue;
            const ValueRep& place = params[next++];
            if (operand.place == PlaceOfOperand::Number)
                operand.value = place.value();
            else if (place.isStack())
                operand = { PlaceOfOperand::Memory, operand.type, static_cast<uint8_t>(GPRInfo::callFrameRegister), 0, 0, place.offsetFromFP() };
            else
                operand.registerOrBase = place.reg().index();
            if (operand.shiftPlusOne)
                operand.index = params[next++].reg().index();
            if (index < numberOfResults || index - numberOfResults >= numberContinued)
                continue;

            Reg result = params[index - numberOfResults].reg();
            operand.registerOrBase = result.index();
            if (result == place.reg())
                continue;
            if (result.isGPR())
                jit.move(place.gpr(), result.gpr());
            else
                Machine::moveVectorOfWidth(jit, std::max(Width128, Machine::widthOf(machineTypeOf(std::min(operand.type, placed[index - numberOfResults].type)))), place.fpr(), result.fpr());
        }

        uint32_t size = 0;
        uint32_t placeOfDistance = 0;
        const uint8_t* bytes = m_input.encode(m_input.context, numberOfPattern, placed.span().data(), placed.size(), &manner, &size, &placeOfDistance);
        if (!bytes) {
            m_isSupported = false;
            return;
        }
        if (placeOfDistance)
            m_referencesToWhatIsNear.append({ jit.labelIgnoringWatchpoints(), placeOfDistance, size, addressOfWhatIsNear });
#if CPU(ARM64)
        for (uint32_t offset = 0; offset < size; offset += sizeof(int32_t))
            jit.m_assembler.buffer().putInt(WTF::unalignedLoad<int32_t>(bytes + offset));
#else
        for (uint8_t byte : std::span(bytes, size))
            jit.m_assembler.buffer().putByte(static_cast<int8_t>(byte));
#endif
        // The assembler forgets what it has kept in its own registers.
        if (takesScratch)
            jit.label();
    });
    if (isPure) {
        patch->pureFunction = function;
        m_out.recordPurePatch(patch);
    }
    if (typesOfResults.size() <= 1)
        return typesOfResults.isEmpty() ? nullptr : patch;

    Vector<Value, 4> results;
    for (unsigned index = 0; index < typesOfResults.size(); ++index)
        results.append(m_out.extract(patch, index));
    for (unsigned index = 1; index < results.size(); ++index)
        write(variablesOfResults[index], results[index]);
    return results[0];
}

auto Lowering::lowerUnary(const Node& node) -> Value
{
    Value operand = lower(node.a);
    Machine::Type type = machineTypeOf(node.type);
    bool operandIs64Bits = operand->type() == Machine::Int64;
    auto count = [&](Value value) {
        return operandIs64Bits ? unary(Machine::Trunc, value) : value;
    };

    if (node.op == Op::Neg)
        return unary(Machine::Neg, operand);
    if (node.op == Op::Not)
        return binary(Machine::BitXor, operand, m_out.constantOfType(operand->type(), -1));
    if (node.op == Op::FAbs)
        return unary(Machine::Abs, operand);
    if (node.op == Op::Sqrt)
        return unary(Machine::Sqrt, operand);
    if (node.op == Op::Clz)
        return count(unary(Machine::Clz, operand));
    if (node.op == Op::PopCnt)
        return count(unary(Machine::PopCount, operand));
    if (node.op == Op::Ctz) {
        return count(pure(operand->type(), PureFunction::CountTrailingZeros, operand, [operandIs64Bits](CCallHelpers& jit, const PatchParameters& params) {
#if CPU(ARM64)
            if (operandIs64Bits)
                jit.countTrailingZeros64(params[1].gpr(), params[0].gpr());
            else
                jit.countTrailingZeros32(params[1].gpr(), params[0].gpr());
#else
            if (operandIs64Bits)
                jit.m_assembler.bsfq_rr(params[1].gpr(), params[0].gpr());
            else
                jit.m_assembler.bsf_rr(params[1].gpr(), params[0].gpr());
#endif
        }));
    }
    if (node.op == Op::BSwap) {
        Value swapped = pure(operand->type(), PureFunction::SwapBytes, operand, [operandIs64Bits](CCallHelpers& jit, const PatchParameters& params) {
            jit.move(params[1].gpr(), params[0].gpr());
            if (operandIs64Bits)
                jit.byteSwap64(params[0].gpr());
            else
                jit.byteSwap32(params[0].gpr());
        });
        return node.memoryType() == Type::U16 ? binary(Machine::ZShr, swapped, m_out.const32(16)) : swapped;
    }
    if (node.op == Op::Ext)
        return extend(node.memoryType(), operand);
    if (node.op == Op::SExt)
        return unary(Machine::SExt32, operand);
    if (node.op == Op::ZExt)
        return unary(Machine::ZExt32, operand);
    if (node.op == Op::Trunc)
        return unary(Machine::Trunc, operand);
    if (node.op == Op::I2F) {
        if (type == Machine::Double)
            return unary(Machine::IToD, operand);
        return pure(type, PureFunction::SignedToFloat, operand, [operandIs64Bits](CCallHelpers& jit, const PatchParameters& params) {
            if (operandIs64Bits)
                jit.convertInt64ToFloat(params[1].gpr(), params[0].fpr());
            else
                jit.convertInt32ToFloat(params[1].gpr(), params[0].fpr());
        });
    }
#if CPU(ARM64)
    if (node.op == Op::U2F) {
        return pure(type, PureFunction::UnsignedToFloat, operand, [toDouble = type == Machine::Double](CCallHelpers& jit, const PatchParameters& params) {
            if (toDouble)
                jit.convertUInt64ToDouble(params[1].gpr(), params[0].fpr());
            else
                jit.convertUInt64ToFloat(params[1].gpr(), params[0].fpr());
        });
    }
    if (node.op == Op::F2U) {
        return pure(type, PureFunction::TruncateFloatToUnsigned, operand, [fromDouble = operand->type() == Machine::Double](CCallHelpers& jit, const PatchParameters& params) {
            if (fromDouble)
                jit.truncateDoubleToUint64(params[1].fpr(), params[0].gpr());
            else
                jit.truncateFloatToUint64(params[1].fpr(), params[0].gpr());
        });
    }
#else
    if (node.op == Op::U2F) {
        return pure(type, PureFunction::UnsignedToFloat, operand, [toDouble = type == Machine::Double](CCallHelpers& jit, const PatchParameters& params) {
            AllowMacroScratchRegisterUsage allowScratch(jit);
            if (toDouble)
                jit.convertUInt64ToDouble(params[1].gpr(), params[0].fpr(), params.gpScratch(0));
            else
                jit.convertUInt64ToFloat(params[1].gpr(), params[0].fpr(), params.gpScratch(0));
        }, 1);
    }
    if (node.op == Op::F2U) {
        Value limit = operand->type() == Machine::Double ? m_out.constDouble(0x1p63) : m_out.constFloat(0x1p63f);
        Value large = binary(Machine::BitXor, truncate(binary(Machine::Sub, operand, limit), Machine::Int64), m_out.const64(INT64_MIN));
        return m_out.select(binary(Machine::LessThan, operand, limit), truncate(operand, Machine::Int64), large);
    }
#endif
    if (node.op == Op::F2I)
        return truncate(operand, type);
    if (node.op == Op::F2F)
        return unary(type == Machine::Double ? Machine::FloatToDouble : Machine::DoubleToFloat, operand);
    ASSERT(node.op == Op::BitCast);
    return m_out.bitwiseCast(operand, type);
}

void Lowering::finishEdge(Machine::Block* holder, uint32_t to, const Value* values)
{
    const auto& variables = m_graph.blocks()[to].variablesWithPhi;
    m_out.m_block = holder;
    for (unsigned index = 0; index < variables.size(); ++index) {
        if (Value phi = m_blocks[to].phis[index])
            m_out.upsilon(values ? values[index] : valueOf(variables[index]), phi);
    }
    m_out.jump(m_blocks[to].head);
}

void Lowering::letEdgeWait(Machine::Block* holder, uint32_t to, bool holderHasOperations)
{
    m_blocks[to].waitingEdges.append({ holder, static_cast<uint32_t>(m_valuesOnWaitingEdges.size()), holderHasOperations, m_out.forkScope() });
    for (uint32_t variable : m_graph.blocks()[to].variablesWithPhi)
        m_valuesOnWaitingEdges.append(valueOf(variable));
}

Machine::Block* Lowering::holderOfEdgeTo(uint32_t to)
{
    Machine::Block* holder = m_proc.addBlock();
    if (m_blocks[to].isEntered)
        m_backEdges.append({ holder, to });
    else
        letEdgeWait(holder, to, false);
    return holder;
}

Machine::Block* Lowering::edgeTo(uint32_t to)
{
    if (!m_graph.blocks()[to].variablesWithPhi.isEmpty())
        return holderOfEdgeTo(to);
    if (!m_blocks[to].head)
        m_blocks[to].head = m_proc.addBlock();
    return m_blocks[to].head;
}

void Lowering::finishBackEdges()
{
    for (auto [holder, to] : m_backEdges)
        finishEdge(holder, to, nullptr);
    m_backEdges.shrink(0);
}

void Lowering::jumpTo(uint32_t to)
{
    if (m_blocks[to].isEntered)
        finishEdge(m_out.m_block, to, nullptr);
    else
        letEdgeWait(m_out.m_block, to, true);
}

// False if folded branches have left no way to the block.
bool Lowering::enter(uint32_t index)
{
    const BasicBlock& block = m_graph.blocks()[index];
    BlockState& state = m_blocks[index];
    bool hasFinishedEdges = state.head && state.head->numberOfIncomingEdges();
    if (state.waitingEdges.isEmpty() && !hasFinishedEdges && !block.isEnteredFromBehindItsDominator)
        return false;
    state.isEntered = true;

    Machine::ScopeFork inheritsNothing = m_out.forkScope();
    inheritsNothing.mark.floor = inheritsNothing.mark.logSize;
    inheritsNothing.mark.endOfInheritedEntries = inheritsNothing.mark.logSize;

    if (!block.headsLoop && !hasFinishedEdges && state.waitingEdges.size() == 1) {
        const WaitingEdge& only = state.waitingEdges[0];
        for (unsigned phi = 0; phi < block.variablesWithPhi.size(); ++phi)
            setValueOf(block.variablesWithPhi[phi], m_valuesOnWaitingEdges[only.firstValue + phi]);
        state.head = only.holder;
        bool canInherit = m_out.canRestoreScope(only.fork);
        if (canInherit && !only.holderHasOperations && only.holder->singlePredecessor() == only.fork.block)
            m_out.appendToSuccessor(only.holder, only.fork);
        else
            m_out.appendToJoin(only.holder, canInherit && only.holderHasOperations ? only.fork : inheritsNothing);
        return true;
    }

    if (!state.head)
        state.head = m_proc.addBlock();
    for (unsigned phi = 0; phi < block.variablesWithPhi.size(); ++phi) {
        Value same = block.headsLoop ? nullptr : m_valuesOnWaitingEdges[state.waitingEdges[0].firstValue + phi];
        for (const WaitingEdge& edge : state.waitingEdges) {
            if (m_valuesOnWaitingEdges[edge.firstValue + phi] != same)
                same = nullptr;
        }
        uint32_t variable = block.variablesWithPhi[phi];
        state.phis.append(same ? nullptr : m_out.phiIn(state.head, machineTypeOf(m_graph.typeOf(variable))));
        setValueOf(variable, same ? same : state.phis.last());
    }
    for (const WaitingEdge& edge : state.waitingEdges)
        finishEdge(edge.holder, index, m_valuesOnWaitingEdges.span().data() + edge.firstValue);

    // An entry of a loop inherits nothing, because what is lowered later may write what has been loaded ahead of it.
    bool mayEnterLoop = block.headsLoop || (block.predecessors.size() > 1 && m_graph.blocks()[block.dominator].dominatesLoopWithSeveralEntries);
    const Machine::ScopeFork& above = m_blocks[block.dominator].forkAtEnd;
    bool canInherit = !mayEnterLoop && above.block && m_out.canRestoreScope(above);
    if (canInherit && state.head->singlePredecessor() == above.block && state.head->classOfSingleIncomingEdge() != Machine::EdgeClass::Rare)
        m_out.appendToSuccessor(state.head, above);
    else
        m_out.appendToJoin(state.head, canInherit ? above : inheritsNothing);
    return true;
}

void Lowering::lowerBranch(uint32_t block, const Statement& statement)
{
    Value test = lower(statement.a);
    m_blocks[block].forkAtEnd = m_out.forkScope();
    bool isTakenWhenNotZero = statement.kind == StatementKind::Brt;
    uint32_t taken = m_graph.blockAt(statement.b);
    uint32_t next = block + 1;
    if (taken == next)
        return jumpTo(next);
    if (test->hasInt())
        return jumpTo(!!test->asInt() == isTakenWhenNotZero ? taken : next);

    bool takenIsUnlikely = statement.x ? statement.x == Statement::isUnlikelyTaken : m_graph.blocks()[taken].neverReturns;
    bool nextIsUnlikely = statement.x ? statement.x == Statement::isLikelyTaken : m_graph.blocks()[next].neverReturns;
    Machine::Edge toTaken(edgeTo(taken), takenIsUnlikely && !nextIsUnlikely ? Machine::EdgeClass::Unlikely : Machine::EdgeClass::Normal);
    Machine::Edge toNext(edgeTo(next), nextIsUnlikely && !takenIsUnlikely ? Machine::EdgeClass::Unlikely : Machine::EdgeClass::Normal);
    if (isTakenWhenNotZero)
        m_out.branch(test, toTaken, toNext);
    else
        m_out.branch(test, toNext, toTaken);
    finishBackEdges();
}

// In `extra`: the number of ranges, and of each its least value, its greatest value and its label.
void Lowering::lowerSwitch(uint32_t block, const Statement& statement)
{
    constexpr uint64_t mostValuesInRange = 512;
    Value subject = lower(statement.a);
    m_blocks[block].forkAtEnd = m_out.forkScope();
    uint32_t numberOfRanges = m_input.extra[statement.b];
    struct Range {
        uint64_t least;
        uint64_t span;
        uint32_t target;
    };
    auto rangeAt = [&](uint32_t index) {
        const uint32_t* words = m_input.extra + statement.b + 1 + index * 5;
        uint64_t least = words[0] | static_cast<uint64_t>(words[1]) << 32;
        uint64_t greatest = words[2] | static_cast<uint64_t>(words[3]) << 32;
        return Range { least, greatest - least, m_graph.blockAt(words[4]) };
    };

    if (subject->hasInt()) {
        bool isUnsigned = statement.x;
        uint64_t value = isUnsigned && subject->type() == Machine::Int32 ? static_cast<uint32_t>(subject->asInt()) : subject->asInt();
        for (uint32_t index = 0; index < numberOfRanges; ++index) {
            Range range = rangeAt(index);
            if (value - range.least <= range.span)
                return jumpTo(range.target);
        }
        return jumpTo(m_graph.blockAt(statement.c));
    }

    HashMap<uint32_t, Machine::Block*> edges;
    auto edge = [&](uint32_t to) {
        return Machine::Edge(edges.ensure(to, [&] { return edgeTo(to); }).iterator->value);
    };
    Vector<Machine::SwitchCase> cases;
    for (uint32_t index = 0; index < numberOfRanges; ++index) {
        Range range = rangeAt(index);
        if (range.span > mostValuesInRange) {
            m_isSupported = false;
            return;
        }
        for (uint64_t step = 0; step <= range.span; ++step)
            cases.append({ static_cast<int64_t>(range.least + step), edge(range.target) });
    }
    m_out.switchOn(subject, cases.span(), edge(m_graph.blockAt(statement.c)));
    finishBackEdges();
}

void Lowering::lowerReturn(const Statement& statement)
{
    if (statement.kind == StatementKind::Ret) {
        const Node& node = m_input.nodes[statement.a];
        bool homeIsInUse = bytesOfHome() && m_input.function.flags & Function::isVariadic;
        bool calleeMayNeedFrame = m_stackSlot || homeIsInUse || m_proc.traits().setsUpFrameAtEntry() || m_input.function.flags & Function::namesItsFrame;
        if (node.op == Op::Call && !calleeMayNeedFrame && m_input.extra[node.b] <= bytesOfHome() && !(node.x & (Node::callReturnsAggregate | Node::callReturnsTwice))) {
            call(node, IsTail::Yes);
            return;
        }
        if (!isVector(node.type) && !clearsUpperHalves()) {
            if (Value value = lower(statement.a))
                m_out.ret(value);
            else
                m_out.retVoid();
            return;
        }
    }

    // More than two come in pairs.
    Vector<Value, 4> values;
    Vector<Machine::Type, 4> types;
    auto add = [&](uint32_t node) {
        if (Value value = lower(node)) {
            values.append(value);
            types.append(value->type());
        }
    };
    for (uint32_t index : { statement.a, statement.kind == StatementKind::Ret ? 0 : statement.b }) {
        const Node& node = m_input.nodes[index];
        add(node.op == Op::Opaque ? node.a : index);
        if (node.op == Op::Opaque)
            add(node.b);
    }
    auto registers = registersOfCResults(types.span());
    auto* patch = m_out.patch(Machine::Void);
    patch->effects = Machine::Effects::none();
    patch->effects.terminal = true;
    patch->effects.reads = Machine::HeapSet::top();
    patch->setRunsWithoutFrame(true);
    patch->setLeavesByReturning(true);
    patch->clobber(RegisterSet::macroClobberedGPRs());
    for (unsigned index = 0; index < values.size(); ++index)
        patch->append(values[index], registers[index]);
    bool joinsHalves = followsWindowsOnX86() && values.size() == 2;
    patch->setGenerator([=, clearsHalves = clearsUpperHalves() && !types.containsIf(isWideCVector)](CCallHelpers& jit, const PatchParameters& params) {
        AllowMacroScratchRegisterUsage allowScratch(jit);
        if (clearsHalves)
            clearUpperHalvesOfCVectors(jit);
        if (joinsHalves) {
            jit.move64ToDouble(cResultGPRs[0], firstCArgumentFPR);
            jit.vectorReplaceLane(SIMDLane::i64x2, CCallHelpers::TrustedImm32(1), cResultGPRs[1], firstCArgumentFPR);
        }
        if (params.frameIsSetUp())
            Machine::emitFrameTeardown(jit, params.frame());
        jit.ret();
    });
}

void Lowering::lowerDispatch()
{
    const auto& successors = m_graph.blocks()[m_graph.dispatch()].successors;
    for (unsigned index = 0; index < successors.size(); ++index)
        m_targetsOfDispatch.append(Box<CCallHelpers::Label>::create());

    Value target = valueOf(m_graph.targetOfDispatch());
    auto* patch = m_out.patch(Machine::Void);
    patch->effects = Machine::Effects::none();
    patch->effects.terminal = true;
    patch->setRunsWithoutFrame(true);
    patch->append(target, ValueRep::SomeRegister);
    patch->setGenerator([targets = m_targetsOfDispatch](CCallHelpers& jit, const PatchParameters& params) {
        jit.farJump(params[0].gpr(), NoPtrTag);
        params.addLatePath([targets, labels = params.successorLabels()](CCallHelpers&) {
            RELEASE_ASSERT(labels.size() == targets.size());
            for (unsigned index = 0; index < targets.size(); ++index)
                *targets[index] = *labels[index];
        });
    });

    Machine::Block* from = m_out.m_block;
    m_blocks[m_graph.dispatch()].forkAtEnd = m_out.forkScope();
    for (uint32_t to : successors)
        from->appendSuccessor(Machine::Edge(holderOfEdgeTo(to)));
    finishBackEdges();
}

void Lowering::lowerBlock(uint32_t block)
{
    if (block == m_graph.dispatch())
        return lowerDispatch();

    const BasicBlock& data = m_graph.blocks()[block];
    for (uint32_t index = data.firstStatement; index < data.endOfStatements; ++index) {
        const Statement& statement = m_input.statements[index];
        switch (statement.kind) {
        case StatementKind::Nop:
        case StatementKind::Label:
        case StatementKind::Scope:
            break;
        case StatementKind::Eval:
            lower(statement.a);
            break;
        case StatementKind::Jmp:
            m_blocks[block].forkAtEnd = m_out.forkScope();
            return jumpTo(m_graph.blockAt(statement.b));
        case StatementKind::Brt:
        case StatementKind::Brf:
            return lowerBranch(block, statement);
        case StatementKind::Switch:
            return lowerSwitch(block, statement);
        case StatementKind::Ret:
        case StatementKind::Ret2:
            return lowerReturn(statement);
        case StatementKind::IJmp:
            if (m_graph.dispatch() == noIndex)
                return m_out.oops();
            setValueOf(m_graph.targetOfDispatch(), lower(statement.a));
            m_blocks[block].forkAtEnd = m_out.forkScope();
            return jumpTo(m_graph.dispatch());
        }
    }
    if (data.neverReturns)
        return m_out.oops();
    m_blocks[block].forkAtEnd = m_out.forkScope();
    jumpTo(block + 1);
}

bool Lowering::run()
{
    layOutVariablesInMemory();
    if (!m_isSupported)
        return false;
    m_blocks[0].head = m_proc.addEntrypoint(0);
    m_blocks[0].isEntered = true;
    m_out.appendTo(m_blocks[0].head);
    receiveArguments();
    lowerBlock(0);

    struct Visit {
        uint32_t block;
        uint32_t dominatedSeen;
        size_t numberOfFormerValues;
    };
    Vector<Visit> stack { { 0, 0, 0 } };
    while (!stack.isEmpty() && m_isSupported) {
        Visit& visit = stack.last();
        const auto& dominated = m_graph.blocks()[visit.block].dominated;
        if (visit.dominatedSeen == dominated.size()) {
            while (m_formerValues.size() > visit.numberOfFormerValues) {
                auto [variable, value] = m_formerValues.takeLast();
                m_values[variable] = value;
            }
            stack.removeLast();
            continue;
        }
        uint32_t block = dominated[visit.dominatedSeen++];
        size_t numberOfFormerValues = m_formerValues.size();
        if (enter(block)) {
            lowerBlock(block);
            stack.append({ block, 0, numberOfFormerValues });
        }
    }
    m_out.forkScope();
    return m_isSupported;
}

} } } // namespace JSC::AOT::C

#endif // ENABLE(AOT)
